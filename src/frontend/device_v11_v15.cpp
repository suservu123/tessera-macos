#include "device_v11_v15.hpp"
#include "desc_sidecar.hpp"
#include "castable_validate.hpp"
#include "dxbc_validate.hpp"
#include "format_caps.hpp"
#include "heap_import.hpp"
#include "query_stats.hpp"
#include "view_validate.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace d3d12mtl {

namespace {

std::string wide_to_utf8(const wchar_t *w) {
  std::string out;
  if (!w) return out;
  for (; *w; ++w) {
    uint32_t cp = static_cast<uint32_t>(*w);
    if (cp < 0x80u) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
      out.push_back(static_cast<char>(0xc0u | (cp >> 6)));
      out.push_back(static_cast<char>(0x80u | (cp & 0x3fu)));
    } else {
      out.push_back(static_cast<char>(0xe0u | (cp >> 12)));
      out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3fu)));
      out.push_back(static_cast<char>(0x80u | (cp & 0x3fu)));
    }
  }
  return out;
}

uint32_t float_bits_v11(float f) {
  uint32_t u = 0;
  memcpy(&u, &f, 4);
  return u;
}

struct TrimEntry {
  Device *dev = nullptr;
  D3D12_PFN_TRIM_NOTIFICATION_CALLBACK fn = nullptr;
  void *ctx = nullptr;
};

std::mutex &trim_lock() {
  static auto *m = new std::mutex;
  return *m;
}

std::unordered_map<DWORD, TrimEntry> &trim_map() {
  static auto *m = new std::unordered_map<DWORD, TrimEntry>;
  return *m;
}

std::atomic<DWORD> g_trim_cookie{1};

bool valid_query_type_for_heap(D3D12_QUERY_HEAP_TYPE ht, D3D12_QUERY_TYPE qt) {
  switch (ht) {
  case D3D12_QUERY_HEAP_TYPE_OCCLUSION:
    return qt == D3D12_QUERY_TYPE_OCCLUSION || qt == D3D12_QUERY_TYPE_BINARY_OCCLUSION;
  case D3D12_QUERY_HEAP_TYPE_TIMESTAMP:
  case D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP:
    return qt == D3D12_QUERY_TYPE_TIMESTAMP;
  case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS:
    return qt == D3D12_QUERY_TYPE_PIPELINE_STATISTICS;
  case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1:
    return qt == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1;
  case D3D12_QUERY_HEAP_TYPE_SO_STATISTICS:
    return qt == D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 || qt == D3D12_QUERY_TYPE_SO_STATISTICS_STREAM1 ||
           qt == D3D12_QUERY_TYPE_SO_STATISTICS_STREAM2 || qt == D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3;
  default:
    return false;
  }
}

size_t query_result_stride(D3D12_QUERY_TYPE qt) {
  switch (qt) {
  case D3D12_QUERY_TYPE_OCCLUSION:
  case D3D12_QUERY_TYPE_BINARY_OCCLUSION:
  case D3D12_QUERY_TYPE_TIMESTAMP:
    return sizeof(UINT64);
  case D3D12_QUERY_TYPE_PIPELINE_STATISTICS:
    return sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
  case D3D12_QUERY_TYPE_PIPELINE_STATISTICS1:
    return sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1);
  case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0:
  case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM1:
  case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM2:
  case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3:
    return sizeof(D3D12_QUERY_DATA_SO_STATISTICS);
  default:
    return 0;
  }
}

