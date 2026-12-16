#include "dxil_raster_line.hpp"
#include "../../include/d3d12mtl_sidecar.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);
bool dxil_assemble_ir(const std::string &ir, std::vector<uint8_t> *out, std::string &err);

namespace {

std::vector<std::string> split_rl_lines(const std::string &s) {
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

std::string join_rl_lines(const std::vector<std::string> &v) {
  size_t total = 0;
  for (const auto &l : v) total += l.size() + 1;
  std::string out;
  out.reserve(total);
  for (size_t i = 0; i < v.size(); i++) {
    out += v[i];
    if (i + 1 < v.size()) out.push_back('\n');
  }
  return out;
}

std::string trim_rl(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_rl_md(const std::string &body) {
  std::vector<std::string> fields;
  int depth = 0;
  bool in_str = false;
  size_t start = 0;
  for (size_t i = 0; i < body.size(); i++) {
    char c = body[i];
    if (c == '"' && (i == 0 || body[i - 1] != '\\')) in_str = !in_str;
    else if (!in_str) {
      if (c == '{' || c == '(' || c == '[') depth++;
      else if (c == '}' || c == ')' || c == ']') depth--;
      else if (c == ',' && depth == 0) {
        fields.push_back(trim_rl(body.substr(start, i - start)));
        start = i + 1;
      }
    }
  }
  if (start <= body.size()) fields.push_back(trim_rl(body.substr(start)));
  return fields;
}

std::string join_rl_md(const std::vector<std::string> &fields) {
  std::string r;
  for (size_t i = 0; i < fields.size(); i++) {
    if (i) r += ", ";
    r += fields[i];
  }
  return r;
}

int parse_rl_ref(const std::string &s) {
  size_t p = s.find('!');
  if (p == std::string::npos || p + 1 >= s.size() || s[p + 1] < '0' || s[p + 1] > '9') return -1;
  return std::atoi(s.c_str() + p + 1);
}

int parse_rl_int(const std::string &s, int def = 0) {
  size_t p = s.find_last_of(' ');
  const char *c = (p == std::string::npos) ? s.c_str() : s.c_str() + p + 1;
  if ((*c >= '0' && *c <= '9') || *c == '-') return std::atoi(c);
  return def;
}

std::string rl_f32(float f) {
  double d = (double)f;
  uint64_t bits = 0;
  std::memcpy(&bits, &d, 8);
  char buf[32];
  std::snprintf(buf, sizeof(buf), "0x%016llx", (unsigned long long)bits);
  return buf;
}

struct RlMd {
  std::map<int, std::string> body;
  std::map<int, size_t> line;
  int max_id = 0;
  int ep_id = -1;
  int sigs_id = -1;
  std::string entry_fn;
};

bool parse_rl_md(const std::vector<std::string> &lines, RlMd &m) {
  static const std::regex node_re(R"(^!(\d+)\s*=\s*!\{(.*)\}\s*$)");
  static const std::regex ep_re(R"(^!dx\.entryPoints\s*=\s*!\{!(\d+)\})");
  for (size_t i = 0; i < lines.size(); i++) {
    const auto &l = lines[i];
    std::smatch sm;
    if (l.rfind("!dx.entryPoints", 0) == 0 && std::regex_search(l, sm, ep_re)) {
      m.ep_id = std::atoi(sm[1].str().c_str());
    } else if (!l.empty() && l[0] == '!' && std::regex_match(l, sm, node_re)) {
      int id = std::atoi(sm[1].str().c_str());
      if (id > m.max_id) m.max_id = id;
      m.body[id] = sm[2].str();
      m.line[id] = i;
    }
  }
  if (m.ep_id < 0 || !m.body.count(m.ep_id)) return false;
  auto epf = split_rl_md(m.body[m.ep_id]);
  if (epf.size() < 5) return false;
  size_t at = epf[0].find('@');
  if (at != std::string::npos) {
    size_t end = epf[0].find_first_of(" \t,)", at + 1);
    m.entry_fn = epf[0].substr(at, end == std::string::npos ? std::string::npos : end - at);
  }
  m.sigs_id = parse_rl_ref(epf[2]);
  return !m.entry_fn.empty() && m.sigs_id >= 0 && m.body.count(m.sigs_id);
}

struct RlSigElem {
  int md_id = -1;
  int sig_id = -1;
  std::string name;
  int comp_type = 0;
  int sysval = 0;
  std::string sem_idx;
  int interp = 0;
  int rows = 1;
  int cols = 1;
  int start_row = -1;
  int start_col = -1;
  std::vector<std::string> fields;
};

std::vector<RlSigElem> parse_rl_sig(const RlMd &m, int list_id) {
  std::vector<RlSigElem> res;
  if (list_id < 0 || !m.body.count(list_id)) return res;
  for (const auto &tok : split_rl_md(m.body.at(list_id))) {
    int id = parse_rl_ref(tok);
    if (id < 0 || !m.body.count(id)) continue;
    auto f = split_rl_md(m.body.at(id));
    if (f.size() < 10) continue;
    RlSigElem e;
    e.md_id = id;
    e.sig_id = parse_rl_int(f[0], -1);
    e.name = f[1];
    e.comp_type = parse_rl_int(f[2], 0);
    e.sysval = parse_rl_int(f[3], 0);
    e.sem_idx = f[4];
    e.interp = parse_rl_int(f[5], 0);
    e.rows = parse_rl_int(f[6], 1);
    e.cols = parse_rl_int(f[7], 1);
    e.start_row = parse_rl_int(f[8], -1);
    e.start_col = parse_rl_int(f[9], -1);
    e.fields = std::move(f);
    res.push_back(std::move(e));
  }
  return res;
}

void rl_comp_ty(int ct, std::string &ty, std::string &suf) {
  switch (ct) {
  case 1: ty = "i1"; suf = "i1"; break;
  case 2: case 3: ty = "i16"; suf = "i16"; break;
  case 4: case 5: ty = "i32"; suf = "i32"; break;
  case 8: ty = "half"; suf = "f16"; break;
  default: ty = "float"; suf = "f32"; break;
  }
}

struct RlVsCtx {
  std::vector<RlSigElem> orig_elems;
  std::vector<RlSigElem> moved_elems;
  std::unordered_map<std::string, std::string> sem_idx_body;
  bool bad = false;
};

thread_local RlVsCtx *g_rl_vs_ctx = nullptr;

int rewrite_vs_for_raster_line_ir(std::string &ir, std::string &) {
  auto *ctx = g_rl_vs_ctx;
  if (!ctx) return 0;
  auto lines = split_rl_lines(ir);
  RlMd md;
  if (!parse_rl_md(lines, md)) { ctx->bad = true; return 0; }
  auto sigs = split_rl_md(md.body[md.sigs_id]);
  if (sigs.size() < 2) { ctx->bad = true; return 0; }
  const int out_list_id = parse_rl_ref(sigs[1]);
  auto elems = parse_rl_sig(md, out_list_id);
  if (elems.empty()) { ctx->bad = true; return 0; }

  bool has_pos = false;
  for (const auto &e : elems) {
    if (e.sysval == 3) has_pos = true;
    if (e.sysval == 4 || e.sysval == 5) { ctx->bad = true; return 0; }
    int iid = parse_rl_ref(e.sem_idx);
    if (iid >= 0 && md.body.count(iid)) ctx->sem_idx_body[e.sem_idx] = md.body[iid];
  }
  if (!has_pos) { ctx->bad = true; return 0; }
  ctx->orig_elems = elems;
  ctx->moved_elems = elems;

  int next_md = md.max_id + 1;
  std::vector<std::string> new_refs;
  std::vector<std::string> new_md;
  int changed = 0;
  for (size_t i = 0; i < elems.size(); i++) {
    const auto &e = elems[i];
    if (e.sysval == 6 || e.sysval == 7) {
      auto f = e.fields;
      f[1] = (e.sysval == 7) ? "!\"__D3DMTL_CULL\"" : "!\"__D3DMTL_CLIP\"";
      f[3] = "i8 0";
      int nid = next_md++;
      new_md.push_back("!" + std::to_string(nid) + " = !{" + join_rl_md(f) + "}");
      new_refs.push_back("!" + std::to_string(nid));
      ctx->moved_elems[i].name = f[1];
      ctx->moved_elems[i].sysval = 0;
      changed++;
    } else {
      new_refs.push_back("!" + std::to_string(e.md_id));
    }
  }
  if (changed > 0) {
    int nl = next_md++;
    new_md.push_back("!" + std::to_string(nl) + " = !{" + join_rl_md(new_refs) + "}");
    sigs[1] = "!" + std::to_string(nl);
    lines[md.line[md.sigs_id]] = "!" + std::to_string(md.sigs_id) + " = !{" + join_rl_md(sigs) + "}";
    for (const auto &nm : new_md) lines.push_back(nm);
    ir = join_rl_lines(lines);
  }
  return 1;
}

struct RlIrBuilder {
  std::vector<std::string> L;
  int uid = 0;
  std::string tmp(const char *p = "t") { return std::string("%") + p + std::to_string(++uid); }
  void emit(const std::string &s) { L.push_back(s); }
  std::string bin(const char *op, const char *ty, const std::string &a, const std::string &b) {
    std::string r = tmp();
    L.push_back("  " + r + " = " + op + " " + ty + " " + a + ", " + b);
    return r;
  }
  std::string fadd(const std::string &a, const std::string &b) { return bin("fadd", "float", a, b); }
  std::string fsub(const std::string &a, const std::string &b) { return bin("fsub", "float", a, b); }
  std::string fmul(const std::string &a, const std::string &b) { return bin("fmul", "float", a, b); }
  std::string fdiv(const std::string &a, const std::string &b) { return bin("fdiv", "float", a, b); }
  std::string fcmp(const char *pred, const std::string &a, const std::string &b) {
    std::string r = tmp("fc");
    L.push_back("  " + r + " = fcmp " + pred + " float " + a + ", " + b);
    return r;
  }
  std::string icmp(const char *pred, const char *ty, const std::string &a, const std::string &b) {
    std::string r = tmp("ic");
    L.push_back("  " + r + " = icmp " + pred + " " + ty + " " + a + ", " + b);
    return r;
  }
  std::string sel(const char *ty, const std::string &c, const std::string &a, const std::string &b) {
    std::string r = tmp("sl");
    L.push_back("  " + r + " = select i1 " + c + ", " + ty + " " + a + ", " + ty + " " + b);
    return r;
  }
  std::string unary_f32(int op, const std::string &x) {
    std::string r = tmp("u");
    L.push_back("  " + r + " = call float @dx.op.unary.f32(i32 " + std::to_string(op) + ", float " + x + ")");
    return r;
  }
  std::string binary_f32(int op, const std::string &a, const std::string &b) {
    std::string r = tmp("b");
    L.push_back("  " + r + " = call float @dx.op.binary.f32(i32 " + std::to_string(op) + ", float " + a + ", float " + b + ")");
    return r;
  }
  std::string fabs(const std::string &x) { return unary_f32(6, x); }
  std::string fsqrt(const std::string &x) { return unary_f32(24, x); }
  std::string round_ne(const std::string &x) { return unary_f32(26, x); }
  std::string fmax(const std::string &a, const std::string &b) { return binary_f32(35, a, b); }
  std::string fmin(const std::string &a, const std::string &b) { return binary_f32(36, a, b); }
  std::string snap256(const std::string &x) {
    return fmul(round_ne(fmul(x, rl_f32(256.0f))), rl_f32(1.0f / 256.0f));
  }
};

struct RlChan {
  int in_sig = -1;
  int out_sig = -1;
  int row = 0;
  int col = 0;
  int comp_type = 9;
  int interp = 2;
  bool is_float = true;
  bool is_clip = false;
  bool is_cull = false;
  bool is_pos = false;
  int pos_comp = -1;
  int clip_idx = -1;
  int cull_idx = -1;
  std::string ty;
  std::string suf;
};

std::string build_raster_line_gs_ir(const RlVsCtx &ctx, const RasterLineConfig &cfg,
                                    int *out_ab_row, int *out_zw_row, int *out_bi_row) {
  *out_ab_row = -1;
  *out_zw_row = -1;
  *out_bi_row = -1;

  const int vpp = cfg.is_wireframe ? 3 : 2;
  const int in_prim = cfg.is_wireframe ? 3 : 2;
  const int max_verts = cfg.is_wireframe ? 12 : (cfg.is_quad ? 3 : 4);

  std::vector<RlSigElem> out_elems;
  std::vector<RlChan> chans;
  int max_out_row = -1;
  int next_out_sig = 0;
  int pos_in_sig = -1, pos_out_sig = -1;
  int num_clips = 0, num_culls = 0;

  for (size_t i = 0; i < ctx.orig_elems.size(); i++) {
    const auto &oe = ctx.orig_elems[i];
    const auto &me = ctx.moved_elems[i];
    if (oe.sysval == 3) {
      pos_in_sig = me.sig_id;
      RlSigElem e = oe;
      e.sig_id = next_out_sig++;
      pos_out_sig = e.sig_id;
      if (e.start_row >= 0) max_out_row = std::max(max_out_row, e.start_row + e.rows - 1);
      out_elems.push_back(e);
      for (int c = 0; c < 4; c++) {
        RlChan ch;
        ch.in_sig = me.sig_id;
        ch.out_sig = e.sig_id;
        ch.row = 0;
        ch.col = c;
        ch.comp_type = 9;
        ch.interp = oe.interp;
        ch.is_float = true;
        ch.is_pos = true;
        ch.pos_comp = c;
        ch.ty = "float";
        ch.suf = "f32";
        chans.push_back(ch);
      }
      continue;
    }
    if (oe.sysval == 6) {
      for (int r = 0; r < oe.rows; r++) {
        for (int c = 0; c < oe.cols; c++) {
          RlChan ch;
          ch.in_sig = me.sig_id;
          ch.row = r;
          ch.col = c;
          ch.comp_type = 9;
          ch.is_float = true;
          ch.is_clip = true;
          ch.clip_idx = num_clips++;
          ch.ty = "float";
          ch.suf = "f32";
          chans.push_back(ch);
        }
      }
      continue;
    }
    if (oe.sysval == 7) {
      for (int r = 0; r < oe.rows; r++) {
        for (int c = 0; c < oe.cols; c++) {
          RlChan ch;
          ch.in_sig = me.sig_id;
          ch.row = r;
          ch.col = c;
          ch.comp_type = 9;
          ch.is_float = true;
          ch.is_cull = true;
          ch.cull_idx = num_culls++;
          ch.ty = "float";
          ch.suf = "f32";
          chans.push_back(ch);
        }
      }
      continue;
    }
    RlSigElem e = oe;
    e.sig_id = next_out_sig++;
    if (e.start_row >= 0) max_out_row = std::max(max_out_row, e.start_row + e.rows - 1);
    out_elems.push_back(e);
    std::string ty, suf;
    rl_comp_ty(oe.comp_type, ty, suf);
    for (int r = 0; r < oe.rows; r++) {
      for (int c = 0; c < oe.cols; c++) {
        RlChan ch;
        ch.in_sig = me.sig_id;
        ch.out_sig = e.sig_id;
        ch.row = r;
        ch.col = c;
        ch.comp_type = oe.comp_type;
        ch.interp = oe.interp;
        ch.is_float = (oe.comp_type == 9);
        ch.ty = ty;
        ch.suf = suf;
        chans.push_back(ch);
      }
    }
  }

  int ab_sig = -1, zw_sig = -1, bi_sig = -1, qclip_sig = -1;
  if (cfg.is_quad) {
    if (max_out_row + 1 >= 31) return "";
    qclip_sig = next_out_sig++;
    RlSigElem ecl;
    ecl.sig_id = qclip_sig; ecl.name = "!\"SV_ClipDistance\""; ecl.comp_type = 9; ecl.sysval = 6;
    ecl.sem_idx = "!__rl_idx0"; ecl.interp = 2; ecl.rows = 1; ecl.cols = 2; ecl.start_row = max_out_row + 1; ecl.start_col = 0;
    out_elems.push_back(ecl);
  } else {
    if (max_out_row + 3 >= 31) return "";
    int r_ab = max_out_row + 1;
    int r_zw = max_out_row + 2;
    int r_bi = max_out_row + 3;
    *out_ab_row = r_ab;
    *out_zw_row = r_zw;
    *out_bi_row = r_bi;
    ab_sig = next_out_sig++;
    zw_sig = next_out_sig++;
    bi_sig = next_out_sig++;
    RlSigElem eab;
    eab.sig_id = ab_sig; eab.name = "!\"__D3DMTL_LN_AB\""; eab.comp_type = 9; eab.sysval = 0;
    eab.sem_idx = "!__rl_idx0"; eab.interp = 1; eab.rows = 1; eab.cols = 4; eab.start_row = r_ab; eab.start_col = 0;
    out_elems.push_back(eab);
    RlSigElem ezw;
    ezw.sig_id = zw_sig; ezw.name = "!\"__D3DMTL_LN_ZW\""; ezw.comp_type = 9; ezw.sysval = 0;
    ezw.sem_idx = "!__rl_idx0"; ezw.interp = 1; ezw.rows = 1; ezw.cols = 4; ezw.start_row = r_zw; ezw.start_col = 0;
    out_elems.push_back(ezw);
    RlSigElem ebi;
    ebi.sig_id = bi_sig; ebi.name = "!\"__D3DMTL_LN_BI\""; ebi.comp_type = 9; ebi.sysval = 0;
    ebi.sem_idx = "!__rl_idx0"; ebi.interp = 1; ebi.rows = 1; ebi.cols = 1; ebi.start_row = r_bi; ebi.start_col = 0;
    out_elems.push_back(ebi);
  }

  std::vector<int> user_f32_idx;
  std::vector<int> user_other_idx;
  std::vector<int> clip_ch_idx;
  std::vector<int> cull_ch_idx;
  for (int i = 0; i < (int)chans.size(); i++) {
    if (chans[i].is_clip) clip_ch_idx.push_back(i);
    else if (chans[i].is_cull) cull_ch_idx.push_back(i);
    else if (!chans[i].is_pos) {
      if (chans[i].is_float && chans[i].interp != 1) user_f32_idx.push_back(i);
      else user_other_idx.push_back(i);
    }
  }
  const int n_seg_f = 4 + num_clips + (int)user_f32_idx.size();
  const int n_poly_f = 4 + num_clips;
  const int n_planes = 5 + (cfg.depth_clip ? 2 : 0) + num_clips;

  std::set<std::string> used_load_sufs{"f32"}, used_store_sufs{"f32"};
  for (const auto &ch : chans) {
    used_load_sufs.insert(ch.suf);
    if (ch.out_sig >= 0) used_store_sufs.insert(ch.suf);
  }

  RlIrBuilder B;
  B.emit("target datalayout = \"e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64\"");
  B.emit("target triple = \"dxil-ms-dx\"");
  B.emit("%dx.types.Handle = type { i8* }");
  B.emit("%dx.types.CBufRet.f32 = type { float, float, float, float }");
  B.emit("%D3DMTL_SC_CB = type { [32 x <4 x i32>] }");
  B.emit("");
  B.emit("define void @main() {");
  B.emit("entry:");
  if (cfg.is_wireframe) {
    B.emit("  %poly_a = alloca [24 x [" + std::to_string(n_poly_f) + " x float]]");
    B.emit("  %poly_b = alloca [24 x [" + std::to_string(n_poly_f) + " x float]]");
    B.emit("  %poly_cnt = alloca i32");
    B.emit("  %i_idx = alloca i32");
    B.emit("  %out_cnt = alloca i32");
  }

  B.emit("  %cb = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 0, i32 0, i1 false)");
  B.emit("  %r12 = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle %cb, i32 12)");
  B.emit("  %r13 = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle %cb, i32 13)");
  B.emit("  %vp_x = extractvalue %dx.types.CBufRet.f32 %r12, 0");
  B.emit("  %vp_y = extractvalue %dx.types.CBufRet.f32 %r12, 1");
  B.emit("  %vp_w = extractvalue %dx.types.CBufRet.f32 %r12, 2");
  B.emit("  %vp_h = extractvalue %dx.types.CBufRet.f32 %r12, 3");
  B.emit("  %vp_lo = extractvalue %dx.types.CBufRet.f32 %r13, 0");
  B.emit("  %vp_hi = extractvalue %dx.types.CBufRet.f32 %r13, 1");
  B.emit("  %bias_scale = extractvalue %dx.types.CBufRet.f32 %r13, 2");
  B.emit("  %bias_clamp = extractvalue %dx.types.CBufRet.f32 %r13, 3");
  std::string vp_hw = B.fmul("%vp_w", rl_f32(0.5f));
  std::string vp_hh = B.fmul("%vp_h", rl_f32(0.5f));
  std::string vp_dz = B.fsub("%vp_hi", "%vp_lo");
  std::string vp_w0 = B.fcmp("oeq", "%vp_w", "0.000000e+00");
  std::string vp_h0 = B.fcmp("oeq", "%vp_h", "0.000000e+00");
  std::string vp_empty = B.bin("or", "i1", vp_w0, vp_h0);

  std::vector<std::vector<std::string>> in_seg_f(vpp, std::vector<std::string>(n_seg_f));
  std::vector<std::vector<std::string>> in_other(vpp, std::vector<std::string>(user_other_idx.size()));
  std::vector<std::vector<std::string>> in_cull(vpp, std::vector<std::string>(cull_ch_idx.size()));

  std::string any_nan = vp_empty;
  std::string all_w_le0 = "true";
  for (int v = 0; v < vpp; v++) {
    for (int c = 0; c < 4; c++) {
      std::string r = B.tmp("pos");
      B.emit("  " + r + " = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(pos_in_sig) +
             ", i32 0, i8 " + std::to_string(c) + ", i32 " + std::to_string(v) + ")");
      in_seg_f[v][c] = r;
      any_nan = B.bin("or", "i1", any_nan, B.fcmp("uno", r, r));
    }
    all_w_le0 = B.bin("and", "i1", all_w_le0, B.fcmp("ule", in_seg_f[v][3], "0.000000e+00"));
    for (int ci = 0; ci < num_clips; ci++) {
      const auto &ch = chans[clip_ch_idx[ci]];
      std::string r = B.tmp("cl");
      B.emit("  " + r + " = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(ch.in_sig) +
             ", i32 " + std::to_string(ch.row) + ", i8 " + std::to_string(ch.col) + ", i32 " + std::to_string(v) + ")");
      in_seg_f[v][4 + ci] = r;
      any_nan = B.bin("or", "i1", any_nan, B.fcmp("uno", r, r));
    }
    for (int ui = 0; ui < (int)user_f32_idx.size(); ui++) {
      const auto &ch = chans[user_f32_idx[ui]];
      std::string r = B.tmp("uf");
      B.emit("  " + r + " = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(ch.in_sig) +
             ", i32 " + std::to_string(ch.row) + ", i8 " + std::to_string(ch.col) + ", i32 " + std::to_string(v) + ")");
      in_seg_f[v][4 + num_clips + ui] = r;
    }
    for (int oi = 0; oi < (int)user_other_idx.size(); oi++) {
      const auto &ch = chans[user_other_idx[oi]];
      std::string r = B.tmp("uo");
      B.emit("  " + r + " = call " + ch.ty + " @dx.op.loadInput." + ch.suf + "(i32 4, i32 " + std::to_string(ch.in_sig) +
             ", i32 " + std::to_string(ch.row) + ", i8 " + std::to_string(ch.col) + ", i32 " + std::to_string(v) + ")");
      in_other[v][oi] = r;
    }
    for (int ki = 0; ki < (int)cull_ch_idx.size(); ki++) {
      const auto &ch = chans[cull_ch_idx[ki]];
      std::string r = B.tmp("cu");
      B.emit("  " + r + " = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(ch.in_sig) +
             ", i32 " + std::to_string(ch.row) + ", i8 " + std::to_string(ch.col) + ", i32 " + std::to_string(v) + ")");
      in_cull[v][ki] = r;
    }
  }

  std::string disc = B.bin("or", "i1", any_nan, all_w_le0);
  for (int ki = 0; ki < (int)cull_ch_idx.size(); ki++) {
    std::string all_out = "true";
    for (int v = 0; v < vpp; v++) {
      std::string out_v = B.fcmp("ult", in_cull[v][ki], "0.000000e+00");
      all_out = B.bin("and", "i1", all_out, out_v);
    }
    disc = B.bin("or", "i1", disc, all_out);
  }
  B.emit("  br i1 " + disc + ", label %done, label %prim_ok");
  B.emit("prim_ok:");

  auto emit_plane_eval = [&](int p, const std::string &x, const std::string &y, const std::string &z,
                             const std::string &w, const std::vector<std::string> &clips) -> std::string {
    if (p == 0) return w;
    if (p == 1) return B.fsub(w, x);
    if (p == 2) return B.fadd(w, x);
    if (p == 3) return B.fsub(w, y);
    if (p == 4) return B.fadd(w, y);
    if (cfg.depth_clip) {
      if (p == 5) return z;
      if (p == 6) return B.fsub(w, z);
      return clips[p - 7];
    }
    return clips[p - 5];
  };

  auto emit_project = [&](const std::string &x, const std::string &y, const std::string &z, const std::string &w,
                          std::string &sx, std::string &sy, std::string &sz, std::string &sinvw) {
    std::string invw = B.fdiv("1.000000e+00", w);
    std::string xw = B.fdiv(x, w);
    std::string yw = B.fdiv(y, w);
    std::string zw = B.fdiv(z, w);
    std::string xr = B.fadd(B.fmul(B.fadd(xw, "1.000000e+00"), vp_hw), "%vp_x");
    std::string yr = B.fadd(B.fmul(B.fsub("1.000000e+00", yw), vp_hh), "%vp_y");
    sx = B.snap256(xr);
    sy = B.snap256(yr);
    sz = B.fadd("%vp_lo", B.fmul(zw, vp_dz));
    sinvw = invw;
  };

  std::string front_flag = "true";
  std::string bias_val = "0.000000e+00";

  if (cfg.is_wireframe) {
    std::string ax0, ay0, az0, aw0, bx0, by0, bz0, bw0, cx0, cy0, cz0, cw0;
    emit_project(in_seg_f[0][0], in_seg_f[0][1], in_seg_f[0][2], in_seg_f[0][3], ax0, ay0, az0, aw0);
    emit_project(in_seg_f[1][0], in_seg_f[1][1], in_seg_f[1][2], in_seg_f[1][3], bx0, by0, bz0, bw0);
    emit_project(in_seg_f[2][0], in_seg_f[2][1], in_seg_f[2][2], in_seg_f[2][3], cx0, cy0, cz0, cw0);
    std::string abx = B.fsub(bx0, ax0), aby = B.fsub(by0, ay0);
    std::string acx = B.fsub(cx0, ax0), acy = B.fsub(cy0, ay0);
    std::string area0 = B.fsub(B.fmul(abx, acy), B.fmul(aby, acx));
    std::string dz1 = B.fsub(bz0, az0), dz2 = B.fsub(cz0, az0);
    std::string dzdx = B.fdiv(B.fsub(B.fmul(dz1, acy), B.fmul(dz2, aby)), area0);
    std::string dzdy = B.fdiv(B.fsub(B.fmul(abx, dz2), B.fmul(acx, dz1)), area0);
    std::string slope = B.fmax(B.fabs(dzdx), B.fabs(dzdy));
    std::string raw_b = B.fmul("%bias_scale", slope);
    std::string bs_nz = B.fcmp("one", "%bias_scale", "0.000000e+00");
    std::string ar_nz = B.fcmp("one", area0, "0.000000e+00");
    std::string do_b = B.bin("and", "i1", bs_nz, ar_nz);
    std::string b0 = B.sel("float", do_b, raw_b, "0.000000e+00");
    std::string cl_gt = B.fcmp("ogt", "%bias_clamp", "0.000000e+00");
    std::string cl_lt = B.fcmp("olt", "%bias_clamp", "0.000000e+00");
    std::string b_hi = B.fmin("%bias_clamp", b0);
    std::string b_lo = B.fmax("%bias_clamp", b0);
    std::string b1 = B.sel("float", cl_gt, b_hi, b0);
    bias_val = B.sel("float", cl_lt, b_lo, b1);

    std::string poly_a = "%poly_a", poly_b = "%poly_b";
    std::string cnt_ptr = "%poly_cnt";
    B.emit("  store i32 3, i32* " + cnt_ptr);
    for (int v = 0; v < 3; v++) {
      for (int f = 0; f < n_poly_f; f++) {
        std::string gp = B.tmp("gp");
        B.emit("  " + gp + " = getelementptr inbounds [24 x [" + std::to_string(n_poly_f) + " x float]], [24 x [" +
               std::to_string(n_poly_f) + " x float]]* " + poly_a + ", i32 0, i32 " + std::to_string(v) + ", i32 " + std::to_string(f));
        B.emit("  store float " + in_seg_f[v][f] + ", float* " + gp);
      }
    }
    std::string i_idx_ptr = "%i_idx", out_cnt_ptr = "%out_cnt";

    std::string cur_src = poly_a, cur_dst = poly_b;
    for (int p = 0; p < n_planes; p++) {
      std::string pt = "pl_" + std::to_string(p);
      std::string n_in = B.tmp("nin");
      B.emit("  " + n_in + " = load i32, i32* " + cnt_ptr);
      std::string has_v = B.icmp("sgt", "i32", n_in, "0");
      B.emit("  br i1 " + has_v + ", label %" + pt + "_go, label %done");
      B.emit(pt + "_go:");
      B.emit("  store i32 0, i32* " + out_cnt_ptr);
      B.emit("  store i32 0, i32* " + i_idx_ptr);
      B.emit("  br label %" + pt + "_loop");
      B.emit(pt + "_loop:");
      std::string iv = B.tmp("iv");
      B.emit("  " + iv + " = load i32, i32* " + i_idx_ptr);
      std::string cond = B.icmp("slt", "i32", iv, n_in);
      B.emit("  br i1 " + cond + ", label %" + pt + "_body, label %" + pt + "_end");
      B.emit(pt + "_body:");
      std::string iv_m1 = B.bin("sub", "i32", iv, "1");
      std::string n_m1 = B.bin("sub", "i32", n_in, "1");
      std::string is_z = B.icmp("eq", "i32", iv, "0");
      std::string prev_i = B.sel("i32", is_z, n_m1, iv_m1);

      std::vector<std::string> va(n_poly_f), vb(n_poly_f);
      for (int f = 0; f < n_poly_f; f++) {
        std::string gpa = B.tmp("gpa"), gpb = B.tmp("gpb");
        B.emit("  " + gpa + " = getelementptr inbounds [24 x [" + std::to_string(n_poly_f) + " x float]], [24 x [" +
               std::to_string(n_poly_f) + " x float]]* " + cur_src + ", i32 0, i32 " + prev_i + ", i32 " + std::to_string(f));
        B.emit("  " + gpb + " = getelementptr inbounds [24 x [" + std::to_string(n_poly_f) + " x float]], [24 x [" +
               std::to_string(n_poly_f) + " x float]]* " + cur_src + ", i32 0, i32 " + iv + ", i32 " + std::to_string(f));
        va[f] = B.tmp("va");
        vb[f] = B.tmp("vb");
        B.emit("  " + va[f] + " = load float, float* " + gpa);
        B.emit("  " + vb[f] + " = load float, float* " + gpb);
      }
      std::vector<std::string> ca(va.begin() + 4, va.end()), cb(vb.begin() + 4, vb.end());
      std::string da = emit_plane_eval(p, va[0], va[1], va[2], va[3], ca);
      std::string db = emit_plane_eval(p, vb[0], vb[1], vb[2], vb[3], cb);
      std::string ina = B.fcmp("oge", da, "0.000000e+00");
      std::string inb = B.fcmp("oge", db, "0.000000e+00");
      std::string cross = B.bin("xor", "i1", ina, inb);
      B.emit("  br i1 " + cross + ", label %" + pt + "_x, label %" + pt + "_after_x");
      B.emit(pt + "_x:");
      std::string oc0 = B.tmp("oc");
      B.emit("  " + oc0 + " = load i32, i32* " + out_cnt_ptr);
      std::string ok_cap0 = B.icmp("slt", "i32", oc0, "24");
      B.emit("  br i1 " + ok_cap0 + ", label %" + pt + "_xw, label %" + pt + "_after_x");
      B.emit(pt + "_xw:");
      std::string near_a = B.fcmp("ole", B.fabs(da), B.fabs(db));
      std::string t_a = B.fdiv(da, B.fsub(da, db));
      std::string t_b = B.fdiv(db, B.fsub(db, da));
      for (int f = 0; f < n_poly_f; f++) {
        std::string p_a = B.fadd(va[f], B.fmul(t_a, B.fsub(vb[f], va[f])));
        std::string p_b = B.fadd(vb[f], B.fmul(t_b, B.fsub(va[f], vb[f])));
        std::string eq_ab = B.fcmp("oeq", va[f], vb[f]);
        std::string iv_val = B.sel("float", eq_ab, va[f], B.sel("float", near_a, p_a, p_b));
        std::string gpd = B.tmp("gpd");
        B.emit("  " + gpd + " = getelementptr inbounds [24 x [" + std::to_string(n_poly_f) + " x float]], [24 x [" +
               std::to_string(n_poly_f) + " x float]]* " + cur_dst + ", i32 0, i32 " + oc0 + ", i32 " + std::to_string(f));
        B.emit("  store float " + iv_val + ", float* " + gpd);
      }
      B.emit("  store i32 " + B.bin("add", "i32", oc0, "1") + ", i32* " + out_cnt_ptr);
      B.emit("  br label %" + pt + "_after_x");
      B.emit(pt + "_after_x:");
      B.emit("  br i1 " + inb + ", label %" + pt + "_kb, label %" + pt + "_next");
      B.emit(pt + "_kb:");
      std::string oc1 = B.tmp("oc");
      B.emit("  " + oc1 + " = load i32, i32* " + out_cnt_ptr);
      std::string ok_cap1 = B.icmp("slt", "i32", oc1, "24");
      B.emit("  br i1 " + ok_cap1 + ", label %" + pt + "_kbw, label %" + pt + "_next");
      B.emit(pt + "_kbw:");
      for (int f = 0; f < n_poly_f; f++) {
        std::string gpd = B.tmp("gpd");
        B.emit("  " + gpd + " = getelementptr inbounds [24 x [" + std::to_string(n_poly_f) + " x float]], [24 x [" +
               std::to_string(n_poly_f) + " x float]]* " + cur_dst + ", i32 0, i32 " + oc1 + ", i32 " + std::to_string(f));
        B.emit("  store float " + vb[f] + ", float* " + gpd);
      }
      B.emit("  store i32 " + B.bin("add", "i32", oc1, "1") + ", i32* " + out_cnt_ptr);
      B.emit("  br label %" + pt + "_next");
      B.emit(pt + "_next:");
      B.emit("  store i32 " + B.bin("add", "i32", iv, "1") + ", i32* " + i_idx_ptr);
      B.emit("  br label %" + pt + "_loop");
      B.emit(pt + "_end:");
      std::string new_c = B.tmp("nc");
      B.emit("  " + new_c + " = load i32, i32* " + out_cnt_ptr);
      B.emit("  store i32 " + new_c + ", i32* " + cnt_ptr);
      std::swap(cur_src, cur_dst);
    }

    std::string final_n = B.tmp("fn");
    B.emit("  " + final_n + " = load i32, i32* " + cnt_ptr);
    B.emit("  store i32 0, i32* " + out_cnt_ptr);
    B.emit("  store i32 0, i32* " + i_idx_ptr);
    B.emit("  br label %flt_loop");
    B.emit("flt_loop:");
    std::string fi = B.tmp("fi");
    B.emit("  " + fi + " = load i32, i32* " + i_idx_ptr);
    B.emit("  br i1 " + B.icmp("slt", "i32", fi, final_n) + ", label %flt_body, label %flt_end");
    B.emit("flt_body:");
    std::string gpw = B.tmp("gpw");
    B.emit("  " + gpw + " = getelementptr inbounds [24 x [" + std::to_string(n_poly_f) + " x float]], [24 x [" +
           std::to_string(n_poly_f) + " x float]]* " + cur_src + ", i32 0, i32 " + fi + ", i32 3");
    std::string fw = B.tmp("fw");
    B.emit("  " + fw + " = load float, float* " + gpw);
    B.emit("  br i1 " + B.fcmp("ogt", fw, "0.000000e+00") + ", label %flt_keep, label %flt_next");
    B.emit("flt_keep:");
    std::string foc = B.tmp("foc");
    B.emit("  " + foc + " = load i32, i32* " + out_cnt_ptr);
    for (int f = 0; f < 4; f++) {
      std::string gs = B.tmp("gs"), gd = B.tmp("gd"), fv = B.tmp("fv");
      B.emit("  " + gs + " = getelementptr inbounds [24 x [" + std::to_string(n_poly_f) + " x float]], [24 x [" +
             std::to_string(n_poly_f) + " x float]]* " + cur_src + ", i32 0, i32 " + fi + ", i32 " + std::to_string(f));
      B.emit("  " + fv + " = load float, float* " + gs);
      B.emit("  " + gd + " = getelementptr inbounds [24 x [" + std::to_string(n_poly_f) + " x float]], [24 x [" +
             std::to_string(n_poly_f) + " x float]]* " + cur_dst + ", i32 0, i32 " + foc + ", i32 " + std::to_string(f));
      B.emit("  store float " + fv + ", float* " + gd);
    }
    B.emit("  store i32 " + B.bin("add", "i32", foc, "1") + ", i32* " + out_cnt_ptr);
    B.emit("  br label %flt_next");
    B.emit("flt_next:");
    B.emit("  store i32 " + B.bin("add", "i32", fi, "1") + ", i32* " + i_idx_ptr);
    B.emit("  br label %flt_loop");
    B.emit("flt_end:");
    std::string keep_n = B.tmp("kn");
    B.emit("  " + keep_n + " = load i32, i32* " + out_cnt_ptr);
    B.emit("  br i1 " + B.icmp("sge", "i32", keep_n, "3") + ", label %wf_face, label %done");
    B.emit("wf_face:");
    std::string pv[3][4];
    for (int k = 0; k < 3; k++) {
      for (int f = 0; f < 4; f++) {
        std::string g = B.tmp("g"), val = B.tmp("v");
        B.emit("  " + g + " = getelementptr inbounds [24 x [" + std::to_string(n_poly_f) + " x float]], [24 x [" +
               std::to_string(n_poly_f) + " x float]]* " + cur_dst + ", i32 0, i32 " + std::to_string(k) + ", i32 " + std::to_string(f));
        B.emit("  " + val + " = load float, float* " + g);
        pv[k][f] = val;
      }
    }
    std::string s0x, s0y, s0z, s0w, s1x, s1y, s1z, s1w, s2x, s2y, s2z, s2w;
    emit_project(pv[0][0], pv[0][1], pv[0][2], pv[0][3], s0x, s0y, s0z, s0w);
    emit_project(pv[1][0], pv[1][1], pv[1][2], pv[1][3], s1x, s1y, s1z, s1w);
    emit_project(pv[2][0], pv[2][1], pv[2][2], pv[2][3], s2x, s2y, s2z, s2w);
    std::string warea = B.fsub(B.fmul(B.fsub(s1x, s0x), B.fsub(s2y, s0y)), B.fmul(B.fsub(s1y, s0y), B.fsub(s2x, s0x)));
    std::string area_nz = B.fcmp("one", warea, "0.000000e+00");
    std::string area_neg = B.fcmp("olt", warea, "0.000000e+00");
    std::string dir_ok = cfg.ccw ? area_neg : B.bin("xor", "i1", area_neg, "true");
    front_flag = B.bin("and", "i1", area_nz, dir_ok);
    if (cfg.cull_mode == 1u) {
      B.emit("  br i1 " + front_flag + ", label %done, label %edges_go");
    } else if (cfg.cull_mode == 2u) {
      B.emit("  br i1 " + front_flag + ", label %edges_go, label %done");
    } else {
      B.emit("  br label %edges_go");
    }
    B.emit("edges_go:");
  }

  const int num_edges = cfg.is_wireframe ? 3 : 1;
  for (int e = 0; e < num_edges; e++) {
    const int ia = e;
    const int ib = cfg.is_wireframe ? ((e + 1) % 3) : 1;
    std::string et = "e" + std::to_string(e);
    std::string next_lbl = (e + 1 < num_edges) ? ("e" + std::to_string(e + 1) + "_start") : "done";
    B.emit("  br label %" + et + "_start");
    B.emit(et + "_start:");

    std::vector<std::string> a_cur = in_seg_f[ia];
    std::vector<std::string> b_cur = in_seg_f[ib];
    std::string vis = "true";
    for (int p = 0; p < n_planes; p++) {
      std::vector<std::string> ca(a_cur.begin() + 4, a_cur.begin() + 4 + num_clips);
      std::vector<std::string> cb(b_cur.begin() + 4, b_cur.begin() + 4 + num_clips);
      std::string da = emit_plane_eval(p, a_cur[0], a_cur[1], a_cur[2], a_cur[3], ca);
      std::string db = emit_plane_eval(p, b_cur[0], b_cur[1], b_cur[2], b_cur[3], cb);
      std::string a_out = B.fcmp("olt", da, "0.000000e+00");
      std::string b_out = B.fcmp("olt", db, "0.000000e+00");
      std::string both_out = B.bin("and", "i1", a_out, b_out);
      vis = B.bin("and", "i1", vis, B.bin("xor", "i1", both_out, "true"));
      std::string a_ge = B.fcmp("oge", da, "0.000000e+00");
      std::string b_ge = B.fcmp("oge", db, "0.000000e+00");
      std::string cross = B.bin("xor", "i1", a_ge, b_ge);
      std::string near_a = B.fcmp("ole", B.fabs(da), B.fabs(db));
      std::string denom_a = B.fsub(da, db);
      std::string denom_b = B.fsub(db, da);
      std::string safe_da = B.sel("float", cross, denom_a, "1.000000e+00");
      std::string safe_db = B.sel("float", cross, denom_b, "1.000000e+00");
      std::string t_a = B.fdiv(da, safe_da);
      std::string t_b = B.fdiv(db, safe_db);
      std::string rep_a = B.bin("and", "i1", cross, a_out);
      std::string rep_b = B.bin("and", "i1", cross, B.bin("xor", "i1", a_out, "true"));
      for (int f = 0; f < n_seg_f; f++) {
        std::string p_a = B.fadd(a_cur[f], B.fmul(t_a, B.fsub(b_cur[f], a_cur[f])));
        std::string p_b = B.fadd(b_cur[f], B.fmul(t_b, B.fsub(a_cur[f], b_cur[f])));
        std::string eq_ab = B.fcmp("oeq", a_cur[f], b_cur[f]);
        std::string ix = B.sel("float", eq_ab, a_cur[f], B.sel("float", near_a, p_a, p_b));
        a_cur[f] = B.sel("float", rep_a, ix, a_cur[f]);
        b_cur[f] = B.sel("float", rep_b, ix, b_cur[f]);
      }
    }
    std::string aw_ok = B.fcmp("ogt", a_cur[3], "0.000000e+00");
    std::string bw_ok = B.fcmp("ogt", b_cur[3], "0.000000e+00");
    std::string seg_ok = B.bin("and", "i1", vis, B.bin("and", "i1", aw_ok, bw_ok));
    B.emit("  br i1 " + seg_ok + ", label %" + et + "_proj, label %" + next_lbl);
    B.emit(et + "_proj:");

    std::string sax, say, saz, sainvw, sbx, sby, sbz, sbinvw;
    emit_project(a_cur[0], a_cur[1], a_cur[2], a_cur[3], sax, say, saz, sainvw);
    emit_project(b_cur[0], b_cur[1], b_cur[2], b_cur[3], sbx, sby, sbz, sbinvw);
    std::string dx = B.fsub(sbx, sax);
    std::string dy = B.fsub(sby, say);
    std::string len2 = B.fadd(B.fmul(dx, dx), B.fmul(dy, dy));
    std::string len = B.fsqrt(len2);
    std::string len_ok = B.fcmp("ogt", len, "0.000000e+00");
    B.emit("  br i1 " + len_ok + ", label %" + et + "_emit, label %" + next_lbl);
    B.emit(et + "_emit:");

    std::string ux = B.fdiv(dx, len);
    std::string uy = B.fdiv(dy, len);
    std::string nx_u = B.fsub("0.000000e+00", uy);
    std::string ny_u = ux;

    std::string want_ccw = cfg.ccw ? front_flag : B.bin("xor", "i1", front_flag, "true");
    if (cfg.is_quad) {
      std::string sw = B.fcmp("ogt", sbinvw, sainvw);
      std::string axq = B.sel("float", sw, sbx, sax);
      std::string ayq = B.sel("float", sw, sby, say);
      std::string azq = B.sel("float", sw, sbz, saz);
      std::string aiwq = B.sel("float", sw, sbinvw, sainvw);
      std::string bxq = B.sel("float", sw, sax, sbx);
      std::string byq = B.sel("float", sw, say, sby);
      std::string bzq = B.sel("float", sw, saz, sbz);
      std::string biwq = B.sel("float", sw, sainvw, sbinvw);
      std::string dxq = B.fsub(bxq, axq);
      std::string dyq = B.fsub(byq, ayq);
      std::string uxq = B.fdiv(dxq, len);
      std::string uyq = B.fdiv(dyq, len);
      std::string nxq = B.fsub("0.000000e+00", uyq);
      std::string nyq = uxq;
      std::string hnx = B.fmul(nxq, rl_f32(0.7f));
      std::string hny = B.fmul(nyq, rl_f32(0.7f));
      std::string qx[4] = {B.snap256(B.fadd(axq, hnx)), B.snap256(B.fadd(bxq, hnx)),
                           B.snap256(B.fsub(axq, hnx)), B.snap256(B.fsub(bxq, hnx))};
      std::string qy[4] = {B.snap256(B.fadd(ayq, hny)), B.snap256(B.fadd(byq, hny)),
                           B.snap256(B.fsub(ayq, hny)), B.snap256(B.fsub(byq, hny))};
      std::string tx[3] = {
          qx[3],
          B.fadd(qx[3], B.fmul(rl_f32(3.0f), B.fsub(qx[2], qx[3]))),
          B.fadd(qx[3], B.fmul(rl_f32(3.0f), B.fsub(qx[1], qx[3])))};
      std::string ty[3] = {
          qy[3],
          B.fadd(qy[3], B.fmul(rl_f32(3.0f), B.fsub(qy[2], qy[3]))),
          B.fadd(qy[3], B.fmul(rl_f32(3.0f), B.fsub(qy[1], qy[3])))};
      std::string t_v[3];
      for (int k = 0; k < 3; k++) {
        std::string proj = B.fadd(B.fmul(B.fsub(tx[k], axq), dxq), B.fmul(B.fsub(ty[k], ayq), dyq));
        t_v[k] = B.fdiv(proj, len2);
      }
      std::string diw_s = B.fsub(biwq, aiwq);
      std::string dz_s = B.fsub(bzq, azq);
      std::string invw_v[3], w_v[3], clipx_v[3], clipy_v[3], clipz_v[3];
      for (int k = 0; k < 3; k++) {
        invw_v[k] = B.fadd(aiwq, B.fmul(t_v[k], diw_s));
        w_v[k] = B.fdiv("1.000000e+00", invw_v[k]);
        std::string sz_k = B.fadd(azq, B.fmul(t_v[k], dz_s));
        std::string x_ndc = B.fsub(B.fdiv(B.fsub(tx[k], "%vp_x"), vp_hw), "1.000000e+00");
        std::string y_ndc = B.fsub("1.000000e+00", B.fdiv(B.fsub(ty[k], "%vp_y"), vp_hh));
        std::string z_ndc = B.fdiv(B.fsub(sz_k, "%vp_lo"), B.sel("float", B.fcmp("one", vp_dz, "0.000000e+00"), vp_dz, "1.000000e+00"));
        clipx_v[k] = B.fmul(x_ndc, w_v[k]);
        clipy_v[k] = B.fmul(y_ndc, w_v[k]);
        clipz_v[k] = B.fmul(z_ndc, w_v[k]);
      }
      const int e_p0[2] = {0, 1};
      const int e_p1[2] = {2, 0};
      std::string cd_v[3][2];
      for (int e_i = 0; e_i < 2; e_i++) {
        std::string ex = B.fsub(qx[e_p1[e_i]], qx[e_p0[e_i]]);
        std::string ey = B.fsub(qy[e_p1[e_i]], qy[e_p0[e_i]]);
        std::string is_tl = B.bin("or", "i1", B.fcmp("olt", ey, "0.000000e+00"),
                                  B.bin("and", "i1", B.fcmp("oeq", ey, "0.000000e+00"), B.fcmp("ogt", ex, "0.000000e+00")));
        std::string eps = B.sel("float", is_tl, "0.000000e+00", rl_f32(-5e-7f));
        for (int k = 0; k < 3; k++) {
          std::string ev = B.fsub(B.fmul(ex, B.fsub(ty[k], qy[e_p0[e_i]])),
                                  B.fmul(ey, B.fsub(tx[k], qx[e_p0[e_i]])));
          cd_v[k][e_i] = B.fmul(B.fadd(ev, eps), w_v[k]);
        }
      }
      std::vector<std::string> ua_q(user_f32_idx.size()), ub_q(user_f32_idx.size());
      for (int ui = 0; ui < (int)user_f32_idx.size(); ui++) {
        ua_q[ui] = B.sel("float", sw, b_cur[4 + num_clips + ui], a_cur[4 + num_clips + ui]);
        ub_q[ui] = B.sel("float", sw, a_cur[4 + num_clips + ui], b_cur[4 + num_clips + ui]);
      }
      auto emit_tri_vtx = [&](int k_ccw, int k_cw) {
        std::string vx = (k_ccw == k_cw) ? clipx_v[k_ccw] : B.sel("float", want_ccw, clipx_v[k_ccw], clipx_v[k_cw]);
        std::string vy = (k_ccw == k_cw) ? clipy_v[k_ccw] : B.sel("float", want_ccw, clipy_v[k_ccw], clipy_v[k_cw]);
        std::string vz = (k_ccw == k_cw) ? clipz_v[k_ccw] : B.sel("float", want_ccw, clipz_v[k_ccw], clipz_v[k_cw]);
        std::string vw = (k_ccw == k_cw) ? w_v[k_ccw] : B.sel("float", want_ccw, w_v[k_ccw], w_v[k_cw]);
        std::string vt = (k_ccw == k_cw) ? t_v[k_ccw] : B.sel("float", want_ccw, t_v[k_ccw], t_v[k_cw]);
        B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(pos_out_sig) + ", i32 0, i8 0, float " + vx + ")");
        B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(pos_out_sig) + ", i32 0, i8 1, float " + vy + ")");
        B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(pos_out_sig) + ", i32 0, i8 2, float " + vz + ")");
        B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(pos_out_sig) + ", i32 0, i8 3, float " + vw + ")");
        for (int e_i = 0; e_i < 2; e_i++) {
          std::string cv = (k_ccw == k_cw) ? cd_v[k_ccw][e_i] : B.sel("float", want_ccw, cd_v[k_ccw][e_i], cd_v[k_cw][e_i]);
          B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(qclip_sig) + ", i32 0, i8 " +
                 std::to_string(e_i) + ", float " + cv + ")");
        }
        std::string omt = B.fsub("1.000000e+00", vt);
        for (int ui = 0; ui < (int)user_f32_idx.size(); ui++) {
          const auto &ch = chans[user_f32_idx[ui]];
          int out_row_abs = -1;
          for (const auto &oe : out_elems) {
            if (oe.sig_id == ch.out_sig && oe.start_row >= 0) { out_row_abs = oe.start_row + ch.row; break; }
          }
          const bool is_np = (out_row_abs >= 0 && out_row_abs < 64 && ((cfg.nopersp_row_mask >> out_row_abs) & 1ull) != 0ull);
          std::string uv;
          if (is_np) {
            uv = B.fadd(B.fmul(omt, ua_q[ui]), B.fmul(vt, ub_q[ui]));
          } else {
            std::string num = B.fadd(B.fmul(omt, B.fmul(ua_q[ui], aiwq)), B.fmul(vt, B.fmul(ub_q[ui], biwq)));
            uv = B.fmul(num, vw);
          }
          B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(ch.out_sig) + ", i32 " +
                 std::to_string(ch.row) + ", i8 " + std::to_string(ch.col) + ", float " + uv + ")");
        }
        for (int oi = 0; oi < (int)user_other_idx.size(); oi++) {
          const auto &ch = chans[user_other_idx[oi]];
          const std::string &val = in_other[0][oi];
          B.emit("  call void @dx.op.storeOutput." + ch.suf + "(i32 5, i32 " + std::to_string(ch.out_sig) + ", i32 " +
                 std::to_string(ch.row) + ", i8 " + std::to_string(ch.col) + ", " + ch.ty + " " + val + ")");
        }
        B.emit("  call void @dx.op.emitStream(i32 97, i8 0)");
      };
      emit_tri_vtx(0, 0);
      emit_tri_vtx(1, 2);
      emit_tri_vtx(2, 1);
      B.emit("  call void @dx.op.cutStream(i32 98, i8 0)");
      B.emit("  br label %" + next_lbl);
      continue;
    }
    std::string cx[4], cy[4], cz[4], cw[4];
    int v_end[4] = {0, 1, 0, 1};
    {
      std::string px_t = B.fmul(ux, rl_f32(0.75f));
      std::string py_t = B.fmul(uy, rl_f32(0.75f));
      std::string px_n = B.fmul(nx_u, rl_f32(0.75f));
      std::string py_n = B.fmul(ny_u, rl_f32(0.75f));
      std::string axp = B.fsub(sax, px_t), ayp = B.fsub(say, py_t);
      std::string bxp = B.fadd(sbx, px_t), byp = B.fadd(sby, py_t);
      std::string sx_c[4] = {B.fadd(axp, px_n), B.fadd(bxp, px_n), B.fsub(axp, px_n), B.fsub(bxp, px_n)};
      std::string sy_c[4] = {B.fadd(ayp, py_n), B.fadd(byp, py_n), B.fsub(ayp, py_n), B.fsub(byp, py_n)};
      for (int q = 0; q < 4; q++) {
        cx[q] = B.fsub(B.fdiv(B.fsub(sx_c[q], "%vp_x"), vp_hw), "1.000000e+00");
        cy[q] = B.fsub("1.000000e+00", B.fdiv(B.fsub(sy_c[q], "%vp_y"), vp_hh));
        cz[q] = "5.000000e-01";
        cw[q] = "1.000000e+00";
      }
    }
    std::string t_ext = B.fdiv(rl_f32(0.75f), len);
    std::vector<std::string> ua_ext(user_f32_idx.size()), ub_ext(user_f32_idx.size());
    for (int ui = 0; ui < (int)user_f32_idx.size(); ui++) {
      const auto &ch = chans[user_f32_idx[ui]];
      const std::string &va = a_cur[4 + num_clips + ui];
      const std::string &vb = b_cur[4 + num_clips + ui];
      if (ch.interp == 1) {
        ua_ext[ui] = va;
        ub_ext[ui] = va;
      } else {
        std::string dv = B.fsub(vb, va);
        std::string ex = B.fmul(t_ext, dv);
        ua_ext[ui] = B.fsub(va, ex);
        ub_ext[ui] = B.fadd(vb, ex);
      }
    }
    auto emit_quad_vtx = [&](int q_ccw, int q_cw) {
      std::string qx = B.sel("float", want_ccw, cx[q_ccw], cx[q_cw]);
      std::string qy = B.sel("float", want_ccw, cy[q_ccw], cy[q_cw]);
      std::string qz = B.sel("float", want_ccw, cz[q_ccw], cz[q_cw]);
      std::string qw = B.sel("float", want_ccw, cw[q_ccw], cw[q_cw]);
      B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(pos_out_sig) + ", i32 0, i8 0, float " + qx + ")");
      B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(pos_out_sig) + ", i32 0, i8 1, float " + qy + ")");
      B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(pos_out_sig) + ", i32 0, i8 2, float " + qz + ")");
      B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(pos_out_sig) + ", i32 0, i8 3, float " + qw + ")");
      for (int ui = 0; ui < (int)user_f32_idx.size(); ui++) {
        const auto &ch = chans[user_f32_idx[ui]];
        const std::string &va = (v_end[q_ccw] == 0 ? ua_ext : ub_ext)[ui];
        const std::string &vb = (v_end[q_cw] == 0 ? ua_ext : ub_ext)[ui];
        std::string uv = (v_end[q_ccw] == v_end[q_cw]) ? va : B.sel("float", want_ccw, va, vb);
        B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(ch.out_sig) + ", i32 " +
               std::to_string(ch.row) + ", i8 " + std::to_string(ch.col) + ", float " + uv + ")");
      }
      for (int oi = 0; oi < (int)user_other_idx.size(); oi++) {
        const auto &ch = chans[user_other_idx[oi]];
        const std::string &val = in_other[0][oi];
        B.emit("  call void @dx.op.storeOutput." + ch.suf + "(i32 5, i32 " + std::to_string(ch.out_sig) + ", i32 " +
               std::to_string(ch.row) + ", i8 " + std::to_string(ch.col) + ", " + ch.ty + " " + val + ")");
      }
      if (!cfg.is_quad) {
        B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(ab_sig) + ", i32 0, i8 0, float " + sax + ")");
        B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(ab_sig) + ", i32 0, i8 1, float " + say + ")");
        B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(ab_sig) + ", i32 0, i8 2, float " + sbx + ")");
        B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(ab_sig) + ", i32 0, i8 3, float " + sby + ")");
        B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(zw_sig) + ", i32 0, i8 0, float " + saz + ")");
        B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(zw_sig) + ", i32 0, i8 1, float " + sbz + ")");
        B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(zw_sig) + ", i32 0, i8 2, float " + sainvw + ")");
        B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(zw_sig) + ", i32 0, i8 3, float " + sbinvw + ")");
        B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(bi_sig) + ", i32 0, i8 0, float " + bias_val + ")");
      }
      B.emit("  call void @dx.op.emitStream(i32 97, i8 0)");
    };

    emit_quad_vtx(0, 0);
    emit_quad_vtx(1, 2);
    emit_quad_vtx(2, 1);
    emit_quad_vtx(3, 3);
    B.emit("  call void @dx.op.cutStream(i32 98, i8 0)");
    B.emit("  br label %" + next_lbl);
  }

  B.emit("done:");
  B.emit("  ret void");
  B.emit("}");
  B.emit("");

  auto ty_for_suf = [](const std::string &suf) -> std::string {
    if (suf == "f32") return "float";
    if (suf == "f16") return "half";
    return suf;
  };
  for (const auto &suf : used_load_sufs) {
    B.emit("declare " + ty_for_suf(suf) + " @dx.op.loadInput." + suf + "(i32, i32, i32, i8, i32) #1");
  }
  for (const auto &suf : used_store_sufs) {
    B.emit("declare void @dx.op.storeOutput." + suf + "(i32, i32, i32, i8, " + ty_for_suf(suf) + ") #0");
  }
  B.emit("declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) #1");
  B.emit("declare %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32, %dx.types.Handle, i32) #1");
  B.emit("declare float @dx.op.unary.f32(i32, float) #1");
  if (cfg.is_wireframe || cfg.is_quad) B.emit("declare float @dx.op.binary.f32(i32, float, float) #1");
  B.emit("declare void @dx.op.emitStream(i32, i8) #0");
  B.emit("declare void @dx.op.cutStream(i32, i8) #0");
  B.emit("attributes #0 = { nounwind }");
  B.emit("attributes #1 = { nounwind readnone }");
  B.emit("");

  int nid = 0;
  std::vector<std::string> md;
  auto add_md = [&](const std::string &s) {
    int id = nid++;
    md.push_back("!" + std::to_string(id) + " = !{" + s + "}");
    return id;
  };
  int m_ver = add_md("i32 1, i32 0");
  int m_val = add_md("i32 1, i32 9");
  int m_sm = add_md("!\"gs\", i32 6, i32 0");
  std::unordered_map<std::string, int> idx_cache;
  auto get_idx_md = [&](const std::string &key) {
    auto it = idx_cache.find(key);
    if (it != idx_cache.end()) return it->second;
    std::string b = "i32 0";
    auto bit = ctx.sem_idx_body.find(key);
    if (bit != ctx.sem_idx_body.end()) b = bit->second;
    int id = add_md(b);
    idx_cache[key] = id;
    return id;
  };

  std::vector<std::string> in_refs, out_refs;
  for (const auto &e : ctx.moved_elems) {
    int im = get_idx_md(e.sem_idx);
    int em = add_md("i32 " + std::to_string(e.sig_id) + ", " + e.name + ", i8 " + std::to_string(e.comp_type) +
                    ", i8 " + std::to_string(e.sysval) + ", !" + std::to_string(im) + ", i8 " + std::to_string(e.interp) +
                    ", i32 " + std::to_string(e.rows) + ", i8 " + std::to_string(e.cols) +
                    ", i32 " + std::to_string(e.start_row) + ", i8 " + std::to_string(e.start_col) + ", null");
    in_refs.push_back("!" + std::to_string(em));
  }
  for (const auto &e : out_elems) {
    int im = get_idx_md(e.sem_idx);
    int mask = (1 << std::min(e.cols, 4)) - 1;
    int um = add_md("i32 3, i32 " + std::to_string(mask));
    int em = add_md("i32 " + std::to_string(e.sig_id) + ", " + e.name + ", i8 " + std::to_string(e.comp_type) +
                    ", i8 " + std::to_string(e.sysval) + ", !" + std::to_string(im) + ", i8 " + std::to_string(e.interp) +
                    ", i32 " + std::to_string(e.rows) + ", i8 " + std::to_string(e.cols) +
                    ", i32 " + std::to_string(e.start_row) + ", i8 " + std::to_string(e.start_col) + ", !" + std::to_string(um));
    out_refs.push_back("!" + std::to_string(em));
  }
  int m_in_list = add_md(join_rl_md(in_refs));
  int m_out_list = add_md(join_rl_md(out_refs));
  int m_sigs = add_md("!" + std::to_string(m_in_list) + ", !" + std::to_string(m_out_list) + ", null");
  int m_cb0 = add_md("i32 0, %D3DMTL_SC_CB* undef, !\"D3DMTL_SC_CB\", i32 " +
                     std::to_string(D3DMTL_SIDECAR_SPACE) + ", i32 0, i32 1, i32 256, null");
  int m_cbs = add_md("!" + std::to_string(m_cb0));
  int m_res = add_md("null, null, !" + std::to_string(m_cbs) + ", null");
  int m_gsst = add_md("i32 " + std::to_string(in_prim) + ", i32 " + std::to_string(max_verts) + ", i32 1, i32 5, i32 1");
  int m_props = add_md("i32 1, !" + std::to_string(m_gsst));
  int m_ep = add_md("void ()* @main, !\"main\", !" + std::to_string(m_sigs) + ", !" + std::to_string(m_res) + ", !" + std::to_string(m_props));

  B.emit("!dx.version = !{!" + std::to_string(m_ver) + "}");
  B.emit("!dx.valver = !{!" + std::to_string(m_val) + "}");
  B.emit("!dx.shaderModel = !{!" + std::to_string(m_sm) + "}");
  B.emit("!dx.resources = !{!" + std::to_string(m_res) + "}");
  B.emit("!dx.entryPoints = !{!" + std::to_string(m_ep) + "}");
  for (const auto &ml : md) B.emit(ml);
  return join_rl_lines(B.L);
}

