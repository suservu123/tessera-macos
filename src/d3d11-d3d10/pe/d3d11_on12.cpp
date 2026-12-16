#include "d3d11_on12.hpp"
#include "winemetal_ext.hpp"
#include "com/com_object.hpp"
#include "com/com_pointer.hpp"
#include "dxgi_interfaces.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace dxmt {

extern "C" HRESULT WINAPI D3D11CoreCreateDevice(IDXGIFactory *pFactory, IDXGIAdapter *pAdapter, UINT Flags,
                                                const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels,
                                                ID3D11Device **ppDevice);

namespace {

using fn_on12_export_resource_t = HRESULT(WINAPI *)(IUnknown *, char[64], uint8_t *, uint64_t *, D3D12_RESOURCE_DESC *,
                                                    D3D12_HEAP_TYPE *);
using fn_on12_export_fence_t = HRESULT(WINAPI *)(IUnknown *, char[64]);

fn_on12_export_resource_t resolve_export_resource() {
  static fn_on12_export_resource_t fn = []() -> fn_on12_export_resource_t {
    HMODULE m = GetModuleHandleA("d3d12.dll");
    if (!m) m = GetModuleHandleA("d3d12core.dll");
    if (!m) m = LoadLibraryA("d3d12.dll");
    if (!m) return nullptr;
    return reinterpret_cast<fn_on12_export_resource_t>(
        reinterpret_cast<void *>(GetProcAddress(m, "d3d12mtl_on12_export_resource")));
  }();
  return fn;
}

fn_on12_export_fence_t resolve_export_fence() {
  static fn_on12_export_fence_t fn = []() -> fn_on12_export_fence_t {
    HMODULE m = GetModuleHandleA("d3d12.dll");
    if (!m) m = GetModuleHandleA("d3d12core.dll");
    if (!m) m = LoadLibraryA("d3d12.dll");
    if (!m) return nullptr;
    return reinterpret_cast<fn_on12_export_fence_t>(
        reinterpret_cast<void *>(GetProcAddress(m, "d3d12mtl_on12_export_fence")));
  }();
  return fn;
}

class On12DeviceImpl final : public ID3D11On12Device2 {
public:
  On12DeviceImpl(IMTLDXGIDevice *container, MTLD3D11Device *d3d11_dev, ID3D12Device *device12,
                 ID3D12CommandQueue *queue12, ID3D12Fence *bridge12, ID3D11Fence *bridge11)
      : container_(container),
        d3d11_dev_(d3d11_dev),
        device12_(device12),
        queue12_(queue12),
        bridge12_(bridge12),
        bridge11_(bridge11) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override {
    return container_->QueryInterface(riid, ppvObject);
  }

  ULONG STDMETHODCALLTYPE AddRef() override { return container_->AddRef(); }

  ULONG STDMETHODCALLTYPE Release() override { return container_->Release(); }

