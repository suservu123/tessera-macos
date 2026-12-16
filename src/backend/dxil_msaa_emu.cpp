#include "dxil_msaa_emu.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);

namespace {

constexpr uint32_t kMsaaFbfSpace = 0x4C4F50;

int enc6_msaa(char c) {
  if (c >= 'a' && c <= 'z') return c - 'a';
  if (c >= 'A' && c <= 'Z') return 26 + (c - 'A');
  if (c >= '0' && c <= '9') return 52 + (c - '0');
  if (c == '.') return 62;
  if (c == '_') return 63;
  return -1;
}

bool bc_has_tok(const uint8_t *buf, size_t len, const char *needle) {
  const size_t nlen = std::strlen(needle);
  if (!nlen || nlen > 30 || len < nlen) return false;
  for (size_t i = 0; i + nlen <= len; i++) {
    if (buf[i] == (uint8_t)needle[0] && std::memcmp(buf + i, needle, nlen) == 0) return true;
  }
  uint8_t codes[32];
  for (size_t i = 0; i < nlen; i++) {
    int v = enc6_msaa(needle[i]);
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

thread_local uint32_t g_rt_sample_count = 1;
thread_local uint32_t g_hw_sample_count = 1;
thread_local uint32_t g_msaa_flags = 0;
thread_local uint32_t g_eff_sample_mask = ~0u;
thread_local bool g_out_needs_fbf = false;

std::vector<std::string> split_ms_lines(const std::string &s) {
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

std::string join_ms_lines(const std::vector<std::string> &v) {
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

std::string trim_ms(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_ms_md(const std::string &body) {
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
        fields.push_back(trim_ms(body.substr(start, i - start)));
        start = i + 1;
      }
    }
  }
  if (start <= body.size()) fields.push_back(trim_ms(body.substr(start)));
  return fields;
}

std::string join_ms_md(const std::vector<std::string> &fields) {
  std::string r;
  for (size_t i = 0; i < fields.size(); i++) {
    if (i) r += ", ";
    r += fields[i];
  }
  return r;
}

int parse_ms_ref(const std::string &s) {
  size_t p = s.find('!');
  if (p == std::string::npos || p + 1 >= s.size() || s[p + 1] < '0' || s[p + 1] > '9') return -1;
  return std::atoi(s.c_str() + p + 1);
}

int parse_ms_int(const std::string &s, int def = 0) {
  size_t p = s.find_last_of(' ');
  const char *c = (p == std::string::npos) ? s.c_str() : s.c_str() + p + 1;
  if ((*c >= '0' && *c <= '9') || *c == '-') return std::atoi(c);
  return def;
}

int rewrite_rt_sample_query_ir(std::string &ir, std::string &) {
  g_out_needs_fbf = false;
  const uint32_t sc = g_rt_sample_count ? g_rt_sample_count : 1u;
  const uint32_t hw_sc = g_hw_sample_count ? g_hw_sample_count : sc;
  const bool centered = (g_msaa_flags & 1u) != 0u;
  const bool forced_1x = (g_msaa_flags & 2u) != 0u;
  const bool allow_fbf_cov = (g_msaa_flags & 4u) != 0u;
  const bool emu8 = (sc == 8u && hw_sc == 4u);
  const uint32_t full_mask = sc >= 32u ? ~0u : ((1u << sc) - 1u);
  const uint32_t eff_sm = (g_eff_sample_mask == ~0u || (g_eff_sample_mask & full_mask) == full_mask)
                              ? ~0u
                              : (g_eff_sample_mask & full_mask);
  const bool partial_sm = (sc > 1u && eff_sm != ~0u);

  const bool has_q = ir.find("@dx.op.renderTargetGetSampleCount(") != std::string::npos ||
                     ir.find("@dx.op.renderTargetGetSamplePosition(") != std::string::npos;
  const bool has_cov_in = (emu8 || forced_1x) && ir.find("@dx.op.coverage.i32(") != std::string::npos;
  const bool has_si_in = emu8 && ir.find("@dx.op.sampleIndex.i32(") != std::string::npos;

  auto lines = split_ms_lines(ir);
  std::map<int, std::string> md_body;
  std::map<int, size_t> md_line;
  int max_md = 0, ep_id = -1, res_root_id = -1, sm_id = -1;
  static const std::regex node_re(R"(^!(\d+)\s*=\s*!\{(.*)\}\s*$)");
  static const std::regex ep_re(R"(^!dx\.entryPoints\s*=\s*!\{!(\d+)\})");
  static const std::regex res_re(R"(^!dx\.resources\s*=\s*!\{!(\d+)\})");
  static const std::regex sm_re(R"(^!dx\.shaderModel\s*=\s*!\{!(\d+)\})");
  for (size_t i = 0; i < lines.size(); i++) {
    const auto &l = lines[i];
    std::smatch sm;
    if (l.rfind("!dx.entryPoints", 0) == 0 && std::regex_search(l, sm, ep_re)) ep_id = std::atoi(sm[1].str().c_str());
    else if (l.rfind("!dx.resources", 0) == 0 && std::regex_search(l, sm, res_re)) res_root_id = std::atoi(sm[1].str().c_str());
    else if (l.rfind("!dx.shaderModel", 0) == 0 && std::regex_search(l, sm, sm_re)) sm_id = std::atoi(sm[1].str().c_str());
    else if (!l.empty() && l[0] == '!' && std::regex_match(l, sm, node_re)) {
      int id = std::atoi(sm[1].str().c_str());
      if (id > max_md) max_md = id;
      md_body[id] = sm[2].str();
      md_line[id] = i;
    }
  }
  int sm_minor = 0;
  if (sm_id >= 0 && md_body.count(sm_id)) {
    auto smf = split_ms_md(md_body[sm_id]);
    if (smf.size() >= 3) sm_minor = parse_ms_int(smf[2], 0);
  }
  const bool is_sm66 = sm_minor >= 6;

  int sample_pos_sig = -1;
  int any_pos_sig = -1;
  int cov_out_sig = -1;
  int cov_out_md_id = -1;
  std::set<int> centroid_in_sigs;
  std::map<int, int> rt_to_sig;
  std::map<int, int> sig_to_rt;
  int sigs_id = -1, in_list_id = -1, out_list_id = -1;
  int max_in_sig = -1;
  bool all_targets_float = true;
  if (ep_id >= 0 && md_body.count(ep_id)) {
    auto epf = split_ms_md(md_body[ep_id]);
    if (epf.size() >= 3) sigs_id = parse_ms_ref(epf[2]);
  }
  if (sigs_id >= 0 && md_body.count(sigs_id)) {
    auto sf = split_ms_md(md_body[sigs_id]);
    if (sf.size() >= 1) in_list_id = parse_ms_ref(sf[0]);
    if (sf.size() >= 2) out_list_id = parse_ms_ref(sf[1]);
  }
  if (in_list_id >= 0 && md_body.count(in_list_id)) {
    for (const auto &tok : split_ms_md(md_body[in_list_id])) {
      int eid = parse_ms_ref(tok);
      if (eid < 0 || !md_body.count(eid)) continue;
      auto ef = split_ms_md(md_body[eid]);
      if (ef.size() < 10) continue;
      int sid = parse_ms_int(ef[0], -1);
      int ct = parse_ms_int(ef[2], 0);
      int sv = parse_ms_int(ef[3], 0);
      int interp = parse_ms_int(ef[5], 0);
      if (sid > max_in_sig) max_in_sig = sid;
      if (sv == 3) {
        any_pos_sig = sid;
        if (sc > 1 && (interp == 6 || interp == 7)) sample_pos_sig = sid;
      } else if (sv == 0 && ct == 9 && (interp == 3 || interp == 5)) {
        centroid_in_sigs.insert(sid);
      }
    }
  }
  if (out_list_id >= 0 && md_body.count(out_list_id)) {
    for (const auto &tok : split_ms_md(md_body[out_list_id])) {
      int eid = parse_ms_ref(tok);
      if (eid < 0 || !md_body.count(eid)) continue;
      auto ef = split_ms_md(md_body[eid]);
      if (ef.size() < 10) continue;
      int sid = parse_ms_int(ef[0], -1);
      int ct = parse_ms_int(ef[2], 0);
      int sv = parse_ms_int(ef[3], 0);
      if (sv == 14) {
        cov_out_sig = sid;
        cov_out_md_id = eid;
      } else if (sv == 16) {
        int idx_id = parse_ms_ref(ef[4]);
        int rt = 0;
        if (idx_id >= 0 && md_body.count(idx_id)) rt = parse_ms_int(md_body[idx_id], 0);
        if (ct == 9 && rt >= 0 && rt < 8) {
          rt_to_sig[rt] = sid;
          sig_to_rt[sid] = rt;
        } else {
          all_targets_float = false;
        }
      }
    }
  }

  int ret_count = 0;
  for (const auto &l : lines) {
    if (trim_ms(l) == "ret void") ret_count++;
  }
  const bool do_centroid_sm = (partial_sm && !centered && !emu8 && !centroid_in_sigs.empty());
  const bool do_fbf_cov = (allow_fbf_cov && sc > 1u && !emu8 && !forced_1x && all_targets_float &&
                           !rt_to_sig.empty() && ret_count == 1 && (cov_out_sig >= 0 || partial_sm) &&
                           ir.find("@dx.op.discard(") == std::string::npos);
  const bool do_emu8_cov_out = (emu8 && cov_out_sig >= 0);

  if (!has_q && sample_pos_sig < 0 && !has_cov_in && !has_si_in && !do_emu8_cov_out &&
      !do_centroid_sm && !do_fbf_cov) {
    return 0;
  }

  int next_md = max_md + 1;
  std::vector<std::string> new_md;
  std::map<int, int> fbf_rt_rid;
  bool added_res_root = false;
  std::string new_res_ref;
  if (do_fbf_cov) {
    if (any_pos_sig < 0 && sigs_id >= 0 && md_line.count(sigs_id)) {
      any_pos_sig = max_in_sig + 1;
      int idx0 = next_md++;
      new_md.push_back("!" + std::to_string(idx0) + " = !{i32 0}");
      int um = next_md++;
      new_md.push_back("!" + std::to_string(um) + " = !{i32 3, i32 3}");
      int em = next_md++;
      new_md.push_back("!" + std::to_string(em) + " = !{i32 " + std::to_string(any_pos_sig) +
                       ", !\"SV_Position\", i8 9, i8 3, !" + std::to_string(idx0) +
                       ", i8 4, i32 1, i8 4, i32 0, i8 0, !" + std::to_string(um) + "}");
      std::vector<std::string> in_refs;
      if (in_list_id >= 0 && md_body.count(in_list_id)) {
        for (const auto &tok : split_ms_md(md_body[in_list_id])) in_refs.push_back(tok);
      }
      in_refs.push_back("!" + std::to_string(em));
      int nl = next_md++;
      new_md.push_back("!" + std::to_string(nl) + " = !{" + join_ms_md(in_refs) + "}");
      auto sf = split_ms_md(md_body[sigs_id]);
      sf[0] = "!" + std::to_string(nl);
      lines[md_line[sigs_id]] = "!" + std::to_string(sigs_id) + " = !{" + join_ms_md(sf) + "}";
      md_body[sigs_id] = join_ms_md(sf);
    }
    if (cov_out_md_id >= 0 && out_list_id >= 0 && md_body.count(out_list_id) && md_line.count(sigs_id)) {
      std::vector<std::string> kept;
      for (const auto &tok : split_ms_md(md_body[out_list_id])) {
        if (parse_ms_ref(tok) != cov_out_md_id) kept.push_back(tok);
      }
      int nl = next_md++;
      new_md.push_back("!" + std::to_string(nl) + " = !{" + join_ms_md(kept) + "}");
      auto sf = split_ms_md(md_body[sigs_id]);
      if (sf.size() >= 2) {
        sf[1] = "!" + std::to_string(nl);
        lines[md_line[sigs_id]] = "!" + std::to_string(sigs_id) + " = !{" + join_ms_md(sf) + "}";
        md_body[sigs_id] = join_ms_md(sf);
      }
    }
    int srv_list_id = -1, max_srv_rid = -1;
    std::string srv_slot = "null", uav_slot = "null", cb_slot = "null", smp_slot = "null";
    if (res_root_id >= 0 && md_body.count(res_root_id)) {
      auto rf = split_ms_md(md_body[res_root_id]);
      if (rf.size() >= 4) {
        srv_slot = rf[0]; uav_slot = rf[1]; cb_slot = rf[2]; smp_slot = rf[3];
        srv_list_id = parse_ms_ref(srv_slot);
      }
    }
    if (srv_list_id >= 0 && md_body.count(srv_list_id)) {
      for (const auto &tok : split_ms_md(md_body[srv_list_id])) {
        int id = parse_ms_ref(tok);
        if (id < 0 || !md_body.count(id)) continue;
        auto f = split_ms_md(md_body[id]);
        if (!f.empty()) max_srv_rid = std::max(max_srv_rid, parse_ms_int(f[0], 0));
      }
    }
    const std::string tex_type = "%\"class.Texture2D<vector<float, 4> >\"";
    int extra_id = next_md++;
    new_md.push_back("!" + std::to_string(extra_id) + " = !{i32 0, i32 9}");
    std::vector<std::string> new_srv_refs;
    int next_rid = max_srv_rid + 1;
    for (const auto &kv : rt_to_sig) {
      int rt = kv.first;
      int rid = next_rid++;
      fbf_rt_rid[rt] = rid;
      int rec = next_md++;
      new_md.push_back("!" + std::to_string(rec) + " = !{i32 " + std::to_string(rid) + ", " + tex_type +
                       "* undef, !\"\", i32 " + std::to_string(kMsaaFbfSpace) + ", i32 " + std::to_string(rt) +
                       ", i32 1, i32 2, i32 0, !" + std::to_string(extra_id) + "}");
      new_srv_refs.push_back("!" + std::to_string(rec));
    }
    if (srv_list_id >= 0 && md_line.count(srv_list_id)) {
      std::string &sl = lines[md_line[srv_list_id]];
      sl.insert(sl.rfind('}'), ", " + join_ms_md(new_srv_refs));
    } else {
      int nl = next_md++;
      new_md.push_back("!" + std::to_string(nl) + " = !{" + join_ms_md(new_srv_refs) + "}");
      srv_slot = "!" + std::to_string(nl);
    }
    if (res_root_id >= 0 && md_line.count(res_root_id)) {
      lines[md_line[res_root_id]] = "!" + std::to_string(res_root_id) + " = !{" + srv_slot + ", " + uav_slot +
                                    ", " + cb_slot + ", " + smp_slot + "}";
    } else if (ep_id >= 0 && md_line.count(ep_id)) {
      int nr = next_md++;
      new_md.push_back("!" + std::to_string(nr) + " = !{" + srv_slot + ", " + uav_slot + ", " + cb_slot + ", " + smp_slot + "}");
      added_res_root = true;
      new_res_ref = "!" + std::to_string(nr);
      auto epf = split_ms_md(md_body[ep_id]);
      if (epf.size() >= 4) {
        epf[3] = new_res_ref;
        lines[md_line[ep_id]] = "!" + std::to_string(ep_id) + " = !{" + join_ms_md(epf) + "}";
      }
    }
  }

  static const std::regex cnt_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+i32\s+@dx\.op\.renderTargetGetSampleCount\(i32\s+77\)(?:\s*;.*)?$)");
  static const std::regex cov_in_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+i32\s+@dx\.op\.coverage\.i32\(i32\s+91\)(.*)$)");
  static const std::regex si_in_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+i32\s+@dx\.op\.sampleIndex\.i32\(i32\s+90\)(.*)$)");
  static const std::regex cov_out_re(
      R"(^(\s*)call\s+void\s+@dx\.op\.storeOutput\.i32\(i32\s+5,\s*i32\s+(\d+),\s*i32\s+0,\s*i8\s+0,\s*i32\s+([^)]+)\)(.*)$)");
  static const std::regex rt_out_re(
      R"(^(\s*)call\s+void\s+@dx\.op\.storeOutput\.f32\(i32\s+5,\s*i32\s+(\d+),\s*i32\s+0,\s*i8\s+([0123]),\s*float\s+([^)]+)\)(.*)$)");
  static const std::regex pos_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+%dx\.types\.SamplePos\s+@dx\.op\.renderTargetGetSamplePosition\(i32\s+76,\s*i32\s+([^)]+)\)(?:\s*;.*)?$)");
  static const std::regex ld_in_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+float\s+@dx\.op\.loadInput\.f32\(i32\s+4,\s*i32\s+(\d+),\s*i32\s+(\d+),\s*i8\s+([0123]),\s*i32\s+([^)]+)\)(?:\s*;.*)?$)");

  struct PosStr { const char *x, *y; };
  static const PosStr kPos1[1] = {{"0.000000e+00", "0.000000e+00"}};
  static const PosStr kPos2[2] = {{"2.500000e-01", "2.500000e-01"}, {"-2.500000e-01", "-2.500000e-01"}};
  static const PosStr kPos4[4] = {
      {"-1.250000e-01", "-3.750000e-01"},
      {"3.750000e-01", "-1.250000e-01"},
      {"-3.750000e-01", "1.250000e-01"},
      {"1.250000e-01", "3.750000e-01"},
  };
  static const PosStr kPos8[8] = {
      {"6.250000e-02", "-1.875000e-01"},
      {"-6.250000e-02", "1.875000e-01"},
      {"3.125000e-01", "6.250000e-02"},
      {"-1.875000e-01", "-3.125000e-01"},
      {"-3.125000e-01", "3.125000e-01"},
      {"-4.375000e-01", "-6.250000e-02"},
      {"1.875000e-01", "4.375000e-01"},
      {"4.375000e-01", "-4.375000e-01"},
  };

  const PosStr *tbl = kPos1;
  uint32_t tbl_n = 1;
  if (sc == 2) { tbl = kPos2; tbl_n = 2; }
  else if (sc == 4) { tbl = kPos4; tbl_n = 4; }
  else if (sc >= 8) { tbl = kPos8; tbl_n = 8; }

  auto emit_sp_lookup = [&](std::vector<std::string> &dst_out, const std::string &ind, const std::string &idx,
                            const std::string &p, std::string &out_x, std::string &out_y) {
    if (centered) {
      out_x = "0.000000e+00";
      out_y = "0.000000e+00";
      return;
    }
    std::string cx = "0.000000e+00", cy = "0.000000e+00";
    for (uint32_t k = 0; k < tbl_n; k++) {
      const std::string ks = std::to_string(k);
      dst_out.push_back(ind + p + "c" + ks + " = icmp eq i32 " + idx + ", " + ks);
      dst_out.push_back(ind + p + "x" + ks + " = select i1 " + p + "c" + ks + ", float " + tbl[k].x + ", float " + cx);
      dst_out.push_back(ind + p + "y" + ks + " = select i1 " + p + "c" + ks + ", float " + tbl[k].y + ", float " + cy);
      cx = p + "x" + ks;
      cy = p + "y" + ks;
    }
    out_x = cx;
    out_y = cy;
  };

  std::vector<std::string> out;
  out.reserve(lines.size() + 160);
  int count = 0;
  int uid = 0;
  bool in_entry = false;
  bool emitted_prolog = false;
  bool need_sample_idx_decl = false;
  bool need_unary_f32_decl = false;
  bool need_cov_decl = false;
  bool need_eval_si_decl = false;
  bool need_fbf_decls = false;
  bool need_ld_f32_decl = false;
  std::string ps_sx, ps_sy;
  std::string captured_rt[8][4];
  bool captured_rt_set[8][4] = {};
  std::string captured_cov_val;
  bool has_captured_cov = false;

  for (const auto &l : lines) {
    if (do_fbf_cov && cov_out_sig >= 0 && trim_ms(l).rfind("!dx.viewIdState = ", 0) == 0) {
      continue;
    }
    if (do_fbf_cov && cov_out_sig >= 0 && l.rfind("declare ", 0) == 0 &&
        l.find("@dx.op.storeOutput.i32(") != std::string::npos) {
      continue;
    }
    if (l.rfind("declare ", 0) == 0 &&
        (l.find("@dx.op.renderTargetGetSampleCount(") != std::string::npos ||
         l.find("@dx.op.renderTargetGetSamplePosition(") != std::string::npos)) {
      continue;
    }
    if ((sample_pos_sig >= 0 || do_centroid_sm || do_fbf_cov) &&
        l.rfind("define void @", 0) == 0 && l.back() == '{') {
      in_entry = true;
      emitted_prolog = false;
      out.push_back(l);
      continue;
    }
    if (in_entry && !emitted_prolog) {
      if (!l.empty() && l.back() == ':') {
        out.push_back(l);
        continue;
      }
      if (sample_pos_sig >= 0) {
        out.push_back("  %__ms_si = call i32 @dx.op.sampleIndex.i32(i32 90)");
        emit_sp_lookup(out, "  ", "%__ms_si", "%__ms_psp_", ps_sx, ps_sy);
        need_sample_idx_decl = true;
      }
      if (do_centroid_sm) {
        out.push_back("  %__ms_cm = call i32 @dx.op.coverage.i32(i32 91)");
        out.push_back("  %__ms_cb = and i32 %__ms_cm, " + std::to_string(eff_sm));
        out.push_back("  %__ms_cb0 = and i32 %__ms_cb, 1");
        out.push_back("  %__ms_cc0 = icmp ne i32 %__ms_cb0, 0");
        out.push_back("  %__ms_cb1 = and i32 %__ms_cb, 2");
        out.push_back("  %__ms_cc1 = icmp ne i32 %__ms_cb1, 0");
        out.push_back("  %__ms_cb2 = and i32 %__ms_cb, 4");
        out.push_back("  %__ms_cc2 = icmp ne i32 %__ms_cb2, 0");
        out.push_back("  %__ms_cs2 = select i1 %__ms_cc2, i32 2, i32 3");
        out.push_back("  %__ms_cs1 = select i1 %__ms_cc1, i32 1, i32 %__ms_cs2");
        out.push_back("  %__ms_csid = select i1 %__ms_cc0, i32 0, i32 %__ms_cs1");
        need_cov_decl = true;
      }
      if (do_fbf_cov) {
        out.push_back("  %__ms_fb_sid = call i32 @dx.op.sampleIndex.i32(i32 90)");
        out.push_back("  %__ms_fb_bit = shl i32 1, %__ms_fb_sid");
        out.push_back("  %__ms_fb_pxf = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(any_pos_sig) + ", i32 0, i8 0, i32 undef)");
        out.push_back("  %__ms_fb_pyf = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(any_pos_sig) + ", i32 0, i8 1, i32 undef)");
        out.push_back("  %__ms_fb_px = fptosi float %__ms_fb_pxf to i32");
        out.push_back("  %__ms_fb_py = fptosi float %__ms_fb_pyf to i32");
        for (const auto &kv : fbf_rt_rid) {
          const std::string rs = std::to_string(kv.first);
          const std::string rids = std::to_string(kv.second);
          if (is_sm66) {
            out.push_back("  %__ms_fb_b" + rs + " = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 " +
                          rs + ", i32 " + rs + ", i32 " + std::to_string(kMsaaFbfSpace) + ", i8 0 }, i32 " + rs + ", i1 false)");
            out.push_back("  %__ms_fb_h" + rs + " = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %__ms_fb_b" +
                          rs + ", %dx.types.ResourceProperties { i32 2, i32 1033 })");
          } else {
            out.push_back("  %__ms_fb_h" + rs + " = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 " +
                          rids + ", i32 " + rs + ", i1 false)");
          }
          out.push_back("  %__ms_fb_d" + rs + " = call %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32 66, %dx.types.Handle %__ms_fb_h" +
                        rs + ", i32 0, i32 %__ms_fb_px, i32 %__ms_fb_py, i32 undef, i32 undef, i32 undef, i32 undef)");
          for (int c = 0; c < 4; c++) {
            out.push_back("  %__ms_fb_d" + rs + "_" + std::to_string(c) + " = extractvalue %dx.types.ResRet.f32 %__ms_fb_d" +
                          rs + ", " + std::to_string(c));
          }
        }
        need_sample_idx_decl = true;
        need_ld_f32_decl = true;
        need_fbf_decls = true;
        g_out_needs_fbf = true;
        count++;
      }
      emitted_prolog = true;
    }
    if (in_entry && l == "}") in_entry = false;

    std::smatch m;
    if (has_q && l.find("@dx.op.renderTargetGetSampleCount(") != std::string::npos && std::regex_match(l, m, cnt_re)) {
      out.push_back(m[1].str() + m[2].str() + " = add i32 0, " + std::to_string(sc));
      count++;
      continue;
    }
    if (has_q && l.find("@dx.op.renderTargetGetSamplePosition(") != std::string::npos && std::regex_match(l, m, pos_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string idx = trim_ms(m[3].str());
      const std::string p = "%__ms_sp" + std::to_string(++uid) + "_";
      std::string cx, cy;
      emit_sp_lookup(out, ind, idx, p, cx, cy);
      out.push_back(ind + p + "s0 = insertvalue %dx.types.SamplePos undef, float " + cx + ", 0");
      out.push_back(ind + dst + " = insertvalue %dx.types.SamplePos " + p + "s0, float " + cy + ", 1");
      count++;
      continue;
    }
    if ((has_cov_in || (do_fbf_cov && partial_sm)) && l.find("@dx.op.coverage.i32(") != std::string::npos &&
        std::regex_match(l, m, cov_in_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      if (forced_1x) {
        out.push_back(ind + dst + " = add i32 0, 1");
        count++;
        continue;
      }
      if (do_fbf_cov && partial_sm) {
        const std::string p = "%__msfc" + std::to_string(++uid) + "_";
        out.push_back(ind + p + "raw = call i32 @dx.op.coverage.i32(i32 91)" + m[3].str());
        out.push_back(ind + dst + " = and i32 " + p + "raw, " + std::to_string(eff_sm));
        count++;
        continue;
      }
      const std::string p = "%__ms8c" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "raw = call i32 @dx.op.coverage.i32(i32 91)" + m[3].str());
      out.push_back(ind + p + "b0 = and i32 " + p + "raw, 1");
      out.push_back(ind + p + "c0 = icmp ne i32 " + p + "b0, 0");
      out.push_back(ind + p + "e0 = select i1 " + p + "c0, i32 3, i32 0");
      out.push_back(ind + p + "b1 = and i32 " + p + "raw, 2");
      out.push_back(ind + p + "c1 = icmp ne i32 " + p + "b1, 0");
      out.push_back(ind + p + "e1 = select i1 " + p + "c1, i32 12, i32 0");
      out.push_back(ind + p + "b2 = and i32 " + p + "raw, 4");
      out.push_back(ind + p + "c2 = icmp ne i32 " + p + "b2, 0");
      out.push_back(ind + p + "e2 = select i1 " + p + "c2, i32 48, i32 0");
      out.push_back(ind + p + "b3 = and i32 " + p + "raw, 8");
      out.push_back(ind + p + "c3 = icmp ne i32 " + p + "b3, 0");
      out.push_back(ind + p + "e3 = select i1 " + p + "c3, i32 192, i32 0");
      out.push_back(ind + p + "o01 = or i32 " + p + "e0, " + p + "e1");
      out.push_back(ind + p + "o23 = or i32 " + p + "e2, " + p + "e3");
      out.push_back(ind + dst + " = or i32 " + p + "o01, " + p + "o23");
      count++;
      continue;
    }
    if (has_si_in && l.find("@dx.op.sampleIndex.i32(") != std::string::npos && std::regex_match(l, m, si_in_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string p = "%__ms8s" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "raw = call i32 @dx.op.sampleIndex.i32(i32 90)" + m[3].str());
      out.push_back(ind + dst + " = shl i32 " + p + "raw, 1");
      count++;
      continue;
    }
    if (do_emu8_cov_out && l.find("@dx.op.storeOutput.i32(") != std::string::npos && std::regex_match(l, m, cov_out_re) &&
        std::atoi(m[2].str().c_str()) == cov_out_sig) {
      const std::string ind = m[1].str();
      const std::string val = trim_ms(m[3].str());
      const std::string p = "%__ms8o" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "a0 = and i32 " + val + ", 3");
      out.push_back(ind + p + "c0 = icmp ne i32 " + p + "a0, 0");
      out.push_back(ind + p + "b0 = select i1 " + p + "c0, i32 1, i32 0");
      out.push_back(ind + p + "a1 = and i32 " + val + ", 12");
      out.push_back(ind + p + "c1 = icmp ne i32 " + p + "a1, 0");
      out.push_back(ind + p + "b1 = select i1 " + p + "c1, i32 2, i32 0");
      out.push_back(ind + p + "a2 = and i32 " + val + ", 48");
      out.push_back(ind + p + "c2 = icmp ne i32 " + p + "a2, 0");
      out.push_back(ind + p + "b2 = select i1 " + p + "c2, i32 4, i32 0");
      out.push_back(ind + p + "a3 = and i32 " + val + ", 192");
      out.push_back(ind + p + "c3 = icmp ne i32 " + p + "a3, 0");
      out.push_back(ind + p + "b3 = select i1 " + p + "c3, i32 8, i32 0");
      out.push_back(ind + p + "o01 = or i32 " + p + "b0, " + p + "b1");
      out.push_back(ind + p + "o23 = or i32 " + p + "b2, " + p + "b3");
      out.push_back(ind + p + "hw = or i32 " + p + "o01, " + p + "o23");
      out.push_back(ind + "call void @dx.op.storeOutput.i32(i32 5, i32 " + m[2].str() +
                    ", i32 0, i8 0, i32 " + p + "hw)" + m[4].str());
      count++;
      continue;
    }
    if (in_entry && do_fbf_cov && cov_out_sig >= 0 && l.find("@dx.op.storeOutput.i32(") != std::string::npos &&
        std::regex_match(l, m, cov_out_re) && std::atoi(m[2].str().c_str()) == cov_out_sig) {
      captured_cov_val = trim_ms(m[3].str());
      has_captured_cov = true;
      count++;
      continue;
    }
    if (in_entry && do_fbf_cov && l.find("@dx.op.storeOutput.f32(") != std::string::npos &&
        std::regex_match(l, m, rt_out_re)) {
      int sig = std::atoi(m[2].str().c_str());
      auto it = sig_to_rt.find(sig);
      if (it != sig_to_rt.end()) {
        int rt = it->second;
        int col = std::atoi(m[3].str().c_str());
        captured_rt[rt][col] = trim_ms(m[4].str());
        captured_rt_set[rt][col] = true;
        count++;
        continue;
      }
    }
    if (in_entry && do_fbf_cov && trim_ms(l) == "ret void") {
      std::string ind = "  ";
      std::string fm;
      if (has_captured_cov && partial_sm) {
        out.push_back(ind + "%__ms_fb_fm = and i32 " + captured_cov_val + ", " + std::to_string(eff_sm));
        fm = "%__ms_fb_fm";
      } else if (has_captured_cov) {
        fm = captured_cov_val;
      } else {
        fm = std::to_string(eff_sm);
      }
      out.push_back(ind + "%__ms_fb_m = and i32 " + fm + ", %__ms_fb_bit");
      out.push_back(ind + "%__ms_fb_keep = icmp ne i32 %__ms_fb_m, 0");
      for (const auto &kv : rt_to_sig) {
        int rt = kv.first;
        int sig = kv.second;
        const std::string rs = std::to_string(rt);
        for (int c = 0; c < 4; c++) {
          if (!captured_rt_set[rt][c]) continue;
          const std::string cs = std::to_string(c);
          const std::string sv = "%__ms_fb_o_" + rs + "_" + cs;
          out.push_back(ind + sv + " = select i1 %__ms_fb_keep, float " + captured_rt[rt][c] +
                        ", float %__ms_fb_d" + rs + "_" + cs);
          out.push_back(ind + "call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(sig) +
                        ", i32 0, i8 " + cs + ", float " + sv + ")");
        }
      }
      out.push_back(l);
      continue;
    }
    if (in_entry && (sample_pos_sig >= 0 || do_centroid_sm) &&
        l.find("@dx.op.loadInput.f32(") != std::string::npos && std::regex_match(l, m, ld_in_re)) {
      const int sig = std::atoi(m[3].str().c_str());
      const int row = std::atoi(m[4].str().c_str());
      const int col = std::atoi(m[5].str().c_str());
      if (do_centroid_sm && centroid_in_sigs.count(sig)) {
        out.push_back(m[1].str() + m[2].str() + " = call float @dx.op.evalSampleIndex.f32(i32 88, i32 " +
                      std::to_string(sig) + ", i32 " + std::to_string(row) + ", i8 " + std::to_string(col) +
                      ", i32 %__ms_csid)");
        need_eval_si_decl = true;
        count++;
        continue;
      }
      if (sample_pos_sig >= 0 && sig == sample_pos_sig && row == 0) {
        const std::string ind = m[1].str();
        const std::string dst = m[2].str();
        const std::string p = "%__ms_lp" + std::to_string(++uid) + "_";
        out.push_back(ind + p + "r = call float @dx.op.loadInput.f32(i32 4, i32 " + m[3].str() + ", i32 0, i8 " +
                      m[5].str() + ", i32 " + m[6].str() + ")");
        if (col == 0) {
          out.push_back(ind + dst + " = fadd float " + p + "r, " + ps_sx);
        } else if (col == 1) {
          out.push_back(ind + dst + " = fadd float " + p + "r, " + ps_sy);
        } else if (col == 3) {
          out.push_back(ind + p + "iw = fdiv float 1.000000e+00, " + p + "r");
          out.push_back(ind + p + "dx = call float @dx.op.unary.f32(i32 85, float " + p + "iw)");
          out.push_back(ind + p + "dy = call float @dx.op.unary.f32(i32 86, float " + p + "iw)");
          out.push_back(ind + p + "mx = fmul float " + p + "dx, " + ps_sx);
          out.push_back(ind + p + "my = fmul float " + p + "dy, " + ps_sy);
          out.push_back(ind + p + "t0 = fadd float " + p + "iw, " + p + "mx");
          out.push_back(ind + p + "t1 = fadd float " + p + "t0, " + p + "my");
          out.push_back(ind + dst + " = fdiv float 1.000000e+00, " + p + "t1");
          need_unary_f32_decl = true;
        } else {
          out.push_back(ind + p + "dx = call float @dx.op.unary.f32(i32 85, float " + p + "r)");
          out.push_back(ind + p + "dy = call float @dx.op.unary.f32(i32 86, float " + p + "r)");
          out.push_back(ind + p + "mx = fmul float " + p + "dx, " + ps_sx);
          out.push_back(ind + p + "my = fmul float " + p + "dy, " + ps_sy);
          out.push_back(ind + p + "t0 = fadd float " + p + "r, " + p + "mx");
          out.push_back(ind + dst + " = fadd float " + p + "t0, " + p + "my");
          need_unary_f32_decl = true;
        }
        count++;
        continue;
      }
    }
    out.push_back(l);
  }
  if (!count) return 0;

  if (added_res_root) {
    size_t ep_pos = out.size();
    for (size_t i = 0; i < out.size(); i++) {
      if (out[i].rfind("!dx.entryPoints", 0) == 0) { ep_pos = i; break; }
    }
    out.insert(out.begin() + (ptrdiff_t)ep_pos, "!dx.resources = !{" + new_res_ref + "}");
  }
  for (const auto &nm : new_md) out.push_back(nm);

  std::string text = join_ms_lines(out);

  int max_attr = 0;
  static const std::regex attr_re(R"(attributes\s+#(\d+)\s*=)");
  for (const auto &l : out) {
    std::smatch am;
    if (l.rfind("attributes ", 0) == 0 && std::regex_search(l, am, attr_re)) {
      max_attr = std::max(max_attr, std::atoi(am[1].str().c_str()));
    }
  }
  std::string rn_attr = "#" + std::to_string(++max_attr);
  std::string ro_attr = "#" + std::to_string(++max_attr);
  bool added_rn = false, added_ro = false;

  if (need_fbf_decls) {
    std::string types;
    if (text.find("%dx.types.Handle =") == std::string::npos) types += "%dx.types.Handle = type { i8* }\n";
    if (text.find("%dx.types.ResRet.f32 =") == std::string::npos)
      types += "%dx.types.ResRet.f32 = type { float, float, float, float, i32 }\n";
    if (is_sm66 && text.find("%dx.types.ResBind =") == std::string::npos)
      types += "%dx.types.ResBind = type { i32, i32, i32, i8 }\n";
    if (is_sm66 && text.find("%dx.types.ResourceProperties =") == std::string::npos)
      types += "%dx.types.ResourceProperties = type { i32, i32 }\n";
    const std::string tex_type = "%\"class.Texture2D<vector<float, 4> >\"";
    const std::string mips_type = "%\"class.Texture2D<vector<float, 4> >::mips_type\"";
    if (text.find(tex_type + " =") == std::string::npos) {
      types += tex_type + " = type { <4 x float>, " + mips_type + " }\n";
      types += mips_type + " = type { i32 }\n";
    }
    if (!types.empty()) {
      size_t tp = text.find("\ndefine ");
      if (tp != std::string::npos) text.insert(tp + 1, types);
    }
  }

  std::string decls;
  if (need_sample_idx_decl && text.find("declare i32 @dx.op.sampleIndex.i32(") == std::string::npos) {
    decls += "declare i32 @dx.op.sampleIndex.i32(i32) " + rn_attr + "\n";
    added_rn = true;
  }
  if (need_unary_f32_decl && text.find("declare float @dx.op.unary.f32(") == std::string::npos) {
    decls += "declare float @dx.op.unary.f32(i32, float) " + rn_attr + "\n";
    added_rn = true;
  }
  if (need_cov_decl && text.find("declare i32 @dx.op.coverage.i32(") == std::string::npos) {
    decls += "declare i32 @dx.op.coverage.i32(i32) " + rn_attr + "\n";
    added_rn = true;
  }
  if (need_eval_si_decl && text.find("declare float @dx.op.evalSampleIndex.f32(") == std::string::npos) {
    decls += "declare float @dx.op.evalSampleIndex.f32(i32, i32, i32, i8, i32) " + rn_attr + "\n";
    added_rn = true;
  }
  if (need_ld_f32_decl && text.find("declare float @dx.op.loadInput.f32(") == std::string::npos) {
    decls += "declare float @dx.op.loadInput.f32(i32, i32, i32, i8, i32) " + rn_attr + "\n";
    added_rn = true;
  }
  if (need_fbf_decls) {
    if (is_sm66) {
      if (text.find("declare %dx.types.Handle @dx.op.createHandleFromBinding(") == std::string::npos) {
        decls += "declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) " + rn_attr + "\n";
        added_rn = true;
      }
      if (text.find("declare %dx.types.Handle @dx.op.annotateHandle(") == std::string::npos) {
        decls += "declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) " + rn_attr + "\n";
        added_rn = true;
      }
    } else {
      if (text.find("declare %dx.types.Handle @dx.op.createHandle(") == std::string::npos) {
        decls += "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) " + rn_attr + "\n";
        added_rn = true;
      }
    }
    if (text.find("declare %dx.types.ResRet.f32 @dx.op.textureLoad.f32(") == std::string::npos) {
      decls += "declare %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i32) " + ro_attr + "\n";
      added_ro = true;
    }
  }
  if (!decls.empty()) {
    size_t at = text.find("\ndeclare ");
    if (at == std::string::npos) at = text.find("\nattributes ");
    if (at == std::string::npos) at = text.find("\n!");
    if (at != std::string::npos) text.insert(at + 1, decls);
  }
  std::string attrs;
  if (added_rn) attrs += "attributes " + rn_attr + " = { nounwind readnone }\n";
  if (added_ro) attrs += "attributes " + ro_attr + " = { nounwind readonly }\n";
  if (!attrs.empty()) {
    size_t at = text.find("\n!");
    if (at != std::string::npos) text.insert(at + 1, attrs);
  }

  ir.swap(text);
  return count;
}

}

