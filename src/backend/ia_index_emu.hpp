#pragma once
#include <cstdint>
#include <algorithm>

namespace d3d12mtl::backend {

enum : uint32_t {
  kIaPrimLineListAdj = 5,
  kIaPrimLineStripAdj = 6,
  kIaPrimTriListAdj = 7,
  kIaPrimTriStripAdj = 8,
};

struct IaIndexRewriteParams {
  uint64_t src_va;
  uint64_t dst_va;
  uint32_t ib_size;
  uint32_t isize;
  uint32_t start_index;
  uint32_t in_count;
  uint32_t out_count;
  uint32_t mode;
  uint32_t indexed;
  uint32_t _pad;
};

inline bool ia_is_adjacency(uint32_t prim) {
  return prim >= kIaPrimLineListAdj && prim <= kIaPrimTriStripAdj;
}

inline uint32_t ia_metal_primitive(uint32_t prim) {
  if (prim >= 33u && prim <= 64u) return 0;
  switch (prim) {
  case kIaPrimLineListAdj: return 1;
  case kIaPrimLineStripAdj: return 2;
  case kIaPrimTriListAdj: return 3;
  case kIaPrimTriStripAdj: return 4;
  default: return prim;
  }
}

inline uint32_t ia_adj_out_count(uint32_t prim, uint32_t in_count) {
  switch (prim) {
  case kIaPrimLineListAdj: return (in_count / 4u) * 2u;
  case kIaPrimLineStripAdj: return in_count >= 4u ? in_count - 2u : 0u;
  case kIaPrimTriListAdj: return (in_count / 6u) * 3u;
  case kIaPrimTriStripAdj: return in_count >= 6u ? (in_count / 2u) : 0u;
  default: return in_count;
  }
}

inline bool ia_indexed_needs_rewrite(uint32_t prim, uint64_t ib_va, uint32_t ib_size, uint32_t isize,
                                     uint32_t start_index, uint32_t index_count) {
  if (ia_is_adjacency(prim)) return true;
  if (!ib_va || !index_count) return false;
  if (start_index > 0x3fffffffu) return true;
  const uint64_t end_bytes = ((uint64_t)start_index + (uint64_t)index_count) * (uint64_t)isize;
  return end_bytes > (uint64_t)ib_size;
}

}
