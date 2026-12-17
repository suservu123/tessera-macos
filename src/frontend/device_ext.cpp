#include "frontend.hpp"
#include "castable_validate.hpp"
#include "feedback.hpp"
#include "shared_handle.hpp"
#include "format_caps.hpp"
#include "heap_import.hpp"
#include "planar_nv12.hpp"
#include "../common/formats.hpp"

#include <algorithm>
#include <thread>
#include <vector>

namespace d3d12mtl {

namespace {

D3D12_RESOURCE_DESC from_desc1(const D3D12_RESOURCE_DESC1 &d) {
  D3D12_RESOURCE_DESC r = {};
  r.Dimension = d.Dimension;
  r.Alignment = d.Alignment;
  r.Width = d.Width;
  r.Height = d.Height;
  r.DepthOrArraySize = d.DepthOrArraySize;
  r.MipLevels = d.MipLevels;
  r.Format = d.Format;
  r.SampleDesc = d.SampleDesc;
  r.Layout = d.Layout;
  r.Flags = d.Flags;
  return r;
}

constexpr UINT64 align_up(UINT64 v, UINT64 a) { return (v + a - 1) & ~(a - 1); }
constexpr bool try_align_up(UINT64 v, UINT64 a, UINT64 *out) {
  if (a == 0 || (a & (a - 1)) != 0 || v > UINT64_MAX - (a - 1)) return false;
  *out = (v + a - 1) & ~(a - 1);
  return true;
}

}

bool heap_alias() {
  static const bool on = [] {
    const char *v = getenv_any("D3D12MTL_HEAP_ALIAS");
    return !v || v[0] != '0';
  }();
  return on;
}

HeapStorage::~HeapStorage() {
  if (heap) {
    d3dmtl_resource_destroy a = {device_handle, heap};
    backend_call(D3DMTL_CALL_RESOURCE_DESTROY, &a);
  }
#ifdef _WIN32
  if (imported_unmap && imported_ptr) UnmapViewOfFile(imported_ptr);
  else if (imported_vfree && imported_ptr) VirtualFree(imported_ptr, 0, MEM_RELEASE);
#endif
}

Heap::Heap(Device *device, const D3D12_HEAP_DESC &desc)
    : ComObject(device), desc_(desc), storage_(std::make_shared<HeapStorage>()) {
  storage_->device_handle = device->handle();
}

Heap::~Heap() { storage_.reset(); }

void Heap::set_imported(void *p, bool unmap) {
  if (!storage_) storage_ = std::make_shared<HeapStorage>();
  storage_->device_handle = device()->handle();
  storage_->imported_ptr = p;
  storage_->imported_unmap = unmap;
}

HRESULT Heap::init() {
  if (getenv_any("D3D12MTL_TRACE_PLACED"))
    D3D12MTL_ERR("heap %p: %llu bytes, type %u, flags %#x, alignment %llu", (void *)this, (unsigned long long)desc_.SizeInBytes,
                 desc_.Properties.Type, (unsigned)desc_.Flags, (unsigned long long)desc_.Alignment);
#ifdef _WIN32
  if (desc_.Flags & D3D12_HEAP_FLAG_ALLOW_WRITE_WATCH) {
    UINT64 aligned = 0;
    if (!try_align_up(std::max<UINT64>(desc_.SizeInBytes, 4096ull), 4096ull, &aligned)) return E_OUTOFMEMORY;
    const SIZE_T sz = (SIZE_T)aligned;
    void *p = VirtualAlloc(nullptr, sz, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    if (!p) return E_OUTOFMEMORY;
    storage_->imported_ptr = p;
    storage_->imported_vfree = true;
    return S_OK;
  }
#endif
  if (!heap_alias()) return S_OK;
  const D3D12_HEAP_PROPERTIES &p = desc_.Properties;
  bool cpu_visible = p.Type == D3D12_HEAP_TYPE_UPLOAD || p.Type == D3D12_HEAP_TYPE_READBACK ||
                     (p.Type == D3D12_HEAP_TYPE_CUSTOM && p.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE);
  d3dmtl_heap_create a = {};
  a.device = device()->handle();
  const UINT64 halign = desc_.Alignment ? desc_.Alignment : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  if (!try_align_up(std::max<UINT64>(desc_.SizeInBytes, 65536ull), halign, &a.size)) return E_OUTOFMEMORY;
  a.storage = cpu_visible ? D3DMTL_STORAGE_SHARED : D3DMTL_STORAGE_PRIVATE;
  if (backend_call(D3DMTL_CALL_HEAP_CREATE, &a) != D3DMTL_OK) {
    D3D12MTL_ERR("heap of %llu bytes: MTLHeap creation failed", (unsigned long long)a.size);
    return E_OUTOFMEMORY;
  }
  storage_->heap = a.heap;
  return S_OK;
}

HRESULT STDMETHODCALLTYPE Device::CreateHeap(const D3D12_HEAP_DESC *desc, REFIID riid, void **ppv) {
  if (ppv) *ppv = nullptr;
  if (!desc || desc->SizeInBytes == 0) return E_INVALIDARG;
  if (FAILED(GetDeviceRemovedReason())) return GetDeviceRemovedReason();
  if (desc->Alignment != 0 && desc->Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT &&
      desc->Alignment != D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT)
    return E_INVALIDARG;
  const auto &hp = desc->Properties;
  if ((int)hp.Type == 5  ) return E_INVALIDARG;
  if (hp.Type == D3D12_HEAP_TYPE_CUSTOM) {
    if (hp.MemoryPoolPreference != D3D12_MEMORY_POOL_L0) return E_INVALIDARG;
    if (hp.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE &&
        hp.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE &&
        hp.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_WRITE_BACK)
      return E_INVALIDARG;
  } else if (hp.Type != D3D12_HEAP_TYPE_DEFAULT && hp.Type != D3D12_HEAP_TYPE_UPLOAD &&
             hp.Type != D3D12_HEAP_TYPE_READBACK) {
    return E_INVALIDARG;
  } else if (hp.MemoryPoolPreference != D3D12_MEMORY_POOL_UNKNOWN ||
             hp.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_UNKNOWN) {
    return E_INVALIDARG;
  }
  if (desc->SizeInBytes > total_system_memory()) return E_OUTOFMEMORY;
  auto *h = new Heap(this, *desc);
  if (HRESULT hr = h->init(); FAILED(hr)) { h->Release(); return hr; }
  if (!ppv) { h->Release(); return S_FALSE; }
  HRESULT hr = h->QueryInterface(riid, ppv);
  h->Release();
  return hr;
}

HRESULT STDMETHODCALLTYPE Device::CreateHeap1(const D3D12_HEAP_DESC *desc, ID3D12ProtectedResourceSession *, REFIID riid,
                                              void **ppv) {
  return CreateHeap(desc, riid, ppv);
}

HRESULT STDMETHODCALLTYPE Device::CreatePlacedResource(ID3D12Heap *heap, UINT64 offset, const D3D12_RESOURCE_DESC *desc,
                                                       D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE *clear,
                                                       REFIID riid, void **ppv) {
  if (ppv) *ppv = nullptr;
  if (!heap || !desc) return E_INVALIDARG;
  if (FAILED(GetDeviceRemovedReason())) return GetDeviceRemovedReason();
  Heap *h = static_cast<Heap *>(heap);
  const D3D12_HEAP_DESC &hd = h->desc();
  D3D12_RESOURCE_ALLOCATION_INFO ai = {};
  if (h->imported_ptr()) {
    if (!validate_imported_heap_placement(h, offset, *desc, ai)) return E_INVALIDARG;
  } else {
    ai = allocation_info(1, desc, nullptr);
    if (ai.SizeInBytes == UINT64_MAX || ai.Alignment == 0) return E_INVALIDARG;
    const UINT64 halign = hd.Alignment ? hd.Alignment : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    UINT64 eff_size = hd.SizeInBytes;
    if (!try_align_up(hd.SizeInBytes, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT, &eff_size)) eff_size = hd.SizeInBytes;
    if (halign < ai.Alignment || (offset % ai.Alignment) != 0 || offset > eff_size || ai.SizeInBytes > eff_size - offset)
      return E_INVALIDARG;
  }
  if (!ppv) return S_FALSE;

  static const bool trace = getenv_any("D3D12MTL_TRACE_PLACED") != nullptr;
  static bool once;
  if (!once) {
    once = true;
    D3D12MTL_LOG(h->mtl_heap() ? "placed resources alias in MTLHeaps (D3D12MTL_HEAP_ALIAS)" : "placed resources get their own memory (no aliasing)");
  }
  Placement place;
  if (h->imported_ptr()) place = {0, offset, h->storage(), static_cast<uint8_t *>(h->imported_ptr()) + offset};
  else if (h->mtl_heap()) place = {h->mtl_heap(), offset, h->storage(), nullptr};
  if ((hd.Properties.Type == D3D12_HEAP_TYPE_UPLOAD || hd.Properties.Type == D3D12_HEAP_TYPE_READBACK) &&
      (desc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
    return E_INVALIDARG;
  HRESULT hr = create_object<Resource>(riid, ppv, this, hd.Properties, hd.Flags, *desc, place);
  if (trace)
    D3D12MTL_ERR("placed: heap %p (%llu bytes, flags %#x) offset %llu: dim %u %llux%ux%u fmt %u mips %u flags %#x -> %#lx",
                 (void *)heap, (unsigned long long)hd.SizeInBytes, (unsigned)hd.Flags, (unsigned long long)offset, desc->Dimension,
                 (unsigned long long)desc->Width, desc->Height, desc->DepthOrArraySize, desc->Format, desc->MipLevels,
                 (unsigned)desc->Flags, (unsigned long)hr);
  return hr;
}

D3D12_RESOURCE_ALLOCATION_INFO allocation_info_desc1(Device *dev, UINT n, const D3D12_RESOURCE_DESC1 *d,
                                                     D3D12_RESOURCE_ALLOCATION_INFO1 *e);

HRESULT make_resource_ext(Device *dev, const D3D12_HEAP_PROPERTIES &heap, D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC &desc,
                          const Placement &place, bool force_view, bool sparse, REFIID riid, void **ppv,
                          const D3D12_MIP_REGION *fb_region = nullptr);

HRESULT STDMETHODCALLTYPE Device::CreatePlacedResource1(ID3D12Heap *heap, UINT64 offset, const D3D12_RESOURCE_DESC1 *desc,
                                                        D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE *clear,
                                                        REFIID riid, void **ppv) {
  if (ppv) *ppv = nullptr;
  if (!heap || !desc) return E_INVALIDARG;
  if (is_sampler_feedback_format(desc->Format)) {
    if (!validate_sampler_feedback_desc1(*desc)) return E_INVALIDARG;
    Heap *h = static_cast<Heap *>(heap);
    const D3D12_HEAP_DESC &hd = h->desc();
    D3D12_RESOURCE_ALLOCATION_INFO ai = allocation_info_desc1(this, 1, desc, nullptr);
    if (ai.SizeInBytes == UINT64_MAX || ai.Alignment == 0) return E_INVALIDARG;
    const UINT64 halign = hd.Alignment ? hd.Alignment : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    UINT64 eff_size = hd.SizeInBytes;
    if (!try_align_up(hd.SizeInBytes, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT, &eff_size)) eff_size = hd.SizeInBytes;
    if (halign < ai.Alignment || (offset % ai.Alignment) != 0 || offset > eff_size || ai.SizeInBytes > eff_size - offset)
      return E_INVALIDARG;
    Placement place;
    if (h->mtl_heap()) place = {h->mtl_heap(), offset, h->storage(), nullptr};
    D3D12_RESOURCE_DESC d = from_desc1(*desc);
    return make_resource_ext(this, hd.Properties, hd.Flags, d, place, false, false, riid, ppv, &desc->SamplerFeedbackMipRegion);
  }
  if (has_nonzero_mip_region(desc->SamplerFeedbackMipRegion)) return E_INVALIDARG;
  D3D12_RESOURCE_DESC d = from_desc1(*desc);
  return CreatePlacedResource(heap, offset, &d, state, clear, riid, ppv);
}

HRESULT STDMETHODCALLTYPE Device::CreateCommittedResource1(const D3D12_HEAP_PROPERTIES *heap, D3D12_HEAP_FLAGS flags,
                                                           const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state,
                                                           const D3D12_CLEAR_VALUE *clear, ID3D12ProtectedResourceSession *,
                                                           REFIID riid, void **ppv) {
  return CreateCommittedResource(heap, flags, desc, state, clear, riid, ppv);
}

HRESULT STDMETHODCALLTYPE Device::CreateCommittedResource2(const D3D12_HEAP_PROPERTIES *heap, D3D12_HEAP_FLAGS flags,
                                                           const D3D12_RESOURCE_DESC1 *desc, D3D12_RESOURCE_STATES state,
                                                           const D3D12_CLEAR_VALUE *clear, ID3D12ProtectedResourceSession *,
                                                           REFIID riid, void **ppv) {
  if (ppv) *ppv = nullptr;
  if (!heap || !desc) return E_INVALIDARG;
  if (is_sampler_feedback_format(desc->Format)) {
    if (!validate_sampler_feedback_desc1(*desc)) return E_INVALIDARG;
    D3D12_RESOURCE_DESC d = from_desc1(*desc);
    return make_resource_ext(this, *heap, flags, d, Placement(), false, false, riid, ppv, &desc->SamplerFeedbackMipRegion);
  }
  if (has_nonzero_mip_region(desc->SamplerFeedbackMipRegion)) return E_INVALIDARG;
  D3D12_RESOURCE_DESC d = from_desc1(*desc);
  return CreateCommittedResource(heap, flags, &d, state, clear, riid, ppv);
}

void STDMETHODCALLTYPE Device::GetCopyableFootprints1(const D3D12_RESOURCE_DESC1 *desc, UINT first, UINT num, UINT64 base,
                                                      D3D12_PLACED_SUBRESOURCE_FOOTPRINT *layouts, UINT *rows,
                                                      UINT64 *row_sizes, UINT64 *total) {
  D3D12_RESOURCE_DESC d = from_desc1(*desc);
  GetCopyableFootprints(&d, first, num, base, layouts, rows, row_sizes, total);
}

namespace {
bool valid_resource_desc(const D3D12_RESOURCE_DESC &in, bool castable = false) {
  if (in.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
    if (in.Width == 0 || in.Width > (1ull << 40)) return false;
    if (in.Height != 1 || in.DepthOrArraySize != 1 || in.MipLevels != 1) return false;
    if (in.Format != DXGI_FORMAT_UNKNOWN) return false;
    if (in.SampleDesc.Count != 1 || in.SampleDesc.Quality != 0) return false;
    if (in.Layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR) return false;
    if (in.Alignment != 0 && in.Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) return false;
    if (in.Flags & (D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS))
      return false;
    return true;
  }
  if (in.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
      in.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
      in.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
    return false;
  if (in.Width == 0 || in.Height == 0 || in.DepthOrArraySize == 0) return false;
  if (in.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
    if (in.Width > 16384 || in.Height != 1 || in.DepthOrArraySize > 2048) return false;
    if (in.SampleDesc.Count != 1 || in.SampleDesc.Quality != 0) return false;
  } else if (in.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
    if (in.Width > 16384 || in.Height > 16384 || in.DepthOrArraySize > 2048) return false;
  } else {
    if (in.Width > 4096 || in.Height > 4096 || in.DepthOrArraySize > 2048) return false;
    if (in.SampleDesc.Count != 1 || in.SampleDesc.Quality != 0) return false;
  }
  if (!is_valid_dxgi_format_enum(in.Format) || is_depth_plane_view_only_format(in.Format)) return false;
  if (is_nv12_format(in.Format)) return validate_nv12_desc(in);
  const bool is_rgb32_fmt = in.Format == DXGI_FORMAT_R32G32B32_TYPELESS ||
                            in.Format == DXGI_FORMAT_R32G32B32_FLOAT ||
                            in.Format == DXGI_FORMAT_R32G32B32_UINT ||
                            in.Format == DXGI_FORMAT_R32G32B32_SINT;
  FormatInfo fi = format_info(in.Format);
  if (!fi.mtl && !is_rgb32_fmt) return false;
  if (is_rgb32_fmt && (in.SampleDesc.Count > 1 ||
      (in.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))))
    return false;
  if (in.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D &&
      (is_depth_stencil_dxgi_format(in.Format) || is_planar_depth_dxgi_format(in.Format) || is_depth_format(fi.mtl)))
    return false;
  if ((in.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
      (!can_resource_have_depth_stencil(in.Format) || in.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ||
       (in.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
                    D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS))))
    return false;
  if ((in.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) && !castable && !can_resource_have_render_target(in.Format))
    return false;
  if ((in.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) && !(in.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
    return false;
  if (fi.block > 1) {
    if (in.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D || in.SampleDesc.Count > 1) return false;
    D3D12_RESOURCE_FLAGS forbidden = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    if (!castable) forbidden |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (in.Flags & forbidden) return false;
  }
  if (in.SampleDesc.Count != 1 && in.SampleDesc.Count != 2 && in.SampleDesc.Count != 4 && in.SampleDesc.Count != 8) return false;
  if (in.SampleDesc.Count == 1) {
    if (in.SampleDesc.Quality != 0) {
      if (in.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return false;
      if (in.SampleDesc.Quality != DXGI_STANDARD_MULTISAMPLE_QUALITY_PATTERN &&
          in.SampleDesc.Quality != DXGI_CENTER_MULTISAMPLE_QUALITY_PATTERN)
        return false;
    }
  } else {
    if (in.MipLevels > 1) return false;
    if (!is_typeless_dxgi_format(in.Format) && msaa_quality_levels(in.Format, in.SampleDesc.Count) == 0)
      return false;
    if (in.Flags & (D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS))
      return false;
    if (in.SampleDesc.Quality != 0 &&
        in.SampleDesc.Quality != DXGI_STANDARD_MULTISAMPLE_QUALITY_PATTERN &&
        in.SampleDesc.Quality != DXGI_CENTER_MULTISAMPLE_QUALITY_PATTERN)
      return false;
  }

  if (in.MipLevels > 0) {
    uint64_t m = std::max<uint64_t>(in.Width, in.Height);
    if (in.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) m = std::max<uint64_t>(m, in.DepthOrArraySize);
    UINT16 max_mips = 1;
    while (m > 1) { m >>= 1; max_mips++; }
    if (in.MipLevels > max_mips) return false;
  }

  if (in.Layout == D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE || (uint32_t)in.Layout > 3u) return false;
  if (in.Alignment != 0) {
    if (in.SampleDesc.Count > 1) {
      if (in.Alignment != D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT &&
          in.Alignment != D3D12_SMALL_MSAA_RESOURCE_PLACEMENT_ALIGNMENT)
        return false;
    } else if (in.Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT) {
      if (in.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN) return false;
      if (in.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) return false;
      const UINT blk = std::max<UINT>(1u, fi.block);
      const UINT64 bw = (in.Width + blk - 1) / blk;
      const UINT64 bh = in.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ? 1ull : (std::max<UINT>(1u, in.Height) + blk - 1) / blk;
      if (bw * bh * std::max<UINT>(1u, fi.bytes) > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) return false;
    } else if (in.Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) {
      return false;
    }
  }
  return true;
}
}

D3D12_RESOURCE_ALLOCATION_INFO Device::allocation_info(UINT n, const D3D12_RESOURCE_DESC *descs,
                                                       D3D12_RESOURCE_ALLOCATION_INFO1 *each, bool castable) {
  if (!n || !descs) return {UINT64_MAX, 0};
  D3D12_RESOURCE_ALLOCATION_INFO total = {0, 0};
  for (UINT i = 0; i < n; i++) {
    if (!valid_resource_desc(descs[i], castable)) {
      const UINT64 fail_align = (descs[i].Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
                                 descs[i].Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT)
                                    ? D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT
                                    : 0ull;
      if (each) each[i] = {0, fail_align, UINT64_MAX};
      return {UINT64_MAX, fail_align};
    }
    D3D12_RESOURCE_DESC d = normalize_desc(descs[i]);
    UINT64 align = d.Alignment ? d.Alignment : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    UINT64 size;
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
      size = d.Width;
    } else {
      const bool nv12 = is_nv12_format(d.Format);
      const bool planar_ds = (d.Format == DXGI_FORMAT_D24_UNORM_S8_UINT || d.Format == DXGI_FORMAT_R24G8_TYPELESS ||
                              d.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT || d.Format == DXGI_FORMAT_R32G8X24_TYPELESS);
      UINT subs = d.MipLevels * (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : d.DepthOrArraySize) * ((planar_ds || nv12) ? 2u : 1u);
      UINT64 bytes = 0;
      GetCopyableFootprints(&d, 0, subs, 0, nullptr, nullptr, nullptr, &bytes);
      size = bytes == UINT64_MAX ? d.Width * d.Height * 16 : bytes;
      size *= std::max<UINT>(1, d.SampleDesc.Count);

      uint64_t msize = 0, malign = 0;
      if (heap_alias() && texture_heap_size(this, d, &msize, &malign)) {
        if (nv12) msize = nv12_plane0_heap_stride(d) + align_up(msize, 65536ull);
        size = std::max<UINT64>(size, msize);
        if (descs[i].Alignment != D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT)
          align = std::max<UINT64>(align, malign);
      }

      if (descs[i].Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT && !nv12) {
        const FormatInfo fi = format_info(d.Format);
        const UINT blk = std::max<UINT>(1u, fi.block);
        const UINT64 bw = (d.Width + blk - 1) / blk;
        const UINT64 bh = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ? 1ull : (std::max<UINT>(1u, d.Height) + blk - 1) / blk;
        if (bw * bh * std::max<UINT>(1u, fi.bytes) > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) {
          if (each) each[i] = {0, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT, UINT64_MAX};
          return {UINT64_MAX, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT};
        }
      }
    }
    if (!try_align_up(std::max<UINT64>(size, 1), align, &size)) {
      if (each) each[i] = {0, 0, UINT64_MAX};
      return {UINT64_MAX, 0};
    }
    static const bool trace = getenv_any("D3D12MTL_TRACE_PLACED") != nullptr;
    if (trace)
      D3D12MTL_ERR("allocation info: dim %u %llux%ux%u fmt %u mips %u flags %#x align %llu -> %llu bytes, alignment %llu", d.Dimension,
                   (unsigned long long)d.Width, d.Height, d.DepthOrArraySize, d.Format, d.MipLevels, (unsigned)d.Flags,
                   (unsigned long long)d.Alignment, (unsigned long long)size, (unsigned long long)align);
    UINT64 offset = 0;
    if (!try_align_up(total.SizeInBytes, align, &offset) || offset > UINT64_MAX - size) {
      if (each) each[i] = {0, 0, UINT64_MAX};
      return {UINT64_MAX, 0};
    }
    if (each) each[i] = {offset, align, size};
    total.SizeInBytes = offset + size;
    total.Alignment = std::max(total.Alignment, align);
  }
  return total;
}

D3D12_RESOURCE_ALLOCATION_INFO allocation_info_desc1(Device *dev, UINT n, const D3D12_RESOURCE_DESC1 *d,
                                                     D3D12_RESOURCE_ALLOCATION_INFO1 *e) {
  if (!n || !d) return {UINT64_MAX, 0};
  D3D12_RESOURCE_ALLOCATION_INFO total = {0, 0};
  for (UINT i = 0; i < n; i++) {
    D3D12_RESOURCE_ALLOCATION_INFO one = {};
    if (is_sampler_feedback_format(d[i].Format)) {
      if (!validate_sampler_feedback_desc1(d[i])) {
        if (e) e[i] = {0, 0, UINT64_MAX};
        return {UINT64_MAX, 0};
      }
      D3D12_RESOURCE_DESC d0 = normalize_desc(from_desc1(d[i]));
      FeedbackLayout fl = compute_feedback_layout(d0, d[i].SamplerFeedbackMipRegion);
      const UINT64 align = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
      one = {align_up(std::max<UINT64>(fl.total_bytes, align), align), align};
    } else {
      if (has_nonzero_mip_region(d[i].SamplerFeedbackMipRegion)) {
        if (e) e[i] = {0, 0, UINT64_MAX};
        return {UINT64_MAX, 0};
      }
      D3D12_RESOURCE_DESC d0 = from_desc1(d[i]);
      one = dev->allocation_info(1, &d0, nullptr);
      if (one.SizeInBytes == UINT64_MAX) {
        if (e) e[i] = {0, one.Alignment, UINT64_MAX};
        return one;
      }
    }
    UINT64 off = 0;
    if (!try_align_up(total.SizeInBytes, one.Alignment, &off) || off > UINT64_MAX - one.SizeInBytes) {
      if (e) e[i] = {0, 0, UINT64_MAX};
      return {UINT64_MAX, 0};
    }
    if (e) e[i] = {off, one.Alignment, one.SizeInBytes};
    total.SizeInBytes = off + one.SizeInBytes;
    total.Alignment = std::max(total.Alignment, one.Alignment);
  }
  return total;
}

#if defined(_MSC_VER) || !defined(_WIN32)
D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE Device::GetResourceAllocationInfo(UINT, UINT n, const D3D12_RESOURCE_DESC *d) {
  return allocation_info(n, d, nullptr);
}
D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE Device::GetResourceAllocationInfo1(UINT, UINT n, const D3D12_RESOURCE_DESC *d,
                                                                                    D3D12_RESOURCE_ALLOCATION_INFO1 *e) {
  return allocation_info(n, d, e);
}
D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE Device::GetResourceAllocationInfo2(UINT, UINT n, const D3D12_RESOURCE_DESC1 *d,
                                                                                    D3D12_RESOURCE_ALLOCATION_INFO1 *e) {
  return allocation_info_desc1(this, n, d, e);
}
#else
D3D12_RESOURCE_ALLOCATION_INFO *STDMETHODCALLTYPE Device::GetResourceAllocationInfo(D3D12_RESOURCE_ALLOCATION_INFO *r, UINT,
                                                                                    UINT n, const D3D12_RESOURCE_DESC *d) {
  *r = allocation_info(n, d, nullptr);
  return r;
}
D3D12_RESOURCE_ALLOCATION_INFO *STDMETHODCALLTYPE Device::GetResourceAllocationInfo1(D3D12_RESOURCE_ALLOCATION_INFO *r, UINT,
                                                                                     UINT n, const D3D12_RESOURCE_DESC *d,
                                                                                     D3D12_RESOURCE_ALLOCATION_INFO1 *e) {
  *r = allocation_info(n, d, e);
  return r;
}
D3D12_RESOURCE_ALLOCATION_INFO *STDMETHODCALLTYPE Device::GetResourceAllocationInfo2(D3D12_RESOURCE_ALLOCATION_INFO *r, UINT,
                                                                                     UINT n, const D3D12_RESOURCE_DESC1 *d,
                                                                                     D3D12_RESOURCE_ALLOCATION_INFO1 *e) {
  *r = allocation_info_desc1(this, n, d, e);
  return r;
}
#endif

HRESULT STDMETHODCALLTYPE Device::CreateCommandQueue1(const D3D12_COMMAND_QUEUE_DESC *pDesc, REFIID, REFIID riid,
                                                      void **ppCommandQueue) {
  return CreateCommandQueue(pDesc, riid, ppCommandQueue);
}

HRESULT STDMETHODCALLTYPE Device::CreateCommandList1(UINT nodeMask, D3D12_COMMAND_LIST_TYPE type, D3D12_COMMAND_LIST_FLAGS,
                                                     REFIID riid, void **ppv) {

  if (ppv) *ppv = nullptr;
  auto *l = new CommandList(this, type);
  if (!ppv) { l->Release(); return S_FALSE; }
  HRESULT hr = l->QueryInterface(riid, ppv);
  l->Release();
  return hr;
}

HRESULT STDMETHODCALLTYPE Device::MakeResident(UINT, ID3D12Pageable *const *) { return S_OK; }
HRESULT STDMETHODCALLTYPE Device::Evict(UINT, ID3D12Pageable *const *) { return S_OK; }
HRESULT STDMETHODCALLTYPE Device::SetResidencyPriority(UINT, ID3D12Pageable *const *, const D3D12_RESIDENCY_PRIORITY *) { return S_OK; }
HRESULT STDMETHODCALLTYPE Device::EnqueueMakeResident(D3D12_RESIDENCY_FLAGS, UINT, ID3D12Pageable *const *, ID3D12Fence *fence,
                                                      UINT64 value) {
  return fence ? fence->Signal(value) : S_OK;
}

namespace {
using RootSignaturePtr = ID3D12RootSignature *;
template <class T> constexpr size_t inner_offset() { return (sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) + alignof(T) - 1) & ~(alignof(T) - 1); }
template <class T> constexpr size_t subobject_size() {
  return (inner_offset<T>() + sizeof(T) + sizeof(void *) - 1) & ~(sizeof(void *) - 1);
}

D3D12_DEPTH_STENCIL_DESC ds_from1(const D3D12_DEPTH_STENCIL_DESC1 &d) {
  return {d.DepthEnable, d.DepthWriteMask, d.DepthFunc, d.StencilEnable, d.StencilReadMask, d.StencilWriteMask, d.FrontFace, d.BackFace};
}
D3D12_DEPTH_STENCIL_DESC ds_from2(const D3D12_DEPTH_STENCIL_DESC2 &d) {
  D3D12_DEPTH_STENCIL_DESC r = {};
  r.DepthEnable = d.DepthEnable;
  r.DepthWriteMask = d.DepthWriteMask;
  r.DepthFunc = d.DepthFunc;
  r.StencilEnable = d.StencilEnable;
  r.StencilReadMask = (UINT8)d.FrontFace.StencilReadMask;
  r.StencilWriteMask = (UINT8)d.FrontFace.StencilWriteMask;
  r.FrontFace = {d.FrontFace.StencilFailOp, d.FrontFace.StencilDepthFailOp, d.FrontFace.StencilPassOp, d.FrontFace.StencilFunc};
  r.BackFace = {d.BackFace.StencilFailOp, d.BackFace.StencilDepthFailOp, d.BackFace.StencilPassOp, d.BackFace.StencilFunc};
  return r;
}
template <class R> D3D12_RASTERIZER_DESC rs_from(const R &d) {
  D3D12_RASTERIZER_DESC r = {};
  r.FillMode = d.FillMode;
  r.CullMode = d.CullMode;
  r.FrontCounterClockwise = d.FrontCounterClockwise;
  r.DepthBias = (INT)d.DepthBias;
  r.DepthBiasClamp = d.DepthBiasClamp;
  r.SlopeScaledDepthBias = d.SlopeScaledDepthBias;
  r.DepthClipEnable = d.DepthClipEnable;
  r.ForcedSampleCount = d.ForcedSampleCount;
  r.ConservativeRaster = d.ConservativeRaster;
  return r;
}
}

HRESULT Device::parse_pipeline_stream(const D3D12_PIPELINE_STATE_STREAM_DESC *desc, D3D12_GRAPHICS_PIPELINE_STATE_DESC &g,
                                      D3D12_COMPUTE_PIPELINE_STATE_DESC &c, D3D12_SHADER_BYTECODE &as,
                                      D3D12_SHADER_BYTECODE &ms, bool &compute,
                                      bool *indep_stencil, uint8_t *back_sread, uint8_t *back_swrite,
                                      bool *depth_bounds, uint8_t *vi_count, uint8_t *vi_flags,
                                      uint8_t vi_vp[4], uint8_t vi_rt[4]) const {
  if (indep_stencil) *indep_stencil = false;
  if (back_sread) *back_sread = 0xff;
  if (back_swrite) *back_swrite = 0xff;
  if (depth_bounds) *depth_bounds = false;
  if (vi_count) *vi_count = 0;
  if (vi_flags) *vi_flags = 0;
  if (vi_vp) memset(vi_vp, 0, 4);
  if (vi_rt) memset(vi_rt, 0, 4);
  if (!desc || (!desc->pPipelineStateSubobjectStream && desc->SizeInBytes > 0) || desc->SizeInBytes == 0)
    return E_INVALIDARG;
  g = {};
  c = {};
  as = {};
  ms = {};
  compute = false;
  g.SampleMask = UINT_MAX;
  g.SampleDesc.Count = 1;
  g.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  g.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_BACK, FALSE, 0, 0, 0, TRUE, FALSE, FALSE, 0,
                       D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF};
  g.DepthStencilState.DepthEnable = TRUE;
  g.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
  g.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
  for (auto &rt : g.BlendState.RenderTarget) {
    rt.SrcBlend = rt.SrcBlendAlpha = D3D12_BLEND_ONE;
    rt.DestBlend = rt.DestBlendAlpha = D3D12_BLEND_ZERO;
    rt.BlendOp = rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt.LogicOp = D3D12_LOGIC_OP_NOOP;
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  }

  const uint8_t *p = static_cast<const uint8_t *>(desc->pPipelineStateSubobjectStream);
  const uint8_t *end = p + desc->SizeInBytes;
  while (p < end) {
    if ((size_t)(end - p) < sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE)) return E_INVALIDARG;
    auto type = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE *>(p);
    size_t step = 0;
#define SUB(T, assign)                                                                             \
  {                                                                                                \
    if ((size_t)(end - p) < inner_offset<T>() + sizeof(T)) return E_INVALIDARG;                    \
    const T &v = *reinterpret_cast<const T *>(p + inner_offset<T>());                              \
    assign;                                                                                        \
    step = subobject_size<T>();                                                                    \
    break;                                                                                         \
  }
    switch (type) {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: SUB(RootSignaturePtr, g.pRootSignature = c.pRootSignature = v)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: SUB(D3D12_SHADER_BYTECODE, g.VS = v)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS: SUB(D3D12_SHADER_BYTECODE, g.PS = v)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: SUB(D3D12_SHADER_BYTECODE, g.DS = v)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS: SUB(D3D12_SHADER_BYTECODE, g.HS = v)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS: SUB(D3D12_SHADER_BYTECODE, g.GS = v)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS: SUB(D3D12_SHADER_BYTECODE, c.CS = v; compute = v.BytecodeLength > 0)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS: SUB(D3D12_SHADER_BYTECODE, as = v)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: SUB(D3D12_SHADER_BYTECODE, ms = v)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: SUB(D3D12_STREAM_OUTPUT_DESC, g.StreamOutput = v)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: SUB(D3D12_BLEND_DESC, g.BlendState = v)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK: SUB(UINT, g.SampleMask = v)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: SUB(D3D12_RASTERIZER_DESC, g.RasterizerState = v)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1: SUB(D3D12_RASTERIZER_DESC1, g.RasterizerState = rs_from(v))
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2: SUB(D3D12_RASTERIZER_DESC2, g.RasterizerState = rs_from(v))
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: SUB(D3D12_DEPTH_STENCIL_DESC, g.DepthStencilState = v)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:
      SUB(D3D12_DEPTH_STENCIL_DESC1, g.DepthStencilState = ds_from1(v);
          if (depth_bounds) *depth_bounds = v.DepthBoundsTestEnable != FALSE)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2:
      SUB(D3D12_DEPTH_STENCIL_DESC2, g.DepthStencilState = ds_from2(v);
          if (indep_stencil) *indep_stencil = true;
          if (back_sread) *back_sread = v.BackFace.StencilReadMask;
          if (back_swrite) *back_swrite = v.BackFace.StencilWriteMask;
          if (depth_bounds) *depth_bounds = v.DepthBoundsTestEnable != FALSE)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: SUB(D3D12_INPUT_LAYOUT_DESC, g.InputLayout = v)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE: SUB(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE, g.IBStripCutValue = v)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY: SUB(D3D12_PRIMITIVE_TOPOLOGY_TYPE, g.PrimitiveTopologyType = v)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS:
      SUB(D3D12_RT_FORMAT_ARRAY, g.NumRenderTargets = v.NumRenderTargets;
          for (UINT i = 0; i < 8; i++) g.RTVFormats[i] = v.RTFormats[i])
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: SUB(DXGI_FORMAT, g.DSVFormat = v)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: SUB(DXGI_SAMPLE_DESC, g.SampleDesc = v)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK: SUB(UINT, g.NodeMask = c.NodeMask = v)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: SUB(D3D12_CACHED_PIPELINE_STATE, g.CachedPSO = c.CachedPSO = v)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: SUB(D3D12_PIPELINE_STATE_FLAGS, g.Flags = c.Flags = v)
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:
      SUB(D3D12_VIEW_INSTANCING_DESC, {
        if (v.ViewInstanceCount > D3D12_MAX_VIEW_INSTANCE_COUNT) return E_INVALIDARG;
        if (v.ViewInstanceCount > 0 && !v.pViewInstanceLocations) return E_INVALIDARG;
        if (vi_count) *vi_count = (uint8_t)v.ViewInstanceCount;
        if (vi_flags) *vi_flags = (v.Flags & D3D12_VIEW_INSTANCING_FLAG_ENABLE_VIEW_INSTANCE_MASKING) ? 1u : 0u;
        for (UINT i = 0; i < v.ViewInstanceCount; i++) {
          if (vi_vp) vi_vp[i] = (uint8_t)v.pViewInstanceLocations[i].ViewportArrayIndex;
          if (vi_rt) vi_rt[i] = (uint8_t)v.pViewInstanceLocations[i].RenderTargetArrayIndex;
        }
      })
    default:
      D3D12MTL_ERR("CreatePipelineState: subobject type %u not supported", type);
      return E_INVALIDARG;
    }
#undef SUB
    p += step;
  }
  const bool has_gfx = g.VS.BytecodeLength > 0 || g.PS.BytecodeLength > 0 || g.DS.BytecodeLength > 0 ||
                       g.HS.BytecodeLength > 0 || g.GS.BytecodeLength > 0;
  const bool has_as = as.BytecodeLength > 0;
  const bool has_ms = ms.BytecodeLength > 0;
  if (compute && (has_gfx || has_as || has_ms)) return E_INVALIDARG;
  if (has_as && !has_ms) return E_INVALIDARG;
  if (has_ms && (g.VS.BytecodeLength > 0 || g.DS.BytecodeLength > 0 || g.HS.BytecodeLength > 0 ||
                 g.GS.BytecodeLength > 0 || g.StreamOutput.NumEntries > 0 || g.StreamOutput.NumStrides > 0))
    return E_INVALIDARG;
  return S_OK;
}

HRESULT STDMETHODCALLTYPE Device::CreatePipelineState(const D3D12_PIPELINE_STATE_STREAM_DESC *desc, REFIID riid, void **ppv) {
  if (ppv) *ppv = nullptr;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC g = {};
  D3D12_COMPUTE_PIPELINE_STATE_DESC c = {};
  D3D12_SHADER_BYTECODE as = {}, ms = {};
  bool compute = false, indep_stencil = false, depth_bounds = false;
  uint8_t back_sr = 0xff, back_sw = 0xff;
  uint8_t vi_count = 0, vi_flags = 0, vi_vp[4] = {}, vi_rt[4] = {};
  HRESULT hr = parse_pipeline_stream(desc, g, c, as, ms, compute, &indep_stencil, &back_sr, &back_sw, &depth_bounds,
                                     &vi_count, &vi_flags, vi_vp, vi_rt);
  if (FAILED(hr)) return hr;
  if (compute) return create_object<PipelineState>(riid, ppv, this, c);
  PipelineState *obj = (ms.pShaderBytecode && ms.BytecodeLength) ? new PipelineState(this, g, as, ms) : new PipelineState(this, g);
  if (indep_stencil) obj->set_independent_stencil_masks(back_sr, back_sw);
  if (depth_bounds) obj->set_depth_bounds(true);
  if (vi_count > 0) obj->set_view_instancing(vi_count, vi_flags, vi_vp, vi_rt);
  hr = obj->init();
  if (FAILED(hr)) { obj->Release(); return hr; }
  if (!ppv) { obj->Release(); return S_FALSE; }
  hr = obj->QueryInterface(riid, ppv);
  obj->Release();
  return hr;
}

HRESULT make_resource_ext(Device *dev, const D3D12_HEAP_PROPERTIES &heap, D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC &desc,
                          const Placement &place, bool force_view, bool sparse, REFIID riid, void **ppv,
                          const D3D12_MIP_REGION *fb_region) {
  if (ppv) *ppv = nullptr;
  if (FAILED(dev->GetDeviceRemovedReason())) return dev->GetDeviceRemovedReason();
  if ((int)heap.Type == 5  ) return E_INVALIDARG;
  if (heap.Type == D3D12_HEAP_TYPE_CUSTOM) {
    if (heap.MemoryPoolPreference != D3D12_MEMORY_POOL_L0) return E_INVALIDARG;
    if (heap.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE &&
        heap.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE &&
        heap.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_WRITE_BACK)
      return E_INVALIDARG;
  } else if (heap.Type != D3D12_HEAP_TYPE_DEFAULT && heap.Type != D3D12_HEAP_TYPE_UPLOAD &&
             heap.Type != D3D12_HEAP_TYPE_READBACK) {
    return E_INVALIDARG;
  } else if (heap.MemoryPoolPreference != D3D12_MEMORY_POOL_UNKNOWN ||
             heap.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_UNKNOWN) {
    return E_INVALIDARG;
  }
  const bool is_fb = is_sampler_feedback_format(desc.Format);
  if (!is_fb && !valid_resource_desc(desc, force_view)) return E_INVALIDARG;
  if (is_fb && !fb_region) return E_INVALIDARG;
  if ((heap.Type == D3D12_HEAP_TYPE_UPLOAD || heap.Type == D3D12_HEAP_TYPE_READBACK) &&
      (desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
    return E_INVALIDARG;
  if (!ppv) return S_FALSE;
  auto *r = new Resource(dev, heap, flags, desc, place);
  r->force_format_view = force_view;
  r->sparse = sparse;
  if (fb_region) r->set_feedback_region(*fb_region);
  if (HRESULT hr = r->init(); FAILED(hr)) { r->Release(); return hr; }
  HRESULT hr = r->QueryInterface(riid, ppv);
  r->Release();
  return hr;
}

HRESULT make_resource(Device *dev, const D3D12_HEAP_PROPERTIES &heap, D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC &desc,
                      const Placement &place, bool force_view, bool sparse, REFIID riid, void **ppv) {
  return make_resource_ext(dev, heap, flags, desc, place, force_view, sparse, riid, ppv, nullptr);
}

static bool castable_needs_format_view(DXGI_FORMAT base, UINT32 count, const DXGI_FORMAT *list) {
  if (!count || !list) return false;
  const uint32_t base_mtl = format_info(base).mtl;
  for (UINT32 i = 0; i < count; i++) {
    if (list[i] != base && format_info(list[i]).mtl != base_mtl) return true;
  }
  return false;
}

HRESULT STDMETHODCALLTYPE Device::CreateCommittedResource3(const D3D12_HEAP_PROPERTIES *heap, D3D12_HEAP_FLAGS flags,
                                                           const D3D12_RESOURCE_DESC1 *desc, D3D12_BARRIER_LAYOUT layout,
                                                           const D3D12_CLEAR_VALUE *, ID3D12ProtectedResourceSession *,
                                                           UINT32 castable, const DXGI_FORMAT *castable_formats, REFIID riid, void **ppv) {
  if (ppv) *ppv = nullptr;
  if (!heap || !desc) return E_INVALIDARG;
  const bool is_fb = is_sampler_feedback_format(desc->Format);
  if (is_fb) {
    if (!validate_sampler_feedback_desc1(*desc)) return E_INVALIDARG;
  } else if (has_nonzero_mip_region(desc->SamplerFeedbackMipRegion)) {
    return E_INVALIDARG;
  }
  D3D12_RESOURCE_DESC d = from_desc1(*desc);
  if (!validate_castable_resource(d, layout, true, castable, castable_formats)) return E_INVALIDARG;
  const bool need_view = castable_needs_format_view(d.Format, castable, castable_formats) ||
                         (castable > 0 && (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0);
  return make_resource_ext(this, *heap, flags, d, Placement(), need_view,
                           false, riid, ppv, is_fb ? &desc->SamplerFeedbackMipRegion : nullptr);
}

HRESULT STDMETHODCALLTYPE Device::CreatePlacedResource2(ID3D12Heap *heap, UINT64 offset, const D3D12_RESOURCE_DESC1 *desc,
                                                        D3D12_BARRIER_LAYOUT layout, const D3D12_CLEAR_VALUE *, UINT32 castable,
                                                        const DXGI_FORMAT *castable_formats, REFIID riid, void **ppv) {
  if (ppv) *ppv = nullptr;
  if (!heap || !desc) return E_INVALIDARG;
  const bool is_fb = is_sampler_feedback_format(desc->Format);
  if (is_fb) {
    if (!validate_sampler_feedback_desc1(*desc)) return E_INVALIDARG;
  } else if (has_nonzero_mip_region(desc->SamplerFeedbackMipRegion)) {
    return E_INVALIDARG;
  }
  D3D12_RESOURCE_DESC d = from_desc1(*desc);
  if (!validate_castable_resource(d, layout, true, castable, castable_formats)) return E_INVALIDARG;
  Heap *h = static_cast<Heap *>(heap);
  const D3D12_HEAP_DESC &hd = h->desc();
  D3D12_RESOURCE_ALLOCATION_INFO ai = {};
  if (h->imported_ptr()) {
    if (is_fb || !validate_imported_heap_placement(h, offset, d, ai)) return E_INVALIDARG;
  } else {
    ai = is_fb ? allocation_info_desc1(this, 1, desc, nullptr) : allocation_info(1, &d, nullptr, castable > 0);
    if (ai.SizeInBytes == UINT64_MAX || ai.Alignment == 0) return E_INVALIDARG;
    UINT64 eff_size = hd.SizeInBytes;
    if (!try_align_up(hd.SizeInBytes, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT, &eff_size)) eff_size = hd.SizeInBytes;
    if ((offset % ai.Alignment) != 0 || offset > eff_size || ai.SizeInBytes > eff_size - offset)
      return E_INVALIDARG;
  }
  Placement place;
  if (h->imported_ptr()) place = {0, offset, h->storage(), static_cast<uint8_t *>(h->imported_ptr()) + offset};
  else if (h->mtl_heap()) place = {h->mtl_heap(), offset, h->storage(), nullptr};
  const bool need_view = castable_needs_format_view(d.Format, castable, castable_formats);
  return make_resource_ext(this, hd.Properties, hd.Flags, d, place, need_view, false, riid, ppv,
                           is_fb ? &desc->SamplerFeedbackMipRegion : nullptr);
}

void STDMETHODCALLTYPE Device::GetRaytracingAccelerationStructurePrebuildInfo(
    const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS *in, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO *info) {
  if (!info) return;
  *info = {};
  if (!in || !supports_raytracing()) return;
  std::vector<d3dmtl_rt_geom_desc> geoms;
  rt_geoms(*in, geoms);
  d3dmtl_rt_prebuild_info a = {};
  a.device = handle();
  a.is_tlas = in->Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
  a.build_flags = in->Flags;
  a.count = a.is_tlas ? in->NumDescs : (uint32_t)geoms.size();
  a.geoms = (uint64_t)(uintptr_t)geoms.data();
  if (backend_call(D3DMTL_CALL_RT_PREBUILD_INFO, &a) != D3DMTL_OK) return;
  info->ResultDataMaxSizeInBytes = a.result_bytes;
  info->ScratchDataSizeInBytes = a.scratch_bytes;
  info->UpdateScratchDataSizeInBytes = a.update_scratch_bytes;
}

namespace {
constexpr GUID kRtDriverGuid = {0x44334431, 0x324d, 0x544c, {'D', 'X', 'R', 'S', 'E', 'R', '0', '1'}};
constexpr uint8_t kRtDriverVer[16] = {'D', '3', 'D', '1', '2', 'M', 'T', 'L', '_', 'A', 'S', '_', 'V', '0', '0', '1'};
}

D3D12_DRIVER_MATCHING_IDENTIFIER_STATUS STDMETHODCALLTYPE Device::CheckDriverMatchingIdentifier(
    D3D12_SERIALIZED_DATA_TYPE SerializedDataType,
    const D3D12_SERIALIZED_DATA_DRIVER_MATCHING_IDENTIFIER *pIdentifierToCheck) {
  if (SerializedDataType != D3D12_SERIALIZED_DATA_RAYTRACING_ACCELERATION_STRUCTURE || !supports_raytracing())
    return D3D12_DRIVER_MATCHING_IDENTIFIER_UNSUPPORTED_TYPE;
  if (!pIdentifierToCheck || memcmp(&pIdentifierToCheck->DriverOpaqueGUID, &kRtDriverGuid, sizeof(GUID)) != 0)
    return D3D12_DRIVER_MATCHING_IDENTIFIER_UNRECOGNIZED;
  if (memcmp(pIdentifierToCheck->DriverOpaqueVersioningData, kRtDriverVer, 16) != 0)
    return D3D12_DRIVER_MATCHING_IDENTIFIER_INCOMPATIBLE_VERSION;
  return D3D12_DRIVER_MATCHING_IDENTIFIER_COMPATIBLE_WITH_DEVICE;
}

HRESULT STDMETHODCALLTYPE Device::CreateSharedHandle(ID3D12DeviceChild *pObject, const SECURITY_ATTRIBUTES *pAttributes,
                                                     DWORD Access, LPCWSTR Name, HANDLE *pHandle) {
  return shared_handle_create(this, pObject, pAttributes, Access, Name, pHandle);
}

HRESULT STDMETHODCALLTYPE Device::OpenSharedHandle(HANDLE NTHandle, REFIID riid, void **ppvObj) {
  return shared_handle_open(this, NTHandle, riid, ppvObj);
}

HRESULT STDMETHODCALLTYPE Device::OpenSharedHandleByName(LPCWSTR Name, DWORD Access, HANDLE *pNTHandle) {
  return shared_handle_open_by_name(Name, Access, pNTHandle);
}

}
