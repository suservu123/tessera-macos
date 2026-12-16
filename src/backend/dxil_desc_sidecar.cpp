#include "dxil_desc_sidecar.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <regex>
#include <string>
#include <unordered_map>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);

namespace {

thread_local const SidecarPatchInput *g_sc_in = nullptr;

int enc6_sc(char c) {
  if (c >= 'a' && c <= 'z') return c - 'a';
  if (c >= 'A' && c <= 'Z') return 26 + (c - 'A');
  if (c >= '0' && c <= '9') return 52 + (c - '0');
  if (c == '.') return 62;
  if (c == '_') return 63;
  return -1;
}

bool bc_has_tok_sc(const uint8_t *buf, size_t len, const char *needle) {
  const size_t nlen = std::strlen(needle);
  if (!nlen || nlen > 30 || len < nlen) return false;
  for (size_t i = 0; i + nlen <= len; i++) {
    if (buf[i] == (uint8_t)needle[0] && std::memcmp(buf + i, needle, nlen) == 0) return true;
  }
  uint8_t codes[32];
  for (size_t i = 0; i < nlen; i++) {
    int v = enc6_sc(needle[i]);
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

std::vector<std::string> split_sc_lines(const std::string &s) {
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

std::string join_sc_lines(const std::vector<std::string> &v) {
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

std::string trim_sc(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_sc_md(const std::string &body) {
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
      elems.push_back(trim_sc(body.substr(start, i - start)));
      start = i + 1;
    }
  }
  if (start <= body.size()) {
    std::string tail = trim_sc(body.substr(start));
    if (!tail.empty()) elems.push_back(std::move(tail));
  }
  return elems;
}

int parse_sc_md_ref(const std::string &tok) {
  if (tok.size() < 2 || tok[0] != '!') return -1;
  for (size_t i = 1; i < tok.size(); i++)
    if (!std::isdigit((unsigned char)tok[i])) return -1;
  return std::atoi(tok.c_str() + 1);
}

int parse_sc_int(const std::string &tok, int def = 0) {
  size_t sp = tok.find(' ');
  if (sp == std::string::npos) return def;
  return std::atoi(tok.c_str() + sp + 1);
}

struct ResEntry {
  uint32_t rid = 0;
  uint32_t space = 0;
  uint32_t base_reg = 0;
  uint32_t range_size = 1;
  uint32_t kind = 0;
  uint32_t stride = 4;
  int md_id = -1;
};

struct HandleInfo {
  bool valid = false;
  bool direct_heap = false;
  bool is_sampler = false;
  bool is_static = false;
  bool is_root_srv = false;
  uint32_t space = 0;
  uint32_t base_reg = 0;
  uint32_t kind = 0;
  uint32_t stride = 4;
  uint32_t static_idx = 0;
  int32_t root_param = -1;
  uint32_t table_offset = 0;
  int32_t orig_rid = -1;
  int32_t ann_p0 = 0;
  int32_t ann_p1 = 0;
  std::string reg_idx;
  std::string non_uniform = "false";
  std::string raw_handle;
};

struct TexOpInfo {
  int opcode = 0;
  std::string tex_h;
  std::string smp_h;
  std::string args[16];
  int nargs = 0;
  int max_lane = -1;
};

bool resolve_table_mapping(const SidecarPatchInput &in, HandleInfo &hi) {
  if (hi.direct_heap) return true;
  if (hi.is_sampler && in.static_samplers) {
    for (const auto &ss : *in.static_samplers) {
      if (ss.space == hi.space && ss.reg == hi.base_reg) {
        hi.is_static = true;
        hi.static_idx = ss.index;
        return true;
      }
    }
  }
  const uint32_t want_cls = hi.is_sampler ? 3u : 0u;
  if (in.tables) {
    for (const auto &t : *in.tables) {
      if (t.res_class != want_cls || t.space != hi.space) continue;
      if (hi.base_reg >= t.base_reg &&
          (t.num_descs == UINT32_MAX || (uint64_t)(hi.base_reg - t.base_reg) < (uint64_t)t.num_descs)) {
        hi.root_param = (int32_t)t.root_param;
        hi.is_root_srv = (t.table_offset == 0x80000000u);
        hi.table_offset = hi.is_root_srv ? 0u : t.table_offset;
        hi.base_reg = t.base_reg;
        return true;
      }
    }
  }
  return false;
}

std::string strip_type_prefix(const std::string &arg) {
  std::string s = trim_sc(arg);
  size_t sp = s.find(' ');
  if (sp == std::string::npos) return s;
  if (s.rfind("%dx.types.Handle ", 0) == 0) return trim_sc(s.substr(17));
  return trim_sc(s.substr(sp + 1));
}

int rewrite_desc_sidecar_ir(std::string &ir, std::string &err) {
  const SidecarPatchInput *in = g_sc_in;
  if (!in) return 0;

  const bool has_check_mapped = ir.find("@dx.op.checkAccessFullyMapped") != std::string::npos;
  const bool has_get_dims = ir.find("@dx.op.getDimensions(") != std::string::npos;
  const bool has_get_spos = ir.find("@dx.op.texture2DMSGetSamplePosition(") != std::string::npos;
  const bool has_tex_load = ir.find("@dx.op.textureLoad.") != std::string::npos;
  if (!has_check_mapped && !has_get_dims && !has_get_spos && !has_tex_load) return 0;

  auto lines = split_sc_lines(ir);
  std::map<int, std::string> md_body;
  std::map<int, size_t> md_line;
  int max_md = 0;
  int ep_id = -1;
  int res_root_id = -1;
  int dxil_maj = 1, dxil_min = 0;
  bool is_sm66 = false;
  bool is_ps = false;

  static const std::regex node_re(R"(^!(\d+)\s*=\s*!\{(.*)\}\s*$)");
  static const std::regex ep_re(R"(^!dx\.entryPoints\s*=\s*!\{!(\d+)\})");
  static const std::regex res_re(R"(^!dx\.resources\s*=\s*!\{!(\d+)\})");
  static const std::regex ver_re(R"(^!dx\.version\s*=\s*!\{!(\d+)\})");
  static const std::regex sm_re(R"(^!dx\.shaderModel\s*=\s*!\{!(\d+)\})");
  int ver_id = -1, sm_id = -1;

  for (size_t i = 0; i < lines.size(); i++) {
    std::smatch m;
    if (lines[i].size() > 2 && lines[i][0] == '!' && std::isdigit((unsigned char)lines[i][1])) {
      if (std::regex_match(lines[i], m, node_re)) {
        int id = std::atoi(m[1].str().c_str());
        max_md = std::max(max_md, id);
        md_body[id] = m[2].str();
        md_line[id] = i;
      }
    } else if (lines[i].rfind("!dx.entryPoints", 0) == 0 && std::regex_search(lines[i], m, ep_re)) {
      ep_id = std::atoi(m[1].str().c_str());
    } else if (lines[i].rfind("!dx.resources", 0) == 0 && std::regex_search(lines[i], m, res_re)) {
      res_root_id = std::atoi(m[1].str().c_str());
    } else if (lines[i].rfind("!dx.version", 0) == 0 && std::regex_search(lines[i], m, ver_re)) {
      ver_id = std::atoi(m[1].str().c_str());
    } else if (lines[i].rfind("!dx.shaderModel", 0) == 0 && std::regex_search(lines[i], m, sm_re)) {
      sm_id = std::atoi(m[1].str().c_str());
    }
  }
  if (ver_id >= 0 && md_body.count(ver_id)) {
    auto vf = split_sc_md(md_body[ver_id]);
    if (vf.size() >= 2) {
      dxil_maj = parse_sc_int(vf[0], 1);
      dxil_min = parse_sc_int(vf[1], 0);
    }
  }
  if (sm_id >= 0 && md_body.count(sm_id)) {
    auto sf = split_sc_md(md_body[sm_id]);
    if (sf.size() >= 3) {
      is_ps = sf[0].find("!\"ps\"") != std::string::npos;
      int smaj = parse_sc_int(sf[1], 6);
      int smin = parse_sc_int(sf[2], 0);
      if (smaj > 6 || (smaj == 6 && smin >= 6)) is_sm66 = true;
    }
  }
  const bool use_raw_load = (dxil_maj > 1 || dxil_min >= 2);

  std::unordered_map<uint32_t, ResEntry> srv_res, smp_res;
  int srv_list_id = -1, cb_list_id = -1;
  uint32_t srv_count = 0, cb_count = 0;

  if (res_root_id >= 0 && md_body.count(res_root_id)) {
    auto rf = split_sc_md(md_body[res_root_id]);
    if (rf.size() >= 4) {
      srv_list_id = parse_sc_md_ref(rf[0]);
      cb_list_id = parse_sc_md_ref(rf[2]);
      int smp_list_id = parse_sc_md_ref(rf[3]);
      if (srv_list_id >= 0 && md_body.count(srv_list_id)) {
        auto srefs = split_sc_md(md_body[srv_list_id]);
        srv_count = (uint32_t)srefs.size();
        for (const auto &r : srefs) {
          int nid = parse_sc_md_ref(r);
          if (nid < 0 || !md_body.count(nid)) continue;
          auto f = split_sc_md(md_body[nid]);
          if (f.size() >= 7) {
            ResEntry re;
            re.rid = (uint32_t)parse_sc_int(f[0]);
            re.space = (uint32_t)parse_sc_int(f[3]);
            re.base_reg = (uint32_t)parse_sc_int(f[4]);
            re.range_size = (uint32_t)parse_sc_int(f[5], 1);
            re.kind = (uint32_t)parse_sc_int(f[6]);
            re.md_id = nid;
            if (f.size() >= 9) {
              int ext_id = parse_sc_md_ref(f[8]);
              if (ext_id >= 0 && md_body.count(ext_id)) {
                auto ef = split_sc_md(md_body[ext_id]);
                for (size_t ei = 0; ei + 1 < ef.size(); ei += 2) {
                  if (parse_sc_int(ef[ei], -1) == 1) re.stride = (uint32_t)std::max(1, parse_sc_int(ef[ei + 1], 4));
                }
              }
            }
            srv_res[re.rid] = re;
          }
        }
      }
      if (cb_list_id >= 0 && md_body.count(cb_list_id)) {
        cb_count = (uint32_t)split_sc_md(md_body[cb_list_id]).size();
      }
      if (smp_list_id >= 0 && md_body.count(smp_list_id)) {
        for (const auto &r : split_sc_md(md_body[smp_list_id])) {
          int nid = parse_sc_md_ref(r);
          if (nid < 0 || !md_body.count(nid)) continue;
          auto f = split_sc_md(md_body[nid]);
          if (f.size() >= 6) {
            ResEntry re;
            re.rid = (uint32_t)parse_sc_int(f[0]);
            re.space = (uint32_t)parse_sc_int(f[3]);
            re.base_reg = (uint32_t)parse_sc_int(f[4]);
            re.range_size = (uint32_t)parse_sc_int(f[5], 1);
            re.kind = 14u;
            smp_res[re.rid] = re;
          }
        }
      }
    }
  }

  static const std::regex ch57_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.Handle\s+@dx\.op\.createHandle\(i32\s+57,\s*i8\s+(\d+),\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i1\s+(true|false)\))");
  static const std::regex ch217_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.Handle\s+@dx\.op\.createHandleFromBinding\(i32\s+217,\s*%dx\.types\.ResBind\s*\{\s*i32\s+(\d+),\s*i32\s+(-?\d+),\s*i32\s+(\d+),\s*i8\s+(\d+)\s*\},\s*i32\s+([^,]+),)");
  static const std::regex ch217z_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.Handle\s+@dx\.op\.createHandleFromBinding\(i32\s+217,\s*%dx\.types\.ResBind\s+zeroinitializer,\s*i32\s+([^,]+),)");
  static const std::regex ch218_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.Handle\s+@dx\.op\.createHandleFromHeap\(i32\s+218,\s*i32\s+([^,]+),\s*i1\s+(true|false),)");
  static const std::regex ann216_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.Handle\s+@dx\.op\.annotateHandle\(i32\s+216,\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*%dx\.types\.ResourceProperties\s*\{\s*i32\s+(-?\d+),\s*i32\s+(-?\d+)\s*\})");
  static const std::regex dims_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.Dimensions\s+@dx\.op\.getDimensions\(i32\s+72,\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*i32\s+([^)]+)\)(.*)$)");
  static const std::regex spos_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.SamplePos\s+@dx\.op\.texture2DMSGetSamplePosition\(i32\s+75,\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*i32\s+([^)]+)\)(.*)$)");
  static const std::regex tload_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+(?:(?:fast|nnan|ninf|nsz|arcp|contract|afn|reassoc)\s+)*(%dx\.types\.ResRet\.[fi]\d+)\s+@dx\.op\.textureLoad\.([fi]\d+)\(i32\s+66,\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^)]+)\)(.*)$)");
  static const std::regex bload_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+(?:(?:fast|nnan|ninf|nsz|arcp|contract|afn|reassoc)\s+)*%dx\.types\.ResRet\.[fi]\d+\s+@dx\.op\.(bufferLoad|rawBufferLoad)\.[fi]\d+\(([^)]+)\)(.*)$)");
  static const std::regex sample_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+(?:(?:fast|nnan|ninf|nsz|arcp|contract|afn|reassoc)\s+)*%dx\.types\.ResRet\.[fi]\d+\s+@dx\.op\.(sample|sampleBias|sampleLevel|sampleGrad|sampleCmp|sampleCmpLevelZero)\.[fi]\d+\(([^)]+)\)(.*)$)");
  static const std::regex ext_ln_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*extractvalue\s+%dx\.types\.ResRet\.[fi]\d+\s+(%[\w.$-]+),\s*([0-4])\b)");
  static const std::regex cafm_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+i1\s+@dx\.op\.checkAccessFullyMapped(?:\.i32)?\(i32\s+71,\s*i32\s+(%[\w.$-]+)\)(.*)$)");

  std::unordered_map<std::string, HandleInfo> handles;
  std::unordered_map<std::string, TexOpInfo> tex_ops;
  std::unordered_map<std::string, std::string> status_to_res;
  bool any_ms_dims = false;
  bool any_ms_spos = false;
  bool any_ms8_load = false;
  bool any_cafm = false;
  std::map<uint32_t, uint32_t> ms1_alias_rid;

  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("@dx.op.createHandle(") != std::string::npos && std::regex_search(l, m, ch57_re)) {
      uint32_t cls = (uint32_t)std::atoi(m[2].str().c_str());
      uint32_t rid = (uint32_t)std::atoi(m[3].str().c_str());
      HandleInfo hi;
      if (cls == 0u && srv_res.count(rid)) {
        const auto &re = srv_res[rid];
        hi.valid = true;
        hi.is_sampler = false;
        hi.space = re.space;
        hi.base_reg = re.base_reg;
        hi.kind = re.kind;
        hi.stride = re.stride;
        hi.orig_rid = (int32_t)rid;
        hi.reg_idx = trim_sc(m[4].str());
        hi.non_uniform = m[5].str();
        if (resolve_table_mapping(*in, hi)) handles[m[1].str()] = hi;
      } else if (cls == 3u && smp_res.count(rid)) {
        const auto &re = smp_res[rid];
        hi.valid = true;
        hi.is_sampler = true;
        hi.space = re.space;
        hi.base_reg = re.base_reg;
        hi.kind = 14u;
        hi.reg_idx = trim_sc(m[4].str());
        if (resolve_table_mapping(*in, hi)) handles[m[1].str()] = hi;
      }
    } else if (l.find("@dx.op.createHandleFromBinding(") != std::string::npos && std::regex_search(l, m, ch217_re)) {
      uint32_t cls = (uint32_t)std::atoi(m[5].str().c_str());
      if (cls == 0u || cls == 3u) {
        HandleInfo hi;
        hi.valid = true;
        hi.is_sampler = (cls == 3u);
        hi.base_reg = (uint32_t)std::atoi(m[2].str().c_str());
        hi.space = (uint32_t)std::atoi(m[4].str().c_str());
        hi.kind = hi.is_sampler ? 14u : 0u;
        hi.reg_idx = trim_sc(m[6].str());
        if (resolve_table_mapping(*in, hi)) handles[m[1].str()] = hi;
      }
    } else if (l.find("@dx.op.createHandleFromBinding(") != std::string::npos && std::regex_search(l, m, ch217z_re)) {
      HandleInfo hi;
      hi.valid = true;
      hi.is_sampler = false;
      hi.base_reg = 0u;
      hi.space = 0u;
      hi.kind = 0u;
      hi.reg_idx = trim_sc(m[2].str());
      if (resolve_table_mapping(*in, hi)) handles[m[1].str()] = hi;
    } else if (l.find("@dx.op.createHandleFromHeap(") != std::string::npos && std::regex_search(l, m, ch218_re)) {
      HandleInfo hi;
      hi.valid = true;
      hi.direct_heap = true;
      hi.is_sampler = (m[3].str() == "true");
      hi.reg_idx = trim_sc(m[2].str());
      handles[m[1].str()] = hi;
    } else if (l.find("@dx.op.annotateHandle(") != std::string::npos && std::regex_search(l, m, ann216_re)) {
      auto it = handles.find(m[2].str());
      if (it != handles.end()) {
        HandleInfo hi = it->second;
        uint32_t p0 = (uint32_t)std::atoi(m[3].str().c_str());
        uint32_t p1 = (uint32_t)std::atoi(m[4].str().c_str());
        hi.kind = p0 & 0xffu;
        hi.raw_handle = m[2].str();
        hi.ann_p0 = (int32_t)p0;
        hi.ann_p1 = (int32_t)p1;
        if (hi.kind == 12u && p1 > 0) hi.stride = p1;
        handles[m[1].str()] = hi;
      }
    } else if (l.find("@dx.op.getDimensions(") != std::string::npos && std::regex_match(l, m, dims_re)) {
      auto it = handles.find(m[3].str());
      if (it != handles.end() && (it->second.kind == 3u || it->second.kind == 8u)) any_ms_dims = true;
    } else if (l.find("@dx.op.texture2DMSGetSamplePosition(") != std::string::npos && std::regex_match(l, m, spos_re)) {
      auto it = handles.find(m[3].str());
      if (it != handles.end() && (it->second.kind == 3u || it->second.kind == 8u)) any_ms_spos = true;
    } else if (l.find("@dx.op.textureLoad.") != std::string::npos && std::regex_match(l, m, tload_re)) {
      auto it = handles.find(m[5].str());
      if (it != handles.end()) {
        if (it->second.kind == 3u || it->second.kind == 8u) {
          any_ms8_load = true;
          if (!is_sm66 && it->second.orig_rid >= 0) ms1_alias_rid[(uint32_t)it->second.orig_rid] = 0u;
        }
        TexOpInfo op;
        op.opcode = 66;
        op.tex_h = m[5].str();
        for (int k = 0; k < 7; k++) op.args[k] = trim_sc(m[6 + k].str());
        op.nargs = 7;
        tex_ops[m[2].str()] = op;
      }
    } else if (has_check_mapped && l.find("@dx.op.sample") != std::string::npos && std::regex_match(l, m, sample_re)) {
      auto f = split_sc_md(m[4].str());
      if (f.size() >= 5) {
        TexOpInfo op;
        op.opcode = parse_sc_int(f[0]);
        op.tex_h = strip_type_prefix(f[1]);
        op.smp_h = strip_type_prefix(f[2]);
        for (size_t k = 3; k < f.size() && k - 3 < 16; k++) op.args[k - 3] = strip_type_prefix(f[k]);
        op.nargs = (int)std::min<size_t>(f.size() - 3, 16);
        if (handles.count(op.tex_h) && handles.count(op.smp_h)) tex_ops[m[2].str()] = op;
      }
    } else if (has_check_mapped && (l.find("@dx.op.bufferLoad.") != std::string::npos || l.find("@dx.op.rawBufferLoad.") != std::string::npos) && std::regex_match(l, m, bload_re)) {
      auto f = split_sc_md(m[4].str());
      if (f.size() >= 4) {
        TexOpInfo op;
        op.opcode = parse_sc_int(f[0]);
        op.tex_h = strip_type_prefix(f[1]);
        for (size_t k = 2; k < f.size() && k - 2 < 16; k++) op.args[k - 2] = strip_type_prefix(f[k]);
        op.nargs = (int)std::min<size_t>(f.size() - 2, 16);
        if (handles.count(op.tex_h)) tex_ops[m[2].str()] = op;
      }
    } else if (has_check_mapped && l.find("extractvalue") != std::string::npos && std::regex_search(l, m, ext_ln_re)) {
      auto oit = tex_ops.find(m[2].str());
      if (oit != tex_ops.end()) {
        int ln = std::atoi(m[3].str().c_str());
        if (ln == 4) status_to_res[m[1].str()] = m[2].str();
        else if (ln > oit->second.max_lane) oit->second.max_lane = ln;
      }
    } else if (has_check_mapped && l.find("@dx.op.checkAccessFullyMapped") != std::string::npos && std::regex_match(l, m, cafm_re)) {
      if (status_to_res.count(m[3].str())) any_cafm = true;
    }
  }

  if (!any_ms_dims && !any_ms_spos && !any_ms8_load && !any_cafm) return 0;

  const bool need_cb = true;
  const bool need_t0 = true;
  const bool need_t1 = true;
  const bool need_t2 = true;
  const bool need_t3 = true;

  std::vector<std::string> new_md;
  int next_md = max_md + 1;
  std::vector<std::string> ms1_add_srvs;
  for (auto &kv : ms1_alias_rid) {
    auto sit = srv_res.find(kv.first);
    if (sit == srv_res.end() || sit->second.md_id < 0 || !md_body.count(sit->second.md_id)) continue;
    auto f = split_sc_md(md_body[sit->second.md_id]);
    if (f.size() < 7) continue;
    uint32_t arid = srv_count++;
    kv.second = arid;
    f[0] = "i32 " + std::to_string(arid);
    f[2] = "!\"D3DMTL_MS1_" + std::to_string(kv.first) + "\"";
    f[6] = (sit->second.kind == 3u) ? "i32 2" : "i32 7";
    std::string body;
    for (size_t fi = 0; fi < f.size(); fi++) { if (fi) body += ", "; body += f[fi]; }
    int nid = next_md++;
    new_md.push_back("!" + std::to_string(nid) + " = !{" + body + "}");
    ms1_add_srvs.push_back("!" + std::to_string(nid));
  }
  uint32_t cb_rid = cb_count;
  uint32_t t0_rid = srv_count, t1_rid = srv_count + 1, t2_rid = srv_count + 2, t3_rid = srv_count + 3;
  const std::string cb_ty = "%dx.types.d3dmtl_sc_cb";
  const std::string raw_ty = "%dx.types.d3dmtl_sc_raw";
  const bool use_as2 = ir.find("addrspace(2)* undef") != std::string::npos;
  const std::string cb_ptr = use_as2 ? " addrspace(2)* undef" : "* undef";

  bool added_res_root = false;
  std::string new_res_ref;
  {
    std::vector<std::string> add_srvs = ms1_add_srvs;
    auto make_raw_srv = [&](uint32_t rid, uint32_t reg) {
      int id = next_md++;
      new_md.push_back("!" + std::to_string(id) + " = !{i32 " + std::to_string(rid) + ", " + raw_ty +
                       "* undef, !\"D3DMTL_SC_T" + std::to_string(reg) + "\", i32 " +
                       std::to_string(D3DMTL_SIDECAR_SPACE) + ", i32 " + std::to_string(reg) +
                       ", i32 1, i32 11, i32 0, null}");
      add_srvs.push_back("!" + std::to_string(id));
    };
    if (need_t0) make_raw_srv(t0_rid, 0);
    if (need_t1) make_raw_srv(t1_rid, 1);
    if (need_t2) make_raw_srv(t2_rid, 2);
    if (need_t3) make_raw_srv(t3_rid, 3);

    int cb_node_id = next_md++;
    new_md.push_back("!" + std::to_string(cb_node_id) + " = !{i32 " + std::to_string(cb_rid) + ", " + cb_ty +
                     cb_ptr + ", !\"D3DMTL_SC_CB\", i32 " + std::to_string(D3DMTL_SIDECAR_SPACE) +
                     ", i32 0, i32 1, i32 512, null}");

    std::string srv_slot = "null", uav_slot = "null", cb_slot = "null", smp_slot = "null";
    if (res_root_id >= 0 && md_body.count(res_root_id)) {
      auto rf = split_sc_md(md_body[res_root_id]);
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
        auto ef = split_sc_md(md_body[ep_id]);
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
  out.reserve(lines.size() + 512);
  int uid = 0;
  int count = 0;
  bool in_entry = false;
  bool emitted_prolog = false;
  bool used_deriv = false;
  bool used_fmax_fmin = false;
  bool used_unary_f = false;
  std::string cur_blk = "0";
  size_t entry_out_start = 0;
  std::unordered_map<std::string, std::string> blk_remap;
  static const std::regex num_lbl_re(R"(^;\s*<label>:(\d+).*)");
  static const std::regex nam_lbl_re(R"(^([A-Za-z0-9_.$]+):(?:\s*;.*)?$)");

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
    out.push_back(ind + p + "r = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %__sc_cb, i32 " +
                  std::to_string(row) + ")");
    out.push_back(ind + p + "w = extractvalue %dx.types.CBufRet.i32 " + p + "r, " + std::to_string(col));
    return p + "w";
  };

  auto emit_slot_index = [&](const std::string &ind, const HandleInfo &hi, const std::string &p) -> std::string {
    if (hi.is_static) return std::to_string(hi.static_idx);
    if (hi.direct_heap) return hi.reg_idx;
    std::string base = emit_cb_word(ind, (uint32_t)hi.root_param, p + "tb");
    out.push_back(ind + p + "d0 = sub i32 " + hi.reg_idx + ", " + std::to_string(hi.base_reg));
    out.push_back(ind + p + "d1 = add i32 " + p + "d0, " + std::to_string(hi.table_offset));
    out.push_back(ind + p + "sl = add i32 " + base + ", " + p + "d1");
    return p + "sl";
  };

  auto emit_check_tile = [&](const std::string &ind, const std::string &p, const std::string &safe_po,
                             const std::string &tw, const std::string &th, const std::string &td,
                             const std::string &std_mips, const std::string &total_mips, const std::string &slices,
                             const std::string &std_total, const std::string &tail_tiles,
                             const std::string &x, const std::string &y, const std::string &z,
                             const std::string &sl, const std::string &mip) -> std::string {
    out.push_back(ind + p + "sm0 = icmp sge i32 " + mip + ", 0");
    out.push_back(ind + p + "sm1 = select i1 " + p + "sm0, i32 " + mip + ", i32 0");
    out.push_back(ind + p + "sm2 = icmp slt i32 " + p + "sm1, 15");
    out.push_back(ind + p + "sm = select i1 " + p + "sm2, i32 " + p + "sm1, i32 15");
    out.push_back(ind + p + "ms4 = shl i32 " + p + "sm, 2");
    out.push_back(ind + p + "o_ms = add i32 " + safe_po + ", 32");
    out.push_back(ind + p + "p_ms = add i32 " + p + "o_ms, " + p + "ms4");
    emit_raw4(ind, p + "r_ms", "%__sc_t2", p + "p_ms");
    out.push_back(ind + p + "mstart = extractvalue %dx.types.ResRet.i32 " + p + "r_ms, 0");
    out.push_back(ind + p + "o_wt = add i32 " + safe_po + ", 96");
    out.push_back(ind + p + "p_wt = add i32 " + p + "o_wt, " + p + "ms4");
    emit_raw4(ind, p + "r_wt", "%__sc_t2", p + "p_wt");
    out.push_back(ind + p + "mwt = extractvalue %dx.types.ResRet.i32 " + p + "r_wt, 0");
    out.push_back(ind + p + "o_ht = add i32 " + safe_po + ", 160");
    out.push_back(ind + p + "p_ht = add i32 " + p + "o_ht, " + p + "ms4");
    emit_raw4(ind, p + "r_ht", "%__sc_t2", p + "p_ht");
    out.push_back(ind + p + "mht = extractvalue %dx.types.ResRet.i32 " + p + "r_ht, 0");

    out.push_back(ind + p + "nx = icmp sge i32 " + x + ", 0");
    out.push_back(ind + p + "cx = select i1 " + p + "nx, i32 " + x + ", i32 0");
    out.push_back(ind + p + "ny = icmp sge i32 " + y + ", 0");
    out.push_back(ind + p + "cy = select i1 " + p + "ny, i32 " + y + ", i32 0");
    out.push_back(ind + p + "nz = icmp sge i32 " + z + ", 0");
    out.push_back(ind + p + "cz = select i1 " + p + "nz, i32 " + z + ", i32 0");
    out.push_back(ind + p + "tx = udiv i32 " + p + "cx, " + tw);
    out.push_back(ind + p + "ty = udiv i32 " + p + "cy, " + th);
    out.push_back(ind + p + "tz = udiv i32 " + p + "cz, " + td);

    out.push_back(ind + p + "zy = mul i32 " + p + "tz, " + p + "mht");
    out.push_back(ind + p + "zy2 = add i32 " + p + "zy, " + p + "ty");
    out.push_back(ind + p + "zyx = mul i32 " + p + "zy2, " + p + "mwt");
    out.push_back(ind + p + "lin = add i32 " + p + "zyx, " + p + "tx");
    out.push_back(ind + p + "sbase = mul i32 " + sl + ", " + std_total);
    out.push_back(ind + p + "si0 = add i32 " + p + "sbase, " + p + "mstart");
    out.push_back(ind + p + "std_i = add i32 " + p + "si0, " + p + "lin");

    out.push_back(ind + p + "all_s = mul i32 " + slices + ", " + std_total);
    out.push_back(ind + p + "t_sl = mul i32 " + sl + ", " + tail_tiles);
    out.push_back(ind + p + "tail_i = add i32 " + p + "all_s, " + p + "t_sl");
    out.push_back(ind + p + "is_tl = icmp uge i32 " + mip + ", " + std_mips);
    out.push_back(ind + p + "tidx = select i1 " + p + "is_tl, i32 " + p + "tail_i, i32 " + p + "std_i");

    out.push_back(ind + p + "wi = lshr i32 " + p + "tidx, 5");
    out.push_back(ind + p + "wb = shl i32 " + p + "wi, 2");
    out.push_back(ind + p + "bo0 = add i32 " + safe_po + ", 320");
    out.push_back(ind + p + "bo = add i32 " + p + "bo0, " + p + "wb");
    emit_raw4(ind, p + "rw", "%__sc_t2", p + "bo");
    out.push_back(ind + p + "bw = extractvalue %dx.types.ResRet.i32 " + p + "rw, 0");
    out.push_back(ind + p + "bi = and i32 " + p + "tidx, 31");
    out.push_back(ind + p + "sh = lshr i32 " + p + "bw, " + p + "bi");
    out.push_back(ind + p + "bt = and i32 " + p + "sh, 1");
    out.push_back(ind + p + "ok_m = icmp ne i32 " + p + "bt, 0");
    out.push_back(ind + p + "oob_m = icmp uge i32 " + mip + ", " + total_mips);
    out.push_back(ind + p + "oob_s = icmp uge i32 " + sl + ", " + slices);
    out.push_back(ind + p + "oob0 = or i1 " + p + "oob_m, " + p + "oob_s");
    out.push_back(ind + p + "res = or i1 " + p + "oob0, " + p + "ok_m");
    return p + "res";
  };

  auto emit_addr_coord = [&](const std::string &ind, const std::string &p, const std::string &ci,
                             const std::string &dim, const std::string &mode, std::string &out_oob) -> std::string {
    out.push_back(ind + p + "d1 = sub i32 " + dim + ", 1");
    out.push_back(ind + p + "lt0 = icmp slt i32 " + ci + ", 0");
    out.push_back(ind + p + "ge = icmp sge i32 " + ci + ", " + dim);
    out.push_back(ind + p + "c0 = select i1 " + p + "lt0, i32 0, i32 " + ci);
    out.push_back(ind + p + "cl = select i1 " + p + "ge, i32 " + p + "d1, i32 " + p + "c0");

    out.push_back(ind + p + "rem = srem i32 " + ci + ", " + dim);
    out.push_back(ind + p + "rneg = icmp slt i32 " + p + "rem, 0");
    out.push_back(ind + p + "rfix = add i32 " + p + "rem, " + dim);
    out.push_back(ind + p + "wr = select i1 " + p + "rneg, i32 " + p + "rfix, i32 " + p + "rem");

    out.push_back(ind + p + "d2 = shl i32 " + dim + ", 1");
    out.push_back(ind + p + "mrem = srem i32 " + ci + ", " + p + "d2");
    out.push_back(ind + p + "mneg = icmp slt i32 " + p + "mrem, 0");
    out.push_back(ind + p + "mfix = add i32 " + p + "mrem, " + p + "d2");
    out.push_back(ind + p + "mpos = select i1 " + p + "mneg, i32 " + p + "mfix, i32 " + p + "mrem");
    out.push_back(ind + p + "mhi = icmp sge i32 " + p + "mpos, " + dim);
    out.push_back(ind + p + "m2 = sub i32 " + p + "d2, 1");
    out.push_back(ind + p + "mfl = sub i32 " + p + "m2, " + p + "mpos");
    out.push_back(ind + p + "mr = select i1 " + p + "mhi, i32 " + p + "mfl, i32 " + p + "mpos");

    out.push_back(ind + p + "mo_n = sub i32 -1, " + ci);
    out.push_back(ind + p + "mo_a = select i1 " + p + "lt0, i32 " + p + "mo_n, i32 " + ci);
    out.push_back(ind + p + "mo_g = icmp sge i32 " + p + "mo_a, " + dim);
    out.push_back(ind + p + "mo = select i1 " + p + "mo_g, i32 " + p + "d1, i32 " + p + "mo_a");

    out.push_back(ind + p + "is_w = icmp eq i32 " + mode + ", 1");
    out.push_back(ind + p + "is_m = icmp eq i32 " + mode + ", 2");
    out.push_back(ind + p + "is_b = icmp eq i32 " + mode + ", 4");
    out.push_back(ind + p + "is_mo = icmp eq i32 " + mode + ", 5");
    out.push_back(ind + p + "v1 = select i1 " + p + "is_w, i32 " + p + "wr, i32 " + p + "cl");
    out.push_back(ind + p + "v2 = select i1 " + p + "is_m, i32 " + p + "mr, i32 " + p + "v1");
    out.push_back(ind + p + "v3 = select i1 " + p + "is_mo, i32 " + p + "mo, i32 " + p + "v2");
    out.push_back(ind + p + "oob_e = or i1 " + p + "lt0, " + p + "ge");
    out.push_back(ind + p + "oob = and i1 " + p + "is_b, " + p + "oob_e");
    out_oob = p + "oob";
    return p + "v3";
  };

  auto emit_prolog = [&](const std::string &ind) {
    if (is_sm66) {
      if (need_cb) {
        out.push_back(ind + "%__sc_cbb = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 " +
                      std::to_string(D3DMTL_SIDECAR_SPACE) + ", i8 2 }, i32 0, i1 false)");
        out.push_back(ind + "%__sc_cb = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %__sc_cbb, %dx.types.ResourceProperties { i32 13, i32 512 })");
      }
      auto emit_t = [&](const char *nm, uint32_t reg) {
        out.push_back(ind + std::string(nm) + "b = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 " +
                      std::to_string(reg) + ", i32 " + std::to_string(reg) + ", i32 " + std::to_string(D3DMTL_SIDECAR_SPACE) +
                      ", i8 0 }, i32 " + std::to_string(reg) + ", i1 false)");
        out.push_back(ind + std::string(nm) + " = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle " +
                      std::string(nm) + "b, %dx.types.ResourceProperties { i32 11, i32 0 })");
      };
      if (need_t0) emit_t("%__sc_t0", 0);
      if (need_t1) emit_t("%__sc_t1", 1);
      if (need_t2) emit_t("%__sc_t2", 2);
      if (need_t3) emit_t("%__sc_t3", 3);
    } else {
      if (need_cb)
        out.push_back(ind + "%__sc_cb = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 " +
                      std::to_string(cb_rid) + ", i32 0, i1 false)");
      if (need_t0)
        out.push_back(ind + "%__sc_t0 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 " +
                      std::to_string(t0_rid) + ", i32 0, i1 false)");
      if (need_t1)
        out.push_back(ind + "%__sc_t1 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 " +
                      std::to_string(t1_rid) + ", i32 1, i1 false)");
      if (need_t2)
        out.push_back(ind + "%__sc_t2 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 " +
                      std::to_string(t2_rid) + ", i32 2, i1 false)");
      if (need_t3)
        out.push_back(ind + "%__sc_t3 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 " +
                      std::to_string(t3_rid) + ", i32 3, i1 false)");
    }
    emitted_prolog = true;
  };

  for (const auto &l : lines) {
    if (l.rfind("define void @", 0) == 0 && l.back() == '{') {
      in_entry = true;
      emitted_prolog = false;
      cur_blk = "0";
      entry_out_start = out.size();
      blk_remap.clear();
      out.push_back(l);
      continue;
    }
    if (in_entry && !emitted_prolog) {
      std::string tr = trim_sc(l);
      if ((!tr.empty() && tr.back() == ':') || tr.rfind("; <label>:", 0) == 0) {
        std::smatch lm;
        if (std::regex_match(l, lm, num_lbl_re)) cur_blk = lm[1].str();
        else if (std::regex_match(l, lm, nam_lbl_re)) cur_blk = lm[1].str();
        out.push_back(l);
        continue;
      }
      emit_prolog("  ");
    }
    if (in_entry && l == "}") {
      if (!blk_remap.empty()) {
        for (size_t idx = entry_out_start; idx < out.size(); idx++) {
          auto &pl = out[idx];
          if (pl.find(" = phi ") == std::string::npos) continue;
          for (const auto &kv : blk_remap) {
            const char *suffixes[2] = {" ]", "]"};
            for (const char *suf : suffixes) {
              const std::string needle = ", %" + kv.first + suf;
              const std::string repl = ", %" + kv.second + suf;
              size_t pos = 0;
              while ((pos = pl.find(needle, pos)) != std::string::npos) {
                pl.replace(pos, needle.size(), repl);
                pos += repl.size();
              }
            }
          }
        }
      }
      in_entry = false;
      out.push_back(l);
      continue;
    }
    if (in_entry) {
      std::smatch lm;
      if (std::regex_match(l, lm, num_lbl_re)) cur_blk = lm[1].str();
      else if (std::regex_match(l, lm, nam_lbl_re)) cur_blk = lm[1].str();
    }

    std::smatch m;
    if (in_entry && any_ms_dims && l.find("@dx.op.getDimensions(") != std::string::npos && std::regex_match(l, m, dims_re)) {
      auto it = handles.find(m[3].str());
      if (it != handles.end() && (it->second.kind == 3u || it->second.kind == 8u)) {
        const std::string ind = m[1].str();
        const std::string dst = m[2].str();
        const std::string p = "%__scd" + std::to_string(++uid) + "_";
        out.push_back(ind + p + "orig = call %dx.types.Dimensions @dx.op.getDimensions(i32 72, %dx.types.Handle " +
                      m[3].str() + ", i32 " + m[4].str() + ")" + m[5].str());
        std::string sl = emit_slot_index(ind, it->second, p + "s");
        out.push_back(ind + p + "bo = shl i32 " + sl + ", 6");
        emit_raw4(ind, p + "r0", "%__sc_t0", p + "bo");
        out.push_back(ind + p + "ff = extractvalue %dx.types.ResRet.i32 " + p + "r0, 0");
        out.push_back(ind + p + "sc0 = lshr i32 " + p + "ff, 8");
        out.push_back(ind + p + "sc = and i32 " + p + "sc0, 15");
        out.push_back(ind + dst + " = insertvalue %dx.types.Dimensions " + p + "orig, i32 " + p + "sc, 3");
        count++;
        continue;
      }
    }

    if (in_entry && any_ms_spos && l.find("@dx.op.texture2DMSGetSamplePosition(") != std::string::npos &&
        std::regex_match(l, m, spos_re)) {
      auto it = handles.find(m[3].str());
      if (it != handles.end() && (it->second.kind == 3u || it->second.kind == 8u)) {
        const std::string ind = m[1].str();
        const std::string dst = m[2].str();
        const std::string idx = trim_sc(m[4].str());
        const std::string p = "%__scp" + std::to_string(++uid) + "_";
        out.push_back(ind + p + "orig = call %dx.types.SamplePos @dx.op.texture2DMSGetSamplePosition(i32 75, %dx.types.Handle " +
                      m[3].str() + ", i32 " + idx + ")" + m[5].str());
        out.push_back(ind + p + "ox = extractvalue %dx.types.SamplePos " + p + "orig, 0");
        out.push_back(ind + p + "oy = extractvalue %dx.types.SamplePos " + p + "orig, 1");
        std::string sl = emit_slot_index(ind, it->second, p + "s");
        out.push_back(ind + p + "bo = shl i32 " + sl + ", 6");
        emit_raw4(ind, p + "r0", "%__sc_t0", p + "bo");
        out.push_back(ind + p + "ff = extractvalue %dx.types.ResRet.i32 " + p + "r0, 0");
        out.push_back(ind + p + "sc0 = lshr i32 " + p + "ff, 8");
        out.push_back(ind + p + "sc = and i32 " + p + "sc0, 15");
        out.push_back(ind + p + "oob = icmp uge i32 " + idx + ", " + p + "sc");
        out.push_back(ind + p + "le1 = icmp ule i32 " + p + "sc, 1");
        out.push_back(ind + p + "is8 = icmp eq i32 " + p + "sc, 8");
        struct PosStr { const char *x, *y; };
        static const PosStr kPos8[8] = {
            {"6.250000e-02", "-1.875000e-01"},  {"-6.250000e-02", "1.875000e-01"},
            {"3.125000e-01", "6.250000e-02"},   {"-1.875000e-01", "-3.125000e-01"},
            {"-3.125000e-01", "3.125000e-01"},  {"-4.375000e-01", "-6.250000e-02"},
            {"1.875000e-01", "4.375000e-01"},   {"4.375000e-01", "-4.375000e-01"},
        };
        std::string x8 = "0.000000e+00", y8 = "0.000000e+00";
        for (int k = 0; k < 8; k++) {
          const std::string ks = std::to_string(k);
          out.push_back(ind + p + "e" + ks + " = icmp eq i32 " + idx + ", " + ks);
          out.push_back(ind + p + "x" + ks + " = select i1 " + p + "e" + ks + ", float " + kPos8[k].x + ", float " + x8);
          out.push_back(ind + p + "y" + ks + " = select i1 " + p + "e" + ks + ", float " + kPos8[k].y + ", float " + y8);
          x8 = p + "x" + ks;
          y8 = p + "y" + ks;
        }
        out.push_back(ind + p + "bx = select i1 " + p + "is8, float " + x8 + ", float " + p + "ox");
        out.push_back(ind + p + "by = select i1 " + p + "is8, float " + y8 + ", float " + p + "oy");
        out.push_back(ind + p + "cf = and i32 " + p + "ff, " + std::to_string(D3DMTL_SC_VIEW_CENTERED));
        out.push_back(ind + p + "isc = icmp ne i32 " + p + "cf, 0");
        out.push_back(ind + p + "z0 = or i1 " + p + "oob, " + p + "le1");
        out.push_back(ind + p + "zero = or i1 " + p + "z0, " + p + "isc");
        out.push_back(ind + p + "fx = select i1 " + p + "zero, float 0.000000e+00, float " + p + "bx");
        out.push_back(ind + p + "fy = select i1 " + p + "zero, float 0.000000e+00, float " + p + "by");
        out.push_back(ind + p + "s0 = insertvalue %dx.types.SamplePos undef, float " + p + "fx, 0");
        out.push_back(ind + dst + " = insertvalue %dx.types.SamplePos " + p + "s0, float " + p + "fy, 1");
        count++;
        continue;
      }
    }

    if (in_entry && any_ms8_load && l.find("@dx.op.textureLoad.") != std::string::npos && std::regex_match(l, m, tload_re)) {
      auto it = handles.find(m[5].str());
      if (it != handles.end() && (it->second.kind == 3u || it->second.kind == 8u)) {
        const std::string ind = m[1].str();
        const std::string dst = m[2].str();
        const std::string res_ty = m[3].str();
        const std::string suf = m[4].str();
        const std::string orig_h = m[5].str();
        const std::string sidx = trim_sc(m[6].str());
        const std::string p = "%__scm" + std::to_string(++uid) + "_";
        const std::string pnm = "__scm" + std::to_string(uid) + "_";
        const bool can_ms1 = is_sm66
            ? !it->second.raw_handle.empty()
            : (it->second.orig_rid >= 0 && ms1_alias_rid.count((uint32_t)it->second.orig_rid) &&
               ms1_alias_rid[(uint32_t)it->second.orig_rid] != 0u);
        std::string sl = emit_slot_index(ind, it->second, p + "s");
        out.push_back(ind + p + "bo = shl i32 " + sl + ", 6");
        emit_raw4(ind, p + "r0", "%__sc_t0", p + "bo");
        out.push_back(ind + p + "ff = extractvalue %dx.types.ResRet.i32 " + p + "r0, 0");
        out.push_back(ind + p + "sc0 = lshr i32 " + p + "ff, 8");
        out.push_back(ind + p + "sc = and i32 " + p + "sc0, 15");
        if (can_ms1) {
          const std::string b1 = pnm + "b1";
          const std::string bn = pnm + "bn";
          const std::string bm = pnm + "bm";
          const std::string elt_ty = (suf == "f32") ? "float" : (suf == "f16") ? "half" : (suf == "i16") ? "i16" : "i32";
          const std::string zval = (suf == "f32" || suf == "f16") ? "0.000000e+00" : "0";
          out.push_back(ind + p + "is1 = icmp eq i32 " + p + "sc, 1");
          out.push_back(ind + "br i1 " + p + "is1, label %" + b1 + ", label %" + bn);
          out.push_back(b1 + ":");
          if (is_sm66) {
            const uint32_t new_kind = (it->second.kind == 3u) ? 2u : 7u;
            const int32_t p0_2d = (int32_t)(((uint32_t)it->second.ann_p0 & ~0xffu) | new_kind);
            out.push_back(ind + p + "h2d = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle " +
                          it->second.raw_handle + ", %dx.types.ResourceProperties { i32 " + std::to_string(p0_2d) +
                          ", i32 " + std::to_string(it->second.ann_p1) + " })");
          } else {
            const uint32_t arid = ms1_alias_rid[(uint32_t)it->second.orig_rid];
            out.push_back(ind + p + "h2d = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 " +
                          std::to_string(arid) + ", i32 " + it->second.reg_idx + ", i1 " + it->second.non_uniform + ")");
          }
          out.push_back(ind + p + "l1 = call " + res_ty + " @dx.op.textureLoad." + suf +
                        "(i32 66, %dx.types.Handle " + p + "h2d, i32 0, i32 " + m[7].str() +
                        ", i32 " + m[8].str() + ", i32 " + m[9].str() + ", i32 " + m[10].str() +
                        ", i32 " + m[11].str() + ", i32 " + m[12].str() + ")" + m[13].str());
          out.push_back(ind + p + "s0 = icmp eq i32 " + sidx + ", 0");
          std::string cur_agg = "undef";
          for (int ln = 0; ln < 4; ln++) {
            const std::string ls = std::to_string(ln);
            out.push_back(ind + p + "e" + ls + " = extractvalue " + res_ty + " " + p + "l1, " + ls);
            out.push_back(ind + p + "z" + ls + " = select i1 " + p + "s0, " + elt_ty + " " + p + "e" + ls + ", " + elt_ty + " " + zval);
            out.push_back(ind + p + "a" + ls + " = insertvalue " + res_ty + " " + cur_agg + ", " + elt_ty + " " + p + "z" + ls + ", " + ls);
            cur_agg = p + "a" + ls;
          }
          out.push_back(ind + p + "e4 = extractvalue " + res_ty + " " + p + "l1, 4");
          out.push_back(ind + p + "r1 = insertvalue " + res_ty + " " + cur_agg + ", i32 " + p + "e4, 4");
          out.push_back(ind + "br label %" + bm);
          out.push_back(bn + ":");
          std::string es_arg = sidx;
          if (in->hw_max_msaa < 8u) {
            out.push_back(ind + p + "is8 = icmp eq i32 " + p + "sc, 8");
            out.push_back(ind + p + "hs = lshr i32 " + sidx + ", 1");
            out.push_back(ind + p + "es = select i1 " + p + "is8, i32 " + p + "hs, i32 " + sidx);
            es_arg = p + "es";
          }
          out.push_back(ind + p + "ln = call " + res_ty + " @dx.op.textureLoad." + suf +
                        "(i32 66, %dx.types.Handle " + orig_h + ", i32 " + es_arg + ", i32 " + m[7].str() +
                        ", i32 " + m[8].str() + ", i32 " + m[9].str() + ", i32 " + m[10].str() +
                        ", i32 " + m[11].str() + ", i32 " + m[12].str() + ")" + m[13].str());
          out.push_back(ind + "br label %" + bm);
          out.push_back(bm + ":");
          out.push_back(ind + dst + " = phi " + res_ty + " [ " + p + "r1, %" + b1 + " ], [ " + p + "ln, %" + bn + " ]");
          blk_remap[cur_blk] = bm;
        } else {
          out.push_back(ind + p + "is8 = icmp eq i32 " + p + "sc, 8");
          out.push_back(ind + p + "hs = lshr i32 " + sidx + ", 1");
          out.push_back(ind + p + "es = select i1 " + p + "is8, i32 " + p + "hs, i32 " + sidx);
          out.push_back(ind + dst + " = call " + res_ty + " @dx.op.textureLoad." + suf +
                        "(i32 66, %dx.types.Handle " + orig_h + ", i32 " + p + "es, i32 " + m[7].str() +
                        ", i32 " + m[8].str() + ", i32 " + m[9].str() + ", i32 " + m[10].str() +
                        ", i32 " + m[11].str() + ", i32 " + m[12].str() + ")" + m[13].str());
        }
        count++;
        continue;
      }
    }

    if (in_entry && any_cafm && l.find("@dx.op.checkAccessFullyMapped") != std::string::npos && std::regex_match(l, m, cafm_re)) {
      auto sit = status_to_res.find(m[3].str());
      if (sit != status_to_res.end() && tex_ops.count(sit->second)) {
        const TexOpInfo &op = tex_ops[sit->second];
        auto hit = handles.find(op.tex_h);
        if (hit != handles.end()) {
          const HandleInfo &thi = hit->second;
          const std::string ind = m[1].str();
          const std::string dst = m[2].str();
          const std::string p = "%__scr" + std::to_string(++uid) + "_";

          if (op.opcode == 68 || op.opcode == 139) {
            std::string poff_v, voff_v, stride_v;
            if (thi.is_root_srv) {
              poff_v = emit_cb_word(ind, (uint32_t)thi.root_param, p + "rp");
              voff_v = emit_cb_word(ind, 64u + (uint32_t)thi.root_param, p + "rv");
              stride_v = std::to_string(std::max<uint32_t>(1u, thi.stride));
            } else {
              std::string tslot = emit_slot_index(ind, thi, p + "ts");
              out.push_back(ind + p + "tbo = shl i32 " + tslot + ", 6");
              out.push_back(ind + p + "tbo1 = or i32 " + p + "tbo, 16");
              emit_raw4(ind, p + "tr1", "%__sc_t0", p + "tbo1");
              out.push_back(ind + p + "tbo2 = or i32 " + p + "tbo, 32");
              emit_raw4(ind, p + "tr2", "%__sc_t0", p + "tbo2");
              out.push_back(ind + p + "poff = extractvalue %dx.types.ResRet.i32 " + p + "tr1, 0");
              out.push_back(ind + p + "voff = extractvalue %dx.types.ResRet.i32 " + p + "tr1, 3");
              out.push_back(ind + p + "st0 = extractvalue %dx.types.ResRet.i32 " + p + "tr2, 0");
              poff_v = p + "poff";
              voff_v = p + "voff";
              stride_v = p + "st0";
            }
            out.push_back(ind + p + "nonsp = icmp eq i32 " + poff_v + ", -1");
            out.push_back(ind + p + "spo = select i1 " + p + "nonsp, i32 0, i32 " + poff_v);
            std::string idx_v = (op.nargs > 0 && op.args[0] != "undef") ? op.args[0] : "0";
            std::string eoff_v = (op.nargs > 1 && op.args[1] != "undef") ? op.args[1] : "0";
            std::string boff_v;
            if (thi.kind == 11u) {
              boff_v = idx_v;
            } else {
              out.push_back(ind + p + "bm = mul i32 " + idx_v + ", " + stride_v);
              if (eoff_v != "0") {
                out.push_back(ind + p + "ba = add i32 " + p + "bm, " + eoff_v);
                boff_v = p + "ba";
              } else {
                boff_v = p + "bm";
              }
            }
            uint32_t span = 3u;
            if (op.opcode == 139 && op.nargs > 2) {
              int mk = std::atoi(op.args[2].c_str());
              span = (mk == 0 || (mk & 8)) ? 15u : (mk & 4) ? 11u : (mk & 2) ? 7u : 3u;
            } else if (op.opcode == 68) {
              if (op.max_lane < 0) span = (thi.kind == 11u) ? 15u : 3u;
              else span = (op.max_lane >= 3) ? 15u : (op.max_lane == 2) ? 11u : (op.max_lane == 1) ? 7u : 3u;
            }
            out.push_back(ind + p + "a0 = add i32 " + voff_v + ", " + boff_v);
            out.push_back(ind + p + "a1 = add i32 " + p + "a0, " + std::to_string(span));
            out.push_back(ind + p + "t0 = lshr i32 " + p + "a0, 16");
            out.push_back(ind + p + "t1 = lshr i32 " + p + "a1, 16");
            auto check_bt = [&](const std::string &bp, const std::string &ti) -> std::string {
              out.push_back(ind + bp + "wi = lshr i32 " + ti + ", 5");
              out.push_back(ind + bp + "wb = shl i32 " + bp + "wi, 2");
              out.push_back(ind + bp + "o0 = add i32 " + p + "spo, 320");
              out.push_back(ind + bp + "o1 = add i32 " + bp + "o0, " + bp + "wb");
              emit_raw4(ind, bp + "rw", "%__sc_t2", bp + "o1");
              out.push_back(ind + bp + "wd = extractvalue %dx.types.ResRet.i32 " + bp + "rw, 0");
              out.push_back(ind + bp + "bi = and i32 " + ti + ", 31");
              out.push_back(ind + bp + "sh = lshr i32 " + bp + "wd, " + bp + "bi");
              out.push_back(ind + bp + "bt = and i32 " + bp + "sh, 1");
              out.push_back(ind + bp + "ok = icmp ne i32 " + bp + "bt, 0");
              return bp + "ok";
            };
            std::string ok0 = check_bt(p + "b0_", p + "t0");
            std::string ok1 = check_bt(p + "b1_", p + "t1");
            out.push_back(ind + p + "ok01 = and i1 " + ok0 + ", " + ok1);
            out.push_back(ind + dst + " = or i1 " + p + "nonsp, " + p + "ok01");
            count++;
            continue;
          }

          std::string tslot = emit_slot_index(ind, thi, p + "ts");
          out.push_back(ind + p + "tbo = shl i32 " + tslot + ", 6");
          emit_raw4(ind, p + "tr0", "%__sc_t0", p + "tbo");
          out.push_back(ind + p + "tbo1 = or i32 " + p + "tbo, 16");
          emit_raw4(ind, p + "tr1", "%__sc_t0", p + "tbo1");
          out.push_back(ind + p + "tbo2 = or i32 " + p + "tbo, 32");
          emit_raw4(ind, p + "tr2", "%__sc_t0", p + "tbo2");

          out.push_back(ind + p + "minl_i = extractvalue %dx.types.ResRet.i32 " + p + "tr0, 2");
          out.push_back(ind + p + "subi = extractvalue %dx.types.ResRet.i32 " + p + "tr0, 3");
          out.push_back(ind + p + "poff = extractvalue %dx.types.ResRet.i32 " + p + "tr1, 0");
          out.push_back(ind + p + "rw0 = extractvalue %dx.types.ResRet.i32 " + p + "tr1, 3");
          out.push_back(ind + p + "rh0 = extractvalue %dx.types.ResRet.i32 " + p + "tr2, 0");
          out.push_back(ind + p + "rd0 = extractvalue %dx.types.ResRet.i32 " + p + "tr2, 1");

          out.push_back(ind + p + "lvl0 = and i32 " + p + "subi, 255");
          out.push_back(ind + p + "nl0 = lshr i32 " + p + "subi, 8");
          out.push_back(ind + p + "nlvl = and i32 " + p + "nl0, 255");
          out.push_back(ind + p + "sl0 = lshr i32 " + p + "subi, 16");

          out.push_back(ind + p + "nonsp = icmp eq i32 " + p + "poff, -1");
          out.push_back(ind + p + "spo = select i1 " + p + "nonsp, i32 0, i32 " + p + "poff");

          emit_raw4(ind, p + "h0", "%__sc_t2", p + "spo");
          out.push_back(ind + p + "spo1 = add i32 " + p + "spo, 16");
          emit_raw4(ind, p + "h1", "%__sc_t2", p + "spo1");
          out.push_back(ind + p + "tw0 = extractvalue %dx.types.ResRet.i32 " + p + "h0, 0");
          out.push_back(ind + p + "th0 = extractvalue %dx.types.ResRet.i32 " + p + "h0, 1");
          out.push_back(ind + p + "td0 = extractvalue %dx.types.ResRet.i32 " + p + "h0, 2");
          out.push_back(ind + p + "stdm = extractvalue %dx.types.ResRet.i32 " + p + "h0, 3");
          out.push_back(ind + p + "totm = extractvalue %dx.types.ResRet.i32 " + p + "h1, 0");
          out.push_back(ind + p + "slic = extractvalue %dx.types.ResRet.i32 " + p + "h1, 1");
          out.push_back(ind + p + "stdt = extractvalue %dx.types.ResRet.i32 " + p + "h1, 2");
          out.push_back(ind + p + "tailt = extractvalue %dx.types.ResRet.i32 " + p + "h1, 3");
          out.push_back(ind + p + "twz = icmp eq i32 " + p + "tw0, 0");
          out.push_back(ind + p + "tw = select i1 " + p + "twz, i32 1, i32 " + p + "tw0");
          out.push_back(ind + p + "thz = icmp eq i32 " + p + "th0, 0");
          out.push_back(ind + p + "th = select i1 " + p + "thz, i32 1, i32 " + p + "th0");
          out.push_back(ind + p + "tdz = icmp eq i32 " + p + "td0, 0");
          out.push_back(ind + p + "td = select i1 " + p + "tdz, i32 1, i32 " + p + "td0");

          if (op.opcode == 66) {
            auto add_off = [&](const std::string &v, const std::string &off, const std::string &nm) -> std::string {
              if (v == "undef") return "0";
              if (off == "undef" || off == "0") return v;
              out.push_back(ind + p + nm + " = add i32 " + v + ", " + off);
              return p + nm;
            };
            std::string cx = add_off(op.args[1], op.args[4], "cx");
            std::string cy = add_off(op.args[2], op.args[5], "cy");
            std::string cz_raw = add_off(op.args[3], op.args[6], "cz");
            std::string mip_arg = op.args[0] == "undef" ? "0" : op.args[0];
            out.push_back(ind + p + "mabs = add i32 " + p + "lvl0, " + mip_arg);
            std::string sl_abs = p + "sl0";
            std::string z_val = "0";
            if (thi.kind == 7u) {
              out.push_back(ind + p + "slabs = add i32 " + p + "sl0, " + cz_raw);
              sl_abs = p + "slabs";
            } else if (thi.kind == 4u) {
              z_val = cz_raw;
            }
            std::string tok = emit_check_tile(ind, p + "t_", p + "spo", p + "tw", p + "th", p + "td",
                                              p + "stdm", p + "totm", p + "slic", p + "stdt", p + "tailt",
                                              cx, cy, z_val, sl_abs, p + "mabs");
            out.push_back(ind + p + "negx = icmp slt i32 " + cx + ", 0");
            out.push_back(ind + p + "negy = icmp slt i32 " + cy + ", 0");
            out.push_back(ind + p + "negz = icmp slt i32 " + z_val + ", 0");
            out.push_back(ind + p + "neg0 = or i1 " + p + "negx, " + p + "negy");
            out.push_back(ind + p + "neg1 = or i1 " + p + "neg0, " + p + "negz");
            out.push_back(ind + p + "ok0 = or i1 " + p + "nonsp, " + p + "neg1");
            out.push_back(ind + dst + " = or i1 " + p + "ok0, " + tok);
            count++;
            continue;
          } else if (op.opcode >= 60 && op.opcode <= 65 && handles.count(op.smp_h)) {
            const HandleInfo &shi = handles[op.smp_h];
            std::string sslot = emit_slot_index(ind, shi, p + "ss");
            const std::string smp_buf = shi.is_static ? "%__sc_t3" : "%__sc_t1";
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
            out.push_back(ind + p + "tminl = bitcast i32 " + p + "minl_i to float");
            out.push_back(ind + p + "au = and i32 " + p + "spkd, 15");
            out.push_back(ind + p + "av0 = lshr i32 " + p + "spkd, 4");
            out.push_back(ind + p + "av = and i32 " + p + "av0, 15");
            out.push_back(ind + p + "an0 = lshr i32 " + p + "spkd, 16");
            out.push_back(ind + p + "an_i = and i32 " + p + "an0, 255");
            out.push_back(ind + p + "an_f = uitofp i32 " + p + "an_i to float");

            const std::string cu = op.args[0] == "undef" ? "0.000000e+00" : op.args[0];
            const std::string cv = op.args[1] == "undef" ? "0.000000e+00" : op.args[1];
            const std::string ox = op.args[4] == "undef" ? "0" : op.args[4];
            const std::string oy = op.args[5] == "undef" ? "0" : op.args[5];
            out.push_back(ind + p + "w_sh = lshr i32 " + p + "rw0, " + p + "lvl0");
            out.push_back(ind + p + "w_z = icmp eq i32 " + p + "w_sh, 0");
            out.push_back(ind + p + "vw0 = select i1 " + p + "w_z, i32 1, i32 " + p + "w_sh");
            out.push_back(ind + p + "h_sh = lshr i32 " + p + "rh0, " + p + "lvl0");
            out.push_back(ind + p + "h_z = icmp eq i32 " + p + "h_sh, 0");
            out.push_back(ind + p + "vh0 = select i1 " + p + "h_z, i32 1, i32 " + p + "h_sh");
            out.push_back(ind + p + "wf0 = uitofp i32 " + p + "vw0 to float");
            out.push_back(ind + p + "hf0 = uitofp i32 " + p + "vh0 to float");

            std::string raw_lod = "0.000000e+00";
            std::string inst_clamp = "undef";
            std::string aniso_flag = "false";
            std::string dux_t = "0.000000e+00", duy_t = "0.000000e+00", dvx_t = "0.000000e+00", dvy_t = "0.000000e+00";

            if (op.opcode == 62) {
              std::string la = op.args[7] == "undef" ? "0.000000e+00" : op.args[7];
              out.push_back(ind + p + "l_bl = fadd float " + la + ", " + p + "sbias");
              raw_lod = p + "l_bl";
            } else if (op.opcode == 65) {
              raw_lod = p + "sbias";
            } else {
              std::string ddx_u = "0.000000e+00", ddx_v = "0.000000e+00", ddy_u = "0.000000e+00", ddy_v = "0.000000e+00";
              if (op.opcode == 63) {
                ddx_u = op.args[7] == "undef" ? "0.000000e+00" : op.args[7];
                ddx_v = op.args[8] == "undef" ? "0.000000e+00" : op.args[8];
                ddy_u = op.args[10] == "undef" ? "0.000000e+00" : op.args[10];
                ddy_v = op.args[11] == "undef" ? "0.000000e+00" : op.args[11];
                if (op.nargs > 13) inst_clamp = op.args[13];
              } else {
                if (is_ps) {
                  used_deriv = true;
                  out.push_back(ind + p + "dxu = call float @dx.op.unary.f32(i32 83, float " + cu + ")");
                  out.push_back(ind + p + "dxv = call float @dx.op.unary.f32(i32 83, float " + cv + ")");
                  out.push_back(ind + p + "dyu = call float @dx.op.unary.f32(i32 84, float " + cu + ")");
                  out.push_back(ind + p + "dyv = call float @dx.op.unary.f32(i32 84, float " + cv + ")");
                  ddx_u = p + "dxu"; ddx_v = p + "dxv"; ddy_u = p + "dyu"; ddy_v = p + "dyv";
                }
                if (op.opcode == 60 && op.nargs > 7) inst_clamp = op.args[7];
                if (op.opcode == 61 && op.nargs > 8) inst_clamp = op.args[8];
                if (op.opcode == 64 && op.nargs > 8) inst_clamp = op.args[8];
              }
              out.push_back(ind + p + "txu = fmul float " + ddx_u + ", " + p + "wf0");
              out.push_back(ind + p + "txv = fmul float " + ddx_v + ", " + p + "hf0");
              out.push_back(ind + p + "tyu = fmul float " + ddy_u + ", " + p + "wf0");
              out.push_back(ind + p + "tyv = fmul float " + ddy_v + ", " + p + "hf0");
              dux_t = p + "txu"; dvx_t = p + "txv"; duy_t = p + "tyu"; dvy_t = p + "tyv";
              out.push_back(ind + p + "lx2 = fmul float " + p + "txu, " + p + "txu");
              out.push_back(ind + p + "lx3 = fmul float " + p + "txv, " + p + "txv");
              out.push_back(ind + p + "lx4 = fadd float " + p + "lx2, " + p + "lx3");
              out.push_back(ind + p + "ly2 = fmul float " + p + "tyu, " + p + "tyu");
              out.push_back(ind + p + "ly3 = fmul float " + p + "tyv, " + p + "tyv");
              out.push_back(ind + p + "ly4 = fadd float " + p + "ly2, " + p + "ly3");
              used_unary_f = true;
              used_fmax_fmin = true;
              out.push_back(ind + p + "lx = call float @dx.op.unary.f32(i32 24, float " + p + "lx4)");
              out.push_back(ind + p + "ly = call float @dx.op.unary.f32(i32 24, float " + p + "ly4)");
              out.push_back(ind + p + "maj = call float @dx.op.binary.f32(i32 35, float " + p + "lx, float " + p + "ly)");
              out.push_back(ind + p + "d1 = fmul float " + p + "txu, " + p + "tyv");
              out.push_back(ind + p + "d2 = fmul float " + p + "txv, " + p + "tyu");
              out.push_back(ind + p + "d3 = fsub float " + p + "d1, " + p + "d2");
              out.push_back(ind + p + "det = call float @dx.op.unary.f32(i32 6, float " + p + "d3)");
              out.push_back(ind + p + "m_an = fdiv float " + p + "maj, " + p + "an_f");
              out.push_back(ind + p + "m_dt = fdiv float " + p + "det, " + p + "maj");
              out.push_back(ind + p + "minr = call float @dx.op.binary.f32(i32 35, float " + p + "m_an, float " + p + "m_dt)");
              out.push_back(ind + p + "fa_b = and i32 " + p + "sflt, 64");
              out.push_back(ind + p + "fa_0 = icmp ne i32 " + p + "fa_b, 0");
              out.push_back(ind + p + "fa_1 = icmp ugt i32 " + p + "an_i, 1");
              out.push_back(ind + p + "is_an = and i1 " + p + "fa_0, " + p + "fa_1");
              aniso_flag = p + "is_an";
              out.push_back(ind + p + "flen = select i1 " + p + "is_an, float " + p + "minr, float " + p + "maj");
              out.push_back(ind + p + "flp = call float @dx.op.binary.f32(i32 35, float " + p + "flen, float 0x3E7AD7F2A0000000)");
              out.push_back(ind + p + "lg = call float @dx.op.unary.f32(i32 23, float " + p + "flp)");
              out.push_back(ind + p + "l_b0 = fadd float " + p + "lg, " + p + "sbias");
              raw_lod = p + "l_b0";
              if (op.opcode == 61 && op.args[7] != "undef") {
                out.push_back(ind + p + "l_b1 = fadd float " + raw_lod + ", " + op.args[7]);
                raw_lod = p + "l_b1";
              }
            }
            used_fmax_fmin = true;
            used_unary_f = true;
            out.push_back(ind + p + "lc0 = call float @dx.op.binary.f32(i32 36, float " + raw_lod + ", float " + p + "smaxl)");
            out.push_back(ind + p + "lc1 = call float @dx.op.binary.f32(i32 35, float " + p + "lc0, float " + p + "sminl)");
            out.push_back(ind + p + "lc2 = call float @dx.op.binary.f32(i32 35, float " + p + "lc1, float " + p + "tminl)");
            std::string lc = p + "lc2";
            if (inst_clamp != "undef") {
              out.push_back(ind + p + "lc3 = call float @dx.op.binary.f32(i32 35, float " + lc + ", float " + inst_clamp + ")");
              lc = p + "lc3";
            }
            out.push_back(ind + p + "nl1 = sub i32 " + p + "nlvl, 1");
            out.push_back(ind + p + "nl1f = sitofp i32 " + p + "nl1 to float");
            out.push_back(ind + p + "lc4 = call float @dx.op.binary.f32(i32 35, float " + lc + ", float 0.000000e+00)");
            out.push_back(ind + p + "elod = call float @dx.op.binary.f32(i32 36, float " + p + "lc4, float " + p + "nl1f)");

            out.push_back(ind + p + "fl_l = call float @dx.op.unary.f32(i32 27, float " + p + "elod)");
            out.push_back(ind + p + "frac_l = fsub float " + p + "elod, " + p + "fl_l");
            out.push_back(ind + p + "mipl_b = and i32 " + p + "sflt, 1");
            out.push_back(ind + p + "mipl = icmp ne i32 " + p + "mipl_b, 0");
            out.push_back(ind + p + "lp5 = fadd float " + p + "elod, 5.000000e-01");
            out.push_back(ind + p + "np_f = call float @dx.op.unary.f32(i32 27, float " + p + "lp5)");
            out.push_back(ind + p + "np_c = call float @dx.op.binary.f32(i32 36, float " + p + "np_f, float " + p + "nl1f)");
            out.push_back(ind + p + "m0_lin = fptosi float " + p + "fl_l to i32");
            out.push_back(ind + p + "m0_pt = fptosi float " + p + "np_c to i32");
            out.push_back(ind + p + "m0 = select i1 " + p + "mipl, i32 " + p + "m0_lin, i32 " + p + "m0_pt");
            out.push_back(ind + p + "m1_0 = add i32 " + p + "m0, 1");
            out.push_back(ind + p + "m1_g = icmp sgt i32 " + p + "m1_0, " + p + "nl1");
            out.push_back(ind + p + "m1 = select i1 " + p + "m1_g, i32 " + p + "nl1, i32 " + p + "m1_0");
            out.push_back(ind + p + "f_nz = fcmp ogt float " + p + "frac_l, 0.000000e+00");
            out.push_back(ind + p + "m_ne = icmp ne i32 " + p + "m0, " + p + "m1");
            out.push_back(ind + p + "u_m1a = and i1 " + p + "mipl, " + p + "f_nz");
            out.push_back(ind + p + "use_m1 = and i1 " + p + "u_m1a, " + p + "m_ne");

            out.push_back(ind + p + "is_mag = fcmp ole float " + lc + ", 0.000000e+00");
            out.push_back(ind + p + "mag_b = and i32 " + p + "sflt, 4");
            out.push_back(ind + p + "min_b = and i32 " + p + "sflt, 16");
            out.push_back(ind + p + "ani_b = and i32 " + p + "sflt, 64");
            out.push_back(ind + p + "f_sel = select i1 " + p + "is_mag, i32 " + p + "mag_b, i32 " + p + "min_b");
            out.push_back(ind + p + "f_or = or i32 " + p + "f_sel, " + p + "ani_b");
            out.push_back(ind + p + "is_lin = icmp ne i32 " + p + "f_or, 0");

            auto emit_mip_check = [&](const std::string &mp, const std::string &m_rel,
                                      const std::string &u_in, const std::string &v_in) -> std::string {
              out.push_back(ind + mp + "ma = add i32 " + p + "lvl0, " + m_rel);
              out.push_back(ind + mp + "mw0 = lshr i32 " + p + "rw0, " + mp + "ma");
              out.push_back(ind + mp + "mwz = icmp eq i32 " + mp + "mw0, 0");
              out.push_back(ind + mp + "mw = select i1 " + mp + "mwz, i32 1, i32 " + mp + "mw0");
              out.push_back(ind + mp + "mh0 = lshr i32 " + p + "rh0, " + mp + "ma");
              out.push_back(ind + mp + "mhz = icmp eq i32 " + mp + "mh0, 0");
              out.push_back(ind + mp + "mh = select i1 " + mp + "mhz, i32 1, i32 " + mp + "mh0");
              out.push_back(ind + mp + "mwf = uitofp i32 " + mp + "mw to float");
              out.push_back(ind + mp + "mhf = uitofp i32 " + mp + "mh to float");
              out.push_back(ind + mp + "uf = fmul float " + u_in + ", " + mp + "mwf");
              out.push_back(ind + mp + "vf = fmul float " + v_in + ", " + mp + "mhf");
              out.push_back(ind + mp + "pxf = call float @dx.op.unary.f32(i32 27, float " + mp + "uf)");
              out.push_back(ind + mp + "pyf = call float @dx.op.unary.f32(i32 27, float " + mp + "vf)");
              out.push_back(ind + mp + "px0 = fptosi float " + mp + "pxf to i32");
              out.push_back(ind + mp + "py0 = fptosi float " + mp + "pyf to i32");
              out.push_back(ind + mp + "px = add i32 " + mp + "px0, " + ox);
              out.push_back(ind + mp + "py = add i32 " + mp + "py0, " + oy);

              out.push_back(ind + mp + "lxf0 = fsub float " + mp + "uf, 5.000000e-01");
              out.push_back(ind + mp + "lyf0 = fsub float " + mp + "vf, 5.000000e-01");
              out.push_back(ind + mp + "lxf = call float @dx.op.unary.f32(i32 27, float " + mp + "lxf0)");
              out.push_back(ind + mp + "lyf = call float @dx.op.unary.f32(i32 27, float " + mp + "lyf0)");
              out.push_back(ind + mp + "wx = fsub float " + mp + "lxf0, " + mp + "lxf");
              out.push_back(ind + mp + "wy = fsub float " + mp + "lyf0, " + mp + "lyf");
              out.push_back(ind + mp + "lx0a = fptosi float " + mp + "lxf to i32");
              out.push_back(ind + mp + "ly0a = fptosi float " + mp + "lyf to i32");
              out.push_back(ind + mp + "lx0 = add i32 " + mp + "lx0a, " + ox);
              out.push_back(ind + mp + "ly0 = add i32 " + mp + "ly0a, " + oy);
              out.push_back(ind + mp + "lx1 = add i32 " + mp + "lx0, 1");
              out.push_back(ind + mp + "ly1 = add i32 " + mp + "ly0, 1");

              out.push_back(ind + mp + "x0 = select i1 " + p + "is_lin, i32 " + mp + "lx0, i32 " + mp + "px");
              out.push_back(ind + mp + "y0 = select i1 " + p + "is_lin, i32 " + mp + "ly0, i32 " + mp + "py");
              std::string ox0, oy0, ox1, oy1;
              std::string ax0 = emit_addr_coord(ind, mp + "ax0_", mp + "x0", mp + "mw", p + "au", ox0);
              std::string ay0 = emit_addr_coord(ind, mp + "ay0_", mp + "y0", mp + "mh", p + "av", oy0);
              std::string ax1 = emit_addr_coord(ind, mp + "ax1_", mp + "lx1", mp + "mw", p + "au", ox1);
              std::string ay1 = emit_addr_coord(ind, mp + "ay1_", mp + "ly1", mp + "mh", p + "av", oy1);

              out.push_back(ind + mp + "wx0 = fcmp olt float " + mp + "wx, 1.000000e+00");
              out.push_back(ind + mp + "wx1 = fcmp ogt float " + mp + "wx, 0.000000e+00");
              out.push_back(ind + mp + "wy0 = fcmp olt float " + mp + "wy, 1.000000e+00");
              out.push_back(ind + mp + "wy1 = fcmp ogt float " + mp + "wy, 0.000000e+00");

              out.push_back(ind + mp + "c00a = and i1 " + mp + "wx0, " + mp + "wy0");
              out.push_back(ind + mp + "c00 = select i1 " + p + "is_lin, i1 " + mp + "c00a, i1 true");
              out.push_back(ind + mp + "c10a = and i1 " + mp + "wx1, " + mp + "wy0");
              out.push_back(ind + mp + "c10 = and i1 " + p + "is_lin, " + mp + "c10a");
              out.push_back(ind + mp + "c01a = and i1 " + mp + "wx0, " + mp + "wy1");
              out.push_back(ind + mp + "c01 = and i1 " + p + "is_lin, " + mp + "c01a");
              out.push_back(ind + mp + "c11a = and i1 " + mp + "wx1, " + mp + "wy1");
              out.push_back(ind + mp + "c11 = and i1 " + p + "is_lin, " + mp + "c11a");

              auto tap_ok = [&](const std::string &tp, const std::string &ax, const std::string &ay,
                                const std::string &bx, const std::string &by, const std::string &contrib) -> std::string {
                std::string tk = emit_check_tile(ind, tp, p + "spo", p + "tw", p + "th", p + "td",
                                                 p + "stdm", p + "totm", p + "slic", p + "stdt", p + "tailt",
                                                 ax, ay, "0", p + "sl0", mp + "ma");
                out.push_back(ind + tp + "b_oob = or i1 " + bx + ", " + by);
                out.push_back(ind + tp + "t1 = or i1 " + tk + ", " + tp + "b_oob");
                out.push_back(ind + tp + "ok = select i1 " + contrib + ", i1 " + tp + "t1, i1 true");
                return tp + "ok";
              };
              std::string k00 = tap_ok(mp + "t00_", ax0, ay0, ox0, oy0, mp + "c00");
              std::string k10 = tap_ok(mp + "t10_", ax1, ay0, ox1, oy0, mp + "c10");
              std::string k01 = tap_ok(mp + "t01_", ax0, ay1, ox0, oy1, mp + "c01");
              std::string k11 = tap_ok(mp + "t11_", ax1, ay1, ox1, oy1, mp + "c11");
              out.push_back(ind + mp + "a0 = and i1 " + k00 + ", " + k10);
              out.push_back(ind + mp + "a1 = and i1 " + k01 + ", " + k11);
              out.push_back(ind + mp + "ok = and i1 " + mp + "a0, " + mp + "a1");
              return mp + "ok";
            };

            std::string ok_m0 = emit_mip_check(p + "m0_", p + "m0", cu, cv);
            std::string ok_m1 = emit_mip_check(p + "m1_", p + "m1", cu, cv);
            out.push_back(ind + p + "m1g = select i1 " + p + "use_m1, i1 " + ok_m1 + ", i1 true");
            out.push_back(ind + p + "ok_all = and i1 " + ok_m0 + ", " + p + "m1g");
            std::string final_ok = p + "ok_all";
            if (aniso_flag != "false") {
              out.push_back(ind + p + "an_x = fcmp oge float " + p + "lx, " + p + "ly");
              out.push_back(ind + p + "mu = select i1 " + p + "an_x, float " + dux_t + ", float " + duy_t);
              out.push_back(ind + p + "mv = select i1 " + p + "an_x, float " + dvx_t + ", float " + dvy_t);
              out.push_back(ind + p + "hu0 = fmul float " + p + "mu, 5.000000e-01");
              out.push_back(ind + p + "hv0 = fmul float " + p + "mv, 5.000000e-01");
              out.push_back(ind + p + "hu = fdiv float " + p + "hu0, " + p + "wf0");
              out.push_back(ind + p + "hv = fdiv float " + p + "hv0, " + p + "hf0");
              out.push_back(ind + p + "up = fadd float " + cu + ", " + p + "hu");
              out.push_back(ind + p + "vp = fadd float " + cv + ", " + p + "hv");
              out.push_back(ind + p + "um = fsub float " + cu + ", " + p + "hu");
              out.push_back(ind + p + "vm = fsub float " + cv + ", " + p + "hv");
              std::string ok_p = emit_mip_check(p + "ap_", p + "m0", p + "up", p + "vp");
              std::string ok_m = emit_mip_check(p + "am_", p + "m0", p + "um", p + "vm");
              out.push_back(ind + p + "aok0 = and i1 " + ok_p + ", " + ok_m);
              out.push_back(ind + p + "aok = select i1 " + aniso_flag + ", i1 " + p + "aok0, i1 true");
              out.push_back(ind + p + "ok_an = and i1 " + final_ok + ", " + p + "aok");
              final_ok = p + "ok_an";
            }
            out.push_back(ind + dst + " = or i1 " + p + "nonsp, " + final_ok);
            count++;
            continue;
          }
        }
      }
    }

    out.push_back(l);
  }

  if (!count) return 0;

  if (added_res_root) out.push_back("!dx.resources = !{" + new_res_ref + "}");
  for (const auto &nn : new_md) out.push_back(nn);

  std::string text = join_sc_lines(out) + "\n";

  auto add_type = [&](const std::string &decl, const std::string &name) {
    if (text.find(name + " = type") != std::string::npos) return;
    size_t at = text.find("\n%");
    if (at == std::string::npos) at = text.find("\ndefine ");
    if (at != std::string::npos) text.insert(at + 1, decl + "\n");
  };
  add_type("%dx.types.Handle = type { i8* }", "%dx.types.Handle");
  add_type("%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }", "%dx.types.ResRet.i32");
  add_type("%dx.types.CBufRet.i32 = type { i32, i32, i32, i32 }", "%dx.types.CBufRet.i32");
  add_type(cb_ty + " = type { [32 x <4 x i32>] }", cb_ty);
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
  if ((used_deriv || used_unary_f) && text.find("declare float @dx.op.unary.f32(") == std::string::npos)
    decls += "declare float @dx.op.unary.f32(i32, float) " + a_rn + "\n";
  if (used_fmax_fmin && text.find("declare float @dx.op.binary.f32(") == std::string::npos)
    decls += "declare float @dx.op.binary.f32(i32, float, float) " + a_rn + "\n";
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

}

