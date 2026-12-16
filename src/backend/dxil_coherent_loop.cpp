#include "dxil_coherent_loop.hpp"
#include "../../include/d3d12mtl_sidecar.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <queue>
#include <regex>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);

namespace {

int enc6_cl(char c) {
  if (c >= 'a' && c <= 'z') return c - 'a';
  if (c >= 'A' && c <= 'Z') return 26 + (c - 'A');
  if (c >= '0' && c <= '9') return 52 + (c - '0');
  if (c == '.') return 62;
  if (c == '_') return 63;
  return -1;
}

bool bc_has_tok_cl(const uint8_t *buf, size_t len, const char *needle) {
  const size_t nlen = std::strlen(needle);
  if (!nlen || nlen > 30 || len < nlen) return false;
  for (size_t i = 0; i + nlen <= len; i++) {
    if (buf[i] == (uint8_t)needle[0] && std::memcmp(buf + i, needle, nlen) == 0) return true;
  }
  uint8_t codes[32];
  for (size_t i = 0; i < nlen; i++) {
    int v = enc6_cl(needle[i]);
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

std::vector<std::string> split_cl_lines(const std::string &s) {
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

std::string join_cl_lines(const std::vector<std::string> &v) {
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

std::string trim_cl(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_cl_md(const std::string &body) {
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
      elems.push_back(trim_cl(body.substr(start, i - start)));
      start = i + 1;
    }
  }
  if (start <= body.size()) {
    std::string tail = trim_cl(body.substr(start));
    if (!tail.empty()) elems.push_back(std::move(tail));
  }
  return elems;
}

int parse_cl_md_ref(const std::string &tok) {
  if (tok.size() < 2 || tok[0] != '!') return -1;
  for (size_t i = 1; i < tok.size(); i++)
    if (!std::isdigit((unsigned char)tok[i])) return -1;
  return std::atoi(tok.c_str() + 1);
}

int parse_cl_int(const std::string &tok, int def = 0) {
  size_t sp = tok.find(' ');
  if (sp == std::string::npos) return def;
  return std::atoi(tok.c_str() + sp + 1);
}

struct GcRange {
  uint32_t space;
  uint32_t reg;
  uint32_t count;
};

thread_local bool g_cl_has_loop = false;
thread_local bool g_cl_needs_sidecar = false;

int rewrite_coherent_loop_ir(std::string &ir, std::string &) {
  g_cl_has_loop = false;
  g_cl_needs_sidecar = false;

  std::vector<std::string> lines = split_cl_lines(ir);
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
    auto f = split_cl_md(md_body[sm_id]);
    if (f.size() >= 3) {
      if (f[0].find("\"cs\"") == std::string::npos) return 0;
      sm_maj = (uint32_t)parse_cl_int(f[1], 6);
      sm_min = (uint32_t)parse_cl_int(f[2], 0);
    }
  }
  const bool is_sm66 = (sm_maj > 6u) || (sm_maj == 6u && sm_min >= 6u);

  if (res_root_id < 0 || !md_body.count(res_root_id)) return 0;
  auto rf = split_cl_md(md_body[res_root_id]);
  if (rf.size() < 4) return 0;
  int uav_list_id = parse_cl_md_ref(rf[1]);
  int cb_list_id = parse_cl_md_ref(rf[2]);
  if (uav_list_id < 0 || !md_body.count(uav_list_id)) return 0;

  std::unordered_set<uint32_t> gc_rids;
  std::vector<GcRange> gc_ranges;
  for (const auto &tok : split_cl_md(md_body[uav_list_id])) {
    int nid = parse_cl_md_ref(tok);
    if (nid < 0 || !md_body.count(nid)) continue;
    auto uf = split_cl_md(md_body[nid]);
    if (uf.size() >= 8 && uf[7] == "i1 true") {
      uint32_t rid = (uint32_t)parse_cl_int(uf[0], 0);
      uint32_t sp = (uint32_t)parse_cl_int(uf[3], 0);
      uint32_t reg = (uint32_t)parse_cl_int(uf[4], 0);
      uint32_t cnt = (uint32_t)parse_cl_int(uf[5], 1);
      gc_rids.insert(rid);
      gc_ranges.push_back({sp, reg, cnt});
    }
  }
  if (gc_rids.empty()) return 0;

  uint32_t tg_x = 1, tg_y = 1, tg_z = 1;
  if (ep_root_id >= 0 && md_body.count(ep_root_id)) {
    auto epf = split_cl_md(md_body[ep_root_id]);
    if (epf.size() >= 5) {
      int props_id = parse_cl_md_ref(epf[4]);
      if (props_id >= 0 && md_body.count(props_id)) {
        auto pf = split_cl_md(md_body[props_id]);
        for (size_t i = 0; i + 1 < pf.size(); i += 2) {
          if (parse_cl_int(pf[i], -1) == 4) {
            int nid = parse_cl_md_ref(pf[i + 1]);
            if (nid >= 0 && md_body.count(nid)) {
              auto nf = split_cl_md(md_body[nid]);
              if (nf.size() >= 3) {
                tg_x = (uint32_t)std::max(1, parse_cl_int(nf[0], 1));
                tg_y = (uint32_t)std::max(1, parse_cl_int(nf[1], 1));
                tg_z = (uint32_t)std::max(1, parse_cl_int(nf[2], 1));
              }
            }
          }
        }
      }
    }
  }

  static const std::regex bb_lbl_re(R"(^([A-Za-z0-9_.$"-]+):\s*(;.*)?$)");
  static const std::regex bb_cmt_re(R"(^;\s*<label>:(\d+).*)");
  static const std::regex lbl_ref_re(R"(label\s+%([A-Za-z0-9_.$"-]+))");
  static const std::regex create_h_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*call\s+%dx\.types\.Handle\s+@dx\.op\.createHandle\(i32\s+57,\s*i8\s+1,\s*i32\s+(\d+),)");
  static const std::regex create_hb_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*call\s+%dx\.types\.Handle\s+@dx\.op\.createHandleFromBinding\(i32\s+217,\s*%dx\.types\.ResBind\s*\{\s*i32\s+(\d+),\s*i32\s+(-?\d+),\s*i32\s+(\d+),\s*i8\s+1\s*\})");
  static const std::regex annotate_h_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*call\s+%dx\.types\.Handle\s+@dx\.op\.annotateHandle\(i32\s+216,\s*%dx\.types\.Handle\s+(%[\w.$-]+),)");
  static const std::regex handle_op_re(
      R"(@dx\.op\.(bufferLoad|rawBufferLoad|textureLoad|atomicBinOp|atomicCompareExchange)\.[a-z0-9]+\([^)]*%dx\.types\.Handle\s+(%[\w.$-]+))");

  std::unordered_map<std::string, int> bb_id;
  std::vector<std::vector<int>> adj;
  auto get_bb = [&](const std::string &name) -> int {
    auto it = bb_id.find(name);
    if (it != bb_id.end()) return it->second;
    int id = (int)adj.size();
    bb_id[name] = id;
    adj.emplace_back();
    return id;
  };

  struct FuncInst {
    size_t line_idx;
    int bb;
  };
  std::vector<FuncInst> finsts;
  bool in_fn = false;
  int cur_bb = -1;
  bool seen_first_fn = false;
  for (size_t i = 0; i < lines.size(); i++) {
    const std::string &l = lines[i];
    if (!in_fn && !seen_first_fn && l.rfind("define ", 0) == 0 && l.find('{') != std::string::npos) {
      in_fn = true;
      seen_first_fn = true;
      cur_bb = get_bb("0");
      continue;
    }
    if (in_fn && l == "}") {
      in_fn = false;
      continue;
    }
    if (!in_fn) continue;
    std::smatch bm;
    if (std::regex_match(l, bm, bb_lbl_re)) {
      cur_bb = get_bb(bm[1]);
      continue;
    }
    if (l.rfind("; <label>:", 0) == 0 && std::regex_match(l, bm, bb_cmt_re)) {
      cur_bb = get_bb(bm[1]);
      continue;
    }
    finsts.push_back({i, cur_bb});
    if (l.find("label %") != std::string::npos) {
      for (auto it = std::sregex_iterator(l.begin(), l.end(), lbl_ref_re); it != std::sregex_iterator(); ++it) {
        int dst = get_bb((*it)[1]);
        adj[cur_bb].push_back(dst);
      }
    }
  }

  const int nbb = (int)adj.size();
  std::vector<bool> in_loop(nbb, false);
  for (int b = 0; b < nbb; b++) {
    std::vector<bool> vis(nbb, false);
    std::queue<int> q;
    for (int nx : adj[b]) {
      if (!vis[nx]) { vis[nx] = true; q.push(nx); }
    }
    while (!q.empty()) {
      int u = q.front();
      q.pop();
      if (u == b) { in_loop[b] = true; break; }
      for (int nx : adj[u]) {
        if (!vis[nx]) { vis[nx] = true; q.push(nx); }
      }
    }
  }

  std::unordered_set<std::string> gc_handles;
  for (int pass = 0; pass < 4; pass++) {
    size_t before = gc_handles.size();
    for (const auto &fi : finsts) {
      const std::string &l = lines[fi.line_idx];
      std::smatch m;
      if (l.find("@dx.op.createHandle(") != std::string::npos && std::regex_search(l, m, create_h_re)) {
        uint32_t rid = (uint32_t)std::stoul(m[2]);
        if (gc_rids.count(rid)) gc_handles.insert(m[1]);
      } else if (l.find("@dx.op.createHandleFromBinding(") != std::string::npos && std::regex_search(l, m, create_hb_re)) {
        uint32_t lo = (uint32_t)std::stoul(m[2]);
        int64_t hi_s = std::stoll(m[3]);
        uint32_t hi = hi_s < 0 ? UINT32_MAX : (uint32_t)hi_s;
        uint32_t sp = (uint32_t)std::stoul(m[4]);
        for (const auto &gr : gc_ranges) {
          uint32_t gr_hi = gr.count == 0 ? UINT32_MAX : (gr.reg + gr.count - 1u);
          if (gr.space == sp && !(hi < gr.reg || lo > gr_hi)) {
            gc_handles.insert(m[1]);
            break;
          }
        }
      } else if (l.find("@dx.op.annotateHandle(") != std::string::npos && std::regex_search(l, m, annotate_h_re)) {
        if (gc_handles.count(m[2])) gc_handles.insert(m[1]);
      } else if (l.find(" = phi %dx.types.Handle ") != std::string::npos || l.find(" = select ") != std::string::npos) {
        if (l.find("%dx.types.Handle") != std::string::npos) {
          size_t eq = l.find('=');
          if (eq != std::string::npos) {
            std::string lhs = trim_cl(l.substr(0, eq));
            std::string rhs = l.substr(eq + 1);
            for (const auto &gh : gc_handles) {
              if (rhs.find(gh) != std::string::npos) { gc_handles.insert(lhs); break; }
            }
          }
        }
      }
    }
    if (gc_handles.size() == before) break;
  }

  bool has_gc_loop = false;
  for (const auto &fi : finsts) {
    if (!in_loop[fi.bb]) continue;
    const std::string &l = lines[fi.line_idx];
    std::smatch m;
    if (l.find("@dx.op.") != std::string::npos && std::regex_search(l, m, handle_op_re)) {
      if (gc_handles.count(m[2])) {
        has_gc_loop = true;
        break;
      }
    }
  }
  if (!has_gc_loop) return 0;
  g_cl_has_loop = true;

  bool needs_id_offset = false;
  bool has_promotable_barrier = false;
  static const std::regex barrier_re(R"(^(\s*)call\s+void\s+@dx\.op\.barrier\(i32\s+80,\s*i32\s+(\d+)\)(.*)$)");
  static const std::regex gid_re(R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+i32\s+@dx\.op\.groupId\.i32\(i32\s+94,\s*i32\s+([012])\)(.*)$)");
  static const std::regex tid_re(R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+i32\s+@dx\.op\.threadId\.i32\(i32\s+93,\s*i32\s+([012])\)(.*)$)");
  for (const auto &fi : finsts) {
    const std::string &l = lines[fi.line_idx];
    std::smatch m;
    if (l.find("@dx.op.groupId.i32(") != std::string::npos || l.find("@dx.op.threadId.i32(") != std::string::npos)
      needs_id_offset = true;
    if (l.find("@dx.op.barrier(") != std::string::npos && std::regex_match(l, m, barrier_re)) {
      int mode = std::stoi(m[2]);
      if ((mode & 2) == 0 && (mode & 9) != 0) has_promotable_barrier = true;
    }
  }
  if (!needs_id_offset && !has_promotable_barrier) return 0;

  uint32_t cb_count = 0;
  int32_t ex_cb_rid = -1;
  if (cb_list_id >= 0 && md_body.count(cb_list_id)) {
    for (const auto &tok : split_cl_md(md_body[cb_list_id])) {
      int nid = parse_cl_md_ref(tok);
      if (nid >= 0 && md_body.count(nid)) {
        auto cf = split_cl_md(md_body[nid]);
        if (cf.size() >= 5) {
          uint32_t rid = (uint32_t)parse_cl_int(cf[0], 0);
          uint32_t sp = (uint32_t)parse_cl_int(cf[3], 0);
          uint32_t reg = (uint32_t)parse_cl_int(cf[4], 0);
          if (rid + 1 > cb_count) cb_count = rid + 1;
          if (sp == D3DMTL_SIDECAR_SPACE && reg == 0u) ex_cb_rid = (int32_t)rid;
        }
      }
    }
  }
  const std::string cb_ty = "%dx.types.d3dmtl_sc_cb";
  const bool use_as2 = ir.find("addrspace(2)* undef") != std::string::npos;
  const std::string cb_ptr = use_as2 ? " addrspace(2)* undef" : "* undef";
  uint32_t cb_rid = ex_cb_rid >= 0 ? (uint32_t)ex_cb_rid : cb_count;

  std::vector<std::string> new_md;
  int next_md = max_md + 1;
  if (needs_id_offset) {
    g_cl_needs_sidecar = true;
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
        rf[2] = "!" + std::to_string(nl);
        std::string rbody;
        for (size_t i = 0; i < rf.size(); i++) { if (i) rbody += ", "; rbody += rf[i]; }
        lines[md_line[res_root_id]] = "!" + std::to_string(res_root_id) + " = !{" + rbody + "}";
      }
    }
  }

  std::vector<std::string> out;
  out.reserve(lines.size() + 32);
  bool in_entry = false;
  bool done_first = false;
  bool emitted_prolog = false;
  int uid = 0;

  auto emit_prolog = [&](const std::string &ind) {
    if (emitted_prolog || !needs_id_offset) return;
    emitted_prolog = true;
    if (is_sm66) {
      out.push_back(ind + "%__cl_cb0 = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 " +
                    std::to_string(D3DMTL_SIDECAR_SPACE) + ", i8 2 }, i32 0, i1 false)");
      out.push_back(ind + "%__cl_cb = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %__cl_cb0, %dx.types.ResourceProperties { i32 13, i32 256 })");
    } else {
      out.push_back(ind + "%__cl_cb = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 " + std::to_string(cb_rid) + ", i32 0, i1 false)");
    }
    out.push_back(ind + "%__cl_cb10 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %__cl_cb, i32 10)");
    out.push_back(ind + "%__cl_cb11 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %__cl_cb, i32 11)");
    out.push_back(ind + "%__cl_bg0 = extractvalue %dx.types.CBufRet.i32 %__cl_cb10, 3");
    out.push_back(ind + "%__cl_bg1 = extractvalue %dx.types.CBufRet.i32 %__cl_cb11, 0");
    out.push_back(ind + "%__cl_bg2 = extractvalue %dx.types.CBufRet.i32 %__cl_cb11, 1");
    out.push_back(ind + "%__cl_bt0 = mul i32 %__cl_bg0, " + std::to_string(tg_x));
    out.push_back(ind + "%__cl_bt1 = mul i32 %__cl_bg1, " + std::to_string(tg_y));
    out.push_back(ind + "%__cl_bt2 = mul i32 %__cl_bg2, " + std::to_string(tg_z));
  };

  for (size_t i = 0; i < lines.size(); i++) {
    const std::string &l = lines[i];
    if (!in_entry && !done_first && l.rfind("define ", 0) == 0 && l.find('{') != std::string::npos) {
      in_entry = true;
      done_first = true;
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
      if (std::regex_match(l, bm, bb_lbl_re) || (l.rfind("; <label>:", 0) == 0 && std::regex_match(l, bm, bb_cmt_re))) {
        out.push_back(l);
        continue;
      }
      if (needs_id_offset && !emitted_prolog) {
        std::string tr = trim_cl(l);
        if (!tr.empty() && tr[0] != ';' && tr.find(" = alloca ") == std::string::npos && tr.find(" = phi ") == std::string::npos) {
          emit_prolog("  ");
        }
      }
      std::smatch m;
      if (l.find("@dx.op.barrier(") != std::string::npos && std::regex_match(l, m, barrier_re)) {
        int mode = std::stoi(m[2]);
        if ((mode & 2) == 0 && (mode & 9) != 0) {
          out.push_back(m[1].str() + "call void @dx.op.barrier(i32 80, i32 " + std::to_string(mode | 2) + ")");
          continue;
        }
      }
      if (needs_id_offset && l.find("@dx.op.groupId.i32(") != std::string::npos && std::regex_match(l, m, gid_re)) {
        int id = ++uid;
        std::string raw = "%__cl_g" + std::to_string(id);
        out.push_back(m[1].str() + raw + " = call i32 @dx.op.groupId.i32(i32 94, i32 " + m[3].str() + ")");
        out.push_back(m[1].str() + m[2].str() + " = add i32 " + raw + ", %__cl_bg" + m[3].str());
        continue;
      }
      if (needs_id_offset && l.find("@dx.op.threadId.i32(") != std::string::npos && std::regex_match(l, m, tid_re)) {
        int id = ++uid;
        std::string raw = "%__cl_t" + std::to_string(id);
        out.push_back(m[1].str() + raw + " = call i32 @dx.op.threadId.i32(i32 93, i32 " + m[3].str() + ")");
        out.push_back(m[1].str() + m[2].str() + " = add i32 " + raw + ", %__cl_bt" + m[3].str());
        continue;
      }
    }
    out.push_back(l);
  }

  for (const auto &m : new_md) out.push_back(m);
  std::string text = join_cl_lines(out);

  if (needs_id_offset) {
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
    add_type("%dx.types.CBufRet.i32 = type { i32, i32, i32, i32 }", "%dx.types.CBufRet.i32");
    add_type(cb_ty + " = type { [16 x <4 x i32>] }", cb_ty);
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
    if (!decls.empty()) {
      decls += "attributes " + a_ro + " = { nounwind readonly }\n";
      decls += "attributes " + a_rn + " = { nounwind readnone }\n";
      size_t at = text.find("\nattributes ");
      if (at == std::string::npos) at = text.find("\n!");
      if (at != std::string::npos) text.insert(at + 1, decls);
    }
  }
  ir.swap(text);
  return 1;
}

}

