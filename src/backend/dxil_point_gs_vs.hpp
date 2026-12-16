#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_fuse_vs_point_gs(const void *vs_dxil, size_t vs_size,
                           const void *gs_dxil, size_t gs_size,
                           std::vector<uint8_t> *out_vs,
                           uint32_t *out_inst_count,
                           int *out_pid_row,
                           int *out_pid_col,
                           std::string &err);

}
