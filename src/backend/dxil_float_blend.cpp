#include "dxil_float_blend.hpp"

#include <algorithm>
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

constexpr uint32_t kFloatBlendFbfSpace = 0x4C4F50;
constexpr uint32_t kFloatBlendCbSpace = 0x7FFF0003u;

thread_local const FloatBlendEmul *g_fb_rts = nullptr;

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

std::string trim_fb(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
  return s.substr(a, b - a);
}

std::string emit_dyn_factor(std::vector<std::string> &out, const std::string &ind, const std::string &kind, int ch,
                            const std::string src[4], const std::string dst[4], const std::string src1[4],
                            const std::string bf[4], const std::string &pfx) {
  out.push_back(ind + pfx + "is = fsub float 1.000000e+00, " + src[ch]);
  out.push_back(ind + pfx + "isa = fsub float 1.000000e+00, " + src[3]);
  out.push_back(ind + pfx + "ida = fsub float 1.000000e+00, " + dst[3]);
  out.push_back(ind + pfx + "id = fsub float 1.000000e+00, " + dst[ch]);
  std::string sat = "1.000000e+00";
  if (ch < 3) {
    out.push_back(ind + pfx + "sc = fcmp olt float " + src[3] + ", " + pfx + "ida");
    out.push_back(ind + pfx + "sat = select i1 " + pfx + "sc, float " + src[3] + ", float " + pfx + "ida");
    sat = pfx + "sat";
  }
  out.push_back(ind + pfx + "ibf = fsub float 1.000000e+00, " + bf[ch]);
  out.push_back(ind + pfx + "is1 = fsub float 1.000000e+00, " + src1[ch]);
  out.push_back(ind + pfx + "is1a = fsub float 1.000000e+00, " + src1[3]);
  out.push_back(ind + pfx + "ibfa = fsub float 1.000000e+00, " + bf[3]);

  struct Pair { int k; std::string v; };
  const Pair table[] = {
      {1, "0.000000e+00"},
      {3, src[ch]},
      {4, pfx + "is"},
      {5, src[3]},
      {6, pfx + "isa"},
      {7, dst[3]},
      {8, pfx + "ida"},
      {9, dst[ch]},
      {10, pfx + "id"},
      {11, sat},
      {14, bf[ch]},
      {15, pfx + "ibf"},
      {16, src1[ch]},
      {17, pfx + "is1"},
      {18, src1[3]},
      {19, pfx + "is1a"},
      {20, bf[3]},
      {21, pfx + "ibfa"},
  };
  std::string cur = "1.000000e+00";
  int n = 0;
  for (const auto &it : table) {
    const std::string c = pfx + "c" + std::to_string(n);
    const std::string r = pfx + "r" + std::to_string(n);
    out.push_back(ind + c + " = icmp eq i32 " + kind + ", " + std::to_string(it.k));
    out.push_back(ind + r + " = select i1 " + c + ", float " + it.v + ", float " + cur);
    cur = r;
    n++;
  }
  return cur;
}

std::string emit_ieee_mul(std::vector<std::string> &out, const std::string &ind,
                          const std::string &x, const std::string &f, const std::string &pfx) {
  out.push_back(ind + pfx + "m = fmul float " + x + ", " + f);
  out.push_back(ind + pfx + "bx = bitcast float " + x + " to i32");
  out.push_back(ind + pfx + "bf = bitcast float " + f + " to i32");
  out.push_back(ind + pfx + "sx = xor i32 " + pfx + "bx, " + pfx + "bf");
  out.push_back(ind + pfx + "sg = and i32 " + pfx + "sx, -2147483648");
  out.push_back(ind + pfx + "sz = bitcast i32 " + pfx + "sg to float");
  out.push_back(ind + pfx + "iz = fcmp oeq float " + pfx + "m, 0.000000e+00");
  out.push_back(ind + pfx + "r = select i1 " + pfx + "iz, float " + pfx + "sz, float " + pfx + "m");
  return pfx + "r";
}