thread_local int g_ps_ab_row = -1;
thread_local int g_ps_zw_row = -1;
thread_local int g_ps_bi_row = -1;

int rewrite_ps_raster_line_ir(std::string &ir, std::string &) {
  if (g_ps_ab_row < 0 || g_ps_zw_row < 0 || g_ps_bi_row < 0) return 0;
  auto lines = split_rl_lines(ir);
  RlMd md;
  if (!parse_rl_md(lines, md)) return 0;
  auto sigs = split_rl_md(md.body[md.sigs_id]);
  if (sigs.empty()) return 0;
  const int in_list_id = parse_rl_ref(sigs[0]);
  auto in_elems = parse_rl_sig(md, in_list_id);

  int pos_sig = -1;
  int max_sig_id = -1;
  std::vector<std::string> new_in_refs;
  for (const auto &e : in_elems) {
    if (e.sig_id > max_sig_id) max_sig_id = e.sig_id;
    if (e.sysval == 3) pos_sig = e.sig_id;
    new_in_refs.push_back("!" + std::to_string(e.md_id));
  }

  int next_md = md.max_id + 1;
  std::vector<std::string> new_md;
  int idx0_md = next_md++;
  new_md.push_back("!" + std::to_string(idx0_md) + " = !{i32 0}");
  if (pos_sig < 0) {
    pos_sig = ++max_sig_id;
    int um = next_md++;
    new_md.push_back("!" + std::to_string(um) + " = !{i32 3, i32 3}");
    int em = next_md++;
    new_md.push_back("!" + std::to_string(em) + " = !{i32 " + std::to_string(pos_sig) +
                     ", !\"SV_Position\", i8 9, i8 3, !" + std::to_string(idx0_md) + ", i8 4, i32 1, i8 4, i32 0, i8 0, !" +
                     std::to_string(um) + "}");
    new_in_refs.push_back("!" + std::to_string(em));
  }
  int ab_sig = ++max_sig_id;
  int zw_sig = ++max_sig_id;
  int bi_sig = ++max_sig_id;
  auto add_in = [&](int sid, const char *name, int cols, int row) {
    int um = next_md++;
    new_md.push_back("!" + std::to_string(um) + " = !{i32 3, i32 " + std::to_string((1 << cols) - 1) + "}");
    int em = next_md++;
    new_md.push_back("!" + std::to_string(em) + " = !{i32 " + std::to_string(sid) + ", !\"" + name +
                     "\", i8 9, i8 0, !" + std::to_string(idx0_md) + ", i8 1, i32 1, i8 " + std::to_string(cols) +
                     ", i32 " + std::to_string(row) + ", i8 0, !" + std::to_string(um) + "}");
    new_in_refs.push_back("!" + std::to_string(em));
  };
  add_in(ab_sig, "__D3DMTL_LN_AB", 4, g_ps_ab_row);
  add_in(zw_sig, "__D3DMTL_LN_ZW", 4, g_ps_zw_row);
  add_in(bi_sig, "__D3DMTL_LN_BI", 1, g_ps_bi_row);

  int new_in_list = next_md++;
  new_md.push_back("!" + std::to_string(new_in_list) + " = !{" + join_rl_md(new_in_refs) + "}");
  sigs[0] = "!" + std::to_string(new_in_list);
  lines[md.line[md.sigs_id]] = "!" + std::to_string(md.sigs_id) + " = !{" + join_rl_md(sigs) + "}";

  size_t def_line = lines.size(), end_line = lines.size();
  for (size_t i = 0; i < lines.size(); i++) {
    if (lines[i].rfind("define ", 0) == 0 && lines[i].find(md.entry_fn + "(") != std::string::npos) {
      def_line = i;
      for (size_t j = i + 1; j < lines.size(); j++) {
        if (lines[j] == "}") { end_line = j; break; }
      }
      break;
    }
  }
  if (def_line >= lines.size() || end_line >= lines.size()) return 0;

  size_t pro_line = end_line;
  for (size_t j = def_line + 1; j < end_line; j++) {
    if (!lines[j].empty() && lines[j][0] == ' ' && lines[j].find(" = alloca ") == std::string::npos) {
      pro_line = j;
      break;
    }
  }
  if (pro_line >= end_line) return 0;

  RlIrBuilder P;
  auto ld_in = [&](int sid, int col, const char *tag) {
    std::string r = P.tmp(tag);
    P.emit("  " + r + " = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(sid) +
           ", i32 0, i8 " + std::to_string(col) + ", i32 undef)");
    return r;
  };
  std::string px = ld_in(pos_sig, 0, "rl_px");
  std::string py = ld_in(pos_sig, 1, "rl_py");
  std::string ax = ld_in(ab_sig, 0, "rl_ax");
  std::string ay = ld_in(ab_sig, 1, "rl_ay");
  std::string bx = ld_in(ab_sig, 2, "rl_bx");
  std::string by = ld_in(ab_sig, 3, "rl_by");
  std::string az = ld_in(zw_sig, 0, "rl_az");
  std::string bz = ld_in(zw_sig, 1, "rl_bz");
  std::string ainvw = ld_in(zw_sig, 2, "rl_aw");
  std::string binvw = ld_in(zw_sig, 3, "rl_bw");
  std::string bias = ld_in(bi_sig, 0, "rl_bi");

  auto to_i64_256 = [&](const std::string &v) {
    std::string rn = P.round_ne(P.fmul(v, rl_f32(256.0f)));
    std::string r = P.tmp("i64_");
    P.emit("  " + r + " = fptosi float " + rn + " to i64");
    return r;
  };
  auto abs_i64 = [&](const std::string &v) {
    std::string neg = P.bin("sub", "i64", "0", v);
    return P.sel("i64", P.icmp("slt", "i64", v, "0"), neg, v);
  };
  std::string axi = to_i64_256(ax), ayi = to_i64_256(ay);
  std::string bxi = to_i64_256(bx), byi = to_i64_256(by);
  std::string cxi = to_i64_256(px), cyi = to_i64_256(py);
  std::string ux = P.bin("sub", "i64", axi, cxi);
  std::string vy = P.bin("sub", "i64", ayi, cyi);
  std::string dx = P.bin("sub", "i64", bxi, axi);
  std::string dy = P.bin("sub", "i64", byi, ayi);
  std::string adx = abs_i64(dx), ady = abs_i64(dy);
  std::string ymaj = P.icmp("sgt", "i64", ady, adx);

  auto emit_pt_in = [&](const std::string &u, const std::string &v) {
    std::string f = P.bin("add", "i64", abs_i64(u), abs_i64(v));
    std::string lt = P.icmp("slt", "i64", f, "128");
    std::string eq = P.icmp("eq", "i64", f, "128");
    std::string vp = P.icmp("sgt", "i64", v, "0");
    std::string vz = P.icmp("eq", "i64", v, "0");
    std::string up = P.icmp("sgt", "i64", u, "0");
    std::string rc = P.bin("and", "i1", ymaj, P.bin("and", "i1", vz, up));
    return P.bin("or", "i1", lt, P.bin("and", "i1", eq, P.bin("or", "i1", vp, rc)));
  };
  std::string in_a = emit_pt_in(ux, vy);
  std::string u1 = P.bin("add", "i64", ux, dx);
  std::string v1 = P.bin("add", "i64", vy, dy);
  std::string in_b = emit_pt_in(u1, v1);

  std::string C = P.bin("sub", "i64", P.bin("mul", "i64", vy, dx), P.bin("mul", "i64", ux, dy));
  std::string aC = abs_i64(C);
  std::string negC = P.bin("sub", "i64", "0", C);

  std::string dx_pos = P.icmp("sgt", "i64", dx, "0");
  std::string dx_nz = P.icmp("ne", "i64", dx, "0");
  std::string pu = P.sel("i64", dx_pos, P.bin("sub", "i64", "0", ux), ux);
  std::string ok_u = P.bin("and", "i1", dx_nz, P.bin("and", "i1", P.icmp("sge", "i64", pu, "0"), P.icmp("sle", "i64", pu, adx)));
  std::string vnum = P.sel("i64", dx_pos, C, negC);
  std::string hu = P.bin("mul", "i64", "128", adx);
  std::string in_u = P.bin("and", "i1", ok_u,
                           P.bin("or", "i1", P.icmp("slt", "i64", aC, hu),
                                 P.bin("and", "i1", P.icmp("eq", "i64", aC, hu), P.icmp("sgt", "i64", vnum, "0"))));

  std::string dy_pos = P.icmp("sgt", "i64", dy, "0");
  std::string dy_nz = P.icmp("ne", "i64", dy, "0");
  std::string pv = P.sel("i64", dy_pos, P.bin("sub", "i64", "0", vy), vy);
  std::string ok_v = P.bin("and", "i1", dy_nz, P.bin("and", "i1", P.icmp("sge", "i64", pv, "0"), P.icmp("sle", "i64", pv, ady)));
  std::string unum = P.sel("i64", dy_pos, negC, C);
  std::string hv = P.bin("mul", "i64", "128", ady);
  std::string in_v = P.bin("and", "i1", ok_v,
                           P.bin("or", "i1", P.icmp("slt", "i64", aC, hv),
                                 P.bin("and", "i1", P.icmp("eq", "i64", aC, hv),
                                       P.bin("and", "i1", ymaj, P.icmp("sgt", "i64", unum, "0")))));

  std::string any_in = P.bin("or", "i1", in_a, P.bin("or", "i1", in_u, in_v));
  std::string hit = P.bin("and", "i1", P.bin("xor", "i1", in_b, "true"), any_in);
  std::string kill = P.bin("xor", "i1", hit, "true");
  P.emit("  call void @dx.op.discard(i32 82, i1 " + kill + ")");

  std::string fdx = P.fsub(bx, ax);
  std::string fdy = P.fsub(by, ay);
  std::string flen2 = P.fadd(P.fmul(fdx, fdx), P.fmul(fdy, fdy));
  std::string ft = P.fdiv(P.fadd(P.fmul(P.fsub(px, ax), fdx), P.fmul(P.fsub(py, ay), fdy)), flen2);
  std::string z_val = P.fadd(P.fadd(az, P.fmul(ft, P.fsub(bz, az))), bias);
  std::string w_val = P.fdiv("1.000000e+00", P.fadd(ainvw, P.fmul(ft, P.fsub(binvw, ainvw))));

  static const std::regex ld_pos_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+float\s+@dx\.op\.loadInput\.f32\(i32\s+4,\s*i32\s+(\d+),\s*i32\s+0,\s*i8\s+([23]),\s*i32\s+([^)]+)\).*$)");
  std::vector<std::string> out_lines;
  out_lines.reserve(lines.size() + P.L.size() + new_md.size() + 8);
  bool has_load_f32_decl = false, has_unary_f32_decl = false, has_discard_decl = false;
  int max_attr = 0;
  static const std::regex attr_re(R"(^attributes\s+#(\d+)\s*=)");
  for (const auto &l : lines) {
    if (l.rfind("declare ", 0) == 0) {
      if (l.find("@dx.op.loadInput.f32(") != std::string::npos) has_load_f32_decl = true;
      if (l.find("@dx.op.unary.f32(") != std::string::npos) has_unary_f32_decl = true;
      if (l.find("@dx.op.discard(") != std::string::npos) has_discard_decl = true;
    }
    std::smatch am;
    if (l.rfind("attributes ", 0) == 0 && std::regex_search(l, am, attr_re)) {
      max_attr = std::max(max_attr, std::atoi(am[1].str().c_str()));
    }
  }

  for (size_t i = 0; i < lines.size(); i++) {
    if (trim_rl(lines[i]).rfind("!dx.viewIdState = ", 0) == 0) continue;
    if (i == pro_line) {
      for (const auto &pl : P.L) out_lines.push_back(pl);
    }
    if (i >= pro_line && i < end_line && lines[i].find("@dx.op.loadInput.f32(") != std::string::npos) {
      std::smatch sm;
      if (std::regex_match(lines[i], sm, ld_pos_re) && std::atoi(sm[3].str().c_str()) == pos_sig) {
        const int col = std::atoi(sm[4].str().c_str());
        out_lines.push_back(sm[1].str() + sm[2].str() + " = fadd float 0.000000e+00, " + (col == 2 ? z_val : w_val));
        continue;
      }
    }
    out_lines.push_back(lines[i]);
  }

  std::string a_nw = "#" + std::to_string(++max_attr);
  std::string a_rn = "#" + std::to_string(++max_attr);
  std::vector<std::string> decls;
  if (!has_load_f32_decl) decls.push_back("declare float @dx.op.loadInput.f32(i32, i32, i32, i8, i32) " + a_rn);
  if (!has_unary_f32_decl) decls.push_back("declare float @dx.op.unary.f32(i32, float) " + a_rn);
  if (!has_discard_decl) decls.push_back("declare void @dx.op.discard(i32, i1) " + a_nw);
  if (!decls.empty()) {
    size_t pos = out_lines.size();
    for (size_t i = 0; i < out_lines.size(); i++) {
      if (out_lines[i].rfind("attributes ", 0) == 0 || out_lines[i].rfind("!", 0) == 0) { pos = i; break; }
    }
    out_lines.insert(out_lines.begin() + (ptrdiff_t)pos, decls.begin(), decls.end());
    size_t apos = out_lines.size();
    for (size_t i = 0; i < out_lines.size(); i++) {
      if (out_lines[i].rfind("!", 0) == 0) { apos = i; break; }
    }
    out_lines.insert(out_lines.begin() + (ptrdiff_t)apos, "attributes " + a_rn + " = { nounwind readnone }");
    out_lines.insert(out_lines.begin() + (ptrdiff_t)apos, "attributes " + a_nw + " = { nounwind }");
  }
  for (const auto &nm : new_md) out_lines.push_back(nm);
  ir = join_rl_lines(out_lines);
  return 1;
}

}

