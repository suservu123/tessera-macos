#include "../common/formats.hpp"
#include "../dxgi/dxgi_common.hpp"
#include "../dxgi/dxgi_fullscreen.hpp"
#include "present_gdi.hpp"
#include "swapchain_validate.hpp"

#include <algorithm>
#include <atomic>
#include <unordered_map>

namespace d3d12mtl {

namespace {

bool hdr_display() {
  static const bool hdr = [] {
    char v[8];
    DWORD n = GetEnvironmentVariableA("D3D12MTL_HDR", v, sizeof(v));
    if (n && n < sizeof(v) && v[0] == '0') return false;
    d3dmtl_device_create info = {};
    info.abi_version = D3DMTL_ABI_VERSION;
    return backend_call(D3DMTL_CALL_ADAPTER_INFO, &info) == D3DMTL_OK && info.edr_headroom_x100 > 100;
  }();
  return hdr;
}

std::atomic<int> g_output_color_space{-1};

std::atomic<int> g_reflex_latency{-1};

std::atomic<int> g_reflex_mode{-1};

std::atomic<bool> g_reflex_sleep_seen{false};
std::atomic<uint32_t> g_reflex_slept_us{0};

std::atomic<uint32_t> g_last_present_hold_us{0};
std::atomic<uint64_t> g_last_present_hold_seq{0};

bool color_space_ok(DXGI_COLOR_SPACE_TYPE cs, DXGI_FORMAT format) {
  if (cs == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709) return true;
  if (cs == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) return format == DXGI_FORMAT_R16G16B16A16_FLOAT;
  if (!hdr_display()) return false;
  if (cs == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
    return format == DXGI_FORMAT_R10G10B10A2_UNORM || format == DXGI_FORMAT_R16G16B16A16_FLOAT;
  return false;
}

class SwapChain final
    : public ComObject<DxgiObjectBase<Stub_IDXGISwapChain4<IDXGISwapChain4>>, IDXGISwapChain4, IDXGISwapChain3,
                       IDXGISwapChain2, IDXGISwapChain1, IDXGISwapChain, IDXGIDeviceSubObject, IDXGIObject> {
public:
  SwapChain(CommandQueue *queue, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1 &desc,
            const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fs_desc = nullptr, bool composition = false)
      : queue_(queue), hwnd_(hwnd), desc_(desc), composition_(composition) {
    fs_.init(hwnd_, composition_, fs_desc);
    queue_->AddRef();
    ref_group_.owner = static_cast<IDXGISwapChain4 *>(this);
  }

  ~SwapChain() {
    fs_.shutdown();

    gdi_present_reset_tag(this);
    release_buffers(false);
    for (auto &kv : gdi_fences_)
      if (kv.second.fence) kv.second.fence->Release();
    gdi_fences_.clear();
    if (gdi_done_fence_) { gdi_done_fence_->Release(); gdi_done_fence_ = nullptr; }
    if (handle_) {
      d3dmtl_handle_arg a = {handle_};
      backend_call(D3DMTL_CALL_SWAPCHAIN_DESTROY, &a);
    }
    if (hwnd_acquired_) SwapChainHwndRegistry::instance().release(hwnd_);
    if (latency_sem_) {
      queue_->device()->register_swapchain_latency(latency_sem_, false);
      CloseHandle(latency_sem_);
    }
    for (CommandQueue *pq : present_queues_)
      if (pq) pq->Release();
    queue_->Release();
  }

  HRESULT init() {
    HRESULT vhr = validate_d3d12_swapchain_desc(desc_);
    if (FAILED(vhr)) return vhr;
    if (composition_) {
      if (!desc_.Width || !desc_.Height || desc_.Scaling != DXGI_SCALING_STRETCH) return DXGI_ERROR_INVALID_CALL;
    } else {
      fill_size();
    }
    color_space_ = desc_.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                                                                  : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    if (!layer_format(desc_.Format, color_space_)) {
      D3D12MTL_ERR("swap chain format %u is not supported", desc_.Format);
      return DXGI_ERROR_INVALID_CALL;
    }
    if (!composition_) {
      if (!SwapChainHwndRegistry::instance().acquire(hwnd_)) return DXGI_ERROR_INVALID_CALL;
      hwnd_acquired_ = true;
      d3dmtl_swapchain_create a = {};
      a.device = queue_->device()->handle();
      a.hwnd = (uint64_t)(uintptr_t)hwnd_;
      a.width = desc_.Width;
      a.height = desc_.Height;
      a.layer_format = layer_format(desc_.Format, color_space_);

      a.wsd_window = (uint32_t)(uintptr_t)GetPropW(GetAncestor(hwnd_, GA_ROOT), L"__wine_obelisk_window");
      if (backend_call(D3DMTL_CALL_SWAPCHAIN_CREATE, &a) != D3DMTL_OK) {
        D3D12MTL_ERR("swap chain: %s", a.error);
        return DXGI_ERROR_UNSUPPORTED;
      }
      handle_ = a.swapchain;
    }
    if (desc_.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) {
      max_latency_ = 1;
      latency_sem_ = CreateSemaphoreW(nullptr, 1, 16, nullptr);
      if (latency_sem_) queue_->device()->register_swapchain_latency(latency_sem_, true);
    }
    D3D12MTL_LOG("swap chain init: %ux%u format %u buffers %u", desc_.Width, desc_.Height, (unsigned)desc_.Format, desc_.BufferCount);
    return make_buffers();
  }

  HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void **device) override { return queue_->QueryInterface(riid, device); }

#if defined(__arm64ec__)
  __attribute__((noinline))
#endif
  HRESULT STDMETHODCALLTYPE Present(UINT sync_interval, UINT flags) override {
    return present_impl(sync_interval, flags, nullptr);
  }
  HRESULT STDMETHODCALLTYPE Present1(UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS *params) override {
    HRESULT phr = validate_d3d12_present_params(params);
    if (FAILED(phr)) return phr;
    return present_impl(sync, flags, params);
  }

  HRESULT present_impl(UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS *params) {
    if (FAILED(queue_->device()->GetDeviceRemovedReason())) return queue_->device()->GetDeviceRemovedReason();
    HRESULT vhr = validate_d3d12_present(sync_interval, flags, desc_, fs_.is_fullscreen());
    if (FAILED(vhr)) return vhr;
    if (flags & DXGI_PRESENT_TEST) return S_OK;
    if (!composition_) {
      IDXGIFactory *fac = nullptr;
      GetParent(__uuidof(IDXGIFactory), (void **)&fac);
      fs_.commit_deferred_fullscreen(fac, desc_.Width, desc_.Height, desc_.Flags);
      if (fac) fac->Release();
    }
    if (take_skip_present()) {
      static std::atomic<int> logged{0};
      if (!logged++) D3D12MTL_ERR("DLSS frame generation: Streamline's generated frames are dropped; ANR makes them at present");
      index_ = (index_ + 1) % desc_.BufferCount;
      present_count_++;
      if (latency_sem_) ReleaseSemaphore(latency_sem_, 1, nullptr);
      return S_OK;
    }
    const bool hk_down = ((GetAsyncKeyState(VK_F9) & 0x8000) != 0) ||
                         (((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) && ((GetAsyncKeyState('G') & 0x8000) != 0) &&
                          ((GetAsyncKeyState(VK_CONTROL) & 0x8000) == 0));
    const bool hk_edge = hk_down && !hotkey_down_;
    hotkey_down_ = hk_down;
    static const bool diag_hk_on = [] {
      const char *e = getenv_any("D3D12MTL_DIAG");
      if (!e || !*e) e = getenv_any("TESSERA_DIAG");
      return e && e[0] != '\0' && e[0] != '0';
    }();
    bool diag_edge = false;
    if (diag_hk_on) {
      const bool dk_down = ((GetAsyncKeyState(VK_F10) & 0x8000) != 0) ||
                           (((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) && ((GetAsyncKeyState('D') & 0x8000) != 0) &&
                            ((GetAsyncKeyState(VK_CONTROL) & 0x8000) == 0));
      diag_edge = dk_down && !diag_hotkey_down_;
      diag_hotkey_down_ = dk_down;
    }

    if (const int g = g_output_color_space.load(std::memory_order_relaxed); g >= 0 && g != applied_output_cs_) {
      const auto cs = (DXGI_COLOR_SPACE_TYPE)g;
      if (cs == color_space_ || (color_space_ok(cs, desc_.Format) && SUCCEEDED(SetColorSpace1(cs)))) applied_output_cs_ = g;
    }
    CommandQueue *active_q = (index_ < present_queues_.size() && present_queues_[index_]) ? present_queues_[index_] : queue_;
    auto ensure_queue_fence = [&](CommandQueue *q, ID3D12Fence **out_f, UINT64 *out_seq, UINT64 *out_done_seq) -> bool {
      if (!gdi_done_fence_) {
        if (FAILED(queue_->device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&gdi_done_fence_)))
          return false;
      }
      auto &entry = gdi_fences_[q];
      if (!entry.fence) {
        if (FAILED(queue_->device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&entry.fence)))
          return false;
      }
      *out_f = entry.fence;
      *out_seq = ++entry.seq;
      *out_done_seq = ++gdi_done_seq_;
      return true;
    };
    if (composition_) {
      if (sync_interval > 0) {
        HDC scr = GetDC(nullptr);
        int hz = scr ? GetDeviceCaps(scr, VREFRESH) : 60;
        if (scr) ReleaseDC(nullptr, scr);
        if (hz < 20) hz = 60;
        LARGE_INTEGER freq = {}, now = {};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&now);
        const LONGLONG step_ticks = (freq.QuadPart * (LONGLONG)sync_interval) / hz;
        if (comp_next_qpc_ < now.QuadPart) comp_next_qpc_ = now.QuadPart;
        comp_next_qpc_ += step_ticks;
        while (now.QuadPart < comp_next_qpc_) {
          LONGLONG rem_ms = ((comp_next_qpc_ - now.QuadPart) * 1000) / freq.QuadPart;
          Sleep(rem_ms > 2 ? (DWORD)(rem_ms - 1) : 1);
          QueryPerformanceCounter(&now);
        }
      }
      if (latency_sem_) {
        ID3D12Fence *qf = nullptr;
        UINT64 qseq = 0, dseq = 0;
        if (ensure_queue_fence(active_q, &qf, &qseq, &dseq)) {
          active_q->Signal(qf, qseq);
          GdiPresentJob job;
          job.skip_gdi = true;
          job.latency_sem = latency_sem_;
          job.fence = qf;
          job.fence->AddRef();
          job.fence_val = qseq;
          job.owner = static_cast<IDXGISwapChain4 *>(this);
          job.owner->AddRef();
          job.tag = this;
          gdi_present_enqueue(std::move(job));
        } else {
          ReleaseSemaphore(latency_sem_, 1, nullptr);
        }
      }
      index_ = (index_ + 1) % desc_.BufferCount;
      present_count_++;
      return S_OK;
    }
    if (present_through_gdi_enabled()) {
      ID3D12Fence *qf = nullptr;
      UINT64 qseq = 0, dseq = 0;
      if (!ensure_queue_fence(active_q, &qf, &qseq, &dseq)) return DXGI_ERROR_DEVICE_REMOVED;
      active_q->Signal(qf, qseq);
      active_q->Wait(gdi_done_fence_, dseq);
      GdiPresentJob job;
      job.hwnd = hwnd_;
      job.device = queue_->device()->handle();
      job.texture = buffers_[index_]->handle();
      job.tex_w = desc_.Width;
      job.tex_h = desc_.Height;
      job.format = desc_.Format;
      job.color_space = color_space_;
      job.scaling = desc_.Scaling;
      job.src_w = source_w_ ? source_w_ : desc_.Width;
      job.src_h = source_h_ ? source_h_ : desc_.Height;
      job.rotation = rotation_;
      job.bg = bg_color_;
      job.stereo = desc_.Stereo != FALSE;
      job.eye_slice = (desc_.Stereo && (flags & DXGI_PRESENT_STEREO_PREFER_RIGHT)) ? 1u : 0u;
      if (params) {
        if (params->DirtyRectsCount > 0 && params->pDirtyRects) {
          job.dirty_rects.assign(params->pDirtyRects, params->pDirtyRects + params->DirtyRectsCount);
        }
        if (params->pScrollRect && params->pScrollOffset) {
          job.has_scroll = true;
          job.scroll_rect = *params->pScrollRect;
          job.scroll_offset = *params->pScrollOffset;
        }
      }
      job.latency_sem = latency_sem_;
      job.fence = qf;
      job.fence->AddRef();
      job.fence_val = qseq;
      job.done_fence = gdi_done_fence_;
      job.done_fence->AddRef();
      job.done_val = dseq;
      job.owner = static_cast<IDXGISwapChain4 *>(this);
      job.owner->AddRef();
      job.tag = this;
      gdi_present_enqueue(std::move(job));
      index_ = (index_ + 1) % desc_.BufferCount;
      present_count_++;
      return S_OK;
    }
    d3dmtl_swapchain_present a = {};
    a.swapchain = handle_;
    a.queue = active_q->handle();
    a.texture = buffers_[index_]->handle();
    a.sync_interval = sync_interval;
    uint32_t pflags = (hk_edge ? D3DMTL_PRESENT_FG_CYCLE : 0) | (diag_edge ? D3DMTL_PRESENT_DIAG_TOGGLE : 0);
    const int rlat = g_reflex_latency.load(std::memory_order_relaxed);
    const int eff_lat = rlat >= 0 ? rlat : (latency_explicit_ ? (int)max_latency_ : -1);
    if (eff_lat >= 0) {
      pflags |= D3DMTL_PRESENT_LATENCY_SET | (((uint32_t)std::min(eff_lat, 16) & D3DMTL_PRESENT_LATENCY_MASK) << D3DMTL_PRESENT_LATENCY_SHIFT);
    }
    const int rmode = g_reflex_mode.load(std::memory_order_relaxed);
    if (rmode >= 0) {
      pflags |= D3DMTL_PRESENT_REFLEX_SET;
      if (rmode >= 1) pflags |= D3DMTL_PRESENT_REFLEX_ON;
      if (rmode >= 2) pflags |= D3DMTL_PRESENT_REFLEX_BOOST;
    }
    if (g_reflex_sleep_seen.exchange(false, std::memory_order_acq_rel)) {
      pflags |= D3DMTL_PRESENT_REFLEX_SLEEP;
    }
    a.flags = pflags;
    if (backend_call(D3DMTL_CALL_SWAPCHAIN_PRESENT, &a) != D3DMTL_OK) return DXGI_ERROR_DEVICE_REMOVED;
    if (a.flags & D3DMTL_PRESENT_HOLD_VALID) {
      g_last_present_hold_us.store(a.flags >> D3DMTL_PRESENT_HOLD_SHIFT, std::memory_order_relaxed);
      g_last_present_hold_seq.fetch_add(1, std::memory_order_release);
    }
    if (latency_sem_) {
      ID3D12Fence *qf = nullptr;
      UINT64 qseq = 0, dseq = 0;
      if (ensure_queue_fence(active_q, &qf, &qseq, &dseq)) {
        active_q->Signal(qf, qseq);
        GdiPresentJob job;
        job.skip_gdi = true;
        job.latency_sem = latency_sem_;
        job.fence = qf;
        job.fence->AddRef();
        job.fence_val = qseq;
        job.owner = static_cast<IDXGISwapChain4 *>(this);
        job.owner->AddRef();
        job.tag = this;
        gdi_present_enqueue(std::move(job));
      } else {
        ReleaseSemaphore(latency_sem_, 1, nullptr);
      }
    }
    index_ = (index_ + 1) % desc_.BufferCount;
    present_count_++;
    return S_OK;
  }
  WINBOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return FALSE; }
  HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F *m) override {
    if (!composition_) return DXGI_ERROR_INVALID_CALL;
    if (!m) return E_INVALIDARG;
    if (m->_12 != 0.0f || m->_21 != 0.0f) return E_INVALIDARG;
    matrix_ = *m;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F *m) override {
    if (!composition_) return DXGI_ERROR_INVALID_CALL;
    if (!m) return E_INVALIDARG;
    *m = matrix_;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetBuffer(UINT idx, REFIID riid, void **surface) override {
    if (!surface) return E_POINTER;
    *surface = nullptr;
    if (idx >= buffers_.size()) return DXGI_ERROR_NOT_FOUND;
    return buffers_[idx]->QueryInterface(riid, surface);
  }
  UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { return index_; }

  HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) override {
    if (ref_group_.has_held()) return DXGI_ERROR_INVALID_CALL;
    constexpr UINT kImmutableFlags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING | DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    if (((flags ^ desc_.Flags) & kImmutableFlags) != 0) return DXGI_ERROR_INVALID_CALL;
    if (composition_ && (!width || !height)) return DXGI_ERROR_INVALID_CALL;
    if (width > 16384 || height > 16384) return DXGI_ERROR_INVALID_CALL;
    if (count != 0 && (count < 2 || count > DXGI_MAX_SWAP_CHAIN_BUFFERS)) return DXGI_ERROR_INVALID_CALL;
    DXGI_FORMAT next_fmt = desc_.Format;
    if (format != DXGI_FORMAT_UNKNOWN) {
      if (!is_d3d12_flip_swapchain_format(format) || !layer_format(format)) return DXGI_ERROR_INVALID_CALL;
      next_fmt = format;
    }
    if (count) desc_.BufferCount = count;
    if (format != DXGI_FORMAT_UNKNOWN) {
      desc_.Format = next_fmt;
      if (desc_.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && color_space_ == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709)
        color_space_ = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
      else if (!color_space_ok(color_space_, desc_.Format))
        color_space_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    }
    for (CommandQueue *pq : present_queues_)
      if (pq) pq->Release();
    present_queues_.clear();
    creation_node_masks_.clear();
    desc_.Width = width;
    desc_.Height = height;
    desc_.Flags = flags;
    if (!composition_) fill_size();
    source_w_ = desc_.Width;
    source_h_ = desc_.Height;
    gdi_present_reset_tag(this);
    release_buffers(true);
    if (handle_) {
      d3dmtl_swapchain_resize a = {handle_, desc_.Width, desc_.Height, layer_format(desc_.Format, color_space_),
                                   (uint32_t)color_space_ + 1};
      D3D12MTL_LOG("swap chain ResizeBuffers: %ux%u format %u cs %u buffers %u", desc_.Width, desc_.Height,
                   (unsigned)desc_.Format, (unsigned)color_space_, desc_.BufferCount);
      if (backend_call(D3DMTL_CALL_SWAPCHAIN_RESIZE, &a) != D3DMTL_OK) return E_FAIL;
    }
    index_ = 0;
    return make_buffers();
  }

  HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags,
                                           const UINT *node_masks, IUnknown *const *present_queues) override {
    if (ref_group_.has_held()) return DXGI_ERROR_INVALID_CALL;
    const UINT eff_count = count ? count : desc_.BufferCount;
    if (eff_count < 2 || eff_count > DXGI_MAX_SWAP_CHAIN_BUFFERS) return DXGI_ERROR_INVALID_CALL;
    if (!node_masks || !present_queues) return DXGI_ERROR_INVALID_CALL;
    if (format != DXGI_FORMAT_UNKNOWN && (!is_d3d12_flip_swapchain_format(format) || !layer_format(format)))
      return DXGI_ERROR_INVALID_CALL;
    std::vector<CommandQueue *> new_queues(eff_count, nullptr);
    std::vector<UINT> new_masks(eff_count, 1);
    for (UINT i = 0; i < eff_count; i++) {
      if (!present_queues[i] || node_masks[i] > 1) {
        for (CommandQueue *q : new_queues)
          if (q) q->Release();
        return DXGI_ERROR_INVALID_CALL;
      }
      CommandQueue *cq = nullptr;
      if (FAILED(present_queues[i]->QueryInterface(kCommandQueueIID, (void **)&cq)) || !cq) {
        for (CommandQueue *q : new_queues)
          if (q) q->Release();
        return DXGI_ERROR_INVALID_CALL;
      }
      D3D12_COMMAND_QUEUE_DESC qd = {};
#if defined(_MSC_VER) || !defined(_WIN32)
      qd = cq->GetDesc();
#else
      cq->GetDesc(&qd);
#endif
      if (cq->device() != queue_->device() || qd.Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        cq->Release();
        for (CommandQueue *q : new_queues)
          if (q) q->Release();
        return DXGI_ERROR_INVALID_CALL;
      }
      new_queues[i] = cq;
      new_masks[i] = node_masks[i] ? node_masks[i] : 1;
    }
    HRESULT hr = ResizeBuffers(eff_count, width, height, format, flags);
    if (FAILED(hr)) {
      for (CommandQueue *q : new_queues)
        if (q) q->Release();
      return hr;
    }
    present_queues_ = std::move(new_queues);
    creation_node_masks_ = std::move(new_masks);

    gdi_present_drain_tag(this);
    release_buffers(true);
    return make_buffers();
  }

  HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION r) override {
    if (r < DXGI_MODE_ROTATION_IDENTITY || r > DXGI_MODE_ROTATION_ROTATE270) return DXGI_ERROR_INVALID_CALL;
    rotation_ = r;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION *r) override {
    if (!r) return DXGI_ERROR_INVALID_CALL;
    *r = rotation_;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetSourceSize(UINT w, UINT h) override {
    if (!w || !h || w > desc_.Width || h > desc_.Height) return E_INVALIDARG;
    source_w_ = w;
    source_h_ = h;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetSourceSize(UINT *w, UINT *h) override {
    if (!w || !h) return E_INVALIDARG;
    *w = source_w_ ? source_w_ : desc_.Width;
    *h = source_h_ ? source_h_ : desc_.Height;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput **out) override {
    if (!out) return E_INVALIDARG;
    *out = nullptr;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA *c) override {
    if (!c) return E_INVALIDARG;
    auto bad = [](float v) { return !(v >= 0.0f && v <= 1.0f); };
    if (bad(c->r) || bad(c->g) || bad(c->b) || bad(c->a)) return E_INVALIDARG;
    bg_color_ = *c;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA *c) override {
    if (!c) return E_INVALIDARG;
    *c = bg_color_;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC *d) override {
    if (!d) return E_POINTER;
    memset(d, 0, sizeof(*d));
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC fsd = fs_.fullscreen_desc();
    d->BufferDesc.Width = desc_.Width;
    d->BufferDesc.Height = desc_.Height;
    d->BufferDesc.Format = desc_.Format;
    d->BufferDesc.RefreshRate = fsd.RefreshRate;
    d->BufferDesc.ScanlineOrdering = fsd.ScanlineOrdering;
    d->BufferDesc.Scaling = fsd.Scaling;
    d->SampleDesc = desc_.SampleDesc;
    d->BufferUsage = desc_.BufferUsage;
    d->BufferCount = desc_.BufferCount;
    d->OutputWindow = composition_ ? nullptr : hwnd_;
    d->Windowed = fsd.Windowed;
    d->SwapEffect = desc_.SwapEffect;
    d->Flags = desc_.Flags;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1 *d) override {
    if (!d) return E_POINTER;
    *d = desc_;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC *d) override {
    if (!d) return E_POINTER;
    *d = fs_.fullscreen_desc();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetHwnd(HWND *h) override {
    if (!h) return E_POINTER;
    if (composition_) {
      *h = nullptr;
      return DXGI_ERROR_INVALID_CALL;
    }
    *h = hwnd_;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE SetFullscreenState(WINBOOL fullscreen, IDXGIOutput *target) override {
    IDXGIFactory *fac = nullptr;
    GetParent(__uuidof(IDXGIFactory), (void **)&fac);
    HRESULT hr = fs_.set_fullscreen_state(fullscreen, target, fac, desc_.Width, desc_.Height, desc_.Flags);
    if (fac) fac->Release();
    return hr;
  }
  void defer_initial_fullscreen(IDXGIOutput *target) { fs_.defer_initial_fullscreen(target); }
  HRESULT STDMETHODCALLTYPE GetFullscreenState(WINBOOL *fullscreen, IDXGIOutput **target) override {
    return fs_.get_fullscreen_state(fullscreen, target);
  }
  HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC *mode) override {
    return fs_.resize_target(mode, desc_.Flags);
  }
  HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput **output) override {
    if (!output) return E_POINTER;
    *output = nullptr;
    if (composition_) return DXGI_ERROR_INVALID_CALL;
    if (IDXGIOutput *ret = fs_.retained_output()) {
      *output = ret;
      return S_OK;
    }
    IDXGIFactory *fac = nullptr;
    if (FAILED(GetParent(__uuidof(IDXGIFactory), (void **)&fac)) || !fac) return DXGI_ERROR_UNSUPPORTED;
    IDXGIAdapter *ad = nullptr;
    HRESULT hr = fac->EnumAdapters(0, &ad);
    fac->Release();
    if (FAILED(hr) || !ad) return DXGI_ERROR_UNSUPPORTED;

    HMONITOR want = hwnd_ ? MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST) : nullptr;
    if (want) {
      for (UINT i = 0; ; i++) {
        IDXGIOutput *cand = nullptr;
        if (FAILED(ad->EnumOutputs(i, &cand)) || !cand) break;
        DXGI_OUTPUT_DESC od = {};
        if (SUCCEEDED(cand->GetDesc(&od)) && od.Monitor == want) {
          ad->Release();
          *output = cand;
          return S_OK;
        }
        cand->Release();
      }
    }
    hr = ad->EnumOutputs(0, output);
    ad->Release();
    return hr;
  }
  HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS *) override { return DXGI_ERROR_FRAME_STATISTICS_DISJOINT; }
  HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT *n) override {
    if (!n) return E_POINTER;
    *n = present_count_;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT n) override {
    if (!latency_sem_) return DXGI_ERROR_INVALID_CALL;
    if (n < 1 || n > 16) return DXGI_ERROR_INVALID_CALL;
    if (n > max_latency_) {
      ReleaseSemaphore(latency_sem_, (LONG)(n - max_latency_), nullptr);
    } else if (n < max_latency_) {
      for (UINT k = 0; k < max_latency_ - n; k++) {
        if (WaitForSingleObject(latency_sem_, 0) != WAIT_OBJECT_0) break;
      }
    }
    max_latency_ = n;
    latency_explicit_ = true;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT *n) override {
    if (!latency_sem_) return DXGI_ERROR_INVALID_CALL;
    if (!n) return E_POINTER;
    *n = max_latency_;
    return S_OK;
  }

  HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override {
    if (!latency_sem_) return nullptr;
    HANDLE h = nullptr;
    DuplicateHandle(GetCurrentProcess(), latency_sem_, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS);
    return h;
  }
  HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE cs, UINT *support) override {
    if (!support) return E_POINTER;
    *support = color_space_ok(cs, desc_.Format) ? DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT : 0;
    D3D12MTL_LOG("CheckColorSpaceSupport(%u) on format %u -> %#x", (unsigned)cs, (unsigned)desc_.Format, *support);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE cs) override {
    D3D12MTL_LOG("SetColorSpace1(%u) on format %u (ok=%d)", (unsigned)cs, (unsigned)desc_.Format, (int)color_space_ok(cs, desc_.Format));
    if (!color_space_ok(cs, desc_.Format)) return E_INVALIDARG;
    if (cs == color_space_) return S_OK;
    if (handle_) {
      d3dmtl_swapchain_resize a = {handle_, 0, 0, layer_format(desc_.Format, cs), (uint32_t)cs + 1};
      if (backend_call(D3DMTL_CALL_SWAPCHAIN_RESIZE, &a) != D3DMTL_OK) return E_FAIL;
    }
    color_space_ = cs;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE type, UINT size, void *meta) override {
    if (type == DXGI_HDR_METADATA_TYPE_HDR10 && meta && size >= sizeof(DXGI_HDR_METADATA_HDR10) && handle_) {
      const auto *m = reinterpret_cast<const DXGI_HDR_METADATA_HDR10 *>(meta);

      float max_m = (float)m->MaxMasteringLuminance;
      if (max_m > 10000.0f) max_m *= 0.0001f;
      if (max_m < 80.0f) max_m = 1000.0f;
      float min_m = (float)m->MinMasteringLuminance * 0.0001f;
      float max_cll = (float)m->MaxContentLightLevel;
      if (max_cll < 80.0f) max_cll = max_m;
      float max_fall = (float)m->MaxFrameAverageLightLevel;
      d3dmtl_swapchain_resize a = {};
      a.swapchain = handle_;
      a.hdr_meta_valid = 1;
      a.hdr_max_mastering_nits = max_m;
      a.hdr_min_mastering_nits = min_m;
      a.hdr_max_cll = max_cll;
      a.hdr_max_fall = max_fall;
      backend_call(D3DMTL_CALL_SWAPCHAIN_RESIZE, &a);
      D3D12MTL_LOG("SetHDRMetaData(HDR10): maxM=%.0f minM=%.4f MaxCLL=%.0f MaxFALL=%.0f",
                   max_m, min_m, max_cll, max_fall);
    }
    return S_OK;
  }

