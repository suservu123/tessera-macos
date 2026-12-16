#include "dxil_conservative.hpp"
#include "../../include/d3d12mtl_sidecar.h"

#include <algorithm>
#include <cmath>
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

std::string cr_f32(float v) {
  if (v == 0.0f) return "0.000000e+00";
  double d = (double)v;
  uint64_t bits = 0;
  std::memcpy(&bits, &d, 8);
  char buf[32];
  std::snprintf(buf, sizeof(buf), "0x%016llX", (unsigned long long)bits);
  return buf;
}

std::vector<std::string> split_cr_lines(const std::string &s) {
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

std::string join_cr_lines(const std::vector<std::string> &v) {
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

std::string trim_cr(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_cr_md(const std::string &body) {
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
        fields.push_back(trim_cr(body.substr(start, i - start)));
        start = i + 1;
      }
    }
  }
  if (start <= body.size()) fields.push_back(trim_cr(body.substr(start)));
  return fields;
}

std::string join_cr_md(const std::vector<std::string> &fields) {
  std::string r;
  for (size_t i = 0; i < fields.size(); i++) {
    if (i) r += ", ";
    r += fields[i];
  }
  return r;
}

int parse_cr_ref(const std::string &s) {
  size_t p = s.find('!');
  if (p == std::string::npos || p + 1 >= s.size() || s[p + 1] < '0' || s[p + 1] > '9') return -1;
  return std::atoi(s.c_str() + p + 1);
}

int parse_cr_int(const std::string &s, int def = 0) {
  size_t p = s.find_last_of(' ');
  const char *c = (p == std::string::npos) ? s.c_str() : s.c_str() + p + 1;
  if ((*c >= '0' && *c <= '9') || *c == '-') return std::atoi(c);
  return def;
}

void cr_comp_ty(int ct, std::string &ty, std::string &suf) {
  switch (ct) {
  case 1: ty = "i1"; suf = "i1"; break;
  case 2: case 3: ty = "i16"; suf = "i16"; break;
  case 4: case 5: ty = "i32"; suf = "i32"; break;
  case 6: case 7: ty = "i64"; suf = "i64"; break;
  case 8: ty = "half"; suf = "f16"; break;
  case 10: ty = "double"; suf = "f64"; break;
  default: ty = "float"; suf = "f32"; break;
  }
}

struct CrSigElem {
  int md_id = -1;
  int sig_id = -1;
  std::string name;
  int comp_type = 9;
  int sysval = 0;
  std::string sem_idx;
  int interp = 2;
  int rows = 1;
  int cols = 4;
  int start_row = -1;
  int start_col = -1;
  std::string extra = "null";
};

struct CrMd {
  std::map<int, std::string> body;
  std::map<int, size_t> line;
  int max_id = 0;
  int ep_id = -1;
  int sigs_id = -1;
  int res_root_id = -1;
  int sm_id = -1;
  int sm_minor = 0;
  std::string entry_fn;
};

bool parse_cr_md(const std::vector<std::string> &lines, CrMd &md) {
  static const std::regex node_re(R"(^!(\d+)\s*=\s*!\{(.*)\}\s*$)");
  static const std::regex ep_re(R"(^!dx\.entryPoints\s*=\s*!\{!(\d+)\})");
  static const std::regex res_re(R"(^!dx\.resources\s*=\s*!\{!(\d+)\})");
  static const std::regex sm_re(R"(^!dx\.shaderModel\s*=\s*!\{!(\d+)\})");
  for (size_t i = 0; i < lines.size(); i++) {
    const auto &l = lines[i];
    std::smatch sm;
    if (l.rfind("!dx.entryPoints", 0) == 0 && std::regex_search(l, sm, ep_re)) md.ep_id = std::atoi(sm[1].str().c_str());
    else if (l.rfind("!dx.resources", 0) == 0 && std::regex_search(l, sm, res_re)) md.res_root_id = std::atoi(sm[1].str().c_str());
    else if (l.rfind("!dx.shaderModel", 0) == 0 && std::regex_search(l, sm, sm_re)) md.sm_id = std::atoi(sm[1].str().c_str());
    else if (!l.empty() && l[0] == '!' && std::regex_match(l, sm, node_re)) {
      int id = std::atoi(sm[1].str().c_str());
      if (id > md.max_id) md.max_id = id;
      md.body[id] = sm[2].str();
      md.line[id] = i;
    }
  }
  if (md.sm_id >= 0 && md.body.count(md.sm_id)) {
    auto smf = split_cr_md(md.body[md.sm_id]);
    if (smf.size() >= 3) md.sm_minor = parse_cr_int(smf[2], 0);
  }
  if (md.ep_id < 0 || !md.body.count(md.ep_id)) return false;
  auto epf = split_cr_md(md.body[md.ep_id]);
  if (epf.size() < 5) return false;
  size_t at = epf[0].find('@');
  if (at != std::string::npos) {
    size_t end = epf[0].find_first_of(" \t,)", at + 1);
    md.entry_fn = epf[0].substr(at, end == std::string::npos ? std::string::npos : end - at);
  }
  md.sigs_id = parse_cr_ref(epf[2]);
  return !md.entry_fn.empty() && md.sigs_id >= 0 && md.body.count(md.sigs_id) > 0;
}

std::vector<CrSigElem> parse_cr_sig(const CrMd &md, int list_id) {
  std::vector<CrSigElem> out;
  if (list_id < 0 || !md.body.count(list_id)) return out;
  for (const auto &tok : split_cr_md(md.body.at(list_id))) {
    int id = parse_cr_ref(tok);
    if (id < 0 || !md.body.count(id)) continue;
    auto f = split_cr_md(md.body.at(id));
    if (f.size() < 11) continue;
    CrSigElem e;
    e.md_id = id;
    e.sig_id = parse_cr_int(f[0], -1);
    e.name = f[1];
    e.comp_type = parse_cr_int(f[2], 9);
    e.sysval = parse_cr_int(f[3], 0);
    e.sem_idx = f[4];
    e.interp = parse_cr_int(f[5], 2);
    e.rows = parse_cr_int(f[6], 1);
    e.cols = parse_cr_int(f[7], 4);
    e.start_row = parse_cr_int(f[8], -1);
    e.start_col = parse_cr_int(f[9], -1);
    e.extra = f[10];
    out.push_back(std::move(e));
  }
  return out;
}

struct CrIr {
  std::vector<std::string> L;
  std::string pfx;
  int id = 0;
  explicit CrIr(std::string p = "cr_") : pfx(std::move(p)) {}
  std::string tmp(const char *t = "v") { return "%" + pfx + t + std::to_string(++id); }
  std::string lbl(const char *t) { return pfx + t + std::to_string(++id); }
  void emit(const std::string &s) { L.push_back(s); }
  std::string bin(const char *op, const char *ty, const std::string &a, const std::string &b) {
    std::string r = tmp();
    emit("  " + r + " = " + op + " " + ty + " " + a + ", " + b);
    return r;
  }
  std::string fadd(const std::string &a, const std::string &b) { return bin("fadd", "float", a, b); }
  std::string fsub(const std::string &a, const std::string &b) { return bin("fsub", "float", a, b); }
  std::string fmul(const std::string &a, const std::string &b) { return bin("fmul", "float", a, b); }
  std::string fdiv(const std::string &a, const std::string &b) { return bin("fdiv", "float", a, b); }
  std::string fcmp(const char *cc, const std::string &a, const std::string &b) {
    std::string r = tmp("fc");
    emit("  " + r + " = fcmp " + cc + " float " + a + ", " + b);
    return r;
  }
  std::string icmp(const char *cc, const char *ty, const std::string &a, const std::string &b) {
    std::string r = tmp("ic");
    emit("  " + r + " = icmp " + cc + " " + ty + " " + a + ", " + b);
    return r;
  }
  std::string sel(const char *ty, const std::string &c, const std::string &a, const std::string &b) {
    std::string r = tmp("sl");
    emit("  " + r + " = select i1 " + c + ", " + ty + " " + a + ", " + ty + " " + b);
    return r;
  }
  std::string fabs(const std::string &a) {
    std::string r = tmp("ab");
    emit("  " + r + " = call float @dx.op.unary.f32(i32 6, float " + a + ")");
    return r;
  }
  std::string round_ne(const std::string &a) {
    std::string r = tmp("rn");
    emit("  " + r + " = call float @dx.op.unary.f32(i32 26, float " + a + ")");
    return r;
  }
  std::string snap256(const std::string &a) {
    return fmul(round_ne(fmul(a, cr_f32(256.0f))), cr_f32(1.0f / 256.0f));
  }
};

struct CrHullAlloca {
  std::string poly_a, poly_b, poly_cnt;
  std::string fx, fy, sx, sy, px, py, eq;
  std::string hx, hy, hcnt;
  std::string iter_i, iter_k, iter_q, out_n;
  int n_poly_f = 4;
};

void emit_cr_hull_allocas(CrIr &B, CrHullAlloca &A, int num_clips) {
  A.n_poly_f = 4 + num_clips;
  const std::string pt = "[16 x [" + std::to_string(A.n_poly_f) + " x float]]";
  A.poly_a = B.tmp("pa"); B.emit("  " + A.poly_a + " = alloca " + pt);
  A.poly_b = B.tmp("pb"); B.emit("  " + A.poly_b + " = alloca " + pt);
  A.poly_cnt = B.tmp("pc"); B.emit("  " + A.poly_cnt + " = alloca i32");
  A.fx = B.tmp("fx"); B.emit("  " + A.fx + " = alloca [16 x float]");
  A.fy = B.tmp("fy"); B.emit("  " + A.fy + " = alloca [16 x float]");
  A.sx = B.tmp("sx"); B.emit("  " + A.sx + " = alloca [16 x float]");
  A.sy = B.tmp("sy"); B.emit("  " + A.sy + " = alloca [16 x float]");
  A.px = B.tmp("px"); B.emit("  " + A.px + " = alloca [16 x float]");
  A.py = B.tmp("py"); B.emit("  " + A.py + " = alloca [16 x float]");
  A.eq = B.tmp("eq"); B.emit("  " + A.eq + " = alloca [16 x i32]");
  A.hx = B.tmp("hx"); B.emit("  " + A.hx + " = alloca [16 x float]");
  A.hy = B.tmp("hy"); B.emit("  " + A.hy + " = alloca [16 x float]");
  A.hcnt = B.tmp("hc"); B.emit("  " + A.hcnt + " = alloca i32");
  A.iter_i = B.tmp("ii"); B.emit("  " + A.iter_i + " = alloca i32");
  A.iter_k = B.tmp("ik"); B.emit("  " + A.iter_k + " = alloca i32");
  A.iter_q = B.tmp("iq"); B.emit("  " + A.iter_q + " = alloca i32");
  A.out_n = B.tmp("on"); B.emit("  " + A.out_n + " = alloca i32");
}

struct CrHullOut {
  std::string hcnt_val;
  std::string is_degen;
  std::string want_cw;
  std::string cof[3][3];
  std::string inv_det;
  std::string degen_z;
};

