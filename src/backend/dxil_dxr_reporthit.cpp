#include "dxil_dxr_reporthit.hpp"

#include <cctype>
#include <cstring>
#include <map>
#include <regex>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);

namespace {

std::string strip_c(const std::string &line) {
  bool in_str = false;
  for (size_t i = 0; i < line.size(); i++) {
    if (line[i] == '"' && (i == 0 || line[i - 1] != '\\')) in_str = !in_str;
    else if (line[i] == ';' && !in_str) return line.substr(0, i);
  }
  return line;
}

std::string rtrim_c(const std::string &s) {
  size_t b = s.size();
  while (b > 0 && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(0, b);
}

std::string trim_c(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_lines_rh(const std::string &s) {
  std::vector<std::string> v;
  size_t a = 0;
  while (a <= s.size()) {
    size_t nl = s.find('\n', a);
    if (nl == std::string::npos) {
      v.push_back(s.substr(a));
      break;
    }
    v.push_back(s.substr(a, nl - a));
    a = nl + 1;
  }
  return v;
}

std::string join_lines_rh(const std::vector<std::string> &v) {
  std::string s;
  for (size_t i = 0; i < v.size(); i++) {
    s += v[i];
    if (i + 1 < v.size()) s += '\n';
  }
  return s;
}

int rewrite_dxr_reporthit_ir(std::string &ir, std::string &) {
  if (ir.find("@dx.op.reportHit.") == std::string::npos) return 0;
  const std::vector<std::string> lines = split_lines_rh(ir);
  std::vector<std::string> out;
  out.reserve(lines.size() + 64);

  const std::regex bb_re(R"(^([A-Za-z0-9_.\-$]+):(?:\s*;.*)?$)");
  const std::regex assigned_re(
      R"(^(\s*)(%[A-Za-z0-9_.\-$]+)\s*=\s*call\s+i1\s+(@dx\.op\.reportHit\.[^\s(]+)\(\s*i32\s+158\s*,\s*float\s+([^,\s]+)\s*,(.*)\)(.*)$)");
  const std::regex voidcall_re(
      R"(^(\s*)call\s+i1\s+(@dx\.op\.reportHit\.[^\s(]+)\(\s*i32\s+158\s*,\s*float\s+([^,\s]+)\s*,(.*)\)(.*)$)");

  bool in_void_fn = false;
  size_t fn_start_idx = 0;
  std::string cur_bb;
  std::map<std::string, std::string> bb_remap;
  std::map<size_t, bool> own_phis;
  int uid = 0;
  int count = 0;

  auto patch_fn_phis = [&]() {
    if (bb_remap.empty()) return;
    for (size_t i = fn_start_idx; i < out.size(); i++) {
      if (own_phis.count(i)) continue;
      if (out[i].find(" = phi ") == std::string::npos) continue;
      for (const auto &kv : bb_remap) {
        std::string needle = ", %" + kv.first + " ]";
        std::string repl = ", %" + kv.second + " ]";
        size_t pos = 0;
        while ((pos = out[i].find(needle, pos)) != std::string::npos) {
          out[i].replace(pos, needle.size(), repl);
          pos += repl.size();
        }
        std::string needle2 = ", %" + kv.first + "]";
        std::string repl2 = ", %" + kv.second + "]";
        pos = 0;
        while ((pos = out[i].find(needle2, pos)) != std::string::npos) {
          out[i].replace(pos, needle2.size(), repl2);
          pos += repl2.size();
        }
      }
    }
    bb_remap.clear();
    own_phis.clear();
  };

  for (const auto &l : lines) {
    if (l.rfind("define ", 0) == 0 && l.find('{') != std::string::npos) {
      in_void_fn = (l.find(" void @") != std::string::npos);
      fn_start_idx = out.size();
      cur_bb = "0";
      bb_remap.clear();
      own_phis.clear();
      out.push_back(l);
      continue;
    }
    if (in_void_fn && l == "}") {
      patch_fn_phis();
      in_void_fn = false;
      out.push_back(l);
      continue;
    }
    if (in_void_fn) {
      std::smatch bm;
      if (std::regex_match(l, bm, bb_re)) {
        cur_bb = bm[1].str();
        out.push_back(l);
        continue;
      }
      const std::string c = rtrim_c(strip_c(l));
      if (c.find("@dx.op.reportHit.") != std::string::npos) {
        std::smatch m;
        std::string ind, res_var, fn_name, thit_val, rest_args, tail;
        bool has_res = false;
        bool matched = false;
        if (std::regex_match(c, m, assigned_re)) {
          ind = m[1].str();
          res_var = m[2].str();
          fn_name = m[3].str();
          thit_val = m[4].str();
          rest_args = m[5].str();
          tail = m[6].str();
          has_res = true;
          matched = true;
        } else if (std::regex_match(c, m, voidcall_re)) {
          ind = m[1].str();
          fn_name = m[2].str();
          thit_val = m[3].str();
          rest_args = m[4].str();
          tail = m[5].str();
          has_res = false;
          matched = true;
        }
        if (matched) {
          const int id = ++uid;
          const std::string p = "%__drh_" + std::to_string(id) + "_";
          const std::string l_call = "__drh_call_" + std::to_string(id);
          const std::string l_skip = "__drh_skip_" + std::to_string(id);
          const std::string l_stop = "__drh_stop_" + std::to_string(id);
          const std::string l_cont = "__drh_cont_" + std::to_string(id);
          out.push_back(ind + p + "tmin = call float @dx.op.rayTMin(i32 153)");
          out.push_back(ind + p + "tcur = call float @dx.op.rayTCurrent(i32 154)");
          out.push_back(ind + p + "ge = fcmp oge float " + thit_val + ", " + p + "tmin");
          out.push_back(ind + p + "le = fcmp ole float " + thit_val + ", " + p + "tcur");
          out.push_back(ind + p + "ok = and i1 " + p + "ge, " + p + "le");
          out.push_back(ind + "br i1 " + p + "ok, label %" + l_call + ", label %" + l_skip);
          out.push_back(l_call + ":");
          out.push_back(ind + p + "raw = call i1 " + fn_name + "(i32 158, float " + thit_val + "," + rest_args + ")" + tail);
          out.push_back(ind + p + "rf = call i32 @dx.op.rayFlags(i32 144)");
          out.push_back(ind + p + "m = and i32 " + p + "rf, 4");
          out.push_back(ind + p + "f = icmp ne i32 " + p + "m, 0");
          out.push_back(ind + p + "st = and i1 " + p + "raw, " + p + "f");
          out.push_back(ind + "br i1 " + p + "st, label %" + l_stop + ", label %" + l_cont);
          out.push_back(l_stop + ":");
          out.push_back(ind + "ret void");
          out.push_back(l_skip + ":");
          out.push_back(ind + "br label %" + l_cont);
          out.push_back(l_cont + ":");
          if (has_res) {
            own_phis[out.size()] = true;
            out.push_back(ind + res_var + " = phi i1 [ " + p + "raw, %" + l_call + " ], [ false, %" + l_skip + " ]");
          }
          if (!cur_bb.empty()) {
            std::string orig = cur_bb;
            for (auto &kv : bb_remap) {
              if (kv.second == cur_bb) kv.second = l_cont;
            }
            bb_remap[orig] = l_cont;
          }
          cur_bb = l_cont;
          count++;
          continue;
        }
      }
    }
    out.push_back(l);
  }
  if (!count) return 0;

  bool has_rf_decl = false;
  bool has_tmin_decl = false;
  bool has_tcur_decl = false;
  std::string rn_attr;
  for (const auto &l : out) {
    if (l.find("declare i32 @dx.op.rayFlags(") != std::string::npos) has_rf_decl = true;
    if (l.find("declare float @dx.op.rayTMin(") != std::string::npos) has_tmin_decl = true;
    if (l.find("declare float @dx.op.rayTCurrent(") != std::string::npos) has_tcur_decl = true;
    if (rn_attr.empty() && l.rfind("declare ", 0) == 0 && l.find("@dx.op.primitiveIndex(") != std::string::npos) {
      size_t p = l.rfind(" #");
      if (p != std::string::npos) rn_attr = trim_c(l.substr(p + 1));
    }
  }
  if (!has_rf_decl || !has_tmin_decl || !has_tcur_decl) {
    std::vector<std::string> final_lines;
    final_lines.reserve(out.size() + 4);
    bool inserted = false;
    const std::string suf = rn_attr.empty() ? "" : (" " + rn_attr);
    auto emit_decls = [&]() {
      if (!has_rf_decl) final_lines.push_back("declare i32 @dx.op.rayFlags(i32)" + suf);
      if (!has_tmin_decl) final_lines.push_back("declare float @dx.op.rayTMin(i32)" + suf);
      if (!has_tcur_decl) final_lines.push_back("declare float @dx.op.rayTCurrent(i32)" + suf);
      inserted = true;
    };
    for (const auto &l : out) {
      if (!inserted && l.rfind("declare ", 0) == 0) emit_decls();
      final_lines.push_back(l);
    }
    if (!inserted) emit_decls();
    out = std::move(final_lines);
  }

  ir = join_lines_rh(out);
  return count;
}

}

bool dxil_patch_dxr_reporthit(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced,
                              std::string &err) {
  return dxil_transform_ir(code, size, out, replaced, err, rewrite_dxr_reporthit_ir, "D3D12MTL_DUMP_DXR_REPORTHIT");
}

}