private:

  void fill_size() {
    if (desc_.Width && desc_.Height) return;
    RECT r = {};
    GetClientRect(hwnd_, &r);
    if (!desc_.Width) desc_.Width = std::max<LONG>(1, r.right - r.left);
    if (!desc_.Height) desc_.Height = std::max<LONG>(1, r.bottom - r.top);
  }

  HRESULT make_buffers() {
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = desc_.Width;
    rd.Height = desc_.Height;
    rd.DepthOrArraySize = desc_.Stereo ? 2 : 1;
    rd.MipLevels = 1;
    rd.Format = desc_.Format;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (desc_.BufferUsage & DXGI_USAGE_UNORDERED_ACCESS) rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    for (UINT i = 0; i < desc_.BufferCount; i++) {
      D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
      heap.CreationNodeMask = (i < creation_node_masks_.size() && creation_node_masks_[i]) ? creation_node_masks_[i] : 1;
      heap.VisibleNodeMask = 1;
      Resource *r = nullptr;
      HRESULT hr = create_object<Resource>(__uuidof(ID3D12Resource), (void **)&r, queue_->device(), heap,
                                           D3D12_HEAP_FLAG_NONE, rd);
      if (FAILED(hr)) return hr;
      auto hook = std::make_unique<SwapChainBufferHook>();
      hook->group = &ref_group_;
      r->attach_swapchain_hook(hook.get());
      buffer_hooks_.push_back(std::move(hook));
      buffers_.push_back(r);
    }
    return S_OK;
  }

  void release_buffers(bool wait_gpu) {
    if (wait_gpu && !buffers_.empty()) {

      ID3D12Fence *fence = nullptr;
      if (SUCCEEDED(queue_->device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fence))) {
        UINT64 fv = 1;
        queue_->Signal(fence, fv);
        fence->SetEventOnCompletion(fv, nullptr);
        for (CommandQueue *pq : present_queues_) {
          if (pq && pq != queue_) {
            ++fv;
            pq->Signal(fence, fv);
            fence->SetEventOnCompletion(fv, nullptr);
          }
        }
        fence->Release();
      }
    }
    for (Resource *r : buffers_) r->destroy_swapchain_owned();
    buffers_.clear();
    buffer_hooks_.clear();
  }

  CommandQueue *queue_;
  SwapChainRefGroup ref_group_;
  std::vector<std::unique_ptr<SwapChainBufferHook>> buffer_hooks_;
  HWND hwnd_;
  DXGI_SWAP_CHAIN_DESC1 desc_;
  FullscreenController fs_;
  d3dmtl_handle handle_ = 0;
  std::vector<Resource *> buffers_;
  std::vector<CommandQueue *> present_queues_;
  std::vector<UINT> creation_node_masks_;
  DXGI_MODE_ROTATION rotation_ = DXGI_MODE_ROTATION_IDENTITY;
  UINT source_w_ = 0, source_h_ = 0;
  DXGI_RGBA bg_color_ = {};
  struct QueueFencePair {
    ID3D12Fence *fence = nullptr;
    UINT64 seq = 0;
  };
  std::unordered_map<CommandQueue *, QueueFencePair> gdi_fences_;
  ID3D12Fence *gdi_done_fence_ = nullptr;
  UINT64 gdi_done_seq_ = 0;
  UINT index_ = 0;
  UINT present_count_ = 0;
  int applied_output_cs_ = -1;
  UINT max_latency_ = 1;
  bool latency_explicit_ = false;
  HANDLE latency_sem_ = nullptr;
  bool composition_ = false;
  DXGI_MATRIX_3X2_F matrix_ = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
  LONGLONG comp_next_qpc_ = 0;
  bool hotkey_down_ = false;
  bool diag_hotkey_down_ = false;
  bool hwnd_acquired_ = false;
  DXGI_COLOR_SPACE_TYPE color_space_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
};

}
}

