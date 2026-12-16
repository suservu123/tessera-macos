#pragma once

#include <cstdint>
#ifdef __OBJC__
#import <Metal/Metal.h>
#endif

namespace d3d12mtl::backend {

struct Device;

constexpr uint32_t kPstatMaxActive = 16u;

struct PstatAddParams {
  uint64_t targets[kPstatMaxActive];
  uint64_t pred_va;
  uint64_t delta[14];
  uint32_t num_targets;
  uint32_t pred_op;
  uint32_t target_stride;
  uint32_t pad;
};

struct PstatDrawParams {
  uint64_t targets[kPstatMaxActive];
  uint64_t pred_va;
  uint64_t args_va;
  uint64_t count_va;
  uint64_t ib_va;
  uint32_t ib_size;
  uint32_t isize;
  uint32_t prim;
  uint32_t cut_mode;
  uint32_t indexed;
  uint32_t indirect;
  uint32_t max_count;
  uint32_t stride;
  uint32_t action_offset;
  uint32_t has_ib_arg;
  uint32_t ib_offset;
  uint32_t in_count;
  uint32_t instances;
  uint32_t start_loc;
  uint32_t flags;
  uint32_t est_ps_quad;
  uint32_t num_targets;
  uint32_t pred_op;
  uint32_t target_stride;
  uint32_t cs_threads;
};

constexpr uint32_t kPstatFlagHasPs = 1u << 0;
constexpr uint32_t kPstatFlagHasGs = 1u << 1;
constexpr uint32_t kPstatFlagHasHs = 1u << 2;
constexpr uint32_t kPstatFlagHasDs = 1u << 3;
constexpr uint32_t kPstatFlagRasterized = 1u << 4;
constexpr uint32_t kPstatFlagGsSoTwoPass = 1u << 5;
constexpr uint32_t kPstatFlagDispatch = 1u << 6;

struct PstatBatchEntry {
  uint64_t va;
  uint32_t stride;
  uint32_t pad;
  uint64_t delta[14];
};

struct PstatBatchParams {
  uint64_t entries_va;
  uint32_t count;
  uint32_t pad;
};

#ifdef __OBJC__
id<MTLComputePipelineState> get_pstat_add_pso(Device *d);
id<MTLComputePipelineState> get_pstat_batch_add_pso(Device *d);
id<MTLComputePipelineState> get_pstat_draw_pso(Device *d);
#endif

}
