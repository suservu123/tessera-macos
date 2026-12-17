#include "dxgi_dxmt_bridge.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace d3d12mtl {

uint32_t edr_headroom_x100() {
  static const uint32_t v = [] {
    char e[8];
    DWORD n = GetEnvironmentVariableA("D3D12MTL_HDR", e, sizeof(e));
    if (n && n < sizeof(e) && e[0] == '0') return 100u;
    auto info = d3d12_proc<PFN_d3d12mtl_adapter_info>("d3d12mtl_adapter_info");
    d3dmtl_device_create a = {};
    return info && SUCCEEDED(info(&a)) ? a.edr_headroom_x100 : 100u;
  }();
  return v;
}

namespace {

struct MonitorGammaState {
  int owner_count = 0;
  bool gamma_init = false;
  DXGI_GAMMA_CONTROL gamma = {};
};

std::mutex g_gamma_lock;
std::unordered_map<HMONITOR, MonitorGammaState> g_gamma_states;

void init_gamma_default(MonitorGammaState &st) {
  if (st.gamma_init) return;
  memset(&st.gamma, 0, sizeof(st.gamma));
  st.gamma.Scale = {1.0f, 1.0f, 1.0f};
  st.gamma.Offset = {0.0f, 0.0f, 0.0f};
  for (UINT i = 0; i < 1025; i++) {
    float v = (float)i / 1024.0f;
    st.gamma.GammaCurve[i] = {v, v, v};
  }
  st.gamma_init = true;
}

class Output final
    : public ComObject<DxgiObjectBase<Stub_IDXGIOutput6<IDXGIOutput6>>, IDXGIOutput6, IDXGIOutput5, IDXGIOutput4,
                       IDXGIOutput3, IDXGIOutput2, IDXGIOutput1, IDXGIOutput, IDXGIObject> {
public:
  explicit Output(HMONITOR monitor) : monitor_(monitor) {
    info_.cbSize = sizeof(info_);
    GetMonitorInfoW(monitor, &info_);
  }

  HRESULT STDMETHODCALLTYPE GetDesc(DXGI_OUTPUT_DESC *d) override {
    if (!d) return DXGI_ERROR_INVALID_CALL;
    memset(d, 0, sizeof(*d));
    memcpy(d->DeviceName, info_.szDevice, sizeof(d->DeviceName));
    d->DesktopCoordinates = info_.rcMonitor;
    d->AttachedToDesktop = TRUE;
    d->Rotation = DXGI_MODE_ROTATION_IDENTITY;
    d->Monitor = monitor_;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_OUTPUT_DESC1 *d) override {
    if (!d) return DXGI_ERROR_INVALID_CALL;
    memset(d, 0, sizeof(*d));
    DXGI_OUTPUT_DESC d0;
    GetDesc(&d0);
    memcpy(d->DeviceName, d0.DeviceName, sizeof(d->DeviceName));
    d->DesktopCoordinates = d0.DesktopCoordinates;
    d->AttachedToDesktop = TRUE;
    d->Rotation = DXGI_MODE_ROTATION_IDENTITY;
    d->Monitor = monitor_;
    bool hdr = edr_headroom_x100() > 100;
    d->BitsPerColor = hdr ? 10 : 8;
    d->ColorSpace = hdr ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    if (hdr) {
      d->RedPrimary[0] = 0.708f; d->RedPrimary[1] = 0.292f;
      d->GreenPrimary[0] = 0.170f; d->GreenPrimary[1] = 0.797f;
      d->BluePrimary[0] = 0.131f; d->BluePrimary[1] = 0.046f;
    } else {
      d->RedPrimary[0] = 0.64f; d->RedPrimary[1] = 0.33f;
      d->GreenPrimary[0] = 0.30f; d->GreenPrimary[1] = 0.60f;
      d->BluePrimary[0] = 0.15f; d->BluePrimary[1] = 0.06f;
    }
    d->WhitePoint[0] = 0.3127f; d->WhitePoint[1] = 0.3290f;
    d->MinLuminance = hdr ? 0.0005f : 0.5f;
    d->MaxLuminance = hdr ? 1600.0f : 500.0f;
    d->MaxFullFrameLuminance = hdr ? 1000.0f : 500.0f;
    D3D12MTL_LOG("IDXGIOutput6::GetDesc1: colour space %u (EDR headroom x100 %u)", (unsigned)d->ColorSpace, edr_headroom_x100());
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetDisplayModeList1(DXGI_FORMAT format, UINT, UINT *count, DXGI_MODE_DESC1 *modes) override {
    if (!count) return DXGI_ERROR_INVALID_CALL;
    if (format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
        format != DXGI_FORMAT_B8G8R8A8_UNORM && format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB &&
        format != DXGI_FORMAT_R10G10B10A2_UNORM && format != DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM &&
        format != DXGI_FORMAT_R16G16B16A16_FLOAT) {
      *count = 0;
      return S_OK;
    }
    std::vector<DXGI_MODE_DESC1> list;
    const LONG desk_w = info_.rcMonitor.right - info_.rcMonitor.left;
    const LONG desk_h = info_.rcMonitor.bottom - info_.rcMonitor.top;
    DEVMODEW dm = {};
    dm.dmSize = sizeof(dm);
    for (DWORD i = 0; EnumDisplaySettingsExW(info_.szDevice, i, &dm, 0); i++) {
      if (dm.dmBitsPerPel && dm.dmBitsPerPel < 24) continue;
      if (!dm.dmPelsWidth || !dm.dmPelsHeight) continue;
      if (desk_w > 0 && desk_h > 0 && ((LONG)dm.dmPelsWidth > desk_w || (LONG)dm.dmPelsHeight > desk_h)) continue;
      DXGI_MODE_DESC1 m = {};
      m.Width = dm.dmPelsWidth;
      m.Height = dm.dmPelsHeight;
      m.RefreshRate = {dm.dmDisplayFrequency ? dm.dmDisplayFrequency : 60, 1};
      m.Format = format;
      m.ScanlineOrdering = DXGI_MODE_SCANLINE_ORDER_PROGRESSIVE;
      m.Scaling = DXGI_MODE_SCALING_UNSPECIFIED;
      bool dup = false;
      for (auto &e : list)
        if (e.Width == m.Width && e.Height == m.Height && e.RefreshRate.Numerator == m.RefreshRate.Numerator) dup = true;
      if (!dup) list.push_back(m);
    }
    if (list.empty()) {
      DXGI_MODE_DESC1 m = {};
      m.Width = desk_w > 0 ? (UINT)desk_w : 1920u;
      m.Height = desk_h > 0 ? (UINT)desk_h : 1080u;
      m.RefreshRate = {60, 1};
      m.Format = format;
      m.ScanlineOrdering = DXGI_MODE_SCANLINE_ORDER_PROGRESSIVE;
      m.Scaling = DXGI_MODE_SCALING_UNSPECIFIED;
      list.push_back(m);
    }
    std::sort(list.begin(), list.end(), [](const DXGI_MODE_DESC1 &a, const DXGI_MODE_DESC1 &b) {
      return a.Width != b.Width ? a.Width < b.Width : a.Height != b.Height ? a.Height < b.Height
                                                                           : a.RefreshRate.Numerator < b.RefreshRate.Numerator;
    });
    if (!modes) {
      *count = (UINT)list.size();
      return S_OK;
    }
    if (*count < list.size()) return DXGI_ERROR_MORE_DATA;
    for (size_t i = 0; i < list.size(); i++) modes[i] = list[i];
    *count = (UINT)list.size();
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetDisplayModeList(DXGI_FORMAT format, UINT flags, UINT *count, DXGI_MODE_DESC *modes) override {
    if (!count) return DXGI_ERROR_INVALID_CALL;
    if (!modes) return GetDisplayModeList1(format, flags, count, nullptr);
    UINT total = 0;
    HRESULT hr = GetDisplayModeList1(format, flags, &total, nullptr);
    if (FAILED(hr)) return hr;
    if (*count < total) return DXGI_ERROR_MORE_DATA;
    if (total == 0) {
      *count = 0;
      return S_OK;
    }
    std::vector<DXGI_MODE_DESC1> tmp(total);
    UINT n = total;
    hr = GetDisplayModeList1(format, flags, &n, tmp.data());
    if (FAILED(hr)) return hr;
    for (UINT i = 0; i < n; i++) memcpy(&modes[i], &tmp[i], sizeof(DXGI_MODE_DESC));
    *count = n;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE FindClosestMatchingMode1(const DXGI_MODE_DESC1 *want, DXGI_MODE_DESC1 *closest, IUnknown *concerned) override {
    if (!want || !closest) return DXGI_ERROR_INVALID_CALL;
    if ((want->Width == 0) != (want->Height == 0)) return DXGI_ERROR_INVALID_CALL;
    if (want->Format == DXGI_FORMAT_UNKNOWN && !concerned) return DXGI_ERROR_INVALID_CALL;
    if (want->Stereo) return DXGI_ERROR_NOT_FOUND;
    DXGI_FORMAT f = want->Format == DXGI_FORMAT_UNKNOWN ? DXGI_FORMAT_R8G8B8A8_UNORM : want->Format;
    UINT n = 0;
    GetDisplayModeList1(f, 0, &n, nullptr);
    if (!n) return DXGI_ERROR_NOT_FOUND;
    std::vector<DXGI_MODE_DESC1> list(n);
    GetDisplayModeList1(f, 0, &n, list.data());
    auto score = [&](const DXGI_MODE_DESC1 &m) {
      double s = 0;
      if (want->Width) s += std::abs((double)m.Width - want->Width) + std::abs((double)m.Height - want->Height);
      if (want->RefreshRate.Numerator && want->RefreshRate.Denominator)
        s += std::abs((double)m.RefreshRate.Numerator - (double)want->RefreshRate.Numerator / want->RefreshRate.Denominator) * 0.01;
      return s;
    };
    *closest = *std::min_element(list.begin(), list.end(), [&](auto &a, auto &b) { return score(a) < score(b); });
    if (want->ScanlineOrdering != DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED)
      closest->ScanlineOrdering = want->ScanlineOrdering;
    if (want->Scaling != DXGI_MODE_SCALING_UNSPECIFIED)
      closest->Scaling = want->Scaling;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE FindClosestMatchingMode(const DXGI_MODE_DESC *want, DXGI_MODE_DESC *closest, IUnknown *device) override {
    if (!want || !closest) return DXGI_ERROR_INVALID_CALL;
    DXGI_MODE_DESC1 w = {}, c = {};
    memcpy(&w, want, sizeof(*want));
    HRESULT hr = FindClosestMatchingMode1(&w, &c, device);
    if (SUCCEEDED(hr)) memcpy(closest, &c, sizeof(*closest));
    return hr;
  }

  HRESULT STDMETHODCALLTYPE DuplicateOutput(IUnknown *device, IDXGIOutputDuplication **out) override {
    if (out) *out = nullptr;
    if (!device || !out) return E_INVALIDARG;
    static constexpr GUID kD3D11Dev = {0xdb6f6ddb, 0xac77, 0x4e88, {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40}};
    static constexpr GUID kD3D10Dev = {0x9b7e4c0f, 0x342c, 0x4106, {0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0}};
    IUnknown *probe = nullptr;
    if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D12Device), (void **)&probe)) ||
        SUCCEEDED(device->QueryInterface(kD3D11Dev, (void **)&probe)) ||
        SUCCEEDED(device->QueryInterface(kD3D10Dev, (void **)&probe))) {
      if (probe) probe->Release();
      return DXGI_ERROR_UNSUPPORTED;
    }
    return E_INVALIDARG;
  }

  HRESULT STDMETHODCALLTYPE DuplicateOutput1(IUnknown *device, UINT, UINT count, const DXGI_FORMAT *formats,
                                             IDXGIOutputDuplication **out) override {
    if (out) *out = nullptr;
    if (!device || !out || !count || !formats) return E_INVALIDARG;
    return DuplicateOutput(device, out);
  }

  HRESULT STDMETHODCALLTYPE WaitForVBlank() override {
    static auto fn = d3d12_proc<PFN_d3d12mtl_wait_vblank>("d3d12mtl_wait_vblank");
    if (fn && SUCCEEDED(fn(50u))) return S_OK;
    Sleep(1000 / 120);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetGammaControlCapabilities(DXGI_GAMMA_CONTROL_CAPABILITIES *caps) override {
    if (!caps) return DXGI_ERROR_INVALID_CALL;
    {
      std::lock_guard<std::mutex> g(g_gamma_lock);
      const auto &st = g_gamma_states[monitor_];
      if (st.owner_count <= 0 && owner_ == nullptr) return DXGI_ERROR_INVALID_CALL;
    }
    memset(caps, 0, sizeof(*caps));
    caps->ScaleAndOffsetSupported = FALSE;
    caps->MaxConvertedValue = 1.0f;
    caps->MinConvertedValue = 0.0f;
    caps->NumGammaControlPoints = 1025;
    for (UINT i = 0; i < 1025; i++) caps->ControlPointPositions[i] = (float)i / 1024.0f;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetGammaControl(DXGI_GAMMA_CONTROL *gamma) override {
    if (!gamma) return DXGI_ERROR_INVALID_CALL;
    std::lock_guard<std::mutex> g(g_gamma_lock);
    auto &st = g_gamma_states[monitor_];
    if (st.owner_count <= 0 && owner_ == nullptr) return DXGI_ERROR_INVALID_CALL;
    init_gamma_default(st);
    *gamma = st.gamma;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetGammaControl(const DXGI_GAMMA_CONTROL *gamma) override {
    if (!gamma) return DXGI_ERROR_INVALID_CALL;
    if (!std::isfinite(gamma->Scale.Red) || !std::isfinite(gamma->Scale.Green) || !std::isfinite(gamma->Scale.Blue) ||
        !std::isfinite(gamma->Offset.Red) || !std::isfinite(gamma->Offset.Green) || !std::isfinite(gamma->Offset.Blue))
      return DXGI_ERROR_INVALID_CALL;
    for (UINT i = 0; i < 1025; i++) {
      if (!std::isfinite(gamma->GammaCurve[i].Red) || !std::isfinite(gamma->GammaCurve[i].Green) ||
          !std::isfinite(gamma->GammaCurve[i].Blue))
        return DXGI_ERROR_INVALID_CALL;
    }
    std::lock_guard<std::mutex> g(g_gamma_lock);
    auto &st = g_gamma_states[monitor_];
    if (st.owner_count <= 0 && owner_ == nullptr) return DXGI_ERROR_INVALID_CALL;
    st.gamma = *gamma;
    st.gamma_init = true;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE TakeOwnership(IUnknown *device, WINBOOL) override {
    if (!device) return DXGI_ERROR_INVALID_CALL;
    if (!owner_) {
      owner_ = device;
      std::lock_guard<std::mutex> g(g_gamma_lock);
      g_gamma_states[monitor_].owner_count++;
    }
    return S_OK;
  }
  void STDMETHODCALLTYPE ReleaseOwnership() override {
    if (owner_) {
      owner_ = nullptr;
      std::lock_guard<std::mutex> g(g_gamma_lock);
      auto it = g_gamma_states.find(monitor_);
      if (it != g_gamma_states.end() && it->second.owner_count > 0) it->second.owner_count--;
    }
  }
  WINBOOL STDMETHODCALLTYPE SupportsOverlays() override { return FALSE; }
  HRESULT STDMETHODCALLTYPE CheckHardwareCompositionSupport(UINT *flags) override {
    if (!flags) return E_INVALIDARG;
    *flags = DXGI_HARDWARE_COMPOSITION_SUPPORT_FLAG_FULLSCREEN |
             DXGI_HARDWARE_COMPOSITION_SUPPORT_FLAG_WINDOWED |
             DXGI_HARDWARE_COMPOSITION_SUPPORT_FLAG_CURSOR_STRETCHED;
    return S_OK;
  }

private:
  HMONITOR monitor_;
  MONITORINFOEXW info_ = {};
  IUnknown *owner_ = nullptr;
};

}

BOOL CALLBACK collect_monitor(HMONITOR m, HDC, LPRECT, LPARAM out) {
  auto *list = reinterpret_cast<std::vector<HMONITOR> *>(out);
  MONITORINFO mi = {sizeof(mi)};
  GetMonitorInfoW(m, &mi);
  if (mi.dwFlags & MONITORINFOF_PRIMARY) list->insert(list->begin(), m);
  else list->push_back(m);
  return TRUE;
}

IDXGIOutput *create_dxgi_output(HMONITOR monitor, IDXGIAdapter *parent) {
  auto *o = new Output(monitor);
  o->set_parent(parent);
  return o;
}

void dxgi_output_set_fullscreen_owner(HMONITOR monitor, bool owned) {
  if (!monitor) return;
  std::lock_guard<std::mutex> g(g_gamma_lock);
  auto &st = g_gamma_states[monitor];
  if (owned) st.owner_count++;
  else if (st.owner_count > 0) st.owner_count--;
}

}

extern "C" BOOL WINAPI d3d12mtl_dxgi_monitor_is_fullscreen(HMONITOR monitor) {
  if (!monitor) return FALSE;
  std::lock_guard<std::mutex> g(d3d12mtl::g_gamma_lock);
  auto it = d3d12mtl::g_gamma_states.find(monitor);
  return (it != d3d12mtl::g_gamma_states.end() && it->second.owner_count > 0) ? TRUE : FALSE;
}

extern "C" void WINAPI d3d12mtl_dxgi_set_fullscreen_owner(HMONITOR monitor, BOOL owned) {
  d3d12mtl::dxgi_output_set_fullscreen_owner(monitor, owned != FALSE);
}
