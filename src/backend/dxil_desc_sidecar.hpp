#pragma once

#include "../../include/d3d12mtl_sidecar.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

struct SidecarTableMap {
  uint32_t res_class = 0;
  uint32_t space = 0;
  uint32_t base_reg = 0;
  uint32_t num_descs = 0;
  uint32_t root_param = 0;
  uint32_t table_offset = 0;
};

struct SidecarStaticSamplerMap {
  uint32_t space = 0;
  uint32_t reg = 0;
  uint32_t index = 0;
  uint32_t visibility = 0;
  uint32_t flags = 0;
};

struct SidecarPatchInput {
  const std::vector<SidecarTableMap> *tables = nullptr;
  const std::vector<SidecarStaticSamplerMap> *static_samplers = nullptr;
  uint32_t hw_max_msaa = 4;
};

bool dxil_needs_desc_sidecar(const void *code, size_t size);

bool dxil_patch_desc_sidecar(const void *code, size_t size, const SidecarPatchInput &in,
                             std::vector<uint8_t> *out, int *replaced, std::string &err);

}