std::string emit_ieee_add_sub(std::vector<std::string> &out, const std::string &ind,
                              const std::string &a, const std::string &b, bool is_sub, const std::string &pfx) {
  out.push_back(ind + pfx + "s = " + std::string(is_sub ? "fsub" : "fadd") + " float " + a + ", " + b);
  out.push_back(ind + pfx + "ba = bitcast float " + a + " to i32");
  out.push_back(ind + pfx + "bb = bitcast float " + b + " to i32");
  std::string sb = pfx + "bb";
  if (is_sub) {
    out.push_back(ind + pfx + "nb = xor i32 " + pfx + "bb, -2147483648");
    sb = pfx + "nb";
  }
  out.push_back(ind + pfx + "ab = and i32 " + pfx + "ba, " + sb);
  out.push_back(ind + pfx + "sg = and i32 " + pfx + "ab, -2147483648");
  out.push_back(ind + pfx + "sz = bitcast i32 " + pfx + "sg to float");
  out.push_back(ind + pfx + "za = fcmp oeq float " + a + ", 0.000000e+00");
  out.push_back(ind + pfx + "zb = fcmp oeq float " + b + ", 0.000000e+00");
  out.push_back(ind + pfx + "zz = and i1 " + pfx + "za, " + pfx + "zb");
  out.push_back(ind + pfx + "zs = fcmp oeq float " + pfx + "s, 0.000000e+00");
  out.push_back(ind + pfx + "z0 = select i1 " + pfx + "zz, float " + pfx + "sz, float 0.000000e+00");
  out.push_back(ind + pfx + "r = select i1 " + pfx + "zs, float " + pfx + "z0, float " + pfx + "s");
  return pfx + "r";
}

std::string emit_dyn_blend_chan(std::vector<std::string> &out, const std::string &ind, int ch,
                                const std::string &pack, const std::string &wmask,
                                const std::string src[4], const std::string dst[4], const std::string src1[4],
                                const std::string bf[4], const std::string &pfx) {
  out.push_back(ind + pfx + "op = and i32 " + pack + ", 255");
  out.push_back(ind + pfx + "s1 = lshr i32 " + pack + ", 8");
  out.push_back(ind + pfx + "sk = and i32 " + pfx + "s1, 255");
  out.push_back(ind + pfx + "d1 = lshr i32 " + pack + ", 16");
  out.push_back(ind + pfx + "dk = and i32 " + pfx + "d1, 255");
  std::string sf = emit_dyn_factor(out, ind, pfx + "sk", ch, src, dst, src1, bf, pfx + "sf");
  std::string df = emit_dyn_factor(out, ind, pfx + "dk", ch, src, dst, src1, bf, pfx + "df");
  std::string a = emit_ieee_mul(out, ind, src[ch], sf, pfx + "a");
  std::string b = emit_ieee_mul(out, ind, dst[ch], df, pfx + "b");
  std::string r_add = emit_ieee_add_sub(out, ind, a, b, false, pfx + "ad");
  std::string r_sub = emit_ieee_add_sub(out, ind, a, b, true, pfx + "sb");
  std::string r_rsub = emit_ieee_add_sub(out, ind, b, a, true, pfx + "rs");
  out.push_back(ind + pfx + "rmn = call float @dx.op.binary.f32(i32 36, float " + src[ch] + ", float " + dst[ch] + ")");
  out.push_back(ind + pfx + "rmx = call float @dx.op.binary.f32(i32 35, float " + src[ch] + ", float " + dst[ch] + ")");
  out.push_back(ind + pfx + "o2 = icmp eq i32 " + pfx + "op, 2");
  out.push_back(ind + pfx + "v2 = select i1 " + pfx + "o2, float " + r_sub + ", float " + r_add);
  out.push_back(ind + pfx + "o3 = icmp eq i32 " + pfx + "op, 3");
  out.push_back(ind + pfx + "v3 = select i1 " + pfx + "o3, float " + r_rsub + ", float " + pfx + "v2");
  out.push_back(ind + pfx + "o4 = icmp eq i32 " + pfx + "op, 4");
  out.push_back(ind + pfx + "v4 = select i1 " + pfx + "o4, float " + pfx + "rmn, float " + pfx + "v3");
  out.push_back(ind + pfx + "o5 = icmp eq i32 " + pfx + "op, 5");
  out.push_back(ind + pfx + "v5 = select i1 " + pfx + "o5, float " + pfx + "rmx, float " + pfx + "v4");
  out.push_back(ind + pfx + "mb = and i32 " + wmask + ", " + std::to_string(1u << ch));
  out.push_back(ind + pfx + "wm = icmp ne i32 " + pfx + "mb, 0");
  out.push_back(ind + pfx + "fin = select i1 " + pfx + "wm, float " + pfx + "v5, float " + dst[ch]);
  return pfx + "fin";
}

