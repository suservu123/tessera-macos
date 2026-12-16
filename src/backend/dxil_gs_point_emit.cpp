#include "dxil_gs_point_emit.hpp"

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

std::vector<std::string> split_gpe_lines(const std::string &s) {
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

std::string join_gpe_lines(const std::vector<std::string> &v) {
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

std::string trim_gpe(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_gpe_md(const std::string &body) {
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
        fields.push_back(trim_gpe(body.substr(start, i - start)));
        start = i + 1;
      }
    }
  }
  if (start <= body.size()) fields.push_back(trim_gpe(body.substr(start)));
  return fields;
}

int parse_gpe_md_ref(const std::string &s) {
  size_t p = s.find('!');
  if (p == std::string::npos || p + 1 >= s.size() || s[p + 1] < '0' || s[p + 1] > '9') return -1;
  return std::atoi(s.c_str() + p + 1);
}

int parse_gpe_int(const std::string &s, int def = -1) {
  size_t p = s.find_last_of(' ');
  const char *c = (p == std::string::npos) ? s.c_str() : s.c_str() + p + 1;
  if ((*c >= '0' && *c <= '9') || *c == '-') return std::atoi(c);
  return def;
}

int rewrite_gs_point_emit_ir(std::string &ir, std::string &err) {
  (void)err;
  const bool has_emit = ir.find("@dx.op.emitStream") != std::string::npos;
  const bool has_emit_cut = ir.find("@dx.op.emitThenCutStream") != std::string::npos;
  if (!has_emit && !has_emit_cut) return 0;
  if (ir.find("@dx.op.storeOutput.f32") == std::string::npos) return 0;

  auto lines = split_gpe_lines(ir);
  std::unordered_map<int, std::string> md_body;
  int ep_list_id = -1;
  static const std::regex md_def_re(R"(^!(\d+)\s*=\s*!\{(.*)\}\s*$)");
  static const std::regex ep_re(R"(^!dx\.entryPoints\s*=\s*!\{!(\d+)\}\s*$)");
  for (const auto &l : lines) {
    std::smatch m;
    if (l.rfind("!dx.entryPoints", 0) == 0 && std::regex_match(l, m, ep_re)) {
      ep_list_id = std::atoi(m[1].str().c_str());
    } else if (!l.empty() && l[0] == '!' && std::regex_match(l, m, md_def_re)) {
      md_body[std::atoi(m[1].str().c_str())] = m[2].str();
    }
  }
  if (ep_list_id < 0 || !md_body.count(ep_list_id)) return 0;
  auto epf = split_gpe_md(md_body[ep_list_id]);
  if (epf.size() < 5) return 0;

  int prop_id = parse_gpe_md_ref(epf[4]);
  if (prop_id < 0 || !md_body.count(prop_id)) return 0;
  auto pf = split_gpe_md(md_body[prop_id]);
  int max_verts = -1, stream_mask = -1, out_topo = -1;
  for (size_t i = 0; i + 1 < pf.size(); i += 2) {
    if (parse_gpe_int(pf[i]) == 1) {
      int gs_id = parse_gpe_md_ref(pf[i + 1]);
      if (gs_id >= 0 && md_body.count(gs_id)) {
        auto gf = split_gpe_md(md_body[gs_id]);
        if (gf.size() >= 4) {
          max_verts = parse_gpe_int(gf[1]);
          stream_mask = parse_gpe_int(gf[2]);
          out_topo = parse_gpe_int(gf[3]);
        }
      }
      break;
    }
  }
  if (out_topo != 1 || stream_mask != 1 || max_verts < 1 || max_verts > 32) return 0;

  int sigs_id = parse_gpe_md_ref(epf[2]);
  if (sigs_id < 0 || !md_body.count(sigs_id)) return 0;
  auto sf = split_gpe_md(md_body[sigs_id]);
  if (sf.size() < 2) return 0;
  int out_sig_id = parse_gpe_md_ref(sf[1]);
  if (out_sig_id < 0 || !md_body.count(out_sig_id)) return 0;
  int pos_sig_id = -1;
  int pos_cols = 4;
  for (const auto &eref : split_gpe_md(md_body[out_sig_id])) {
    int eid = parse_gpe_md_ref(eref);
    if (eid < 0 || !md_body.count(eid)) continue;
    auto ef = split_gpe_md(md_body[eid]);
    if (ef.size() >= 8 && parse_gpe_int(ef[2]) == 9 && parse_gpe_int(ef[3]) == 3) {
      pos_sig_id = parse_gpe_int(ef[0]);
      pos_cols = parse_gpe_int(ef[7], 4);
      break;
    }
  }
  if (pos_sig_id < 0 || pos_cols < 4) return 0;

  std::string entry_name;
  {
    size_t at = epf[0].find('@');
    if (at != std::string::npos) {
      size_t end = epf[0].find_first_of(" \t,)", at + 1);
      entry_name = epf[0].substr(at, end == std::string::npos ? std::string::npos : end - at);
    }
  }
  if (entry_name.empty()) return 0;

  size_t def_line = lines.size(), end_line = lines.size(), pro_line = lines.size();
  for (size_t i = 0; i < lines.size(); i++) {
    if (lines[i].rfind("define ", 0) == 0 && lines[i].find(entry_name + "(") != std::string::npos) {
      def_line = i;
      for (size_t j = i + 1; j < lines.size(); j++) {
        if (lines[j] == "}") { end_line = j; break; }
        if (pro_line == lines.size() && !lines[j].empty() && lines[j][0] == ' ' &&
            lines[j].find(" = alloca ") == std::string::npos) {
          pro_line = j;
        }
      }
      break;
    }
  }
  if (def_line >= lines.size() || end_line >= lines.size() || pro_line >= end_line) return 0;

  static const std::regex emit_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.(emitStream|emitThenCutStream)\(i32\s+(97|99),\s*i8\s+0\)(.*)$)");
  static const std::regex ret_re(R"(^(\s*)ret\s+void\s*(?:;.*)?$)");

  int emit_count = 0;
  int ret_count = 0;
  bool has_cf = false;
  for (size_t i = def_line; i < end_line; i++) {
    const std::string &l = lines[i];
    std::smatch sm;
    if (l.find("@dx.op.emit") != std::string::npos && std::regex_match(l, sm, emit_re)) emit_count++;
    if (l.find("ret void") != std::string::npos && std::regex_match(l, sm, ret_re)) ret_count++;
    if (l.find("  br ") != std::string::npos || l.find("  switch ") != std::string::npos) has_cf = true;
  }
  if (emit_count == 0 || ret_count == 0) return 0;
  if (!has_cf && emit_count == max_verts) return 0;

  const std::string emit_call = has_emit
      ? "call void @dx.op.emitStream(i32 97, i8 0)"
      : "call void @dx.op.emitThenCutStream(i32 99, i8 0)";

  std::vector<std::string> out;
  out.reserve(lines.size() + (size_t)(emit_count * 4 + ret_count * 16 + 16));
  int euid = 0, ruid = 0;

  for (size_t i = 0; i < lines.size(); i++) {
    if (i == pro_line) {
      out.push_back("  %__gpe_cnt = alloca i32");
      out.push_back("  store i32 0, i32* %__gpe_cnt");
    }
    const std::string &l = lines[i];
    if (i >= def_line && i < end_line) {
      std::smatch sm;
      if (l.find("@dx.op.emit") != std::string::npos && std::regex_match(l, sm, emit_re)) {
        const std::string ind = sm[1].str();
        const std::string id = std::to_string(++euid);
        out.push_back(ind + "%__gpe_c" + id + " = load i32, i32* %__gpe_cnt");
        out.push_back(ind + "%__gpe_n" + id + " = add i32 %__gpe_c" + id + ", 1");
        out.push_back(ind + "store i32 %__gpe_n" + id + ", i32* %__gpe_cnt");
        out.push_back(l);
        continue;
      }
      if (l.find("ret void") != std::string::npos && std::regex_match(l, sm, ret_re)) {
        const std::string ind = sm[1].str();
        const std::string id = std::to_string(++ruid);
        out.push_back(ind + "br label %__gpe_chk" + id);
        out.push_back("__gpe_chk" + id + ":");
        out.push_back(ind + "%__gpe_pv" + id + " = load i32, i32* %__gpe_cnt");
        out.push_back(ind + "%__gpe_pm" + id + " = icmp ult i32 %__gpe_pv" + id + ", " + std::to_string(max_verts));
        out.push_back(ind + "br i1 %__gpe_pm" + id + ", label %__gpe_do" + id + ", label %__gpe_end" + id);
        out.push_back("__gpe_do" + id + ":");
        const std::string sid = std::to_string(pos_sig_id);
        out.push_back(ind + "call void @dx.op.storeOutput.f32(i32 5, i32 " + sid + ", i32 0, i8 0, float 0x7FF8000000000000)");
        out.push_back(ind + "call void @dx.op.storeOutput.f32(i32 5, i32 " + sid + ", i32 0, i8 1, float 0x7FF8000000000000)");
        out.push_back(ind + "call void @dx.op.storeOutput.f32(i32 5, i32 " + sid + ", i32 0, i8 2, float 0x7FF8000000000000)");
        out.push_back(ind + "call void @dx.op.storeOutput.f32(i32 5, i32 " + sid + ", i32 0, i8 3, float 1.000000e+00)");
        out.push_back(ind + emit_call);
        out.push_back(ind + "%__gpe_pn" + id + " = add i32 %__gpe_pv" + id + ", 1");
        out.push_back(ind + "store i32 %__gpe_pn" + id + ", i32* %__gpe_cnt");
        out.push_back(ind + "br label %__gpe_chk" + id);
        out.push_back("__gpe_end" + id + ":");
        out.push_back(ind + "ret void");
        continue;
      }
    }
    out.push_back(l);
  }

  ir = join_gpe_lines(out);
  return ruid;
}

