#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_ps_has_uav_writes(const void *code, size_t size);

bool dxil_ps_msaa_gate_uav_writes(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced,
                                  std::string &err);

}
