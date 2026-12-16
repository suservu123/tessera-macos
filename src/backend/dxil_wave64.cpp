#include "dxil_wave64.hpp"

#include <regex>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

namespace {

std::vector<std::string> split_w64_lines(const std::string &s) {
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

std::string join_w64_lines(const std::vector<std::string> &lines) {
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

std::string trim_w64(const std::string &s) {
  size_t a = 0;
  while (a < s.size() && (s[a] == ' ' || s[a] == '\t')) a++;
  size_t b = s.size();
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
  return s.substr(a, b - a);
}

std::string find_w64_attr(const std::vector<std::string> &lines, const std::string &needle, const std::string &fallback) {
  for (const auto &l : lines) {
    if (l.rfind("declare ", 0) == 0 && l.find(needle) != std::string::npos) {
      size_t p = l.rfind(" #");
      if (p != std::string::npos) return l.substr(p + 1);
    }
  }
  return fallback;
}

void ensure_w64_type(std::vector<std::string> &lines, const std::string &needle, const std::string &def) {
  for (const auto &l : lines)
    if (l.find(needle) != std::string::npos) return;
  for (size_t i = 0; i < lines.size(); i++) {
    if (lines[i].find("%dx.types.Handle = type") != std::string::npos || lines[i].rfind("define ", 0) == 0) {
      lines.insert(lines.begin() + static_cast<ptrdiff_t>(i), def);
      return;
    }
  }
  lines.insert(lines.begin(), def);
}

void ensure_w64_decl(std::vector<std::string> &lines, const std::string &needle, const std::string &decl) {
  for (const auto &l : lines)
    if (l.find(needle) != std::string::npos) return;
  for (size_t i = 0; i < lines.size(); i++) {
    if (lines[i].rfind("declare ", 0) == 0) {
      lines.insert(lines.begin() + static_cast<ptrdiff_t>(i), decl);
      return;
    }
  }
  lines.push_back(decl);
}

}

int rewrite_dxil_wave64(std::string &ir) {
  const bool has_ao = ir.find("@dx.op.waveActiveOp.i64(") != std::string::npos;
  const bool has_ab = ir.find("@dx.op.waveActiveBit.i64(") != std::string::npos;
  const bool has_po = ir.find("@dx.op.wavePrefixOp.i64(") != std::string::npos;
  const bool has_mp = ir.find("@dx.op.waveMultiPrefixOp.i64(") != std::string::npos;
  const bool has_qo = ir.find("@dx.op.quadOp.i64(") != std::string::npos;
  const bool has_ql = ir.find("@dx.op.quadReadLaneAt.i64(") != std::string::npos;
  const bool has_rl = ir.find("@dx.op.waveReadLaneAt.i64(") != std::string::npos;
  const bool has_rf = ir.find("@dx.op.waveReadLaneFirst.i64(") != std::string::npos;
  const bool has_ae = ir.find("@dx.op.waveActiveAllEqual.i64(") != std::string::npos;
  const bool has_wm = ir.find("@dx.op.waveMatch.i64(") != std::string::npos;
  const bool has_wmf16 = ir.find("@dx.op.waveMatch.f16(") != std::string::npos;
  const bool has_wmf32 = ir.find("@dx.op.waveMatch.f32(") != std::string::npos;
  const bool has_aof16 = ir.find("@dx.op.waveActiveOp.f16(") != std::string::npos;
  const bool has_aof32 = ir.find("@dx.op.waveActiveOp.f32(") != std::string::npos;
  const bool has_ql1 = ir.find("@dx.op.quadReadLaneAt.i1(") != std::string::npos;
  const bool has_ab16 = ir.find("@dx.op.waveActiveBit.i16(") != std::string::npos;
  const bool has_ws = ir.find(", i32 11, !") != std::string::npos;
  if (!has_ao && !has_ab && !has_po && !has_mp && !has_qo && !has_ql && !has_rl && !has_rf && !has_ae && !has_wm && !has_wmf16 && !has_wmf32 && !has_aof16 && !has_aof32 && !has_ql1 && !has_ab16 && !has_ws)
    return 0;

  auto lines = split_w64_lines(ir);
  static const std::regex ao_re(
      R"(^(\s*)(%[\w.]+)\s*=\s*call\s+i64\s+@dx\.op\.waveActiveOp\.i64\(i32\s+119,\s*i64\s+([^,]+),\s*i8\s+(\d+),\s*i8\s+(\d+)\)(?:\s*;.*)?$)");
  static const std::regex ab_re(
      R"(^(\s*)(%[\w.]+)\s*=\s*call\s+i64\s+@dx\.op\.waveActiveBit\.i64\(i32\s+120,\s*i64\s+([^,]+),\s*i8\s+(\d+)\)(?:\s*;.*)?$)");
  static const std::regex po_re(
      R"(^(\s*)(%[\w.]+)\s*=\s*call\s+i64\s+@dx\.op\.wavePrefixOp\.i64\(i32\s+121,\s*i64\s+([^,]+),\s*i8\s+(\d+),\s*i8\s+(\d+)\)(?:\s*;.*)?$)");
  static const std::regex mp_re(
      R"(^(\s*)(%[\w.]+)\s*=\s*call\s+i64\s+@dx\.op\.waveMultiPrefixOp\.i64\(i32\s+166,\s*i64\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i8\s+(\d+),\s*i8\s+(\d+)\)(?:\s*;.*)?$)");
  static const std::regex qo_re(
      R"(^(\s*)(%[\w.]+)\s*=\s*call\s+i64\s+@dx\.op\.quadOp\.i64\(i32\s+123,\s*i64\s+([^,]+),\s*i8\s+([^)]+)\)(?:\s*;.*)?$)");
  static const std::regex ql_re(
      R"(^(\s*)(%[\w.]+)\s*=\s*call\s+i64\s+@dx\.op\.quadReadLaneAt\.i64\(i32\s+122,\s*i64\s+([^,]+),\s*i32\s+([^)]+)\)(?:\s*;.*)?$)");
  static const std::regex rl_re(
      R"(^(\s*)(%[\w.]+)\s*=\s*call\s+i64\s+@dx\.op\.waveReadLaneAt\.i64\(i32\s+117,\s*i64\s+([^,]+),\s*i32\s+([^)]+)\)(?:\s*;.*)?$)");
  static const std::regex rf_re(
      R"(^(\s*)(%[\w.]+)\s*=\s*call\s+i64\s+@dx\.op\.waveReadLaneFirst\.i64\(i32\s+118,\s*i64\s+([^)]+)\)(?:\s*;.*)?$)");
  static const std::regex ae_re(
      R"(^(\s*)(%[\w.]+)\s*=\s*call\s+i1\s+@dx\.op\.waveActiveAllEqual\.i64\(i32\s+115,\s*i64\s+([^)]+)\)(?:\s*;.*)?$)");
  static const std::regex wm_re(
      R"(^(\s*)(%[\w.]+)\s*=\s*call\s+%dx\.types\.fouri32\s+@dx\.op\.waveMatch\.i64\(i32\s+165,\s*i64\s+([^)]+)\)(?:\s*;.*)?$)");
  static const std::regex wmf16_re(
      R"(^(\s*)(%[\w.]+)\s*=\s*call\s+%dx\.types\.fouri32\s+@dx\.op\.waveMatch\.f16\(i32\s+165,\s*half\s+([^)]+)\)(?:\s*;.*)?$)");
  static const std::regex wmf32_re(
      R"(^(\s*)(%[\w.]+)\s*=\s*call\s+%dx\.types\.fouri32\s+@dx\.op\.waveMatch\.f32\(i32\s+165,\s*float\s+([^)]+)\)(?:\s*;.*)?$)");
  static const std::regex aof16_re(
      R"(^(\s*)(%[\w.]+)\s*=\s*call\s+half\s+@dx\.op\.waveActiveOp\.f16\(i32\s+119,\s*half\s+([^,]+),\s*i8\s+(\d+),\s*i8\s+(\d+)\)(?:\s*;.*)?$)");
  static const std::regex aof32_re(
      R"(^(\s*)(%[\w.]+)\s*=\s*call\s+float\s+@dx\.op\.waveActiveOp\.f32\(i32\s+119,\s*float\s+([^,]+),\s*i8\s+(\d+),\s*i8\s+(\d+)\)(?:\s*;.*)?$)");
  static const std::regex ql1_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+i1\s+@dx\.op\.quadReadLaneAt\.i1\(i32\s+122,\s*i1\s+([^,]+),\s*i32\s+([^)]+)\)(?:\s*;.*)?$)");
  static const std::regex ab16_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+i16\s+@dx\.op\.waveActiveBit\.i16\(i32\s+120,\s*i16\s+([^,]+),\s*i8\s+([^)]+)\)(?:\s*;.*)?$)");
  static const std::regex ws_re(R"(, i32 11, !\d+)");

  const std::string wave_attr = find_w64_attr(lines, "@dx.op.wave", find_w64_attr(lines, "@dx.op.quad", "#1"));

  bool need_ao32 = false, need_ab32 = false, need_po32 = false;
  bool need_qo32 = false, need_ql32 = false, need_rl32 = false, need_rf32 = false;
  bool need_ae32 = false, need_wm32 = false, need_ballot = false, need_lane = false;
  bool need_all_true = false, need_any_true = false;
  int count = 0;
  int uid = 0;
  std::vector<std::string> out;
  out.reserve(lines.size() + 128);

  auto emit_sum16 = [&](const std::string &ind, const std::string &dst, const std::string &val, const char *fn, int opcode) {
    const std::string p = "%__w64_" + std::to_string(++uid) + "_";
    out.push_back(ind + p + "a0 = and i64 " + val + ", 65535");
    out.push_back(ind + p + "c0 = trunc i64 " + p + "a0 to i32");
    out.push_back(ind + p + "r1 = lshr i64 " + val + ", 16");
    out.push_back(ind + p + "a1 = and i64 " + p + "r1, 65535");
    out.push_back(ind + p + "c1 = trunc i64 " + p + "a1 to i32");
    out.push_back(ind + p + "r2 = lshr i64 " + val + ", 32");
    out.push_back(ind + p + "a2 = and i64 " + p + "r2, 65535");
    out.push_back(ind + p + "c2 = trunc i64 " + p + "a2 to i32");
    out.push_back(ind + p + "r3 = lshr i64 " + val + ", 48");
    out.push_back(ind + p + "c3 = trunc i64 " + p + "r3 to i32");
    out.push_back(ind + p + "s0 = call i32 " + fn + "(i32 " + std::to_string(opcode) + ", i32 " + p + "c0, i8 0, i8 1)");
    out.push_back(ind + p + "s1 = call i32 " + fn + "(i32 " + std::to_string(opcode) + ", i32 " + p + "c1, i8 0, i8 1)");
    out.push_back(ind + p + "s2 = call i32 " + fn + "(i32 " + std::to_string(opcode) + ", i32 " + p + "c2, i8 0, i8 1)");
    out.push_back(ind + p + "s3 = call i32 " + fn + "(i32 " + std::to_string(opcode) + ", i32 " + p + "c3, i8 0, i8 1)");
    out.push_back(ind + p + "z0 = zext i32 " + p + "s0 to i64");
    out.push_back(ind + p + "z1 = zext i32 " + p + "s1 to i64");
    out.push_back(ind + p + "z2 = zext i32 " + p + "s2 to i64");
    out.push_back(ind + p + "z3 = zext i32 " + p + "s3 to i64");
    out.push_back(ind + p + "h1 = shl i64 " + p + "z1, 16");
    out.push_back(ind + p + "h2 = shl i64 " + p + "z2, 32");
    out.push_back(ind + p + "h3 = shl i64 " + p + "z3, 48");
    out.push_back(ind + p + "t0 = add i64 " + p + "z0, " + p + "h1");
    out.push_back(ind + p + "t1 = add i64 " + p + "t0, " + p + "h2");
    out.push_back(ind + dst + " = add i64 " + p + "t1, " + p + "h3");
  };

  auto emit_mask_reduce64 = [&](const std::string &ind, const std::string &dst, const std::string &val,
                                const std::string &mask32, bool exclusive, const char *llvm_op, const char *ident) {
    const std::string p = "%__w64_" + std::to_string(++uid) + "_";
    out.push_back(ind + p + "lo = trunc i64 " + val + " to i32");
    out.push_back(ind + p + "sr = lshr i64 " + val + ", 32");
    out.push_back(ind + p + "hi = trunc i64 " + p + "sr to i32");
    std::string eff_mask = mask32;
    if (exclusive) {
      need_lane = true;
      out.push_back(ind + p + "li = call i32 @dx.op.waveGetLaneIndex(i32 111)");
      out.push_back(ind + p + "lm = shl i32 1, " + p + "li");
      out.push_back(ind + p + "pm = sub i32 " + p + "lm, 1");
      out.push_back(ind + p + "em = and i32 " + mask32 + ", " + p + "pm");
      eff_mask = p + "em";
    }
    std::string acc = ident;
    for (int k = 0; k < 32; k++) {
      const std::string ks = std::to_string(k);
      const std::string bit = std::to_string(1u << k);
      out.push_back(ind + p + "rl" + ks + " = call i32 @dx.op.waveReadLaneAt.i32(i32 117, i32 " + p + "lo, i32 " + ks + ")");
      out.push_back(ind + p + "rh" + ks + " = call i32 @dx.op.waveReadLaneAt.i32(i32 117, i32 " + p + "hi, i32 " + ks + ")");
      out.push_back(ind + p + "zl" + ks + " = zext i32 " + p + "rl" + ks + " to i64");
      out.push_back(ind + p + "zh" + ks + " = zext i32 " + p + "rh" + ks + " to i64");
      out.push_back(ind + p + "sh" + ks + " = shl i64 " + p + "zh" + ks + ", 32");
      out.push_back(ind + p + "v" + ks + " = or i64 " + p + "sh" + ks + ", " + p + "zl" + ks);
      out.push_back(ind + p + "b" + ks + " = and i32 " + eff_mask + ", " + bit);
      out.push_back(ind + p + "c" + ks + " = icmp ne i32 " + p + "b" + ks + ", 0");
      out.push_back(ind + p + "op" + ks + " = " + std::string(llvm_op) + " i64 " + acc + ", " + p + "v" + ks);
      const std::string nxt = (k == 31) ? dst : (p + "a" + ks);
      out.push_back(ind + nxt + " = select i1 " + p + "c" + ks + ", i64 " + p + "op" + ks + ", i64 " + acc);
      acc = nxt;
    }
    need_rl32 = true;
  };

  for (const auto &l : lines) {
    std::smatch m;
    if (has_ao && l.find("@dx.op.waveActiveOp.i64(") != std::string::npos && std::regex_match(l, m, ao_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string val = trim_w64(m[3].str());
      const int op = std::stoi(m[4].str());
      const int sop = std::stoi(m[5].str());
      if (op == 0) {
        emit_sum16(ind, dst, val, "@dx.op.waveActiveOp.i32", 119);
        need_ao32 = true;
        count++;
        continue;
      } else if (op == 1) {
        const std::string p = "%__w64_" + std::to_string(++uid) + "_";
        out.push_back(ind + p + "bal = call %dx.types.fouri32 @dx.op.waveActiveBallot(i32 116, i1 true)");
        out.push_back(ind + p + "m0 = extractvalue %dx.types.fouri32 " + p + "bal, 0");
        need_ballot = true;
        emit_mask_reduce64(ind, dst, val, p + "m0", false, "mul", "1");
        count++;
        continue;
      } else if (op == 2 || op == 3) {
        const std::string p = "%__w64_" + std::to_string(++uid) + "_";
        const std::string fill = (op == 2) ? "-1" : "0";
        out.push_back(ind + p + "lo = trunc i64 " + val + " to i32");
        out.push_back(ind + p + "sr = lshr i64 " + val + ", 32");
        out.push_back(ind + p + "hi = trunc i64 " + p + "sr to i32");
        out.push_back(ind + p + "mhi = call i32 @dx.op.waveActiveOp.i32(i32 119, i32 " + p + "hi, i8 " +
                      std::to_string(op) + ", i8 " + std::to_string(sop) + ")");
        out.push_back(ind + p + "eq = icmp eq i32 " + p + "hi, " + p + "mhi");
        out.push_back(ind + p + "clo = select i1 " + p + "eq, i32 " + p + "lo, i32 " + fill);
        out.push_back(ind + p + "mlo = call i32 @dx.op.waveActiveOp.i32(i32 119, i32 " + p + "clo, i8 " +
                      std::to_string(op) + ", i8 1)");
        out.push_back(ind + p + "zlo = zext i32 " + p + "mlo to i64");
        out.push_back(ind + p + "zhi = zext i32 " + p + "mhi to i64");
        out.push_back(ind + p + "sh = shl i64 " + p + "zhi, 32");
        out.push_back(ind + dst + " = or i64 " + p + "sh, " + p + "zlo");
        need_ao32 = true;
        count++;
        continue;
      }
    }
    if (has_ab && l.find("@dx.op.waveActiveBit.i64(") != std::string::npos && std::regex_match(l, m, ab_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string val = trim_w64(m[3].str());
      const std::string op = m[4].str();
      const std::string p = "%__w64_" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "lo = trunc i64 " + val + " to i32");
      out.push_back(ind + p + "sr = lshr i64 " + val + ", 32");
      out.push_back(ind + p + "hi = trunc i64 " + p + "sr to i32");
      out.push_back(ind + p + "blo = call i32 @dx.op.waveActiveBit.i32(i32 120, i32 " + p + "lo, i8 " + op + ")");
      out.push_back(ind + p + "bhi = call i32 @dx.op.waveActiveBit.i32(i32 120, i32 " + p + "hi, i8 " + op + ")");
      out.push_back(ind + p + "zlo = zext i32 " + p + "blo to i64");
      out.push_back(ind + p + "zhi = zext i32 " + p + "bhi to i64");
      out.push_back(ind + p + "sh = shl i64 " + p + "zhi, 32");
      out.push_back(ind + dst + " = or i64 " + p + "sh, " + p + "zlo");
      need_ab32 = true;
      count++;
      continue;
    }
    if (has_po && l.find("@dx.op.wavePrefixOp.i64(") != std::string::npos && std::regex_match(l, m, po_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string val = trim_w64(m[3].str());
      const int op = std::stoi(m[4].str());
      if (op == 0) {
        emit_sum16(ind, dst, val, "@dx.op.wavePrefixOp.i32", 121);
        need_po32 = true;
        count++;
        continue;
      } else if (op == 1) {
        const std::string p = "%__w64_" + std::to_string(++uid) + "_";
        out.push_back(ind + p + "bal = call %dx.types.fouri32 @dx.op.waveActiveBallot(i32 116, i1 true)");
        out.push_back(ind + p + "m0 = extractvalue %dx.types.fouri32 " + p + "bal, 0");
        need_ballot = true;
        emit_mask_reduce64(ind, dst, val, p + "m0", true, "mul", "1");
        count++;
        continue;
      }
    }
    if (has_mp && l.find("@dx.op.waveMultiPrefixOp.i64(") != std::string::npos && std::regex_match(l, m, mp_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string val = trim_w64(m[3].str());
      const std::string m0 = trim_w64(m[4].str());
      const int op = std::stoi(m[8].str());
      const char *lop = op == 0 ? "add" : op == 1 ? "and" : op == 2 ? "or" : op == 3 ? "xor" : "mul";
      const char *idv = op == 0 ? "0" : op == 1 ? "-1" : op == 2 ? "0" : op == 3 ? "0" : "1";
      emit_mask_reduce64(ind, dst, val, m0, true, lop, idv);
      count++;
      continue;
    }
    if (has_qo && l.find("@dx.op.quadOp.i64(") != std::string::npos && std::regex_match(l, m, qo_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string val = trim_w64(m[3].str());
      const std::string op = trim_w64(m[4].str());
      const std::string p = "%__w64_" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "lo = trunc i64 " + val + " to i32");
      out.push_back(ind + p + "sr = lshr i64 " + val + ", 32");
      out.push_back(ind + p + "hi = trunc i64 " + p + "sr to i32");
      out.push_back(ind + p + "qlo = call i32 @dx.op.quadOp.i32(i32 123, i32 " + p + "lo, i8 " + op + ")");
      out.push_back(ind + p + "qhi = call i32 @dx.op.quadOp.i32(i32 123, i32 " + p + "hi, i8 " + op + ")");
      out.push_back(ind + p + "zlo = zext i32 " + p + "qlo to i64");
      out.push_back(ind + p + "zhi = zext i32 " + p + "qhi to i64");
      out.push_back(ind + p + "sh = shl i64 " + p + "zhi, 32");
      out.push_back(ind + dst + " = or i64 " + p + "sh, " + p + "zlo");
      need_qo32 = true;
      count++;
      continue;
    }
    if (has_ql && l.find("@dx.op.quadReadLaneAt.i64(") != std::string::npos && std::regex_match(l, m, ql_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string val = trim_w64(m[3].str());
      const std::string lane = trim_w64(m[4].str());
      const std::string p = "%__w64_" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "lo = trunc i64 " + val + " to i32");
      out.push_back(ind + p + "sr = lshr i64 " + val + ", 32");
      out.push_back(ind + p + "hi = trunc i64 " + p + "sr to i32");
      out.push_back(ind + p + "qlo = call i32 @dx.op.quadReadLaneAt.i32(i32 122, i32 " + p + "lo, i32 " + lane + ")");
      out.push_back(ind + p + "qhi = call i32 @dx.op.quadReadLaneAt.i32(i32 122, i32 " + p + "hi, i32 " + lane + ")");
      out.push_back(ind + p + "zlo = zext i32 " + p + "qlo to i64");
      out.push_back(ind + p + "zhi = zext i32 " + p + "qhi to i64");
      out.push_back(ind + p + "sh = shl i64 " + p + "zhi, 32");
      out.push_back(ind + dst + " = or i64 " + p + "sh, " + p + "zlo");
      need_ql32 = true;
      count++;
      continue;
    }
    if (has_rl && l.find("@dx.op.waveReadLaneAt.i64(") != std::string::npos && std::regex_match(l, m, rl_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string val = trim_w64(m[3].str());
      const std::string lane = trim_w64(m[4].str());
      const std::string p = "%__w64_" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "lo = trunc i64 " + val + " to i32");
      out.push_back(ind + p + "sr = lshr i64 " + val + ", 32");
      out.push_back(ind + p + "hi = trunc i64 " + p + "sr to i32");
      out.push_back(ind + p + "rlo = call i32 @dx.op.waveReadLaneAt.i32(i32 117, i32 " + p + "lo, i32 " + lane + ")");
      out.push_back(ind + p + "rhi = call i32 @dx.op.waveReadLaneAt.i32(i32 117, i32 " + p + "hi, i32 " + lane + ")");
      out.push_back(ind + p + "zlo = zext i32 " + p + "rlo to i64");
      out.push_back(ind + p + "zhi = zext i32 " + p + "rhi to i64");
      out.push_back(ind + p + "sh = shl i64 " + p + "zhi, 32");
      out.push_back(ind + dst + " = or i64 " + p + "sh, " + p + "zlo");
      need_rl32 = true;
      count++;
      continue;
    }
    if (has_rf && l.find("@dx.op.waveReadLaneFirst.i64(") != std::string::npos && std::regex_match(l, m, rf_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string val = trim_w64(m[3].str());
      const std::string p = "%__w64_" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "lo = trunc i64 " + val + " to i32");
      out.push_back(ind + p + "sr = lshr i64 " + val + ", 32");
      out.push_back(ind + p + "hi = trunc i64 " + p + "sr to i32");
      out.push_back(ind + p + "rlo = call i32 @dx.op.waveReadLaneFirst.i32(i32 118, i32 " + p + "lo)");
      out.push_back(ind + p + "rhi = call i32 @dx.op.waveReadLaneFirst.i32(i32 118, i32 " + p + "hi)");
      out.push_back(ind + p + "zlo = zext i32 " + p + "rlo to i64");
      out.push_back(ind + p + "zhi = zext i32 " + p + "rhi to i64");
      out.push_back(ind + p + "sh = shl i64 " + p + "zhi, 32");
      out.push_back(ind + dst + " = or i64 " + p + "sh, " + p + "zlo");
      need_rf32 = true;
      count++;
      continue;
    }
    if (has_ae && l.find("@dx.op.waveActiveAllEqual.i64(") != std::string::npos && std::regex_match(l, m, ae_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string val = trim_w64(m[3].str());
      const std::string p = "%__w64_" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "lo = trunc i64 " + val + " to i32");
      out.push_back(ind + p + "sr = lshr i64 " + val + ", 32");
      out.push_back(ind + p + "hi = trunc i64 " + p + "sr to i32");
      out.push_back(ind + p + "elo = call i1 @dx.op.waveActiveAllEqual.i32(i32 115, i32 " + p + "lo)");
      out.push_back(ind + p + "ehi = call i1 @dx.op.waveActiveAllEqual.i32(i32 115, i32 " + p + "hi)");
      out.push_back(ind + dst + " = and i1 " + p + "elo, " + p + "ehi");
      need_ae32 = true;
      count++;
      continue;
    }
    if (has_wm && l.find("@dx.op.waveMatch.i64(") != std::string::npos && std::regex_match(l, m, wm_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string val = trim_w64(m[3].str());
      const std::string p = "%__w64_" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "lo = trunc i64 " + val + " to i32");
      out.push_back(ind + p + "sr = lshr i64 " + val + ", 32");
      out.push_back(ind + p + "hi = trunc i64 " + p + "sr to i32");
      out.push_back(ind + p + "mlo = call %dx.types.fouri32 @dx.op.waveMatch.i32(i32 165, i32 " + p + "lo)");
      out.push_back(ind + p + "mhi = call %dx.types.fouri32 @dx.op.waveMatch.i32(i32 165, i32 " + p + "hi)");
      out.push_back(ind + p + "l0 = extractvalue %dx.types.fouri32 " + p + "mlo, 0");
      out.push_back(ind + p + "h0 = extractvalue %dx.types.fouri32 " + p + "mhi, 0");
      out.push_back(ind + p + "a0 = and i32 " + p + "l0, " + p + "h0");
      out.push_back(ind + p + "r0 = insertvalue %dx.types.fouri32 undef, i32 " + p + "a0, 0");
      out.push_back(ind + p + "r1 = insertvalue %dx.types.fouri32 " + p + "r0, i32 0, 1");
      out.push_back(ind + p + "r2 = insertvalue %dx.types.fouri32 " + p + "r1, i32 0, 2");
      out.push_back(ind + dst + " = insertvalue %dx.types.fouri32 " + p + "r2, i32 0, 3");
      need_wm32 = true;
      count++;
      continue;
    }
    if (has_wmf16 && l.find("@dx.op.waveMatch.f16(") != std::string::npos && std::regex_match(l, m, wmf16_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string val = trim_w64(m[3].str());
      const std::string p = "%__w64_" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "bi = bitcast half " + val + " to i16");
      out.push_back(ind + p + "zi = zext i16 " + p + "bi to i32");
      out.push_back(ind + dst + " = call %dx.types.fouri32 @dx.op.waveMatch.i32(i32 165, i32 " + p + "zi)");
      need_wm32 = true;
      count++;
      continue;
    }
    if (has_wmf32 && l.find("@dx.op.waveMatch.f32(") != std::string::npos && std::regex_match(l, m, wmf32_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string val = trim_w64(m[3].str());
      const std::string p = "%__w64_" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "bi = bitcast float " + val + " to i32");
      out.push_back(ind + dst + " = call %dx.types.fouri32 @dx.op.waveMatch.i32(i32 165, i32 " + p + "bi)");
      need_wm32 = true;
      count++;
      continue;
    }
    if (has_aof16 && l.find("@dx.op.waveActiveOp.f16(") != std::string::npos && std::regex_match(l, m, aof16_re)) {
      const int op = std::stoi(m[4].str());
      if (op == 2 || op == 3) {
        const std::string ind = m[1].str();
        const std::string dst = m[2].str();
        const std::string val = trim_w64(m[3].str());
        const std::string sop = m[5].str();
        const std::string p = "%__w64_" + std::to_string(++uid) + "_";
        const std::string inf_i16 = (op == 3) ? "-1024" : "31744";
        out.push_back(ind + p + "raw = call half @dx.op.waveActiveOp.f16(i32 119, half " + val + ", i8 " +
                      std::to_string(op) + ", i8 " + sop + ")");
        out.push_back(ind + p + "bi = bitcast half " + val + " to i16");
        out.push_back(ind + p + "ab = and i16 " + p + "bi, 32767");
        out.push_back(ind + p + "na = icmp ugt i16 " + p + "ab, 31744");
        out.push_back(ind + p + "in = icmp eq i16 " + p + "bi, " + inf_i16);
        out.push_back(ind + p + "ue = or i1 " + p + "na, " + p + "in");
        out.push_back(ind + p + "all = call i1 @dx.op.waveAllTrue(i32 114, i1 " + p + "ue)");
        out.push_back(ind + p + "any = call i1 @dx.op.waveAnyTrue(i32 113, i1 " + p + "in)");
        out.push_back(ind + p + "anan = call i1 @dx.op.waveAllTrue(i32 114, i1 " + p + "na)");
        out.push_back(ind + p + "fix = and i1 " + p + "all, " + p + "any");
        out.push_back(ind + p + "ri = bitcast half " + p + "raw to i16");
        out.push_back(ind + p + "si0 = select i1 " + p + "fix, i16 " + inf_i16 + ", i16 " + p + "ri");
        out.push_back(ind + p + "si = select i1 " + p + "anan, i16 32256, i16 " + p + "si0");
        out.push_back(ind + dst + " = bitcast i16 " + p + "si to half");
        need_all_true = true;
        need_any_true = true;
        count++;
        continue;
      }
    }
    if (has_aof32 && l.find("@dx.op.waveActiveOp.f32(") != std::string::npos && std::regex_match(l, m, aof32_re)) {
      const int op = std::stoi(m[4].str());
      if (op == 2 || op == 3) {
        const std::string ind = m[1].str();
        const std::string dst = m[2].str();
        const std::string val = trim_w64(m[3].str());
        const std::string p = "%__w64_" + std::to_string(++uid) + "_";
        const std::string nan_key = (op == 2) ? "2147483647" : "-2147483648";
        out.push_back(ind + p + "b = bitcast float " + val + " to i32");
        out.push_back(ind + p + "ab = and i32 " + p + "b, 2147483647");
        out.push_back(ind + p + "na = icmp ugt i32 " + p + "ab, 2139095040");
        out.push_back(ind + p + "sg = ashr i32 " + p + "b, 31");
        out.push_back(ind + p + "mk = and i32 " + p + "sg, 2147483647");
        out.push_back(ind + p + "k0 = xor i32 " + p + "b, " + p + "mk");
        out.push_back(ind + p + "k = select i1 " + p + "na, i32 " + nan_key + ", i32 " + p + "k0");
        out.push_back(ind + p + "rk = call i32 @dx.op.waveActiveOp.i32(i32 119, i32 " + p + "k, i8 " +
                      std::to_string(op) + ", i8 0)");
        out.push_back(ind + p + "rs = ashr i32 " + p + "rk, 31");
        out.push_back(ind + p + "rm = and i32 " + p + "rs, 2147483647");
        out.push_back(ind + p + "rb = xor i32 " + p + "rk, " + p + "rm");
        out.push_back(ind + p + "anan = call i1 @dx.op.waveAllTrue(i32 114, i1 " + p + "na)");
        out.push_back(ind + p + "fb = select i1 " + p + "anan, i32 2143289344, i32 " + p + "rb");
        out.push_back(ind + dst + " = bitcast i32 " + p + "fb to float");
        need_ao32 = true;
        need_all_true = true;
        count++;
        continue;
      }
    }
    if (has_ql1 && l.find("@dx.op.quadReadLaneAt.i1(") != std::string::npos && std::regex_match(l, m, ql1_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string val = trim_w64(m[3].str());
      const std::string lane = trim_w64(m[4].str());
      const std::string p = "%__w64_" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "z = zext i1 " + val + " to i32");
      out.push_back(ind + p + "q = call i32 @dx.op.quadReadLaneAt.i32(i32 122, i32 " + p + "z, i32 " + lane + ")");
      out.push_back(ind + dst + " = trunc i32 " + p + "q to i1");
      need_ql32 = true;
      count++;
      continue;
    }
    if (has_ab16 && l.find("@dx.op.waveActiveBit.i16(") != std::string::npos && std::regex_match(l, m, ab16_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string val = trim_w64(m[3].str());
      const std::string op = trim_w64(m[4].str());
      const std::string p = "%__w64_" + std::to_string(++uid) + "_";
      out.push_back(ind + p + "z = zext i16 " + val + " to i32");
      out.push_back(ind + p + "b = call i32 @dx.op.waveActiveBit.i32(i32 120, i32 " + p + "z, i8 " + op + ")");
      out.push_back(ind + dst + " = trunc i32 " + p + "b to i16");
      need_ab32 = true;
      count++;
      continue;
    }
    if (has_ws && l.find("!{i32 0,") != std::string::npos && l.find(", i32 11, !") != std::string::npos) {
      std::string nl = std::regex_replace(l, ws_re, "");
      if (nl != l) {
        out.push_back(nl);
        count++;
        continue;
      }
    }
    out.push_back(l);
  }
  if (!count) return 0;

  auto strip_unused = [&](const std::string &call_tok, const std::string &decl_pref) {
    bool left = false;
    for (const auto &l : out) {
      if (l.find(call_tok) != std::string::npos) { left = true; break; }
    }
    if (!left) {
      std::vector<std::string> cleaned;
      cleaned.reserve(out.size());
      for (const auto &l : out) {
        if (l.rfind(decl_pref, 0) == 0) continue;
        cleaned.push_back(l);
      }
      out.swap(cleaned);
    }
  };
  strip_unused("call i64 @dx.op.waveActiveOp.i64(", "declare i64 @dx.op.waveActiveOp.i64(");
  strip_unused("call i64 @dx.op.waveActiveBit.i64(", "declare i64 @dx.op.waveActiveBit.i64(");
  strip_unused("call i64 @dx.op.wavePrefixOp.i64(", "declare i64 @dx.op.wavePrefixOp.i64(");
  strip_unused("call i64 @dx.op.waveMultiPrefixOp.i64(", "declare i64 @dx.op.waveMultiPrefixOp.i64(");
  strip_unused("call i64 @dx.op.quadOp.i64(", "declare i64 @dx.op.quadOp.i64(");
  strip_unused("call i64 @dx.op.quadReadLaneAt.i64(", "declare i64 @dx.op.quadReadLaneAt.i64(");
  strip_unused("call i64 @dx.op.waveReadLaneAt.i64(", "declare i64 @dx.op.waveReadLaneAt.i64(");
  strip_unused("call i64 @dx.op.waveReadLaneFirst.i64(", "declare i64 @dx.op.waveReadLaneFirst.i64(");
  strip_unused("call i1 @dx.op.waveActiveAllEqual.i64(", "declare i1 @dx.op.waveActiveAllEqual.i64(");
  strip_unused("call %dx.types.fouri32 @dx.op.waveMatch.i64(", "declare %dx.types.fouri32 @dx.op.waveMatch.i64(");
  strip_unused("call %dx.types.fouri32 @dx.op.waveMatch.f16(", "declare %dx.types.fouri32 @dx.op.waveMatch.f16(");
  strip_unused("call %dx.types.fouri32 @dx.op.waveMatch.f32(", "declare %dx.types.fouri32 @dx.op.waveMatch.f32(");
  strip_unused("call half @dx.op.waveActiveOp.f16(", "declare half @dx.op.waveActiveOp.f16(");
  strip_unused("call float @dx.op.waveActiveOp.f32(", "declare float @dx.op.waveActiveOp.f32(");
  strip_unused("call i1 @dx.op.quadReadLaneAt.i1(", "declare i1 @dx.op.quadReadLaneAt.i1(");
  strip_unused("call i16 @dx.op.waveActiveBit.i16(", "declare i16 @dx.op.waveActiveBit.i16(");

  if (need_ballot || need_wm32)
    ensure_w64_type(out, "%dx.types.fouri32 = type", "%dx.types.fouri32 = type { i32, i32, i32, i32 }");
  if (need_ao32)
    ensure_w64_decl(out, "declare i32 @dx.op.waveActiveOp.i32(",
                    "declare i32 @dx.op.waveActiveOp.i32(i32, i32, i8, i8) " + wave_attr);
  if (need_all_true)
    ensure_w64_decl(out, "declare i1 @dx.op.waveAllTrue(",
                    "declare i1 @dx.op.waveAllTrue(i32, i1) " + wave_attr);
  if (need_any_true)
    ensure_w64_decl(out, "declare i1 @dx.op.waveAnyTrue(",
                    "declare i1 @dx.op.waveAnyTrue(i32, i1) " + wave_attr);
  if (need_ab32)
    ensure_w64_decl(out, "declare i32 @dx.op.waveActiveBit.i32(",
                    "declare i32 @dx.op.waveActiveBit.i32(i32, i32, i8) " + wave_attr);
  if (need_po32)
    ensure_w64_decl(out, "declare i32 @dx.op.wavePrefixOp.i32(",
                    "declare i32 @dx.op.wavePrefixOp.i32(i32, i32, i8, i8) " + wave_attr);
  if (need_qo32)
    ensure_w64_decl(out, "declare i32 @dx.op.quadOp.i32(",
                    "declare i32 @dx.op.quadOp.i32(i32, i32, i8) " + wave_attr);
  if (need_ql32)
    ensure_w64_decl(out, "declare i32 @dx.op.quadReadLaneAt.i32(",
                    "declare i32 @dx.op.quadReadLaneAt.i32(i32, i32, i32) " + wave_attr);
  if (need_rl32)
    ensure_w64_decl(out, "declare i32 @dx.op.waveReadLaneAt.i32(",
                    "declare i32 @dx.op.waveReadLaneAt.i32(i32, i32, i32) " + wave_attr);
  if (need_rf32)
    ensure_w64_decl(out, "declare i32 @dx.op.waveReadLaneFirst.i32(",
                    "declare i32 @dx.op.waveReadLaneFirst.i32(i32, i32) " + wave_attr);
  if (need_ae32)
    ensure_w64_decl(out, "declare i1 @dx.op.waveActiveAllEqual.i32(",
                    "declare i1 @dx.op.waveActiveAllEqual.i32(i32, i32) " + wave_attr);
  if (need_wm32)
    ensure_w64_decl(out, "declare %dx.types.fouri32 @dx.op.waveMatch.i32(",
                    "declare %dx.types.fouri32 @dx.op.waveMatch.i32(i32, i32) " + wave_attr);
  if (need_ballot)
    ensure_w64_decl(out, "declare %dx.types.fouri32 @dx.op.waveActiveBallot(",
                    "declare %dx.types.fouri32 @dx.op.waveActiveBallot(i32, i1) " + wave_attr);
  if (need_lane)
    ensure_w64_decl(out, "declare i32 @dx.op.waveGetLaneIndex(",
                    "declare i32 @dx.op.waveGetLaneIndex(i32) " + wave_attr);

  ir = join_w64_lines(out);
  return count;
}

}
