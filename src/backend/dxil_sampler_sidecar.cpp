#include "dxil_sampler_sidecar.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <regex>
#include <string>
#include <unordered_map>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);

namespace {

thread_local const SidecarPatchInput *g_ss_in = nullptr;

int enc6_ss(char c) {
  if (c >= 'a' && c <= 'z') return c - 'a';
  if (c >= 'A' && c <= 'Z') return 26 + (c - 'A');
  if (c >= '0' && c <= '9') return 52 + (c - '0');
  if (c == '.') return 62;
  if (c == '_') return 63;
  return -1;
}

bool bc_has_tok_ss(const uint8_t *buf, size_t len, const char *needle) {
  const size_t nlen = std::strlen(needle);
  if (!nlen || nlen > 30 || len < nlen) return false;
  for (size_t i = 0; i + nlen <= len; i++) {
    if (buf[i] == (uint8_t)needle[0] && std::memcmp(buf + i, needle, nlen) == 0) return true;
  }
  uint8_t codes[32];
  for (size_t i = 0; i < nlen; i++) {
    int v = enc6_ss(needle[i]);
    if (v < 0) return false;
    codes[i] = (uint8_t)v;
  }
  const size_t total_bits = nlen * 6;
  for (unsigned shift = 0; shift < 8; shift++) {
    const size_t span = (shift + total_bits + 7) / 8;
    if (span > len) continue;
    uint8_t pat[32] = {}, mask[32] = {};
    for (size_t i = 0; i < nlen; i++) {
      for (unsigned b = 0; b < 6; b++) {
        const size_t bp = shift + i * 6 + b;
        mask[bp >> 3] |= (uint8_t)(1u << (bp & 7u));
        if (codes[i] & (1u << b)) pat[bp >> 3] |= (uint8_t)(1u << (bp & 7u));
      }
    }
    const size_t lim = len - span;
    for (size_t pos = 0; pos <= lim; pos++) {
      if ((buf[pos] & mask[0]) != pat[0]) continue;
      if (span > 1 && (buf[pos + 1] & mask[1]) != pat[1]) continue;
      bool ok = true;
      for (size_t k = 2; k < span; k++) {
        if ((buf[pos + k] & mask[k]) != pat[k]) { ok = false; break; }
      }
      if (ok) return true;
    }
  }
  return false;
}

std::vector<std::string> split_ss_lines(const std::string &s) {
  std::vector<std::string> v;
  size_t a = 0;
  while (a <= s.size()) {
    size_t b = s.find('\n', a);
    if (b == std::string::npos) b = s.size();
    std::string line(s, a, b - a);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    v.push_back(std::move(line));
    if (b == s.size()) break;
    a = b + 1;
  }
  return v;
}

std::string join_ss_lines(const std::vector<std::string> &v) {
  std::string out;
  size_t total = 0;
  for (const auto &l : v) total += l.size() + 1;
  out.reserve(total);
  for (size_t i = 0; i < v.size(); i++) {
    out += v[i];
    if (i + 1 < v.size()) out.push_back('\n');
  }
  return out;
}

std::string trim_ss(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_ss_md(const std::string &body) {
  std::vector<std::string> elems;
  int depth = 0;
  bool in_str = false;
  size_t start = 0;
  for (size_t i = 0; i < body.size(); i++) {
    char c = body[i];
    if (c == '"' && (i == 0 || body[i - 1] != '\\')) in_str = !in_str;
    if (in_str) continue;
    if (c == '{' || c == '(' || c == '[') depth++;
    else if (c == '}' || c == ')' || c == ']') depth--;
    else if (c == ',' && depth == 0) {
      elems.push_back(trim_ss(body.substr(start, i - start)));
      start = i + 1;
    }
  }
  if (start <= body.size()) {
    std::string tail = trim_ss(body.substr(start));
    if (!tail.empty()) elems.push_back(std::move(tail));
  }
  return elems;
}

int parse_ss_md_ref(const std::string &tok) {
  if (tok.size() < 2 || tok[0] != '!') return -1;
  for (size_t i = 1; i < tok.size(); i++)
    if (!std::isdigit((unsigned char)tok[i])) return -1;
  return std::atoi(tok.c_str() + 1);
}

int parse_ss_int(const std::string &tok, int def = 0) {
  size_t sp = tok.find(' ');
  if (sp == std::string::npos) return def;
  return std::atoi(tok.c_str() + sp + 1);
}

std::string strip_ty_ss(const std::string &arg) {
  std::string t = trim_ss(arg);
  size_t sp = t.rfind(' ');
  if (sp == std::string::npos) return t;
  return t.substr(sp + 1);
}

struct SsResEntry {
  uint32_t rid = 0;
  uint32_t space = 0;
  uint32_t base_reg = 0;
  uint32_t range_size = 1;
  uint32_t kind = 0;
};

struct SsHandleInfo {
  bool valid = false;
  bool direct_heap = false;
  bool is_sampler = false;
  bool is_static = false;
  bool static_needs_sw = true;
  uint32_t space = 0;
  uint32_t base_reg = 0;
  uint32_t kind = 0;
  uint32_t static_idx = 0;
  int32_t root_param = -1;
  uint32_t table_offset = 0;
  std::string reg_idx;
};

bool resolve_ss_mapping(const SidecarPatchInput &in, SsHandleInfo &hi, bool is_ps) {
  if (hi.direct_heap) return true;
  if (hi.is_sampler && in.static_samplers) {
    bool is_const = !hi.reg_idx.empty();
    for (char c : hi.reg_idx) if (!std::isdigit((unsigned char)c)) { is_const = false; break; }
    uint32_t cidx = is_const ? (uint32_t)std::strtoul(hi.reg_idx.c_str(), nullptr, 10) : hi.base_reg;
    for (const auto &ss : *in.static_samplers) {
      if (ss.visibility != 0u && !(is_ps && ss.visibility == 5u)) continue;
      if (ss.space == hi.space && ss.reg == cidx) {
        hi.is_static = true;
        hi.static_idx = ss.index;
        hi.static_needs_sw = (ss.flags & 1u) != 0;
        return true;
      }
    }
  }
  if (!in.tables) return false;
  const uint32_t want_cls = hi.is_sampler ? 3u : 0u;
  for (const auto &t : *in.tables) {
    if (t.res_class != want_cls || t.space != hi.space) continue;
    const uint64_t end = t.num_descs == UINT32_MAX ? UINT64_MAX : (uint64_t)t.base_reg + t.num_descs;
    if (hi.base_reg >= t.base_reg && hi.base_reg < end) {
      hi.root_param = (int32_t)t.root_param;
      hi.table_offset = t.table_offset + (hi.base_reg - t.base_reg);
      return true;
    }
  }
  return false;
}

bool extract_block_label(const std::string &l, std::string &lbl) {
  static const std::regex named_lbl(R"(^([A-Za-z_.$][\w.$-]*):(?:\s*;.*)?$)");
  static const std::regex num_lbl(R"(^;\s*<label>:(\d+)\b)");
  std::smatch m;
  if (std::regex_search(l, m, num_lbl)) { lbl = m[1].str(); return true; }
  if (std::regex_match(l, m, named_lbl)) { lbl = m[1].str(); return true; }
  return false;
}

int rewrite_sampler_sidecar_ir(std::string &ir, std::string &) {
  const SidecarPatchInput *in = g_ss_in;
  if (!in) return 0;

  std::vector<std::string> lines = split_ss_lines(ir);

  static const std::regex md_def_re(R"(^!(\d+)\s*=\s*!\{(.*)\}\s*$)");
  static const std::regex md_named_re(R"(^!([\w.]+)\s*=\s*!\{(.*)\}\s*$)");
  std::unordered_map<int, std::string> md_body;
  std::unordered_map<int, size_t> md_line;
  int max_md = -1;
  int res_root_id = -1, ver_id = -1, sm_id = -1, ep_id = -1;

  for (size_t i = 0; i < lines.size(); i++) {
    std::smatch m;
    if (std::regex_match(lines[i], m, md_def_re)) {
      int id = std::atoi(m[1].str().c_str());
      max_md = std::max(max_md, id);
      md_body[id] = m[2].str();
      md_line[id] = i;
    } else if (std::regex_match(lines[i], m, md_named_re)) {
      std::string nm = m[1].str();
      auto elems = split_ss_md(m[2].str());
      if (!elems.empty()) {
        int ref = parse_ss_md_ref(elems[0]);
        if (nm == "dx.resources") res_root_id = ref;
        else if (nm == "dx.version") ver_id = ref;
        else if (nm == "dx.shaderModel") sm_id = ref;
        else if (nm == "dx.entryPoints") ep_id = ref;
      }
    }
  }

  int dxil_maj = 1, dxil_min = 0;
  bool is_ps = false, is_cs = false, is_sm66 = false;
  if (ver_id >= 0 && md_body.count(ver_id)) {
    auto vf = split_ss_md(md_body[ver_id]);
    if (vf.size() >= 2) {
      dxil_maj = parse_ss_int(vf[0], 1);
      dxil_min = parse_ss_int(vf[1], 0);
    }
  }
  if (sm_id >= 0 && md_body.count(sm_id)) {
    auto sf = split_ss_md(md_body[sm_id]);
    if (sf.size() >= 3) {
      is_ps = sf[0].find("!\"ps\"") != std::string::npos;
      is_cs = sf[0].find("!\"cs\"") != std::string::npos;
      int smaj = parse_ss_int(sf[1], 6);
      int smin = parse_ss_int(sf[2], 0);
      if (smaj > 6 || (smaj == 6 && smin >= 6)) is_sm66 = true;
    }
  }
  if (!is_ps && !is_cs) return 0;
  const bool use_raw_load = (dxil_maj > 1 || dxil_min >= 2);

  std::unordered_map<uint32_t, SsResEntry> srv_res, smp_res;
  int srv_list_id = -1, cb_list_id = -1;
  uint32_t srv_count = 0, cb_count = 0;
  int32_t ex_cb_rid = -1;
  int32_t ex_t_rid[4] = {-1, -1, -1, -1};

  if (res_root_id >= 0 && md_body.count(res_root_id)) {
    auto rf = split_ss_md(md_body[res_root_id]);
    if (rf.size() >= 4) {
      srv_list_id = parse_ss_md_ref(rf[0]);
      cb_list_id = parse_ss_md_ref(rf[2]);
      int smp_list_id = parse_ss_md_ref(rf[3]);
      if (srv_list_id >= 0 && md_body.count(srv_list_id)) {
        auto srefs = split_ss_md(md_body[srv_list_id]);
        srv_count = (uint32_t)srefs.size();
        for (const auto &r : srefs) {
          int nid = parse_ss_md_ref(r);
          if (nid < 0 || !md_body.count(nid)) continue;
          auto f = split_ss_md(md_body[nid]);
          if (f.size() >= 7) {
            SsResEntry re;
            re.rid = (uint32_t)parse_ss_int(f[0]);
            re.space = (uint32_t)parse_ss_int(f[3]);
            re.base_reg = (uint32_t)parse_ss_int(f[4]);
            re.range_size = (uint32_t)parse_ss_int(f[5], 1);
            re.kind = (uint32_t)parse_ss_int(f[6]);
            if (re.space == D3DMTL_SIDECAR_SPACE && re.base_reg < 4u) ex_t_rid[re.base_reg] = (int32_t)re.rid;
            srv_res[re.rid] = re;
          }
        }
      }
      if (cb_list_id >= 0 && md_body.count(cb_list_id)) {
        auto crefs = split_ss_md(md_body[cb_list_id]);
        cb_count = (uint32_t)crefs.size();
        for (const auto &r : crefs) {
          int nid = parse_ss_md_ref(r);
          if (nid < 0 || !md_body.count(nid)) continue;
          auto f = split_ss_md(md_body[nid]);
          if (f.size() >= 6) {
            uint32_t rid = (uint32_t)parse_ss_int(f[0]);
            uint32_t sp = (uint32_t)parse_ss_int(f[3]);
            uint32_t reg = (uint32_t)parse_ss_int(f[4]);
            if (sp == D3DMTL_SIDECAR_SPACE && reg == 0u) ex_cb_rid = (int32_t)rid;
          }
        }
      }
      if (smp_list_id >= 0 && md_body.count(smp_list_id)) {
        for (const auto &r : split_ss_md(md_body[smp_list_id])) {
          int nid = parse_ss_md_ref(r);
          if (nid < 0 || !md_body.count(nid)) continue;
          auto f = split_ss_md(md_body[nid]);
          if (f.size() >= 6) {
            SsResEntry re;
            re.rid = (uint32_t)parse_ss_int(f[0]);
            re.space = (uint32_t)parse_ss_int(f[3]);
            re.base_reg = (uint32_t)parse_ss_int(f[4]);
            re.range_size = (uint32_t)parse_ss_int(f[5], 1);
            re.kind = 14u;
            smp_res[re.rid] = re;
          }
        }
      }
    }
  }

  static const std::regex ch57_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.Handle\s+@dx\.op\.createHandle\(i32\s+57,\s*i8\s+(\d+),\s*i32\s+(\d+),\s*i32\s+([^,]+),)");
  static const std::regex ch217_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.Handle\s+@dx\.op\.createHandleFromBinding\(i32\s+217,\s*%dx\.types\.ResBind\s*\{\s*i32\s+(\d+),\s*i32\s+(-?\d+),\s*i32\s+(\d+),\s*i8\s+(\d+)\s*\},\s*i32\s+([^,]+),)");
  static const std::regex ch217z_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.Handle\s+@dx\.op\.createHandleFromBinding\(i32\s+217,\s*%dx\.types\.ResBind\s+zeroinitializer,\s*i32\s+([^,]+),)");
  static const std::regex ch218_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.Handle\s+@dx\.op\.createHandleFromHeap\(i32\s+218,\s*i32\s+([^,]+),\s*i1\s+(true|false),)");
  static const std::regex ann216_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.Handle\s+@dx\.op\.annotateHandle\(i32\s+216,\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*%dx\.types\.ResourceProperties\s*\{\s*i32\s+(-?\d+),)");
  static const std::regex sample_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+(?:(?:fast|nnan|ninf|nsz|arcp|contract|afn|reassoc)\s+)*(%dx\.types\.ResRet\.([fi]\d+))\s+@dx\.op\.(sample|sampleBias|sampleLevel|sampleGrad|sampleCmp|sampleCmpLevelZero)\.([fi]\d+)\(([^)]+)\)(.*)$)");
  static const std::regex gather_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+(?:(?:fast|nnan|ninf|nsz|arcp|contract|afn|reassoc)\s+)*(%dx\.types\.ResRet\.([fi]\d+))\s+@dx\.op\.(textureGather|textureGatherCmp)\.([fi]\d+)\(([^)]+)\)(.*)$)");
  static const std::regex lod_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+(?:(?:fast|nnan|ninf|nsz|arcp|contract|afn|reassoc)\s+)*float\s+@dx\.op\.calculateLOD\.f32\(([^)]+)\)(.*)$)");

  std::unordered_map<std::string, SsHandleInfo> handles;
  bool any_work = false;

  auto supported_tex_kind = [](uint32_t k) {
    return k == 1u || k == 2u || k == 4u || k == 5u || k == 6u || k == 7u;
  };

  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("@dx.op.createHandle(") != std::string::npos && std::regex_search(l, m, ch57_re)) {
      uint32_t cls = (uint32_t)std::atoi(m[2].str().c_str());
      uint32_t rid = (uint32_t)std::atoi(m[3].str().c_str());
      SsHandleInfo hi;
      if (cls == 0u && srv_res.count(rid)) {
        const auto &re = srv_res[rid];
        if (re.space == D3DMTL_SIDECAR_SPACE) continue;
        hi.valid = true;
        hi.is_sampler = false;
        hi.space = re.space;
        hi.base_reg = re.base_reg;
        hi.kind = re.kind;
        hi.reg_idx = trim_ss(m[4].str());
        if (resolve_ss_mapping(*in, hi, is_ps)) handles[m[1].str()] = hi;
      } else if (cls == 3u && smp_res.count(rid)) {
        const auto &re = smp_res[rid];
        hi.valid = true;
        hi.is_sampler = true;
        hi.space = re.space;
        hi.base_reg = re.base_reg;
        hi.kind = 14u;
        hi.reg_idx = trim_ss(m[4].str());
        if (resolve_ss_mapping(*in, hi, is_ps)) handles[m[1].str()] = hi;
      }
    } else if (l.find("@dx.op.createHandleFromBinding(") != std::string::npos && std::regex_search(l, m, ch217_re)) {
      uint32_t cls = (uint32_t)std::atoi(m[5].str().c_str());
      uint32_t sp = (uint32_t)std::atoi(m[4].str().c_str());
      if ((cls == 0u || cls == 3u) && sp != D3DMTL_SIDECAR_SPACE) {
        SsHandleInfo hi;
        hi.valid = true;
        hi.is_sampler = (cls == 3u);
        hi.base_reg = (uint32_t)std::atoi(m[2].str().c_str());
        hi.space = sp;
        hi.kind = hi.is_sampler ? 14u : 0u;
        hi.reg_idx = trim_ss(m[6].str());
        if (resolve_ss_mapping(*in, hi, is_ps)) handles[m[1].str()] = hi;
      }
    } else if (l.find("@dx.op.createHandleFromBinding(") != std::string::npos && std::regex_search(l, m, ch217z_re)) {
      SsHandleInfo hi;
      hi.valid = true;
      hi.is_sampler = false;
      hi.base_reg = 0u;
      hi.space = 0u;
      hi.kind = 0u;
      hi.reg_idx = trim_ss(m[2].str());
      if (resolve_ss_mapping(*in, hi, is_ps)) handles[m[1].str()] = hi;
    } else if (l.find("@dx.op.createHandleFromHeap(") != std::string::npos && std::regex_search(l, m, ch218_re)) {
      SsHandleInfo hi;
      hi.valid = true;
      hi.direct_heap = true;
      hi.is_sampler = (m[3].str() == "true");
      hi.reg_idx = trim_ss(m[2].str());
      handles[m[1].str()] = hi;
    } else if (l.find("@dx.op.annotateHandle(") != std::string::npos && std::regex_search(l, m, ann216_re)) {
      auto it = handles.find(m[2].str());
      if (it != handles.end()) {
        SsHandleInfo hi = it->second;
        uint32_t p0 = (uint32_t)std::atoi(m[3].str().c_str());
        hi.kind = p0 & 0xffu;
        handles[m[1].str()] = hi;
      }
    } else if (l.find("@dx.op.sample") != std::string::npos && std::regex_match(l, m, sample_re)) {
      auto f = split_ss_md(m[7].str());
      if (f.size() >= 5) {
        std::string th = strip_ty_ss(f[1]), sh = strip_ty_ss(f[2]);
        auto tit = handles.find(th), sit = handles.find(sh);
        if (tit != handles.end() && sit != handles.end() && supported_tex_kind(tit->second.kind)) any_work = true;
      }
    } else if (l.find("@dx.op.textureGather") != std::string::npos && std::regex_match(l, m, gather_re)) {
      auto f = split_ss_md(m[7].str());
      if (f.size() >= 5) {
        std::string th = strip_ty_ss(f[1]), sh = strip_ty_ss(f[2]);
        auto tit = handles.find(th), sit = handles.find(sh);
        if (tit != handles.end() && sit != handles.end() && (tit->second.kind == 2u || tit->second.kind == 7u)) any_work = true;
      }
    } else if (l.find("@dx.op.calculateLOD.") != std::string::npos && std::regex_match(l, m, lod_re)) {
      auto f = split_ss_md(m[3].str());
      if (f.size() >= 7) {
        std::string th = strip_ty_ss(f[1]), sh = strip_ty_ss(f[2]);
        auto tit = handles.find(th), sit = handles.find(sh);
        if (tit != handles.end() && sit != handles.end() && supported_tex_kind(tit->second.kind)) any_work = true;
      }
    }
  }

  if (!any_work) return 0;

  const bool has_sc_md = (ex_cb_rid >= 0 && ex_t_rid[0] >= 0 && ex_t_rid[1] >= 0 && ex_t_rid[2] >= 0 && ex_t_rid[3] >= 0);
  std::vector<std::string> new_md;
  int next_md = max_md + 1;
  uint32_t cb_rid = has_sc_md ? (uint32_t)ex_cb_rid : cb_count;
  uint32_t t0_rid = has_sc_md ? (uint32_t)ex_t_rid[0] : srv_count;
  uint32_t t1_rid = has_sc_md ? (uint32_t)ex_t_rid[1] : srv_count + 1;
  uint32_t t2_rid = has_sc_md ? (uint32_t)ex_t_rid[2] : srv_count + 2;
  uint32_t t3_rid = has_sc_md ? (uint32_t)ex_t_rid[3] : srv_count + 3;
  const std::string cb_ty = "%dx.types.d3dmtl_sc_cb";
  const std::string raw_ty = "%dx.types.d3dmtl_sc_raw";
  const bool use_as2 = ir.find("addrspace(2)* undef") != std::string::npos;
  const std::string cb_ptr = use_as2 ? " addrspace(2)* undef" : "* undef";

  bool added_res_root = false;
  std::string new_res_ref;
  if (!has_sc_md) {
    std::vector<std::string> add_srvs;
    auto make_raw_srv = [&](uint32_t rid, uint32_t reg) {
      int id = next_md++;
      new_md.push_back("!" + std::to_string(id) + " = !{i32 " + std::to_string(rid) + ", " + raw_ty +
                       "* undef, !\"D3DMTL_SC_T" + std::to_string(reg) + "\", i32 " +
                       std::to_string(D3DMTL_SIDECAR_SPACE) + ", i32 " + std::to_string(reg) +
                       ", i32 1, i32 11, i32 0, null}");
      add_srvs.push_back("!" + std::to_string(id));
    };
    make_raw_srv(t0_rid, 0);
    make_raw_srv(t1_rid, 1);
    make_raw_srv(t2_rid, 2);
    make_raw_srv(t3_rid, 3);

    int cb_node_id = next_md++;
    new_md.push_back("!" + std::to_string(cb_node_id) + " = !{i32 " + std::to_string(cb_rid) + ", " + cb_ty +
                     cb_ptr + ", !\"D3DMTL_SC_CB\", i32 " + std::to_string(D3DMTL_SIDECAR_SPACE) +
                     ", i32 0, i32 1, i32 256, null}");

    std::string srv_slot = "null", uav_slot = "null", cb_slot = "null", smp_slot = "null";
    if (res_root_id >= 0 && md_body.count(res_root_id)) {
      auto rf = split_ss_md(md_body[res_root_id]);
      if (rf.size() >= 4) { srv_slot = rf[0]; uav_slot = rf[1]; cb_slot = rf[2]; smp_slot = rf[3]; }
    }
    if (srv_list_id >= 0 && md_body.count(srv_list_id)) {
      std::string &sl = lines[md_line[srv_list_id]];
      std::string ins;
      for (const auto &r : add_srvs) ins += ", " + r;
      sl.insert(sl.rfind('}'), ins);
    } else {
      int nl = next_md++;
      std::string body;
      for (size_t i = 0; i < add_srvs.size(); i++) { if (i) body += ", "; body += add_srvs[i]; }
      new_md.push_back("!" + std::to_string(nl) + " = !{" + body + "}");
      srv_slot = "!" + std::to_string(nl);
    }
    if (cb_list_id >= 0 && md_body.count(cb_list_id)) {
      std::string &cl = lines[md_line[cb_list_id]];
      cl.insert(cl.rfind('}'), ", !" + std::to_string(cb_node_id));
    } else {
      int nl = next_md++;
      new_md.push_back("!" + std::to_string(nl) + " = !{!" + std::to_string(cb_node_id) + "}");
      cb_slot = "!" + std::to_string(nl);
    }
    if (res_root_id >= 0 && md_body.count(res_root_id)) {
      lines[md_line[res_root_id]] = "!" + std::to_string(res_root_id) + " = !{" + srv_slot + ", " + uav_slot + ", " +
                                    cb_slot + ", " + smp_slot + "}";
    } else {
      int nr = next_md++;
      new_md.push_back("!" + std::to_string(nr) + " = !{" + srv_slot + ", " + uav_slot + ", " + cb_slot + ", " + smp_slot + "}");
      new_res_ref = "!" + std::to_string(nr);
      added_res_root = true;
      if (ep_id >= 0 && md_body.count(ep_id)) {
        auto ef = split_ss_md(md_body[ep_id]);
        if (ef.size() >= 4) {
          ef[3] = new_res_ref;
          std::string eb = "!" + std::to_string(ep_id) + " = !{";
          for (size_t i = 0; i < ef.size(); i++) { if (i) eb += ", "; eb += ef[i]; }
          eb += "}";
          lines[md_line[ep_id]] = eb;
        }
      }
    }
  }

  std::vector<std::string> out;
  out.reserve(lines.size() + 2048);
  int uid = 0;
  int count = 0;
  bool in_entry = false;
  bool emitted_prolog = false;
  bool used_unary_f = false;
  bool used_binary_f = false;
  bool used_tload_f32 = false;
  bool used_tload_i32 = false;
  bool used_slevel_f32 = false;
  std::string orig_bb = "0";
  std::unordered_map<std::string, std::string> block_tail;
  std::unordered_map<std::string, std::array<std::string, 5>> resret_map;
  static const std::regex ext_rr_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*extractvalue\s+%dx\.types\.ResRet\.([fi]\d+)\s+(%[\w.$-]+),\s*(\d+)(.*)$)");

  auto emit_raw4 = [&](const std::string &ind, const std::string &dst, const std::string &h, const std::string &boff) {
    if (use_raw_load) {
      out.push_back(ind + dst + " = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle " + h +
                    ", i32 " + boff + ", i32 undef, i8 15, i32 4)");
    } else {
      out.push_back(ind + dst + " = call %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32 68, %dx.types.Handle " + h +
                    ", i32 " + boff + ", i32 undef)");
    }
  };

  auto emit_cb_word = [&](const std::string &ind, uint32_t word_idx, const std::string &p) -> std::string {
    const uint32_t row = word_idx / 4u;
    const uint32_t col = word_idx % 4u;
    out.push_back(ind + p + "r = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %__ss_cb, i32 " +
                  std::to_string(row) + ")");
    out.push_back(ind + p + "w = extractvalue %dx.types.CBufRet.i32 " + p + "r, " + std::to_string(col));
    return p + "w";
  };

  auto emit_slot_index = [&](const std::string &ind, const SsHandleInfo &hi, const std::string &p) -> std::string {
    if (hi.is_static) return std::to_string(hi.static_idx);
    if (hi.direct_heap) return hi.reg_idx;
    std::string base = emit_cb_word(ind, (uint32_t)hi.root_param, p + "tb");
    out.push_back(ind + p + "d0 = sub i32 " + hi.reg_idx + ", " + std::to_string(hi.base_reg));
    out.push_back(ind + p + "d1 = add i32 " + p + "d0, " + std::to_string(hi.table_offset));
    out.push_back(ind + p + "sl = add i32 " + base + ", " + p + "d1");
    return p + "sl";
  };

  auto emit_addr = [&](const std::string &ind, const std::string &p, const std::string &coord,
                       const std::string &dim, const std::string &mode, std::string &out_oob) -> std::string {
    out.push_back(ind + p + "d1 = sub i32 " + dim + ", 1");
    out.push_back(ind + p + "lt0 = icmp slt i32 " + coord + ", 0");
    out.push_back(ind + p + "ge = icmp sge i32 " + coord + ", " + dim);
    out.push_back(ind + p + "c0 = select i1 " + p + "lt0, i32 0, i32 " + coord);
    out.push_back(ind + p + "cl = select i1 " + p + "ge, i32 " + p + "d1, i32 " + p + "c0");
    out.push_back(ind + p + "rem = srem i32 " + coord + ", " + dim);
    out.push_back(ind + p + "rneg = icmp slt i32 " + p + "rem, 0");
    out.push_back(ind + p + "rfix = add i32 " + p + "rem, " + dim);
    out.push_back(ind + p + "wr = select i1 " + p + "rneg, i32 " + p + "rfix, i32 " + p + "rem");
    out.push_back(ind + p + "d2 = shl i32 " + dim + ", 1");
    out.push_back(ind + p + "mrem = srem i32 " + coord + ", " + p + "d2");
    out.push_back(ind + p + "mneg = icmp slt i32 " + p + "mrem, 0");
    out.push_back(ind + p + "mfix = add i32 " + p + "mrem, " + p + "d2");
    out.push_back(ind + p + "mpos = select i1 " + p + "mneg, i32 " + p + "mfix, i32 " + p + "mrem");
    out.push_back(ind + p + "mhi = icmp sge i32 " + p + "mpos, " + dim);
    out.push_back(ind + p + "m2 = sub i32 " + p + "d2, 1");
    out.push_back(ind + p + "mfl = sub i32 " + p + "m2, " + p + "mpos");
    out.push_back(ind + p + "mr = select i1 " + p + "mhi, i32 " + p + "mfl, i32 " + p + "mpos");
    out.push_back(ind + p + "mo_n = sub i32 -1, " + coord);
    out.push_back(ind + p + "mo_a = select i1 " + p + "lt0, i32 " + p + "mo_n, i32 " + coord);
    out.push_back(ind + p + "mo_g = icmp sge i32 " + p + "mo_a, " + dim);
    out.push_back(ind + p + "mo = select i1 " + p + "mo_g, i32 " + p + "d1, i32 " + p + "mo_a");
    out.push_back(ind + p + "is_w = icmp eq i32 " + mode + ", 1");
    out.push_back(ind + p + "is_m = icmp eq i32 " + mode + ", 2");
    out.push_back(ind + p + "is_b = icmp eq i32 " + mode + ", 4");
    out.push_back(ind + p + "is_o = icmp eq i32 " + mode + ", 5");
    out.push_back(ind + p + "r0 = select i1 " + p + "is_w, i32 " + p + "wr, i32 " + p + "cl");
    out.push_back(ind + p + "r1 = select i1 " + p + "is_m, i32 " + p + "mr, i32 " + p + "r0");
    out.push_back(ind + p + "r2 = select i1 " + p + "is_o, i32 " + p + "mo, i32 " + p + "r1");
    out.push_back(ind + p + "oob0 = or i1 " + p + "lt0, " + p + "ge");
    out.push_back(ind + p + "oob = and i1 " + p + "is_b, " + p + "oob0");
    out_oob = p + "oob";
    return p + "r2";
  };

  auto emit_cmp_eval = [&](const std::string &ind, const std::string &p, const std::string &func,
                           const std::string &ref, const std::string &val) -> std::string {
    auto flush_denorm = [&](const std::string &x, const std::string &fp) -> std::string {
      out.push_back(ind + fp + "bi = bitcast float " + x + " to i32");
      out.push_back(ind + fp + "ab = and i32 " + fp + "bi, 2147483647");
      out.push_back(ind + fp + "dn = icmp ult i32 " + fp + "ab, 8388608");
      out.push_back(ind + fp + "sg = and i32 " + fp + "bi, -2147483648");
      out.push_back(ind + fp + "si = select i1 " + fp + "dn, i32 " + fp + "sg, i32 " + fp + "bi");
      out.push_back(ind + fp + "fl = bitcast i32 " + fp + "si to float");
      return fp + "fl";
    };
    const std::string rf_f = flush_denorm(ref, p + "fr_");
    const std::string vl_f = flush_denorm(val, p + "fv_");
    out.push_back(ind + p + "lt = fcmp olt float " + rf_f + ", " + vl_f);
    out.push_back(ind + p + "eq = fcmp oeq float " + rf_f + ", " + vl_f);
    out.push_back(ind + p + "le = fcmp ole float " + rf_f + ", " + vl_f);
    out.push_back(ind + p + "gt = fcmp ogt float " + rf_f + ", " + vl_f);
    out.push_back(ind + p + "ne = fcmp une float " + rf_f + ", " + vl_f);
    out.push_back(ind + p + "ge = fcmp oge float " + rf_f + ", " + vl_f);
    out.push_back(ind + p + "f2 = icmp eq i32 " + func + ", 2");
    out.push_back(ind + p + "f3 = icmp eq i32 " + func + ", 3");
    out.push_back(ind + p + "f4 = icmp eq i32 " + func + ", 4");
    out.push_back(ind + p + "f5 = icmp eq i32 " + func + ", 5");
    out.push_back(ind + p + "f6 = icmp eq i32 " + func + ", 6");
    out.push_back(ind + p + "f7 = icmp eq i32 " + func + ", 7");
    out.push_back(ind + p + "f8 = icmp eq i32 " + func + ", 8");
    out.push_back(ind + p + "s2 = select i1 " + p + "f2, i1 " + p + "lt, i1 false");
    out.push_back(ind + p + "s3 = select i1 " + p + "f3, i1 " + p + "eq, i1 " + p + "s2");
    out.push_back(ind + p + "s4 = select i1 " + p + "f4, i1 " + p + "le, i1 " + p + "s3");
    out.push_back(ind + p + "s5 = select i1 " + p + "f5, i1 " + p + "gt, i1 " + p + "s4");
    out.push_back(ind + p + "s6 = select i1 " + p + "f6, i1 " + p + "ne, i1 " + p + "s5");
    out.push_back(ind + p + "s7 = select i1 " + p + "f7, i1 " + p + "ge, i1 " + p + "s6");
    out.push_back(ind + p + "s8 = select i1 " + p + "f8, i1 true, i1 " + p + "s7");
    out.push_back(ind + p + "rf = select i1 " + p + "s8, float 1.000000e+00, float 0.000000e+00");
    return p + "rf";
  };

  auto emit_border_f32 = [&](const std::string &ind, const std::string &p, const std::string &sr0,
                             const std::string &vff, const std::string &vswz, std::string out_ch[4]) {
    used_binary_f = true;
    out.push_back(ind + p + "cm0 = lshr i32 " + vff + ", 16");
    out.push_back(ind + p + "cm = and i32 " + p + "cm0, 15");
    out.push_back(ind + p + "rk0 = lshr i32 " + vff + ", 20");
    out.push_back(ind + p + "rk = and i32 " + p + "rk0, 15");
    out.push_back(ind + p + "is_un = icmp eq i32 " + p + "rk, 1");
    out.push_back(ind + p + "is_sn = icmp eq i32 " + p + "rk, 2");
    out.push_back(ind + p + "is_hf = icmp eq i32 " + p + "rk, 3");
    out.push_back(ind + p + "is_uf = icmp eq i32 " + p + "rk, 6");
    std::string raw_c[4];
    for (int c = 0; c < 4; c++) {
      const std::string cs = std::to_string(c);
      out.push_back(ind + p + "bi" + cs + " = extractvalue %dx.types.ResRet.i32 " + sr0 + ", " + cs);
      out.push_back(ind + p + "bf" + cs + " = bitcast i32 " + p + "bi" + cs + " to float");
      out.push_back(ind + p + "u0_" + cs + " = call float @dx.op.binary.f32(i32 35, float " + p + "bf" + cs + ", float 0.000000e+00)");
      out.push_back(ind + p + "un_" + cs + " = call float @dx.op.binary.f32(i32 36, float " + p + "u0_" + cs + ", float 1.000000e+00)");
      out.push_back(ind + p + "s0_" + cs + " = call float @dx.op.binary.f32(i32 35, float " + p + "bf" + cs + ", float -1.000000e+00)");
      out.push_back(ind + p + "sn_" + cs + " = call float @dx.op.binary.f32(i32 36, float " + p + "s0_" + cs + ", float 1.000000e+00)");
      out.push_back(ind + p + "h0_" + cs + " = call float @dx.op.binary.f32(i32 35, float " + p + "bf" + cs + ", float 0xC0EFFC0000000000)");
      out.push_back(ind + p + "hf_" + cs + " = call float @dx.op.binary.f32(i32 36, float " + p + "h0_" + cs + ", float 0x40EFFC0000000000)");
      out.push_back(ind + p + "uf_" + cs + " = call float @dx.op.binary.f32(i32 36, float " + p + "u0_" + cs + ", float 0x40EFFC0000000000)");
      out.push_back(ind + p + "cl0_" + cs + " = select i1 " + p + "is_un, float " + p + "un_" + cs + ", float " + p + "bf" + cs);
      out.push_back(ind + p + "cl1_" + cs + " = select i1 " + p + "is_sn, float " + p + "sn_" + cs + ", float " + p + "cl0_" + cs);
      out.push_back(ind + p + "cl2_" + cs + " = select i1 " + p + "is_hf, float " + p + "hf_" + cs + ", float " + p + "cl1_" + cs);
      out.push_back(ind + p + "cl3_" + cs + " = select i1 " + p + "is_uf, float " + p + "uf_" + cs + ", float " + p + "cl2_" + cs);
      out.push_back(ind + p + "hb_" + cs + " = and i32 " + p + "cm, " + std::to_string(1 << c));
      out.push_back(ind + p + "hc_" + cs + " = icmp ne i32 " + p + "hb_" + cs + ", 0");
      const char *defv = (c == 3) ? "1.000000e+00" : "0.000000e+00";
      out.push_back(ind + p + "rc_" + cs + " = select i1 " + p + "hc_" + cs + ", float " + p + "cl3_" + cs + ", float " + defv);
      raw_c[c] = p + "rc_" + cs;
    }
    for (int c = 0; c < 4; c++) {
      const std::string cs = std::to_string(c);
      out.push_back(ind + p + "sws_" + cs + " = lshr i32 " + vswz + ", " + std::to_string(c * 3));
      out.push_back(ind + p + "sw_" + cs + " = and i32 " + p + "sws_" + cs + ", 7");
      out.push_back(ind + p + "k1_" + cs + " = icmp eq i32 " + p + "sw_" + cs + ", 1");
      out.push_back(ind + p + "k2_" + cs + " = icmp eq i32 " + p + "sw_" + cs + ", 2");
      out.push_back(ind + p + "k3_" + cs + " = icmp eq i32 " + p + "sw_" + cs + ", 3");
      out.push_back(ind + p + "k4_" + cs + " = icmp eq i32 " + p + "sw_" + cs + ", 4");
      out.push_back(ind + p + "k5_" + cs + " = icmp eq i32 " + p + "sw_" + cs + ", 5");
      out.push_back(ind + p + "v1_" + cs + " = select i1 " + p + "k1_" + cs + ", float " + raw_c[1] + ", float " + raw_c[0]);
      out.push_back(ind + p + "v2_" + cs + " = select i1 " + p + "k2_" + cs + ", float " + raw_c[2] + ", float " + p + "v1_" + cs);
      out.push_back(ind + p + "v3_" + cs + " = select i1 " + p + "k3_" + cs + ", float " + raw_c[3] + ", float " + p + "v2_" + cs);
      out.push_back(ind + p + "v4_" + cs + " = select i1 " + p + "k4_" + cs + ", float 0.000000e+00, float " + p + "v3_" + cs);
      out.push_back(ind + p + "v5_" + cs + " = select i1 " + p + "k5_" + cs + ", float 1.000000e+00, float " + p + "v4_" + cs);
      out_ch[c] = p + "v5_" + cs;
    }
  };

  auto emit_border_i32 = [&](const std::string &ind, const std::string &p, const std::string &sr0,
                             const std::string &spkd, const std::string &vff, const std::string &vswz,
                             std::string out_ch[4]) {
    out.push_back(ind + p + "cm0 = lshr i32 " + vff + ", 16");
    out.push_back(ind + p + "cm = and i32 " + p + "cm0, 15");
    out.push_back(ind + p + "rk0 = lshr i32 " + vff + ", 20");
    out.push_back(ind + p + "rk = and i32 " + p + "rk0, 15");
    out.push_back(ind + p + "is_si = icmp eq i32 " + p + "rk, 5");
    out.push_back(ind + p + "ub0 = and i32 " + spkd + ", 16777216");
    out.push_back(ind + p + "is_ub = icmp ne i32 " + p + "ub0, 0");
    std::string raw_c[4];
    for (int c = 0; c < 4; c++) {
      const std::string cs = std::to_string(c);
      out.push_back(ind + p + "bi" + cs + " = extractvalue %dx.types.ResRet.i32 " + sr0 + ", " + cs);
      out.push_back(ind + p + "bf" + cs + " = bitcast i32 " + p + "bi" + cs + " to float");
      out.push_back(ind + p + "fu" + cs + " = fptoui float " + p + "bf" + cs + " to i32");
      out.push_back(ind + p + "fs" + cs + " = fptosi float " + p + "bf" + cs + " to i32");
      out.push_back(ind + p + "fi" + cs + " = select i1 " + p + "is_si, i32 " + p + "fs" + cs + ", i32 " + p + "fu" + cs);
      out.push_back(ind + p + "bv" + cs + " = select i1 " + p + "is_ub, i32 " + p + "bi" + cs + ", i32 " + p + "fi" + cs);
      out.push_back(ind + p + "hb_" + cs + " = and i32 " + p + "cm, " + std::to_string(1 << c));
      out.push_back(ind + p + "hc_" + cs + " = icmp ne i32 " + p + "hb_" + cs + ", 0");
      const char *defv = (c == 3) ? "1" : "0";
      out.push_back(ind + p + "rc_" + cs + " = select i1 " + p + "hc_" + cs + ", i32 " + p + "bv" + cs + ", i32 " + defv);
      raw_c[c] = p + "rc_" + cs;
    }
    for (int c = 0; c < 4; c++) {
      const std::string cs = std::to_string(c);
      out.push_back(ind + p + "sws_" + cs + " = lshr i32 " + vswz + ", " + std::to_string(c * 3));
      out.push_back(ind + p + "sw_" + cs + " = and i32 " + p + "sws_" + cs + ", 7");
      out.push_back(ind + p + "k1_" + cs + " = icmp eq i32 " + p + "sw_" + cs + ", 1");
      out.push_back(ind + p + "k2_" + cs + " = icmp eq i32 " + p + "sw_" + cs + ", 2");
      out.push_back(ind + p + "k3_" + cs + " = icmp eq i32 " + p + "sw_" + cs + ", 3");
      out.push_back(ind + p + "k4_" + cs + " = icmp eq i32 " + p + "sw_" + cs + ", 4");
      out.push_back(ind + p + "k5_" + cs + " = icmp eq i32 " + p + "sw_" + cs + ", 5");
      out.push_back(ind + p + "v1_" + cs + " = select i1 " + p + "k1_" + cs + ", i32 " + raw_c[1] + ", i32 " + raw_c[0]);
      out.push_back(ind + p + "v2_" + cs + " = select i1 " + p + "k2_" + cs + ", i32 " + raw_c[2] + ", i32 " + p + "v1_" + cs);
      out.push_back(ind + p + "v3_" + cs + " = select i1 " + p + "k3_" + cs + ", i32 " + raw_c[3] + ", i32 " + p + "v2_" + cs);
      out.push_back(ind + p + "v4_" + cs + " = select i1 " + p + "k4_" + cs + ", i32 0, i32 " + p + "v3_" + cs);
      out.push_back(ind + p + "v5_" + cs + " = select i1 " + p + "k5_" + cs + ", i32 1, i32 " + p + "v4_" + cs);
      out_ch[c] = p + "v5_" + cs;
    }
  };

  auto emit_tex_load = [&](const std::string &ind, const std::string &dst, bool is_i32, uint32_t kind,
                           const std::string &th, const std::string &mip,
                           const std::string &cx, const std::string &cy, const std::string &cz,
                           const std::string &sl) {
    const std::string ty = is_i32 ? "i32" : "f32";
    if (is_i32) used_tload_i32 = true; else used_tload_f32 = true;
    std::string a0 = cx, a1 = "undef", a2 = "undef", o0 = "0", o1 = "undef", o2 = "undef";
    if (kind == 6u) { a1 = sl; }
    else if (kind == 2u) { a1 = cy; o1 = "0"; }
    else if (kind == 7u) { a1 = cy; a2 = sl; o1 = "0"; }
    else if (kind == 4u) { a1 = cy; a2 = cz; o1 = "0"; o2 = "0"; }
    out.push_back(ind + dst + " = call %dx.types.ResRet." + ty + " @dx.op.textureLoad." + ty +
                  "(i32 66, %dx.types.Handle " + th + ", i32 " + mip + ", i32 " + a0 + ", i32 " + a1 +
                  ", i32 " + a2 + ", i32 " + o0 + ", i32 " + o1 + ", i32 " + o2 + ")");
  };

  auto emit_cube_tap = [&](const std::string &ind, const std::string &p, const std::string &th, const std::string &sh,
                           const std::string &face, const std::string &tx, const std::string &ty,
                           const std::string &mwf, const std::string &mhf, const std::string &mf) -> std::string {
    used_slevel_f32 = true;
    out.push_back(ind + p + "txf = sitofp i32 " + tx + " to float");
    out.push_back(ind + p + "tyf = sitofp i32 " + ty + " to float");
    out.push_back(ind + p + "txh = fadd float " + p + "txf, 5.000000e-01");
    out.push_back(ind + p + "tyh = fadd float " + p + "tyf, 5.000000e-01");
    out.push_back(ind + p + "fu = fdiv float " + p + "txh, " + mwf);
    out.push_back(ind + p + "fv = fdiv float " + p + "tyh, " + mhf);
    out.push_back(ind + p + "fu2 = fmul float " + p + "fu, 2.000000e+00");
    out.push_back(ind + p + "fv2 = fmul float " + p + "fv, 2.000000e+00");
    out.push_back(ind + p + "sc = fsub float " + p + "fu2, 1.000000e+00");
    out.push_back(ind + p + "tc = fsub float " + p + "fv2, 1.000000e+00");
    out.push_back(ind + p + "nsc = fsub float 0.000000e+00, " + p + "sc");
    out.push_back(ind + p + "ntc = fsub float 0.000000e+00, " + p + "tc");
    out.push_back(ind + p + "f0 = icmp eq i32 " + face + ", 0");
    out.push_back(ind + p + "f1 = icmp eq i32 " + face + ", 1");
    out.push_back(ind + p + "f2 = icmp eq i32 " + face + ", 2");
    out.push_back(ind + p + "f3 = icmp eq i32 " + face + ", 3");
    out.push_back(ind + p + "f4 = icmp eq i32 " + face + ", 4");
    out.push_back(ind + p + "f5 = icmp eq i32 " + face + ", 5");
    out.push_back(ind + p + "rx0 = select i1 " + p + "f5, float " + p + "nsc, float " + p + "sc");
    out.push_back(ind + p + "rx1 = select i1 " + p + "f1, float -1.000000e+00, float " + p + "rx0");
    out.push_back(ind + p + "rx = select i1 " + p + "f0, float 1.000000e+00, float " + p + "rx1");
    out.push_back(ind + p + "ry0 = select i1 " + p + "f3, float -1.000000e+00, float " + p + "ntc");
    out.push_back(ind + p + "ry = select i1 " + p + "f2, float 1.000000e+00, float " + p + "ry0");
    out.push_back(ind + p + "rz0 = select i1 " + p + "f3, float " + p + "ntc, float " + p + "tc");
    out.push_back(ind + p + "rz1 = select i1 " + p + "f1, float " + p + "sc, float " + p + "rz0");
    out.push_back(ind + p + "rz2 = select i1 " + p + "f0, float " + p + "nsc, float " + p + "rz1");
    out.push_back(ind + p + "rz3 = select i1 " + p + "f5, float -1.000000e+00, float " + p + "rz2");
    out.push_back(ind + p + "rz = select i1 " + p + "f4, float 1.000000e+00, float " + p + "rz3");
    out.push_back(ind + p + "res = call %dx.types.ResRet.f32 @dx.op.sampleLevel.f32(i32 62, %dx.types.Handle " + th +
                  ", %dx.types.Handle " + sh + ", float " + p + "rx, float " + p + "ry, float " + p + "rz, float undef, "
                  "i32 undef, i32 undef, i32 undef, float " + mf + ")");
    return p + "res";
  };

  auto emit_cube_project = [&](const std::string &ind, const std::string &p,
                               const std::string &dx, const std::string &dy, const std::string &dz,
                               std::string &out_face, std::string &out_u, std::string &out_v) {
    used_unary_f = true;
    out.push_back(ind + p + "ax = call float @dx.op.unary.f32(i32 6, float " + dx + ")");
    out.push_back(ind + p + "ay = call float @dx.op.unary.f32(i32 6, float " + dy + ")");
    out.push_back(ind + p + "az = call float @dx.op.unary.f32(i32 6, float " + dz + ")");
    out.push_back(ind + p + "xy = fcmp oge float " + p + "ax, " + p + "ay");
    out.push_back(ind + p + "xz = fcmp oge float " + p + "ax, " + p + "az");
    out.push_back(ind + p + "isx = and i1 " + p + "xy, " + p + "xz");
    out.push_back(ind + p + "yz = fcmp oge float " + p + "ay, " + p + "az");
    out.push_back(ind + p + "nix = xor i1 " + p + "isx, true");
    out.push_back(ind + p + "isy = and i1 " + p + "nix, " + p + "yz");
    out.push_back(ind + p + "px = fcmp oge float " + dx + ", 0.000000e+00");
    out.push_back(ind + p + "py = fcmp oge float " + dy + ", 0.000000e+00");
    out.push_back(ind + p + "pz = fcmp oge float " + dz + ", 0.000000e+00");
    out.push_back(ind + p + "ma0 = select i1 " + p + "isy, float " + p + "ay, float " + p + "az");
    out.push_back(ind + p + "ma = select i1 " + p + "isx, float " + p + "ax, float " + p + "ma0");
    out.push_back(ind + p + "ndx = fsub float 0.000000e+00, " + dx);
    out.push_back(ind + p + "ndy = fsub float 0.000000e+00, " + dy);
    out.push_back(ind + p + "ndz = fsub float 0.000000e+00, " + dz);
    out.push_back(ind + p + "scx = select i1 " + p + "px, float " + p + "ndz, float " + dz);
    out.push_back(ind + p + "scz = select i1 " + p + "pz, float " + dx + ", float " + p + "ndx");
    out.push_back(ind + p + "sc0 = select i1 " + p + "isy, float " + dx + ", float " + p + "scz");
    out.push_back(ind + p + "sc = select i1 " + p + "isx, float " + p + "scx, float " + p + "sc0");
    out.push_back(ind + p + "tcy = select i1 " + p + "py, float " + dz + ", float " + p + "ndz");
    out.push_back(ind + p + "tc0 = select i1 " + p + "isy, float " + p + "tcy, float " + p + "ndy");
    out.push_back(ind + p + "tc = select i1 " + p + "isx, float " + p + "ndy, float " + p + "tc0");
    out.push_back(ind + p + "fx = select i1 " + p + "px, i32 0, i32 1");
    out.push_back(ind + p + "fy = select i1 " + p + "py, i32 2, i32 3");
    out.push_back(ind + p + "fz = select i1 " + p + "pz, i32 4, i32 5");
    out.push_back(ind + p + "fc0 = select i1 " + p + "isy, i32 " + p + "fy, i32 " + p + "fz");
    out.push_back(ind + p + "fc = select i1 " + p + "isx, i32 " + p + "fx, i32 " + p + "fc0");
    out.push_back(ind + p + "u0 = fdiv float " + p + "sc, " + p + "ma");
    out.push_back(ind + p + "v0 = fdiv float " + p + "tc, " + p + "ma");
    out.push_back(ind + p + "u1 = fadd float " + p + "u0, 1.000000e+00");
    out.push_back(ind + p + "v1 = fadd float " + p + "v0, 1.000000e+00");
    out.push_back(ind + p + "fu = fmul float " + p + "u1, 5.000000e-01");
    out.push_back(ind + p + "fv = fmul float " + p + "v1, 5.000000e-01");
    out_face = p + "fc";
    out_u = p + "fu";
    out_v = p + "fv";
  };

  auto emit_prolog_lines = [&](const std::string &ind) {
    if (emitted_prolog) return;
    emitted_prolog = true;
    if (is_sm66) {
      out.push_back(ind + "%__ss_cb0 = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 " +
                    std::to_string(D3DMTL_SIDECAR_SPACE) + ", i8 2 }, i32 0, i1 false)");
      out.push_back(ind + "%__ss_cb = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %__ss_cb0, %dx.types.ResourceProperties { i32 13, i32 256 })");
      for (int k = 0; k < 4; k++) {
        std::string ks = std::to_string(k);
        out.push_back(ind + "%__ss_t" + ks + "a = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 " + ks + ", i32 " + ks + ", i32 " +
                      std::to_string(D3DMTL_SIDECAR_SPACE) + ", i8 0 }, i32 " + ks + ", i1 false)");
        out.push_back(ind + "%__ss_t" + ks + " = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %__ss_t" + ks + "a, %dx.types.ResourceProperties { i32 11, i32 0 })");
      }
    } else {
      out.push_back(ind + "%__ss_cb = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 " + std::to_string(cb_rid) + ", i32 0, i1 false)");
      out.push_back(ind + "%__ss_t0 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 " + std::to_string(t0_rid) + ", i32 0, i1 false)");
      out.push_back(ind + "%__ss_t1 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 " + std::to_string(t1_rid) + ", i32 1, i1 false)");
      out.push_back(ind + "%__ss_t2 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 " + std::to_string(t2_rid) + ", i32 2, i1 false)");
      out.push_back(ind + "%__ss_t3 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 " + std::to_string(t3_rid) + ", i32 3, i1 false)");
    }
  };

  for (size_t li = 0; li < lines.size(); li++) {
    const std::string &l = lines[li];
    if (!in_entry && l.rfind("define ", 0) == 0 && l.find('{') != std::string::npos) {
      in_entry = true;
      orig_bb = "0";
      out.push_back(l);
      continue;
    }
    if (in_entry && l == "}") {
      in_entry = false;
      out.push_back(l);
      continue;
    }
    if (in_entry) {
      std::string lbl;
      if (extract_block_label(l, lbl)) {
        orig_bb = lbl;
        out.push_back(l);
        if (!emitted_prolog) emit_prolog_lines("  ");
        continue;
      }
      if (!emitted_prolog) emit_prolog_lines("  ");
    }

    std::smatch m;
    if (in_entry && !resret_map.empty() && l.find("extractvalue") != std::string::npos && std::regex_match(l, m, ext_rr_re)) {
      auto rit = resret_map.find(m[4].str());
      if (rit != resret_map.end()) {
        const int idx = std::atoi(m[5].str().c_str());
        if (idx >= 0 && idx < 5) {
          const std::string et = (idx == 4 || m[3].str() == "i32") ? "i32" : "float";
          const std::string &sv = rit->second[(size_t)idx];
          out.push_back(m[1].str() + m[2].str() + " = select i1 true, " + et + " " + sv + ", " + et + " " + sv);
          continue;
        }
      }
    }
    if (in_entry && l.find("@dx.op.calculateLOD.") != std::string::npos && std::regex_match(l, m, lod_re)) {
      auto f = split_ss_md(m[3].str());
      if (f.size() >= 7) {
        std::string th = strip_ty_ss(f[1]), sh = strip_ty_ss(f[2]);
        auto tit = handles.find(th), sit = handles.find(sh);
        if (tit != handles.end() && sit != handles.end() && supported_tex_kind(tit->second.kind)) {
          const SsHandleInfo &thi = tit->second;
          const SsHandleInfo &shi = sit->second;
          const std::string ind = m[1].str();
          const std::string dst = m[2].str();
          const std::string p = "%__ssl" + std::to_string(++uid) + "_";
          const std::string cu = strip_ty_ss(f[3]) == "undef" ? "0.000000e+00" : strip_ty_ss(f[3]);
          const std::string cv = strip_ty_ss(f[4]) == "undef" ? "0.000000e+00" : strip_ty_ss(f[4]);
          const std::string cw = strip_ty_ss(f[5]) == "undef" ? "0.000000e+00" : strip_ty_ss(f[5]);
          const std::string clamped_arg = strip_ty_ss(f[6]);

          used_unary_f = true;
          used_binary_f = true;
          std::string tslot = emit_slot_index(ind, thi, p + "ts");
          out.push_back(ind + p + "tbo = shl i32 " + tslot + ", 6");
          emit_raw4(ind, p + "tr0", "%__ss_t0", p + "tbo");
          out.push_back(ind + p + "tbo1 = or i32 " + p + "tbo, 16");
          emit_raw4(ind, p + "tr1", "%__ss_t0", p + "tbo1");
          out.push_back(ind + p + "tbo2 = or i32 " + p + "tbo, 32");
          emit_raw4(ind, p + "tr2", "%__ss_t0", p + "tbo2");
          out.push_back(ind + p + "tminl_i = extractvalue %dx.types.ResRet.i32 " + p + "tr0, 2");
          out.push_back(ind + p + "subi = extractvalue %dx.types.ResRet.i32 " + p + "tr0, 3");
          out.push_back(ind + p + "rw0 = extractvalue %dx.types.ResRet.i32 " + p + "tr1, 3");
          out.push_back(ind + p + "rh0 = extractvalue %dx.types.ResRet.i32 " + p + "tr2, 0");
          out.push_back(ind + p + "rd0 = extractvalue %dx.types.ResRet.i32 " + p + "tr2, 1");
          out.push_back(ind + p + "lvl0 = and i32 " + p + "subi, 255");
          out.push_back(ind + p + "nl0 = lshr i32 " + p + "subi, 8");
          out.push_back(ind + p + "nlvl = and i32 " + p + "nl0, 255");
          out.push_back(ind + p + "tminl = bitcast i32 " + p + "tminl_i to float");

          std::string sslot = emit_slot_index(ind, shi, p + "ss");
          const std::string smp_buf = shi.is_static ? "%__ss_t3" : "%__ss_t1";
          out.push_back(ind + p + "sbo = shl i32 " + sslot + ", 6");
          out.push_back(ind + p + "sbo1 = or i32 " + p + "sbo, 16");
          emit_raw4(ind, p + "sr1", smp_buf, p + "sbo1");
          out.push_back(ind + p + "sbo2 = or i32 " + p + "sbo, 32");
          emit_raw4(ind, p + "sr2", smp_buf, p + "sbo2");
          out.push_back(ind + p + "sflt = extractvalue %dx.types.ResRet.i32 " + p + "sr1, 0");
          out.push_back(ind + p + "spkd = extractvalue %dx.types.ResRet.i32 " + p + "sr1, 1");
          out.push_back(ind + p + "sbias_i = extractvalue %dx.types.ResRet.i32 " + p + "sr1, 2");
          out.push_back(ind + p + "sminl_i = extractvalue %dx.types.ResRet.i32 " + p + "sr1, 3");
          out.push_back(ind + p + "smaxl_i = extractvalue %dx.types.ResRet.i32 " + p + "sr2, 0");
          out.push_back(ind + p + "sbias = bitcast i32 " + p + "sbias_i to float");
          out.push_back(ind + p + "sminl = bitcast i32 " + p + "sminl_i to float");
          out.push_back(ind + p + "smaxl = bitcast i32 " + p + "smaxl_i to float");
          out.push_back(ind + p + "an0 = lshr i32 " + p + "spkd, 16");
          out.push_back(ind + p + "an_i = and i32 " + p + "an0, 255");
          out.push_back(ind + p + "an_f = uitofp i32 " + p + "an_i to float");

          out.push_back(ind + p + "w_sh = lshr i32 " + p + "rw0, " + p + "lvl0");
          out.push_back(ind + p + "w_z = icmp eq i32 " + p + "w_sh, 0");
          out.push_back(ind + p + "vw0 = select i1 " + p + "w_z, i32 1, i32 " + p + "w_sh");
          out.push_back(ind + p + "h_sh = lshr i32 " + p + "rh0, " + p + "lvl0");
          out.push_back(ind + p + "h_z = icmp eq i32 " + p + "h_sh, 0");
          out.push_back(ind + p + "vh0 = select i1 " + p + "h_z, i32 1, i32 " + p + "h_sh");
          out.push_back(ind + p + "wf0 = uitofp i32 " + p + "vw0 to float");
          out.push_back(ind + p + "hf0 = uitofp i32 " + p + "vh0 to float");

          std::string u_d = cu, v_d = cv;
          if (thi.kind == 5u) {
            std::string cf;
            emit_cube_project(ind, p + "cp_", cu, cv, cw, cf, u_d, v_d);
          }
          out.push_back(ind + p + "dxu = call float @dx.op.unary.f32(i32 83, float " + u_d + ")");
          out.push_back(ind + p + "dyu = call float @dx.op.unary.f32(i32 84, float " + u_d + ")");
          out.push_back(ind + p + "txu = fmul float " + p + "dxu, " + p + "wf0");
          out.push_back(ind + p + "tyu = fmul float " + p + "dyu, " + p + "wf0");
          std::string flen;
          if (thi.kind == 1u || thi.kind == 6u) {
            out.push_back(ind + p + "lx = call float @dx.op.unary.f32(i32 6, float " + p + "txu)");
            out.push_back(ind + p + "ly = call float @dx.op.unary.f32(i32 6, float " + p + "tyu)");
            out.push_back(ind + p + "maj = call float @dx.op.binary.f32(i32 35, float " + p + "lx, float " + p + "ly)");
            flen = p + "maj";
          } else {
            out.push_back(ind + p + "dxv = call float @dx.op.unary.f32(i32 83, float " + v_d + ")");
            out.push_back(ind + p + "dyv = call float @dx.op.unary.f32(i32 84, float " + v_d + ")");
            out.push_back(ind + p + "txv = fmul float " + p + "dxv, " + p + "hf0");
            out.push_back(ind + p + "tyv = fmul float " + p + "dyv, " + p + "hf0");
            out.push_back(ind + p + "lx2 = fmul float " + p + "txu, " + p + "txu");
            out.push_back(ind + p + "lx3 = fmul float " + p + "txv, " + p + "txv");
            out.push_back(ind + p + "lx4 = fadd float " + p + "lx2, " + p + "lx3");
            out.push_back(ind + p + "ly2 = fmul float " + p + "tyu, " + p + "tyu");
            out.push_back(ind + p + "ly3 = fmul float " + p + "tyv, " + p + "tyv");
            out.push_back(ind + p + "ly4 = fadd float " + p + "ly2, " + p + "ly3");
            out.push_back(ind + p + "lx = call float @dx.op.unary.f32(i32 24, float " + p + "lx4)");
            out.push_back(ind + p + "ly = call float @dx.op.unary.f32(i32 24, float " + p + "ly4)");
            out.push_back(ind + p + "maj = call float @dx.op.binary.f32(i32 35, float " + p + "lx, float " + p + "ly)");
            out.push_back(ind + p + "d1 = fmul float " + p + "txu, " + p + "tyv");
            out.push_back(ind + p + "d2 = fmul float " + p + "txv, " + p + "tyu");
            out.push_back(ind + p + "d3 = fsub float " + p + "d1, " + p + "d2");
            out.push_back(ind + p + "det = call float @dx.op.unary.f32(i32 6, float " + p + "d3)");
            out.push_back(ind + p + "majp = call float @dx.op.binary.f32(i32 35, float " + p + "maj, float 0x39B0000000000000)");
            out.push_back(ind + p + "m_an = fdiv float " + p + "maj, " + p + "an_f");
            out.push_back(ind + p + "m_dt = fdiv float " + p + "det, " + p + "majp");
            out.push_back(ind + p + "minr = call float @dx.op.binary.f32(i32 35, float " + p + "m_an, float " + p + "m_dt)");
            out.push_back(ind + p + "fa_b = and i32 " + p + "sflt, 64");
            out.push_back(ind + p + "fa_0 = icmp ne i32 " + p + "fa_b, 0");
            out.push_back(ind + p + "fa_1 = icmp ugt i32 " + p + "an_i, 1");
            out.push_back(ind + p + "is_an = and i1 " + p + "fa_0, " + p + "fa_1");
            out.push_back(ind + p + "flen = select i1 " + p + "is_an, float " + p + "minr, float " + p + "maj");
            flen = p + "flen";
          }
          out.push_back(ind + p + "flp = call float @dx.op.binary.f32(i32 35, float " + flen + ", float 0x39B0000000000000)");
          out.push_back(ind + p + "lg = call float @dx.op.unary.f32(i32 23, float " + p + "flp)");
          out.push_back(ind + p + "uncl = fadd float " + p + "lg, " + p + "sbias");
          out.push_back(ind + p + "nl1 = sub i32 " + p + "nlvl, 1");
          out.push_back(ind + p + "nl1f = sitofp i32 " + p + "nl1 to float");
          out.push_back(ind + p + "hi_m = call float @dx.op.binary.f32(i32 36, float " + p + "nl1f, float " + p + "smaxl)");
          out.push_back(ind + p + "c0 = call float @dx.op.binary.f32(i32 36, float " + p + "uncl, float " + p + "hi_m)");
          out.push_back(ind + p + "c1 = call float @dx.op.binary.f32(i32 35, float " + p + "c0, float " + p + "sminl)");
          out.push_back(ind + p + "c2 = call float @dx.op.binary.f32(i32 35, float " + p + "c1, float 0.000000e+00)");
          out.push_back(ind + p + "clmp = call float @dx.op.binary.f32(i32 35, float " + p + "c2, float " + p + "tminl)");
          out.push_back(ind + dst + " = select i1 " + clamped_arg + ", float " + p + "clmp, float " + p + "uncl");
          count++;
          continue;
        }
      }
    }

    if (in_entry && l.find("@dx.op.textureGather") != std::string::npos && std::regex_match(l, m, gather_re)) {
      auto f = split_ss_md(m[7].str());
      if (f.size() >= 10) {
        const std::string th = strip_ty_ss(f[1]), sh = strip_ty_ss(f[2]);
        auto tit = handles.find(th), sit = handles.find(sh);
        if (tit != handles.end() && sit != handles.end() && (tit->second.kind == 2u || tit->second.kind == 7u)) {
          const SsHandleInfo &thi = tit->second;
          const SsHandleInfo &shi = sit->second;
          const std::string ind = m[1].str();
          const std::string dst = m[2].str();
          const std::string ret_ty = m[3].str();
          const std::string elem_ty = m[4].str();
          const std::string op_name = m[5].str();
          const bool is_cmp = (op_name == "textureGatherCmp");
          const bool is_i32 = (elem_ty == "i32");
          const std::string p = "%__ssg" + std::to_string(++uid) + "_";
          const std::string lbl_base = "__ssg" + std::to_string(uid) + "_";

          const std::string cu = strip_ty_ss(f[3]) == "undef" ? "0.000000e+00" : strip_ty_ss(f[3]);
          const std::string cv = strip_ty_ss(f[4]) == "undef" ? "0.000000e+00" : strip_ty_ss(f[4]);
          const std::string cw = strip_ty_ss(f[5]) == "undef" ? "0.000000e+00" : strip_ty_ss(f[5]);
          const std::string ox_raw = strip_ty_ss(f[7]) == "undef" ? "0" : strip_ty_ss(f[7]);
          const std::string oy_raw = strip_ty_ss(f[8]) == "undef" ? "0" : strip_ty_ss(f[8]);
          const std::string ch_arg = strip_ty_ss(f[9]);
          const std::string ref_arg = (is_cmp && f.size() >= 11) ? strip_ty_ss(f[10]) : "0.000000e+00";

          used_unary_f = true;
          used_binary_f = true;
          std::string tslot = emit_slot_index(ind, thi, p + "ts");
          out.push_back(ind + p + "tbo = shl i32 " + tslot + ", 6");
          emit_raw4(ind, p + "tr0", "%__ss_t0", p + "tbo");
          out.push_back(ind + p + "tbo1 = or i32 " + p + "tbo, 16");
          emit_raw4(ind, p + "tr1", "%__ss_t0", p + "tbo1");
          out.push_back(ind + p + "tbo2 = or i32 " + p + "tbo, 32");
          emit_raw4(ind, p + "tr2", "%__ss_t0", p + "tbo2");
          out.push_back(ind + p + "tbo3 = or i32 " + p + "tbo, 48");
          emit_raw4(ind, p + "tr3", "%__ss_t0", p + "tbo3");
          out.push_back(ind + p + "vff = extractvalue %dx.types.ResRet.i32 " + p + "tr0, 0");
          out.push_back(ind + p + "vswz = extractvalue %dx.types.ResRet.i32 " + p + "tr0, 1");
          out.push_back(ind + p + "tminl_i = extractvalue %dx.types.ResRet.i32 " + p + "tr0, 2");
          out.push_back(ind + p + "subi = extractvalue %dx.types.ResRet.i32 " + p + "tr0, 3");
          out.push_back(ind + p + "rw0 = extractvalue %dx.types.ResRet.i32 " + p + "tr1, 3");
          out.push_back(ind + p + "rh0 = extractvalue %dx.types.ResRet.i32 " + p + "tr2, 0");
          out.push_back(ind + p + "rd0 = extractvalue %dx.types.ResRet.i32 " + p + "tr2, 1");
          out.push_back(ind + p + "vnsl0 = extractvalue %dx.types.ResRet.i32 " + p + "tr3, 0");
          out.push_back(ind + p + "vnsl_z = icmp eq i32 " + p + "vnsl0, 0");
          out.push_back(ind + p + "vnsl = select i1 " + p + "vnsl_z, i32 " + p + "rd0, i32 " + p + "vnsl0");
          out.push_back(ind + p + "lvl0 = and i32 " + p + "subi, 255");
          out.push_back(ind + p + "nl0 = lshr i32 " + p + "subi, 8");
          out.push_back(ind + p + "nlvl = and i32 " + p + "nl0, 255");
          out.push_back(ind + p + "tminl = bitcast i32 " + p + "tminl_i to float");

          std::string sslot = emit_slot_index(ind, shi, p + "ss");
          const std::string smp_buf = shi.is_static ? "%__ss_t3" : "%__ss_t1";
          out.push_back(ind + p + "sbo = shl i32 " + sslot + ", 6");
          emit_raw4(ind, p + "sr0", smp_buf, p + "sbo");
          out.push_back(ind + p + "sbo1 = or i32 " + p + "sbo, 16");
          emit_raw4(ind, p + "sr1", smp_buf, p + "sbo1");
          out.push_back(ind + p + "spkd = extractvalue %dx.types.ResRet.i32 " + p + "sr1, 1");

          auto emit_gather_body = [&](const std::string &gp, std::string out_ch[4]) {
            out.push_back(ind + gp + "au = and i32 " + p + "spkd, 15");
            out.push_back(ind + gp + "av0 = lshr i32 " + p + "spkd, 4");
            out.push_back(ind + gp + "av = and i32 " + gp + "av0, 15");
            out.push_back(ind + gp + "cf0 = lshr i32 " + p + "spkd, 12");
            out.push_back(ind + gp + "cf = and i32 " + gp + "cf0, 15");
            out.push_back(ind + gp + "nl1 = sub i32 " + p + "nlvl, 1");
            out.push_back(ind + gp + "nl1f = sitofp i32 " + gp + "nl1 to float");
            out.push_back(ind + gp + "rm0 = fcmp oge float " + p + "tminl, 1.000000e+00");
            out.push_back(ind + gp + "rm1 = fcmp ogt float " + p + "tminl, " + gp + "nl1f");
            out.push_back(ind + gp + "remv = or i1 " + gp + "rm0, " + gp + "rm1");

            out.push_back(ind + gp + "w_sh = lshr i32 " + p + "rw0, " + p + "lvl0");
            out.push_back(ind + gp + "w_z = icmp eq i32 " + gp + "w_sh, 0");
            out.push_back(ind + gp + "mw = select i1 " + gp + "w_z, i32 1, i32 " + gp + "w_sh");
            out.push_back(ind + gp + "h_sh = lshr i32 " + p + "rh0, " + p + "lvl0");
            out.push_back(ind + gp + "h_z = icmp eq i32 " + gp + "h_sh, 0");
            out.push_back(ind + gp + "mh = select i1 " + gp + "h_z, i32 1, i32 " + gp + "h_sh");
            out.push_back(ind + gp + "mwf = uitofp i32 " + gp + "mw to float");
            out.push_back(ind + gp + "mhf = uitofp i32 " + gp + "mh to float");
            out.push_back(ind + gp + "uf0 = fmul float " + cu + ", " + gp + "mwf");
            out.push_back(ind + gp + "vf0 = fmul float " + cv + ", " + gp + "mhf");
            out.push_back(ind + gp + "uf = fsub float " + gp + "uf0, 5.000000e-01");
            out.push_back(ind + gp + "vf = fsub float " + gp + "vf0, 5.000000e-01");
            out.push_back(ind + gp + "fx = call float @dx.op.unary.f32(i32 27, float " + gp + "uf)");
            out.push_back(ind + gp + "fy = call float @dx.op.unary.f32(i32 27, float " + gp + "vf)");
            out.push_back(ind + gp + "bx0 = fptosi float " + gp + "fx to i32");
            out.push_back(ind + gp + "by0 = fptosi float " + gp + "fy to i32");
            out.push_back(ind + gp + "oxs = shl i32 " + ox_raw + ", 26");
            out.push_back(ind + gp + "ox6 = ashr i32 " + gp + "oxs, 26");
            out.push_back(ind + gp + "oys = shl i32 " + oy_raw + ", 26");
            out.push_back(ind + gp + "oy6 = ashr i32 " + gp + "oys, 26");
            out.push_back(ind + gp + "bx = add i32 " + gp + "bx0, " + gp + "ox6");
            out.push_back(ind + gp + "by = add i32 " + gp + "by0, " + gp + "oy6");

            std::string sl_arg = "0";
            if (thi.kind == 7u) {
              out.push_back(ind + gp + "wf = call float @dx.op.unary.f32(i32 26, float " + cw + ")");
              out.push_back(ind + gp + "wi0 = fptosi float " + gp + "wf to i32");
              out.push_back(ind + gp + "sd1 = sub i32 " + p + "vnsl, 1");
              out.push_back(ind + gp + "wlt = icmp slt i32 " + gp + "wi0, 0");
              out.push_back(ind + gp + "wgt = icmp sgt i32 " + gp + "wi0, " + gp + "sd1");
              out.push_back(ind + gp + "wc0 = select i1 " + gp + "wlt, i32 0, i32 " + gp + "wi0");
              out.push_back(ind + gp + "wc = select i1 " + gp + "wgt, i32 " + gp + "sd1, i32 " + gp + "wc0");
              sl_arg = gp + "wc";
            }

            std::string bch[4];
            if (is_i32) emit_border_i32(ind, gp + "bd_", p + "sr0", p + "spkd", p + "vff", p + "vswz", bch);
            else emit_border_f32(ind, gp + "bd_", p + "sr0", p + "vff", p + "vswz", bch);

            std::string bval;
            if (is_cmp) {
              bval = bch[0];
            } else {
              const std::string et = is_i32 ? "i32" : "float";
              out.push_back(ind + gp + "ch1 = icmp eq i32 " + ch_arg + ", 1");
              out.push_back(ind + gp + "ch2 = icmp eq i32 " + ch_arg + ", 2");
              out.push_back(ind + gp + "ch3 = icmp eq i32 " + ch_arg + ", 3");
              out.push_back(ind + gp + "bc1 = select i1 " + gp + "ch1, " + et + " " + bch[1] + ", " + et + " " + bch[0]);
              out.push_back(ind + gp + "bc2 = select i1 " + gp + "ch2, " + et + " " + bch[2] + ", " + et + " " + gp + "bc1");
              out.push_back(ind + gp + "bc3 = select i1 " + gp + "ch3, " + et + " " + bch[3] + ", " + et + " " + gp + "bc2");
              bval = gp + "bc3";
            }

            static const int kGO[4][2] = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
            std::string res_v[4];
            for (int t = 0; t < 4; t++) {
              const std::string tp = gp + "t" + std::to_string(t) + "_";
              std::string gx = kGO[t][0] ? (tp + "x") : (gp + "bx");
              std::string gy = kGO[t][1] ? (tp + "y") : (gp + "by");
              if (kGO[t][0]) out.push_back(ind + gx + " = add i32 " + gp + "bx, 1");
              if (kGO[t][1]) out.push_back(ind + gy + " = add i32 " + gp + "by, 1");
              std::string ox_oob, oy_oob;
              std::string ax = emit_addr(ind, tp + "ax_", gx, gp + "mw", gp + "au", ox_oob);
              std::string ay = emit_addr(ind, tp + "ay_", gy, gp + "mh", gp + "av", oy_oob);
              out.push_back(ind + tp + "oob = or i1 " + ox_oob + ", " + oy_oob);
              emit_tex_load(ind, tp + "ld", is_i32, thi.kind, th, "0", ax, ay, "0", sl_arg);
              if (is_cmp) {
                out.push_back(ind + tp + "l0 = extractvalue %dx.types.ResRet.f32 " + tp + "ld, 0");
                out.push_back(ind + tp + "tv = select i1 " + tp + "oob, float " + bval + ", float " + tp + "l0");
                out.push_back(ind + tp + "rv = select i1 " + gp + "remv, float 0.000000e+00, float " + tp + "tv");
                std::string cp_r = emit_cmp_eval(ind, tp + "cp_", gp + "cf", ref_arg, tp + "rv");
                out.push_back(ind + tp + "bnd = icmp ne i32 " + p + "rw0, 0");
                out.push_back(ind + tp + "cp_b = select i1 " + tp + "bnd, float " + cp_r + ", float 0.000000e+00");
                res_v[t] = tp + "cp_b";
              } else {
                const std::string et = is_i32 ? "i32" : "float";
                const std::string rt = is_i32 ? "%dx.types.ResRet.i32" : "%dx.types.ResRet.f32";
                out.push_back(ind + tp + "l0 = extractvalue " + rt + " " + tp + "ld, 0");
                out.push_back(ind + tp + "l1 = extractvalue " + rt + " " + tp + "ld, 1");
                out.push_back(ind + tp + "l2 = extractvalue " + rt + " " + tp + "ld, 2");
                out.push_back(ind + tp + "l3 = extractvalue " + rt + " " + tp + "ld, 3");
                out.push_back(ind + tp + "s1 = select i1 " + gp + "ch1, " + et + " " + tp + "l1, " + et + " " + tp + "l0");
                out.push_back(ind + tp + "s2 = select i1 " + gp + "ch2, " + et + " " + tp + "l2, " + et + " " + tp + "s1");
                out.push_back(ind + tp + "s3 = select i1 " + gp + "ch3, " + et + " " + tp + "l3, " + et + " " + tp + "s2");
                out.push_back(ind + tp + "tv = select i1 " + tp + "oob, " + et + " " + bval + ", " + et + " " + tp + "s3");
                const char *zv = is_i32 ? "0" : "0.000000e+00";
                out.push_back(ind + tp + "rv = select i1 " + gp + "remv, " + et + " " + zv + ", " + et + " " + tp + "tv");
                res_v[t] = tp + "rv";
              }
            }
            for (int c = 0; c < 4; c++) out_ch[c] = res_v[c];
          };

          if (is_i32) {
            std::string ec[4];
            emit_gather_body(p + "e_", ec);
            out.push_back(ind + dst + " = add i32 0, 0");
            resret_map[dst] = {ec[0], ec[1], ec[2], ec[3], "0"};
          } else {
            const bool dyn_off = (!ox_raw.empty() && ox_raw[0] == '%') || (!oy_raw.empty() && oy_raw[0] == '%');
            out.push_back(ind + p + "f_cb = and i32 " + p + "spkd, 33554432");
            out.push_back(ind + p + "ne0 = icmp ne i32 " + p + "f_cb, 0");
            out.push_back(ind + p + "ne1 = fcmp ogt float " + p + "tminl, 0.000000e+00");
            out.push_back(ind + p + "ne2 = or i1 " + p + "ne0, " + p + "ne1");
            std::string cond = dyn_off ? "true" : (p + "ne2");
            out.push_back(ind + "br i1 " + cond + ", label %" + lbl_base + "emu, label %" + lbl_base + "fast");
            out.push_back(lbl_base + "fast:");
            std::string orig_call = l;
            size_t eq_pos = orig_call.find('=');
            out.push_back(ind + p + "fr " + orig_call.substr(eq_pos));
            for (int c = 0; c < 4; c++)
              out.push_back(ind + p + "f" + std::to_string(c) + " = extractvalue " + ret_ty + " " + p + "fr, " + std::to_string(c));
            out.push_back(ind + "br label %" + lbl_base + "done");
            out.push_back(lbl_base + "emu:");
            std::string ec[4];
            emit_gather_body(p + "e_", ec);
            out.push_back(ind + "br label %" + lbl_base + "done");
            out.push_back(lbl_base + "done:");
            std::array<std::string, 5> phis = {"0", "0", "0", "0", "0"};
            for (int c = 0; c < 4; c++) {
              std::string cs = std::to_string(c);
              out.push_back(ind + p + "c" + cs + " = phi float [ " + p + "f" + cs + ", %" + lbl_base + "fast ], [ " + ec[c] + ", %" + lbl_base + "emu ]");
              phis[(size_t)c] = p + "c" + cs;
            }
            out.push_back(ind + dst + " = add i32 0, 0");
            resret_map[dst] = phis;
            block_tail[orig_bb] = lbl_base + "done";
          }
          count++;
          continue;
        }
      }
    }

    if (in_entry && l.find("@dx.op.sample") != std::string::npos && std::regex_match(l, m, sample_re)) {
      auto f = split_ss_md(m[7].str());
      if (f.size() >= 5) {
        const int opc = parse_ss_int(f[0]);
        const std::string th = strip_ty_ss(f[1]), sh = strip_ty_ss(f[2]);
        auto tit = handles.find(th), sit = handles.find(sh);
        if (tit != handles.end() && sit != handles.end() && supported_tex_kind(tit->second.kind) &&
            opc >= 60 && opc <= 65) {
          const SsHandleInfo &thi = tit->second;
          const SsHandleInfo &shi = sit->second;
          const std::string ind = m[1].str();
          const std::string dst = m[2].str();
          const std::string ret_ty = m[3].str();
          const std::string elem_ty = m[4].str();
          const bool is_i32 = (elem_ty == "i32");
          const bool is_cmp = (opc == 64 || opc == 65);
          const std::string p = "%__sss" + std::to_string(++uid) + "_";
          const std::string lbl_base = "__sss" + std::to_string(uid) + "_";

          std::vector<std::string> args;
          for (size_t k = 3; k < f.size(); k++) args.push_back(strip_ty_ss(f[k]));
          auto arg_or = [&](size_t idx, const char *def) -> std::string {
            if (idx >= args.size() || args[idx] == "undef") return def;
            return args[idx];
          };
          const std::string cu_raw = arg_or(0, "0.000000e+00");
          const std::string cv_raw = arg_or(1, "0.000000e+00");
          const std::string cw_raw = arg_or(2, "0.000000e+00");
          const std::string ox = arg_or(4, "0");
          const std::string oy = arg_or(5, "0");
          const std::string oz = arg_or(6, "0");
          const std::string cmp_ref = is_cmp ? arg_or(7, "0.000000e+00") : "0.000000e+00";

          used_unary_f = true;
          used_binary_f = true;

          std::string cu = cu_raw, cv = cv_raw, cube_face = "0";
          if (thi.kind == 5u) {
            emit_cube_project(ind, p + "cp_", cu_raw, cv_raw, cw_raw, cube_face, cu, cv);
          }

          std::string ddx_u = "0.000000e+00", ddx_v = "0.000000e+00", ddx_w = "0.000000e+00";
          std::string ddy_u = "0.000000e+00", ddy_v = "0.000000e+00", ddy_w = "0.000000e+00";
          const bool needs_imp_deriv = (opc == 60 || opc == 61 || opc == 64);
          const bool has_imp_deriv = is_ps || (is_cs && is_sm66);
          if (needs_imp_deriv && has_imp_deriv) {
            const char *dx_op = is_ps ? "83" : "85";
            const char *dy_op = is_ps ? "84" : "86";
            out.push_back(ind + p + "dxu = call float @dx.op.unary.f32(i32 " + dx_op + ", float " + cu + ")");
            out.push_back(ind + p + "dyu = call float @dx.op.unary.f32(i32 " + dy_op + ", float " + cu + ")");
            ddx_u = p + "dxu"; ddy_u = p + "dyu";
            if (thi.kind != 1u && thi.kind != 6u) {
              out.push_back(ind + p + "dxv = call float @dx.op.unary.f32(i32 " + dx_op + ", float " + cv + ")");
              out.push_back(ind + p + "dyv = call float @dx.op.unary.f32(i32 " + dy_op + ", float " + cv + ")");
              ddx_v = p + "dxv"; ddy_v = p + "dyv";
            }
            if (thi.kind == 4u) {
              out.push_back(ind + p + "dxw = call float @dx.op.unary.f32(i32 " + dx_op + ", float " + cw_raw + ")");
              out.push_back(ind + p + "dyw = call float @dx.op.unary.f32(i32 " + dy_op + ", float " + cw_raw + ")");
              ddx_w = p + "dxw"; ddy_w = p + "dyw";
            }
          } else if (opc == 63) {
            ddx_u = arg_or(7, "0.000000e+00");
            ddx_v = arg_or(8, "0.000000e+00");
            ddx_w = arg_or(9, "0.000000e+00");
            ddy_u = arg_or(10, "0.000000e+00");
            ddy_v = arg_or(11, "0.000000e+00");
            ddy_w = arg_or(12, "0.000000e+00");
          }

          std::string tslot = emit_slot_index(ind, thi, p + "ts");
          out.push_back(ind + p + "tbo = shl i32 " + tslot + ", 6");
          emit_raw4(ind, p + "tr0", "%__ss_t0", p + "tbo");
          out.push_back(ind + p + "tbo1 = or i32 " + p + "tbo, 16");
          emit_raw4(ind, p + "tr1", "%__ss_t0", p + "tbo1");
          out.push_back(ind + p + "tbo2 = or i32 " + p + "tbo, 32");
          emit_raw4(ind, p + "tr2", "%__ss_t0", p + "tbo2");
          out.push_back(ind + p + "tbo3 = or i32 " + p + "tbo, 48");
          emit_raw4(ind, p + "tr3", "%__ss_t0", p + "tbo3");
          out.push_back(ind + p + "vff = extractvalue %dx.types.ResRet.i32 " + p + "tr0, 0");
          out.push_back(ind + p + "vswz = extractvalue %dx.types.ResRet.i32 " + p + "tr0, 1");
          out.push_back(ind + p + "tminl_i = extractvalue %dx.types.ResRet.i32 " + p + "tr0, 2");
          out.push_back(ind + p + "subi = extractvalue %dx.types.ResRet.i32 " + p + "tr0, 3");
          out.push_back(ind + p + "rw0 = extractvalue %dx.types.ResRet.i32 " + p + "tr1, 3");
          out.push_back(ind + p + "rh0 = extractvalue %dx.types.ResRet.i32 " + p + "tr2, 0");
          out.push_back(ind + p + "rd0 = extractvalue %dx.types.ResRet.i32 " + p + "tr2, 1");
          out.push_back(ind + p + "vnsl0 = extractvalue %dx.types.ResRet.i32 " + p + "tr3, 0");
          out.push_back(ind + p + "vnsl_z = icmp eq i32 " + p + "vnsl0, 0");
          out.push_back(ind + p + "vnsl = select i1 " + p + "vnsl_z, i32 " + p + "rd0, i32 " + p + "vnsl0");
          out.push_back(ind + p + "lvl0 = and i32 " + p + "subi, 255");
          out.push_back(ind + p + "nl0 = lshr i32 " + p + "subi, 8");
          out.push_back(ind + p + "nlvl = and i32 " + p + "nl0, 255");
          out.push_back(ind + p + "tminl = bitcast i32 " + p + "tminl_i to float");

          std::string sslot = emit_slot_index(ind, shi, p + "ss");
          const std::string smp_buf = shi.is_static ? "%__ss_t3" : "%__ss_t1";
          out.push_back(ind + p + "sbo = shl i32 " + sslot + ", 6");
          emit_raw4(ind, p + "sr0", smp_buf, p + "sbo");
          out.push_back(ind + p + "sbo1 = or i32 " + p + "sbo, 16");
          emit_raw4(ind, p + "sr1", smp_buf, p + "sbo1");
          out.push_back(ind + p + "sbo2 = or i32 " + p + "sbo, 32");
          emit_raw4(ind, p + "sr2", smp_buf, p + "sbo2");
          out.push_back(ind + p + "sflt = extractvalue %dx.types.ResRet.i32 " + p + "sr1, 0");
          out.push_back(ind + p + "spkd = extractvalue %dx.types.ResRet.i32 " + p + "sr1, 1");
          out.push_back(ind + p + "sbias_i = extractvalue %dx.types.ResRet.i32 " + p + "sr1, 2");
          out.push_back(ind + p + "sminl_i = extractvalue %dx.types.ResRet.i32 " + p + "sr1, 3");
          out.push_back(ind + p + "smaxl_i = extractvalue %dx.types.ResRet.i32 " + p + "sr2, 0");
          out.push_back(ind + p + "sbias = bitcast i32 " + p + "sbias_i to float");
          out.push_back(ind + p + "sminl = bitcast i32 " + p + "sminl_i to float");
          out.push_back(ind + p + "smaxl = bitcast i32 " + p + "smaxl_i to float");

          auto emit_compute_lod = [&](const std::string &lp, std::string &out_lc, std::string &out_elod,
                                      std::string &out_nl1f, std::string &out_nl1) {
            out.push_back(ind + lp + "w_sh = lshr i32 " + p + "rw0, " + p + "lvl0");
            out.push_back(ind + lp + "w_z = icmp eq i32 " + lp + "w_sh, 0");
            out.push_back(ind + lp + "vw0 = select i1 " + lp + "w_z, i32 1, i32 " + lp + "w_sh");
            out.push_back(ind + lp + "h_sh = lshr i32 " + p + "rh0, " + p + "lvl0");
            out.push_back(ind + lp + "h_z = icmp eq i32 " + lp + "h_sh, 0");
            out.push_back(ind + lp + "vh0 = select i1 " + lp + "h_z, i32 1, i32 " + lp + "h_sh");
            out.push_back(ind + lp + "d_sh = lshr i32 " + p + "rd0, " + p + "lvl0");
            out.push_back(ind + lp + "d_z = icmp eq i32 " + lp + "d_sh, 0");
            out.push_back(ind + lp + "vd0 = select i1 " + lp + "d_z, i32 1, i32 " + lp + "d_sh");
            out.push_back(ind + lp + "wf0 = uitofp i32 " + lp + "vw0 to float");
            out.push_back(ind + lp + "hf0 = uitofp i32 " + lp + "vh0 to float");
            out.push_back(ind + lp + "df0 = uitofp i32 " + lp + "vd0 to float");
            out.push_back(ind + lp + "an0 = lshr i32 " + p + "spkd, 16");
            out.push_back(ind + lp + "an_i = and i32 " + lp + "an0, 255");
            out.push_back(ind + lp + "an_f = uitofp i32 " + lp + "an_i to float");

            std::string raw_lod = "0.000000e+00";
            std::string inst_clamp = "undef";
            if (opc == 62) {
              std::string l_arg = arg_or(7, "0.000000e+00");
              out.push_back(ind + lp + "lb = fadd float " + l_arg + ", " + p + "sbias");
              raw_lod = lp + "lb";
            } else if (opc == 65) {
              raw_lod = p + "sbias";
            } else {
              if (opc == 60 && args.size() > 7) inst_clamp = args[7];
              if (opc == 61 && args.size() > 8) inst_clamp = args[8];
              if (opc == 63 && args.size() > 13) inst_clamp = args[13];
              if (opc == 64 && args.size() > 8) inst_clamp = args[8];
              if (needs_imp_deriv && !has_imp_deriv) {
                raw_lod = p + "sbias";
              } else {
                out.push_back(ind + lp + "txu = fmul float " + ddx_u + ", " + lp + "wf0");
                out.push_back(ind + lp + "tyu = fmul float " + ddy_u + ", " + lp + "wf0");
                std::string flen;
                if (thi.kind == 1u || thi.kind == 6u) {
                  out.push_back(ind + lp + "lx = call float @dx.op.unary.f32(i32 6, float " + lp + "txu)");
                  out.push_back(ind + lp + "ly = call float @dx.op.unary.f32(i32 6, float " + lp + "tyu)");
                  out.push_back(ind + lp + "maj = call float @dx.op.binary.f32(i32 35, float " + lp + "lx, float " + lp + "ly)");
                  flen = lp + "maj";
                } else if (thi.kind == 4u) {
                  out.push_back(ind + lp + "txv = fmul float " + ddx_v + ", " + lp + "hf0");
                  out.push_back(ind + lp + "tyv = fmul float " + ddy_v + ", " + lp + "hf0");
                  out.push_back(ind + lp + "txw = fmul float " + ddx_w + ", " + lp + "df0");
                  out.push_back(ind + lp + "tyw = fmul float " + ddy_w + ", " + lp + "df0");
                  out.push_back(ind + lp + "lx2 = fmul float " + lp + "txu, " + lp + "txu");
                  out.push_back(ind + lp + "lx3 = fmul float " + lp + "txv, " + lp + "txv");
                  out.push_back(ind + lp + "lx4 = fmul float " + lp + "txw, " + lp + "txw");
                  out.push_back(ind + lp + "lx5 = fadd float " + lp + "lx2, " + lp + "lx3");
                  out.push_back(ind + lp + "lx6 = fadd float " + lp + "lx5, " + lp + "lx4");
                  out.push_back(ind + lp + "ly2 = fmul float " + lp + "tyu, " + lp + "tyu");
                  out.push_back(ind + lp + "ly3 = fmul float " + lp + "tyv, " + lp + "tyv");
                  out.push_back(ind + lp + "ly4 = fmul float " + lp + "tyw, " + lp + "tyw");
                  out.push_back(ind + lp + "ly5 = fadd float " + lp + "ly2, " + lp + "ly3");
                  out.push_back(ind + lp + "ly6 = fadd float " + lp + "ly5, " + lp + "ly4");
                  out.push_back(ind + lp + "lx = call float @dx.op.unary.f32(i32 24, float " + lp + "lx6)");
                  out.push_back(ind + lp + "ly = call float @dx.op.unary.f32(i32 24, float " + lp + "ly6)");
                  out.push_back(ind + lp + "maj = call float @dx.op.binary.f32(i32 35, float " + lp + "lx, float " + lp + "ly)");
                  flen = lp + "maj";
                } else {
                  out.push_back(ind + lp + "txv = fmul float " + ddx_v + ", " + lp + "hf0");
                  out.push_back(ind + lp + "tyv = fmul float " + ddy_v + ", " + lp + "hf0");
                  out.push_back(ind + lp + "lx2 = fmul float " + lp + "txu, " + lp + "txu");
                  out.push_back(ind + lp + "lx3 = fmul float " + lp + "txv, " + lp + "txv");
                  out.push_back(ind + lp + "lx4 = fadd float " + lp + "lx2, " + lp + "lx3");
                  out.push_back(ind + lp + "ly2 = fmul float " + lp + "tyu, " + lp + "tyu");
                  out.push_back(ind + lp + "ly3 = fmul float " + lp + "tyv, " + lp + "tyv");
                  out.push_back(ind + lp + "ly4 = fadd float " + lp + "ly2, " + lp + "ly3");
                  out.push_back(ind + lp + "lx = call float @dx.op.unary.f32(i32 24, float " + lp + "lx4)");
                  out.push_back(ind + lp + "ly = call float @dx.op.unary.f32(i32 24, float " + lp + "ly4)");
                  out.push_back(ind + lp + "maj = call float @dx.op.binary.f32(i32 35, float " + lp + "lx, float " + lp + "ly)");
                  out.push_back(ind + lp + "d1 = fmul float " + lp + "txu, " + lp + "tyv");
                  out.push_back(ind + lp + "d2 = fmul float " + lp + "txv, " + lp + "tyu");
                  out.push_back(ind + lp + "d3 = fsub float " + lp + "d1, " + lp + "d2");
                  out.push_back(ind + lp + "det = call float @dx.op.unary.f32(i32 6, float " + lp + "d3)");
                  out.push_back(ind + lp + "majp = call float @dx.op.binary.f32(i32 35, float " + lp + "maj, float 0x39B0000000000000)");
                  out.push_back(ind + lp + "m_an = fdiv float " + lp + "maj, " + lp + "an_f");
                  out.push_back(ind + lp + "m_dt = fdiv float " + lp + "det, " + lp + "majp");
                  out.push_back(ind + lp + "minr = call float @dx.op.binary.f32(i32 35, float " + lp + "m_an, float " + lp + "m_dt)");
                  out.push_back(ind + lp + "fa_b = and i32 " + p + "sflt, 64");
                  out.push_back(ind + lp + "fa_0 = icmp ne i32 " + lp + "fa_b, 0");
                  out.push_back(ind + lp + "fa_1 = icmp ugt i32 " + lp + "an_i, 1");
                  out.push_back(ind + lp + "is_an = and i1 " + lp + "fa_0, " + lp + "fa_1");
                  out.push_back(ind + lp + "flen = select i1 " + lp + "is_an, float " + lp + "minr, float " + lp + "maj");
                  flen = lp + "flen";
                }
                out.push_back(ind + lp + "flp = call float @dx.op.binary.f32(i32 35, float " + flen + ", float 0x39B0000000000000)");
                out.push_back(ind + lp + "lg = call float @dx.op.unary.f32(i32 23, float " + lp + "flp)");
                out.push_back(ind + lp + "lb0 = fadd float " + lp + "lg, " + p + "sbias");
                raw_lod = lp + "lb0";
              }
              if (opc == 61 && args.size() > 7 && args[7] != "undef") {
                out.push_back(ind + lp + "lb1 = fadd float " + raw_lod + ", " + args[7]);
                raw_lod = lp + "lb1";
              }
            }
            out.push_back(ind + lp + "lc0 = call float @dx.op.binary.f32(i32 36, float " + raw_lod + ", float " + p + "smaxl)");
            out.push_back(ind + lp + "lc1 = call float @dx.op.binary.f32(i32 35, float " + lp + "lc0, float " + p + "sminl)");
            out.push_back(ind + lp + "lc2 = call float @dx.op.binary.f32(i32 35, float " + lp + "lc1, float " + p + "tminl)");
            std::string lc = lp + "lc2";
            if (inst_clamp != "undef") {
              out.push_back(ind + lp + "lc3 = call float @dx.op.binary.f32(i32 35, float " + lc + ", float " + inst_clamp + ")");
              lc = lp + "lc3";
            }
            out.push_back(ind + lp + "nl1 = sub i32 " + p + "nlvl, 1");
            out.push_back(ind + lp + "nl1f = sitofp i32 " + lp + "nl1 to float");
            out.push_back(ind + lp + "lc4 = call float @dx.op.binary.f32(i32 35, float " + lc + ", float 0.000000e+00)");
            out.push_back(ind + lp + "elod = call float @dx.op.binary.f32(i32 36, float " + lp + "lc4, float " + lp + "nl1f)");
            out_lc = lc;
            out_elod = lp + "elod";
            out_nl1f = lp + "nl1f";
            out_nl1 = lp + "nl1";
          };

          auto emit_sw_sample = [&](const std::string &sp, std::string out_ch[4]) {
            std::string lc, elod, nl1f, nl1;
            emit_compute_lod(sp + "l_", lc, elod, nl1f, nl1);

            out.push_back(ind + sp + "au = and i32 " + p + "spkd, 15");
            out.push_back(ind + sp + "av0 = lshr i32 " + p + "spkd, 4");
            out.push_back(ind + sp + "av = and i32 " + sp + "av0, 15");
            out.push_back(ind + sp + "aw0 = lshr i32 " + p + "spkd, 8");
            out.push_back(ind + sp + "aw = and i32 " + sp + "aw0, 15");
            out.push_back(ind + sp + "cf0 = lshr i32 " + p + "spkd, 12");
            out.push_back(ind + sp + "cf = and i32 " + sp + "cf0, 15");
            out.push_back(ind + sp + "rd0 = lshr i32 " + p + "sflt, 7");
            out.push_back(ind + sp + "red = and i32 " + sp + "rd0, 3");
            out.push_back(ind + sp + "is_min = icmp eq i32 " + sp + "red, 2");
            out.push_back(ind + sp + "is_max = icmp eq i32 " + sp + "red, 3");

            out.push_back(ind + sp + "fl_l = call float @dx.op.unary.f32(i32 27, float " + elod + ")");
            out.push_back(ind + sp + "frac_l = fsub float " + elod + ", " + sp + "fl_l");
            out.push_back(ind + sp + "mipl_b = and i32 " + p + "sflt, 1");
            out.push_back(ind + sp + "mipl_a = and i32 " + p + "sflt, 64");
            out.push_back(ind + sp + "mipl_o = or i32 " + sp + "mipl_b, " + sp + "mipl_a");
            out.push_back(ind + sp + "mipl = icmp ne i32 " + sp + "mipl_o, 0");
            out.push_back(ind + sp + "lp5 = fadd float " + elod + ", 5.000000e-01");
            out.push_back(ind + sp + "np_f = call float @dx.op.unary.f32(i32 27, float " + sp + "lp5)");
            out.push_back(ind + sp + "np_c = call float @dx.op.binary.f32(i32 36, float " + sp + "np_f, float " + nl1f + ")");
            out.push_back(ind + sp + "m0_lin = fptosi float " + sp + "fl_l to i32");
            out.push_back(ind + sp + "m0_pt = fptosi float " + sp + "np_c to i32");
            out.push_back(ind + sp + "m0 = select i1 " + sp + "mipl, i32 " + sp + "m0_lin, i32 " + sp + "m0_pt");
            out.push_back(ind + sp + "m1_0 = add i32 " + sp + "m0, 1");
            out.push_back(ind + sp + "m1_g = icmp sgt i32 " + sp + "m1_0, " + nl1);
            out.push_back(ind + sp + "m1 = select i1 " + sp + "m1_g, i32 " + nl1 + ", i32 " + sp + "m1_0");
            out.push_back(ind + sp + "f_nz = fcmp ogt float " + sp + "frac_l, 0.000000e+00");
            out.push_back(ind + sp + "m_ne = icmp ne i32 " + sp + "m0, " + sp + "m1");
            out.push_back(ind + sp + "u_m1a = and i1 " + sp + "mipl, " + sp + "f_nz");
            out.push_back(ind + sp + "use_m1 = and i1 " + sp + "u_m1a, " + sp + "m_ne");

            out.push_back(ind + sp + "is_mag = fcmp ole float " + lc + ", 0.000000e+00");
            out.push_back(ind + sp + "mag_b = and i32 " + p + "sflt, 4");
            out.push_back(ind + sp + "min_b = and i32 " + p + "sflt, 16");
            out.push_back(ind + sp + "ani_b = and i32 " + p + "sflt, 64");
            out.push_back(ind + sp + "f_sel = select i1 " + sp + "is_mag, i32 " + sp + "mag_b, i32 " + sp + "min_b");
            out.push_back(ind + sp + "f_or = or i32 " + sp + "f_sel, " + sp + "ani_b");
            out.push_back(ind + sp + "is_lin = icmp ne i32 " + sp + "f_or, 0");

            std::string sl_arg = "0";
            if (thi.kind == 6u || thi.kind == 7u) {
              const std::string sc_src = (thi.kind == 6u) ? cv_raw : cw_raw;
              out.push_back(ind + sp + "sf = call float @dx.op.unary.f32(i32 26, float " + sc_src + ")");
              out.push_back(ind + sp + "si0 = fptosi float " + sp + "sf to i32");
              out.push_back(ind + sp + "sd1 = sub i32 " + p + "vnsl, 1");
              out.push_back(ind + sp + "slt = icmp slt i32 " + sp + "si0, 0");
              out.push_back(ind + sp + "sgt = icmp sgt i32 " + sp + "si0, " + sp + "sd1");
              out.push_back(ind + sp + "sc0 = select i1 " + sp + "slt, i32 0, i32 " + sp + "si0");
              out.push_back(ind + sp + "sc = select i1 " + sp + "sgt, i32 " + sp + "sd1, i32 " + sp + "sc0");
              sl_arg = sp + "sc";
            }

            std::string bch[4];
            if (is_i32) emit_border_i32(ind, sp + "bd_", p + "sr0", p + "spkd", p + "vff", p + "vswz", bch);
            else emit_border_f32(ind, sp + "bd_", p + "sr0", p + "vff", p + "vswz", bch);

            if (is_i32) {
              out.push_back(ind + sp + "ma = add i32 " + p + "lvl0, " + sp + "m0");
              out.push_back(ind + sp + "mw0 = lshr i32 " + p + "rw0, " + sp + "ma");
              out.push_back(ind + sp + "mwz = icmp eq i32 " + sp + "mw0, 0");
              out.push_back(ind + sp + "mw = select i1 " + sp + "mwz, i32 1, i32 " + sp + "mw0");
              out.push_back(ind + sp + "mh0 = lshr i32 " + p + "rh0, " + sp + "ma");
              out.push_back(ind + sp + "mhz = icmp eq i32 " + sp + "mh0, 0");
              out.push_back(ind + sp + "mh = select i1 " + sp + "mhz, i32 1, i32 " + sp + "mh0");
              out.push_back(ind + sp + "mwf = uitofp i32 " + sp + "mw to float");
              out.push_back(ind + sp + "mhf = uitofp i32 " + sp + "mh to float");
              out.push_back(ind + sp + "uf = fmul float " + cu + ", " + sp + "mwf");
              out.push_back(ind + sp + "vf = fmul float " + cv + ", " + sp + "mhf");
              out.push_back(ind + sp + "pxf = call float @dx.op.unary.f32(i32 27, float " + sp + "uf)");
              out.push_back(ind + sp + "pyf = call float @dx.op.unary.f32(i32 27, float " + sp + "vf)");
              out.push_back(ind + sp + "px0 = fptosi float " + sp + "pxf to i32");
              out.push_back(ind + sp + "py0 = fptosi float " + sp + "pyf to i32");
              out.push_back(ind + sp + "px = add i32 " + sp + "px0, " + ox);
              out.push_back(ind + sp + "py = add i32 " + sp + "py0, " + oy);
              std::string oxb, oyb;
              std::string ax = emit_addr(ind, sp + "ax_", sp + "px", sp + "mw", sp + "au", oxb);
              std::string ay = emit_addr(ind, sp + "ay_", sp + "py", sp + "mh", sp + "av", oyb);
              out.push_back(ind + sp + "oob = or i1 " + oxb + ", " + oyb);
              emit_tex_load(ind, sp + "ld", true, thi.kind, th, sp + "m0", ax, ay, "0", sl_arg);
              for (int c = 0; c < 4; c++) {
                std::string cs = std::to_string(c);
                out.push_back(ind + sp + "lv" + cs + " = extractvalue %dx.types.ResRet.i32 " + sp + "ld, " + cs);
                out.push_back(ind + sp + "fv" + cs + " = select i1 " + sp + "oob, i32 " + bch[c] + ", i32 " + sp + "lv" + cs);
                out_ch[c] = sp + "fv" + cs;
              }
              return;
            }

            const int nch = is_cmp ? 1 : 4;
            auto emit_mip_sample = [&](const std::string &mp, const std::string &m_rel, std::string out_v[4]) {
              out.push_back(ind + mp + "ma = add i32 " + p + "lvl0, " + m_rel);
              out.push_back(ind + mp + "mw0 = lshr i32 " + p + "rw0, " + mp + "ma");
              out.push_back(ind + mp + "mwz = icmp eq i32 " + mp + "mw0, 0");
              out.push_back(ind + mp + "mw = select i1 " + mp + "mwz, i32 1, i32 " + mp + "mw0");
              out.push_back(ind + mp + "mh0 = lshr i32 " + p + "rh0, " + mp + "ma");
              out.push_back(ind + mp + "mhz = icmp eq i32 " + mp + "mh0, 0");
              out.push_back(ind + mp + "mh = select i1 " + mp + "mhz, i32 1, i32 " + mp + "mh0");
              out.push_back(ind + mp + "md0 = lshr i32 " + p + "rd0, " + mp + "ma");
              out.push_back(ind + mp + "mdz = icmp eq i32 " + mp + "md0, 0");
              out.push_back(ind + mp + "md = select i1 " + mp + "mdz, i32 1, i32 " + mp + "md0");
              out.push_back(ind + mp + "mwf = uitofp i32 " + mp + "mw to float");
              out.push_back(ind + mp + "mhf = uitofp i32 " + mp + "mh to float");
              out.push_back(ind + mp + "mdf = uitofp i32 " + mp + "md to float");
              out.push_back(ind + mp + "mf = sitofp i32 " + m_rel + " to float");

              auto axis_setup = [&](const std::string &ap, const std::string &coord_f, const std::string &dim_i,
                                    const std::string &dim_f, const std::string &off_i, const std::string &amode,
                                    std::string &a0, std::string &a1, std::string &oob0, std::string &oob1,
                                    std::string &w0, std::string &w1, std::string &c0, std::string &c1) {
                out.push_back(ind + ap + "uf = fmul float " + coord_f + ", " + dim_f);
                out.push_back(ind + ap + "pf = call float @dx.op.unary.f32(i32 27, float " + ap + "uf)");
                out.push_back(ind + ap + "p0 = fptosi float " + ap + "pf to i32");
                out.push_back(ind + ap + "px = add i32 " + ap + "p0, " + off_i);
                out.push_back(ind + ap + "lf0 = fsub float " + ap + "uf, 5.000000e-01");
                out.push_back(ind + ap + "lf = call float @dx.op.unary.f32(i32 27, float " + ap + "lf0)");
                out.push_back(ind + ap + "wx = fsub float " + ap + "lf0, " + ap + "lf");
                out.push_back(ind + ap + "l0a = fptosi float " + ap + "lf to i32");
                out.push_back(ind + ap + "l0 = add i32 " + ap + "l0a, " + off_i);
                out.push_back(ind + ap + "l1 = add i32 " + ap + "l0, 1");
                out.push_back(ind + ap + "x0 = select i1 " + sp + "is_lin, i32 " + ap + "l0, i32 " + ap + "px");
                a0 = emit_addr(ind, ap + "a0_", ap + "x0", dim_i, amode, oob0);
                a1 = emit_addr(ind, ap + "a1_", ap + "l1", dim_i, amode, oob1);
                out.push_back(ind + ap + "omw = fsub float 1.000000e+00, " + ap + "wx");
                out.push_back(ind + ap + "w0 = select i1 " + sp + "is_lin, float " + ap + "omw, float 1.000000e+00");
                out.push_back(ind + ap + "w1 = select i1 " + sp + "is_lin, float " + ap + "wx, float 0.000000e+00");
                out.push_back(ind + ap + "c0a = fcmp ogt float " + ap + "w0, 0.000000e+00");
                out.push_back(ind + ap + "c1a = fcmp ogt float " + ap + "w1, 0.000000e+00");
                w0 = ap + "w0"; w1 = ap + "w1"; c0 = ap + "c0a"; c1 = ap + "c1a";
              };

              std::string ax[2], oobx[2], wx[2], cx[2];
              const std::string cube_mode = (thi.kind == 5u) ? "3" : (sp + "au");
              axis_setup(mp + "x_", cu, mp + "mw", mp + "mwf", ox, cube_mode, ax[0], ax[1], oobx[0], oobx[1], wx[0], wx[1], cx[0], cx[1]);

              const int ny = (thi.kind == 1u || thi.kind == 6u) ? 1 : 2;
              const int nz = (thi.kind == 4u) ? 2 : 1;
              std::string ay[2] = {"0", "0"}, ooby[2] = {"false", "false"}, wy[2] = {"1.000000e+00", "0.000000e+00"}, cy[2] = {"true", "false"};
              if (ny == 2) {
                const std::string cube_my = (thi.kind == 5u) ? "3" : (sp + "av");
                axis_setup(mp + "y_", cv, mp + "mh", mp + "mhf", oy, cube_my, ay[0], ay[1], ooby[0], ooby[1], wy[0], wy[1], cy[0], cy[1]);
              }
              std::string az[2] = {"0", "0"}, oobz[2] = {"false", "false"}, wz[2] = {"1.000000e+00", "0.000000e+00"}, cz[2] = {"true", "false"};
              if (nz == 2) {
                axis_setup(mp + "z_", cw_raw, mp + "md", mp + "mdf", oz, sp + "aw", az[0], az[1], oobz[0], oobz[1], wz[0], wz[1], cz[0], cz[1]);
              }

              std::string sum_v[4], min_v[4], max_v[4];
              for (int c = 0; c < nch; c++) {
                sum_v[c] = "0.000000e+00";
                min_v[c] = "0x7FF0000000000000";
                max_v[c] = "0xFFF0000000000000";
              }

              int tidx = 0;
              for (int iz = 0; iz < nz; iz++)
                for (int iy = 0; iy < ny; iy++)
                  for (int ix = 0; ix < 2; ix++, tidx++) {
                    const std::string tp = mp + "t" + std::to_string(tidx) + "_";
                    std::string w_xy = wx[ix];
                    if (ny == 2) {
                      out.push_back(ind + tp + "wxy = fmul float " + wx[ix] + ", " + wy[iy]);
                      w_xy = tp + "wxy";
                    }
                    std::string w_tot = w_xy;
                    if (nz == 2) {
                      out.push_back(ind + tp + "wt = fmul float " + w_xy + ", " + wz[iz]);
                      w_tot = tp + "wt";
                    }
                    out.push_back(ind + tp + "c0 = and i1 " + cx[ix] + ", " + cy[iy]);
                    out.push_back(ind + tp + "ct = and i1 " + tp + "c0, " + cz[iz]);
                    out.push_back(ind + tp + "ob0 = or i1 " + oobx[ix] + ", " + ooby[iy]);
                    out.push_back(ind + tp + "ob = or i1 " + tp + "ob0, " + oobz[iz]);

                    std::string ld_var;
                    if (thi.kind == 5u) {
                      ld_var = emit_cube_tap(ind, tp + "cb_", th, sh, cube_face, ax[ix], ay[iy], mp + "mwf", mp + "mhf", mp + "mf");
                    } else {
                      ld_var = tp + "ld";
                      emit_tex_load(ind, ld_var, false, thi.kind, th, m_rel, ax[ix], ay[iy], az[iz], sl_arg);
                    }
                    for (int c = 0; c < nch; c++) {
                      const std::string cs = std::to_string(c);
                      out.push_back(ind + tp + "l" + cs + " = extractvalue %dx.types.ResRet.f32 " + ld_var + ", " + cs);
                      out.push_back(ind + tp + "v" + cs + " = select i1 " + tp + "ob, float " + bch[c] + ", float " + tp + "l" + cs);
                      std::string val = tp + "v" + cs;
                      if (is_cmp) {
                        std::string cp_r = emit_cmp_eval(ind, tp + "cp_", sp + "cf", cmp_ref, val);
                        out.push_back(ind + tp + "bnd = icmp ne i32 " + p + "rw0, 0");
                        out.push_back(ind + tp + "cp_b = select i1 " + tp + "bnd, float " + cp_r + ", float 0.000000e+00");
                        val = tp + "cp_b";
                      }
                      out.push_back(ind + tp + "wv" + cs + " = fmul float " + val + ", " + w_tot);
                      out.push_back(ind + tp + "sm" + cs + " = fadd float " + sum_v[c] + ", " + tp + "wv" + cs);
                      sum_v[c] = tp + "sm" + cs;
                      if (!is_cmp) {
                        out.push_back(ind + tp + "mni" + cs + " = select i1 " + tp + "ct, float " + val + ", float 0x7FF0000000000000");
                        out.push_back(ind + tp + "mn" + cs + " = call float @dx.op.binary.f32(i32 36, float " + min_v[c] + ", float " + tp + "mni" + cs + ")");
                        min_v[c] = tp + "mn" + cs;
                        out.push_back(ind + tp + "mxi" + cs + " = select i1 " + tp + "ct, float " + val + ", float 0xFFF0000000000000");
                        out.push_back(ind + tp + "mx" + cs + " = call float @dx.op.binary.f32(i32 35, float " + max_v[c] + ", float " + tp + "mxi" + cs + ")");
                        max_v[c] = tp + "mx" + cs;
                      }
                    }
                  }
              for (int c = 0; c < nch; c++) {
                if (is_cmp) {
                  out_v[c] = sum_v[c];
                } else {
                  const std::string cs = std::to_string(c);
                  out.push_back(ind + mp + "o0_" + cs + " = select i1 " + sp + "is_min, float " + min_v[c] + ", float " + sum_v[c]);
                  out.push_back(ind + mp + "o1_" + cs + " = select i1 " + sp + "is_max, float " + max_v[c] + ", float " + mp + "o0_" + cs);
                  out_v[c] = mp + "o1_" + cs;
                }
              }
            };

            std::string v0[4], v1[4];
            emit_mip_sample(sp + "m0_", sp + "m0", v0);
            emit_mip_sample(sp + "m1_", sp + "m1", v1);
            out.push_back(ind + sp + "omf = fsub float 1.000000e+00, " + sp + "frac_l");
            for (int c = 0; c < 4; c++) {
              const std::string cs = std::to_string(c);
              std::string fv;
              if (c >= nch) {
                fv = "0.000000e+00";
              } else if (is_cmp) {
                out.push_back(ind + sp + "b0_" + cs + " = fmul float " + v0[c] + ", " + sp + "omf");
                out.push_back(ind + sp + "b1_" + cs + " = fmul float " + v1[c] + ", " + sp + "frac_l");
                out.push_back(ind + sp + "bl_" + cs + " = fadd float " + sp + "b0_" + cs + ", " + sp + "b1_" + cs);
                out.push_back(ind + sp + "fv_" + cs + " = select i1 " + sp + "use_m1, float " + sp + "bl_" + cs + ", float " + v0[c]);
                fv = sp + "fv_" + cs;
              } else {
                out.push_back(ind + sp + "b0_" + cs + " = fmul float " + v0[c] + ", " + sp + "omf");
                out.push_back(ind + sp + "b1_" + cs + " = fmul float " + v1[c] + ", " + sp + "frac_l");
                out.push_back(ind + sp + "bl_" + cs + " = fadd float " + sp + "b0_" + cs + ", " + sp + "b1_" + cs);
                out.push_back(ind + sp + "mn_" + cs + " = call float @dx.op.binary.f32(i32 36, float " + v0[c] + ", float " + v1[c] + ")");
                out.push_back(ind + sp + "mx_" + cs + " = call float @dx.op.binary.f32(i32 35, float " + v0[c] + ", float " + v1[c] + ")");
                out.push_back(ind + sp + "cb0_" + cs + " = select i1 " + sp + "is_min, float " + sp + "mn_" + cs + ", float " + sp + "bl_" + cs);
                out.push_back(ind + sp + "cb1_" + cs + " = select i1 " + sp + "is_max, float " + sp + "mx_" + cs + ", float " + sp + "cb0_" + cs);
                out.push_back(ind + sp + "fv_" + cs + " = select i1 " + sp + "use_m1, float " + sp + "cb1_" + cs + ", float " + v0[c]);
                fv = sp + "fv_" + cs;
              }
              out_ch[c] = fv;
            }
          };

          if (is_i32) {
            std::string ec[4];
            emit_sw_sample(p + "e_", ec);
            out.push_back(ind + dst + " = add i32 0, 0");
            resret_map[dst] = {ec[0], ec[1], ec[2], ec[3], "0"};
          } else if (is_cmp) {
            out.push_back(ind + p + "f_sw = and i32 " + p + "spkd, 436207616");
            out.push_back(ind + p + "c0 = icmp ne i32 " + p + "f_sw, 0");
            out.push_back(ind + p + "c1 = fcmp ogt float " + p + "tminl, 0.000000e+00");
            out.push_back(ind + p + "c2 = fcmp ogt float " + p + "sminl, 0.000000e+00");
            out.push_back(ind + p + "c3 = or i1 " + p + "c0, " + p + "c1");
            out.push_back(ind + p + "c4 = or i1 " + p + "c3, " + p + "c2");
            std::string cond = (opc == 64) ? "true" : (p + "c4");
            out.push_back(ind + "br i1 " + cond + ", label %" + lbl_base + "emu, label %" + lbl_base + "fast");
            out.push_back(lbl_base + "fast:");
            size_t eq_pos = l.find('=');
            out.push_back(ind + p + "fr " + l.substr(eq_pos));
            out.push_back(ind + p + "f0 = extractvalue " + ret_ty + " " + p + "fr, 0");
            out.push_back(ind + "br label %" + lbl_base + "done");
            out.push_back(lbl_base + "emu:");
            std::string ec[4];
            emit_sw_sample(p + "e_", ec);
            out.push_back(ind + "br label %" + lbl_base + "done");
            out.push_back(lbl_base + "done:");
            out.push_back(ind + p + "c0p = phi float [ " + p + "f0, %" + lbl_base + "fast ], [ " + ec[0] + ", %" + lbl_base + "emu ]");
            out.push_back(ind + dst + " = add i32 0, 0");
            resret_map[dst] = {p + "c0p", "0.000000e+00", "0.000000e+00", "0.000000e+00", "0"};
            block_tail[orig_bb] = lbl_base + "done";
          } else {
            const bool emit_sw = !(shi.is_static && !shi.static_needs_sw);
            out.push_back(ind + p + "f_sw = and i32 " + p + "spkd, 167772160");
            out.push_back(ind + p + "do_sw = icmp ne i32 " + p + "f_sw, 0");
            out.push_back(ind + p + "f_ab = and i32 " + p + "spkd, 268435456");
            out.push_back(ind + p + "dl0 = icmp ne i32 " + p + "f_ab, 0");
            out.push_back(ind + p + "dl1 = fcmp ogt float " + p + "tminl, 0.000000e+00");
            out.push_back(ind + p + "dl2 = fcmp ogt float " + p + "sminl, 0.000000e+00");
            out.push_back(ind + p + "dl3 = fcmp olt float " + p + "smaxl, 1.000000e+03");
            out.push_back(ind + p + "dl4 = or i1 " + p + "dl0, " + p + "dl1");
            out.push_back(ind + p + "dl5 = or i1 " + p + "dl4, " + p + "dl2");
            out.push_back(ind + p + "dl6 = or i1 " + p + "dl5, " + p + "dl3");
            std::string do_lod = (opc == 61) ? "true" : (p + "dl6");

            if (emit_sw) {
              out.push_back(ind + "br i1 " + p + "do_sw, label %" + lbl_base + "sw, label %" + lbl_base + "chk");
              out.push_back(lbl_base + "chk:");
            }
            out.push_back(ind + "br i1 " + do_lod + ", label %" + lbl_base + "lod, label %" + lbl_base + "fast");
            out.push_back(lbl_base + "fast:");
            size_t eq_pos = l.find('=');
            out.push_back(ind + p + "fr " + l.substr(eq_pos));
            for (int c = 0; c < 4; c++)
              out.push_back(ind + p + "f" + std::to_string(c) + " = extractvalue " + ret_ty + " " + p + "fr, " + std::to_string(c));
            out.push_back(ind + "br label %" + lbl_base + "done");
            out.push_back(lbl_base + "lod:");
            std::string lc_l, elod_l, nl1f_l, nl1_l;
            emit_compute_lod(p + "ll_", lc_l, elod_l, nl1f_l, nl1_l);
            used_slevel_f32 = true;
            std::string c0s = args.size() > 0 ? args[0] : "undef";
            std::string c1s = args.size() > 1 ? args[1] : "undef";
            std::string c2s = args.size() > 2 ? args[2] : "undef";
            std::string c3s = args.size() > 3 ? args[3] : "undef";
            std::string o0s = args.size() > 4 ? args[4] : "undef";
            std::string o1s = args.size() > 5 ? args[5] : "undef";
            std::string o2s = args.size() > 6 ? args[6] : "undef";
            out.push_back(ind + p + "l_fl = call float @dx.op.unary.f32(i32 27, float " + elod_l + ")");
            out.push_back(ind + p + "l_fr = fsub float " + elod_l + ", " + p + "l_fl");
            out.push_back(ind + p + "l_mb = and i32 " + p + "sflt, 1");
            out.push_back(ind + p + "l_ma = and i32 " + p + "sflt, 64");
            out.push_back(ind + p + "l_mo = or i32 " + p + "l_mb, " + p + "l_ma");
            out.push_back(ind + p + "l_ml = icmp ne i32 " + p + "l_mo, 0");
            out.push_back(ind + p + "l_p5 = fadd float " + elod_l + ", 5.000000e-01");
            out.push_back(ind + p + "l_np = call float @dx.op.unary.f32(i32 27, float " + p + "l_p5)");
            out.push_back(ind + p + "l_nc = call float @dx.op.binary.f32(i32 36, float " + p + "l_np, float " + nl1f_l + ")");
            out.push_back(ind + p + "l_m0f = select i1 " + p + "l_ml, float " + p + "l_fl, float " + p + "l_nc");
            out.push_back(ind + p + "l_m1a = fadd float " + p + "l_m0f, 1.000000e+00");
            out.push_back(ind + p + "l_m1f = call float @dx.op.binary.f32(i32 36, float " + p + "l_m1a, float " + nl1f_l + ")");
            out.push_back(ind + p + "l_fnz = fcmp ogt float " + p + "l_fr, 0.000000e+00");
            out.push_back(ind + p + "l_mne = fcmp one float " + p + "l_m0f, " + p + "l_m1f");
            out.push_back(ind + p + "l_u1a = and i1 " + p + "l_ml, " + p + "l_fnz");
            out.push_back(ind + p + "l_u1 = and i1 " + p + "l_u1a, " + p + "l_mne");
            out.push_back(ind + p + "l_a0 = fsub float " + p + "l_m0f, " + p + "sbias");
            out.push_back(ind + p + "l_a1 = fsub float " + p + "l_m1f, " + p + "sbias");
            out.push_back(ind + p + "lr0 = call %dx.types.ResRet.f32 @dx.op.sampleLevel.f32(i32 62, %dx.types.Handle " + th +
                          ", %dx.types.Handle " + sh + ", float " + c0s + ", float " + c1s + ", float " + c2s +
                          ", float " + c3s + ", i32 " + o0s + ", i32 " + o1s + ", i32 " + o2s + ", float " + p + "l_a0)");
            out.push_back(ind + p + "lr1 = call %dx.types.ResRet.f32 @dx.op.sampleLevel.f32(i32 62, %dx.types.Handle " + th +
                          ", %dx.types.Handle " + sh + ", float " + c0s + ", float " + c1s + ", float " + c2s +
                          ", float " + c3s + ", i32 " + o0s + ", i32 " + o1s + ", i32 " + o2s + ", float " + p + "l_a1)");
            out.push_back(ind + p + "l_omf = fsub float 1.000000e+00, " + p + "l_fr");
            for (int c = 0; c < 4; c++) {
              const std::string cs = std::to_string(c);
              out.push_back(ind + p + "la" + cs + " = extractvalue " + ret_ty + " " + p + "lr0, " + cs);
              out.push_back(ind + p + "lb" + cs + " = extractvalue " + ret_ty + " " + p + "lr1, " + cs);
              out.push_back(ind + p + "lm0_" + cs + " = fmul float " + p + "la" + cs + ", " + p + "l_omf");
              out.push_back(ind + p + "lm1_" + cs + " = fmul float " + p + "lb" + cs + ", " + p + "l_fr");
              out.push_back(ind + p + "lmb_" + cs + " = fadd float " + p + "lm0_" + cs + ", " + p + "lm1_" + cs);
              out.push_back(ind + p + "l" + cs + " = select i1 " + p + "l_u1, float " + p + "lmb_" + cs + ", float " + p + "la" + cs);
            }
            out.push_back(ind + "br label %" + lbl_base + "done");
            std::string ec[4];
            if (emit_sw) {
              out.push_back(lbl_base + "sw:");
              emit_sw_sample(p + "e_", ec);
              out.push_back(ind + "br label %" + lbl_base + "done");
            }
            out.push_back(lbl_base + "done:");
            std::array<std::string, 5> phis = {"0", "0", "0", "0", "0"};
            for (int c = 0; c < 4; c++) {
              std::string cs = std::to_string(c);
              if (emit_sw) {
                out.push_back(ind + p + "c" + cs + "p = phi float [ " + p + "f" + cs + ", %" + lbl_base + "fast ], [ " +
                              p + "l" + cs + ", %" + lbl_base + "lod ], [ " + ec[c] + ", %" + lbl_base + "sw ]");
              } else {
                out.push_back(ind + p + "c" + cs + "p = phi float [ " + p + "f" + cs + ", %" + lbl_base + "fast ], [ " +
                              p + "l" + cs + ", %" + lbl_base + "lod ]");
              }
              phis[(size_t)c] = p + "c" + cs + "p";
            }
            out.push_back(ind + dst + " = add i32 0, 0");
            resret_map[dst] = phis;
            block_tail[orig_bb] = lbl_base + "done";
          }
          count++;
          continue;
        }
      }
    }

    out.push_back(l);
  }

  if (!count) return 0;

  if (!block_tail.empty()) {
    static const std::regex phi_pred_re(R"(,\s*%([\w.$-]+)\s*\])");
    for (auto &l : out) {
      if (l.find(" = phi ") == std::string::npos) continue;
      if (l.find("__ss") != std::string::npos && (l.find("_fast ]") != std::string::npos || l.find("_emu ]") != std::string::npos || l.find("_sw ]") != std::string::npos))
        continue;
      std::string nl;
      size_t last = 0;
      for (auto it = std::sregex_iterator(l.begin(), l.end(), phi_pred_re); it != std::sregex_iterator(); ++it) {
        std::string old_b = (*it)[1].str();
        auto bit = block_tail.find(old_b);
        if (bit != block_tail.end()) {
          nl.append(l, last, (size_t)it->position() - last);
          nl += ", %" + bit->second + " ]";
          last = (size_t)(it->position() + it->length());
        }
      }
      if (last > 0) {
        nl.append(l, last, l.size() - last);
        l.swap(nl);
      }
    }
  }

  if (added_res_root) out.push_back("!dx.resources = !{" + new_res_ref + "}");
  for (const auto &nn : new_md) out.push_back(nn);

  std::string text = join_ss_lines(out) + "\n";

  auto add_type = [&](const std::string &decl, const std::string &name) {
    if (text.find(name + " = type") != std::string::npos) return;
    size_t at = text.find("\n%");
    if (at == std::string::npos) at = text.find("\ndefine ");
    if (at != std::string::npos) text.insert(at + 1, decl + "\n");
  };
  add_type("%dx.types.Handle = type { i8* }", "%dx.types.Handle");
  add_type("%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }", "%dx.types.ResRet.i32");
  add_type("%dx.types.ResRet.f32 = type { float, float, float, float, i32 }", "%dx.types.ResRet.f32");
  add_type("%dx.types.CBufRet.i32 = type { i32, i32, i32, i32 }", "%dx.types.CBufRet.i32");
  add_type(cb_ty + " = type { [16 x <4 x i32>] }", cb_ty);
  add_type(raw_ty + " = type { i32 }", raw_ty);
  if (is_sm66) {
    add_type("%dx.types.ResBind = type { i32, i32, i32, i8 }", "%dx.types.ResBind");
    add_type("%dx.types.ResourceProperties = type { i32, i32 }", "%dx.types.ResourceProperties");
  }

  int max_attr = 10;
  static const std::regex attr_re(R"(attributes #(\d+) =)");
  for (auto it = std::sregex_iterator(text.begin(), text.end(), attr_re); it != std::sregex_iterator(); ++it) {
    max_attr = std::max(max_attr, std::stoi((*it)[1]));
  }
  const std::string a_ro = "#" + std::to_string(max_attr + 1);
  const std::string a_rn = "#" + std::to_string(max_attr + 2);
  std::string decls;
  if (!is_sm66 && text.find("declare %dx.types.Handle @dx.op.createHandle(") == std::string::npos)
    decls += "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) " + a_ro + "\n";
  if (is_sm66 && text.find("declare %dx.types.Handle @dx.op.createHandleFromBinding(") == std::string::npos)
    decls += "declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) " + a_rn + "\n";
  if (is_sm66 && text.find("declare %dx.types.Handle @dx.op.annotateHandle(") == std::string::npos)
    decls += "declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) " + a_rn + "\n";
  if (text.find("declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(") == std::string::npos)
    decls += "declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32, %dx.types.Handle, i32) " + a_ro + "\n";
  if (use_raw_load && text.find("declare %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(") == std::string::npos)
    decls += "declare %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32, %dx.types.Handle, i32, i32, i8, i32) " + a_ro + "\n";
  if (!use_raw_load && text.find("declare %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(") == std::string::npos)
    decls += "declare %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32, %dx.types.Handle, i32, i32) " + a_ro + "\n";
  if (used_unary_f && text.find("declare float @dx.op.unary.f32(") == std::string::npos)
    decls += "declare float @dx.op.unary.f32(i32, float) " + a_rn + "\n";
  if (used_binary_f && text.find("declare float @dx.op.binary.f32(") == std::string::npos)
    decls += "declare float @dx.op.binary.f32(i32, float, float) " + a_rn + "\n";
  if (used_tload_f32 && text.find("declare %dx.types.ResRet.f32 @dx.op.textureLoad.f32(") == std::string::npos)
    decls += "declare %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i32) " + a_ro + "\n";
  if (used_tload_i32 && text.find("declare %dx.types.ResRet.i32 @dx.op.textureLoad.i32(") == std::string::npos)
    decls += "declare %dx.types.ResRet.i32 @dx.op.textureLoad.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i32) " + a_ro + "\n";
  if (used_slevel_f32 && text.find("declare %dx.types.ResRet.f32 @dx.op.sampleLevel.f32(") == std::string::npos)
    decls += "declare %dx.types.ResRet.f32 @dx.op.sampleLevel.f32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32, float) " + a_ro + "\n";
  if (!decls.empty()) {
    decls += "attributes " + a_ro + " = { nounwind readonly }\n";
    decls += "attributes " + a_rn + " = { nounwind readnone }\n";
    size_t at = text.find("\nattributes ");
    if (at == std::string::npos) at = text.find("\n!");
    if (at != std::string::npos) text.insert(at + 1, decls);
  }
  ir.swap(text);
  return count;
}

