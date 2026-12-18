#include "dxgi_dxmt_swapchain.hpp"
#include "dxgi_buffers.hpp"
#include "dxgi_dxmt_bridge.hpp"
#include "dxgi_fullscreen.hpp"

#include <d3d11.h>
#include <d3d10.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace d3d12mtl {

namespace {

float fp16_to_f32(uint16_t h) {
  uint32_t s = (uint32_t)(h & 0x8000u) << 16;
  uint32_t e = (h >> 10) & 0x1fu;
  uint32_t m = h & 0x3ffu;
  uint32_t out = 0;
  if (e == 0) {
    if (m == 0) out = s;
    else {
      e = 127 - 14;
      while ((m & 0x400u) == 0) { m <<= 1; e--; }
      m &= 0x3ffu;
      out = s | (e << 23) | (m << 13);
    }
  } else if (e == 31) {
    out = s | 0x7f800000u | (m << 13);
  } else {
    out = s | ((e + (127 - 15)) << 23) | (m << 13);
  }
  float f = 0.0f;
  memcpy(&f, &out, 4);
  return f;
}

double encode_srgb(double v) {
  if (v <= 0.0031308) return v * 12.92;
  return 1.055 * std::pow(v, 1.0 / 2.4) - 0.055;
}

uint8_t to_u8(double v) {
  if (std::isnan(v)) return 0;
  int i = (int)std::lround(std::clamp(v, 0.0, 1.0) * 255.0);
  return (uint8_t)std::clamp(i, 0, 255);
}

UINT texel_bpp(DXGI_FORMAT f) {
  return f == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8u : 4u;
}

void read_texel(const uint8_t *buf, UINT pitch, DXGI_FORMAT fmt, UINT x, UINT y, double out[3]) {
  const uint8_t *row = buf + (size_t)y * pitch;
  switch (fmt) {
  case DXGI_FORMAT_B8G8R8A8_UNORM:
  case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
  case DXGI_FORMAT_B8G8R8X8_UNORM:
  case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: {
    const uint8_t *p = row + (size_t)x * 4;
    out[0] = p[2] / 255.0;
    out[1] = p[1] / 255.0;
    out[2] = p[0] / 255.0;
    break;
  }
  case DXGI_FORMAT_R10G10B10A2_UNORM: {
    uint32_t v = 0;
    memcpy(&v, row + (size_t)x * 4, 4);
    out[0] = (v & 0x3ffu) / 1023.0;
    out[1] = ((v >> 10) & 0x3ffu) / 1023.0;
    out[2] = ((v >> 20) & 0x3ffu) / 1023.0;
    break;
  }
  case DXGI_FORMAT_R16G16B16A16_FLOAT: {
    uint16_t h[4] = {};
    memcpy(h, row + (size_t)x * 8, 8);
    auto cv = [](uint16_t bits) -> double {
      float f = fp16_to_f32(bits);
      return std::isnan(f) ? 0.0 : std::clamp<double>(f, 0.0, 1.0);
    };
    out[0] = cv(h[0]);
    out[1] = cv(h[1]);
    out[2] = cv(h[2]);
    break;
  }
  default: {
    const uint8_t *p = row + (size_t)x * 4;
    out[0] = p[0] / 255.0;
    out[1] = p[1] / 255.0;
    out[2] = p[2] / 255.0;
    break;
  }
  }
}

class NoGdiSurface1 final : public IDXGISurface1 {
public:
  explicit NoGdiSurface1(IDXGISurface1 *inner) : inner_(inner) {}
  ~NoGdiSurface1() {
    if (inner_) inner_->Release();
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIDeviceSubObject) ||
        riid == __uuidof(IDXGISurface) || riid == __uuidof(IDXGISurface1)) {
      AddRef();
      *ppv = static_cast<IDXGISurface1 *>(this);
      return S_OK;
    }
    return inner_->QueryInterface(riid, ppv);
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)refs_.fetch_add(1, std::memory_order_relaxed) + 1; }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG r = (ULONG)refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (r == 0) delete this;
    return r;
  }
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID n, UINT s, const void *d) override { return inner_->SetPrivateData(n, s, d); }
  HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID n, const IUnknown *p) override { return inner_->SetPrivateDataInterface(n, p); }
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID n, UINT *s, void *d) override { return inner_->GetPrivateData(n, s, d); }
  HRESULT STDMETHODCALLTYPE GetParent(REFIID r, void **p) override { return inner_->GetParent(r, p); }
  HRESULT STDMETHODCALLTYPE GetDevice(REFIID r, void **d) override { return inner_->GetDevice(r, d); }
  HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SURFACE_DESC *d) override { return inner_->GetDesc(d); }
  HRESULT STDMETHODCALLTYPE Map(DXGI_MAPPED_RECT *r, UINT f) override { return inner_->Map(r, f); }
  HRESULT STDMETHODCALLTYPE Unmap() override { return inner_->Unmap(); }
  HRESULT STDMETHODCALLTYPE GetDC(WINBOOL, HDC *phdc) override {
    if (phdc) *phdc = nullptr;
    return DXGI_ERROR_INVALID_CALL;
  }
  HRESULT STDMETHODCALLTYPE ReleaseDC(RECT *) override { return DXGI_ERROR_INVALID_CALL; }

private:
  std::atomic<ULONG> refs_{1};
  IDXGISurface1 *inner_ = nullptr;
};

