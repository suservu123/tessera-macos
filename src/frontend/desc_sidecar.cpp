#include "desc_sidecar.hpp"
#include "format_caps.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace d3d12mtl {

namespace {

struct HeapSidecarSpan {
  uintptr_t cpu_start = 0;
  uintptr_t cpu_end = 0;
  uint8_t *sc_cpu = nullptr;
  uint32_t inc = D3DMTL_DESCRIPTOR_SIZE;
  uint32_t count = 0;
};

struct ResidencyPool {
  d3dmtl_handle buffer = 0;
  uint8_t *cpu = nullptr;
  uint64_t gpu = 0;
  uint32_t cap = 0;
  uint32_t next_off = 0;
};

struct ResidencySlot {
  Device *dev = nullptr;
  uint32_t offset = D3DMTL_RESIDENCY_NONE;
  uint32_t total_tiles = 0;
};

std::mutex &sc_lock() {
  static auto *m = new std::mutex();
  return *m;
}

std::map<uintptr_t, HeapSidecarSpan> &heap_spans() {
  static auto *m = new std::map<uintptr_t, HeapSidecarSpan>();
  return *m;
}

std::unordered_map<Device *, ResidencyPool> &res_pools() {
  static auto *m = new std::unordered_map<Device *, ResidencyPool>();
  return *m;
}

std::unordered_map<Resource *, ResidencySlot> &res_slots() {
  static auto *m = new std::unordered_map<Resource *, ResidencySlot>();
  return *m;
}

uint32_t f32_bits(float f) {
  uint32_t u = 0;
  memcpy(&u, &f, 4);
  return u;
}

uint8_t *find_sidecar_locked(uintptr_t ptr, uint32_t *out_rem = nullptr) {
  auto &m = heap_spans();
  auto it = m.upper_bound(ptr);
  if (it == m.begin()) return nullptr;
  --it;
  const auto &s = it->second;
  if (ptr < s.cpu_start || ptr >= s.cpu_end || !s.sc_cpu || !s.inc) return nullptr;
  const uintptr_t off = ptr - s.cpu_start;
  const uint32_t idx = (uint32_t)(off / s.inc);
  if (idx >= s.count) return nullptr;
  if (out_rem) *out_rem = s.count - idx;
  return s.sc_cpu + (size_t)idx * D3DMTL_SIDECAR_STRIDE;
}

uint32_t classify_channel_mask(DXGI_FORMAT f) {
  switch (f) {
  case DXGI_FORMAT_A8_UNORM:
    return 0x8u;
  case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
  case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    return 0x2u;
  case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_FLOAT:
  case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT:
  case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_D16_UNORM:
  case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R16_SNORM: case DXGI_FORMAT_R16_SINT:
  case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_UINT:
  case DXGI_FORMAT_R8_SNORM: case DXGI_FORMAT_R8_SINT: case DXGI_FORMAT_R1_UNORM:
  case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
  case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
  case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM:
    return 0x1u;
  case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G32_FLOAT:
  case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT:
  case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_FLOAT:
  case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_UINT:
  case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16_SINT:
  case DXGI_FORMAT_R8G8_TYPELESS: case DXGI_FORMAT_R8G8_UNORM:
  case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R8G8_SNORM: case DXGI_FORMAT_R8G8_SINT:
  case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM:
    return 0x3u;
  case DXGI_FORMAT_R32G32B32_TYPELESS: case DXGI_FORMAT_R32G32B32_FLOAT:
  case DXGI_FORMAT_R32G32B32_UINT: case DXGI_FORMAT_R32G32B32_SINT:
  case DXGI_FORMAT_R11G11B10_FLOAT: case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
  case DXGI_FORMAT_B5G6R5_UNORM:
  case DXGI_FORMAT_B8G8R8X8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
  case DXGI_FORMAT_BC6H_TYPELESS: case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16:
    return 0x7u;
  default:
    return 0xfu;
  }
}

uint32_t classify_range_kind(DXGI_FORMAT f) {
  if (is_uint_dxgi_format(f) || f == DXGI_FORMAT_X24_TYPELESS_G8_UINT || f == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT)
    return 4u;
  if (is_sint_dxgi_format(f)) return 5u;
  switch (f) {
  case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32_FLOAT:
  case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32_FLOAT:
  case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
  case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    return 0u;
  case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16_FLOAT:
  case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_BC6H_SF16:
    return 3u;
  case DXGI_FORMAT_R11G11B10_FLOAT: case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
  case DXGI_FORMAT_BC6H_UF16:
    return 6u;
  case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16_SNORM:
  case DXGI_FORMAT_R8G8B8A8_SNORM: case DXGI_FORMAT_R8G8_SNORM: case DXGI_FORMAT_R8_SNORM:
  case DXGI_FORMAT_BC4_SNORM: case DXGI_FORMAT_BC5_SNORM:
    return 2u;
  default:
    return 1u;
  }
}

bool is_metal_native_float_border(const float b[4]) {
  const bool tb = b[0] == 0.0f && b[1] == 0.0f && b[2] == 0.0f && b[3] == 0.0f;
  const bool ob = b[0] == 0.0f && b[1] == 0.0f && b[2] == 0.0f && b[3] == 1.0f;
  const bool ow = b[0] == 1.0f && b[1] == 1.0f && b[2] == 1.0f && b[3] == 1.0f;
  return tb || ob || ow;
}

bool is_metal_native_uint_border(const uint32_t b[4]) {
  const bool tb = b[0] == 0u && b[1] == 0u && b[2] == 0u && b[3] == 0u;
  const bool ob = b[0] == 0u && b[1] == 0u && b[2] == 0u && b[3] == 1u;
  const bool ow = b[0] == 1u && b[1] == 1u && b[2] == 1u && b[3] == 1u;
  return tb || ob || ow;
}

void write_sampler_common(D3D12_CPU_DESCRIPTOR_HANDLE dest, uint32_t filter, uint32_t au, uint32_t av, uint32_t aw,
                          float mip_bias, uint32_t max_aniso, uint32_t cmp, const uint32_t border_bits[4],
                          float min_lod, float max_lod, bool uint_border, bool non_norm) {
  std::lock_guard<std::mutex> g(sc_lock());
  uint8_t *raw = find_sidecar_locked(dest.ptr);
  if (!raw) return;
  auto *s = reinterpret_cast<d3dmtl_sidecar_sampler *>(raw);
  memset(s, 0, sizeof(*s));
  memcpy(s->border, border_bits, 16);
  s->filter = filter;
  const uint32_t reduction = (filter >> 7) & 3u;
  const bool has_border_addr = (au == D3D12_TEXTURE_ADDRESS_MODE_BORDER ||
                                av == D3D12_TEXTURE_ADDRESS_MODE_BORDER ||
                                aw == D3D12_TEXTURE_ADDRESS_MODE_BORDER);
  bool custom_border = false;
  if (has_border_addr) {
    if (uint_border) {
      custom_border = !is_metal_native_uint_border(border_bits);
    } else {
      float fb[4] = {};
      memcpy(fb, border_bits, 16);
      custom_border = !is_metal_native_float_border(fb);
    }
  }
  uint32_t packed = (au & 0xfu) | ((av & 0xfu) << 4) | ((aw & 0xfu) << 8) |
                    ((cmp & 0xfu) << 12) | ((std::clamp<uint32_t>(max_aniso, 1u, 16u) & 0xffu) << 16);
  if (uint_border) packed |= D3DMTL_SC_SMP_UINT_BORDER;
  if (custom_border) packed |= D3DMTL_SC_SMP_CUSTOM_BORDER;
  if (non_norm) packed |= D3DMTL_SC_SMP_NON_NORM;
  if (reduction == 2u || reduction == 3u) packed |= D3DMTL_SC_SMP_MINMAX;
  if (reduction == 1u) packed |= D3DMTL_SC_SMP_CMP;
  if ((filter & 0x40u) || mip_bias != 0.0f) packed |= D3DMTL_SC_SMP_ANISO_BIAS;
  s->packed = packed;
  s->mip_lod_bias_bits = f32_bits(mip_bias);
  s->min_lod_bits = f32_bits(min_lod);
  s->max_lod_bits = f32_bits(max_lod);
}

ResidencyPool *ensure_residency_pool_locked(Device *dev) {
  auto &pools = res_pools();
  auto it = pools.find(dev);
  if (it != pools.end() && it->second.buffer) return &it->second;
  constexpr uint32_t kPoolBytes = 4u * 1024u * 1024u;
  d3dmtl_buffer_create a = {};
  a.device = dev->handle();
  a.size = kPoolBytes;
  a.storage = D3DMTL_STORAGE_SHARED;
  if (backend_call(D3DMTL_CALL_BUFFER_CREATE, &a) != D3DMTL_OK) return nullptr;
  ResidencyPool p = {};
  p.buffer = a.buffer;
  p.cpu = reinterpret_cast<uint8_t *>((uintptr_t)a.cpu_address);
  p.gpu = a.gpu_address;
  p.cap = kPoolBytes;
  p.next_off = 0;
  memset(p.cpu, 0, kPoolBytes);
  pools[dev] = p;
  d3dmtl_sidecar_register reg = {};
  reg.device = dev->handle();
  reg.kind = 1u;
  reg.num_slots = kPoolBytes;
  reg.key_gpu = 0;
  reg.sidecar_gpu = p.gpu;
  backend_call(D3DMTL_CALL_SIDECAR_REGISTER, &reg);
  return &pools[dev];
}

}

