#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_ps_needs_out_cast(const void *code, size_t size, const uint8_t rt_kinds[8], bool dual_source);
bool dxil_patch_psout_cast(const void *code, size_t size, const uint8_t rt_kinds[8],
                           bool dual_source, bool alpha_to_coverage,
                           std::vector<uint8_t> *out, int *replaced, std::string &err);

}
