#pragma once

#include "backend.hpp"
#include <memory>

namespace d3d12mtl::backend {

struct DepthBiasEmuState;

struct DepthBiasEmuCB {
  float bias;
  float slope;
  float clamp_val;
  float unit;
  uint32_t mode;
  uint32_t vp_count;
  uint32_t fixed_vp;
  uint32_t pad;
  float vp_z[D3DMTL_MAX_VIEWPORTS][2];
};

std::shared_ptr<DepthBiasEmuState> depth_bias_make_state(MTL4RenderPipelineDescriptor *rpd, uint32_t fixed_vp = 0u);
std::shared_ptr<DepthBiasEmuState> depth_bias_make_mesh_state(MTL4MeshRenderPipelineDescriptor *mpd, uint32_t fixed_vp = 0u);

bool depth_bias_needs_emu(Pipeline *p, id<MTLTexture> dsv_tex, uint32_t depth_clip_mode,
                          const d3dmtl_cmd_set_viewports &vps,
                          float db, float dbs, float dbc, uint32_t *out_mode, float *out_unit);

id<MTLRenderPipelineState> depth_bias_get_or_compile_pso(Device *d, Pipeline *p);

void depth_bias_fill_cb(DepthBiasEmuCB *cb, Pipeline *p, const d3dmtl_cmd_set_viewports &vps,
                        float db, float dbs, float dbc, uint32_t mode, float unit);

}
