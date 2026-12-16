#include "dxil_conformance_passes.hpp"
#include "dxil_atomic64_buf.hpp"
#include "dxil_inline_calls.hpp"
#include "dxil_wave64.hpp"
#include "dxil_raw_load_split.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <regex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace d3d12mtl::backend {

namespace {

std::vector<std::string> split_lines(const std::string &s) {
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

std::string join_lines(const std::vector<std::string> &v) {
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

std::string trim(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

bool is_nonzero_int_lit(const std::string &tok) {
  if (tok.empty()) return false;
  char *end = nullptr;
  long long v = std::strtoll(tok.c_str(), &end, 10);
  return end && *end == '\0' && v != 0;
}

bool is_small_uint_lit(const std::string &tok) {
  if (tok.empty()) return false;
  char *end = nullptr;
  long long v = std::strtoll(tok.c_str(), &end, 10);
  return end && *end == '\0' && v >= 0 && v <= 65535;
}

int rewrite_urem_by_zero(std::vector<std::string> &lines, int &uid) {
  static const std::regex re(R"(^(\s*)(%[\w.]+)\s*=\s*urem\s+i32\s+([^,]+),\s*([^\s,;]+)(.*)$)");
  int count = 0;
  std::vector<std::string> out;
  out.reserve(lines.size() + 32);
  for (const auto &l : lines) {
    std::smatch m;
    if (l.find(" urem i32 ") != std::string::npos && std::regex_match(l, m, re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string a = trim(m[3].str());
      const std::string b = trim(m[4].str());
      if (!is_nonzero_int_lit(b)) {
        const std::string id = std::to_string(++uid);
        const std::string pz = "%__dc_rz_" + id;
        const std::string pd = "%__dc_rd_" + id;
        const std::string pq = "%__dc_rq_" + id;
        out.push_back(ind + pz + " = icmp eq i32 " + b + ", 0");
        out.push_back(ind + pd + " = select i1 " + pz + ", i32 1, i32 " + b);
        out.push_back(ind + pq + " = urem i32 " + a + ", " + pd);
        out.push_back(ind + dst + " = select i1 " + pz + ", i32 -1, i32 " + pq);
        count++;
        continue;
      }
    }
    out.push_back(l);
  }
  if (count) lines.swap(out);
  return count;
}

int rewrite_tanh_and_f32tof16(std::vector<std::string> &lines, int &uid) {
  static const std::regex htan_re(
      R"(^(\s*)(%[\w.]+)\s*=\s*call\s+((?:fast\s+|nnan\s+|ninf\s+|nsz\s+|arcp\s+)*)float\s+@dx\.op\.unary\.f32\(i32\s+20,\s*float\s+([^)]+)\)(.*)$)");
  static const std::regex f16_re(
      R"(^(\s*)(%[\w.]+)\s*=\s*call\s+i32\s+@dx\.op\.legacyF32ToF16(?:\.f32)?\(i32\s+130,\s*float\s+([^)]+)\)(.*)$)");
  int count = 0;
  std::vector<std::string> out;
  out.reserve(lines.size() + 64);
  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("@dx.op.unary.f32(i32 20,") != std::string::npos && std::regex_match(l, m, htan_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string flags = m[3].str();
      const std::string x = trim(m[4].str());
      const std::string tail = m[5].str();
      const std::string id = std::to_string(++uid);
      const std::string p1 = "%__dc_th1_" + id;
      const std::string p2 = "%__dc_th2_" + id;
      const std::string p3 = "%__dc_th3_" + id;
      const std::string p4 = "%__dc_th4_" + id;
      out.push_back(ind + p1 + " = fcmp ogt float " + x + ", 1.600000e+01");
      out.push_back(ind + p2 + " = select i1 " + p1 + ", float 1.600000e+01, float " + x);
      out.push_back(ind + p3 + " = fcmp olt float " + p2 + ", -1.600000e+01");
      out.push_back(ind + p4 + " = select i1 " + p3 + ", float -1.600000e+01, float " + p2);
      out.push_back(ind + dst + " = call " + flags + "float @dx.op.unary.f32(i32 20, float " + p4 + ")" + tail);
      count++;
      continue;
    }
    if (l.find("@dx.op.legacyF32ToF16") != std::string::npos && std::regex_match(l, m, f16_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string x = trim(m[3].str());
      const std::string p = "%__dc_h" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "b = bitcast float " + x + " to i32");
      out.push_back(ind + p + "sr = lshr i32 " + p + "b, 16");
      out.push_back(ind + p + "sg = and i32 " + p + "sr, 32768");
      out.push_back(ind + p + "ab = and i32 " + p + "b, 2147483647");
      out.push_back(ind + p + "er = lshr i32 " + p + "ab, 23");
      out.push_back(ind + p + "ex = sub i32 " + p + "er, 112");
      out.push_back(ind + p + "sh0 = sub i32 14, " + p + "ex");
      out.push_back(ind + p + "shc = icmp ugt i32 " + p + "sh0, 31");
      out.push_back(ind + p + "sh = select i1 " + p + "shc, i32 31, i32 " + p + "sh0");
      out.push_back(ind + p + "mf0 = and i32 " + p + "ab, 8388607");
      out.push_back(ind + p + "mf = or i32 " + p + "mf0, 8388608");
      out.push_back(ind + p + "ms = lshr i32 " + p + "mf, " + p + "sh");
      out.push_back(ind + p + "sb0 = or i32 " + p + "sg, " + p + "ms");
      out.push_back(ind + p + "z = icmp slt i32 " + p + "ex, -10");
      out.push_back(ind + p + "sub = select i1 " + p + "z, i32 " + p + "sg, i32 " + p + "sb0");
      out.push_back(ind + p + "es = shl i32 " + p + "ex, 10");
      out.push_back(ind + p + "ar = lshr i32 " + p + "ab, 13");
      out.push_back(ind + p + "am = and i32 " + p + "ar, 1023");
      out.push_back(ind + p + "n0 = or i32 " + p + "es, " + p + "am");
      out.push_back(ind + p + "n1 = or i32 " + p + "sg, " + p + "n0");
      out.push_back(ind + p + "is_n = icmp sgt i32 " + p + "ex, 0");
      out.push_back(ind + p + "fin = select i1 " + p + "is_n, i32 " + p + "n1, i32 " + p + "sub");
      out.push_back(ind + p + "is_o = icmp sge i32 " + p + "ex, 31");
      out.push_back(ind + p + "maxh = or i32 " + p + "sg, 31743");
      out.push_back(ind + p + "ovf = select i1 " + p + "is_o, i32 " + p + "maxh, i32 " + p + "fin");
      out.push_back(ind + p + "is_i = icmp eq i32 " + p + "ab, 2139095040");
      out.push_back(ind + p + "infv = or i32 " + p + "sg, 31744");
      out.push_back(ind + p + "inf = select i1 " + p + "is_i, i32 " + p + "infv, i32 " + p + "ovf");
      out.push_back(ind + p + "is_q = icmp ugt i32 " + p + "ab, 2139095040");
      out.push_back(ind + p + "q0 = or i32 " + p + "am, 32256");
      out.push_back(ind + p + "q1 = or i32 " + p + "sg, " + p + "q0");
      out.push_back(ind + dst + " = select i1 " + p + "is_q, i32 " + p + "q1, i32 " + p + "inf");
      count++;
      continue;
    }
    out.push_back(l);
  }
  if (count) lines.swap(out);
  return count;
}

struct TexUavInfo {
  std::unordered_set<std::string> handles;
  std::unordered_map<std::string, int> handle_rid;
};

TexUavInfo find_texture_uav_handles(const std::vector<std::string> &lines) {
  std::unordered_map<std::string, std::string> md;
  static const std::regex md_re(R"(^(!\d+)\s*=\s*!\{(.*)\}$)");
  std::string dx_res_node;
  for (const auto &l : lines) {
    if (l.rfind("!dx.resources = !{", 0) == 0) {
      size_t a = l.find("!{");
      size_t b = l.find('}', a);
      if (a != std::string::npos && b != std::string::npos) dx_res_node = trim(l.substr(a + 2, b - a - 2));
    }
    std::smatch m;
    if (!l.empty() && l[0] == '!' && std::regex_match(l, m, md_re)) {
      md[m[1].str()] = m[2].str();
    }
  }
  std::unordered_set<int> tex_uav_ids;
  auto split_csv = [](const std::string &s) {
    std::vector<std::string> r;
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i < s.size(); i++) {
      if (s[i] == '{' || s[i] == '(') depth++;
      else if (s[i] == '}' || s[i] == ')') depth--;
      else if (s[i] == ',' && depth == 0) {
        r.push_back(trim(s.substr(start, i - start)));
        start = i + 1;
      }
    }
    if (start < s.size()) r.push_back(trim(s.substr(start)));
    return r;
  };
  if (auto it = md.find(dx_res_node); it != md.end()) {
    auto top = split_csv(it->second);
    if (top.size() >= 2 && top[1] != "null") {
      if (auto uit = md.find(top[1]); uit != md.end()) {
        for (const auto &entry_id : split_csv(uit->second)) {
          auto eit = md.find(entry_id);
          if (eit == md.end()) continue;
          auto f = split_csv(eit->second);
          if (f.size() >= 7 && f[0].rfind("i32 ", 0) == 0 && f[6].rfind("i32 ", 0) == 0) {
            int rid = std::atoi(f[0].c_str() + 4);
            int shape = std::atoi(f[6].c_str() + 4);
            if (shape >= 1 && shape <= 9) tex_uav_ids.insert(rid);
          }
        }
      }
    }
  }
  TexUavInfo info;
  static const std::regex ch_re(
      R"(^\s*(%[\w.]+)\s*=\s*call\s+%dx\.types\.Handle\s+@dx\.op\.createHandle\(i32\s+57,\s*i8\s+1,\s*i32\s+(\d+),)");
  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("@dx.op.createHandle(") != std::string::npos && std::regex_search(l, m, ch_re)) {
      int rid = std::atoi(m[2].str().c_str());
      if (tex_uav_ids.count(rid)) {
        info.handles.insert(m[1].str());
        info.handle_rid[m[1].str()] = rid;
      }
    }
  }
  static const std::regex ts_use_re(R"(@dx\.op\.texture(?:Store|Load)\.\w+\(i32\s+6[67],\s*%dx\.types\.Handle\s+(%[\w.]+),)");
  for (const auto &l : lines) {
    std::smatch m;
    if ((l.find("@dx.op.textureStore.") != std::string::npos || l.find("@dx.op.textureLoad.") != std::string::npos) &&
        std::regex_search(l, m, ts_use_re)) {
      info.handles.insert(m[1].str());
    }
  }
  return info;
}

int rewrite_tex_uav_oob_coords(std::vector<std::string> &lines, int &uid) {
  bool has_any = false;
  for (const auto &l : lines) {
    if (l.find("@dx.op.textureStore.") != std::string::npos ||
        l.find("@dx.op.textureLoad.") != std::string::npos ||
        l.find("@dx.op.atomicBinOp.") != std::string::npos ||
        l.find("@dx.op.atomicCompareExchange.") != std::string::npos) {
      has_any = true;
      break;
    }
  }
  if (!has_any) return 0;

  const auto uav_info = find_texture_uav_handles(lines);
  const auto &tex_handles = uav_info.handles;

  static const std::regex store_re(
      R"(^(\s*call\s+void\s+@dx\.op\.textureStore\.(\w+)\(i32\s+67,\s*%dx\.types\.Handle\s+(%[\w.]+),\s*i32\s+)([^,]+)(,\s*i32\s+)([^,]+)(,\s*i32\s+)([^,]+)(,\s*(?:i32|float|half|i16)\s+)([^,]+)(,.*)$)");
  static const std::regex load_re(
      R"(^(\s*(%[\w.]+)\s*=\s*call\s+%dx\.types\.ResRet\.(\w+)\s+@dx\.op\.textureLoad\.\w+\(i32\s+66,\s*%dx\.types\.Handle\s+(%[\w.]+),\s*i32\s+([^,]+),\s*i32\s+)([^,]+)(,\s*i32\s+)([^,]+)(,\s*i32\s+)([^,]+)(,.*)$)");
  static const std::regex abin_re(
      R"(^(\s*(?:%[\w.]+\s*=\s*)?call\s+i32\s+@dx\.op\.atomicBinOp\.i32\(i32\s+78,\s*%dx\.types\.Handle\s+(%[\w.]+),\s*i32\s+\d+,\s*i32\s+)([^,]+)(,\s*i32\s+)([^,]+)(,\s*i32\s+)([^,]+)(,.*)$)");
  static const std::regex acmp_re(
      R"(^(\s*(?:%[\w.]+\s*=\s*)?call\s+i32\s+@dx\.op\.atomicCompareExchange\.i32\(i32\s+79,\s*%dx\.types\.Handle\s+(%[\w.]+),\s*i32\s+)([^,]+)(,\s*i32\s+)([^,]+)(,\s*i32\s+)([^,]+)(,.*)$)");

  std::unordered_set<std::string> atomic_tex_handles;
  std::unordered_set<int> atomic_tex_rids;
  for (const auto &l : lines) {
    std::smatch m;
    if ((l.find("@dx.op.atomicBinOp.i32(") != std::string::npos && std::regex_match(l, m, abin_re)) ||
        (l.find("@dx.op.atomicCompareExchange.i32(") != std::string::npos && std::regex_match(l, m, acmp_re))) {
      const std::string h = m[2].str();
      if (tex_handles.count(h)) {
        atomic_tex_handles.insert(h);
        if (auto it = uav_info.handle_rid.find(h); it != uav_info.handle_rid.end())
          atomic_tex_rids.insert(it->second);
      }
    }
  }
  for (const auto &kv : uav_info.handle_rid) {
    if (atomic_tex_rids.count(kv.second)) atomic_tex_handles.insert(kv.first);
  }

  auto emit_clamp = [&](std::vector<std::string> &out, const std::string &ind, const std::string &tok, bool &changed) -> std::string {
    const std::string t = trim(tok);
    if (t == "undef" || is_small_uint_lit(t)) return t;
    const std::string id = std::to_string(++uid);
    const std::string cmp = "%__dc_oc_" + id;
    const std::string sel = "%__dc_os_" + id;
    out.push_back(ind + cmp + " = icmp ugt i32 " + t + ", 65535");
    out.push_back(ind + sel + " = select i1 " + cmp + ", i32 65535, i32 " + t);
    changed = true;
    return sel;
  };

  int count = 0;
  std::vector<std::string> out;
  out.reserve(lines.size() + 64);
  for (const auto &l : lines) {
    std::smatch m;
    size_t ws = 0;
    while (ws < l.size() && (l[ws] == ' ' || l[ws] == '\t')) ws++;
    const std::string ind = l.substr(0, ws);
    if (l.find("@dx.op.textureStore.") != std::string::npos && std::regex_match(l, m, store_re)) {
      const std::string ty = m[2].str();
      const std::string h = m[3].str();
      const std::string c1 = trim(m[6].str());
      if (c1 != "undef") {
        bool ch = false;
        std::string n0 = emit_clamp(out, ind, m[4].str(), ch);
        std::string n1 = emit_clamp(out, ind, m[6].str(), ch);
        std::string n2 = emit_clamp(out, ind, m[8].str(), ch);
        if (ty == "i32" && atomic_tex_handles.count(h)) {
          const std::string v0 = trim(m[10].str());
          const std::string tmp = "%__dc_as_" + std::to_string(++uid);
          out.push_back(ind + tmp + " = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle " + h +
                        ", i32 8, i32 " + n0 + ", i32 " + n1 + ", i32 " + n2 + ", i32 " + v0 + ")");
          count++;
          continue;
        }
        if (ch) {
          out.push_back(m[1].str() + n0 + m[5].str() + n1 + m[7].str() + n2 + m[9].str() + m[10].str() + m[11].str());
          count++;
          continue;
        }
      }
    } else if (l.find("@dx.op.textureLoad.") != std::string::npos && std::regex_match(l, m, load_re)) {
      const std::string dst = m[2].str();
      const std::string ty = m[3].str();
      const std::string h = m[4].str();
      const std::string mip = trim(m[5].str());
      const std::string c1 = trim(m[8].str());
      if (c1 != "undef") {
        bool ch = false;
        std::string n0 = emit_clamp(out, ind, m[6].str(), ch);
        std::string n1 = emit_clamp(out, ind, m[8].str(), ch);
        std::string n2 = emit_clamp(out, ind, m[10].str(), ch);
        if (ty == "i32" && (mip == "undef" || mip == "0") && atomic_tex_handles.count(h)) {
          const std::string id = std::to_string(++uid);
          const std::string al = "%__dc_al_" + id;
          const std::string r0 = "%__dc_r0_" + id;
          const std::string r1 = "%__dc_r1_" + id;
          const std::string r2 = "%__dc_r2_" + id;
          out.push_back(ind + al + " = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle " + h +
                        ", i32 2, i32 " + n0 + ", i32 " + n1 + ", i32 " + n2 + ", i32 0)");
          out.push_back(ind + r0 + " = insertvalue %dx.types.ResRet.i32 undef, i32 " + al + ", 0");
          out.push_back(ind + r1 + " = insertvalue %dx.types.ResRet.i32 " + r0 + ", i32 0, 1");
          out.push_back(ind + r2 + " = insertvalue %dx.types.ResRet.i32 " + r1 + ", i32 0, 2");
          out.push_back(ind + dst + " = insertvalue %dx.types.ResRet.i32 " + r2 + ", i32 0, 3");
          count++;
          continue;
        }
        if (ch) {
          out.push_back(m[1].str() + n0 + m[7].str() + n1 + m[9].str() + n2 + m[11].str());
          count++;
          continue;
        }
      }
    } else if ((l.find("@dx.op.atomicBinOp.i32(") != std::string::npos && std::regex_match(l, m, abin_re)) ||
               (l.find("@dx.op.atomicCompareExchange.i32(") != std::string::npos && std::regex_match(l, m, acmp_re))) {
      const std::string h = m[2].str();
      if (tex_handles.count(h)) {
        bool ch = false;
        std::string n0 = emit_clamp(out, ind, m[3].str(), ch);
        std::string n1 = emit_clamp(out, ind, m[5].str(), ch);
        std::string n2 = emit_clamp(out, ind, m[7].str(), ch);
        if (ch) {
          out.push_back(m[1].str() + n0 + m[4].str() + n1 + m[6].str() + n2 + m[8].str());
          count++;
          continue;
        }
      }
    }
    out.push_back(l);
  }
  if (count) lines.swap(out);
  return count;
}

void ensure_decl_line(std::vector<std::string> &lines, const std::string &needle, const std::string &decl) {
  for (const auto &l : lines)
    if (l.find(needle) != std::string::npos) return;
  for (size_t i = 0; i < lines.size(); i++) {
    if (lines[i].rfind("declare ", 0) == 0) {
      lines.insert(lines.begin() + (ptrdiff_t)i, decl);
      return;
    }
  }
  lines.push_back(decl);
}

void ensure_type_line(std::vector<std::string> &lines, const std::string &needle, const std::string &def) {
  for (const auto &l : lines)
    if (l.find(needle) != std::string::npos) return;
  for (size_t i = 0; i < lines.size(); i++) {
    if (lines[i].find("%dx.types.Handle = type") != std::string::npos) {
      lines.insert(lines.begin() + (ptrdiff_t)i, def);
      return;
    }
  }
  lines.insert(lines.begin(), def);
}

std::string find_decl_attr(const std::vector<std::string> &lines, const std::string &needle, const std::string &fallback) {
  for (const auto &l : lines) {
    if (l.rfind("declare ", 0) == 0 && l.find(needle) != std::string::npos) {
      size_t p = l.rfind(" #");
      if (p != std::string::npos) return l.substr(p + 1);
    }
  }
  return fallback;
}

int rewrite_raw_buffer_store_bounds(std::vector<std::string> &lines, int &uid) {
  static const std::regex rbs_re(
      R"(^(\s*)call\s+void\s+@dx\.op\.rawBufferStore\.(i16|f16|i64)\(i32\s+140,\s*%dx\.types\.Handle\s+(%[\w.]+),\s*i32\s+([^,]+),\s*i32\s+undef,\s*(i16|half|i64)\s+([^,]+),\s*(?:i16|half|i64)\s+([^,]+),\s*(?:i16|half|i64)\s+([^,]+),\s*(?:i16|half|i64)\s+([^,]+),\s*i8\s+(\d+),\s*i32\s+(\d+)\)(?:\s*;.*)?$)");
  int count = 0;
  bool need_rbs_i32 = false;
  std::string rw_attr = find_decl_attr(lines, "@dx.op.rawBufferStore.", "#1");
  std::vector<std::string> out;
  out.reserve(lines.size() + 32);

  auto emit_guarded_add = [&](const std::string &ind, const std::string &base, uint32_t delta) -> std::string {
    if (delta == 0) return base;
    const std::string id = std::to_string(++uid);
    const std::string sum = "%__dc_ba_" + id;
    const std::string ovf = "%__dc_bo_" + id;
    const std::string res = "%__dc_br_" + id;
    out.push_back(ind + sum + " = add i32 " + base + ", " + std::to_string(delta));
    out.push_back(ind + ovf + " = icmp ult i32 " + sum + ", " + base);
    out.push_back(ind + res + " = select i1 " + ovf + ", i32 -1, i32 " + sum);
    return res;
  };

  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("@dx.op.rawBufferStore.") != std::string::npos && std::regex_match(l, m, rbs_re)) {
      const std::string ind = m[1].str();
      const std::string suf = m[2].str();
      const std::string h = m[3].str();
      const std::string idx = trim(m[4].str());
      const std::string vty = m[5].str();
      const std::string vals[4] = {trim(m[6].str()), trim(m[7].str()), trim(m[8].str()), trim(m[9].str())};
      const int mask = std::atoi(m[10].str().c_str());
      const int align = std::atoi(m[11].str().c_str());
      int bits = 0;
      for (int c = 0; c < 4; c++) if (mask & (1 << c)) bits++;
      if (suf == "i64" && bits >= 1) {
        need_rbs_i32 = true;
        for (int c = 0; c < 4; c++) {
          if (!(mask & (1 << c))) continue;
          const std::string id = std::to_string(++uid);
          const std::string lo = "%__dc_lo_" + id;
          const std::string sh = "%__dc_sh_" + id;
          const std::string hi = "%__dc_hi_" + id;
          const std::string off_lo = emit_guarded_add(ind, idx, (uint32_t)(c * 8));
          const std::string off_hi = emit_guarded_add(ind, idx, (uint32_t)(c * 8 + 4));
          out.push_back(ind + lo + " = trunc i64 " + vals[c] + " to i32");
          out.push_back(ind + sh + " = lshr i64 " + vals[c] + ", 32");
          out.push_back(ind + hi + " = trunc i64 " + sh + " to i32");
          out.push_back(ind + "call void @dx.op.rawBufferStore.i32(i32 140, %dx.types.Handle " + h + ", i32 " + off_lo +
                        ", i32 undef, i32 " + lo + ", i32 undef, i32 undef, i32 undef, i8 1, i32 4)");
          out.push_back(ind + "call void @dx.op.rawBufferStore.i32(i32 140, %dx.types.Handle " + h + ", i32 " + off_hi +
                        ", i32 undef, i32 " + hi + ", i32 undef, i32 undef, i32 undef, i8 1, i32 4)");
        }
        count++;
        continue;
      }
      if ((suf == "i16" || suf == "f16") && bits > 1) {
        const int elem_align = std::min(align, 2);
        for (int c = 0; c < 4; c++) {
          if (!(mask & (1 << c))) continue;
          const std::string off = emit_guarded_add(ind, idx, (uint32_t)(c * 2));
          out.push_back(ind + "call void @dx.op.rawBufferStore." + suf + "(i32 140, %dx.types.Handle " + h + ", i32 " +
                        off + ", i32 undef, " + vty + " " + vals[c] + ", " + vty + " undef, " + vty + " undef, " + vty +
                        " undef, i8 1, i32 " + std::to_string(elem_align) + ")");
        }
        count++;
        continue;
      }
    }
    out.push_back(l);
  }
  if (count) {
    if (need_rbs_i32) {
      ensure_decl_line(out, "declare void @dx.op.rawBufferStore.i32(",
                       "declare void @dx.op.rawBufferStore.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i8, i32) " + rw_attr);
    }
    lines.swap(out);
  }
  return count;
}

