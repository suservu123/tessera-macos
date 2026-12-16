#import "bc_cast_shadow.hpp"
#include <algorithm>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace d3d12mtl::backend {

namespace {

uint32_t bc_block_bytes(MTLPixelFormat f) {
  switch (f) {
  case MTLPixelFormatBC1_RGBA:
  case MTLPixelFormatBC1_RGBA_sRGB:
  case MTLPixelFormatBC4_RUnorm:
  case MTLPixelFormatBC4_RSnorm:
    return 8;
  case MTLPixelFormatBC2_RGBA:
  case MTLPixelFormatBC2_RGBA_sRGB:
  case MTLPixelFormatBC3_RGBA:
  case MTLPixelFormatBC3_RGBA_sRGB:
  case MTLPixelFormatBC5_RGUnorm:
  case MTLPixelFormatBC5_RGSnorm:
  case MTLPixelFormatBC6H_RGBFloat:
  case MTLPixelFormatBC6H_RGBUfloat:
  case MTLPixelFormatBC7_RGBAUnorm:
  case MTLPixelFormatBC7_RGBAUnorm_sRGB:
    return 16;
  default:
    return 0;
  }
}

uint32_t uncomp_texel_bytes(MTLPixelFormat f) {
  switch (f) {
  case MTLPixelFormatRG32Uint:
  case MTLPixelFormatRG32Sint:
  case MTLPixelFormatRG32Float:
  case MTLPixelFormatRGBA16Unorm:
  case MTLPixelFormatRGBA16Snorm:
  case MTLPixelFormatRGBA16Uint:
  case MTLPixelFormatRGBA16Sint:
  case MTLPixelFormatRGBA16Float:
    return 8;
  case MTLPixelFormatRGBA32Uint:
  case MTLPixelFormatRGBA32Sint:
  case MTLPixelFormatRGBA32Float:
    return 16;
  default:
    return 0;
  }
}

struct BcCastEntry {
  __weak id<MTLTexture> src_weak;
  std::vector<__weak id<MTLTexture>> views_weak;
  id<MTLTexture> shadow;
  id<MTLBuffer> stage;
  uint32_t level_start;
  uint32_t level_count;
  uint32_t slice_start;
  uint32_t slice_count;
  uint32_t block_bytes;
  bool dirty_in;
  bool dirty_out;
};

struct BcCastRegistry {
  std::mutex lock;
  std::atomic<uint32_t> count{0};
  std::unordered_map<Device *, std::vector<BcCastEntry>> by_dev;
};

BcCastRegistry &reg() {
  static auto *r = new BcCastRegistry();
  return *r;
}

bool entry_has_live_view(BcCastEntry &e) {
  size_t w = 0;
  for (size_t i = 0; i < e.views_weak.size(); i++) {
    id<MTLTexture> v = e.views_weak[i];
    if (v) {
      if (w != i) e.views_weak[w] = v;
      w++;
    }
  }
  e.views_weak.resize(w);
  return w > 0;
}

}

bool bc_cast_shadow_has_any(Device *d) {
  (void)d;
  return reg().count.load(std::memory_order_relaxed) != 0;
}

bool bc_cast_shadow_any_dirty_in(Device *d) {
  auto &r = reg();
  if (r.count.load(std::memory_order_relaxed) == 0) return false;
  std::lock_guard<std::mutex> g(r.lock);
  auto it = r.by_dev.find(d);
  if (it == r.by_dev.end()) return false;
  for (auto &e : it->second) {
    if (e.dirty_in && e.src_weak && entry_has_live_view(e)) return true;
  }
  return false;
}

bool bc_cast_shadow_any_dirty_out(Device *d, id<MTLTexture> src_filter) {
  auto &r = reg();
  if (r.count.load(std::memory_order_relaxed) == 0) return false;
  std::lock_guard<std::mutex> g(r.lock);
  auto it = r.by_dev.find(d);
  if (it == r.by_dev.end()) return false;
  for (auto &e : it->second) {
    id<MTLTexture> s = e.src_weak;
    if (!e.dirty_out || !s || !entry_has_live_view(e)) continue;
    if (!src_filter || s == src_filter) return true;
  }
  return false;
}

bool bc_cast_shadow_needed(id<MTLTexture> src, MTLPixelFormat view_fmt, uint32_t level_start, uint32_t level_count) {
  if (!src || level_count == 0) return false;
  const uint32_t bb = bc_block_bytes(src.pixelFormat);
  if (!bb) return false;
  if (uncomp_texel_bytes(view_fmt) != bb) return false;
  for (uint32_t m = 0; m < level_count; m++) {
    const NSUInteger mw = std::max<NSUInteger>(1, src.width >> (level_start + m));
    const NSUInteger mh = std::max<NSUInteger>(1, src.height >> (level_start + m));
    if ((mw & 3u) != 0 || (mh & 3u) != 0) return true;
  }
  return false;
}