bool valid_sampler2_desc(const D3D12_SAMPLER_DESC2 *d) {
  if (!d) return false;
  if ((d->Flags & ~(D3D12_SAMPLER_FLAG_UINT_BORDER_COLOR | D3D12_SAMPLER_FLAG_NON_NORMALIZED_COORDINATES)) != 0)
    return false;
  if (d->AddressU < 1 || d->AddressU > 5 || d->AddressV < 1 || d->AddressV > 5 || d->AddressW < 1 || d->AddressW > 5)
    return false;
  if (d->Flags & D3D12_SAMPLER_FLAG_NON_NORMALIZED_COORDINATES) {
    auto ok_addr = [](D3D12_TEXTURE_ADDRESS_MODE m) {
      return m == D3D12_TEXTURE_ADDRESS_MODE_CLAMP || m == D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    };
    if (!ok_addr(d->AddressU) || !ok_addr(d->AddressV)) return false;
    if (d->MipLODBias != 0.0f || d->MinLOD != 0.0f || d->MaxLOD != 0.0f) return false;
  }
  return true;
}

}

RdatRsLookup extract_rootsig_from_rdat(const uint8_t *blob, size_t size, const wchar_t *subobject_name,
                                       const uint8_t **out_rts0, size_t *out_size) {
  if (out_rts0) *out_rts0 = nullptr;
  if (out_size) *out_size = 0;
  if (!blob || size < 32 || memcmp(blob, "DXBC", 4) != 0) return RdatRsLookup::Invalid;
  const size_t eff = dxbc_effective_size(blob, size);
  if (eff < 32) return RdatRsLookup::Invalid;
  uint32_t parts = 0;
  memcpy(&parts, blob + 28, 4);
  if (parts == 0 || 32ull + (uint64_t)parts * 4 > eff) return RdatRsLookup::NotFound;

  const uint8_t *rdat = nullptr;
  size_t rdat_sz = 0;
  for (uint32_t i = 0; i < parts; i++) {
    uint32_t off = 0, psz = 0;
    memcpy(&off, blob + 32 + i * 4, 4);
    if ((uint64_t)off + 8 > eff) return RdatRsLookup::Invalid;
    memcpy(&psz, blob + off + 4, 4);
    if ((uint64_t)off + 8 + psz > eff) return RdatRsLookup::Invalid;
    if (memcmp(blob + off, "RDAT", 4) == 0) {
      rdat = blob + off + 8;
      rdat_sz = psz;
      break;
    }
  }
  if (!rdat || rdat_sz < 8) return RdatRsLookup::NotFound;

  uint32_t ver = 0, pcnt = 0;
  memcpy(&ver, rdat, 4);
  memcpy(&pcnt, rdat + 4, 4);
  if (ver < 0x10u || pcnt == 0 || 8ull + (uint64_t)pcnt * 4 > rdat_sz) return RdatRsLookup::Invalid;

  const uint8_t *str_buf = nullptr;
  size_t str_sz = 0;
  const uint8_t *raw_buf = nullptr;
  size_t raw_sz = 0;
  const uint8_t *sub_buf = nullptr;
  size_t sub_sz = 0;
  for (uint32_t i = 0; i < pcnt; i++) {
    uint32_t po = 0;
    memcpy(&po, rdat + 8 + i * 4, 4);
    if ((uint64_t)po + 8 > rdat_sz) return RdatRsLookup::Invalid;
    uint32_t pt = 0, ps = 0;
    memcpy(&pt, rdat + po, 4);
    memcpy(&ps, rdat + po + 4, 4);
    if ((uint64_t)po + 8 + ps > rdat_sz) return RdatRsLookup::Invalid;
    const uint8_t *body = rdat + po + 8;
    if (pt == 1u) {
      str_buf = body;
      str_sz = ps;
    } else if (pt == 5u) {
      raw_buf = body;
      raw_sz = ps;
    } else if (pt == 6u) {
      sub_buf = body;
      sub_sz = ps;
    }
  }
  if (!sub_buf || !raw_buf || sub_sz < 8) return RdatRsLookup::NotFound;

  uint32_t count = 0, stride = 0;
  memcpy(&count, sub_buf, 4);
  memcpy(&stride, sub_buf + 4, 4);
  if (stride < 16 || 8ull + (uint64_t)count * stride > sub_sz) return RdatRsLookup::Invalid;

  const bool want_named = subobject_name != nullptr;
  const std::string want = wide_to_utf8(subobject_name);
  const uint8_t *found_ptr = nullptr;
  size_t found_sz = 0;
  uint32_t matches = 0;

  for (uint32_t i = 0; i < count; i++) {
    const uint8_t *rec = sub_buf + 8 + (size_t)i * stride;
    uint32_t kind = 0, name_off = 0, raw_off = 0, raw_len = 0;
    memcpy(&kind, rec + 0, 4);
    memcpy(&name_off, rec + 4, 4);
    memcpy(&raw_off, rec + 8, 4);
    memcpy(&raw_len, rec + 12, 4);
    if (!want_named) {
      if (kind != 1u) continue;
    } else {
      if (kind != 1u && kind != 2u) continue;
      if (!str_buf || name_off >= str_sz) continue;
      const char *nm = reinterpret_cast<const char *>(str_buf + name_off);
      const void *nul = memchr(nm, 0, str_sz - name_off);
      if (!nul) continue;
      const size_t nlen = static_cast<size_t>(static_cast<const char *>(nul) - nm);
      if (nlen != want.size() || memcmp(nm, want.data(), nlen) != 0) continue;
    }
    if ((uint64_t)raw_off + raw_len > raw_sz || raw_len < 24) return RdatRsLookup::Invalid;
    found_ptr = raw_buf + raw_off;
    found_sz = raw_len;
    matches++;
  }
  if (matches == 0) return RdatRsLookup::NotFound;
  if (matches > 1) return RdatRsLookup::Ambiguous;
  if (out_rts0) *out_rts0 = found_ptr;
  if (out_size) *out_size = found_sz;
  return RdatRsLookup::Ok;
}