int rewrite_cs_deriv_coarse(std::vector<std::string> &lines, int &uid) {
  bool is_cs = false;
  for (const auto &l : lines) {
    if (l.find("!\"cs\", i32 ") != std::string::npos) { is_cs = true; break; }
  }
  if (!is_cs) return 0;

  static const std::regex dc_re(
      R"(^(\s*)(%[\w.]+)\s*=\s*call\s+(float|half)\s+@dx\.op\.unary\.(f32|f16)\(i32\s+(83|84),\s*(?:float|half)\s+([^)]+)\)(?:\s*;.*)?$)");
  int count = 0;
  bool need_q32 = false, need_q16 = false;
  std::string ro_attr = find_decl_attr(lines, "@dx.op.unary.", "#1");
  std::vector<std::string> out;
  out.reserve(lines.size() + 32);
  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("@dx.op.unary.") != std::string::npos && std::regex_match(l, m, dc_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string ty = m[3].str();
      const std::string suf = m[4].str();
      const std::string op = m[5].str();
      const std::string arg = trim(m[6].str());
      const std::string tmp = "%__dc_cd_" + std::to_string(++uid);
      out.push_back(ind + tmp + " = call " + ty + " @dx.op.unary." + suf + "(i32 " + op + ", " + ty + " " + arg + ")");
      out.push_back(ind + dst + " = call " + ty + " @dx.op.quadReadLaneAt." + suf + "(i32 122, " + ty + " " + tmp + ", i32 0)");
      if (suf == "f32") need_q32 = true;
      else need_q16 = true;
      count++;
      continue;
    }
    out.push_back(l);
  }
  if (count) {
    if (need_q32)
      ensure_decl_line(out, "declare float @dx.op.quadReadLaneAt.f32(",
                       "declare float @dx.op.quadReadLaneAt.f32(i32, float, i32) " + ro_attr);
    if (need_q16)
      ensure_decl_line(out, "declare half @dx.op.quadReadLaneAt.f16(",
                       "declare half @dx.op.quadReadLaneAt.f16(i32, half, i32) " + ro_attr);
    lines.swap(out);
  }
  return count;
}

