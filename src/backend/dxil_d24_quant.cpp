#include "dxil_d24_quant.hpp"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <regex>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);

namespace {

std::vector<std::string> split_d24_lines(const std::string &s) {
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

std::string join_d24_lines(const std::vector<std::string> &v) {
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

std::string trim_d24(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_d24_md(const std::string &body) {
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
        fields.push_back(trim_d24(body.substr(start, i - start)));
        start = i + 1;
      }
    }
  }
  if (start <= body.size()) fields.push_back(trim_d24(body.substr(start)));
  return fields;
}

std::string join_d24_md(const std::vector<std::string> &fields) {
  std::string r;
  for (size_t i = 0; i < fields.size(); i++) {
    if (i) r += ", ";
    r += fields[i];
  }
  return r;
}

int parse_d24_ref(const std::string &s) {
  size_t p = s.find('!');
  if (p == std::string::npos || p + 1 >= s.size() || s[p + 1] < '0' || s[p + 1] > '9') return -1;
  return std::atoi(s.c_str() + p + 1);
}

int parse_d24_int(const std::string &s, int def = 0) {
  size_t p = s.find_last_of(' ');
  const char *c = (p == std::string::npos) ? s.c_str() : s.c_str() + p + 1;
  if ((*c >= '0' && *c <= '9') || *c == '-') return std::atoi(c);
  return def;
}

void emit_d24_quant(std::vector<std::string> &out, const std::string &ind, const std::string &p,
                    const std::string &val, std::string &q_out) {
  out.push_back(ind + p + "gt0 = fcmp ogt float " + val + ", 0.000000e+00");
  out.push_back(ind + p + "lt1 = fcmp olt float " + val + ", 1.000000e+00");
  out.push_back(ind + p + "in01 = and i1 " + p + "gt0, " + p + "lt1");
  out.push_back(ind + p + "b = bitcast float " + val + " to i32");
  out.push_back(ind + p + "e0 = lshr i32 " + p + "b, 23");
  out.push_back(ind + p + "e = and i32 " + p + "e0, 255");
  out.push_back(ind + p + "m0 = and i32 " + p + "b, 8388607");
  out.push_back(ind + p + "m = or i32 " + p + "m0, 8388608");
  out.push_back(ind + p + "m64 = zext i32 " + p + "m to i64");
  out.push_back(ind + p + "pr = mul i64 " + p + "m64, 16777215");
  out.push_back(ind + p + "sh0 = sub i32 150, " + p + "e");
  out.push_back(ind + p + "sh1 = and i32 " + p + "sh0, 63");
  out.push_back(ind + p + "sh64 = zext i32 " + p + "sh1 to i64");
  out.push_back(ind + p + "shm1 = sub i64 " + p + "sh64, 1");
  out.push_back(ind + p + "hf = shl i64 1, " + p + "shm1");
  out.push_back(ind + p + "sm = add i64 " + p + "pr, " + p + "hf");
  out.push_back(ind + p + "q64 = lshr i64 " + p + "sm, " + p + "sh64");
  out.push_back(ind + p + "q32 = trunc i64 " + p + "q64 to i32");
  out.push_back(ind + p + "ov = icmp ugt i32 " + p + "q32, 16777215");
  out.push_back(ind + p + "u0 = select i1 " + p + "ov, i32 16777215, i32 " + p + "q32");
  out.push_back(ind + p + "ge = icmp uge i32 " + p + "e, 102");
  out.push_back(ind + p + "u24 = select i1 " + p + "ge, i32 " + p + "u0, i32 0");
  out.push_back(ind + p + "uf = uitofp i32 " + p + "u24 to float");
  out.push_back(ind + p + "qf = fdiv float " + p + "uf, 0x416FFFFFE0000000");
  out.push_back(ind + p + "res = select i1 " + p + "in01, float " + p + "qf, float " + val);
  q_out = p + "res";
}

int rewrite_ps_d24_ir(std::string &ir, std::string &) {
  auto lines = split_d24_lines(ir);
  std::map<int, std::string> md_body;
  std::map<int, size_t> md_line;
  int max_md = 0, ep_id = -1;
  static const std::regex node_re(R"(^!(\d+)\s*=\s*!\{(.*)\}\s*$)");
  static const std::regex ep_re(R"(^!dx\.entryPoints\s*=\s*!\{!(\d+)\})");
  static const std::regex attr_re(R"(^attributes\s+#(\d+)\s*=)");
  bool has_ld_f32 = false, has_st_f32 = false;
  int max_attr = 0;
  for (size_t i = 0; i < lines.size(); i++) {
    const auto &l = lines[i];
    std::smatch sm;
    if (l.rfind("!dx.entryPoints", 0) == 0 && std::regex_search(l, sm, ep_re)) ep_id = std::atoi(sm[1].str().c_str());
    else if (!l.empty() && l[0] == '!' && std::regex_match(l, sm, node_re)) {
      int id = std::atoi(sm[1].str().c_str());
      if (id > max_md) max_md = id;
      md_body[id] = sm[2].str();
      md_line[id] = i;
    } else if (l.rfind("declare ", 0) == 0) {
      if (l.find("@dx.op.loadInput.f32(") != std::string::npos) has_ld_f32 = true;
      if (l.find("@dx.op.storeOutput.f32(") != std::string::npos) has_st_f32 = true;
    } else if (l.rfind("attributes ", 0) == 0 && std::regex_search(l, sm, attr_re)) {
      max_attr = std::max(max_attr, std::atoi(sm[1].str().c_str()));
    }
  }
  if (ep_id < 0 || !md_body.count(ep_id)) return 0;
  auto epf = split_d24_md(md_body[ep_id]);
  if (epf.size() < 5) return 0;
  std::string entry_fn;
  size_t at = epf[0].find('@');
  if (at != std::string::npos) {
    size_t end = epf[0].find_first_of(" \t,)", at + 1);
    entry_fn = epf[0].substr(at, end == std::string::npos ? std::string::npos : end - at);
  }
  int sigs_id = parse_d24_ref(epf[2]);
  if (entry_fn.empty() || sigs_id < 0 || !md_body.count(sigs_id)) return 0;
  auto sigs = split_d24_md(md_body[sigs_id]);
  if (sigs.size() < 2) return 0;

  int prop_id = parse_d24_ref(epf[4]);
  bool early_z = false;
  if (prop_id >= 0 && md_body.count(prop_id)) {
    auto pf = split_d24_md(md_body[prop_id]);
    for (size_t i = 0; i + 1 < pf.size(); i += 2) {
      if (parse_d24_int(pf[i], -1) == 0) {
        size_t sp = pf[i + 1].find_last_of(' ');
        const char *c = (sp == std::string::npos) ? pf[i + 1].c_str() : pf[i + 1].c_str() + sp + 1;
        unsigned long long flags = std::strtoull(c, nullptr, 10);
        if (flags & 8ull) early_z = true;
      }
    }
  }

  int in_list_id = parse_d24_ref(sigs[0]);
  int out_list_id = parse_d24_ref(sigs[1]);
  int depth_sig = -1;
  int max_out_sig = -1;
  std::vector<std::string> out_refs;
  if (out_list_id >= 0 && md_body.count(out_list_id)) {
    for (const auto &tok : split_d24_md(md_body[out_list_id])) {
      int eid = parse_d24_ref(tok);
      if (eid < 0 || !md_body.count(eid)) continue;
      auto ef = split_d24_md(md_body[eid]);
      if (ef.size() < 10) continue;
      int sid = parse_d24_int(ef[0], -1);
      int sv = parse_d24_int(ef[3], 0);
      if (sid > max_out_sig) max_out_sig = sid;
      if (sv == 17 || sv == 18 || sv == 19) {
        depth_sig = sid;
        if (sv == 18 || sv == 19) {
          ef[1] = "!\"SV_Depth\"";
          ef[3] = "i8 17";
          lines[md_line[eid]] = "!" + std::to_string(eid) + " = !{" + join_d24_md(ef) + "}";
        }
      }
      out_refs.push_back("!" + std::to_string(eid));
    }
  }

  if (depth_sig < 0 && early_z) return 0;

  int next_md = max_md + 1;
  std::vector<std::string> new_md;
  int pos_sig = -1;
  bool synth_depth = (depth_sig < 0);
  if (synth_depth) {
    int max_in_sig = -1;
    int max_in_row = -1;
    std::vector<std::string> in_refs;
    if (in_list_id >= 0 && md_body.count(in_list_id)) {
      for (const auto &tok : split_d24_md(md_body[in_list_id])) {
        int eid = parse_d24_ref(tok);
        if (eid < 0 || !md_body.count(eid)) continue;
        auto ef = split_d24_md(md_body[eid]);
        if (ef.size() < 10) continue;
        int sid = parse_d24_int(ef[0], -1);
        int sv = parse_d24_int(ef[3], 0);
        int sr = parse_d24_int(ef[8], -1);
        int rows = parse_d24_int(ef[6], 1);
        if (sid > max_in_sig) max_in_sig = sid;
        if (sr >= 0) max_in_row = std::max(max_in_row, sr + rows - 1);
        if (sv == 3) pos_sig = sid;
        in_refs.push_back("!" + std::to_string(eid));
      }
    }
    if (pos_sig < 0) {
      pos_sig = ++max_in_sig;
      int idx0 = next_md++;
      new_md.push_back("!" + std::to_string(idx0) + " = !{i32 0}");
      int um = next_md++;
      new_md.push_back("!" + std::to_string(um) + " = !{i32 3, i32 4}");
      int em = next_md++;
      new_md.push_back("!" + std::to_string(em) + " = !{i32 " + std::to_string(pos_sig) +
                       ", !\"SV_Position\", i8 9, i8 3, !" + std::to_string(idx0) + ", i8 4, i32 1, i8 4, i32 " +
                       std::to_string(max_in_row + 1) + ", i8 0, !" + std::to_string(um) + "}");
      in_refs.push_back("!" + std::to_string(em));
      int nl = next_md++;
      new_md.push_back("!" + std::to_string(nl) + " = !{" + join_d24_md(in_refs) + "}");
      sigs[0] = "!" + std::to_string(nl);
    }
    depth_sig = ++max_out_sig;
    int didx = next_md++;
    new_md.push_back("!" + std::to_string(didx) + " = !{i32 0}");
    int dem = next_md++;
    new_md.push_back("!" + std::to_string(dem) + " = !{i32 " + std::to_string(depth_sig) +
                     ", !\"SV_Depth\", i8 9, i8 17, !" + std::to_string(didx) + ", i8 0, i32 1, i8 1, i32 -1, i8 -1, null}");
    out_refs.push_back("!" + std::to_string(dem));
    int onl = next_md++;
    new_md.push_back("!" + std::to_string(onl) + " = !{" + join_d24_md(out_refs) + "}");
    sigs[1] = "!" + std::to_string(onl);
    lines[md_line[sigs_id]] = "!" + std::to_string(sigs_id) + " = !{" + join_d24_md(sigs) + "}";
  }

  size_t def_line = lines.size(), end_line = lines.size();
  for (size_t i = 0; i < lines.size(); i++) {
    if (lines[i].rfind("define ", 0) == 0 && lines[i].find(entry_fn + "(") != std::string::npos) {
      def_line = i;
      for (size_t j = i + 1; j < lines.size(); j++) {
        if (lines[j] == "}") { end_line = j; break; }
      }
      break;
    }
  }
  if (def_line >= lines.size() || end_line >= lines.size()) return 0;

  static const std::regex st_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.storeOutput\.f32\(i32\s+5,\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i8\s+(\d+),\s*float\s+([^)]+)\)(.*)$)");
  std::vector<std::string> out_lines;
  out_lines.reserve(lines.size() + 64);
  int count = 0;
  int uid = 0;
  for (size_t i = 0; i < lines.size(); i++) {
    if (synth_depth && trim_d24(lines[i]).rfind("!dx.viewIdState = ", 0) == 0) continue;
    if (i > def_line && i < end_line) {
      if (!synth_depth && lines[i].find("@dx.op.storeOutput.f32(") != std::string::npos) {
        std::smatch sm;
        if (std::regex_match(lines[i], sm, st_re) && std::atoi(sm[2].str().c_str()) == depth_sig) {
          const std::string ind = sm[1].str();
          const std::string val = trim_d24(sm[5].str());
          std::string q;
          emit_d24_quant(out_lines, ind, "%__d24q_" + std::to_string(++uid) + "_", val, q);
          out_lines.push_back(ind + "call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(depth_sig) +
                              ", i32 " + trim_d24(sm[3].str()) + ", i8 " + sm[4].str() + ", float " + q + ")" + sm[6].str());
          count++;
          continue;
        }
      } else if (synth_depth && trim_d24(lines[i]) == "ret void") {
        size_t ws = 0;
        while (ws < lines[i].size() && (lines[i][ws] == ' ' || lines[i][ws] == '\t')) ws++;
        const std::string ind = lines[i].substr(0, ws);
        const std::string p = "%__d24s_" + std::to_string(++uid) + "_";
        out_lines.push_back(ind + p + "z = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(pos_sig) +
                            ", i32 0, i8 2, i32 undef)");
        std::string q;
        emit_d24_quant(out_lines, ind, p, p + "z", q);
        out_lines.push_back(ind + "call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(depth_sig) +
                            ", i32 0, i8 0, float " + q + ")");
        out_lines.push_back(lines[i]);
        count++;
        continue;
      }
    }
    out_lines.push_back(lines[i]);
  }
  if (!count) return 0;

  if (synth_depth) {
    std::string a_rn = "#" + std::to_string(++max_attr);
    std::string a_nw = "#" + std::to_string(++max_attr);
    std::vector<std::string> decls;
    if (!has_ld_f32) decls.push_back("declare float @dx.op.loadInput.f32(i32, i32, i32, i8, i32) " + a_rn);
    if (!has_st_f32) decls.push_back("declare void @dx.op.storeOutput.f32(i32, i32, i32, i8, float) " + a_nw);
    if (!decls.empty()) {
      size_t pos = out_lines.size();
      for (size_t i = 0; i < out_lines.size(); i++) {
        if (out_lines[i].rfind("attributes ", 0) == 0 || out_lines[i].rfind("!", 0) == 0) { pos = i; break; }
      }
      out_lines.insert(out_lines.begin() + (ptrdiff_t)pos, decls.begin(), decls.end());
      size_t apos = out_lines.size();
      for (size_t i = 0; i < out_lines.size(); i++) {
        if (out_lines[i].rfind("!", 0) == 0) { apos = i; break; }
      }
      out_lines.insert(out_lines.begin() + (ptrdiff_t)apos, "attributes " + a_rn + " = { nounwind readnone }");
      out_lines.insert(out_lines.begin() + (ptrdiff_t)apos, "attributes " + a_nw + " = { nounwind }");
    }
    for (const auto &nm : new_md) out_lines.push_back(nm);
  }
  ir = join_d24_lines(out_lines);
  return count;
}

}

bool dxil_ps_quantize_d24_depth(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced,
                                std::string &err) {
  if (replaced) *replaced = 0;
  if (!code || size < 32 || !out) return false;
  return dxil_transform_ir(code, size, out, replaced, err, rewrite_ps_d24_ir, "D3D12MTL_DUMP_D24_PS");
}

}