void emit_cr_hull_compute(
    CrIr &B, const CrHullAlloca &A, const ConservativeConfig &cfg,
    const std::string vpos[3][4],
    const std::vector<std::string> vclip[3],
    const std::vector<std::string> vcull[3],
    const std::string &vp_x, const std::string &vp_y,
    const std::string &vp_w, const std::string &vp_h,
    const std::string &skip_lbl,
    CrHullOut &O) {
  const int num_clips = (int)vclip[0].size();
  const int n_pf = A.n_poly_f;
  const std::string pt = "[16 x [" + std::to_string(n_pf) + " x float]]";
  std::string vp_hw = B.fmul(vp_w, cr_f32(0.5f));
  std::string vp_hh = B.fmul(vp_h, cr_f32(0.5f));

  std::string disc = B.bin("or", "i1", B.fcmp("oeq", vp_w, "0.000000e+00"), B.fcmp("oeq", vp_h, "0.000000e+00"));
  std::string all_w_le0 = "true";
  for (int v = 0; v < 3; v++) {
    for (int c = 0; c < 4; c++) disc = B.bin("or", "i1", disc, B.fcmp("uno", vpos[v][c], vpos[v][c]));
    all_w_le0 = B.bin("and", "i1", all_w_le0, B.fcmp("ule", vpos[v][3], "0.000000e+00"));
    for (int ci = 0; ci < num_clips; ci++) {
      disc = B.bin("or", "i1", disc, B.fcmp("uno", vclip[v][ci], vclip[v][ci]));
    }
  }
  disc = B.bin("or", "i1", disc, all_w_le0);
  for (size_t ki = 0; ki < vcull[0].size(); ki++) {
    std::string all_out = "true";
    for (int v = 0; v < 3; v++) {
      all_out = B.bin("and", "i1", all_out, B.fcmp("ult", vcull[v][ki], "0.000000e+00"));
    }
    disc = B.bin("or", "i1", disc, all_out);
  }
  std::string l_clip = B.lbl("clip");
  B.emit("  br i1 " + disc + ", label %" + skip_lbl + ", label %" + l_clip);
  B.emit(l_clip + ":");

  for (int v = 0; v < 3; v++) {
    for (int f = 0; f < n_pf; f++) {
      std::string val = (f < 4) ? vpos[v][f] : vclip[v][f - 4];
      std::string g = B.tmp("g");
      B.emit("  " + g + " = getelementptr inbounds " + pt + ", " + pt + "* " + A.poly_a +
             ", i32 0, i32 " + std::to_string(v) + ", i32 " + std::to_string(f));
      B.emit("  store float " + val + ", float* " + g);
    }
  }
  B.emit("  store i32 3, i32* " + A.poly_cnt);

  auto eval_plane = [&](int p, const std::string &x, const std::string &y, const std::string &z,
                        const std::string &w, const std::vector<std::string> &cl) -> std::string {
    if (p == 0) return B.fsub(w, cr_f32(1e-6f));
    std::string gw = B.fmul(w, cr_f32(1.125f));
    if (p == 1) return B.fsub(gw, x);
    if (p == 2) return B.fadd(gw, x);
    if (p == 3) return B.fsub(gw, y);
    if (p == 4) return B.fadd(gw, y);
    if (cfg.depth_clip) {
      if (p == 5) return z;
      if (p == 6) return B.fsub(w, z);
      return cl[p - 7];
    }
    return cl[p - 5];
  };

  const int n_planes = 5 + (cfg.depth_clip ? 2 : 0) + num_clips;
  std::string cur_src = A.poly_a, cur_dst = A.poly_b;
  for (int p = 0; p < n_planes; p++) {
    std::string lp_h = B.lbl("plh"), lp_b = B.lbl("plb"), lp_d = B.lbl("pld");
    std::string lp_ka = B.lbl("pka"), lp_cr = B.lbl("pcr"), lp_ix = B.lbl("pix"), lp_nx = B.lbl("pnx");
    std::string cn = B.tmp("cn");
    B.emit("  " + cn + " = load i32, i32* " + A.poly_cnt);
    B.emit("  store i32 0, i32* " + A.out_n);
    B.emit("  store i32 0, i32* " + A.iter_i);
    B.emit("  br i1 " + B.icmp("sgt", "i32", cn, "0") + ", label %" + lp_h + ", label %" + lp_d);
    B.emit(lp_h + ":");
    std::string iv = B.tmp("iv");
    B.emit("  " + iv + " = load i32, i32* " + A.iter_i);
    B.emit("  br i1 " + B.icmp("slt", "i32", iv, cn) + ", label %" + lp_b + ", label %" + lp_d);
    B.emit(lp_b + ":");
    std::string iv1 = B.bin("add", "i32", iv, "1");
    std::string jv = B.sel("i32", B.icmp("slt", "i32", iv1, cn), iv1, "0");
    std::vector<std::string> fa(n_pf), fb(n_pf);
    for (int f = 0; f < n_pf; f++) {
      std::string ga = B.tmp("ga"), gb = B.tmp("gb");
      fa[f] = B.tmp("fa"); fb[f] = B.tmp("fb");
      B.emit("  " + ga + " = getelementptr inbounds " + pt + ", " + pt + "* " + cur_src + ", i32 0, i32 " + iv + ", i32 " + std::to_string(f));
      B.emit("  " + fa[f] + " = load float, float* " + ga);
      B.emit("  " + gb + " = getelementptr inbounds " + pt + ", " + pt + "* " + cur_src + ", i32 0, i32 " + jv + ", i32 " + std::to_string(f));
      B.emit("  " + fb[f] + " = load float, float* " + gb);
    }
    std::vector<std::string> ca(fa.begin() + 4, fa.end()), cb(fb.begin() + 4, fb.end());
    std::string da = eval_plane(p, fa[0], fa[1], fa[2], fa[3], ca);
    std::string db = eval_plane(p, fb[0], fb[1], fb[2], fb[3], cb);
    std::string a_in = B.fcmp("oge", da, "0.000000e+00");
    std::string b_in = B.fcmp("oge", db, "0.000000e+00");
    std::string cross = B.bin("xor", "i1", a_in, b_in);
    B.emit("  br i1 " + a_in + ", label %" + lp_ka + ", label %" + lp_cr);
    B.emit(lp_ka + ":");
    std::string oc0 = B.tmp("oc");
    B.emit("  " + oc0 + " = load i32, i32* " + A.out_n);
    std::string room0 = B.icmp("slt", "i32", oc0, "15");
    std::string slot0 = B.sel("i32", room0, oc0, "15");
    for (int f = 0; f < n_pf; f++) {
      std::string gd = B.tmp("gd");
      B.emit("  " + gd + " = getelementptr inbounds " + pt + ", " + pt + "* " + cur_dst + ", i32 0, i32 " + slot0 + ", i32 " + std::to_string(f));
      B.emit("  store float " + fa[f] + ", float* " + gd);
    }
    B.emit("  store i32 " + B.sel("i32", room0, B.bin("add", "i32", oc0, "1"), oc0) + ", i32* " + A.out_n);
    B.emit("  br label %" + lp_cr);
    B.emit(lp_cr + ":");
    B.emit("  br i1 " + cross + ", label %" + lp_ix + ", label %" + lp_nx);
    B.emit(lp_ix + ":");
    std::string near_a = B.fcmp("ole", B.fabs(da), B.fabs(db));
    std::string ta = B.fdiv(da, B.fsub(da, db));
    std::string tb = B.fdiv(db, B.fsub(db, da));
    std::string oc1 = B.tmp("oc");
    B.emit("  " + oc1 + " = load i32, i32* " + A.out_n);
    std::string room1 = B.icmp("slt", "i32", oc1, "15");
    std::string slot1 = B.sel("i32", room1, oc1, "15");
    for (int f = 0; f < n_pf; f++) {
      std::string pa_v = B.fadd(fa[f], B.fmul(ta, B.fsub(fb[f], fa[f])));
      std::string pb_v = B.fadd(fb[f], B.fmul(tb, B.fsub(fa[f], fb[f])));
      std::string eq_ab = B.fcmp("oeq", fa[f], fb[f]);
      std::string ix_v = B.sel("float", eq_ab, fa[f], B.sel("float", near_a, pa_v, pb_v));
      std::string gd = B.tmp("gd");
      B.emit("  " + gd + " = getelementptr inbounds " + pt + ", " + pt + "* " + cur_dst + ", i32 0, i32 " + slot1 + ", i32 " + std::to_string(f));
      B.emit("  store float " + ix_v + ", float* " + gd);
    }
    B.emit("  store i32 " + B.sel("i32", room1, B.bin("add", "i32", oc1, "1"), oc1) + ", i32* " + A.out_n);
    B.emit("  br label %" + lp_nx);
    B.emit(lp_nx + ":");
    B.emit("  store i32 " + B.bin("add", "i32", iv, "1") + ", i32* " + A.iter_i);
    B.emit("  br label %" + lp_h);
    B.emit(lp_d + ":");
    std::string ncnt = B.tmp("nc");
    B.emit("  " + ncnt + " = load i32, i32* " + A.out_n);
    B.emit("  store i32 " + ncnt + ", i32* " + A.poly_cnt);
    std::swap(cur_src, cur_dst);
  }

  std::string pn = B.tmp("pn");
  B.emit("  " + pn + " = load i32, i32* " + A.poly_cnt);
  std::string l_proj = B.lbl("proj");
  B.emit("  br i1 " + B.icmp("sgt", "i32", pn, "0") + ", label %" + l_proj + ", label %" + skip_lbl);
  B.emit(l_proj + ":");

  std::string l_ph = B.lbl("prh"), l_pb = B.lbl("prb"), l_pd = B.lbl("prd");
  B.emit("  store i32 0, i32* " + A.iter_i);
  B.emit("  br label %" + l_ph);
  B.emit(l_ph + ":");
  std::string pi = B.tmp("pi");
  B.emit("  " + pi + " = load i32, i32* " + A.iter_i);
  B.emit("  br i1 " + B.icmp("slt", "i32", pi, pn) + ", label %" + l_pb + ", label %" + l_pd);
  B.emit(l_pb + ":");
  std::string vx_l = B.tmp("vx"), vy_l = B.tmp("vy"), vw_l = B.tmp("vw");
  std::string gx = B.tmp("gx"), gy = B.tmp("gy"), gw = B.tmp("gw");
  B.emit("  " + gx + " = getelementptr inbounds " + pt + ", " + pt + "* " + cur_src + ", i32 0, i32 " + pi + ", i32 0");
  B.emit("  " + vx_l + " = load float, float* " + gx);
  B.emit("  " + gy + " = getelementptr inbounds " + pt + ", " + pt + "* " + cur_src + ", i32 0, i32 " + pi + ", i32 1");
  B.emit("  " + vy_l + " = load float, float* " + gy);
  B.emit("  " + gw + " = getelementptr inbounds " + pt + ", " + pt + "* " + cur_src + ", i32 0, i32 " + pi + ", i32 3");
  B.emit("  " + vw_l + " = load float, float* " + gw);
  std::string fx_v = B.fadd(B.fmul(B.fadd(B.fdiv(vx_l, vw_l), "1.000000e+00"), vp_hw), vp_x);
  std::string fy_v = B.fadd(B.fmul(B.fsub("1.000000e+00", B.fdiv(vy_l, vw_l)), vp_hh), vp_y);
  std::string sx_v = B.snap256(fx_v);
  std::string sy_v = B.snap256(fy_v);
  auto st_arr = [&](const std::string &arr, const std::string &idx, const std::string &val) {
    std::string g = B.tmp("ga");
    B.emit("  " + g + " = getelementptr inbounds [16 x float], [16 x float]* " + arr + ", i32 0, i32 " + idx);
    B.emit("  store float " + val + ", float* " + g);
  };
  auto ld_arr = [&](const std::string &arr, const std::string &idx) {
    std::string g = B.tmp("ga"), r = B.tmp("ld");
    B.emit("  " + g + " = getelementptr inbounds [16 x float], [16 x float]* " + arr + ", i32 0, i32 " + idx);
    B.emit("  " + r + " = load float, float* " + g);
    return r;
  };
  st_arr(A.fx, pi, fx_v);
  st_arr(A.fy, pi, fy_v);
  st_arr(A.sx, pi, sx_v);
  st_arr(A.sy, pi, sy_v);
  B.emit("  store i32 " + B.bin("add", "i32", pi, "1") + ", i32* " + A.iter_i);
  B.emit("  br label %" + l_ph);
  B.emit(l_pd + ":");

  std::string gp0z = B.tmp("gz"), gp0w = B.tmp("gw"), p0z = B.tmp("pz"), p0w = B.tmp("pw");
  B.emit("  " + gp0z + " = getelementptr inbounds " + pt + ", " + pt + "* " + cur_src + ", i32 0, i32 0, i32 2");
  B.emit("  " + p0z + " = load float, float* " + gp0z);
  B.emit("  " + gp0w + " = getelementptr inbounds " + pt + ", " + pt + "* " + cur_src + ", i32 0, i32 0, i32 3");
  B.emit("  " + p0w + " = load float, float* " + gp0w);
  std::string v0w_pos = B.fcmp("ogt", vpos[0][3], "0.000000e+00");
  std::string safe_v0w = B.sel("float", v0w_pos, vpos[0][3], "1.000000e+00");
  O.degen_z = B.sel("float", v0w_pos, B.fdiv(vpos[0][2], safe_v0w), B.fdiv(p0z, p0w));

  std::string l_ah = B.lbl("arh"), l_ab = B.lbl("arb"), l_ad = B.lbl("ard");
  B.emit("  br label %" + l_ah);
  B.emit(l_ah + ":");
  std::string ai = B.tmp("ai"), fa_acc = B.tmp("fa"), sa_acc = B.tmp("sa");
  std::string ai_n = B.tmp("ain"), fa_n = B.tmp("fan"), sa_n = B.tmp("san");
  B.emit("  " + ai + " = phi i32 [ 0, %" + l_pd + " ], [ " + ai_n + ", %" + l_ab + " ]");
  B.emit("  " + fa_acc + " = phi float [ 0.000000e+00, %" + l_pd + " ], [ " + fa_n + ", %" + l_ab + " ]");
  B.emit("  " + sa_acc + " = phi float [ 0.000000e+00, %" + l_pd + " ], [ " + sa_n + ", %" + l_ab + " ]");
  B.emit("  br i1 " + B.icmp("slt", "i32", ai, pn) + ", label %" + l_ab + ", label %" + l_ad);
  B.emit(l_ab + ":");
  std::string ai1 = B.bin("add", "i32", ai, "1");
  std::string aj = B.sel("i32", B.icmp("slt", "i32", ai1, pn), ai1, "0");
  std::string fxi = ld_arr(A.fx, ai), fyi = ld_arr(A.fy, ai), fxj = ld_arr(A.fx, aj), fyj = ld_arr(A.fy, aj);
  std::string sxi = ld_arr(A.sx, ai), syi = ld_arr(A.sy, ai), sxj = ld_arr(A.sx, aj), syj = ld_arr(A.sy, aj);
  std::string fterm = B.fsub(B.fmul(fxi, fyj), B.fmul(fxj, fyi));
  std::string sterm = B.fsub(B.fmul(sxi, syj), B.fmul(sxj, syi));
  B.emit("  " + fa_n + " = fadd float " + fa_acc + ", " + fterm);
  B.emit("  " + sa_n + " = fadd float " + sa_acc + ", " + sterm);
  B.emit("  " + ai_n + " = add i32 " + ai + ", 1");
  B.emit("  br label %" + l_ah);
  B.emit(l_ad + ":");

  O.cof[0][0] = B.fsub(B.fmul(vpos[1][1], vpos[2][3]), B.fmul(vpos[2][1], vpos[1][3]));
  O.cof[0][1] = B.fsub(B.fmul(vpos[2][0], vpos[1][3]), B.fmul(vpos[1][0], vpos[2][3]));
  O.cof[0][2] = B.fsub(B.fmul(vpos[1][0], vpos[2][1]), B.fmul(vpos[2][0], vpos[1][1]));
  O.cof[1][0] = B.fsub(B.fmul(vpos[2][1], vpos[0][3]), B.fmul(vpos[0][1], vpos[2][3]));
  O.cof[1][1] = B.fsub(B.fmul(vpos[0][0], vpos[2][3]), B.fmul(vpos[2][0], vpos[0][3]));
  O.cof[1][2] = B.fsub(B.fmul(vpos[2][0], vpos[0][1]), B.fmul(vpos[0][0], vpos[2][1]));
  O.cof[2][0] = B.fsub(B.fmul(vpos[0][1], vpos[1][3]), B.fmul(vpos[1][1], vpos[0][3]));
  O.cof[2][1] = B.fsub(B.fmul(vpos[1][0], vpos[0][3]), B.fmul(vpos[0][0], vpos[1][3]));
  O.cof[2][2] = B.fsub(B.fmul(vpos[0][0], vpos[1][1]), B.fmul(vpos[1][0], vpos[0][1]));
  std::string det = B.fadd(B.fadd(B.fmul(vpos[0][0], O.cof[0][0]), B.fmul(vpos[1][0], O.cof[1][0])),
                           B.fmul(vpos[2][0], O.cof[2][0]));
  std::string det_zero = B.fcmp("oeq", det, "0.000000e+00");
  std::string safe_det = B.sel("float", det_zero, "1.000000e+00", det);
  O.inv_det = B.fdiv("1.000000e+00", safe_det);

  std::string sa_zero = B.fcmp("oeq", sa_acc, "0.000000e+00");
  O.is_degen = B.bin("or", "i1", sa_zero, det_zero);
  std::string sa_neg = B.fcmp("olt", sa_acc, "0.000000e+00");
  std::string dir_front = cfg.ccw ? sa_neg : B.bin("xor", "i1", sa_neg, "true");
  std::string front = B.bin("and", "i1", B.bin("xor", "i1", O.is_degen, "true"), dir_front);
  O.want_cw = cfg.ccw ? B.bin("xor", "i1", front, "true") : front;

  std::string l_cull_ok = B.lbl("cok");
  if (cfg.cull_mode == 1u) {
    B.emit("  br i1 " + front + ", label %" + skip_lbl + ", label %" + l_cull_ok);
    B.emit(l_cull_ok + ":");
  } else if (cfg.cull_mode == 2u) {
    B.emit("  br i1 " + front + ", label %" + l_cull_ok + ", label %" + skip_lbl);
    B.emit(l_cull_ok + ":");
  }

  std::string fa_zero = B.fcmp("oeq", fa_acc, "0.000000e+00");
  std::string l_flat = B.lbl("flat"), l_poly = B.lbl("poly"), l_mk = B.lbl("mink");
  std::string l_pt = B.lbl("pt"), l_hdone = B.lbl("hdn");
  B.emit("  br i1 " + fa_zero + ", label %" + l_flat + ", label %" + l_poly);

  B.emit(l_flat + ":");
  std::string f0x = ld_arr(A.fx, "0"), f0y = ld_arr(A.fy, "0");
  std::string l_fh = B.lbl("fh"), l_fb = B.lbl("fb"), l_fd = B.lbl("fd");
  B.emit("  br label %" + l_fh);
  B.emit(l_fh + ":");
  std::string fi = B.tmp("fi"), mnx = B.tmp("mnx"), mny = B.tmp("mny"), mxx = B.tmp("mxx"), mxy = B.tmp("mxy");
  std::string fi_n = B.tmp("fin"), mnx_n = B.tmp("mnxn"), mny_n = B.tmp("mnyn"), mxx_n = B.tmp("mxxn"), mxy_n = B.tmp("mxyn");
  B.emit("  " + fi + " = phi i32 [ 1, %" + l_flat + " ], [ " + fi_n + ", %" + l_fb + " ]");
  B.emit("  " + mnx + " = phi float [ " + f0x + ", %" + l_flat + " ], [ " + mnx_n + ", %" + l_fb + " ]");
  B.emit("  " + mny + " = phi float [ " + f0y + ", %" + l_flat + " ], [ " + mny_n + ", %" + l_fb + " ]");
  B.emit("  " + mxx + " = phi float [ " + f0x + ", %" + l_flat + " ], [ " + mxx_n + ", %" + l_fb + " ]");
  B.emit("  " + mxy + " = phi float [ " + f0y + ", %" + l_flat + " ], [ " + mxy_n + ", %" + l_fb + " ]");
  B.emit("  br i1 " + B.icmp("slt", "i32", fi, pn) + ", label %" + l_fb + ", label %" + l_fd);
  B.emit(l_fb + ":");
  std::string cx_l = ld_arr(A.fx, fi), cy_l = ld_arr(A.fy, fi);
  std::string lt_mn = B.bin("or", "i1", B.fcmp("olt", cx_l, mnx),
                            B.bin("and", "i1", B.fcmp("oeq", cx_l, mnx), B.fcmp("olt", cy_l, mny)));
  std::string gt_mx = B.bin("or", "i1", B.fcmp("ogt", cx_l, mxx),
                            B.bin("and", "i1", B.fcmp("oeq", cx_l, mxx), B.fcmp("ogt", cy_l, mxy)));
  B.emit("  " + mnx_n + " = select i1 " + lt_mn + ", float " + cx_l + ", float " + mnx);
  B.emit("  " + mny_n + " = select i1 " + lt_mn + ", float " + cy_l + ", float " + mny);
  B.emit("  " + mxx_n + " = select i1 " + gt_mx + ", float " + cx_l + ", float " + mxx);
  B.emit("  " + mxy_n + " = select i1 " + gt_mx + ", float " + cy_l + ", float " + mxy);
  B.emit("  " + fi_n + " = add i32 " + fi + ", 1");
  B.emit("  br label %" + l_fh);
  B.emit(l_fd + ":");
  st_arr(A.px, "0", mnx); st_arr(A.py, "0", mny);
  st_arr(A.px, "1", mxx); st_arr(A.py, "1", mxy);
  std::string is_pt_f = B.bin("and", "i1", B.fcmp("oeq", mnx, mxx), B.fcmp("oeq", mny, mxy));
  B.emit("  store i32 " + B.sel("i32", is_pt_f, "1", "2") + ", i32* " + A.out_n);
  B.emit("  br i1 " + is_pt_f + ", label %" + l_pt + ", label %" + l_mk);

  B.emit(l_poly + ":");
  std::string rev_p = B.fcmp("olt", fa_acc, "0.000000e+00");
  B.emit("  store i32 0, i32* " + A.out_n);
  B.emit("  store i32 0, i32* " + A.iter_i);
  std::string l_dh = B.lbl("dh"), l_db = B.lbl("db"), l_dk = B.lbl("dk"), l_dn = B.lbl("dn"), l_dd = B.lbl("dd");
  B.emit("  br label %" + l_dh);
  B.emit(l_dh + ":");
  std::string di = B.tmp("di");
  B.emit("  " + di + " = load i32, i32* " + A.iter_i);
  B.emit("  br i1 " + B.icmp("slt", "i32", di, pn) + ", label %" + l_db + ", label %" + l_dd);
  B.emit(l_db + ":");
  std::string src_i = B.sel("i32", rev_p, B.bin("sub", "i32", B.bin("sub", "i32", pn, "1"), di), di);
  std::string dx_v = ld_arr(A.fx, src_i), dy_v = ld_arr(A.fy, src_i);
  std::string cur_m = B.tmp("cm");
  B.emit("  " + cur_m + " = load i32, i32* " + A.out_n);
  std::string prev_i = B.sel("i32", B.icmp("sgt", "i32", cur_m, "0"), B.bin("sub", "i32", cur_m, "1"), "0");
  std::string prv_x = ld_arr(A.px, prev_i), prv_y = ld_arr(A.py, prev_i);
  std::string dist_p = B.fadd(B.fabs(B.fsub(dx_v, prv_x)), B.fabs(B.fsub(dy_v, prv_y)));
  std::string keep_v = B.bin("or", "i1", B.icmp("eq", "i32", cur_m, "0"), B.fcmp("ogt", dist_p, cr_f32(1e-6f)));
  B.emit("  br i1 " + keep_v + ", label %" + l_dk + ", label %" + l_dn);
  B.emit(l_dk + ":");
  st_arr(A.px, cur_m, dx_v); st_arr(A.py, cur_m, dy_v);
  B.emit("  store i32 " + B.bin("add", "i32", cur_m, "1") + ", i32* " + A.out_n);
  B.emit("  br label %" + l_dn);
  B.emit(l_dn + ":");
  B.emit("  store i32 " + B.bin("add", "i32", di, "1") + ", i32* " + A.iter_i);
  B.emit("  br label %" + l_dh);
  B.emit(l_dd + ":");
  std::string dm0 = B.tmp("dm");
  B.emit("  " + dm0 + " = load i32, i32* " + A.out_n);
  std::string dm_gt1 = B.icmp("sgt", "i32", dm0, "1");
  std::string last_i = B.sel("i32", dm_gt1, B.bin("sub", "i32", dm0, "1"), "0");
  std::string d_cl = B.fadd(B.fabs(B.fsub(ld_arr(A.px, last_i), ld_arr(A.px, "0"))),
                            B.fabs(B.fsub(ld_arr(A.py, last_i), ld_arr(A.py, "0"))));
  std::string drop_last = B.bin("and", "i1", dm_gt1, B.fcmp("ole", d_cl, cr_f32(1e-6f)));
  std::string dm = B.sel("i32", drop_last, B.bin("sub", "i32", dm0, "1"), dm0);
  B.emit("  store i32 " + dm + ", i32* " + A.out_n);
  B.emit("  br i1 " + B.icmp("sle", "i32", dm, "1") + ", label %" + l_pt + ", label %" + l_mk);

  const std::string rad = cr_f32(257.0f / 512.0f);
  const std::string nrad = cr_f32(-257.0f / 512.0f);

  B.emit(l_pt + ":");
  std::string ptx = ld_arr(A.px, "0"), pty = ld_arr(A.py, "0");
  st_arr(A.hx, "0", B.fadd(ptx, nrad)); st_arr(A.hy, "0", B.fadd(pty, nrad));
  st_arr(A.hx, "1", B.fadd(ptx, rad));  st_arr(A.hy, "1", B.fadd(pty, nrad));
  st_arr(A.hx, "2", B.fadd(ptx, rad));  st_arr(A.hy, "2", B.fadd(pty, rad));
  st_arr(A.hx, "3", B.fadd(ptx, nrad)); st_arr(A.hy, "3", B.fadd(pty, rad));
  B.emit("  store i32 4, i32* " + A.hcnt);
  B.emit("  br label %" + l_hdone);

  B.emit(l_mk + ":");
  std::string m_cnt = B.tmp("mc");
  B.emit("  " + m_cnt + " = load i32, i32* " + A.out_n);
  std::string l_qh = B.lbl("qh"), l_qb = B.lbl("qb"), l_qd = B.lbl("qd");
  B.emit("  store i32 0, i32* " + A.iter_k);
  B.emit("  br label %" + l_qh);
  B.emit(l_qh + ":");
  std::string qk = B.tmp("qk");
  B.emit("  " + qk + " = load i32, i32* " + A.iter_k);
  B.emit("  br i1 " + B.icmp("slt", "i32", qk, m_cnt) + ", label %" + l_qb + ", label %" + l_qd);
  B.emit(l_qb + ":");
  std::string qk1 = B.bin("add", "i32", qk, "1");
  std::string qn = B.sel("i32", B.icmp("slt", "i32", qk1, m_cnt), qk1, "0");
  std::string enx = B.fsub(ld_arr(A.py, qn), ld_arr(A.py, qk));
  std::string eny = B.fsub(ld_arr(A.px, qk), ld_arr(A.px, qn));
  std::string is_q0 = B.bin("and", "i1", B.fcmp("olt", enx, "0.000000e+00"), B.fcmp("ole", eny, "0.000000e+00"));
  std::string is_q1 = B.bin("and", "i1", B.fcmp("oge", enx, "0.000000e+00"), B.fcmp("olt", eny, "0.000000e+00"));
  std::string is_q2 = B.bin("and", "i1", B.fcmp("ogt", enx, "0.000000e+00"), B.fcmp("oge", eny, "0.000000e+00"));
  std::string qv = B.sel("i32", is_q0, "0", B.sel("i32", is_q1, "1", B.sel("i32", is_q2, "2", "3")));
  std::string geq = B.tmp("geq");
  B.emit("  " + geq + " = getelementptr inbounds [16 x i32], [16 x i32]* " + A.eq + ", i32 0, i32 " + qk);
  B.emit("  store i32 " + qv + ", i32* " + geq);
  B.emit("  store i32 " + B.bin("add", "i32", qk, "1") + ", i32* " + A.iter_k);
  B.emit("  br label %" + l_qh);
  B.emit(l_qd + ":");

  B.emit("  store i32 0, i32* " + A.hcnt);
  B.emit("  store i32 0, i32* " + A.iter_k);
  std::string l_wh = B.lbl("wh"), l_wb = B.lbl("wb"), l_wl = B.lbl("wl"), l_wn = B.lbl("wn");
  B.emit("  br label %" + l_wh);
  B.emit(l_wh + ":");
  std::string wk = B.tmp("wk");
  B.emit("  " + wk + " = load i32, i32* " + A.iter_k);
  B.emit("  br i1 " + B.icmp("slt", "i32", wk, m_cnt) + ", label %" + l_wb + ", label %" + l_hdone);
  B.emit(l_wb + ":");
  std::string wprev = B.sel("i32", B.icmp("sgt", "i32", wk, "0"), B.bin("sub", "i32", wk, "1"), B.bin("sub", "i32", m_cnt, "1"));
  std::string gp_q = B.tmp("gpq"), gc_q = B.tmp("gcq"), qp = B.tmp("qp"), qc = B.tmp("qc");
  B.emit("  " + gp_q + " = getelementptr inbounds [16 x i32], [16 x i32]* " + A.eq + ", i32 0, i32 " + wprev);
  B.emit("  " + qp + " = load i32, i32* " + gp_q);
  B.emit("  " + gc_q + " = getelementptr inbounds [16 x i32], [16 x i32]* " + A.eq + ", i32 0, i32 " + wk);
  B.emit("  " + qc + " = load i32, i32* " + gc_q);
  std::string vkx = ld_arr(A.px, wk), vky = ld_arr(A.py, wk);
  B.emit("  store i32 " + qp + ", i32* " + A.iter_q);
  B.emit("  br label %" + l_wl);
  B.emit(l_wl + ":");
  std::string qcur = B.tmp("qcur");
  B.emit("  " + qcur + " = load i32, i32* " + A.iter_q);
  std::string q_is12 = B.bin("or", "i1", B.icmp("eq", "i32", qcur, "1"), B.icmp("eq", "i32", qcur, "2"));
  std::string q_is23 = B.bin("or", "i1", B.icmp("eq", "i32", qcur, "2"), B.icmp("eq", "i32", qcur, "3"));
  std::string ox = B.sel("float", q_is12, rad, nrad);
  std::string oy = B.sel("float", q_is23, rad, nrad);
  std::string hc_cur = B.tmp("hcc");
  B.emit("  " + hc_cur + " = load i32, i32* " + A.hcnt);
  std::string h_room = B.icmp("slt", "i32", hc_cur, "15");
  std::string h_slot = B.sel("i32", h_room, hc_cur, "15");
  st_arr(A.hx, h_slot, B.fadd(vkx, ox));
  st_arr(A.hy, h_slot, B.fadd(vky, oy));
  B.emit("  store i32 " + B.sel("i32", h_room, B.bin("add", "i32", hc_cur, "1"), hc_cur) + ", i32* " + A.hcnt);
  std::string q_done = B.icmp("eq", "i32", qcur, qc);
  std::string q_next = B.bin("and", "i32", B.bin("add", "i32", qcur, "1"), "3");
  B.emit("  store i32 " + q_next + ", i32* " + A.iter_q);
  B.emit("  br i1 " + q_done + ", label %" + l_wn + ", label %" + l_wl);
  B.emit(l_wn + ":");
  B.emit("  store i32 " + B.bin("add", "i32", wk, "1") + ", i32* " + A.iter_k);
  B.emit("  br label %" + l_wh);

  B.emit(l_hdone + ":");
  O.hcnt_val = B.tmp("hcf");
  B.emit("  " + O.hcnt_val + " = load i32, i32* " + A.hcnt);
  std::string l_ok = B.lbl("hok");
  B.emit("  br i1 " + B.icmp("sge", "i32", O.hcnt_val, "3") + ", label %" + l_ok + ", label %" + skip_lbl);
  B.emit(l_ok + ":");
  std::string h0x = ld_arr(A.hx, "0"), h0y = ld_arr(A.hy, "0");
  std::string l_bh = B.lbl("bh"), l_bb = B.lbl("bb"), l_bd = B.lbl("bd"), l_in = B.lbl("vin");
  B.emit("  br label %" + l_bh);
  B.emit(l_bh + ":");
  std::string bi = B.tmp("bi"), bmnx = B.tmp("bmnx"), bmxx = B.tmp("bmxx"), bmny = B.tmp("bmny"), bmxy = B.tmp("bmxy");
  std::string bi_n = B.tmp("bin"), bmnx_n = B.tmp("bmnxn"), bmxx_n = B.tmp("bmxxn"), bmny_n = B.tmp("bmnyn"), bmxy_n = B.tmp("bmxyn");
  B.emit("  " + bi + " = phi i32 [ 1, %" + l_ok + " ], [ " + bi_n + ", %" + l_bb + " ]");
  B.emit("  " + bmnx + " = phi float [ " + h0x + ", %" + l_ok + " ], [ " + bmnx_n + ", %" + l_bb + " ]");
  B.emit("  " + bmxx + " = phi float [ " + h0x + ", %" + l_ok + " ], [ " + bmxx_n + ", %" + l_bb + " ]");
  B.emit("  " + bmny + " = phi float [ " + h0y + ", %" + l_ok + " ], [ " + bmny_n + ", %" + l_bb + " ]");
  B.emit("  " + bmxy + " = phi float [ " + h0y + ", %" + l_ok + " ], [ " + bmxy_n + ", %" + l_bb + " ]");
  B.emit("  br i1 " + B.icmp("slt", "i32", bi, O.hcnt_val) + ", label %" + l_bb + ", label %" + l_bd);
  B.emit(l_bb + ":");
  std::string bx = ld_arr(A.hx, bi), by = ld_arr(A.hy, bi);
  B.emit("  " + bmnx_n + " = select i1 " + B.fcmp("olt", bx, bmnx) + ", float " + bx + ", float " + bmnx);
  B.emit("  " + bmxx_n + " = select i1 " + B.fcmp("ogt", bx, bmxx) + ", float " + bx + ", float " + bmxx);
  B.emit("  " + bmny_n + " = select i1 " + B.fcmp("olt", by, bmny) + ", float " + by + ", float " + bmny);
  B.emit("  " + bmxy_n + " = select i1 " + B.fcmp("ogt", by, bmxy) + ", float " + by + ", float " + bmxy);
  B.emit("  " + bi_n + " = add i32 " + bi + ", 1");
  B.emit("  br label %" + l_bh);
  B.emit(l_bd + ":");
  std::string vpx2 = B.fadd(vp_x, vp_w), vpy2 = B.fadd(vp_y, vp_h);
  std::string out_x = B.bin("or", "i1", B.fcmp("olt", bmxx, vp_x), B.fcmp("ogt", bmnx, vpx2));
  std::string out_y = B.bin("or", "i1", B.fcmp("olt", bmxy, vp_y), B.fcmp("ogt", bmny, vpy2));
  B.emit("  br i1 " + B.bin("or", "i1", out_x, out_y) + ", label %" + skip_lbl + ", label %" + l_in);
  B.emit(l_in + ":");
}

