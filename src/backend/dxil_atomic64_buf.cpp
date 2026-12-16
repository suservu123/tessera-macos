#include "dxil_atomic64_buf.hpp"

#include <regex>
#include <sstream>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

namespace {

std::vector<std::string> split_ir_lines(const std::string &s) {
  std::vector<std::string> out;
  size_t pos = 0;
  while (pos <= s.size()) {
    size_t nl = s.find('\n', pos);
    if (nl == std::string::npos) {
      out.push_back(s.substr(pos));
      break;
    }
    out.push_back(s.substr(pos, nl - pos));
    pos = nl + 1;
  }
  return out;
}

std::string join_ir_lines(const std::vector<std::string> &lines) {
  size_t total = 0;
  for (const auto &l : lines) total += l.size() + 1;
  std::string out;
  out.reserve(total);
  for (size_t i = 0; i < lines.size(); i++) {
    out += lines[i];
    if (i + 1 < lines.size()) out.push_back('\n');
  }
  return out;
}

std::string trim_ws(const std::string &s) {
  size_t a = 0;
  while (a < s.size() && (s[a] == ' ' || s[a] == '\t')) a++;
  size_t b = s.size();
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
  return s.substr(a, b - a);
}

std::string find_attr(const std::vector<std::string> &lines, const std::string &needle, const std::string &fallback) {
  for (const auto &l : lines) {
    if (l.rfind("declare ", 0) == 0 && l.find(needle) != std::string::npos) {
      size_t p = l.rfind(" #");
      if (p != std::string::npos) return l.substr(p + 1);
    }
  }
  return fallback;
}

void ensure_decl(std::vector<std::string> &lines, const std::string &needle, const std::string &decl) {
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

}

int rewrite_dxil_atomic64_buf(std::string &ir) {
  const bool has_buf = ir.find("@dx.op.atomicBinOp.i64(") != std::string::npos;
  const bool has_rmw = ir.find("atomicrmw ") != std::string::npos && ir.find("i64 addrspace(3)*") != std::string::npos;
  if (!has_buf && !has_rmw) return 0;
  auto lines = split_ir_lines(ir);
  static const std::regex ab_re(
      R"(^(\s*)(?:(%[\w.$-]+)\s*=\s*)?call\s+i64\s+@dx\.op\.atomicBinOp\.i64\(i32\s+78,\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i64\s+([^)]+)\)(?:\s*;.*)?$)");
  static const std::regex rmw_re(
      R"(^(\s*)(?:(%[\w.$-]+)\s*=\s*)?atomicrmw\s+(add|and|or|xor)\s+i64\s+addrspace\(3\)\*\s+(.+),\s*i64\s+([^,\s]+)\s+([a-z_]+)(?:\s*;.*)?$)");
  std::string rw_attr = find_attr(lines, "@dx.op.atomicBinOp.i64(", "#1");
  int count = 0;
  int buf_count = 0;
  int uid = 0;
  std::vector<std::string> out;
  out.reserve(lines.size() + 64);
  for (const auto &l : lines) {
    std::smatch m;
    if (has_buf && l.find("@dx.op.atomicBinOp.i64(") != std::string::npos && std::regex_match(l, m, ab_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string h = m[3].str();
      const int op = std::stoi(m[4].str());
      const std::string c0 = trim_ws(m[5].str());
      const std::string c1 = trim_ws(m[6].str());
      const std::string c2 = trim_ws(m[7].str());
      const std::string val = trim_ws(m[8].str());
      if (c2 == "undef" && (op == 0 || op == 1 || op == 2 || op == 3)) {
        const std::string p = "%__a64b_" + std::to_string(++uid) + "_";
        const std::string c0_hi = (c1 == "undef") ? (p + "c0h") : c0;
        const std::string c1_hi = (c1 == "undef") ? "undef" : (p + "c1h");
        out.push_back(ind + p + "vlo = trunc i64 " + val + " to i32");
        out.push_back(ind + p + "vsr = lshr i64 " + val + ", 32");
        out.push_back(ind + p + "vhi = trunc i64 " + p + "vsr to i32");
        if (c1 == "undef")
          out.push_back(ind + p + "c0h = add i32 " + c0 + ", 4");
        else
          out.push_back(ind + p + "c1h = add i32 " + c1 + ", 4");
        if (op == 0) {
          out.push_back(ind + p + "olo = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle " + h +
                        ", i32 0, i32 " + c0 + ", i32 " + c1 + ", i32 undef, i32 " + p + "vlo)");
          out.push_back(ind + p + "sum = add i32 " + p + "olo, " + p + "vlo");
          out.push_back(ind + p + "cry = icmp ult i32 " + p + "sum, " + p + "olo");
          out.push_back(ind + p + "ci = zext i1 " + p + "cry to i32");
          out.push_back(ind + p + "ha = add i32 " + p + "vhi, " + p + "ci");
          out.push_back(ind + p + "ohi = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle " + h +
                        ", i32 0, i32 " + c0_hi + ", i32 " + c1_hi + ", i32 undef, i32 " + p + "ha)");
        } else {
          out.push_back(ind + p + "olo = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle " + h +
                        ", i32 " + std::to_string(op) + ", i32 " + c0 + ", i32 " + c1 + ", i32 undef, i32 " + p + "vlo)");
          out.push_back(ind + p + "ohi = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle " + h +
                        ", i32 " + std::to_string(op) + ", i32 " + c0_hi + ", i32 " + c1_hi + ", i32 undef, i32 " + p + "vhi)");
        }
        if (!dst.empty()) {
          out.push_back(ind + p + "zlo = zext i32 " + p + "olo to i64");
          out.push_back(ind + p + "zhi = zext i32 " + p + "ohi to i64");
          out.push_back(ind + p + "sh = shl i64 " + p + "zhi, 32");
          out.push_back(ind + dst + " = or i64 " + p + "sh, " + p + "zlo");
        }
        count++;
        buf_count++;
        continue;
      }
    }
    if (has_rmw && l.find("atomicrmw ") != std::string::npos && l.find("i64 addrspace(3)*") != std::string::npos &&
        std::regex_match(l, m, rmw_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string op = m[3].str();
      const std::string ptr = trim_ws(m[4].str());
      const std::string val = trim_ws(m[5].str());
      const std::string ord = m[6].str();
      const std::string p = "%__a64s_" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "p0 = bitcast i64 addrspace(3)* " + ptr + " to i32 addrspace(3)*");
      out.push_back(ind + p + "p1 = getelementptr i32, i32 addrspace(3)* " + p + "p0, i32 1");
      out.push_back(ind + p + "vlo = trunc i64 " + val + " to i32");
      out.push_back(ind + p + "vsr = lshr i64 " + val + ", 32");
      out.push_back(ind + p + "vhi = trunc i64 " + p + "vsr to i32");
      if (op == "add") {
        out.push_back(ind + p + "olo = atomicrmw add i32 addrspace(3)* " + p + "p0, i32 " + p + "vlo " + ord);
        out.push_back(ind + p + "sum = add i32 " + p + "olo, " + p + "vlo");
        out.push_back(ind + p + "cry = icmp ult i32 " + p + "sum, " + p + "olo");
        out.push_back(ind + p + "ci = zext i1 " + p + "cry to i32");
        out.push_back(ind + p + "ha = add i32 " + p + "vhi, " + p + "ci");
        out.push_back(ind + p + "ohi = atomicrmw add i32 addrspace(3)* " + p + "p1, i32 " + p + "ha " + ord);
      } else {
        out.push_back(ind + p + "olo = atomicrmw " + op + " i32 addrspace(3)* " + p + "p0, i32 " + p + "vlo " + ord);
        out.push_back(ind + p + "ohi = atomicrmw " + op + " i32 addrspace(3)* " + p + "p1, i32 " + p + "vhi " + ord);
      }
      if (!dst.empty()) {
        out.push_back(ind + p + "zlo = zext i32 " + p + "olo to i64");
        out.push_back(ind + p + "zhi = zext i32 " + p + "ohi to i64");
        out.push_back(ind + p + "sh = shl i64 " + p + "zhi, 32");
        out.push_back(ind + dst + " = or i64 " + p + "sh, " + p + "zlo");
      }
      count++;
      continue;
    }
    out.push_back(l);
  }
  if (!count) return 0;
  if (buf_count > 0) {
    bool any_i64_left = false;
    for (const auto &l : out) {
      if (l.find("call i64 @dx.op.atomic") != std::string::npos) {
        any_i64_left = true;
        break;
      }
    }
    if (!any_i64_left) {
      std::vector<std::string> cleaned;
      cleaned.reserve(out.size());
      for (const auto &l : out) {
        if (l.rfind("declare i64 @dx.op.atomicBinOp.i64(", 0) == 0) continue;
        cleaned.push_back(l);
      }
      out.swap(cleaned);
    }
    ensure_decl(out, "declare i32 @dx.op.atomicBinOp.i32(",
                "declare i32 @dx.op.atomicBinOp.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32) " + rw_attr);
  }
  ir = join_ir_lines(out);
  return count;
}

}
