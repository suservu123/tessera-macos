#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool bytecode_mentions_prim_id(const void *code, size_t size);
bool dxil_patch_ds_emit_patch_id(const void *code, size_t size, std::vector<uint8_t> *out, std::string &err);
bool dxil_patch_ps_read_patch_id(const void *code, size_t size, std::vector<uint8_t> *out, std::string &err);
bool dxil_patch_gs_emit_prim_id_attr(const void *code, size_t size, std::vector<uint8_t> *out, int *out_row, int *out_col, std::string &err);
bool dxil_patch_ps_read_gs_prim_id_attr(const void *code, size_t size, int pid_row, int pid_col, std::vector<uint8_t> *out, std::string &err);

}