std::string emit_cr_exact_const_z(CrIr &B, const std::string vpos[3][4], const std::string &cz_nd) {
  std::string z01 = B.fcmp("oeq", vpos[0][2], vpos[1][2]);
  std::string z02 = B.fcmp("oeq", vpos[0][2], vpos[2][2]);
  std::string w01 = B.fcmp("oeq", vpos[0][3], vpos[1][3]);
  std::string w02 = B.fcmp("oeq", vpos[0][3], vpos[2][3]);
  std::string wnz = B.fcmp("one", vpos[0][3], "0.000000e+00");
  std::string z_const = B.bin("and", "i1", B.bin("and", "i1", z01, z02),
                              B.bin("and", "i1", B.bin("and", "i1", w01, w02), wnz));
  std::string z_exact = B.fdiv(vpos[0][2], B.sel("float", wnz, vpos[0][3], "1.000000e+00"));
  return B.sel("float", z_const, z_exact, cz_nd);
}

struct CrPsInfo {
  bool need_inner = false;
  uint64_t persp_rows = 0;
  uint64_t nopersp_rows = 0;
};
thread_local CrPsInfo g_cr_ps_info;

int scan_ps_cr_ir(std::string &ir, std::string &) {
  CrPsInfo info;
  info.need_inner = (ir.find("@dx.op.innerCoverage.i32(") != std::string::npos);
  auto lines = split_cr_lines(ir);
  CrMd md;
  if (parse_cr_md(lines, md)) {
    auto sigs = split_cr_md(md.body[md.sigs_id]);
    if (!sigs.empty()) {
      auto in_elems = parse_cr_sig(md, parse_cr_ref(sigs[0]));
      for (const auto &e : in_elems) {
        if (e.sysval == 0 && e.comp_type == 9 && e.start_row >= 0) {
          if (e.interp == 2 || e.interp == 3 || e.interp == 6) {
            for (int r = 0; r < e.rows; r++) {
              int rr = e.start_row + r;
              if (rr >= 0 && rr < 64) info.persp_rows |= (1ull << rr);
            }
          } else if (e.interp == 4 || e.interp == 5 || e.interp == 7) {
            for (int r = 0; r < e.rows; r++) {
              int rr = e.start_row + r;
              if (rr >= 0 && rr < 64) info.nopersp_rows |= (1ull << rr);
            }
          }
        }
      }
    }
  }
  g_cr_ps_info = info;
  return 0;
}

struct CrStageCtx {
  std::vector<CrSigElem> orig_elems;
  std::vector<CrSigElem> moved_elems;
  std::unordered_map<std::string, std::string> sem_idx_body;
  bool bad = false;
};
thread_local CrStageCtx *g_cr_stage_ctx = nullptr;

int rewrite_stage_for_cr_ir(std::string &ir, std::string &) {
  CrStageCtx *ctx = g_cr_stage_ctx;
  if (!ctx) return 0;
  auto lines = split_cr_lines(ir);
  CrMd md;
  if (!parse_cr_md(lines, md)) { ctx->bad = true; return 0; }
  auto sigs = split_cr_md(md.body[md.sigs_id]);
  if (sigs.size() < 2) { ctx->bad = true; return 0; }
  int out_list_id = parse_cr_ref(sigs[1]);
  auto out_elems = parse_cr_sig(md, out_list_id);
  if (out_elems.empty()) { ctx->bad = true; return 0; }
  ctx->orig_elems = out_elems;
  int max_row = -1;
  int pos_idx = -1;
  for (size_t i = 0; i < out_elems.size(); i++) {
    const auto &e = out_elems[i];
    if (e.start_row >= 0) max_row = std::max(max_row, e.start_row + e.rows - 1);
    if (e.sysval == 3) pos_idx = (int)i;
    int r = parse_cr_ref(e.sem_idx);
    if (r >= 0 && md.body.count(r)) ctx->sem_idx_body[e.sem_idx] = md.body[r];
  }
  if (pos_idx < 0) { ctx->bad = true; return 0; }

  int next_md = md.max_id + 1;
  std::vector<std::string> new_md;
  std::vector<std::string> new_out_refs;
  ctx->moved_elems = out_elems;
  int moved_row = max_row + 1;
  for (size_t i = 0; i < out_elems.size(); i++) {
    auto &me = ctx->moved_elems[i];
    if (me.sysval == 3) {
      me.name = "!\"__D3DMTL_CR_POS\"";
      me.sysval = 0;
      me.interp = 2;
      me.start_row = moved_row++;
      me.start_col = 0;
    } else if (me.sysval == 6) {
      me.name = "!\"__D3DMTL_CR_CLIP\"";
      me.sysval = 0;
      me.interp = 2;
      me.start_row = moved_row;
      moved_row += me.rows;
      me.start_col = 0;
    } else if (me.sysval == 7) {
      me.name = "!\"__D3DMTL_CR_CULL\"";
      me.sysval = 0;
      me.interp = 2;
      me.start_row = moved_row;
      moved_row += me.rows;
      me.start_col = 0;
    }
    int em = next_md++;
    new_md.push_back("!" + std::to_string(em) + " = !{i32 " + std::to_string(me.sig_id) + ", " + me.name +
                     ", i8 " + std::to_string(me.comp_type) + ", i8 " + std::to_string(me.sysval) + ", " +
                     me.sem_idx + ", i8 " + std::to_string(me.interp) + ", i32 " + std::to_string(me.rows) +
                     ", i8 " + std::to_string(me.cols) + ", i32 " + std::to_string(me.start_row) +
                     ", i8 " + std::to_string(me.start_col) + ", " + me.extra + "}");
    new_out_refs.push_back("!" + std::to_string(em));
  }
  int new_ol = next_md++;
  new_md.push_back("!" + std::to_string(new_ol) + " = !{" + join_cr_md(new_out_refs) + "}");
  sigs[1] = "!" + std::to_string(new_ol);
  lines[md.line[md.sigs_id]] = "!" + std::to_string(md.sigs_id) + " = !{" + join_cr_md(sigs) + "}";

  std::vector<std::string> out_lines;
  out_lines.reserve(lines.size() + new_md.size());
  for (const auto &l : lines) {
    if (trim_cr(l).rfind("!dx.viewIdState = ", 0) == 0) continue;
    out_lines.push_back(l);
  }
  for (const auto &nm : new_md) out_lines.push_back(nm);
  ir = join_cr_lines(out_lines);
  return 1;
}

struct CrChan {
  int in_sig = -1;
  int out_sig = -1;
  int row = 0;
  int col = 0;
  int abs_row = -1;
  int comp_type = 9;
  int interp = 2;
  bool is_float = true;
  bool is_pos = false;
  bool is_clip = false;
  bool is_cull = false;
  bool is_persp = false;
  bool is_nopersp = false;
  std::string ty, suf;
};

std::string build_synth_cr_gs_ir(const CrStageCtx &ctx, const ConservativeConfig &cfg,
                                 int *out_denom_row, int *out_inner_row) {
  *out_denom_row = -1;
  *out_inner_row = -1;

  std::vector<CrSigElem> out_elems;
  std::vector<CrChan> chans;
  int max_out_row = -1;
  int next_out_sig = 0;
  int pos_in_sig = -1, pos_out_sig = -1;
  int num_clips = 0;
  bool any_persp = false;

  for (size_t i = 0; i < ctx.orig_elems.size(); i++) {
    const auto &oe = ctx.orig_elems[i];
    const auto &me = ctx.moved_elems[i];
    if (oe.sysval == 3) {
      pos_in_sig = me.sig_id;
      CrSigElem e = oe;
      e.sig_id = next_out_sig++;
      pos_out_sig = e.sig_id;
      if (e.start_row >= 0) max_out_row = std::max(max_out_row, e.start_row + e.rows - 1);
      out_elems.push_back(e);
      continue;
    }
    if (oe.sysval == 6) {
      for (int r = 0; r < oe.rows; r++)
        for (int c = 0; c < oe.cols; c++) {
          CrChan ch;
          ch.in_sig = me.sig_id; ch.row = r; ch.col = c; ch.is_clip = true; ch.ty = "float"; ch.suf = "f32";
          chans.push_back(ch);
          num_clips++;
        }
      continue;
    }
    if (oe.sysval == 7) {
      for (int r = 0; r < oe.rows; r++)
        for (int c = 0; c < oe.cols; c++) {
          CrChan ch;
          ch.in_sig = me.sig_id; ch.row = r; ch.col = c; ch.is_cull = true; ch.ty = "float"; ch.suf = "f32";
          chans.push_back(ch);
        }
      continue;
    }
    CrSigElem e = oe;
    e.sig_id = next_out_sig++;
    if (e.start_row >= 0) max_out_row = std::max(max_out_row, e.start_row + e.rows - 1);
    bool row_is_persp = false;
    if (oe.comp_type == 9 && oe.start_row >= 0 && oe.start_row < 64 &&
        ((cfg.persp_row_mask >> oe.start_row) & 1ull) != 0ull) {
      row_is_persp = true;
      e.interp = 4;
      any_persp = true;
    }
    out_elems.push_back(e);
    std::string ty, suf;
    cr_comp_ty(oe.comp_type, ty, suf);
    for (int r = 0; r < oe.rows; r++) {
      int rr = oe.start_row >= 0 ? oe.start_row + r : -1;
      bool rp = (oe.comp_type == 9 && rr >= 0 && rr < 64 && ((cfg.persp_row_mask >> rr) & 1ull) != 0ull);
      bool rnp = (oe.comp_type == 9 && rr >= 0 && rr < 64 && ((cfg.nopersp_row_mask >> rr) & 1ull) != 0ull);
      for (int c = 0; c < oe.cols; c++) {
        CrChan ch;
        ch.in_sig = me.sig_id; ch.out_sig = e.sig_id; ch.row = r; ch.col = c; ch.abs_row = rr;
        ch.comp_type = oe.comp_type; ch.interp = oe.interp;
        ch.is_float = (oe.comp_type == 9);
        ch.is_persp = rp || row_is_persp;
        ch.is_nopersp = rnp && !ch.is_persp;
        ch.ty = ty; ch.suf = suf;
        chans.push_back(ch);
      }
    }
  }

  int denom_sig = -1, inner_sig = -1;
  if (any_persp) {
    int r_d = max_out_row + 1;
    max_out_row = r_d;
    *out_denom_row = r_d;
    denom_sig = next_out_sig++;
    CrSigElem ed;
    ed.sig_id = denom_sig; ed.name = "!\"__D3DMTL_CR_DENOM\""; ed.comp_type = 9; ed.sysval = 0;
    ed.sem_idx = "!__cr_idx0"; ed.interp = 4; ed.rows = 1; ed.cols = 1; ed.start_row = r_d; ed.start_col = 0;
    out_elems.push_back(ed);
  }
  if (cfg.need_inner) {
    int r_i = max_out_row + 1;
    max_out_row = r_i;
    *out_inner_row = r_i;
    inner_sig = next_out_sig++;
    CrSigElem ei;
    ei.sig_id = inner_sig; ei.name = "!\"__D3DMTL_CR_U\""; ei.comp_type = 9; ei.sysval = 0;
    ei.sem_idx = "!__cr_idx0"; ei.interp = 4; ei.rows = 1; ei.cols = 4; ei.start_row = r_i; ei.start_col = 0;
    out_elems.push_back(ei);
  }

  std::set<std::string> used_load_sufs{"f32"}, used_store_sufs{"f32"};
  for (const auto &ch : chans) {
    used_load_sufs.insert(ch.suf);
    if (ch.out_sig >= 0) used_store_sufs.insert(ch.suf);
  }

  CrIr B("cr_");
  B.emit("target datalayout = \"e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64\"");
  B.emit("target triple = \"dxil-ms-dx\"");
  B.emit("%dx.types.Handle = type { i8* }");
  B.emit("%dx.types.CBufRet.f32 = type { float, float, float, float }");
  B.emit("%D3DMTL_SC_CB = type { [32 x <4 x i32>] }");
  B.emit("");
  B.emit("define void @main() {");
  B.emit("entry:");

  CrHullAlloca A;
  emit_cr_hull_allocas(B, A, num_clips);
  std::string emit_i = B.tmp("ei");
  B.emit("  " + emit_i + " = alloca i32");

  B.emit("  %cb = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 0, i32 0, i1 false)");
  B.emit("  %r12 = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle %cb, i32 12)");
  B.emit("  %vp_x = extractvalue %dx.types.CBufRet.f32 %r12, 0");
  B.emit("  %vp_y = extractvalue %dx.types.CBufRet.f32 %r12, 1");
  B.emit("  %vp_w = extractvalue %dx.types.CBufRet.f32 %r12, 2");
  B.emit("  %vp_h = extractvalue %dx.types.CBufRet.f32 %r12, 3");
  std::string vp_hw = B.fmul("%vp_w", cr_f32(0.5f));
  std::string vp_hh = B.fmul("%vp_h", cr_f32(0.5f));

  std::string vpos[3][4];
  std::vector<std::string> vclip[3], vcull[3];
  std::vector<std::array<std::string, 3>> vattr(chans.size());
  for (int v = 0; v < 3; v++) {
    for (int c = 0; c < 4; c++) {
      std::string r = B.tmp("p");
      B.emit("  " + r + " = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(pos_in_sig) +
             ", i32 0, i8 " + std::to_string(c) + ", i32 " + std::to_string(v) + ")");
      vpos[v][c] = r;
    }
    for (size_t ci = 0; ci < chans.size(); ci++) {
      const auto &ch = chans[ci];
      std::string r = B.tmp("a");
      B.emit("  " + r + " = call " + ch.ty + " @dx.op.loadInput." + ch.suf + "(i32 4, i32 " +
             std::to_string(ch.in_sig) + ", i32 " + std::to_string(ch.row) + ", i8 " +
             std::to_string(ch.col) + ", i32 " + std::to_string(v) + ")");
      if (ch.is_clip) vclip[v].push_back(r);
      else if (ch.is_cull) vcull[v].push_back(r);
      else vattr[ci][v] = r;
    }
  }

  CrHullOut H;
  emit_cr_hull_compute(B, A, cfg, vpos, vclip, vcull, "%vp_x", "%vp_y", "%vp_w", "%vp_h", "done", H);

  B.emit("  store i32 0, i32* " + emit_i);
  B.emit("  br label %em_h");
  B.emit("em_h:");
  std::string si = B.tmp("si");
  B.emit("  " + si + " = load i32, i32* " + emit_i);
  B.emit("  br i1 " + B.icmp("slt", "i32", si, H.hcnt_val) + ", label %em_b, label %em_d");
  B.emit("em_b:");
  std::string si_odd = B.icmp("ne", "i32", B.bin("and", "i32", si, "1"), "0");
  std::string half_up = B.bin("lshr", "i32", B.bin("add", "i32", si, "1"), "1");
  std::string half_dn = B.bin("lshr", "i32", si, "1");
  std::string cw_idx = B.sel("i32", B.icmp("eq", "i32", si, "0"), "0",
                             B.sel("i32", si_odd, half_up, B.bin("sub", "i32", H.hcnt_val, half_dn)));
  std::string ccw_idx = B.sel("i32", B.icmp("eq", "i32", si, "0"), "0",
                              B.sel("i32", si_odd, B.bin("sub", "i32", H.hcnt_val, half_up), half_dn));
  std::string hidx = B.sel("i32", H.want_cw, cw_idx, ccw_idx);
  std::string ghx = B.tmp("ghx"), ghy = B.tmp("ghy"), hx = B.tmp("hx"), hy = B.tmp("hy");
  B.emit("  " + ghx + " = getelementptr inbounds [16 x float], [16 x float]* " + A.hx + ", i32 0, i32 " + hidx);
  B.emit("  " + hx + " = load float, float* " + ghx);
  B.emit("  " + ghy + " = getelementptr inbounds [16 x float], [16 x float]* " + A.hy + ", i32 0, i32 " + hidx);
  B.emit("  " + hy + " = load float, float* " + ghy);
  std::string nx = B.fsub(B.fdiv(B.fsub(hx, "%vp_x"), vp_hw), "1.000000e+00");
  std::string ny = B.fsub("1.000000e+00", B.fdiv(B.fsub(hy, "%vp_y"), vp_hh));
  std::string u[3];
  for (int k = 0; k < 3; k++) {
    u[k] = B.fmul(B.fadd(B.fadd(B.fmul(H.cof[k][0], nx), B.fmul(H.cof[k][1], ny)), H.cof[k][2]), H.inv_det);
  }
  std::string cz_nd = emit_cr_exact_const_z(
      B, vpos, B.fadd(B.fadd(B.fmul(u[0], vpos[0][2]), B.fmul(u[1], vpos[1][2])), B.fmul(u[2], vpos[2][2])));
  std::string cz = B.sel("float", H.is_degen, H.degen_z, cz_nd);
  B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(pos_out_sig) + ", i32 0, i8 0, float " + nx + ")");
  B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(pos_out_sig) + ", i32 0, i8 1, float " + ny + ")");
  B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(pos_out_sig) + ", i32 0, i8 2, float " + cz + ")");
  B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(pos_out_sig) + ", i32 0, i8 3, float 1.000000e+00)");
  std::string uw[3] = {B.fmul(u[0], vpos[0][3]), B.fmul(u[1], vpos[1][3]), B.fmul(u[2], vpos[2][3])};
  for (size_t ci = 0; ci < chans.size(); ci++) {
    const auto &ch = chans[ci];
    if (ch.out_sig < 0) continue;
    std::string val = vattr[ci][0];
    if (ch.is_persp) {
      std::string pv = B.fadd(B.fadd(B.fmul(u[0], vattr[ci][0]), B.fmul(u[1], vattr[ci][1])), B.fmul(u[2], vattr[ci][2]));
      val = B.sel("float", H.is_degen, vattr[ci][0], pv);
    } else if (ch.is_nopersp) {
      std::string npv = B.fadd(B.fadd(B.fmul(uw[0], vattr[ci][0]), B.fmul(uw[1], vattr[ci][1])), B.fmul(uw[2], vattr[ci][2]));
      val = B.sel("float", H.is_degen, vattr[ci][0], npv);
    }
    B.emit("  call void @dx.op.storeOutput." + ch.suf + "(i32 5, i32 " + std::to_string(ch.out_sig) +
           ", i32 " + std::to_string(ch.row) + ", i8 " + std::to_string(ch.col) + ", " + ch.ty + " " + val + ")");
  }
  if (denom_sig >= 0) {
    std::string rcp_w = B.fadd(B.fadd(u[0], u[1]), u[2]);
    std::string dv = B.sel("float", H.is_degen, "1.000000e+00", rcp_w);
    B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(denom_sig) + ", i32 0, i8 0, float " + dv + ")");
  }
  if (inner_sig >= 0) {
    std::string iu0 = B.sel("float", H.is_degen, cr_f32(-1.0f), u[0]);
    std::string iu1 = B.sel("float", H.is_degen, cr_f32(-1.0f), u[1]);
    std::string iu2 = B.sel("float", H.is_degen, cr_f32(-1.0f), u[2]);
    B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(inner_sig) + ", i32 0, i8 0, float " + iu0 + ")");
    B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(inner_sig) + ", i32 0, i8 1, float " + iu1 + ")");
    B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(inner_sig) + ", i32 0, i8 2, float " + iu2 + ")");
    B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(inner_sig) + ", i32 0, i8 3, float " + cz + ")");
  }
  B.emit("  call void @dx.op.emitStream(i32 97, i8 0)");
  B.emit("  store i32 " + B.bin("add", "i32", si, "1") + ", i32* " + emit_i);
  B.emit("  br label %em_h");
  B.emit("em_d:");
  B.emit("  call void @dx.op.cutStream(i32 98, i8 0)");
  B.emit("  br label %done");
  B.emit("done:");
  B.emit("  ret void");
  B.emit("}");
  B.emit("");

  auto ty_for_suf = [](const std::string &suf) -> std::string {
    if (suf == "f32") return "float";
    if (suf == "f16") return "half";
    return suf;
  };
  for (const auto &suf : used_load_sufs)
    B.emit("declare " + ty_for_suf(suf) + " @dx.op.loadInput." + suf + "(i32, i32, i32, i8, i32) #1");
  for (const auto &suf : used_store_sufs)
    B.emit("declare void @dx.op.storeOutput." + suf + "(i32, i32, i32, i8, " + ty_for_suf(suf) + ") #0");
  B.emit("declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) #1");
  B.emit("declare %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32, %dx.types.Handle, i32) #1");
  B.emit("declare float @dx.op.unary.f32(i32, float) #1");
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
  int m_in_list = add_md(join_cr_md(in_refs));
  int m_out_list = add_md(join_cr_md(out_refs));
  int m_sigs = add_md("!" + std::to_string(m_in_list) + ", !" + std::to_string(m_out_list) + ", null");
  int m_cb0 = add_md("i32 0, %D3DMTL_SC_CB* undef, !\"D3DMTL_SC_CB\", i32 " +
                     std::to_string(D3DMTL_SIDECAR_SPACE) + ", i32 0, i32 1, i32 512, null");
  int m_cbs = add_md("!" + std::to_string(m_cb0));
  int m_res = add_md("null, null, !" + std::to_string(m_cbs) + ", null");
  int m_gsst = add_md("i32 3, i32 15, i32 1, i32 5, i32 1");
  int m_props = add_md("i32 1, !" + std::to_string(m_gsst));
  int m_ep = add_md("void ()* @main, !\"main\", !" + std::to_string(m_sigs) + ", !" + std::to_string(m_res) + ", !" + std::to_string(m_props));

  B.emit("!dx.version = !{!" + std::to_string(m_ver) + "}");
  B.emit("!dx.valver = !{!" + std::to_string(m_val) + "}");
  B.emit("!dx.shaderModel = !{!" + std::to_string(m_sm) + "}");
  B.emit("!dx.resources = !{!" + std::to_string(m_res) + "}");
  B.emit("!dx.entryPoints = !{!" + std::to_string(m_ep) + "}");
  for (const auto &ml : md) B.emit(ml);
  return join_cr_lines(B.L);
}