int rewrite_cs_sample_bias(std::vector<std::string> &lines, int &uid) {
  bool is_cs = false;
  for (const auto &l : lines) {
    if (l.find("!\"cs\", i32 ") != std::string::npos) { is_cs = true; break; }
  }
  if (!is_cs) return 0;

  static const std::regex sb_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.ResRet\.f32\s+@dx\.op\.sampleBias\.f32\(i32\s+61,\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*float\s+([^,]+),\s*float\s+([^,]+),\s*float\s+([^,]+),\s*float\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*float\s+([^,]+),\s*float\s+([^)]+)\)(?:\s*;.*)?$)");
  int count = 0;
  std::string ro_attr = find_decl_attr(lines, "@dx.op.sampleBias.f32(", "#1");
  std::vector<std::string> out;
  out.reserve(lines.size() + 32);
  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("@dx.op.sampleBias.f32(") != std::string::npos && std::regex_match(l, m, sb_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string tex = m[3].str();
      const std::string smp = m[4].str();
      const std::string c0 = trim(m[5].str()), c1 = trim(m[6].str()), c2 = trim(m[7].str()), c3 = trim(m[8].str());
      const std::string o0 = trim(m[9].str()), o1 = trim(m[10].str()), o2 = trim(m[11].str());
      const std::string bias = trim(m[12].str()), clamp = trim(m[13].str());
      const std::string id = std::to_string(++uid);
      const std::string lod = "%__dc_lod_" + id;
      const std::string blod = "%__dc_blod_" + id;
      out.push_back(ind + lod + " = call float @dx.op.calculateLOD(i32 81, %dx.types.Handle " + tex +
                    ", %dx.types.Handle " + smp + ", float " + c0 + ", float " + c1 + ", float " + c2 + ", i1 false)");
      out.push_back(ind + blod + " = fadd float " + lod + ", " + bias);
      std::string final_lod = blod;
      if (clamp != "undef") {
        const std::string cmp = "%__dc_lc_" + id;
        const std::string sel = "%__dc_ls_" + id;
        out.push_back(ind + cmp + " = fcmp ogt float " + blod + ", " + clamp);
        out.push_back(ind + sel + " = select i1 " + cmp + ", float " + blod + ", float " + clamp);
        final_lod = sel;
      }
      out.push_back(ind + dst + " = call %dx.types.ResRet.f32 @dx.op.sampleLevel.f32(i32 62, %dx.types.Handle " + tex +
                    ", %dx.types.Handle " + smp + ", float " + c0 + ", float " + c1 + ", float " + c2 + ", float " +
                    c3 + ", i32 " + o0 + ", i32 " + o1 + ", i32 " + o2 + ", float " + final_lod + ")");
      count++;
      continue;
    }
    out.push_back(l);
  }
  if (count) {
    ensure_decl_line(out, "declare float @dx.op.calculateLOD(",
                     "declare float @dx.op.calculateLOD(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, i1) " + ro_attr);
    ensure_decl_line(out, "declare %dx.types.ResRet.f32 @dx.op.sampleLevel.f32(",
                     "declare %dx.types.ResRet.f32 @dx.op.sampleLevel.f32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32, float) " + ro_attr);
    lines.swap(out);
  }
  return count;
}

int rewrite_cs_calculate_lod(std::vector<std::string> &lines, int &uid) {
  bool is_cs = false;
  for (const auto &l : lines) {
    if (l.find("!\"cs\", i32 ") != std::string::npos) { is_cs = true; break; }
  }
  if (!is_cs) return 0;

  static const std::regex lod_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+float\s+@dx\.op\.calculateLOD(?:\.f32)?\(i32\s+81,\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*float\s+([^,]+),\s*float\s+([^,]+),\s*float\s+([^,]+),\s*i1\s+(true|false|1|0)\)(?:\s*;.*)?$)");
  int count = 0;
  std::string ro_attr = find_decl_attr(lines, "@dx.op.calculateLOD", "#1");
  std::vector<std::string> out;
  out.reserve(lines.size() + 64);
  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("@dx.op.calculateLOD") != std::string::npos && std::regex_match(l, m, lod_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string tex = m[3].str();
      const std::string c0 = trim(m[5].str()), c1 = trim(m[6].str()), c2 = trim(m[7].str());
      const bool clamped = (m[8].str() == "true" || m[8].str() == "1");
      const std::string p = "%__dc_cl_" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "dm = call %dx.types.Dimensions @dx.op.getDimensions(i32 72, %dx.types.Handle " + tex + ", i32 0)");
      out.push_back(ind + p + "wi = extractvalue %dx.types.Dimensions " + p + "dm, 0");
      out.push_back(ind + p + "hi = extractvalue %dx.types.Dimensions " + p + "dm, 1");
      out.push_back(ind + p + "wf = uitofp i32 " + p + "wi to float");
      out.push_back(ind + p + "hf = uitofp i32 " + p + "hi to float");
      std::string sx_sq, sy_sq;
      if (c2 == "undef") {
        out.push_back(ind + p + "ux = call float @dx.op.unary.f32(i32 85, float " + c0 + ")");
        out.push_back(ind + p + "uy = call float @dx.op.unary.f32(i32 86, float " + c0 + ")");
        out.push_back(ind + p + "vx = call float @dx.op.unary.f32(i32 85, float " + c1 + ")");
        out.push_back(ind + p + "vy = call float @dx.op.unary.f32(i32 86, float " + c1 + ")");
        out.push_back(ind + p + "dux = fmul float " + p + "ux, " + p + "wf");
        out.push_back(ind + p + "duy = fmul float " + p + "uy, " + p + "wf");
        out.push_back(ind + p + "dvx = fmul float " + p + "vx, " + p + "hf");
        out.push_back(ind + p + "dvy = fmul float " + p + "vy, " + p + "hf");
        out.push_back(ind + p + "xx0 = fmul float " + p + "dux, " + p + "dux");
        out.push_back(ind + p + "xx1 = fmul float " + p + "dvx, " + p + "dvx");
        out.push_back(ind + p + "xsq = fadd float " + p + "xx0, " + p + "xx1");
        out.push_back(ind + p + "yy0 = fmul float " + p + "duy, " + p + "duy");
        out.push_back(ind + p + "yy1 = fmul float " + p + "dvy, " + p + "dvy");
        out.push_back(ind + p + "ysq = fadd float " + p + "yy0, " + p + "yy1");
        sx_sq = p + "xsq";
        sy_sq = p + "ysq";
      } else {
        out.push_back(ind + p + "a0 = call float @dx.op.unary.f32(i32 6, float " + c0 + ")");
        out.push_back(ind + p + "a1 = call float @dx.op.unary.f32(i32 6, float " + c1 + ")");
        out.push_back(ind + p + "a2 = call float @dx.op.unary.f32(i32 6, float " + c2 + ")");
        out.push_back(ind + p + "m01 = call float @dx.op.binary.f32(i32 35, float " + p + "a0, float " + p + "a1)");
        out.push_back(ind + p + "ma = call float @dx.op.binary.f32(i32 35, float " + p + "m01, float " + p + "a2)");
        out.push_back(ind + p + "n0 = fdiv float " + c0 + ", " + p + "ma");
        out.push_back(ind + p + "n1 = fdiv float " + c1 + ", " + p + "ma");
        out.push_back(ind + p + "n2 = fdiv float " + c2 + ", " + p + "ma");
        out.push_back(ind + p + "sc = fmul float " + p + "wf, 5.000000e-01");
        out.push_back(ind + p + "x0 = call float @dx.op.unary.f32(i32 85, float " + p + "n0)");
        out.push_back(ind + p + "y0 = call float @dx.op.unary.f32(i32 86, float " + p + "n0)");
        out.push_back(ind + p + "x1 = call float @dx.op.unary.f32(i32 85, float " + p + "n1)");
        out.push_back(ind + p + "y1 = call float @dx.op.unary.f32(i32 86, float " + p + "n1)");
        out.push_back(ind + p + "x2 = call float @dx.op.unary.f32(i32 85, float " + p + "n2)");
        out.push_back(ind + p + "y2 = call float @dx.op.unary.f32(i32 86, float " + p + "n2)");
        out.push_back(ind + p + "sx0 = fmul float " + p + "x0, " + p + "sc");
        out.push_back(ind + p + "sx1 = fmul float " + p + "x1, " + p + "sc");
        out.push_back(ind + p + "sx2 = fmul float " + p + "x2, " + p + "sc");
        out.push_back(ind + p + "sy0 = fmul float " + p + "y0, " + p + "sc");
        out.push_back(ind + p + "sy1 = fmul float " + p + "y1, " + p + "sc");
        out.push_back(ind + p + "sy2 = fmul float " + p + "y2, " + p + "sc");
        out.push_back(ind + p + "xq0 = fmul float " + p + "sx0, " + p + "sx0");
        out.push_back(ind + p + "xq1 = fmul float " + p + "sx1, " + p + "sx1");
        out.push_back(ind + p + "xq2 = fmul float " + p + "sx2, " + p + "sx2");
        out.push_back(ind + p + "xa = fadd float " + p + "xq0, " + p + "xq1");
        out.push_back(ind + p + "xsq = fadd float " + p + "xa, " + p + "xq2");
        out.push_back(ind + p + "yq0 = fmul float " + p + "sy0, " + p + "sy0");
        out.push_back(ind + p + "yq1 = fmul float " + p + "sy1, " + p + "sy1");
        out.push_back(ind + p + "yq2 = fmul float " + p + "sy2, " + p + "sy2");
        out.push_back(ind + p + "ya = fadd float " + p + "yq0, " + p + "yq1");
        out.push_back(ind + p + "ysq = fadd float " + p + "ya, " + p + "yq2");
        sx_sq = p + "xsq";
        sy_sq = p + "ysq";
      }
      out.push_back(ind + p + "rho = call float @dx.op.binary.f32(i32 35, float " + sx_sq + ", float " + sy_sq + ")");
      out.push_back(ind + p + "lg = call float @dx.op.unary.f32(i32 23, float " + p + "rho)");
      if (!clamped) {
        out.push_back(ind + dst + " = fmul float " + p + "lg, 5.000000e-01");
      } else {
        out.push_back(ind + p + "raw = fmul float " + p + "lg, 5.000000e-01");
        out.push_back(ind + p + "mi = extractvalue %dx.types.Dimensions " + p + "dm, 3");
        out.push_back(ind + p + "m1 = sub i32 " + p + "mi, 1");
        out.push_back(ind + p + "mf = uitofp i32 " + p + "m1 to float");
        out.push_back(ind + p + "lo = call float @dx.op.binary.f32(i32 35, float " + p + "raw, float 0.000000e+00)");
        out.push_back(ind + dst + " = call float @dx.op.binary.f32(i32 36, float " + p + "lo, float " + p + "mf)");
      }
      count++;
      continue;
    }
    out.push_back(l);
  }
  if (count) {
    ensure_type_line(out, "%dx.types.Dimensions = type", "%dx.types.Dimensions = type { i32, i32, i32, i32 }");
    ensure_decl_line(out, "declare %dx.types.Dimensions @dx.op.getDimensions(",
                     "declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32) " + ro_attr);
    ensure_decl_line(out, "declare float @dx.op.unary.f32(",
                     "declare float @dx.op.unary.f32(i32, float) " + ro_attr);
    ensure_decl_line(out, "declare float @dx.op.binary.f32(",
                     "declare float @dx.op.binary.f32(i32, float, float) " + ro_attr);
    lines.swap(out);
  }
  return count;
}

