#pragma once

#include "backend.hpp"
#include <cstdint>
#include <mutex>
#include <vector>

namespace d3d12mtl::backend {

struct VrsLazyState {
  std::mutex lock;
  bool attempted = false;
  bool is_mesh_pipe = false;
  bool also_vpd = false;
  bool ps_a2c = false;
  uint32_t eff_sample_mask = ~0u;
  uint32_t rt_sc = 1;
  uint8_t rt_kinds[8] = {};
  uint8_t ps_int_rt = 0;
  int prim_row = -1;
  int prim_col = -1;
  RootSignature *rs = nullptr;
  std::vector<uint8_t> ps_src;
  MTL4RenderPipelineDescriptor *rpd = nil;
  MTL4MeshRenderPipelineDescriptor *mpd = nil;
  id<MTLRenderPipelineState> pso = nil;
  Pipeline::SidecarLayout sc_layout;
};

void vrs_device_cleanup(Device *d);
bool vrs_prepare_image_buffer(Device *d, id<MTL4ComputeCommandEncoder> enc, id<MTLTexture> tex,
                              uint32_t w, uint32_t h, uint64_t *out_va, uint32_t *out_row_bytes);
id<MTLRenderPipelineState> vrs_get_or_compile_pso(Device *d, Pipeline *P);

}
