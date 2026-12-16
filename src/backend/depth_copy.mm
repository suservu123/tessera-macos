#include "depth_copy.hpp"

#include <mutex>
#include <unordered_set>

namespace d3d12mtl::backend {

namespace {

std::mutex &d24_lock() {
  static auto *m = new std::mutex;
  return *m;
}
std::unordered_set<const void *> &d24_set() {
  static auto *s = new std::unordered_set<const void *>;
  return *s;
}

NSString *const kD24CopySource = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct D24Params {\n"
"  ulong src_va;\n"
"  ulong dst_va;\n"
"  uint width, height, depth;\n"
"  uint src_bpr, src_bpi;\n"
"  uint dst_bpr, dst_bpi;\n"
"};\n"
"kernel void d24_f32_to_u24(device const D24Params &p [[buffer(0)]], uint3 g [[thread_position_in_grid]]) {\n"
"  if (g.x >= p.width || g.y >= p.height || g.z >= p.depth) return;\n"
"  ulong soff = (ulong)g.z * p.src_bpi + (ulong)g.y * p.src_bpr + (ulong)g.x * 4ul;\n"
"  ulong doff = (ulong)g.z * p.dst_bpi + (ulong)g.y * p.dst_bpr + (ulong)g.x * 4ul;\n"
"  uint bits = *(device const uint *)(p.src_va + soff);\n"
"  uint exp = (bits >> 23) & 0xffu;\n"
"  uint mant23 = bits & 0x7fffffu;\n"
"  uint u24 = 0u;\n"
"  if ((bits & 0x80000000u) != 0u || (exp == 0xffu && mant23 != 0u)) {\n"
"    u24 = 0u;\n"
"  } else if (bits >= 0x3f800000u) {\n"
"    u24 = 0xffffffu;\n"
"  } else if (exp >= 102u) {\n"
"    ulong mant = (1ul << 23) | (ulong)mant23;\n"
"    uint shift = 150u - exp;\n"
"    ulong prod = mant * 16777215ul;\n"
"    u24 = (uint)min((prod + (1ul << (shift - 1u))) >> shift, 0xfffffful);\n"
"  }\n"
"  *(device uint *)(p.dst_va + doff) = u24;\n"
"}\n"
"kernel void d24_u24_to_f32(device const D24Params &p [[buffer(0)]], uint3 g [[thread_position_in_grid]]) {\n"
"  if (g.x >= p.width || g.y >= p.height || g.z >= p.depth) return;\n"
"  ulong soff = (ulong)g.z * p.src_bpi + (ulong)g.y * p.src_bpr + (ulong)g.x * 4ul;\n"
"  ulong doff = (ulong)g.z * p.dst_bpi + (ulong)g.y * p.dst_bpr + (ulong)g.x * 4ul;\n"
"  uint raw = *(device const uint *)(p.src_va + soff) & 0xffffffu;\n"
"  uint bits = 0u;\n"
"  if (raw == 0xffffffu) {\n"
"    bits = 0x3f800000u;\n"
"  } else if (raw != 0u) {\n"
"    uint lz = clz(raw) - 8u;\n"
"    uint exp = 126u - lz;\n"
"    ulong num = (ulong)raw << (24u + lz);\n"
"    ulong q = num / 16777215ul;\n"
"    ulong r = num % 16777215ul;\n"
"    if ((r << 1) > 16777215ul) q += 1ul;\n"
"    if (q == (1ul << 24)) { q >>= 1; exp += 1u; }\n"
"    bits = (exp << 23) | ((uint)q & 0x7fffffu);\n"
"  }\n"
"  *(device uint *)(p.dst_va + doff) = bits;\n"
"}\n";

struct D24Pipelines {
  id<MTLComputePipelineState> f32_to_u24 = nil;
  id<MTLComputePipelineState> u24_to_f32 = nil;
};

D24Pipelines get_d24_pipelines(Device *d) {
  static std::mutex m;
  static std::unordered_map<Device *, D24Pipelines> cache;
  std::lock_guard<std::mutex> g(m);
  auto it = cache.find(d);
  if (it != cache.end()) return it->second;
  D24Pipelines p;
  NSError *err = nil;
  MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
  ld.source = kD24CopySource;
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
    p.f32_to_u24 = mk(@"d24_f32_to_u24");
    p.u24_to_f32 = mk(@"d24_u24_to_f32");
  }
  cache[d] = p;
  return p;
}

struct D24Params {
  uint64_t src_va;
  uint64_t dst_va;
  uint32_t width, height, depth;
  uint32_t src_bpr, src_bpi;
  uint32_t dst_bpr, dst_bpi;
};

}

void note_d24_depth_texture(id<MTLTexture> tex) {
  if (!tex) return;
  std::lock_guard<std::mutex> g(d24_lock());
  d24_set().insert((__bridge const void *)tex);
}

void forget_d24_depth_texture(id<MTLTexture> tex) {
  if (!tex) return;
  std::lock_guard<std::mutex> g(d24_lock());
  d24_set().erase((__bridge const void *)tex);
}

bool is_d24_depth_texture(id<MTLTexture> tex) {
  if (!tex) return false;
  std::lock_guard<std::mutex> g(d24_lock());
  return d24_set().count((__bridge const void *)tex) != 0;
}

bool copy_d24_tex_to_buf(Device *d, id<MTL4ComputeCommandEncoder> enc, id<MTL4ArgumentTable> aux_args,
                         id<MTLTexture> tex, uint32_t slice, uint32_t level,
                         uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t depth,
                         id<MTLBuffer> dst_buf, uint64_t dst_off, uint32_t bpr, uint32_t bpi,
                         uint64_t (^alloc_fn)(uint64_t sz, uint64_t al, void **cpu, id<MTLBuffer> *buf, uint64_t *off)) {
  if (!w || !h || !depth || !dst_buf) return false;
  D24Pipelines psos = get_d24_pipelines(d);
  if (!psos.f32_to_u24) return false;
  const uint32_t tmp_bpr = ((w * 4u) + 255u) & ~255u;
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
               options:MTLBlitOptionDepthFromDepthStencil];
  [enc barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
  D24Params *pp = nullptr;
  id<MTLBuffer> pbuf = nil;
  uint64_t poff = 0;
  const uint64_t pva = alloc_fn(sizeof(D24Params), 16, (void **)&pp, &pbuf, &poff);
  *pp = {tmp_va, dst_buf.gpuAddress + dst_off, w, h, depth, tmp_bpr, tmp_bpi, bpr ? bpr : tmp_bpr, bpi ? bpi : (bpr ? bpr * h : tmp_bpi)};
  [enc setComputePipelineState:psos.f32_to_u24];
  [aux_args setAddress:pva atIndex:0];
  [enc setArgumentTable:aux_args];
  [enc dispatchThreads:MTLSizeMake(w, h, depth) threadsPerThreadgroup:MTLSizeMake(std::min(w, 8u), std::min(h, 8u), 1)];
  [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch | MTLStageBlit
               visibilityOptions:MTL4VisibilityOptionDevice];
  return true;
}

bool copy_d24_buf_to_tex(Device *d, id<MTL4ComputeCommandEncoder> enc, id<MTL4ArgumentTable> aux_args,
                         id<MTLBuffer> src_buf, uint64_t src_off, uint32_t bpr, uint32_t bpi,
                         uint32_t w, uint32_t h, uint32_t depth,
                         id<MTLTexture> tex, uint32_t slice, uint32_t level, uint32_t x, uint32_t y, uint32_t z,
                         uint64_t (^alloc_fn)(uint64_t sz, uint64_t al, void **cpu, id<MTLBuffer> *buf, uint64_t *off)) {
  if (!w || !h || !depth || !src_buf) return false;
  D24Pipelines psos = get_d24_pipelines(d);
  if (!psos.u24_to_f32) return false;
  const uint32_t tmp_bpr = ((w * 4u) + 255u) & ~255u;
  const uint32_t tmp_bpi = tmp_bpr * h;
  const uint64_t tmp_sz = (uint64_t)tmp_bpi * depth;
  void *tmp_cpu = nullptr;
  id<MTLBuffer> tmp_buf = nil;
  uint64_t tmp_off = 0;
  const uint64_t tmp_va = alloc_fn(tmp_sz, 256, &tmp_cpu, &tmp_buf, &tmp_off);
  D24Params *pp = nullptr;
  id<MTLBuffer> pbuf = nil;
  uint64_t poff = 0;
  const uint64_t pva = alloc_fn(sizeof(D24Params), 16, (void **)&pp, &pbuf, &poff);
  *pp = {src_buf.gpuAddress + src_off, tmp_va, w, h, depth, bpr ? bpr : tmp_bpr, bpi ? bpi : (bpr ? bpr * h : tmp_bpi), tmp_bpr, tmp_bpi};
  [enc setComputePipelineState:psos.u24_to_f32];
  [aux_args setAddress:pva atIndex:0];
  [enc setArgumentTable:aux_args];
  [enc dispatchThreads:MTLSizeMake(w, h, depth) threadsPerThreadgroup:MTLSizeMake(std::min(w, 8u), std::min(h, 8u), 1)];
  [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
  [enc copyFromBuffer:tmp_buf sourceOffset:tmp_off
    sourceBytesPerRow:tmp_bpr sourceBytesPerImage:tmp_bpi
           sourceSize:MTLSizeMake(w, h, depth)
            toTexture:tex destinationSlice:slice
     destinationLevel:level destinationOrigin:MTLOriginMake(x, y, z)
              options:MTLBlitOptionDepthFromDepthStencil];
  return true;
}

}
