#pragma once

#include "backend.hpp"
#include "dxil_tess_ref.hpp"
#include <cstdint>
#include <functional>
#include <memory>

namespace d3d12mtl::backend {

struct TessRefRootLayout {
  uint32_t orig_size = 0;
  uint32_t total_size = 0;
  uint32_t static_offset = UINT32_MAX;
  uint64_t static_va = 0;
  uint32_t cb_offset = UINT32_MAX;
  uint32_t srv_offset[3] = {UINT32_MAX, UINT32_MAX, UINT32_MAX};
  uint32_t uav_offset[2] = {UINT32_MAX, UINT32_MAX};
};

struct TessRefState {
  TessRefPlan plan;
  id<MTLComputePipelineState> vs_pso = nil;
  id<MTLComputePipelineState> hs_cp_pso = nil;
  id<MTLComputePipelineState> hs_pc_pso = nil;
  TessRefRootLayout cs_layout;
  TessRefRootLayout ds_layout;
};

struct TessRefPrepassOut {
  uint64_t emit_verts_va = 0;
  uint64_t hs_cp_va = 0;
  uint64_t hs_pc_va = 0;
  uint64_t draw_args_va = 0;
  uint64_t gs_grid_va = 0;
  uint64_t ds_root_va = 0;
  const uint8_t *ds_root_cpu = nullptr;
  uint32_t max_verts = 0;
  uint32_t max_prims = 0;
};

void tess_ref_device_cleanup(Device *d);
id<MTLComputePipelineState> tess_ref_cs_cache_get(Device *d, uint64_t rs_tag, const void *dxil, size_t size);
void tess_ref_cs_cache_put(Device *d, uint64_t rs_tag, const void *dxil, size_t size, id<MTLComputePipelineState> pso);

using TessRefAllocFn = std::function<uint64_t(size_t size, size_t align, void **cpu)>;

bool tess_ref_encode_prepass(Device *d,
                             id<MTL4ComputeCommandEncoder> enc,
                             id<MTL4ArgumentTable> aux_args,
                             id<MTLBuffer> zero_vb,
                             const TessRefAllocFn &alloc,
                             const TessRefState &st,
                             const void *user_root_cpu,
                             size_t user_root_size,
                             uint64_t override_root_va,
                             uint64_t res_heap_va,
                             uint64_t smp_heap_va,
                             bool indexed,
                             bool indirect,
                             uint32_t count,
                             uint32_t instances,
                             uint32_t base_patch,
                             uint32_t chunk_patches,
                             uint32_t start_vertex,
                             int32_t base_vertex,
                             uint32_t start_instance,
                             uint64_t ib_va,
                             uint32_t ib_size,
                             uint32_t ib_stride,
                             uint64_t indirect_args_va,
                             uint32_t gs_vertex_stride,
                             uint64_t pred_va,
                             uint32_t pred_op,
                             TessRefPrepassOut *out);

}