static bool dxbc_chunk_has_sidecar_op(const uint8_t *p, size_t size) {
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
      if ((op >= 0xcau && op <= 0xf0u) || (op >= 0x112u && op <= 0x121u) ||
          op == 0x3du || op == 0x2eu || op == 0x6eu || op == 0x6fu) return true;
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

bool dxil_needs_desc_sidecar(const void *code, size_t size) {
  const auto *p = static_cast<const uint8_t *>(code);
  if (!p || size < 32) return false;
  if (dxbc_chunk_has_sidecar_op(p, size)) return true;
  return bc_has_tok_sc(p, size, "checkAccessFullyMapped") ||
         bc_has_tok_sc(p, size, "getDimensions") ||
         bc_has_tok_sc(p, size, "texture2DMSGetSamplePosition") ||
         bc_has_tok_sc(p, size, "textureLoad") ||
         bc_has_tok_sc(p, size, "Texture2DMS");
}

bool dxil_patch_desc_sidecar(const void *code, size_t size, const SidecarPatchInput &in,
                             std::vector<uint8_t> *out, int *replaced, std::string &err) {
  g_sc_in = &in;
  bool ok = dxil_transform_ir(code, size, out, replaced, err, rewrite_desc_sidecar_ir, "D3D12MTL_DUMP_SIDECAR_IR");
  g_sc_in = nullptr;
  return ok;
}

}
