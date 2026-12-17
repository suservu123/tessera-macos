#include "dxil_psout_cast.hpp"

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <regex>
#include <string>
#include <unordered_map>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);

namespace {

struct PsOutCastCfg {
  uint8_t rt_kinds[8] = {};
  bool dual_source = false;
  bool alpha_to_coverage = false;
};

thread_local const PsOutCastCfg *g_poc_cfg = nullptr;

std::vector<std::string> split_poc_lines(const std::string &s) {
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

std::string join_poc_lines(const std::vector<std::string> &v) {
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

std::string trim_poc(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_poc_md(const std::string &body) {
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
        fields.push_back(trim_poc(body.substr(start, i - start)));
        start = i + 1;
      }
    }
  }
  if (start <= body.size()) fields.push_back(trim_poc(body.substr(start)));
  return fields;
}

int parse_poc_md_ref(const std::string &s) {
  size_t p = s.find('!');
  if (p == std::string::npos || p + 1 >= s.size() || s[p + 1] < '0' || s[p + 1] > '9') return -1;
  return std::atoi(s.c_str() + p + 1);
}

int parse_poc_int(const std::string &s, int def = 0) {
  size_t p = s.find_last_of(' ');
  const char *c = (p == std::string::npos) ? s.c_str() : s.c_str() + p + 1;
  if ((*c >= '0' && *c <= '9') || *c == '-') return std::atoi(c);
  return def;
}

bool is_sv_target_name(const std::string &f) {
  std::string lo;
  for (char c : f) lo.push_back((c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c);
  return lo.find("!\"sv_target\"") != std::string::npos;
}

struct OutCastInfo {
  bool src_float = false;
  bool dst_float = false;
  int want_ct = 0;
};

int rewrite_psout_cast_ir(std::string &ir, std::string &err) {
  const PsOutCastCfg *cfg = g_poc_cfg;
  if (!cfg) return 0;

  auto lines = split_poc_lines(ir);
  std::unordered_map<int, std::string> md_body;
  std::unordered_map<int, size_t> md_line;
  int ep_list_id = -1;
  static const std::regex md_def_re(R"(^!(\d+)\s*=\s*!\{(.*)\}\s*$)");
  static const std::regex ep_re(R"(^!dx\.entryPoints\s*=\s*!\{!(\d+)\}\s*$)");

  bool has_decl_i32 = false;
  bool has_decl_f32 = false;
  bool has_decl_discard = false;

  for (size_t i = 0; i < lines.size(); i++) {
    const std::string &l = lines[i];
    std::smatch m;
    if (l.find("declare void @dx.op.storeOutput.i32(") != std::string::npos) has_decl_i32 = true;
    else if (l.find("declare void @dx.op.storeOutput.f32(") != std::string::npos) has_decl_f32 = true;
    else if (l.find("declare void @dx.op.discard(") != std::string::npos) has_decl_discard = true;
    else if (l.rfind("!dx.entryPoints", 0) == 0 && std::regex_match(l, m, ep_re)) {
      ep_list_id = std::atoi(m[1].str().c_str());
    } else if (!l.empty() && l[0] == '!' && std::regex_match(l, m, md_def_re)) {
      int id = std::atoi(m[1].str().c_str());
      md_body[id] = m[2].str();
      md_line[id] = i;
    }
  }

  if (ep_list_id < 0 || !md_body.count(ep_list_id)) return 0;
  auto epf = split_poc_md(md_body[ep_list_id]);
  if (epf.size() < 3) return 0;
  int sig_id = parse_poc_md_ref(epf[2]);
  if (sig_id < 0 || !md_body.count(sig_id)) return 0;
  auto sigf = split_poc_md(md_body[sig_id]);
  if (sigf.size() < 2) return 0;
  int out_list_id = parse_poc_md_ref(sigf[1]);
  if (out_list_id < 0 || !md_body.count(out_list_id)) return 0;

  auto orefs = split_poc_md(md_body[out_list_id]);
  std::unordered_map<int, OutCastInfo> cast_map;
  std::unordered_map<int, int> md_ct_patch;
  bool has_sv_cov = false;
  int t0_out_id = -1;
  bool t0_has_alpha = false;

  for (const auto &r : orefs) {
    int oid = parse_poc_md_ref(r);
    if (oid < 0 || !md_body.count(oid)) continue;
    auto of = split_poc_md(md_body[oid]);
    if (of.size() < 9) continue;
    int elem_id = parse_poc_int(of[0], -1);
    int orig_ct = parse_poc_int(of[2], 0);
    int sys_val = parse_poc_int(of[3], 0);
    if (sys_val == 14) {
      has_sv_cov = true;
      continue;
    }
    if (sys_val != 16 && !is_sv_target_name(of[1])) continue;
    int slot = parse_poc_int(of[8], -1);
    int idx_md = parse_poc_md_ref(of[4]);
    if (idx_md >= 0 && md_body.count(idx_md)) {
      auto idxf = split_poc_md(md_body[idx_md]);
      if (!idxf.empty()) slot = parse_poc_int(idxf[0], slot);
    }
    if (slot < 0 || slot >= 8) continue;
    int cols = parse_poc_int(of[7], 4);
    int start_col = of.size() >= 10 ? parse_poc_int(of[9], 0) : 0;
    if (slot == 0) {
      t0_out_id = elem_id;
      t0_has_alpha = (start_col <= 3 && start_col + cols > 3);
    }
    uint8_t wk = (cfg->dual_source && slot == 1) ? cfg->rt_kinds[0] : cfg->rt_kinds[slot];
    if (wk == 0) continue;
    int want_ct = (wk == 1) ? 9 : (wk == 2) ? 4 : 5;
    if (orig_ct != want_ct && (orig_ct == 4 || orig_ct == 5 || orig_ct == 9)) {
      md_ct_patch[oid] = want_ct;
      cast_map[elem_id] = {orig_ct == 9, want_ct == 9, want_ct};
    }
  }

  const bool need_a2c_guard = cfg->alpha_to_coverage && !has_sv_cov && t0_out_id >= 0 && t0_has_alpha &&
                              (cfg->rt_kinds[0] == 1 || cfg->rt_kinds[0] == 2 || cfg->rt_kinds[0] == 3);
  const bool a2c_int_rt = (cfg->rt_kinds[0] == 2 || cfg->rt_kinds[0] == 3);

  if (md_ct_patch.empty() && !need_a2c_guard) return 0;

  int count = 0;
  for (const auto &kv : md_ct_patch) {
    int oid = kv.first;
    auto of = split_poc_md(md_body[oid]);
    of[2] = "i8 " + std::to_string(kv.second);
    std::string rebuilt = "!" + std::to_string(oid) + " = !{";
    for (size_t i = 0; i < of.size(); i++) {
      if (i) rebuilt += ", ";
      rebuilt += of[i];
    }
    rebuilt += "}";
    lines[md_line[oid]] = rebuilt;
    count++;
  }

  static const std::regex store_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.storeOutput\.(f32|i32)\(i32\s+5,\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i8\s+(\d+),\s*(float|i32)\s+([^)]+)\)(.*)$)");

