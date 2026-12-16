#pragma once

#include "backend.hpp"
#include <cstdint>

namespace d3d12mtl::backend {

static constexpr uint32_t kA64LockSpace = 2147420100u;
static constexpr uint32_t kA64LockWords = 65536u;
static constexpr uint32_t kA64LockBytes = kA64LockWords * 4u;

uint64_t atomic64_lock_buffer_va(Device *d);
void atomic64_register_shadow(Device *d, id<MTLTexture> tex, id<MTLBuffer> buf, uint32_t row_pitch,
                              uint32_t slice_pitch, uint32_t width, uint32_t height, uint32_t depth, bool is_3d);
void atomic64_unregister_shadow(Device *d, id<MTLTexture> tex);
bool atomic64_has_shadow(Device *d, id<MTLTexture> tex);
bool atomic64_copy_buf_to_shadow(Device *d, id<MTL4ComputeCommandEncoder> enc, id<MTL4ArgumentTable> aux_args,
                                 id<MTLBuffer> src_buf, uint64_t src_off, uint32_t src_row_pitch,
                                 uint32_t src_slice_pitch, uint32_t width, uint32_t height, uint32_t depth,
                                 id<MTLTexture> dst_tex, uint32_t dst_slice, uint32_t dst_x, uint32_t dst_y,
                                 uint32_t dst_z, uint64_t (^alloc_fn)(uint64_t, uint64_t, void **, id<MTLBuffer> *, uint64_t *));
bool atomic64_copy_shadow_to_buf(Device *d, id<MTL4ComputeCommandEncoder> enc, id<MTL4ArgumentTable> aux_args,
                                 id<MTLTexture> src_tex, uint32_t src_slice, uint32_t src_x, uint32_t src_y,
                                 uint32_t src_z, uint32_t width, uint32_t height, uint32_t depth,
                                 id<MTLBuffer> dst_buf, uint64_t dst_off, uint32_t dst_row_pitch,
                                 uint32_t dst_slice_pitch,
                                 uint64_t (^alloc_fn)(uint64_t, uint64_t, void **, id<MTLBuffer> *, uint64_t *));
void atomic64_device_cleanup(Device *d);

}
