#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_needs_null_uav_guard(const void *code, size_t size);
bool dxil_guard_null_heap_uav(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced,
                              std::string &err);

}