class DxmtSwapChain final
    : public ComObject<DxgiObjectBase<Stub_IDXGISwapChain4<IDXGISwapChain4>>, IDXGISwapChain4, IDXGISwapChain3,
                       IDXGISwapChain2, IDXGISwapChain1, IDXGISwapChain, IDXGIDeviceSubObject, IDXGIObject> {
public:
  DxmtSwapChain(IDXGISwapChain *inner, IUnknown *device, IDXGIFactory *factory, HWND hwnd, HWND dummy_hwnd,
                const DXGI_SWAP_CHAIN_DESC1 &desc, bool composition, bool hwnd_owned,
                const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fs_desc, IDXGIOutput *restrict_output)
      : inner_(inner), device_(device), hwnd_(hwnd), dummy_hwnd_(dummy_hwnd), desc_(desc),
        composition_(composition), hwnd_owned_(hwnd_owned), max_dim_(query_device_max_dim(device)) {
    if (inner_) {
      inner_->QueryInterface(__uuidof(IDXGISwapChain1), (void **)&inner1_);
      inner_->QueryInterface(__uuidof(IDXGISwapChain2), (void **)&inner2_);
      inner_->QueryInterface(__uuidof(IDXGISwapChain3), (void **)&inner3_);
      inner_->QueryInterface(__uuidof(IDXGISwapChain4), (void **)&inner4_);
      if (!desc_.Width || !desc_.Height) sync_desc_from_inner(!desc_.Width, !desc_.Height);
    }
    if (device_) device_->AddRef();
    set_parent(factory);
    source_w_ = desc_.Width;
    source_h_ = desc_.Height;
    color_space_ = desc_.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                                                                  : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    fs_.init(hwnd_, composition_, fs_desc);
    if (desc_.Stereo) create_stereo_tex();
    buffer_tracker_.snapshot(inner_, desc_);
    if (fs_desc && !fs_desc->Windowed && !composition_) {
      if (FullscreenController::defer_initial_fullscreen_enabled()) {
        fs_.defer_initial_fullscreen(restrict_output);
      } else {
        fs_.set_fullscreen_state(TRUE, restrict_output, factory, desc_.Width, desc_.Height, desc_.Flags);
      }
    }
  }

  ~DxmtSwapChain() override {
    fs_.shutdown();
    {
      std::lock_guard<std::mutex> lk(cached_output_mu_);
      if (cached_output_) { cached_output_->Release(); cached_output_ = nullptr; }
    }
    if (stereo_tex_) { stereo_tex_->Release(); stereo_tex_ = nullptr; }
    if (inner4_) inner4_->Release();
    if (inner3_) inner3_->Release();
    if (inner2_) inner2_->Release();
    if (inner1_) inner1_->Release();
    if (inner_) inner_->Release();
    if (device_) device_->Release();
    if (hwnd_owned_) flip_hwnd_release(hwnd_);
    if (dummy_hwnd_) DestroyWindow(dummy_hwnd_);
  }

  HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void **dev) override {
    return inner_ ? inner_->GetDevice(riid, dev) : DXGI_ERROR_INVALID_CALL;
  }

  HRESULT STDMETHODCALLTYPE Present(UINT sync_interval, UINT flags) override {
    return present_impl(sync_interval, flags, nullptr, false);
  }

  HRESULT STDMETHODCALLTYPE Present1(UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS *params) override {
    if (params) {
      if (params->DirtyRectsCount > 0 && !params->pDirtyRects) return DXGI_ERROR_INVALID_CALL;
      if (params->pScrollOffset && !params->pScrollRect) return DXGI_ERROR_INVALID_CALL;
    }
    return present_impl(sync_interval, flags, params, true);
  }

  HRESULT STDMETHODCALLTYPE GetBuffer(UINT idx, REFIID riid, void **surface) override {
    if (!inner_) return DXGI_ERROR_INVALID_CALL;
    if (!surface) return E_POINTER;
    if (!validate_get_buffer_index(desc_, idx)) {
      *surface = nullptr;
      return DXGI_ERROR_INVALID_CALL;
    }
    if (desc_.Stereo && idx == 0 && stereo_tex_) {
      HRESULT hr = stereo_tex_->QueryInterface(riid, surface);
      if (SUCCEEDED(hr) && *surface && !(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE) &&
          riid == __uuidof(IDXGISurface1)) {
        *surface = new NoGdiSurface1(static_cast<IDXGISurface1 *>(*surface));
      }
      return hr;
    }
    HRESULT hr = inner_->GetBuffer(idx, riid, surface);
    if (SUCCEEDED(hr) && *surface && !(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE) &&
        riid == __uuidof(IDXGISurface1)) {
      *surface = new NoGdiSurface1(static_cast<IDXGISurface1 *>(*surface));
    }
    return hr;
  }

  HRESULT STDMETHODCALLTYPE SetFullscreenState(WINBOOL fullscreen, IDXGIOutput *target) override {
    IDXGIFactory *fac = nullptr;
    GetParent(__uuidof(IDXGIFactory), (void **)&fac);
    HRESULT hr = fs_.set_fullscreen_state(fullscreen, target, fac, desc_.Width, desc_.Height, desc_.Flags);
    if (fac) fac->Release();
    return hr;
  }

  HRESULT STDMETHODCALLTYPE GetFullscreenState(WINBOOL *fullscreen, IDXGIOutput **target) override {
    return fs_.get_fullscreen_state(fullscreen, target);
  }

  HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC *d) override {
    if (!d) return E_POINTER;
    if (!inner_) return DXGI_ERROR_INVALID_CALL;
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC fsd = fs_.fullscreen_desc();
    d->BufferDesc.Width = desc_.Width;
    d->BufferDesc.Height = desc_.Height;
    d->BufferDesc.RefreshRate = fsd.RefreshRate;
    d->BufferDesc.Format = desc_.Format;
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

  HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) override {
    return resize_buffers_impl(count, width, height, format, flags, false, nullptr, nullptr);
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
    HMONITOR fs_mon = fs_.fullscreen_monitor();
    HMONITOR want = fs_mon ? fs_mon : current_monitor();
    {
      std::lock_guard<std::mutex> lk(cached_output_mu_);
      if (cached_output_ && want == cached_output_mon_) {
        cached_output_->AddRef();
        *output = cached_output_;
        return S_OK;
      }
    }
    IDXGIFactory *fac = nullptr;
    if (FAILED(GetParent(__uuidof(IDXGIFactory), (void **)&fac)) || !fac) return DXGI_ERROR_UNSUPPORTED;
    IDXGIAdapter *ad = nullptr;
    HRESULT hr = fac->EnumAdapters(0, &ad);
    fac->Release();
    if (FAILED(hr) || !ad) return DXGI_ERROR_UNSUPPORTED;
    IDXGIOutput *resolved = nullptr;
    if (want) {
      for (UINT i = 0;; i++) {
        IDXGIOutput *cand = nullptr;
        if (FAILED(ad->EnumOutputs(i, &cand)) || !cand) break;
        DXGI_OUTPUT_DESC od = {};
        if (SUCCEEDED(cand->GetDesc(&od)) && od.Monitor == want) {
          resolved = cand;
          break;
        }
        cand->Release();
      }
    }
    if (!resolved) hr = ad->EnumOutputs(0, &resolved);
    else hr = S_OK;
    ad->Release();
    if (FAILED(hr) || !resolved) return FAILED(hr) ? hr : DXGI_ERROR_NOT_FOUND;
    {
      std::lock_guard<std::mutex> lk(cached_output_mu_);
      if (cached_output_) cached_output_->Release();
      cached_output_ = resolved;
      cached_output_mon_ = want;
      cached_output_->AddRef();
      *output = cached_output_;
    }
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS *stats) override {
    if (!inner_) return DXGI_ERROR_INVALID_CALL;
    if (!is_flip_effect(desc_.SwapEffect) && !fs_.is_fullscreen()) return DXGI_ERROR_UNSUPPORTED;
    HRESULT hr = inner_->GetFrameStatistics(stats);
    if (SUCCEEDED(hr) && stats) {
      if (stats->SyncQPCTime.QuadPart <= 0) QueryPerformanceCounter(&stats->SyncQPCTime);
      stats->SyncGPUTime.QuadPart = 0;
      if (stats->PresentRefreshCount > stats->SyncRefreshCount) stats->SyncRefreshCount = stats->PresentRefreshCount;
    }
    return hr;
  }

  HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT *n) override {
    if (!n) return E_POINTER;
    *n = present_count_;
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
    if (inner1_) inner1_->SetBackgroundColor(c);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA *c) override {
    if (!c) return E_INVALIDARG;
    *c = bg_color_;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION r) override {
    if (!is_flip_effect(desc_.SwapEffect)) return DXGI_ERROR_INVALID_CALL;
    if (r < DXGI_MODE_ROTATION_IDENTITY || r > DXGI_MODE_ROTATION_ROTATE270) return DXGI_ERROR_INVALID_CALL;
    rotation_ = r;
    if (inner1_) inner1_->SetRotation(r);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION *r) override {
    if (!r) return DXGI_ERROR_INVALID_CALL;
    *r = rotation_;
    return S_OK;
  }

  WINBOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return FALSE; }

  HRESULT STDMETHODCALLTYPE SetSourceSize(UINT w, UINT h) override {
    if (!w || !h || w > desc_.Width || h > desc_.Height) return E_INVALIDARG;
    source_w_ = w;
    source_h_ = h;
    if (inner2_) inner2_->SetSourceSize(w, h);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetSourceSize(UINT *w, UINT *h) override {
    if (!w || !h) return E_INVALIDARG;
    *w = source_w_ ? source_w_ : desc_.Width;
    *h = source_h_ ? source_h_ : desc_.Height;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT n) override {
    if (!(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)) return DXGI_ERROR_INVALID_CALL;
    if (n < 1 || n > 16) return DXGI_ERROR_INVALID_CALL;
    return inner2_ ? inner2_->SetMaximumFrameLatency(n) : DXGI_ERROR_INVALID_CALL;
  }

  HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT *n) override {
    if (!(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)) return DXGI_ERROR_INVALID_CALL;
    if (!n) return E_POINTER;
    return inner2_ ? inner2_->GetMaximumFrameLatency(n) : DXGI_ERROR_INVALID_CALL;
  }

  HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override {
    if (!(desc_.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)) return nullptr;
    return inner2_ ? inner2_->GetFrameLatencyWaitableObject() : nullptr;
  }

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

  UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override {
    return inner3_ ? inner3_->GetCurrentBackBufferIndex() : 0;
  }

  HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE cs, UINT *support) override {
    if (!support) return E_POINTER;
    if (cs == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ||
        (cs == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 && desc_.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)) {
      *support = DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT;
      return S_OK;
    }
    if (inner3_) return inner3_->CheckColorSpaceSupport(cs, support);
    *support = 0;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE cs) override {
    UINT sup = 0;
    CheckColorSpaceSupport(cs, &sup);
    if (!(sup & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)) return E_INVALIDARG;
    if (inner3_) inner3_->SetColorSpace1(cs);
    color_space_ = cs;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags,
                                           const UINT *node_masks, IUnknown *const *present_queues) override {
    return resize_buffers_impl(count, width, height, format, flags, true, node_masks, present_queues);
  }

  HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE type, UINT size, void *meta) override {
    if (inner4_) return inner4_->SetHDRMetaData(type, size, meta);
    return S_OK;
  }