std::vector<uint8_t> wrap_rts0_in_dxbc(const uint8_t *rts0, size_t rts0_size) {
  const uint32_t part_off = 36u;
  const uint32_t total = part_off + 8u + static_cast<uint32_t>(rts0_size);
  std::vector<uint8_t> out(total, 0);
  memcpy(out.data(), "DXBC", 4);
  const uint32_t one = 1u;
  memcpy(out.data() + 20, &one, 4);
  memcpy(out.data() + 24, &total, 4);
  memcpy(out.data() + 28, &one, 4);
  memcpy(out.data() + 32, &part_off, 4);
  memcpy(out.data() + part_off, "RTS0", 4);
  const uint32_t rsz = static_cast<uint32_t>(rts0_size);
  memcpy(out.data() + part_off + 4, &rsz, 4);
  if (rts0_size) memcpy(out.data() + part_off + 8, rts0, rts0_size);
  auto digest = compute_dxbc_retail_hash(out.data(), out.size());
  memcpy(out.data() + 4, digest.data(), 16);
  return out;
}

void unregister_all_trim_callbacks(Device *dev) {
  std::lock_guard<std::mutex> g(trim_lock());
  for (auto it = trim_map().begin(); it != trim_map().end();) {
    if (it->second.dev == dev) it = trim_map().erase(it);
    else ++it;
  }
}

void STDMETHODCALLTYPE Device::CreateSampler2(const D3D12_SAMPLER_DESC2 *desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
  auto *d = reinterpret_cast<d3dmtl_descriptor *>(dest.ptr);
  if (!d) return;
  memset(d, 0, sizeof(*d));
  sidecar_clear_slot(dest);
  if (!valid_sampler2_desc(desc)) return;
  d3dmtl_sampler_create a = {};
  a.device = handle();
  a.filter = desc->Filter;
  a.address_u = desc->AddressU;
  a.address_v = desc->AddressV;
  a.address_w = desc->AddressW;
  a.mip_lod_bias = desc->MipLODBias;
  a.max_anisotropy = desc->MaxAnisotropy;
  a.comparison = desc->ComparisonFunc;
  memcpy(a.border_color, desc->FloatBorderColor, sizeof(a.border_color));
  a.min_lod = desc->MinLOD;
  a.max_lod = desc->MaxLOD;
  a.pad = static_cast<uint32_t>(desc->Flags) & 3u;
  if (backend_call(D3DMTL_CALL_SAMPLER_CREATE, &a) != D3DMTL_OK) return;
  d->gpu_va = a.resource_id;
  d->metadata = float_bits_v11(desc->MipLODBias);
  sidecar_write_sampler2(dest, desc);
}

