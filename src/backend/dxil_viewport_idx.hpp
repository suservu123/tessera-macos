#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

constexpr uint32_t kVpDepthSpace = 0x7FFF0003u;

bool bytecode_mentions_vpi(const void *code, size_t size);
bool bytecode_mentions_depth_out(const void *code, size_t size);
int rewrite_dxil_vpi_producer(std::string &ir);
bool dxil_patch_ps_vpi_and_depth(const void *code, size_t size, bool producer_has_vpi, bool *out_needs_vpd_cb,
                                 std::vector<uint8_t> *out, std::string &err);

}
