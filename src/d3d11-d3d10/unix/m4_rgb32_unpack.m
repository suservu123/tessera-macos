#import <Foundation/Foundation.h>
#import <os/lock.h>

#include "m4_rgb32_unpack.h"
#include <stdlib.h>
#include <string.h>

static os_unfair_lock g_rgb32_lock = OS_UNFAIR_LOCK_INIT;
static id<MTLDevice> g_rgb32_dev = nil;
static id<MTLComputePipelineState> g_rgb32_unpack_pso = nil;
static id<MTLComputePipelineState> g_rgb32_pack_pso = nil;

static NSString *const kRgb32KernelSrc =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct P { uint w, h, d, src_bpr, src_bpi, dst_bpr, dst_bpi, alpha_bits; };\n"
     "static inline uint load_u32(device const uchar *p) {\n"
     "  return uint(p[0]) | (uint(p[1]) << 8) | (uint(p[2]) << 16) | (uint(p[3]) << 24);\n"
     "}\n"
     "static inline void store_u32(device uchar *p, uint v) {\n"
     "  p[0] = uchar(v & 0xffu); p[1] = uchar((v >> 8) & 0xffu);\n"
     "  p[2] = uchar((v >> 16) & 0xffu); p[3] = uchar((v >> 24) & 0xffu);\n"
     "}\n"
     "kernel void rgb32_to_rgba32(device const uchar *src [[buffer(0)]],\n"
     "                            device uint *dst [[buffer(1)]],\n"
     "                            constant P &p [[buffer(2)]],\n"
     "                            uint3 gid [[thread_position_in_grid]]) {\n"
     "  if (gid.x >= p.w || gid.y >= p.h || gid.z >= p.d) return;\n"
     "  uint sb = gid.z * p.src_bpi + gid.y * p.src_bpr + gid.x * 12u;\n"
     "  uint di = (gid.z * p.dst_bpi + gid.y * p.dst_bpr) >> 2;\n"
     "  di += gid.x * 4u;\n"
     "  dst[di + 0u] = load_u32(src + sb + 0u);\n"
     "  dst[di + 1u] = load_u32(src + sb + 4u);\n"
     "  dst[di + 2u] = load_u32(src + sb + 8u);\n"
     "  dst[di + 3u] = p.alpha_bits;\n"
     "}\n"
     "kernel void rgba32_to_rgb32(device const uint *src [[buffer(0)]],\n"
     "                            device uchar *dst [[buffer(1)]],\n"
     "                            constant P &p [[buffer(2)]],\n"
     "                            uint3 gid [[thread_position_in_grid]]) {\n"
     "  if (gid.x >= p.w || gid.y >= p.h || gid.z >= p.d) return;\n"
     "  uint si = (gid.z * p.src_bpi + gid.y * p.src_bpr) >> 2;\n"
     "  si += gid.x * 4u;\n"
     "  uint db = gid.z * p.dst_bpi + gid.y * p.dst_bpr + gid.x * 12u;\n"
     "  store_u32(dst + db + 0u, src[si + 0u]);\n"
     "  store_u32(dst + db + 4u, src[si + 1u]);\n"
     "  store_u32(dst + db + 8u, src[si + 2u]);\n"
     "}\n";

bool
m4_rgb32_is_packed(MTLPixelFormat fmt, uint32_t w, uint64_t bpr) {
  if (fmt != MTLPixelFormatRGBA32Float && fmt != MTLPixelFormatRGBA32Uint && fmt != MTLPixelFormatRGBA32Sint)
    return false;
  return w > 0 && bpr >= (uint64_t)w * 12u && bpr < (uint64_t)w * 16u;
}

void
m4_rgb32_expand_cpu(const void *src, uint64_t src_bpr, uint64_t src_bpi,
                    void *dst, uint64_t dst_bpr, uint64_t dst_bpi,
                    uint32_t w, uint32_t h, uint32_t d, MTLPixelFormat fmt) {
  const uint32_t alpha_bits = (fmt == MTLPixelFormatRGBA32Float) ? 0x3f800000u : 1u;
  const uint8_t *sp_base = (const uint8_t *)src;
  uint8_t *dp_base = (uint8_t *)dst;
  if (d == 0)
    d = 1;
  if (h == 0)
    h = 1;
  if (src_bpi == 0)
    src_bpi = src_bpr * h;
  if (dst_bpi == 0)
    dst_bpi = dst_bpr * h;
  for (uint32_t z = 0; z < d; z++) {
    const uint8_t *sz = sp_base + (size_t)z * src_bpi;
    uint8_t *dz = dp_base + (size_t)z * dst_bpi;
    for (uint32_t y = 0; y < h; y++) {
      const uint8_t *sr = sz + (size_t)y * src_bpr;
      uint32_t *dr = (uint32_t *)(dz + (size_t)y * dst_bpr);
      for (uint32_t x = 0; x < w; x++) {
        uint32_t rgb[3];
        memcpy(rgb, sr + (size_t)x * 12u, 12u);
        dr[x * 4u + 0u] = rgb[0];
        dr[x * 4u + 1u] = rgb[1];
        dr[x * 4u + 2u] = rgb[2];
        dr[x * 4u + 3u] = alpha_bits;
      }
    }
  }
}

