#pragma once

#include "backend.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>

namespace d3d12mtl::backend {

struct ViewportReachState;

struct ViewportReachParams {
  float sx = 1.0f;
  float bx = 0.0f;
  float sy = 1.0f;
  float by = 0.0f;
  double mtl_x = 0.0;
  double mtl_y = 0.0;
  double mtl_w = 0.0;
  double mtl_h = 0.0;
  uint64_t key = 0;
};

std::shared_ptr<ViewportReachState> viewport_reach_make_state(
    MTL4RenderPipelineDescriptor *rpd, RootSignature *rs,
    const void *vs_src, size_t vs_size, uint32_t topo_class);

bool viewport_reach_compute(Pipeline *p, const d3dmtl_cmd_set_viewports &vps,
                            uint32_t rt_w, uint32_t rt_h, ViewportReachParams *out);

id<MTLRenderPipelineState> viewport_reach_get_or_compile_pso(
    Device *d, Pipeline *p, const ViewportReachParams &params);

}
