// d3d12mtl — IDXGISwapChain4 for D3D12 command queues (Wine build only).
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// dxgi.dll's CreateSwapChainForHwnd hands D3D12 queues to d3d12mtl_create_swapchain() here.
// Back buffers are committed render-target textures of the queue's device; Present makes one
// backend call that copies the current back buffer into the window's CAMetalLayer on the
// queue (src/backend/present.mm).
#include "../common/formats.hpp"
#include "../dxgi/dxgi_common.hpp"

#include <algorithm>
#include <atomic>

namespace d3d12mtl {

namespace {

// HDR output: when the screen has EDR headroom (MacBook Pro XDR displays) and D3D12MTL_HDR is
// not 0. HDR10 needs a 10-bit or FP16 back buffer, scRGB an FP16 one.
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

// Colour space asked for by a vendor library (d3d12mtl_set_output_color_space), -1 = none.
std::atomic<int> g_output_color_space{-1};
// Max frame latency asked for by NVAPI Reflex (d3d12mtl_set_reflex_latency), -1 = none.
std::atomic<int> g_reflex_latency{-1};
// Explicit NVAPI Reflex Low-Latency mode (-1 = unset by game, 0 = Off, 1 = On, 2 = On + Boost).
std::atomic<int> g_reflex_mode{-1};
// Tracks whether NvAPI_D3D_Sleep actually executed before the current Present (so backend skips double-sleep).
std::atomic<bool> g_reflex_sleep_seen{false};
std::atomic<uint32_t> g_reflex_slept_us{0};
// Pure Metal backend Present stall duration (microseconds) & sequence counter for NVAPI Reflex pre-input sleep.
std::atomic<uint32_t> g_last_present_hold_us{0};
std::atomic<uint64_t> g_last_present_hold_seq{0};

static UINT query_monitor_refresh_hz(HWND hwnd) {
  HMONITOR mon = hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) : nullptr;
  if (mon) {
    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(mon, &mi)) {
      DEVMODEW dm = {};
      dm.dmSize = sizeof(dm);
      if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency >= 24)
        return dm.dmDisplayFrequency;
    }
  }
  DEVMODEW dm = {};
  dm.dmSize = sizeof(dm);
  if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency >= 24)
    return dm.dmDisplayFrequency;
  return 60;
}

