#include "dxil_vtx_norm.hpp"

#include <algorithm>
#include <cctype>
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

thread_local const std::vector<VtxNormSpec> *g_vtx_norm_specs = nullptr;

std::string upper_str(const std::string &s) {
  std::string r = s;
  for (char &c : r) c = (char)std::toupper((unsigned char)c);
  return r;
}

std::vector<std::string> split_vn_lines(const std::string &s) {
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

std::string join_vn_lines(const std::vector<std::string> &v) {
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

int rewrite_vtx_norm_ir(std::string &ir, std::string &) {
  if (!g_vtx_norm_specs || g_vtx_norm_specs->empty()) return 0;

  auto lines = split_vn_lines(ir);
  std::unordered_map<std::string, size_t> node;
  for (size_t i = 0; i < lines.size(); i++) {
    const std::string &l = lines[i];
    if (l.size() > 1 && l[0] == '!' && l[1] >= '0' && l[1] <= '9') {
      size_t sp = l.find(' ');
      node[l.substr(0, sp)] = i;
    }
  }

  std::string in_sig_list;
  for (const auto &l : lines) {
    if (l.rfind("!dx.entryPoints = !{", 0) == 0) {
      size_t a = l.find('{'), b = l.find('}', a);
      if (a != std::string::npos && b != std::string::npos) {
        std::string ep_id = l.substr(a + 1, b - a - 1);
        auto eit = node.find(ep_id);
        if (eit != node.end()) {
          static const std::regex ep_sig_re(R"(!\{[^,]+,\s*!"[^"]*",\s*(!\d+),)");
          std::smatch em;
          if (std::regex_search(lines[eit->second], em, ep_sig_re)) {
            auto sit = node.find(em[1].str());
            if (sit != node.end()) {
              static const std::regex s0_re(R"(!\{(!\d+),)");
              std::smatch sm;
              if (std::regex_search(lines[sit->second], sm, s0_re)) in_sig_list = sm[1].str();
            }
          }
        }
      }
      break;
    }
  }
  if (in_sig_list.empty() || !node.count(in_sig_list)) return 0;

  std::unordered_map<std::string, const VtxNormSpec *> spec_map;
  for (const auto &s : *g_vtx_norm_specs) {
    spec_map[upper_str(s.semantic) + "#" + std::to_string(s.semantic_index)] = &s;
  }

  std::map<int, const VtxNormSpec *> sig_spec;
  const std::string &sl = lines[node[in_sig_list]];
  static const std::regex ref_re(R"(!\d+)");
  static const std::regex elem_re(R"re(^!\d+\s*=\s*!\{i32\s+(\d+),\s*!"([^"]+)",\s*i8\s+(\d+),\s*i8\s+(\d+),\s*(!\d+),)re");
  static const std::regex idx_re(R"(\{i32\s+(\d+)\})");
  for (std::sregex_iterator ri(sl.begin(), sl.end(), ref_re), end; ri != end; ++ri) {
    if (ri->str() == in_sig_list) continue;
    auto eit = node.find(ri->str());
    if (eit == node.end()) continue;
    std::smatch em;
    if (!std::regex_search(lines[eit->second], em, elem_re)) continue;
    int sig_id = std::atoi(em[1].str().c_str());
    std::string sem = upper_str(em[2].str());
    int ct = std::atoi(em[3].str().c_str());
    uint32_t sem_idx = 0;
    auto iit = node.find(em[5].str());
    if (iit != node.end()) {
      std::smatch im;
      if (std::regex_search(lines[iit->second], im, idx_re)) sem_idx = (uint32_t)std::strtoul(im[1].str().c_str(), nullptr, 10);
    }
    auto sp = spec_map.find(sem + "#" + std::to_string(sem_idx));
    if (sp != spec_map.end()) {
      if ((sp->second->kind == 6 && (ct == 5 || ct == 4)) || (sp->second->kind != 6 && ct == 9))
        sig_spec[sig_id] = sp->second;
    }
  }
  if (sig_spec.empty()) return 0;

  static const std::regex ld_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+float\s+@dx\.op\.loadInput\.f32\(i32\s+4,\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i8\s+(\d+),\s*i32\s+([^)]+)\)(?:\s*;.*)?$)");
  static const std::regex ldi_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+i32\s+@dx\.op\.loadInput\.i32\(i32\s+4,\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i8\s+(\d+),\s*i32\s+([^)]+)\)(?:\s*;.*)?$)");

  int count = 0;
  int uid = 0;
  std::vector<std::string> out;
  out.reserve(lines.size() + 64);

  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("@dx.op.loadInput.i32(") != std::string::npos && std::regex_match(l, m, ldi_re)) {
      int sig_id = std::atoi(m[3].str().c_str());
      int col = std::atoi(m[5].str().c_str());
      auto sit = sig_spec.find(sig_id);
      if (sit != sig_spec.end() && sit->second->kind == 6 && col >= 0 && col < 4) {
        const std::string ind = m[1].str();
        const std::string dst = m[2].str();
        const std::string p = "%__vn_" + std::to_string(++uid) + "_";
        out.push_back(ind + p + "r = call i32 @dx.op.loadInput.i32(i32 4, i32 " + m[3].str() + ", i32 " + m[4].str() +
                      ", i8 0, i32 " + m[6].str() + ")");
        if (col == 0) {
          out.push_back(ind + dst + " = and i32 " + p + "r, 1023");
        } else if (col == 1) {
          out.push_back(ind + p + "s = lshr i32 " + p + "r, 10");
          out.push_back(ind + dst + " = and i32 " + p + "s, 1023");
        } else if (col == 2) {
          out.push_back(ind + p + "s = lshr i32 " + p + "r, 20");
          out.push_back(ind + dst + " = and i32 " + p + "s, 1023");
        } else {
          out.push_back(ind + dst + " = lshr i32 " + p + "r, 30");
        }
        count++;
        continue;
      }
    }
    if (l.find("@dx.op.loadInput.f32(") != std::string::npos && std::regex_match(l, m, ld_re)) {
      int sig_id = std::atoi(m[3].str().c_str());
      int col = std::atoi(m[5].str().c_str());
      auto sit = sig_spec.find(sig_id);
      if (sit != sig_spec.end() && sit->second->kind != 6 && col >= 0 && col < (int)sit->second->comps) {
        const VtxNormSpec *sp = sit->second;
        const std::string ind = m[1].str();
        const std::string dst = m[2].str();
        if (sp->kind == 5 && col == 3) {
          out.push_back(ind + dst + " = fadd float 0.000000e+00, 1.000000e+00");
          count++;
          continue;
        }
        int read_col = col;
        if (sp->bgra) {
          if (col == 0) read_col = 2;
          else if (col == 2) read_col = 0;
        }
        const std::string p = "%__vn_" + std::to_string(++uid) + "_";
        out.push_back(ind + p + "r = call float @dx.op.loadInput.f32(i32 4, i32 " + m[3].str() + ", i32 " + m[4].str() +
                      ", i8 " + std::to_string(read_col) + ", i32 " + m[6].str() + ")");
        if (sp->kind == 1) {
          out.push_back(ind + dst + " = fdiv float " + p + "r, 6.553500e+04");
        } else if (sp->kind == 2) {
          out.push_back(ind + p + "q = fdiv float " + p + "r, 3.276700e+04");
          out.push_back(ind + p + "c = fcmp olt float " + p + "q, -1.000000e+00");
          out.push_back(ind + dst + " = select i1 " + p + "c, float -1.000000e+00, float " + p + "q");
        } else if (sp->kind == 3 || sp->kind == 5) {
          out.push_back(ind + dst + " = fdiv float " + p + "r, 2.550000e+02");
        } else if (sp->kind == 4) {
          out.push_back(ind + p + "q = fdiv float " + p + "r, 1.270000e+02");
          out.push_back(ind + p + "c = fcmp olt float " + p + "q, -1.000000e+00");
          out.push_back(ind + dst + " = select i1 " + p + "c, float -1.000000e+00, float " + p + "q");
        } else {
          out.push_back(ind + dst + " = fadd float " + p + "r, 0.000000e+00");
        }
        count++;
        continue;
      }
    }
    out.push_back(l);
  }
  if (!count) return 0;
  ir = join_vn_lines(out);
  return count;
}

}

