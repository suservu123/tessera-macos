#include "sampler_feedback.hpp"

#include <algorithm>
#include <mutex>
#include <unordered_map>

namespace d3d12mtl::backend {

namespace {

struct FeedbackParams {
  uint32_t width;
  uint32_t height;
  uint32_t slices;
  uint32_t mips;
  uint32_t rw;
  uint32_t rh;
  uint32_t grid_x;
  uint32_t grid_y;
  uint32_t slice_words;
  uint32_t encoded_offset;
  uint32_t cur_mip;
  uint32_t cur_slice;
  uint32_t row_pitch;
  uint32_t pad0;
};

struct FeedbackPipes {
  id<MTLComputePipelineState> decode_used = nil;
  id<MTLComputePipelineState> encode_used = nil;
  id<MTLComputePipelineState> decode_minmip_slice = nil;
  id<MTLComputePipelineState> encode_minmip_slice = nil;
  id<MTLComputePipelineState> decode_minmip_buf = nil;
  id<MTLComputePipelineState> encode_minmip_buf = nil;
  id<MTLBuffer> stage_buf = nil;
  uint32_t stage_cap = 0;
};

std::mutex g_fb_mu;
std::unordered_map<Device *, FeedbackPipes> g_fb_pipes;

static NSString *const kFeedbackMsl = @R"msl(
#include <metal_stdlib>
using namespace metal;

struct FeedbackParams {
  uint width;
  uint height;
  uint slices;
  uint mips;
  uint rw;
  uint rh;
  uint grid_x;
  uint grid_y;
  uint slice_words;
  uint encoded_offset;
  uint cur_mip;
  uint cur_slice;
  uint row_pitch;
  uint pad0;
};

static inline uint fb_mip_bit_off(uint gx, uint gy, uint lvl) {
  uint off = 0;
  for (uint l = 0; l < lvl; l++) {
    uint rx = max(gx >> l, 1u);
    uint ry = max(gy >> l, 1u);
    off += rx * ry;
  }
  return off;
}

static inline bool fb_read_bit(device const uint *fb, uint slice, uint slice_words, uint bit_idx) {
  uint w = fb[slice * slice_words + (bit_idx >> 5)];
  return ((w >> (bit_idx & 31u)) & 1u) != 0u;
}

static inline uint fb_compute_minmip(device const uint *fb, device const uchar *enc, constant FeedbackParams &p,
                                     uint slice, uint fx, uint fy) {
  uint e = enc[slice * p.grid_x * p.grid_y + fy * p.grid_x + fx];
  uint best = (e > 0u) ? (e - 1u) : 0xffu;
  uint bit_base = 0u;
  for (uint l = 0; l < p.mips; l++) {
    uint rx_cnt = max(p.grid_x >> l, 1u);
    uint ry_cnt = max(p.grid_y >> l, 1u);
    uint rx = ((2u * fx + 1u) * rx_cnt) / (2u * p.grid_x);
    uint ry = ((2u * fy + 1u) * ry_cnt) / (2u * p.grid_y);
    uint bit_idx = bit_base + ry * rx_cnt + rx;
    if (fb_read_bit(fb, slice, p.slice_words, bit_idx)) {
      best = min(best, l);
    }
    bit_base += rx_cnt * ry_cnt;
  }
  return best;
}

kernel void fb_decode_used(
    device const uint *fb [[buffer(0)]],
    constant FeedbackParams &p [[buffer(1)]],
    device uchar *dst [[buffer(2)]],
    uint2 tid [[thread_position_in_grid]]) {
  uint rx_cnt = max(p.grid_x >> p.cur_mip, 1u);
  uint ry_cnt = max(p.grid_y >> p.cur_mip, 1u);
  if (tid.x >= rx_cnt || tid.y >= ry_cnt) return;
  uint bit_idx = fb_mip_bit_off(p.grid_x, p.grid_y, p.cur_mip) + tid.y * rx_cnt + tid.x;
  dst[tid.y * p.row_pitch + tid.x] = fb_read_bit(fb, p.cur_slice, p.slice_words, bit_idx) ? (uchar)0xffu : (uchar)0u;
}

kernel void fb_encode_used(
    device atomic_uint *fb [[buffer(0)]],
    constant FeedbackParams &p [[buffer(1)]],
    device const uchar *src [[buffer(2)]],
    uint2 tid [[thread_position_in_grid]]) {
  uint rx_cnt = max(p.grid_x >> p.cur_mip, 1u);
  uint ry_cnt = max(p.grid_y >> p.cur_mip, 1u);
  if (tid.x >= rx_cnt || tid.y >= ry_cnt) return;
  if (src[tid.y * p.row_pitch + tid.x] != (uchar)0u) {
    uint bit_idx = fb_mip_bit_off(p.grid_x, p.grid_y, p.cur_mip) + tid.y * rx_cnt + tid.x;
    atomic_fetch_or_explicit(&fb[p.cur_slice * p.slice_words + (bit_idx >> 5)],
                             1u << (bit_idx & 31u), memory_order_relaxed);
  }
}

kernel void fb_decode_minmip_slice(
    device const uint *fb [[buffer(0)]],
    constant FeedbackParams &p [[buffer(1)]],
    device uchar *dst [[buffer(2)]],
    uint2 tid [[thread_position_in_grid]]) {
  if (tid.x >= p.grid_x || tid.y >= p.grid_y) return;
  device const uchar *enc = (device const uchar *)fb + p.encoded_offset;
  dst[tid.y * p.row_pitch + tid.x] = (uchar)fb_compute_minmip(fb, enc, p, p.cur_slice, tid.x, tid.y);
}

kernel void fb_encode_minmip_slice(
    device uchar *fb_bytes [[buffer(0)]],
    constant FeedbackParams &p [[buffer(1)]],
    device const uchar *src [[buffer(2)]],
    uint2 tid [[thread_position_in_grid]]) {
  if (tid.x >= p.grid_x || tid.y >= p.grid_y) return;
  uint v = src[tid.y * p.row_pitch + tid.x];
  device uchar *enc = fb_bytes + p.encoded_offset;
  enc[p.cur_slice * p.grid_x * p.grid_y + tid.y * p.grid_x + tid.x] = (v < p.mips) ? (uchar)(v + 1u) : (uchar)0u;
}

kernel void fb_decode_minmip_buf(
    device const uint *fb [[buffer(0)]],
    constant FeedbackParams &p [[buffer(1)]],
    device uchar *dst [[buffer(2)]],
    uint3 tid [[thread_position_in_grid]]) {
  if (tid.x >= p.grid_x || tid.y >= p.grid_y || tid.z >= p.slices) return;
  device const uchar *enc = (device const uchar *)fb + p.encoded_offset;
  dst[tid.z * p.grid_x * p.grid_y + tid.y * p.grid_x + tid.x] = (uchar)fb_compute_minmip(fb, enc, p, tid.z, tid.x, tid.y);
}

kernel void fb_encode_minmip_buf(
    device uchar *fb_bytes [[buffer(0)]],
    constant FeedbackParams &p [[buffer(1)]],
    device const uchar *src [[buffer(2)]],
    uint3 tid [[thread_position_in_grid]]) {
  if (tid.x >= p.grid_x || tid.y >= p.grid_y || tid.z >= p.slices) return;
  uint idx = tid.z * p.grid_x * p.grid_y + tid.y * p.grid_x + tid.x;
  uint v = src[idx];
  device uchar *enc = fb_bytes + p.encoded_offset;
  enc[idx] = (v < p.mips) ? (uchar)(v + 1u) : (uchar)0u;
}
)msl";

FeedbackPipes *ensure_pipes(Device *d) {
  std::lock_guard<std::mutex> lk(g_fb_mu);
  auto it = g_fb_pipes.find(d);
  if (it != g_fb_pipes.end() && it->second.decode_used) return &it->second;
  NSError *err = nil;
  id<MTLLibrary> lib = [d->mtl newLibraryWithSource:kFeedbackMsl options:nil error:&err];
  if (!lib) return nullptr;
  auto mk = [&](NSString *name) -> id<MTLComputePipelineState> {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) return nil;
    NSError *pe = nil;
    id<MTLComputePipelineState> p = [d->mtl newComputePipelineStateWithFunction:fn error:&pe];
    return p;
  };
  FeedbackPipes pipes;
  pipes.decode_used = mk(@"fb_decode_used");
  pipes.encode_used = mk(@"fb_encode_used");
  pipes.decode_minmip_slice = mk(@"fb_decode_minmip_slice");
  pipes.encode_minmip_slice = mk(@"fb_encode_minmip_slice");
  pipes.decode_minmip_buf = mk(@"fb_decode_minmip_buf");
  pipes.encode_minmip_buf = mk(@"fb_encode_minmip_buf");
  if (!pipes.decode_used) return nullptr;
  g_fb_pipes[d] = pipes;
  return &g_fb_pipes[d];
}

