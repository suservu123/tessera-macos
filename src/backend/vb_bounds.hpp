#pragma once
#include "backend.hpp"
#include <cstdint>
#include <vector>

namespace d3d12mtl::backend {

class VbBoundsCache {
public:
  void clear() { entries_.clear(); }

  bool needs_vb(Device *d, const d3dmtl_vertex_buffer &vb, uint64_t work_stamp) const;
  bool needs_ib(Device *d, uint64_t va, uint32_t size, uint64_t work_stamp) const;

  void prepare_vb(Device *d, id<MTL4ComputeCommandEncoder> enc, const d3dmtl_vertex_buffer &vb, uint64_t work_stamp);
  void prepare_ib(Device *d, id<MTL4ComputeCommandEncoder> enc, uint64_t va, uint32_t size, uint64_t work_stamp);

  uint64_t lookup_vb(uint64_t va, uint32_t size, uint64_t work_stamp) const;
  uint64_t lookup_ib(uint64_t va, uint32_t size, uint64_t work_stamp, uint32_t *out_len) const;

private:
  struct Entry {
    uint64_t src_va = 0;
    uint32_t size = 0;
    uint64_t stamp = 0;
    bool is_ib = false;
    uint64_t dst_va = 0;
    uint32_t alloc_len = 0;
  };
  std::vector<Entry> entries_;
};

}
