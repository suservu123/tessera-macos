#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_needs_a64_full(const void *code, size_t size);
bool dxil_emulate_i64_atomics_full(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced,
                                   bool *needs_lock_buf, std::string &err);

}