#include "../wine/x64_bridge.hpp"

using namespace d3d12mtl;

extern "C" HRESULT WINAPI d3d12mtl_create_swapchain_fs(IUnknown *queue, IDXGIFactory *factory, HWND hwnd,
                                                       const DXGI_SWAP_CHAIN_DESC1 *desc,
                                                       const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fs_desc,
                                                       IDXGISwapChain1 **out) {
  D3D12MTL_X64_FWD(d3d12mtl_create_swapchain_fs, queue, factory, hwnd, desc, fs_desc, out);
  if (!out || !desc || !queue) return DXGI_ERROR_INVALID_CALL;
  *out = nullptr;
  CommandQueue *q = nullptr;
  if (FAILED(queue->QueryInterface(kCommandQueueIID, (void **)&q))) {
    D3D12MTL_ERR("CreateSwapChain: the device is not a d3d12mtl command queue");
    return DXGI_ERROR_UNSUPPORTED;
  }
  if (!hwnd || !IsWindow(hwnd) || q->type() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
    q->Release();
    return DXGI_ERROR_INVALID_CALL;
  }
  if (hwnd == GetDesktopWindow()) {
    q->Release();
    return E_ACCESSDENIED;
  }
  auto *sc = new SwapChain(q, hwnd, *desc, fs_desc);
  q->Release();
  HRESULT hr = sc->init();
  if (FAILED(hr)) { sc->Release(); return hr; }
  sc->set_parent(factory);
  if (fs_desc && !fs_desc->Windowed) {
    if (FullscreenController::defer_initial_fullscreen_enabled()) {
      sc->defer_initial_fullscreen(nullptr);
    } else {
      HRESULT fhr = sc->SetFullscreenState(TRUE, nullptr);
      if (FAILED(fhr)) { sc->Release(); return fhr; }
    }
  }
  *out = sc;
  return S_OK;
}