int add_sidecar_cb_md(std::vector<std::string> &lines, CrMd &md, int &next_md, std::vector<std::string> &new_md,
                      bool &added_res_root, std::string &new_res_ref) {
  int cb_list_id = -1, max_cb_rid = -1, ex_cb_rid = -1;
  std::string srv_slot = "null", uav_slot = "null", cb_slot = "null", smp_slot = "null";
  if (md.res_root_id >= 0 && md.body.count(md.res_root_id)) {
    auto rf = split_cr_md(md.body[md.res_root_id]);
    if (rf.size() >= 4) {
      srv_slot = rf[0]; uav_slot = rf[1]; cb_slot = rf[2]; smp_slot = rf[3];
      cb_list_id = parse_cr_ref(cb_slot);
    }
  }
  if (cb_list_id >= 0 && md.body.count(cb_list_id)) {
    for (const auto &tok : split_cr_md(md.body[cb_list_id])) {
      int id = parse_cr_ref(tok);
      if (id < 0 || !md.body.count(id)) continue;
      auto f = split_cr_md(md.body[id]);
      if (f.size() < 6) continue;
      int rid = parse_cr_int(f[0], 0);
      uint32_t sp = (uint32_t)std::strtoul(f[3].substr(f[3].find_last_of(' ') + 1).c_str(), nullptr, 10);
      uint32_t reg = (uint32_t)parse_cr_int(f[4], 0);
      if (rid > max_cb_rid) max_cb_rid = rid;
      if (sp == D3DMTL_SIDECAR_SPACE && reg == 0u) ex_cb_rid = rid;
    }
  }
  if (ex_cb_rid >= 0) return ex_cb_rid;
  int cb_rid = max_cb_rid + 1;
  int cb_id = next_md++;
  new_md.push_back("!" + std::to_string(cb_id) + " = !{i32 " + std::to_string(cb_rid) +
                   ", %D3DMTL_SC_CB* undef, !\"D3DMTL_SC_CB\", i32 " + std::to_string(D3DMTL_SIDECAR_SPACE) +
                   ", i32 0, i32 1, i32 512, null}");
  if (cb_list_id >= 0 && md.line.count(cb_list_id)) {
    std::string &cl = lines[md.line[cb_list_id]];
    cl.insert(cl.rfind('}'), ", !" + std::to_string(cb_id));
  } else {
    int nl = next_md++;
    new_md.push_back("!" + std::to_string(nl) + " = !{!" + std::to_string(cb_id) + "}");
    cb_slot = "!" + std::to_string(nl);
  }
  if (md.res_root_id >= 0 && md.line.count(md.res_root_id)) {
    lines[md.line[md.res_root_id]] = "!" + std::to_string(md.res_root_id) + " = !{" + srv_slot + ", " + uav_slot +
                                     ", " + cb_slot + ", " + smp_slot + "}";
  } else {
    int nr = next_md++;
    new_md.push_back("!" + std::to_string(nr) + " = !{" + srv_slot + ", " + uav_slot + ", " + cb_slot + ", " + smp_slot + "}");
    added_res_root = true;
    new_res_ref = "!" + std::to_string(nr);
    auto epf = split_cr_md(md.body[md.ep_id]);
    epf[3] = new_res_ref;
    lines[md.line[md.ep_id]] = "!" + std::to_string(md.ep_id) + " = !{" + join_cr_md(epf) + "}";
    md.body[md.ep_id] = join_cr_md(epf);
  }
  return cb_rid;
}

thread_local ConservativeConfig g_cr_cfg;
thread_local int g_cr_denom_row = -1;
thread_local int g_cr_inner_row = -1;
thread_local bool g_cr_depth_clip = true;
thread_local bool g_cr_clamp_depth = false;

