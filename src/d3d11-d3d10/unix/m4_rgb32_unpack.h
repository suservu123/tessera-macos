#ifndef M4_RGB32_UNPACK_H
#define M4_RGB32_UNPACK_H

#import <Metal/Metal.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct M4Rgb32Params {
  uint32_t w;
  uint32_t h;
  uint32_t d;
  uint32_t src_bpr;
  uint32_t src_bpi;
  uint32_t dst_bpr;
  uint32_t dst_bpi;
  uint32_t alpha_bits;
} M4Rgb32Params;

bool m4_rgb32_is_packed(MTLPixelFormat fmt, uint32_t w, uint64_t bpr);
void m4_rgb32_expand_cpu(const void *src, uint64_t src_bpr, uint64_t src_bpi,
                         void *dst, uint64_t dst_bpr, uint64_t dst_bpi,
                         uint32_t w, uint32_t h, uint32_t d, MTLPixelFormat fmt);
bool m4_rgb32_get_psos(id<MTLDevice> dev, id<MTLComputePipelineState> *out_unpack,
                       id<MTLComputePipelineState> *out_pack);
id<MTL4ArgumentTable> m4_rgb32_new_arg_table(id<MTLDevice> dev);
void m4_rgb32_replace_region(id<MTLTexture> tex, MTLRegion region, NSUInteger level,
                             NSUInteger slice, const void *bytes, NSUInteger bpr,
                             NSUInteger bpi);
bool m4_rgb32_m3_b2t(id<MTLBlitCommandEncoder> enc, id<MTLBuffer> src, uint64_t src_off,
                     uint64_t src_bpr, uint64_t src_bpi, MTLSize size, id<MTLTexture> dst,
                     uint32_t slice, uint32_t level, MTLOrigin origin);

#endif
