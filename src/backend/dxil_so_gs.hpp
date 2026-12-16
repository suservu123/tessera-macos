#pragma once

#include "../../include/d3d12mtl_abi.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

constexpr uint32_t kSoGsMaxCopies = 64u;

struct SoGsCopyEntry {
  uint8_t stream;
  uint8_t slot;
  uint16_t dst_byte_off;
  uint16_t stage_word;
  uint16_t pad;
};

struct SoGsPlan {
  uint32_t max_verts = 1;
  uint32_t gs_inst_count = 1;
  uint32_t out_vpp = 1;
  uint32_t stage_words = 0;
  uint32_t slot_strides[D3DMTL_MAX_SO_SLOTS] = {};
  uint32_t slot_stream[D3DMTL_MAX_SO_SLOTS] = {};
  uint32_t slot_active_mask = 0;
  std::vector<SoGsCopyEntry> copies;
};

bool dxil_vs_forward_instance_id(const void *code, size_t size, std::vector<uint8_t> *out,
                                 int *out_row, std::string &err, bool fwd_vid = false);

bool dxil_so_gs_rewrite(const void *code, size_t size, const d3dmtl_so_entry *entries, uint32_t num_entries,
                        const uint32_t strides[D3DMTL_MAX_SO_SLOTS], uint32_t rasterized_stream,
                        int vs_iid_row, SoGsPlan *out_plan, std::vector<uint8_t> *out, std::string &err,
                        uint32_t list_pid_vpp = 0);

}
