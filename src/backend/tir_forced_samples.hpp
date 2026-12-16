#pragma once

#include "backend.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace d3d12mtl::backend {

struct TirState {
  uint32_t forced_samples = 4u;
  bool is_mesh = false;
  bool sample_freq_twopass = false;
  id<MTLRenderPipelineState> cov_pso = nil;
  id<MTLRenderPipelineState> eval_pso = nil;
  Pipeline::SidecarLayout eval_sc_layout{};
};

bool dxil_ps_uses_coverage_input(const void *code, size_t size);
bool dxil_ps_uses_sample_index(const void *code, size_t size);

std::shared_ptr<TirState> tir_make_msaa8_sample_twopass();

std::shared_ptr<TirState> tir_build_state(
    Device *d, RootSignature *rs, uint32_t forced_samples,
    MTL4RenderPipelineDescriptor *base_rpd,
    MTL4MeshRenderPipelineDescriptor *base_mpd,
    const void *ps_code, size_t ps_size,
    uint8_t ps_int_rt, const uint8_t ps_rt_kinds[8],
    const d3dmtl_graphics_pso_create *a,
    std::string &error, bool allow_no_cov = false);

id<MTLBuffer> tir_ensure_cov_buffer(Device *d, uint32_t width, uint32_t height);

}
