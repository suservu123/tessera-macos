#include "frontend.hpp"
#include "../wine/x64_bridge.hpp"

#include <cstring>

extern "C" HRESULT WINAPI d3d12mtl_on12_export_resource(IUnknown *res_unk, char out_name[64], uint8_t *out_is_buffer,
                                                        uint64_t *out_size, D3D12_RESOURCE_DESC *out_desc,
                                                        D3D12_HEAP_TYPE *out_heap_type) {
  D3D12MTL_X64_FWD(d3d12mtl_on12_export_resource, res_unk, out_name, out_is_buffer, out_size, out_desc, out_heap_type);
  if (!res_unk || !out_name) return E_INVALIDARG;
  ID3D12Resource *res_iface = nullptr;
  if (FAILED(res_unk->QueryInterface(IID_PPV_ARGS(&res_iface))) || !res_iface) return E_INVALIDARG;
  auto *res = static_cast<d3d12mtl::Resource *>(res_iface);
  if (!res->device() || !res->handle()) {
    res_iface->Release();
    return E_INVALIDARG;
  }
  d3dmtl_on12_export_resource a = {};
  a.device = res->device()->handle();
  a.resource = res->handle();
  a.is_buffer = res->is_buffer() ? 1u : 0u;
  uint32_t st = d3d12mtl::backend_call(D3DMTL_CALL_ON12_EXPORT_RESOURCE, &a);
  if (st != D3DMTL_OK) {
    res_iface->Release();
    return E_FAIL;
  }
  std::memcpy(out_name, a.name, 64);
  if (out_is_buffer) *out_is_buffer = res->is_buffer() ? 1u : 0u;
  if (out_size) *out_size = a.length;
  if (out_desc) *out_desc = res->desc();
  if (out_heap_type) {
    D3D12_HEAP_PROPERTIES hp = {};
    if (SUCCEEDED(res_iface->GetHeapProperties(&hp, nullptr))) *out_heap_type = hp.Type;
    else *out_heap_type = D3D12_HEAP_TYPE_DEFAULT;
  }
  res_iface->Release();
  return S_OK;
}

extern "C" HRESULT WINAPI d3d12mtl_on12_export_fence(IUnknown *fence_unk, char out_name[64]) {
  D3D12MTL_X64_FWD(d3d12mtl_on12_export_fence, fence_unk, out_name);
  if (!fence_unk || !out_name) return E_INVALIDARG;
  ID3D12Fence *fence_iface = nullptr;
  if (FAILED(fence_unk->QueryInterface(IID_PPV_ARGS(&fence_iface))) || !fence_iface) return E_INVALIDARG;
  auto *f = static_cast<d3d12mtl::Fence *>(fence_iface);
  if (!f->device() || !f->handle()) {
    fence_iface->Release();
    return E_INVALIDARG;
  }
  d3dmtl_on12_export_fence a = {};
  a.device = f->device()->handle();
  a.event = f->handle();
  uint32_t st = d3d12mtl::backend_call(D3DMTL_CALL_ON12_EXPORT_FENCE, &a);
  fence_iface->Release();
  if (st != D3DMTL_OK) return E_FAIL;
  std::memcpy(out_name, a.name, 64);
  return S_OK;
}
