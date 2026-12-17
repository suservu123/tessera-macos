#include "pso_batch_promote.hpp"
#include "backend.hpp"
#include <unordered_set>

namespace d3d12mtl::backend {

void pso_promote_stream_batch(const d3dmtl_stream *streams, uint32_t count) {
  if (!streams || !count) return;
  static const bool enabled = [] {
    const char *e = getenv("D3D12MTL_DEFER_PSO_PROMOTE");
    return !e || e[0] != '0';
  }();
  if (!enabled) return;

  d3dmtl_handle seen_inline[32];
  uint32_t seen_n = 0;
  std::unordered_set<d3dmtl_handle> seen_overflow;

  auto promote_once = [&](d3dmtl_handle h) {
    if (!h) return;
    for (uint32_t i = 0; i < seen_n; i++) {
      if (seen_inline[i] == h) return;
    }
    if (seen_n < 32) {
      seen_inline[seen_n++] = h;
    } else {
      if (!seen_overflow.insert(h).second) return;
    }
    auto *p = reinterpret_cast<Pipeline *>((uintptr_t)h);
    if (p && p->async) pso_promote_if_pending(p);
  };

  for (uint32_t i = 0; i < count; i++) {
    const uint8_t *base = reinterpret_cast<const uint8_t *>((uintptr_t)streams[i].data);
    const size_t len = (size_t)streams[i].size;
    if (!base || len < sizeof(d3dmtl_cmd_header)) continue;
    size_t off = 0;
    while (off + sizeof(d3dmtl_cmd_header) <= len) {
      const auto *hdr = reinterpret_cast<const d3dmtl_cmd_header *>(base + off);
      if (hdr->size < sizeof(d3dmtl_cmd_header) || off + hdr->size > len) break;
      if ((hdr->op == D3DMTL_CMD_SET_PSO || hdr->op == D3DMTL_CMD_SET_COMPUTE_PSO) &&
          hdr->size >= sizeof(d3dmtl_cmd_set_pso)) {
        const auto *c = reinterpret_cast<const d3dmtl_cmd_set_pso *>(hdr);
        promote_once(c->pso);
      }
      off += hdr->size;
    }
  }
}

}
