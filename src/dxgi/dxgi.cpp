#include "dxgi_common.hpp"
#include "dxgi_dxmt_bridge.hpp"
#include "dxgi_dxmt_swapchain.hpp"
#include "dxgi_config.hpp"
#include "ngx_trust.hpp"
#include "crash_info.hpp"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cwchar>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace d3d12mtl {

std::atomic<uint64_t> g_backend_calls{0};
uint32_t wine_unix_call(uint32_t, void *) { return D3DMTL_E_FAIL; }
void log_line(const char *text) {
  static auto fn = reinterpret_cast<void(WINAPI *)(const char *)>(
      reinterpret_cast<void *>(GetProcAddress(LoadLibraryW(L"d3d12.dll"), "d3d12mtl_log_line")));
  if (fn) fn(text);
}

namespace {

class DynamicOutput final
    : public ComObject<DxgiObjectBase<Stub_IDXGIOutput6<IDXGIOutput6>>, IDXGIOutput6, IDXGIOutput5, IDXGIOutput4,
                       IDXGIOutput3, IDXGIOutput2, IDXGIOutput1, IDXGIOutput, IDXGIObject> {
public:
  explicit DynamicOutput(IDXGIOutput *inner) : inner_(inner) {
    if (inner_) {
      inner_->QueryInterface(__uuidof(IDXGIOutput1), (void **)&inner1_);
      inner_->QueryInterface(__uuidof(IDXGIOutput2), (void **)&inner2_);
      inner_->QueryInterface(__uuidof(IDXGIOutput3), (void **)&inner3_);
      inner_->QueryInterface(__uuidof(IDXGIOutput4), (void **)&inner4_);
      inner_->QueryInterface(__uuidof(IDXGIOutput5), (void **)&inner5_);
      inner_->QueryInterface(__uuidof(IDXGIOutput6), (void **)&inner6_);
    }
  }
  ~DynamicOutput() override {
    if (inner6_) inner6_->Release();
    if (inner5_) inner5_->Release();
    if (inner4_) inner4_->Release();
    if (inner3_) inner3_->Release();
    if (inner2_) inner2_->Release();
    if (inner1_) inner1_->Release();
    if (inner_) inner_->Release();
  }

  HRESULT STDMETHODCALLTYPE GetDesc(DXGI_OUTPUT_DESC *d) override {
    if (!inner_) return DXGI_ERROR_INVALID_CALL;
    HRESULT hr = inner_->GetDesc(d);
    if (SUCCEEDED(hr) && d && d->Monitor) {
      MONITORINFOEXW mi = {};
      mi.cbSize = sizeof(mi);
      if (GetMonitorInfoW(d->Monitor, &mi)) {
        d->DesktopCoordinates = mi.rcMonitor;
        memcpy(d->DeviceName, mi.szDevice, sizeof(d->DeviceName));
      }
    }
    return hr;
  }
  HRESULT STDMETHODCALLTYPE GetDisplayModeList(DXGI_FORMAT fmt, UINT flags, UINT *n, DXGI_MODE_DESC *modes) override {
    return inner_ ? inner_->GetDisplayModeList(fmt, flags, n, modes) : DXGI_ERROR_INVALID_CALL;
  }
  HRESULT STDMETHODCALLTYPE FindClosestMatchingMode(const DXGI_MODE_DESC *w, DXGI_MODE_DESC *c, IUnknown *d) override {
    return inner_ ? inner_->FindClosestMatchingMode(w, c, d) : DXGI_ERROR_INVALID_CALL;
  }
  HRESULT STDMETHODCALLTYPE WaitForVBlank() override {
    return inner_ ? inner_->WaitForVBlank() : DXGI_ERROR_INVALID_CALL;
  }
  HRESULT STDMETHODCALLTYPE TakeOwnership(IUnknown *d, WINBOOL e) override {
    return inner_ ? inner_->TakeOwnership(d, e) : DXGI_ERROR_INVALID_CALL;
  }
  void STDMETHODCALLTYPE ReleaseOwnership() override {
    if (inner_) inner_->ReleaseOwnership();
  }
  HRESULT STDMETHODCALLTYPE GetGammaControlCapabilities(DXGI_GAMMA_CONTROL_CAPABILITIES *caps) override {
    return inner_ ? inner_->GetGammaControlCapabilities(caps) : DXGI_ERROR_INVALID_CALL;
  }
  HRESULT STDMETHODCALLTYPE SetGammaControl(const DXGI_GAMMA_CONTROL *gamma) override {
    return inner_ ? inner_->SetGammaControl(gamma) : DXGI_ERROR_INVALID_CALL;
  }
  HRESULT STDMETHODCALLTYPE GetGammaControl(DXGI_GAMMA_CONTROL *gamma) override {
    return inner_ ? inner_->GetGammaControl(gamma) : DXGI_ERROR_INVALID_CALL;
  }
  HRESULT STDMETHODCALLTYPE SetDisplaySurface(IDXGISurface *s) override {
    return inner_ ? inner_->SetDisplaySurface(s) : DXGI_ERROR_INVALID_CALL;
  }
  HRESULT STDMETHODCALLTYPE GetDisplaySurfaceData(IDXGISurface *s) override {
    return inner_ ? inner_->GetDisplaySurfaceData(s) : DXGI_ERROR_INVALID_CALL;
  }
  HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS *s) override {
    return inner_ ? inner_->GetFrameStatistics(s) : DXGI_ERROR_INVALID_CALL;
  }
  HRESULT STDMETHODCALLTYPE GetDisplayModeList1(DXGI_FORMAT fmt, UINT flags, UINT *n, DXGI_MODE_DESC1 *modes) override {
    return inner1_ ? inner1_->GetDisplayModeList1(fmt, flags, n, modes) : DXGI_ERROR_UNSUPPORTED;
  }
  HRESULT STDMETHODCALLTYPE FindClosestMatchingMode1(const DXGI_MODE_DESC1 *w, DXGI_MODE_DESC1 *c, IUnknown *d) override {
    return inner1_ ? inner1_->FindClosestMatchingMode1(w, c, d) : DXGI_ERROR_UNSUPPORTED;
  }
  HRESULT STDMETHODCALLTYPE GetDisplaySurfaceData1(IDXGIResource *r) override {
    return inner1_ ? inner1_->GetDisplaySurfaceData1(r) : DXGI_ERROR_UNSUPPORTED;
  }
  HRESULT STDMETHODCALLTYPE DuplicateOutput(IUnknown *d, IDXGIOutputDuplication **out) override {
    return inner1_ ? inner1_->DuplicateOutput(d, out) : DXGI_ERROR_UNSUPPORTED;
  }
  WINBOOL STDMETHODCALLTYPE SupportsOverlays() override {
    return inner2_ ? inner2_->SupportsOverlays() : FALSE;
  }
  HRESULT STDMETHODCALLTYPE CheckOverlaySupport(DXGI_FORMAT fmt, IUnknown *d, UINT *flags) override {
    return inner3_ ? inner3_->CheckOverlaySupport(fmt, d, flags) : DXGI_ERROR_UNSUPPORTED;
  }
  HRESULT STDMETHODCALLTYPE CheckOverlayColorSpaceSupport(DXGI_FORMAT fmt, DXGI_COLOR_SPACE_TYPE cs, IUnknown *d,
                                                          UINT *flags) override {
    return inner4_ ? inner4_->CheckOverlayColorSpaceSupport(fmt, cs, d, flags) : DXGI_ERROR_UNSUPPORTED;
  }
  HRESULT STDMETHODCALLTYPE DuplicateOutput1(IUnknown *d, UINT flags, UINT n, const DXGI_FORMAT *fmts,
                                             IDXGIOutputDuplication **out) override {
    return inner5_ ? inner5_->DuplicateOutput1(d, flags, n, fmts, out) : DXGI_ERROR_UNSUPPORTED;
  }
  HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_OUTPUT_DESC1 *d) override {
    if (!inner6_) return DXGI_ERROR_UNSUPPORTED;
    HRESULT hr = inner6_->GetDesc1(d);
    if (SUCCEEDED(hr) && d && d->Monitor) {
      MONITORINFOEXW mi = {};
      mi.cbSize = sizeof(mi);
      if (GetMonitorInfoW(d->Monitor, &mi)) {
        d->DesktopCoordinates = mi.rcMonitor;
        memcpy(d->DeviceName, mi.szDevice, sizeof(d->DeviceName));
      }
    }
    return hr;
  }
  HRESULT STDMETHODCALLTYPE CheckHardwareCompositionSupport(UINT *flags) override {
    return inner6_ ? inner6_->CheckHardwareCompositionSupport(flags) : DXGI_ERROR_UNSUPPORTED;
  }

