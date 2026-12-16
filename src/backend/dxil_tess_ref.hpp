#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

constexpr uint32_t kTessRefSpace = 0x7fff0009u;

struct TessRefPlan {
  uint32_t domain = 0;
  uint32_t partitioning = 0;
  uint32_t output_prim = 0;
  uint32_t in_cp = 1;
  uint32_t out_cp = 1;
  float max_tess_factor = 64.0f;
  uint32_t vs_stride_dwords = 4;
  uint32_t cp_stride_dwords = 4;
  uint32_t pc_stride_dwords = 8;
  uint32_t corners_per_prim = 3;
  int pid_row = -1;
  uint32_t gs_instance_count = 1;
  bool pass_through_hs = false;
};

struct TessRefLowered {
  TessRefPlan plan;
  std::vector<uint8_t> vs_cs;
  std::vector<uint8_t> hs_cp_cs;
  std::vector<uint8_t> hs_pc_cs;
  std::vector<uint8_t> ds_vs;
  std::vector<uint8_t> gs_patched;
  bool gs_was_patched = false;
};

bool dxil_tess_lower_pipeline(const void *vs_dxil, size_t vs_size,
                              const void *hs_dxil, size_t hs_size,
                              const void *ds_dxil, size_t ds_size,
                              const void *gs_dxil, size_t gs_size,
                              bool need_pid_for_ps,
                              TessRefLowered *out, std::string &err);

}
