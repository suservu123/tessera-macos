#include "dxil_gs_limit.hpp"

#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <regex>
#include <string>
#include <unordered_map>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);

namespace {

std::vector<std::string> split_gsl_lines(const std::string &s) {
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

std::string join_gsl_lines(const std::vector<std::string> &v) {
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

std::string trim_gsl(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_gsl_md(const std::string &body) {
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
        fields.push_back(trim_gsl(body.substr(start, i - start)));
        start = i + 1;
      }
    }
  }
  if (start <= body.size()) fields.push_back(trim_gsl(body.substr(start)));
  return fields;
}

int parse_gsl_md_ref(const std::string &s) {
  size_t p = s.find('!');
  if (p == std::string::npos || p + 1 >= s.size() || s[p + 1] < '0' || s[p + 1] > '9') return -1;
  return std::atoi(s.c_str() + p + 1);
}

int parse_gsl_int(const std::string &s, int def = 0) {
  size_t p = s.find_last_of(' ');
  const char *c = (p == std::string::npos) ? s.c_str() : s.c_str() + p + 1;
  if ((*c >= '0' && *c <= '9') || *c == '-') return std::atoi(c);
  return def;
}

int rewrite_gs_limit_ir(std::string &ir, std::string &err) {
  if (ir.find("@dx.op.emitStream") == std::string::npos &&
      ir.find("@dx.op.emitThenCutStream") == std::string::npos)
    return 0;

  auto lines = split_gsl_lines(ir);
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
  auto epf = split_gsl_md(md_body[ep_list_id]);
  if (epf.size() < 5) return 0;
  int prop_id = parse_gsl_md_ref(epf[4]);
  if (prop_id < 0 || !md_body.count(prop_id)) return 0;
  auto pf = split_gsl_md(md_body[prop_id]);
  int max_verts = -1;
  for (size_t i = 0; i + 1 < pf.size(); i += 2) {
    if (parse_gsl_int(pf[i], -1) == 1) {
      int gs_id = parse_gsl_md_ref(pf[i + 1]);
      if (gs_id >= 0 && md_body.count(gs_id)) {
        auto gf = split_gsl_md(md_body[gs_id]);
        if (gf.size() >= 2) max_verts = parse_gsl_int(gf[1], -1);
      }
      break;
    }
  }
  if (max_verts <= 0) return 0;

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
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.(emitStream|emitThenCutStream)\(i32\s+(97|99),\s*i8\s+(\d+)\)(.*)$)");
  static const std::regex label_re(R"(^; <label>:(\d+).*)");
  static const std::regex named_label_re(R"(^([A-Za-z0-9_.$]+):(?:\s*;.*)?$)");
  static const std::regex br_lbl_re(R"(label\s+%([A-Za-z0-9_.$]+))");

  int emit_count = 0;
  std::unordered_map<std::string, size_t> lbl_pos;
  lbl_pos["0"] = def_line;
  for (size_t i = def_line; i < end_line; i++) {
    const std::string &l = lines[i];
    std::smatch lm;
    if (l.compare(0, 10, "; <label>:") == 0 && std::regex_match(l, lm, label_re)) lbl_pos[lm[1].str()] = i;
    else if (!l.empty() && l[0] != ' ' && l[0] != ';' && l[0] != '!' && l[0] != '}' &&
             std::regex_match(l, lm, named_label_re))
      lbl_pos[lm[1].str()] = i;
    if (l.find("@dx.op.emit") != std::string::npos && std::regex_match(l, emit_re)) emit_count++;
  }
  if (emit_count == 0) return 0;
  bool has_loop = false;
  for (size_t i = def_line; i < end_line && !has_loop; i++) {
    const std::string &l = lines[i];
    if (l.find("br ") == std::string::npos && l.find("switch ") == std::string::npos) continue;
    for (auto it = std::sregex_iterator(l.begin(), l.end(), br_lbl_re); it != std::sregex_iterator(); ++it) {
      auto pit = lbl_pos.find((*it)[1].str());
      if (pit != lbl_pos.end() && pit->second <= i) { has_loop = true; break; }
    }
  }
  if (!has_loop && emit_count <= max_verts) return 0;

