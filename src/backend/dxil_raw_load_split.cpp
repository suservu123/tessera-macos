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

std::vector<std::string> split_rls_lines(const std::string &s) {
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

std::string join_rls_lines(const std::vector<std::string> &v) {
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

std::string trim_rls(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

std::string find_rls_attr(const std::vector<std::string> &lines, const std::string &prefix, const std::string &def) {
  for (const auto &l : lines) {
    if (l.rfind("declare ", 0) == 0 && l.find(prefix) != std::string::npos) {
      size_t p = l.rfind('#');
      if (p != std::string::npos) {
        size_t e = p + 1;
        while (e < l.size() && std::isdigit((unsigned char)l[e])) e++;
        if (e > p + 1) return l.substr(p, e - p);
      }
    }
  }
  return def;
}

void ensure_rls_type(std::vector<std::string> &lines, const std::string &name, const std::string &decl) {
  for (const auto &l : lines)
    if (l.rfind(name + " = type ", 0) == 0) return;
  size_t pos = lines.size();
  for (size_t i = 0; i < lines.size(); i++) {
    if (lines[i].rfind("%dx.types.", 0) == 0 || lines[i].rfind("define ", 0) == 0) {
      pos = i;
      break;
    }
  }
  lines.insert(lines.begin() + (ptrdiff_t)pos, decl);
}

void ensure_rls_decl(std::vector<std::string> &lines, const std::string &prefix, const std::string &decl) {
  for (const auto &l : lines)
    if (l.rfind(prefix, 0) == 0) return;
  size_t pos = lines.size();
  for (size_t i = 0; i < lines.size(); i++) {
    if (lines[i].rfind("attributes #", 0) == 0 || lines[i].rfind("!llvm.", 0) == 0) {
      pos = i;
      break;
    }
  }
  lines.insert(lines.begin() + (ptrdiff_t)pos, decl);
}

std::string llvm_elem_ty(const std::string &suf) {
  if (suf == "f32") return "float";
  if (suf == "f16") return "half";
  if (suf == "f64") return "double";
  return suf;
}

}

int rewrite_dxil_raw_load_split(std::string &ir) {
  const bool has_bl = ir.find("@dx.op.bufferLoad.") != std::string::npos;
  const bool has_rbl = ir.find("@dx.op.rawBufferLoad.") != std::string::npos;
  if (!has_bl && !has_rbl) return 0;

  auto lines = split_rls_lines(ir);
  std::unordered_map<std::string, std::string> md;
  static const std::regex md_re(R"(^(!\d+)\s*=\s*!\{(.*)\}$)");
  for (const auto &l : lines) {
    std::smatch m;
    if (!l.empty() && l[0] == '!' && std::regex_match(l, m, md_re)) md[m[1].str()] = m[2].str();
  }

  std::unordered_set<int> raw_srv_rids, raw_uav_rids;
  auto parse_raw_list = [&](const std::string &list_ref, std::unordered_set<int> &dst) {
    auto it = md.find(list_ref);
    if (it == md.end()) return;
    static const std::regex ref_re(R"(!\d+)");
    static const std::regex rid_re(R"(^\s*i32\s+(\d+)\s*,)");
    for (std::sregex_iterator ri(it->second.begin(), it->second.end(), ref_re), end; ri != end; ++ri) {
      auto eit = md.find(ri->str());
      if (eit == md.end()) continue;
      if (eit->second.find(", i32 11,") == std::string::npos) continue;
      if (eit->second.find("D3DMTL_TR_") != std::string::npos || eit->second.find("2147418121") != std::string::npos ||
          eit->second.find("D3DMTL_SO_") != std::string::npos || eit->second.find("2147418114") != std::string::npos) continue;
      std::smatch rm;
      if (std::regex_search(eit->second, rm, rid_re)) dst.insert(std::stoi(rm[1].str()));
    }
  };
  for (const auto &l : lines) {
    if (l.rfind("!dx.resources = !{!", 0) == 0) {
      size_t a = l.find('{'), b = l.find('}', a);
      if (a != std::string::npos && b != std::string::npos) {
        auto rit = md.find(trim_rls(l.substr(a + 1, b - a - 1)));
        if (rit != md.end()) {
          std::vector<std::string> parts;
          size_t p = 0;
          while (p <= rit->second.size()) {
            size_t c = rit->second.find(',', p);
            if (c == std::string::npos) c = rit->second.size();
            parts.push_back(trim_rls(rit->second.substr(p, c - p)));
            if (c == rit->second.size()) break;
            p = c + 1;
          }
          if (parts.size() >= 1 && parts[0] != "null") parse_raw_list(parts[0], raw_srv_rids);
          if (parts.size() >= 2 && parts[1] != "null") parse_raw_list(parts[1], raw_uav_rids);
        }
      }
    }
  }

  std::unordered_set<std::string> raw_handles;
  static const std::regex ch_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.Handle\s+@dx\.op\.createHandle\(i32\s+57,\s*i8\s+(\d+),\s*i32\s+(\d+),)");
  static const std::regex ah_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.Handle\s+@dx\.op\.annotateHandle\(i32\s+216,\s*%dx\.types\.Handle\s+[^,]+,\s*%dx\.types\.ResourceProperties\s*\{\s*i32\s+(\d+),\s*i32\s+\d+\s*\}\))");
  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("@dx.op.createHandle(") != std::string::npos && std::regex_search(l, m, ch_re)) {
      int cls = std::stoi(m[2].str()), rid = std::stoi(m[3].str());
      if ((cls == 0 && raw_srv_rids.count(rid)) || (cls == 1 && raw_uav_rids.count(rid)))
        raw_handles.insert(m[1].str());
    } else if (l.find("@dx.op.annotateHandle(") != std::string::npos && std::regex_search(l, m, ah_re)) {
      uint32_t kind = (uint32_t)std::strtoul(m[2].str().c_str(), nullptr, 10);
      if ((kind & 0xffu) == 11u) raw_handles.insert(m[1].str());
    }
  }
  if (raw_handles.empty()) return 0;

  std::unordered_map<std::string, uint32_t> used_lanes;
  for (const auto &l : lines) {
    size_t ep = l.find("extractvalue %dx.types.ResRet.");
    if (ep == std::string::npos) continue;
    size_t sp = l.find(' ', ep + 30);
    if (sp == std::string::npos) continue;
    size_t cm = l.find(',', sp + 1);
    if (cm == std::string::npos) continue;
    std::string var = trim_rls(l.substr(sp + 1, cm - sp - 1));
    std::string lstr = trim_rls(l.substr(cm + 1));
    if (!var.empty() && var[0] == '%' && !lstr.empty() && std::isdigit((unsigned char)lstr[0])) {
      int lane = std::atoi(lstr.c_str());
      if (lane >= 0 && lane <= 4) used_lanes[var] |= (1u << lane);
    }
  }

  static const std::regex bl_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.ResRet\.(i32|f32)\s+@dx\.op\.bufferLoad\.(i32|f32)\(i32\s+68,\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*i32\s+([^,]+),\s*i32\s+undef\)(.*)$)");
  static const std::regex rbl_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.ResRet\.(i16|f16|i32|f32|i64|f64)\s+@dx\.op\.rawBufferLoad\.(i16|f16|i32|f32|i64|f64)\(i32\s+139,\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*i32\s+([^,]+),\s*i32\s+undef,\s*i8\s+(\d+),\s*i32\s+(\d+)\)(.*)$)");

  int count = 0;
  int uid = 0;
  bool need_rbl_i32 = false;
  std::vector<std::string> out;
  out.reserve(lines.size() + 128);

  for (const auto &l : lines) {
    std::smatch m;
    if (has_bl && l.find("@dx.op.bufferLoad.") != std::string::npos && std::regex_match(l, m, bl_re)) {
      const std::string dst = m[2].str();
      const std::string suf = m[3].str();
      const std::string h = m[5].str();
      const std::string addr = trim_rls(m[6].str());
      auto uit = used_lanes.find(dst);
      const uint32_t ul = (uit != used_lanes.end()) ? uit->second : 0u;
      if (raw_handles.count(h) && !(ul & 16u) && (ul & 0xEu) != 0u && addr != "undef") {
        const std::string ind = m[1].str();
        const std::string ety = llvm_elem_ty(suf);
        const std::string rty = "%dx.types.ResRet." + suf;
        const std::string p = "%__rls" + std::to_string(++uid) + "_";
        std::vector<int> lanes;
        for (int c = 0; c < 4; c++) if (ul & (1u << c)) lanes.push_back(c);
        std::string cur = "undef";
        for (size_t k = 0; k < lanes.size(); k++) {
          const int c = lanes[k];
          const std::string cs = std::to_string(c);
          std::string ac = addr;
          if (c > 0) {
            ac = p + "a" + cs;
            out.push_back(ind + ac + " = add i32 " + addr + ", " + std::to_string(c * 4));
          }
          out.push_back(ind + p + "ld" + cs + " = call " + rty + " @dx.op.bufferLoad." + suf +
                        "(i32 68, %dx.types.Handle " + h + ", i32 " + ac + ", i32 undef)");
          out.push_back(ind + p + "v" + cs + " = extractvalue " + rty + " " + p + "ld" + cs + ", 0");
          const std::string nxt = (k + 1 == lanes.size()) ? dst : (p + "ins" + cs);
          out.push_back(ind + nxt + " = insertvalue " + rty + " " + cur + ", " + ety + " " + p + "v" + cs + ", " + cs);
          cur = nxt;
        }
        count++;
        continue;
      }
    }
    if (has_rbl && l.find("@dx.op.rawBufferLoad.") != std::string::npos && std::regex_match(l, m, rbl_re)) {
      const std::string dst = m[2].str();
      const std::string suf = m[3].str();
      const std::string h = m[5].str();
      const std::string addr = trim_rls(m[6].str());
      const uint32_t mask = (uint32_t)std::strtoul(m[7].str().c_str(), nullptr, 10);
      const uint32_t align = (uint32_t)std::strtoul(m[8].str().c_str(), nullptr, 10);
      auto uit = used_lanes.find(dst);
      const uint32_t ul = (uit != used_lanes.end()) ? uit->second : 0u;
      const bool is64 = (suf == "i64" || suf == "f64");
      const uint32_t lm = (ul & 0xFu) ? (ul & 0xFu) : (mask & 0xFu);
      if (raw_handles.count(h) && !(ul & 16u) && lm != 0u && addr != "undef" && (is64 || (lm & 0xEu) != 0u)) {
        const std::string ind = m[1].str();
        const std::string ety = llvm_elem_ty(suf);
        const std::string rty = "%dx.types.ResRet." + suf;
        const std::string p = "%__rls" + std::to_string(++uid) + "_";
        std::vector<int> lanes;
        for (int c = 0; c < 4; c++) if (lm & (1u << c)) lanes.push_back(c);
        std::string cur = "undef";
        if (is64) {
          need_rbl_i32 = true;
          const uint32_t a32 = std::max<uint32_t>(1u, std::min<uint32_t>(align, 4u));
          for (size_t k = 0; k < lanes.size(); k++) {
            const int c = lanes[k];
            const std::string cs = std::to_string(c);
            std::string alo = addr;
            if (c > 0) {
              alo = p + "al" + cs;
              out.push_back(ind + alo + " = add i32 " + addr + ", " + std::to_string(c * 8));
            }
            const std::string ahi = p + "ah" + cs;
            out.push_back(ind + ahi + " = add i32 " + addr + ", " + std::to_string(c * 8 + 4));
            out.push_back(ind + p + "lo" + cs + " = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle " +
                          h + ", i32 " + alo + ", i32 undef, i8 1, i32 " + std::to_string(a32) + ")");
            out.push_back(ind + p + "hi" + cs + " = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle " +
                          h + ", i32 " + ahi + ", i32 undef, i8 1, i32 " + std::to_string(a32) + ")");
            out.push_back(ind + p + "l32_" + cs + " = extractvalue %dx.types.ResRet.i32 " + p + "lo" + cs + ", 0");
            out.push_back(ind + p + "h32_" + cs + " = extractvalue %dx.types.ResRet.i32 " + p + "hi" + cs + ", 0");
            out.push_back(ind + p + "l64_" + cs + " = zext i32 " + p + "l32_" + cs + " to i64");
            out.push_back(ind + p + "h64_" + cs + " = zext i32 " + p + "h32_" + cs + " to i64");
            out.push_back(ind + p + "sh_" + cs + " = shl i64 " + p + "h64_" + cs + ", 32");
            out.push_back(ind + p + "v64_" + cs + " = or i64 " + p + "l64_" + cs + ", " + p + "sh_" + cs);
            std::string val = p + "v64_" + cs;
            if (suf == "f64") {
              val = p + "f64_" + cs;
              out.push_back(ind + val + " = bitcast i64 " + p + "v64_" + cs + " to double");
            }
            const std::string nxt = (k + 1 == lanes.size()) ? dst : (p + "ins" + cs);
            out.push_back(ind + nxt + " = insertvalue " + rty + " " + cur + ", " + ety + " " + val + ", " + cs);
            cur = nxt;
          }
        } else {
          const uint32_t step = (suf == "i16" || suf == "f16") ? 2u : 4u;
          const uint32_t na = std::max<uint32_t>(1u, std::min<uint32_t>(align, step));
          for (size_t k = 0; k < lanes.size(); k++) {
            const int c = lanes[k];
            const std::string cs = std::to_string(c);
            std::string ac = addr;
            if (c > 0) {
              ac = p + "a" + cs;
              out.push_back(ind + ac + " = add i32 " + addr + ", " + std::to_string((uint32_t)c * step));
            }
            out.push_back(ind + p + "ld" + cs + " = call " + rty + " @dx.op.rawBufferLoad." + suf +
                          "(i32 139, %dx.types.Handle " + h + ", i32 " + ac + ", i32 undef, i8 1, i32 " +
                          std::to_string(na) + ")");
            out.push_back(ind + p + "v" + cs + " = extractvalue " + rty + " " + p + "ld" + cs + ", 0");
            const std::string nxt = (k + 1 == lanes.size()) ? dst : (p + "ins" + cs);
            out.push_back(ind + nxt + " = insertvalue " + rty + " " + cur + ", " + ety + " " + p + "v" + cs + ", " + cs);
            cur = nxt;
          }
        }
        count++;
        continue;
      }
    }
    out.push_back(l);
  }

  if (!count) return 0;
  if (need_rbl_i32) {
    const std::string attr = find_rls_attr(out, "@dx.op.rawBufferLoad.", "#0");
    ensure_rls_type(out, "%dx.types.ResRet.i32", "%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }");
    ensure_rls_decl(out, "declare %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(",
                    "declare %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32, %dx.types.Handle, i32, i32, i8, i32) " + attr);
  }
  ir = join_rls_lines(out);
  return count;
}

}