int rewrite_gs_cr_ir(std::string &ir, std::string &) {
  auto lines = split_cr_lines(ir);
  CrMd md;
  if (!parse_cr_md(lines, md)) return 0;
  auto epf = split_cr_md(md.body[md.ep_id]);
  auto sigs = split_cr_md(md.body[md.sigs_id]);
  if (sigs.size() < 2) return 0;
  int out_list_id = parse_cr_ref(sigs[1]);
  auto out_elems = parse_cr_sig(md, out_list_id);
  if (out_elems.empty()) return 0;

  int props_id = parse_cr_ref(epf[4]);
  int gsst_id = -1;
  int old_max_verts = 6, out_topo = 5;
  if (props_id >= 0 && md.body.count(props_id)) {
    auto pf = split_cr_md(md.body[props_id]);
    for (size_t i = 0; i + 1 < pf.size(); i += 2) {
      if (parse_cr_int(pf[i], -1) == 1) {
        gsst_id = parse_cr_ref(pf[i + 1]);
        if (gsst_id >= 0 && md.body.count(gsst_id)) {
          auto gf = split_cr_md(md.body[gsst_id]);
          if (gf.size() >= 4) {
            old_max_verts = parse_cr_int(gf[1], 6);
            out_topo = parse_cr_int(gf[3], 5);
          }
        }
      }
    }
  }
  if (out_topo != 5) return 0;

  int pos_sig = -1, max_sig_id = -1, max_out_row = -1;
  int num_clips = 0;
  bool any_persp = false;
  struct GsSlot {
    int sig = -1, row = 0, col = 0, comp_type = 9;
    bool is_pos = false, is_clip = false, is_cull = false, is_persp = false, is_nopersp = false;
    std::string ty, suf;
  };
  std::vector<GsSlot> slots;
  std::map<std::tuple<int, int, int>, int> slot_map;
  int next_md = md.max_id + 1;
  std::vector<std::string> new_md;
  std::vector<std::string> new_out_refs;
  for (const auto &e : out_elems) {
    if (e.sig_id > max_sig_id) max_sig_id = e.sig_id;
    if (e.start_row >= 0) max_out_row = std::max(max_out_row, e.start_row + e.rows - 1);
    if (e.sysval == 3) {
      pos_sig = e.sig_id;
      new_out_refs.push_back("!" + std::to_string(e.md_id));
      for (int c = 0; c < 4; c++) {
        slot_map[{e.sig_id, 0, c}] = (int)slots.size();
        slots.push_back({e.sig_id, 0, c, 9, true, false, false, false, false, "float", "f32"});
      }
      continue;
    }
    if (e.sysval == 6 || e.sysval == 7) {
      for (int r = 0; r < e.rows; r++)
        for (int c = 0; c < e.cols; c++) {
          slot_map[{e.sig_id, r, c}] = (int)slots.size();
          slots.push_back({e.sig_id, r, c, 9, false, e.sysval == 6, e.sysval == 7, false, false, "float", "f32"});
          if (e.sysval == 6) num_clips++;
        }
      continue;
    }
    bool rp = (e.comp_type == 9 && e.start_row >= 0 && e.start_row < 64 &&
               ((g_cr_cfg.persp_row_mask >> e.start_row) & 1ull) != 0ull);
    if (rp) {
      any_persp = true;
      int em = next_md++;
      new_md.push_back("!" + std::to_string(em) + " = !{i32 " + std::to_string(e.sig_id) + ", " + e.name +
                       ", i8 " + std::to_string(e.comp_type) + ", i8 " + std::to_string(e.sysval) + ", " +
                       e.sem_idx + ", i8 4, i32 " + std::to_string(e.rows) + ", i8 " + std::to_string(e.cols) +
                       ", i32 " + std::to_string(e.start_row) + ", i8 " + std::to_string(e.start_col) + ", " + e.extra + "}");
      new_out_refs.push_back("!" + std::to_string(em));
    } else {
      new_out_refs.push_back("!" + std::to_string(e.md_id));
    }
    std::string ty, suf;
    cr_comp_ty(e.comp_type, ty, suf);
    for (int r = 0; r < e.rows; r++) {
      int rr = e.start_row >= 0 ? e.start_row + r : -1;
      bool crp = rp || (e.comp_type == 9 && rr >= 0 && rr < 64 && ((g_cr_cfg.persp_row_mask >> rr) & 1ull) != 0ull);
      bool crnp = !crp && (e.comp_type == 9 && rr >= 0 && rr < 64 && ((g_cr_cfg.nopersp_row_mask >> rr) & 1ull) != 0ull);
      for (int c = 0; c < e.cols; c++) {
        slot_map[{e.sig_id, r, c}] = (int)slots.size();
        slots.push_back({e.sig_id, r, c, e.comp_type, false, false, false, crp, crnp, ty, suf});
      }
    }
  }
  if (pos_sig < 0) return 0;

  int idx0_md = next_md++;
  new_md.push_back("!" + std::to_string(idx0_md) + " = !{i32 0}");
  int denom_sig = -1, inner_sig = -1;
  g_cr_denom_row = -1; g_cr_inner_row = -1;
  if (any_persp) {
    int r_d = ++max_out_row;
    g_cr_denom_row = r_d;
    denom_sig = ++max_sig_id;
    int um = next_md++;
    new_md.push_back("!" + std::to_string(um) + " = !{i32 3, i32 1}");
    int em = next_md++;
    new_md.push_back("!" + std::to_string(em) + " = !{i32 " + std::to_string(denom_sig) +
                     ", !\"__D3DMTL_CR_DENOM\", i8 9, i8 0, !" + std::to_string(idx0_md) +
                     ", i8 4, i32 1, i8 1, i32 " + std::to_string(r_d) + ", i8 0, !" + std::to_string(um) + "}");
    new_out_refs.push_back("!" + std::to_string(em));
  }
  if (g_cr_cfg.need_inner) {
    int r_i = ++max_out_row;
    g_cr_inner_row = r_i;
    inner_sig = ++max_sig_id;
    int um = next_md++;
    new_md.push_back("!" + std::to_string(um) + " = !{i32 3, i32 15}");
    int em = next_md++;
    new_md.push_back("!" + std::to_string(em) + " = !{i32 " + std::to_string(inner_sig) +
                     ", !\"__D3DMTL_CR_U\", i8 9, i8 0, !" + std::to_string(idx0_md) +
                     ", i8 4, i32 1, i8 4, i32 " + std::to_string(r_i) + ", i8 0, !" + std::to_string(um) + "}");
    new_out_refs.push_back("!" + std::to_string(em));
  }
  int new_ol = next_md++;
  new_md.push_back("!" + std::to_string(new_ol) + " = !{" + join_cr_md(new_out_refs) + "}");
  sigs[1] = "!" + std::to_string(new_ol);
  lines[md.line[md.sigs_id]] = "!" + std::to_string(md.sigs_id) + " = !{" + join_cr_md(sigs) + "}";

  const int max_tris = std::clamp(old_max_verts, 1, 16);
  const int new_max_verts = std::min(64, std::max(15, old_max_verts * 5));
  if (gsst_id >= 0 && md.line.count(gsst_id)) {
    auto gf = split_cr_md(md.body[gsst_id]);
    if (gf.size() >= 2) {
      gf[1] = "i32 " + std::to_string(new_max_verts);
      lines[md.line[gsst_id]] = "!" + std::to_string(gsst_id) + " = !{" + join_cr_md(gf) + "}";
    }
  }

  bool added_res_root = false;
  std::string new_res_ref;
  const int cb_rid = add_sidecar_cb_md(lines, md, next_md, new_md, added_res_root, new_res_ref);
  const bool sm66 = md.sm_minor >= 6;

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

  CrIr B("crg_");
  CrHullAlloca A;
  emit_cr_hull_allocas(B, A, num_clips);
  const std::string mt_s = std::to_string(max_tris);
  std::vector<std::string> cur_a(slots.size()), ring_a(slots.size()), tri_a(slots.size());
  for (size_t s = 0; s < slots.size(); s++) {
    cur_a[s] = B.tmp("cv");
    ring_a[s] = B.tmp("rv");
    tri_a[s] = B.tmp("tv");
    B.emit("  " + cur_a[s] + " = alloca " + slots[s].ty);
    B.emit("  " + ring_a[s] + " = alloca [2 x " + slots[s].ty + "]");
    B.emit("  " + tri_a[s] + " = alloca [" + mt_s + " x [3 x " + slots[s].ty + "]]");
  }
  std::string scnt_p = B.tmp("scnt"), tcnt_p = B.tmp("tcnt"), ti_p = B.tmp("tip"), ei_p = B.tmp("eip");
  B.emit("  " + scnt_p + " = alloca i32");
  B.emit("  " + tcnt_p + " = alloca i32");
  B.emit("  " + ti_p + " = alloca i32");
  B.emit("  " + ei_p + " = alloca i32");
  std::vector<std::string> pro_alloc = std::move(B.L);
  B.L.clear();

  std::vector<std::string> pro_init;
  pro_init.push_back("  store i32 0, i32* " + scnt_p);
  pro_init.push_back("  store i32 0, i32* " + tcnt_p);
  for (size_t s = 0; s < slots.size(); s++) {
    pro_init.push_back("  store " + slots[s].ty + (slots[s].ty == "float" ? " 0.000000e+00" : " 0") + ", " + slots[s].ty + "* " + cur_a[s]);
  }

  static const std::regex st_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.storeOutput\.(\w+)\(i32\s+5,\s*i32\s+(\d+),\s*i32\s+(\d+),\s*i8\s+(\d+),\s*\w+\s+([^)]+)\).*$)");
  static const std::regex em_re(R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.emitStream\(i32\s+97,\s*i8\s+(\d+)\).*$)");
  static const std::regex cu_re(R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.cutStream\(i32\s+98,\s*i8\s+(\d+)\).*$)");
  static const std::regex ret_re(R"(^(\s*)ret\s+void\s*$)");

  static const std::regex nam_lbl_re(R"(^([A-Za-z_.$-][A-Za-z0-9_.$-]*):)");
  static const std::regex num_lbl_re(R"(^;\s*<label>:(\d+))");
  std::vector<std::string> fn_out;
  bool any_emit = false;
  std::string cur_blk = "entry";
  std::map<std::string, std::string> blk_tail;
  for (size_t i = def_line; i <= end_line; i++) {
    const auto &l = lines[i];
    if (i > def_line && i < end_line) {
      std::smatch lm;
      if (std::regex_search(l, lm, nam_lbl_re)) cur_blk = lm[1].str();
      else if (std::regex_search(l, lm, num_lbl_re)) cur_blk = lm[1].str();
    }
    if (i == pro_line) {
      for (const auto &al : pro_alloc) fn_out.push_back(al);
      for (const auto &il : pro_init) fn_out.push_back(il);
    }
    if (i >= pro_line && i < end_line) {
      std::smatch sm;
      if (l.find("@dx.op.storeOutput.") != std::string::npos && std::regex_match(l, sm, st_re)) {
        int sig = std::atoi(sm[3].str().c_str());
        int row = std::atoi(sm[4].str().c_str());
        int col = std::atoi(sm[5].str().c_str());
        auto it = slot_map.find({sig, row, col});
        if (it != slot_map.end()) {
          fn_out.push_back(sm[1].str() + "store " + slots[it->second].ty + " " + trim_cr(sm[6].str()) + ", " +
                           slots[it->second].ty + "* " + cur_a[it->second]);
          continue;
        }
      }
      if (l.find("@dx.op.cutStream(") != std::string::npos && std::regex_match(l, sm, cu_re)) {
        fn_out.push_back(sm[1].str() + "store i32 0, i32* " + scnt_p);
        continue;
      }
      if (l.find("@dx.op.emitStream(") != std::string::npos && std::regex_match(l, sm, em_re)) {
        any_emit = true;
        B.L.clear();
        std::string sc = B.tmp("sc");
        B.emit("  " + sc + " = load i32, i32* " + scnt_p);
        std::string tc = B.tmp("tc");
        B.emit("  " + tc + " = load i32, i32* " + tcnt_p);
        std::string ge2 = B.icmp("sge", "i32", sc, "2");
        std::string room = B.icmp("slt", "i32", tc, mt_s);
        std::string do_rec = B.bin("and", "i1", ge2, room);
        std::string l_rec = B.lbl("rec"), l_sh = B.lbl("sh");
        B.emit("  br i1 " + do_rec + ", label %" + l_rec + ", label %" + l_sh);
        B.emit(l_rec + ":");
        std::string odd = B.icmp("ne", "i32", B.bin("and", "i32", sc, "1"), "0");
        for (size_t s = 0; s < slots.size(); s++) {
          const std::string &ty = slots[s].ty;
          std::string gp0 = B.tmp("gp"), gp1 = B.tmp("gp"), v0 = B.tmp("v"), v1 = B.tmp("v"), v2 = B.tmp("v");
          B.emit("  " + gp0 + " = getelementptr inbounds [2 x " + ty + "], [2 x " + ty + "]* " + ring_a[s] + ", i32 0, i32 0");
          B.emit("  " + v0 + " = load " + ty + ", " + ty + "* " + gp0);
          B.emit("  " + gp1 + " = getelementptr inbounds [2 x " + ty + "], [2 x " + ty + "]* " + ring_a[s] + ", i32 0, i32 1");
          B.emit("  " + v1 + " = load " + ty + ", " + ty + "* " + gp1);
          B.emit("  " + v2 + " = load " + ty + ", " + ty + "* " + cur_a[s]);
          std::string o1 = B.sel(ty.c_str(), odd, v2, v1);
          std::string o2 = B.sel(ty.c_str(), odd, v1, v2);
          std::string outs[3] = {v0, o1, o2};
          for (int k = 0; k < 3; k++) {
            std::string gt = B.tmp("gt");
            B.emit("  " + gt + " = getelementptr inbounds [" + mt_s + " x [3 x " + ty + "]], [" + mt_s +
                   " x [3 x " + ty + "]]* " + tri_a[s] + ", i32 0, i32 " + tc + ", i32 " + std::to_string(k));
            B.emit("  store " + ty + " " + outs[k] + ", " + ty + "* " + gt);
          }
        }
        B.emit("  store i32 " + B.bin("add", "i32", tc, "1") + ", i32* " + tcnt_p);
        B.emit("  br label %" + l_sh);
        B.emit(l_sh + ":");
        std::string is0 = B.icmp("eq", "i32", sc, "0");
        for (size_t s = 0; s < slots.size(); s++) {
          const std::string &ty = slots[s].ty;
          std::string gp0 = B.tmp("gp"), gp1 = B.tmp("gp"), old1 = B.tmp("v"), cv = B.tmp("v");
          B.emit("  " + gp0 + " = getelementptr inbounds [2 x " + ty + "], [2 x " + ty + "]* " + ring_a[s] + ", i32 0, i32 0");
          B.emit("  " + gp1 + " = getelementptr inbounds [2 x " + ty + "], [2 x " + ty + "]* " + ring_a[s] + ", i32 0, i32 1");
          B.emit("  " + old1 + " = load " + ty + ", " + ty + "* " + gp1);
          B.emit("  " + cv + " = load " + ty + ", " + ty + "* " + cur_a[s]);
          std::string old0 = B.tmp("v");
          B.emit("  " + old0 + " = load " + ty + ", " + ty + "* " + gp0);
          std::string is1 = B.icmp("eq", "i32", sc, "1");
          std::string new0 = B.sel(ty.c_str(), is0, cv, B.sel(ty.c_str(), is1, old0, old1));
          std::string new1 = B.sel(ty.c_str(), is0, old1, cv);
          B.emit("  store " + ty + " " + new0 + ", " + ty + "* " + gp0);
          B.emit("  store " + ty + " " + new1 + ", " + ty + "* " + gp1);
        }
        B.emit("  store i32 " + B.bin("add", "i32", sc, "1") + ", i32* " + scnt_p);
        blk_tail[cur_blk] = l_sh;
        for (const auto &el : B.L) fn_out.push_back(el);
        continue;
      }
      if (std::regex_match(l, sm, ret_re)) {
        B.L.clear();
        std::string cb_h = B.tmp("cb");
        if (sm66) {
          std::string cb0 = B.tmp("cb0");
          B.emit("  " + cb0 + " = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 " +
                 std::to_string(D3DMTL_SIDECAR_SPACE) + ", i8 2 }, i32 0, i1 false)");
          B.emit("  " + cb_h + " = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle " + cb0 +
                 ", %dx.types.ResourceProperties { i32 13, i32 512 })");
        } else {
          B.emit("  " + cb_h + " = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 " + std::to_string(cb_rid) + ", i32 0, i1 false)");
        }
        std::string r12 = B.tmp("r12");
        B.emit("  " + r12 + " = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle " + cb_h + ", i32 12)");
        std::string vpx = B.tmp("vpx"), vpy = B.tmp("vpy"), vpw = B.tmp("vpw"), vph = B.tmp("vph");
        B.emit("  " + vpx + " = extractvalue %dx.types.CBufRet.f32 " + r12 + ", 0");
        B.emit("  " + vpy + " = extractvalue %dx.types.CBufRet.f32 " + r12 + ", 1");
        B.emit("  " + vpw + " = extractvalue %dx.types.CBufRet.f32 " + r12 + ", 2");
        B.emit("  " + vph + " = extractvalue %dx.types.CBufRet.f32 " + r12 + ", 3");
        std::string vp_hw = B.fmul(vpw, cr_f32(0.5f));
        std::string vp_hh = B.fmul(vph, cr_f32(0.5f));
        std::string ntris = B.tmp("nt");
        B.emit("  " + ntris + " = load i32, i32* " + tcnt_p);
        B.emit("  store i32 0, i32* " + ti_p);
        std::string l_th = B.lbl("th"), l_tb = B.lbl("tb"), l_tn = B.lbl("tn"), l_td = B.lbl("td");
        B.emit("  br label %" + l_th);
        B.emit(l_th + ":");
        std::string ti = B.tmp("ti");
        B.emit("  " + ti + " = load i32, i32* " + ti_p);
        B.emit("  br i1 " + B.icmp("slt", "i32", ti, ntris) + ", label %" + l_tb + ", label %" + l_td);
        B.emit(l_tb + ":");
        std::string vpos[3][4];
        std::vector<std::string> vclip[3], vcull[3];
        std::vector<std::array<std::string, 3>> vattr(slots.size());
        for (size_t s = 0; s < slots.size(); s++) {
          const std::string &ty = slots[s].ty;
          for (int k = 0; k < 3; k++) {
            std::string gt = B.tmp("gt"), lv = B.tmp("lv");
            B.emit("  " + gt + " = getelementptr inbounds [" + mt_s + " x [3 x " + ty + "]], [" + mt_s +
                   " x [3 x " + ty + "]]* " + tri_a[s] + ", i32 0, i32 " + ti + ", i32 " + std::to_string(k));
            B.emit("  " + lv + " = load " + ty + ", " + ty + "* " + gt);
            if (slots[s].is_pos) vpos[k][slots[s].col] = lv;
            else if (slots[s].is_clip) vclip[k].push_back(lv);
            else if (slots[s].is_cull) vcull[k].push_back(lv);
            else vattr[s][k] = lv;
          }
        }
        CrHullOut H;
        emit_cr_hull_compute(B, A, g_cr_cfg, vpos, vclip, vcull, vpx, vpy, vpw, vph, l_tn, H);
        B.emit("  store i32 0, i32* " + ei_p);
        std::string l_eh = B.lbl("eh"), l_eb = B.lbl("eb"), l_ed = B.lbl("ed");
        B.emit("  br label %" + l_eh);
        B.emit(l_eh + ":");
        std::string si = B.tmp("si");
        B.emit("  " + si + " = load i32, i32* " + ei_p);
        B.emit("  br i1 " + B.icmp("slt", "i32", si, H.hcnt_val) + ", label %" + l_eb + ", label %" + l_ed);
        B.emit(l_eb + ":");
        std::string si_odd = B.icmp("ne", "i32", B.bin("and", "i32", si, "1"), "0");
        std::string half_up = B.bin("lshr", "i32", B.bin("add", "i32", si, "1"), "1");
        std::string half_dn = B.bin("lshr", "i32", si, "1");
        std::string cw_idx = B.sel("i32", B.icmp("eq", "i32", si, "0"), "0",
                                   B.sel("i32", si_odd, half_up, B.bin("sub", "i32", H.hcnt_val, half_dn)));
        std::string ccw_idx = B.sel("i32", B.icmp("eq", "i32", si, "0"), "0",
                                    B.sel("i32", si_odd, B.bin("sub", "i32", H.hcnt_val, half_up), half_dn));
        std::string hidx = B.sel("i32", H.want_cw, cw_idx, ccw_idx);
        std::string ghx = B.tmp("ghx"), ghy = B.tmp("ghy"), hx = B.tmp("hx"), hy = B.tmp("hy");
        B.emit("  " + ghx + " = getelementptr inbounds [16 x float], [16 x float]* " + A.hx + ", i32 0, i32 " + hidx);
        B.emit("  " + hx + " = load float, float* " + ghx);
        B.emit("  " + ghy + " = getelementptr inbounds [16 x float], [16 x float]* " + A.hy + ", i32 0, i32 " + hidx);
        B.emit("  " + hy + " = load float, float* " + ghy);
        std::string nx = B.fsub(B.fdiv(B.fsub(hx, vpx), vp_hw), "1.000000e+00");
        std::string ny = B.fsub("1.000000e+00", B.fdiv(B.fsub(hy, vpy), vp_hh));
        std::string u[3];
        for (int k = 0; k < 3; k++) {
          u[k] = B.fmul(B.fadd(B.fadd(B.fmul(H.cof[k][0], nx), B.fmul(H.cof[k][1], ny)), H.cof[k][2]), H.inv_det);
        }
        std::string cz_nd = emit_cr_exact_const_z(
            B, vpos, B.fadd(B.fadd(B.fmul(u[0], vpos[0][2]), B.fmul(u[1], vpos[1][2])), B.fmul(u[2], vpos[2][2])));
        std::string cz = B.sel("float", H.is_degen, H.degen_z, cz_nd);
        B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(pos_sig) + ", i32 0, i8 0, float " + nx + ")");
        B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(pos_sig) + ", i32 0, i8 1, float " + ny + ")");
        B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(pos_sig) + ", i32 0, i8 2, float " + cz + ")");
        B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(pos_sig) + ", i32 0, i8 3, float 1.000000e+00)");
        std::string uw[3] = {B.fmul(u[0], vpos[0][3]), B.fmul(u[1], vpos[1][3]), B.fmul(u[2], vpos[2][3])};
        for (size_t s = 0; s < slots.size(); s++) {
          if (slots[s].is_pos || slots[s].is_clip || slots[s].is_cull) continue;
          std::string val = vattr[s][0];
          if (slots[s].is_persp) {
            std::string pv = B.fadd(B.fadd(B.fmul(u[0], vattr[s][0]), B.fmul(u[1], vattr[s][1])), B.fmul(u[2], vattr[s][2]));
            val = B.sel("float", H.is_degen, vattr[s][0], pv);
          } else if (slots[s].is_nopersp) {
            std::string npv = B.fadd(B.fadd(B.fmul(uw[0], vattr[s][0]), B.fmul(uw[1], vattr[s][1])), B.fmul(uw[2], vattr[s][2]));
            val = B.sel("float", H.is_degen, vattr[s][0], npv);
          }
          B.emit("  call void @dx.op.storeOutput." + slots[s].suf + "(i32 5, i32 " + std::to_string(slots[s].sig) +
                 ", i32 " + std::to_string(slots[s].row) + ", i8 " + std::to_string(slots[s].col) + ", " +
                 slots[s].ty + " " + val + ")");
        }
        if (denom_sig >= 0) {
          std::string rcp_w = B.fadd(B.fadd(u[0], u[1]), u[2]);
          std::string dv = B.sel("float", H.is_degen, "1.000000e+00", rcp_w);
          B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(denom_sig) + ", i32 0, i8 0, float " + dv + ")");
        }
        if (inner_sig >= 0) {
          std::string iu0 = B.sel("float", H.is_degen, cr_f32(-1.0f), u[0]);
          std::string iu1 = B.sel("float", H.is_degen, cr_f32(-1.0f), u[1]);
          std::string iu2 = B.sel("float", H.is_degen, cr_f32(-1.0f), u[2]);
          B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(inner_sig) + ", i32 0, i8 0, float " + iu0 + ")");
          B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(inner_sig) + ", i32 0, i8 1, float " + iu1 + ")");
          B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(inner_sig) + ", i32 0, i8 2, float " + iu2 + ")");
          B.emit("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(inner_sig) + ", i32 0, i8 3, float " + cz + ")");
        }
        B.emit("  call void @dx.op.emitStream(i32 97, i8 0)");
        B.emit("  store i32 " + B.bin("add", "i32", si, "1") + ", i32* " + ei_p);
        B.emit("  br label %" + l_eh);
        B.emit(l_ed + ":");
        B.emit("  call void @dx.op.cutStream(i32 98, i8 0)");
        B.emit("  br label %" + l_tn);
        B.emit(l_tn + ":");
        B.emit("  store i32 " + B.bin("add", "i32", ti, "1") + ", i32* " + ti_p);
        B.emit("  br label %" + l_th);
        B.emit(l_td + ":");
        for (const auto &el : B.L) fn_out.push_back(el);
        fn_out.push_back(l);
        continue;
      }
    }
    fn_out.push_back(l);
  }
  if (!any_emit) return 0;
  if (!blk_tail.empty()) {
    for (auto &fl : fn_out) {
      if (fl.find(" = phi ") == std::string::npos) continue;
      for (const auto &kv : blk_tail) {
        std::string needle = ", %" + kv.first + " ]";
        std::string repl = ", %" + kv.second + " ]";
        size_t pos = 0;
        while ((pos = fl.find(needle, pos)) != std::string::npos) {
          fl.replace(pos, needle.size(), repl);
          pos += repl.size();
        }
        std::string needle2 = ", %" + kv.first + "]";
        std::string repl2 = ", %" + kv.second + "]";
        pos = 0;
        while ((pos = fl.find(needle2, pos)) != std::string::npos) {
          fl.replace(pos, needle2.size(), repl2);
          pos += repl2.size();
        }
      }
    }
  }

  std::vector<std::string> out_lines;
  out_lines.reserve(lines.size() + fn_out.size() + new_md.size() + 32);
  for (size_t i = 0; i < def_line; i++) {
    if (trim_cr(lines[i]).rfind("!dx.viewIdState = ", 0) == 0) continue;
    out_lines.push_back(lines[i]);
  }
  for (auto &fl : fn_out) out_lines.push_back(std::move(fl));
  for (size_t i = end_line + 1; i < lines.size(); i++) {
    if (trim_cr(lines[i]).rfind("!dx.viewIdState = ", 0) == 0) continue;
    out_lines.push_back(lines[i]);
  }
  std::string text = join_cr_lines(out_lines);

  std::string types;
  if (text.find("%dx.types.Handle =") == std::string::npos) types += "%dx.types.Handle = type { i8* }\n";
  if (text.find("%dx.types.CBufRet.f32 =") == std::string::npos) types += "%dx.types.CBufRet.f32 = type { float, float, float, float }\n";
  if (sm66 && text.find("%dx.types.ResBind =") == std::string::npos) types += "%dx.types.ResBind = type { i32, i32, i32, i8 }\n";
  if (sm66 && text.find("%dx.types.ResourceProperties =") == std::string::npos) types += "%dx.types.ResourceProperties = type { i32, i32 }\n";
  if (text.find("%D3DMTL_SC_CB =") == std::string::npos) types += "%D3DMTL_SC_CB = type { [32 x <4 x i32>] }\n";
  if (!types.empty()) {
    size_t tp = text.find("\ndefine ");
    if (tp != std::string::npos) text.insert(tp + 1, types);
  }
  int max_attr = 0;
  static const std::regex attr_re(R"(attributes\s+#(\d+)\s*=)");
  for (const auto &l : lines) {
    std::smatch am;
    if (l.rfind("attributes ", 0) == 0 && std::regex_search(l, am, attr_re))
      max_attr = std::max(max_attr, std::atoi(am[1].str().c_str()));
  }
  std::string a_rn = "#" + std::to_string(++max_attr);
  std::string a_nw = "#" + std::to_string(++max_attr);
  std::string decls;
  if (sm66) {
    if (text.find("declare %dx.types.Handle @dx.op.createHandleFromBinding(") == std::string::npos)
      decls += "declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) " + a_rn + "\n";
    if (text.find("declare %dx.types.Handle @dx.op.annotateHandle(") == std::string::npos)
      decls += "declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) " + a_rn + "\n";
  } else {
    if (text.find("declare %dx.types.Handle @dx.op.createHandle(") == std::string::npos)
      decls += "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) " + a_rn + "\n";
  }
  if (text.find("declare %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(") == std::string::npos)
    decls += "declare %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32, %dx.types.Handle, i32) " + a_rn + "\n";
  if (text.find("declare float @dx.op.unary.f32(") == std::string::npos)
    decls += "declare float @dx.op.unary.f32(i32, float) " + a_rn + "\n";
  if (text.find("declare void @dx.op.cutStream(") == std::string::npos)
    decls += "declare void @dx.op.cutStream(i32, i8) " + a_nw + "\n";
  if (!decls.empty()) {
    size_t at = text.find("\ndeclare ");
    if (at == std::string::npos) at = text.find("\nattributes ");
    if (at != std::string::npos) text.insert(at + 1, decls);
  }
  std::string attrs = "attributes " + a_rn + " = { nounwind readnone }\nattributes " + a_nw + " = { nounwind }\n";
  size_t mpos = text.find("\n!");
  if (mpos != std::string::npos) text.insert(mpos + 1, attrs);
  if (added_res_root) {
    size_t ep_pos = text.find("\n!dx.entryPoints");
    if (ep_pos != std::string::npos) text.insert(ep_pos + 1, "!dx.resources = !{" + new_res_ref + "}\n");
  }
  for (const auto &nm : new_md) text += "\n" + nm;
  ir.swap(text);
  return 1;
}