static bool validate_castable_list(UINT num_descs, const D3D12_RESOURCE_DESC1 *descs, const UINT32 *num_castable,
                                   const DXGI_FORMAT *const *castable) {
  if (!num_descs || !descs) return false;
  for (UINT i = 0; i < num_descs; i++) {
    const UINT32 cnt = num_castable ? num_castable[i] : 0;
    const DXGI_FORMAT *list = (cnt > 0 && castable) ? castable[i] : nullptr;
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = descs[i].Dimension;
    d.Alignment = descs[i].Alignment;
    d.Width = descs[i].Width;
    d.Height = descs[i].Height;
    d.DepthOrArraySize = descs[i].DepthOrArraySize;
    d.MipLevels = descs[i].MipLevels;
    d.Format = descs[i].Format;
    d.SampleDesc = descs[i].SampleDesc;
    d.Layout = descs[i].Layout;
    d.Flags = descs[i].Flags;
    if (!validate_castable_resource(d, D3D12_BARRIER_LAYOUT_UNDEFINED, false, cnt, list)) return false;
  }
  return true;
}

#if defined(_MSC_VER) || !defined(_WIN32)
D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE Device::GetResourceAllocationInfo3(
    UINT visibleMask, UINT numResourceDescs, const D3D12_RESOURCE_DESC1 *pResourceDescs,
    const UINT32 *pNumCastableFormats, const DXGI_FORMAT *const *ppCastableFormats,
    D3D12_RESOURCE_ALLOCATION_INFO1 *pResourceAllocationInfo1) {
  if (!validate_castable_list(numResourceDescs, pResourceDescs, pNumCastableFormats, ppCastableFormats))
    return {UINT64_MAX, 0};
  return GetResourceAllocationInfo2(visibleMask, numResourceDescs, pResourceDescs, pResourceAllocationInfo1);
}
#else
D3D12_RESOURCE_ALLOCATION_INFO *STDMETHODCALLTYPE Device::GetResourceAllocationInfo3(
    D3D12_RESOURCE_ALLOCATION_INFO *RetVal, UINT visibleMask, UINT numResourceDescs,
    const D3D12_RESOURCE_DESC1 *pResourceDescs, const UINT32 *pNumCastableFormats,
    const DXGI_FORMAT *const *ppCastableFormats, D3D12_RESOURCE_ALLOCATION_INFO1 *pResourceAllocationInfo1) {
  if (!validate_castable_list(numResourceDescs, pResourceDescs, pNumCastableFormats, ppCastableFormats)) {
    *RetVal = {UINT64_MAX, 0};
    return RetVal;
  }
  return GetResourceAllocationInfo2(RetVal, visibleMask, numResourceDescs, pResourceDescs, pResourceAllocationInfo1);
}
#endif

HRESULT STDMETHODCALLTYPE Device::OpenExistingHeapFromAddress1(const void *pAddress, SIZE_T size, REFIID riid,
                                                               void **ppvHeap) {
  return open_existing_heap_from_address_sized(this, pAddress, size, riid, ppvHeap);
}

HRESULT STDMETHODCALLTYPE Device::CreateRootSignatureFromSubobjectInLibrary(UINT nodeMask, const void *pLibraryBlob,
                                                                            SIZE_T blobLengthInBytes,
                                                                            LPCWSTR subobjectName, REFIID riid,
                                                                            void **ppvRootSignature) {
  if (ppvRootSignature) *ppvRootSignature = nullptr;
  if (!pLibraryBlob || blobLengthInBytes < 32) return E_INVALIDARG;
  if (FAILED(GetDeviceRemovedReason())) return GetDeviceRemovedReason();
  if (!validate_dxbc_container(pLibraryBlob, blobLengthInBytes, experimental_shaders())) return E_INVALIDARG;
  const uint8_t *rts0 = nullptr;
  size_t rts0_sz = 0;
  RdatRsLookup st = extract_rootsig_from_rdat(static_cast<const uint8_t *>(pLibraryBlob), blobLengthInBytes,
                                              subobjectName, &rts0, &rts0_sz);
  if (st != RdatRsLookup::Ok || !rts0) return E_INVALIDARG;
  auto wrapped = wrap_rts0_in_dxbc(rts0, rts0_sz);
  return CreateRootSignature(nodeMask, wrapped.data(), wrapped.size(), riid, ppvRootSignature);
}

