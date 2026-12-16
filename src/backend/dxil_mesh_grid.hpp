#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

constexpr uint32_t kMeshGridSpace = 0x7FFF0005u;

bool dxil_patch_mesh_grid(const void *code, size_t size, bool add_group_offset,
                          std::vector<uint8_t> *out, bool *out_uses_grid_cb, int *replaced, std::string &err);

}
