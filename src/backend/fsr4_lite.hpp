#pragma once
#include <Metal/Metal.h>
#include <cstdint>

namespace d3d12mtl::backend {

struct Device;

struct Fsr4LiteFrame {
  uint64_t owner = 0;
  id<MTLTexture> color = nil;
  id<MTLTexture> depth = nil;
  id<MTLTexture> motion = nil;
  id<MTLTexture> output = nil;
  id<MTLTexture> exposure = nil;
  uint32_t in_w = 0, in_h = 0;
  uint32_t out_w = 0, out_h = 0;
  uint32_t max_in_w = 0, max_in_h = 0;
  uint32_t col_ox = 0, col_oy = 0;
  uint32_t dep_ox = 0, dep_oy = 0;
  uint32_t mv_ox = 0, mv_oy = 0;
  uint32_t out_ox = 0, out_oy = 0;
  float jitter_x = 0.0f, jitter_y = 0.0f;
  float mv_scale_x = 0.0f, mv_scale_y = 0.0f;
  float pre_exposure = 1.0f;
  bool reset = false;
  bool depth_reversed = false;
  bool jittered_mv = false;
  bool output_res_mv = false;
  bool auto_exposure = false;
};

bool fsr4_lite_is_m5_plus(id<MTLDevice> dev);
bool fsr4_lite_requested();
bool fsr4_lite_available(id<MTLDevice> dev = nil);
uint32_t fsr4_lite_hud_tier();
bool fsr4_lite_encode(Device *d, id<MTL4CommandBuffer> cb, id<MTLFence> fence, const Fsr4LiteFrame &f);
void fsr4_lite_invalidate_owner(Device *d, uint64_t owner);

}
