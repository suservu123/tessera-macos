#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

struct ConservativeConfig {
  bool ccw = false;
  bool depth_clip = true;
  uint32_t cull_mode = 0;
  bool need_inner = false;
  uint64_t persp_row_mask = 0;
  uint64_t nopersp_row_mask = 0;
};

void dxil_ps_analyze_conservative(
    const void *ps_code, size_t ps_size,
    bool *out_need_inner, uint64_t *out_persp_rows, uint64_t *out_nopersp_rows);

bool dxil_vs_synth_conservative_gs(
    const void *stage_code, size_t stage_size, const ConservativeConfig &cfg,
    std::vector<uint8_t> *out_stage, std::vector<uint8_t> *out_gs,
    int *out_denom_row, int *out_inner_row, std::string &err);

bool dxil_gs_rewrite_conservative(
    const void *gs_code, size_t gs_size, const ConservativeConfig &cfg,
    std::vector<uint8_t> *out_gs,
    int *out_denom_row, int *out_inner_row, std::string &err);

bool dxil_ms_rewrite_conservative(
    const void *ms_code, size_t ms_size, const ConservativeConfig &cfg,
    std::vector<uint8_t> *out_ms,
    int *out_denom_row, int *out_inner_row, std::string &err);

bool dxil_ps_patch_conservative(
    const void *ps_code, size_t ps_size, int denom_row, int inner_row, bool depth_clip,
    bool clamp_depth, std::vector<uint8_t> *out_ps, std::string &err);

}