  std::vector<std::string> out;
  out.reserve(lines.size() + 64);
  int uid = 0;
  bool need_decl_i32 = false;
  bool need_decl_f32 = false;
  bool need_decl_discard = false;

  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("@dx.op.storeOutput.") != std::string::npos && std::regex_match(l, m, store_re)) {
      const std::string ind = m[1].str();
      const std::string suf = m[2].str();
      const int oid = std::atoi(m[3].str().c_str());
      const std::string row = trim_poc(m[4].str());
      const int col = std::atoi(m[5].str().c_str());
      const std::string ty = m[6].str();
      const std::string val = trim_poc(m[7].str());
      const std::string tail = m[8].str();

      if (need_a2c_guard && oid == t0_out_id && col == 3) {
        std::string fval = val;
        if (ty == "i32") {
          fval = "%__poca_" + std::to_string(++uid);
          out.push_back(ind + fval + " = bitcast i32 " + val + " to float");
        }
        const std::string k = "%__pock_" + std::to_string(++uid);
        if (a2c_int_rt) {
          out.push_back(ind + k + " = fcmp ule float " + fval + ", 0.000000e+00");
        } else {
          out.push_back(ind + k + " = fcmp uno float " + fval + ", " + fval);
        }
        out.push_back(ind + "call void @dx.op.discard(i32 82, i1 " + k + ")");
        need_decl_discard = true;
        count++;
      }

      auto cit = cast_map.find(oid);
      if (cit != cast_map.end() && cit->second.src_float != cit->second.dst_float) {
        const std::string cv = "%__poc_" + std::to_string(++uid);
        if (ty == "float" && !cit->second.dst_float) {
          out.push_back(ind + cv + " = bitcast float " + val + " to i32");
          out.push_back(ind + "call void @dx.op.storeOutput.i32(i32 5, i32 " + std::to_string(oid) +
                        ", i32 " + row + ", i8 " + std::to_string(col) + ", i32 " + cv + ")" + tail);
          need_decl_i32 = true;
          count++;
          continue;
        }
        if (ty == "i32" && cit->second.dst_float) {
          out.push_back(ind + cv + " = bitcast i32 " + val + " to float");
          out.push_back(ind + "call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(oid) +
                        ", i32 " + row + ", i8 " + std::to_string(col) + ", float " + cv + ")" + tail);
          need_decl_f32 = true;
          count++;
          continue;
        }
      }
    }
    out.push_back(l);
  }

  std::vector<std::string> extra_decls;
  if (need_decl_i32 && !has_decl_i32) extra_decls.push_back("declare void @dx.op.storeOutput.i32(i32, i32, i32, i8, i32)");
  if (need_decl_f32 && !has_decl_f32) extra_decls.push_back("declare void @dx.op.storeOutput.f32(i32, i32, i32, i8, float)");
  if (need_decl_discard && !has_decl_discard) extra_decls.push_back("declare void @dx.op.discard(i32, i1)");

  if (!extra_decls.empty()) {
    int max_attr = 10;
    static const std::regex attr_re(R"(attributes #(\d+) =)");
    for (const auto &l : out) {
      std::smatch am;
      if (std::regex_search(l, am, attr_re)) {
        int a = std::atoi(am[1].str().c_str());
        if (a > max_attr) max_attr = a;
      }
    }
    const std::string ag = "#" + std::to_string(max_attr + 1);
    for (auto &d : extra_decls) d += " " + ag;
    extra_decls.push_back("attributes " + ag + " = { nounwind }");
    size_t ins = out.size();
    for (size_t i = 0; i < out.size(); i++) {
      if (out[i].rfind("attributes #", 0) == 0 || (!out[i].empty() && out[i][0] == '!')) {
        ins = i;
        break;
      }
    }
    out.insert(out.begin() + (ptrdiff_t)ins, extra_decls.begin(), extra_decls.end());
  }

  if (count > 0) ir = join_poc_lines(out);
  return count;
}

