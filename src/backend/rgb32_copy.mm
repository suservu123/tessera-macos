#include "rgb32_copy.hpp"

#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace d3d12mtl::backend {

namespace {

std::mutex &rgb32_lock() {
  static auto *m = new std::mutex;
  return *m;
}

std::unordered_set<const void *> &rgb32_set() {
  static auto *s = new std::unordered_set<const void *>;
  return *s;
}

NSString *const kRgb32CopySource = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct Rgb32Params {\n"
"  ulong src_va;\n"
"  ulong dst_va;\n"
"  uint width, height, depth;\n"
"  uint src_bpr, src_bpi;\n"
"  uint dst_bpr, dst_bpi;\n"
"};\n"
"kernel void rgb32_16_to_12(device const Rgb32Params &p [[buffer(0)]], uint3 g [[thread_position_in_grid]]) {\n"
"  if (g.x >= p.width || g.y >= p.height || g.z >= p.depth) return;\n"
"  ulong soff = (ulong)g.z * p.src_bpi + (ulong)g.y * p.src_bpr + (ulong)g.x * 16ul;\n"
"  ulong doff = (ulong)g.z * p.dst_bpi + (ulong)g.y * p.dst_bpr + (ulong)g.x * 12ul;\n"
"  device const uint *sp = (device const uint *)(p.src_va + soff);\n"
"  device uint *dp = (device uint *)(p.dst_va + doff);\n"
"  dp[0] = sp[0];\n"
"  dp[1] = sp[1];\n"
"  dp[2] = sp[2];\n"
"}\n"
"kernel void rgb32_12_to_16(device const Rgb32Params &p [[buffer(0)]], uint3 g [[thread_position_in_grid]]) {\n"
"  if (g.x >= p.width || g.y >= p.height || g.z >= p.depth) return;\n"
"  ulong soff = (ulong)g.z * p.src_bpi + (ulong)g.y * p.src_bpr + (ulong)g.x * 12ul;\n"
"  ulong doff = (ulong)g.z * p.dst_bpi + (ulong)g.y * p.dst_bpr + (ulong)g.x * 16ul;\n"
"  device const uint *sp = (device const uint *)(p.src_va + soff);\n"
"  device uint *dp = (device uint *)(p.dst_va + doff);\n"
"  dp[0] = sp[0];\n"
"  dp[1] = sp[1];\n"
"  dp[2] = sp[2];\n"
"  dp[3] = 0u;\n"
"}\n";

struct Rgb32Pipelines {
  id<MTLComputePipelineState> p16_to_12 = nil;
  id<MTLComputePipelineState> p12_to_16 = nil;
};

Rgb32Pipelines get_rgb32_pipelines(Device *d) {
  static std::mutex m;
  static std::unordered_map<Device *, Rgb32Pipelines> cache;
  std::lock_guard<std::mutex> g(m);
  auto it = cache.find(d);
  if (it != cache.end()) return it->second;
  Rgb32Pipelines p;
  NSError *err = nil;
  MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
  ld.source = kRgb32CopySource;
  id<MTLLibrary> lib = [d->compiler newLibraryWithDescriptor:ld error:&err];
  if (lib) {
    auto mk = [&](NSString *fn) -> id<MTLComputePipelineState> {
      MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
      fd.library = lib;
      fd.name = fn;
      MTL4ComputePipelineDescriptor *cpd = [MTL4ComputePipelineDescriptor new];
      cpd.computeFunctionDescriptor = fd;
      return [d->compiler newComputePipelineStateWithDescriptor:cpd compilerTaskOptions:nil error:nil];
    };
    p.p16_to_12 = mk(@"rgb32_16_to_12");
    p.p12_to_16 = mk(@"rgb32_12_to_16");
  }
  cache[d] = p;
  return p;
}

struct Rgb32Params {
  uint64_t src_va;
  uint64_t dst_va;
  uint32_t width, height, depth;
  uint32_t src_bpr, src_bpi;
  uint32_t dst_bpr, dst_bpi;
};

}

void note_rgb32_texture(id<MTLTexture> tex) {
  if (!tex) return;
  std::lock_guard<std::mutex> g(rgb32_lock());
  rgb32_set().insert((__bridge const void *)tex);
}

void forget_rgb32_texture(id<MTLTexture> tex) {
  if (!tex) return;
  std::lock_guard<std::mutex> g(rgb32_lock());
  rgb32_set().erase((__bridge const void *)tex);
}

bool is_rgb32_texture(id<MTLTexture> tex) {
  if (!tex) return false;
  std::lock_guard<std::mutex> g(rgb32_lock());
  return rgb32_set().count((__bridge const void *)tex) != 0;
}

bool copy_rgb32_tex_to_buf(Device *d, id<MTL4ComputeCommandEncoder> enc, id<MTL4ArgumentTable> aux_args,
                           id<MTLTexture> tex, uint32_t slice, uint32_t level,
                           uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t depth,
                           id<MTLBuffer> dst_buf, uint64_t dst_off, uint32_t bpr, uint32_t bpi,
                           uint64_t (^alloc_fn)(uint64_t sz, uint64_t al, void **cpu, id<MTLBuffer> *buf, uint64_t *off)) {
  if (!w || !h || !depth || !dst_buf) return false;
  Rgb32Pipelines psos = get_rgb32_pipelines(d);
  if (!psos.p16_to_12) return false;
  const uint32_t tmp_bpr = ((w * 16u) + 255u) & ~255u;
  const uint32_t tmp_bpi = tmp_bpr * h;
  const uint64_t tmp_sz = (uint64_t)tmp_bpi * depth;
  void *tmp_cpu = nullptr;
  id<MTLBuffer> tmp_buf = nil;
  uint64_t tmp_off = 0;
  const uint64_t tmp_va = alloc_fn(tmp_sz, 256, &tmp_cpu, &tmp_buf, &tmp_off);
  [enc copyFromTexture:tex sourceSlice:slice sourceLevel:level
          sourceOrigin:MTLOriginMake(x, y, z) sourceSize:MTLSizeMake(w, h, depth)
              toBuffer:tmp_buf destinationOffset:tmp_off
destinationBytesPerRow:tmp_bpr destinationBytesPerImage:tmp_bpi
               options:MTLBlitOptionNone];
  [enc barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
  Rgb32Params *pp = nullptr;
  id<MTLBuffer> pbuf = nil;
  uint64_t poff = 0;
  const uint64_t pva = alloc_fn(sizeof(Rgb32Params), 16, (void **)&pp, &pbuf, &poff);
  const uint32_t eff_bpr = bpr ? bpr : (w * 12u);
  const uint32_t eff_bpi = bpi ? bpi : (eff_bpr * h);
  *pp = {tmp_va, dst_buf.gpuAddress + dst_off, w, h, depth, tmp_bpr, tmp_bpi, eff_bpr, eff_bpi};
  [enc setComputePipelineState:psos.p16_to_12];
  [aux_args setAddress:pva atIndex:0];
  [enc setArgumentTable:aux_args];
  [enc dispatchThreads:MTLSizeMake(w, h, depth) threadsPerThreadgroup:MTLSizeMake(std::min(w, 8u), std::min(h, 8u), 1)];
  [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch | MTLStageBlit
               visibilityOptions:MTL4VisibilityOptionDevice];
  return true;
}

bool copy_rgb32_buf_to_tex(Device *d, id<MTL4ComputeCommandEncoder> enc, id<MTL4ArgumentTable> aux_args,
                           id<MTLBuffer> src_buf, uint64_t src_off, uint32_t bpr, uint32_t bpi,
                           uint32_t w, uint32_t h, uint32_t depth,
                           id<MTLTexture> tex, uint32_t slice, uint32_t level, uint32_t x, uint32_t y, uint32_t z,
                           uint64_t (^alloc_fn)(uint64_t sz, uint64_t al, void **cpu, id<MTLBuffer> *buf, uint64_t *off)) {
  if (!w || !h || !depth || !src_buf) return false;
  Rgb32Pipelines psos = get_rgb32_pipelines(d);
  if (!psos.p12_to_16) return false;
  const uint32_t tmp_bpr = ((w * 16u) + 255u) & ~255u;
  const uint32_t tmp_bpi = tmp_bpr * h;
  const uint64_t tmp_sz = (uint64_t)tmp_bpi * depth;
  void *tmp_cpu = nullptr;
  id<MTLBuffer> tmp_buf = nil;
  uint64_t tmp_off = 0;
  const uint64_t tmp_va = alloc_fn(tmp_sz, 256, &tmp_cpu, &tmp_buf, &tmp_off);
  Rgb32Params *pp = nullptr;
  id<MTLBuffer> pbuf = nil;
  uint64_t poff = 0;
  const uint64_t pva = alloc_fn(sizeof(Rgb32Params), 16, (void **)&pp, &pbuf, &poff);
  const uint32_t eff_bpr = bpr ? bpr : (w * 12u);
  const uint32_t eff_bpi = bpi ? bpi : (eff_bpr * h);
  *pp = {src_buf.gpuAddress + src_off, tmp_va, w, h, depth, eff_bpr, eff_bpi, tmp_bpr, tmp_bpi};
  [enc setComputePipelineState:psos.p12_to_16];
  [aux_args setAddress:pva atIndex:0];
  [enc setArgumentTable:aux_args];
  [enc dispatchThreads:MTLSizeMake(w, h, depth) threadsPerThreadgroup:MTLSizeMake(std::min(w, 8u), std::min(h, 8u), 1)];
  [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
  [enc copyFromBuffer:tmp_buf sourceOffset:tmp_off
    sourceBytesPerRow:tmp_bpr sourceBytesPerImage:tmp_bpi
           sourceSize:MTLSizeMake(w, h, depth)
            toTexture:tex destinationSlice:slice
     destinationLevel:level destinationOrigin:MTLOriginMake(x, y, z)
              options:MTLBlitOptionNone];
  return true;
}

}