  std::vector<std::string> out;
  out.reserve(lines.size() + (size_t)emit_count * 10 + 16);
  std::string cur_orig = "0";
  std::map<std::string, std::string> last_block;
  int uid = 0;

  for (size_t i = 0; i < lines.size(); i++) {
    if (i == pro_line) {
      out.push_back("  %__gsl_cnt = alloca i32");
      out.push_back("  store i32 0, i32* %__gsl_cnt");
    }
    const std::string &l = lines[i];
    if (i >= def_line && i < end_line) {
      std::smatch lm;
      if (i == def_line) cur_orig = "0";
      else if (l.compare(0, 10, "; <label>:") == 0 && std::regex_match(l, lm, label_re)) cur_orig = lm[1].str();
      else if (!l.empty() && l[0] != ' ' && l[0] != ';' && l[0] != '!' && l[0] != '}' &&
               std::regex_match(l, lm, named_label_re))
        cur_orig = lm[1].str();

      std::smatch sm;
      if (l.find("@dx.op.emit") != std::string::npos && std::regex_match(l, sm, emit_re)) {
        const std::string ind = sm[1].str();
        const std::string id = std::to_string(++uid);
        out.push_back(ind + "%__gsl_v" + id + " = load i32, i32* %__gsl_cnt");
        out.push_back(ind + "%__gsl_ok" + id + " = icmp ult i32 %__gsl_v" + id + ", " + std::to_string(max_verts));
        out.push_back(ind + "%__gsl_n" + id + " = add i32 %__gsl_v" + id + ", 1");
        out.push_back(ind + "store i32 %__gsl_n" + id + ", i32* %__gsl_cnt");
        out.push_back(ind + "br i1 %__gsl_ok" + id + ", label %__gsl_d" + id + ", label %__gsl_s" + id);
        out.push_back("__gsl_d" + id + ":");
        out.push_back(l);
        out.push_back(ind + "br label %__gsl_s" + id);
        out.push_back("__gsl_s" + id + ":");
        last_block[cur_orig] = "__gsl_s" + id;
        continue;
      }
    }
    out.push_back(l);
  }

  if (!last_block.empty()) {
    for (std::string &l : out) {
      if (l.find(" = phi ") == std::string::npos) continue;
      for (const auto &kv : last_block) {
        const std::string f1 = ", %" + kv.first + " ]";
        const std::string t1 = ", %" + kv.second + " ]";
        for (size_t at = 0; (at = l.find(f1, at)) != std::string::npos; at += t1.size())
          l.replace(at, f1.size(), t1);
      }
    }
  }

  ir = join_gsl_lines(out);
  return uid;
}

uint64_t gsl_hash(const void *code, size_t size) {
  uint64_t h = 14695981039346656037ull;
  const auto *b = static_cast<const uint8_t *>(code);
  for (size_t i = 0; i < size; i++) { h ^= b[i]; h *= 1099511628211ull; }
  return h;
}

struct GslCache {
  std::vector<uint8_t> bytes;
  int replaced = 0;
};

}

bool dxil_patch_gs_limit(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err) {
  if (replaced) *replaced = 0;
  if (!code || size < 32 || !out) return false;
  const uint64_t hk = gsl_hash(code, size);
  static std::mutex mu;
  static std::unordered_map<uint64_t, GslCache> cache;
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
  bool ok = dxil_transform_ir(code, size, out, &rep, err, rewrite_gs_limit_ir, "D3D12MTL_DUMP_GS_LIMIT");
  if (ok) {
    if (replaced) *replaced = rep;
    std::lock_guard<std::mutex> g(mu);
    if (cache.size() < 2048) cache[hk] = {rep > 0 ? *out : std::vector<uint8_t>{}, rep};
  }
  return ok;
}

}