uint32_t vtx_norm_unorm_mtl_format(uint32_t mtl_vfmt, uint32_t dxgi_fmt, uint8_t *out_kind, uint8_t *out_comps,
                                   bool *out_bgra) {
  if (out_kind) *out_kind = 0;
  if (out_comps) *out_comps = 0;
  if (out_bgra) *out_bgra = false;
  auto ret = [&](uint32_t unorm, uint8_t k, uint8_t c, bool bgra = false) {
    if (out_kind) *out_kind = k;
    if (out_comps) *out_comps = c;
    if (out_bgra) *out_bgra = bgra;
    return unorm;
  };
  if (dxgi_fmt == 88u) return ret(3, 5, 4, true);
  if (dxgi_fmt == 25u) return ret(36, 6, 4, false);
  switch (mtl_vfmt) {
  case 51: return ret(49, 1, 1);
  case 19: return ret(13, 1, 2);
  case 20: return ret(14, 1, 3);
  case 21: return ret(15, 1, 4);
  case 52: return ret(50, 2, 1);
  case 22: return ret(16, 2, 2);
  case 23: return ret(17, 2, 3);
  case 24: return ret(18, 2, 4);
  case 47: return ret(45, 3, 1);
  case 7: return ret(1, 3, 2);
  case 8: return ret(2, 3, 3);
  case 9: return ret(3, 3, 4);
  case 48: return ret(46, 4, 1);
  case 10: return ret(4, 4, 2);
  case 11: return ret(5, 4, 3);
  case 12: return ret(6, 4, 4);
  case 42: return ret(3, 3, 4, true);
  default: return mtl_vfmt;
  }
}

bool dxil_emulate_vtx_norm(const void *code, size_t size, const std::vector<VtxNormSpec> &specs,
                           std::vector<uint8_t> *out, int *replaced, std::string &err) {
  if (specs.empty()) {
    if (replaced) *replaced = 0;
    return false;
  }
  g_vtx_norm_specs = &specs;
  bool ok = dxil_transform_ir(code, size, out, replaced, err, rewrite_vtx_norm_ir, "D3D12MTL_DUMP_VNORM_IR");
  g_vtx_norm_specs = nullptr;
  return ok;
}

}
