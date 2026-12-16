#pragma once
#include "backend.hpp"
#include "d3d12mtl_abi.h"

#include <Metal/Metal.h>

namespace d3d12mtl::backend {

using PredAllocInBlock = uint64_t (^)(uint64_t sz, uint64_t al, void **cpu, id<MTLBuffer> *buf, uint64_t *off);

bool encode_pred_copy_buffer(Device *d, Queue *q, id<MTL4ComputeCommandEncoder> enc,
                             uint64_t src_va, uint64_t dst_va, uint64_t size,
                             uint64_t pred_va, uint32_t pred_op, PredAllocInBlock alloc_in);

bool encode_pred_clear_uav_buf(Device *d, Queue *q, id<MTL4ComputeCommandEncoder> enc,
                               uint64_t dst_va, uint64_t size, const uint8_t pat[16], uint32_t pat_size,
                               uint64_t pred_va, uint32_t pred_op, PredAllocInBlock alloc_in);

bool encode_pred_clear_uav_tex(Device *d, Queue *q, id<MTL4ComputeCommandEncoder> enc,
                               const d3dmtl_cmd_clear_uav *c, id<MTLTexture> tex,
                               uint64_t pred_va, uint32_t pred_op, PredAllocInBlock alloc_in);

bool encode_pred_copy_tex_to_buf(Device *d, Queue *q, id<MTL4ComputeCommandEncoder> enc,
                                 const d3dmtl_cmd_copy_tex_buf *c, id<MTLTexture> tex, id<MTLBuffer> dst_buf,
                                 uint64_t pred_va, uint32_t pred_op, PredAllocInBlock alloc_in);

bool encode_pred_copy_buf_to_tex(Device *d, Queue *q, id<MTL4ComputeCommandEncoder> enc,
                                 const d3dmtl_cmd_copy_tex_buf *c, id<MTLBuffer> src_buf, id<MTLTexture> tex,
                                 uint64_t pred_va, uint32_t pred_op, PredAllocInBlock alloc_in);

bool encode_pred_copy_tex_to_tex(Device *d, Queue *q, id<MTL4ComputeCommandEncoder> enc,
                                 const d3dmtl_cmd_copy_tex_tex *c, id<MTLTexture> src_tex, id<MTLTexture> dst_tex,
                                 uint64_t pred_va, uint32_t pred_op, PredAllocInBlock alloc_in);

}
