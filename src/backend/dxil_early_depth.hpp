#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_strip_early_depth_output(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced,
                                   std::string &err);
bool dxil_has_force_early_depth(const void *code, size_t size);

}
