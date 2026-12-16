#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

struct FloatBlendEmul {
  uint8_t mode = 0;
  uint8_t src = 0, dst = 0, op = 0;
  uint8_t src_a = 0, dst_a = 0, op_a = 0;
  uint8_t write_mask = 0xf;
};

bool dxil_emulate_float_zero_sub(const void *code, size_t size, const FloatBlendEmul *rts,
                                 std::vector<uint8_t> *out, int *replaced, std::string &err);

}