bool bc_cast_shadow_create(Device *d, id<MTLTexture> src, MTLPixelFormat view_fmt, MTLTextureType eff_type,
                           uint32_t level_start, uint32_t level_count, uint32_t slice_start, uint32_t slice_count,
                           bool use_swizzle, MTLTextureSwizzleChannels sw_ch,
                           d3dmtl_handle *out_view, uint64_t *out_resource_id) {
  if (!d || !bc_cast_shadow_needed(src, view_fmt, level_start, level_count)) return false;
  const uint32_t bb = bc_block_bytes(src.pixelFormat);
  const NSUInteger mw0 = std::max<NSUInteger>(1, src.width >> level_start);
  const NSUInteger mh0 = std::max<NSUInteger>(1, src.height >> level_start);
  const NSUInteger gw0 = (mw0 + 3u) / 4u;
  const NSUInteger gh0 = (mh0 + 3u) / 4u;
  auto &r = reg();
  std::lock_guard<std::mutex> g(r.lock);
  auto &vec = r.by_dev[d];
  BcCastEntry *found = nullptr;
  for (auto &e : vec) {
    id<MTLTexture> s = e.src_weak;
    if (s == src && e.level_start == level_start && e.level_count == level_count &&
        e.slice_start == slice_start && e.slice_count == slice_count) {
      found = &e;
      break;
    }
  }
  if (!found) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    td.pixelFormat = (bb == 8) ? MTLPixelFormatRG32Uint : MTLPixelFormatRGBA32Uint;
    td.textureType = (eff_type == MTLTextureType2DArray || slice_count > 1) ? MTLTextureType2DArray : MTLTextureType2D;
    td.width = gw0;
    td.height = gh0;
    td.depth = 1;
    td.mipmapLevelCount = level_count;
    td.arrayLength = (td.textureType == MTLTextureType2DArray) ? std::max<NSUInteger>(1, slice_count) : 1;
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView;
    id<MTLTexture> shadow = [d->mtl newTextureWithDescriptor:td];
    if (!shadow) return false;
    const NSUInteger bpr = gw0 * bb;
    const NSUInteger bpi = bpr * gh0;
    const NSUInteger stage_sz = std::max<NSUInteger>(bpi, 256u);
    id<MTLBuffer> stage = [d->mtl newBufferWithLength:stage_sz options:MTLResourceStorageModePrivate];
    if (!stage) return false;
    d->add(shadow);
    d->add(stage);
    d->commit_residency();
    vec.push_back({src, {}, shadow, stage, level_start, level_count, slice_start, slice_count, bb, true, false});
    r.count.fetch_add(1, std::memory_order_relaxed);
    found = &vec.back();
  }
  id<MTLTexture> view = nil;
  if (use_swizzle) {
    view = [found->shadow newTextureViewWithPixelFormat:view_fmt textureType:eff_type
                                                levels:NSMakeRange(0, level_count)
                                                slices:NSMakeRange(0, slice_count)
                                               swizzle:sw_ch];
  } else {
    view = [found->shadow newTextureViewWithPixelFormat:view_fmt textureType:eff_type
                                                levels:NSMakeRange(0, level_count)
                                                slices:NSMakeRange(0, slice_count)];
  }
  if (!view) return false;
  d->add(view);
  d->commit_residency();
  found->views_weak.push_back(view);
  *out_resource_id = view.gpuResourceID._impl;
  *out_view = retain(view);
  return true;
}

void bc_cast_shadow_mark_src_written(Device *d, id<MTLTexture> src) {
  auto &r = reg();
  if (r.count.load(std::memory_order_relaxed) == 0) return;
  std::lock_guard<std::mutex> g(r.lock);
  auto it = r.by_dev.find(d);
  if (it == r.by_dev.end()) return;
  for (auto &e : it->second) {
    id<MTLTexture> s = e.src_weak;
    if (!s) continue;
    if (!src || s == src) {
      e.dirty_in = true;
      e.dirty_out = false;
    }
  }
}

void bc_cast_shadow_mark_uav_written(Device *d) {
  auto &r = reg();
  if (r.count.load(std::memory_order_relaxed) == 0) return;
  std::lock_guard<std::mutex> g(r.lock);
  auto it = r.by_dev.find(d);
  if (it == r.by_dev.end()) return;
  for (auto &e : it->second) {
    if (e.src_weak && entry_has_live_view(e)) e.dirty_out = true;
  }
}