extern "C" HRESULT WINAPI d3d12mtl_create_swapchain(IUnknown *queue, IDXGIFactory *factory, HWND hwnd,
                                                    const DXGI_SWAP_CHAIN_DESC1 *desc, IDXGISwapChain1 **out) {
  return d3d12mtl_create_swapchain_fs(queue, factory, hwnd, desc, nullptr, out);
}

extern "C" HRESULT WINAPI d3d12mtl_create_swapchain_composition(IUnknown *queue, IDXGIFactory *factory,
                                                                const DXGI_SWAP_CHAIN_DESC1 *desc,
                                                                IDXGISwapChain1 **out) {
  D3D12MTL_X64_FWD(d3d12mtl_create_swapchain_composition, queue, factory, desc, out);
  if (!out || !desc || !queue) return DXGI_ERROR_INVALID_CALL;
  *out = nullptr;
  CommandQueue *q = nullptr;
  if (FAILED(queue->QueryInterface(kCommandQueueIID, (void **)&q))) return DXGI_ERROR_UNSUPPORTED;
  if (q->type() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
    q->Release();
    return DXGI_ERROR_INVALID_CALL;
  }
  auto *sc = new SwapChain(q, nullptr, *desc, nullptr, true);
  q->Release();
  HRESULT hr = sc->init();
  if (FAILED(hr)) { sc->Release(); return hr; }
  sc->set_parent(factory);
  *out = sc;
  return S_OK;
}