int rewrite_ms_cr_ir(std::string &ir, std::string &) {
  auto lines = split_cr_lines(ir);
  CrMd md;
  if (!parse_cr_md(lines, md)) return 0;
  auto epf = split_cr_md(md.body[md.ep_id]);
  auto sigs = split_cr_md(md.body[md.sigs_id]);
  if (sigs.size() < 2) return 0;
  int out_list_id = parse_cr_ref(sigs[1]);
  auto out_elems = parse_cr_sig(md, out_list_id);
  if (out_elems.empty()) return 0;

  int props_id = parse_cr_ref(epf[4]);
  int ms_state_id = -1;
  int in_max_verts = 64, in_max_prims = 64, topo = 2, tg_total = 32;
  if (props_id >= 0 && md.body.count(props_id)) {
    auto pf = split_cr_md(md.body[props_id]);
    for (size_t i = 0; i + 1 < pf.size(); i += 2) {
      int k = parse_cr_int(pf[i], -1);
      if (k == 9) {
        ms_state_id = parse_cr_ref(pf[i + 1]);
        if (ms_state_id >= 0 && md.body.count(ms_state_id)) {
          auto sf = split_cr_md(md.body[ms_state_id]);
          if (sf.size() >= 4) {
            int tid = parse_cr_ref(sf[0]);
            if (tid >= 0 && md.body.count(tid)) {
              auto tf = split_cr_md(md.body[tid]);
              if (tf.size() >= 3) tg_total = parse_cr_int(tf[0], 1) * parse_cr_int(tf[1], 1) * parse_cr_int(tf[2], 1);
            }
            in_max_verts = parse_cr_int(sf[1], 64);
            in_max_prims = parse_cr_int(sf[2], 64);
            topo = parse_cr_int(sf[3], 2);
          }
        }
      }
    }
  }
  if (topo != 2) return 0;
  in_max_verts = std::max(1, in_max_verts);
  in_max_prims = std::max(1, in_max_prims);

  int pos_sig = -1, max_sig_id = -1, max_out_row = -1;
  int num_clips = 0;
  bool any_persp = false;
  struct MsSlot {
    int sig = -1, row = 0, col = 0, comp_type = 9;
    bool is_pos = false, is_clip = false, is_cull = false, is_persp = false, is_nopersp = false;
    std::string ty, suf;
  };
  std::vector<MsSlot> slots;
  std::map<std::tuple<int, int, int>, int> slot_map;
  int next_md = md.max_id + 1;
  std::vector<std::string> new_md;
  std::vector<std::string> new_out_refs;
  for (const auto &e : out_elems) {
    if (e.sig_id > max_sig_id) max_sig_id = e.sig_id;
    if (e.start_row >= 0) max_out_row = std::max(max_out_row, e.start_row + e.rows - 1);
    if (e.sysval == 3) {
      pos_sig = e.sig_id;
      new_out_refs.push_back("!" + std::to_string(e.md_id));
      for (int c = 0; c < 4; c++) {
        slot_map[{e.sig_id, 0, c}] = (int)slots.size();
        slots.push_back({e.sig_id, 0, c, 9, true, false, false, false, false, "float", "f32"});
      }
      continue;
    }
    if (e.sysval == 6 || e.sysval == 7) {
      for (int r = 0; r < e.rows; r++)
        for (int c = 0; c < e.cols; c++) {
          slot_map[{e.sig_id, r, c}] = (int)slots.size();
          slots.push_back({e.sig_id, r, c, 9, false, e.sysval == 6, e.sysval == 7, false, false, "float", "f32"});
          if (e.sysval == 6) num_clips++;
        }
      continue;
    }
    bool rp = (e.comp_type == 9 && e.start_row >= 0 && e.start_row < 64 &&
               ((g_cr_cfg.persp_row_mask >> e.start_row) & 1ull) != 0ull);
    if (rp) {
      any_persp = true;
      int em = next_md++;
      new_md.push_back("!" + std::to_string(em) + " = !{i32 " + std::to_string(e.sig_id) + ", " + e.name +
                       ", i8 " + std::to_string(e.comp_type) + ", i8 " + std::to_string(e.sysval) + ", " +
                       e.sem_idx + ", i8 4, i32 " + std::to_string(e.rows) + ", i8 " + std::to_string(e.cols) +
                       ", i32 " + std::to_string(e.start_row) + ", i8 " + std::to_string(e.start_col) + ", " + e.extra + "}");
      new_out_refs.push_back("!" + std::to_string(em));
    } else {
      new_out_refs.push_back("!" + std::to_string(e.md_id));
    }
    std::string ty, suf;
    cr_comp_ty(e.comp_type, ty, suf);
    for (int r = 0; r < e.rows; r++) {
      int rr = e.start_row >= 0 ? e.start_row + r : -1;
      bool crp = rp || (e.comp_type == 9 && rr >= 0 && rr < 64 && ((g_cr_cfg.persp_row_mask >> rr) & 1ull) != 0ull);
      bool crnp = !crp && (e.comp_type == 9 && rr >= 0 && rr < 64 && ((g_cr_cfg.nopersp_row_mask >> rr) & 1ull) != 0ull);
      for (int c = 0; c < e.cols; c++) {
        slot_map[{e.sig_id, r, c}] = (int)slots.size();
        slots.push_back({e.sig_id, r, c, e.comp_type, false, false, false, crp, crnp, ty, suf});
      }
    }
  }
  if (pos_sig < 0) return 0;

  int idx0_md = next_md++;
  new_md.push_back("!" + std::to_string(idx0_md) + " = !{i32 0}");
  int denom_sig = -1, inner_sig = -1;
  g_cr_denom_row = -1; g_cr_inner_row = -1;
  if (any_persp) {
    int r_d = ++max_out_row;
    g_cr_denom_row = r_d;
    denom_sig = ++max_sig_id;
    int um = next_md++;
    new_md.push_back("!" + std::to_string(um) + " = !{i32 3, i32 1}");
    int em = next_md++;
    new_md.push_back("!" + std::to_string(em) + " = !{i32 " + std::to_string(denom_sig) +
                     ", !\"__D3DMTL_CR_DENOM\", i8 9, i8 0, !" + std::to_string(idx0_md) +
                     ", i8 4, i32 1, i8 1, i32 " + std::to_string(r_d) + ", i8 0, !" + std::to_string(um) + "}");
    new_out_refs.push_back("!" + std::to_string(em));
  }
  if (g_cr_cfg.need_inner) {
    int r_i = ++max_out_row;
    g_cr_inner_row = r_i;
    inner_sig = ++max_sig_id;
    int um = next_md++;
    new_md.push_back("!" + std::to_string(um) + " = !{i32 3, i32 15}");
    int em = next_md++;
    new_md.push_back("!" + std::to_string(em) + " = !{i32 " + std::to_string(inner_sig) +
                     ", !\"__D3DMTL_CR_U\", i8 9, i8 0, !" + std::to_string(idx0_md) +
                     ", i8 4, i32 1, i8 4, i32 " + std::to_string(r_i) + ", i8 0, !" + std::to_string(um) + "}");
    new_out_refs.push_back("!" + std::to_string(em));
  }
  int new_ol = next_md++;
  new_md.push_back("!" + std::to_string(new_ol) + " = !{" + join_cr_md(new_out_refs) + "}");
  sigs[1] = "!" + std::to_string(new_ol);
  lines[md.line[md.sigs_id]] = "!" + std::to_string(md.sigs_id) + " = !{" + join_cr_md(sigs) + "}";

  int out_slot_cnt = 0;
  for (const auto &sl : slots) if (!sl.is_clip && !sl.is_cull) out_slot_cnt++;
  const int per_ov_bytes = (out_slot_cnt + (denom_sig >= 0 ? 1 : 0) + (inner_sig >= 0 ? 4 : 0)) * 4;
  const int in_bytes = in_max_prims * 12 + in_max_verts * (int)slots.size() * 4 + 64;
  const int budget = std::max(4096, 28672 - in_bytes);
  const int max_by_mem = std::max(32, budget / std::max(16, per_ov_bytes + 12));
  const int out_max_verts = std::min(256, std::min(max_by_mem, std::max(64, in_max_verts)));
  const int out_max_prims = std::min(256, std::min(max_by_mem, std::max(64, in_max_prims)));
  if (ms_state_id >= 0 && md.line.count(ms_state_id)) {
    auto sf = split_cr_md(md.body[ms_state_id]);
    if (sf.size() >= 4) {
      sf[1] = "i32 " + std::to_string(out_max_verts);
      sf[2] = "i32 " + std::to_string(out_max_prims);
      lines[md.line[ms_state_id]] = "!" + std::to_string(ms_state_id) + " = !{" + join_cr_md(sf) + "}";
    }
  }

  bool added_res_root = false;
  std::string new_res_ref;
  const int cb_rid = add_sidecar_cb_md(lines, md, next_md, new_md, added_res_root, new_res_ref);
  const bool sm66 = md.sm_minor >= 6;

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

  const std::string imv_s = std::to_string(in_max_verts);
  const std::string imp_s = std::to_string(in_max_prims);
  const std::string omv_s = std::to_string(out_max_verts);
  const std::string omp_s = std::to_string(out_max_prims);
  const std::string tg_s = std::to_string(std::max(1, tg_total));

  std::vector<std::string> globs;
  globs.push_back("@__crm_in_np = internal addrspace(3) global i32 undef, align 4");
  globs.push_back("@__crm_ov_cnt = internal addrspace(3) global i32 undef, align 4");
  globs.push_back("@__crm_op_cnt = internal addrspace(3) global i32 undef, align 4");
  globs.push_back("@__crm_iidx = internal addrspace(3) global [" + imp_s + " x [3 x i32]] undef, align 4");
  globs.push_back("@__crm_oidx = internal addrspace(3) global [" + omp_s + " x [3 x i32]] undef, align 4");
  for (size_t s = 0; s < slots.size(); s++) {
    globs.push_back("@__crm_iv_" + std::to_string(s) + " = internal addrspace(3) global [" + imv_s + " x " + slots[s].ty + "] undef, align 4");
    if (!slots[s].is_clip && !slots[s].is_cull) {
      globs.push_back("@__crm_ov_" + std::to_string(s) + " = internal addrspace(3) global [" + omv_s + " x " + slots[s].ty + "] undef, align 4");
    }
  }
  if (denom_sig >= 0) globs.push_back("@__crm_od = internal addrspace(3) global [" + omv_s + " x float] undef, align 4");
  if (inner_sig >= 0) globs.push_back("@__crm_ou = internal addrspace(3) global [" + omv_s + " x [4 x float]] undef, align 4");

  CrIr B("crm_");
  CrHullAlloca A;
  emit_cr_hull_allocas(B, A, num_clips);
  std::string pi_p = B.tmp("pip"), hi_p = B.tmp("hip"), ti_p = B.tmp("tip");
  B.emit("  " + pi_p + " = alloca i32");
  B.emit("  " + hi_p + " = alloca i32");
  B.emit("  " + ti_p + " = alloca i32");
  std::vector<std::string> pro_alloc = std::move(B.L);
  B.L.clear();

  std::string l_z0 = B.lbl("z0"), l_z1 = B.lbl("z1");
  B.emit("  %__crm_tid = call i32 @dx.op.flattenedThreadIdInGroup.i32(i32 96)");
  B.emit("  br i1 " + B.icmp("eq", "i32", "%__crm_tid", "0") + ", label %" + l_z0 + ", label %" + l_z1);
  B.emit(l_z0 + ":");
  B.emit("  store i32 0, i32 addrspace(3)* @__crm_in_np, align 4");
  B.emit("  store i32 0, i32 addrspace(3)* @__crm_ov_cnt, align 4");
  B.emit("  store i32 0, i32 addrspace(3)* @__crm_op_cnt, align 4");
  B.emit("  br label %" + l_z1);
  B.emit(l_z1 + ":");
  B.emit("  call void @dx.op.barrier(i32 80, i32 9)");
  std::vector<std::string> pro_init = std::move(B.L);
  B.L.clear();

  static const std::regex svo_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.storeVertexOutput\.(\w+)\(i32\s+171,\s*i32\s+(\d+),\s*i32\s+(\d+),\s*i8\s+(\d+),\s*\w+\s+([^,]+),\s*i32\s+([^)]+)\).*$)");
  static const std::regex mc_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.setMeshOutputCounts\(i32\s+168,\s*i32\s+([^,]+),\s*i32\s+([^)]+)\).*$)");
  static const std::regex ei_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.emitIndices\(i32\s+169,\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^)]+)\).*$)");
  static const std::regex ret_re(R"(^(\s*)ret\s+void\s*$)");
  static const std::regex num_lbl_re(R"(^;\s*<label>:(\d+).*)");
  static const std::regex nam_lbl_re(R"(^([A-Za-z0-9_.$]+):(?:\s*;.*)?$)");

  std::string entry_lbl = "0";
  bool found_entry_lbl = false;
  for (size_t j = def_line + 1; j < pro_line; j++) {
    std::smatch sm;
    if (std::regex_match(lines[j], sm, num_lbl_re)) { entry_lbl = sm[1].str(); found_entry_lbl = true; }
    else if (std::regex_match(lines[j], sm, nam_lbl_re)) { entry_lbl = sm[1].str(); found_entry_lbl = true; }
  }
  (void)found_entry_lbl;

  std::vector<std::string> fn_out;
  bool any_mc = false;
  for (size_t i = def_line; i <= end_line; i++) {
    std::string l = lines[i];
    if (i == pro_line) {
      for (const auto &al : pro_alloc) fn_out.push_back(al);
      for (const auto &il : pro_init) fn_out.push_back(il);
    }
    if (i >= pro_line && i < end_line) {
      std::string needle = "%" + entry_lbl + " ]";
      size_t p_phi = l.find(" phi ");
      if (p_phi != std::string::npos) {
        size_t pos = 0;
        while ((pos = l.find(needle, pos)) != std::string::npos) {
          l.replace(pos, needle.size(), "%" + l_z1 + " ]");
          pos += l_z1.size() + 3;
        }
      }
      std::smatch sm;
      if (l.find("@dx.op.setMeshOutputCounts(") != std::string::npos && std::regex_match(l, sm, mc_re)) {
        any_mc = true;
        fn_out.push_back(sm[1].str() + "store i32 " + trim_cr(sm[3].str()) + ", i32 addrspace(3)* @__crm_in_np, align 4");
        continue;
      }
      if (l.find("@dx.op.storeVertexOutput.") != std::string::npos && std::regex_match(l, sm, svo_re)) {
        int sig = std::atoi(sm[3].str().c_str());
        int row = std::atoi(sm[4].str().c_str());
        int col = std::atoi(sm[5].str().c_str());
        auto it = slot_map.find({sig, row, col});
        if (it != slot_map.end()) {
          const std::string &ty = slots[it->second].ty;
          std::string gp = B.tmp("sg");
          fn_out.push_back(sm[1].str() + gp + " = getelementptr inbounds [" + imv_s + " x " + ty + "], [" + imv_s +
                           " x " + ty + "] addrspace(3)* @__crm_iv_" + std::to_string(it->second) + ", i32 0, i32 " + trim_cr(sm[7].str()));
          fn_out.push_back(sm[1].str() + "store " + ty + " " + trim_cr(sm[6].str()) + ", " + ty + " addrspace(3)* " + gp + ", align 4");
          continue;
        }
      }
      if (l.find("@dx.op.emitIndices(") != std::string::npos && std::regex_match(l, sm, ei_re)) {
        std::string pidx = trim_cr(sm[2].str());
        std::string v[3] = {trim_cr(sm[3].str()), trim_cr(sm[4].str()), trim_cr(sm[5].str())};
        for (int k = 0; k < 3; k++) {
          std::string gp = B.tmp("ig");
          fn_out.push_back(sm[1].str() + gp + " = getelementptr inbounds [" + imp_s + " x [3 x i32]], [" + imp_s +
                           " x [3 x i32]] addrspace(3)* @__crm_iidx, i32 0, i32 " + pidx + ", i32 " + std::to_string(k));
          fn_out.push_back(sm[1].str() + "store i32 " + v[k] + ", i32 addrspace(3)* " + gp + ", align 4");
        }
        continue;
      }
      if (std::regex_match(l, sm, ret_re)) {
        B.L.clear();
        B.emit("  call void @dx.op.barrier(i32 80, i32 9)");
        std::string cb_h = B.tmp("cb");
        if (sm66) {
          std::string cb0 = B.tmp("cb0");
          B.emit("  " + cb0 + " = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 " +
                 std::to_string(D3DMTL_SIDECAR_SPACE) + ", i8 2 }, i32 0, i1 false)");
          B.emit("  " + cb_h + " = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle " + cb0 +
                 ", %dx.types.ResourceProperties { i32 13, i32 512 })");
        } else {
          B.emit("  " + cb_h + " = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 " + std::to_string(cb_rid) + ", i32 0, i1 false)");
        }
        std::string r12 = B.tmp("r12");
        B.emit("  " + r12 + " = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle " + cb_h + ", i32 12)");
        std::string vpx = B.tmp("vpx"), vpy = B.tmp("vpy"), vpw = B.tmp("vpw"), vph = B.tmp("vph");
        B.emit("  " + vpx + " = extractvalue %dx.types.CBufRet.f32 " + r12 + ", 0");
        B.emit("  " + vpy + " = extractvalue %dx.types.CBufRet.f32 " + r12 + ", 1");
        B.emit("  " + vpw + " = extractvalue %dx.types.CBufRet.f32 " + r12 + ", 2");
        B.emit("  " + vph + " = extractvalue %dx.types.CBufRet.f32 " + r12 + ", 3");
        std::string vp_hw = B.fmul(vpw, cr_f32(0.5f));
        std::string vp_hh = B.fmul(vph, cr_f32(0.5f));
        std::string in_np = B.tmp("np");
        B.emit("  " + in_np + " = load i32, i32 addrspace(3)* @__crm_in_np, align 4");
        B.emit("  store i32 %__crm_tid, i32* " + pi_p);
        std::string l_ph = B.lbl("mph"), l_pb = B.lbl("mpb"), l_pn = B.lbl("mpn"), l_pd = B.lbl("mpd");
        B.emit("  br label %" + l_ph);
        B.emit(l_ph + ":");
        std::string pidx = B.tmp("pi");
        B.emit("  " + pidx + " = load i32, i32* " + pi_p);
        B.emit("  br i1 " + B.icmp("ult", "i32", pidx, in_np) + ", label %" + l_pb + ", label %" + l_pd);
        B.emit(l_pb + ":");
        std::string iv[3];
        for (int k = 0; k < 3; k++) {
          std::string gi = B.tmp("gi");
          iv[k] = B.tmp("iv");
          B.emit("  " + gi + " = getelementptr inbounds [" + imp_s + " x [3 x i32]], [" + imp_s +
                 " x [3 x i32]] addrspace(3)* @__crm_iidx, i32 0, i32 " + pidx + ", i32 " + std::to_string(k));
          B.emit("  " + iv[k] + " = load i32, i32 addrspace(3)* " + gi + ", align 4");
        }
        std::string vpos[3][4];
        std::vector<std::string> vclip[3], vcull[3];
        std::vector<std::array<std::string, 3>> vattr(slots.size());
        for (size_t s = 0; s < slots.size(); s++) {
          const std::string &ty = slots[s].ty;
          for (int k = 0; k < 3; k++) {
            std::string gv = B.tmp("gv"), lv = B.tmp("lv");
            B.emit("  " + gv + " = getelementptr inbounds [" + imv_s + " x " + ty + "], [" + imv_s +
                   " x " + ty + "] addrspace(3)* @__crm_iv_" + std::to_string(s) + ", i32 0, i32 " + iv[k]);
            B.emit("  " + lv + " = load " + ty + ", " + ty + " addrspace(3)* " + gv + ", align 4");
            if (slots[s].is_pos) vpos[k][slots[s].col] = lv;
            else if (slots[s].is_clip) vclip[k].push_back(lv);
            else if (slots[s].is_cull) vcull[k].push_back(lv);
            else vattr[s][k] = lv;
          }
        }
        CrHullOut H;
        emit_cr_hull_compute(B, A, g_cr_cfg, vpos, vclip, vcull, vpx, vpy, vpw, vph, l_pn, H);
        std::string nt = B.bin("sub", "i32", H.hcnt_val, "2");
        std::string ov_base = B.tmp("ovb"), op_base = B.tmp("opb");
        B.emit("  " + ov_base + " = atomicrmw add i32 addrspace(3)* @__crm_ov_cnt, i32 " + H.hcnt_val + " monotonic");
        B.emit("  " + op_base + " = atomicrmw add i32 addrspace(3)* @__crm_op_cnt, i32 " + nt + " monotonic");
        std::string fit_v = B.icmp("ule", "i32", B.bin("add", "i32", ov_base, H.hcnt_val), omv_s);
        std::string fit_p = B.icmp("ule", "i32", B.bin("add", "i32", op_base, nt), omp_s);
        std::string l_wr = B.lbl("wr");
        B.emit("  br i1 " + B.bin("and", "i1", fit_v, fit_p) + ", label %" + l_wr + ", label %" + l_pn);
        B.emit(l_wr + ":");
        B.emit("  store i32 0, i32* " + hi_p);
        std::string l_vh = B.lbl("vh"), l_vb = B.lbl("vb"), l_vd = B.lbl("vd");
        B.emit("  br label %" + l_vh);
        B.emit(l_vh + ":");
        std::string hj = B.tmp("hj");
        B.emit("  " + hj + " = load i32, i32* " + hi_p);
        B.emit("  br i1 " + B.icmp("slt", "i32", hj, H.hcnt_val) + ", label %" + l_vb + ", label %" + l_vd);
        B.emit(l_vb + ":");
        std::string ov_i = B.bin("add", "i32", ov_base, hj);
        std::string ghx = B.tmp("ghx"), ghy = B.tmp("ghy"), hx = B.tmp("hx"), hy = B.tmp("hy");
        B.emit("  " + ghx + " = getelementptr inbounds [16 x float], [16 x float]* " + A.hx + ", i32 0, i32 " + hj);
        B.emit("  " + hx + " = load float, float* " + ghx);
        B.emit("  " + ghy + " = getelementptr inbounds [16 x float], [16 x float]* " + A.hy + ", i32 0, i32 " + hj);
        B.emit("  " + hy + " = load float, float* " + ghy);
        std::string nx = B.fsub(B.fdiv(B.fsub(hx, vpx), vp_hw), "1.000000e+00");
        std::string ny = B.fsub("1.000000e+00", B.fdiv(B.fsub(hy, vpy), vp_hh));
        std::string u[3];
        for (int k = 0; k < 3; k++) {
          u[k] = B.fmul(B.fadd(B.fadd(B.fmul(H.cof[k][0], nx), B.fmul(H.cof[k][1], ny)), H.cof[k][2]), H.inv_det);
        }
        std::string cz_nd = emit_cr_exact_const_z(
            B, vpos, B.fadd(B.fadd(B.fmul(u[0], vpos[0][2]), B.fmul(u[1], vpos[1][2])), B.fmul(u[2], vpos[2][2])));
        std::string cz = B.sel("float", H.is_degen, H.degen_z, cz_nd);
        std::string uw[3] = {B.fmul(u[0], vpos[0][3]), B.fmul(u[1], vpos[1][3]), B.fmul(u[2], vpos[2][3])};
        std::string pos_vals[4] = {nx, ny, cz, "1.000000e+00"};
        for (size_t s = 0; s < slots.size(); s++) {
          if (slots[s].is_clip || slots[s].is_cull) continue;
          const std::string &ty = slots[s].ty;
          std::string val;
          if (slots[s].is_pos) val = pos_vals[slots[s].col];
          else if (slots[s].is_persp) {
            std::string pv = B.fadd(B.fadd(B.fmul(u[0], vattr[s][0]), B.fmul(u[1], vattr[s][1])), B.fmul(u[2], vattr[s][2]));
            val = B.sel("float", H.is_degen, vattr[s][0], pv);
          } else if (slots[s].is_nopersp) {
            std::string npv = B.fadd(B.fadd(B.fmul(uw[0], vattr[s][0]), B.fmul(uw[1], vattr[s][1])), B.fmul(uw[2], vattr[s][2]));
            val = B.sel("float", H.is_degen, vattr[s][0], npv);
          } else {
            val = vattr[s][0];
          }
          std::string go = B.tmp("go");
          B.emit("  " + go + " = getelementptr inbounds [" + omv_s + " x " + ty + "], [" + omv_s +
                 " x " + ty + "] addrspace(3)* @__crm_ov_" + std::to_string(s) + ", i32 0, i32 " + ov_i);
          B.emit("  store " + ty + " " + val + ", " + ty + " addrspace(3)* " + go + ", align 4");
        }
        if (denom_sig >= 0) {
          std::string dv = B.sel("float", H.is_degen, "1.000000e+00", B.fadd(B.fadd(u[0], u[1]), u[2]));
          std::string go = B.tmp("go");
          B.emit("  " + go + " = getelementptr inbounds [" + omv_s + " x float], [" + omv_s + " x float] addrspace(3)* @__crm_od, i32 0, i32 " + ov_i);
          B.emit("  store float " + dv + ", float addrspace(3)* " + go + ", align 4");
        }
        if (inner_sig >= 0) {
          std::string ivs[4] = {B.sel("float", H.is_degen, cr_f32(-1.0f), u[0]),
                                B.sel("float", H.is_degen, cr_f32(-1.0f), u[1]),
                                B.sel("float", H.is_degen, cr_f32(-1.0f), u[2]), cz};
          for (int c = 0; c < 4; c++) {
            std::string go = B.tmp("go");
            B.emit("  " + go + " = getelementptr inbounds [" + omv_s + " x [4 x float]], [" + omv_s +
                   " x [4 x float]] addrspace(3)* @__crm_ou, i32 0, i32 " + ov_i + ", i32 " + std::to_string(c));
            B.emit("  store float " + ivs[c] + ", float addrspace(3)* " + go + ", align 4");
          }
        }
        B.emit("  store i32 " + B.bin("add", "i32", hj, "1") + ", i32* " + hi_p);
        B.emit("  br label %" + l_vh);
        B.emit(l_vd + ":");
        B.emit("  store i32 0, i32* " + ti_p);
        std::string l_th = B.lbl("th"), l_tb = B.lbl("tb");
        B.emit("  br label %" + l_th);
        B.emit(l_th + ":");
        std::string tj = B.tmp("tj");
        B.emit("  " + tj + " = load i32, i32* " + ti_p);
        B.emit("  br i1 " + B.icmp("slt", "i32", tj, nt) + ", label %" + l_tb + ", label %" + l_pn);
        B.emit(l_tb + ":");
        std::string op_i = B.bin("add", "i32", op_base, tj);
        std::string i_a = B.bin("add", "i32", ov_base, B.bin("add", "i32", tj, "1"));
        std::string i_b = B.bin("add", "i32", ov_base, B.bin("add", "i32", tj, "2"));
        std::string i1 = B.sel("i32", H.want_cw, i_a, i_b);
        std::string i2 = B.sel("i32", H.want_cw, i_b, i_a);
        std::string idxs[3] = {ov_base, i1, i2};
        for (int k = 0; k < 3; k++) {
          std::string go = B.tmp("go");
          B.emit("  " + go + " = getelementptr inbounds [" + omp_s + " x [3 x i32]], [" + omp_s +
                 " x [3 x i32]] addrspace(3)* @__crm_oidx, i32 0, i32 " + op_i + ", i32 " + std::to_string(k));
          B.emit("  store i32 " + idxs[k] + ", i32 addrspace(3)* " + go + ", align 4");
        }
        B.emit("  store i32 " + B.bin("add", "i32", tj, "1") + ", i32* " + ti_p);
        B.emit("  br label %" + l_th);
        B.emit(l_pn + ":");
        B.emit("  store i32 " + B.bin("add", "i32", pidx, tg_s) + ", i32* " + pi_p);
        B.emit("  br label %" + l_ph);
        B.emit(l_pd + ":");
        B.emit("  call void @dx.op.barrier(i32 80, i32 9)");
        std::string raw_ov = B.tmp("rov"), raw_op = B.tmp("rop");
        B.emit("  " + raw_ov + " = load i32, i32 addrspace(3)* @__crm_ov_cnt, align 4");
        B.emit("  " + raw_op + " = load i32, i32 addrspace(3)* @__crm_op_cnt, align 4");
        std::string fin_ov = B.sel("i32", B.icmp("ule", "i32", raw_ov, omv_s), raw_ov, omv_s);
        std::string fin_op = B.sel("i32", B.icmp("ule", "i32", raw_op, omp_s), raw_op, omp_s);
        B.emit("  call void @dx.op.setMeshOutputCounts(i32 168, i32 " + fin_ov + ", i32 " + fin_op + ")");

        B.emit("  store i32 %__crm_tid, i32* " + hi_p);
        std::string l_cvh = B.lbl("cvh"), l_cvb = B.lbl("cvb"), l_cvd = B.lbl("cvd");
        B.emit("  br label %" + l_cvh);
        B.emit(l_cvh + ":");
        std::string cvi = B.tmp("cvi");
        B.emit("  " + cvi + " = load i32, i32* " + hi_p);
        B.emit("  br i1 " + B.icmp("ult", "i32", cvi, fin_ov) + ", label %" + l_cvb + ", label %" + l_cvd);
        B.emit(l_cvb + ":");
        std::vector<std::string> c_lvs(slots.size());
        for (size_t s = 0; s < slots.size(); s++) {
          if (slots[s].is_clip || slots[s].is_cull) continue;
          const std::string &ty = slots[s].ty;
          std::string go = B.tmp("go"), lv = B.tmp("lv");
          B.emit("  " + go + " = getelementptr inbounds [" + omv_s + " x " + ty + "], [" + omv_s +
                 " x " + ty + "] addrspace(3)* @__crm_ov_" + std::to_string(s) + ", i32 0, i32 " + cvi);
          B.emit("  " + lv + " = load " + ty + ", " + ty + " addrspace(3)* " + go + ", align 4");
          c_lvs[s] = lv;
        }
        std::string c_denom_lv;
        if (denom_sig >= 0) {
          std::string go = B.tmp("go"), lv = B.tmp("lv");
          B.emit("  " + go + " = getelementptr inbounds [" + omv_s + " x float], [" + omv_s + " x float] addrspace(3)* @__crm_od, i32 0, i32 " + cvi);
          B.emit("  " + lv + " = load float, float addrspace(3)* " + go + ", align 4");
          c_denom_lv = lv;
        }
        std::string c_inner_lv[4];
        if (inner_sig >= 0) {
          for (int c = 0; c < 4; c++) {
            std::string go = B.tmp("go"), lv = B.tmp("lv");
            B.emit("  " + go + " = getelementptr inbounds [" + omv_s + " x [4 x float]], [" + omv_s +
                   " x [4 x float]] addrspace(3)* @__crm_ou, i32 0, i32 " + cvi + ", i32 " + std::to_string(c));
            B.emit("  " + lv + " = load float, float addrspace(3)* " + go + ", align 4");
            c_inner_lv[c] = lv;
          }
        }
        for (size_t s = 0; s < slots.size(); s++) {
          if (slots[s].is_clip || slots[s].is_cull) continue;
          B.emit("  call void @dx.op.storeVertexOutput." + slots[s].suf + "(i32 171, i32 " + std::to_string(slots[s].sig) +
                 ", i32 " + std::to_string(slots[s].row) + ", i8 " + std::to_string(slots[s].col) + ", " +
                 slots[s].ty + " " + c_lvs[s] + ", i32 " + cvi + ")");
        }
        if (denom_sig >= 0) {
          B.emit("  call void @dx.op.storeVertexOutput.f32(i32 171, i32 " + std::to_string(denom_sig) + ", i32 0, i8 0, float " + c_denom_lv + ", i32 " + cvi + ")");
        }
        if (inner_sig >= 0) {
          for (int c = 0; c < 4; c++) {
            B.emit("  call void @dx.op.storeVertexOutput.f32(i32 171, i32 " + std::to_string(inner_sig) +
                   ", i32 0, i8 " + std::to_string(c) + ", float " + c_inner_lv[c] + ", i32 " + cvi + ")");
          }
        }
        B.emit("  store i32 " + B.bin("add", "i32", cvi, tg_s) + ", i32* " + hi_p);
        B.emit("  br label %" + l_cvh);
        B.emit(l_cvd + ":");

        B.emit("  store i32 %__crm_tid, i32* " + ti_p);
        std::string l_cph = B.lbl("cph"), l_cpb = B.lbl("cpb"), l_cpd = B.lbl("cpd");
        B.emit("  br label %" + l_cph);
        B.emit(l_cph + ":");
        std::string cpi = B.tmp("cpi");
        B.emit("  " + cpi + " = load i32, i32* " + ti_p);
        B.emit("  br i1 " + B.icmp("ult", "i32", cpi, fin_op) + ", label %" + l_cpb + ", label %" + l_cpd);
        B.emit(l_cpb + ":");
        std::string oi[3];
        for (int k = 0; k < 3; k++) {
          std::string go = B.tmp("go");
          oi[k] = B.tmp("oi");
          B.emit("  " + go + " = getelementptr inbounds [" + omp_s + " x [3 x i32]], [" + omp_s +
                 " x [3 x i32]] addrspace(3)* @__crm_oidx, i32 0, i32 " + cpi + ", i32 " + std::to_string(k));
          B.emit("  " + oi[k] + " = load i32, i32 addrspace(3)* " + go + ", align 4");
        }
        B.emit("  call void @dx.op.emitIndices(i32 169, i32 " + cpi + ", i32 " + oi[0] + ", i32 " + oi[1] + ", i32 " + oi[2] + ")");
        B.emit("  store i32 " + B.bin("add", "i32", cpi, tg_s) + ", i32* " + ti_p);
        B.emit("  br label %" + l_cph);
        B.emit(l_cpd + ":");
        for (const auto &el : B.L) fn_out.push_back(el);
        fn_out.push_back(l);
        continue;
      }
    }
    fn_out.push_back(l);
  }
  if (!any_mc) return 0;

  std::vector<std::string> out_lines;
  out_lines.reserve(lines.size() + fn_out.size() + globs.size() + new_md.size() + 32);
  for (size_t i = 0; i < def_line; i++) {
    if (trim_cr(lines[i]).rfind("!dx.viewIdState = ", 0) == 0) continue;
    out_lines.push_back(lines[i]);
  }
  for (const auto &g : globs) out_lines.push_back(g);
  for (auto &fl : fn_out) out_lines.push_back(std::move(fl));
  for (size_t i = end_line + 1; i < lines.size(); i++) {
    if (trim_cr(lines[i]).rfind("!dx.viewIdState = ", 0) == 0) continue;
    out_lines.push_back(lines[i]);
  }
  std::string text = join_cr_lines(out_lines);
  std::string types;
  if (text.find("%dx.types.Handle =") == std::string::npos) types += "%dx.types.Handle = type { i8* }\n";
  if (text.find("%dx.types.CBufRet.f32 =") == std::string::npos) types += "%dx.types.CBufRet.f32 = type { float, float, float, float }\n";
  if (sm66 && text.find("%dx.types.ResBind =") == std::string::npos) types += "%dx.types.ResBind = type { i32, i32, i32, i8 }\n";
  if (sm66 && text.find("%dx.types.ResourceProperties =") == std::string::npos) types += "%dx.types.ResourceProperties = type { i32, i32 }\n";
  if (text.find("%D3DMTL_SC_CB =") == std::string::npos) types += "%D3DMTL_SC_CB = type { [32 x <4 x i32>] }\n";
  if (!types.empty()) {
    size_t tp = text.find("\n@__crm_in_np");
    if (tp == std::string::npos) tp = text.find("\ndefine ");
    if (tp != std::string::npos) text.insert(tp + 1, types);
  }
  int max_attr = 0;
  static const std::regex attr_re(R"(attributes\s+#(\d+)\s*=)");
  for (const auto &l : lines) {
    std::smatch am;
    if (l.rfind("attributes ", 0) == 0 && std::regex_search(l, am, attr_re))
      max_attr = std::max(max_attr, std::atoi(am[1].str().c_str()));
  }
  std::string a_rn = "#" + std::to_string(++max_attr);
  std::string a_nb = "#" + std::to_string(++max_attr);
  std::string decls;
  if (sm66) {
    if (text.find("declare %dx.types.Handle @dx.op.createHandleFromBinding(") == std::string::npos)
      decls += "declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) " + a_rn + "\n";
    if (text.find("declare %dx.types.Handle @dx.op.annotateHandle(") == std::string::npos)
      decls += "declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) " + a_rn + "\n";
  } else {
    if (text.find("declare %dx.types.Handle @dx.op.createHandle(") == std::string::npos)
      decls += "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) " + a_rn + "\n";
  }
  if (text.find("declare %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(") == std::string::npos)
    decls += "declare %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32, %dx.types.Handle, i32) " + a_rn + "\n";
  if (text.find("declare float @dx.op.unary.f32(") == std::string::npos)
    decls += "declare float @dx.op.unary.f32(i32, float) " + a_rn + "\n";
  if (text.find("declare i32 @dx.op.flattenedThreadIdInGroup.i32(") == std::string::npos)
    decls += "declare i32 @dx.op.flattenedThreadIdInGroup.i32(i32) " + a_rn + "\n";
  if (text.find("declare void @dx.op.barrier(") == std::string::npos)
    decls += "declare void @dx.op.barrier(i32, i32) " + a_nb + "\n";
  if (!decls.empty()) {
    size_t at = text.find("\ndeclare ");
    if (at == std::string::npos) at = text.find("\nattributes ");
    if (at != std::string::npos) text.insert(at + 1, decls);
  }
  std::string attrs = "attributes " + a_rn + " = { nounwind readnone }\nattributes " + a_nb + " = { noduplicate nounwind }\n";
  size_t mpos = text.find("\n!");
  if (mpos != std::string::npos) text.insert(mpos + 1, attrs);
  if (added_res_root) {
    size_t ep_pos = text.find("\n!dx.entryPoints");
    if (ep_pos != std::string::npos) text.insert(ep_pos + 1, "!dx.resources = !{" + new_res_ref + "}\n");
  }
  for (const auto &nm : new_md) text += "\n" + nm;
  ir.swap(text);
  return 1;
}