private:
  HMONITOR current_monitor() const {
    return hwnd_ ? MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST) : nullptr;
  }

  void sync_desc_from_inner(bool update_w, bool update_h) {
    if (inner1_) {
      DXGI_SWAP_CHAIN_DESC1 d1 = {};
      if (SUCCEEDED(inner1_->GetDesc1(&d1))) {
        if (update_w) desc_.Width = d1.Width;
        if (update_h) desc_.Height = d1.Height;
      }
    } else if (inner_) {
      DXGI_SWAP_CHAIN_DESC d0 = {};
      if (SUCCEEDED(inner_->GetDesc(&d0))) {
        if (update_w) desc_.Width = d0.BufferDesc.Width;
        if (update_h) desc_.Height = d0.BufferDesc.Height;
      }
    }
  }

  HRESULT resize_buffers_impl(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, bool v1,
                              const UINT *node_masks, IUnknown *const *present_queues) {
    if (!inner_ || (v1 && !inner3_)) return DXGI_ERROR_INVALID_CALL;
    HRESULT hr = validate_swapchain_resize_args(device_, desc_, composition_, max_dim_, count, width, height, format, flags);
    if (FAILED(hr)) return hr;
    if (v1) {
      hr = validate_resize_buffers1_arrays(device_, desc_, count, node_masks, present_queues);
      if (FAILED(hr)) return hr;
    }
    if (buffer_tracker_.has_outstanding_refs(inner_, stereo_tex_)) return DXGI_ERROR_INVALID_CALL;

    hr = v1 ? inner3_->ResizeBuffers1(count, width, height, format, flags, node_masks, present_queues)
            : inner_->ResizeBuffers(count, width, height, format, flags);
    if (FAILED(hr)) return hr;
    if (count) desc_.BufferCount = count;
    if (format != DXGI_FORMAT_UNKNOWN) desc_.Format = format;
    desc_.Flags = flags;
    if (width) desc_.Width = width;
    if (height) desc_.Height = height;
    if (!width || !height) sync_desc_from_inner(!width, !height);
    source_w_ = desc_.Width;
    source_h_ = desc_.Height;
    ret_w_ = ret_h_ = 0;
    ret_eye_[0].clear();
    ret_eye_[1].clear();
    if (desc_.Stereo) create_stereo_tex();
    buffer_tracker_.snapshot(inner_, desc_);
    return S_OK;
  }

  void create_stereo_tex() {
    if (stereo_tex_) { stereo_tex_->Release(); stereo_tex_ = nullptr; }
    if (!device_ || !desc_.Stereo || !desc_.Width || !desc_.Height) return;
    UINT binds = D3D11_BIND_RENDER_TARGET;
    if (desc_.BufferUsage & DXGI_USAGE_SHADER_INPUT) binds |= D3D11_BIND_SHADER_RESOURCE;
    if (desc_.BufferUsage & DXGI_USAGE_UNORDERED_ACCESS) binds |= D3D11_BIND_UNORDERED_ACCESS;
    ID3D11Device *d11 = nullptr;
    if (SUCCEEDED(device_->QueryInterface(__uuidof(ID3D11Device), (void **)&d11)) && d11) {
      D3D11_TEXTURE2D_DESC td = {};
      td.Width = desc_.Width;
      td.Height = desc_.Height;
      td.MipLevels = 1;
      td.ArraySize = 2;
      td.Format = desc_.Format;
      td.SampleDesc = {1, 0};
      td.Usage = D3D11_USAGE_DEFAULT;
      td.BindFlags = binds;
      ID3D11Texture2D *tex = nullptr;
      if (SUCCEEDED(d11->CreateTexture2D(&td, nullptr, &tex)) && tex) stereo_tex_ = tex;
      d11->Release();
      return;
    }
    ID3D10Device *d10 = nullptr;
    if (SUCCEEDED(device_->QueryInterface(__uuidof(ID3D10Device), (void **)&d10)) && d10) {
      D3D10_TEXTURE2D_DESC td = {};
      td.Width = desc_.Width;
      td.Height = desc_.Height;
      td.MipLevels = 1;
      td.ArraySize = 2;
      td.Format = desc_.Format;
      td.SampleDesc = {1, 0};
      td.Usage = D3D10_USAGE_DEFAULT;
      td.BindFlags = binds & (D3D10_BIND_RENDER_TARGET | D3D10_BIND_SHADER_RESOURCE);
      ID3D10Texture2D *tex = nullptr;
      if (SUCCEEDED(d10->CreateTexture2D(&td, nullptr, &tex)) && tex) stereo_tex_ = tex;
      d10->Release();
    }
  }

  bool readback_backbuffer(UINT eye, std::vector<uint8_t> &raw, UINT &out_pitch, UINT &out_w, UINT &out_h,
                           DXGI_FORMAT &out_fmt) {
    if (!inner_ || !device_) return false;
    ID3D11Device *d11 = nullptr;
    if (SUCCEEDED(device_->QueryInterface(__uuidof(ID3D11Device), (void **)&d11)) && d11) {
      ID3D11Texture2D *back = nullptr;
      HRESULT ghr = (desc_.Stereo && stereo_tex_)
                        ? stereo_tex_->QueryInterface(__uuidof(ID3D11Texture2D), (void **)&back)
                        : inner_->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back);
      if (FAILED(ghr) || !back) {
        d11->Release();
        return false;
      }
      D3D11_TEXTURE2D_DESC td = {};
      back->GetDesc(&td);
      if (eye >= td.ArraySize) {
        back->Release();
        d11->Release();
        return false;
      }
      D3D11_TEXTURE2D_DESC sd = td;
      sd.ArraySize = 1;
      sd.MipLevels = 1;
      sd.SampleDesc = {1, 0};
      sd.Usage = D3D11_USAGE_STAGING;
      sd.BindFlags = 0;
      sd.MiscFlags = 0;
      sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      ID3D11Texture2D *staging = nullptr;
      HRESULT hr = d11->CreateTexture2D(&sd, nullptr, &staging);
      ID3D11DeviceContext *ctx = nullptr;
      d11->GetImmediateContext(&ctx);
      bool ok = false;
      if (SUCCEEDED(hr) && staging && ctx) {
        if (td.SampleDesc.Count > 1) {
          D3D11_TEXTURE2D_DESC rd = sd;
          rd.Usage = D3D11_USAGE_DEFAULT;
          rd.CPUAccessFlags = 0;
          ID3D11Texture2D *resolved = nullptr;
          if (SUCCEEDED(d11->CreateTexture2D(&rd, nullptr, &resolved)) && resolved) {
            ctx->ResolveSubresource(resolved, 0, back, eye, td.Format);
            ctx->CopyResource(staging, resolved);
            resolved->Release();
          }
        } else {
          ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, back, eye, nullptr);
        }
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData) {
          const UINT bpp = texel_bpp(td.Format);
          out_w = td.Width;
          out_h = td.Height;
          out_fmt = td.Format;
          out_pitch = td.Width * bpp;
          raw.resize((size_t)out_pitch * td.Height);
          for (UINT y = 0; y < td.Height; y++)
            memcpy(raw.data() + (size_t)y * out_pitch, (const uint8_t *)mapped.pData + (size_t)y * mapped.RowPitch, out_pitch);
          ctx->Unmap(staging, 0);
          ok = true;
        }
      }
      if (ctx) ctx->Release();
      if (staging) staging->Release();
      back->Release();
      d11->Release();
      return ok;
    }

    ID3D10Device *d10 = nullptr;
    if (SUCCEEDED(device_->QueryInterface(__uuidof(ID3D10Device), (void **)&d10)) && d10) {
      ID3D10Texture2D *back = nullptr;
      HRESULT ghr = (desc_.Stereo && stereo_tex_)
                        ? stereo_tex_->QueryInterface(__uuidof(ID3D10Texture2D), (void **)&back)
                        : inner_->GetBuffer(0, __uuidof(ID3D10Texture2D), (void **)&back);
      if (FAILED(ghr) || !back) {
        d10->Release();
        return false;
      }
      D3D10_TEXTURE2D_DESC td = {};
      back->GetDesc(&td);
      if (eye >= td.ArraySize) {
        back->Release();
        d10->Release();
        return false;
      }
      D3D10_TEXTURE2D_DESC sd = td;
      sd.ArraySize = 1;
      sd.MipLevels = 1;
      sd.SampleDesc = {1, 0};
      sd.Usage = D3D10_USAGE_STAGING;
      sd.BindFlags = 0;
      sd.MiscFlags = 0;
      sd.CPUAccessFlags = D3D10_CPU_ACCESS_READ;
      ID3D10Texture2D *staging = nullptr;
      bool ok = false;
      if (SUCCEEDED(d10->CreateTexture2D(&sd, nullptr, &staging)) && staging) {
        if (td.SampleDesc.Count > 1) {
          D3D10_TEXTURE2D_DESC rd = sd;
          rd.Usage = D3D10_USAGE_DEFAULT;
          rd.CPUAccessFlags = 0;
          ID3D10Texture2D *resolved = nullptr;
          if (SUCCEEDED(d10->CreateTexture2D(&rd, nullptr, &resolved)) && resolved) {
            d10->ResolveSubresource(resolved, 0, back, eye, td.Format);
            d10->CopyResource(staging, resolved);
            resolved->Release();
          }
        } else {
          d10->CopySubresourceRegion(staging, 0, 0, 0, 0, back, eye, nullptr);
        }
        D3D10_MAPPED_TEXTURE2D mapped = {};
        if (SUCCEEDED(staging->Map(0, D3D10_MAP_READ, 0, &mapped)) && mapped.pData) {
          const UINT bpp = texel_bpp(td.Format);
          out_w = td.Width;
          out_h = td.Height;
          out_fmt = td.Format;
          out_pitch = td.Width * bpp;
          raw.resize((size_t)out_pitch * td.Height);
          for (UINT y = 0; y < td.Height; y++)
            memcpy(raw.data() + (size_t)y * out_pitch, (const uint8_t *)mapped.pData + (size_t)y * mapped.RowPitch, out_pitch);
          staging->Unmap(0);
          ok = true;
        }
        staging->Release();
      }
      back->Release();
      d10->Release();
      return ok;
    }
    return false;
  }

  void blit_to_gdi(UINT flags, const DXGI_PRESENT_PARAMETERS *params) {
    if (!hwnd_ || !IsWindow(hwnd_)) return;
    RECT rc = {};
    if (!GetClientRect(hwnd_, &rc)) return;
    const UINT cw = (UINT)std::max<LONG>(0, rc.right - rc.left);
    const UINT ch = (UINT)std::max<LONG>(0, rc.bottom - rc.top);
    if (!cw || !ch) return;

    const UINT eyes = desc_.Stereo ? 2u : 1u;
    std::vector<uint8_t> raw[2];
    UINT pitch = 0, tw = 0, th = 0;
    DXGI_FORMAT fmt = desc_.Format;
    UINT got_eyes = 0;
    for (UINT e = 0; e < eyes; e++) {
      if (!readback_backbuffer(e, raw[e], pitch, tw, th, fmt)) break;
      got_eyes++;
    }
    if (!got_eyes || !tw || !th) return;

    const bool linear_to_srgb = (color_space_ == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
    const bool has_scroll = params && params->pScrollRect && params->pScrollOffset;
    const bool has_dirty = params && params->DirtyRectsCount > 0 && params->pDirtyRects;
    const bool partial = has_scroll || has_dirty;

    if (ret_w_ != tw || ret_h_ != th) {
      ret_w_ = tw;
      ret_h_ = th;
      ret_eye_[0].clear();
      ret_eye_[1].clear();
    }

    for (UINT e = 0; e < got_eyes; e++) {
      std::vector<uint8_t> curr((size_t)tw * th * 4);
      for (UINT y = 0; y < th; y++) {
        uint8_t *row_out = curr.data() + (size_t)y * tw * 4;
        for (UINT x = 0; x < tw; x++) {
          double rgb[3];
          read_texel(raw[e].data(), pitch, fmt, x, y, rgb);
          if (linear_to_srgb) {
            rgb[0] = encode_srgb(rgb[0]);
            rgb[1] = encode_srgb(rgb[1]);
            rgb[2] = encode_srgb(rgb[2]);
          }
          uint8_t *px = row_out + (size_t)x * 4;
          px[0] = to_u8(rgb[2]);
          px[1] = to_u8(rgb[1]);
          px[2] = to_u8(rgb[0]);
          px[3] = 255;
        }
      }
      if (partial && ret_eye_[e].size() == curr.size()) {
        std::vector<uint8_t> next = ret_eye_[e];
        if (has_scroll) {
          const RECT &sr = *params->pScrollRect;
          const POINT &so = *params->pScrollOffset;
          LONG y0 = std::max<LONG>(0, sr.top);
          LONG y1 = std::min<LONG>((LONG)th, sr.bottom);
          LONG x0 = std::max<LONG>(0, sr.left);
          LONG x1 = std::min<LONG>((LONG)tw, sr.right);
          for (LONG y = y0; y < y1; y++) {
            LONG sy = y - so.y;
            if (sy < 0 || sy >= (LONG)th) continue;
            for (LONG x = x0; x < x1; x++) {
              LONG sx = x - so.x;
              if (sx < 0 || sx >= (LONG)tw) continue;
              memcpy(&next[((size_t)y * tw + (size_t)x) * 4], &ret_eye_[e][((size_t)sy * tw + (size_t)sx) * 4], 4);
            }
          }
        }
        if (has_dirty) {
          for (UINT i = 0; i < params->DirtyRectsCount; i++) {
            const RECT &r = params->pDirtyRects[i];
            LONG y0 = std::max<LONG>(0, r.top);
            LONG y1 = std::min<LONG>((LONG)th, r.bottom);
            LONG x0 = std::max<LONG>(0, r.left);
            LONG x1 = std::min<LONG>((LONG)tw, r.right);
            for (LONG y = y0; y < y1; y++)
              for (LONG x = x0; x < x1; x++)
                memcpy(&next[((size_t)y * tw + (size_t)x) * 4], &curr[((size_t)y * tw + (size_t)x) * 4], 4);
          }
        }
        ret_eye_[e] = std::move(next);
      } else {
        ret_eye_[e] = std::move(curr);
      }
    }

    const UINT show_eye = (got_eyes > 1 && (flags & DXGI_PRESENT_STEREO_PREFER_RIGHT)) ? 1u : 0u;
    const UINT sw = std::clamp(source_w_ ? source_w_ : tw, 1u, tw);
    const UINT sh = std::clamp(source_h_ ? source_h_ : th, 1u, th);
    const UINT quarters = (rotation_ >= DXGI_MODE_ROTATION_IDENTITY && rotation_ <= DXGI_MODE_ROTATION_ROTATE270)
                              ? (UINT)(rotation_ - DXGI_MODE_ROTATION_IDENTITY)
                              : 0u;
    const bool direct = (sw == cw && sh == ch && quarters == 0 && sw == tw && sh == th);

    std::vector<uint8_t> dib;
    if (direct) {
      dib = ret_eye_[show_eye];
    } else {
      const UINT disp_w = (quarters & 1u) ? sh : sw;
      const UINT disp_h = (quarters & 1u) ? sw : sh;
      const bool stretch = desc_.Scaling != DXGI_SCALING_NONE;
      const UINT eff_w = (stretch && (disp_w & 1u) && cw == disp_w + 1u) ? disp_w : cw;
      const UINT eff_h = (stretch && (disp_h & 1u) && ch == disp_h + 1u) ? disp_h : ch;
      const uint8_t bg_r = to_u8(bg_color_.r);
      const uint8_t bg_g = to_u8(bg_color_.g);
      const uint8_t bg_b = to_u8(bg_color_.b);
      dib.assign((size_t)cw * ch * 4, 0);
      for (UINT y = 0; y < ch; y++) {
        uint8_t *dst_row = dib.data() + (size_t)y * cw * 4;
        const UINT sy = std::min(y, eff_h - 1u);
        for (UINT x = 0; x < cw; x++) {
          uint8_t *px = dst_row + (size_t)x * 4;
          if (!stretch && (x >= disp_w || y >= disp_h)) {
            px[0] = bg_b;
            px[1] = bg_g;
            px[2] = bg_r;
            px[3] = 255;
            continue;
          }
          const UINT sx = std::min(x, eff_w - 1u);
          const float u = ((float)sx + 0.5f) / (float)(stretch ? eff_w : disp_w);
          const float v = ((float)sy + 0.5f) / (float)(stretch ? eff_h : disp_h);
          float bu = u, bv = v;
          if (quarters == 1) { bu = 1.0f - v; bv = u; }
          else if (quarters == 2) { bu = 1.0f - u; bv = 1.0f - v; }
          else if (quarters == 3) { bu = v; bv = 1.0f - u; }
          const float fx = bu * (float)sw - 0.5f;
          const float fy = bv * (float)sh - 0.5f;
          const int x0 = std::clamp((int)std::floor(fx), 0, (int)sw - 1);
          const int y0 = std::clamp((int)std::floor(fy), 0, (int)sh - 1);
          const int x1 = std::clamp(x0 + 1, 0, (int)sw - 1);
          const int y1 = std::clamp(y0 + 1, 0, (int)sh - 1);
          const float tx = std::clamp(fx - (float)x0, 0.0f, 1.0f);
          const float ty = std::clamp(fy - (float)y0, 0.0f, 1.0f);
          double c00[3], c10[3], c01[3], c11[3];
          if (partial) {
            auto read_ret = [&](UINT rx, UINT ry, double out[3]) {
              const uint8_t *p = &ret_eye_[show_eye][((size_t)ry * tw + (size_t)rx) * 4];
              out[0] = p[2] / 255.0;
              out[1] = p[1] / 255.0;
              out[2] = p[0] / 255.0;
            };
            read_ret((UINT)x0, (UINT)y0, c00);
            read_ret((UINT)x1, (UINT)y0, c10);
            read_ret((UINT)x0, (UINT)y1, c01);
            read_ret((UINT)x1, (UINT)y1, c11);
          } else {
            read_texel(raw[show_eye].data(), pitch, fmt, (UINT)x0, (UINT)y0, c00);
            read_texel(raw[show_eye].data(), pitch, fmt, (UINT)x1, (UINT)y0, c10);
            read_texel(raw[show_eye].data(), pitch, fmt, (UINT)x0, (UINT)y1, c01);
            read_texel(raw[show_eye].data(), pitch, fmt, (UINT)x1, (UINT)y1, c11);
          }
          double rgb[3];
          for (int c = 0; c < 3; c++) {
            double top = c00[c] * (1.0 - tx) + c10[c] * tx;
            double bot = c01[c] * (1.0 - tx) + c11[c] * tx;
            rgb[c] = top * (1.0 - ty) + bot * ty;
            if (!partial && linear_to_srgb) rgb[c] = encode_srgb(rgb[c]);
          }
          px[0] = to_u8(rgb[2]);
          px[1] = to_u8(rgb[1]);
          px[2] = to_u8(rgb[0]);
          px[3] = 255;
        }
      }
    }

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = (LONG)cw;
    bmi.bmiHeader.biHeight = -(LONG)ch;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC dc = GetDC(hwnd_);
    if (dc) {
      SetDIBitsToDevice(dc, 0, 0, cw, ch, 0, 0, 0, ch, dib.data(), &bmi, DIB_RGB_COLORS);
      ReleaseDC(hwnd_, dc);
    }
  }

  HRESULT present_impl(UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS *params, bool use_present1) {
    if (!inner_) return DXGI_ERROR_INVALID_CALL;
    HRESULT vhr = validate_present_args(sync_interval, flags, desc_, fs_.is_fullscreen(), false);
    if (FAILED(vhr)) return vhr;
    if (flags & DXGI_PRESENT_TEST) return S_OK;
    if (!composition_) {
      IDXGIFactory *fac = nullptr;
      GetParent(__uuidof(IDXGIFactory), (void **)&fac);
      fs_.commit_deferred_fullscreen(fac, desc_.Width, desc_.Height, desc_.Flags);
      if (fac) fac->Release();
    }
    if (!composition_ && gdi_present_enabled_fast()) blit_to_gdi(flags, params);
    if (composition_ && sync_interval > 0) {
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
    const UINT inner_flags = flags & ~(DXGI_PRESENT_ALLOW_TEARING | DXGI_PRESENT_STEREO_PREFER_RIGHT);
    const UINT inner_sync = composition_ ? 0u : sync_interval;
    HRESULT hr = (use_present1 && inner1_) ? inner1_->Present1(inner_sync, inner_flags, params)
                                           : inner_->Present(inner_sync, inner_flags);
    if (SUCCEEDED(hr)) present_count_++;
    return hr;
  }

  IDXGISwapChain *inner_ = nullptr;
  IDXGISwapChain1 *inner1_ = nullptr;
  IDXGISwapChain2 *inner2_ = nullptr;
  IDXGISwapChain3 *inner3_ = nullptr;
  IDXGISwapChain4 *inner4_ = nullptr;
  IUnknown *device_ = nullptr;
  HWND hwnd_ = nullptr;
  HWND dummy_hwnd_ = nullptr;
  DXGI_SWAP_CHAIN_DESC1 desc_ = {};
  bool composition_ = false;
  bool hwnd_owned_ = false;
  FullscreenController fs_;
  std::mutex cached_output_mu_;
  IDXGIOutput *cached_output_ = nullptr;
  HMONITOR cached_output_mon_ = nullptr;
  UINT max_dim_ = 16384;
  UINT present_count_ = 0;
  UINT source_w_ = 0, source_h_ = 0;
  DXGI_MODE_ROTATION rotation_ = DXGI_MODE_ROTATION_IDENTITY;
  DXGI_RGBA bg_color_ = {};
  DXGI_MATRIX_3X2_F matrix_ = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
  DXGI_COLOR_SPACE_TYPE color_space_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
  LONGLONG comp_next_qpc_ = 0;
  SwapChainBufferTracker buffer_tracker_;
  IUnknown *stereo_tex_ = nullptr;
  UINT ret_w_ = 0, ret_h_ = 0;
  std::vector<uint8_t> ret_eye_[2];
};

}

