#pragma once

#include "backend.hpp"
#include <cstring>
#include <mutex>
#include <vector>

namespace d3d12mtl::backend {

struct TboRebuild {
  std::mutex lock;
  bool is_compute = false;
  d3dmtl_handle device = 0;
  d3dmtl_handle rootsig = 0;
  std::vector<uint8_t> cs;
  d3dmtl_graphics_pso_create gfx = {};
  std::vector<uint8_t> vs, ps, gs, hs, ds, as_bc, ms_bc;
  std::vector<d3dmtl_input_element> elems;
  std::vector<d3dmtl_so_entry> so;
};

static inline bool is_dxbc_sm5_blob(const void *p, size_t s) {
  const auto *b = static_cast<const uint8_t *>(p);
  if (!b || s < 32 || memcmp(b, "DXBC", 4) != 0) return false;
  uint32_t parts = 0;
  memcpy(&parts, b + 28, 4);
  for (uint32_t i = 0; i < parts && 32 + 4ull * (i + 1) <= s; i++) {
    uint32_t off = 0;
    memcpy(&off, b + 32 + 4 * i, 4);
    if (off + 8ull <= s && (memcmp(b + off, "SHEX", 4) == 0 || memcmp(b + off, "SHDR", 4) == 0)) return true;
  }
  return false;
}

static inline bool maybe_uses_typed(const void *p, size_t s) {
  return p && s && (dxil_uses_typed_buffers(p, s) || is_dxbc_sm5_blob(p, s));
}

static inline bool any_stage_uses_typed(const d3dmtl_graphics_pso_create *a) {
  auto chk = [](uint64_t p, uint64_t s) { return maybe_uses_typed((const void *)(uintptr_t)p, s); };
  return chk(a->vs, a->vs_size) || chk(a->ps, a->ps_size) || chk(a->gs, a->gs_size) ||
         chk(a->hs, a->hs_size) || chk(a->ds, a->ds_size) || chk(a->as, a->as_size) || chk(a->ms, a->ms_size);
}

static inline void attach_tbo_compute(Device *d, Pipeline *P, const d3dmtl_compute_pso_create *a, bool compiled_with_tbo) {
  if (!typed_offset_fix() || !d || compiled_with_tbo) return;
  if (!a->cs || !a->cs_size || !maybe_uses_typed((const void *)(uintptr_t)a->cs, a->cs_size)) return;
  auto r = std::make_shared<TboRebuild>();
  r->is_compute = true;
  r->device = a->device;
  r->rootsig = a->rootsig;
  const auto *b = (const uint8_t *)(uintptr_t)a->cs;
  r->cs.assign(b, b + a->cs_size);
  P->tbo_rebuild = std::move(r);
}

static inline void attach_tbo_graphics(Device *d, Pipeline *P, const d3dmtl_graphics_pso_create *a, bool compiled_with_tbo) {
  if (!typed_offset_fix() || !d || compiled_with_tbo) return;
  if (!any_stage_uses_typed(a)) return;
  auto r = std::make_shared<TboRebuild>();
  r->is_compute = false;
  r->gfx = *a;
  auto cp = [](uint64_t p, uint64_t s, std::vector<uint8_t> &dst) {
    if (p && s) dst.assign((const uint8_t *)(uintptr_t)p, (const uint8_t *)(uintptr_t)p + s);
  };
  cp(a->vs, a->vs_size, r->vs);
  cp(a->ps, a->ps_size, r->ps);
  cp(a->gs, a->gs_size, r->gs);
  cp(a->hs, a->hs_size, r->hs);
  cp(a->ds, a->ds_size, r->ds);
  cp(a->as, a->as_size, r->as_bc);
  cp(a->ms, a->ms_size, r->ms_bc);
  if (a->elements && a->num_elements) {
    const auto *el = (const d3dmtl_input_element *)(uintptr_t)a->elements;
    r->elems.assign(el, el + a->num_elements);
  }
  if (a->so_entries && a->num_so_entries) {
    const auto *se = (const d3dmtl_so_entry *)(uintptr_t)a->so_entries;
    r->so.assign(se, se + a->num_so_entries);
  }
  P->tbo_rebuild = std::move(r);
}

}
