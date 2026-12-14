// d3d12mtl — CBV/SRV/UAV/sampler descriptors. SPDX-License-Identifier: LGPL-2.1-or-later
//
// Descriptors are Metal Shader Converter IRDescriptorTableEntry values (24 bytes), written
// straight into the heap (CPU memory, or the shared MTLBuffer of a shader-visible heap):
//   buffer view  {gpuVA, 0, size}                    (IRDescriptorTableSetBuffer)
//   texture      {0, MTLResourceID, minLOD float}    (IRDescriptorTableSetTexture)
//   sampler      {MTLResourceID, 0, lodBias float}   (IRDescriptorTableSetSampler)
// Only samplers and texture views that differ from the whole texture cross to the backend
// (once per distinct sampler/view); buffer and whole-texture descriptors are plain writes.
#include "frontend.hpp"
#include "view_validate.hpp"
#include "../common/formats.hpp"

#include <algorithm>
#include <atomic>
#include <map>
#include <string>
#include <mutex>
#include <unordered_map>

namespace d3d12mtl {

namespace {

std::mutex dbg_lock;
std::unordered_map<uint64_t, D3D12_SAMPLER_DESC> dbg_samplers;
d3dmtl_descriptor *slot(D3D12_CPU_DESCRIPTOR_HANDLE h) { return reinterpret_cast<d3dmtl_descriptor *>(h.ptr); }

std::mutex uav_lock;
std::unordered_map<uint64_t, UavInfo> uav_table;
void remember_uav(D3D12_CPU_DESCRIPTOR_HANDLE h, const UavInfo &u) {
  std::lock_guard<std::mutex> g(uav_lock);
  uav_table[h.ptr] = u;
}

uint32_t float_bits(float f) {
  uint32_t u;
  memcpy(&u, &f, 4);
  return u;
}

void write_buffer(d3dmtl_descriptor *d, uint64_t va, uint64_t size) {
  d->gpu_va = va;
  d->texture_view_id = 0;
  d->metadata = size & 0xffffffffull; // kIRBufSizeMask at kIRBufSizeOffset 0
}

void write_texture(d3dmtl_descriptor *d, uint64_t resource_id, float min_lod) {
  d->gpu_va = 0;
  d->texture_view_id = resource_id;
  d->metadata = float_bits(min_lod);
}

// Buffer SRV/UAV: structured (stride), raw (R32_TYPELESS, 4-byte elements) or typed
// (Buffer<T>: a texture-buffer view, as MSC's IRDescriptorTableSetBufferView encodes it).
void write_buffer_view(d3dmtl_descriptor *d, Resource *r, DXGI_FORMAT fmt, UINT64 first, UINT num, UINT stride, bool raw,
                       bool writable) {
  if (stride || raw) {
    UINT elem = stride ? stride : 4;
    write_buffer(d, r->GetGPUVirtualAddress() + first * elem, (uint64_t)num * elem);
    return;
  }
  bool rgb32 = false;
  uint32_t view_mtl = 0;
  uint32_t elem_bytes = 0;
  uint64_t view_first = first;
  uint32_t view_num = num;
  if (fmt == DXGI_FORMAT_R32G32B32_FLOAT || fmt == DXGI_FORMAT_R32G32B32_UINT || fmt == DXGI_FORMAT_R32G32B32_SINT) {
    rgb32 = true;
    view_mtl = fmt == DXGI_FORMAT_R32G32B32_FLOAT ? mtlfmt::R32Float
             : fmt == DXGI_FORMAT_R32G32B32_UINT  ? mtlfmt::R32Uint
                                                  : mtlfmt::R32Sint;
    elem_bytes = 4;
    view_first = first * 3;
    view_num = num * 3;
  } else {
    FormatInfo fi = format_info(fmt);
    if (!fi.mtl || fi.block != 1) {
      D3D12MTL_ERR("typed buffer view with format %u not supported", fmt);
      return;
    }
    view_mtl = fi.mtl;
    elem_bytes = fi.bytes;
  }
  uint64_t id = 0;
  uint32_t elem_off = 0;
  if (!r->typed_view(view_mtl, elem_bytes, view_first, view_num, writable, &id, &elem_off, rgb32)) return;
  const uint32_t d3d_bytes = rgb32 ? 12u : elem_bytes;
  d->gpu_va = r->GetGPUVirtualAddress() + first * d3d_bytes;
  d->texture_view_id = id;
  // As metal_irconverter_runtime.h's IRDescriptorTableGetBufferMetadata encodes it. MSC 4.0.3
  // does not seem to apply the element offset (tests/m3_formats saw reads from the aligned
  // start), so views whose first element is not 16-byte aligned read shifted data: logged.
  // The backend encodes the offset (and RGB32 emulation bit) in the view's width instead and
  // rewritten shaders decode it (D3D12MTL_TYPED_OFFSET=0: off).
  d->metadata = ((uint64_t)num * d3d_bytes & 0xffffffffull) | ((uint64_t)(elem_off & 0xff) << 32) | (1ull << 63);
}

uint32_t view_format(Resource *r, DXGI_FORMAT f) {
  // Stencil SRVs read the stencil plane: an X32_Stencil8 view (the backend swizzles the value
  // into G, where D3D puts it). Without this, UE's CustomStencil read depth bits as stencil and
  // post-process materials masked by it turned characters into black/white noise.
  if ((f == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT || f == DXGI_FORMAT_X24_TYPELESS_G8_UINT) &&
      r->mtl_format() == mtlfmt::Depth32Float_Stencil8)
    return mtlfmt::X32_Stencil8;
  // Depth textures are otherwise read as themselves (Metal cannot view them in a colour format).
  if (f == DXGI_FORMAT_UNKNOWN || is_depth_format(r->mtl_format())) return r->mtl_format();
  uint32_t m = format_info(f).mtl;
  return m ? m : r->mtl_format();
}

} // namespace

void STDMETHODCALLTYPE Device::CreateConstantBufferView(const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc,
                                                        D3D12_CPU_DESCRIPTOR_HANDLE dest) {
  d3dmtl_descriptor *d = slot(dest);
  if (!desc) { memset(d, 0, sizeof(*d)); return; }
  write_buffer(d, desc->BufferLocation, desc->SizeInBytes);
}

// Shaders are converted with IRCompatibilityFlagForceTextureArray (shader.mm): HLSL can read an
// array view through a Texture2D declaration and the reverse, and Metal returns garbage when the
// view type does not match the shader. So every 1D/2D view is a 2D-array view, cubes are cube
// arrays and multisampled textures multisampled arrays.
uint32_t array_view_type(uint32_t type) {
  switch (type) {
  case mtltex::Type1D: case mtltex::Type1DArray: case mtltex::Type2D: case mtltex::Type2DArray: return mtltex::Type2DArray;
  case mtltex::TypeCube: case mtltex::TypeCubeArray: return mtltex::TypeCubeArray;
  case mtltex::Type2DMultisample: case mtltex::Type2DMultisampleArray: return mtltex::Type2DMultisampleArray;
  default: return type;
  }
}

void STDMETHODCALLTYPE Device::CreateShaderResourceView(ID3D12Resource *res, const D3D12_SHADER_RESOURCE_VIEW_DESC *desc,
                                                        D3D12_CPU_DESCRIPTOR_HANDLE dest) {
  d3dmtl_descriptor *d = slot(dest);
  memset(d, 0, sizeof(*d)); // null descriptor
  if (desc && desc->ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
    d->gpu_va = desc->RaytracingAccelerationStructure.Location; // MSC reads the AS header at this address
    return;
  }
  if (!res) return;
  auto *r = static_cast<Resource *>(res);
  const D3D12_RESOURCE_DESC &rd = r->desc();

  if (r->is_buffer()) {
    if (!desc || desc->ViewDimension != D3D12_SRV_DIMENSION_BUFFER) return;
    write_buffer_view(d, r, desc->Format, desc->Buffer.FirstElement, desc->Buffer.NumElements,
                      desc->Buffer.StructureByteStride, desc->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW, false);
    return;
  }

  if (desc && desc->Shader4ComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING) {
    static std::mutex m;
    static std::vector<std::pair<UINT, UINT>> seen;
    std::lock_guard<std::mutex> g(m);
    std::pair<UINT, UINT> key{desc->Shader4ComponentMapping, (UINT)desc->Format};
    if (std::find(seen.begin(), seen.end(), key) == seen.end() && seen.size() < 32) {
      seen.push_back(key);
      D3D12MTL_ERR("SRV component mapping %#x (format %u) is ignored", key.first, key.second);
    }
  }
  uint32_t lvl0 = 0, nlvl = rd.MipLevels, sl0 = 0, nsl = r->array_size();
  DXGI_FORMAT resolved_srv_fmt = DXGI_FORMAT_UNKNOWN;
  if (!validate_texture_srv(r, desc, lvl0, nlvl, sl0, nsl, resolved_srv_fmt)) {
    D3D12MTL_ERR("CreateShaderResourceView: invalid texture SRV refused (res fmt %u, view fmt %u)",
                 rd.Format, desc ? desc->Format : 0);
    return;
  }
  uint32_t fmt = view_format(r, resolved_srv_fmt);
  uint32_t type = r->texture_type();
  float min_lod = 0;
  if (desc) {
    auto clamp_lod = [&](UINT most, float clamp) {
      min_lod = std::max(0.0f, clamp - (float)most);
    };
    switch (desc->ViewDimension) {
    case D3D12_SRV_DIMENSION_TEXTURE1D: type = mtltex::Type1D; clamp_lod(desc->Texture1D.MostDetailedMip, desc->Texture1D.ResourceMinLODClamp); break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: type = mtltex::Type1DArray; clamp_lod(desc->Texture1DArray.MostDetailedMip, desc->Texture1DArray.ResourceMinLODClamp); break;
    case D3D12_SRV_DIMENSION_TEXTURE2D: type = mtltex::Type2D; clamp_lod(desc->Texture2D.MostDetailedMip, desc->Texture2D.ResourceMinLODClamp); break;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: type = mtltex::Type2DArray; clamp_lod(desc->Texture2DArray.MostDetailedMip, desc->Texture2DArray.ResourceMinLODClamp); break;
    case D3D12_SRV_DIMENSION_TEXTURE2DMS: type = mtltex::Type2DMultisample; break;
    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: type = mtltex::Type2DMultisampleArray; break;
    case D3D12_SRV_DIMENSION_TEXTURE3D: type = mtltex::Type3D; clamp_lod(desc->Texture3D.MostDetailedMip, desc->Texture3D.ResourceMinLODClamp); break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE: type = mtltex::TypeCube; clamp_lod(desc->TextureCube.MostDetailedMip, desc->TextureCube.ResourceMinLODClamp); break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: type = mtltex::TypeCubeArray; clamp_lod(desc->TextureCubeArray.MostDetailedMip, desc->TextureCubeArray.ResourceMinLODClamp); break;
    default: return;
    }
  }
  type = array_view_type(type);
  const bool need_obj_view = peek_enabled() && getenv_any("D3D12MTL_PEEK_VIEWS") != nullptr;
  if (uint64_t id = r->view_id(fmt, type, lvl0, nlvl, sl0, nsl, need_obj_view)) {
    write_texture(d, id, min_lod);
    if (peek_enabled()) dbg_note_srv(id, {need_obj_view ? r->last_view_ : r->handle(), need_obj_view ? 0u : lvl0, need_obj_view ? 0u : sl0});
    if (trace_enabled()) {
      char info[200];
      snprintf(info, sizeof(info), "texture %p h%#llx %llux%ux%u dim %u res fmt %u view fmt %u (mtl %u) mapping %#x mips %u@%u view dim %u type %u slices %u@%u",
               (void *)r, (unsigned long long)r->handle(), (unsigned long long)rd.Width, rd.Height, rd.DepthOrArraySize, rd.Dimension, rd.Format,
               desc ? desc->Format : 0, fmt, desc ? desc->Shader4ComponentMapping : 0, nlvl, lvl0,
               desc ? desc->ViewDimension : 0, type, nsl, sl0);
      dbg_note_texture(id, info);
    }
  } else {
    static std::atomic<int> logged{0};
    if (logged++ < 20)
      D3D12MTL_ERR("SRV left null: no view of texture %p (%llux%u dim %u fmt %u, view fmt %u type %u mips %u@%u slices %u@%u)",
                   (void *)r, (unsigned long long)rd.Width, rd.Height, rd.Dimension, rd.Format, fmt, type, nlvl, lvl0, nsl, sl0);
  }
}

void STDMETHODCALLTYPE Device::CreateUnorderedAccessView(ID3D12Resource *res, ID3D12Resource *counter,
                                                         const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc,
                                                         D3D12_CPU_DESCRIPTOR_HANDLE dest) {
  d3dmtl_descriptor *d = slot(dest);
  memset(d, 0, sizeof(*d));
  {
    std::lock_guard<std::mutex> g(uav_lock);
    uav_table.erase(dest.ptr);
  }
  if (!res) return;
  auto *r = static_cast<Resource *>(res);

  if (r->is_buffer()) {
    if (!desc || desc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER) return;
    if (!(r->desc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return;
    const bool raw = (desc->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0;
    const bool structured = desc->Buffer.StructureByteStride != 0;
    if (raw && (structured || desc->Format != DXGI_FORMAT_R32_TYPELESS)) return;
    if (structured && desc->Format != DXGI_FORMAT_UNKNOWN) return;
    if (!raw && !structured && !format_info(desc->Format).mtl) return;
    write_buffer_view(d, r, desc->Format, desc->Buffer.FirstElement, desc->Buffer.NumElements,
                      desc->Buffer.StructureByteStride, raw, true);
    // UAV counter (append/consume buffers, IncrementCounter/DecrementCounter): Metal Shader Converter
    // reads the counter as element textureViewOffsetInElements of an R32Uint texture buffer bound as
    // the descriptor's texture view (metal_irconverter_runtime.h, IRRuntimeCreateAppendBufferView).
    // D3D12 keeps it in another buffer at CounterOffsetInBytes (4096-aligned): a one-element R32Uint
    // view of that buffer goes into the descriptor.
    if (counter && desc->Buffer.StructureByteStride) {
      auto *cr = static_cast<Resource *>(counter);
      uint64_t id = 0;
      uint32_t eo = 0;
      if (cr->is_buffer() && cr->typed_view(mtlfmt::R32Uint, 4, desc->Buffer.CounterOffsetInBytes / 4, 1, true, &id, &eo)) {
        d->texture_view_id = id;
        d->metadata = (d->metadata & 0xffffffffull) | ((uint64_t)(eo & 0xff) << 32); // not a typed buffer
      } else {
        D3D12MTL_ERR("UAV counter: no view of the counter buffer at offset %llu", (unsigned long long)desc->Buffer.CounterOffsetInBytes);
      }
    }
    UavInfo u;
    bool typed = !desc->Buffer.StructureByteStride && !(desc->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW);
    static const bool log_ei = getenv_any("D3D12MTL_LOG_EI") != nullptr;
    static std::atomic<int> logged{0};
    if (log_ei && logged++ < 3000)
      D3D12MTL_ERR("buffer UAV of %p (%llu B): fmt %u first %llu num %u stride %u flags %u counter %p", (void *)r,
                   (unsigned long long)r->desc().Width, desc->Format, (unsigned long long)desc->Buffer.FirstElement,
                   desc->Buffer.NumElements, desc->Buffer.StructureByteStride, desc->Buffer.Flags, (void *)counter);
    uint32_t elem = desc->Buffer.StructureByteStride ? desc->Buffer.StructureByteStride
                    : typed ? format_info(desc->Format).bytes : 4;
    u.format = typed ? desc->Format : DXGI_FORMAT_UNKNOWN;
    u.offset = desc->Buffer.FirstElement * elem;
    u.size = (uint64_t)desc->Buffer.NumElements * elem;
    remember_uav(dest, u);
    return;
  }

  uint32_t type = r->texture_type(), lvl = 0, sl0 = 0, nsl = r->array_size();
  DXGI_FORMAT resolved_uav_fmt = DXGI_FORMAT_UNKNOWN;
  if (!validate_texture_uav(r, desc, lvl, sl0, nsl, resolved_uav_fmt)) {
    D3D12MTL_ERR("CreateUnorderedAccessView: invalid texture UAV refused (res fmt %u, view fmt %u)",
                 r->desc().Format, desc ? desc->Format : 0);
    return;
  }
  uint32_t fmt = view_format(r, resolved_uav_fmt);
  if (desc) {
    switch (desc->ViewDimension) {
    case D3D12_UAV_DIMENSION_TEXTURE1D: type = mtltex::Type1D; break;
    case D3D12_UAV_DIMENSION_TEXTURE1DARRAY: type = mtltex::Type1DArray; break;
    case D3D12_UAV_DIMENSION_TEXTURE2D: type = mtltex::Type2D; break;
    case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: type = mtltex::Type2DArray; break;
    case D3D12_UAV_DIMENSION_TEXTURE3D: type = mtltex::Type3D; break;
    default: return;
    }
  }
  type = array_view_type(type);
  const bool need_obj_uav = peek_enabled() && getenv_any("D3D12MTL_PEEK_VIEWS") != nullptr;
  if (uint64_t id = r->view_id(fmt, type, lvl, 1, sl0, nsl, need_obj_uav)) {
    write_texture(d, id, 0);
    // A texture kept in a buffer (64-bit atomic emulation): the descriptor also carries the buffer,
    // which the rewritten shaders reach as a raw buffer through the same binding. The size in the
    // metadata reads as a ~1e-38 min-LOD clamp on the texture side.
    if (r->atomic_buffer_va()) {
      d->gpu_va = r->atomic_buffer_va();
      d->metadata = r->atomic_buffer_size() & 0xffffffffull;
    }
    if (trace_enabled()) {
      const auto &rd = r->desc();
      char info[200];
      snprintf(info, sizeof(info), "UAV of texture %p (handle %#llx) %llux%u res fmt %u view fmt %u level %u", (void *)r,
               (unsigned long long)r->handle(), (unsigned long long)rd.Width, rd.Height, rd.Format, fmt, lvl);
      dbg_note_texture(id, info);
    }
    if (peek_enabled()) dbg_note_uav(id, {need_obj_uav ? r->last_view_ : r->handle(), need_obj_uav ? 0u : lvl, need_obj_uav ? 0u : sl0});
  }
  UavInfo u;
  u.format = desc && desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : r->desc().Format;
  u.level = lvl;
  u.first_slice = sl0;
  u.num_slices = nsl;
  remember_uav(dest, u);
}

void STDMETHODCALLTYPE Device::CreateSampler(const D3D12_SAMPLER_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
  d3dmtl_descriptor *d = slot(dest);
  memset(d, 0, sizeof(*d));
  if (!desc) return;
  d3dmtl_sampler_create a = {};
  a.device = handle();
  a.filter = desc->Filter;
  a.address_u = desc->AddressU;
  a.address_v = desc->AddressV;
  a.address_w = desc->AddressW;
  a.mip_lod_bias = desc->MipLODBias;
  a.max_anisotropy = desc->MaxAnisotropy;
  a.comparison = desc->ComparisonFunc;
  memcpy(a.border_color, desc->BorderColor, sizeof(a.border_color));
  a.min_lod = desc->MinLOD;
  a.max_lod = desc->MaxLOD;
  if (backend_call(D3DMTL_CALL_SAMPLER_CREATE, &a) != D3DMTL_OK) return;
  if (trace_enabled()) {
    std::lock_guard<std::mutex> g(dbg_lock);
    dbg_samplers[a.resource_id] = *desc;
  }
  d->gpu_va = a.resource_id;
  d->metadata = float_bits(desc->MipLODBias);
}

void STDMETHODCALLTYPE Device::CopyDescriptorsSimple(UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src,
                                                     D3D12_DESCRIPTOR_HEAP_TYPE type) {
  memcpy(reinterpret_cast<void *>(dst.ptr), reinterpret_cast<const void *>(src.ptr),
         (size_t)n * DescriptorHeap::increment(type));
}

void STDMETHODCALLTYPE Device::CopyDescriptors(UINT ndst, const D3D12_CPU_DESCRIPTOR_HANDLE *dst_starts,
                                               const UINT *dst_sizes, UINT nsrc,
                                               const D3D12_CPU_DESCRIPTOR_HANDLE *src_starts, const UINT *src_sizes,
                                               D3D12_DESCRIPTOR_HEAP_TYPE type) {
  // Walk both range lists one descriptor at a time (ranges may split differently).
  UINT inc = DescriptorHeap::increment(type);
  UINT di = 0, doff = 0, si = 0, soff = 0;
  while (di < ndst && si < nsrc) {
    UINT dsize = dst_sizes ? dst_sizes[di] : 1, ssize = src_sizes ? src_sizes[si] : 1;
    UINT n = std::min(dsize - doff, ssize - soff);
    memcpy(reinterpret_cast<void *>(dst_starts[di].ptr + (SIZE_T)doff * inc),
           reinterpret_cast<const void *>(src_starts[si].ptr + (SIZE_T)soff * inc), (size_t)n * inc);
    doff += n;
    soff += n;
    if (doff == dsize) { di++; doff = 0; }
    if (soff == ssize) { si++; soff = 0; }
  }
}

bool find_uav(uint64_t cpu_address, UavInfo *out) {
  std::lock_guard<std::mutex> g(uav_lock);
  auto it = uav_table.find(cpu_address);
  if (it == uav_table.end()) return false;
  *out = it->second;
  return true;
}

// ---- debug registries (D3D12MTL_TRACE_PS) ----
namespace {
std::map<uint64_t, std::pair<uint64_t, const uint8_t *>> dbg_memory; // GPU address -> (size, CPU pointer)
} // namespace

// getenv that also sees variables set after a Windows process started (the PE side's getenv
// reads the CRT's copy). Returns a pointer to static storage per name (debug use only).
const char *getenv_any(const char *name) {
  if (const char *v = std::getenv(name)) return v;
#ifdef _WIN32
  static std::mutex m;
  static std::map<std::string, std::string> cache;
  std::lock_guard<std::mutex> g(m);
  char buf[256];
  DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
  if (!n || n >= sizeof(buf)) return nullptr;
  return (cache[name] = buf).c_str();
#else
  return nullptr;
#endif
}

bool trace_enabled() {
  static const bool on = getenv_any("D3D12MTL_TRACE_PS") != nullptr || getenv_any("D3D12MTL_PEEK_DIR") != nullptr;
  return on;
}
void dbg_register_memory(uint64_t gpu, uint64_t size, const void *cpu) {
  if (!trace_enabled() || !gpu || !cpu) return;
  std::lock_guard<std::mutex> g(dbg_lock);
  dbg_memory[gpu] = {size, (const uint8_t *)cpu};
}
void dbg_unregister_memory(uint64_t gpu) {
  if (!trace_enabled() || !gpu) return;
  std::lock_guard<std::mutex> g(dbg_lock);
  dbg_memory.erase(gpu);
}
const uint8_t *dbg_cpu(uint64_t gpu, uint64_t bytes) {
  std::lock_guard<std::mutex> g(dbg_lock);
  auto it = dbg_memory.upper_bound(gpu);
  if (it == dbg_memory.begin()) return nullptr;
  --it;
  if (gpu + bytes > it->first + it->second.first) return nullptr;
  return it->second.second + (gpu - it->first);
}
namespace {
std::unordered_map<uint64_t, std::string> dbg_textures;
}
void dbg_note_texture(uint64_t id, const char *info) {
  std::lock_guard<std::mutex> g(dbg_lock);
  dbg_textures[id] = info;
}
std::string dbg_texture(uint64_t id) {
  std::lock_guard<std::mutex> g(dbg_lock);
  auto it = dbg_textures.find(id);
  return it == dbg_textures.end() ? std::string() : it->second;
}
bool peek_enabled() {
  static const bool on = getenv_any("D3D12MTL_PEEK_DIR") != nullptr;
  return on;
}
namespace {
std::unordered_map<uint64_t, DbgUav> dbg_uavs;
}
std::unordered_map<uint64_t, DbgUav> dbg_srvs;
void dbg_note_srv(uint64_t id, DbgUav u) {
  std::lock_guard<std::mutex> g(dbg_lock);
  dbg_srvs[id] = u;
}
bool dbg_srv(uint64_t id, DbgUav *out) {
  std::lock_guard<std::mutex> g(dbg_lock);
  auto it = dbg_srvs.find(id);
  if (it == dbg_srvs.end()) return false;
  *out = it->second;
  return true;
}
// A destroyed texture's views must not be peeked later (its handle is freed; view ids are reused).
void dbg_forget_texture(d3dmtl_handle h) {
  std::lock_guard<std::mutex> g(dbg_lock);
  for (auto *m : {&dbg_srvs, &dbg_uavs})
    for (auto it = m->begin(); it != m->end();)
      it = it->second.texture == h ? m->erase(it) : std::next(it);
}
void dbg_note_uav(uint64_t id, DbgUav u) {
  std::lock_guard<std::mutex> g(dbg_lock);
  dbg_uavs[id] = u;
}
bool dbg_uav(uint64_t id, DbgUav *out) {
  std::lock_guard<std::mutex> g(dbg_lock);
  auto it = dbg_uavs.find(id);
  if (it == dbg_uavs.end()) return false;
  *out = it->second;
  return true;
}
const D3D12_SAMPLER_DESC *dbg_sampler(uint64_t id) {
  std::lock_guard<std::mutex> g(dbg_lock);
  auto it = dbg_samplers.find(id);
  return it == dbg_samplers.end() ? nullptr : &it->second;
}

} // namespace d3d12mtl
