#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_uses_clip_distance(const void *code, size_t size);
bool dxil_uses_cull_primitive(const void *code, size_t size);

bool dxil_gs_cull_prim(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err);

bool dxil_ms_cull_and_clip(const void *code, size_t size, bool dup_clip, std::vector<uint8_t> *out, int *replaced,
                           std::string &err);

bool dxil_vs_dup_clip(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err);

bool dxil_ps_cull_and_clip(const void *code, size_t size, bool rename_cull, bool rename_clip, int pid_row,
                           std::vector<uint8_t> *out, int *replaced, std::string &err);

bool dxil_vs_synth_cull_gs(const void *vs_code, size_t vs_size, uint32_t topology_class, bool ps_reads_cull,
                           bool ps_reads_prim_id, std::vector<uint8_t> *out_vs, std::vector<uint8_t> *out_gs,
                           int *out_pid_row, std::string &err, bool *out_has_flat = nullptr, bool ps_reads_clip = false);

bool dxil_rename_stage_io_clip_cull(const void *code, size_t size, bool is_output,
                                    std::vector<uint8_t> *out, int *replaced, std::string &err);

bool dxil_gs_scalarize_clip_out(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced,
                                std::string &err);

}
