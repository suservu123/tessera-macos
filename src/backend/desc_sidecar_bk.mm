#import "desc_sidecar_bk.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace d3d12mtl::backend {

namespace {

struct SparseBufSpan {
  uint64_t va = 0;
  uint64_t size = 0;
  uint32_t pool_off = D3DMTL_RESIDENCY_NONE;
};

struct DevSidecarState {
  std::unordered_map<uint64_t, std::pair<uint64_t, uint32_t>> heaps;
  std::vector<SparseBufSpan> sparse_bufs;
  uint64_t residency_pool_va = 0;
};

std::mutex &bk_sc_lock() {
  static auto *m = new std::mutex();
  return *m;
}

std::unordered_map<Device *, DevSidecarState> &bk_sc_map() {
  static auto *m = new std::unordered_map<Device *, DevSidecarState>();
  return *m;
}

uint32_t f32_bits_bk(float f) {
  uint32_t u = 0;
  memcpy(&u, &f, 4);
  return u;
}

}

uint32_t sidecar_register_call(const d3dmtl_sidecar_register *a) {
  if (!a || !a->device) return D3DMTL_E_INVALIDARG;
  Device *d = dev(a->device);
  if (!d) return D3DMTL_E_INVALIDARG;
  std::lock_guard<std::mutex> g(bk_sc_lock());
  auto &st = bk_sc_map()[d];
  if (a->kind == 0u) {
    if (a->key_gpu && a->sidecar_gpu) st.heaps[a->key_gpu] = {a->sidecar_gpu, a->num_slots};
  } else if (a->kind == 1u) {
    st.residency_pool_va = a->sidecar_gpu;
  } else if (a->kind == 2u) {
    st.heaps.erase(a->key_gpu);
  } else if (a->kind == 3u) {
    if (a->key_gpu) {
      bool upd = false;
      for (auto &sb : st.sparse_bufs) {
        if (sb.va == a->key_gpu) {
          sb.size = a->sidecar_gpu;
          sb.pool_off = a->num_slots;
          upd = true;
          break;
        }
      }
      if (!upd) st.sparse_bufs.push_back({a->key_gpu, a->sidecar_gpu, a->num_slots});
    }
  } else if (a->kind == 4u) {
    for (size_t i = st.sparse_bufs.size(); i-- > 0;) {
      if (st.sparse_bufs[i].va == a->key_gpu) st.sparse_bufs.erase(st.sparse_bufs.begin() + (ptrdiff_t)i);
    }
  }
  return D3DMTL_OK;
}

void sidecar_device_cleanup(Device *d) {
  if (!d) return;
  std::lock_guard<std::mutex> g(bk_sc_lock());
  bk_sc_map().erase(d);
}

bool sidecar_lookup_heap(Device *d, uint64_t heap_gpu, uint64_t *out_sc_gpu, uint32_t *out_slots) {
  if (out_sc_gpu) *out_sc_gpu = 0;
  if (out_slots) *out_slots = 0;
  if (!d || !heap_gpu) return false;
  std::lock_guard<std::mutex> g(bk_sc_lock());
  auto dit = bk_sc_map().find(d);
  if (dit == bk_sc_map().end()) return false;
  auto it = dit->second.heaps.find(heap_gpu);
  if (it == dit->second.heaps.end()) return false;
  if (out_sc_gpu) *out_sc_gpu = it->second.first;
  if (out_slots) *out_slots = it->second.second;
  return true;
}

uint64_t sidecar_residency_pool_va(Device *d) {
  if (!d) return 0;
  std::lock_guard<std::mutex> g(bk_sc_lock());
  auto dit = bk_sc_map().find(d);
  if (dit == bk_sc_map().end()) return 0;
  return dit->second.residency_pool_va;
}

bool sidecar_lookup_sparse_buf(Device *d, uint64_t va, uint32_t *out_pool_off, uint32_t *out_byte_off) {
  if (out_pool_off) *out_pool_off = D3DMTL_RESIDENCY_NONE;
  if (out_byte_off) *out_byte_off = 0;
  if (!d || !va) return false;
  std::lock_guard<std::mutex> g(bk_sc_lock());
  auto dit = bk_sc_map().find(d);
  if (dit == bk_sc_map().end()) return false;
  for (const auto &sb : dit->second.sparse_bufs) {
    if (va >= sb.va && va < sb.va + sb.size) {
      if (out_pool_off) *out_pool_off = sb.pool_off;
      if (out_byte_off) *out_byte_off = (uint32_t)(va - sb.va);
      return true;
    }
  }
  return false;
}

uint64_t sidecar_build_static_sampler_buf(Device *d, const d3dmtl_static_sampler *samplers, uint32_t count,
                                          id<MTLBuffer> *out_buf) {
  if (!d || !samplers || !count) return 0;
  const size_t bytes = std::max<size_t>((size_t)count * D3DMTL_SIDECAR_STRIDE, 64);
  id<MTLBuffer> buf = [d->mtl newBufferWithLength:bytes
                                          options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
  if (!buf) return 0;
  auto *dst = static_cast<d3dmtl_sidecar_sampler *>(buf.contents);
  memset(dst, 0, bytes);
  for (uint32_t i = 0; i < count; i++) {
    const auto &ss = samplers[i];
    auto &o = dst[i];
    float bc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    if (ss.border_color == 1u) bc[3] = 1.0f;
    else if (ss.border_color == 2u) bc[0] = bc[1] = bc[2] = bc[3] = 1.0f;
    for (int c = 0; c < 4; c++) o.border[c] = f32_bits_bk(bc[c]);
    o.filter = ss.filter;
    const uint32_t reduction = (ss.filter >> 7) & 3u;
    uint32_t packed = (ss.address_u & 0xfu) | ((ss.address_v & 0xfu) << 4) | ((ss.address_w & 0xfu) << 8) |
                      ((ss.comparison & 0xfu) << 12) |
                      ((std::clamp<uint32_t>(ss.max_anisotropy, 1u, 16u) & 0xffu) << 16);
    if (reduction == 2u || reduction == 3u) packed |= D3DMTL_SC_SMP_MINMAX;
    if (reduction == 1u) packed |= D3DMTL_SC_SMP_CMP;
    if ((ss.filter & 0x40u) || ss.mip_lod_bias != 0.0f) packed |= D3DMTL_SC_SMP_ANISO_BIAS;
    o.packed = packed;
    o.mip_lod_bias_bits = f32_bits_bk(ss.mip_lod_bias);
    o.min_lod_bits = f32_bits_bk(ss.min_lod);
    o.max_lod_bits = f32_bits_bk(ss.max_lod);
  }
  d->add(buf);
  d->register_buffer(buf);
  if (out_buf) *out_buf = buf;
  return buf.gpuAddress;
}

}