uint64_t poc_hash_key(const void *code, size_t size, const PsOutCastCfg &cfg) {
  uint64_t h = 14695981039346656037ull;
  auto mix = [&](const void *p, size_t n) {
    const auto *b = static_cast<const uint8_t *>(p);
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
  };
  mix(code, size);
  mix(cfg.rt_kinds, 8);
  uint8_t fl = (cfg.dual_source ? 1u : 0u) | (cfg.alpha_to_coverage ? 2u : 0u);
  mix(&fl, 1);
  return h;
}

bool psout_osg_needs_cast(const void *code, size_t size, const uint8_t rt_kinds[8], bool dual_source) {
  const auto *b = static_cast<const uint8_t *>(code);
  if (!b || size < 32 || memcmp(b, "DXBC", 4) != 0) return true;
  uint32_t nc = 0;
  memcpy(&nc, b + 28, 4);
  if (nc == 0 || nc > 64 || 32u + (size_t)nc * 4u > size) return true;
  bool found_osg = false;
  for (uint32_t i = 0; i < nc; i++) {
    uint32_t off = 0;
    memcpy(&off, b + 32 + i * 4u, 4);
    if ((size_t)off + 16u > size) continue;
    const bool is_osgn = memcmp(b + off, "OSGN", 4) == 0;
    const bool is_osg1 = memcmp(b + off, "OSG1", 4) == 0;
    if (!is_osgn && !is_osg1) continue;
    uint32_t csz = 0;
    memcpy(&csz, b + off + 4, 4);
    if ((size_t)off + 8u + csz > size || csz < 8u) continue;
    found_osg = true;
    const uint8_t *p = b + off + 8;
    uint32_t cnt = 0;
    memcpy(&cnt, p, 4);
    const uint32_t stride = is_osg1 ? 32u : 24u;
    if (8u + (size_t)cnt * stride > csz) return true;
    for (uint32_t e = 0; e < cnt; e++) {
      const uint8_t *ep = p + 8 + (size_t)e * stride;
      uint32_t name_off = 0, sem_idx = 0, sys_val = 0, comp_ty = 0;
      if (is_osg1) {
        memcpy(&name_off, ep + 4, 4);
        memcpy(&sem_idx, ep + 8, 4);
        memcpy(&sys_val, ep + 12, 4);
        memcpy(&comp_ty, ep + 16, 4);
      } else {
        memcpy(&name_off, ep + 0, 4);
        memcpy(&sem_idx, ep + 4, 4);
        memcpy(&sys_val, ep + 8, 4);
        memcpy(&comp_ty, ep + 12, 4);
      }
      if (sys_val != 64 && name_off >= csz) continue;
      if (sys_val != 64) {
        const char *nm = reinterpret_cast<const char *>(p + name_off);
        size_t max_len = csz - name_off;
        if (max_len < 9 || strncasecmp(nm, "SV_Target", 9) != 0 || (max_len > 9 && nm[9] != '\0')) continue;
      }
      if (sem_idx >= 8) continue;
      uint8_t wk = (dual_source && sem_idx == 1) ? rt_kinds[0] : rt_kinds[sem_idx];
      if (!wk) continue;
      uint8_t ok = (comp_ty == 3u || comp_ty == 6u) ? 1u : (comp_ty == 2u || comp_ty == 8u) ? 2u : (comp_ty == 1u || comp_ty == 7u) ? 3u : 0u;
      if (ok && ok != wk) return true;
    }
  }
  return false;
}