bool
m4_rgb32_get_psos(id<MTLDevice> dev, id<MTLComputePipelineState> *out_unpack,
                  id<MTLComputePipelineState> *out_pack) {
  if (!dev)
    return false;
  os_unfair_lock_lock(&g_rgb32_lock);
  if (g_rgb32_dev != dev || !g_rgb32_unpack_pso || !g_rgb32_pack_pso) {
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kRgb32KernelSrc options:nil error:&err];
    if (lib) {
      id<MTLFunction> f_un = [lib newFunctionWithName:@"rgb32_to_rgba32"];
      id<MTLFunction> f_pk = [lib newFunctionWithName:@"rgba32_to_rgb32"];
      id<MTLComputePipelineState> p_un = f_un ? [dev newComputePipelineStateWithFunction:f_un error:&err] : nil;
      id<MTLComputePipelineState> p_pk = f_pk ? [dev newComputePipelineStateWithFunction:f_pk error:&err] : nil;
      [f_un release];
      [f_pk release];
      [lib release];
      if (p_un && p_pk) {
        [g_rgb32_unpack_pso release];
        [g_rgb32_pack_pso release];
        g_rgb32_dev = dev;
        g_rgb32_unpack_pso = p_un;
        g_rgb32_pack_pso = p_pk;
      } else {
        [p_un release];
        [p_pk release];
      }
    }
  }
  id<MTLComputePipelineState> u = g_rgb32_unpack_pso;
  id<MTLComputePipelineState> p = g_rgb32_pack_pso;
  os_unfair_lock_unlock(&g_rgb32_lock);
  if (out_unpack)
    *out_unpack = u;
  if (out_pack)
    *out_pack = p;
  return u != nil && p != nil;
}

id<MTL4ArgumentTable>
m4_rgb32_new_arg_table(id<MTLDevice> dev) {
  MTL4ArgumentTableDescriptor *d = [[MTL4ArgumentTableDescriptor alloc] init];
  d.maxBufferBindCount = 3;
  d.maxTextureBindCount = 0;
  d.maxSamplerStateBindCount = 0;
  NSError *err = nil;
  id<MTL4ArgumentTable> t = [dev newArgumentTableWithDescriptor:d error:&err];
  [d release];
  return t;
}

void
m4_rgb32_replace_region(id<MTLTexture> tex, MTLRegion region, NSUInteger level,
                        NSUInteger slice, const void *bytes, NSUInteger bpr,
                        NSUInteger bpi) {
  uint32_t w = (uint32_t)region.size.width;
  uint32_t h = (uint32_t)(region.size.height ? region.size.height : 1);
  uint32_t d = (uint32_t)(region.size.depth ? region.size.depth : 1);
  uint64_t out_bpr = (uint64_t)w * 16u;
  uint64_t out_bpi = out_bpr * h;
  void *tmp = malloc((size_t)(out_bpi * d));
  if (!tmp)
    return;
  m4_rgb32_expand_cpu(bytes, bpr, bpi, tmp, out_bpr, out_bpi, w, h, d, tex.pixelFormat);
  [tex replaceRegion:region mipmapLevel:level slice:slice withBytes:tmp
         bytesPerRow:(NSUInteger)out_bpr bytesPerImage:(NSUInteger)out_bpi];
  free(tmp);
}

bool
m4_rgb32_m3_b2t(id<MTLBlitCommandEncoder> enc, id<MTLBuffer> src, uint64_t src_off,
                uint64_t src_bpr, uint64_t src_bpi, MTLSize size, id<MTLTexture> dst,
                uint32_t slice, uint32_t level, MTLOrigin origin) {
  if (!src || src.storageMode != MTLResourceStorageModeShared || ![src contents])
    return false;
  uint32_t w = (uint32_t)size.width;
  uint32_t h = (uint32_t)(size.height ? size.height : 1);
  uint32_t d = (uint32_t)(size.depth ? size.depth : 1);
  uint64_t out_bpr = (uint64_t)w * 16u;
  uint64_t out_bpi = out_bpr * h;
  size_t total = (size_t)(out_bpi * d);
  id<MTLBuffer> tmp = [src.device newBufferWithLength:total options:MTLResourceStorageModeShared];
  if (!tmp)
    return false;
  m4_rgb32_expand_cpu((const uint8_t *)[src contents] + src_off, src_bpr, src_bpi,
                      [tmp contents], out_bpr, out_bpi, w, h, d, dst.pixelFormat);
  [enc copyFromBuffer:tmp sourceOffset:0 sourceBytesPerRow:(NSUInteger)out_bpr
    sourceBytesPerImage:(NSUInteger)out_bpi sourceSize:size toTexture:dst
       destinationSlice:slice destinationLevel:level destinationOrigin:origin];
  [tmp release];
  return true;
}
