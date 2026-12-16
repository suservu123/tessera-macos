#pragma once

#import <Metal/Metal.h>
#include <cstdint>

namespace d3d12mtl::backend {

struct Device;

struct IaStripExpandParams {
  uint64_t ib_va;
  uint64_t out_ib_va;
  uint64_t in_args_va;
  uint64_t out_args_va;
  uint64_t out_grid_va;
  uint32_t ib_size;
  uint32_t isize;
  uint32_t prim;
  uint32_t cut_mode;
  uint32_t indexed;
  uint32_t indirect;
  uint32_t in_count;
  uint32_t instances;
  uint32_t start_loc;
  int32_t base_vertex;
  uint32_t start_instance;
  uint32_t obj_stride;
  uint32_t max_out_indices;
  uint32_t strip_adj;
};

bool ia_gs_needs_strip_expand(uint32_t prim, bool indexed, uint32_t ib_strip_cut, bool strip_adj);
uint32_t ia_expanded_list_prim(uint32_t prim, bool strip_adj);
uint32_t ia_expanded_max_indices(uint32_t prim, uint32_t in_count, bool strip_adj);
id<MTLComputePipelineState> get_ia_strip_expand_pso(Device *d);

}