bool dxil_vs_synth_raster_line_gs(
    const void *vs_code, size_t vs_size, const RasterLineConfig &cfg,
    std::vector<uint8_t> *out_vs, std::vector<uint8_t> *out_gs,
    int *out_ab_row, int *out_zw_row, int *out_bi_row,
    std::string &err) {
  if (out_ab_row) *out_ab_row = -1;
  if (out_zw_row) *out_zw_row = -1;
  if (out_bi_row) *out_bi_row = -1;
  if (!vs_code || !vs_size || !out_vs || !out_gs) return false;
  RlVsCtx ctx;
  g_rl_vs_ctx = &ctx;
  int rep = 0;
  bool ok = dxil_transform_ir(vs_code, vs_size, out_vs, &rep, err, rewrite_vs_for_raster_line_ir, "D3D12MTL_DUMP_RL_VS");
  g_rl_vs_ctx = nullptr;
  if (!ok || rep <= 0 || ctx.bad) return false;
  int ab_row = -1, zw_row = -1, bi_row = -1;
  std::string gs_ir = build_raster_line_gs_ir(ctx, cfg, &ab_row, &zw_row, &bi_row);
  if (gs_ir.empty()) return false;
  if (const char *dump = getenv("D3D12MTL_DUMP_RL_GS")) {
    if (FILE *f = fopen(dump, "w")) { fwrite(gs_ir.data(), 1, gs_ir.size(), f); fclose(f); }
  }
  if (!dxil_assemble_ir(gs_ir, out_gs, err)) return false;
  if (out_ab_row) *out_ab_row = ab_row;
  if (out_zw_row) *out_zw_row = zw_row;
  if (out_bi_row) *out_bi_row = bi_row;
  return true;
}