bool is_imm_gather_offset(const std::string &tok) {
  const std::string t = trim(tok);
  if (t == "undef") return true;
  if (t.empty()) return false;
  char *end = nullptr;
  long long v = std::strtoll(t.c_str(), &end, 10);
  if (!end || *end != '\0') return false;
  return v >= -8 && v <= 7;
}

int rewrite_gather_po(std::vector<std::string> &lines, int &uid) {
  static const std::regex tg_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.ResRet\.(\w+)\s+@dx\.op\.textureGather\.(\w+)\(i32\s+73,\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*float\s+([^,]+),\s*float\s+([^,]+),\s*float\s+([^,]+),\s*float\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^)]+)\)(?:\s*;.*)?$)");
  static const std::regex tgc_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.ResRet\.(\w+)\s+@dx\.op\.textureGatherCmp\.(\w+)\(i32\s+74,\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*float\s+([^,]+),\s*float\s+([^,]+),\s*float\s+([^,]+),\s*float\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*float\s+([^)]+)\)(?:\s*;.*)?$)");
  int count = 0;
  bool need_dims = false, need_rne = false;
  std::string ro_attr = find_decl_attr(lines, "@dx.op.textureGather", "#1");
  std::unordered_map<std::string, uint32_t> h_kind;
  {
    std::unordered_map<std::string, std::string> md;
    for (const auto &l : lines) {
      if (l.size() > 3 && l[0] == '!' && std::isdigit((unsigned char)l[1])) {
        size_t eq = l.find(" = !{");
        if (eq != std::string::npos) {
          size_t end = l.rfind('}');
          if (end != std::string::npos && end > eq + 5)
            md[l.substr(0, eq)] = l.substr(eq + 5, end - (eq + 5));
        }
      }
    }
    auto split_md_top = [](const std::string &s) {
      std::vector<std::string> res;
      int depth = 0;
      bool in_str = false;
      size_t st = 0;
      for (size_t i = 0; i < s.size(); i++) {
        char c = s[i];
        if (c == '"' && (i == 0 || s[i - 1] != '\\')) in_str = !in_str;
        else if (!in_str) {
          if (c == '(' || c == '{' || c == '[' || c == '<') depth++;
          else if (c == ')' || c == '}' || c == ']' || c == '>') depth--;
          else if (c == ',' && depth == 0) {
            res.push_back(trim(s.substr(st, i - st)));
            st = i + 1;
          }
        }
      }
      if (st <= s.size()) res.push_back(trim(s.substr(st)));
      return res;
    };
    std::unordered_map<int, uint32_t> srv_kind;
    for (const auto &l : lines) {
      if (l.rfind("!dx.resources = !{!", 0) == 0) {
        size_t a = l.find('{'), b = l.find('}', a);
        if (a != std::string::npos && b != std::string::npos) {
          auto rit = md.find(trim(l.substr(a + 1, b - a - 1)));
          if (rit != md.end()) {
            auto rparts = split_md_top(rit->second);
            if (!rparts.empty() && rparts[0] != "null") {
              auto sit = md.find(rparts[0]);
              if (sit != md.end()) {
                for (const auto &eref : split_md_top(sit->second)) {
                  auto eit = md.find(eref);
                  if (eit == md.end()) continue;
                  auto f = split_md_top(eit->second);
                  if (f.size() >= 7 && f[0].rfind("i32 ", 0) == 0 && f[6].rfind("i32 ", 0) == 0) {
                    int rid = std::atoi(f[0].c_str() + 4);
                    uint32_t kind = (uint32_t)std::strtoul(f[6].c_str() + 4, nullptr, 10);
                    srv_kind[rid] = kind;
                  }
                }
              }
            }
          }
        }
      }
    }
    static const std::regex ch_re(
        R"(^\s*(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.Handle\s+@dx\.op\.createHandle\(i32\s+57,\s*i8\s+0,\s*i32\s+(\d+),)");
    static const std::regex ah_re(
        R"(^\s*(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.Handle\s+@dx\.op\.annotateHandle\(i32\s+216,\s*%dx\.types\.Handle\s+[^,]+,\s*%dx\.types\.ResourceProperties\s*\{\s*i32\s+(\d+),)");
    for (const auto &l : lines) {
      std::smatch hm;
      if (l.find("@dx.op.createHandle(") != std::string::npos && std::regex_search(l, hm, ch_re)) {
        int rid = std::stoi(hm[2].str());
        if (srv_kind.count(rid)) h_kind[hm[1].str()] = srv_kind[rid];
      } else if (l.find("@dx.op.annotateHandle(") != std::string::npos && std::regex_search(l, hm, ah_re)) {
        h_kind[hm[1].str()] = (uint32_t)std::strtoul(hm[2].str().c_str(), nullptr, 10) & 0xffu;
      }
    }
  }
  std::vector<std::string> out;
  out.reserve(lines.size() + 64);

  auto emit_shift = [&](const std::string &ind, const std::string &tex, const std::string &c0, const std::string &c1,
                        const std::string &o0, const std::string &o1, std::string &nc0, std::string &nc1) {
    need_dims = true;
    const std::string id = std::to_string(++uid);
    const std::string dm = "%__dc_gd_" + id;
    out.push_back(ind + dm + " = call %dx.types.Dimensions @dx.op.getDimensions(i32 72, %dx.types.Handle " + tex + ", i32 0)");
    auto adj_axis = [&](const std::string &c, const std::string &o, int dim_idx, const char *tag) -> std::string {
      if (o == "undef" || o == "0") return c;
      const std::string p = "%__dc_g" + std::string(tag) + "_" + id;
      out.push_back(ind + p + "s = shl i32 " + o + ", 26");
      out.push_back(ind + p + "e = ashr i32 " + p + "s, 26");
      out.push_back(ind + p + "f = sitofp i32 " + p + "e to float");
      out.push_back(ind + p + "w = extractvalue %dx.types.Dimensions " + dm + ", " + std::to_string(dim_idx));
      out.push_back(ind + p + "z = icmp eq i32 " + p + "w, 0");
      out.push_back(ind + p + "dw = uitofp i32 " + p + "w to float");
      out.push_back(ind + p + "q = fdiv float " + p + "f, " + p + "dw");
      out.push_back(ind + p + "d = select i1 " + p + "z, float 0.000000e+00, float " + p + "q");
      out.push_back(ind + p + "r = fadd float " + c + ", " + p + "d");
      return p + "r";
    };
    nc0 = adj_axis(c0, o0, 0, "x");
    nc1 = adj_axis(c1, o1, 1, "y");
  };

  auto emit_slice_rne = [&](const std::string &ind, const std::string &tex, std::string &c2, std::string &c3) -> bool {
    auto it = h_kind.find(tex);
    if (it == h_kind.end()) return false;
    if (it->second == 7u && c2 != "undef") {
      const std::string rn = "%__dc_gsr_" + std::to_string(++uid);
      out.push_back(ind + rn + " = call float @dx.op.unary.f32(i32 26, float " + c2 + ")");
      c2 = rn;
      need_rne = true;
      return true;
    }
    if (it->second == 9u && c3 != "undef") {
      const std::string rn = "%__dc_gsr_" + std::to_string(++uid);
      out.push_back(ind + rn + " = call float @dx.op.unary.f32(i32 26, float " + c3 + ")");
      c3 = rn;
      need_rne = true;
      return true;
    }
    return false;
  };

  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("@dx.op.textureGather.") != std::string::npos && std::regex_match(l, m, tg_re)) {
      const std::string o0 = trim(m[11].str()), o1 = trim(m[12].str());
      const bool need_po = !is_imm_gather_offset(o0) || !is_imm_gather_offset(o1);
      std::string nc0 = trim(m[7].str()), nc1 = trim(m[8].str());
      std::string nc2 = trim(m[9].str()), nc3 = trim(m[10].str());
      std::string no0 = o0, no1 = o1;
      bool mod = false;
      if (need_po) {
        emit_shift(m[1].str(), m[5].str(), nc0, nc1, o0, o1, nc0, nc1);
        no0 = "0";
        no1 = "0";
        mod = true;
      }
      if (emit_slice_rne(m[1].str(), m[5].str(), nc2, nc3)) mod = true;
      if (mod) {
        out.push_back(m[1].str() + m[2].str() + " = call %dx.types.ResRet." + m[3].str() + " @dx.op.textureGather." +
                      m[4].str() + "(i32 73, %dx.types.Handle " + m[5].str() + ", %dx.types.Handle " + m[6].str() +
                      ", float " + nc0 + ", float " + nc1 + ", float " + nc2 + ", float " + nc3 +
                      ", i32 " + no0 + ", i32 " + no1 + ", i32 " + trim(m[13].str()) + ")");
        count++;
        continue;
      }
    } else if (l.find("@dx.op.textureGatherCmp.") != std::string::npos && std::regex_match(l, m, tgc_re)) {
      const std::string o0 = trim(m[11].str()), o1 = trim(m[12].str());
      const bool need_po = !is_imm_gather_offset(o0) || !is_imm_gather_offset(o1);
      std::string nc0 = trim(m[7].str()), nc1 = trim(m[8].str());
      std::string nc2 = trim(m[9].str()), nc3 = trim(m[10].str());
      std::string no0 = o0, no1 = o1;
      bool mod = false;
      if (need_po) {
        emit_shift(m[1].str(), m[5].str(), nc0, nc1, o0, o1, nc0, nc1);
        no0 = "0";
        no1 = "0";
        mod = true;
      }
      if (emit_slice_rne(m[1].str(), m[5].str(), nc2, nc3)) mod = true;
      if (mod) {
        out.push_back(m[1].str() + m[2].str() + " = call %dx.types.ResRet." + m[3].str() + " @dx.op.textureGatherCmp." +
                      m[4].str() + "(i32 74, %dx.types.Handle " + m[5].str() + ", %dx.types.Handle " + m[6].str() +
                      ", float " + nc0 + ", float " + nc1 + ", float " + nc2 + ", float " + nc3 +
                      ", i32 " + no0 + ", i32 " + no1 + ", i32 " + trim(m[13].str()) + ", float " + trim(m[14].str()) + ")");
        count++;
        continue;
      }
    }
    out.push_back(l);
  }
  if (count) {
    if (need_dims) {
      ensure_type_line(out, "%dx.types.Dimensions = type", "%dx.types.Dimensions = type { i32, i32, i32, i32 }");
      ensure_decl_line(out, "declare %dx.types.Dimensions @dx.op.getDimensions(",
                       "declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32) " + ro_attr);
    }
    if (need_rne) {
      ensure_decl_line(out, "declare float @dx.op.unary.f32(",
                       "declare float @dx.op.unary.f32(i32, float) " + ro_attr);
    }
    lines.swap(out);
  }
  return count;
}

