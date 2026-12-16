#include "dxil_wave_helpers.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <regex>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);

namespace {

std::vector<std::string> split_wh_lines(const std::string &s) {
  std::vector<std::string> v;
  size_t a = 0;
  while (a <= s.size()) {
    size_t b = s.find('\n', a);
    if (b == std::string::npos) b = s.size();
    std::string ln(s, a, b - a);
    if (!ln.empty() && ln.back() == '\r') ln.pop_back();
    v.push_back(std::move(ln));
    if (b == s.size()) break;
    a = b + 1;
  }
  return v;
}

int rw_wave_helpers(std::string &ir, std::string &err) {
  if (ir.find("@dx.op.waveReadLaneFirst.") == std::string::npos) return 0;
  if (ir.find("\"waveops-include-helper-lanes\"") != std::string::npos) return 0;
  if (ir.find("!\"ps\", i32 ") == std::string::npos) return 0;

  static const std::regex sm_re(R"(^!\d+\s*=\s*!\{!\"ps\",\s*i32\s+(\d+),\s*i32\s+(\d+)\}\s*$)");
  static const std::regex wrlf_re(
      R"(^(\s*)(%[A-Za-z0-9_.$]+)\s*=\s*(?:tail\s+)?call\s+([A-Za-z0-9_]+)\s+@dx\.op\.waveReadLaneFirst\.([A-Za-z0-9_]+)\(i32\s+118,\s*([A-Za-z0-9_]+)\s+([^)]+)\).*$)");
  static const std::regex attr_re(R"(attributes #(\d+) =)");

  auto lines = split_wh_lines(ir);
  int sm_maj = 6, sm_min = 0;
  for (const auto &l : lines) {
    std::smatch m;
    if (std::regex_match(l, m, sm_re)) {
      sm_maj = std::atoi(m[1].str().c_str());
      sm_min = std::atoi(m[2].str().c_str());
      break;
    }
  }
  if (sm_maj < 6 || (sm_maj == 6 && sm_min < 6)) return 0;

  std::vector<std::string> out;
  out.reserve(lines.size() + 32);
  int count = 0;
  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("@dx.op.waveReadLaneFirst.") != std::string::npos && std::regex_match(l, m, wrlf_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string ty = m[3].str();
      const std::string suf = m[4].str();
      const std::string val = m[6].str();
      const std::string id = std::to_string(count++);
      out.push_back(ind + "%__d3dmtl_wh_f" + id + " = call " + ty + " @dx.op.waveReadLaneFirst." + suf +
                    "(i32 118, " + ty + " " + val + ")");
      out.push_back(ind + "%__d3dmtl_wh_h" + id + " = call i1 @dx.op.isHelperLane(i32 221)");
      out.push_back(ind + dst + " = select i1 %__d3dmtl_wh_h" + id + ", " + ty + " " + val + ", " + ty +
                    " %__d3dmtl_wh_f" + id);
      continue;
    }
    out.push_back(l);
  }
  if (count == 0) return 0;

  std::string text;
  text.reserve(ir.size() + 512);
  for (const auto &l : out) { text += l; text += '\n'; }

  if (text.find("declare i1 @dx.op.isHelperLane(") == std::string::npos) {
    int max_attr = 10;
    for (auto it = std::sregex_iterator(text.begin(), text.end(), attr_re); it != std::sregex_iterator(); ++it)
      max_attr = std::max(max_attr, std::stoi((*it)[1]));
    const std::string a_ro = "#" + std::to_string(max_attr + 1);
    std::string decl = "declare i1 @dx.op.isHelperLane(i32) " + a_ro + "\nattributes " + a_ro +
                       " = { nounwind readonly }\n";
    size_t at = text.find("\nattributes ");
    if (at == std::string::npos) at = text.find("\n!");
    if (at != std::string::npos) text.insert(at + 1, decl);
  }
  ir.swap(text);
  (void)err;
  return count;
}

}

bool dxil_patch_wave_helpers(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced,
                             std::string &err) {
  if (replaced) *replaced = 0;
  if (!code || size < 32) return true;
  const auto *b = static_cast<const uint8_t *>(code);
  auto has_tok = [](const uint8_t *buf, size_t len, const char *needle) {
    const size_t nlen = std::strlen(needle);
    if (!nlen || nlen > 30 || len < nlen) return false;
    for (size_t i = 0; i + nlen <= len; i++)
      if (buf[i] == (uint8_t)needle[0] && std::memcmp(buf + i, needle, nlen) == 0) return true;
    uint8_t codes[32];
    for (size_t i = 0; i < nlen; i++) {
      char c = needle[i];
      int v = (c >= 'a' && c <= 'z') ? (c - 'a') : (c >= 'A' && c <= 'Z') ? (26 + c - 'A') : (c >= '0' && c <= '9') ? (52 + c - '0') : (c == '.') ? 62 : (c == '_') ? 63 : -1;
      if (v < 0) return false;
      codes[i] = (uint8_t)v;
    }
    const size_t total_bits = nlen * 6;
    for (unsigned shift = 0; shift < 8; shift++) {
      const size_t span = (shift + total_bits + 7) / 8;
      if (span > len) continue;
      uint8_t pat[32] = {}, mask[32] = {};
      for (size_t i = 0; i < nlen; i++)
        for (unsigned bb = 0; bb < 6; bb++) {
          const size_t bp = shift + i * 6 + bb;
          mask[bp >> 3] |= (uint8_t)(1u << (bp & 7u));
          if (codes[i] & (1u << bb)) pat[bp >> 3] |= (uint8_t)(1u << (bp & 7u));
        }
      for (size_t pos = 0; pos + span <= len; pos++) {
        if ((buf[pos] & mask[0]) != pat[0]) continue;
        bool ok = true;
        for (size_t k = 1; k < span; k++) if ((buf[pos + k] & mask[k]) != pat[k]) { ok = false; break; }
        if (ok) return true;
      }
    }
    return false;
  };
  if (!has_tok(b, size, "waveReadLaneFirst")) return true;
  return dxil_transform_ir(code, size, out, replaced, err, rw_wave_helpers, "D3D12MTL_DUMP_WAVE_HELPERS");
}

}