  HRESULT STDMETHODCALLTYPE CreateWrappedResource(IUnknown *pResource12, const D3D11_RESOURCE_FLAGS *pFlags11,
                                                  D3D12_RESOURCE_STATES InState, D3D12_RESOURCE_STATES OutState,
                                                  REFIID riid, void **ppResource11) override {
    InitReturnPtr(ppResource11);
    if (!pResource12 || !pFlags11) return E_INVALIDARG;

    Com<ID3D12Resource> res12;
    if (FAILED(pResource12->QueryInterface(IID_PPV_ARGS(&res12))) || !res12) return E_INVALIDARG;

    D3D12_RESOURCE_DESC desc12 = res12->GetDesc();
    if ((pFlags11->BindFlags & D3D11_BIND_RENDER_TARGET) &&
        !(desc12.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
      return E_INVALIDARG;
    }
    if ((pFlags11->BindFlags & D3D11_BIND_DEPTH_STENCIL) &&
        !(desc12.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
      return E_INVALIDARG;
    }
    if ((pFlags11->BindFlags & D3D11_BIND_UNORDERED_ACCESS) &&
        !(desc12.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
      return E_INVALIDARG;
    }
    if ((pFlags11->BindFlags & D3D11_BIND_SHADER_RESOURCE) &&
        (desc12.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) {
      return E_INVALIDARG;
    }

    auto fn_exp = resolve_export_resource();
    if (!fn_exp) return E_FAIL;

    char name[64] = {};
    uint8_t is_buffer = 0;
    uint64_t buf_size = 0;
    D3D12_RESOURCE_DESC exp_desc = {};
    D3D12_HEAP_TYPE heap_type = D3D12_HEAP_TYPE_DEFAULT;
    HRESULT hr = fn_exp(res12.ptr(), name, &is_buffer, &buf_size, &exp_desc, &heap_type);
    if (FAILED(hr)) return hr;

    Com<ID3D11Resource> res11;
    obj_handle_t mtl_dev = d3d11_dev_->GetMTLDevice();
    if (is_buffer) {
      WMTBufferInfo binfo = {};
      obj_handle_t mtl_buf = WMTInteropLookupBuffer(mtl_dev, name, &binfo);
      if (!mtl_buf) return E_FAIL;
      D3D11_BUFFER_DESC bdesc = {};
      bdesc.ByteWidth = (UINT)desc12.Width;
      bdesc.Usage = D3D11_USAGE_DEFAULT;
      bdesc.BindFlags = pFlags11->BindFlags;
      bdesc.CPUAccessFlags = pFlags11->CPUAccessFlags;
      bdesc.MiscFlags = pFlags11->MiscFlags;
      bdesc.StructureByteStride = pFlags11->StructureByteStride;
      hr = CreateOn12WrappedBuffer(d3d11_dev_, &bdesc, mtl_buf, binfo, __uuidof(ID3D11Resource),
                                   reinterpret_cast<void **>(&res11));
    } else if (desc12.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
      WMTTextureInfo tinfo = {};
      obj_handle_t mtl_tex = WMTInteropLookupTexture(mtl_dev, name, &tinfo);
      if (!mtl_tex) return E_FAIL;
      D3D11_TEXTURE2D_DESC1 tdesc = {};
      tdesc.Width = (UINT)desc12.Width;
      tdesc.Height = desc12.Height;
      tdesc.MipLevels = desc12.MipLevels ? desc12.MipLevels : 1u;
      tdesc.ArraySize = desc12.DepthOrArraySize ? desc12.DepthOrArraySize : 1u;
      tdesc.Format = desc12.Format;
      tdesc.SampleDesc = desc12.SampleDesc;
      tdesc.Usage = D3D11_USAGE_DEFAULT;
      tdesc.BindFlags = pFlags11->BindFlags;
      tdesc.CPUAccessFlags = pFlags11->CPUAccessFlags;
      tdesc.MiscFlags = pFlags11->MiscFlags;
      tdesc.TextureLayout = D3D11_TEXTURE_LAYOUT_UNDEFINED;
      hr = CreateOn12WrappedTexture2D(d3d11_dev_, &tdesc, mtl_tex, tinfo, __uuidof(ID3D11Resource),
                                      reinterpret_cast<void **>(&res11));
    } else {
      return E_INVALIDARG;
    }

    if (FAILED(hr) || !res11) return FAILED(hr) ? hr : E_FAIL;

    {
      std::lock_guard<std::mutex> lk(mu_);
      wrapped_[res11.ptr()] = res12;
    }

    sync_12_to_11(queue12_.ptr());

    if (!ppResource11) return S_FALSE;
    return res11->QueryInterface(riid, ppResource11);
  }

  void STDMETHODCALLTYPE ReleaseWrappedResources(ID3D11Resource *const *ppResources, UINT NumResources) override {
    if (!ppResources || NumResources == 0) return;
    sync_11_to_12(queue12_.ptr(), true);
  }

  void STDMETHODCALLTYPE AcquireWrappedResources(ID3D11Resource *const *ppResources, UINT NumResources) override {
    if (!ppResources || NumResources == 0) return;
    sync_12_to_11(queue12_.ptr());
  }

  HRESULT STDMETHODCALLTYPE GetD3D12Device(REFIID riid, ID3D12Device **ppvDevice) override {
    if (!ppvDevice) return E_POINTER;
    *ppvDevice = nullptr;
    return device12_->QueryInterface(riid, reinterpret_cast<void **>(ppvDevice));
  }

  HRESULT STDMETHODCALLTYPE UnwrapUnderlyingResource(ID3D11Resource *pResource11, ID3D12CommandQueue *pCommandQueue,
                                                     REFIID riid, void **ppvResource12) override {
    InitReturnPtr(ppvResource12);
    if (!pResource11 || !pCommandQueue || !ppvResource12) return E_INVALIDARG;
    Com<ID3D11Resource> key;
    if (FAILED(pResource11->QueryInterface(IID_PPV_ARGS(&key))) || !key) return E_INVALIDARG;
    Com<ID3D12Resource> res12;
    {
      std::lock_guard<std::mutex> lk(mu_);
      auto it = wrapped_.find(key.ptr());
      if (it == wrapped_.end()) return E_INVALIDARG;
      res12 = it->second;
    }
    sync_11_to_12(pCommandQueue, true);
    return res12->QueryInterface(riid, ppvResource12);
  }

  HRESULT STDMETHODCALLTYPE ReturnUnderlyingResource(ID3D11Resource *pResource11, UINT NumSync,
                                                     UINT64 *pSignalValues, ID3D12Fence **ppFences) override {
    if (!pResource11) return E_INVALIDARG;
    if (NumSync > 0 && (!pSignalValues || !ppFences)) return E_INVALIDARG;
    Com<ID3D11Resource> key;
    if (FAILED(pResource11->QueryInterface(IID_PPV_ARGS(&key))) || !key) return E_INVALIDARG;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (wrapped_.find(key.ptr()) == wrapped_.end()) return E_INVALIDARG;
    }
    auto fn_exp = resolve_export_fence();
    if (!fn_exp) return E_FAIL;
    IMTLD3D11DeviceContext *ctx = d3d11_dev_->GetImmediateContextPrivate();
    if (!ctx) return E_FAIL;
    for (UINT i = 0; i < NumSync; i++) {
      if (!ppFences[i]) return E_INVALIDARG;
      char ev_name[64] = {};
      HRESULT hr = fn_exp(ppFences[i], ev_name);
      if (FAILED(hr)) return hr;
      WMT::Reference<WMT::SharedEvent> ev(WMTInteropLookupEvent(ev_name));
      if (!ev) return E_FAIL;
      Com<ID3D11Fence> f11;
      hr = CreateFenceFromSharedEvent(d3d11_dev_, std::move(ev), &f11);
      if (FAILED(hr) || !f11) return FAILED(hr) ? hr : E_FAIL;
      ctx->Wait(f11.ptr(), pSignalValues[i]);
    }
    return S_OK;
  }

private:
  void sync_12_to_11(ID3D12CommandQueue *q) {
    if (!q || !bridge12_ || !bridge11_) return;
    IMTLD3D11DeviceContext *ctx = d3d11_dev_->GetImmediateContextPrivate();
    if (!ctx) return;
    uint64_t val = bridge_seq_.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    q->Signal(bridge12_.ptr(), val);
    ctx->Wait(bridge11_.ptr(), val);
  }

  void sync_11_to_12(ID3D12CommandQueue *q, bool do_flush) {
    if (!q || !bridge12_ || !bridge11_) return;
    IMTLD3D11DeviceContext *ctx = d3d11_dev_->GetImmediateContextPrivate();
    if (!ctx) return;
    uint64_t val = bridge_seq_.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    ctx->Signal(bridge11_.ptr(), val);
    if (do_flush) ctx->Flush();
    q->Wait(bridge12_.ptr(), val);
  }

  IMTLDXGIDevice *container_;
  MTLD3D11Device *d3d11_dev_;
  Com<ID3D12Device> device12_;
  Com<ID3D12CommandQueue> queue12_;
  Com<ID3D12Fence> bridge12_;
  Com<ID3D11Fence> bridge11_;
  std::atomic<uint64_t> bridge_seq_{0u};
  std::mutex mu_;
  std::unordered_map<ID3D11Resource *, Com<ID3D12Resource>> wrapped_;
};

std::mutex g_on12_mu;
std::atomic<uint32_t> g_on12_count{0u};
std::unordered_map<IMTLDXGIDevice *, std::unique_ptr<On12DeviceImpl>> g_on12_map;

}

HRESULT On12QueryInterface(IMTLDXGIDevice *container, REFIID riid, void **ppvObject) {
  if (g_on12_count.load(std::memory_order_acquire) == 0u) return E_NOINTERFACE;
  if (riid != __uuidof(ID3D11On12Device) && riid != __uuidof(ID3D11On12Device1) &&
      riid != __uuidof(ID3D11On12Device2)) {
    return E_NOINTERFACE;
  }
  std::lock_guard<std::mutex> lk(g_on12_mu);
  auto it = g_on12_map.find(container);
  if (it == g_on12_map.end() || !it->second) return E_NOINTERFACE;
  container->AddRef();
  *ppvObject = static_cast<ID3D11On12Device2 *>(it->second.get());
  return S_OK;
}

void On12DetachDevice(IMTLDXGIDevice *container) {
  if (g_on12_count.load(std::memory_order_acquire) == 0u) return;
  std::unique_ptr<On12DeviceImpl> victim;
  {
    std::lock_guard<std::mutex> lk(g_on12_mu);
    auto it = g_on12_map.find(container);
    if (it != g_on12_map.end()) {
      victim = std::move(it->second);
      g_on12_map.erase(it);
      g_on12_count.fetch_sub(1u, std::memory_order_release);
    }
  }
}

HRESULT D3D11On12CreateDeviceImpl(IUnknown *pDevice, UINT Flags, const D3D_FEATURE_LEVEL *pFeatureLevels,
                                  UINT FeatureLevels, IUnknown *const *ppCommandQueues, UINT NumQueues,
                                  UINT NodeMask, ID3D11Device **ppDevice,
                                  ID3D11DeviceContext **ppImmediateContext,
                                  D3D_FEATURE_LEVEL *pChosenFeatureLevel) {
  InitReturnPtr(ppDevice);
  InitReturnPtr(ppImmediateContext);
  if (pChosenFeatureLevel) *pChosenFeatureLevel = D3D_FEATURE_LEVEL(0);

  if (!pDevice || !ppCommandQueues || NumQueues == 0 || !ppCommandQueues[0]) return E_INVALIDARG;

  Com<ID3D12Device> device12;
  if (FAILED(pDevice->QueryInterface(IID_PPV_ARGS(&device12))) || !device12) return E_INVALIDARG;

  Com<ID3D12CommandQueue> queue12;
  if (FAILED(ppCommandQueues[0]->QueryInterface(IID_PPV_ARGS(&queue12))) || !queue12) return E_INVALIDARG;

  static const D3D_FEATURE_LEVEL kAllLevels[] = {
      D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0,
      D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
      D3D_FEATURE_LEVEL_10_0, D3D_FEATURE_LEVEL_9_3,  D3D_FEATURE_LEVEL_9_2,
      D3D_FEATURE_LEVEL_9_1,
  };
  D3D12_FEATURE_DATA_FEATURE_LEVELS fl_query = {};
  fl_query.NumFeatureLevels = (UINT)(sizeof(kAllLevels) / sizeof(kAllLevels[0]));
  fl_query.pFeatureLevelsRequested = kAllLevels;
  D3D_FEATURE_LEVEL d3d12_max = D3D_FEATURE_LEVEL_12_0;
  if (SUCCEEDED(device12->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &fl_query, sizeof(fl_query))) &&
      fl_query.MaxSupportedFeatureLevel) {
    d3d12_max = fl_query.MaxSupportedFeatureLevel;
  }

  std::vector<D3D_FEATURE_LEVEL> filtered;
  if (pFeatureLevels && FeatureLevels > 0) {
    for (UINT i = 0; i < FeatureLevels; i++) {
      if (pFeatureLevels[i] <= d3d12_max) filtered.push_back(pFeatureLevels[i]);
    }
  } else {
    for (D3D_FEATURE_LEVEL lv : kAllLevels) {
      if (lv <= d3d12_max) filtered.push_back(lv);
    }
  }
  if (filtered.empty()) return E_INVALIDARG;

  Com<IDXGIFactory1> factory;
  HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
  if (FAILED(hr) || !factory) return FAILED(hr) ? hr : E_FAIL;

  LUID want_luid = device12->GetAdapterLuid();
  Com<IDXGIAdapter> adapter;
  Com<IDXGIAdapter> fallback;
  for (UINT i = 0;; i++) {
    Com<IDXGIAdapter> cand;
    if (FAILED(factory->EnumAdapters(i, &cand))) break;
    if (!fallback) fallback = cand;
    DXGI_ADAPTER_DESC adesc = {};
    if (SUCCEEDED(cand->GetDesc(&adesc)) && adesc.AdapterLuid.LowPart == want_luid.LowPart &&
        adesc.AdapterLuid.HighPart == want_luid.HighPart) {
      adapter = cand;
      break;
    }
  }
  if (!adapter) adapter = fallback;
  if (!adapter) return E_FAIL;

  Com<ID3D11Device> dev11;
  hr = D3D11CoreCreateDevice(factory.ptr(), adapter.ptr(), Flags, filtered.data(), (UINT)filtered.size(), &dev11);
  if (FAILED(hr) || !dev11) return FAILED(hr) ? hr : E_FAIL;

  Com<IMTLDXGIDevice> container;
  if (FAILED(dev11->QueryInterface(IID_PPV_ARGS(&container))) || !container) return E_FAIL;
  auto *mtl_dev11 = static_cast<MTLD3D11Device *>(dev11.ptr());

  Com<ID3D12Fence> bridge12;
  hr = device12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&bridge12));
  if (FAILED(hr) || !bridge12) return FAILED(hr) ? hr : E_FAIL;