struct PocCacheEntry {
  std::vector<uint8_t> bytes;
  int replaced = 0;
};

}

bool dxil_ps_needs_out_cast(const void *code, size_t size, const uint8_t rt_kinds[8], bool dual_source) {
  if (!code || size < 32 || !rt_kinds) return false;
  bool any_rt = false;
  for (int i = 0; i < 8; i++) any_rt |= (rt_kinds[i] != 0);
  if (!any_rt) return false;
  return psout_osg_needs_cast(code, size, rt_kinds, dual_source);
}

bool dxil_patch_psout_cast(const void *code, size_t size, const uint8_t rt_kinds[8],
                           bool dual_source, bool alpha_to_coverage,
                           std::vector<uint8_t> *out, int *replaced, std::string &err) {
  if (replaced) *replaced = 0;
  if (!code || size < 32 || !rt_kinds || !out) return false;
  bool any_rt = false;
  for (int i = 0; i < 8; i++) any_rt |= (rt_kinds[i] != 0);
  if (!any_rt && !alpha_to_coverage) return true;
  if (!alpha_to_coverage && !psout_osg_needs_cast(code, size, rt_kinds, dual_source)) return true;

  PsOutCastCfg cfg;
  memcpy(cfg.rt_kinds, rt_kinds, 8);
  cfg.dual_source = dual_source;
  cfg.alpha_to_coverage = alpha_to_coverage;

  const uint64_t hk = poc_hash_key(code, size, cfg);
  static std::mutex mu;
  static std::unordered_map<uint64_t, PocCacheEntry> cache;
  {
    std::lock_guard<std::mutex> g(mu);
    auto it = cache.find(hk);
    if (it != cache.end()) {
      if (it->second.replaced > 0) *out = it->second.bytes;
      if (replaced) *replaced = it->second.replaced;
      return true;
    }
  }

  g_poc_cfg = &cfg;
  int rep = 0;
  bool ok = dxil_transform_ir(code, size, out, &rep, err, rewrite_psout_cast_ir, "D3D12MTL_DUMP_PSOUT_CAST");
  g_poc_cfg = nullptr;
  if (ok) {
    if (replaced) *replaced = rep;
    std::lock_guard<std::mutex> g(mu);
    if (cache.size() < 4096) {
      cache[hk] = {rep > 0 ? *out : std::vector<uint8_t>{}, rep};
    }
  }
  return ok;
}

}
