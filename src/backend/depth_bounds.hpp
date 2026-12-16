#pragma once

#include "backend.hpp"
#include "d3d12mtl_abi.h"

namespace d3d12mtl::backend {

using DbAllocFn = uint64_t (*)(void *ctx, size_t sz, size_t align, void **cpu);

void depth_bounds_device_cleanup(Device *d);

#ifdef __OBJC__
bool depth_bounds_update_mask(Device *d, Queue *q, id<MTL4CommandBuffer> cb, id<MTLTexture> depth_tex,
                              uint32_t level, uint32_t slice, float min_z, float max_z, DbAllocFn alloc_fn,
                              void *alloc_ctx, id<MTLTexture> __strong *out_mask);

bool depth_bounds_count_pstat(Device *d, Queue *q, id<MTL4ComputeCommandEncoder> enc, id<MTLTexture> depth_tex,
                              uint32_t level, uint32_t slice, float min_z, float max_z, uint32_t x0, uint32_t y0,
                              uint32_t x1, uint32_t y1, const uint64_t *targets, uint32_t num_targets,
                              uint64_t pred_va, uint32_t pred_op, DbAllocFn alloc_fn, void *alloc_ctx);
#endif

}
