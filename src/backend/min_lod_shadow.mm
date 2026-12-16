#import "min_lod_shadow.hpp"
#include <algorithm>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace d3d12mtl::backend {

namespace {

struct MinLodEntry {
  __weak id<MTLTexture> src_weak;
  __weak id<MTLTexture> view_weak;
  id<MTLTexture> shadow;
  uint32_t level_start;
  uint32_t level_count;
  uint32_t slice_start;
  uint32_t slice_count;
  uint32_t zero_mips;
  bool zeroed;
  bool dirty;
};

struct MinLodRegistry {
  std::mutex lock;
  std::atomic<uint32_t> count{0};
  std::unordered_map<Device *, std::vector<MinLodEntry>> by_dev;
};

MinLodRegistry &reg() {
  static auto *r = new MinLodRegistry();
  return *r;
}

uint32_t uncompressed_bpp(MTLPixelFormat f) {
  switch (f) {
  case MTLPixelFormatR8Unorm: case MTLPixelFormatR8Snorm: case MTLPixelFormatR8Uint: case MTLPixelFormatR8Sint:
  case MTLPixelFormatA8Unorm:
    return 1;
  case MTLPixelFormatR16Unorm: case MTLPixelFormatR16Snorm: case MTLPixelFormatR16Uint: case MTLPixelFormatR16Sint:
  case MTLPixelFormatR16Float: case MTLPixelFormatRG8Unorm: case MTLPixelFormatRG8Snorm: case MTLPixelFormatRG8Uint:
  case MTLPixelFormatRG8Sint: case MTLPixelFormatB5G6R5Unorm: case MTLPixelFormatBGR5A1Unorm: case MTLPixelFormatABGR4Unorm:
    return 2;
  case MTLPixelFormatR32Uint: case MTLPixelFormatR32Sint: case MTLPixelFormatR32Float:
  case MTLPixelFormatRG16Unorm: case MTLPixelFormatRG16Snorm: case MTLPixelFormatRG16Uint: case MTLPixelFormatRG16Sint:
  case MTLPixelFormatRG16Float: case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatRGBA8Unorm_sRGB:
  case MTLPixelFormatRGBA8Snorm: case MTLPixelFormatRGBA8Uint: case MTLPixelFormatRGBA8Sint:
  case MTLPixelFormatBGRA8Unorm: case MTLPixelFormatBGRA8Unorm_sRGB: case MTLPixelFormatRGB10A2Unorm:
  case MTLPixelFormatRGB10A2Uint: case MTLPixelFormatRG11B10Float: case MTLPixelFormatRGB9E5Float:
    return 4;
  case MTLPixelFormatRG32Uint: case MTLPixelFormatRG32Sint: case MTLPixelFormatRG32Float:
  case MTLPixelFormatRGBA16Unorm: case MTLPixelFormatRGBA16Snorm: case MTLPixelFormatRGBA16Uint:
  case MTLPixelFormatRGBA16Sint: case MTLPixelFormatRGBA16Float:
    return 8;
  case MTLPixelFormatRGBA32Uint: case MTLPixelFormatRGBA32Sint: case MTLPixelFormatRGBA32Float:
    return 16;
  default:
    return 0;
  }
}

}

bool min_lod_shadow_has_any(Device *d) {
  (void)d;
  return reg().count.load(std::memory_order_relaxed) != 0;
}

bool min_lod_shadow_any_dirty(Device *d) {
  auto &r = reg();
  if (r.count.load(std::memory_order_relaxed) == 0) return false;
  std::lock_guard<std::mutex> g(r.lock);
  auto it = r.by_dev.find(d);
  if (it == r.by_dev.end()) return false;
  for (const auto &e : it->second)
    if (e.dirty && e.src_weak && e.view_weak) return true;
  return false;
}

