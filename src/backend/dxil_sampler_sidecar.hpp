#pragma once

#include "dxil_desc_sidecar.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_needs_sampler_sidecar(const void *code, size_t size);

bool dxil_patch_sampler_sidecar(const void *code, size_t size, const SidecarPatchInput &in,
                                std::vector<uint8_t> *out, int *replaced, std::string &err);

}
