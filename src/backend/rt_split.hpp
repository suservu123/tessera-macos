#pragma once
#import <Metal/Metal.h>
#include "d3d12mtl_abi.h"
#include <cstdint>

namespace d3d12mtl::backend {

inline uint32_t mtl_color_attachment_bytes(uint32_t f) {
  switch ((MTLPixelFormat)f) {
  case MTLPixelFormatInvalid: return 0;
  case MTLPixelFormatA8Unorm: case MTLPixelFormatR8Unorm: case MTLPixelFormatR8Unorm_sRGB:
  case MTLPixelFormatR8Snorm: case MTLPixelFormatR8Uint: case MTLPixelFormatR8Sint:
    return 1;
  case MTLPixelFormatR16Unorm: case MTLPixelFormatR16Snorm: case MTLPixelFormatR16Uint: case MTLPixelFormatR16Sint:
  case MTLPixelFormatR16Float: case MTLPixelFormatRG8Unorm: case MTLPixelFormatRG8Unorm_sRGB:
  case MTLPixelFormatRG8Snorm: case MTLPixelFormatRG8Uint: case MTLPixelFormatRG8Sint:
  case MTLPixelFormatB5G6R5Unorm: case MTLPixelFormatBGR5A1Unorm: case MTLPixelFormatABGR4Unorm:
    return 2;
  case MTLPixelFormatR32Uint: case MTLPixelFormatR32Sint: case MTLPixelFormatR32Float:
  case MTLPixelFormatRG16Unorm: case MTLPixelFormatRG16Snorm: case MTLPixelFormatRG16Uint: case MTLPixelFormatRG16Sint:
  case MTLPixelFormatRG16Float: case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatRGBA8Unorm_sRGB:
  case MTLPixelFormatRGBA8Snorm: case MTLPixelFormatRGBA8Uint: case MTLPixelFormatRGBA8Sint:
  case MTLPixelFormatBGRA8Unorm: case MTLPixelFormatBGRA8Unorm_sRGB: case MTLPixelFormatRGB10A2Unorm:
  case MTLPixelFormatRGB10A2Uint: case MTLPixelFormatRG11B10Float: case MTLPixelFormatRGB9E5Float:
  case MTLPixelFormatBGR10A2Unorm:
    return 4;
  case MTLPixelFormatRG32Uint: case MTLPixelFormatRG32Sint: case MTLPixelFormatRG32Float:
  case MTLPixelFormatRGBA16Unorm: case MTLPixelFormatRGBA16Snorm: case MTLPixelFormatRGBA16Uint:
  case MTLPixelFormatRGBA16Sint: case MTLPixelFormatRGBA16Float:
    return 8;
  case MTLPixelFormatRGBA32Uint: case MTLPixelFormatRGBA32Sint: case MTLPixelFormatRGBA32Float:
    return 16;
  default:
    return 4;
  }
}

inline bool compute_rt_split_masks(uint32_t apple_family, const d3dmtl_graphics_pso_create *a,
                                   uint8_t *lo_mask, uint8_t *hi_mask) {
  if (apple_family > 7 || !a || a->num_rts < 2) return false;
  if (a->ms || a->gs || a->hs || a->ds || a->num_so_entries) return false;
  if (a->depth_stencil.depth_enable || a->depth_stencil.stencil_enable) return false;
  const uint32_t sc = a->sample_count ? a->sample_count : 1u;
  const uint32_t max_b = std::min<uint32_t>(64u, 128u / sc);
  uint32_t total = 0;
  for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++) total += mtl_color_attachment_bytes(a->rt_format[i]);
  if (total <= max_b) return false;
  uint8_t lo = 0, hi = 0;
  uint32_t acc = 0, hi_acc = 0;
  for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++) {
    uint32_t b = mtl_color_attachment_bytes(a->rt_format[i]);
    if (!b) continue;
    if (acc + b <= max_b && hi == 0) {
      lo |= (uint8_t)(1u << i);
      acc += b;
    } else {
      hi |= (uint8_t)(1u << i);
      hi_acc += b;
    }
  }
  if (!lo || !hi || hi_acc > max_b) return false;
  *lo_mask = lo;
  *hi_mask = hi;
  return true;
}

}
