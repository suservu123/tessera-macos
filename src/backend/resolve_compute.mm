#include "resolve_compute.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace d3d12mtl::backend {

namespace {

NSString *const kResolveSource = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct ResolveFloatArgs {\n"
"  texture2d_ms<float> src2d;\n"
"  texture2d_ms_array<float> srcarr;\n"
"  texture2d<float, access::write> dst;\n"
"  ulong pred_va;\n"
"  uint pred_op;\n"
"  uint mode;\n"
"  uint is_array;\n"
"  uint slice;\n"
"  uint src_x, src_y, w, h;\n"
"};\n"
"struct ResolveUintArgs {\n"
"  texture2d_ms<uint> src2d;\n"
"  texture2d_ms_array<uint> srcarr;\n"
"  texture2d<uint, access::write> dst;\n"
"  ulong pred_va;\n"
"  uint pred_op;\n"
"  uint mode;\n"
"  uint is_array;\n"
"  uint slice;\n"
"  uint src_x, src_y, w, h;\n"
"};\n"
"struct ResolveSintArgs {\n"
"  texture2d_ms<int> src2d;\n"
"  texture2d_ms_array<int> srcarr;\n"
"  texture2d<int, access::write> dst;\n"
"  ulong pred_va;\n"
"  uint pred_op;\n"
"  uint mode;\n"
"  uint is_array;\n"
"  uint slice;\n"
"  uint src_x, src_y, w, h;\n"
"};\n"
"struct ResolveDepthArgs {\n"
"  texture2d_ms<float> src2d;\n"
"  texture2d_ms_array<float> srcarr;\n"
"  ulong out_va;\n"
"  ulong pred_va;\n"
"  uint pred_op;\n"
"  uint mode;\n"
"  uint is_array;\n"
"  uint slice;\n"
"  uint src_x, src_y, w, h;\n"
"  uint row_bytes;\n"
"};\n"
"struct ResolveStencilArgs {\n"
"  texture2d_ms<uint> src2d;\n"
"  texture2d_ms_array<uint> srcarr;\n"
"  ulong out_va;\n"
"  ulong pred_va;\n"
"  uint pred_op;\n"
"  uint mode;\n"
"  uint is_array;\n"
"  uint slice;\n"
"  uint src_x, src_y, w, h;\n"
"  uint row_bytes;\n"
"};\n"
"static inline bool pred_skip(ulong va, uint op) {\n"
"  if (va == 0ul) return false;\n"
"  ulong v = *(device const ulong *)va;\n"
"  return op == 1u ? (v != 0ul) : (v == 0ul);\n"
"}\n"
"kernel void resolve_float(device const ResolveFloatArgs &p [[buffer(0)]], uint2 g [[thread_position_in_grid]]) {\n"
"  if (g.x >= p.w || g.y >= p.h || pred_skip(p.pred_va, p.pred_op)) return;\n"
"  uint2 sc = uint2(p.src_x + g.x, p.src_y + g.y);\n"
"  uint n = p.is_array ? p.srcarr.get_num_samples() : p.src2d.get_num_samples();\n"
"  if (n == 0u) return;\n"
"  float4 v0 = p.is_array ? p.srcarr.read(sc, p.slice, 0) : p.src2d.read(sc, 0);\n"
"  float4 acc = v0;\n"
"  for (uint s = 1u; s < n; s++) {\n"
"    float4 vs = p.is_array ? p.srcarr.read(sc, p.slice, s) : p.src2d.read(sc, s);\n"
"    if (p.mode == 1u) acc = fmin(acc, vs);\n"
"    else if (p.mode == 2u) acc = fmax(acc, vs);\n"
"    else acc += vs;\n"
"  }\n"
"  if (p.mode == 0u) acc /= float(n);\n"
"  p.dst.write(acc, g);\n"
"}\n"
"kernel void resolve_uint(device const ResolveUintArgs &p [[buffer(0)]], uint2 g [[thread_position_in_grid]]) {\n"
"  if (g.x >= p.w || g.y >= p.h || pred_skip(p.pred_va, p.pred_op)) return;\n"
"  uint2 sc = uint2(p.src_x + g.x, p.src_y + g.y);\n"
"  uint n = p.is_array ? p.srcarr.get_num_samples() : p.src2d.get_num_samples();\n"
"  if (n == 0u) return;\n"
"  uint4 acc = p.is_array ? p.srcarr.read(sc, p.slice, 0) : p.src2d.read(sc, 0);\n"
"  for (uint s = 1u; s < n; s++) {\n"
"    uint4 vs = p.is_array ? p.srcarr.read(sc, p.slice, s) : p.src2d.read(sc, s);\n"
"    if (p.mode == 1u) acc = min(acc, vs);\n"
"    else if (p.mode == 2u) acc = max(acc, vs);\n"
"  }\n"
"  p.dst.write(acc, g);\n"
"}\n"
"kernel void resolve_sint(device const ResolveSintArgs &p [[buffer(0)]], uint2 g [[thread_position_in_grid]]) {\n"
"  if (g.x >= p.w || g.y >= p.h || pred_skip(p.pred_va, p.pred_op)) return;\n"
"  uint2 sc = uint2(p.src_x + g.x, p.src_y + g.y);\n"
"  uint n = p.is_array ? p.srcarr.get_num_samples() : p.src2d.get_num_samples();\n"
"  if (n == 0u) return;\n"
"  int4 acc = p.is_array ? p.srcarr.read(sc, p.slice, 0) : p.src2d.read(sc, 0);\n"
"  for (uint s = 1u; s < n; s++) {\n"
"    int4 vs = p.is_array ? p.srcarr.read(sc, p.slice, s) : p.src2d.read(sc, s);\n"
"    if (p.mode == 1u) acc = min(acc, vs);\n"
"    else if (p.mode == 2u) acc = max(acc, vs);\n"
"  }\n"
"  p.dst.write(acc, g);\n"
"}\n"
"kernel void resolve_depth(device const ResolveDepthArgs &p [[buffer(0)]], uint2 g [[thread_position_in_grid]]) {\n"
"  if (g.x >= p.w || g.y >= p.h || pred_skip(p.pred_va, p.pred_op)) return;\n"
"  uint2 sc = uint2(p.src_x + g.x, p.src_y + g.y);\n"
"  uint n = p.is_array ? p.srcarr.get_num_samples() : p.src2d.get_num_samples();\n"
"  if (n == 0u) return;\n"
"  float acc = (p.is_array ? p.srcarr.read(sc, p.slice, 0) : p.src2d.read(sc, 0)).r;\n"
"  for (uint s = 1u; s < n; s++) {\n"
"    float vs = (p.is_array ? p.srcarr.read(sc, p.slice, s) : p.src2d.read(sc, s)).r;\n"
"    if (p.mode == 1u) acc = fmin(acc, vs);\n"
"    else if (p.mode == 2u) acc = fmax(acc, vs);\n"
"    else acc += vs;\n"
"  }\n"
"  if (p.mode == 0u) acc /= float(n);\n"
"  *(device float *)(p.out_va + (ulong)g.y * p.row_bytes + (ulong)g.x * 4ul) = acc;\n"
"}\n"
"kernel void resolve_stencil(device const ResolveStencilArgs &p [[buffer(0)]], uint2 g [[thread_position_in_grid]]) {\n"
"  if (g.x >= p.w || g.y >= p.h || pred_skip(p.pred_va, p.pred_op)) return;\n"
"  uint2 sc = uint2(p.src_x + g.x, p.src_y + g.y);\n"
"  uint n = p.is_array ? p.srcarr.get_num_samples() : p.src2d.get_num_samples();\n"
"  if (n == 0u) return;\n"
"  uint acc = (p.is_array ? p.srcarr.read(sc, p.slice, 0) : p.src2d.read(sc, 0)).r & 0xffu;\n"
"  for (uint s = 1u; s < n; s++) {\n"
"    uint vs = (p.is_array ? p.srcarr.read(sc, p.slice, s) : p.src2d.read(sc, s)).r & 0xffu;\n"
"    if (p.mode == 1u) acc = min(acc, vs);\n"
"    else if (p.mode == 2u) acc = max(acc, vs);\n"
"  }\n"
"  *(device uchar *)(p.out_va + (ulong)g.y * p.row_bytes + (ulong)g.x) = (uchar)acc;\n"
"}\n";

struct ResolveState {
  id<MTLComputePipelineState> pso_float = nil;
  id<MTLComputePipelineState> pso_uint = nil;
  id<MTLComputePipelineState> pso_sint = nil;
  id<MTLComputePipelineState> pso_depth = nil;
  id<MTLComputePipelineState> pso_stencil = nil;
  id<MTLBuffer> stage_buf = nil;
  std::unordered_map<uint64_t, id<MTLTexture>> stencil_views;
  std::vector<uint64_t> stencil_order;
  std::map<std::tuple<uint32_t, uint32_t, uint32_t>, id<MTLTexture>> scratch_tex;
};

struct ResolveArgsTex {
  uint64_t src2d;
  uint64_t srcarr;
  uint64_t dst;
  uint64_t pred_va;
  uint32_t pred_op;
  uint32_t mode;
  uint32_t is_array;
  uint32_t slice;
  uint32_t src_x, src_y, w, h;
};

struct ResolveArgsBuf {
  uint64_t src2d;
  uint64_t srcarr;
  uint64_t out_va;
  uint64_t pred_va;
  uint32_t pred_op;
  uint32_t mode;
  uint32_t is_array;
  uint32_t slice;
  uint32_t src_x, src_y, w, h;
  uint32_t row_bytes;
};

std::mutex &rs_lock() {
  static auto *m = new std::mutex;
  return *m;
}

ResolveState &rs_state(Device *d) {
  static auto *cache = new std::unordered_map<Device *, ResolveState>;
  auto &st = (*cache)[d];
  if (!st.pso_float) {
    NSError *err = nil;
    MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
    ld.source = kResolveSource;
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
      st.pso_float = mk(@"resolve_float");
      st.pso_uint = mk(@"resolve_uint");
      st.pso_sint = mk(@"resolve_sint");
      st.pso_depth = mk(@"resolve_depth");
      st.pso_stencil = mk(@"resolve_stencil");
    }
  }
  return st;
}

bool is_uint_fmt(MTLPixelFormat f) {
  switch (f) {
  case MTLPixelFormatR8Uint: case MTLPixelFormatRG8Uint: case MTLPixelFormatRGBA8Uint:
  case MTLPixelFormatR16Uint: case MTLPixelFormatRG16Uint: case MTLPixelFormatRGBA16Uint:
  case MTLPixelFormatRGB10A2Uint:
  case MTLPixelFormatR32Uint: case MTLPixelFormatRG32Uint: case MTLPixelFormatRGBA32Uint:
    return true;
  default: return false;
  }
}

bool is_sint_fmt(MTLPixelFormat f) {
  switch (f) {
  case MTLPixelFormatR8Sint: case MTLPixelFormatRG8Sint: case MTLPixelFormatRGBA8Sint:
  case MTLPixelFormatR16Sint: case MTLPixelFormatRG16Sint: case MTLPixelFormatRGBA16Sint:
  case MTLPixelFormatR32Sint: case MTLPixelFormatRG32Sint: case MTLPixelFormatRGBA32Sint:
    return true;
  default: return false;
  }
}

bool is_srgb_fmt(MTLPixelFormat f) {
  return f == MTLPixelFormatRGBA8Unorm_sRGB || f == MTLPixelFormatBGRA8Unorm_sRGB;
}

bool is_depth_fmt(MTLPixelFormat f) {
  return f == MTLPixelFormatDepth16Unorm || f == MTLPixelFormatDepth32Float ||
         f == MTLPixelFormatDepth32Float_Stencil8;
}

bool is_stencil_fmt(MTLPixelFormat f) {
  return f == MTLPixelFormatStencil8 || f == MTLPixelFormatDepth32Float_Stencil8 ||
         f == MTLPixelFormatX32_Stencil8;
}

id<MTLBuffer> ensure_stage_buf(Device *d, ResolveState &st, size_t need) {
  const size_t sz = std::max<size_t>((need + 4095u) & ~4095ull, 4096u);
  if (!st.stage_buf || st.stage_buf.length < sz) {
    st.stage_buf = [d->mtl newBufferWithLength:sz options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked];
    if (st.stage_buf) {
      d->add(st.stage_buf);
      d->commit_residency();
    }
  }
  return st.stage_buf;
}

id<MTLTexture> ensure_scratch_tex(Device *d, ResolveState &st, MTLPixelFormat fmt, uint32_t w, uint32_t h) {
  auto key = std::make_tuple((uint32_t)fmt, w, h);
  auto it = st.scratch_tex.find(key);
  if (it != st.scratch_tex.end()) return it->second;
  if (st.scratch_tex.size() >= 64) st.scratch_tex.clear();
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
  td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
  td.storageMode = MTLStorageModePrivate;
  id<MTLTexture> t = [d->mtl newTextureWithDescriptor:td];
  if (t) {
    d->add(t);
    d->commit_residency();
    st.scratch_tex[key] = t;
  }
  return t;
}

id<MTLTexture> get_stencil_view(Device *d, ResolveState &st, id<MTLTexture> src) {
  const uint64_t key = src.gpuResourceID._impl;
  auto it = st.stencil_views.find(key);
  if (it != st.stencil_views.end()) return it->second;
  if (st.stencil_order.size() >= 64) {
    st.stencil_views.erase(st.stencil_order.front());
    st.stencil_order.erase(st.stencil_order.begin());
  }
  id<MTLTexture> v = [src newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8
                                            textureType:src.textureType
                                                 levels:NSMakeRange(0, src.mipmapLevelCount)
                                                 slices:NSMakeRange(0, src.arrayLength)];
  if (v) {
    d->add(v);
    d->commit_residency();
    st.stencil_views[key] = v;
    st.stencil_order.push_back(key);
  }
  return v;
}

}