bool bc_cast_shadow_sync_in(Device *d, id<MTL4CommandBuffer> cb) {
  auto &r = reg();
  if (r.count.load(std::memory_order_relaxed) == 0) return false;
  std::lock_guard<std::mutex> g(r.lock);
  auto it = r.by_dev.find(d);
  if (it == r.by_dev.end() || it->second.empty()) return false;
  auto &vec = it->second;
  size_t write = 0;
  bool any_dirty = false;
  for (size_t i = 0; i < vec.size(); i++) {
    id<MTLTexture> s = vec[i].src_weak;
    if (!s || !entry_has_live_view(vec[i])) {
      d->remove(vec[i].shadow);
      d->remove(vec[i].stage);
      r.count.fetch_sub(1, std::memory_order_relaxed);
      continue;
    }
    if (vec[i].dirty_in) any_dirty = true;
    if (write != i) vec[write] = std::move(vec[i]);
    write++;
  }
  vec.resize(write);
  if (!any_dirty) return false;
  id<MTL4ComputeCommandEncoder> enc = [cb computeCommandEncoder];
  const MTLStages kAll = MTLStageVertex | MTLStageObject | MTLStageMesh | MTLStageFragment | MTLStageTile |
                         MTLStageDispatch | MTLStageBlit;
  [enc barrierAfterQueueStages:kAll beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
  for (auto &e : vec) {
    if (!e.dirty_in) continue;
    id<MTLTexture> s = e.src_weak;
    if (!s) continue;
    for (uint32_t m = 0; m < e.level_count; m++) {
      const uint32_t sm = e.level_start + m;
      const NSUInteger mw = std::max<NSUInteger>(1, s.width >> sm);
      const NSUInteger mh = std::max<NSUInteger>(1, s.height >> sm);
      const NSUInteger gw = (mw + 3u) / 4u;
      const NSUInteger gh = (mh + 3u) / 4u;
      const NSUInteger bpr = gw * e.block_bytes;
      const NSUInteger bpi = bpr * gh;
      for (uint32_t sl = 0; sl < e.slice_count; sl++) {
        [enc copyFromTexture:s sourceSlice:e.slice_start + sl sourceLevel:sm
                sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(mw, mh, 1)
                    toBuffer:e.stage destinationOffset:0
           destinationBytesPerRow:bpr destinationBytesPerImage:bpi];
        [enc barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageBlit
                     visibilityOptions:MTL4VisibilityOptionDevice];
        [enc copyFromBuffer:e.stage sourceOffset:0 sourceBytesPerRow:bpr sourceBytesPerImage:bpi
                 sourceSize:MTLSizeMake(gw, gh, 1)
                  toTexture:e.shadow destinationSlice:sl destinationLevel:m
          destinationOrigin:MTLOriginMake(0, 0, 0)];
        [enc barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageBlit
                     visibilityOptions:MTL4VisibilityOptionDevice];
      }
    }
    e.dirty_in = false;
  }
  [enc endEncoding];
  return true;
}

bool bc_cast_shadow_sync_out(Device *d, id<MTL4CommandBuffer> cb, id<MTLTexture> src_filter) {
  auto &r = reg();
  if (r.count.load(std::memory_order_relaxed) == 0) return false;
  std::lock_guard<std::mutex> g(r.lock);
  auto it = r.by_dev.find(d);
  if (it == r.by_dev.end() || it->second.empty()) return false;
  auto &vec = it->second;
  bool any_dirty = false;
  for (auto &e : vec) {
    id<MTLTexture> s = e.src_weak;
    if (!e.dirty_out || !s || !entry_has_live_view(e)) continue;
    if (!src_filter || s == src_filter) { any_dirty = true; break; }
  }
  if (!any_dirty) return false;
  id<MTL4ComputeCommandEncoder> enc = [cb computeCommandEncoder];
  const MTLStages kAll = MTLStageVertex | MTLStageObject | MTLStageMesh | MTLStageFragment | MTLStageTile |
                         MTLStageDispatch | MTLStageBlit;
  [enc barrierAfterQueueStages:kAll beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
  for (auto &e : vec) {
    id<MTLTexture> s = e.src_weak;
    if (!e.dirty_out || !s || !entry_has_live_view(e)) continue;
    if (src_filter && s != src_filter) continue;
    for (uint32_t m = 0; m < e.level_count; m++) {
      const uint32_t sm = e.level_start + m;
      const NSUInteger mw = std::max<NSUInteger>(1, s.width >> sm);
      const NSUInteger mh = std::max<NSUInteger>(1, s.height >> sm);
      const NSUInteger gw = (mw + 3u) / 4u;
      const NSUInteger gh = (mh + 3u) / 4u;
      const NSUInteger bpr = gw * e.block_bytes;
      const NSUInteger bpi = bpr * gh;
      for (uint32_t sl = 0; sl < e.slice_count; sl++) {
        [enc copyFromTexture:e.shadow sourceSlice:sl sourceLevel:m
                sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(gw, gh, 1)
                    toBuffer:e.stage destinationOffset:0
           destinationBytesPerRow:bpr destinationBytesPerImage:bpi];
        [enc barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageBlit
                     visibilityOptions:MTL4VisibilityOptionDevice];
        [enc copyFromBuffer:e.stage sourceOffset:0 sourceBytesPerRow:bpr sourceBytesPerImage:bpi
                 sourceSize:MTLSizeMake(mw, mh, 1)
                  toTexture:s destinationSlice:e.slice_start + sl destinationLevel:sm
          destinationOrigin:MTLOriginMake(0, 0, 0)];
        [enc barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageBlit
                     visibilityOptions:MTL4VisibilityOptionDevice];
      }
    }
    e.dirty_out = false;
  }
  [enc endEncoding];
  return true;
}

}