HRESULT dxmt_create_swapchain_hwnd(IDXGIFactory *parent_factory, IDXGIFactory2 *dxmt_factory, IUnknown *device,
                                   HWND hwnd, const DXGI_SWAP_CHAIN_DESC1 *desc,
                                   const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fs_desc, IDXGIOutput *restrict_output,
                                   IDXGISwapChain1 **out) {
  if (!out) return DXGI_ERROR_INVALID_CALL;
  *out = nullptr;
  HRESULT vhr = validate_swapchain_create_desc(device, hwnd, desc, false);
  if (FAILED(vhr)) return vhr;
  if (!dxmt_factory) return DXGI_ERROR_UNSUPPORTED;
  const bool flip = is_flip_effect(desc->SwapEffect);
  if (flip && !flip_hwnd_acquire(hwnd)) return DXGI_ERROR_INVALID_CALL;
  DXGI_SWAP_CHAIN_DESC1 req = *desc;
  DXGI_SWAP_CHAIN_FULLSCREEN_DESC inner_fs = {};
  if (fs_desc) {
    inner_fs = *fs_desc;
    inner_fs.Windowed = TRUE;
  }
  IDXGISwapChain1 *inner = nullptr;
  HRESULT hr = dxmt_factory->CreateSwapChainForHwnd(device, hwnd, &req, fs_desc ? &inner_fs : nullptr,
                                                    restrict_output, &inner);
  if (FAILED(hr) || !inner) {
    if (flip) flip_hwnd_release(hwnd);
    return FAILED(hr) ? hr : DXGI_ERROR_INVALID_CALL;
  }
  auto *wrap = new DxmtSwapChain(inner, device, parent_factory, hwnd, nullptr, *desc, false, flip, fs_desc,
                                 restrict_output);
  *out = wrap;
  return S_OK;
}