thread_local uint64_t g_ps_np_mask = 0;

int scan_ps_nopersp_ir(std::string &ir, std::string &) {
  auto lines = split_rl_lines(ir);
  RlMd md;
  if (!parse_rl_md(lines, md)) return 0;
  auto sigs = split_rl_md(md.body[md.sigs_id]);
  if (sigs.empty()) return 0;
  const int in_list_id = parse_rl_ref(sigs[0]);
  auto in_elems = parse_rl_sig(md, in_list_id);
  uint64_t mask = 0;
  for (const auto &e : in_elems) {
    if (e.sysval == 0 && e.start_row >= 0 && (e.interp == 4 || e.interp == 5 || e.interp == 7)) {
      for (int r = 0; r < e.rows; r++) {
        int rr = e.start_row + r;
        if (rr >= 0 && rr < 64) mask |= (1ull << rr);
      }
    }
  }
  g_ps_np_mask = mask;
  return 0;
}

uint64_t dxil_ps_nopersp_rows(const void *ps_code, size_t ps_size) {
  if (!ps_code || !ps_size) return 0;
  g_ps_np_mask = 0;
  std::vector<uint8_t> dummy;
  int rep = 0;
  std::string err;
  dxil_transform_ir(ps_code, ps_size, &dummy, &rep, err, scan_ps_nopersp_ir, nullptr);
  return g_ps_np_mask;
}

bool dxil_ps_patch_raster_line(
    const void *ps_code, size_t ps_size, int ab_row, int zw_row, int bi_row,
    std::vector<uint8_t> *out_ps, std::string &err) {
  if (!ps_code || !ps_size || !out_ps || ab_row < 0 || zw_row < 0 || bi_row < 0) return false;
  g_ps_ab_row = ab_row;
  g_ps_zw_row = zw_row;
  g_ps_bi_row = bi_row;
  int rep = 0;
  bool ok = dxil_transform_ir(ps_code, ps_size, out_ps, &rep, err, rewrite_ps_raster_line_ir, "D3D12MTL_DUMP_RL_PS");
  g_ps_ab_row = -1;
  g_ps_zw_row = -1;
  g_ps_bi_row = -1;
  return ok && rep > 0;
}

}
