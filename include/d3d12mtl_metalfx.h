#pragma once
#include <stdint.h>

#define D3DMTL_METALFX_GUID_INIT {0x6d4e2f91, 0x3b7a, 0x4c55, {0x9e, 0x1d, 0x0a, 0x8f, 0x3c, 0x2b, 0x7d, 0x10}}

#define D3DMTL_METALFX_PROBE_INIT {0x6d4e2f92, 0x3b7a, 0x4c55, {0x9e, 0x1d, 0x0a, 0x8f, 0x3c, 0x2b, 0x7d, 0x10}}
#define D3DMTL_METALFX_PROBE_OK ((long)0x00000042)

#define D3DMTL_METALFX_VERSION 1
#define D3DMTL_METALFX_VERSION_2 2
struct ID3D12Resource;
struct d3dmtl_metalfx_params {
  uint32_t version;
  uint32_t flags;
  struct ID3D12Resource *color, *depth, *motion, *exposure, *reactive, *output;
  uint32_t render_w, render_h;
  uint32_t out_w, out_h;
  float jitter_x, jitter_y;
  float mv_scale_x, mv_scale_y;
  float pre_exposure;

  uint32_t color_off_x, color_off_y;
  uint32_t depth_off_x, depth_off_y;
  uint32_t mv_off_x, mv_off_y;
  uint32_t reactive_off_x, reactive_off_y;
  uint32_t out_off_x, out_off_y;
};
#define D3DMTL_METALFX_PARAMS_V1_SIZE __builtin_offsetof(struct d3dmtl_metalfx_params, color_off_x)

#define D3DMTL_METALFX_FG_GUID_INIT {0x6d4e2f93, 0x3b7a, 0x4c55, {0x9e, 0x1d, 0x0a, 0x8f, 0x3c, 0x2b, 0x7d, 0x10}}
struct d3dmtl_metalfx_fg_params {
  uint32_t version;
  uint32_t flags;
  struct ID3D12Resource *depth, *motion, *hudless;
  uint32_t render_w, render_h;
  float jitter_x, jitter_y, mv_scale_x, mv_scale_y;
  float frame_time_ms, near_plane, far_plane, fov_y;
  float clip_to_prev[16];
};

#define D3DMTL_METALFX_DENOISE_GUID_INIT {0x6d4e2f95, 0x3b7a, 0x4c55, {0x9e, 0x1d, 0x0a, 0x8f, 0x3c, 0x2b, 0x7d, 0x10}}
struct d3dmtl_metalfx_denoise_params {
  uint32_t version;
  uint32_t flags;
  struct ID3D12Resource *color, *depth, *motion, *diffuse_albedo, *specular_albedo, *normal, *roughness, *exposure,
      *reactive, *output;
  uint32_t render_w, render_h, out_w, out_h;
  float jitter_x, jitter_y, mv_scale_x, mv_scale_y, pre_exposure;
  float world_to_view[16], view_to_clip[16];

  struct ID3D12Resource *specular_hit_distance, *denoise_strength_mask, *transparency_overlay;
};