bool encode_compute_resolve(
    Device *dev, Queue *queue, id<MTL4ComputeCommandEncoder> enc,
    const d3dmtl_cmd_resolve *c,
    bool pred_enabled, uint64_t pred_va, uint32_t pred_op,
    const std::function<uint64_t(size_t, size_t, void **)> &alloc_up,
    bool *used_dispatch, bool *used_blit) {
  id<MTLTexture> src = borrow<id<MTLTexture>>(c->src);
  id<MTLTexture> dst = borrow<id<MTLTexture>>(c->dst);
  if (!src || !dst || !c->width || !c->height) return false;

  const uint32_t src_plane = c->pad & 3u;
  const bool decompress = (c->mode == D3DMTL_RESOLVE_DECOMPRESS) || (src.sampleCount == dst.sampleCount);

  if (decompress && !pred_enabled) {
    if (src.sampleCount == dst.sampleCount && src.pixelFormat == dst.pixelFormat) {
      [enc copyFromTexture:src sourceSlice:c->src_slice sourceLevel:c->src_level
              sourceOrigin:MTLOriginMake(c->src_x, c->src_y, 0) sourceSize:MTLSizeMake(c->width, c->height, 1)
                 toTexture:dst destinationSlice:c->dst_slice destinationLevel:c->dst_level
         destinationOrigin:MTLOriginMake(c->dst_x, c->dst_y, 0)];
      *used_blit = true;
      return true;
    }
    return false;
  }

  if (src.sampleCount <= 1) return false;

  const bool is_arr = (src.textureType == MTLTextureType2DMultisampleArray);
  const bool depth = is_depth_fmt(src.pixelFormat);
  const bool stencil = is_stencil_fmt(src.pixelFormat);
  const bool do_stencil = stencil && (src_plane == 1u || !depth);
  const bool do_depth = depth && !do_stencil;

  if (!do_depth && !do_stencil && is_srgb_fmt(dst.pixelFormat) && c->mode == D3DMTL_RESOLVE_AVERAGE && !pred_enabled)
    return false;

  std::lock_guard<std::mutex> g(rs_lock());
  ResolveState &st = rs_state(dev);

  const uint64_t eff_pred_va = pred_enabled ? pred_va : 0ull;
  const uint32_t eff_pred_op = pred_enabled ? pred_op : 0u;

  if (do_depth || do_stencil) {
    id<MTLComputePipelineState> pso = do_stencil ? st.pso_stencil : st.pso_depth;
    if (!pso) return false;
    id<MTLTexture> sview = src;
    if (do_stencil && src.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) {
      sview = get_stencil_view(dev, st, src);
      if (!sview) return false;
    }
    const uint32_t bpp = do_stencil ? 1u : 4u;
    const uint32_t row_bytes = (c->width * bpp + 15u) & ~15u;
    const size_t total = (size_t)row_bytes * c->height;
    id<MTLBuffer> sbuf = ensure_stage_buf(dev, st, total);
    if (!sbuf) return false;

    const MTLBlitOption opt = do_stencil ? MTLBlitOptionStencilFromDepthStencil
                            : is_stencil_fmt(dst.pixelFormat) ? MTLBlitOptionDepthFromDepthStencil
                                                              : MTLBlitOptionNone;
    if (pred_enabled) {
      [enc copyFromTexture:dst sourceSlice:c->dst_slice sourceLevel:c->dst_level
              sourceOrigin:MTLOriginMake(c->dst_x, c->dst_y, 0) sourceSize:MTLSizeMake(c->width, c->height, 1)
                  toBuffer:sbuf destinationOffset:0 destinationBytesPerRow:row_bytes
      destinationBytesPerImage:total options:opt];
      [enc barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageDispatch
                   visibilityOptions:MTL4VisibilityOptionDevice];
    }

    ResolveArgsBuf *ap = nullptr;
    uint64_t ava = alloc_up(sizeof(ResolveArgsBuf), 16, (void **)&ap);
    memset(ap, 0, sizeof(*ap));
    const uint64_t sid = sview.gpuResourceID._impl;
    ap->src2d = is_arr ? 0ull : sid;
    ap->srcarr = is_arr ? sid : 0ull;
    ap->out_va = sbuf.gpuAddress;
    ap->pred_va = eff_pred_va;
    ap->pred_op = eff_pred_op;
    ap->mode = c->mode;
    ap->is_array = is_arr ? 1u : 0u;
    ap->slice = c->src_slice;
    ap->src_x = c->src_x;
    ap->src_y = c->src_y;
    ap->w = c->width;
    ap->h = c->height;
    ap->row_bytes = row_bytes;

    [enc setComputePipelineState:pso];
    [queue->aux_args setAddress:ava atIndex:0];
    [enc setArgumentTable:queue->aux_args];
    [enc dispatchThreads:MTLSizeMake(c->width, c->height, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit
                 visibilityOptions:MTL4VisibilityOptionDevice];
    [enc copyFromBuffer:sbuf sourceOffset:0 sourceBytesPerRow:row_bytes sourceBytesPerImage:total
             sourceSize:MTLSizeMake(c->width, c->height, 1)
              toTexture:dst destinationSlice:c->dst_slice destinationLevel:c->dst_level
      destinationOrigin:MTLOriginMake(c->dst_x, c->dst_y, 0) options:opt];
    *used_dispatch = true;
    *used_blit = true;
    return true;
  }

  const bool is_u = is_uint_fmt(dst.pixelFormat);
  const bool is_s = is_sint_fmt(dst.pixelFormat);
  id<MTLComputePipelineState> pso = is_u ? st.pso_uint : is_s ? st.pso_sint : st.pso_float;
  if (!pso) return false;

  MTLPixelFormat scratch_fmt = dst.pixelFormat;
  if (scratch_fmt == MTLPixelFormatRGBA8Unorm_sRGB) scratch_fmt = MTLPixelFormatRGBA8Unorm;
  else if (scratch_fmt == MTLPixelFormatBGRA8Unorm_sRGB) scratch_fmt = MTLPixelFormatBGRA8Unorm;
  id<MTLTexture> scratch = ensure_scratch_tex(dev, st, scratch_fmt, c->width, c->height);
  if (!scratch) return false;

  if (pred_enabled) {
    [enc copyFromTexture:dst sourceSlice:c->dst_slice sourceLevel:c->dst_level
            sourceOrigin:MTLOriginMake(c->dst_x, c->dst_y, 0) sourceSize:MTLSizeMake(c->width, c->height, 1)
               toTexture:scratch destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [enc barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageDispatch
                 visibilityOptions:MTL4VisibilityOptionDevice];
  }

  ResolveArgsTex *ap = nullptr;
  uint64_t ava = alloc_up(sizeof(ResolveArgsTex), 16, (void **)&ap);
  memset(ap, 0, sizeof(*ap));
  const uint64_t sid = src.gpuResourceID._impl;
  ap->src2d = is_arr ? 0ull : sid;
  ap->srcarr = is_arr ? sid : 0ull;
  ap->dst = scratch.gpuResourceID._impl;
  ap->pred_va = eff_pred_va;
  ap->pred_op = eff_pred_op;
  ap->mode = c->mode;
  ap->is_array = is_arr ? 1u : 0u;
  ap->slice = c->src_slice;
  ap->src_x = c->src_x;
  ap->src_y = c->src_y;
  ap->w = c->width;
  ap->h = c->height;

  [enc setComputePipelineState:pso];
  [queue->aux_args setAddress:ava atIndex:0];
  [enc setArgumentTable:queue->aux_args];
  [enc dispatchThreads:MTLSizeMake(c->width, c->height, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
  [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit
               visibilityOptions:MTL4VisibilityOptionDevice];
  [enc copyFromTexture:scratch sourceSlice:0 sourceLevel:0
          sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(c->width, c->height, 1)
             toTexture:dst destinationSlice:c->dst_slice destinationLevel:c->dst_level
     destinationOrigin:MTLOriginMake(c->dst_x, c->dst_y, 0)];
  *used_dispatch = true;
  *used_blit = true;
  return true;
}

}