int rewrite_srv_load_mip_oob(std::vector<std::string> &lines, int &uid, bool has_ms) {
  if (has_ms) return 0;
  bool has_load = false;
  for (const auto &l : lines) {
    if (l.find("@dx.op.textureLoad.") != std::string::npos) { has_load = true; break; }
  }
  if (!has_load) return 0;
  const auto uav_info = find_texture_uav_handles(lines);
  static const std::regex sld_re(
      R"(^(\s*%[\w.]+\s*=\s*call\s+%dx\.types\.ResRet\.\w+\s+@dx\.op\.textureLoad\.\w+\(i32\s+66,\s*%dx\.types\.Handle\s+(%[\w.]+),\s*i32\s+)([^,]+)(,\s*i32\s+)([^,]+)(,\s*i32\s+)([^,]+)(,.*)$)");
  std::string ro_attr = find_decl_attr(lines, "@dx.op.getDimensions(", find_decl_attr(lines, "@dx.op.textureLoad.", "#0"));
  int count = 0;
  std::vector<std::string> out;
  out.reserve(lines.size() + 64);
  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("@dx.op.textureLoad.") != std::string::npos && std::regex_match(l, m, sld_re)) {
      const std::string h = m[2].str();
      const std::string mip = trim(m[3].str());
      const std::string c0 = trim(m[5].str());
      const std::string c1 = trim(m[7].str());
      if (!uav_info.handles.count(h) && c1 != "undef" && mip != "undef" && mip != "0") {
        size_t ws = 0;
        while (ws < l.size() && (l[ws] == ' ' || l[ws] == '\t')) ws++;
        const std::string ind = l.substr(0, ws);
        const std::string p = "%__mlo_" + std::to_string(++uid) + "_";
        out.push_back(ind + p + "dm = call %dx.types.Dimensions @dx.op.getDimensions(i32 72, %dx.types.Handle " + h + ", i32 0)");
        out.push_back(ind + p + "nm = extractvalue %dx.types.Dimensions " + p + "dm, 3");
        out.push_back(ind + p + "oob = icmp uge i32 " + mip + ", " + p + "nm");
        out.push_back(ind + p + "sm = select i1 " + p + "oob, i32 0, i32 " + mip);
        out.push_back(ind + p + "sx = select i1 " + p + "oob, i32 65535, i32 " + c0);
        out.push_back(m[1].str() + p + "sm" + m[4].str() + p + "sx" + m[6].str() + m[7].str() + m[8].str());
        count++;
        continue;
      }
    }
    out.push_back(l);
  }
  if (count) {
    ensure_type_line(out, "%dx.types.Dimensions = type", "%dx.types.Dimensions = type { i32, i32, i32, i32 }");
    ensure_decl_line(out, "declare %dx.types.Dimensions @dx.op.getDimensions(",
                     "declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32) " + ro_attr);
    lines.swap(out);
  }
  return count;
}

int rewrite_ms_sample_pos(std::vector<std::string> &lines, int &uid) {
  static const std::regex sp_re(
      R"(^(\s*)(%[\w.]+)\s*=\s*call\s+%dx\.types\.SamplePos\s+@dx\.op\.texture2DMSGetSamplePosition\(i32\s+75,\s*%dx\.types\.Handle\s+(%[\w.]+),\s*i32\s+([^)]+)\)(?:\s*;.*)?$)");
  std::string ro_attr = find_decl_attr(lines, "@dx.op.getDimensions(",
                                       find_decl_attr(lines, "@dx.op.texture2DMSGetSamplePosition(", "#1"));
  int count = 0;
  std::vector<std::string> out;
  out.reserve(lines.size() + 32);
  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("@dx.op.texture2DMSGetSamplePosition(") != std::string::npos && std::regex_match(l, m, sp_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string h = m[3].str();
      const std::string idx = trim(m[4].str());
      const std::string p = "%__dc_sp" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "dm = call %dx.types.Dimensions @dx.op.getDimensions(i32 72, %dx.types.Handle " + h + ", i32 0)");
      out.push_back(ind + p + "ns = extractvalue %dx.types.Dimensions " + p + "dm, 3");
      out.push_back(ind + p + "ok = icmp ult i32 " + idx + ", " + p + "ns");
      out.push_back(ind + p + "raw = call %dx.types.SamplePos @dx.op.texture2DMSGetSamplePosition(i32 75, %dx.types.Handle " +
                    h + ", i32 " + idx + ")");
      out.push_back(ind + p + "rx = extractvalue %dx.types.SamplePos " + p + "raw, 0");
      out.push_back(ind + p + "ry = extractvalue %dx.types.SamplePos " + p + "raw, 1");
      out.push_back(ind + p + "fx = select i1 " + p + "ok, float " + p + "rx, float 0.000000e+00");
      out.push_back(ind + p + "fy = select i1 " + p + "ok, float " + p + "ry, float 0.000000e+00");
      out.push_back(ind + p + "s0 = insertvalue %dx.types.SamplePos undef, float " + p + "fx, 0");
      out.push_back(ind + dst + " = insertvalue %dx.types.SamplePos " + p + "s0, float " + p + "fy, 1");
      count++;
      continue;
    }
    out.push_back(l);
  }
  if (count) {
    ensure_type_line(out, "%dx.types.Dimensions = type", "%dx.types.Dimensions = type { i32, i32, i32, i32 }");
    ensure_decl_line(out, "declare %dx.types.Dimensions @dx.op.getDimensions(",
                     "declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32) " + ro_attr);
    lines.swap(out);
  }
  return count;
}

int rewrite_struct_buf_32bit_ovf(std::vector<std::string> &lines, int &uid) {
  std::unordered_map<std::string, std::string> md;
  static const std::regex md_re(R"(^(!\d+)\s*=\s*!\{(.*)\}$)");
  for (const auto &l : lines) {
    std::smatch m;
    if (!l.empty() && l[0] == '!' && std::regex_match(l, m, md_re)) md[m[1].str()] = m[2].str();
  }
  std::unordered_map<int, uint32_t> srv_stride, uav_stride;
  auto parse_res_list = [&](const std::string &list_ref, std::unordered_map<int, uint32_t> &dst) {
    auto it = md.find(list_ref);
    if (it == md.end()) return;
    static const std::regex ref_re(R"(!\d+)");
    static const std::regex rid_re(R"(^\s*i32\s+(\d+)\s*,)");
    static const std::regex st_re(R"(^\s*i32\s+1\s*,\s*i32\s+(\d+)\s*$)");
    for (std::sregex_iterator ri(it->second.begin(), it->second.end(), ref_re), end; ri != end; ++ri) {
      auto eit = md.find(ri->str());
      if (eit == md.end()) continue;
      const std::string &eb = eit->second;
      if (eb.find(", i32 12,") == std::string::npos) continue;
      std::smatch rm;
      if (!std::regex_search(eb, rm, rid_re)) continue;
      size_t lp = eb.rfind('!');
      if (lp == std::string::npos) continue;
      std::string tail_ref = trim(eb.substr(lp));
      auto tit = md.find(tail_ref);
      if (tit == md.end()) continue;
      std::smatch stm;
      if (std::regex_match(tit->second, stm, st_re)) {
        uint32_t st = (uint32_t)std::strtoul(stm[1].str().c_str(), nullptr, 10);
        if (st > 1u) dst[std::stoi(rm[1].str())] = st;
      }
    }
  };
  for (const auto &l : lines) {
    if (l.rfind("!dx.resources = !{!", 0) == 0) {
      size_t a = l.find('{'), b = l.find('}', a);
      if (a != std::string::npos && b != std::string::npos) {
        std::string rref = trim(l.substr(a + 1, b - a - 1));
        auto rit = md.find(rref);
        if (rit != md.end()) {
          std::vector<std::string> parts;
          size_t p = 0;
          while (p <= rit->second.size()) {
            size_t c = rit->second.find(',', p);
            if (c == std::string::npos) c = rit->second.size();
            parts.push_back(trim(rit->second.substr(p, c - p)));
            if (c == rit->second.size()) break;
            p = c + 1;
          }
          if (parts.size() >= 1 && parts[0] != "null") parse_res_list(parts[0], srv_stride);
          if (parts.size() >= 2 && parts[1] != "null") parse_res_list(parts[1], uav_stride);
        }
      }
    }
  }
  std::unordered_map<std::string, uint32_t> h_stride;
  static const std::regex ch_re(
      R"(^\s*(%[\w.]+)\s*=\s*call\s+%dx\.types\.Handle\s+@dx\.op\.createHandle\(i32\s+57,\s*i8\s+(\d+),\s*i32\s+(\d+),)");
  static const std::regex ah_re(
      R"(^\s*(%[\w.]+)\s*=\s*call\s+%dx\.types\.Handle\s+@dx\.op\.annotateHandle\(i32\s+216,\s*%dx\.types\.Handle\s+[^,]+,\s*%dx\.types\.ResourceProperties\s*\{\s*i32\s+(\d+),\s*i32\s+(\d+)\s*\}\))");
  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("@dx.op.createHandle(") != std::string::npos && std::regex_search(l, m, ch_re)) {
      int cls = std::stoi(m[2].str()), rid = std::stoi(m[3].str());
      if (cls == 0 && srv_stride.count(rid)) h_stride[m[1].str()] = srv_stride[rid];
      else if (cls == 1 && uav_stride.count(rid)) h_stride[m[1].str()] = uav_stride[rid];
    } else if (l.find("@dx.op.annotateHandle(") != std::string::npos && std::regex_search(l, m, ah_re)) {
      uint32_t kind = (uint32_t)std::strtoul(m[2].str().c_str(), nullptr, 10);
      uint32_t st = (uint32_t)std::strtoul(m[3].str().c_str(), nullptr, 10);
      if ((kind & 0xffu) == 12u && st > 1u) h_stride[m[1].str()] = st;
    }
  }
  if (h_stride.empty()) return 0;

  static const std::regex bl_re(
      R"(^(\s*)(%[\w.]+\s*=\s*call\s+%dx\.types\.ResRet\.\w+\s+@dx\.op\.bufferLoad\.\w+\(i32\s+68,\s*%dx\.types\.Handle\s+(%[\w.]+),\s*i32\s+)([^,]+)(,\s*i32\s+.*)$)");
  static const std::regex rbl_re(
      R"(^(\s*)(%[\w.]+\s*=\s*call\s+%dx\.types\.ResRet\.\w+\s+@dx\.op\.rawBufferLoad\.\w+\(i32\s+139,\s*%dx\.types\.Handle\s+(%[\w.]+),\s*i32\s+)([^,]+)(,\s*i32\s+.*)$)");
  int count = 0;
  std::vector<std::string> out;
  out.reserve(lines.size() + 32);
  for (const auto &l : lines) {
    std::smatch m;
    bool matched = false;
    if (l.find("@dx.op.bufferLoad.") != std::string::npos && std::regex_match(l, m, bl_re)) matched = true;
    else if (l.find("@dx.op.rawBufferLoad.") != std::string::npos && std::regex_match(l, m, rbl_re)) matched = true;
    if (matched) {
      auto hit = h_stride.find(m[3].str());
      if (hit != h_stride.end()) {
        const std::string idx = trim(m[4].str());
        const uint32_t max_idx = 0xffffffffu / hit->second;
        bool safe_lit = false;
        if (!idx.empty() && std::isdigit((unsigned char)idx[0])) {
          char *end = nullptr;
          unsigned long long v = std::strtoull(idx.c_str(), &end, 10);
          if (end && *end == '\0' && v < (unsigned long long)max_idx) safe_lit = true;
        }
        if (!safe_lit && idx != "undef") {
          const std::string ind = m[1].str();
          const std::string p = "%__dc_sb" + std::to_string(++uid) + "_";
          const std::string mx = std::to_string(max_idx);
          out.push_back(ind + p + "c = icmp uge i32 " + idx + ", " + mx);
          out.push_back(ind + p + "i = select i1 " + p + "c, i32 " + mx + ", i32 " + idx);
          out.push_back(ind + m[2].str() + p + "i" + m[5].str());
          count++;
          continue;
        }
      }
    }
    out.push_back(l);
  }
  if (count) lines.swap(out);
  return count;
}

