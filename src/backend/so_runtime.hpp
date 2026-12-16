#pragma once

#include "dxil_so_gs.hpp"
#include <cstdint>
#ifdef __OBJC__
#import <Metal/Metal.h>
#endif

namespace d3d12mtl::backend {

struct Device;

struct SoVsPrepParams {
  uint64_t ib_va;
  uint64_t out_vid_va;
  uint64_t in_args_va;
  uint64_t out_draw_args_va;
  uint64_t out_cb_va;
  uint64_t filled_va[4];
  uint64_t stats_va;
  uint64_t pred_va;
  uint64_t count_va;
  uint32_t slot_size[4];
  uint32_t slot_stride[4];
  uint32_t slot_active[4];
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
  uint32_t max_out;
  uint32_t no_raster;
  uint32_t force_expand;
  uint32_t out_meta_va_lo;
  uint32_t out_meta_va_hi;
  uint32_t pred_op;
  uint32_t cmd_idx;
};

struct SoExpandVbParams {
  uint64_t src_vb_va;
  uint64_t dst_vb_va;
  uint64_t vid_va;
  uint64_t meta_va;
  uint32_t src_size;
  uint32_t stride;
  uint32_t max_out;
  uint32_t pad;
};

struct SoGsPrepParams {
  uint64_t in_args_va;
  uint64_t out_cb_va;
  uint64_t out_state_va;
  uint64_t pred_va;
  uint32_t prim;
  uint32_t indirect;
  uint32_t in_count;
  uint32_t instances;
  uint32_t gs_inst_count;
  uint32_t max_verts;
  uint32_t max_inv;
  uint32_t pred_op;
};

struct SoGsCompactState {
  uint32_t total_inv;
  uint32_t pad0;
  uint32_t pad1;
  uint32_t pad2;
  uint64_t stream_written[4];
  uint64_t slot_base[4];
};

struct SoGsCompactParams {
  uint64_t stage_va;
  uint64_t counts_va;
  uint64_t inv_prims_va;
  uint64_t inv_base_va;
  uint64_t state_va;
  uint64_t slot_va[4];
  uint64_t filled_va[4];
  uint64_t stats_va[4];
  uint64_t pstat_gs_va;
  uint32_t slot_size[4];
  uint32_t slot_stride[4];
  uint32_t slot_stream[4];
  uint32_t slot_active[4];
  uint32_t max_verts;
  uint32_t stage_words;
  uint32_t out_vpp;
  uint32_t max_inv;
  uint32_t num_copies;
  uint32_t pad0;
  uint32_t copies[kSoGsMaxCopies * 2u];
};

struct PstatPatchGsParams {
  uint64_t src_va;
  uint64_t dst_va;
  uint32_t count;
  uint32_t dst_stride;
};

uint32_t so_vs_vpp(uint32_t prim);
uint32_t so_vs_expanded_list_prim(uint32_t prim);
uint32_t so_vs_max_out_verts(uint32_t prim, uint32_t in_count);
bool so_vs_needs_vid_map(uint32_t prim, bool indexed);
uint32_t so_gs_in_prims(uint32_t prim, uint32_t count);

#ifdef __OBJC__
id<MTLComputePipelineState> get_so_vs_prep_pso(Device *d);
id<MTLComputePipelineState> get_so_expand_vb_pso(Device *d);
id<MTLComputePipelineState> get_so_gs_prep_pso(Device *d);
id<MTLComputePipelineState> get_so_gs_count_pso(Device *d);
id<MTLComputePipelineState> get_so_gs_prefix_pso(Device *d);
id<MTLComputePipelineState> get_so_gs_scatter_pso(Device *d);
id<MTLComputePipelineState> get_pstat_patch_gs_pso(Device *d);
#endif

}