private:
  IDXGIOutput *inner_ = nullptr;
  IDXGIOutput1 *inner1_ = nullptr;
  IDXGIOutput2 *inner2_ = nullptr;
  IDXGIOutput3 *inner3_ = nullptr;
  IDXGIOutput4 *inner4_ = nullptr;
  IDXGIOutput5 *inner5_ = nullptr;
  IDXGIOutput6 *inner6_ = nullptr;
};

constexpr LUID kAdapterLuid = {0x4d544c34, 0};

class Adapter final
    : public ComObject<DxgiObjectBase<Stub_IDXGIAdapter4<IDXGIAdapter4>>, IDXGIAdapter4, IDXGIAdapter3, IDXGIAdapter2,
                       IDXGIAdapter1, IDXGIAdapter, IDXGIObject> {
public:
  ~Adapter() override {
    if (dxmt_adapter_) dxmt_adapter_->Release();
  }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
    HRESULT hr = ComObject::QueryInterface(riid, ppv);
    if (hr == E_NOINTERFACE && ppv) {
      static constexpr GUID kIID_IMTLDXGIAdapter = {
          0xacdf3ef1, 0xb33a, 0x4cb6, {0x97, 0xbd, 0x1c, 0x19, 0x74, 0x82, 0x7e, 0x6d}};
      if (riid == kIID_IMTLDXGIAdapter || dxmt_adapter_) {
        if (auto *da = ensure_dxmt_adapter()) return da->QueryInterface(riid, ppv);
      }
    }
    return hr;
  }

  HRESULT init() {
    auto info = d3d12_proc<PFN_d3d12mtl_adapter_info>("d3d12mtl_adapter_info");
    if (!info || FAILED(info(&info_))) {
      D3D12MTL_ERR("dxgi: d3d12mtl's d3d12.dll is not available");
      return DXGI_ERROR_NOT_FOUND;
    }
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetDesc3(DXGI_ADAPTER_DESC3 *d) override {
    if (!d) return E_INVALIDARG;
    memset(d, 0, sizeof(*d));
    const DxgiAdapterIdentity id = query_dxgi_adapter_identity(info_.name);
    const char *desc_utf8 = id.custom_desc.empty() ? info_.name : id.custom_desc.c_str();
    MultiByteToWideChar(CP_UTF8, 0, desc_utf8, -1, d->Description, (int)(sizeof(d->Description) / sizeof(WCHAR)));
    d->Description[(sizeof(d->Description) / sizeof(WCHAR)) - 1] = 0;
    d->VendorId = id.vendor_id;
    d->DeviceId = id.device_id;
    d->SubSysId = id.subsys_id;
    d->Revision = id.revision;
    uint64_t b = budget();
    if (id.max_device_memory_mb) b = std::min<uint64_t>(b, id.max_device_memory_mb << 20);
    d->DedicatedVideoMemory = b;
    d->SharedSystemMemory = id.max_device_memory_mb
                                ? b
                                : (info_.recommended_working_set > b ? info_.recommended_working_set - b : (1ull << 30));
    d->AdapterLuid = primary_adapter_luid();
    d->Flags = DXGI_ADAPTER_FLAG3_NONE;
    d->GraphicsPreemptionGranularity = DXGI_GRAPHICS_PREEMPTION_DMA_BUFFER_BOUNDARY;
    d->ComputePreemptionGranularity = DXGI_COMPUTE_PREEMPTION_DMA_BUFFER_BOUNDARY;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetDesc2(DXGI_ADAPTER_DESC2 *d) override {
    if (!d) return E_INVALIDARG;
    DXGI_ADAPTER_DESC3 d3;
    GetDesc3(&d3);
    memset(d, 0, sizeof(*d));
    memcpy(d->Description, d3.Description, sizeof(d->Description));
    d->VendorId = d3.VendorId;
    d->DeviceId = d3.DeviceId;
    d->SubSysId = d3.SubSysId;
    d->Revision = d3.Revision;
    d->DedicatedVideoMemory = d3.DedicatedVideoMemory;
    d->SharedSystemMemory = d3.SharedSystemMemory;
    d->AdapterLuid = d3.AdapterLuid;
    d->GraphicsPreemptionGranularity = d3.GraphicsPreemptionGranularity;
    d->ComputePreemptionGranularity = d3.ComputePreemptionGranularity;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_ADAPTER_DESC1 *d) override {
    if (!d) return E_INVALIDARG;
    DXGI_ADAPTER_DESC2 d2;
    GetDesc2(&d2);
    memcpy(d, &d2, sizeof(*d));
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetDesc(DXGI_ADAPTER_DESC *d) override {
    if (!d) return E_INVALIDARG;
    DXGI_ADAPTER_DESC1 d1;
    GetDesc1(&d1);
    memcpy(d, &d1, sizeof(*d));
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE EnumOutputs(UINT idx, IDXGIOutput **output) override {
    if (!output) return E_INVALIDARG;
    *output = nullptr;
    std::vector<HMONITOR> monitors;
    EnumDisplayMonitors(nullptr, nullptr, collect_monitor, (LPARAM)&monitors);
    if (idx >= monitors.size()) return DXGI_ERROR_NOT_FOUND;
    IDXGIOutput *raw = create_dxgi_output(monitors[idx], nullptr);
    auto *wrapped = new DynamicOutput(raw);
    wrapped->set_parent(static_cast<IDXGIAdapter *>(this));
    *output = wrapped;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE CheckInterfaceSupport(REFGUID guid, LARGE_INTEGER *umd_version) override {
    static constexpr GUID kD3D10Dev = {0x9b7e4c0f, 0x342c, 0x4106, {0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0}};
    static constexpr GUID kD3D10Dev1 = {0x9b7e4c8f, 0x342c, 0x4106, {0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0}};
    if (guid == __uuidof(IDXGIDevice) || guid == kD3D10Dev || guid == kD3D10Dev1) {
      if (umd_version) {
        umd_version->HighPart = (32 << 16) | 0;
        umd_version->LowPart = (15 << 16) | 7628;
      }
      return S_OK;
    }
    return DXGI_ERROR_UNSUPPORTED;
  }
  HRESULT STDMETHODCALLTYPE QueryVideoMemoryInfo(UINT node, DXGI_MEMORY_SEGMENT_GROUP group,
                                                 DXGI_QUERY_VIDEO_MEMORY_INFO *info) override {
    if (!info || node > 0) return E_INVALIDARG;
    if (group != DXGI_MEMORY_SEGMENT_GROUP_LOCAL && group != DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL)
      return E_INVALIDARG;
    memset(info, 0, sizeof(*info));
    std::lock_guard<std::mutex> g(mem_lock_);
    if (group == DXGI_MEMORY_SEGMENT_GROUP_LOCAL) {
      d3dmtl_device_create now = {};
      auto fn = d3d12_proc<PFN_d3d12mtl_adapter_info>("d3d12mtl_adapter_info");
      const bool has_now = fn && SUCCEEDED(fn(&now));
      const uint64_t total_ram = has_now && now.total_memory ? now.total_memory : info_.total_memory;
      const DxgiAdapterIdentity id = query_dxgi_adapter_identity(info_.name);
      double factor = (total_ram && total_ram <= (17ull << 30)) ? 0.52
                    : (total_ram && total_ram <= (26ull << 30)) ? 0.62
                                                               : 0.70;
      char fv[32];
      if (GetEnvironmentVariableA("D3D12MTL_BUDGET_FACTOR", fv, sizeof(fv)) ||
          GetEnvironmentVariableA("MULLION_BUDGET_FACTOR", fv, sizeof(fv))) {
        double parsed = strtod(fv, nullptr);
        if (parsed >= 0.30 && parsed <= 0.95) factor = parsed;
      }
      uint64_t scaled_ws = (uint64_t)((double)info_.recommended_working_set * factor);
      uint64_t b = std::max<uint64_t>(scaled_ws, budget());
      if (id.max_device_memory_mb) b = std::min<uint64_t>(b, id.max_device_memory_mb << 20);
      if (has_now) {
        info->CurrentUsage = now.current_allocated;
        char v[8];
        const uint64_t pct = GetEnvironmentVariableA("D3D12MTL_RAM_PERCENT", v, sizeof(v)) ? strtoull(v, nullptr, 10) : 0;
        if (pct >= 30 && pct <= 95 && now.total_memory && now.process_footprint) {
          uint64_t limit = now.total_memory / 100 * pct;
          uint64_t other = now.process_footprint > now.current_allocated ? now.process_footprint - now.current_allocated : 0;
          uint64_t room = limit > other ? limit - other : 0;
          b = std::max<uint64_t>(room, 1ull << 30);
        }
      }
      info->Budget = b;
      info->AvailableForReservation = b / 2;
      info->CurrentReservation = std::min<uint64_t>(reservation_[0], info->AvailableForReservation);
    } else {
      info->Budget = 0;
      info->CurrentUsage = 0;
      info->AvailableForReservation = 0;
      info->CurrentReservation = reservation_[1];
    }
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetVideoMemoryReservation(UINT node, DXGI_MEMORY_SEGMENT_GROUP group, UINT64 res) override {
    if (node > 0) return E_INVALIDARG;
    if (group != DXGI_MEMORY_SEGMENT_GROUP_LOCAL && group != DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL)
      return E_INVALIDARG;
    DXGI_QUERY_VIDEO_MEMORY_INFO q = {};
    HRESULT hr = QueryVideoMemoryInfo(node, group, &q);
    if (FAILED(hr)) return hr;
    if (res > q.AvailableForReservation) return E_INVALIDARG;
    std::lock_guard<std::mutex> g(mem_lock_);
    reservation_[group == DXGI_MEMORY_SEGMENT_GROUP_LOCAL ? 0 : 1] = res;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE RegisterVideoMemoryBudgetChangeNotificationEvent(HANDLE event, DWORD *cookie) override {
    if (!event || !cookie) return DXGI_ERROR_INVALID_CALL;
    SetEvent(event);
    *cookie = ++cookies_;
    return S_OK;
  }
  void STDMETHODCALLTYPE UnregisterVideoMemoryBudgetChangeNotification(DWORD) override {}

private:
  d3dmtl_device_create info_ = {};
  uint64_t budget() const {
    char v[16];
    if (GetEnvironmentVariableA("D3D12MTL_VRAM_MB", v, sizeof(v))) {
      uint64_t mb = strtoull(v, nullptr, 10);
      if (mb) return mb << 20;
    }
    return std::max<uint64_t>(info_.recommended_working_set / 3, 2ull << 30);
  }
  IDXGIAdapter1 *ensure_dxmt_adapter() const {
    std::call_once(dxmt_once_, [this] {
      IDXGIFactory1 *f = nullptr;
      if (SUCCEEDED(dxmt_create_factory(0, __uuidof(IDXGIFactory1), (void **)&f)) && f) {
        f->EnumAdapters1(0, &dxmt_adapter_);
        f->Release();
      }
    });
    return dxmt_adapter_;
  }
  mutable std::once_flag dxmt_once_;
  mutable IDXGIAdapter1 *dxmt_adapter_ = nullptr;
  mutable std::mutex mem_lock_;
  UINT64 reservation_[2] = {0, 0};
  DWORD cookies_ = 0;
};

class Factory final
#ifdef __IDXGIFactory7_INTERFACE_DEFINED__
    : public ComObject<DxgiObjectBase<Stub_IDXGIFactory7<IDXGIFactory7>>, IDXGIFactory7, IDXGIFactory6, IDXGIFactory5,
                       IDXGIFactory4, IDXGIFactory3, IDXGIFactory2, IDXGIFactory1, IDXGIFactory, IDXGIObject> {
#else
    : public ComObject<DxgiObjectBase<Stub_IDXGIFactory6<IDXGIFactory6>>, IDXGIFactory6, IDXGIFactory5, IDXGIFactory4,
                       IDXGIFactory3, IDXGIFactory2, IDXGIFactory1, IDXGIFactory, IDXGIObject> {
#endif
public:
  explicit Factory(UINT flags, bool legacy_1_0 = false) : flags_(flags), legacy_1_0_(legacy_1_0) {}
  ~Factory() override {
    {
      std::lock_guard<std::mutex> g(dxmt_lock_);
      occ_stop_ = true;
    }
    occ_cv_.notify_all();
    if (occ_thread_.joinable()) occ_thread_.join();
    if (dxmt_factory_) dxmt_factory_->Release();
  }
  HRESULT init() { return S_OK; }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
    if (!ppv) return E_POINTER;
    if (legacy_1_0_ && riid == __uuidof(IDXGIFactory1)) {
      *ppv = nullptr;
      return E_NOINTERFACE;
    }
    HRESULT hr = ComObject::QueryInterface(riid, ppv);
    if (hr == E_NOINTERFACE && ppv && dxmt_factory_) {
      return dxmt_factory_->QueryInterface(riid, ppv);
    }
    return hr;
  }

  HRESULT STDMETHODCALLTYPE EnumAdapterByGpuPreference(UINT idx, DXGI_GPU_PREFERENCE, REFIID iid, void **out) override {
    if (!out) return E_INVALIDARG;
    *out = nullptr;
    if (idx > 0) return DXGI_ERROR_NOT_FOUND;
    auto *a = new Adapter;
    HRESULT hr = a->init();
    if (SUCCEEDED(hr)) {
      a->set_parent(static_cast<IDXGIFactory *>(this));
      hr = a->QueryInterface(iid, out);
    }
    a->Release();
    return hr;
  }
  HRESULT STDMETHODCALLTYPE EnumAdapters1(UINT idx, IDXGIAdapter1 **out) override {
    return EnumAdapterByGpuPreference(idx, DXGI_GPU_PREFERENCE_UNSPECIFIED, __uuidof(IDXGIAdapter1), (void **)out);
  }
  HRESULT STDMETHODCALLTYPE EnumAdapters(UINT idx, IDXGIAdapter **out) override {
    return EnumAdapterByGpuPreference(idx, DXGI_GPU_PREFERENCE_UNSPECIFIED, __uuidof(IDXGIAdapter), (void **)out);
  }
  HRESULT STDMETHODCALLTYPE EnumAdapterByLuid(LUID luid, REFIID iid, void **out) override {
    if (!out) return E_INVALIDARG;
    *out = nullptr;
    const LUID cur = primary_adapter_luid();
    if ((luid.LowPart == cur.LowPart && luid.HighPart == cur.HighPart) ||
        (luid.LowPart == kAdapterLuid.LowPart && luid.HighPart == kAdapterLuid.HighPart))
      return EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_UNSPECIFIED, iid, out);
    return DXGI_ERROR_NOT_FOUND;
  }
  HRESULT STDMETHODCALLTYPE EnumWarpAdapter(REFIID iid, void **out) override {
    return EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_UNSPECIFIED, iid, out);
  }

  HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd(IUnknown *device, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1 *desc,
                                                   const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fs_desc,
                                                   IDXGIOutput *restrict_output, IDXGISwapChain1 **out) override {
    if (!out) return DXGI_ERROR_INVALID_CALL;
    *out = nullptr;
    if (!device || !hwnd || !desc) return DXGI_ERROR_INVALID_CALL;
    ID3D12CommandQueue *q = nullptr;
    if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D12CommandQueue), (void **)&q)) && q) {
      q->Release();
      auto create_fs = d3d12_proc<PFN_d3d12mtl_create_swapchain_fs>("d3d12mtl_create_swapchain_fs");
      if (create_fs) return create_fs(device, static_cast<IDXGIFactory *>(this), hwnd, desc, fs_desc, out);
      auto create = d3d12_proc<PFN_d3d12mtl_create_swapchain>("d3d12mtl_create_swapchain");
      if (!create) return DXGI_ERROR_UNSUPPORTED;
      return create(device, static_cast<IDXGIFactory *>(this), hwnd, desc, out);
    }
    if (auto *df = ensure_dxmt_factory()) {
      return dxmt_create_swapchain_hwnd(static_cast<IDXGIFactory *>(this), df, device, hwnd, desc, fs_desc,
                                        restrict_output, out);
    }
    return DXGI_ERROR_UNSUPPORTED;
  }
  HRESULT STDMETHODCALLTYPE CreateSwapChain(IUnknown *device, DXGI_SWAP_CHAIN_DESC *desc, IDXGISwapChain **out) override {
    if (!out) return DXGI_ERROR_INVALID_CALL;
    *out = nullptr;
    if (!device || !desc) return DXGI_ERROR_INVALID_CALL;
    ID3D12CommandQueue *q = nullptr;
    if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D12CommandQueue), (void **)&q)) && q) {
      q->Release();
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
      DXGI_SWAP_CHAIN_FULLSCREEN_DESC fsd = {};
      fsd.RefreshRate = desc->BufferDesc.RefreshRate;
      fsd.ScanlineOrdering = desc->BufferDesc.ScanlineOrdering;
      fsd.Scaling = desc->BufferDesc.Scaling;
      fsd.Windowed = desc->Windowed;
      IDXGISwapChain1 *sc1 = nullptr;
      HRESULT hr = CreateSwapChainForHwnd(device, desc->OutputWindow, &d1, &fsd, nullptr, &sc1);
      if (SUCCEEDED(hr)) *out = sc1;
      return hr;
    }
    if (auto *df = ensure_dxmt_factory()) {
      return dxmt_create_swapchain_legacy(static_cast<IDXGIFactory *>(this), df, device, desc, out);
    }
    return DXGI_ERROR_UNSUPPORTED;
  }
  HRESULT STDMETHODCALLTYPE CreateSwapChainForComposition(IUnknown *device, const DXGI_SWAP_CHAIN_DESC1 *desc,
                                                          IDXGIOutput *, IDXGISwapChain1 **out) override {
    if (!out) return DXGI_ERROR_INVALID_CALL;
    *out = nullptr;
    if (!device || !desc) return DXGI_ERROR_INVALID_CALL;
    ID3D12CommandQueue *q = nullptr;
    if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D12CommandQueue), (void **)&q)) && q) {
      q->Release();
      auto create_comp = d3d12_proc<PFN_d3d12mtl_create_swapchain_composition>("d3d12mtl_create_swapchain_composition");
      if (!create_comp) return DXGI_ERROR_UNSUPPORTED;
      return create_comp(device, static_cast<IDXGIFactory *>(this), desc, out);
    }
    if (auto *df = ensure_dxmt_factory()) {
      return dxmt_create_swapchain_composition(static_cast<IDXGIFactory *>(this), df, device, desc, nullptr, out);
    }
    return DXGI_ERROR_UNSUPPORTED;
  }

  HRESULT STDMETHODCALLTYPE MakeWindowAssociation(HWND window, UINT flags) override {
    if (flags & ~DXGI_MWA_VALID) return DXGI_ERROR_INVALID_CALL;
    if (window && !IsWindow(window)) return DXGI_ERROR_INVALID_CALL;
    std::lock_guard<std::mutex> g(dxmt_lock_);
    window_ = window;
    assoc_flags_ = flags;
    has_assoc_ = true;
    if (dxmt_factory_) dxmt_factory_->MakeWindowAssociation(window, flags);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetWindowAssociation(HWND *window) override {
    if (!window) return DXGI_ERROR_INVALID_CALL;
    *window = nullptr;
    return S_OK;
  }
  WINBOOL STDMETHODCALLTYPE IsCurrent() override { return TRUE; }
  WINBOOL STDMETHODCALLTYPE IsWindowedStereoEnabled() override { return FALSE; }
  UINT STDMETHODCALLTYPE GetCreationFlags() override { return flags_; }
  HRESULT STDMETHODCALLTYPE CheckFeatureSupport(DXGI_FEATURE feature, void *data, UINT size) override {
    if (!data || feature != DXGI_FEATURE_PRESENT_ALLOW_TEARING || size != sizeof(BOOL))
      return DXGI_ERROR_INVALID_CALL;
    *(BOOL *)data = TRUE;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE RegisterStereoStatusWindow(HWND wnd, UINT msg, DWORD *cookie) override {
    if (!wnd || !IsWindow(wnd) || !cookie) return DXGI_ERROR_INVALID_CALL;
    std::lock_guard<std::mutex> g(dxmt_lock_);
    *cookie = ++status_cookie_;
    status_regs_.push_back({*cookie, true, nullptr, wnd, msg});
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE RegisterStereoStatusEvent(HANDLE event, DWORD *cookie) override {
    if (!event || !cookie) return DXGI_ERROR_INVALID_CALL;
    std::lock_guard<std::mutex> g(dxmt_lock_);
    *cookie = ++status_cookie_;
    status_regs_.push_back({*cookie, true, event, nullptr, 0});
    return S_OK;
  }
  void STDMETHODCALLTYPE UnregisterStereoStatus(DWORD cookie) override {
    std::lock_guard<std::mutex> g(dxmt_lock_);
    status_regs_.erase(std::remove_if(status_regs_.begin(), status_regs_.end(),
                                      [cookie](const StatusReg &r) { return r.stereo && r.cookie == cookie; }),
                       status_regs_.end());
  }
  HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusWindow(HWND wnd, UINT msg, DWORD *cookie) override {
    if (!wnd || !IsWindow(wnd) || !cookie) return DXGI_ERROR_INVALID_CALL;
    std::lock_guard<std::mutex> g(dxmt_lock_);
    *cookie = ++status_cookie_;
    status_regs_.push_back({*cookie, false, nullptr, wnd, msg});
    start_occlusion_watcher_locked();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusEvent(HANDLE event, DWORD *cookie) override {
    if (!event || !cookie) return DXGI_ERROR_INVALID_CALL;
    std::lock_guard<std::mutex> g(dxmt_lock_);
    for (const auto &r : status_regs_)
      if (!r.stereo && r.event == event) return DXGI_ERROR_INVALID_CALL;
    *cookie = ++status_cookie_;
    status_regs_.push_back({*cookie, false, event, nullptr, 0});
    start_occlusion_watcher_locked();
    return S_OK;
  }
  void STDMETHODCALLTYPE UnregisterOcclusionStatus(DWORD cookie) override {
    std::lock_guard<std::mutex> g(dxmt_lock_);
    status_regs_.erase(std::remove_if(status_regs_.begin(), status_regs_.end(),
                                      [cookie](const StatusReg &r) { return !r.stereo && r.cookie == cookie; }),
                       status_regs_.end());
  }
#ifdef __IDXGIFactory7_INTERFACE_DEFINED__
  HRESULT STDMETHODCALLTYPE RegisterAdaptersChangedEvent(HANDLE event, DWORD *cookie) override {
    if (!event || !cookie) return E_INVALIDARG;
    *cookie = ++adapter_event_cookie_;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE UnregisterAdaptersChangedEvent(DWORD) override { return S_OK; }
#endif

private:
  struct StatusReg {
    DWORD cookie;
    bool stereo;
    HANDLE event;
    HWND wnd;
    UINT msg;
  };
  IDXGIFactory2 *ensure_dxmt_factory() const {
    std::lock_guard<std::mutex> g(dxmt_lock_);
    if (!dxmt_tried_) {
      dxmt_tried_ = true;
      dxmt_create_factory(flags_, __uuidof(IDXGIFactory2), (void **)&dxmt_factory_);
      if (dxmt_factory_ && has_assoc_) dxmt_factory_->MakeWindowAssociation(window_, assoc_flags_);
    }
    return dxmt_factory_;
  }
  static uint64_t sample_process_iconic_mask() {
    struct Ctx {
      DWORD pid;
      uint64_t hash;
    } ctx = {GetCurrentProcessId(), 14695981039346656037ull};
    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
          auto *c = reinterpret_cast<Ctx *>(lp);
          DWORD pid = 0;
          GetWindowThreadProcessId(hwnd, &pid);
          if (pid == c->pid) {
            uint64_t v = ((uint64_t)(uintptr_t)hwnd << 1) | (IsIconic(hwnd) ? 1ull : 0ull);
            c->hash = (c->hash ^ v) * 1099511628211ull;
          }
          return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return ctx.hash;
  }

  void start_occlusion_watcher_locked() {
    occ_last_mask_ = sample_process_iconic_mask();
    if (occ_thread_.joinable()) return;
    occ_thread_ = std::thread([this]() {
      std::unique_lock<std::mutex> lk(dxmt_lock_);
      while (!occ_stop_) {
        occ_cv_.wait_for(lk, std::chrono::milliseconds(5), [this] { return occ_stop_; });
        if (occ_stop_) break;
        bool has_occ = false;
        for (const auto &r : status_regs_)
          if (!r.stereo) { has_occ = true; break; }
        if (!has_occ) continue;
        lk.unlock();
        uint64_t cur = sample_process_iconic_mask();
        lk.lock();
        if (!occ_stop_ && cur != occ_last_mask_) {
          occ_last_mask_ = cur;
          for (const auto &r : status_regs_) {
            if (!r.stereo) {
              if (r.event) SetEvent(r.event);
              if (r.wnd) PostMessageW(r.wnd, r.msg, 0, 0);
            }
          }
        }
      }
    });
  }

  UINT flags_;
  bool legacy_1_0_ = false;
  HWND window_ = nullptr;
  UINT assoc_flags_ = 0;
  bool has_assoc_ = false;
  mutable std::mutex dxmt_lock_;
  std::condition_variable occ_cv_;
  std::thread occ_thread_;
  bool occ_stop_ = false;
  uint64_t occ_last_mask_ = 0;
  mutable bool dxmt_tried_ = false;
  mutable IDXGIFactory2 *dxmt_factory_ = nullptr;
  DWORD adapter_event_cookie_ = 0;
  DWORD status_cookie_ = 0;
  std::vector<StatusReg> status_regs_;
};

HRESULT create_factory(UINT flags, bool legacy_1_0, REFIID riid, void **out) {
  if (!out) return DXGI_ERROR_INVALID_CALL;
  *out = nullptr;
  auto *f = new Factory(flags, legacy_1_0);
  HRESULT hr = f->QueryInterface(riid, out);
  f->Release();
  return hr;
}

}
}

using namespace d3d12mtl;

void ngx_log(const char *text) { d3d12mtl::log_line(text); }

extern "C" HRESULT WINAPI CreateDXGIFactory(REFIID riid, void **factory) {
  ngx_trust_patch(true);
  return create_factory(0, true, riid, factory);
}
extern "C" HRESULT WINAPI CreateDXGIFactory1(REFIID riid, void **factory) {
  ngx_trust_patch(true);
  return create_factory(0, false, riid, factory);
}
extern "C" HRESULT WINAPI CreateDXGIFactory2(UINT flags, REFIID riid, void **factory) {
  ngx_trust_patch(true);
  return create_factory(flags, false, riid, factory);
}

extern "C" BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(instance);
    LoadLibraryW(L"winemetal.dll");
    ngx_trust_patch(false);
    crash_info::install();
  }
  return TRUE;
}
extern "C" HRESULT WINAPI DXGIGetDebugInterface1(UINT, REFIID, void **debug) {
  if (debug) *debug = nullptr;
  return E_NOINTERFACE;
}
extern "C" HRESULT WINAPI DXGIDeclareAdapterRemovalSupport(void) { return S_OK; }