int rewrite_ps_cr_ir(std::string &ir, std::string &) {
  const bool need_denom = (g_cr_denom_row >= 0);
  const bool need_inner = (g_cr_inner_row >= 0) && (ir.find("@dx.op.innerCoverage.i32(") != std::string::npos);
  const bool has_late_z = (ir.find("@dx.op.discard(") != std::string::npos) ||
                          (ir.find("@dx.op.bufferStore.") != std::string::npos) ||
                          (ir.find("@dx.op.rawBufferStore.") != std::string::npos) ||
                          (ir.find("@dx.op.atomicBinOp.") != std::string::npos) ||
                          (ir.find("@dx.op.textureStore.") != std::string::npos);
  bool need_clamp_depth = g_cr_clamp_depth && has_late_z;
  if (!need_denom && !need_inner && !need_clamp_depth) return 0;

  auto lines = split_cr_lines(ir);
  CrMd md;
  if (!parse_cr_md(lines, md)) return 0;
  auto sigs = split_cr_md(md.body[md.sigs_id]);
  if (sigs.empty()) return 0;
  int in_list_id = parse_cr_ref(sigs[0]);
  auto in_elems = parse_cr_sig(md, in_list_id);
  std::vector<CrSigElem> out_elems;
  if (sigs.size() >= 2) {
    int out_list_id = parse_cr_ref(sigs[1]);
    if (out_list_id >= 0) out_elems = parse_cr_sig(md, out_list_id);
  }
  for (const auto &oe : out_elems) {
    if (oe.sysval == 17 || oe.sysval == 18 || oe.sysval == 19) need_clamp_depth = false;
  }

  int next_md = md.max_id + 1;
  std::vector<std::string> new_md;
  std::vector<std::string> new_in_refs;
  std::set<int> persp_sigs;
  int pos_sig = -1, max_sig_id = -1;
  for (const auto &e : in_elems) {
    if (e.sig_id > max_sig_id) max_sig_id = e.sig_id;
    if (e.sysval == 3) {
      pos_sig = e.sig_id;
      if (need_clamp_depth) {
        int um = next_md++;
        new_md.push_back("!" + std::to_string(um) + " = !{i32 3, i32 15}");
        int em = next_md++;
        new_md.push_back("!" + std::to_string(em) + " = !{i32 " + std::to_string(e.sig_id) + ", " + e.name +
                         ", i8 " + std::to_string(e.comp_type) + ", i8 " + std::to_string(e.sysval) + ", " +
                         e.sem_idx + ", i8 " + std::to_string(e.interp) + ", i32 " + std::to_string(e.rows) +
                         ", i8 " + std::to_string(e.cols) + ", i32 " + std::to_string(e.start_row) +
                         ", i8 " + std::to_string(e.start_col) + ", !" + std::to_string(um) + "}");
        new_in_refs.push_back("!" + std::to_string(em));
        continue;
      }
    }
    if (need_denom && e.sysval == 0 && e.comp_type == 9 && (e.interp == 2 || e.interp == 3 || e.interp == 6)) {
      persp_sigs.insert(e.sig_id);
      int em = next_md++;
      new_md.push_back("!" + std::to_string(em) + " = !{i32 " + std::to_string(e.sig_id) + ", " + e.name +
                       ", i8 " + std::to_string(e.comp_type) + ", i8 " + std::to_string(e.sysval) + ", " +
                       e.sem_idx + ", i8 4, i32 " + std::to_string(e.rows) + ", i8 " + std::to_string(e.cols) +
                       ", i32 " + std::to_string(e.start_row) + ", i8 " + std::to_string(e.start_col) + ", " + e.extra + "}");
      new_in_refs.push_back("!" + std::to_string(em));
    } else {
      new_in_refs.push_back("!" + std::to_string(e.md_id));
    }
  }
  const bool do_denom = need_denom && !persp_sigs.empty();
  if (!do_denom && !need_inner && !need_clamp_depth) return 0;

  int idx0_md = next_md++;
  new_md.push_back("!" + std::to_string(idx0_md) + " = !{i32 0}");
  if ((need_inner || need_clamp_depth) && pos_sig < 0) {
    pos_sig = ++max_sig_id;
    int um = next_md++;
    new_md.push_back("!" + std::to_string(um) + " = !{i32 3, i32 7}");
    int em = next_md++;
    new_md.push_back("!" + std::to_string(em) + " = !{i32 " + std::to_string(pos_sig) +
                     ", !\"SV_Position\", i8 9, i8 3, !" + std::to_string(idx0_md) +
                     ", i8 4, i32 1, i8 4, i32 0, i8 0, !" + std::to_string(um) + "}");
    new_in_refs.push_back("!" + std::to_string(em));
  }
  int denom_sig = -1, inner_sig = -1, depth_sig = -1;
  if (do_denom) {
    denom_sig = ++max_sig_id;
    int um = next_md++;
    new_md.push_back("!" + std::to_string(um) + " = !{i32 3, i32 1}");
    int em = next_md++;
    new_md.push_back("!" + std::to_string(em) + " = !{i32 " + std::to_string(denom_sig) +
                     ", !\"__D3DMTL_CR_DENOM\", i8 9, i8 0, !" + std::to_string(idx0_md) +
                     ", i8 4, i32 1, i8 1, i32 " + std::to_string(g_cr_denom_row) + ", i8 0, !" + std::to_string(um) + "}");
    new_in_refs.push_back("!" + std::to_string(em));
  }
  if (need_inner) {
    inner_sig = ++max_sig_id;
    int um = next_md++;
    new_md.push_back("!" + std::to_string(um) + " = !{i32 3, i32 15}");
    int em = next_md++;
    new_md.push_back("!" + std::to_string(em) + " = !{i32 " + std::to_string(inner_sig) +
                     ", !\"__D3DMTL_CR_U\", i8 9, i8 0, !" + std::to_string(idx0_md) +
                     ", i8 4, i32 1, i8 4, i32 " + std::to_string(g_cr_inner_row) + ", i8 0, !" + std::to_string(um) + "}");
    new_in_refs.push_back("!" + std::to_string(em));
  }
  int new_il = next_md++;
  new_md.push_back("!" + std::to_string(new_il) + " = !{" + join_cr_md(new_in_refs) + "}");
  sigs[0] = "!" + std::to_string(new_il);
  if (need_clamp_depth) {
    int max_osig = -1;
    std::vector<std::string> new_out_refs;
    for (const auto &oe : out_elems) {
      if (oe.sig_id > max_osig) max_osig = oe.sig_id;
      new_out_refs.push_back("!" + std::to_string(oe.md_id));
    }
    depth_sig = max_osig + 1;
    int dm = next_md++;
    new_md.push_back("!" + std::to_string(dm) + " = !{i32 " + std::to_string(depth_sig) +
                     ", !\"SV_Depth\", i8 9, i8 17, !" + std::to_string(idx0_md) +
                     ", i8 0, i32 1, i8 1, i32 -1, i8 -1, null}");
    new_out_refs.push_back("!" + std::to_string(dm));
    int new_ol = next_md++;
    new_md.push_back("!" + std::to_string(new_ol) + " = !{" + join_cr_md(new_out_refs) + "}");
    if (sigs.size() < 2) sigs.push_back("null");
    sigs[1] = "!" + std::to_string(new_ol);
  }
  lines[md.line[md.sigs_id]] = "!" + std::to_string(md.sigs_id) + " = !{" + join_cr_md(sigs) + "}";

  bool added_res_root = false;
  std::string new_res_ref;
  int cb_rid = -1;
  const bool sm66 = md.sm_minor >= 6;
  if (need_inner || need_clamp_depth) {
    cb_rid = add_sidecar_cb_md(lines, md, next_md, new_md, added_res_root, new_res_ref);
  }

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

  CrIr P("crp_");
  if (do_denom) {
    P.emit("  %__cr_denom = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(denom_sig) + ", i32 0, i8 0, i32 undef)");
  }
  std::string cb_h;
  if (need_inner || need_clamp_depth) {
    cb_h = P.tmp("cb");
    if (sm66) {
      std::string cb0 = P.tmp("cb0");
      P.emit("  " + cb0 + " = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 " +
             std::to_string(D3DMTL_SIDECAR_SPACE) + ", i8 2 }, i32 0, i1 false)");
      P.emit("  " + cb_h + " = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle " + cb0 +
             ", %dx.types.ResourceProperties { i32 13, i32 512 })");
    } else {
      P.emit("  " + cb_h + " = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 " + std::to_string(cb_rid) + ", i32 0, i1 false)");
    }
  }
  if (need_inner) {
    std::string r12 = P.tmp("r12");
    P.emit("  " + r12 + " = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle " + cb_h + ", i32 12)");
    std::string vpx = P.tmp("vpx"), vpy = P.tmp("vpy"), vpw = P.tmp("vpw"), vph = P.tmp("vph");
    P.emit("  " + vpx + " = extractvalue %dx.types.CBufRet.f32 " + r12 + ", 0");
    P.emit("  " + vpy + " = extractvalue %dx.types.CBufRet.f32 " + r12 + ", 1");
    P.emit("  " + vpw + " = extractvalue %dx.types.CBufRet.f32 " + r12 + ", 2");
    P.emit("  " + vph + " = extractvalue %dx.types.CBufRet.f32 " + r12 + ", 3");
    std::string px = P.tmp("px"), py = P.tmp("py");
    P.emit("  " + px + " = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(pos_sig) + ", i32 0, i8 0, i32 undef)");
    P.emit("  " + py + " = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(pos_sig) + ", i32 0, i8 1, i32 undef)");
    std::string u[4];
    for (int c = 0; c < 4; c++) {
      u[c] = P.tmp("iu");
      P.emit("  " + u[c] + " = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(inner_sig) +
             ", i32 0, i8 " + std::to_string(c) + ", i32 undef)");
    }
    auto corner_span = [&](const std::string &f) {
      std::string dx = P.tmp("dx"), dy = P.tmp("dy");
      P.emit("  " + dx + " = call float @dx.op.unary.f32(i32 85, float " + f + ")");
      P.emit("  " + dy + " = call float @dx.op.unary.f32(i32 86, float " + f + ")");
      return P.fmul(cr_f32(0.5f), P.fadd(P.fabs(dx), P.fabs(dy)));
    };
    const std::string eps = cr_f32(1e-5f);
    std::string ok = "true";
    for (int k = 0; k < 3; k++) {
      std::string mn = P.fsub(u[k], corner_span(u[k]));
      ok = P.bin("and", "i1", ok, P.fcmp("oge", mn, eps));
    }
    std::string rcpw = P.fadd(P.fadd(u[0], u[1]), u[2]);
    ok = P.bin("and", "i1", ok, P.fcmp("ogt", P.fsub(rcpw, corner_span(rcpw)), eps));
    if (g_cr_depth_clip) {
      std::string spz = corner_span(u[3]);
      ok = P.bin("and", "i1", ok, P.fcmp("oge", P.fsub(u[3], spz), eps));
      ok = P.bin("and", "i1", ok, P.fcmp("ole", P.fadd(u[3], spz), cr_f32(1.0f - 1e-5f)));
    }
    std::string pxf = P.fsub(px, cr_f32(0.5f));
    std::string pyf = P.fsub(py, cr_f32(0.5f));
    ok = P.bin("and", "i1", ok, P.fcmp("oge", pxf, vpx));
    ok = P.bin("and", "i1", ok, P.fcmp("ole", P.fadd(pxf, "1.000000e+00"), P.fadd(vpx, vpw)));
    ok = P.bin("and", "i1", ok, P.fcmp("oge", pyf, vpy));
    ok = P.bin("and", "i1", ok, P.fcmp("ole", P.fadd(pyf, "1.000000e+00"), P.fadd(vpy, vph)));
    P.emit("  %__cr_inner_i32 = zext i1 " + ok + " to i32");
  }
  if (need_clamp_depth) {
    std::string r13 = P.tmp("r13");
    P.emit("  " + r13 + " = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle " + cb_h + ", i32 13)");
    std::string mz0 = P.tmp("mz0"), mz1 = P.tmp("mz1"), pz = P.tmp("pz");
    P.emit("  " + mz0 + " = extractvalue %dx.types.CBufRet.f32 " + r13 + ", 0");
    P.emit("  " + mz1 + " = extractvalue %dx.types.CBufRet.f32 " + r13 + ", 1");
    std::string zlo = P.sel("float", P.fcmp("olt", mz0, mz1), mz0, mz1);
    std::string zhi = P.sel("float", P.fcmp("ogt", mz0, mz1), mz0, mz1);
    P.emit("  " + pz + " = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(pos_sig) + ", i32 0, i8 2, i32 undef)");
    std::string z1 = P.sel("float", P.fcmp("ogt", pz, zlo), pz, zlo);
    P.emit("  %__cr_zc = select i1 " + P.fcmp("olt", z1, zhi) + ", float " + z1 + ", float " + zhi);
  }

  static const std::regex ld_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+float\s+@dx\.op\.loadInput\.f32\(i32\s+4,\s*i32\s+(\d+),\s*i32\s+(\d+),\s*i8\s+(\d+),\s*i32\s+([^)]+)\).*$)");
  static const std::regex ec_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+float\s+@dx\.op\.evalCentroid\.f32\(i32\s+89,\s*i32\s+(\d+),\s*i32\s+(\d+),\s*i8\s+(\d+)\).*$)");
  static const std::regex ic_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+i32\s+@dx\.op\.innerCoverage\.i32\(i32\s+92\).*$)");
  static const std::regex ret_re(R"(^(\s*)ret\s+void\s*$)");

  std::vector<std::string> out_lines;
  out_lines.reserve(lines.size() + P.L.size() + new_md.size() + 32);
  int rep = 0, uid = 0;
  for (size_t i = 0; i < lines.size(); i++) {
    const auto &l = lines[i];
    if (trim_cr(l).rfind("!dx.viewIdState = ", 0) == 0) continue;
    if (need_inner && l.rfind("declare ", 0) == 0 && l.find("@dx.op.innerCoverage.i32(") != std::string::npos) continue;
    if (do_denom && l.rfind("declare ", 0) == 0 && l.find("@dx.op.evalCentroid.f32(") != std::string::npos) continue;
    if (i == pro_line) {
      for (const auto &pl : P.L) out_lines.push_back(pl);
    }
    if (i >= pro_line && i < end_line) {
      std::smatch sm;
      if (need_inner && l.find("@dx.op.innerCoverage.i32(") != std::string::npos && std::regex_match(l, sm, ic_re)) {
        out_lines.push_back(sm[1].str() + sm[2].str() + " = add i32 0, %__cr_inner_i32");
        rep++;
        continue;
      }
      if (do_denom && l.find("@dx.op.loadInput.f32(") != std::string::npos && std::regex_match(l, sm, ld_re)) {
        int sig = std::atoi(sm[3].str().c_str());
        if (persp_sigs.count(sig)) {
          std::string t = "%__cr_pn" + std::to_string(++uid);
          out_lines.push_back(sm[1].str() + t + " = call float @dx.op.loadInput.f32(i32 4, i32 " + sm[3].str() +
                              ", i32 " + sm[4].str() + ", i8 " + sm[5].str() + ", i32 " + sm[6].str() + ")");
          out_lines.push_back(sm[1].str() + sm[2].str() + " = fdiv float " + t + ", %__cr_denom");
          rep++;
          continue;
        }
      }
      if (do_denom && l.find("@dx.op.evalCentroid.f32(") != std::string::npos && std::regex_match(l, sm, ec_re)) {
        int sig = std::atoi(sm[3].str().c_str());
        if (persp_sigs.count(sig)) {
          std::string t = "%__cr_ec" + std::to_string(++uid);
          out_lines.push_back(sm[1].str() + t + " = call float @dx.op.loadInput.f32(i32 4, i32 " + sm[3].str() +
                              ", i32 " + sm[4].str() + ", i8 " + sm[5].str() + ", i32 undef)");
          out_lines.push_back(sm[1].str() + sm[2].str() + " = fdiv float " + t + ", %__cr_denom");
          rep++;
          continue;
        }
      }
      if (need_clamp_depth && std::regex_match(l, sm, ret_re)) {
        out_lines.push_back(sm[1].str() + "call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(depth_sig) +
                            ", i32 0, i8 0, float %__cr_zc)");
        out_lines.push_back(l);
        rep++;
        continue;
      }
    }
    out_lines.push_back(l);
  }
  if (!rep) return 0;

  std::string text = join_cr_lines(out_lines);
  if (need_inner || need_clamp_depth) {
    std::string types;
    if (text.find("%dx.types.Handle =") == std::string::npos) types += "%dx.types.Handle = type { i8* }\n";
    if (text.find("%dx.types.CBufRet.f32 =") == std::string::npos) types += "%dx.types.CBufRet.f32 = type { float, float, float, float }\n";
    if (sm66 && text.find("%dx.types.ResBind =") == std::string::npos) types += "%dx.types.ResBind = type { i32, i32, i32, i8 }\n";
    if (sm66 && text.find("%dx.types.ResourceProperties =") == std::string::npos) types += "%dx.types.ResourceProperties = type { i32, i32 }\n";
    if (text.find("%D3DMTL_SC_CB =") == std::string::npos) types += "%D3DMTL_SC_CB = type { [32 x <4 x i32>] }\n";
    if (!types.empty()) {
      size_t tp = text.find("\ndefine ");
      if (tp != std::string::npos) text.insert(tp + 1, types);
    }
  }
  int max_attr = 0;
  static const std::regex attr_re(R"(attributes\s+#(\d+)\s*=)");
  for (const auto &l : lines) {
    std::smatch am;
    if (l.rfind("attributes ", 0) == 0 && std::regex_search(l, am, attr_re))
      max_attr = std::max(max_attr, std::atoi(am[1].str().c_str()));
  }
  std::string a_rn = "#" + std::to_string(++max_attr);
  std::string a_nw = "#" + std::to_string(++max_attr);
  std::string decls;
  if (text.find("declare float @dx.op.loadInput.f32(") == std::string::npos)
    decls += "declare float @dx.op.loadInput.f32(i32, i32, i32, i8, i32) " + a_rn + "\n";
  if (need_clamp_depth && text.find("declare void @dx.op.storeOutput.f32(") == std::string::npos)
    decls += "declare void @dx.op.storeOutput.f32(i32, i32, i32, i8, float) " + a_nw + "\n";
  if (need_inner || need_clamp_depth) {
    if (sm66) {
      if (text.find("declare %dx.types.Handle @dx.op.createHandleFromBinding(") == std::string::npos)
        decls += "declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) " + a_rn + "\n";
      if (text.find("declare %dx.types.Handle @dx.op.annotateHandle(") == std::string::npos)
        decls += "declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) " + a_rn + "\n";
    } else {
      if (text.find("declare %dx.types.Handle @dx.op.createHandle(") == std::string::npos)
        decls += "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) " + a_rn + "\n";
    }
    if (text.find("declare %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(") == std::string::npos)
      decls += "declare %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32, %dx.types.Handle, i32) " + a_rn + "\n";
  }
  if (need_inner && text.find("declare float @dx.op.unary.f32(") == std::string::npos)
    decls += "declare float @dx.op.unary.f32(i32, float) " + a_rn + "\n";
  if (!decls.empty()) {
    size_t at = text.find("\ndeclare ");
    if (at == std::string::npos) at = text.find("\nattributes ");
    if (at != std::string::npos) text.insert(at + 1, decls);
    size_t mp = text.find("\n!");
    if (mp != std::string::npos)
      text.insert(mp + 1, "attributes " + a_rn + " = { nounwind readnone }\nattributes " + a_nw + " = { nounwind }\n");
  }
  if (added_res_root) {
    size_t ep_pos = text.find("\n!dx.entryPoints");
    if (ep_pos != std::string::npos) text.insert(ep_pos + 1, "!dx.resources = !{" + new_res_ref + "}\n");
  }
  for (const auto &nm : new_md) text += "\n" + nm;
  ir.swap(text);
  return rep;
}

}