void sidecar_register_heap(Device *dev, void *cpu_base, uint64_t gpu_base, uint32_t num_descs, uint32_t inc,
                           void *sc_cpu, uint64_t sc_gpu, D3D12_DESCRIPTOR_HEAP_TYPE type) {
  if (!cpu_base || !sc_cpu || !num_descs) return;
  if (type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) return;
  {
    std::lock_guard<std::mutex> g(sc_lock());
    HeapSidecarSpan span = {};
    span.cpu_start = reinterpret_cast<uintptr_t>(cpu_base);
    span.cpu_end = span.cpu_start + (uintptr_t)num_descs * inc;
    span.sc_cpu = static_cast<uint8_t *>(sc_cpu);
    span.inc = inc;
    span.count = num_descs;
    heap_spans()[span.cpu_start] = span;
  }
  if (dev && gpu_base && sc_gpu) {
    d3dmtl_sidecar_register reg = {};
    reg.device = dev->handle();
    reg.kind = 0u;
    reg.num_slots = num_descs;
    reg.key_gpu = gpu_base;
    reg.sidecar_gpu = sc_gpu;
    backend_call(D3DMTL_CALL_SIDECAR_REGISTER, &reg);
  }
}

void sidecar_unregister_heap(Device *dev, void *cpu_base, uint64_t gpu_base) {
  if (cpu_base) {
    std::lock_guard<std::mutex> g(sc_lock());
    heap_spans().erase(reinterpret_cast<uintptr_t>(cpu_base));
  }
  if (dev && gpu_base) {
    d3dmtl_sidecar_register reg = {};
    reg.device = dev->handle();
    reg.kind = 2u;
    reg.key_gpu = gpu_base;
    backend_call(D3DMTL_CALL_SIDECAR_REGISTER, &reg);
  }
}

