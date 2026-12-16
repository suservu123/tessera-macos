#pragma once
#include "backend.hpp"

namespace d3d12mtl::backend {

void note_rgb32_texture(id<MTLTexture> tex);
void forget_rgb32_texture(id<MTLTexture> tex);
bool is_rgb32_texture(id<MTLTexture> tex);

bool copy_rgb32_tex_to_buf(Device *d, id<MTL4ComputeCommandEncoder> enc, id<MTL4ArgumentTable> aux_args,
                           id<MTLTexture> tex, uint32_t slice, uint32_t level,
                           uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t depth,
                           id<MTLBuffer> dst_buf, uint64_t dst_off, uint32_t bpr, uint32_t bpi,
                           uint64_t (^alloc_fn)(uint64_t sz, uint64_t al, void **cpu, id<MTLBuffer> *buf, uint64_t *off));

bool copy_rgb32_buf_to_tex(Device *d, id<MTL4ComputeCommandEncoder> enc, id<MTL4ArgumentTable> aux_args,
                           id<MTLBuffer> src_buf, uint64_t src_off, uint32_t bpr, uint32_t bpi,
                           uint32_t w, uint32_t h, uint32_t depth,
                           id<MTLTexture> tex, uint32_t slice, uint32_t level, uint32_t x, uint32_t y, uint32_t z,
                           uint64_t (^alloc_fn)(uint64_t sz, uint64_t al, void **cpu, id<MTLBuffer> *buf, uint64_t *off));

}