bool dxbc_chunk_has_sampler_op(const uint8_t *p, size_t size) {
  if (size < 32 || std::memcmp(p, "DXBC", 4) != 0) return false;
  uint32_t nchunks = 0;
  std::memcpy(&nchunks, p + 28, 4);
  if (nchunks > 64 || 32 + (size_t)nchunks * 4 > size) return false;
  for (uint32_t c = 0; c < nchunks; c++) {
    uint32_t off = 0;
    std::memcpy(&off, p + 32 + c * 4, 4);
    if ((size_t)off + 8 > size) continue;
    if (std::memcmp(p + off, "SHEX", 4) != 0 && std::memcmp(p + off, "SHDR", 4) != 0) continue;
    uint32_t clen = 0;
    std::memcpy(&clen, p + off + 4, 4);
    if ((size_t)off + 8 + clen > size || clen < 8) continue;
    const uint32_t *dw = reinterpret_cast<const uint32_t *>(p + off + 8);
    const uint32_t ndw = clen / 4;
    for (uint32_t i = 2; i < ndw;) {
      uint32_t tok = dw[i];
      uint32_t op = tok & 0x7ffu;
      uint32_t len = (tok >> 24) & 0x7fu;
      if ((op >= 0x45u && op <= 0x4au) || op == 0x6cu || op == 0x6du || op == 0x79u ||
          (op >= 0x7eu && op <= 0x80u) || (op >= 0xcau && op <= 0xf0u)) return true;
      if (op == 0x35u && len == 0 && i + 1 < ndw) {
        uint32_t cl = dw[i + 1];
        if (cl == 0 || i + cl > ndw) break;
        i += cl;
        continue;
      }
      if (len == 0) break;
      i += len;
    }
  }
  return false;
}