uint64_t gpe_hash(const void *code, size_t size) {
  uint64_t h = 14695981039346656037ull;
  const auto *b = static_cast<const uint8_t *>(code);
  for (size_t i = 0; i < size; i++) { h ^= b[i]; h *= 1099511628211ull; }
  return h;
}

struct GpeCache {
  std::vector<uint8_t> bytes;
  int replaced = 0;
};

}

bool dxil_patch_gs_point_emit(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err) {
  if (replaced) *replaced = 0;
  if (!code || size < 32 || !out) return false;
  const uint64_t hk = gpe_hash(code, size);
  static std::mutex mu;
  static std::unordered_map<uint64_t, GpeCache> cache;
  {
    std::lock_guard<std::mutex> g(mu);
    auto it = cache.find(hk);
    if (it != cache.end()) {
      if (it->second.replaced > 0) *out = it->second.bytes;
      if (replaced) *replaced = it->second.replaced;
      return true;
    }
  }
  int rep = 0;
  bool ok = dxil_transform_ir(code, size, out, &rep, err, rewrite_gs_point_emit_ir, "D3D12MTL_DUMP_GS_POINT_EMIT");
  if (ok) {
    if (replaced) *replaced = rep;
    std::lock_guard<std::mutex> g(mu);
    if (cache.size() < 2048) cache[hk] = {rep > 0 ? *out : std::vector<uint8_t>{}, rep};
  }
  return ok;
}

}