extern "C" BOOL WINAPI d3d12mtl_hwnd_flip_acquire(HWND hwnd) {
  D3D12MTL_X64_FWD(d3d12mtl_hwnd_flip_acquire, hwnd);
  return SwapChainHwndRegistry::instance().acquire(hwnd) ? TRUE : FALSE;
}

extern "C" void WINAPI d3d12mtl_hwnd_flip_release(HWND hwnd) {
  D3D12MTL_X64_FWD(d3d12mtl_hwnd_flip_release, hwnd);
  SwapChainHwndRegistry::instance().release(hwnd);
}

extern "C" void WINAPI d3d12mtl_set_output_color_space(int cs) {
  D3D12MTL_X64_FWD(d3d12mtl_set_output_color_space, cs);
  D3D12MTL_LOG("output colour space %d (from a vendor library)", cs);
  g_output_color_space.store(cs, std::memory_order_relaxed);
}

extern "C" void WINAPI d3d12mtl_set_reflex_latency(int max_frames) {
  D3D12MTL_X64_FWD(d3d12mtl_set_reflex_latency, max_frames);
  D3D12MTL_LOG("Reflex max frame latency -> %d", max_frames);
  g_reflex_latency.store(max_frames, std::memory_order_relaxed);
}

extern "C" void WINAPI d3d12mtl_set_reflex_mode(int mode) {
  D3D12MTL_X64_FWD(d3d12mtl_set_reflex_mode, mode);
  const int m = std::clamp(mode, 0, 2);
  D3D12MTL_LOG("Reflex low-latency mode -> %d (%s)", m, m == 2 ? "On+Boost" : m == 1 ? "On" : "Off");
  g_reflex_mode.store(m, std::memory_order_relaxed);
}

