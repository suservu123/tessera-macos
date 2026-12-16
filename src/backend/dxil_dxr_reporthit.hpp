#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_patch_dxr_reporthit(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced,
                              std::string &err);

}