struct SsCacheEntry {
  bool ok = false;
  int replaced = 0;
  std::vector<uint8_t> bytes;
};

uint64_t ss_cache_hash(const void *code, size_t size, const SidecarPatchInput &in) {
  uint64_t h = 14695981039346656037ull;
  auto mix = [&](const void *p, size_t n) {
    const auto *b = static_cast<const uint8_t *>(p);
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
  };
  mix(&size, sizeof(size));
  mix(code, size);
  mix(&in.hw_max_msaa, sizeof(in.hw_max_msaa));
  if (in.tables) {
    size_t n = in.tables->size();
    mix(&n, sizeof(n));
    if (n) mix(in.tables->data(), n * sizeof(SidecarTableMap));
  }
  if (in.static_samplers) {
    size_t n = in.static_samplers->size();
    mix(&n, sizeof(n));
    if (n) mix(in.static_samplers->data(), n * sizeof(SidecarStaticSamplerMap));
  }
  return h;
}

std::mutex &ss_cache_mu() {
  static auto *m = new std::mutex();
  return *m;
}

std::unordered_map<uint64_t, SsCacheEntry> &ss_cache() {
  static auto *m = new std::unordered_map<uint64_t, SsCacheEntry>();
  return *m;
}

}

bool dxil_needs_sampler_sidecar(const void *code, size_t size) {
  const auto *p = static_cast<const uint8_t *>(code);
  if (!p || size < 32) return false;
  if (dxbc_chunk_has_sampler_op(p, size)) return true;
  return bc_has_tok_ss(p, size, "sample") ||
         bc_has_tok_ss(p, size, "textureGather") ||
         bc_has_tok_ss(p, size, "calculateLOD");
}