HRESULT dxmt_create_swapchain_legacy(IDXGIFactory *parent_factory, IDXGIFactory2 *dxmt_factory, IUnknown *device,
                                     DXGI_SWAP_CHAIN_DESC *desc, IDXGISwapChain **out) {
  if (!out) return DXGI_ERROR_INVALID_CALL;
  *out = nullptr;
  if (!device || !desc) return DXGI_ERROR_INVALID_CALL;
  DXGI_SWAP_CHAIN_DESC1 d1 = {};
  d1.Width = desc->BufferDesc.Width;
  d1.Height = desc->BufferDesc.Height;
  d1.Format = desc->BufferDesc.Format;
  d1.SampleDesc = desc->SampleDesc;
  d1.BufferUsage = desc->BufferUsage;
  d1.BufferCount = desc->BufferCount;
  d1.Scaling = DXGI_SCALING_STRETCH;
  d1.SwapEffect = desc->SwapEffect;
  d1.Flags = desc->Flags;
  HRESULT vhr = validate_swapchain_create_desc(device, desc->OutputWindow, &d1, false);
  if (FAILED(vhr)) return vhr;
  if (!dxmt_factory) return DXGI_ERROR_UNSUPPORTED;
  const bool flip = is_flip_effect(desc->SwapEffect);
  if (flip && !flip_hwnd_acquire(desc->OutputWindow)) return DXGI_ERROR_INVALID_CALL;
  DXGI_SWAP_CHAIN_DESC inner_desc = *desc;
  inner_desc.Windowed = TRUE;
  IDXGISwapChain *inner = nullptr;
  HRESULT hr = dxmt_factory->CreateSwapChain(device, &inner_desc, &inner);
  if (FAILED(hr) || !inner) {
    if (flip) flip_hwnd_release(desc->OutputWindow);
    return FAILED(hr) ? hr : DXGI_ERROR_INVALID_CALL;
  }
  DXGI_SWAP_CHAIN_FULLSCREEN_DESC fs_desc = {};
  fs_desc.RefreshRate = desc->BufferDesc.RefreshRate;
  fs_desc.ScanlineOrdering = desc->BufferDesc.ScanlineOrdering;
  fs_desc.Scaling = desc->BufferDesc.Scaling;
  fs_desc.Windowed = desc->Windowed;
  auto *wrap = new DxmtSwapChain(inner, device, parent_factory, desc->OutputWindow, nullptr, d1, false, flip, &fs_desc,
                                 nullptr);
  *out = wrap;
  return S_OK;
}