id<MTLBuffer> ensure_stage_buf(Device *d, FeedbackPipes *pipes, uint32_t need) {
  std::lock_guard<std::mutex> lk(g_fb_mu);
  if (pipes->stage_buf && pipes->stage_cap >= need) return pipes->stage_buf;
  const uint32_t sz = std::max<uint32_t>(need, 65536u);
  id<MTLBuffer> b = [d->mtl newBufferWithLength:sz options:MTLResourceStorageModePrivate];
  if (!b) return nil;
  d->add(b);
  d->commit_residency();
  pipes->stage_buf = b;
  pipes->stage_cap = sz;
  return b;
}

}

void feedback_device_cleanup(Device *d) {
  std::lock_guard<std::mutex> lk(g_fb_mu);
  g_fb_pipes.erase(d);
}

bool feedback_resolve(Device *d, id<MTL4ComputeCommandEncoder> enc, id<MTL4ArgumentTable> aux_args,
                      const d3dmtl_cmd_resolve_feedback *cmd,
                      uint64_t (^alloc_fn)(uint64_t, uint64_t, void **, id<MTLBuffer> *, uint64_t *)) {
  if (!d || !enc || !aux_args || !cmd) return false;
  FeedbackPipes *pipes = ensure_pipes(d);
  if (!pipes) return false;
  id<MTLBuffer> fb_buf = borrow<id<MTLBuffer>>(cmd->fb_buffer);
  if (!fb_buf) return false;
  const bool is_encode = (cmd->flags & 1u) != 0;
  const bool is_used = (cmd->flags & 2u) != 0;
  const bool other_is_buf = (cmd->flags & 4u) != 0;

  FeedbackParams p = {};
  p.width = cmd->width;
  p.height = cmd->height;
  p.slices = cmd->slices;
  p.mips = cmd->mips;
  p.rw = cmd->rw;
  p.rh = cmd->rh;
  p.grid_x = cmd->grid_x;
  p.grid_y = cmd->grid_y;
  p.slice_words = cmd->slice_words;
  p.encoded_offset = cmd->encoded_offset;

  [enc barrierAfterQueueStages:MTLStageAll
                  beforeStages:MTLStageDispatch | MTLStageBlit
             visibilityOptions:MTL4VisibilityOptionDevice];
  [enc barrierAfterEncoderStages:MTLStageDispatch | MTLStageBlit
             beforeEncoderStages:MTLStageDispatch | MTLStageBlit
               visibilityOptions:MTL4VisibilityOptionDevice];

  if (other_is_buf) {
    id<MTLBuffer> obuf = borrow<id<MTLBuffer>>(cmd->other_res);
    if (!obuf) return false;
    void *pcpu = nullptr;
    const uint64_t pva = alloc_fn(sizeof(p), 16, &pcpu, nullptr, nullptr);
    memcpy(pcpu, &p, sizeof(p));
    [aux_args setAddress:fb_buf.gpuAddress atIndex:0];
    [aux_args setAddress:pva atIndex:1];
    [aux_args setAddress:obuf.gpuAddress atIndex:2];
    [enc setArgumentTable:aux_args];
    [enc setComputePipelineState:is_encode ? pipes->encode_minmip_buf : pipes->decode_minmip_buf];
    MTLSize tg = MTLSizeMake(8, 8, 1);
    MTLSize g = MTLSizeMake((p.grid_x + 7) / 8, (p.grid_y + 7) / 8, p.slices);
    [enc dispatchThreadgroups:g threadsPerThreadgroup:tg];
  } else {
    id<MTLTexture> otex = borrow<id<MTLTexture>>(cmd->other_res);
    if (!otex) return false;
    const uint32_t mip_cnt = is_used ? p.mips : 1u;
    const uint32_t max_row = (p.grid_x + 15u) & ~15u;
    const uint32_t stage_bytes = std::max<uint32_t>(64u, max_row * p.grid_y);
    id<MTLBuffer> stage = ensure_stage_buf(d, pipes, stage_bytes);
    if (!stage) return false;
    id<MTLComputePipelineState> pso = is_used ? (is_encode ? pipes->encode_used : pipes->decode_used)
                                              : (is_encode ? pipes->encode_minmip_slice : pipes->decode_minmip_slice);
    for (uint32_t sl = 0; sl < p.slices; sl++) {
      for (uint32_t lv = 0; lv < mip_cnt; lv++) {
        const uint32_t gx = std::max<uint32_t>(p.grid_x >> lv, 1u);
        const uint32_t gy = std::max<uint32_t>(p.grid_y >> lv, 1u);
        const uint32_t row = (gx + 15u) & ~15u;
        p.cur_slice = sl;
        p.cur_mip = lv;
        p.row_pitch = row;
        void *pcpu = nullptr;
        const uint64_t pva = alloc_fn(sizeof(p), 16, &pcpu, nullptr, nullptr);
        memcpy(pcpu, &p, sizeof(p));
        if (is_encode) {
          [enc copyFromTexture:otex
                   sourceSlice:sl
                   sourceLevel:lv
                  sourceOrigin:MTLOriginMake(0, 0, 0)
                    sourceSize:MTLSizeMake(gx, gy, 1)
                      toBuffer:stage
             destinationOffset:0
        destinationBytesPerRow:row
      destinationBytesPerImage:row * gy];
          [enc barrierAfterEncoderStages:MTLStageBlit
                     beforeEncoderStages:MTLStageDispatch
                       visibilityOptions:MTL4VisibilityOptionDevice];
        }
        [aux_args setAddress:fb_buf.gpuAddress atIndex:0];
        [aux_args setAddress:pva atIndex:1];
        [aux_args setAddress:stage.gpuAddress atIndex:2];
        [enc setArgumentTable:aux_args];
        [enc setComputePipelineState:pso];
        MTLSize tg = MTLSizeMake(8, 8, 1);
        MTLSize g = MTLSizeMake((gx + 7) / 8, (gy + 7) / 8, 1);
        [enc dispatchThreadgroups:g threadsPerThreadgroup:tg];
        if (!is_encode) {
          [enc barrierAfterEncoderStages:MTLStageDispatch
                     beforeEncoderStages:MTLStageBlit
                       visibilityOptions:MTL4VisibilityOptionDevice];
          [enc copyFromBuffer:stage
                 sourceOffset:0
            sourceBytesPerRow:row
          sourceBytesPerImage:row * gy
                   sourceSize:MTLSizeMake(gx, gy, 1)
                    toTexture:otex
             destinationSlice:sl
             destinationLevel:lv
            destinationOrigin:MTLOriginMake(0, 0, 0)];
          [enc barrierAfterEncoderStages:MTLStageBlit
                     beforeEncoderStages:MTLStageDispatch
                       visibilityOptions:MTL4VisibilityOptionDevice];
        }
      }
    }
  }

  [enc barrierAfterEncoderStages:MTLStageDispatch | MTLStageBlit
             beforeEncoderStages:MTLStageDispatch | MTLStageBlit
               visibilityOptions:MTL4VisibilityOptionDevice];
  return true;
}

}