bool dxil_patch_sampler_sidecar(const void *code, size_t size, const SidecarPatchInput &in,
                                std::vector<uint8_t> *out, int *replaced, std::string &err) {
  const uint64_t key = ss_cache_hash(code, size, in);
  {
    std::lock_guard<std::mutex> g(ss_cache_mu());
    auto it = ss_cache().find(key);
    if (it != ss_cache().end()) {
      if (replaced) *replaced = it->second.replaced;
      if (out && it->second.ok && it->second.replaced > 0) *out = it->second.bytes;
      return it->second.ok;
    }
  }
  g_ss_in = &in;
  int rep = 0;
  std::vector<uint8_t> tmp;
  bool ok = dxil_transform_ir(code, size, &tmp, &rep, err, rewrite_sampler_sidecar_ir, "D3D12MTL_DUMP_SAMPLER_SC_IR");
  g_ss_in = nullptr;
  {
    std::lock_guard<std::mutex> g(ss_cache_mu());
    auto &c = ss_cache();
    if (c.size() > 512) c.clear();
    c[key] = {ok, rep, ok && rep > 0 ? tmp : std::vector<uint8_t>()};
  }
  if (replaced) *replaced = rep;
  if (out && ok && rep > 0) *out = std::move(tmp);
  return ok;
}

}
