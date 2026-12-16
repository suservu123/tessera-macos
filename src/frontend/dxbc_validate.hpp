#pragma once
#include "frontend.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace d3d12mtl {

inline constexpr char kRootSigBlobMagic[4] = {'D', '3', 'M', 'R'};
inline constexpr uint64_t kCachedPsoMagic = 0x314f53504c4d5844ull;

struct RootSigBlobHeader {
  char magic[4];
  uint32_t version;
  uint32_t num_params;
  uint32_t flags;
  uint32_t num_static_samplers;
  uint32_t num_ranges;
};

struct ParsedRootSignature {
  uint32_t flags = 0;
  std::vector<d3dmtl_root_param> params;
  std::vector<d3dmtl_descriptor_range> ranges;
  std::vector<d3dmtl_static_sampler> samplers;
};

bool parse_d3mr(const std::vector<uint8_t> &blob, ParsedRootSignature &out);
size_t dxbc_effective_size(const void *ptr, size_t max_size);
uint32_t dxbc_cs_thread_count(const void *ptr, size_t size);
const uint8_t *find_rts0(const uint8_t *blob, size_t max_size, size_t *chunk_size);
std::array<uint8_t, 16> compute_dxbc_retail_hash(const uint8_t *container, size_t size);
bool validate_dxbc_container(const void *ptr, size_t max_size, bool allow_preview);
bool validate_shader_container(const D3D12_SHADER_BYTECODE &bc, bool required, bool allow_preview);
bool parse_rts0(const uint8_t *d, size_t n, ParsedRootSignature &out);
bool same_parsed_rs(const ParsedRootSignature &a, const ParsedRootSignature &b);
uint8_t ps_declared_rt_mask(const D3D12_SHADER_BYTECODE &bc);
int shader_bytecode_stage(const D3D12_SHADER_BYTECODE &bc);

}
