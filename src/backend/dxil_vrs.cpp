#include "dxil_vrs.hpp"
#include "../../include/d3d12mtl_sidecar.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <regex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);

namespace {

int enc6_vrs(char c) {
  if (c >= 'a' && c <= 'z') return c - 'a';
  if (c >= 'A' && c <= 'Z') return 26 + (c - 'A');
  if (c >= '0' && c <= '9') return 52 + (c - '0');
  if (c == '.') return 62;
  if (c == '_') return 63;
  return -1;
}

bool bc_has_tok_vrs(const uint8_t *buf, size_t len, const char *needle) {
  const size_t nlen = std::strlen(needle);
  if (!nlen || nlen > 30 || len < nlen) return false;
  for (size_t i = 0; i + nlen <= len; i++) {
    if (buf[i] == (uint8_t)needle[0] && std::memcmp(buf + i, needle, nlen) == 0) return true;
  }
  uint8_t codes[32];
  for (size_t i = 0; i < nlen; i++) {
    int v = enc6_vrs(needle[i]);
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

std::vector<std::string> split_vrs_lines(const std::string &s) {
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

std::string join_vrs_lines(const std::vector<std::string> &v) {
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

std::string trim_vrs(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_vrs_md(const std::string &body) {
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
      elems.push_back(trim_vrs(body.substr(start, i - start)));
      start = i + 1;
    }
  }
  if (start <= body.size()) {
    std::string tail = trim_vrs(body.substr(start));
    if (!tail.empty()) elems.push_back(std::move(tail));
  }
  return elems;
}

int parse_vrs_md_ref(const std::string &tok) {
  if (tok.size() < 2 || tok[0] != '!') return -1;
  for (size_t i = 1; i < tok.size(); i++)
    if (!std::isdigit((unsigned char)tok[i])) return -1;
  return std::atoi(tok.c_str() + 1);
}

int parse_vrs_int(const std::string &tok, int def = 0) {
  size_t sp = tok.find(' ');
  if (sp == std::string::npos) return def;
  return std::atoi(tok.c_str() + sp + 1);
}

void clear_ep_flag_bit(std::vector<std::string> &lines, const std::unordered_map<int, size_t> &md_line,
                       const std::unordered_map<int, std::string> &md_body, int ep_root_id, uint32_t bit) {
  if (ep_root_id < 0 || !md_body.count(ep_root_id)) return;
  auto epf = split_vrs_md(md_body.at(ep_root_id));
  if (epf.size() < 5) return;
  int props_id = parse_vrs_md_ref(epf[4]);
  if (props_id < 0 || !md_body.count(props_id) || !md_line.count(props_id)) return;
  auto pf = split_vrs_md(md_body.at(props_id));
  for (size_t i = 0; i + 1 < pf.size(); i += 2) {
    if (parse_vrs_int(pf[i], -1) == 0 && pf[i + 1].rfind("i64 ", 0) == 0) {
      uint64_t flags = std::strtoull(pf[i + 1].c_str() + 4, nullptr, 10);
      flags &= ~(1ull << bit);
      pf[i + 1] = "i64 " + std::to_string(flags);
      std::string body;
      for (size_t k = 0; k < pf.size(); k++) { if (k) body += ", "; body += pf[k]; }
      lines[md_line.at(props_id)] = "!" + std::to_string(props_id) + " = !{" + body + "}";
      break;
    }
  }
}

thread_local int g_stage_out_row = -1;
thread_local int g_stage_out_col = -1;

int rewrite_stage_sr_ir(std::string &ir, std::string &) {
  g_stage_out_row = -1;
  g_stage_out_col = -1;
  if (ir.find("\"SV_ShadingRate\"") == std::string::npos) return 0;

  std::vector<std::string> lines = split_vrs_lines(ir);
  std::unordered_map<int, size_t> md_line;
  std::unordered_map<int, std::string> md_body;
  int ep_root_id = -1;
  static const std::regex md_def_re(R"(^!(\d+)\s*=\s*!\{(.*)\}\s*$)");
  static const std::regex ep_re(R"(^!dx\.entryPoints\s*=\s*!\{!(\d+)\}\s*$)");
  for (size_t i = 0; i < lines.size(); i++) {
    std::smatch m;
    if (std::regex_match(lines[i], m, md_def_re)) {
      int id = std::stoi(m[1]);
      md_line[id] = i;
      md_body[id] = m[2];
    } else if (std::regex_match(lines[i], m, ep_re)) {
      ep_root_id = std::stoi(m[1]);
    }
  }
  if (ep_root_id < 0 || !md_body.count(ep_root_id)) return 0;
  auto epf = split_vrs_md(md_body[ep_root_id]);
  if (epf.size() < 3) return 0;
  int sigs_id = parse_vrs_md_ref(epf[2]);
  if (sigs_id < 0 || !md_body.count(sigs_id)) return 0;
  auto sf = split_vrs_md(md_body[sigs_id]);
  int replaced = 0;
  for (int si = 0; si < 2 && si < (int)sf.size(); si++) {
    int list_id = parse_vrs_md_ref(sf[si]);
    if (list_id < 0 || !md_body.count(list_id)) continue;
    for (const auto &tok : split_vrs_md(md_body[list_id])) {
      int nid = parse_vrs_md_ref(tok);
      if (nid < 0 || !md_body.count(nid) || !md_line.count(nid)) continue;
      auto ef = split_vrs_md(md_body[nid]);
      if (ef.size() >= 10 && parse_vrs_int(ef[3], -1) == 29) {
        ef[1] = "!\"D3DMTL_VRSR\"";
        ef[3] = "i8 0";
        ef[5] = "i8 1";
        if (si == 1) {
          g_stage_out_row = parse_vrs_int(ef[8], -1);
          g_stage_out_col = parse_vrs_int(ef[9], 0);
        }
        std::string body;
        for (size_t k = 0; k < ef.size(); k++) { if (k) body += ", "; body += ef[k]; }
        lines[md_line[nid]] = "!" + std::to_string(nid) + " = !{" + body + "}";
        replaced++;
      }
    }
  }
  if (!replaced) return 0;
  clear_ep_flag_bit(lines, md_line, md_body, ep_root_id, 24);
  ir = join_vrs_lines(lines);
  return replaced;
}

struct PsSigElem {
  int sig_id = -1;
  int md_id = -1;
  std::string name;
  int comp_ty = 0;
  int sem_kind = 0;
  int interp = 0;
  int rows = 1;
  int cols = 1;
  int start_row = 0;
  int start_col = 0;
  std::string tail;
};

thread_local int g_vrs_prim_row = -1;
thread_local int g_vrs_prim_col = -1;

int rewrite_vrs_ps_ir(std::string &ir, std::string &) {
  std::vector<std::string> lines = split_vrs_lines(ir);
  std::unordered_map<int, size_t> md_line;
  std::unordered_map<int, std::string> md_body;
  int max_md = 0;
  int res_root_id = -1;
  int sm_id = -1;
  int ep_root_id = -1;
  static const std::regex md_def_re(R"(^!(\d+)\s*=\s*!\{(.*)\}\s*$)");
  static const std::regex named_md_re(R"(^!(dx\.resources|dx\.shaderModel|dx\.entryPoints)\s*=\s*!\{!(\d+)\}\s*$)");

  for (size_t i = 0; i < lines.size(); i++) {
    std::smatch m;
    if (std::regex_match(lines[i], m, md_def_re)) {
      int id = std::stoi(m[1]);
      md_line[id] = i;
      md_body[id] = m[2];
      if (id > max_md) max_md = id;
    } else if (std::regex_match(lines[i], m, named_md_re)) {
      int id = std::stoi(m[2]);
      if (m[1] == "dx.resources") res_root_id = id;
      else if (m[1] == "dx.shaderModel") sm_id = id;
      else if (m[1] == "dx.entryPoints") ep_root_id = id;
    }
  }

  uint32_t sm_maj = 6, sm_min = 0;
  if (sm_id >= 0 && md_body.count(sm_id)) {
    auto f = split_vrs_md(md_body[sm_id]);
    if (f.size() >= 3) {
      if (f[0].find("\"ps\"") == std::string::npos) return 0;
      sm_maj = (uint32_t)parse_vrs_int(f[1], 6);
      sm_min = (uint32_t)parse_vrs_int(f[2], 0);
    }
  }
  const bool is_sm66 = (sm_maj > 6u) || (sm_maj == 6u && sm_min >= 6u);
  const bool use_raw_load = (sm_maj > 6u) || (sm_maj == 6u && sm_min >= 2u);

  if (ep_root_id < 0 || !md_body.count(ep_root_id)) return 0;
  auto epf = split_vrs_md(md_body[ep_root_id]);
  if (epf.size() < 3) return 0;
  int sigs_id = parse_vrs_md_ref(epf[2]);
  if (sigs_id < 0 || !md_body.count(sigs_id)) return 0;
  auto sigsf = split_vrs_md(md_body[sigs_id]);
  int in_list_id = sigsf.size() >= 1 ? parse_vrs_md_ref(sigsf[0]) : -1;
  int out_list_id = sigsf.size() >= 2 ? parse_vrs_md_ref(sigsf[1]) : -1;

  std::unordered_map<int, PsSigElem> in_sigs;
  int pos_sig_id = -1;
  int sr_in_sig_id = -1;
  int max_in_sig_id = -1;
  int max_in_row = -1;
  if (in_list_id >= 0 && md_body.count(in_list_id)) {
    for (const auto &tok : split_vrs_md(md_body[in_list_id])) {
      int nid = parse_vrs_md_ref(tok);
      if (nid < 0 || !md_body.count(nid)) continue;
      auto ef = split_vrs_md(md_body[nid]);
      if (ef.size() < 11) continue;
      PsSigElem e;
      e.sig_id = parse_vrs_int(ef[0], -1);
      e.md_id = nid;
      e.name = ef[1];
      e.comp_ty = parse_vrs_int(ef[2], 0);
      e.sem_kind = parse_vrs_int(ef[3], 0);
      e.interp = parse_vrs_int(ef[5], 0);
      e.rows = parse_vrs_int(ef[6], 1);
      e.cols = parse_vrs_int(ef[7], 1);
      e.start_row = parse_vrs_int(ef[8], 0);
      e.start_col = parse_vrs_int(ef[9], 0);
      e.tail = ef[10];
      in_sigs[e.sig_id] = e;
      if (e.sig_id > max_in_sig_id) max_in_sig_id = e.sig_id;
      if (e.start_row >= 0 && e.start_row + e.rows - 1 > max_in_row) max_in_row = e.start_row + e.rows - 1;
      if (e.sem_kind == 3) pos_sig_id = e.sig_id;
      if (e.sem_kind == 29) sr_in_sig_id = e.sig_id;
    }
  }

  int cov_out_sig_id = -1;
  if (out_list_id >= 0 && md_body.count(out_list_id)) {
    for (const auto &tok : split_vrs_md(md_body[out_list_id])) {
      int nid = parse_vrs_md_ref(tok);
      if (nid < 0 || !md_body.count(nid)) continue;
      auto ef = split_vrs_md(md_body[nid]);
      if (ef.size() < 11) continue;
      int sk = parse_vrs_int(ef[3], 0);
      if (sk == 17 || sk == 18 || sk == 19) return 0;
      if (sk == 14) cov_out_sig_id = parse_vrs_int(ef[0], -1);
    }
  }

  std::vector<std::string> new_md;
  int next_md = max_md + 1;
  bool sig_modified = false;
  std::vector<std::string> add_in_sig_refs;

  if (pos_sig_id >= 0) {
    auto &pe = in_sigs[pos_sig_id];
    auto ef = split_vrs_md(md_body[pe.md_id]);
    int mask_id = next_md++;
    new_md.push_back("!" + std::to_string(mask_id) + " = !{i32 3, i32 15}");
    ef[10] = "!" + std::to_string(mask_id);
    std::string body;
    for (size_t k = 0; k < ef.size(); k++) { if (k) body += ", "; body += ef[k]; }
    lines[md_line[pe.md_id]] = "!" + std::to_string(pe.md_id) + " = !{" + body + "}";
  } else {
    pos_sig_id = ++max_in_sig_id;
    int pos_row = ++max_in_row;
    int idx_id = next_md++;
    int mask_id = next_md++;
    int node_id = next_md++;
    new_md.push_back("!" + std::to_string(idx_id) + " = !{i32 0}");
    new_md.push_back("!" + std::to_string(mask_id) + " = !{i32 3, i32 15}");
    new_md.push_back("!" + std::to_string(node_id) + " = !{i32 " + std::to_string(pos_sig_id) +
                     ", !\"SV_Position\", i8 9, i8 3, !" + std::to_string(idx_id) +
                     ", i8 4, i32 1, i8 4, i32 " + std::to_string(pos_row) + ", i8 0, !" + std::to_string(mask_id) + "}");
    add_in_sig_refs.push_back("!" + std::to_string(node_id));
    sig_modified = true;
  }

  int prim_sig_id = -1;
  const bool has_upstream_sr = (g_vrs_prim_row >= 0);
  if (sr_in_sig_id >= 0) {
    auto &se = in_sigs[sr_in_sig_id];
    if (has_upstream_sr) {
      auto ef = split_vrs_md(md_body[se.md_id]);
      ef[1] = "!\"D3DMTL_VRSR\"";
      ef[3] = "i8 0";
      ef[5] = "i8 1";
      ef[8] = "i32 " + std::to_string(g_vrs_prim_row);
      ef[9] = "i8 " + std::to_string(g_vrs_prim_col);
      std::string body;
      for (size_t k = 0; k < ef.size(); k++) { if (k) body += ", "; body += ef[k]; }
      lines[md_line[se.md_id]] = "!" + std::to_string(se.md_id) + " = !{" + body + "}";
      prim_sig_id = sr_in_sig_id;
    } else {
      auto ef = split_vrs_md(md_body[se.md_id]);
      ef[1] = "!\"D3DMTL_VRSR\"";
      ef[3] = "i8 0";
      ef[5] = "i8 1";
      ef[10] = "null";
      std::string body;
      for (size_t k = 0; k < ef.size(); k++) { if (k) body += ", "; body += ef[k]; }
      lines[md_line[se.md_id]] = "!" + std::to_string(se.md_id) + " = !{" + body + "}";
    }
    clear_ep_flag_bit(lines, md_line, md_body, ep_root_id, 24);
  } else if (has_upstream_sr) {
    prim_sig_id = ++max_in_sig_id;
    int idx_id = next_md++;
    int mask_id = next_md++;
    int node_id = next_md++;
    new_md.push_back("!" + std::to_string(idx_id) + " = !{i32 0}");
    new_md.push_back("!" + std::to_string(mask_id) + " = !{i32 3, i32 1}");
    new_md.push_back("!" + std::to_string(node_id) + " = !{i32 " + std::to_string(prim_sig_id) +
                     ", !\"D3DMTL_VRSR\", i8 5, i8 0, !" + std::to_string(idx_id) +
                     ", i8 1, i32 1, i8 1, i32 " + std::to_string(g_vrs_prim_row) + ", i8 " +
                     std::to_string(g_vrs_prim_col) + ", !" + std::to_string(mask_id) + "}");
    add_in_sig_refs.push_back("!" + std::to_string(node_id));
    sig_modified = true;
  }

  if (!add_in_sig_refs.empty()) {
    if (in_list_id >= 0 && md_line.count(in_list_id)) {
      std::string &il = lines[md_line[in_list_id]];
      std::string ins;
      for (const auto &r : add_in_sig_refs) ins += ", " + r;
      il.insert(il.rfind('}'), ins);
    } else {
      int nl = next_md++;
      std::string body;
      for (size_t i = 0; i < add_in_sig_refs.size(); i++) { if (i) body += ", "; body += add_in_sig_refs[i]; }
      new_md.push_back("!" + std::to_string(nl) + " = !{" + body + "}");
      sigsf[0] = "!" + std::to_string(nl);
      std::string sbody;
      for (size_t i = 0; i < sigsf.size(); i++) { if (i) sbody += ", "; sbody += sigsf[i]; }
      lines[md_line[sigs_id]] = "!" + std::to_string(sigs_id) + " = !{" + sbody + "}";
    }
  }

  int srv_list_id = -1, cb_list_id = -1;
  if (res_root_id >= 0 && md_body.count(res_root_id)) {
    auto rf = split_vrs_md(md_body[res_root_id]);
    if (rf.size() >= 4) {
      srv_list_id = parse_vrs_md_ref(rf[0]);
      cb_list_id = parse_vrs_md_ref(rf[2]);
    }
  }
  uint32_t srv_count = 0, cb_count = 0;
  int32_t ex_cb_rid = -1, ex_t4_rid = -1;
  if (srv_list_id >= 0 && md_body.count(srv_list_id)) {
    for (const auto &tok : split_vrs_md(md_body[srv_list_id])) {
      int nid = parse_vrs_md_ref(tok);
      if (nid >= 0 && md_body.count(nid)) {
        auto f = split_vrs_md(md_body[nid]);
        if (f.size() >= 7) {
          uint32_t rid = (uint32_t)parse_vrs_int(f[0], 0);
          uint32_t sp = (uint32_t)parse_vrs_int(f[3], 0);
          uint32_t reg = (uint32_t)parse_vrs_int(f[4], 0);
          if (rid + 1 > srv_count) srv_count = rid + 1;
          if (sp == D3DMTL_SIDECAR_SPACE && reg == 4u) ex_t4_rid = (int32_t)rid;
        }
      }
    }
  }
  if (cb_list_id >= 0 && md_body.count(cb_list_id)) {
    for (const auto &tok : split_vrs_md(md_body[cb_list_id])) {
      int nid = parse_vrs_md_ref(tok);
      if (nid >= 0 && md_body.count(nid)) {
        auto f = split_vrs_md(md_body[nid]);
        if (f.size() >= 5) {
          uint32_t rid = (uint32_t)parse_vrs_int(f[0], 0);
          uint32_t sp = (uint32_t)parse_vrs_int(f[3], 0);
          uint32_t reg = (uint32_t)parse_vrs_int(f[4], 0);
          if (rid + 1 > cb_count) cb_count = rid + 1;
          if (sp == D3DMTL_SIDECAR_SPACE && reg == 0u) ex_cb_rid = (int32_t)rid;
        }
      }
    }
  }

  const std::string cb_ty = "%dx.types.d3dmtl_sc_cb";
  const std::string raw_ty = "%dx.types.d3dmtl_sc_raw";
  const bool use_as2 = ir.find("addrspace(2)* undef") != std::string::npos;
  const std::string cb_ptr = use_as2 ? " addrspace(2)* undef" : "* undef";
  uint32_t cb_rid = ex_cb_rid >= 0 ? (uint32_t)ex_cb_rid : cb_count;
  uint32_t t4_rid = ex_t4_rid >= 0 ? (uint32_t)ex_t4_rid : srv_count;

  bool added_res_root = false;
  std::string new_res_ref;
  if (ex_cb_rid < 0 || ex_t4_rid < 0) {
    std::string srv_slot = "null", uav_slot = "null", cb_slot = "null", smp_slot = "null";
    if (res_root_id >= 0 && md_body.count(res_root_id)) {
      auto rf = split_vrs_md(md_body[res_root_id]);
      if (rf.size() >= 4) { srv_slot = rf[0]; uav_slot = rf[1]; cb_slot = rf[2]; smp_slot = rf[3]; }
    }
    if (ex_t4_rid < 0) {
      int t4_id = next_md++;
      new_md.push_back("!" + std::to_string(t4_id) + " = !{i32 " + std::to_string(t4_rid) + ", " + raw_ty +
                       "* undef, !\"D3DMTL_SC_T4\", i32 " + std::to_string(D3DMTL_SIDECAR_SPACE) +
                       ", i32 4, i32 1, i32 11, i32 0, null}");
      if (srv_list_id >= 0 && md_line.count(srv_list_id)) {
        std::string &sl = lines[md_line[srv_list_id]];
        sl.insert(sl.rfind('}'), ", !" + std::to_string(t4_id));
      } else {
        int nl = next_md++;
        new_md.push_back("!" + std::to_string(nl) + " = !{!" + std::to_string(t4_id) + "}");
        srv_slot = "!" + std::to_string(nl);
      }
    }
    if (ex_cb_rid < 0) {
      int cb_id = next_md++;
      new_md.push_back("!" + std::to_string(cb_id) + " = !{i32 " + std::to_string(cb_rid) + ", " + cb_ty +
                       cb_ptr + ", !\"D3DMTL_SC_CB\", i32 " + std::to_string(D3DMTL_SIDECAR_SPACE) +
                       ", i32 0, i32 1, i32 256, null}");
      if (cb_list_id >= 0 && md_line.count(cb_list_id)) {
        std::string &cl = lines[md_line[cb_list_id]];
        cl.insert(cl.rfind('}'), ", !" + std::to_string(cb_id));
      } else {
        int nl = next_md++;
        new_md.push_back("!" + std::to_string(nl) + " = !{!" + std::to_string(cb_id) + "}");
        cb_slot = "!" + std::to_string(nl);
      }
    }
    if (res_root_id >= 0 && md_line.count(res_root_id)) {
      lines[md_line[res_root_id]] = "!" + std::to_string(res_root_id) + " = !{" + srv_slot + ", " + uav_slot +
                                    ", " + cb_slot + ", " + smp_slot + "}";
    } else {
      int nr = next_md++;
      new_md.push_back("!" + std::to_string(nr) + " = !{" + srv_slot + ", " + uav_slot + ", " + cb_slot + ", " + smp_slot + "}");
      added_res_root = true;
      new_res_ref = "!" + std::to_string(nr);
      epf[3] = new_res_ref;
      std::string ebody;
      for (size_t i = 0; i < epf.size(); i++) { if (i) ebody += ", "; ebody += epf[i]; }
      lines[md_line[ep_root_id]] = "!" + std::to_string(ep_root_id) + " = !{" + ebody + "}";
    }
  }

  static const std::regex load_in_f32_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+float\s+@dx\.op\.loadInput\.f32\(i32\s+4,\s*i32\s+(\d+),\s*i32\s+(\d+),\s*i8\s+(\d+),\s*i32\s+undef\)(.*)$)");
  static const std::regex load_in_i32_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+i32\s+@dx\.op\.loadInput\.i32\(i32\s+4,\s*i32\s+(\d+),\s*i32\s+(\d+),\s*i8\s+(\d+),\s*i32\s+undef\)(.*)$)");
  static const std::regex cov_in_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+i32\s+@dx\.op\.coverage(?:\.i32)?\(i32\s+91\)(.*)$)");
  static const std::regex store_out_i32_re(
      R"(^(\s*)call\s+void\s+@dx\.op\.storeOutput\.i32\(i32\s+5,\s*i32\s+(\d+),\s*i32\s+(\d+),\s*i8\s+(\d+),\s*i32\s+([^)]+)\)(.*)$)");
  static const std::regex deriv_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+float\s+@dx\.op\.unary\.f32\(i32\s+(83|84|85|86),\s*float\s+([^)]+)\)(.*)$)");
  static const std::regex atom_ret_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+i32\s+@dx\.op\.(atomicBinOp|atomicCompareExchange)\.i32\(([^)]+)\)(.*)$)");
  static const std::regex atom_void_re(
      R"(^(\s*)call\s+i32\s+@dx\.op\.(atomicBinOp|atomicCompareExchange)\.i32\(([^)]+)\)(.*)$)");
  static const std::regex uav_store_re(
      R"(^(\s*)call\s+void\s+@dx\.op\.(bufferStore|rawBufferStore|textureStore)\.[a-z0-9]+\(([^)]+)\)(.*)$)");
  static const std::regex bb_lbl_re(R"(^([A-Za-z0-9_.$"-]+):\s*(;.*)?$)");
  static const std::regex bb_cmt_re(R"(^;\s*<label>:(\d+).*)");

  struct HoistKey {
    int sig_id, row, col;
    bool persp;
    bool operator<(const HoistKey &o) const {
      if (sig_id != o.sig_id) return sig_id < o.sig_id;
      if (row != o.row) return row < o.row;
      return col < o.col;
    }
  };
  std::set<HoistKey> hoist_inputs;
  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("@dx.op.loadInput.f32(") != std::string::npos && std::regex_match(l, m, load_in_f32_re)) {
      int sid = std::stoi(m[3]);
      int row = std::stoi(m[4]);
      int col = std::stoi(m[5]);
      if (sid != pos_sig_id && in_sigs.count(sid)) {
        const auto &se = in_sigs[sid];
        if (se.comp_ty == 9 && (se.interp == 2 || se.interp == 3 || se.interp == 6)) {
          hoist_inputs.insert({sid, row, col, true});
        } else if (se.comp_ty == 9 && (se.interp == 4 || se.interp == 5 || se.interp == 7)) {
          hoist_inputs.insert({sid, row, col, false});
        }
      }
    }
  }

  std::vector<std::string> out;
  out.reserve(lines.size() + 300);
  bool in_entry = false;
  bool emitted_prolog = false;
  bool used_unary_f = false;
  std::string orig_bb = "0";
  std::unordered_map<std::string, std::string> block_tail;
  std::unordered_map<std::string, std::string> coarse_to_orig;
  int uid = 0;

  auto emit_q_avg = [&](const std::string &ind, const std::string &p, const std::string &val) -> std::string {
    out.push_back(ind + p + "i0 = bitcast float " + val + " to i32");
    out.push_back(ind + p + "xi = call i32 @dx.op.quadOp.i32(i32 123, i32 " + p + "i0, i8 0)");
    out.push_back(ind + p + "xf = bitcast i32 " + p + "xi to float");
    out.push_back(ind + p + "xs = fadd float " + val + ", " + p + "xf");
    out.push_back(ind + p + "xh = fmul float " + p + "xs, 5.000000e-01");
    out.push_back(ind + p + "x = select i1 %__vrs_rx2, float " + p + "xh, float " + val);
    out.push_back(ind + p + "i1 = bitcast float " + p + "x to i32");
    out.push_back(ind + p + "yi = call i32 @dx.op.quadOp.i32(i32 123, i32 " + p + "i1, i8 1)");
    out.push_back(ind + p + "yf = bitcast i32 " + p + "yi to float");
    out.push_back(ind + p + "ys = fadd float " + p + "x, " + p + "yf");
    out.push_back(ind + p + "yh = fmul float " + p + "ys, 5.000000e-01");
    out.push_back(ind + p + "y = select i1 %__vrs_ry2, float " + p + "yh, float " + p + "x");
    return p + "y";
  };

  auto emit_combine_axis = [&](const std::string &ind, const std::string &p, const std::string &a,
                               const std::string &b, const std::string &comb) -> std::string {
    out.push_back(ind + p + "minc = icmp ult i32 " + a + ", " + b);
    out.push_back(ind + p + "mn = select i1 " + p + "minc, i32 " + a + ", i32 " + b);
    out.push_back(ind + p + "mx = select i1 " + p + "minc, i32 " + b + ", i32 " + a);
    out.push_back(ind + p + "sm0 = add i32 " + a + ", " + b);
    out.push_back(ind + p + "sm1 = icmp ugt i32 " + p + "sm0, 1");
    out.push_back(ind + p + "sm = select i1 " + p + "sm1, i32 1, i32 " + p + "sm0");
    out.push_back(ind + p + "c1 = icmp eq i32 " + comb + ", 1");
    out.push_back(ind + p + "c2 = icmp eq i32 " + comb + ", 2");
    out.push_back(ind + p + "c3 = icmp eq i32 " + comb + ", 3");
    out.push_back(ind + p + "c4 = icmp eq i32 " + comb + ", 4");
    out.push_back(ind + p + "r0 = select i1 " + p + "c1, i32 " + b + ", i32 " + a);
    out.push_back(ind + p + "r1 = select i1 " + p + "c2, i32 " + p + "mn, i32 " + p + "r0");
    out.push_back(ind + p + "r2 = select i1 " + p + "c3, i32 " + p + "mx, i32 " + p + "r1");
    out.push_back(ind + p + "r3 = select i1 " + p + "c4, i32 " + p + "sm, i32 " + p + "r2");
    return p + "r3";
  };

  auto emit_prolog = [&](const std::string &ind) {
    if (emitted_prolog) return;
    emitted_prolog = true;
    used_unary_f = true;
    if (is_sm66) {
      out.push_back(ind + "%__vrs_cb0 = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 " +
                    std::to_string(D3DMTL_SIDECAR_SPACE) + ", i8 2 }, i32 0, i1 false)");
      out.push_back(ind + "%__vrs_cb = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %__vrs_cb0, %dx.types.ResourceProperties { i32 13, i32 256 })");
      out.push_back(ind + "%__vrs_t4a = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 4, i32 4, i32 " +
                    std::to_string(D3DMTL_SIDECAR_SPACE) + ", i8 0 }, i32 4, i1 false)");
      out.push_back(ind + "%__vrs_t4 = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %__vrs_t4a, %dx.types.ResourceProperties { i32 11, i32 0 })");
    } else {
      out.push_back(ind + "%__vrs_cb = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 " + std::to_string(cb_rid) + ", i32 0, i1 false)");
      out.push_back(ind + "%__vrs_t4 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 " + std::to_string(t4_rid) + ", i32 4, i1 false)");
    }

    out.push_back(ind + "%__vrs_px = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(pos_sig_id) + ", i32 0, i8 0, i32 undef)");
    out.push_back(ind + "%__vrs_py = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(pos_sig_id) + ", i32 0, i8 1, i32 undef)");
    out.push_back(ind + "%__vrs_pz = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(pos_sig_id) + ", i32 0, i8 2, i32 undef)");
    out.push_back(ind + "%__vrs_pw = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(pos_sig_id) + ", i32 0, i8 3, i32 undef)");

    out.push_back(ind + "%__vrs_cb9 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %__vrs_cb, i32 9)");
    out.push_back(ind + "%__vrs_cb10 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %__vrs_cb, i32 10)");
    out.push_back(ind + "%__vrs_base = extractvalue %dx.types.CBufRet.i32 %__vrs_cb9, 0");
    out.push_back(ind + "%__vrs_c0 = extractvalue %dx.types.CBufRet.i32 %__vrs_cb9, 1");
    out.push_back(ind + "%__vrs_c1 = extractvalue %dx.types.CBufRet.i32 %__vrs_cb9, 2");
    out.push_back(ind + "%__vrs_iw = extractvalue %dx.types.CBufRet.i32 %__vrs_cb9, 3");
    out.push_back(ind + "%__vrs_ih = extractvalue %dx.types.CBufRet.i32 %__vrs_cb10, 0");
    out.push_back(ind + "%__vrs_irow = extractvalue %dx.types.CBufRet.i32 %__vrs_cb10, 1");
    out.push_back(ind + "%__vrs_sc0 = extractvalue %dx.types.CBufRet.i32 %__vrs_cb10, 2");
    out.push_back(ind + "%__vrs_scz = icmp eq i32 %__vrs_sc0, 0");
    out.push_back(ind + "%__vrs_sc = select i1 %__vrs_scz, i32 1, i32 %__vrs_sc0");

    if (prim_sig_id >= 0) {
      out.push_back(ind + "%__vrs_prim = call i32 @dx.op.loadInput.i32(i32 4, i32 " + std::to_string(prim_sig_id) + ", i32 0, i8 0, i32 undef)");
    } else {
      out.push_back(ind + "%__vrs_prim = add i32 0, 0");
    }

    out.push_back(ind + "%__vrs_ix = fptoui float %__vrs_px to i32");
    out.push_back(ind + "%__vrs_iy = fptoui float %__vrs_py to i32");
    out.push_back(ind + "%__vrs_tx = lshr i32 %__vrs_ix, 4");
    out.push_back(ind + "%__vrs_ty = lshr i32 %__vrs_iy, 4");
    out.push_back(ind + "%__vrs_inw = icmp ult i32 %__vrs_tx, %__vrs_iw");
    out.push_back(ind + "%__vrs_inh = icmp ult i32 %__vrs_ty, %__vrs_ih");
    out.push_back(ind + "%__vrs_inimg = and i1 %__vrs_inw, %__vrs_inh");
    out.push_back(ind + "%__vrs_ioff0 = mul i32 %__vrs_ty, %__vrs_irow");
    out.push_back(ind + "%__vrs_ioff = add i32 %__vrs_ioff0, %__vrs_tx");
    out.push_back(ind + "%__vrs_ioff_a = and i32 %__vrs_ioff, -4");
    out.push_back(ind + "%__vrs_ioff_s = select i1 %__vrs_inimg, i32 %__vrs_ioff_a, i32 0");
    if (use_raw_load) {
      out.push_back(ind + "%__vrs_ir = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle %__vrs_t4, i32 %__vrs_ioff_s, i32 undef, i8 1, i32 4)");
    } else {
      out.push_back(ind + "%__vrs_ir = call %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32 68, %dx.types.Handle %__vrs_t4, i32 %__vrs_ioff_s, i32 undef)");
    }
    out.push_back(ind + "%__vrs_iw0 = extractvalue %dx.types.ResRet.i32 %__vrs_ir, 0");
    out.push_back(ind + "%__vrs_ib0 = and i32 %__vrs_ioff, 3");
    out.push_back(ind + "%__vrs_ibsh = shl i32 %__vrs_ib0, 3");
    out.push_back(ind + "%__vrs_ib1 = lshr i32 %__vrs_iw0, %__vrs_ibsh");
    out.push_back(ind + "%__vrs_ib2 = and i32 %__vrs_ib1, 255");
    out.push_back(ind + "%__vrs_img = select i1 %__vrs_inimg, i32 %__vrs_ib2, i32 0");

    out.push_back(ind + "%__vrs_bx0 = lshr i32 %__vrs_base, 2");
    out.push_back(ind + "%__vrs_bx = and i32 %__vrs_bx0, 1");
    out.push_back(ind + "%__vrs_by = and i32 %__vrs_base, 1");
    out.push_back(ind + "%__vrs_prx0 = lshr i32 %__vrs_prim, 2");
    out.push_back(ind + "%__vrs_prx = and i32 %__vrs_prx0, 1");
    out.push_back(ind + "%__vrs_pry = and i32 %__vrs_prim, 1");
    out.push_back(ind + "%__vrs_imx0 = lshr i32 %__vrs_img, 2");
    out.push_back(ind + "%__vrs_imx = and i32 %__vrs_imx0, 1");
    out.push_back(ind + "%__vrs_imy = and i32 %__vrs_img, 1");

    std::string r1x = emit_combine_axis(ind, "%__vrs_c0x_", "%__vrs_bx", "%__vrs_prx", "%__vrs_c0");
    std::string r1y = emit_combine_axis(ind, "%__vrs_c0y_", "%__vrs_by", "%__vrs_pry", "%__vrs_c0");
    std::string r2x = emit_combine_axis(ind, "%__vrs_c1x_", r1x, "%__vrs_imx", "%__vrs_c1");
    std::string r2y = emit_combine_axis(ind, "%__vrs_c1y_", r1y, "%__vrs_imy", "%__vrs_c1");

    out.push_back(ind + "%__vrs_rxl = add i32 " + r2x + ", 0");
    out.push_back(ind + "%__vrs_ryl = add i32 " + r2y + ", 0");
    out.push_back(ind + "%__vrs_rx2 = icmp ne i32 %__vrs_rxl, 0");
    out.push_back(ind + "%__vrs_ry2 = icmp ne i32 %__vrs_ryl, 0");
    out.push_back(ind + "%__vrs_rxs = shl i32 %__vrs_rxl, 2");
    out.push_back(ind + "%__vrs_final_rate = or i32 %__vrs_rxs, %__vrs_ryl");
    out.push_back(ind + "%__vrs_w = select i1 %__vrs_rx2, i32 2, i32 1");
    out.push_back(ind + "%__vrs_wf = select i1 %__vrs_rx2, float 2.000000e+00, float 1.000000e+00");
    out.push_back(ind + "%__vrs_hf = select i1 %__vrs_ry2, float 2.000000e+00, float 1.000000e+00");

    out.push_back(ind + "%__vrs_lx = and i32 %__vrs_ix, 1");
    out.push_back(ind + "%__vrs_ly = and i32 %__vrs_iy, 1");
    out.push_back(ind + "%__vrs_lxb = icmp ne i32 %__vrs_lx, 0");
    out.push_back(ind + "%__vrs_lyb = icmp ne i32 %__vrs_ly, 0");

    const bool use_cov_i32 = (ir.find("@dx.op.coverage.i32(") != std::string::npos);
    out.push_back(ind + "%__vrs_cov0 = call i32 " + std::string(use_cov_i32 ? "@dx.op.coverage.i32(i32 91)" : "@dx.op.coverage(i32 91)"));
    out.push_back(ind + "%__vrs_hlp = call i1 @dx.op.isHelperLane(i32 221)");
    out.push_back(ind + "%__vrs_cove = select i1 %__vrs_hlp, i32 0, i32 %__vrs_cov0");
    out.push_back(ind + "%__vrs_acts = icmp ne i32 %__vrs_cove, 0");

    out.push_back(ind + "%__vrs_cx = call i32 @dx.op.quadOp.i32(i32 123, i32 %__vrs_cove, i8 0)");
    out.push_back(ind + "%__vrs_cy = call i32 @dx.op.quadOp.i32(i32 123, i32 %__vrs_cove, i8 1)");
    out.push_back(ind + "%__vrs_cd = call i32 @dx.op.quadOp.i32(i32 123, i32 %__vrs_cove, i8 2)");

    out.push_back(ind + "%__vrs_c00a = select i1 %__vrs_lyb, i32 %__vrs_cd, i32 %__vrs_cx");
    out.push_back(ind + "%__vrs_c00b = select i1 %__vrs_lyb, i32 %__vrs_cy, i32 %__vrs_cove");
    out.push_back(ind + "%__vrs_c00 = select i1 %__vrs_lxb, i32 %__vrs_c00a, i32 %__vrs_c00b");

    out.push_back(ind + "%__vrs_c10a = select i1 %__vrs_lyb, i32 %__vrs_cy, i32 %__vrs_cove");
    out.push_back(ind + "%__vrs_c10b = select i1 %__vrs_lyb, i32 %__vrs_cd, i32 %__vrs_cx");
    out.push_back(ind + "%__vrs_c10 = select i1 %__vrs_lxb, i32 %__vrs_c10a, i32 %__vrs_c10b");

    out.push_back(ind + "%__vrs_c01a = select i1 %__vrs_lyb, i32 %__vrs_cx, i32 %__vrs_cd");
    out.push_back(ind + "%__vrs_c01b = select i1 %__vrs_lyb, i32 %__vrs_cove, i32 %__vrs_cy");
    out.push_back(ind + "%__vrs_c01 = select i1 %__vrs_lxb, i32 %__vrs_c01a, i32 %__vrs_c01b");

    out.push_back(ind + "%__vrs_c11a = select i1 %__vrs_lyb, i32 %__vrs_cove, i32 %__vrs_cy");
    out.push_back(ind + "%__vrs_c11b = select i1 %__vrs_lyb, i32 %__vrs_cx, i32 %__vrs_cd");
    out.push_back(ind + "%__vrs_c11 = select i1 %__vrs_lxb, i32 %__vrs_c11a, i32 %__vrs_c11b");

    out.push_back(ind + "%__vrs_sc2 = shl i32 %__vrs_sc, 1");
    out.push_back(ind + "%__vrs_sc3 = add i32 %__vrs_sc2, %__vrs_sc");
    out.push_back(ind + "%__vrs_p21_t0 = shl i32 %__vrs_c10, %__vrs_sc");
    out.push_back(ind + "%__vrs_p21_t = or i32 %__vrs_c00, %__vrs_p21_t0");
    out.push_back(ind + "%__vrs_p21_b0 = shl i32 %__vrs_c11, %__vrs_sc");
    out.push_back(ind + "%__vrs_p21_b = or i32 %__vrs_c01, %__vrs_p21_b0");
    out.push_back(ind + "%__vrs_cov21 = select i1 %__vrs_lyb, i32 %__vrs_p21_b, i32 %__vrs_p21_t");

    out.push_back(ind + "%__vrs_p12_l0 = shl i32 %__vrs_c01, %__vrs_sc");
    out.push_back(ind + "%__vrs_p12_l = or i32 %__vrs_c00, %__vrs_p12_l0");
    out.push_back(ind + "%__vrs_p12_r0 = shl i32 %__vrs_c11, %__vrs_sc");
    out.push_back(ind + "%__vrs_p12_r = or i32 %__vrs_c10, %__vrs_p12_r0");
    out.push_back(ind + "%__vrs_cov12 = select i1 %__vrs_lxb, i32 %__vrs_p12_r, i32 %__vrs_p12_l");

    out.push_back(ind + "%__vrs_p22_1 = shl i32 %__vrs_c10, %__vrs_sc");
    out.push_back(ind + "%__vrs_p22_2 = shl i32 %__vrs_c01, %__vrs_sc2");
    out.push_back(ind + "%__vrs_p22_3 = shl i32 %__vrs_c11, %__vrs_sc3");
    out.push_back(ind + "%__vrs_p22_a = or i32 %__vrs_c00, %__vrs_p22_1");
    out.push_back(ind + "%__vrs_p22_b = or i32 %__vrs_p22_2, %__vrs_p22_3");
    out.push_back(ind + "%__vrs_cov22 = or i32 %__vrs_p22_a, %__vrs_p22_b");

    out.push_back(ind + "%__vrs_cov_x = select i1 %__vrs_rx2, i32 %__vrs_cov21, i32 %__vrs_cove");
    out.push_back(ind + "%__vrs_cov_y = select i1 %__vrs_rx2, i32 %__vrs_cov22, i32 %__vrs_cov12");
    out.push_back(ind + "%__vrs_coarse_cov = select i1 %__vrs_ry2, i32 %__vrs_cov_y, i32 %__vrs_cov_x");

    out.push_back(ind + "%__vrs_a00 = icmp ne i32 %__vrs_c00, 0");
    out.push_back(ind + "%__vrs_a10 = icmp ne i32 %__vrs_c10, 0");
    out.push_back(ind + "%__vrs_a01 = icmp ne i32 %__vrs_c01, 0");
    out.push_back(ind + "%__vrs_a11 = icmp ne i32 %__vrs_c11, 0");
    out.push_back(ind + "%__vrs_ax = icmp ne i32 %__vrs_cx, 0");
    out.push_back(ind + "%__vrs_ay = icmp ne i32 %__vrs_cy, 0");
    out.push_back(ind + "%__vrs_nax = xor i1 %__vrs_ax, true");
    out.push_back(ind + "%__vrs_nay = xor i1 %__vrs_ay, true");
    out.push_back(ind + "%__vrs_l21a = select i1 %__vrs_lxb, i1 %__vrs_nax, i1 true");
    out.push_back(ind + "%__vrs_l21 = and i1 %__vrs_acts, %__vrs_l21a");
    out.push_back(ind + "%__vrs_l12a = select i1 %__vrs_lyb, i1 %__vrs_nay, i1 true");
    out.push_back(ind + "%__vrs_l12 = and i1 %__vrs_acts, %__vrs_l12a");

    out.push_back(ind + "%__vrs_qly = shl i32 %__vrs_ly, 1");
    out.push_back(ind + "%__vrs_qidx = or i32 %__vrs_qly, %__vrs_lx");
    out.push_back(ind + "%__vrs_f2 = select i1 %__vrs_a01, i32 2, i32 3");
    out.push_back(ind + "%__vrs_f1 = select i1 %__vrs_a10, i32 1, i32 %__vrs_f2");
    out.push_back(ind + "%__vrs_f0 = select i1 %__vrs_a00, i32 0, i32 %__vrs_f1");
    out.push_back(ind + "%__vrs_l22a = icmp eq i32 %__vrs_qidx, %__vrs_f0");
    out.push_back(ind + "%__vrs_l22 = and i1 %__vrs_acts, %__vrs_l22a");

    out.push_back(ind + "%__vrs_ld_x = select i1 %__vrs_rx2, i1 %__vrs_l21, i1 %__vrs_acts");
    out.push_back(ind + "%__vrs_ld_y = select i1 %__vrs_rx2, i1 %__vrs_l22, i1 %__vrs_l12");
    out.push_back(ind + "%__vrs_is_leader = select i1 %__vrs_ry2, i1 %__vrs_ld_y, i1 %__vrs_ld_x");

    out.push_back(ind + "%__vrs_fx = select i1 %__vrs_rx2, i32 %__vrs_lx, i32 0");
    out.push_back(ind + "%__vrs_fy = select i1 %__vrs_ry2, i32 %__vrs_ly, i32 0");
    out.push_back(ind + "%__vrs_sub0 = mul i32 %__vrs_fy, %__vrs_w");
    out.push_back(ind + "%__vrs_sub = add i32 %__vrs_sub0, %__vrs_fx");
    out.push_back(ind + "%__vrs_subsh = mul i32 %__vrs_sub, %__vrs_sc");
    out.push_back(ind + "%__vrs_scsh = shl i32 1, %__vrs_sc");
    out.push_back(ind + "%__vrs_scmsk = sub i32 %__vrs_scsh, 1");

    out.push_back(ind + "%__vrs_px2 = and i32 %__vrs_ix, -2");
    out.push_back(ind + "%__vrs_px2f = uitofp i32 %__vrs_px2 to float");
    out.push_back(ind + "%__vrs_pxc = fadd float %__vrs_px2f, 1.000000e+00");
    out.push_back(ind + "%__vrs_pos_x = select i1 %__vrs_rx2, float %__vrs_pxc, float %__vrs_px");

    out.push_back(ind + "%__vrs_py2 = and i32 %__vrs_iy, -2");
    out.push_back(ind + "%__vrs_py2f = uitofp i32 %__vrs_py2 to float");
    out.push_back(ind + "%__vrs_pyc = fadd float %__vrs_py2f, 1.000000e+00");
    out.push_back(ind + "%__vrs_pos_y = select i1 %__vrs_ry2, float %__vrs_pyc, float %__vrs_py");

    std::string pz_c = emit_q_avg(ind, "%__vrs_pzc_", "%__vrs_pz");
    out.push_back(ind + "%__vrs_invw = fdiv float 1.000000e+00, %__vrs_pw");
    std::string invw_c = emit_q_avg(ind, "%__vrs_iwc_", "%__vrs_invw");
    out.push_back(ind + "%__vrs_avg_invw = fadd float " + invw_c + ", 0.000000e+00");
    out.push_back(ind + "%__vrs_pos_z = fadd float " + pz_c + ", 0.000000e+00");
    out.push_back(ind + "%__vrs_pos_w = fdiv float 1.000000e+00, %__vrs_avg_invw");

    for (const auto &hk : hoist_inputs) {
      std::string key = std::to_string(hk.sig_id) + "_" + std::to_string(hk.row) + "_" + std::to_string(hk.col);
      std::string raw = "%__vrs_hi_r_" + key;
      out.push_back(ind + raw + " = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(hk.sig_id) +
                    ", i32 " + std::to_string(hk.row) + ", i8 " + std::to_string(hk.col) + ", i32 undef)");
      if (hk.persp) {
        std::string mulw = "%__vrs_hi_w_" + key;
        out.push_back(ind + mulw + " = fmul float " + raw + ", %__vrs_invw");
        std::string avgw = emit_q_avg(ind, "%__vrs_hi_a_" + key + "_", mulw);
        out.push_back(ind + "%__vrs_hi_c_" + key + " = fdiv float " + avgw + ", %__vrs_avg_invw");
      } else {
        std::string avgn = emit_q_avg(ind, "%__vrs_hi_a_" + key + "_", raw);
        out.push_back(ind + "%__vrs_hi_c_" + key + " = fadd float " + avgn + ", 0.000000e+00");
      }
    }
  };

  for (size_t li = 0; li < lines.size(); li++) {
    const std::string &l = lines[li];
    if (sig_modified && l.rfind("!dx.viewIdState", 0) == 0) continue;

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
      std::smatch bm;
      if (std::regex_match(l, bm, bb_lbl_re)) {
        orig_bb = bm[1];
        out.push_back(l);
        continue;
      }
      if (l.rfind("; <label>:", 0) == 0 && std::regex_match(l, bm, bb_cmt_re)) {
        orig_bb = bm[1];
        out.push_back(l);
        continue;
      }
      if (!emitted_prolog) {
        std::string tr = trim_vrs(l);
        if (!tr.empty() && tr[0] != ';' && tr.find(" = alloca ") == std::string::npos && tr.find(" = phi ") == std::string::npos) {
          emit_prolog("  ");
        }
      }

      std::smatch m;
      if (l.find("@dx.op.loadInput.f32(") != std::string::npos && std::regex_match(l, m, load_in_f32_re)) {
        const std::string ind = m[1], dst = m[2];
        int sid = std::stoi(m[3]), row = std::stoi(m[4]), col = std::stoi(m[5]);
        if (sid == pos_sig_id) {
          const char *cnames[4] = {"%__vrs_pos_x", "%__vrs_pos_y", "%__vrs_pos_z", "%__vrs_pos_w"};
          const char *rnames[4] = {"%__vrs_px", "%__vrs_py", "%__vrs_pz", "%__vrs_pw"};
          out.push_back(ind + dst + " = fadd float " + cnames[col & 3] + ", 0.000000e+00");
          coarse_to_orig[dst] = rnames[col & 3];
          continue;
        }
        std::string key = std::to_string(sid) + "_" + std::to_string(row) + "_" + std::to_string(col);
        if (hoist_inputs.count({sid, row, col, true}) || hoist_inputs.count({sid, row, col, false})) {
          out.push_back(ind + dst + " = fadd float %__vrs_hi_c_" + key + ", 0.000000e+00");
          coarse_to_orig[dst] = "%__vrs_hi_r_" + key;
          continue;
        }
      }

      if (sr_in_sig_id >= 0 && l.find("@dx.op.loadInput.i32(") != std::string::npos && std::regex_match(l, m, load_in_i32_re)) {
        int sid = std::stoi(m[3]);
        if (sid == sr_in_sig_id) {
          out.push_back(m[1].str() + m[2].str() + " = add i32 %__vrs_final_rate, 0");
          continue;
        }
      }

      if (l.find("@dx.op.coverage") != std::string::npos && std::regex_match(l, m, cov_in_re)) {
        out.push_back(m[1].str() + m[2].str() + " = add i32 %__vrs_coarse_cov, 0");
        continue;
      }

      if (l.find("@dx.op.unary.f32(") != std::string::npos && std::regex_match(l, m, deriv_re)) {
        const std::string ind = m[1], dst = m[2], op = m[3], arg = trim_vrs(m[4]);
        auto it = coarse_to_orig.find(arg);
        if (it != coarse_to_orig.end()) {
          int id = ++uid;
          const bool is_x = (op == "83" || op == "85");
          std::string tmp = "%__vrs_dv" + std::to_string(id);
          out.push_back(ind + tmp + " = call float @dx.op.unary.f32(i32 " + op + ", float " + it->second + ")");
          out.push_back(ind + dst + " = fmul float " + tmp + ", " + (is_x ? "%__vrs_wf" : "%__vrs_hf"));
          continue;
        }
      }

      if (cov_out_sig_id >= 0 && l.find("@dx.op.storeOutput.i32(") != std::string::npos && std::regex_match(l, m, store_out_i32_re)) {
        int sid = std::stoi(m[2]);
        if (sid == cov_out_sig_id) {
          const std::string ind = m[1], val = trim_vrs(m[5]);
          int id = ++uid;
          std::string p = "%__vrs_cm" + std::to_string(id) + "_";
          out.push_back(ind + p + "s = lshr i32 " + val + ", %__vrs_subsh");
          out.push_back(ind + p + "m = and i32 " + p + "s, %__vrs_scmsk");
          out.push_back(ind + "call void @dx.op.storeOutput.i32(i32 5, i32 " + m[2].str() + ", i32 " + m[3].str() +
                        ", i8 " + m[4].str() + ", i32 " + p + "m)");
          continue;
        }
      }

      if ((l.find("@dx.op.atomicBinOp.i32(") != std::string::npos || l.find("@dx.op.atomicCompareExchange.i32(") != std::string::npos) &&
          std::regex_match(l, m, atom_ret_re)) {
        const std::string ind = m[1], dst = m[2], opname = m[3], args = m[4];
        bool dst_used = false;
        for (size_t k = 0; k < lines.size(); k++) {
          if (k == li) continue;
          size_t pos = 0;
          while ((pos = lines[k].find(dst, pos)) != std::string::npos) {
            size_t end = pos + dst.size();
            char nc = end < lines[k].size() ? lines[k][end] : '\0';
            if (!(std::isalnum((unsigned char)nc) || nc == '_' || nc == '.' || nc == '$' || nc == '-')) {
              dst_used = true;
              break;
            }
            pos = end;
          }
          if (dst_used) break;
        }
        int id = ++uid;
        std::string p = "%__vrs_au" + std::to_string(id) + "_";
        std::string L = "__vrs_au" + std::to_string(id) + "_";
        if (!dst_used) {
          out.push_back(ind + "br i1 %__vrs_is_leader, label %" + L + "run, label %" + L + "join");
          out.push_back(L + "run:");
          out.push_back(ind + p + "v = call i32 @dx.op." + opname + ".i32(" + args + ")");
          out.push_back(ind + "br label %" + L + "join");
          out.push_back(L + "join:");
          out.push_back(ind + dst + " = add i32 0, 0");
          block_tail[orig_bb] = L + "join";
          continue;
        }
        out.push_back(ind + "br i1 %__vrs_is_leader, label %" + L + "run, label %" + L + "skip");
        out.push_back(L + "run:");
        out.push_back(ind + p + "v = call i32 @dx.op." + opname + ".i32(" + args + ")");
        out.push_back(ind + "br label %" + L + "join");
        out.push_back(L + "skip:");
        out.push_back(ind + "br label %" + L + "join");
        out.push_back(L + "join:");
        out.push_back(ind + p + "m = phi i32 [ " + p + "v, %" + L + "run ], [ 0, %" + L + "skip ]");
        out.push_back(ind + p + "x = call i32 @dx.op.quadOp.i32(i32 123, i32 " + p + "m, i8 0)");
        out.push_back(ind + p + "xo = or i32 " + p + "m, " + p + "x");
        out.push_back(ind + p + "xs = select i1 %__vrs_rx2, i32 " + p + "xo, i32 " + p + "m");
        out.push_back(ind + p + "y = call i32 @dx.op.quadOp.i32(i32 123, i32 " + p + "xs, i8 1)");
        out.push_back(ind + p + "yo = or i32 " + p + "xs, " + p + "y");
        out.push_back(ind + dst + " = select i1 %__vrs_ry2, i32 " + p + "yo, i32 " + p + "xs");
        block_tail[orig_bb] = L + "join";
        continue;
      }

      if ((l.find("@dx.op.atomicBinOp.i32(") != std::string::npos || l.find("@dx.op.atomicCompareExchange.i32(") != std::string::npos) &&
          std::regex_match(l, m, atom_void_re)) {
        const std::string ind = m[1], opname = m[2], args = m[3];
        int id = ++uid;
        std::string p = "%__vrs_av" + std::to_string(id) + "_";
        std::string L = "__vrs_av" + std::to_string(id) + "_";
        out.push_back(ind + "br i1 %__vrs_is_leader, label %" + L + "run, label %" + L + "join");
        out.push_back(L + "run:");
        out.push_back(ind + p + "v = call i32 @dx.op." + opname + ".i32(" + args + ")");
        out.push_back(ind + "br label %" + L + "join");
        out.push_back(L + "join:");
        block_tail[orig_bb] = L + "join";
        continue;
      }

      if ((l.find("@dx.op.bufferStore.") != std::string::npos || l.find("@dx.op.rawBufferStore.") != std::string::npos ||
           l.find("@dx.op.textureStore.") != std::string::npos) &&
          std::regex_match(l, m, uav_store_re)) {
        const std::string ind = m[1];
        int id = ++uid;
        std::string L = "__vrs_us" + std::to_string(id) + "_";
        out.push_back(ind + "br i1 %__vrs_is_leader, label %" + L + "run, label %" + L + "join");
        out.push_back(L + "run:");
        out.push_back(l);
        out.push_back(ind + "br label %" + L + "join");
        out.push_back(L + "join:");
        block_tail[orig_bb] = L + "join";
        continue;
      }
    }
    out.push_back(l);
  }

  if (!emitted_prolog) return 0;

  if (!block_tail.empty()) {
    for (auto &l : out) {
      if (l.find(" = phi ") == std::string::npos) continue;
      for (const auto &kv : block_tail) {
        const std::string needle = ", %" + kv.first + " ]";
        const std::string repl = ", %" + kv.second + " ]";
        size_t pos = 0;
        while ((pos = l.find(needle, pos)) != std::string::npos) {
          l.replace(pos, needle.size(), repl);
          pos += repl.size();
        }
      }
    }
  }

  for (const auto &m : new_md) out.push_back(m);
  std::string text = join_vrs_lines(out);

  if (added_res_root && !new_res_ref.empty()) {
    size_t ep = text.find("!dx.entryPoints");
    if (ep != std::string::npos) text.insert(ep, "!dx.resources = !{" + new_res_ref + "}\n");
  }

  auto add_type = [&](const std::string &decl, const std::string &tok) {
    if (text.find(tok + " = type") != std::string::npos) return;
    size_t at = text.find("target triple");
    if (at != std::string::npos) {
      size_t nl = text.find('\n', at);
      if (nl != std::string::npos) { text.insert(nl + 1, decl + "\n"); return; }
    }
    at = text.find("\ndefine ");
    if (at != std::string::npos) text.insert(at + 1, decl + "\n");
  };
  add_type("%dx.types.Handle = type { i8* }", "%dx.types.Handle");
  add_type("%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }", "%dx.types.ResRet.i32");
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
  const std::string a_nw = "#" + std::to_string(max_attr + 3);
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
  if (text.find("declare float @dx.op.loadInput.f32(") == std::string::npos)
    decls += "declare float @dx.op.loadInput.f32(i32, i32, i32, i8, i32) " + a_rn + "\n";
  if (prim_sig_id >= 0 && text.find("declare i32 @dx.op.loadInput.i32(") == std::string::npos)
    decls += "declare i32 @dx.op.loadInput.i32(i32, i32, i32, i8, i32) " + a_rn + "\n";
  if (text.find("@dx.op.coverage(") != std::string::npos && text.find("declare i32 @dx.op.coverage(") == std::string::npos)
    decls += "declare i32 @dx.op.coverage(i32) " + a_rn + "\n";
  if (text.find("@dx.op.coverage.i32(") != std::string::npos && text.find("declare i32 @dx.op.coverage.i32(") == std::string::npos)
    decls += "declare i32 @dx.op.coverage.i32(i32) " + a_rn + "\n";
  if (text.find("declare i1 @dx.op.isHelperLane(") == std::string::npos)
    decls += "declare i1 @dx.op.isHelperLane(i32) " + a_ro + "\n";
  if (text.find("declare i32 @dx.op.quadOp.i32(") == std::string::npos)
    decls += "declare i32 @dx.op.quadOp.i32(i32, i32, i8) " + a_nw + "\n";
  if (used_unary_f && text.find("declare float @dx.op.unary.f32(") == std::string::npos)
    decls += "declare float @dx.op.unary.f32(i32, float) " + a_rn + "\n";
  if (!decls.empty()) {
    decls += "attributes " + a_ro + " = { nounwind readonly }\n";
    decls += "attributes " + a_rn + " = { nounwind readnone }\n";
    decls += "attributes " + a_nw + " = { nounwind }\n";
    size_t at = text.find("\nattributes ");
    if (at == std::string::npos) at = text.find("\n!");
    if (at != std::string::npos) text.insert(at + 1, decls);
  }
  ir.swap(text);
  return 1;
}

}