bool dxil_may_have_coherent_uav(const void *code, size_t size) {
  if (!code || size < 32) return false;
  const auto *b = static_cast<const uint8_t *>(code);
  if (std::memcmp(b, "DXBC", 4) == 0) {
    uint32_t parts = 0;
    std::memcpy(&parts, b + 28, 4);
    for (uint32_t i = 0; i < parts && 32 + (size_t)i * 4 + 4 <= size; i++) {
      uint32_t off = 0;
      std::memcpy(&off, b + 32 + i * 4, 4);
      if ((size_t)off + 8 > size) continue;
      if (std::memcmp(b + off, "SHEX", 4) == 0) {
        uint32_t csz = 0;
        std::memcpy(&csz, b + off + 4, 4);
        if ((size_t)off + 8 + csz > size || csz < 8) return false;
        const uint32_t *dw = reinterpret_cast<const uint32_t *>(b + off + 8);
        uint32_t ndw = csz / 4;
        uint32_t pos = 2;
        while (pos < ndw) {
          uint32_t tok = dw[pos];
          uint32_t op = tok & 0x7ffu;
          uint32_t len = (tok >> 24) & 0x7fu;
          if (len == 0) len = 1;
          if ((op == 0x9cu || op == 0x9eu || op == 0x9fu) && (tok & (1u << 16))) return true;
          pos += len;
        }
        return false;
      }
    }
  }
  return bc_has_tok_cl(b, size, "bufferLoad") || bc_has_tok_cl(b, size, "rawBufferLoad") ||
         bc_has_tok_cl(b, size, "textureLoad") || bc_has_tok_cl(b, size, "atomicBinOp") ||
         bc_has_tok_cl(b, size, "atomicCompareExchange");
}

bool dxil_patch_coherent_loop(const void *code, size_t size, std::vector<uint8_t> *out,
                              bool *out_has_gc_loop, bool *out_needs_sidecar,
                              bool *out_modified, std::string &err) {
  if (out_has_gc_loop) *out_has_gc_loop = false;
  if (out_needs_sidecar) *out_needs_sidecar = false;
  if (out_modified) *out_modified = false;
  std::vector<uint8_t> tmp;
  int rep = 0;
  bool ok = dxil_transform_ir(code, size, &tmp, &rep, err, rewrite_coherent_loop_ir, "D3D12MTL_DUMP_COHERENT_CS");
  if (!ok) return false;
  if (out_has_gc_loop) *out_has_gc_loop = g_cl_has_loop;
  if (out_needs_sidecar) *out_needs_sidecar = g_cl_needs_sidecar;
  if (rep > 0 && out) {
    out->swap(tmp);
    if (out_modified) *out_modified = true;
  }
  return true;
}

}