bool min_lod_shadow_create(Device *d, id<MTLTexture> src, MTLPixelFormat view_fmt, MTLTextureType eff_type,
                           uint32_t level_start, uint32_t level_count, uint32_t slice_start, uint32_t slice_count,
                           uint32_t zero_mips, bool use_swizzle, MTLTextureSwizzleChannels sw_ch,
                           d3dmtl_handle *out_view, uint64_t *out_resource_id) {
  if (!d || !src || zero_mips == 0 || zero_mips >= level_count) return false;
  MTLTextureDescriptor *td = [MTLTextureDescriptor new];
  td.pixelFormat = src.pixelFormat;
  td.textureType = eff_type;
  td.width = std::max<NSUInteger>(1, src.width >> level_start);
  td.height = std::max<NSUInteger>(1, src.height >> level_start);
  td.depth = (eff_type == MTLTextureType3D) ? std::max<NSUInteger>(1, src.depth >> level_start) : 1;
  td.mipmapLevelCount = level_count;
  if (eff_type == MTLTextureTypeCubeArray) td.arrayLength = std::max<NSUInteger>(1, slice_count / 6);
  else if (eff_type == MTLTextureType2DArray || eff_type == MTLTextureType1DArray) td.arrayLength = std::max<NSUInteger>(1, slice_count);
  else td.arrayLength = 1;
  td.storageMode = MTLStorageModePrivate;
  td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
  id<MTLTexture> shadow = [d->mtl newTextureWithDescriptor:td];
  if (!shadow) return false;
  d->add(shadow);
  id<MTLTexture> view = shadow;
  if (view_fmt != shadow.pixelFormat || use_swizzle) {
    if (use_swizzle)
      view = [shadow newTextureViewWithPixelFormat:view_fmt textureType:eff_type
                                            levels:NSMakeRange(0, level_count)
                                            slices:NSMakeRange(0, slice_count)
                                           swizzle:sw_ch];
    else
      view = [shadow newTextureViewWithPixelFormat:view_fmt textureType:eff_type
                                            levels:NSMakeRange(0, level_count)
                                            slices:NSMakeRange(0, slice_count)];
    if (!view) return false;
    d->add(view);
  }
  d->commit_residency();
  {
    auto &r = reg();
    std::lock_guard<std::mutex> g(r.lock);
    auto &vec = r.by_dev[d];
    vec.push_back({src, view, shadow, level_start, level_count, slice_start, slice_count, zero_mips, false, true});
    r.count.fetch_add(1, std::memory_order_relaxed);
  }
  *out_resource_id = view.gpuResourceID._impl;
  *out_view = retain(view);
  return true;
}

void min_lod_shadow_mark_dirty(Device *d, id<MTLTexture> src) {
  auto &r = reg();
  if (r.count.load(std::memory_order_relaxed) == 0) return;
  std::lock_guard<std::mutex> g(r.lock);
  auto it = r.by_dev.find(d);
  if (it == r.by_dev.end()) return;
  for (auto &e : it->second) {
    id<MTLTexture> s = e.src_weak;
    if (!s || !e.view_weak) continue;
    if (!src || s == src) e.dirty = true;
  }
}

bool min_lod_shadow_sync(Device *d, id<MTL4CommandBuffer> cb) {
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
    id<MTLTexture> v = vec[i].view_weak;
    if (!s || !v) {
      d->remove(vec[i].shadow);
      r.count.fetch_sub(1, std::memory_order_relaxed);
      continue;
    }
    if (vec[i].dirty) any_dirty = true;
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
    if (!e.dirty) continue;
    id<MTLTexture> s = e.src_weak;
    if (!s) continue;
    if (!e.zeroed) {
      const uint32_t bpp = uncompressed_bpp(e.shadow.pixelFormat);
      if (bpp) {
        const NSUInteger w0 = e.shadow.width, h0 = e.shadow.height, d0 = e.shadow.depth;
        const NSUInteger bpr = (w0 * bpp + 15u) & ~NSUInteger(15u);
        const NSUInteger bpi = bpr * h0;
        const NSUInteger tot = bpi * d0;
        if (tot > 0 && tot <= (64u << 20)) {
          id<MTLBuffer> zb = [d->mtl newBufferWithLength:tot options:MTLResourceStorageModeShared];
          if (zb) {
            memset(zb.contents, 0, tot);
            d->add(zb);
            d->commit_residency();
            for (uint32_t m = 0; m < e.zero_mips; m++) {
              const NSUInteger mw = std::max<NSUInteger>(1, w0 >> m);
              const NSUInteger mh = std::max<NSUInteger>(1, h0 >> m);
              const NSUInteger md = std::max<NSUInteger>(1, d0 >> m);
              const NSUInteger mbpr = (mw * bpp + 15u) & ~NSUInteger(15u);
              const NSUInteger mbpi = mbpr * mh;
              for (uint32_t sl = 0; sl < e.slice_count; sl++) {
                [enc copyFromBuffer:zb sourceOffset:0 sourceBytesPerRow:mbpr sourceBytesPerImage:mbpi
                         sourceSize:MTLSizeMake(mw, mh, md)
                          toTexture:e.shadow destinationSlice:sl destinationLevel:m
                  destinationOrigin:MTLOriginMake(0, 0, 0)];
              }
            }
          }
        }
      }
      e.zeroed = true;
    }
    for (uint32_t m = e.zero_mips; m < e.level_count; m++) {
      const NSUInteger mw = std::max<NSUInteger>(1, e.shadow.width >> m);
      const NSUInteger mh = std::max<NSUInteger>(1, e.shadow.height >> m);
      const NSUInteger md = std::max<NSUInteger>(1, e.shadow.depth >> m);
      for (uint32_t sl = 0; sl < e.slice_count; sl++) {
        [enc copyFromTexture:s sourceSlice:e.slice_start + sl sourceLevel:e.level_start + m
                sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(mw, mh, md)
                   toTexture:e.shadow destinationSlice:sl destinationLevel:m
           destinationOrigin:MTLOriginMake(0, 0, 0)];
      }
    }
    e.dirty = false;
  }
  [enc endEncoding];
  return true;
}

}