void sidecar_clear_slot(D3D12_CPU_DESCRIPTOR_HANDLE dest) {
  std::lock_guard<std::mutex> g(sc_lock());
  if (uint8_t *p = find_sidecar_locked(dest.ptr)) memset(p, 0, D3DMTL_SIDECAR_STRIDE);
}

void sidecar_copy_slots(SIZE_T dst_ptr, SIZE_T src_ptr, UINT count, UINT inc) {
  if (!count) return;
  std::lock_guard<std::mutex> g(sc_lock());
  uint32_t drem = 0, srem = 0;
  uint8_t *dp = find_sidecar_locked(dst_ptr, &drem);
  uint8_t *sp = find_sidecar_locked(src_ptr, &srem);
  if (!dp) return;
  const uint32_t n = std::min<uint32_t>(count, drem);
  if (sp) {
    const uint32_t m = std::min<uint32_t>(n, srem);
    memmove(dp, sp, (size_t)m * D3DMTL_SIDECAR_STRIDE);
    if (m < n) memset(dp + (size_t)m * D3DMTL_SIDECAR_STRIDE, 0, (size_t)(n - m) * D3DMTL_SIDECAR_STRIDE);
  } else {
    memset(dp, 0, (size_t)n * D3DMTL_SIDECAR_STRIDE);
  }
}

