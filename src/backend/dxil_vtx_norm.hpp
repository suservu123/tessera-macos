#pragma once
#include "d3d12mtl_abi.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

struct VtxNormSpec {
  std::string semantic;
  uint32_t semantic_index = 0;
  uint8_t kind = 0;
  uint8_t comps = 0;
  bool bgra = false;
};

uint32_t vtx_norm_unorm_mtl_format(uint32_t mtl_vfmt, uint32_t dxgi_fmt, uint8_t *out_kind, uint8_t *out_comps,
                                   bool *out_bgra);

bool dxil_emulate_vtx_norm(const void *code, size_t size, const std::vector<VtxNormSpec> &specs,
                           std::vector<uint8_t> *out, int *replaced, std::string &err);

}