int rewrite_unary_bits_i16(std::vector<std::string> &lines, int &uid) {
  static const std::regex ub_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+i32\s+@dx\.op\.unaryBits\.i16\(i32\s+(31|32|33|34),\s*i16\s+([^)]+)\)(?:\s*;.*)?$)");
  std::string attr = find_decl_attr(lines, "@dx.op.unaryBits.", "#0");
  int count = 0;
  std::vector<std::string> out;
  out.reserve(lines.size() + 32);
  for (const auto &l : lines) {
    if (l.rfind("declare ", 0) == 0 && l.find("@dx.op.unaryBits.i16(") != std::string::npos) continue;
    std::smatch m;
    if (l.find("@dx.op.unaryBits.i16(") != std::string::npos && std::regex_match(l, m, ub_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const int op = std::atoi(m[3].str().c_str());
      const std::string val = trim(m[4].str());
      const std::string p = "%__dc_ub16_" + std::to_string(++uid) + "_";
      if (op == 31 || op == 32) {
        out.push_back(ind + p + "w = zext i16 " + val + " to i32");
        out.push_back(ind + dst + " = call i32 @dx.op.unaryBits.i32(i32 " + std::to_string(op) + ", i32 " + p + "w)");
      } else {
        out.push_back(ind + p + "w = " + std::string(op == 34 ? "sext" : "zext") + " i16 " + val + " to i32");
        out.push_back(ind + p + "r = call i32 @dx.op.unaryBits.i32(i32 " + std::to_string(op) + ", i32 " + p + "w)");
        out.push_back(ind + p + "s = sub i32 " + p + "r, 16");
        out.push_back(ind + p + "z = icmp eq i32 " + p + "r, -1");
        out.push_back(ind + dst + " = select i1 " + p + "z, i32 -1, i32 " + p + "s");
      }
      count++;
      continue;
    }
    out.push_back(l);
  }
  if (count) {
    ensure_decl_line(out, "declare i32 @dx.op.unaryBits.i32(",
                     "declare i32 @dx.op.unaryBits.i32(i32, i32) " + attr);
    lines.swap(out);
  }
  return count;
}

int rewrite_cmp_denorm_flush(std::vector<std::string> &lines, int &uid) {
  static const std::regex sc_re(
      R"(^(\s*)(%[\w.$-]+\s*=\s*call\s+%dx\.types\.ResRet\.\w+\s+@dx\.op\.sampleCmp\.\w+\(i32\s+64,\s*%dx\.types\.Handle\s+[^,]+,\s*%dx\.types\.Handle\s+[^,]+,\s*float\s+[^,]+,\s*float\s+[^,]+,\s*float\s+[^,]+,\s*float\s+[^,]+,\s*i32\s+[^,]+,\s*i32\s+[^,]+,\s*i32\s+[^,]+,\s*float\s+)([^,]+)(,\s*float\s+[^)]+\).*)$)");
  static const std::regex sclz_re(
      R"(^(\s*)(%[\w.$-]+\s*=\s*call\s+%dx\.types\.ResRet\.\w+\s+@dx\.op\.sampleCmpLevelZero\.\w+\(i32\s+65,\s*%dx\.types\.Handle\s+[^,]+,\s*%dx\.types\.Handle\s+[^,]+,\s*float\s+[^,]+,\s*float\s+[^,]+,\s*float\s+[^,]+,\s*float\s+[^,]+,\s*i32\s+[^,]+,\s*i32\s+[^,]+,\s*i32\s+[^,]+,\s*float\s+)([^)]+)(\).*)$)");
  static const std::regex tgc_re(
      R"(^(\s*)(%[\w.$-]+\s*=\s*call\s+%dx\.types\.ResRet\.\w+\s+@dx\.op\.textureGatherCmp\.\w+\(i32\s+74,\s*%dx\.types\.Handle\s+[^,]+,\s*%dx\.types\.Handle\s+[^,]+,\s*float\s+[^,]+,\s*float\s+[^,]+,\s*float\s+[^,]+,\s*float\s+[^,]+,\s*i32\s+[^,]+,\s*i32\s+[^,]+,\s*i32\s+[^,]+,\s*float\s+)([^)]+)(\).*)$)");
  int count = 0;
  std::vector<std::string> out;
  out.reserve(lines.size() + 32);
  for (const auto &l : lines) {
    std::smatch m;
    bool matched = false;
    if (l.find("@dx.op.sampleCmp.") != std::string::npos && std::regex_match(l, m, sc_re)) matched = true;
    else if (l.find("@dx.op.sampleCmpLevelZero.") != std::string::npos && std::regex_match(l, m, sclz_re)) matched = true;
    else if (l.find("@dx.op.textureGatherCmp.") != std::string::npos && std::regex_match(l, m, tgc_re)) matched = true;
    if (matched) {
      const std::string ref = trim(m[3].str());
      if (ref != "undef") {
        const std::string ind = m[1].str();
        const std::string p = "%__dc_df" + std::to_string(++uid) + "_";
        out.push_back(ind + p + "b = bitcast float " + ref + " to i32");
        out.push_back(ind + p + "a = and i32 " + p + "b, 2147483647");
        out.push_back(ind + p + "d = icmp ult i32 " + p + "a, 8388608");
        out.push_back(ind + p + "f = select i1 " + p + "d, float 0.000000e+00, float " + ref);
        out.push_back(ind + m[2].str() + p + "f" + m[4].str());
        count++;
        continue;
      }
    }
    out.push_back(l);
  }
  if (count) lines.swap(out);
  return count;
}

int rewrite_fcmp_and_conv_chains(std::vector<std::string> &lines, int &uid) {
  static const std::regex fc_re(R"(^(\s*%[\w.$-]+\s*=\s*fcmp\s+)(?:(?:fast|nnan|ninf|nsz|arcp)\s+)+(.+)$)");
  static const std::regex i2f_re(R"(^\s*(%[\w.$-]+)\s*=\s*(sitofp|uitofp)\s+i32\s+([^\s,;]+)\s+to\s+float(?:\s*;.*)?$)");
  static const std::regex f2i_re(R"(^(\s*)(%[\w.$-]+)\s*=\s*(fptoui|fptosi)\s+float\s+(%[\w.$-]+)\s+to\s+i32(.*)$)");

  struct IntToF {
    bool is_signed;
    std::string src;
  };
  std::unordered_map<std::string, IntToF> from_int_f32;
  for (const auto &l : lines) {
    std::smatch m;
    if ((l.find(" sitofp ") != std::string::npos || l.find(" uitofp ") != std::string::npos) &&
        std::regex_match(l, m, i2f_re)) {
      from_int_f32[m[1].str()] = {m[2].str() == "sitofp", trim(m[3].str())};
    }
  }

  int count = 0;
  std::vector<std::string> out;
  out.reserve(lines.size() + 64);
  for (const auto &l : lines) {
    std::smatch m;
    if (l.find(" = fcmp ") != std::string::npos && std::regex_match(l, m, fc_re)) {
      out.push_back(m[1].str() + m[2].str());
      count++;
      continue;
    }
    if (!from_int_f32.empty() && (l.find(" fptoui ") != std::string::npos || l.find(" fptosi ") != std::string::npos) &&
        std::regex_match(l, m, f2i_re)) {
      auto it = from_int_f32.find(m[4].str());
      if (it != from_int_f32.end()) {
        const bool to_u = (m[3].str() == "fptoui");
        const bool from_s = it->second.is_signed;
        if (to_u == from_s) {
          const std::string ind = m[1].str();
          const std::string dst = m[2].str();
          const std::string fval = m[4].str();
          const std::string isrc = it->second.src;
          const std::string p = "%__dc_cc" + std::to_string(++uid) + "_";
          out.push_back(ind + p + "b = bitcast float " + fval + " to i32");
          out.push_back(ind + p + "ab = and i32 " + p + "b, 2147483647");
          out.push_back(ind + p + "e = lshr i32 " + p + "ab, 23");
          out.push_back(ind + p + "m0 = and i32 " + p + "ab, 8388607");
          out.push_back(ind + p + "m = or i32 " + p + "m0, 8388608");
          out.push_back(ind + p + "ge = icmp uge i32 " + p + "e, 150");
          out.push_back(ind + p + "sl0 = sub i32 " + p + "e, 150");
          out.push_back(ind + p + "sr0 = sub i32 150, " + p + "e");
          out.push_back(ind + p + "slm = and i32 " + p + "sl0, 31");
          out.push_back(ind + p + "srm = and i32 " + p + "sr0, 31");
          out.push_back(ind + p + "sl = select i1 " + p + "ge, i32 " + p + "slm, i32 0");
          out.push_back(ind + p + "sr = select i1 " + p + "ge, i32 0, i32 " + p + "srm");
          out.push_back(ind + p + "vl = shl i32 " + p + "m, " + p + "sl");
          out.push_back(ind + p + "vr = lshr i32 " + p + "m, " + p + "sr");
          out.push_back(ind + p + "mag = select i1 " + p + "ge, i32 " + p + "vl, i32 " + p + "vr");
          if (to_u) {
            out.push_back(ind + p + "ok = icmp sgt i32 " + isrc + ", 0");
            out.push_back(ind + dst + " = select i1 " + p + "ok, i32 " + p + "mag, i32 0");
          } else {
            out.push_back(ind + p + "z = icmp eq i32 " + isrc + ", 0");
            out.push_back(ind + p + "v0 = select i1 " + p + "z, i32 0, i32 " + p + "mag");
            out.push_back(ind + p + "ov = icmp uge i32 " + p + "e, 158");
            out.push_back(ind + dst + " = select i1 " + p + "ov, i32 2147483647, i32 " + p + "v0");
          }
          count++;
          continue;
        }
      }
    }
    out.push_back(l);
  }
  if (count) lines.swap(out);
  return count;
}

