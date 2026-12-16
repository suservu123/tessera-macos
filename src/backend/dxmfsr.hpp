#pragma once
#include "backend.hpp"

namespace d3d12mtl::backend {

struct DxmFsrFrame {
  uint64_t owner = 0;
  id<MTLTexture> color = nil, depth = nil, motion = nil, dst = nil, exposure = nil;
  NSUInteger in_w = 0, in_h = 0, out_w = 0, out_h = 0;
  NSUInteger max_in_w = 0, max_in_h = 0;
  NSUInteger col_ox = 0, col_oy = 0, dep_ox = 0, dep_oy = 0, mv_ox = 0, mv_oy = 0, mv_w = 0, mv_h = 0;
  NSUInteger out_ox = 0, out_oy = 0;
  float jitter_x = 0, jitter_y = 0, mv_scale_x = 1, mv_scale_y = 1, pre_exposure = 1;
  bool reset = false, depth_reversed = false;
  bool jittered_mv = false, output_res_mv = false, auto_exposure = false, sr_follows = false;
};

bool dxmfsr_encode(Device *d, id<MTL4CommandBuffer> cb, id<MTL4ArgumentTable> args,
                   uint64_t (^alloc_upload)(uint64_t bytes, uint64_t align, void **cpu_out),
                   id<MTLFence> (^prepare_cb)(void), const DxmFsrFrame &f);

void dxmfsr_invalidate_owner(Device *d, uint64_t owner);

}
