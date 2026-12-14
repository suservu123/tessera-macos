// d3d12mtl — minimal dxgi.dll for D3D12 on Metal 4 (Wine build). SPDX-License-Identifier: LGPL-2.1-or-later
//
// One factory and one adapter (the Mac's GPU). Swap chains for D3D12 command queues are made by
// d3d12.dll (d3d12mtl_create_swapchain); adapter facts come from d3d12.dll too, so this DLL has
// no unix library of its own.
//
// Not yet: outputs (IDXGIOutput: monitors and display modes), D3D10/11 devices (this dxgi
// replaces Wine's, so Wine's d3d11 does not work in a Wine install that has it).
#include "dxgi_common.hpp"
#include "dxgi_dxmt_bridge.hpp"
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
// The front-end headers reference these; dxgi.dll never crosses to the unix side itself.
std::atomic<uint64_t> g_backend_calls{0};
uint32_t wine_unix_call(uint32_t, void *) { return D3DMTL_E_FAIL; }
void log_line(const char *text) {
  static auto fn = reinterpret_cast<void(WINAPI *)(const char *)>(
      reinterpret_cast<void *>(GetProcAddress(LoadLibraryW(L"d3d12.dll"), "d3d12mtl_log_line")));
  if (fn) fn(text);
}

namespace {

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
      if (auto *da = ensure_dxmt_adapter()) return da->QueryInterface(riid, ppv);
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
    // Optional custom display name (D3D12MTL_GPU_NAME, e.g. "Apple M1 Pro (16-Core GPU)") while
    // keeping VendorId untouched so DLSS (0x10DE) / FSR FG (0x1002) vendor hooks keep working.
    static const std::string custom_name = [] {
      char buf[256] = {};
      DWORD n = GetEnvironmentVariableA("D3D12MTL_GPU_NAME", buf, sizeof(buf));
      return (n && n < sizeof(buf)) ? std::string(buf, n) : std::string();
    }();
    const char *desc_utf8 = custom_name.empty() ? info_.name : custom_name.c_str();
    MultiByteToWideChar(CP_UTF8, 0, desc_utf8, -1, d->Description, (int)(sizeof(d->Description) / sizeof(WCHAR)));
    d->Description[(sizeof(d->Description) / sizeof(WCHAR)) - 1] = 0;
    // Apple. D3D12MTL_VENDOR_ID (e.g. 0x1002, AMD; 0x10DE, NVIDIA) for games that offer features by vendor:
    // Expedition 33 offers FSR frame generation only to AMD/NVIDIA/Intel adapters.
    static const UINT vendor = [] {
      char v[32];
      DWORD n = GetEnvironmentVariableA("D3D12MTL_VENDOR_ID", v, sizeof(v));
      return n && n < sizeof(v) ? (UINT)strtoul(v, nullptr, 0) : 0x106bu;
    }();
    static const UINT dev_id = [] {
      char v[32];
      DWORD n = GetEnvironmentVariableA("D3D12MTL_DEVICE_ID", v, sizeof(v));
      return n && n < sizeof(v) ? (UINT)strtoul(v, nullptr, 0) : 0u;
    }();
    d->VendorId = vendor;
    d->DeviceId = dev_id;
    // Unified memory: report the GPU working set as dedicated memory (games size budgets by it).
    d->DedicatedVideoMemory = budget();
    d->SharedSystemMemory = info_.recommended_working_set - budget();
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
    memcpy(d, &d2, sizeof(*d)); // DESC1 is the prefix of DESC2
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetDesc(DXGI_ADAPTER_DESC *d) override {
    if (!d) return E_INVALIDARG;
    DXGI_ADAPTER_DESC1 d1;
    GetDesc1(&d1);
    memcpy(d, &d1, sizeof(*d)); // DESC is the prefix of DESC1
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE EnumOutputs(UINT idx, IDXGIOutput **output) override {
    if (!output) return E_INVALIDARG;
    *output = nullptr;
    std::vector<HMONITOR> monitors;
    EnumDisplayMonitors(nullptr, nullptr, collect_monitor, (LPARAM)&monitors);
    if (idx >= monitors.size()) return DXGI_ERROR_NOT_FOUND;
    *output = create_dxgi_output(monitors[idx], static_cast<IDXGIAdapter *>(this));
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE CheckInterfaceSupport(REFGUID guid, LARGE_INTEGER *umd_version) override {
    if (auto *da = ensure_dxmt_adapter()) return da->CheckInterfaceSupport(guid, umd_version);
    return DXGI_ERROR_UNSUPPORTED;
  }
  HRESULT STDMETHODCALLTYPE QueryVideoMemoryInfo(UINT node, DXGI_MEMORY_SEGMENT_GROUP group,
                                                 DXGI_QUERY_VIDEO_MEMORY_INFO *info) override {
    if (!info || node) return E_INVALIDARG;
    memset(info, 0, sizeof(*info));
    if (group == DXGI_MEMORY_SEGMENT_GROUP_LOCAL) {
      // The budget is Metal's recommended working set (all of the GPU's share of unified memory),
      // with no cap from the process's RAM (the user's choice, 2026-11-30): a budget under
      // CurrentUsage makes Unreal's residency manager evict and wait for the GPU at every submit.
      // D3D12MTL_RAM_PERCENT=<n> (30-95) brings back the cap: what is left of n % of the Mac's RAM
      // after the process's other memory. Texture pools are sized from DedicatedVideoMemory.
      d3dmtl_device_create now = {};
      auto fn = d3d12_proc<PFN_d3d12mtl_adapter_info>("d3d12mtl_adapter_info");
      uint64_t b = std::max<uint64_t>(info_.recommended_working_set, budget());
      if (fn && SUCCEEDED(fn(&now))) {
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
    }
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetVideoMemoryReservation(UINT, DXGI_MEMORY_SEGMENT_GROUP, UINT64) override { return S_OK; }
  // Windows signals the event once at registration; some games wait for that (Protium, RDR2).
  HRESULT STDMETHODCALLTYPE RegisterVideoMemoryBudgetChangeNotificationEvent(HANDLE event, DWORD *cookie) override {
    if (!event || !cookie) return E_INVALIDARG;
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
    if (hr == E_NOINTERFACE && ppv) {
      if (auto *df = ensure_dxmt_factory()) return df->QueryInterface(riid, ppv);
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
    const LUID cur = primary_adapter_luid();
    if ((luid.LowPart == cur.LowPart && luid.HighPart == cur.HighPart) ||
        (luid.LowPart == kAdapterLuid.LowPart && luid.HighPart == kAdapterLuid.HighPart))
      return EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_UNSPECIFIED, iid, out);
    if (auto *df = ensure_dxmt_factory()) {
      IDXGIFactory4 *f4 = nullptr;
      if (SUCCEEDED(df->QueryInterface(__uuidof(IDXGIFactory4), (void **)&f4)) && f4) {
        HRESULT hr = f4->EnumAdapterByLuid(luid, iid, out);
        f4->Release();
        return hr;
      }
    }
    if (out) *out = nullptr;
    return DXGI_ERROR_NOT_FOUND;
  }
  HRESULT STDMETHODCALLTYPE EnumWarpAdapter(REFIID, void **out) override {
    if (out) *out = nullptr;
    return DXGI_ERROR_NOT_FOUND;
  }

  HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd(IUnknown *device, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1 *desc,
                                                   const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fs_desc, IDXGIOutput *,
                                                   IDXGISwapChain1 **out) override {
    if (!out) return DXGI_ERROR_INVALID_CALL;
    *out = nullptr;
    if (!device || !hwnd || !desc) return DXGI_ERROR_INVALID_CALL;
    ID3D12CommandQueue *q = nullptr;
    if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D12CommandQueue), (void **)&q)) && q) {
      q->Release();
      auto create = d3d12_proc<PFN_d3d12mtl_create_swapchain>("d3d12mtl_create_swapchain");
      if (!create) return DXGI_ERROR_UNSUPPORTED;
      return create(device, static_cast<IDXGIFactory *>(this), hwnd, desc, out);
    }
    if (auto *df = ensure_dxmt_factory()) {
      return df->CreateSwapChainForHwnd(device, hwnd, desc, fs_desc, nullptr, out);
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
      IDXGISwapChain1 *sc1 = nullptr;
      HRESULT hr = CreateSwapChainForHwnd(device, desc->OutputWindow, &d1, nullptr, nullptr, &sc1);
      if (SUCCEEDED(hr)) *out = sc1;
      return hr;
    }
    if (auto *df = ensure_dxmt_factory()) {
      return df->CreateSwapChain(device, desc, out);
    }
    return DXGI_ERROR_UNSUPPORTED;
  }
  HRESULT STDMETHODCALLTYPE CreateSwapChainForComposition(IUnknown *device, const DXGI_SWAP_CHAIN_DESC1 *desc,
                                                          IDXGIOutput *, IDXGISwapChain1 **out) override {
    if (!out) return DXGI_ERROR_INVALID_CALL;
    *out = nullptr;
    if (!device || !desc) return DXGI_ERROR_INVALID_CALL;
    if (auto *df = ensure_dxmt_factory()) {
      return df->CreateSwapChainForComposition(device, desc, nullptr, out);
    }
    return DXGI_ERROR_UNSUPPORTED;
  }

  HRESULT STDMETHODCALLTYPE MakeWindowAssociation(HWND window, UINT flags) override {
    if (flags & ~DXGI_MWA_VALID) return DXGI_ERROR_INVALID_CALL;
    if (!window && flags) return DXGI_ERROR_INVALID_CALL;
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
    *(BOOL *)data = FALSE;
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

} // namespace
} // namespace d3d12mtl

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

// The game's executable is patched as soon as it loads us (most games import dxgi.dll), before its
// DLSS SDK code looks up WinVerifyTrust; the factory calls above catch modules loaded later.
extern "C" BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(instance);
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
