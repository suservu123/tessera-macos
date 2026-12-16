#include "dxil_rdat.hpp"
#include "dxbc_validate.hpp"
#include <algorithm>
#include <cstring>

namespace d3d12mtl {

std::string dxr_wstr_to_utf8(const wchar_t *w) {
  if (!w) return {};
  std::string out;
  for (size_t i = 0; w[i]; i++) {
    uint32_t cp = (uint32_t)w[i];
    const uint32_t next_cp = (uint32_t)w[i + 1];
    if (cp >= 0xd800u && cp <= 0xdbffu && next_cp >= 0xdc00u && next_cp <= 0xdfffu) {
      cp = 0x10000u + (((cp - 0xd800u) << 10) | (next_cp - 0xdc00u));
      i++;
    }
    if (cp < 0x80u) {
      out.push_back((char)cp);
    } else if (cp < 0x800u) {
      out.push_back((char)(0xc0u | (cp >> 6)));
      out.push_back((char)(0x80u | (cp & 0x3fu)));
    } else if (cp < 0x10000u) {
      out.push_back((char)(0xe0u | (cp >> 12)));
      out.push_back((char)(0x80u | ((cp >> 6) & 0x3fu)));
      out.push_back((char)(0x80u | (cp & 0x3fu)));
    } else {
      out.push_back((char)(0xf0u | (cp >> 18)));
      out.push_back((char)(0x80u | ((cp >> 12) & 0x3fu)));
      out.push_back((char)(0x80u | ((cp >> 6) & 0x3fu)));
      out.push_back((char)(0x80u | (cp & 0x3fu)));
    }
  }
  return out;
}

std::wstring dxr_utf8_to_wstr(const std::string &s) {
  std::wstring out;
  size_t i = 0;
  while (i < s.size()) {
    uint32_t cp = (uint8_t)s[i++];
    if (cp >= 0xf0u && i + 2 < s.size()) {
      cp = ((cp & 0x07u) << 18) | (((uint8_t)s[i] & 0x3fu) << 12) | (((uint8_t)s[i + 1] & 0x3fu) << 6) |
           ((uint8_t)s[i + 2] & 0x3fu);
      i += 3;
    } else if (cp >= 0xe0u && i + 1 < s.size()) {
      cp = ((cp & 0x0fu) << 12) | (((uint8_t)s[i] & 0x3fu) << 6) | ((uint8_t)s[i + 1] & 0x3fu);
      i += 2;
    } else if (cp >= 0xc0u && i < s.size()) {
      cp = ((cp & 0x1fu) << 6) | ((uint8_t)s[i] & 0x3fu);
      i += 1;
    }
    if (cp >= 0x10000u) {
      cp -= 0x10000u;
      out.push_back((wchar_t)(0xd800u | (cp >> 10)));
      out.push_back((wchar_t)(0xdc00u | (cp & 0x3ffu)));
    } else {
      out.push_back((wchar_t)cp);
    }
  }
  return out;
}

namespace {

uint32_t rd_u32(const uint8_t *p) {
  uint32_t v = 0;
  memcpy(&v, p, 4);
  return v;
}

std::string rdat_str(const uint8_t *str_buf, size_t str_sz, uint32_t off) {
  if (!str_buf || off >= str_sz) return {};
  const char *s = reinterpret_cast<const char *>(str_buf + off);
  size_t max_len = str_sz - off;
  size_t len = 0;
  while (len < max_len && s[len] != '\0') len++;
  return std::string(s, len);
}

bool rdat_idx_array(const uint32_t *idx_buf, size_t idx_cnt, uint32_t off, std::vector<uint32_t> &out) {
  out.clear();
  if (off == 0xffffffffu) return true;
  if (!idx_buf || off >= idx_cnt) return false;
  uint32_t n = idx_buf[off];
  if (off + 1ull + n > idx_cnt) return false;
  out.assign(idx_buf + off + 1, idx_buf + off + 1 + n);
  return true;
}

}

bool parse_dxil_library_rdat(const void *ptr, size_t size, bool allow_preview, ParsedDxilLibrary &out) {
  out = {};
  if (!ptr || size < 32) return false;
  if (!validate_dxbc_container(ptr, size, allow_preview)) return false;
  const size_t eff = dxbc_effective_size(ptr, size);
  if (eff < 32 || eff > size) return false;
  const auto *b = static_cast<const uint8_t *>(ptr);
  const uint32_t part_count = rd_u32(b + 28);
  if (32ull + (uint64_t)part_count * 4ull > eff) return false;

  const uint8_t *rdat = nullptr;
  size_t rdat_sz = 0;
  bool has_dxil = false;
  for (uint32_t i = 0; i < part_count; i++) {
    uint32_t off = rd_u32(b + 32 + i * 4);
    if ((uint64_t)off + 8ull > eff) return false;
    uint32_t psz = rd_u32(b + off + 4);
    if ((uint64_t)off + 8ull + psz > eff) return false;
    const char *fcc = reinterpret_cast<const char *>(b + off);
    if (memcmp(fcc, "DXIL", 4) == 0 || memcmp(fcc, "ILDB", 4) == 0) has_dxil = true;
    if (memcmp(fcc, "RDAT", 4) == 0) {
      rdat = b + off + 8;
      rdat_sz = psz;
    }
  }
  if (!has_dxil || !rdat || rdat_sz < 8) return false;
  const uint32_t ver = rd_u32(rdat + 0);
  const uint32_t rparts = rd_u32(rdat + 4);
  if (ver != 0x10u) return false;
  if (8ull + (uint64_t)rparts * 4ull > rdat_sz) return false;

  const uint8_t *str_buf = nullptr;
  size_t str_sz = 0;
  const uint32_t *idx_buf = nullptr;
  size_t idx_cnt = 0;
  const uint8_t *raw_buf = nullptr;
  size_t raw_sz = 0;
  const uint8_t *res_tbl = nullptr;
  size_t res_sz = 0;
  const uint8_t *fn_tbl = nullptr;
  size_t fn_sz = 0;
  const uint8_t *sub_tbl = nullptr;
  size_t sub_sz = 0;

  for (uint32_t i = 0; i < rparts; i++) {
    uint32_t poff = rd_u32(rdat + 8 + i * 4);
    if ((uint64_t)poff + 8ull > rdat_sz) return false;
    uint32_t ptype = rd_u32(rdat + poff);
    uint32_t psz = rd_u32(rdat + poff + 4);
    if ((uint64_t)poff + 8ull + psz > rdat_sz) return false;
    const uint8_t *pdata = rdat + poff + 8;
    switch (ptype) {
    case 1: str_buf = pdata; str_sz = psz; break;
    case 2: idx_buf = reinterpret_cast<const uint32_t *>(pdata); idx_cnt = psz / 4; break;
    case 3: res_tbl = pdata; res_sz = psz; break;
    case 4: fn_tbl = pdata; fn_sz = psz; break;
    case 5: raw_buf = pdata; raw_sz = psz; break;
    case 6: sub_tbl = pdata; sub_sz = psz; break;
    default: break;
    }
  }

  std::vector<RdatResource> all_resources;
  if (res_tbl && res_sz >= 8) {
    uint32_t cnt = rd_u32(res_tbl + 0);
    uint32_t stride = rd_u32(res_tbl + 4);
    if (stride >= 28 && 8ull + (uint64_t)cnt * stride <= res_sz) {
      all_resources.resize(cnt);
      for (uint32_t i = 0; i < cnt; i++) {
        const uint8_t *rec = res_tbl + 8 + (size_t)i * stride;
        RdatResource &r = all_resources[i];
        r.cls = rd_u32(rec + 0);
        r.kind = rd_u32(rec + 4);
        r.id = rd_u32(rec + 8);
        r.space = rd_u32(rec + 12);
        r.lower_bound = rd_u32(rec + 16);
        r.upper_bound = rd_u32(rec + 20);
        r.name = rdat_str(str_buf, str_sz, rd_u32(rec + 24));
        r.flags = stride >= 32 ? rd_u32(rec + 28) : 0;
      }
    }
  }

  if (fn_tbl && fn_sz >= 8) {
    uint32_t cnt = rd_u32(fn_tbl + 0);
    uint32_t stride = rd_u32(fn_tbl + 4);
    if (stride < 28 || 8ull + (uint64_t)cnt * stride > fn_sz) return false;
    out.functions.resize(cnt);
    std::vector<uint32_t> idxs;
    for (uint32_t i = 0; i < cnt; i++) {
      const uint8_t *rec = fn_tbl + 8 + (size_t)i * stride;
      RdatFunction &f = out.functions[i];
      f.name = rdat_str(str_buf, str_sz, rd_u32(rec + 0));
      f.unmangled_name = rdat_str(str_buf, str_sz, rd_u32(rec + 4));
      if (f.unmangled_name.empty()) f.unmangled_name = f.name;
      uint32_t res_arr = rd_u32(rec + 8);
      if (!rdat_idx_array(idx_buf, idx_cnt, res_arr, idxs)) return false;
      for (uint32_t ri : idxs) {
        if (ri < all_resources.size()) f.resources.push_back(all_resources[ri]);
      }
      uint32_t dep_arr = rd_u32(rec + 12);
      if (!rdat_idx_array(idx_buf, idx_cnt, dep_arr, idxs)) return false;
      for (uint32_t soff : idxs) {
        std::string dn = rdat_str(str_buf, str_sz, soff);
        if (!dn.empty()) f.function_deps.push_back(std::move(dn));
      }
      f.shader_kind = rd_u32(rec + 16);
      f.payload_bytes = rd_u32(rec + 20);
      f.attr_bytes = rd_u32(rec + 24);
      if (stride >= 32) f.feature1 = rd_u32(rec + 28);
      if (stride >= 36) f.feature2 = rd_u32(rec + 32);
      if (stride >= 44) f.min_target = rd_u32(rec + 40);
    }
  }

  if (sub_tbl && sub_sz >= 8) {
    uint32_t cnt = rd_u32(sub_tbl + 0);
    uint32_t stride = rd_u32(sub_tbl + 4);
    if (stride < 12 || 8ull + (uint64_t)cnt * stride > sub_sz) return false;
    out.subobjects.resize(cnt);
    std::vector<uint32_t> idxs;
    for (uint32_t i = 0; i < cnt; i++) {
      const uint8_t *rec = sub_tbl + 8 + (size_t)i * stride;
      RdatSubobject &s = out.subobjects[i];
      s.kind = rd_u32(rec + 0);
      s.name = rdat_str(str_buf, str_sz, rd_u32(rec + 4));
      switch (s.kind) {
      case 0:
      case 10:
        s.u32_a = rd_u32(rec + 8);
        break;
      case 1:
      case 2:
        if (stride >= 16) {
          uint32_t boff = rd_u32(rec + 8);
          uint32_t bsz = rd_u32(rec + 12);
          if (!raw_buf || (uint64_t)boff + bsz > raw_sz) return false;
          s.rs_blob.assign(raw_buf + boff, raw_buf + boff + bsz);
        }
        break;
      case 8:
        if (stride >= 16) {
          s.assoc_subobject = rdat_str(str_buf, str_sz, rd_u32(rec + 8));
          uint32_t earr = rd_u32(rec + 12);
          if (!rdat_idx_array(idx_buf, idx_cnt, earr, idxs)) return false;
          for (uint32_t soff : idxs) {
            std::string en = rdat_str(str_buf, str_sz, soff);
            if (!en.empty()) s.assoc_exports.push_back(std::move(en));
          }
        }
        break;
      case 9:
      case 12:
        s.u32_a = rd_u32(rec + 8);
        s.u32_b = stride >= 16 ? rd_u32(rec + 12) : 0;
        break;
      case 11:
        if (stride >= 24) {
          s.u32_a = rd_u32(rec + 8);
          s.hg_anyhit = rdat_str(str_buf, str_sz, rd_u32(rec + 12));
          s.hg_closesthit = rdat_str(str_buf, str_sz, rd_u32(rec + 16));
          s.hg_intersection = rdat_str(str_buf, str_sz, rd_u32(rec + 20));
        }
        break;
      default:
        break;
      }
    }
  }

  out.bytecode.assign(b, b + eff);
  return true;
}

bool rootsig_content_equals(const RootSignature *a, const RootSignature *b) {
  if (a == b) return true;
  if (!a || !b) return false;
  if (a->flags() != b->flags()) return false;
  const auto &ap = a->params();
  const auto &bp = b->params();
  if (ap.size() != bp.size()) return false;
  const auto &ar = a->ranges();
  const auto &br = b->ranges();
  if (ar.size() != br.size()) return false;
  const auto &as = a->samplers();
  const auto &bs = b->samplers();
  if (as.size() != bs.size()) return false;
  for (size_t i = 0; i < ap.size(); i++) {
    if (ap[i].type != bp[i].type || ap[i].visibility != bp[i].visibility ||
        ap[i].shader_register != bp[i].shader_register || ap[i].register_space != bp[i].register_space ||
        ap[i].num_32bit_values != bp[i].num_32bit_values || ap[i].num_ranges != bp[i].num_ranges)
      return false;
  }
  for (size_t i = 0; i < ar.size(); i++) {
    if (memcmp(&ar[i], &br[i], sizeof(d3dmtl_descriptor_range)) != 0) return false;
  }
  for (size_t i = 0; i < as.size(); i++) {
    if (memcmp(&as[i], &bs[i], sizeof(d3dmtl_static_sampler)) != 0) return false;
  }
  return true;
}

bool rootsig_covers_resource(const RootSignature *rs, const RdatResource &res) {
  if (!rs) return false;
  if (res.cls == 3u && (rs->flags() & D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED)) return true;
  if (res.cls <= 2u && (rs->flags() & D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED)) return true;

  if (res.cls == 3u) {
    for (const auto &ss : rs->samplers()) {
      if (ss.register_space == res.space && ss.shader_register == res.lower_bound && res.lower_bound == res.upper_bound)
        return true;
    }
  }
  const auto &params = rs->params();
  const auto &ranges = rs->ranges();
  size_t rcursor = 0;
  for (const auto &p : params) {
    if (p.type == D3DMTL_ROOT_PARAM_TABLE) {
      for (uint32_t j = 0; j < p.num_ranges && rcursor + j < ranges.size(); j++) {
        const auto &rg = ranges[rcursor + j];
        uint32_t rg_cls = 4u;
        if (rg.type == D3DMTL_RANGE_SRV) rg_cls = 0u;
        else if (rg.type == D3DMTL_RANGE_UAV) rg_cls = 1u;
        else if (rg.type == D3DMTL_RANGE_CBV) rg_cls = 2u;
        else if (rg.type == D3DMTL_RANGE_SAMPLER) rg_cls = 3u;
        if (rg_cls != res.cls || rg.register_space != res.space) continue;
        if (res.lower_bound < rg.base_register) continue;
        if (rg.num_descriptors == UINT32_MAX) return true;
        uint64_t rg_end = (uint64_t)rg.base_register + rg.num_descriptors;
        if (res.upper_bound == UINT32_MAX) continue;
        if ((uint64_t)res.upper_bound < rg_end) return true;
      }
      rcursor += p.num_ranges;
    } else if (p.type == D3DMTL_ROOT_PARAM_CONSTANTS) {
      if (res.cls == 2u && p.register_space == res.space && p.shader_register == res.lower_bound &&
          res.lower_bound == res.upper_bound)
        return true;
    } else if (p.type == D3DMTL_ROOT_PARAM_CBV) {
      if (res.cls == 2u && p.register_space == res.space && p.shader_register == res.lower_bound &&
          res.lower_bound == res.upper_bound)
        return true;
    } else if (p.type == D3DMTL_ROOT_PARAM_SRV) {
      if (res.cls == 0u && p.register_space == res.space && p.shader_register == res.lower_bound &&
          res.lower_bound == res.upper_bound)
        return true;
    } else if (p.type == D3DMTL_ROOT_PARAM_UAV) {
      if (res.cls == 1u && p.register_space == res.space && p.shader_register == res.lower_bound &&
          res.lower_bound == res.upper_bound)
        return true;
    }
  }
  return false;
}

}
