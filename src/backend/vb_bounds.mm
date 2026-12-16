#include "vb_bounds.hpp"
#include <algorithm>

namespace d3d12mtl::backend {

namespace {
constexpr uint64_t kMaxBoundedCopyBytes = 16ull * 1024ull * 1024ull;
inline bool vb_bounds_enabled() {
  static const bool on = live_value("D3D12MTL_CONFORMANCE_SIDECAR", 1.0) > 0.0;
  return on;
}
}

bool VbBoundsCache::needs_vb(Device *d, const d3dmtl_vertex_buffer &vb, uint64_t work_stamp) const {
  if (!vb_bounds_enabled()) return false;
  if (!vb.va || !vb.size || vb.size > kMaxBoundedCopyBytes) return false;
  for (const auto &e : entries_) {
    if (!e.is_ib && e.src_va == vb.va && e.size == vb.size && e.stamp == work_stamp) return false;
  }
  id<MTLBuffer> buf = nil;
  uint64_t off = 0;
  if (!d->find_buffer(vb.va, &buf, &off) || !buf) return false;
  return off + (uint64_t)vb.size < buf.length;
}

bool VbBoundsCache::needs_ib(Device *d, uint64_t va, uint32_t size, uint64_t work_stamp) const {
  if (!vb_bounds_enabled()) return false;
  if (!va || !size || size > kMaxBoundedCopyBytes) return false;
  for (const auto &e : entries_) {
    if (e.is_ib && e.src_va == va && e.size == size && e.stamp == work_stamp) return false;
  }
  id<MTLBuffer> buf = nil;
  uint64_t off = 0;
  if (!d->find_buffer(va, &buf, &off) || !buf) return false;
  return off + (uint64_t)size < buf.length;
}

void VbBoundsCache::prepare_vb(Device *d, id<MTL4ComputeCommandEncoder> enc, const d3dmtl_vertex_buffer &vb, uint64_t work_stamp) {
  if (!needs_vb(d, vb, work_stamp)) return;
  id<MTLBuffer> src = nil;
  uint64_t off = 0;
  if (!d->find_buffer(vb.va, &src, &off) || !src || off + (uint64_t)vb.size >= src.length) return;
  const uint64_t tail = std::max<uint64_t>(4096ull, (uint64_t)vb.stride * 64ull);
  uint64_t alloc = (uint64_t)vb.size + tail;
  alloc = std::min<uint64_t>(alloc, kMaxBoundedCopyBytes);
  alloc = (alloc + 4095ull) & ~4095ull;
  if (alloc < vb.size) alloc = ((uint64_t)vb.size + 3ull) & ~3ull;
  id<MTLBuffer> dst = [d->mtl newBufferWithLength:alloc options:MTLResourceStorageModePrivate];
  if (!dst) return;
  d->add(dst);
  d->commit_residency();
  device_bury(d, dst);
  [enc fillBuffer:dst range:NSMakeRange(0, alloc) value:0];
  [enc barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
  [enc copyFromBuffer:src sourceOffset:off toBuffer:dst destinationOffset:0 size:vb.size];
  entries_.push_back({vb.va, vb.size, work_stamp, false, dst.gpuAddress, (uint32_t)alloc});
}

void VbBoundsCache::prepare_ib(Device *d, id<MTL4ComputeCommandEncoder> enc, uint64_t va, uint32_t size, uint64_t work_stamp) {
  if (!needs_ib(d, va, size, work_stamp)) return;
  id<MTLBuffer> src = nil;
  uint64_t off = 0;
  if (!d->find_buffer(va, &src, &off) || !src || off + (uint64_t)size >= src.length) return;
  uint64_t alloc = (uint64_t)size + 4096ull;
  alloc = std::min<uint64_t>(alloc, kMaxBoundedCopyBytes);
  alloc = (alloc + 3ull) & ~3ull;
  if (alloc < size) alloc = ((uint64_t)size + 3ull) & ~3ull;
  id<MTLBuffer> dst = [d->mtl newBufferWithLength:alloc options:MTLResourceStorageModePrivate];
  if (!dst) return;
  d->add(dst);
  d->commit_residency();
  device_bury(d, dst);
  [enc copyFromBuffer:src sourceOffset:off toBuffer:dst destinationOffset:0 size:size];
  if (alloc > size) [enc fillBuffer:dst range:NSMakeRange(size, alloc - size) value:0];
  entries_.push_back({va, size, work_stamp, true, dst.gpuAddress, (uint32_t)alloc});
}

uint64_t VbBoundsCache::lookup_vb(uint64_t va, uint32_t size, uint64_t work_stamp) const {
  for (const auto &e : entries_) {
    if (!e.is_ib && e.src_va == va && e.size == size && e.stamp == work_stamp) return e.dst_va;
  }
  return va;
}

uint64_t VbBoundsCache::lookup_ib(uint64_t va, uint32_t size, uint64_t work_stamp, uint32_t *out_len) const {
  for (const auto &e : entries_) {
    if (e.is_ib && e.src_va == va && e.size == size && e.stamp == work_stamp) {
      if (out_len) *out_len = e.alloc_len;
      return e.dst_va;
    }
  }
  if (out_len) *out_len = size;
  return va;
}

}
