#include "dxil_cmp_sample.hpp"

#include <algorithm>
#include <cctype>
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

thread_local const d3dmtl_static_sampler *g_tls_samplers = nullptr;
thread_local size_t g_tls_num_samplers = 0;

std::string strip_ir_comment(const std::string &line) {
  bool in_str = false;
  for (size_t i = 0; i < line.size(); i++) {
    if (line[i] == '"' && (i == 0 || line[i - 1] != '\\')) in_str = !in_str;
    else if (line[i] == ';' && !in_str) return line.substr(0, i);
  }
  return line;
}

std::string trim_str(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_args_top(const std::string &s) {
  std::vector<std::string> out;
  int d = 0;
  size_t start = 0;
  for (size_t i = 0; i < s.size(); i++) {
    char c = s[i];
    if (c == '(' || c == '{' || c == '[' || c == '<') d++;
    else if (c == ')' || c == '}' || c == ']' || c == '>') d--;
    else if (c == ',' && d == 0) {
      out.push_back(trim_str(s.substr(start, i - start)));
      start = i + 1;
    }
  }
  if (start <= s.size()) out.push_back(trim_str(s.substr(start)));
  return out;
}

std::string strip_type_prefix(const std::string &arg) {
  std::string t = trim_str(arg);
  size_t sp = t.rfind(' ');
  if (sp != std::string::npos) return t.substr(sp + 1);
  return t;
}

int max_attr_group_id(const std::string &ir) {
  int m = 0;
  static const std::regex re(R"(attributes #(\d+) =)");
  for (std::sregex_iterator it(ir.begin(), ir.end(), re), end; it != end; ++it)
    m = std::max(m, std::stoi((*it)[1].str()));
  return m;
}

struct SamplerBindingInfo {
  uint32_t range_id = 0;
  uint32_t space = 0;
  uint32_t reg = 0;
  uint32_t range_size = 1;
  uint32_t kind = 0;
  std::string md_node;
};

const d3dmtl_static_sampler *find_static_sampler(uint32_t reg, uint32_t space) {
  for (size_t i = 0; i < g_tls_num_samplers; i++) {
    if (g_tls_samplers[i].shader_register == reg && g_tls_samplers[i].register_space == space)
      return &g_tls_samplers[i];
  }
  return nullptr;
}

const char *fcmp_pred_for(uint32_t cmp_func) {
  switch (cmp_func) {
  case 2: return "olt";
  case 3: return "oeq";
  case 4: return "ole";
  case 5: return "ogt";
  case 6: return "une";
  case 7: return "oge";
  default: return nullptr;
  }
}

void emit_denorm_flush(std::vector<std::string> &out, const std::string &val, const std::string &pfx,
                       std::string &res_name) {
  std::string bi = pfx + "_bi";
  std::string ab = pfx + "_ab";
  std::string dn = pfx + "_dn";
  std::string sg = pfx + "_sg";
  std::string si = pfx + "_si";
  res_name = pfx + "_fl";
  out.push_back("  " + bi + " = bitcast float " + val + " to i32");
  out.push_back("  " + ab + " = and i32 " + bi + ", 2147483647");
  out.push_back("  " + dn + " = icmp ult i32 " + ab + ", 8388608");
  out.push_back("  " + sg + " = and i32 " + bi + ", -2147483648");
  out.push_back("  " + si + " = select i1 " + dn + ", i32 " + sg + ", i32 " + bi);
  out.push_back("  " + res_name + " = bitcast i32 " + si + " to float");
}

void emit_cmp_result(std::vector<std::string> &out, uint32_t cmp_func, const std::string &ref_fl,
                     const std::string &tex_fl, const std::string &bound_i1, const std::string &pfx,
                     std::string &out_f) {
  out_f = pfx + "_rf";
  if (cmp_func == 1) {
    out.push_back("  " + out_f + " = select i1 false, float 1.000000e+00, float 0.000000e+00");
    return;
  }
  if (cmp_func == 8) {
    out.push_back("  " + out_f + " = select i1 " + bound_i1 + ", float 1.000000e+00, float 0.000000e+00");
    return;
  }
  const char *pred = fcmp_pred_for(cmp_func);
  std::string c = pfx + "_c";
  std::string m = pfx + "_m";
  out.push_back("  " + c + " = fcmp " + pred + " float " + ref_fl + ", " + tex_fl);
  out.push_back("  " + m + " = and i1 " + bound_i1 + ", " + c);
  out.push_back("  " + out_f + " = select i1 " + m + ", float 1.000000e+00, float 0.000000e+00");
}

int rewrite_cmp_sample_ir(std::string &ir, std::string &err) {
  (void)err;
  if (!g_tls_samplers || g_tls_num_samplers == 0) return 0;
  const bool is_cs = ir.find("!\"cs\", i32 ") != std::string::npos;
  if (ir.find("@dx.op.textureGatherCmp.f32") == std::string::npos &&
      ir.find("@dx.op.sampleCmpLevelZero.f32") == std::string::npos &&
      (!is_cs || ir.find("@dx.op.sampleCmp.f32") == std::string::npos))
    return 0;

  std::map<std::string, std::string> md_defs;
  {
    static const std::regex md_re(R"(^(!\d+)\s*=\s*(.+)$)");
    size_t a = 0;
    while (a <= ir.size()) {
      size_t b = ir.find('\n', a);
      if (b == std::string::npos) b = ir.size();
      std::string line = trim_str(strip_ir_comment(ir.substr(a, b - a)));
      std::smatch m;
      if (std::regex_match(line, m, md_re)) md_defs[m[1].str()] = m[2].str();
      if (b == ir.size()) break;
      a = b + 1;
    }
  }

  std::map<uint32_t, SamplerBindingInfo> sampler_ranges;
  {
    static const std::regex res_re(R"(!dx\.resources\s*=\s*!\{(!\d+)\})");
    std::smatch m;
    if (std::regex_search(ir, m, res_re)) {
      auto it = md_defs.find(m[1].str());
      if (it != md_defs.end()) {
        std::string body = it->second;
        size_t l = body.find('{'), r = body.rfind('}');
        if (l != std::string::npos && r != std::string::npos && r > l) {
          auto parts = split_args_top(body.substr(l + 1, r - l - 1));
          if (parts.size() >= 4 && parts[3] != "null") {
            auto sit = md_defs.find(parts[3]);
            if (sit != md_defs.end()) {
              std::string sb = sit->second;
              size_t sl = sb.find('{'), sr = sb.rfind('}');
              if (sl != std::string::npos && sr != std::string::npos && sr > sl) {
                auto snodes = split_args_top(sb.substr(sl + 1, sr - sl - 1));
                for (const auto &sn : snodes) {
                  auto dit = md_defs.find(sn);
                  if (dit == md_defs.end()) continue;
                  std::string db = dit->second;
                  size_t dl = db.find('{'), dr = db.rfind('}');
                  if (dl == std::string::npos || dr == std::string::npos || dr <= dl) continue;
                  auto fields = split_args_top(db.substr(dl + 1, dr - dl - 1));
                  if (fields.size() >= 7) {
                    SamplerBindingInfo info;
                    info.range_id = (uint32_t)std::stoul(strip_type_prefix(fields[0]));
                    info.space = (uint32_t)std::stoul(strip_type_prefix(fields[3]));
                    info.reg = (uint32_t)std::stoul(strip_type_prefix(fields[4]));
                    info.range_size = (uint32_t)std::stoul(strip_type_prefix(fields[5]));
                    info.kind = (uint32_t)std::stoul(strip_type_prefix(fields[6]));
                    info.md_node = sn;
                    sampler_ranges[info.range_id] = info;
                  }
                }
              }
            }
          }
        }
      }
    }
  }

  std::vector<std::string> lines;
  {
    size_t a = 0;
    while (a <= ir.size()) {
      size_t b = ir.find('\n', a);
      if (b == std::string::npos) b = ir.size();
      std::string line = ir.substr(a, b - a);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      lines.push_back(std::move(line));
      if (b == ir.size()) break;
      a = b + 1;
    }
  }

  struct HandleStaticSampler {
    const d3dmtl_static_sampler *ss = nullptr;
    std::string md_node;
  };
  std::map<std::string, HandleStaticSampler> smp_handles;
  static const std::regex ch_re(
      R"(^\s*(%[^\s=]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.Handle\s+@dx\.op\.createHandle\(i32 57,\s*i8 3,\s*i32 (\d+),\s*i32 (\d+),)");
  static const std::regex chb_re(
      R"(^\s*(%[^\s=]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.Handle\s+@dx\.op\.createHandleFromBinding\(i32 217,\s*%dx\.types\.ResBind\s*\{\s*i32 (\d+),\s*i32 -?\d+,\s*i32 (\d+),\s*i8 3\s*\},\s*i32 (\d+),)");
  static const std::regex ann_re(
      R"(^\s*(%[^\s=]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.Handle\s+@dx\.op\.annotateHandle\(i32 216,\s*%dx\.types\.Handle\s+(%[^\s,]+),)");

  for (const auto &raw_line : lines) {
    std::string line = strip_ir_comment(raw_line);
    std::smatch m;
    if (std::regex_search(line, m, ch_re)) {
      uint32_t rid = (uint32_t)std::stoul(m[2].str());
      uint32_t idx = (uint32_t)std::stoul(m[3].str());
      auto it = sampler_ranges.find(rid);
      if (it != sampler_ranges.end()) {
        const d3dmtl_static_sampler *ss = find_static_sampler(idx, it->second.space);
        if (ss && ss->comparison >= 1 && ss->comparison <= 8)
          smp_handles[m[1].str()] = {ss, it->second.md_node};
      }
    } else if (std::regex_search(line, m, chb_re)) {
      uint32_t space = (uint32_t)std::stoul(m[3].str());
      uint32_t idx = (uint32_t)std::stoul(m[4].str());
      const d3dmtl_static_sampler *ss = find_static_sampler(idx, space);
      if (ss && ss->comparison >= 1 && ss->comparison <= 8)
        smp_handles[m[1].str()] = {ss, ""};
    } else if (std::regex_search(line, m, ann_re)) {
      auto it = smp_handles.find(m[2].str());
      if (it != smp_handles.end()) smp_handles[m[1].str()] = it->second;
    }
  }
  if (smp_handles.empty()) return 0;

  static const std::regex gc_re(
      R"(^\s*(%[^\s=]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.ResRet\.f32\s+@dx\.op\.textureGatherCmp\.f32\(([^)]+)\))");
  static const std::regex sclz_re(
      R"(^\s*(%[^\s=]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.ResRet\.f32\s+@dx\.op\.sampleCmpLevelZero\.f32\(([^)]+)\))");
  static const std::regex sc_re(
      R"(^\s*(%[^\s=]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.ResRet\.f32\s+@dx\.op\.sampleCmp\.f32\(([^)]+)\))");

  int rewrites = 0;
  bool need_gather = false;
  bool need_sample_level = false;
  bool need_calc_lod = false;
  bool need_dims = false;
  std::set<std::string> rewritten_md_nodes;
  std::set<std::string> unrewritten_md_nodes;
  std::set<std::string> rewritten_handles;

  std::vector<std::string> out_lines;
  out_lines.reserve(lines.size() + 128);

  for (const auto &line : lines) {
    std::string clean = trim_str(strip_ir_comment(line));
    std::smatch m;
    if (std::regex_search(clean, m, gc_re)) {
      std::string dst = m[1].str();
      auto args = split_args_top(m[2].str());
      if (args.size() == 11) {
        std::string tex = strip_type_prefix(args[1]);
        std::string smp = strip_type_prefix(args[2]);
        std::string cmp_val = strip_type_prefix(args[10]);
        auto it = smp_handles.find(smp);
        if (it != smp_handles.end() && it->second.ss) {
          const uint32_t cmp_func = it->second.ss->comparison;
          std::string pfx = "%csmp_" + std::to_string(rewrites);
          std::string raw_res = pfx + "_g";
          std::string call_line = "  " + raw_res + " = call %dx.types.ResRet.f32 @dx.op.textureGather.f32(i32 73";
          for (size_t i = 1; i < 10; i++) call_line += ", " + args[i];
          call_line += ")";
          out_lines.push_back(call_line);

          std::string dim = pfx + "_dim";
          std::string dw = pfx + "_dw";
          std::string bnd = pfx + "_bnd";
          out_lines.push_back("  " + dim + " = call %dx.types.Dimensions @dx.op.getDimensions(i32 72, %dx.types.Handle " +
                              tex + ", i32 0)");
          out_lines.push_back("  " + dw + " = extractvalue %dx.types.Dimensions " + dim + ", 0");
          out_lines.push_back("  " + bnd + " = icmp ne i32 " + dw + ", 0");

          std::string ref_fl;
          emit_denorm_flush(out_lines, cmp_val, pfx + "_ref", ref_fl);

          std::string rf[4];
          for (int k = 0; k < 4; k++) {
            std::string tk = pfx + "_t" + std::to_string(k);
            out_lines.push_back("  " + tk + " = extractvalue %dx.types.ResRet.f32 " + raw_res + ", " + std::to_string(k));
            std::string tfl;
            emit_denorm_flush(out_lines, tk, pfx + "_tf" + std::to_string(k), tfl);
            emit_cmp_result(out_lines, cmp_func, ref_fl, tfl, bnd, pfx + "_k" + std::to_string(k), rf[k]);
          }
          std::string st = pfx + "_st";
          out_lines.push_back("  " + st + " = extractvalue %dx.types.ResRet.f32 " + raw_res + ", 4");
          out_lines.push_back("  " + pfx + "_p0 = insertvalue %dx.types.ResRet.f32 undef, float " + rf[0] + ", 0");
          out_lines.push_back("  " + pfx + "_p1 = insertvalue %dx.types.ResRet.f32 " + pfx + "_p0, float " + rf[1] + ", 1");
          out_lines.push_back("  " + pfx + "_p2 = insertvalue %dx.types.ResRet.f32 " + pfx + "_p1, float " + rf[2] + ", 2");
          out_lines.push_back("  " + pfx + "_p3 = insertvalue %dx.types.ResRet.f32 " + pfx + "_p2, float " + rf[3] + ", 3");
          out_lines.push_back("  " + dst + " = insertvalue %dx.types.ResRet.f32 " + pfx + "_p3, i32 " + st + ", 4");

          need_gather = true;
          need_dims = true;
          rewrites++;
          if (!it->second.md_node.empty()) rewritten_md_nodes.insert(it->second.md_node);
          rewritten_handles.insert(smp);
          continue;
        }
      }
    } else if (std::regex_search(clean, m, sclz_re)) {
      std::string dst = m[1].str();
      auto args = split_args_top(m[2].str());
      if (args.size() == 11) {
        std::string tex = strip_type_prefix(args[1]);
        std::string smp = strip_type_prefix(args[2]);
        std::string cmp_val = strip_type_prefix(args[10]);
        auto it = smp_handles.find(smp);
        if (it != smp_handles.end() && it->second.ss && it->second.ss->filter == 0x80u) {
          const uint32_t cmp_func = it->second.ss->comparison;
          std::string pfx = "%csmp_" + std::to_string(rewrites);
          std::string raw_res = pfx + "_s";
          std::string call_line = "  " + raw_res + " = call %dx.types.ResRet.f32 @dx.op.sampleLevel.f32(i32 62";
          for (size_t i = 1; i < 10; i++) call_line += ", " + args[i];
          call_line += ", float 0.000000e+00)";
          out_lines.push_back(call_line);

          std::string dim = pfx + "_dim";
          std::string dw = pfx + "_dw";
          std::string bnd = pfx + "_bnd";
          out_lines.push_back("  " + dim + " = call %dx.types.Dimensions @dx.op.getDimensions(i32 72, %dx.types.Handle " +
                              tex + ", i32 0)");
          out_lines.push_back("  " + dw + " = extractvalue %dx.types.Dimensions " + dim + ", 0");
          out_lines.push_back("  " + bnd + " = icmp ne i32 " + dw + ", 0");

          std::string ref_fl;
          emit_denorm_flush(out_lines, cmp_val, pfx + "_ref", ref_fl);
          std::string t0 = pfx + "_t0";
          out_lines.push_back("  " + t0 + " = extractvalue %dx.types.ResRet.f32 " + raw_res + ", 0");
          std::string tfl;
          emit_denorm_flush(out_lines, t0, pfx + "_tf0", tfl);
          std::string rf0;
          emit_cmp_result(out_lines, cmp_func, ref_fl, tfl, bnd, pfx + "_k0", rf0);
          std::string st = pfx + "_st";
          out_lines.push_back("  " + st + " = extractvalue %dx.types.ResRet.f32 " + raw_res + ", 4");
          out_lines.push_back("  " + pfx + "_p0 = insertvalue %dx.types.ResRet.f32 undef, float " + rf0 + ", 0");
          out_lines.push_back("  " + pfx + "_p1 = insertvalue %dx.types.ResRet.f32 " + pfx + "_p0, float 0.000000e+00, 1");
          out_lines.push_back("  " + pfx + "_p2 = insertvalue %dx.types.ResRet.f32 " + pfx + "_p1, float 0.000000e+00, 2");
          out_lines.push_back("  " + pfx + "_p3 = insertvalue %dx.types.ResRet.f32 " + pfx + "_p2, float 0.000000e+00, 3");
          out_lines.push_back("  " + dst + " = insertvalue %dx.types.ResRet.f32 " + pfx + "_p3, i32 " + st + ", 4");

          need_sample_level = true;
          need_dims = true;
          rewrites++;
          if (!it->second.md_node.empty()) rewritten_md_nodes.insert(it->second.md_node);
          rewritten_handles.insert(smp);
          continue;
        }
      }
    } else if (is_cs && std::regex_search(clean, m, sc_re)) {
      std::string dst = m[1].str();
      auto args = split_args_top(m[2].str());
      if (args.size() == 12) {
        std::string tex = strip_type_prefix(args[1]);
        std::string smp = strip_type_prefix(args[2]);
        std::string cmp_val = strip_type_prefix(args[10]);
        std::string clamp_val = strip_type_prefix(args[11]);
        auto it = smp_handles.find(smp);
        if (it != smp_handles.end() && it->second.ss && it->second.ss->filter == 0x80u) {
          const uint32_t cmp_func = it->second.ss->comparison;
          std::string pfx = "%csmp_" + std::to_string(rewrites);
          std::string lod_val = pfx + "_lod";
          out_lines.push_back("  " + lod_val + " = call float @dx.op.calculateLOD(i32 81, " +
                              args[1] + ", " + args[2] + ", " + args[3] + ", " + args[4] + ", " + args[5] + ", i1 true)");
          std::string use_lod = lod_val;
          if (clamp_val != "undef") {
            std::string lc = pfx + "_lc";
            std::string ls = pfx + "_ls";
            out_lines.push_back("  " + lc + " = fcmp ogt float " + lod_val + ", " + clamp_val);
            out_lines.push_back("  " + ls + " = select i1 " + lc + ", float " + lod_val + ", float " + clamp_val);
            use_lod = ls;
          }
          std::string raw_res = pfx + "_s";
          std::string call_line = "  " + raw_res + " = call %dx.types.ResRet.f32 @dx.op.sampleLevel.f32(i32 62";
          for (size_t i = 1; i < 10; i++) call_line += ", " + args[i];
          call_line += ", float " + use_lod + ")";
          out_lines.push_back(call_line);

          std::string dim = pfx + "_dim";
          std::string dw = pfx + "_dw";
          std::string bnd = pfx + "_bnd";
          out_lines.push_back("  " + dim + " = call %dx.types.Dimensions @dx.op.getDimensions(i32 72, %dx.types.Handle " +
                              tex + ", i32 0)");
          out_lines.push_back("  " + dw + " = extractvalue %dx.types.Dimensions " + dim + ", 0");
          out_lines.push_back("  " + bnd + " = icmp ne i32 " + dw + ", 0");

          std::string ref_fl;
          emit_denorm_flush(out_lines, cmp_val, pfx + "_ref", ref_fl);
          std::string t0 = pfx + "_t0";
          out_lines.push_back("  " + t0 + " = extractvalue %dx.types.ResRet.f32 " + raw_res + ", 0");
          std::string tfl;
          emit_denorm_flush(out_lines, t0, pfx + "_tf0", tfl);
          std::string rf0;
          emit_cmp_result(out_lines, cmp_func, ref_fl, tfl, bnd, pfx + "_k0", rf0);
          std::string st = pfx + "_st";
          out_lines.push_back("  " + st + " = extractvalue %dx.types.ResRet.f32 " + raw_res + ", 4");
          out_lines.push_back("  " + pfx + "_p0 = insertvalue %dx.types.ResRet.f32 undef, float " + rf0 + ", 0");
          out_lines.push_back("  " + pfx + "_p1 = insertvalue %dx.types.ResRet.f32 " + pfx + "_p0, float 0.000000e+00, 1");
          out_lines.push_back("  " + pfx + "_p2 = insertvalue %dx.types.ResRet.f32 " + pfx + "_p1, float 0.000000e+00, 2");
          out_lines.push_back("  " + pfx + "_p3 = insertvalue %dx.types.ResRet.f32 " + pfx + "_p2, float 0.000000e+00, 3");
          out_lines.push_back("  " + dst + " = insertvalue %dx.types.ResRet.f32 " + pfx + "_p3, i32 " + st + ", 4");

          need_calc_lod = true;
          need_sample_level = true;
          need_dims = true;
          rewrites++;
          if (!it->second.md_node.empty()) rewritten_md_nodes.insert(it->second.md_node);
          rewritten_handles.insert(smp);
          continue;
        }
      }
    }

    if (line.find("@dx.op.sampleCmp") != std::string::npos || line.find("@dx.op.textureGatherCmp") != std::string::npos) {
      for (const auto &kv : smp_handles) {
        if (!kv.second.md_node.empty() && line.find(kv.first) != std::string::npos)
          unrewritten_md_nodes.insert(kv.second.md_node);
      }
    }
    out_lines.push_back(line);
  }

  if (rewrites == 0) return 0;

  for (const auto &u : unrewritten_md_nodes) rewritten_md_nodes.erase(u);

  for (auto &line : out_lines) {
    for (const auto &mn : rewritten_md_nodes) {
      std::string pfx = mn + " = !{";
      if (line.rfind(pfx, 0) == 0) {
        size_t pos = line.rfind(", i32 1, ");
        if (pos != std::string::npos) line.replace(pos, 9, ", i32 0, ");
      }
    }
    if (line.find("@dx.op.annotateHandle") != std::string::npos && line.find("i32 32782") != std::string::npos) {
      for (const auto &h : rewritten_handles) {
        if (line.find(h + " =") != std::string::npos) {
          size_t pos = line.find("i32 32782");
          if (pos != std::string::npos) line.replace(pos, 9, "i32 14");
        }
      }
    }
  }

  std::string joined;
  joined.reserve(ir.size() + 4096);
  for (size_t i = 0; i < out_lines.size(); i++) {
    joined += out_lines[i];
    if (i + 1 < out_lines.size()) joined += '\n';
  }

  if (need_dims && joined.find("%dx.types.Dimensions = type") == std::string::npos) {
    size_t at = joined.find("%dx.types.ResRet.f32 = type");
    if (at == std::string::npos) at = joined.find("\ndefine ");
    if (at != std::string::npos)
      joined.insert(at, "%dx.types.Dimensions = type { i32, i32, i32, i32 }\n");
  }

  int attr_ro = max_attr_group_id(joined) + 1;
  std::string decls;
  if (need_dims && joined.find("declare %dx.types.Dimensions @dx.op.getDimensions(") == std::string::npos)
    decls += "declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32) #" + std::to_string(attr_ro) + "\n";
  if (need_gather && joined.find("declare %dx.types.ResRet.f32 @dx.op.textureGather.f32(") == std::string::npos)
    decls += "declare %dx.types.ResRet.f32 @dx.op.textureGather.f32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32) #" +
             std::to_string(attr_ro) + "\n";
  if (need_sample_level && joined.find("declare %dx.types.ResRet.f32 @dx.op.sampleLevel.f32(") == std::string::npos)
    decls += "declare %dx.types.ResRet.f32 @dx.op.sampleLevel.f32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32, float) #" +
             std::to_string(attr_ro) + "\n";
  if (need_calc_lod && joined.find("declare float @dx.op.calculateLOD(") == std::string::npos)
    decls += "declare float @dx.op.calculateLOD(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, i1) #" +
             std::to_string(attr_ro) + "\n";

  if (!decls.empty()) {
    decls += "attributes #" + std::to_string(attr_ro) + " = { nounwind readonly }\n";
    size_t at = joined.find("\nattributes #");
    if (at == std::string::npos) at = joined.find("\n!");
    if (at != std::string::npos) joined.insert(at + 1, decls);
    else joined += "\n" + decls;
  }

  ir = std::move(joined);
  return rewrites;
}

}

bool dxil_needs_cmp_sample_lowering(const void *code, size_t size, const d3dmtl_static_sampler *samplers,
                                    size_t num_samplers) {
  if (!code || size < 32 || !samplers || num_samplers == 0) return false;
  for (size_t i = 0; i < num_samplers; i++) {
    if (samplers[i].comparison >= 1 && samplers[i].comparison <= 8) return true;
  }
  return false;
}

bool dxil_lower_cmp_sample(const void *code, size_t size, const d3dmtl_static_sampler *samplers,
                           size_t num_samplers, std::vector<uint8_t> *out, int *replaced, std::string &err) {
  if (replaced) *replaced = 0;
  if (!dxil_needs_cmp_sample_lowering(code, size, samplers, num_samplers)) return true;
  g_tls_samplers = samplers;
  g_tls_num_samplers = num_samplers;
  bool ok = dxil_transform_ir(code, size, out, replaced, err, rewrite_cmp_sample_ir, "D3D12MTL_DUMP_CMPSMP_IR");
  g_tls_samplers = nullptr;
  g_tls_num_samplers = 0;
  return ok;
}

}
