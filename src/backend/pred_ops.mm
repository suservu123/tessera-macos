#include "pred_ops.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>

namespace d3d12mtl::backend {

namespace {

NSString *const kPredOpsSource = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct PredCopyArgs {\n"
"  ulong src_va;\n"
"  ulong dst_va;\n"
"  ulong pred_va;\n"
"  uint pred_op;\n"
"  uint count;\n"
"};\n"
"struct PredPitchedArgs {\n"
"  ulong src_va;\n"
"  ulong dst_va;\n"
"  ulong pred_va;\n"
"  uint pred_op;\n"
"  uint row_bytes;\n"
"  uint rows;\n"
"  uint slices;\n"
"  uint src_bpr;\n"
"  uint src_bpi;\n"
"  uint dst_bpr;\n"
"  uint dst_bpi;\n"
"};\n"
"struct PredFillArgs {\n"
"  ulong dst_va;\n"
"  ulong pred_va;\n"
"  uint pred_op;\n"
"  uint size;\n"
"  uint pat_size;\n"
"  uchar pat[16];\n"
"};\n"
"static inline bool pred_skip(ulong pred_va, uint pred_op) {\n"
"  if (pred_va == 0) return false;\n"
"  ulong pv = *reinterpret_cast<const device ulong *>(pred_va);\n"
"  return (pred_op == 0) ? (pv == 0) : (pv != 0);\n"
"}\n"
"kernel void pred_copy_u8(constant PredCopyArgs &a [[buffer(0)]], uint tid [[thread_position_in_grid]]) {\n"
"  if (tid >= a.count || pred_skip(a.pred_va, a.pred_op)) return;\n"
"  reinterpret_cast<device uchar *>(a.dst_va)[tid] = reinterpret_cast<const device uchar *>(a.src_va)[tid];\n"
"}\n"
"kernel void pred_copy_u32(constant PredCopyArgs &a [[buffer(0)]], uint tid [[thread_position_in_grid]]) {\n"
"  if (tid >= a.count || pred_skip(a.pred_va, a.pred_op)) return;\n"
"  reinterpret_cast<device uint *>(a.dst_va)[tid] = reinterpret_cast<const device uint *>(a.src_va)[tid];\n"
"}\n"
"kernel void pred_copy_pitched(constant PredPitchedArgs &a [[buffer(0)]], uint3 tid [[thread_position_in_grid]]) {\n"
"  if (tid.x >= a.row_bytes || tid.y >= a.rows || tid.z >= a.slices || pred_skip(a.pred_va, a.pred_op)) return;\n"
"  ulong so = (ulong)tid.z * a.src_bpi + (ulong)tid.y * a.src_bpr + tid.x;\n"
"  ulong doff = (ulong)tid.z * a.dst_bpi + (ulong)tid.y * a.dst_bpr + tid.x;\n"
"  reinterpret_cast<device uchar *>(a.dst_va)[doff] = reinterpret_cast<const device uchar *>(a.src_va)[so];\n"
"}\n"
"kernel void pred_fill_u8(constant PredFillArgs &a [[buffer(0)]], uint tid [[thread_position_in_grid]]) {\n"
"  if (tid >= a.size || pred_skip(a.pred_va, a.pred_op)) return;\n"
"  reinterpret_cast<device uchar *>(a.dst_va)[tid] = a.pat[tid % a.pat_size];\n"
"}\n";

struct PredPipelines {
  std::mutex lock;
  id<MTLLibrary> lib;
  id<MTLComputePipelineState> copy_u8;
  id<MTLComputePipelineState> copy_u32;
  id<MTLComputePipelineState> copy_pitched;
  id<MTLComputePipelineState> fill_u8;
};

PredPipelines &pred_pipes() {
  static PredPipelines p;
  return p;
}

bool ensure_pred_pipes(Device *d) {
  auto &p = pred_pipes();
  std::lock_guard<std::mutex> g(p.lock);
  if (p.copy_u8 && p.copy_u32 && p.copy_pitched && p.fill_u8) return true;
  NSError *err = nil;
  if (!p.lib) {
    MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
    ld.source = kPredOpsSource;
    p.lib = [d->compiler newLibraryWithDescriptor:ld error:&err];
    if (!p.lib) return false;
  }
  auto mk = [&](NSString *name) -> id<MTLComputePipelineState> {
    MTL4LibraryFunctionDescriptor *f = [MTL4LibraryFunctionDescriptor new];
    f.library = p.lib;
    f.name = name;
    MTL4ComputePipelineDescriptor *cd = [MTL4ComputePipelineDescriptor new];
    cd.computeFunctionDescriptor = f;
    return [d->compiler newComputePipelineStateWithDescriptor:cd compilerTaskOptions:nil error:&err];
  };
  p.copy_u8 = mk(@"pred_copy_u8");
  p.copy_u32 = mk(@"pred_copy_u32");
  p.copy_pitched = mk(@"pred_copy_pitched");
  p.fill_u8 = mk(@"pred_fill_u8");
  return p.copy_u8 && p.copy_u32 && p.copy_pitched && p.fill_u8;
}

void fmt_block_info(MTLPixelFormat f, uint32_t plane, uint32_t *bpp, uint32_t *blk) {
  *blk = 1;
  switch (f) {
  case MTLPixelFormatA8Unorm: case MTLPixelFormatR8Unorm: case MTLPixelFormatR8Unorm_sRGB:
  case MTLPixelFormatR8Snorm: case MTLPixelFormatR8Uint: case MTLPixelFormatR8Sint:
  case MTLPixelFormatStencil8: case MTLPixelFormatX32_Stencil8:
    *bpp = 1; return;
  case MTLPixelFormatR16Unorm: case MTLPixelFormatR16Snorm: case MTLPixelFormatR16Uint:
  case MTLPixelFormatR16Sint: case MTLPixelFormatR16Float:
  case MTLPixelFormatRG8Unorm: case MTLPixelFormatRG8Unorm_sRGB: case MTLPixelFormatRG8Snorm:
  case MTLPixelFormatRG8Uint: case MTLPixelFormatRG8Sint:
  case MTLPixelFormatB5G6R5Unorm: case MTLPixelFormatA1BGR5Unorm: case MTLPixelFormatABGR4Unorm:
  case MTLPixelFormatBGR5A1Unorm: case MTLPixelFormatDepth16Unorm:
    *bpp = 2; return;
  case MTLPixelFormatR32Uint: case MTLPixelFormatR32Sint: case MTLPixelFormatR32Float:
  case MTLPixelFormatRG16Unorm: case MTLPixelFormatRG16Snorm: case MTLPixelFormatRG16Uint:
  case MTLPixelFormatRG16Sint: case MTLPixelFormatRG16Float:
  case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatRGBA8Unorm_sRGB: case MTLPixelFormatRGBA8Snorm:
  case MTLPixelFormatRGBA8Uint: case MTLPixelFormatRGBA8Sint:
  case MTLPixelFormatBGRA8Unorm: case MTLPixelFormatBGRA8Unorm_sRGB:
  case MTLPixelFormatRGB10A2Unorm: case MTLPixelFormatRGB10A2Uint: case MTLPixelFormatRG11B10Float:
  case MTLPixelFormatRGB9E5Float: case MTLPixelFormatBGR10A2Unorm:
  case MTLPixelFormatDepth32Float:
    *bpp = 4; return;
  case MTLPixelFormatDepth32Float_Stencil8:
    *bpp = plane ? 1u : 4u; return;
  case MTLPixelFormatRG32Uint: case MTLPixelFormatRG32Sint: case MTLPixelFormatRG32Float:
  case MTLPixelFormatRGBA16Unorm: case MTLPixelFormatRGBA16Snorm: case MTLPixelFormatRGBA16Uint:
  case MTLPixelFormatRGBA16Sint: case MTLPixelFormatRGBA16Float:
    *bpp = 8; return;
  case MTLPixelFormatRGBA32Uint: case MTLPixelFormatRGBA32Sint: case MTLPixelFormatRGBA32Float:
    *bpp = 16; return;
  case MTLPixelFormatBC1_RGBA: case MTLPixelFormatBC1_RGBA_sRGB:
  case MTLPixelFormatBC4_RUnorm: case MTLPixelFormatBC4_RSnorm:
    *bpp = 8; *blk = 4; return;
  case MTLPixelFormatBC2_RGBA: case MTLPixelFormatBC2_RGBA_sRGB:
  case MTLPixelFormatBC3_RGBA: case MTLPixelFormatBC3_RGBA_sRGB:
  case MTLPixelFormatBC5_RGUnorm: case MTLPixelFormatBC5_RGSnorm:
  case MTLPixelFormatBC6H_RGBFloat: case MTLPixelFormatBC6H_RGBUfloat:
  case MTLPixelFormatBC7_RGBAUnorm: case MTLPixelFormatBC7_RGBAUnorm_sRGB:
    *bpp = 16; *blk = 4; return;
  default:
    *bpp = 4; return;
  }
}

struct PredCopyArgsHost {
  uint64_t src_va;
  uint64_t dst_va;
  uint64_t pred_va;
  uint32_t pred_op;
  uint32_t count;
};

struct PredPitchedArgsHost {
  uint64_t src_va;
  uint64_t dst_va;
  uint64_t pred_va;
  uint32_t pred_op;
  uint32_t row_bytes;
  uint32_t rows;
  uint32_t slices;
  uint32_t src_bpr;
  uint32_t src_bpi;
  uint32_t dst_bpr;
  uint32_t dst_bpi;
};

struct PredFillArgsHost {
  uint64_t dst_va;
  uint64_t pred_va;
  uint32_t pred_op;
  uint32_t size;
  uint32_t pat_size;
  uint8_t pat[16];
};

void dispatch_copy_pitched(Queue *q, id<MTL4ComputeCommandEncoder> enc, const PredPitchedArgsHost &a,
                           PredAllocInBlock alloc_in) {
  void *cpu = nullptr;
  id<MTLBuffer> abuf = nil;
  uint64_t aoff = 0;
  uint64_t ava = alloc_in(sizeof(a), 16, &cpu, &abuf, &aoff);
  memcpy(cpu, &a, sizeof(a));
  [enc setComputePipelineState:pred_pipes().copy_pitched];
  [q->aux_args setAddress:ava atIndex:0];
  [enc setArgumentTable:q->aux_args];
  const uint32_t gx = (a.row_bytes + 7u) / 8u;
  const uint32_t gy = (a.rows + 7u) / 8u;
  [enc dispatchThreadgroups:MTLSizeMake(std::max(1u, gx), std::max(1u, gy), std::max(1u, a.slices))
      threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
  [enc setArgumentTable:q->args];
}

}

bool encode_pred_copy_buffer(Device *d, Queue *q, id<MTL4ComputeCommandEncoder> enc,
                             uint64_t src_va, uint64_t dst_va, uint64_t size,
                             uint64_t pred_va, uint32_t pred_op, PredAllocInBlock alloc_in) {
  if (!size) return true;
  if (!ensure_pred_pipes(d)) return false;
  const bool u32 = ((src_va | dst_va | size) & 3ull) == 0;
  const uint64_t unit = u32 ? 4ull : 1ull;
  uint64_t done = 0;
  while (done < size) {
    const uint64_t chunk_b = std::min<uint64_t>(size - done, (1ull << 24));
    PredCopyArgsHost a = {src_va + done, dst_va + done, pred_va, pred_op, (uint32_t)(chunk_b / unit)};
    void *cpu = nullptr;
    id<MTLBuffer> abuf = nil;
    uint64_t aoff = 0;
    uint64_t ava = alloc_in(sizeof(a), 16, &cpu, &abuf, &aoff);
    memcpy(cpu, &a, sizeof(a));
    [enc setComputePipelineState:u32 ? pred_pipes().copy_u32 : pred_pipes().copy_u8];
    [q->aux_args setAddress:ava atIndex:0];
    [enc setArgumentTable:q->aux_args];
    const uint32_t tg = 64u;
    [enc dispatchThreadgroups:MTLSizeMake((a.count + tg - 1u) / tg, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
    done += chunk_b;
  }
  [enc setArgumentTable:q->args];
  return true;
}

bool encode_pred_clear_uav_buf(Device *d, Queue *q, id<MTL4ComputeCommandEncoder> enc,
                               uint64_t dst_va, uint64_t size, const uint8_t pat[16], uint32_t pat_size,
                               uint64_t pred_va, uint32_t pred_op, PredAllocInBlock alloc_in) {
  if (!size) return true;
  if (!ensure_pred_pipes(d)) return false;
  const uint32_t ps = std::max<uint32_t>(1u, std::min<uint32_t>(pat_size, 16u));
  uint64_t done = 0;
  while (done < size) {
    const uint64_t chunk = std::min<uint64_t>(size - done, (1ull << 24));
    PredFillArgsHost a = {};
    a.dst_va = dst_va + done;
    a.pred_va = pred_va;
    a.pred_op = pred_op;
    a.size = (uint32_t)chunk;
    a.pat_size = ps;
    const uint32_t shift = (uint32_t)(done % ps);
    for (uint32_t i = 0; i < ps; i++) a.pat[i] = pat[(i + shift) % ps];
    void *cpu = nullptr;
    id<MTLBuffer> abuf = nil;
    uint64_t aoff = 0;
    uint64_t ava = alloc_in(sizeof(a), 16, &cpu, &abuf, &aoff);
    memcpy(cpu, &a, sizeof(a));
    [enc setComputePipelineState:pred_pipes().fill_u8];
    [q->aux_args setAddress:ava atIndex:0];
    [enc setArgumentTable:q->aux_args];
    const uint32_t tg = 64u;
    [enc dispatchThreadgroups:MTLSizeMake((a.size + tg - 1u) / tg, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
    done += chunk;
  }
  [enc setArgumentTable:q->args];
  return true;
}

bool encode_pred_clear_uav_tex(Device *d, Queue *q, id<MTL4ComputeCommandEncoder> enc,
                               const d3dmtl_cmd_clear_uav *c, id<MTLTexture> tex,
                               uint64_t pred_va, uint32_t pred_op, PredAllocInBlock alloc_in) {
  if (!ensure_pred_pipes(d)) return false;
  const uint32_t ps = std::max<uint32_t>(1u, std::min<uint32_t>(c->pattern_size, 16u));
  const uint32_t w = std::max<uint32_t>(1u, c->width);
  const uint32_t h = std::max<uint32_t>(1u, c->height);
  const uint32_t is_3d = tex.textureType == MTLTextureType3D ? 1u : 0u;
  const uint32_t ns = std::max<uint32_t>(1u, c->num_slices);
  const uint32_t nd = std::max<uint32_t>(1u, c->depth);
  const uint32_t slices = is_3d ? std::min<uint32_t>(ns, nd > c->first_slice ? nd - c->first_slice : 0u) : ns;
  if (!slices) return true;
  const uint32_t bpr = (w * ps + 3u) & ~3u;
  const uint64_t bpi = (uint64_t)bpr * h;
  const uint64_t total = bpi * slices;
  void *tcpu = nullptr;
  id<MTLBuffer> tbuf = nil;
  uint64_t toff = 0;
  uint64_t tva = alloc_in(total, 256, &tcpu, &tbuf, &toff);
  if (!tbuf) return false;

  for (uint32_t s = 0; s < slices; s++) {
    [enc copyFromTexture:tex sourceSlice:is_3d ? 0 : (c->first_slice + s) sourceLevel:c->level
            sourceOrigin:MTLOriginMake(0, 0, is_3d ? (c->first_slice + s) : 0) sourceSize:MTLSizeMake(w, h, 1)
                toBuffer:tbuf destinationOffset:toff + (uint64_t)s * bpi
      destinationBytesPerRow:bpr destinationBytesPerImage:bpi];
  }
  [enc barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
  const uint32_t nrects = c->h.size > sizeof(*c) ? (uint32_t)((c->h.size - sizeof(*c)) / 16u) : 0u;
  const int32_t *rects = nrects ? reinterpret_cast<const int32_t *>(c + 1) : nullptr;
  if (nrects && rects) {
    for (uint32_t r = 0; r < nrects; r++) {
      int32_t x0 = std::clamp<int32_t>(rects[r * 4 + 0], 0, (int32_t)w);
      int32_t y0 = std::clamp<int32_t>(rects[r * 4 + 1], 0, (int32_t)h);
      int32_t x1 = std::clamp<int32_t>(rects[r * 4 + 2], x0, (int32_t)w);
      int32_t y1 = std::clamp<int32_t>(rects[r * 4 + 3], y0, (int32_t)h);
      if (x1 <= x0 || y1 <= y0) continue;
      for (uint32_t s = 0; s < slices; s++) {
        for (int32_t y = y0; y < y1; y++) {
          encode_pred_clear_uav_buf(d, q, enc, tva + (uint64_t)s * bpi + (uint64_t)y * bpr + (uint64_t)x0 * ps,
                                    (uint64_t)(x1 - x0) * ps, c->pattern, ps, pred_va, pred_op, alloc_in);
        }
      }
    }
  } else {
    for (uint32_t s = 0; s < slices; s++) {
      for (uint32_t y = 0; y < h; y++) {
        encode_pred_clear_uav_buf(d, q, enc, tva + (uint64_t)s * bpi + (uint64_t)y * bpr, (uint64_t)w * ps,
                                  c->pattern, ps, pred_va, pred_op, alloc_in);
      }
    }
  }
  [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
  for (uint32_t s = 0; s < slices; s++) {
    [enc copyFromBuffer:tbuf sourceOffset:toff + (uint64_t)s * bpi sourceBytesPerRow:bpr sourceBytesPerImage:bpi
             sourceSize:MTLSizeMake(w, h, 1) toTexture:tex
       destinationSlice:is_3d ? 0 : (c->first_slice + s) destinationLevel:c->level
      destinationOrigin:MTLOriginMake(0, 0, is_3d ? (c->first_slice + s) : 0)];
  }
  return true;
}

bool encode_pred_copy_tex_to_buf(Device *d, Queue *q, id<MTL4ComputeCommandEncoder> enc,
                                 const d3dmtl_cmd_copy_tex_buf *c, id<MTLTexture> tex, id<MTLBuffer> dst_buf,
                                 uint64_t pred_va, uint32_t pred_op, PredAllocInBlock alloc_in) {
  if (!c->width || !c->height || !c->depth) return true;
  if (!ensure_pred_pipes(d)) return false;
  const uint32_t plane = c->slice >> 16, slice = c->slice & 0xffffu;
  uint32_t bpp = 4, blk = 1;
  fmt_block_info(tex.pixelFormat, plane, &bpp, &blk);
  const uint32_t row_bytes = ((c->width + blk - 1u) / blk) * bpp;
  const uint32_t rows = (c->height + blk - 1u) / blk;
  const uint32_t tbpr = (row_bytes + 3u) & ~3u;
  const uint32_t tbpi = tbpr * rows;
  const uint64_t total = (uint64_t)tbpi * c->depth;
  void *tcpu = nullptr;
  id<MTLBuffer> tbuf = nil;
  uint64_t toff = 0;
  uint64_t tva = alloc_in(total, 256, &tcpu, &tbuf, &toff);
  if (!tbuf) return false;

  MTLBlitOption opts = MTLBlitOptionNone;
  if (tex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8)
    opts = plane ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionDepthFromDepthStencil;
  [enc copyFromTexture:tex sourceSlice:slice sourceLevel:c->level
          sourceOrigin:MTLOriginMake(c->x, c->y, c->z) sourceSize:MTLSizeMake(c->width, c->height, c->depth)
              toBuffer:tbuf destinationOffset:toff
    destinationBytesPerRow:tbpr destinationBytesPerImage:tbpi options:opts];
  [enc barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
  PredPitchedArgsHost a = {tva, dst_buf.gpuAddress + c->buffer_offset, pred_va, pred_op,
                           row_bytes, rows, c->depth, tbpr, tbpi, c->bytes_per_row, c->bytes_per_image};
  dispatch_copy_pitched(q, enc, a, alloc_in);
  return true;
}

bool encode_pred_copy_buf_to_tex(Device *d, Queue *q, id<MTL4ComputeCommandEncoder> enc,
                                 const d3dmtl_cmd_copy_tex_buf *c, id<MTLBuffer> src_buf, id<MTLTexture> tex,
                                 uint64_t pred_va, uint32_t pred_op, PredAllocInBlock alloc_in) {
  if (!c->width || !c->height || !c->depth) return true;
  if (!ensure_pred_pipes(d)) return false;
  const uint32_t plane = c->slice >> 16, slice = c->slice & 0xffffu;
  uint32_t bpp = 4, blk = 1;
  fmt_block_info(tex.pixelFormat, plane, &bpp, &blk);
  const uint32_t row_bytes = ((c->width + blk - 1u) / blk) * bpp;
  const uint32_t rows = (c->height + blk - 1u) / blk;
  const uint32_t tbpr = (row_bytes + 3u) & ~3u;
  const uint32_t tbpi = tbpr * rows;
  const uint64_t total = (uint64_t)tbpi * c->depth;
  void *tcpu = nullptr;
  id<MTLBuffer> tbuf = nil;
  uint64_t toff = 0;
  uint64_t tva = alloc_in(total, 256, &tcpu, &tbuf, &toff);
  if (!tbuf) return false;

  MTLBlitOption opts = MTLBlitOptionNone;
  if (tex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8)
    opts = plane ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionDepthFromDepthStencil;
  [enc copyFromTexture:tex sourceSlice:slice sourceLevel:c->level
          sourceOrigin:MTLOriginMake(c->x, c->y, c->z) sourceSize:MTLSizeMake(c->width, c->height, c->depth)
              toBuffer:tbuf destinationOffset:toff
    destinationBytesPerRow:tbpr destinationBytesPerImage:tbpi options:opts];
  [enc barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
  PredPitchedArgsHost a = {src_buf.gpuAddress + c->buffer_offset, tva, pred_va, pred_op,
                           row_bytes, rows, c->depth, c->bytes_per_row, c->bytes_per_image, tbpr, tbpi};
  dispatch_copy_pitched(q, enc, a, alloc_in);
  [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
  [enc copyFromBuffer:tbuf sourceOffset:toff sourceBytesPerRow:tbpr sourceBytesPerImage:tbpi
           sourceSize:MTLSizeMake(c->width, c->height, c->depth) toTexture:tex
     destinationSlice:slice destinationLevel:c->level
    destinationOrigin:MTLOriginMake(c->x, c->y, c->z) options:opts];
  return true;
}

bool encode_pred_copy_tex_to_tex(Device *d, Queue *q, id<MTL4ComputeCommandEncoder> enc,
                                 const d3dmtl_cmd_copy_tex_tex *c, id<MTLTexture> src_tex, id<MTLTexture> dst_tex,
                                 uint64_t pred_va, uint32_t pred_op, PredAllocInBlock alloc_in) {
  if (!c->width || !c->height || !c->depth) return true;
  if (!ensure_pred_pipes(d)) return false;
  const uint32_t sp = c->src_slice >> 16, ss = c->src_slice & 0xffffu;
  const uint32_t dp = c->dst_slice >> 16, ds = c->dst_slice & 0xffffu;
  uint32_t bpp = 4, blk = 1;
  fmt_block_info(dst_tex.pixelFormat, dp, &bpp, &blk);
  const uint32_t row_bytes = ((c->width + blk - 1u) / blk) * bpp;
  const uint32_t rows = (c->height + blk - 1u) / blk;
  const uint32_t tbpr = (row_bytes + 3u) & ~3u;
  const uint32_t tbpi = tbpr * rows;
  const uint64_t total = (uint64_t)tbpi * c->depth;
  void *scpu = nullptr, *dcpu = nullptr;
  id<MTLBuffer> sbuf = nil, dbuf = nil;
  uint64_t soff = 0, doff = 0;
  uint64_t sva = alloc_in(total, 256, &scpu, &sbuf, &soff);
  uint64_t dva = alloc_in(total, 256, &dcpu, &dbuf, &doff);
  if (!sbuf || !dbuf) return false;

  MTLBlitOption sopts = MTLBlitOptionNone, dopts = MTLBlitOptionNone;
  if (src_tex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8)
    sopts = sp ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionDepthFromDepthStencil;
  if (dst_tex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8)
    dopts = dp ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionDepthFromDepthStencil;

  [enc copyFromTexture:src_tex sourceSlice:ss sourceLevel:c->src_level
          sourceOrigin:MTLOriginMake(c->src_x, c->src_y, c->src_z) sourceSize:MTLSizeMake(c->width, c->height, c->depth)
              toBuffer:sbuf destinationOffset:soff
    destinationBytesPerRow:tbpr destinationBytesPerImage:tbpi options:sopts];
  [enc copyFromTexture:dst_tex sourceSlice:ds sourceLevel:c->dst_level
          sourceOrigin:MTLOriginMake(c->dst_x, c->dst_y, c->dst_z) sourceSize:MTLSizeMake(c->width, c->height, c->depth)
              toBuffer:dbuf destinationOffset:doff
    destinationBytesPerRow:tbpr destinationBytesPerImage:tbpi options:dopts];
  [enc barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
  encode_pred_copy_buffer(d, q, enc, sva, dva, total, pred_va, pred_op, alloc_in);
  [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
  [enc copyFromBuffer:dbuf sourceOffset:doff sourceBytesPerRow:tbpr sourceBytesPerImage:tbpi
           sourceSize:MTLSizeMake(c->width, c->height, c->depth) toTexture:dst_tex
     destinationSlice:ds destinationLevel:c->dst_level
    destinationOrigin:MTLOriginMake(c->dst_x, c->dst_y, c->dst_z) options:dopts];
  return true;
}

}
