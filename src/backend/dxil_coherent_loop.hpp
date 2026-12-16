#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_may_have_coherent_uav(const void *code, size_t size);
bool dxil_patch_coherent_loop(const void *code, size_t size, std::vector<uint8_t> *out,
                              bool *out_has_gc_loop, bool *out_needs_sidecar,
                              bool *out_modified, std::string &err);

}