  auto fn_exp_fence = resolve_export_fence();
  if (!fn_exp_fence) return E_FAIL;
  char ev_name[64] = {};
  hr = fn_exp_fence(bridge12.ptr(), ev_name);
  if (FAILED(hr)) return hr;

  WMT::Reference<WMT::SharedEvent> bridge_ev(WMTInteropLookupEvent(ev_name));
  if (!bridge_ev) return E_FAIL;

  Com<ID3D11Fence> bridge11;
  hr = CreateFenceFromSharedEvent(mtl_dev11, std::move(bridge_ev), &bridge11);
  if (FAILED(hr) || !bridge11) return FAILED(hr) ? hr : E_FAIL;

  {
    std::lock_guard<std::mutex> lk(g_on12_mu);
    g_on12_map[container.ptr()] =
        std::make_unique<On12DeviceImpl>(container.ptr(), mtl_dev11, device12.ptr(), queue12.ptr(), bridge12.ptr(),
                                         bridge11.ptr());
    g_on12_count.fetch_add(1u, std::memory_order_release);
  }

  if (pChosenFeatureLevel) *pChosenFeatureLevel = dev11->GetFeatureLevel();
  if (ppDevice) *ppDevice = dev11.ref();
  if (ppImmediateContext) dev11->GetImmediateContext(ppImmediateContext);
  if (!ppDevice && !ppImmediateContext) return S_FALSE;
  return S_OK;
}

}
