#include "dxil_feedback.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <regex>
#include <string>
#include <unordered_map>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);

namespace {

thread_local const SidecarPatchInput *g_fb_in = nullptr;

int enc6_fb(char c) {
  if (c >= 'a' && c <= 'z') return c - 'a';
  if (c >= 'A' && c <= 'Z') return 26 + (c - 'A');
  if (c >= '0' && c <= '9') return 52 + (c - '0');
  if (c == '.') return 62;
  if (c == '_') return 63;
  return -1;
}

bool bc_has_tok_fb(const uint8_t *buf, size_t len, const char *needle) {
  const size_t nlen = std::strlen(needle);
  if (!nlen || nlen > 30 || len < nlen) return false;
  for (size_t i = 0; i + nlen <= len; i++) {
    if (buf[i] == (uint8_t)needle[0] && std::memcmp(buf + i, needle, nlen) == 0) return true;
  }
  uint8_t codes[32];
  for (size_t i = 0; i < nlen; i++) {
    int v = enc6_fb(needle[i]);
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

std::vector<std::string> split_fb_lines(const std::string &s) {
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

std::string join_fb_lines(const std::vector<std::string> &v) {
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

std::string trim_fb(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_fb_md(const std::string &body) {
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
      elems.push_back(trim_fb(body.substr(start, i - start)));
      start = i + 1;
    }
  }
  if (start <= body.size()) {
    std::string tail = trim_fb(body.substr(start));
    if (!tail.empty()) elems.push_back(std::move(tail));
  }
  return elems;
}

int parse_fb_md_ref(const std::string &tok) {
  if (tok.size() < 2 || tok[0] != '!') return -1;
  for (size_t i = 1; i < tok.size(); i++)
    if (!std::isdigit((unsigned char)tok[i])) return -1;
  return std::atoi(tok.c_str() + 1);
}

int parse_fb_int(const std::string &tok, int def = 0) {
  size_t sp = tok.find(' ');
  if (sp == std::string::npos) return def;
  return std::atoi(tok.c_str() + sp + 1);
}

std::string strip_ty_fb(const std::string &arg) {
  std::string t = trim_fb(arg);
  size_t sp = t.rfind(' ');
  if (sp == std::string::npos) return t;
  return t.substr(sp + 1);
}

struct FbResEntry {
  uint32_t rid = 0;
  uint32_t space = 0;
  uint32_t base_reg = 0;
  uint32_t range_size = 1;
  uint32_t kind = 0;
  int md_id = -1;
};

struct FbHandleInfo {
  bool valid = false;
  bool direct_heap = false;
  bool is_static = false;
  uint8_t cls = 0;
  uint32_t space = 0;
  uint32_t base_reg = 0;
  uint32_t kind = 0;
  int32_t root_param = -1;
  uint32_t table_offset = 0;
  uint32_t static_idx = 0;
  std::string reg_idx;
};

bool find_fb_table_map(const SidecarPatchInput *in, uint8_t cls, uint32_t space, uint32_t reg,
                       int32_t *out_param, uint32_t *out_off, uint32_t *out_base_reg) {
  if (!in || !in->tables) return false;
  for (const auto &t : *in->tables) {
    if (t.res_class != (uint32_t)cls || t.space != space) continue;
    if (t.table_offset == 0x80000000u) continue;
    if (reg < t.base_reg) continue;
    const uint32_t rel = reg - t.base_reg;
    if (t.num_descs != UINT32_MAX && rel >= t.num_descs) continue;
    *out_param = (int32_t)t.root_param;
    *out_off = t.table_offset + rel;
    *out_base_reg = reg;
    return true;
  }
  return false;
}

bool find_fb_static_sampler(const SidecarPatchInput *in, uint32_t space, uint32_t reg, uint32_t *out_idx) {
  if (!in || !in->static_samplers) return false;
  for (const auto &s : *in->static_samplers) {
    if (s.space == space && s.reg == reg) {
      *out_idx = s.index;
      return true;
    }
  }
  return false;
}

int rewrite_feedback_ir(std::string &ir, std::string &) {
  const SidecarPatchInput *in = g_fb_in;
  if (!in) return 0;
  if (ir.find("@dx.op.writeSamplerFeedback") == std::string::npos) return 0;

  std::vector<std::string> lines = split_fb_lines(ir);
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

  bool is_ps = false;
  uint32_t sm_maj = 6, sm_min = 5;
  if (sm_id >= 0 && md_body.count(sm_id)) {
    auto f = split_fb_md(md_body[sm_id]);
    if (f.size() >= 3) {
      if (f[0].find("\"ps\"") != std::string::npos) is_ps = true;
      sm_maj = (uint32_t)parse_fb_int(f[1], 6);
      sm_min = (uint32_t)parse_fb_int(f[2], 5);
    }
  }
  const bool is_sm66 = (sm_maj > 6u) || (sm_maj == 6u && sm_min >= 6u);
  const bool use_raw_load = (sm_maj > 6u) || (sm_maj == 6u && sm_min >= 2u);

  int srv_list_id = -1, uav_list_id = -1, cb_list_id = -1, smp_list_id = -1;
  if (res_root_id >= 0 && md_body.count(res_root_id)) {
    auto rf = split_fb_md(md_body[res_root_id]);
    if (rf.size() >= 4) {
      srv_list_id = parse_fb_md_ref(rf[0]);
      uav_list_id = parse_fb_md_ref(rf[1]);
      cb_list_id = parse_fb_md_ref(rf[2]);
      smp_list_id = parse_fb_md_ref(rf[3]);
    }
  }

  std::unordered_map<uint32_t, FbResEntry> srvs, uavs, smps;
  uint32_t srv_count = 0, cb_count = 0;
  int32_t ex_cb_rid = -1, ex_t_rid[4] = {-1, -1, -1, -1};
  std::vector<int> fb_uav_mds;

  if (srv_list_id >= 0 && md_body.count(srv_list_id)) {
    for (const auto &tok : split_fb_md(md_body[srv_list_id])) {
      int nid = parse_fb_md_ref(tok);
      if (nid >= 0 && md_body.count(nid)) {
        auto f = split_fb_md(md_body[nid]);
        if (f.size() >= 7) {
          FbResEntry re;
          re.rid = (uint32_t)parse_fb_int(f[0], 0);
          re.space = (uint32_t)parse_fb_int(f[3], 0);
          re.base_reg = (uint32_t)parse_fb_int(f[4], 0);
          re.range_size = (uint32_t)parse_fb_int(f[5], 1);
          re.kind = (uint32_t)parse_fb_int(f[6], 0);
          re.md_id = nid;
          srvs[re.rid] = re;
          if (re.rid + 1 > srv_count) srv_count = re.rid + 1;
          if (re.space == D3DMTL_SIDECAR_SPACE && re.base_reg < 4u) ex_t_rid[re.base_reg] = (int32_t)re.rid;
        }
      }
    }
  }
  if (uav_list_id >= 0 && md_body.count(uav_list_id)) {
    for (const auto &tok : split_fb_md(md_body[uav_list_id])) {
      int nid = parse_fb_md_ref(tok);
      if (nid >= 0 && md_body.count(nid)) {
        auto f = split_fb_md(md_body[nid]);
        if (f.size() >= 7) {
          FbResEntry re;
          re.rid = (uint32_t)parse_fb_int(f[0], 0);
          re.space = (uint32_t)parse_fb_int(f[3], 0);
          re.base_reg = (uint32_t)parse_fb_int(f[4], 0);
          re.range_size = (uint32_t)parse_fb_int(f[5], 1);
          re.kind = (uint32_t)parse_fb_int(f[6], 0);
          re.md_id = nid;
          uavs[re.rid] = re;
          if (re.kind == 17u || re.kind == 18u) fb_uav_mds.push_back(nid);
        }
      }
    }
  }
  if (cb_list_id >= 0 && md_body.count(cb_list_id)) {
    for (const auto &tok : split_fb_md(md_body[cb_list_id])) {
      int nid = parse_fb_md_ref(tok);
      if (nid >= 0 && md_body.count(nid)) {
        auto f = split_fb_md(md_body[nid]);
        if (f.size() >= 5) {
          uint32_t rid = (uint32_t)parse_fb_int(f[0], 0);
          uint32_t sp = (uint32_t)parse_fb_int(f[3], 0);
          uint32_t reg = (uint32_t)parse_fb_int(f[4], 0);
          if (rid + 1 > cb_count) cb_count = rid + 1;
          if (sp == D3DMTL_SIDECAR_SPACE && reg == 0u) ex_cb_rid = (int32_t)rid;
        }
      }
    }
  }
  if (smp_list_id >= 0 && md_body.count(smp_list_id)) {
    for (const auto &tok : split_fb_md(md_body[smp_list_id])) {
      int nid = parse_fb_md_ref(tok);
      if (nid >= 0 && md_body.count(nid)) {
        auto f = split_fb_md(md_body[nid]);
        if (f.size() >= 7) {
          FbResEntry re;
          re.rid = (uint32_t)parse_fb_int(f[0], 0);
          re.space = (uint32_t)parse_fb_int(f[3], 0);
          re.base_reg = (uint32_t)parse_fb_int(f[4], 0);
          re.range_size = (uint32_t)parse_fb_int(f[5], 1);
          re.kind = (uint32_t)parse_fb_int(f[6], 0);
          re.md_id = nid;
          smps[re.rid] = re;
        }
      }
    }
  }

  std::unordered_map<std::string, FbHandleInfo> handles;
  static const std::regex ch57_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*call\s+%dx\.types\.Handle\s+@dx\.op\.createHandle\(i32\s+57,\s*i8\s+(\d+),\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i1\s+[^)]+\).*$)");
  static const std::regex ch217_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*call\s+%dx\.types\.Handle\s+@dx\.op\.createHandleFromBinding\(i32\s+217,\s*%dx\.types\.ResBind\s*\{\s*i32\s+(\d+),\s*i32\s+[^,]+,\s*i32\s+(\d+),\s*i8\s+(\d+)\s*\},\s*i32\s+([^,]+),\s*i1\s+[^)]+\).*$)");
  static const std::regex ch218_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*call\s+%dx\.types\.Handle\s+@dx\.op\.createHandleFromHeap\(i32\s+218,\s*i32\s+([^,]+),\s*i1\s+(true|false),\s*i1\s+[^)]+\).*$)");
  static const std::regex ann_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*call\s+%dx\.types\.Handle\s+@dx\.op\.annotateHandle\(i32\s+216,\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*%dx\.types\.ResourceProperties\s*\{\s*i32\s+(\d+),\s*i32\s+[^}]+\}\).*$)");

  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("@dx.op.createHandle(") != std::string::npos && std::regex_match(l, m, ch57_re)) {
      uint8_t cls = (uint8_t)std::stoi(m[2]);
      uint32_t rid = (uint32_t)std::stoul(m[3]);
      const auto *rmap = cls == 0u ? &srvs : (cls == 1u ? &uavs : (cls == 3u ? &smps : nullptr));
      if (rmap && rmap->count(rid)) {
        const auto &re = rmap->at(rid);
        if (re.space == D3DMTL_SIDECAR_SPACE) continue;
        FbHandleInfo hi;
        hi.cls = cls;
        hi.space = re.space;
        hi.base_reg = re.base_reg;
        hi.kind = re.kind;
        hi.reg_idx = trim_fb(m[4]);
        if (cls == 3u && find_fb_static_sampler(in, re.space, re.base_reg, &hi.static_idx)) {
          hi.valid = true;
          hi.is_static = true;
        } else if (find_fb_table_map(in, cls, re.space, re.base_reg, &hi.root_param, &hi.table_offset, &hi.base_reg)) {
          hi.valid = true;
        }
        if (hi.valid) handles[m[1]] = hi;
      }
    } else if (l.find("@dx.op.createHandleFromBinding(") != std::string::npos && std::regex_match(l, m, ch217_re)) {
      uint32_t lo = (uint32_t)std::stoul(m[2]);
      uint32_t sp = (uint32_t)std::stoul(m[3]);
      uint8_t cls = (uint8_t)std::stoi(m[4]);
      if (sp == D3DMTL_SIDECAR_SPACE) continue;
      FbHandleInfo hi;
      hi.cls = cls;
      hi.space = sp;
      hi.base_reg = lo;
      hi.reg_idx = trim_fb(m[5]);
      if (cls == 3u && find_fb_static_sampler(in, sp, lo, &hi.static_idx)) {
        hi.valid = true;
        hi.is_static = true;
      } else if (find_fb_table_map(in, cls, sp, lo, &hi.root_param, &hi.table_offset, &hi.base_reg)) {
        hi.valid = true;
      }
      if (hi.valid) handles[m[1]] = hi;
    } else if (l.find("@dx.op.createHandleFromHeap(") != std::string::npos && std::regex_match(l, m, ch218_re)) {
      FbHandleInfo hi;
      hi.valid = true;
      hi.direct_heap = true;
      hi.cls = (m[3] == "true") ? 3u : 0u;
      hi.reg_idx = trim_fb(m[2]);
      handles[m[1]] = hi;
    } else if (l.find("@dx.op.annotateHandle(") != std::string::npos && std::regex_match(l, m, ann_re)) {
      auto it = handles.find(m[2]);
      if (it != handles.end()) {
        FbHandleInfo hi = it->second;
        hi.kind = (uint32_t)std::stoul(m[3]) & 0xffu;
        handles[m[1]] = hi;
      }
    }
  }

  static const std::regex fb_call_re(
      R"(^(\s*)call\s+void\s+@dx\.op\.(writeSamplerFeedback|writeSamplerFeedbackBias|writeSamplerFeedbackLevel|writeSamplerFeedbackGrad)\(([^)]*)\)(.*)$)");

  bool any_work = false;
  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("@dx.op.writeSamplerFeedback") != std::string::npos && std::regex_match(l, m, fb_call_re)) {
      auto f = split_fb_md(m[3].str());
      if (f.size() >= 9) {
        std::string fbh = strip_ty_fb(f[1]), th = strip_ty_fb(f[2]), sh = strip_ty_fb(f[3]);
        if (handles.count(fbh) && handles.count(th) && handles.count(sh)) any_work = true;
      }
    }
  }
  if (!any_work) return 0;

  const std::string cb_ty = "%dx.types.d3dmtl_sc_cb";
  const std::string raw_ty = "%dx.types.d3dmtl_sc_raw";
  const bool use_as2 = ir.find("addrspace(2)* undef") != std::string::npos;
  const std::string cb_ptr = use_as2 ? " addrspace(2)* undef" : "* undef";

  for (int nid : fb_uav_mds) {
    if (!md_line.count(nid)) continue;
    auto f = split_fb_md(md_body[nid]);
    if (f.size() >= 10) {
      std::string rebuilt = "!" + std::to_string(nid) + " = !{" + f[0] + ", " + raw_ty + "* undef, " + f[2] + ", " +
                            f[3] + ", " + f[4] + ", " + f[5] + ", i32 11, " + f[7] + ", " + f[8] + ", " + f[9] +
                            ", null}";
      lines[md_line[nid]] = rebuilt;
    }
  }

  if (ep_root_id >= 0 && md_body.count(ep_root_id)) {
    auto epf = split_fb_md(md_body[ep_root_id]);
    if (epf.size() >= 5) {
      int props_id = parse_fb_md_ref(epf[4]);
      if (props_id >= 0 && md_body.count(props_id) && md_line.count(props_id)) {
        auto pf = split_fb_md(md_body[props_id]);
        for (size_t i = 0; i + 1 < pf.size(); i += 2) {
          if (parse_fb_int(pf[i], -1) == 0 && pf[i + 1].rfind("i64 ", 0) == 0) {
            uint64_t flags = std::strtoull(pf[i + 1].c_str() + 4, nullptr, 10);
            flags &= ~(1ull << 26);
            pf[i + 1] = "i64 " + std::to_string(flags);
            std::string body;
            for (size_t k = 0; k < pf.size(); k++) { if (k) body += ", "; body += pf[k]; }
            lines[md_line[props_id]] = "!" + std::to_string(props_id) + " = !{" + body + "}";
            break;
          }
        }
      }
    }
  }

  const bool has_sc_md = (ex_cb_rid >= 0 && ex_t_rid[0] >= 0 && ex_t_rid[1] >= 0 && ex_t_rid[2] >= 0 && ex_t_rid[3] >= 0);
  std::vector<std::string> new_md;
  int next_md = max_md + 1;
  uint32_t cb_rid = has_sc_md ? (uint32_t)ex_cb_rid : cb_count;
  uint32_t t0_rid = has_sc_md ? (uint32_t)ex_t_rid[0] : srv_count;
  uint32_t t1_rid = has_sc_md ? (uint32_t)ex_t_rid[1] : srv_count + 1;
  uint32_t t2_rid = has_sc_md ? (uint32_t)ex_t_rid[2] : srv_count + 2;
  uint32_t t3_rid = has_sc_md ? (uint32_t)ex_t_rid[3] : srv_count + 3;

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
      auto rf = split_fb_md(md_body[res_root_id]);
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
    if (res_root_id >= 0 && md_line.count(res_root_id)) {
      lines[md_line[res_root_id]] = "!" + std::to_string(res_root_id) + " = !{" + srv_slot + ", " + uav_slot +
                                    ", " + cb_slot + ", " + smp_slot + "}";
    } else {
      int nr = next_md++;
      new_md.push_back("!" + std::to_string(nr) + " = !{" + srv_slot + ", " + uav_slot + ", " + cb_slot + ", " + smp_slot + "}");
      added_res_root = true;
      new_res_ref = "!" + std::to_string(nr);
    }
  }

  std::vector<std::string> out;
  out.reserve(lines.size() + 600);
  int count = 0;
  bool in_entry = false;
  bool emitted_prolog = false;
  bool used_unary_f = false;
  bool used_binary_f = false;
  bool used_cov = false;
  std::string orig_bb = "0";
  std::unordered_map<std::string, std::string> block_tail;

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
    out.push_back(ind + p + "r = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %__fb_cb, i32 " +
                  std::to_string(row) + ")");
    out.push_back(ind + p + "w = extractvalue %dx.types.CBufRet.i32 " + p + "r, " + std::to_string(col));
    return p + "w";
  };

  auto emit_slot_index = [&](const std::string &ind, const FbHandleInfo &hi, const std::string &p) -> std::string {
    if (hi.is_static) return std::to_string(hi.static_idx);
    if (hi.direct_heap) return hi.reg_idx;
    std::string base = emit_cb_word(ind, (uint32_t)hi.root_param, p + "tb");
    out.push_back(ind + p + "d0 = sub i32 " + hi.reg_idx + ", " + std::to_string(hi.base_reg));
    out.push_back(ind + p + "d1 = add i32 " + p + "d0, " + std::to_string(hi.table_offset));
    out.push_back(ind + p + "sl = add i32 " + base + ", " + p + "d1");
    return p + "sl";
  };

  auto emit_reduce = [&](const std::string &ind, const std::string &p, const std::string &u, const std::string &mode) -> std::string {
    used_unary_f = true;
    used_binary_f = true;
    out.push_back(ind + p + "fl = call float @dx.op.unary.f32(i32 27, float " + u + ")");
    out.push_back(ind + p + "wr = fsub float " + u + ", " + p + "fl");
    out.push_back(ind + p + "h = fmul float " + u + ", 5.000000e-01");
    out.push_back(ind + p + "ht = call float @dx.op.unary.f32(i32 29, float " + p + "h)");
    out.push_back(ind + p + "hd = fsub float " + p + "h, " + p + "ht");
    out.push_back(ind + p + "mr = fmul float " + p + "hd, 2.000000e+00");
    out.push_back(ind + p + "c0 = call float @dx.op.binary.f32(i32 35, float " + u + ", float -1.000000e+01)");
    out.push_back(ind + p + "cl = call float @dx.op.binary.f32(i32 36, float " + p + "c0, float 1.000000e+01)");
    out.push_back(ind + p + "iw = icmp eq i32 " + mode + ", 1");
    out.push_back(ind + p + "im = icmp eq i32 " + mode + ", 2");
    out.push_back(ind + p + "r0 = select i1 " + p + "im, float " + p + "mr, float " + p + "cl");
    out.push_back(ind + p + "r1 = select i1 " + p + "iw, float " + p + "wr, float " + p + "r0");
    return p + "r1";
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

  auto emit_prolog_lines = [&](const std::string &ind) {
    if (emitted_prolog) return;
    emitted_prolog = true;
    if (is_sm66) {
      out.push_back(ind + "%__fb_cb0 = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 " +
                    std::to_string(D3DMTL_SIDECAR_SPACE) + ", i8 2 }, i32 0, i1 false)");
      out.push_back(ind + "%__fb_cb = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %__fb_cb0, %dx.types.ResourceProperties { i32 13, i32 256 })");
      for (int k : {0, 1, 3}) {
        std::string ks = std::to_string(k);
        out.push_back(ind + "%__fb_t" + ks + "a = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 " + ks + ", i32 " + ks + ", i32 " +
                      std::to_string(D3DMTL_SIDECAR_SPACE) + ", i8 0 }, i32 " + ks + ", i1 false)");
        out.push_back(ind + "%__fb_t" + ks + " = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %__fb_t" + ks + "a, %dx.types.ResourceProperties { i32 11, i32 0 })");
      }
    } else {
      out.push_back(ind + "%__fb_cb = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 " + std::to_string(cb_rid) + ", i32 0, i1 false)");
      out.push_back(ind + "%__fb_t0 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 " + std::to_string(t0_rid) + ", i32 0, i1 false)");
      out.push_back(ind + "%__fb_t1 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 " + std::to_string(t1_rid) + ", i32 1, i1 false)");
      out.push_back(ind + "%__fb_t3 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 " + std::to_string(t3_rid) + ", i32 3, i1 false)");
    }
  };

  static const std::regex bb_lbl_re(R"(^([A-Za-z0-9_.$"-]+):\s*(;.*)?$)");
  static const std::regex bb_cmt_re(R"(^;\s*<label>:(\d+).*)");

  for (size_t li = 0; li < lines.size(); li++) {
    const std::string &l = lines[li];
    if (l.rfind("declare void @dx.op.writeSamplerFeedback", 0) == 0) continue;

    if (is_sm66 && l.find("@dx.op.annotateHandle(") != std::string::npos) {
      std::smatch am;
      if (std::regex_match(l, am, ann_re)) {
        uint32_t kind = (uint32_t)std::stoul(am[3]) & 0xffu;
        if (kind == 17u || kind == 18u) {
          std::string fixed = l;
          size_t rp = fixed.find("%dx.types.ResourceProperties");
          if (rp != std::string::npos) {
            size_t lb = fixed.find('{', rp);
            size_t rb = fixed.find('}', lb);
            if (lb != std::string::npos && rb != std::string::npos) {
              fixed.replace(lb, rb - lb + 1, "{ i32 4107, i32 0 }");
            }
          }
          out.push_back(fixed);
          continue;
        }
      }
    }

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
        std::string tr = trim_fb(l);
        if (!tr.empty() && tr[0] != ';' && tr.find(" = alloca ") == std::string::npos && tr.find(" = phi ") == std::string::npos) {
          emit_prolog_lines("  ");
        }
      }
      std::smatch fm;
      if (l.find("@dx.op.writeSamplerFeedback") != std::string::npos && std::regex_match(l, fm, fb_call_re)) {
        const std::string ind = fm[1].str();
        const std::string fn = fm[2].str();
        auto f = split_fb_md(fm[3].str());
        if (f.size() >= 9) {
          std::string fbh = strip_ty_fb(f[1]), th = strip_ty_fb(f[2]), sh = strip_ty_fb(f[3]);
          auto fit = handles.find(fbh), tit = handles.find(th), sit = handles.find(sh);
          if (fit != handles.end() && tit != handles.end() && sit != handles.end()) {
            emit_prolog_lines(ind);
            const int cid = ++count;
            const std::string p = "%__fb" + std::to_string(cid) + "_";
            const std::string L = "__fb" + std::to_string(cid) + "_";
            const bool is_implicit = (fn == "writeSamplerFeedback");
            const bool is_bias = (fn == "writeSamplerFeedbackBias");
            const bool is_level = (fn == "writeSamplerFeedbackLevel");
            const bool is_grad = (fn == "writeSamplerFeedbackGrad");

            std::string cu = strip_ty_fb(f[4]);
            std::string cv = strip_ty_fb(f[5]);
            std::string c2 = strip_ty_fb(f[6]);
            if (c2 == "undef") c2 = "0.000000e+00";

            std::string dxu = "0.000000e+00", dxv = "0.000000e+00", dyu = "0.000000e+00", dyv = "0.000000e+00";
            std::string lod_arg = "0.000000e+00";
            std::string clamp_arg = "undef";

            if (is_implicit || is_bias) {
              used_unary_f = true;
              out.push_back(ind + p + "dxu = call float @dx.op.unary.f32(i32 85, float " + cu + ")");
              out.push_back(ind + p + "dxv = call float @dx.op.unary.f32(i32 85, float " + cv + ")");
              out.push_back(ind + p + "dyu = call float @dx.op.unary.f32(i32 86, float " + cu + ")");
              out.push_back(ind + p + "dyv = call float @dx.op.unary.f32(i32 86, float " + cv + ")");
              dxu = p + "dxu"; dxv = p + "dxv"; dyu = p + "dyu"; dyv = p + "dyv";
              if (is_implicit) {
                clamp_arg = strip_ty_fb(f[8]);
              } else {
                lod_arg = strip_ty_fb(f[8]);
                clamp_arg = f.size() >= 10 ? strip_ty_fb(f[9]) : "undef";
              }
            } else if (is_level) {
              lod_arg = strip_ty_fb(f[8]);
            } else if (is_grad && f.size() >= 15) {
              dxu = strip_ty_fb(f[8]);
              dxv = strip_ty_fb(f[9]);
              dyu = strip_ty_fb(f[11]);
              dyv = strip_ty_fb(f[12]);
              clamp_arg = strip_ty_fb(f[14]);
            }

            std::string fb_slot = emit_slot_index(ind, fit->second, p + "fs_");
            std::string srv_slot = emit_slot_index(ind, tit->second, p + "ts_");
            std::string smp_slot = emit_slot_index(ind, sit->second, p + "ss_");

            out.push_back(ind + p + "fbo0 = shl i32 " + fb_slot + ", 6");
            emit_raw4(ind, p + "fbr0", "%__fb_t0", p + "fbo0");
            out.push_back(ind + p + "ff = extractvalue %dx.types.ResRet.i32 " + p + "fbr0, 0");
            out.push_back(ind + p + "pmips = extractvalue %dx.types.ResRet.i32 " + p + "fbr0, 3");
            out.push_back(ind + p + "prb = and i32 " + p + "ff, 2");
            out.push_back(ind + p + "paired = icmp ne i32 " + p + "prb, 0");
            std::string run_cond = p + "paired";
            if (is_ps) {
              used_cov = true;
              out.push_back(ind + p + "cov = call i32 @dx.op.coverage(i32 91)");
              out.push_back(ind + p + "covnz = icmp ne i32 " + p + "cov, 0");
              out.push_back(ind + p + "act = and i1 " + p + "paired, " + p + "covnz");
              run_cond = p + "act";
            }
            out.push_back(ind + "br i1 " + run_cond + ", label %" + L + "go, label %" + L + "done");
            out.push_back(L + "go:");

            out.push_back(ind + p + "fbo1 = add i32 " + p + "fbo0, 16");
            out.push_back(ind + p + "fbo2 = add i32 " + p + "fbo0, 32");
            emit_raw4(ind, p + "fbr1", "%__fb_t0", p + "fbo1");
            emit_raw4(ind, p + "fbr2", "%__fb_t0", p + "fbo2");
            out.push_back(ind + p + "tmeta = extractvalue %dx.types.ResRet.i32 " + p + "fbr1, 2");
            out.push_back(ind + p + "pw = extractvalue %dx.types.ResRet.i32 " + p + "fbr1, 3");
            out.push_back(ind + p + "ph = extractvalue %dx.types.ResRet.i32 " + p + "fbr2, 0");
            out.push_back(ind + p + "psl = extractvalue %dx.types.ResRet.i32 " + p + "fbr2, 1");
            out.push_back(ind + p + "swords = extractvalue %dx.types.ResRet.i32 " + p + "fbr2, 2");
            out.push_back(ind + p + "gx = and i32 " + p + "tmeta, 65535");
            out.push_back(ind + p + "gy = lshr i32 " + p + "tmeta, 16");
            out.push_back(ind + p + "usedb = and i32 " + p + "ff, 1");
            out.push_back(ind + p + "is_used = icmp ne i32 " + p + "usedb, 0");

            out.push_back(ind + p + "tso0 = shl i32 " + srv_slot + ", 6");
            out.push_back(ind + p + "tso3 = add i32 " + p + "tso0, 48");
            emit_raw4(ind, p + "tsr0", "%__fb_t0", p + "tso0");
            emit_raw4(ind, p + "tsr3", "%__fb_t0", p + "tso3");
            out.push_back(ind + p + "vml_b = extractvalue %dx.types.ResRet.i32 " + p + "tsr0, 2");
            out.push_back(ind + p + "vml = bitcast i32 " + p + "vml_b to float");
            out.push_back(ind + p + "vsub = extractvalue %dx.types.ResRet.i32 " + p + "tsr0, 3");
            out.push_back(ind + p + "vfm = and i32 " + p + "vsub, 255");
            out.push_back(ind + p + "vnm0 = lshr i32 " + p + "vsub, 8");
            out.push_back(ind + p + "vnm1 = and i32 " + p + "vnm0, 255");
            out.push_back(ind + p + "vnm_z = icmp eq i32 " + p + "vnm1, 0");
            out.push_back(ind + p + "vnm = select i1 " + p + "vnm_z, i32 " + p + "pmips, i32 " + p + "vnm1");
            out.push_back(ind + p + "vfs = lshr i32 " + p + "vsub, 16");
            out.push_back(ind + p + "vns0 = extractvalue %dx.types.ResRet.i32 " + p + "tsr3, 0");
            out.push_back(ind + p + "vns_z = icmp eq i32 " + p + "vns0, 0");
            out.push_back(ind + p + "vns = select i1 " + p + "vns_z, i32 " + p + "psl, i32 " + p + "vns0");

            const std::string smp_buf = sit->second.is_static ? "%__fb_t3" : "%__fb_t1";
            out.push_back(ind + p + "sso1 = shl i32 " + smp_slot + ", 6");
            out.push_back(ind + p + "sso1b = add i32 " + p + "sso1, 16");
            out.push_back(ind + p + "sso2b = add i32 " + p + "sso1, 32");
            emit_raw4(ind, p + "ssr1", smp_buf, p + "sso1b");
            emit_raw4(ind, p + "ssr2", smp_buf, p + "sso2b");
            out.push_back(ind + p + "sflt = extractvalue %dx.types.ResRet.i32 " + p + "ssr1, 0");
            out.push_back(ind + p + "spkd = extractvalue %dx.types.ResRet.i32 " + p + "ssr1, 1");
            out.push_back(ind + p + "sbias_b = extractvalue %dx.types.ResRet.i32 " + p + "ssr1, 2");
            out.push_back(ind + p + "smin_b = extractvalue %dx.types.ResRet.i32 " + p + "ssr1, 3");
            out.push_back(ind + p + "smax_b = extractvalue %dx.types.ResRet.i32 " + p + "ssr2, 0");
            out.push_back(ind + p + "sbias = bitcast i32 " + p + "sbias_b to float");
            out.push_back(ind + p + "smin = bitcast i32 " + p + "smin_b to float");
            out.push_back(ind + p + "smax = bitcast i32 " + p + "smax_b to float");

            out.push_back(ind + p + "au = and i32 " + p + "spkd, 15");
            out.push_back(ind + p + "av0 = lshr i32 " + p + "spkd, 4");
            out.push_back(ind + p + "av = and i32 " + p + "av0, 15");
            out.push_back(ind + p + "an0 = lshr i32 " + p + "spkd, 16");
            out.push_back(ind + p + "an1 = and i32 " + p + "an0, 255");
            out.push_back(ind + p + "an_z = icmp eq i32 " + p + "an1, 0");
            out.push_back(ind + p + "an_i = select i1 " + p + "an_z, i32 1, i32 " + p + "an1");
            out.push_back(ind + p + "an_f = uitofp i32 " + p + "an_i to float");

            out.push_back(ind + p + "fb_an = and i32 " + p + "sflt, 64");
            out.push_back(ind + p + "is_an = icmp ne i32 " + p + "fb_an, 0");
            out.push_back(ind + p + "fb_min = and i32 " + p + "sflt, 16");
            out.push_back(ind + p + "min_lin = icmp ne i32 " + p + "fb_min, 0");
            out.push_back(ind + p + "fb_mag = and i32 " + p + "sflt, 4");
            out.push_back(ind + p + "mag_lin = icmp ne i32 " + p + "fb_mag, 0");
            out.push_back(ind + p + "fb_mip = and i32 " + p + "sflt, 1");
            out.push_back(ind + p + "mip_lin = icmp ne i32 " + p + "fb_mip, 0");

            std::string raw_lod = lod_arg;
            std::string taps_i = "1";
            std::string line_x = "0.000000e+00";
            std::string line_y = "0.000000e+00";

            if (!is_level) {
              used_unary_f = true;
              used_binary_f = true;
              out.push_back(ind + p + "vmw0 = lshr i32 " + p + "pw, " + p + "vfm");
              out.push_back(ind + p + "vmw_z = icmp eq i32 " + p + "vmw0, 0");
              out.push_back(ind + p + "vmw = select i1 " + p + "vmw_z, i32 1, i32 " + p + "vmw0");
              out.push_back(ind + p + "vmh0 = lshr i32 " + p + "ph, " + p + "vfm");
              out.push_back(ind + p + "vmh_z = icmp eq i32 " + p + "vmh0, 0");
              out.push_back(ind + p + "vmh = select i1 " + p + "vmh_z, i32 1, i32 " + p + "vmh0");
              out.push_back(ind + p + "vmwf = uitofp i32 " + p + "vmw to float");
              out.push_back(ind + p + "vmhf = uitofp i32 " + p + "vmh to float");
              out.push_back(ind + p + "tdx0 = fmul float " + dxu + ", " + p + "vmwf");
              out.push_back(ind + p + "tdx1 = fmul float " + dxv + ", " + p + "vmhf");
              out.push_back(ind + p + "tdy0 = fmul float " + dyu + ", " + p + "vmwf");
              out.push_back(ind + p + "tdy1 = fmul float " + dyv + ", " + p + "vmhf");
              out.push_back(ind + p + "x2a = fmul float " + p + "tdx0, " + p + "tdx0");
              out.push_back(ind + p + "x2b = fmul float " + p + "tdx1, " + p + "tdx1");
              out.push_back(ind + p + "x2 = fadd float " + p + "x2a, " + p + "x2b");
              out.push_back(ind + p + "y2a = fmul float " + p + "tdy0, " + p + "tdy0");
              out.push_back(ind + p + "y2b = fmul float " + p + "tdy1, " + p + "tdy1");
              out.push_back(ind + p + "y2 = fadd float " + p + "y2a, " + p + "y2b");
              out.push_back(ind + p + "d0 = fmul float " + p + "tdx0, " + p + "tdy1");
              out.push_back(ind + p + "d1 = fmul float " + p + "tdx1, " + p + "tdy0");
              out.push_back(ind + p + "d2 = fsub float " + p + "d0, " + p + "d1");
              out.push_back(ind + p + "det = call float @dx.op.unary.f32(i32 6, float " + p + "d2)");
              out.push_back(ind + p + "majx = fcmp ogt float " + p + "x2, " + p + "y2");
              out.push_back(ind + p + "maj2 = select i1 " + p + "majx, float " + p + "x2, float " + p + "y2");
              out.push_back(ind + p + "maj = call float @dx.op.unary.f32(i32 24, float " + p + "maj2)");
              out.push_back(ind + p + "maxr = select i1 " + p + "is_an, float " + p + "an_f, float 1.000000e+00");
              out.push_back(ind + p + "detp = fcmp ogt float " + p + "det, 0.000000e+00");
              out.push_back(ind + p + "detd = select i1 " + p + "detp, float " + p + "det, float 1.000000e+00");
              out.push_back(ind + p + "rat0 = fdiv float " + p + "maj2, " + p + "detd");
              out.push_back(ind + p + "rat1 = select i1 " + p + "detp, float " + p + "rat0, float " + p + "maxr");
              out.push_back(ind + p + "rcmp = fcmp ogt float " + p + "rat1, " + p + "maxr");
              out.push_back(ind + p + "rat2 = select i1 " + p + "rcmp, float " + p + "maxr, float " + p + "rat1");
              out.push_back(ind + p + "majp = fcmp ogt float " + p + "maj, 0.000000e+00");
              out.push_back(ind + p + "majd = select i1 " + p + "majp, float " + p + "maj, float 1.000000e+00");
              out.push_back(ind + p + "min_a = fdiv float " + p + "maj, " + p + "rat2");
              out.push_back(ind + p + "min_b0 = fdiv float " + p + "det, " + p + "majd");
              out.push_back(ind + p + "min_b = select i1 " + p + "majp, float " + p + "min_b0, float 0.000000e+00");
              out.push_back(ind + p + "minor = select i1 " + p + "rcmp, float " + p + "min_a, float " + p + "min_b");
              out.push_back(ind + p + "mlt1 = fcmp olt float " + p + "minor, 1.000000e+00");
              out.push_back(ind + p + "rm = fmul float " + p + "rat2, " + p + "minor");
              out.push_back(ind + p + "rm1 = call float @dx.op.binary.f32(i32 35, float 1.000000e+00, float " + p + "rm)");
              out.push_back(ind + p + "ratio = select i1 " + p + "mlt1, float " + p + "rm1, float " + p + "rat2");
              out.push_back(ind + p + "minp = fcmp ogt float " + p + "minor, 0.000000e+00");
              out.push_back(ind + p + "mins = select i1 " + p + "minp, float " + p + "minor, float 1.000000e+00");
              out.push_back(ind + p + "lg0 = call float @dx.op.unary.f32(i32 23, float " + p + "mins)");
              out.push_back(ind + p + "lg1 = select i1 " + p + "minp, float " + p + "lg0, float -1.000000e+02");
              std::string cur_lod = p + "lg1";
              if (is_bias) {
                out.push_back(ind + p + "lgb = fadd float " + cur_lod + ", " + lod_arg);
                cur_lod = p + "lgb";
              }
              if (is_implicit || is_bias) {
                out.push_back(ind + p + "lgsb = fadd float " + cur_lod + ", " + p + "sbias");
                cur_lod = p + "lgsb";
              }
              raw_lod = cur_lod;
              out.push_back(ind + p + "tc = call float @dx.op.unary.f32(i32 28, float " + p + "ratio)");
              out.push_back(ind + p + "ti0 = fptosi float " + p + "tc to i32");
              out.push_back(ind + p + "ti1 = icmp slt i32 " + p + "ti0, 1");
              out.push_back(ind + p + "ti2 = select i1 " + p + "ti1, i32 1, i32 " + p + "ti0");
              out.push_back(ind + p + "ti3 = icmp sgt i32 " + p + "ti2, 16");
              out.push_back(ind + p + "taps = select i1 " + p + "ti3, i32 16, i32 " + p + "ti2");
              out.push_back(ind + p + "lx_t = select i1 " + p + "majx, float " + p + "tdx0, float " + p + "tdy0");
              out.push_back(ind + p + "ly_t = select i1 " + p + "majx, float " + p + "tdx1, float " + p + "tdy1");
              out.push_back(ind + p + "lx = fdiv float " + p + "lx_t, " + p + "vmwf");
              out.push_back(ind + p + "ly = fdiv float " + p + "ly_t, " + p + "vmhf");
              taps_i = p + "taps";
              line_x = p + "lx";
              line_y = p + "ly";
            }

            used_unary_f = true;
            used_binary_f = true;
            out.push_back(ind + p + "vfmf = uitofp i32 " + p + "vfm to float");
            out.push_back(ind + p + "least0 = call float @dx.op.binary.f32(i32 35, float " + p + "smin, float " + p + "vml)");
            std::string least = p + "least0";
            if (clamp_arg != "undef") {
              out.push_back(ind + p + "least1 = call float @dx.op.binary.f32(i32 35, float " + least + ", float " + clamp_arg + ")");
              least = p + "least1";
            }
            out.push_back(ind + p + "clod0 = call float @dx.op.binary.f32(i32 35, float " + raw_lod + ", float " + least + ")");
            out.push_back(ind + p + "clod = call float @dx.op.binary.f32(i32 36, float " + p + "clod0, float " + p + "smax)");
            out.push_back(ind + p + "lod_f = select i1 " + p + "is_used, float " + p + "clod, float " + raw_lod);
            out.push_back(ind + p + "le0 = fcmp ole float " + p + "lod_f, 0.000000e+00");
            out.push_back(ind + p + "lin0 = select i1 " + p + "le0, i1 " + p + "mag_lin, i1 " + p + "min_lin");
            out.push_back(ind + p + "linear = or i1 " + p + "is_an, " + p + "lin0");

            out.push_back(ind + p + "pm1 = sub i32 " + p + "pmips, 1");
            out.push_back(ind + p + "pm1f = uitofp i32 " + p + "pm1 to float");
            out.push_back(ind + p + "vn1 = sub i32 " + p + "vnm, 1");
            out.push_back(ind + p + "vn1f = uitofp i32 " + p + "vn1 to float");
            out.push_back(ind + p + "id0 = fadd float " + raw_lod + ", " + p + "vfmf");
            out.push_back(ind + p + "id1 = call float @dx.op.binary.f32(i32 35, float " + p + "id0, float 0.000000e+00)");
            out.push_back(ind + p + "lod_id = call float @dx.op.binary.f32(i32 36, float " + p + "id1, float " + p + "pm1f)");
            out.push_back(ind + p + "us0 = call float @dx.op.binary.f32(i32 35, float " + p + "clod, float 0.000000e+00)");
            out.push_back(ind + p + "us1 = call float @dx.op.binary.f32(i32 36, float " + p + "us0, float " + p + "vn1f)");
            out.push_back(ind + p + "lod_us = fadd float " + p + "us1, " + p + "vfmf");
            out.push_back(ind + p + "lod_r = select i1 " + p + "is_used, float " + p + "lod_us, float " + p + "lod_id");

            out.push_back(ind + p + "slp5 = fadd float " + c2 + ", 5.000000e-01");
            out.push_back(ind + p + "slfl = call float @dx.op.unary.f32(i32 27, float " + p + "slp5)");
            out.push_back(ind + p + "sli0 = fptosi float " + p + "slfl to i32");
            out.push_back(ind + p + "sli_n = icmp slt i32 " + p + "sli0, 0");
            out.push_back(ind + p + "sli1 = select i1 " + p + "sli_n, i32 0, i32 " + p + "sli0");
            out.push_back(ind + p + "vns1 = sub i32 " + p + "vns, 1");
            out.push_back(ind + p + "sli_hi = icmp sgt i32 " + p + "sli1, " + p + "vns1");
            out.push_back(ind + p + "sli2 = select i1 " + p + "sli_hi, i32 " + p + "vns1, i32 " + p + "sli1");
            out.push_back(ind + p + "slice = add i32 " + p + "sli2, " + p + "vfs");
            out.push_back(ind + p + "sl_base = mul i32 " + p + "slice, " + p + "swords");

            out.push_back(ind + p + "nadd = select i1 " + p + "mip_lin, float 0.000000e+00, float 5.000000e-01");
            out.push_back(ind + p + "near = fadd float " + p + "lod_r, " + p + "nadd");
            out.push_back(ind + p + "l0f = call float @dx.op.unary.f32(i32 27, float " + p + "near)");
            out.push_back(ind + p + "l1f = call float @dx.op.unary.f32(i32 28, float " + p + "lod_r)");
            out.push_back(ind + p + "lv0a = fptosi float " + p + "l0f to i32");
            out.push_back(ind + p + "lv1a = fptosi float " + p + "l1f to i32");
            out.push_back(ind + p + "lv0b = icmp sgt i32 " + p + "lv0a, " + p + "pm1");
            out.push_back(ind + p + "lv0 = select i1 " + p + "lv0b, i32 " + p + "pm1, i32 " + p + "lv0a");
            out.push_back(ind + p + "lv1b = icmp sgt i32 " + p + "lv1a, " + p + "pm1");
            out.push_back(ind + p + "lv1 = select i1 " + p + "lv1b, i32 " + p + "pm1, i32 " + p + "lv1a");

            out.push_back(ind + p + "nlv = select i1 " + p + "mip_lin, i32 2, i32 1");
            out.push_back(ind + p + "ncrn = select i1 " + p + "linear, i32 4, i32 1");
            out.push_back(ind + p + "ptap = mul i32 " + p + "nlv, " + p + "ncrn");
            out.push_back(ind + p + "ntot = mul i32 " + taps_i + ", " + p + "ptap");
            out.push_back(ind + p + "tapsf = uitofp i32 " + taps_i + " to float");
            out.push_back(ind + p + "half_lin = select i1 " + p + "linear, float 5.000000e-01, float 0.000000e+00");
            out.push_back(ind + "br label %" + L + "loop");

            out.push_back(L + "loop:");
            out.push_back(ind + p + "it = phi i32 [ 0, %" + L + "go ], [ " + p + "it_n, %" + L + "cont ]");
            out.push_back(ind + p + "tap = udiv i32 " + p + "it, " + p + "ptap");
            out.push_back(ind + p + "rem = urem i32 " + p + "it, " + p + "ptap");
            out.push_back(ind + p + "li = udiv i32 " + p + "rem, " + p + "ncrn");
            out.push_back(ind + p + "ci = urem i32 " + p + "rem, " + p + "ncrn");
            out.push_back(ind + p + "isl0 = icmp eq i32 " + p + "li, 0");
            out.push_back(ind + p + "lvl = select i1 " + p + "isl0, i32 " + p + "lv0, i32 " + p + "lv1");

            out.push_back(ind + p + "tapf = uitofp i32 " + p + "tap to float");
            out.push_back(ind + p + "tap5 = fadd float " + p + "tapf, 5.000000e-01");
            out.push_back(ind + p + "alg0 = fdiv float " + p + "tap5, " + p + "tapsf");
            out.push_back(ind + p + "alg = fsub float " + p + "alg0, 5.000000e-01");
            out.push_back(ind + p + "du = fmul float " + p + "alg, " + line_x);
            out.push_back(ind + p + "dv = fmul float " + p + "alg, " + line_y);
            out.push_back(ind + p + "atu0 = fadd float " + cu + ", " + p + "du");
            out.push_back(ind + p + "atv0 = fadd float " + cv + ", " + p + "dv");

            std::string redu = emit_reduce(ind, p + "ru_", p + "atu0", p + "au");
            std::string redv = emit_reduce(ind, p + "rv_", p + "atv0", p + "av");

            out.push_back(ind + p + "szx0 = lshr i32 " + p + "pw, " + p + "lvl");
            out.push_back(ind + p + "szx_z = icmp eq i32 " + p + "szx0, 0");
            out.push_back(ind + p + "szx = select i1 " + p + "szx_z, i32 1, i32 " + p + "szx0");
            out.push_back(ind + p + "szy0 = lshr i32 " + p + "ph, " + p + "lvl");
            out.push_back(ind + p + "szy_z = icmp eq i32 " + p + "szy0, 0");
            out.push_back(ind + p + "szy = select i1 " + p + "szy_z, i32 1, i32 " + p + "szy0");
            out.push_back(ind + p + "szxf = uitofp i32 " + p + "szx to float");
            out.push_back(ind + p + "szyf = uitofp i32 " + p + "szy to float");

            out.push_back(ind + p + "tx0 = fmul float " + redu + ", " + p + "szxf");
            out.push_back(ind + p + "tx1 = fsub float " + p + "tx0, " + p + "half_lin");
            out.push_back(ind + p + "tx2 = call float @dx.op.unary.f32(i32 27, float " + p + "tx1)");
            out.push_back(ind + p + "tx3 = fptosi float " + p + "tx2 to i32");
            out.push_back(ind + p + "cx = and i32 " + p + "ci, 1");
            out.push_back(ind + p + "tx = add i32 " + p + "tx3, " + p + "cx");

            out.push_back(ind + p + "ty0 = fmul float " + redv + ", " + p + "szyf");
            out.push_back(ind + p + "ty1 = fsub float " + p + "ty0, " + p + "half_lin");
            out.push_back(ind + p + "ty2 = call float @dx.op.unary.f32(i32 27, float " + p + "ty1)");
            out.push_back(ind + p + "ty3 = fptosi float " + p + "ty2 to i32");
            out.push_back(ind + p + "cy = lshr i32 " + p + "ci, 1");
            out.push_back(ind + p + "ty = add i32 " + p + "ty3, " + p + "cy");

            std::string oobx, ooby;
            std::string ax = emit_addr(ind, p + "ax_", p + "tx", p + "szx", p + "au", oobx);
            std::string ay = emit_addr(ind, p + "ay_", p + "ty", p + "szy", p + "av", ooby);
            out.push_back(ind + p + "oob = or i1 " + oobx + ", " + ooby);
            out.push_back(ind + "br i1 " + p + "oob, label %" + L + "cont, label %" + L + "moff");

            out.push_back(L + "moff:");
            out.push_back(ind + p + "mi = phi i32 [ 0, %" + L + "loop ], [ " + p + "mi_n, %" + L + "moff_step ]");
            out.push_back(ind + p + "mo = phi i32 [ 0, %" + L + "loop ], [ " + p + "mo_n, %" + L + "moff_step ]");
            out.push_back(ind + p + "mlt = icmp ult i32 " + p + "mi, " + p + "lvl");
            out.push_back(ind + "br i1 " + p + "mlt, label %" + L + "moff_step, label %" + L + "wr");

            out.push_back(L + "moff_step:");
            out.push_back(ind + p + "mx0 = lshr i32 " + p + "gx, " + p + "mi");
            out.push_back(ind + p + "mxz = icmp eq i32 " + p + "mx0, 0");
            out.push_back(ind + p + "mx = select i1 " + p + "mxz, i32 1, i32 " + p + "mx0");
            out.push_back(ind + p + "my0 = lshr i32 " + p + "gy, " + p + "mi");
            out.push_back(ind + p + "myz = icmp eq i32 " + p + "my0, 0");
            out.push_back(ind + p + "my = select i1 " + p + "myz, i32 1, i32 " + p + "my0");
            out.push_back(ind + p + "mxy = mul i32 " + p + "mx, " + p + "my");
            out.push_back(ind + p + "mo_n = add i32 " + p + "mo, " + p + "mxy");
            out.push_back(ind + p + "mi_n = add i32 " + p + "mi, 1");
            out.push_back(ind + "br label %" + L + "moff");

            out.push_back(L + "wr:");
            out.push_back(ind + p + "rgx0 = lshr i32 " + p + "gx, " + p + "lvl");
            out.push_back(ind + p + "rgxz = icmp eq i32 " + p + "rgx0, 0");
            out.push_back(ind + p + "rgx = select i1 " + p + "rgxz, i32 1, i32 " + p + "rgx0");
            out.push_back(ind + p + "rgy0 = lshr i32 " + p + "gy, " + p + "lvl");
            out.push_back(ind + p + "rgyz = icmp eq i32 " + p + "rgy0, 0");
            out.push_back(ind + p + "rgy = select i1 " + p + "rgyz, i32 1, i32 " + p + "rgy0");
            out.push_back(ind + p + "rgxf = uitofp i32 " + p + "rgx to float");
            out.push_back(ind + p + "rgyf = uitofp i32 " + p + "rgy to float");

            out.push_back(ind + p + "axf = sitofp i32 " + ax + " to float");
            out.push_back(ind + p + "ax5 = fadd float " + p + "axf, 5.000000e-01");
            out.push_back(ind + p + "axn = fdiv float " + p + "ax5, " + p + "szxf");
            out.push_back(ind + p + "axr = fmul float " + p + "axn, " + p + "rgxf");
            out.push_back(ind + p + "rx0 = fptoui float " + p + "axr to i32");
            out.push_back(ind + p + "rgx1 = sub i32 " + p + "rgx, 1");
            out.push_back(ind + p + "rxhi = icmp uge i32 " + p + "rx0, " + p + "rgx");
            out.push_back(ind + p + "rx = select i1 " + p + "rxhi, i32 " + p + "rgx1, i32 " + p + "rx0");

            out.push_back(ind + p + "ayf = sitofp i32 " + ay + " to float");
            out.push_back(ind + p + "ay5 = fadd float " + p + "ayf, 5.000000e-01");
            out.push_back(ind + p + "ayn = fdiv float " + p + "ay5, " + p + "szyf");
            out.push_back(ind + p + "ayr = fmul float " + p + "ayn, " + p + "rgyf");
            out.push_back(ind + p + "ry0 = fptoui float " + p + "ayr to i32");
            out.push_back(ind + p + "rgy1 = sub i32 " + p + "rgy, 1");
            out.push_back(ind + p + "ryhi = icmp uge i32 " + p + "ry0, " + p + "rgy");
            out.push_back(ind + p + "ry = select i1 " + p + "ryhi, i32 " + p + "rgy1, i32 " + p + "ry0");

            out.push_back(ind + p + "row = mul i32 " + p + "ry, " + p + "rgx");
            out.push_back(ind + p + "bi0 = add i32 " + p + "mo, " + p + "row");
            out.push_back(ind + p + "bidx = add i32 " + p + "bi0, " + p + "rx");
            out.push_back(ind + p + "wi0 = lshr i32 " + p + "bidx, 5");
            out.push_back(ind + p + "wi = add i32 " + p + "sl_base, " + p + "wi0");
            out.push_back(ind + p + "boff = shl i32 " + p + "wi, 2");
            out.push_back(ind + p + "bsh = and i32 " + p + "bidx, 31");
            out.push_back(ind + p + "bmsk = shl i32 1, " + p + "bsh");
            out.push_back(ind + p + "aold = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle " + fbh +
                          ", i32 2, i32 " + p + "boff, i32 undef, i32 undef, i32 " + p + "bmsk)");
            out.push_back(ind + "br label %" + L + "cont");

            out.push_back(L + "cont:");
            out.push_back(ind + p + "it_n = add i32 " + p + "it, 1");
            out.push_back(ind + p + "more = icmp ult i32 " + p + "it_n, " + p + "ntot");
            out.push_back(ind + "br i1 " + p + "more, label %" + L + "loop, label %" + L + "done");

            out.push_back(L + "done:");
            block_tail[orig_bb] = L + "done";
            continue;
          }
        }
      }
    }
    out.push_back(l);
  }

  if (!count) return 0;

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
  std::string text = join_fb_lines(out);

  if (added_res_root && !new_res_ref.empty()) {
    size_t ep = text.find("!dx.entryPoints");
    if (ep != std::string::npos) text.insert(ep, "!dx.resources = !{" + new_res_ref + "}\n");
  }

  auto add_type = [&](const std::string &decl, const std::string &tok) {
    if (text.find(tok + " = type") != std::string::npos) return;
    size_t at = text.find("target triple");
    if (at != std::string::npos) {
      size_t nl = text.find('\n', at);
      if (nl != std::string::npos) text.insert(nl + 1, decl + "\n");
    }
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
  const std::string a_rw = "#" + std::to_string(max_attr + 3);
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
  if (text.find("declare i32 @dx.op.atomicBinOp.i32(") == std::string::npos)
    decls += "declare i32 @dx.op.atomicBinOp.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32) " + a_rw + "\n";
  if (used_unary_f && text.find("declare float @dx.op.unary.f32(") == std::string::npos)
    decls += "declare float @dx.op.unary.f32(i32, float) " + a_rn + "\n";
  if (used_binary_f && text.find("declare float @dx.op.binary.f32(") == std::string::npos)
    decls += "declare float @dx.op.binary.f32(i32, float, float) " + a_rn + "\n";
  if (used_cov && text.find("declare i32 @dx.op.coverage(") == std::string::npos)
    decls += "declare i32 @dx.op.coverage(i32) " + a_rn + "\n";
  if (!decls.empty()) {
    decls += "attributes " + a_ro + " = { nounwind readonly }\n";
    decls += "attributes " + a_rn + " = { nounwind readnone }\n";
    decls += "attributes " + a_rw + " = { nounwind }\n";
    size_t at = text.find("\nattributes ");
    if (at == std::string::npos) at = text.find("\n!");
    if (at != std::string::npos) text.insert(at + 1, decls);
  }
  ir.swap(text);
  return count;
}

}

bool dxil_may_use_feedback(const void *code, size_t size) {
  if (!code || size < 64) return false;
  return bc_has_tok_fb(static_cast<const uint8_t *>(code), size, "writeSamplerFeedback");
}

bool dxil_patch_feedback(const void *code, size_t size, const SidecarPatchInput &in, std::vector<uint8_t> *out,
                         int *replaced, std::string &err) {
  if (replaced) *replaced = 0;
  if (!dxil_may_use_feedback(code, size)) return true;
  g_fb_in = &in;
  std::vector<uint8_t> tmp;
  int rep = 0;
  bool ok = dxil_transform_ir(code, size, &tmp, &rep, err, rewrite_feedback_ir, "D3D12MTL_DUMP_FB_SC_IR");
  g_fb_in = nullptr;
  if (!ok) return false;
  if (rep > 0 && out) out->swap(tmp);
  if (replaced) *replaced = rep;
  return true;
}

}