HRESULT dxmt_create_swapchain_composition(IDXGIFactory *parent_factory, IDXGIFactory2 *dxmt_factory, IUnknown *device,
                                          const DXGI_SWAP_CHAIN_DESC1 *desc, IDXGIOutput *restrict_output,
                                          IDXGISwapChain1 **out) {
  if (!out) return DXGI_ERROR_INVALID_CALL;
  *out = nullptr;
  HRESULT vhr = validate_swapchain_create_desc(device, nullptr, desc, true);
  if (FAILED(vhr)) return vhr;
  if (!dxmt_factory) return DXGI_ERROR_UNSUPPORTED;
  HWND dummy = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, (int)desc->Width, (int)desc->Height, nullptr,
                               nullptr, nullptr, nullptr);
  if (!dummy) return E_OUTOFMEMORY;
  DXGI_SWAP_CHAIN_DESC1 req = *desc;
  req.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
  IDXGISwapChain1 *inner = nullptr;
  HRESULT hr = dxmt_factory->CreateSwapChainForHwnd(device, dummy, &req, nullptr, restrict_output, &inner);
  if (FAILED(hr) || !inner) {
    DestroyWindow(dummy);
    return FAILED(hr) ? hr : DXGI_ERROR_INVALID_CALL;
  }
  auto *wrap = new DxmtSwapChain(inner, device, parent_factory, nullptr, dummy, *desc, true, false, nullptr, nullptr);
  *out = wrap;
  return S_OK;
}

}