bool dxil_uses_rt_sample_query(const void *code, size_t size) {
  const auto *p = static_cast<const uint8_t *>(code);
  if (!p || size < 32 || std::memcmp(p, "DXBC", 4) != 0) return false;
  return bc_has_tok(p, size, "renderTargetGetSample");
}

bool dxil_emulate_rt_sample_query(const void *code, size_t size, uint32_t sample_count,
                                  std::vector<uint8_t> *out, int *replaced, std::string &err,
                                  uint32_t hw_sample_count, uint32_t msaa_flags,
                                  uint32_t eff_sample_mask, bool *out_needs_fbf) {
  g_rt_sample_count = sample_count ? sample_count : 1u;
  g_hw_sample_count = hw_sample_count ? hw_sample_count : g_rt_sample_count;
  g_msaa_flags = msaa_flags;
  g_eff_sample_mask = eff_sample_mask;
  g_out_needs_fbf = false;
  bool ok = dxil_transform_ir(code, size, out, replaced, err, rewrite_rt_sample_query_ir, "D3D12MTL_DUMP_MSAA_IR");
  if (out_needs_fbf) *out_needs_fbf = g_out_needs_fbf;
  g_msaa_flags = 0;
  g_eff_sample_mask = ~0u;
  g_out_needs_fbf = false;
  return ok;
}

}