extern "C" void WINAPI d3d12mtl_note_reflex_sleep(uint32_t slept_us) {
  D3D12MTL_X64_FWD(d3d12mtl_note_reflex_sleep, slept_us);
  g_reflex_slept_us.store(slept_us, std::memory_order_relaxed);
  g_reflex_sleep_seen.store(true, std::memory_order_release);
}

extern "C" uint32_t WINAPI d3d12mtl_get_present_hold_us(uint64_t *out_seq) {
  D3D12MTL_X64_FWD(d3d12mtl_get_present_hold_us, out_seq);
  const uint64_t seq = g_last_present_hold_seq.load(std::memory_order_acquire);
  if (out_seq) *out_seq = seq;
  return g_last_present_hold_us.load(std::memory_order_relaxed);
}

extern "C" HRESULT WINAPI d3d12mtl_adapter_info(d3dmtl_device_create *out) {
  D3D12MTL_X64_FWD(d3d12mtl_adapter_info, out);
  if (!out) return E_POINTER;
  memset(out, 0, sizeof(*out));
  out->abi_version = D3DMTL_ABI_VERSION;
  return backend_call(D3DMTL_CALL_ADAPTER_INFO, out) == D3DMTL_OK ? S_OK : E_FAIL;
}

extern "C" HRESULT WINAPI d3d12mtl_wait_vblank(uint32_t timeout_ms) {
  D3D12MTL_X64_FWD(d3d12mtl_wait_vblank, timeout_ms);
  return backend_call(D3DMTL_CALL_WAIT_VBLANK, &timeout_ms) == D3DMTL_OK ? S_OK : E_FAIL;
}