uint32_t sidecar_ensure_residency(Resource *r) {
  if (!r || !r->sparse) return D3DMTL_RESIDENCY_NONE;
  const D3D12_RESOURCE_DESC &d = r->desc();
  bool is_buf = (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
  uint32_t off = D3DMTL_RESIDENCY_NONE;
  bool newly_added = false;
  {
    std::lock_guard<std::mutex> g(sc_lock());
    auto &slots = res_slots();
    auto it = slots.find(r);
    if (it != slots.end()) return it->second.offset;
    ResidencyPool *pool = ensure_residency_pool_locked(r->device());
    if (!pool) return D3DMTL_RESIDENCY_NONE;
    d3dmtl_residency_hdr hdr = {};
    uint32_t total_tiles = 0;
    if (is_buf) {
      total_tiles = (uint32_t)((d.Width + 65535ull) / 65536ull);
      hdr.tile_w = 65536u;
      hdr.tile_h = 1u;
      hdr.tile_d = 1u;
      hdr.std_mips = 1u;
      hdr.total_mips = 1u;
      hdr.slices = 1u;
      hdr.std_total = total_tiles;
      hdr.tail_tiles = 0u;
      hdr.mip_start[0] = 0u;
      hdr.mip_wt[0] = total_tiles;
      hdr.mip_ht[0] = 1u;
      hdr.mip_dt[0] = 1u;
    } else {
      const uint32_t tw = std::max<uint32_t>(1u, r->sparse_tile_w);
      const uint32_t th = std::max<uint32_t>(1u, r->sparse_tile_h);
      const uint32_t td = std::max<uint32_t>(1u, r->sparse_tile_d);
      const uint32_t mips = std::min<uint32_t>(16u, std::max<uint32_t>(1u, d.MipLevels));
      const uint32_t slices = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : std::max<uint32_t>(1u, d.DepthOrArraySize);
      const uint32_t std_mips = std::min<uint32_t>(r->first_mip_in_tail, mips);
      const uint32_t tail_tiles = std_mips < mips ? (uint32_t)((r->tail_size_bytes + 65535ull) / 65536ull) : 0u;
      hdr.tile_w = tw;
      hdr.tile_h = th;
      hdr.tile_d = td;
      hdr.std_mips = std_mips;
      hdr.total_mips = mips;
      hdr.slices = slices;
      uint32_t start = 0;
      for (uint32_t m = 0; m < std_mips && m < 16u; m++) {
        const uint32_t mw = (uint32_t)std::max<uint64_t>(1ull, d.Width >> m);
        const uint32_t mh = (uint32_t)std::max<uint64_t>(1ull, d.Height >> m);
        const uint32_t md = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
                                ? (uint32_t)std::max<uint64_t>(1ull, d.DepthOrArraySize >> m)
                                : 1u;
        const uint32_t wt = (mw + tw - 1u) / tw;
        const uint32_t ht = (mh + th - 1u) / th;
        const uint32_t dt = (md + td - 1u) / td;
        hdr.mip_start[m] = start;
        hdr.mip_wt[m] = wt;
        hdr.mip_ht[m] = ht;
        hdr.mip_dt[m] = dt;
        start += wt * ht * dt;
      }
      hdr.std_total = start;
      hdr.tail_tiles = tail_tiles;
      total_tiles = (start + tail_tiles) * slices;
    }
    const uint32_t bit_words = (total_tiles + 31u) / 32u;
    const uint32_t alloc_bytes = (D3DMTL_RESIDENCY_HDR_BYTES + bit_words * 4u + 63u) & ~63u;
    if (pool->next_off + alloc_bytes > pool->cap) return D3DMTL_RESIDENCY_NONE;
    off = pool->next_off;
    pool->next_off += alloc_bytes;
    memcpy(pool->cpu + off, &hdr, sizeof(hdr));
    if (bit_words) memset(pool->cpu + off + D3DMTL_RESIDENCY_HDR_BYTES, 0, bit_words * 4u);
    slots[r] = {r->device(), off, total_tiles};
    newly_added = true;
  }
  if (newly_added && is_buf && r->GetGPUVirtualAddress()) {
    d3dmtl_sidecar_register reg = {};
    reg.device = r->device()->handle();
    reg.kind = 3u;
    reg.num_slots = off;
    reg.key_gpu = r->GetGPUVirtualAddress();
    reg.sidecar_gpu = d.Width;
    backend_call(D3DMTL_CALL_SIDECAR_REGISTER, &reg);
  }
  return off;
}

void sidecar_sync_residency(Resource *r) {
  if (!r || !r->sparse) return;
  const uint32_t off = sidecar_ensure_residency(r);
  if (off == D3DMTL_RESIDENCY_NONE) return;
  std::lock_guard<std::mutex> g(sc_lock());
  auto sit = res_slots().find(r);
  if (sit == res_slots().end()) return;
  auto pit = res_pools().find(sit->second.dev);
  if (pit == res_pools().end() || !pit->second.cpu) return;
  const uint32_t total_tiles = sit->second.total_tiles;
  const uint32_t bit_words = (total_tiles + 31u) / 32u;
  auto *bits = reinterpret_cast<uint32_t *>(pit->second.cpu + off + D3DMTL_RESIDENCY_HDR_BYTES);
  if (bit_words) memset(bits, 0, bit_words * 4u);
  const size_t n = std::min<size_t>(r->tile_map.size(), total_tiles);
  for (size_t i = 0; i < n; i++) {
    if (r->tile_map[i].second >= 0) bits[i >> 5] |= (1u << (i & 31u));
  }
}

void sidecar_free_residency(Resource *r) {
  if (!r) return;
  bool was_buf = false;
  uint64_t va = 0;
  Device *dev = nullptr;
  {
    std::lock_guard<std::mutex> g(sc_lock());
    auto it = res_slots().find(r);
    if (it != res_slots().end()) {
      dev = it->second.dev;
      was_buf = r->is_buffer();
      va = r->GetGPUVirtualAddress();
      res_slots().erase(it);
    }
  }
  if (was_buf && dev && va) {
    d3dmtl_sidecar_register reg = {};
    reg.device = dev->handle();
    reg.kind = 4u;
    reg.key_gpu = va;
    backend_call(D3DMTL_CALL_SIDECAR_REGISTER, &reg);
  }
}

void sidecar_cleanup_device(Device *dev) {
  if (!dev) return;
  d3dmtl_handle buf = 0;
  {
    std::lock_guard<std::mutex> g(sc_lock());
    for (auto it = res_slots().begin(); it != res_slots().end();) {
      if (it->second.dev == dev) it = res_slots().erase(it);
      else ++it;
    }
    auto pit = res_pools().find(dev);
    if (pit != res_pools().end()) {
      buf = pit->second.buffer;
      res_pools().erase(pit);
    }
  }
  if (buf) {
    d3dmtl_resource_destroy a = {dev->handle(), buf};
    backend_call(D3DMTL_CALL_RESOURCE_DESTROY, &a);
  }
}

void sidecar_write_srv(D3D12_CPU_DESCRIPTOR_HANDLE dest, Resource *r, const D3D12_SHADER_RESOURCE_VIEW_DESC *desc,
                       DXGI_FORMAT resolved_fmt, uint32_t lvl0, uint32_t nlvl, uint32_t sl0, uint32_t nsl,
                       float min_lod) {
  const uint32_t res_off = (r && r->sparse) ? sidecar_ensure_residency(r) : D3DMTL_RESIDENCY_NONE;
  std::lock_guard<std::mutex> g(sc_lock());
  uint8_t *raw = find_sidecar_locked(dest.ptr);
  if (!raw) return;
  auto *v = reinterpret_cast<d3dmtl_sidecar_view *>(raw);
  memset(v, 0, sizeof(*v));
  v->res_pool_offset = D3DMTL_RESIDENCY_NONE;
  if (!r) return;
  const D3D12_RESOURCE_DESC &rd = r->desc();
  const uint32_t sc = std::clamp<uint32_t>(rd.SampleDesc.Count, 1u, 15u);
  uint32_t dim = desc ? (uint32_t)desc->ViewDimension : 0u;
  if (!dim) {
    if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
      dim = rd.DepthOrArraySize > 1 ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY : D3D12_SRV_DIMENSION_TEXTURE1D;
    else if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
      dim = D3D12_SRV_DIMENSION_TEXTURE3D;
    else if (sc > 1)
      dim = rd.DepthOrArraySize > 1 ? D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY : D3D12_SRV_DIMENSION_TEXTURE2DMS;
    else
      dim = rd.DepthOrArraySize > 1 ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY : D3D12_SRV_DIMENSION_TEXTURE2D;
  }
  const DXGI_FORMAT fmt = resolved_fmt != DXGI_FORMAT_UNKNOWN ? resolved_fmt : rd.Format;
  const uint32_t ch_mask = classify_channel_mask(fmt);
  const uint32_t rk = classify_range_kind(fmt);
  const UINT cm = desc ? desc->Shader4ComponentMapping : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  uint32_t ff = ((uint32_t)fmt & 0xffu) | ((sc & 0xfu) << 8) | ((dim & 0xfu) << 12) |
                ((ch_mask & 0xfu) << 16) | ((rk & 0xfu) << 20);
  if (r->sparse) ff |= D3DMTL_SC_VIEW_SPARSE;
  if (is_srgb_dxgi_format(fmt)) ff |= D3DMTL_SC_VIEW_SRGB;
  if (cm != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING) ff |= D3DMTL_SC_VIEW_SWIZZLE;
  if (rk == 4u || rk == 5u) ff |= D3DMTL_SC_VIEW_INTEGER;
  if (r->desc().SampleDesc.Count > 1 && r->desc().SampleDesc.Quality == DXGI_CENTER_MULTISAMPLE_QUALITY_PATTERN)
    ff |= D3DMTL_SC_VIEW_CENTERED;
  v->fmt_flags = ff;
  v->swizzle = cm & 0xfffu;
  v->min_lod_bits = f32_bits(min_lod);
  v->subres_info = (lvl0 & 0xffu) | ((nlvl & 0xffu) << 8) | ((sl0 & 0xffffu) << 16);
  v->res_pool_offset = res_off;
  v->tile_wh = (r->sparse_tile_w & 0xffffu) | ((r->sparse_tile_h & 0xffffu) << 16);
  v->tile_meta = (r->sparse_tile_d & 0xffu) | ((std::min<uint32_t>(r->first_mip_in_tail, 255u) & 0xffu) << 8) |
                 ((std::min<uint32_t>(rd.MipLevels, 255u) & 0xffu) << 16) |
                 ((std::min<uint32_t>(r->array_size(), 255u) & 0xffu) << 24);
  v->width = (uint32_t)rd.Width;
  v->height = rd.Height;
  v->depth_or_slices = rd.DepthOrArraySize;
  v->reserved[0] = nsl;
}

void sidecar_write_feedback_uav_raw(D3D12_CPU_DESCRIPTOR_HANDLE dest, uint32_t width, uint32_t height, uint32_t slices,
                                    uint32_t mips, uint32_t rw, uint32_t rh, uint32_t grid_x, uint32_t grid_y,
                                    uint32_t slice_words, uint32_t encoded_offset, bool is_used, bool paired) {
  std::lock_guard<std::mutex> g(sc_lock());
  uint8_t *raw = find_sidecar_locked(dest.ptr);
  if (!raw) return;
  auto *v = reinterpret_cast<d3dmtl_sidecar_view *>(raw);
  memset(v, 0, sizeof(*v));
  v->res_pool_offset = D3DMTL_RESIDENCY_NONE;
  v->fmt_flags = D3DMTL_SC_VIEW_FEEDBACK | (is_used ? 1u : 0u) | (paired ? 2u : 0u);
  v->subres_info = mips;
  v->tile_wh = (rw & 0xffffu) | ((rh & 0xffffu) << 16);
  v->tile_meta = (grid_x & 0xffffu) | ((grid_y & 0xffffu) << 16);
  v->width = width;
  v->height = height;
  v->depth_or_slices = slices;
  v->std_total_per_slice = slice_words;
  v->reserved[0] = encoded_offset;
}

void sidecar_write_buffer_srv(D3D12_CPU_DESCRIPTOR_HANDLE dest, Resource *r, uint64_t first_elem,
                              uint32_t num_elems, uint32_t elem_stride) {
  const uint32_t res_off = (r && r->sparse) ? sidecar_ensure_residency(r) : D3DMTL_RESIDENCY_NONE;
  std::lock_guard<std::mutex> g(sc_lock());
  uint8_t *raw = find_sidecar_locked(dest.ptr);
  if (!raw) return;
  auto *v = reinterpret_cast<d3dmtl_sidecar_view *>(raw);
  memset(v, 0, sizeof(*v));
  v->res_pool_offset = res_off;
  if (!r) return;
  const uint32_t st = std::max<uint32_t>(1u, elem_stride);
  v->fmt_flags = r->sparse ? D3DMTL_SC_VIEW_SPARSE : 0u;
  v->width = (uint32_t)std::min<uint64_t>(first_elem * (uint64_t)st, 0xffffffffull);
  v->height = st;
  v->depth_or_slices = num_elems;
}

void sidecar_write_sampler(D3D12_CPU_DESCRIPTOR_HANDLE dest, const D3D12_SAMPLER_DESC *desc) {
  if (!desc) { sidecar_clear_slot(dest); return; }
  uint32_t bb[4] = {};
  memcpy(bb, desc->BorderColor, 16);
  write_sampler_common(dest, (uint32_t)desc->Filter, (uint32_t)desc->AddressU, (uint32_t)desc->AddressV,
                       (uint32_t)desc->AddressW, desc->MipLODBias, desc->MaxAnisotropy,
                       (uint32_t)desc->ComparisonFunc, bb, desc->MinLOD, desc->MaxLOD, false, false);
}

void sidecar_write_sampler2(D3D12_CPU_DESCRIPTOR_HANDLE dest, const D3D12_SAMPLER_DESC2 *desc) {
  if (!desc) { sidecar_clear_slot(dest); return; }
  uint32_t bb[4] = {};
  memcpy(bb, desc->FloatBorderColor, 16);
  const bool ub = (desc->Flags & D3D12_SAMPLER_FLAG_UINT_BORDER_COLOR) != 0;
  const bool nn = (desc->Flags & D3D12_SAMPLER_FLAG_NON_NORMALIZED_COORDINATES) != 0;
  write_sampler_common(dest, (uint32_t)desc->Filter, (uint32_t)desc->AddressU, (uint32_t)desc->AddressV,
                       (uint32_t)desc->AddressW, desc->MipLODBias, desc->MaxAnisotropy,
                       (uint32_t)desc->ComparisonFunc, bb, desc->MinLOD, desc->MaxLOD, ub, nn);
}

}