int rewrite_frac_inf_nan(std::vector<std::string> &lines, int &uid) {
  static const std::regex frc32_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+((?:fast\s+|nnan\s+|ninf\s+|nsz\s+|arcp\s+)*)float\s+@dx\.op\.unary\.f32\(i32\s+22,\s*float\s+([^)]+)\)(.*)$)");
  static const std::regex frc16_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+((?:fast\s+|nnan\s+|ninf\s+|nsz\s+|arcp\s+)*)half\s+@dx\.op\.unary\.f16\(i32\s+22,\s*half\s+([^)]+)\)(.*)$)");
  int count = 0;
  std::vector<std::string> out;
  out.reserve(lines.size() + 32);
  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("@dx.op.unary.f32(i32 22,") != std::string::npos && std::regex_match(l, m, frc32_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string x = trim(m[4].str());
      const std::string p = "%__dc_fr" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "b = bitcast float " + x + " to i32");
      out.push_back(ind + p + "a = and i32 " + p + "b, 2147483647");
      out.push_back(ind + p + "bad = icmp uge i32 " + p + "a, 2139095040");
      out.push_back(ind + p + "d = icmp ult i32 " + p + "a, 8388608");
      out.push_back(ind + p + "r = call float @dx.op.unary.f32(i32 22, float " + x + ")");
      out.push_back(ind + p + "rb = bitcast float " + p + "r to i32");
      out.push_back(ind + p + "nz = icmp eq i32 " + p + "rb, -2147483648");
      out.push_back(ind + p + "z = or i1 " + p + "d, " + p + "nz");
      out.push_back(ind + p + "v0 = select i1 " + p + "z, i32 0, i32 " + p + "rb");
      out.push_back(ind + p + "v1 = select i1 " + p + "bad, i32 2143289344, i32 " + p + "v0");
      out.push_back(ind + dst + " = bitcast i32 " + p + "v1 to float");
      count++;
      continue;
    }
    if (l.find("@dx.op.unary.f16(i32 22,") != std::string::npos && std::regex_match(l, m, frc16_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string x = trim(m[4].str());
      const std::string p = "%__dc_fh" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "b = bitcast half " + x + " to i16");
      out.push_back(ind + p + "a = and i16 " + p + "b, 32767");
      out.push_back(ind + p + "bad = icmp uge i16 " + p + "a, 31744");
      out.push_back(ind + p + "r = call half @dx.op.unary.f16(i32 22, half " + x + ")");
      out.push_back(ind + p + "rb = bitcast half " + p + "r to i16");
      out.push_back(ind + p + "nz = icmp eq i16 " + p + "rb, -32768");
      out.push_back(ind + p + "v0 = select i1 " + p + "nz, i16 0, i16 " + p + "rb");
      out.push_back(ind + p + "v1 = select i1 " + p + "bad, i16 32256, i16 " + p + "v0");
      out.push_back(ind + dst + " = bitcast i16 " + p + "v1 to half");
      count++;
      continue;
    }
    out.push_back(l);
  }
  if (count) lines.swap(out);
  return count;
}

int rewrite_sin_denorm_flush(std::vector<std::string> &lines, int &uid) {
  static const std::regex st32_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+((?:fast\s+|nnan\s+|ninf\s+|nsz\s+|arcp\s+)*)float\s+@dx\.op\.unary\.f32\(i32\s+(12|13|14),\s*float\s+([^)]+)\)(.*)$)");
  static const std::regex trig16_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+((?:fast\s+|nnan\s+|ninf\s+|nsz\s+|arcp\s+)*)half\s+@dx\.op\.unary\.f16\(i32\s+(12|13|14),\s*half\s+([^)]+)\)(.*)$)");
  std::string attr = find_decl_attr(lines, "@dx.op.unary.", "#0");
  int count = 0;
  bool need_u32 = false;
  std::vector<std::string> out;
  out.reserve(lines.size() + 64);
  for (const auto &l : lines) {
    std::smatch m;
    if ((l.find("@dx.op.unary.f32(i32 12,") != std::string::npos ||
         l.find("@dx.op.unary.f32(i32 13,") != std::string::npos ||
         l.find("@dx.op.unary.f32(i32 14,") != std::string::npos) &&
        std::regex_match(l, m, st32_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string op = m[4].str();
      const std::string x = trim(m[5].str());
      const std::string tail = m[6].str();
      const std::string p = "%__dc_sn" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "b = bitcast float " + x + " to i32");
      out.push_back(ind + p + "a = and i32 " + p + "b, 2147483647");
      out.push_back(ind + p + "d = icmp ult i32 " + p + "a, 8388608");
      out.push_back(ind + p + "bad = icmp uge i32 " + p + "a, 2139095040");
      out.push_back(ind + p + "r = call float @dx.op.unary.f32(i32 " + op + ", float " + x + ")" + tail);
      out.push_back(ind + p + "rb = bitcast float " + p + "r to i32");
      if (op == "12") {
        out.push_back(ind + p + "v0 = select i1 " + p + "d, i32 1065353216, i32 " + p + "rb");
      } else {
        out.push_back(ind + p + "s = and i32 " + p + "b, -2147483648");
        out.push_back(ind + p + "v0 = select i1 " + p + "d, i32 " + p + "s, i32 " + p + "rb");
      }
      out.push_back(ind + p + "v1 = select i1 " + p + "bad, i32 2143289344, i32 " + p + "v0");
      out.push_back(ind + dst + " = bitcast i32 " + p + "v1 to float");
      count++;
      continue;
    }
    if ((l.find("@dx.op.unary.f16(i32 12,") != std::string::npos ||
         l.find("@dx.op.unary.f16(i32 13,") != std::string::npos ||
         l.find("@dx.op.unary.f16(i32 14,") != std::string::npos) &&
        std::regex_match(l, m, trig16_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string op = m[4].str();
      const std::string x = trim(m[5].str());
      const std::string p = "%__dc_th" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "b = bitcast half " + x + " to i16");
      out.push_back(ind + p + "a = and i16 " + p + "b, 32767");
      out.push_back(ind + p + "z = icmp eq i16 " + p + "a, 0");
      out.push_back(ind + p + "bad = icmp uge i16 " + p + "a, 31744");
      out.push_back(ind + p + "f = fpext half " + x + " to float");
      out.push_back(ind + p + "r = call float @dx.op.unary.f32(i32 " + op + ", float " + p + "f)");
      out.push_back(ind + p + "h = fptrunc float " + p + "r to half");
      out.push_back(ind + p + "hb = bitcast half " + p + "h to i16");
      if (op == "12") {
        out.push_back(ind + p + "v0 = select i1 " + p + "z, i16 15360, i16 " + p + "hb");
      } else {
        out.push_back(ind + p + "s = and i16 " + p + "b, -32768");
        out.push_back(ind + p + "v0 = select i1 " + p + "z, i16 " + p + "s, i16 " + p + "hb");
      }
      out.push_back(ind + p + "v1 = select i1 " + p + "bad, i16 32256, i16 " + p + "v0");
      out.push_back(ind + dst + " = bitcast i16 " + p + "v1 to half");
      need_u32 = true;
      count++;
      continue;
    }
    out.push_back(l);
  }
  if (count) {
    if (need_u32)
      ensure_decl_line(out, "declare float @dx.op.unary.f32(",
                       "declare float @dx.op.unary.f32(i32, float) " + attr);
    lines.swap(out);
  }
  return count;
}

int rewrite_ps_discard_uav(std::vector<std::string> &lines) {
  bool is_ps = false, has_uav = false, has_deriv = false;
  for (const auto &l : lines) {
    if (l.find("!\"ps\", i32 ") != std::string::npos) is_ps = true;
    if (l.find("@dx.op.atomicBinOp.") != std::string::npos ||
        l.find("@dx.op.atomicCompareExchange.") != std::string::npos ||
        l.find("@dx.op.bufferStore.") != std::string::npos ||
        l.find("@dx.op.rawBufferStore.") != std::string::npos ||
        l.find("@dx.op.textureStore.") != std::string::npos) has_uav = true;
    if (l.find("@dx.op.sample.") != std::string::npos ||
        l.find("@dx.op.sampleBias.") != std::string::npos ||
        l.find("@dx.op.sampleCmp.") != std::string::npos ||
        l.find("@dx.op.calculateLOD") != std::string::npos ||
        l.find("@dx.op.unary.f32(i32 83,") != std::string::npos ||
        l.find("@dx.op.unary.f32(i32 84,") != std::string::npos ||
        l.find("@dx.op.unary.f32(i32 85,") != std::string::npos ||
        l.find("@dx.op.unary.f32(i32 86,") != std::string::npos) has_deriv = true;
  }
  if (!is_ps || !has_uav || has_deriv) return 0;
  for (const auto &l : lines) {
    if (l.find(" = phi ") != std::string::npos) return 0;
  }
  static const std::regex disc_t_re(R"(^(\s*)call\s+void\s+@dx\.op\.discard\(i32\s+82,\s*i1\s+true\)(?:\s*;.*)?$)");
  static const std::regex br_re(R"(^(\s*)br\s+label\s+%[\w.$-]+(?:\s*;.*)?$)");
  int count = 0;
  for (size_t i = 0; i + 1 < lines.size(); i++) {
    std::smatch m1, m2;
    if (lines[i].find("@dx.op.discard(") != std::string::npos &&
        std::regex_match(lines[i], m1, disc_t_re) &&
        std::regex_match(lines[i + 1], m2, br_re)) {
      lines[i + 1] = m2[1].str() + "ret void";
      count++;
    }
  }
  return count;
}

int rewrite_i64_bit_ops(std::vector<std::string> &lines, int &uid) {
  static const std::regex ub64_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+i32\s+@dx\.op\.unaryBits\.i64\(i32\s+(31|32|33|34),\s*i64\s+([^)]+)\)(?:\s*;.*)?$)");
  static const std::regex rev64_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+i64\s+@dx\.op\.unary\.i64\(i32\s+30,\s*i64\s+([^)]+)\)(?:\s*;.*)?$)");
  std::string ub_attr = find_decl_attr(lines, "@dx.op.unaryBits.", find_decl_attr(lines, "@dx.op.unary.", "#0"));
  std::string un_attr = find_decl_attr(lines, "@dx.op.unary.", ub_attr);
  int count = 0;
  bool need_ub32 = false, need_un32 = false;
  bool other_un64 = false;
  std::vector<std::string> out;
  out.reserve(lines.size() + 64);
  for (const auto &l : lines) {
    if (l.rfind("declare ", 0) == 0 && l.find("@dx.op.unaryBits.i64(") != std::string::npos) continue;
    std::smatch m;
    if (l.find("@dx.op.unaryBits.i64(") != std::string::npos && std::regex_match(l, m, ub64_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const int op = std::atoi(m[3].str().c_str());
      const std::string val = trim(m[4].str());
      const std::string p = "%__dc_ub64_" + std::to_string(++uid) + "_";
      std::string src = val;
      if (op == 34) {
        out.push_back(ind + p + "neg = icmp slt i64 " + val + ", 0");
        out.push_back(ind + p + "inv = xor i64 " + val + ", -1");
        out.push_back(ind + p + "ux = select i1 " + p + "neg, i64 " + p + "inv, i64 " + val);
        src = p + "ux";
      }
      out.push_back(ind + p + "lo = trunc i64 " + src + " to i32");
      out.push_back(ind + p + "sh = lshr i64 " + src + ", 32");
      out.push_back(ind + p + "hi = trunc i64 " + p + "sh to i32");
      if (op == 31) {
        out.push_back(ind + p + "clo = call i32 @dx.op.unaryBits.i32(i32 31, i32 " + p + "lo)");
        out.push_back(ind + p + "chi = call i32 @dx.op.unaryBits.i32(i32 31, i32 " + p + "hi)");
        out.push_back(ind + dst + " = add i32 " + p + "clo, " + p + "chi");
      } else if (op == 32) {
        out.push_back(ind + p + "flo = call i32 @dx.op.unaryBits.i32(i32 32, i32 " + p + "lo)");
        out.push_back(ind + p + "fhi = call i32 @dx.op.unaryBits.i32(i32 32, i32 " + p + "hi)");
        out.push_back(ind + p + "h32 = add i32 " + p + "fhi, 32");
        out.push_back(ind + p + "hz = icmp eq i32 " + p + "fhi, -1");
        out.push_back(ind + p + "hr = select i1 " + p + "hz, i32 -1, i32 " + p + "h32");
        out.push_back(ind + p + "lz = icmp eq i32 " + p + "flo, -1");
        out.push_back(ind + dst + " = select i1 " + p + "lz, i32 " + p + "hr, i32 " + p + "flo");
      } else {
        out.push_back(ind + p + "fhi = call i32 @dx.op.unaryBits.i32(i32 33, i32 " + p + "hi)");
        out.push_back(ind + p + "flo = call i32 @dx.op.unaryBits.i32(i32 33, i32 " + p + "lo)");
        out.push_back(ind + p + "l32 = add i32 " + p + "flo, 32");
        out.push_back(ind + p + "lz = icmp eq i32 " + p + "flo, -1");
        out.push_back(ind + p + "lr = select i1 " + p + "lz, i32 -1, i32 " + p + "l32");
        out.push_back(ind + p + "hz = icmp eq i32 " + p + "fhi, -1");
        out.push_back(ind + dst + " = select i1 " + p + "hz, i32 " + p + "lr, i32 " + p + "fhi");
      }
      need_ub32 = true;
      count++;
      continue;
    }
    if (l.find("@dx.op.unary.i64(i32 30,") != std::string::npos && std::regex_match(l, m, rev64_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string val = trim(m[3].str());
      const std::string p = "%__dc_rv64_" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "lo = trunc i64 " + val + " to i32");
      out.push_back(ind + p + "sh = lshr i64 " + val + ", 32");
      out.push_back(ind + p + "hi = trunc i64 " + p + "sh to i32");
      out.push_back(ind + p + "rlo = call i32 @dx.op.unary.i32(i32 30, i32 " + p + "lo)");
      out.push_back(ind + p + "rhi = call i32 @dx.op.unary.i32(i32 30, i32 " + p + "hi)");
      out.push_back(ind + p + "zhi = zext i32 " + p + "rhi to i64");
      out.push_back(ind + p + "zlo = zext i32 " + p + "rlo to i64");
      out.push_back(ind + p + "slo = shl i64 " + p + "zlo, 32");
      out.push_back(ind + dst + " = or i64 " + p + "slo, " + p + "zhi");
      need_un32 = true;
      count++;
      continue;
    }
    if (l.rfind("declare ", 0) != 0 && l.find("@dx.op.unary.i64(") != std::string::npos) other_un64 = true;
    out.push_back(l);
  }
  if (count) {
    if (!other_un64) {
      out.erase(std::remove_if(out.begin(), out.end(), [](const std::string &l) {
        return l.rfind("declare ", 0) == 0 && l.find("@dx.op.unary.i64(") != std::string::npos;
      }), out.end());
    }
    if (need_ub32)
      ensure_decl_line(out, "declare i32 @dx.op.unaryBits.i32(",
                       "declare i32 @dx.op.unaryBits.i32(i32, i32) " + ub_attr);
    if (need_un32)
      ensure_decl_line(out, "declare i32 @dx.op.unary.i32(",
                       "declare i32 @dx.op.unary.i32(i32, i32) " + un_attr);
    lines.swap(out);
  }
  return count;
}