int rewrite_float_zero_sub_ir(std::string &ir, std::string &err) {
  const FloatBlendEmul *rts = g_fb_rts;
  if (!rts) return 0;

  auto lines = split_fb_lines(ir);
  std::unordered_map<std::string, size_t> node;
  int max_node = -1;
  for (size_t i = 0; i < lines.size(); i++) {
    const std::string &l = lines[i];
    if (l.size() > 1 && l[0] == '!' && l[1] >= '0' && l[1] <= '9') {
      size_t sp = l.find(' ');
      std::string key = l.substr(0, sp);
      max_node = std::max(max_node, std::atoi(key.c_str() + 1));
      node[key] = i;
    }
  }

  static const std::regex svt_re(
      R"(^!\d+\s*=\s*!\{i32\s+(\d+),\s*!"SV_Target",\s*i8\s+(\d+),\s*i8\s+16,\s*(!\d+),)");
  static const std::regex idx_re(R"(\{i32\s+(\d+)\})");
  std::map<int, int> sig_to_rt;
  std::map<int, int> rt_to_sig;
  bool any_fbf = false;
  bool any_zsrc = false;
  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("!\"SV_Target\"") != std::string::npos && std::regex_search(l, m, svt_re)) {
      int sig_id = std::atoi(m[1].str().c_str());
      int ct = std::atoi(m[2].str().c_str());
      if (ct != 9) continue;
      auto nit = node.find(m[3].str());
      if (nit == node.end()) continue;
      std::smatch im;
      if (std::regex_search(lines[nit->second], im, idx_re)) {
        int rt = std::atoi(im[1].str().c_str());
        if (rt >= 0 && rt < 8) {
          sig_to_rt[sig_id] = rt;
          rt_to_sig[rt] = sig_id;
          if (rts[rt].mode == 4) any_fbf = true;
          else if (rts[rt].mode >= 1 && rts[rt].mode <= 3) any_zsrc = true;
        }
      }
    }
  }
  if (!any_fbf && !any_zsrc) return 0;

  static const std::regex store_re(
      R"(^(\s*)call\s+void\s+@dx\.op\.storeOutput\.f32\(i32\s+5,\s*i32\s+(\d+),\s*i32\s+0,\s*i8\s+(\d+),\s*float\s+([^)]+)\)(.*)$)");

  if (!any_fbf) {
    int count = 0;
    std::vector<std::string> out;
    out.reserve(lines.size());
    for (const auto &l : lines) {
      std::smatch m;
      if (l.find("@dx.op.storeOutput.f32(") != std::string::npos && std::regex_match(l, m, store_re)) {
        int sig = std::atoi(m[2].str().c_str());
        int col = std::atoi(m[3].str().c_str());
        auto sit = sig_to_rt.find(sig);
        if (sit != sig_to_rt.end()) {
          uint8_t mode = rts[sit->second].mode;
          if ((col < 3 && (mode & 1u)) || (col == 3 && (mode & 2u))) {
            out.push_back(m[1].str() + "call void @dx.op.storeOutput.f32(i32 5, i32 " + m[2].str() +
                          ", i32 0, i8 " + m[3].str() + ", float 0.000000e+00)" + m[5].str());
            count++;
            continue;
          }
        }
      }
      out.push_back(l);
    }
    if (!count) return 0;
    ir = join_fb_lines(out);
    return count;
  }

  int sv_pos_sig = -1;
  static const std::regex svp_re(R"(^!\d+\s*=\s*!\{i32\s+(\d+),\s*!"SV_Position",)");
  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("!\"SV_Position\"") != std::string::npos && std::regex_search(l, m, svp_re)) {
      sv_pos_sig = std::atoi(m[1].str().c_str());
      break;
    }
  }
  std::vector<std::string> new_nodes;
  int next = max_node + 1;
  if (sv_pos_sig < 0) {
    std::string ep_id;
    for (const auto &l : lines) {
      if (l.rfind("!dx.entryPoints = !{", 0) == 0) {
        size_t a = l.find('{'), b = l.find('}', a);
        if (a != std::string::npos && b != std::string::npos) ep_id = trim_fb(l.substr(a + 1, b - a - 1));
      }
    }
    if (ep_id.empty() || !node.count(ep_id)) return 0;
    const std::string &ep_l = lines[node[ep_id]];
    size_t eb = ep_l.find("!{"), ee = ep_l.rfind('}');
    if (eb == std::string::npos || ee == std::string::npos) return 0;
    std::string ep_body = ep_l.substr(eb + 2, ee - (eb + 2));
    std::vector<std::string> ep_f;
    int dep = 0;
    bool ins = false;
    size_t st = 0;
    for (size_t i = 0; i < ep_body.size(); i++) {
      char c = ep_body[i];
      if (c == '"' && (i == 0 || ep_body[i - 1] != '\\')) ins = !ins;
      if (ins) continue;
      if (c == '{' || c == '(' || c == '[') dep++;
      else if (c == '}' || c == ')' || c == ']') dep--;
      else if (c == ',' && dep == 0) { ep_f.push_back(trim_fb(ep_body.substr(st, i - st))); st = i + 1; }
    }
    ep_f.push_back(trim_fb(ep_body.substr(st)));
    if (ep_f.size() < 3 || !node.count(ep_f[2])) return 0;
    std::string &sig_l = lines[node[ep_f[2]]];
    size_t sb = sig_l.find("!{"), se = sig_l.rfind('}');
    if (sb == std::string::npos || se == std::string::npos) return 0;
    std::string sig_body = sig_l.substr(sb + 2, se - (sb + 2));
    size_t c1 = sig_body.find(',');
    if (c1 == std::string::npos) return 0;
    std::string in_list_ref = trim_fb(sig_body.substr(0, c1));
    int next_sig_id = 0;
    int next_row = 0;
    if (in_list_ref != "null" && node.count(in_list_ref)) {
      const std::string &il = lines[node[in_list_ref]];
      static const std::regex ref_re(R"(!\d+)");
      static const std::regex in_el_re(R"(^!\d+\s*=\s*!\{i32\s+(\d+),[^,]+,[^,]+,[^,]+,[^,]+,[^,]+,\s*i32\s+(\d+),\s*i8\s+\d+,\s*i32\s+(-?\d+),)");
      for (std::sregex_iterator it(il.begin(), il.end(), ref_re), end; it != end; ++it) {
        if (it->str() == in_list_ref || !node.count(it->str())) continue;
        std::smatch im;
        if (std::regex_search(lines[node[it->str()]], im, in_el_re)) {
          next_sig_id = std::max(next_sig_id, std::atoi(im[1].str().c_str()) + 1);
          int rows = std::atoi(im[2].str().c_str());
          int srow = std::atoi(im[3].str().c_str());
          if (srow >= 0) next_row = std::max(next_row, srow + rows);
        }
      }
    }
    sv_pos_sig = next_sig_id;
    std::string idx_n = "!" + std::to_string(next++);
    std::string svp_n = "!" + std::to_string(next++);
    new_nodes.push_back(idx_n + " = !{i32 0}");
    new_nodes.push_back(svp_n + " = !{i32 " + std::to_string(sv_pos_sig) + ", !\"SV_Position\", i8 9, i8 3, " +
                        idx_n + ", i8 4, i32 1, i8 4, i32 " + std::to_string(next_row) + ", i8 0, null}");
    if (in_list_ref != "null" && node.count(in_list_ref)) {
      std::string &il = lines[node[in_list_ref]];
      il.insert(il.rfind('}'), ", " + svp_n);
    } else {
      std::string new_in = "!" + std::to_string(next++);
      new_nodes.push_back(new_in + " = !{" + svp_n + "}");
      sig_l.replace(sb + 2, c1, new_in);
    }
  }

  std::string res_node_id;
  for (const auto &l : lines) {
    if (l.rfind("!dx.resources = !{", 0) == 0) {
      size_t a = l.find('{'), b = l.find('}', a);
      if (a != std::string::npos && b != std::string::npos) res_node_id = trim_fb(l.substr(a + 1, b - a - 1));
    }
  }

  int srv_count = 0;
  std::string srv_list;
  if (!res_node_id.empty()) {
    auto rit = node.find(res_node_id);
    if (rit == node.end()) { err = "float blend: missing resources node"; return -1; }
    const std::string &rl = lines[rit->second];
    size_t ob = rl.find("!{");
    size_t cm = rl.find(',', ob);
    if (ob != std::string::npos && cm != std::string::npos) {
      std::string s0 = trim_fb(rl.substr(ob + 2, cm - (ob + 2)));
      if (s0 != "null") {
        srv_list = s0;
        auto sit = node.find(srv_list);
        if (sit == node.end()) { err = "float blend: missing SRV list"; return -1; }
        const std::string &sl = lines[sit->second];
        for (size_t k = sl.find('{'); (k = sl.find('!', k + 1)) != std::string::npos;) srv_count++;
      }
    }
  }

  const std::string tex_type = "%\"class.Texture2D<vector<float, 4> >\"";
  const std::string mips_type = "%\"class.Texture2D<vector<float, 4> >::mips_type\"";
  std::map<int, int> rt_rid;
  std::string new_recs;
  const std::string extra_id = "!" + std::to_string(next++);
  new_nodes.push_back(extra_id + " = !{i32 0, i32 9}");
  for (const auto &kv : rt_to_sig) {
    int rt = kv.first;
    if (rts[rt].mode != 4) continue;
    int rid = srv_count + (int)rt_rid.size();
    rt_rid[rt] = rid;
    std::string rec = "!" + std::to_string(next++);
    new_nodes.push_back(rec + " = !{i32 " + std::to_string(rid) + ", " + tex_type + "* undef, !\"\", i32 " +
                        std::to_string(kFloatBlendFbfSpace) + ", i32 " + std::to_string(rt) +
                        ", i32 1, i32 2, i32 0, " + extra_id + "}");
    if (!new_recs.empty()) new_recs += ", ";
    new_recs += rec;
  }

  const bool need_bf_cb = true;

  std::string entry_res;
  if (!srv_list.empty()) {
    std::string &sl = lines[node[srv_list]];
    sl.insert(sl.rfind('}'), ", " + new_recs);
  } else {
    std::string list_id = "!" + std::to_string(next++);
    new_nodes.push_back(list_id + " = !{" + new_recs + "}");
    if (!res_node_id.empty()) {
      std::string &rl = lines[node[res_node_id]];
      size_t p = rl.find("!{null");
      if (p == std::string::npos) { err = "float blend: unexpected resources node"; return -1; }
      rl.replace(p, 6, "!{" + list_id);
    } else {
      std::string res_id = "!" + std::to_string(next++);
      new_nodes.push_back(res_id + " = !{" + list_id + ", null, null, null}");
      res_node_id = res_id;
      entry_res = res_id;
    }
  }

  int bf_cb_rid = -1;
  const std::string cb_struct_type = "%struct.__fb_cb";
  if (need_bf_cb) {
    bool res_in_lines = node.count(res_node_id) != 0;
    size_t res_idx = res_in_lines ? node[res_node_id] : (new_nodes.size() - 1);
    if (res_in_lines || (!new_nodes.empty() && new_nodes[res_idx].rfind(res_node_id + " = ", 0) == 0)) {
      std::string res_copy = res_in_lines ? lines[res_idx] : new_nodes[res_idx];
      size_t ob = res_copy.find("!{"), cb_pos = res_copy.rfind('}');
      if (ob != std::string::npos && cb_pos != std::string::npos) {
        std::string body = res_copy.substr(ob + 2, cb_pos - (ob + 2));
        std::vector<std::string> slots;
        size_t sp = 0;
        while (sp <= body.size()) {
          size_t cm = body.find(',', sp);
          if (cm == std::string::npos) cm = body.size();
          slots.push_back(trim_fb(body.substr(sp, cm - sp)));
          if (cm == body.size()) break;
          sp = cm + 1;
        }
        if (slots.size() == 4) {
          int cb_count = 0;
          if (slots[2] != "null" && node.count(slots[2])) {
            const std::string &cl = lines[node[slots[2]]];
            static const std::regex cref_re(R"(!\d+)");
            static const std::regex crid_re(R"(^!\d+\s*=\s*!\{i32\s+(\d+),.*i32\s+2147418115,\s*i32\s+0,)");
            for (std::sregex_iterator ri(cl.begin(), cl.end(), cref_re), end; ri != end; ++ri) {
              if (ri->str() == slots[2]) continue;
              cb_count++;
              if (node.count(ri->str())) {
                std::smatch cm;
                if (std::regex_search(lines[node[ri->str()]], cm, crid_re)) {
                  bf_cb_rid = std::atoi(cm[1].str().c_str());
                  std::string &el = lines[node[ri->str()]];
                  size_t szp = el.find(", i32 256,");
                  if (szp != std::string::npos) el.replace(szp, 10, ", i32 400,");
                }
              }
            }
          }
          if (bf_cb_rid < 0) {
            bf_cb_rid = cb_count;
            std::string cb_rec = "!" + std::to_string(next++);
            new_nodes.push_back(cb_rec + " = !{i32 " + std::to_string(bf_cb_rid) + ", " + cb_struct_type +
                                "* undef, !\"\", i32 " + std::to_string(kFloatBlendCbSpace) +
                                ", i32 0, i32 1, i32 400, null}");
            if (slots[2] != "null" && node.count(slots[2])) {
              std::string &cl = lines[node[slots[2]]];
              cl.insert(cl.rfind('}'), ", " + cb_rec);
            } else {
              std::string cb_list = "!" + std::to_string(next++);
              new_nodes.push_back(cb_list + " = !{" + cb_rec + "}");
              slots[2] = cb_list;
              std::string updated = res_copy.substr(0, ob + 2) + slots[0] + ", " + slots[1] + ", " + slots[2] + ", " +
                                    slots[3] + res_copy.substr(cb_pos);
              if (res_in_lines) lines[res_idx] = updated;
              else new_nodes[res_idx] = updated;
            }
          }
        }
      }
    }
  }

  bool has_dx_resources = false;
  std::string ep_node;
  for (const auto &l : lines) {
    if (l.rfind("!dx.resources = ", 0) == 0) has_dx_resources = true;
    if (!entry_res.empty() && l.rfind("!dx.entryPoints = !{", 0) == 0) {
      size_t a = l.find('{'), b = l.find('}', a);
      if (a != std::string::npos && b != std::string::npos) ep_node = trim_fb(l.substr(a + 1, b - a - 1));
    }
  }
  if (!entry_res.empty() && !ep_node.empty() && node.count(ep_node)) {
    std::string &ep = lines[node[ep_node]];
    size_t last_c = ep.rfind(", null");
    if (last_c != std::string::npos) {
      size_t prev_c = ep.rfind(", null", last_c - 1);
      if (prev_c != std::string::npos) ep.replace(prev_c, 6, ", " + entry_res);
    }
  }

  bool is_sm66 = false;
  for (const auto &l : lines) {
    if (l.find("!\"ps\", i32 6, i32 6") != std::string::npos ||
        l.find("!\"ps\", i32 6, i32 7") != std::string::npos ||
        l.find("!\"ps\", i32 6, i32 8") != std::string::npos) {
      is_sm66 = true;
      break;
    }
  }

  static const std::regex ret_re(R"(^(\s*)ret\s+void(?:\s*;.*)?$)");

  int count = 0;
  int uid = 0;
  std::vector<std::string> out;
  out.reserve(lines.size() + 128);
  bool in_entry = false;
  bool emitted_prolog = false;

  std::string captured[8][4];
  bool captured_any[8] = {};
  for (int r = 0; r < 8; r++)
    for (int c = 0; c < 4; c++) captured[r][c] = "0.000000e+00";

  auto emit_prolog = [&](const std::string &ind) {
    out.push_back(ind + "%__fb_pxf = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(sv_pos_sig) + ", i32 0, i8 0, i32 undef)");
    out.push_back(ind + "%__fb_pyf = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(sv_pos_sig) + ", i32 0, i8 1, i32 undef)");
    out.push_back(ind + "%__fb_px = fptosi float %__fb_pxf to i32");
    out.push_back(ind + "%__fb_py = fptosi float %__fb_pyf to i32");
    for (const auto &kv : rt_rid) {
      const int rt = kv.first;
      const int rid = kv.second;
      const std::string rs = std::to_string(rt);
      if (is_sm66) {
        out.push_back(ind + "%__fb_b" + rs + " = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 " +
                      rs + ", i32 " + rs + ", i32 " + std::to_string(kFloatBlendFbfSpace) + ", i8 0 }, i32 " + rs + ", i1 false)");
        out.push_back(ind + "%__fb_h" + rs + " = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %__fb_b" +
                      rs + ", %dx.types.ResourceProperties { i32 2, i32 1033 })");
      } else {
        out.push_back(ind + "%__fb_h" + rs + " = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 " +
                      std::to_string(rid) + ", i32 " + rs + ", i1 false)");
      }
      out.push_back(ind + "%__fb_d" + rs + " = call %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32 66, %dx.types.Handle %__fb_h" +
                    rs + ", i32 0, i32 %__fb_px, i32 %__fb_py, i32 undef, i32 undef, i32 undef, i32 undef)");
      for (int c = 0; c < 4; c++) {
        out.push_back(ind + "%__fb_d" + rs + "_" + std::to_string(c) + " = extractvalue %dx.types.ResRet.f32 %__fb_d" +
                      rs + ", " + std::to_string(c));
      }
    }
    if (need_bf_cb && bf_cb_rid >= 0) {
      if (is_sm66) {
        out.push_back(ind + "%__fb_cbb = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 " +
                      std::to_string(kFloatBlendCbSpace) + ", i8 2 }, i32 0, i1 false)");
        out.push_back(ind + "%__fb_cbh = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %__fb_cbb, %dx.types.ResourceProperties { i32 13, i32 400 })");
      } else {
        out.push_back(ind + "%__fb_cbh = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 " +
                      std::to_string(bf_cb_rid) + ", i32 0, i1 false)");
      }
      out.push_back(ind + "%__fb_bfr = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle %__fb_cbh, i32 16)");
      for (int c = 0; c < 4; c++) {
        out.push_back(ind + "%__fb_bf_" + std::to_string(c) + " = extractvalue %dx.types.CBufRet.f32 %__fb_bfr, " +
                      std::to_string(c));
      }
      for (const auto &kv : rt_rid) {
        const std::string rs = std::to_string(kv.first);
        out.push_back(ind + "%__fb_eq" + rs + " = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %__fb_cbh, i32 " +
                      std::to_string(17 + kv.first) + ")");
        out.push_back(ind + "%__fb_pk" + rs + " = extractvalue %dx.types.CBufRet.i32 %__fb_eq" + rs + ", 0");
        out.push_back(ind + "%__fb_pa" + rs + " = extractvalue %dx.types.CBufRet.i32 %__fb_eq" + rs + ", 1");
        out.push_back(ind + "%__fb_wm" + rs + " = extractvalue %dx.types.CBufRet.i32 %__fb_eq" + rs + ", 2");
      }
    }
    emitted_prolog = true;
  };

  for (const auto &l : lines) {
    if (l.rfind("define void @", 0) == 0 && l.back() == '{') {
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
      emit_prolog("  ");
    }
    if (in_entry && l == "}") in_entry = false;
    std::smatch m;
    if (in_entry && l.find("@dx.op.storeOutput.f32(") != std::string::npos && std::regex_match(l, m, store_re)) {
      int sig = std::atoi(m[2].str().c_str());
      int col = std::atoi(m[3].str().c_str());
      auto sit = sig_to_rt.find(sig);
      if (sit != sig_to_rt.end() && col >= 0 && col < 4) {
        int rt = sit->second;
        captured[rt][col] = trim_fb(m[4].str());
        captured_any[rt] = true;
        if (rts[rt].mode == 4) {
          continue;
        }
        uint8_t mode = rts[rt].mode;
        if (mode >= 1 && mode <= 3 && ((col < 3 && (mode & 1u)) || (col == 3 && (mode & 2u)))) {
          out.push_back(m[1].str() + "call void @dx.op.storeOutput.f32(i32 5, i32 " + m[2].str() +
                        ", i32 0, i8 " + m[3].str() + ", float 0.000000e+00)" + m[5].str());
          count++;
          continue;
        }
      }
    }
    if (in_entry && std::regex_match(l, m, ret_re)) {
      const std::string ind = m[1].str();
      for (const auto &kv : rt_rid) {
        int rt = kv.first;
        if (!captured_any[rt]) continue;
        int sig = rt_to_sig[rt];
        const std::string rs = std::to_string(rt);
        std::string dst_v[4] = {
            "%__fb_d" + rs + "_0", "%__fb_d" + rs + "_1", "%__fb_d" + rs + "_2", "%__fb_d" + rs + "_3"
        };
        std::string bf_v[4] = {
            need_bf_cb ? "%__fb_bf_0" : "0.000000e+00",
            need_bf_cb ? "%__fb_bf_1" : "0.000000e+00",
            need_bf_cb ? "%__fb_bf_2" : "0.000000e+00",
            need_bf_cb ? "%__fb_bf_3" : "0.000000e+00"
        };
        const std::string *src1_v = (rt == 0 && captured_any[1]) ? captured[1] : captured[rt];
        for (int c = 0; c < 4; c++) {
          const std::string p = "%__fb_e" + std::to_string(++uid) + "_";
          const std::string pack = (c < 3) ? ("%__fb_pk" + rs) : ("%__fb_pa" + rs);
          std::string val = emit_dyn_blend_chan(out, ind, c, pack, "%__fb_wm" + rs, captured[rt], dst_v, src1_v, bf_v, p);
          out.push_back(ind + "call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(sig) +
                        ", i32 0, i8 " + std::to_string(c) + ", float " + val + ")");
          count++;
        }
      }
      out.push_back(l);
      continue;
    }
    out.push_back(l);
  }
  if (!count) return 0;

  if (!has_dx_resources) out.push_back("!dx.resources = !{" + res_node_id + "}");
  for (const auto &nn : new_nodes) out.push_back(nn);

  std::string text = join_fb_lines(out) + "\n";

  auto add_type = [&](const std::string &decl, const std::string &name) {
    if (text.find(name + " = type") != std::string::npos) return;
    size_t at = text.find("\n%");
    if (at == std::string::npos) at = text.find("\ndefine ");
    if (at != std::string::npos) text.insert(at + 1, decl + "\n");
  };
  add_type("%dx.types.Handle = type { i8* }", "%dx.types.Handle");
  add_type("%dx.types.ResRet.f32 = type { float, float, float, float, i32 }", "%dx.types.ResRet.f32");
  if (is_sm66) {
    add_type("%dx.types.ResBind = type { i32, i32, i32, i8 }", "%dx.types.ResBind");
    add_type("%dx.types.ResourceProperties = type { i32, i32 }", "%dx.types.ResourceProperties");
  }
  add_type(tex_type + " = type { <4 x float>, " + mips_type + " }", tex_type);
  add_type(mips_type + " = type { i32 }", mips_type);
  if (need_bf_cb) {
    add_type("%dx.types.CBufRet.f32 = type { float, float, float, float }", "%dx.types.CBufRet.f32");
    add_type("%dx.types.CBufRet.i32 = type { i32, i32, i32, i32 }", "%dx.types.CBufRet.i32");
    add_type(cb_struct_type + " = type { [25 x <4 x float>] }", cb_struct_type);
  }

  int max_attr = 10;
  static const std::regex attr_re(R"(attributes #(\d+) =)");
  for (auto it = std::sregex_iterator(text.begin(), text.end(), attr_re); it != std::sregex_iterator(); ++it) {
    max_attr = std::max(max_attr, std::stoi((*it)[1]));
  }
  const std::string a_ro = "#" + std::to_string(max_attr + 1);
  const std::string a_rn = "#" + std::to_string(max_attr + 2);
  std::string decls, attrs;
  if (!is_sm66 && text.find("declare %dx.types.Handle @dx.op.createHandle(") == std::string::npos) {
    decls += "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) " + a_ro + "\n";
  }
  if (is_sm66 && text.find("declare %dx.types.Handle @dx.op.createHandleFromBinding(") == std::string::npos) {
    decls += "declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) " + a_rn + "\n";
  }
  if (is_sm66 && text.find("declare %dx.types.Handle @dx.op.annotateHandle(") == std::string::npos) {
    decls += "declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) " + a_rn + "\n";
  }
  if (text.find("declare %dx.types.ResRet.f32 @dx.op.textureLoad.f32(") == std::string::npos) {
    decls += "declare %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i32) " + a_ro + "\n";
  }
  if (need_bf_cb && text.find("declare %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(") == std::string::npos) {
    decls += "declare %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32, %dx.types.Handle, i32) " + a_ro + "\n";
  }
  if (need_bf_cb && text.find("declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(") == std::string::npos) {
    decls += "declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32, %dx.types.Handle, i32) " + a_ro + "\n";
  }
  if (text.find("declare float @dx.op.loadInput.f32(") == std::string::npos) {
    decls += "declare float @dx.op.loadInput.f32(i32, i32, i32, i8, i32) " + a_rn + "\n";
  }
  if (text.find("declare float @dx.op.binary.f32(") == std::string::npos) {
    decls += "declare float @dx.op.binary.f32(i32, float, float) " + a_rn + "\n";
  }
  if (!decls.empty()) {
    attrs += "attributes " + a_ro + " = { nounwind readonly }\n";
    attrs += "attributes " + a_rn + " = { nounwind readnone }\n";
    size_t at = text.find("\nattributes ");
    if (at == std::string::npos) at = text.find("\n!");
    if (at != std::string::npos) text.insert(at + 1, decls + attrs);
  }
  ir.swap(text);
  return count;
}

}

bool dxil_emulate_float_zero_sub(const void *code, size_t size, const FloatBlendEmul *rts,
                                 std::vector<uint8_t> *out, int *replaced, std::string &err) {
  g_fb_rts = rts;
  bool ok = dxil_transform_ir(code, size, out, replaced, err, rewrite_float_zero_sub_ir, "D3D12MTL_DUMP_FB_IR");
  g_fb_rts = nullptr;
  return ok;
}

}
