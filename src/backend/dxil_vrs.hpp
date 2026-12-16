#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_has_shading_rate_sig(const void *code, size_t size);
bool dxil_ps_outputs_depth(const void *code, size_t size);
bool dxil_rewrite_stage_shading_rate(const void *code, size_t size, std::vector<uint8_t> *out, int *out_row,
                                     int *out_col, std::string &err);
bool dxil_patch_vrs_ps(const void *code, size_t size, int prim_rate_row, int prim_rate_col, std::vector<uint8_t> *out,
                       int *replaced, std::string &err);

}