void dxil_ps_analyze_conservative(
    const void *ps_code, size_t ps_size,
    bool *out_need_inner, uint64_t *out_persp_rows, uint64_t *out_nopersp_rows) {
  if (out_need_inner) *out_need_inner = false;
  if (out_persp_rows) *out_persp_rows = 0;
  if (out_nopersp_rows) *out_nopersp_rows = 0;
  if (!ps_code || !ps_size) return;
  g_cr_ps_info = {};
  std::vector<uint8_t> dummy;
  int rep = 0;
  std::string err;
  dxil_transform_ir(ps_code, ps_size, &dummy, &rep, err, scan_ps_cr_ir, nullptr);
  if (out_need_inner) *out_need_inner = g_cr_ps_info.need_inner;
  if (out_persp_rows) *out_persp_rows = g_cr_ps_info.persp_rows;
  if (out_nopersp_rows) *out_nopersp_rows = g_cr_ps_info.nopersp_rows;
}

bool dxil_vs_synth_conservative_gs(
    const void *stage_code, size_t stage_size, const ConservativeConfig &cfg,
    std::vector<uint8_t> *out_stage, std::vector<uint8_t> *out_gs,
    int *out_denom_row, int *out_inner_row, std::string &err) {
  if (out_denom_row) *out_denom_row = -1;
  if (out_inner_row) *out_inner_row = -1;
  if (!stage_code || !stage_size || !out_stage || !out_gs) return false;
  CrStageCtx ctx;
  g_cr_stage_ctx = &ctx;
  int rep = 0;
  bool ok = dxil_transform_ir(stage_code, stage_size, out_stage, &rep, err, rewrite_stage_for_cr_ir, "D3D12MTL_DUMP_CR_VS");
  g_cr_stage_ctx = nullptr;
  if (!ok || rep <= 0 || ctx.bad) return false;
  int denom_row = -1, inner_row = -1;
  std::string gs_ir = build_synth_cr_gs_ir(ctx, cfg, &denom_row, &inner_row);
  if (const char *dump = getenv("D3D12MTL_DUMP_CR_GS")) {
    if (FILE *f = fopen(dump, "w")) { fwrite(gs_ir.data(), 1, gs_ir.size(), f); fclose(f); }
  }
  if (!dxil_assemble_ir(gs_ir, out_gs, err)) return false;
  if (out_denom_row) *out_denom_row = denom_row;
  if (out_inner_row) *out_inner_row = inner_row;
  return true;
}

bool dxil_gs_rewrite_conservative(
    const void *gs_code, size_t gs_size, const ConservativeConfig &cfg,
    std::vector<uint8_t> *out_gs,
    int *out_denom_row, int *out_inner_row, std::string &err) {
  if (out_denom_row) *out_denom_row = -1;
  if (out_inner_row) *out_inner_row = -1;
  if (!gs_code || !gs_size || !out_gs) return false;
  g_cr_cfg = cfg;
  g_cr_denom_row = -1;
  g_cr_inner_row = -1;
  int rep = 0;
  bool ok = dxil_transform_ir(gs_code, gs_size, out_gs, &rep, err, rewrite_gs_cr_ir, "D3D12MTL_DUMP_CR_GSRW");
  if (out_denom_row) *out_denom_row = g_cr_denom_row;
  if (out_inner_row) *out_inner_row = g_cr_inner_row;
  return ok && rep > 0;
}

bool dxil_ms_rewrite_conservative(
    const void *ms_code, size_t ms_size, const ConservativeConfig &cfg,
    std::vector<uint8_t> *out_ms,
    int *out_denom_row, int *out_inner_row, std::string &err) {
  if (out_denom_row) *out_denom_row = -1;
  if (out_inner_row) *out_inner_row = -1;
  if (!ms_code || !ms_size || !out_ms) return false;
  g_cr_cfg = cfg;
  g_cr_denom_row = -1;
  g_cr_inner_row = -1;
  int rep = 0;
  bool ok = dxil_transform_ir(ms_code, ms_size, out_ms, &rep, err, rewrite_ms_cr_ir, "D3D12MTL_DUMP_CR_MS");
  if (out_denom_row) *out_denom_row = g_cr_denom_row;
  if (out_inner_row) *out_inner_row = g_cr_inner_row;
  return ok && rep > 0;
}

bool dxil_ps_patch_conservative(
    const void *ps_code, size_t ps_size, int denom_row, int inner_row, bool depth_clip,
    bool clamp_depth, std::vector<uint8_t> *out_ps, std::string &err) {
  if (!ps_code || !ps_size || !out_ps) return false;
  if (denom_row < 0 && inner_row < 0 && !clamp_depth) return false;
  g_cr_denom_row = denom_row;
  g_cr_inner_row = inner_row;
  g_cr_depth_clip = depth_clip;
  g_cr_clamp_depth = clamp_depth;
  int rep = 0;
  bool ok = dxil_transform_ir(ps_code, ps_size, out_ps, &rep, err, rewrite_ps_cr_ir, "D3D12MTL_DUMP_CR_PS");
  g_cr_denom_row = -1;
  g_cr_inner_row = -1;
  g_cr_clamp_depth = false;
  return ok && rep > 0;
}

}
