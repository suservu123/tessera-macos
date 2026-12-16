#include "rootsig_cover.hpp"
#include "dxbc_validate.hpp"

#include <cstring>
#include <vector>

namespace d3d12mtl {

namespace {

struct ShaderBind {
  uint32_t cls;
  uint32_t space;
  uint32_t lo;
  uint32_t hi;
};

bool vis_matches(uint32_t param_vis, uint32_t stage_vis) {
  if (param_vis == D3D12_SHADER_VISIBILITY_ALL) return true;
  if (stage_vis == D3D12_SHADER_VISIBILITY_ALL) return false;
  return param_vis == stage_vis;
}

void collect_psv0_binds(const uint8_t *q, size_t psize, std::vector<ShaderBind> &out) {
  const uint8_t *end = q + psize;
  if (q + 4 > end) return;
  uint32_t info = 0;
  memcpy(&info, q, 4);
  if ((size_t)4 + info > psize) return;
  q += 4 + info;
  if (q + 4 > end) return;
  uint32_t count = 0;
  memcpy(&count, q, 4);
  q += 4;
  if (!count || q + 4 > end) return;
  uint32_t esize = 0;
  memcpy(&esize, q, 4);
  q += 4;
  if (esize < 16) return;
  for (uint32_t k = 0; k < count && q + esize <= end; k++, q += esize) {
    uint32_t rtype = 0, space = 0, lo = 0, hi = 0;
    memcpy(&rtype, q + 0, 4);
    memcpy(&space, q + 4, 4);
    memcpy(&lo, q + 8, 4);
    memcpy(&hi, q + 12, 4);
    uint32_t cls = UINT32_MAX;
    if (rtype == 1u) cls = D3DMTL_RANGE_SAMPLER;
    else if (rtype == 2u) cls = D3DMTL_RANGE_CBV;
    else if (rtype >= 3u && rtype <= 5u) cls = D3DMTL_RANGE_SRV;
    else if (rtype >= 6u && rtype <= 9u) cls = D3DMTL_RANGE_UAV;
    else if (rtype == 10u) cls = D3DMTL_RANGE_SRV;
    if (cls == UINT32_MAX) continue;
    if (hi < lo) hi = lo;
    out.push_back({cls, space, lo, hi});
  }
}

void collect_rdef_binds(const uint8_t *q, size_t psize, std::vector<ShaderBind> &out) {
  if (psize < 28) return;
  uint32_t count = 0, roff = 0;
  memcpy(&count, q + 8, 4);
  memcpy(&roff, q + 12, 4);
  const uint8_t minor = q[16], major = q[17];
  const uint32_t esize = (major > 5 || (major == 5 && minor >= 1)) ? 40u : 32u;
  if ((uint64_t)roff + (uint64_t)count * esize > psize) return;
  for (uint32_t k = 0; k < count; k++) {
    const uint8_t *e = q + roff + (size_t)k * esize;
    uint32_t rtype = 0, bind_pt = 0, bind_cnt = 0, space = 0;
    memcpy(&rtype, e + 4, 4);
    memcpy(&bind_pt, e + 20, 4);
    memcpy(&bind_cnt, e + 24, 4);
    if (esize >= 40u) memcpy(&space, e + 32, 4);
    uint32_t cls = UINT32_MAX;
    if (rtype == 0u) cls = D3DMTL_RANGE_CBV;
    else if (rtype == 3u) cls = D3DMTL_RANGE_SAMPLER;
    else if (rtype == 1u || rtype == 2u || rtype == 5u || rtype == 7u) cls = D3DMTL_RANGE_SRV;
    else if (rtype == 4u || rtype == 6u || (rtype >= 8u && rtype <= 11u)) cls = D3DMTL_RANGE_UAV;
    if (cls == UINT32_MAX) continue;
    const uint32_t hi = (bind_cnt == 0u) ? UINT32_MAX : (bind_pt + bind_cnt - 1u);
    out.push_back({cls, space, bind_pt, hi});
  }
}

bool binding_covered(const RootSignature *rs, const ShaderBind &b, uint32_t stage_vis) {
  const auto &params = rs->params();
  const auto &ranges = rs->ranges();
  const auto &samplers = rs->samplers();
  const bool is_unbounded = b.hi == UINT32_MAX;
  const bool is_finite_array = !is_unbounded && b.hi > b.lo;
  const uint32_t want_hi = is_unbounded ? b.lo : b.hi;

  for (const auto &p : params) {
    if (!vis_matches(p.visibility, stage_vis)) continue;
    if (p.type == D3DMTL_ROOT_PARAM_TABLE) {
      for (uint32_t k = 0; k < p.num_ranges && p.ranges + k < ranges.size(); k++) {
        const auto &r = ranges[p.ranges + k];
        if (r.type != b.cls || r.register_space != b.space) continue;
        const uint32_t r_lo = r.base_register;
        const uint64_t r_hi64 = (r.num_descriptors == UINT32_MAX) ? UINT32_MAX
                                                                  : std::min<uint64_t>(UINT32_MAX, (uint64_t)r_lo + r.num_descriptors - 1ull);
        if (r_lo <= b.lo && r_hi64 >= want_hi) return true;
      }
    } else if (!is_finite_array) {
      if (b.cls == D3DMTL_RANGE_CBV && (p.type == D3DMTL_ROOT_PARAM_CONSTANTS || p.type == D3DMTL_ROOT_PARAM_CBV) &&
          p.register_space == b.space && p.shader_register == b.lo)
        return true;
      if (b.cls == D3DMTL_RANGE_SRV && p.type == D3DMTL_ROOT_PARAM_SRV &&
          p.register_space == b.space && p.shader_register == b.lo)
        return true;
      if (b.cls == D3DMTL_RANGE_UAV && p.type == D3DMTL_ROOT_PARAM_UAV &&
          p.register_space == b.space && p.shader_register == b.lo)
        return true;
    }
  }
  if (!is_finite_array && b.cls == D3DMTL_RANGE_SAMPLER) {
    for (const auto &s : samplers) {
      if (!vis_matches(s.visibility, stage_vis)) continue;
      if (s.register_space == b.space && s.shader_register == b.lo) return true;
    }
  }
  return false;
}

}

bool validate_rootsig_cover(const RootSignature *rs, const D3D12_SHADER_BYTECODE &bc, uint32_t stage_visibility) {
  if (!rs || !bc.pShaderBytecode || bc.BytecodeLength < 32) return true;
  const auto *p = static_cast<const uint8_t *>(bc.pShaderBytecode);
  const size_t size = dxbc_effective_size(p, bc.BytecodeLength);
  if (size < 32 || memcmp(p, "DXBC", 4) != 0) return true;
  uint32_t parts = 0;
  memcpy(&parts, p + 28, 4);
  if (32ull + (uint64_t)parts * 4 > size) return true;

  std::vector<ShaderBind> binds;
  bool found_psv = false;
  for (uint32_t i = 0; i < parts; i++) {
    uint32_t off = 0, psz = 0;
    memcpy(&off, p + 32 + i * 4, 4);
    if ((uint64_t)off + 8 > size) continue;
    memcpy(&psz, p + off + 4, 4);
    if ((uint64_t)off + 8 + psz > size) continue;
    if (memcmp(p + off, "PSV0", 4) == 0) {
      found_psv = true;
      collect_psv0_binds(p + off + 8, psz, binds);
      break;
    }
  }
  if (!found_psv) {
    for (uint32_t i = 0; i < parts; i++) {
      uint32_t off = 0, psz = 0;
      memcpy(&off, p + 32 + i * 4, 4);
      if ((uint64_t)off + 8 > size) continue;
      memcpy(&psz, p + off + 4, 4);
      if ((uint64_t)off + 8 + psz > size) continue;
      if (memcmp(p + off, "RDEF", 4) == 0) {
        collect_rdef_binds(p + off + 8, psz, binds);
        break;
      }
    }
  }
  for (const auto &b : binds) {
    if (!binding_covered(rs, b, stage_visibility)) return false;
  }
  return true;
}

}