HRESULT STDMETHODCALLTYPE Device::RegisterTrimNotificationCallback(D3D12_REGISTER_TRIM_NOTIFICATION *pData) {
  if (FAILED(GetDeviceRemovedReason())) return GetDeviceRemovedReason();
  if (!pData || !pData->pfnCallback) return E_INVALIDARG;
  DWORD cookie = g_trim_cookie.fetch_add(1, std::memory_order_relaxed);
  if (cookie == 0) cookie = g_trim_cookie.fetch_add(1, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> g(trim_lock());
    trim_map()[cookie] = {this, pData->pfnCallback, pData->pContext};
  }
  pData->CallbackCookie = cookie;
  return S_OK;
}

HRESULT STDMETHODCALLTYPE Device::UnregisterTrimNotificationCallback(DWORD CallbackCookie) {
  if (FAILED(GetDeviceRemovedReason())) return GetDeviceRemovedReason();
  if (CallbackCookie == 0) return E_INVALIDARG;
  std::lock_guard<std::mutex> g(trim_lock());
  auto it = trim_map().find(CallbackCookie);
  if (it == trim_map().end() || it->second.dev != this) return E_INVALIDARG;
  trim_map().erase(it);
  return S_OK;
}

HRESULT STDMETHODCALLTYPE Device::TryCreateShaderResourceView(ID3D12Resource *pResource,
                                                              const D3D12_SHADER_RESOURCE_VIEW_DESC *pDesc,
                                                              D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) {
  if (FAILED(GetDeviceRemovedReason())) return GetDeviceRemovedReason();
  if (!DestDescriptor.ptr) return E_INVALIDARG;
  if (!pResource && !pDesc) return E_INVALIDARG;
  if (pDesc && pDesc->Format != DXGI_FORMAT_UNKNOWN && !is_valid_dxgi_format_enum(pDesc->Format)) return E_INVALIDARG;
  if (pResource) {
    auto *r = static_cast<Resource *>(pResource);
    if (r->desc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
      if (!pDesc) return E_INVALIDARG;
    } else {
      uint32_t lvl0 = 0, nlvl = 0, sl0 = 0, nsl = 0;
      DXGI_FORMAT resolved = DXGI_FORMAT_UNKNOWN;
      if (!validate_texture_srv(r, pDesc, lvl0, nlvl, sl0, nsl, resolved)) return E_INVALIDARG;
    }
  }
  CreateShaderResourceView(pResource, pDesc, DestDescriptor);
  return S_OK;
}