int rewrite_gs_undef_topo(std::vector<std::string> &lines) {
  bool is_gs = false;
  for (const auto &l : lines) {
    if (l.find("!\"gs\", i32 ") != std::string::npos) { is_gs = true; break; }
  }
  if (!is_gs) return 0;

  std::unordered_map<std::string, size_t> md_idx;
  for (size_t i = 0; i < lines.size(); i++) {
    const std::string &l = lines[i];
    if (l.size() > 1 && l[0] == '!' && std::isdigit((unsigned char)l[1])) {
      size_t sp = l.find(' ');
      if (sp != std::string::npos) md_idx[l.substr(0, sp)] = i;
    }
  }

  static const std::regex gs_tag_re(R"(\bi32\s+1,\s*(!\d+))");
  static const std::regex gs_state_re(
      R"(^(!\d+\s*=\s*!\{i32\s+\d+,\s*i32\s+)(\d+)(,\s*i32\s+)(\d+)(,\s*i32\s+)0(,\s*i32\s+\d+\})\s*$)");
  int count = 0;
  for (const auto &l : lines) {
    if (l.find("i32 1, !") == std::string::npos) continue;
    for (std::sregex_iterator it(l.begin(), l.end(), gs_tag_re), end; it != end; ++it) {
      auto mit = md_idx.find((*it)[1].str());
      if (mit == md_idx.end()) continue;
      std::smatch sm;
      std::string &target = lines[mit->second];
      if (std::regex_match(target, sm, gs_state_re)) {
        int mv = std::atoi(sm[2].str().c_str());
        int mask = std::atoi(sm[4].str().c_str());
        if (mv < 1) mv = 1;
        if (mask == 0) mask = 1;
        target = sm[1].str() + std::to_string(mv) + sm[3].str() + std::to_string(mask) + sm[5].str() + "1" + sm[6].str();
        count++;
      }
    }
  }
  return count;
}

}

int rewrite_dxil_conformance(std::string &ir) {
  const bool maybe_il = ir.find("define internal void @") != std::string::npos;
  int pre_total = 0;
  if (maybe_il) pre_total += rewrite_dxil_inline_calls(ir);
  const bool maybe_fc_cc = ir.find(" = fcmp ") != std::string::npos ||
                           ir.find(" sitofp ") != std::string::npos ||
                           ir.find(" uitofp ") != std::string::npos;
  const bool maybe_frc = ir.find("@dx.op.unary.f32(i32 22,") != std::string::npos ||
                         ir.find("@dx.op.unary.f16(i32 22,") != std::string::npos;
  const bool maybe_sin = ir.find("@dx.op.unary.f32(i32 12,") != std::string::npos ||
                         ir.find("@dx.op.unary.f32(i32 13,") != std::string::npos ||
                         ir.find("@dx.op.unary.f32(i32 14,") != std::string::npos ||
                         ir.find("@dx.op.unary.f16(i32 12,") != std::string::npos ||
                         ir.find("@dx.op.unary.f16(i32 13,") != std::string::npos ||
                         ir.find("@dx.op.unary.f16(i32 14,") != std::string::npos;
  const bool maybe_duav = ir.find("@dx.op.discard(") != std::string::npos;
  const bool maybe_i64b = ir.find("@dx.op.unaryBits.i64(") != std::string::npos ||
                          ir.find("@dx.op.unary.i64(i32 30,") != std::string::npos;
  const bool maybe_gs = ir.find("!\"gs\", i32 ") != std::string::npos;
  const bool maybe_urem = ir.find(" urem i32 ") != std::string::npos;
  const bool maybe_math = ir.find("@dx.op.unary.f32(i32 20,") != std::string::npos ||
                          ir.find("@dx.op.legacyF32ToF16") != std::string::npos;
  const bool maybe_ub16 = ir.find("@dx.op.unaryBits.i16(") != std::string::npos;
  const bool maybe_cmpdf = ir.find("@dx.op.sampleCmp.") != std::string::npos ||
                           ir.find("@dx.op.sampleCmpLevelZero.") != std::string::npos ||
                           ir.find("@dx.op.textureGatherCmp.") != std::string::npos;
  const bool maybe_oob = ir.find("@dx.op.textureStore.") != std::string::npos ||
                         ir.find("@dx.op.textureLoad.") != std::string::npos ||
                         ir.find("@dx.op.atomicBinOp.i32(") != std::string::npos ||
                         ir.find("@dx.op.atomicCompareExchange.i32(") != std::string::npos;
  const bool maybe_sbo = ir.find("@dx.op.bufferLoad.") != std::string::npos ||
                         ir.find("@dx.op.rawBufferLoad.") != std::string::npos;
  const bool maybe_rbs = ir.find("@dx.op.rawBufferStore.i16(") != std::string::npos ||
                         ir.find("@dx.op.rawBufferStore.f16(") != std::string::npos ||
                         ir.find("@dx.op.rawBufferStore.i64(") != std::string::npos;
  const bool maybe_sb = ir.find("@dx.op.sampleBias.f32(") != std::string::npos;
  const bool maybe_lod = ir.find("@dx.op.calculateLOD") != std::string::npos || maybe_sb;
  const bool maybe_dc = ir.find("@dx.op.unary.f32(i32 83,") != std::string::npos ||
                        ir.find("@dx.op.unary.f32(i32 84,") != std::string::npos ||
                        ir.find("@dx.op.unary.f16(i32 83,") != std::string::npos ||
                        ir.find("@dx.op.unary.f16(i32 84,") != std::string::npos;
  const bool maybe_tg = ir.find("@dx.op.textureGather.") != std::string::npos ||
                        ir.find("@dx.op.textureGatherCmp.") != std::string::npos;
  const bool maybe_sp = ir.find("@dx.op.texture2DMSGetSamplePosition(") != std::string::npos;
  const bool maybe_a64b = ir.find("@dx.op.atomicBinOp.i64(") != std::string::npos ||
                          (ir.find("atomicrmw ") != std::string::npos && ir.find("i64 addrspace(3)*") != std::string::npos);
  const bool maybe_w64 = ir.find("@dx.op.waveActiveOp.i64(") != std::string::npos ||
                         ir.find("@dx.op.waveActiveBit.i64(") != std::string::npos ||
                         ir.find("@dx.op.wavePrefixOp.i64(") != std::string::npos ||
                         ir.find("@dx.op.waveMultiPrefixOp.i64(") != std::string::npos ||
                         ir.find("@dx.op.quadOp.i64(") != std::string::npos ||
                         ir.find("@dx.op.quadReadLaneAt.i64(") != std::string::npos ||
                         ir.find("@dx.op.waveReadLaneAt.i64(") != std::string::npos ||
                         ir.find("@dx.op.waveReadLaneFirst.i64(") != std::string::npos ||
                         ir.find("@dx.op.waveActiveAllEqual.i64(") != std::string::npos ||
                         ir.find("@dx.op.waveMatch.i64(") != std::string::npos ||
                         ir.find("@dx.op.waveMatch.f16(") != std::string::npos ||
                         ir.find("@dx.op.waveMatch.f32(") != std::string::npos ||
                         ir.find("@dx.op.waveActiveOp.f16(") != std::string::npos ||
                         ir.find("@dx.op.waveActiveOp.f32(") != std::string::npos ||
                         ir.find("@dx.op.quadReadLaneAt.i1(") != std::string::npos ||
                         ir.find("@dx.op.waveActiveBit.i16(") != std::string::npos ||
                         ir.find(", i32 11, !") != std::string::npos;
  const bool has_ms_tex = ir.find("Texture2DMS") != std::string::npos;
  if (!maybe_fc_cc && !maybe_frc && !maybe_sin && !maybe_duav && !maybe_i64b && !maybe_gs && !maybe_urem && !maybe_math && !maybe_ub16 && !maybe_cmpdf && !maybe_oob && !maybe_sbo && !maybe_rbs && !maybe_sb && !maybe_lod && !maybe_dc && !maybe_tg && !maybe_sp && !maybe_a64b && !maybe_w64) return pre_total;

  auto lines = split_lines(ir);
  int uid = 0;
  int total = 0;
  if (maybe_fc_cc) total += rewrite_fcmp_and_conv_chains(lines, uid);
  if (maybe_frc) total += rewrite_frac_inf_nan(lines, uid);
  if (maybe_sin) total += rewrite_sin_denorm_flush(lines, uid);
  if (maybe_duav) total += rewrite_ps_discard_uav(lines);
  if (maybe_i64b) total += rewrite_i64_bit_ops(lines, uid);
  if (maybe_gs) total += rewrite_gs_undef_topo(lines);
  if (maybe_urem) total += rewrite_urem_by_zero(lines, uid);
  if (maybe_math) total += rewrite_tanh_and_f32tof16(lines, uid);
  if (maybe_ub16) total += rewrite_unary_bits_i16(lines, uid);
  if (maybe_cmpdf) total += rewrite_cmp_denorm_flush(lines, uid);
  if (maybe_oob) {
    total += rewrite_tex_uav_oob_coords(lines, uid);
    total += rewrite_srv_load_mip_oob(lines, uid, has_ms_tex);
  }
  if (maybe_sbo) total += rewrite_struct_buf_32bit_ovf(lines, uid);
  if (maybe_rbs) total += rewrite_raw_buffer_store_bounds(lines, uid);
  if (maybe_sb) total += rewrite_cs_sample_bias(lines, uid);
  if (maybe_lod) total += rewrite_cs_calculate_lod(lines, uid);
  if (maybe_dc) total += rewrite_cs_deriv_coarse(lines, uid);
  if (maybe_tg) total += rewrite_gather_po(lines, uid);
  if (maybe_sp) total += rewrite_ms_sample_pos(lines, uid);
  if (total > 0) ir = join_lines(lines);
  if (maybe_sbo) total += rewrite_dxil_raw_load_split(ir);
  if (maybe_a64b) total += rewrite_dxil_atomic64_buf(ir);
  if (maybe_w64) total += rewrite_dxil_wave64(ir);
  return pre_total + total;
}

}
