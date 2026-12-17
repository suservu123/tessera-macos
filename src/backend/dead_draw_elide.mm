#include "dead_draw_elide.hpp"
#include "backend.hpp"
#include <cstdlib>
#include <vector>

namespace d3d12mtl::backend {

static bool dead_draw_elide_enabled() {
  static const bool on = [] {
    const char *e = getenv("D3D12MTL_DEAD_DRAW_ELIDE");
    return !e || e[0] != '0';
  }();
  return on;
}

void dead_draw_elide_streams(const d3dmtl_stream *streams, uint32_t count) {
  if (!dead_draw_elide_enabled() || !streams || !count) return;

  for (uint32_t i = 0; i < count; i++) {
    uint8_t *base = reinterpret_cast<uint8_t *>((uintptr_t)streams[i].data);
    const size_t len = (size_t)streams[i].size;
    if (!base || len < sizeof(d3dmtl_cmd_header)) continue;

    uint32_t rtv_count = 0;
    d3dmtl_handle rtv0 = 0;
    d3dmtl_handle dsv = 0;
    bool dsv_has_stencil = false;
    bool cur_pso_safe = false;
    bool query_active = false;
    bool so_active = false;
    std::vector<size_t> pending_draws;

    size_t off = 0;
    while (off + sizeof(d3dmtl_cmd_header) <= len) {
      auto *hdr = reinterpret_cast<d3dmtl_cmd_header *>(base + off);
      if (hdr->size < sizeof(d3dmtl_cmd_header) || off + hdr->size > len) break;

      switch (hdr->op) {
        case D3DMTL_CMD_SET_RENDER_TARGETS: {
          pending_draws.clear();
          if (hdr->size >= sizeof(d3dmtl_cmd_set_render_targets)) {
            const auto *c = reinterpret_cast<const d3dmtl_cmd_set_render_targets *>(hdr);
            rtv_count = c->num_rts;
            rtv0 = (c->num_rts >= 1) ? c->rt[0].texture : 0;
            dsv = c->dsv.texture;
            dsv_has_stencil = c->dsv_has_stencil != 0;
          }
          break;
        }
        case D3DMTL_CMD_SET_PSO: {
          if (hdr->size >= sizeof(d3dmtl_cmd_set_pso)) {
            const auto *c = reinterpret_cast<const d3dmtl_cmd_set_pso *>(hdr);
            auto *p = reinterpret_cast<Pipeline *>((uintptr_t)c->pso);
            const bool has_so = p && (p->so_no_raster || p->so_gs_two_pass || p->so_static_va != 0);
            const bool safe = p && !p->writes_uav && !has_so && !p->mesh &&
                              (!p->async || (p->async->ready() && !p->async->ready()->writes_uav && !p->async->ready()->mesh));
            if (!safe) pending_draws.clear();
            cur_pso_safe = safe;
          } else {
            cur_pso_safe = false;
            pending_draws.clear();
          }
          break;
        }
        case D3DMTL_CMD_SET_SO_TARGETS: {
          pending_draws.clear();
          so_active = false;
          if (hdr->size >= sizeof(d3dmtl_cmd_set_so_targets)) {
            const auto *c = reinterpret_cast<const d3dmtl_cmd_set_so_targets *>(hdr);
            for (uint32_t k = 0; k < c->count && k < D3DMTL_MAX_SO_SLOTS; k++)
              if (c->targets[k].va && c->targets[k].size) { so_active = true; break; }
          }
          break;
        }
        case D3DMTL_CMD_QUERY: {
          pending_draws.clear();
          if (hdr->size >= sizeof(d3dmtl_cmd_query)) {
            const auto *c = reinterpret_cast<const d3dmtl_cmd_query *>(hdr);
            query_active = (c->begin != 0);
          }
          break;
        }
        case D3DMTL_CMD_DRAW:
        case D3DMTL_CMD_DRAW_INDEXED: {
          if (cur_pso_safe && !query_active && !so_active &&
              ((rtv_count == 1 && rtv0 != 0 && dsv == 0) || (rtv_count == 0 && dsv != 0))) {
            pending_draws.push_back(off);
          } else {
            pending_draws.clear();
          }
          break;
        }
        case D3DMTL_CMD_CLEAR_RTV: {
          if (!pending_draws.empty() && hdr->size >= sizeof(d3dmtl_cmd_clear_rtv)) {
            const auto *c = reinterpret_cast<const d3dmtl_cmd_clear_rtv *>(hdr);
            if (c->num_rects == 0 && rtv_count == 1 && dsv == 0 && c->texture == rtv0) {
              for (size_t doff : pending_draws)
                reinterpret_cast<d3dmtl_cmd_header *>(base + doff)->op = D3DMTL_CMD_NOP;
            }
          }
          pending_draws.clear();
          break;
        }
        case D3DMTL_CMD_CLEAR_DSV: {
          if (!pending_draws.empty() && hdr->size >= sizeof(d3dmtl_cmd_clear_dsv)) {
            const auto *c = reinterpret_cast<const d3dmtl_cmd_clear_dsv *>(hdr);
            const bool full_depth = (c->flags & D3DMTL_CLEAR_DEPTH) != 0;
            const bool full_stencil = !dsv_has_stencil || (c->flags & D3DMTL_CLEAR_STENCIL) != 0;
            if (c->num_rects == 0 && rtv_count == 0 && c->dsv.texture == dsv && full_depth && full_stencil) {
              for (size_t doff : pending_draws)
                reinterpret_cast<d3dmtl_cmd_header *>(base + doff)->op = D3DMTL_CMD_NOP;
            }
          }
          pending_draws.clear();
          break;
        }
        case D3DMTL_CMD_SET_VIEWPORTS:
        case D3DMTL_CMD_SET_SCISSORS:
        case D3DMTL_CMD_SET_ROOT_ARGS:
        case D3DMTL_CMD_SET_INDEX_BUFFER:
        case D3DMTL_CMD_SET_VERTEX_BUFFERS:
        case D3DMTL_CMD_SET_BLEND_FACTOR:
        case D3DMTL_CMD_SET_STENCIL_REF:
        case D3DMTL_CMD_SET_DEPTH_BOUNDS:
        case D3DMTL_CMD_SET_SHADING_RATE:
        case D3DMTL_CMD_SET_VIEW_INSTANCE_MASK:
        case D3DMTL_CMD_NOP:
          break;
        default:
          pending_draws.clear();
          break;
      }
      off += hdr->size;
    }
  }
}

}
