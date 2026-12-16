#import "bc_snorm_shadow.hpp"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace d3d12mtl::backend {

namespace {

NSString *const kBcSnormDecodeSource = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct BcDecParams {\n"
"  uint mw, mh, md, gw;\n"
"  uint gh, is_bc5, slice, pad;\n"
"};\n"
"static inline float decode_bc4_snorm_sub(uint2 blk, uint pix) {\n"
"  int e0 = int(char(blk.x & 0xffu));\n"
"  int e1 = int(char((blk.x >> 8) & 0xffu));\n"
"  uint bit_off = 16u + pix * 3u;\n"
"  uint idx;\n"
"  if (bit_off < 32u) {\n"
"    uint lo = blk.x >> bit_off;\n"
"    uint hi = (bit_off + 3u > 32u) ? (blk.y << (32u - bit_off)) : 0u;\n"
"    idx = (lo | hi) & 7u;\n"
"  } else {\n"
"    idx = (blk.y >> (bit_off - 32u)) & 7u;\n"
"  }\n"
"  int c0 = max(e0, -127);\n"
"  int c1 = max(e1, -127);\n"
"  if (idx == 0u) return (c0 == -127) ? -1.0f : (c0 == 127 ? 1.0f : precise::divide(float(c0), 127.0f));\n"
"  if (idx == 1u) return (c1 == -127) ? -1.0f : (c1 == 127 ? 1.0f : precise::divide(float(c1), 127.0f));\n"
"  if (e0 > e1) {\n"
"    int num = int(8u - idx) * c0 + int(idx - 1u) * c1;\n"
"    if (num == 0) return 0.0f;\n"
"    if (num == 889) return 1.0f;\n"
"    if (num == -889) return -1.0f;\n"
"    return float(num) / 889.0f;\n"
"  } else {\n"
"    if (idx == 6u) return -1.0f;\n"
"    if (idx == 7u) return 1.0f;\n"
"    int num = int(6u - idx) * c0 + int(idx - 1u) * c1;\n"
"    if (num == 0) return 0.0f;\n"
"    if (num == 635) return 1.0f;\n"
"    if (num == -635) return -1.0f;\n"
"    return float(num) / 635.0f;\n"
"  }\n"
"}\n"
"static inline float4 decode_texel(device const uint2 *blocks, constant BcDecParams &p, uint x, uint y, uint z) {\n"
"  uint bi = (z * p.gh + (y >> 2)) * p.gw + (x >> 2);\n"
"  uint pix = ((y & 3u) << 2) | (x & 3u);\n"
"  if (p.is_bc5 != 0u) {\n"
"    float r = decode_bc4_snorm_sub(blocks[bi * 2u], pix);\n"
"    float g = decode_bc4_snorm_sub(blocks[bi * 2u + 1u], pix);\n"
"    return float4(r, g, 0.0f, 1.0f);\n"
"  }\n"
"  float r = decode_bc4_snorm_sub(blocks[bi], pix);\n"
"  return float4(r, 0.0f, 0.0f, 1.0f);\n"
"}\n"
"kernel void bc_snorm_dec_2d(device const uint2 *blocks [[buffer(0)]], constant BcDecParams &p [[buffer(1)]],\n"
"                            texture2d<float, access::write> dst [[texture(0)]],\n"
"                            uint2 gid [[thread_position_in_grid]]) {\n"
"  if (gid.x >= p.mw || gid.y >= p.mh) return;\n"
"  dst.write(decode_texel(blocks, p, gid.x, gid.y, 0u), gid);\n"
"}\n"
"kernel void bc_snorm_dec_2da(device const uint2 *blocks [[buffer(0)]], constant BcDecParams &p [[buffer(1)]],\n"
"                             texture2d_array<float, access::write> dst [[texture(0)]],\n"
"                             uint2 gid [[thread_position_in_grid]]) {\n"
"  if (gid.x >= p.mw || gid.y >= p.mh) return;\n"
"  dst.write(decode_texel(blocks, p, gid.x, gid.y, 0u), gid, p.slice);\n"
"}\n"
"kernel void bc_snorm_dec_3d(device const uint2 *blocks [[buffer(0)]], constant BcDecParams &p [[buffer(1)]],\n"
"                            texture3d<float, access::write> dst [[texture(0)]],\n"
"                            uint3 gid [[thread_position_in_grid]]) {\n"
"  if (gid.x >= p.mw || gid.y >= p.mh || gid.z >= p.md) return;\n"
"  dst.write(decode_texel(blocks, p, gid.x, gid.y, gid.z), gid);\n"
"}\n"
"kernel void bc7_mode8_fix(device uint4 *blocks [[buffer(0)]], constant BcDecParams &p [[buffer(1)]],\n"
"                          uint tid [[thread_position_in_grid]]) {\n"
"  if (tid >= p.mw) return;\n"
"  uint4 v = blocks[tid];\n"
"  if ((v.x & 0xffu) == 0u) {\n"
"    blocks[tid] = uint4(0x10u, 0u, 0u, 0u);\n"
"  }\n"
"}\n";

struct BcSnormPsos {
  id<MTLComputePipelineState> p2d;
  id<MTLComputePipelineState> p2da;
  id<MTLComputePipelineState> p3d;
  id<MTLComputePipelineState> pbc7;
};

BcSnormPsos get_bc_snorm_psos(Device *d) {
  static std::mutex m;
  static std::unordered_map<Device *, BcSnormPsos> cache;
  std::lock_guard<std::mutex> g(m);
  auto it = cache.find(d);
  if (it != cache.end()) return it->second;
  BcSnormPsos psos{nil, nil, nil, nil};
  NSError *err = nil;
  MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
  ld.source = kBcSnormDecodeSource;
  id<MTLLibrary> lib = [d->compiler newLibraryWithDescriptor:ld error:&err];
  if (lib) {
    auto mk = [&](NSString *nm) -> id<MTLComputePipelineState> {
      MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
      fd.library = lib;
      fd.name = nm;
      MTL4ComputePipelineDescriptor *cpd = [MTL4ComputePipelineDescriptor new];
      cpd.computeFunctionDescriptor = fd;
      return [d->compiler newComputePipelineStateWithDescriptor:cpd compilerTaskOptions:nil error:nil];
    };
    psos.p2d = mk(@"bc_snorm_dec_2d");
    psos.p2da = mk(@"bc_snorm_dec_2da");
    psos.p3d = mk(@"bc_snorm_dec_3d");
    psos.pbc7 = mk(@"bc7_mode8_fix");
  }
  cache[d] = psos;
  return psos;
}

struct BcSnormEntry {
  __weak id<MTLTexture> src_weak;
  std::vector<__weak id<MTLTexture>> views_weak;
  id<MTLTexture> shadow;
  std::vector<id<MTLTexture>> mip_views;
  id<MTLBuffer> stage;
  id<MTLBuffer> param_buf;
  MTLPixelFormat view_fmt;
  MTLPixelFormat shadow_fmt;
  uint32_t level_start;
  uint32_t level_count;
  uint32_t slice_start;
  uint32_t slice_count;
  uint32_t block_bytes;
  bool is_bc7;
  bool dirty;
};

struct BcSnormRegistry {
  std::mutex lock;
  std::atomic<uint32_t> count{0};
  std::unordered_map<Device *, std::vector<BcSnormEntry>> by_dev;
};

BcSnormRegistry &reg() {
  static auto *r = new BcSnormRegistry();
  return *r;
}

bool entry_has_live_view(BcSnormEntry &e) {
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

bool bc_snorm_shadow_any_dirty(Device *d) {
  auto &r = reg();
  if (r.count.load(std::memory_order_relaxed) == 0) return false;
  std::lock_guard<std::mutex> g(r.lock);
  auto it = r.by_dev.find(d);
  if (it == r.by_dev.end()) return false;
  for (auto &e : it->second) {
    if (e.dirty && e.src_weak && entry_has_live_view(e)) return true;
  }
  return false;
}

bool bc_snorm_shadow_create(Device *d, id<MTLTexture> src, MTLPixelFormat view_fmt, MTLTextureType eff_type,
                            uint32_t level_start, uint32_t level_count, uint32_t slice_start, uint32_t slice_count,
                            bool use_swizzle, MTLTextureSwizzleChannels sw_ch,
                            d3dmtl_handle *out_view, uint64_t *out_resource_id) {
  if (!d || !src || level_count == 0) return false;
  const bool is_bc7 = (view_fmt == MTLPixelFormatBC7_RGBAUnorm || view_fmt == MTLPixelFormatBC7_RGBAUnorm_sRGB);
  if (!is_bc7 && view_fmt != MTLPixelFormatBC4_RSnorm && view_fmt != MTLPixelFormatBC5_RGSnorm) return false;
  const uint32_t bb = (view_fmt == MTLPixelFormatBC4_RSnorm) ? 8u : 16u;
  const MTLPixelFormat shadow_fmt =
      is_bc7 ? view_fmt : ((view_fmt == MTLPixelFormatBC4_RSnorm) ? MTLPixelFormatR32Float : MTLPixelFormatRG32Float);
  const NSUInteger mw0 = std::max<NSUInteger>(1, src.width >> level_start);
  const NSUInteger mh0 = std::max<NSUInteger>(1, src.height >> level_start);
  const NSUInteger md0 = std::max<NSUInteger>(1, src.depth >> level_start);
  const NSUInteger gw0 = (mw0 + 3u) / 4u;
  const NSUInteger gh0 = (mh0 + 3u) / 4u;
  auto &r = reg();
  std::lock_guard<std::mutex> g(r.lock);
  auto &vec = r.by_dev[d];
  BcSnormEntry *found = nullptr;
  for (auto &e : vec) {
    id<MTLTexture> s = e.src_weak;
    if (s == src && e.view_fmt == view_fmt && e.level_start == level_start && e.level_count == level_count &&
        e.slice_start == slice_start && e.slice_count == slice_count) {
      found = &e;
      break;
    }
  }
  if (!found) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    td.pixelFormat = shadow_fmt;
    if (eff_type == MTLTextureType3D) {
      td.textureType = MTLTextureType3D;
    } else if (eff_type == MTLTextureType2DArray || eff_type == MTLTextureTypeCube ||
               eff_type == MTLTextureTypeCubeArray || slice_count > 1) {
      td.textureType = MTLTextureType2DArray;
    } else {
      td.textureType = MTLTextureType2D;
    }
    td.width = mw0;
    td.height = mh0;
    td.depth = md0;
    td.mipmapLevelCount = level_count;
    td.arrayLength = (td.textureType == MTLTextureType2DArray) ? std::max<NSUInteger>(1, slice_count) : 1;
    td.storageMode = MTLStorageModePrivate;
    td.usage = is_bc7 ? (MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView)
                      : (MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView);
    id<MTLTexture> shadow = [d->mtl newTextureWithDescriptor:td];
    if (!shadow) return false;
    std::vector<id<MTLTexture>> mviews;
    if (!is_bc7) {
      mviews.reserve(level_count);
      for (uint32_t m = 0; m < level_count; m++) {
        id<MTLTexture> mv = [shadow newTextureViewWithPixelFormat:shadow_fmt
                                                      textureType:td.textureType
                                                           levels:NSMakeRange(m, 1)
                                                           slices:NSMakeRange(0, td.arrayLength)];
        if (!mv) return false;
        mviews.push_back(mv);
      }
    }
    const NSUInteger bpr = gw0 * bb;
    const NSUInteger bpi = bpr * gh0;
    const NSUInteger stage_sz = std::max<NSUInteger>(bpi * md0, 256u);
    const NSUInteger param_sz = std::max<NSUInteger>((NSUInteger)level_count * std::max<uint32_t>(1u, slice_count) * 32u, 256u);
    id<MTLBuffer> stage = [d->mtl newBufferWithLength:stage_sz options:MTLResourceStorageModePrivate];
    id<MTLBuffer> param_buf = [d->mtl newBufferWithLength:param_sz options:MTLResourceStorageModeShared];
    if (!stage || !param_buf) return false;
    std::memset(param_buf.contents, 0, param_sz);
    d->add(shadow);
    for (auto &mv : mviews) d->add(mv);
    d->add(stage);
    d->add(param_buf);
    d->commit_residency();
    vec.push_back({src, {}, shadow, std::move(mviews), stage, param_buf, view_fmt, shadow_fmt,
                   level_start, level_count, slice_start, slice_count, bb, is_bc7, true});
    r.count.fetch_add(1, std::memory_order_relaxed);
    found = &vec.back();
  }
  id<MTLTexture> view = nil;
  if (use_swizzle) {
    view = [found->shadow newTextureViewWithPixelFormat:found->shadow_fmt textureType:eff_type
                                                levels:NSMakeRange(0, level_count)
                                                slices:NSMakeRange(0, slice_count)
                                               swizzle:sw_ch];
  } else {
    view = [found->shadow newTextureViewWithPixelFormat:found->shadow_fmt textureType:eff_type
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

void bc_snorm_shadow_mark_src_written(Device *d, id<MTLTexture> src) {
  auto &r = reg();
  if (r.count.load(std::memory_order_relaxed) == 0) return;
  std::lock_guard<std::mutex> g(r.lock);
  auto it = r.by_dev.find(d);
  if (it == r.by_dev.end()) return;
  for (auto &e : it->second) {
    id<MTLTexture> s = e.src_weak;
    if (!s) continue;
    if (!src || s == src) e.dirty = true;
  }
}

bool bc_snorm_shadow_sync(Device *d, id<MTL4CommandBuffer> cb, id<MTL4ArgumentTable> aux_args) {
  auto &r = reg();
  if (r.count.load(std::memory_order_relaxed) == 0) return false;
  BcSnormPsos psos = get_bc_snorm_psos(d);
  if (!psos.p2d || !psos.p2da || !psos.p3d || !psos.pbc7 || !aux_args) return false;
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
      for (auto &mv : vec[i].mip_views) d->remove(mv);
      d->remove(vec[i].stage);
      d->remove(vec[i].param_buf);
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
    auto *pc = static_cast<uint32_t *>(e.param_buf.contents);
    const MTLTextureType tt = e.shadow.textureType;
    id<MTLComputePipelineState> pso =
        e.is_bc7 ? psos.pbc7 : ((tt == MTLTextureType3D) ? psos.p3d : (tt == MTLTextureType2DArray ? psos.p2da : psos.p2d));
    const uint32_t is_bc5 = (e.block_bytes == 16u) ? 1u : 0u;
    const uint32_t sc = std::max<uint32_t>(1u, e.slice_count);
    for (uint32_t m = 0; m < e.level_count; m++) {
      const uint32_t sm = e.level_start + m;
      const NSUInteger mw = std::max<NSUInteger>(1, s.width >> sm);
      const NSUInteger mh = std::max<NSUInteger>(1, s.height >> sm);
      const NSUInteger md = std::max<NSUInteger>(1, s.depth >> sm);
      const NSUInteger gw = (mw + 3u) / 4u;
      const NSUInteger gh = (mh + 3u) / 4u;
      const NSUInteger bpr = gw * e.block_bytes;
      const NSUInteger bpi = bpr * gh;
      for (uint32_t sl = 0; sl < sc; sl++) {
        const uint32_t slot = m * sc + sl;
        uint32_t *pp = pc + slot * 8u;
        const uint32_t nblk = (uint32_t)(gw * gh * md);
        pp[0] = e.is_bc7 ? nblk : (uint32_t)mw;
        pp[1] = (uint32_t)mh;
        pp[2] = (uint32_t)md;
        pp[3] = (uint32_t)gw;
        pp[4] = (uint32_t)gh;
        pp[5] = is_bc5;
        pp[6] = sl;
        pp[7] = 0u;
        [enc copyFromTexture:s sourceSlice:e.slice_start + sl sourceLevel:sm
                sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(mw, mh, md)
                    toBuffer:e.stage destinationOffset:0
           destinationBytesPerRow:bpr destinationBytesPerImage:bpi];
        [enc barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageDispatch
                     visibilityOptions:MTL4VisibilityOptionDevice];
        [aux_args setAddress:e.stage.gpuAddress atIndex:0];
        [aux_args setAddress:e.param_buf.gpuAddress + (uint64_t)slot * 32u atIndex:1];
        if (!e.is_bc7) [aux_args setTexture:e.mip_views[m].gpuResourceID atIndex:0];
        [enc setComputePipelineState:pso];
        [enc setArgumentTable:aux_args];
        if (e.is_bc7) {
          [enc dispatchThreadgroups:MTLSizeMake((nblk + 63u) / 64u, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
          [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit
                       visibilityOptions:MTL4VisibilityOptionDevice];
          [enc copyFromBuffer:e.stage sourceOffset:0 sourceBytesPerRow:bpr sourceBytesPerImage:bpi
                   sourceSize:MTLSizeMake(mw, mh, md)
                    toTexture:e.shadow destinationSlice:sl destinationLevel:m
            destinationOrigin:MTLOriginMake(0, 0, 0)];
          [enc barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageBlit
                       visibilityOptions:MTL4VisibilityOptionDevice];
        } else if (tt == MTLTextureType3D) {
          [enc dispatchThreadgroups:MTLSizeMake((mw + 7u) / 8u, (mh + 7u) / 8u, md)
              threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
          [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit
                       visibilityOptions:MTL4VisibilityOptionDevice];
        } else {
          [enc dispatchThreadgroups:MTLSizeMake((mw + 7u) / 8u, (mh + 7u) / 8u, 1)
              threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
          [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit
                       visibilityOptions:MTL4VisibilityOptionDevice];
        }
      }
    }
    e.dirty = false;
  }
  [enc endEncoding];
  return true;
}

}
