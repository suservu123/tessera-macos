#define CreateOutput CreateOutput_orig
#define final
#include "dxgi_output.cpp"
#undef final
#undef CreateOutput

namespace dxmt {

namespace {

bool dxgi_monitor_is_fullscreen(HMONITOR mon) {
  using fn_t = BOOL(WINAPI *)(HMONITOR);
  static fn_t fn = []() -> fn_t {
    HMODULE m = GetModuleHandleA("dxgi.dll");
    if (!m) return nullptr;
    return reinterpret_cast<fn_t>(reinterpret_cast<void *>(GetProcAddress(m, "d3d12mtl_dxgi_monitor_is_fullscreen")));
  }();
  if (!fn) {
    HMODULE m = GetModuleHandleA("dxgi.dll");
    if (m) fn = reinterpret_cast<fn_t>(reinterpret_cast<void *>(GetProcAddress(m, "d3d12mtl_dxgi_monitor_is_fullscreen")));
  }
  return fn ? (fn(mon) != FALSE) : false;
}

class MTLDXGIOutputExt final : public MTLDXGIOutputImpl {
public:
  MTLDXGIOutputExt(IMTLDXGIAdapter *adapter, HMONITOR monitor, DxgiOptions &options)
      : MTLDXGIOutputImpl(adapter, monitor, options), mon_(monitor) {}

  HRESULT STDMETHODCALLTYPE GetGammaControlCapabilities(DXGI_GAMMA_CONTROL_CAPABILITIES *caps) override {
    if (!caps) return DXGI_ERROR_INVALID_CALL;
    if (!dxgi_monitor_is_fullscreen(mon_)) return DXGI_ERROR_INVALID_CALL;
    return MTLDXGIOutputImpl::GetGammaControlCapabilities(caps);
  }

  HRESULT STDMETHODCALLTYPE GetGammaControl(DXGI_GAMMA_CONTROL *gamma) override {
    if (!gamma) return DXGI_ERROR_INVALID_CALL;
    if (!dxgi_monitor_is_fullscreen(mon_)) return DXGI_ERROR_INVALID_CALL;
    return MTLDXGIOutputImpl::GetGammaControl(gamma);
  }

  HRESULT STDMETHODCALLTYPE SetGammaControl(const DXGI_GAMMA_CONTROL *gamma) override {
    if (!gamma) return DXGI_ERROR_INVALID_CALL;
    if (!dxgi_monitor_is_fullscreen(mon_)) return DXGI_ERROR_INVALID_CALL;
    return MTLDXGIOutputImpl::SetGammaControl(gamma);
  }

private:
  HMONITOR mon_;
};

}

Com<IDXGIOutput> CreateOutput(IMTLDXGIAdapter *pAdapter, HMONITOR monitor, DxgiOptions &options) {
  return Com<IDXGIOutput>::transfer(new MTLDXGIOutputExt(pAdapter, monitor, options));
}

}