bool color_space_ok(DXGI_COLOR_SPACE_TYPE cs, DXGI_FORMAT format) {
  if (cs == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709) return true;
  if (!hdr_display()) return false;
  if (cs == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
    return format == DXGI_FORMAT_R10G10B10A2_UNORM || format == DXGI_FORMAT_R16G16B16A16_FLOAT;
  if (cs == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) return format == DXGI_FORMAT_R16G16B16A16_FLOAT;
  return false;
}

class SwapChain final
    : public ComObject<DxgiObjectBase<Stub_IDXGISwapChain4<IDXGISwapChain4>>, IDXGISwapChain4, IDXGISwapChain3,
                       IDXGISwapChain2, IDXGISwapChain1, IDXGISwapChain, IDXGIDeviceSubObject, IDXGIObject> {
public:
  SwapChain(CommandQueue *queue, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1 &desc)
      : queue_(queue), hwnd_(hwnd), desc_(desc) {
    queue_->AddRef();
  }

  ~SwapChain() {
    if (fullscreen_) leave_fullscreen();
    // D3D12 requires the application to have flushed its work; wait for ours on the queue.
    release_buffers();
    if (handle_) {
      d3dmtl_handle_arg a = {handle_};
      backend_call(D3DMTL_CALL_SWAPCHAIN_DESTROY, &a);
    }
    if (latency_event_) {
      queue_->device()->register_swapchain_latency(latency_event_, false);
      CloseHandle(latency_event_);
    }
    for (CommandQueue *pq : present_queues_)
      if (pq) pq->Release();
    queue_->Release();
  }

  HRESULT init() {
    fill_size();
    color_space_ = desc_.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                                                                  : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    if (!layer_format(desc_.Format, color_space_)) {
      D3D12MTL_ERR("swap chain format %u is not supported", desc_.Format);
      return DXGI_ERROR_INVALID_CALL;
    }
    if (desc_.BufferCount < 2 || desc_.BufferCount > DXGI_MAX_SWAP_CHAIN_BUFFERS) return DXGI_ERROR_INVALID_CALL;
    d3dmtl_swapchain_create a = {};
    a.device = queue_->device()->handle();
    a.hwnd = (uint64_t)(uintptr_t)hwnd_;
    a.width = desc_.Width;
    a.height = desc_.Height;
    a.layer_format = layer_format(desc_.Format, color_space_);
    // The Linux engine's Wine (wineobelisk.drv) names each top-level window's wsd window in this property.
    a.wsd_window = (uint32_t)(uintptr_t)GetPropW(GetAncestor(hwnd_, GA_ROOT), L"__wine_obelisk_window");
    if (backend_call(D3DMTL_CALL_SWAPCHAIN_CREATE, &a) != D3DMTL_OK) {
      D3D12MTL_ERR("swap chain: %s", a.error);
      return DXGI_ERROR_UNSUPPORTED;
    }
    handle_ = a.swapchain;
    latency_event_ = CreateEventW(nullptr, FALSE, TRUE, nullptr);
    if (latency_event_) queue_->device()->register_swapchain_latency(latency_event_, true);
    D3D12MTL_LOG("swap chain init: %ux%u format %u buffers %u", desc_.Width, desc_.Height, (unsigned)desc_.Format, desc_.BufferCount);
    return make_buffers();
  }

  // IDXGIDeviceSubObject: a D3D12 swap chain's "device" is its command queue.
  HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void **device) override { return queue_->QueryInterface(riid, device); }

  HRESULT STDMETHODCALLTYPE Present(UINT sync_interval, UINT flags) override {
    if (FAILED(queue_->device()->GetDeviceRemovedReason())) return queue_->device()->GetDeviceRemovedReason();
    if (flags & DXGI_PRESENT_TEST) return S_OK;
    if (take_skip_present()) { // a frame Streamline generated: not shown (ours is made at the real present)
      static std::atomic<int> logged{0};
      if (!logged++) D3D12MTL_ERR("DLSS frame generation: Streamline's generated frames are dropped; ANR makes them at present");
      index_ = (index_ + 1) % desc_.BufferCount;
      present_count_++;
      if (latency_event_) SetEvent(latency_event_);
      return S_OK;
    }
    const bool hk_down = ((GetAsyncKeyState(VK_F9) & 0x8000) != 0) ||
                         (((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) && ((GetAsyncKeyState('G') & 0x8000) != 0) &&
                          ((GetAsyncKeyState(VK_CONTROL) & 0x8000) == 0));
    const bool hk_edge = hk_down && !hotkey_down_;
    hotkey_down_ = hk_down;
    // A colour space set outside DXGI (AMD AGS's agsSetDisplayMode through our amd_ags_x64.dll): applied once the
    // back buffers have a format that can carry it.
    if (const int g = g_output_color_space.load(std::memory_order_relaxed); g >= 0 && g != applied_output_cs_) {
      const auto cs = (DXGI_COLOR_SPACE_TYPE)g;
      if (cs == color_space_ || (color_space_ok(cs, desc_.Format) && SUCCEEDED(SetColorSpace1(cs)))) applied_output_cs_ = g;
    }
    d3dmtl_swapchain_present a = {};
    a.swapchain = handle_;
    CommandQueue *active_q = (index_ < present_queues_.size() && present_queues_[index_]) ? present_queues_[index_] : queue_;
    a.queue = active_q->handle();
    a.texture = buffers_[index_]->handle();
    a.sync_interval = sync_interval;
    uint32_t pflags = hk_edge ? D3DMTL_PRESENT_FG_CYCLE : 0;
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
    index_ = (index_ + 1) % desc_.BufferCount;
    present_count_++;
    if (latency_event_) SetEvent(latency_event_);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Present1(UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS *) override {
    return Present(sync, flags);
  }

  HRESULT STDMETHODCALLTYPE GetBuffer(UINT idx, REFIID riid, void **surface) override {
    if (!surface) return E_POINTER;
    *surface = nullptr;
    if (idx >= buffers_.size()) return DXGI_ERROR_INVALID_CALL;
    return buffers_[idx]->QueryInterface(riid, surface);
  }
  UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { return index_; }

  HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) override {
    if (count != 0 && (count < 2 || count > DXGI_MAX_SWAP_CHAIN_BUFFERS)) return DXGI_ERROR_INVALID_CALL;
    DXGI_FORMAT next_fmt = desc_.Format;
    if (format != DXGI_FORMAT_UNKNOWN) {
      if (!layer_format(format)) return DXGI_ERROR_INVALID_CALL;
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
    fill_size();
    source_w_ = desc_.Width;
    source_h_ = desc_.Height;
    release_buffers();
    d3dmtl_swapchain_resize a = {handle_, desc_.Width, desc_.Height, layer_format(desc_.Format, color_space_),
                                 (uint32_t)color_space_ + 1};
    D3D12MTL_LOG("swap chain ResizeBuffers: %ux%u format %u cs %u buffers %u", desc_.Width, desc_.Height,
                 (unsigned)desc_.Format, (unsigned)color_space_, desc_.BufferCount);
    if (backend_call(D3DMTL_CALL_SWAPCHAIN_RESIZE, &a) != D3DMTL_OK) return E_FAIL;
    index_ = 0;
    return make_buffers();
  }

  HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags,
                                           const UINT *node_masks, IUnknown *const *present_queues) override {
    const UINT eff_count = count ? count : desc_.BufferCount;
    if (eff_count < 2 || eff_count > DXGI_MAX_SWAP_CHAIN_BUFFERS) return DXGI_ERROR_INVALID_CALL;
    if (!node_masks || !present_queues) return DXGI_ERROR_INVALID_CALL;
    if (format != DXGI_FORMAT_UNKNOWN && !layer_format(format)) return DXGI_ERROR_INVALID_CALL;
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
    // Recreate buffers with exact CreationNodeMask per slot.
    release_buffers();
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
  HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA *c) override {
    if (!c) return E_INVALIDARG;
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
    d->BufferDesc.Width = desc_.Width;
    d->BufferDesc.Height = desc_.Height;
    d->BufferDesc.Format = desc_.Format;
    d->BufferDesc.RefreshRate = {query_monitor_refresh_hz(hwnd_), 1};
    d->SampleDesc = desc_.SampleDesc;
    d->BufferUsage = desc_.BufferUsage;
    d->BufferCount = desc_.BufferCount;
    d->OutputWindow = hwnd_;
    d->Windowed = !fullscreen_;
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
    memset(d, 0, sizeof(*d));
    d->RefreshRate = {query_monitor_refresh_hz(hwnd_), 1};
    d->Windowed = !fullscreen_;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetHwnd(HWND *h) override {
    if (!h) return E_POINTER;
    *h = hwnd_;
    return S_OK;
  }
  // Exclusive fullscreen as on Windows: the display switches to the mode the game asked for (Wine's
  // Mac driver changes the Mac's display mode) and the window covers it without borders, so the
  // picture, the window and the mouse coordinates agree. Leaving fullscreen, or releasing the swap
  // chain, restores the desktop mode. (Doing nothing left Unreal games at 1280x800 in a window of
  // 1728x1117: the mouse could not reach the menus.)
  HRESULT STDMETHODCALLTYPE SetFullscreenState(WINBOOL fullscreen, IDXGIOutput *) override {
    if (!!fullscreen == fullscreen_) return S_OK;
    if (fullscreen) return enter_fullscreen(target_w_ ? target_w_ : desc_.Width, target_h_ ? target_h_ : desc_.Height);
    leave_fullscreen();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetFullscreenState(WINBOOL *fullscreen, IDXGIOutput **target) override {
    if (fullscreen) *fullscreen = fullscreen_;
    if (target) *target = nullptr;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC *mode) override {
    if (!mode) return DXGI_ERROR_INVALID_CALL;
    if (!mode->Width || !mode->Height) return S_OK; // "keep the current size"
    target_w_ = mode->Width;
    target_h_ = mode->Height;
    if (fullscreen_) return enter_fullscreen(target_w_, target_h_);
    // Windowed: the window's client area becomes that size.
    RECT r = {0, 0, (LONG)target_w_, (LONG)target_h_};
    AdjustWindowRectEx(&r, GetWindowLongW(hwnd_, GWL_STYLE), FALSE, GetWindowLongW(hwnd_, GWL_EXSTYLE));
    SetWindowPos(hwnd_, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput **output) override {
    if (!output) return E_POINTER;
    *output = nullptr;
    IDXGIFactory *fac = nullptr;
    if (FAILED(GetParent(__uuidof(IDXGIFactory), (void **)&fac)) || !fac) return DXGI_ERROR_UNSUPPORTED;
    IDXGIAdapter *ad = nullptr;
    HRESULT hr = fac->EnumAdapters(0, &ad);
    fac->Release();
    if (FAILED(hr) || !ad) return DXGI_ERROR_UNSUPPORTED;
    // GAP-D-08: match the monitor actually containing hwnd_ instead of always returning output 0.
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
    if (n < 1 || n > 16) return DXGI_ERROR_INVALID_CALL;
    max_latency_ = n;
    latency_explicit_ = true;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT *n) override {
    if (!n) return E_POINTER;
    *n = max_latency_;
    return S_OK;
  }
  // Signalled after every Present. CAMetalLayer's nextDrawable already limits frames in flight.
  HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override {
    HANDLE h = nullptr;
    if (latency_event_) DuplicateHandle(GetCurrentProcess(), latency_event_, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS);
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
    d3dmtl_swapchain_resize a = {handle_, 0, 0, layer_format(desc_.Format, cs), (uint32_t)cs + 1};
    if (backend_call(D3DMTL_CALL_SWAPCHAIN_RESIZE, &a) != D3DMTL_OK) return E_FAIL;
    color_space_ = cs;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE type, UINT size, void *meta) override {
    if (type == DXGI_HDR_METADATA_TYPE_HDR10 && meta && size >= sizeof(DXGI_HDR_METADATA_HDR10)) {
      const auto *m = reinterpret_cast<const DXGI_HDR_METADATA_HDR10 *>(meta);
      // DXGI HDR10 MaxMasteringLuminance is in 1 nit units (some games pass 0.0001 nit units > 10000).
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
  // Switch the display to w x h (if it is not already) and make the window cover it.
  HRESULT enter_fullscreen(UINT w, UINT h) {
    DEVMODEW cur = {};
    cur.dmSize = sizeof(cur);
    EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &cur);
    // D3D12MTL_UPSCALE (-dxm-upscale): no display mode change; the window covers the desktop mode and the back end
    // upscales the smaller back buffer to it with MetalFX.
    static const bool upscale = getenv("D3D12MTL_UPSCALE") && atoi(getenv("D3D12MTL_UPSCALE")) > 0;
    if (upscale && (cur.dmPelsWidth != w || cur.dmPelsHeight != h)) {
      D3D12MTL_ERR("fullscreen: %ux%u upscaled to the desktop mode %lux%lu (D3D12MTL_UPSCALE)", w, h, cur.dmPelsWidth, cur.dmPelsHeight);
      w = cur.dmPelsWidth;
      h = cur.dmPelsHeight;
    }
    if (cur.dmPelsWidth != w || cur.dmPelsHeight != h) {
      DEVMODEW dm = {};
      dm.dmSize = sizeof(dm);
      dm.dmPelsWidth = w;
      dm.dmPelsHeight = h;
      dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
      LONG r = ChangeDisplaySettingsExW(nullptr, &dm, nullptr, CDS_FULLSCREEN, nullptr);
      if (r != DISP_CHANGE_SUCCESSFUL) {
        // No such display mode: stay at the desktop mode; the window still covers the screen and
        // macOS scales the picture (borderless).
        D3D12MTL_ERR("fullscreen: display mode %ux%u not available (%ld); borderless at %lux%lu instead", w, h, r,
                     cur.dmPelsWidth, cur.dmPelsHeight);
        w = cur.dmPelsWidth;
        h = cur.dmPelsHeight;
      } else {
        mode_changed_ = true;
        D3D12MTL_ERR("fullscreen: display mode %ux%u (desktop was %lux%lu)", w, h, cur.dmPelsWidth, cur.dmPelsHeight);
      }
    }
    if (!fullscreen_) {
      saved_style_ = GetWindowLongW(hwnd_, GWL_STYLE);
      saved_exstyle_ = GetWindowLongW(hwnd_, GWL_EXSTYLE);
      GetWindowRect(hwnd_, &saved_rect_);
    }
    SetWindowLongW(hwnd_, GWL_STYLE, (saved_style_ & ~(WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX)) | WS_POPUP);
    SetWindowLongW(hwnd_, GWL_EXSTYLE, saved_exstyle_ & ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_DLGMODALFRAME));
    SetWindowPos(hwnd_, HWND_TOP, 0, 0, w, h, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    fullscreen_ = true;
    return S_OK;
  }

  void leave_fullscreen() {
    if (mode_changed_) {
      ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr); // back to the registry (desktop) mode
      mode_changed_ = false;
      D3D12MTL_ERR("fullscreen: desktop display mode restored");
    }
    if (fullscreen_ && IsWindow(hwnd_)) {
      SetWindowLongW(hwnd_, GWL_STYLE, saved_style_);
      SetWindowLongW(hwnd_, GWL_EXSTYLE, saved_exstyle_);
      SetWindowPos(hwnd_, HWND_NOTOPMOST, saved_rect_.left, saved_rect_.top, saved_rect_.right - saved_rect_.left,
                   saved_rect_.bottom - saved_rect_.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    }
    fullscreen_ = false;
  }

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
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = desc_.Format;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    for (UINT i = 0; i < desc_.BufferCount; i++) {
      D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
      heap.CreationNodeMask = (i < creation_node_masks_.size() && creation_node_masks_[i]) ? creation_node_masks_[i] : 1;
      heap.VisibleNodeMask = 1;
      Resource *r = nullptr;
      HRESULT hr = create_object<Resource>(__uuidof(ID3D12Resource), (void **)&r, queue_->device(), heap,
                                           D3D12_HEAP_FLAG_NONE, rd);
      if (FAILED(hr)) return hr;
      buffers_.push_back(r);
    }
    return S_OK;
  }

  void release_buffers() {
    if (!buffers_.empty()) {
      // The GPU may still read the last presented buffer: drain all queues first.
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
    for (Resource *r : buffers_) r->Release();
    buffers_.clear();
  }

  CommandQueue *queue_;
  HWND hwnd_;
  DXGI_SWAP_CHAIN_DESC1 desc_;
  d3dmtl_handle handle_ = 0;
  std::vector<Resource *> buffers_;
  std::vector<CommandQueue *> present_queues_;
  std::vector<UINT> creation_node_masks_;
  DXGI_MODE_ROTATION rotation_ = DXGI_MODE_ROTATION_IDENTITY;
  UINT source_w_ = 0, source_h_ = 0;
  DXGI_RGBA bg_color_ = {};
  UINT index_ = 0;
  UINT present_count_ = 0;
  int applied_output_cs_ = -1; // the g_output_color_space value last applied
  UINT max_latency_ = 3;
  bool latency_explicit_ = false;
  HANDLE latency_event_ = nullptr;
  bool fullscreen_ = false, mode_changed_ = false, hotkey_down_ = false;
  DXGI_COLOR_SPACE_TYPE color_space_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
  UINT target_w_ = 0, target_h_ = 0;
  LONG saved_style_ = 0, saved_exstyle_ = 0;
  RECT saved_rect_ = {};
};

} // namespace
} // namespace d3d12mtl

#include "../wine/x64_bridge.hpp"

using namespace d3d12mtl;

extern "C" HRESULT WINAPI d3d12mtl_create_swapchain(IUnknown *queue, IDXGIFactory *factory, HWND hwnd,
                                                    const DXGI_SWAP_CHAIN_DESC1 *desc, IDXGISwapChain1 **out) {
  D3D12MTL_X64_FWD(d3d12mtl_create_swapchain, queue, factory, hwnd, desc, out);
  if (!out || !desc || !queue) return DXGI_ERROR_INVALID_CALL;
  *out = nullptr;
  CommandQueue *q = nullptr;
  if (FAILED(queue->QueryInterface(kCommandQueueIID, (void **)&q))) {
    D3D12MTL_ERR("CreateSwapChain: the device is not a d3d12mtl command queue");
    return DXGI_ERROR_UNSUPPORTED;
  }
  auto *sc = new SwapChain(q, hwnd, *desc);
  q->Release();
  HRESULT hr = sc->init();
  if (FAILED(hr)) { sc->Release(); return hr; }
  sc->set_parent(factory);
  *out = sc;
  return S_OK;
}

// For vendor libraries (our amd_ags_x64.dll): the colour space the display is switched to, as a driver-side HDR
// switch does on Windows; every swap chain takes it at its next Present.
extern "C" void WINAPI d3d12mtl_set_output_color_space(int cs) {
  D3D12MTL_X64_FWD(d3d12mtl_set_output_color_space, cs);
  D3D12MTL_LOG("output colour space %d (from a vendor library)", cs);
  g_output_color_space.store(cs, std::memory_order_relaxed);
}

// GAP-D-01: real PE -> Unix latency bridge for NVAPI Reflex (SetEnvironmentVariableA never reaches Unix getenv).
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
