#pragma once
#include "d3d12mtl_abi.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_needs_cmp_sample_lowering(const void *code, size_t size, const d3dmtl_static_sampler *samplers,
                                    size_t num_samplers);
bool dxil_lower_cmp_sample(const void *code, size_t size, const d3dmtl_static_sampler *samplers,
                           size_t num_samplers, std::vector<uint8_t> *out, int *replaced, std::string &err);

}
