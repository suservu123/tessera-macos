#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_uses_rt_sample_query(const void *code, size_t size);
bool dxil_emulate_rt_sample_query(const void *code, size_t size, uint32_t sample_count,
                                  std::vector<uint8_t> *out, int *replaced, std::string &err,
                                  uint32_t hw_sample_count = 0, uint32_t msaa_flags = 0,
                                  uint32_t eff_sample_mask = ~0u, bool *out_needs_fbf = nullptr);

}