HRESULT STDMETHODCALLTYPE Device::TryCreateUnorderedAccessView(ID3D12Resource *pResource,
                                                               ID3D12Resource *pCounterResource,
                                                               const D3D12_UNORDERED_ACCESS_VIEW_DESC *pDesc,
                                                               D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) {
  if (FAILED(GetDeviceRemovedReason())) return GetDeviceRemovedReason();
  if (!DestDescriptor.ptr) return E_INVALIDARG;
  if (!pResource && !pDesc) return E_INVALIDARG;
  if (pDesc && pDesc->Format != DXGI_FORMAT_UNKNOWN && !is_valid_dxgi_format_enum(pDesc->Format)) return E_INVALIDARG;
  if (pResource) {
    auto *r = static_cast<Resource *>(pResource);
    if (!(r->desc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return E_INVALIDARG;
    if (r->desc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
      uint32_t lvl = 0, sl0 = 0, nsl = 0;
      DXGI_FORMAT resolved = DXGI_FORMAT_UNKNOWN;
      if (!validate_texture_uav(r, pDesc, lvl, sl0, nsl, resolved)) return E_INVALIDARG;
    }
  }
  CreateUnorderedAccessView(pResource, pCounterResource, pDesc, DestDescriptor);
  return S_OK;
}

HRESULT STDMETHODCALLTYPE Device::TryCreateConstantBufferView(const D3D12_CONSTANT_BUFFER_VIEW_DESC *pDesc,
                                                              D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) {
  if (FAILED(GetDeviceRemovedReason())) return GetDeviceRemovedReason();
  if (!DestDescriptor.ptr) return E_INVALIDARG;
  if (pDesc && (pDesc->SizeInBytes & 255u) != 0) return E_INVALIDARG;
  CreateConstantBufferView(pDesc, DestDescriptor);
  return S_OK;
}

HRESULT STDMETHODCALLTYPE Device::TryCreateSampler2(const D3D12_SAMPLER_DESC2 *pDesc,
                                                    D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) {
  if (FAILED(GetDeviceRemovedReason())) return GetDeviceRemovedReason();
  if (!DestDescriptor.ptr || !valid_sampler2_desc(pDesc)) return E_INVALIDARG;
  CreateSampler2(pDesc, DestDescriptor);
  return S_OK;
}

HRESULT STDMETHODCALLTYPE Device::TryCreateRenderTargetView(ID3D12Resource *pResource,
                                                            const D3D12_RENDER_TARGET_VIEW_DESC *pDesc,
                                                            D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) {
  if (FAILED(GetDeviceRemovedReason())) return GetDeviceRemovedReason();
  if (!DestDescriptor.ptr) return E_INVALIDARG;
  if (!pResource && !pDesc) return E_INVALIDARG;
  if (pDesc && pDesc->Format != DXGI_FORMAT_UNKNOWN && !is_valid_dxgi_format_enum(pDesc->Format)) return E_INVALIDARG;
  if (pResource) {
    auto *r = static_cast<Resource *>(pResource);
    if (!(r->desc().Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) return E_INVALIDARG;
    if (r->desc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
      uint32_t lvl = 0, sl0 = 0, nsl = 0;
      DXGI_FORMAT resolved = DXGI_FORMAT_UNKNOWN;
      if (!validate_texture_rtv(r, pDesc, lvl, sl0, nsl, resolved)) return E_INVALIDARG;
    }
  }
  CreateRenderTargetView(pResource, pDesc, DestDescriptor);
  return S_OK;
}

HRESULT STDMETHODCALLTYPE Device::TryCreateDepthStencilView(ID3D12Resource *pResource,
                                                            const D3D12_DEPTH_STENCIL_VIEW_DESC *pDesc,
                                                            D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) {
  if (FAILED(GetDeviceRemovedReason())) return GetDeviceRemovedReason();
  if (!DestDescriptor.ptr) return E_INVALIDARG;
  if (!pResource && !pDesc) return E_INVALIDARG;
  if (pDesc && pDesc->Format != DXGI_FORMAT_UNKNOWN && !is_valid_dxgi_format_enum(pDesc->Format)) return E_INVALIDARG;
  if (pResource) {
    auto *r = static_cast<Resource *>(pResource);
    if (!(r->desc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) return E_INVALIDARG;
    uint32_t lvl = 0, sl0 = 0, nsl = 0;
    DXGI_FORMAT resolved = DXGI_FORMAT_UNKNOWN;
    if (!validate_texture_dsv(r, pDesc, lvl, sl0, nsl, resolved)) return E_INVALIDARG;
  }
  CreateDepthStencilView(pResource, pDesc, DestDescriptor);
  return S_OK;
}

HRESULT STDMETHODCALLTYPE Device::TryCreateSamplerFeedbackUnorderedAccessView(
    ID3D12Resource *pTargetedResource, ID3D12Resource *pFeedbackResource,
    D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) {
  if (FAILED(GetDeviceRemovedReason())) return GetDeviceRemovedReason();
  if (!DestDescriptor.ptr || !pTargetedResource || !pFeedbackResource) return E_INVALIDARG;
  CreateSamplerFeedbackUnorderedAccessView(pTargetedResource, pFeedbackResource, DestDescriptor);
  return S_OK;
}

HRESULT STDMETHODCALLTYPE Device::CreateQueryHeap1(const D3D12_QUERY_HEAP_DESC *pDesc, D3D12_QUERY_HEAP_FLAGS Flags,
                                                   REFIID riid, void **ppvHeap) {
  if (ppvHeap) *ppvHeap = nullptr;
  if (FAILED(GetDeviceRemovedReason())) return GetDeviceRemovedReason();
  if (!pDesc || pDesc->Count == 0) return E_INVALIDARG;
  if ((Flags & ~D3D12_QUERY_HEAP_FLAG_CPU_RESOLVE) != 0) return E_INVALIDARG;
  return create_object<QueryHeap>(riid, ppvHeap, this, *pDesc, Flags);
}

HRESULT STDMETHODCALLTYPE Device::ResolveQueryData(ID3D12QueryHeap *pQueryHeap, D3D12_QUERY_TYPE Type, UINT StartIndex,
                                                   UINT NumQueries, void *pResolvedQueryData) {
  if (FAILED(GetDeviceRemovedReason())) return GetDeviceRemovedReason();
  if (!pQueryHeap) return E_INVALIDARG;
  if (NumQueries > 0 && !pResolvedQueryData) return E_INVALIDARG;
  auto *qh = static_cast<QueryHeap *>(pQueryHeap);
  if ((qh->flags() & D3D12_QUERY_HEAP_FLAG_CPU_RESOLVE) == 0) return E_INVALIDARG;
  if (StartIndex > qh->desc().Count || NumQueries > qh->desc().Count - StartIndex) return E_INVALIDARG;
  if (!valid_query_type_for_heap(qh->desc().Type, Type)) return E_INVALIDARG;
  const size_t stride = query_result_stride(Type);
  if (stride == 0) return E_INVALIDARG;
  if (NumQueries == 0) return S_OK;

  if (Type == D3D12_QUERY_TYPE_OCCLUSION || Type == D3D12_QUERY_TYPE_BINARY_OCCLUSION ||
      Type == D3D12_QUERY_TYPE_TIMESTAMP) {
    auto *dst = static_cast<UINT64 *>(pResolvedQueryData);
    for (UINT i = 0; i < NumQueries; i++) {
      const UINT idx = StartIndex + i;
      UINT64 val = 0;
      if (Resource *chunk = qh->visibility_chunk(idx)) {
        void *mapped = nullptr;
        if (SUCCEEDED(chunk->Map(0, nullptr, &mapped)) && mapped) {
          const UINT lo = idx % QueryHeap::kVisChunkQueries;
          memcpy(&val, static_cast<const uint8_t *>(mapped) + (size_t)lo * 8, 8);
          chunk->Unmap(0, nullptr);
        }
      }
      if (Type == D3D12_QUERY_TYPE_BINARY_OCCLUSION) {
        dst[i] = val != 0 ? 1ull : 0ull;
      } else if (Type == D3D12_QUERY_TYPE_TIMESTAMP) {
        constexpr UINT64 kFreq = 24000000ull;
        UINT64 ns = 0;
        if (val != 0) {
          const UINT64 sec = val / kFreq;
          const UINT64 rem = val % kFreq;
          ns = sec * 1000000000ull + (rem * 1000000000ull) / kFreq;
        }
        dst[i] = ns;
      } else {
        dst[i] = val;
      }
    }
    return S_OK;
  }

  if (Type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS || Type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1) {
    auto *dst = static_cast<uint8_t *>(pResolvedQueryData);
    for (UINT i = 0; i < NumQueries; i++) {
      const UINT idx = StartIndex + i;
      if (qh->has_visibility() && qh->is_pstat()) {
        Resource *chunk = qh->visibility_chunk(idx);
        const uint8_t *cpu = chunk ? chunk->cpu_data() : nullptr;
        const UINT lo = idx % QueryHeap::kVisChunkQueries;
        if (cpu) {
          memcpy(dst + (size_t)i * stride, cpu + (size_t)lo * stride, stride);
          continue;
        }
      }
      D3D12_QUERY_DATA_PIPELINE_STATISTICS1 st = {};
      query_stats_read_pipeline(qh, idx, &st);
      memcpy(dst + (size_t)i * stride, &st, stride);
    }
    return S_OK;
  }

  if (Type >= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 && Type <= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3) {
    const UINT stream = static_cast<UINT>(Type - D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0);
    auto *dst = static_cast<D3D12_QUERY_DATA_SO_STATISTICS *>(pResolvedQueryData);
    for (UINT i = 0; i < NumQueries; i++) {
      const UINT idx = StartIndex + i;
      if (qh->has_visibility() && qh->is_so_stats()) {
        Resource *chunk = qh->visibility_chunk(idx);
        const uint8_t *cpu = chunk ? chunk->cpu_data() : nullptr;
        const UINT lo = idx % QueryHeap::kVisChunkQueries;
        if (cpu) {
          memcpy(&dst[i], cpu + (size_t)lo * 16, sizeof(D3D12_QUERY_DATA_SO_STATISTICS));
          continue;
        }
      }
      D3D12_QUERY_DATA_SO_STATISTICS st = {};
      query_stats_read_so(qh, idx, stream, &st);
      dst[i] = st;
    }
    return S_OK;
  }

  memset(pResolvedQueryData, 0, (size_t)NumQueries * stride);
  return S_OK;
}

void STDMETHODCALLTYPE CommandList::OMSetFrontAndBackStencilRef(UINT FrontStencilRef, UINT BackStencilRef) {
  const uint32_t fref = FrontStencilRef & 0xffu;
  const uint32_t bref = BackStencilRef & 0xffu;
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op;
    op.kind = BundleOpKind::SetStencilRef;
    op.u32_0 = fref;
    op.u32_1 = 0x100u | bref;
    bundle_ops_.push_back(std::move(op));
    return;
  }
  auto *c = emit<d3dmtl_cmd_set_stencil_ref>(D3DMTL_CMD_SET_STENCIL_REF);
  c->ref = fref;
  c->pad = 0x100u | bref;
}

void STDMETHODCALLTYPE CommandList::RSSetDepthBias(FLOAT DepthBias, FLOAT DepthBiasClamp, FLOAT SlopeScaledDepthBias) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op;
    op.kind = BundleOpKind::SetDepthBias;
    op.f32[0] = DepthBias;
    op.f32[1] = DepthBiasClamp;
    op.f32[2] = SlopeScaledDepthBias;
    bundle_ops_.push_back(std::move(op));
    return;
  }
  dyn_depth_bias_set_ = true;
  dyn_depth_bias_ = DepthBias;
  dyn_depth_bias_clamp_ = DepthBiasClamp;
  dyn_depth_bias_slope_ = SlopeScaledDepthBias;
  if (cur_pso_ && cur_pso_->dynamic_depth_bias()) {
    auto *c = emit<d3dmtl_cmd_set_pso>(D3DMTL_CMD_SET_PSO);
    cur_pso_->fill(c);
    c->depth_bias = DepthBias;
    c->depth_bias_clamp = DepthBiasClamp;
    c->depth_bias_slope = SlopeScaledDepthBias;
  }
}

void STDMETHODCALLTYPE CommandList::IASetIndexBufferStripCutValue(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE) {}

void STDMETHODCALLTYPE CommandList::SetProgram(const D3D12_SET_PROGRAM_DESC *) {}

void STDMETHODCALLTYPE CommandList::DispatchGraph(const D3D12_DISPATCH_GRAPH_DESC *) {}

}
