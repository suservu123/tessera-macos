#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

struct RasterLineConfig {
  bool is_wireframe = false;
  bool is_quad = false;
  bool ccw = false;
  bool depth_clip = true;
  uint32_t cull_mode = 0;
  uint64_t nopersp_row_mask = 0;
};

uint64_t dxil_ps_nopersp_rows(const void *ps_code, size_t ps_size);

bool dxil_vs_synth_raster_line_gs(
    const void *vs_code, size_t vs_size, const RasterLineConfig &cfg,
    std::vector<uint8_t> *out_vs, std::vector<uint8_t> *out_gs,
    int *out_ab_row, int *out_zw_row, int *out_bi_row,
    std::string &err);

bool dxil_ps_patch_raster_line(
    const void *ps_code, size_t ps_size, int ab_row, int zw_row, int bi_row,
    std::vector<uint8_t> *out_ps, std::string &err);

}