bool dxil_has_shading_rate_sig(const void *code, size_t size) {
  if (!code || size < 64) return false;
  return bc_has_tok_vrs(static_cast<const uint8_t *>(code), size, "SV_ShadingRate");
}

bool dxil_ps_outputs_depth(const void *code, size_t size) {
  if (!code || size < 64) return false;
  const auto *b = static_cast<const uint8_t *>(code);
  return bc_has_tok_vrs(b, size, "SV_Depth");
}

bool dxil_rewrite_stage_shading_rate(const void *code, size_t size, std::vector<uint8_t> *out, int *out_row,
                                     int *out_col, std::string &err) {
  if (out_row) *out_row = -1;
  if (out_col) *out_col = -1;
  if (!dxil_has_shading_rate_sig(code, size)) return true;
  std::vector<uint8_t> tmp;
  int rep = 0;
  bool ok = dxil_transform_ir(code, size, &tmp, &rep, err, rewrite_stage_sr_ir, "D3D12MTL_DUMP_VRS_STAGE");
  if (!ok) return false;
  if (rep > 0 && out) out->swap(tmp);
  if (out_row) *out_row = g_stage_out_row;
  if (out_col) *out_col = g_stage_out_col;
  return true;
}

bool dxil_patch_vrs_ps(const void *code, size_t size, int prim_rate_row, int prim_rate_col, std::vector<uint8_t> *out,
                       int *replaced, std::string &err) {
  if (replaced) *replaced = 0;
  g_vrs_prim_row = prim_rate_row;
  g_vrs_prim_col = prim_rate_col;
  std::vector<uint8_t> tmp;
  int rep = 0;
  bool ok = dxil_transform_ir(code, size, &tmp, &rep, err, rewrite_vrs_ps_ir, "D3D12MTL_DUMP_VRS_PS");
  g_vrs_prim_row = -1;
  g_vrs_prim_col = -1;
  if (!ok) return false;
  if (rep > 0 && out) out->swap(tmp);
  if (replaced) *replaced = rep;
  return true;
}

}
