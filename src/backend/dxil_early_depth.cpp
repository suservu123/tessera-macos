#include "dxil_early_depth.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);

namespace {

std::vector<std::string> split_ed_lines(const std::string &s) {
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

std::string join_ed_lines(const std::vector<std::string> &v) {
  std::string out;
  size_t total = 0;
  for (const auto &l : v) total += l.size() + 1;
  out.reserve(total);
  for (size_t i = 0; i < v.size(); i++) {
    out += v[i];
    if (i + 1 < v.size()) out.push_back('\n');
  }
  return out;
}

std::string trim_ed(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_ed_md(const std::string &body) {
  std::vector<std::string> elems;
  int depth = 0;
  bool in_str = false;
  size_t start = 0;
  for (size_t i = 0; i < body.size(); i++) {
    char c = body[i];
    if (c == '"' && (i == 0 || body[i - 1] != '\\')) in_str = !in_str;
    if (in_str) continue;
    if (c == '{' || c == '(' || c == '[') depth++;
    else if (c == '}' || c == ')' || c == ']') depth--;
    else if (c == ',' && depth == 0) {
      elems.push_back(trim_ed(body.substr(start, i - start)));
      start = i + 1;
    }
  }
  if (start <= body.size()) {
    std::string tail = trim_ed(body.substr(start));
    if (!tail.empty()) elems.push_back(std::move(tail));
  }
  return elems;
}

int parse_ed_md_ref(const std::string &tok) {
  if (tok.size() < 2 || tok[0] != '!') return -1;
  for (size_t i = 1; i < tok.size(); i++)
    if (!std::isdigit((unsigned char)tok[i])) return -1;
  return std::atoi(tok.c_str() + 1);
}

int rewrite_early_depth_ir(std::string &ir, std::string &) {
  auto lines = split_ed_lines(ir);
  std::map<int, std::string> md_body;
  std::map<int, size_t> md_line;
  int ep_id = -1;
  static const std::regex node_re(R"(^!(\d+)\s*=\s*!\{(.*)\}\s*$)");
  static const std::regex ep_re(R"(^!dx\.entryPoints\s*=\s*!\{!(\d+)\})");
  for (size_t i = 0; i < lines.size(); i++) {
    std::smatch m;
    if (lines[i].size() > 2 && lines[i][0] == '!' && std::isdigit((unsigned char)lines[i][1])) {
      if (std::regex_match(lines[i], m, node_re)) {
        int id = std::atoi(m[1].str().c_str());
        md_body[id] = m[2].str();
        md_line[id] = i;
      }
    } else if (lines[i].rfind("!dx.entryPoints", 0) == 0 && std::regex_search(lines[i], m, ep_re)) {
      ep_id = std::atoi(m[1].str().c_str());
    }
  }
  if (ep_id < 0 || !md_body.count(ep_id)) return 0;

  auto ep_elems = split_ed_md(md_body[ep_id]);
  if (ep_elems.size() < 5) return 0;
  int sig_id = parse_ed_md_ref(ep_elems[2]);
  int props_id = parse_ed_md_ref(ep_elems[4]);
  if (sig_id < 0 || props_id < 0 || !md_body.count(sig_id) || !md_body.count(props_id)) return 0;

  auto props = split_ed_md(md_body[props_id]);
  uint64_t shader_flags = 0;
  for (size_t i = 0; i + 1 < props.size(); i += 2) {
    if (props[i] == "i32 0" && props[i + 1].rfind("i64 ", 0) == 0) {
      shader_flags = std::strtoull(props[i + 1].c_str() + 4, nullptr, 10);
      break;
    }
  }
  if ((shader_flags & 8ull) == 0) return 0;

  auto sig_elems = split_ed_md(md_body[sig_id]);
  if (sig_elems.size() < 2) return 0;
  int out_list_id = parse_ed_md_ref(sig_elems[1]);
  if (out_list_id < 0 || !md_body.count(out_list_id)) return 0;

  auto out_refs = split_ed_md(md_body[out_list_id]);
  std::set<int> depth_sig_ids;
  std::vector<std::string> kept_refs;
  for (const auto &ref : out_refs) {
    int rid = parse_ed_md_ref(ref);
    bool is_depth = false;
    if (rid >= 0 && md_body.count(rid)) {
      auto fields = split_ed_md(md_body[rid]);
      if (fields.size() >= 4 && fields[0].rfind("i32 ", 0) == 0 && fields[3].rfind("i8 ", 0) == 0) {
        int kind = std::atoi(fields[3].c_str() + 3);
        if (kind == 17 || kind == 18 || kind == 19) {
          depth_sig_ids.insert(std::atoi(fields[0].c_str() + 4));
          is_depth = true;
        }
      }
    }
    if (!is_depth) kept_refs.push_back(ref);
  }
  if (depth_sig_ids.empty()) return 0;

  if (kept_refs.empty()) {
    sig_elems[1] = "null";
    std::string rebuilt = "!" + std::to_string(sig_id) + " = !{";
    for (size_t i = 0; i < sig_elems.size(); i++) {
      if (i) rebuilt += ", ";
      rebuilt += sig_elems[i];
    }
    rebuilt += "}";
    lines[md_line[sig_id]] = rebuilt;
  } else {
    std::string rebuilt = "!" + std::to_string(out_list_id) + " = !{";
    for (size_t i = 0; i < kept_refs.size(); i++) {
      if (i) rebuilt += ", ";
      rebuilt += kept_refs[i];
    }
    rebuilt += "}";
    lines[md_line[out_list_id]] = rebuilt;
  }

  static const std::regex store_re(R"(^\s*call\s+void\s+@dx\.op\.storeOutput\.f32\(i32\s+5,\s*i32\s+(\d+),)");
  int removed = 0;
  std::vector<std::string> out;
  out.reserve(lines.size());
  for (const auto &l : lines) {
    std::smatch m;
    if (l.find("@dx.op.storeOutput.f32(") != std::string::npos && std::regex_search(l, m, store_re)) {
      int sid = std::atoi(m[1].str().c_str());
      if (depth_sig_ids.count(sid)) {
        removed++;
        continue;
      }
    }
    out.push_back(l);
  }
  ir = join_ed_lines(out) + "\n";
  return removed + (int)depth_sig_ids.size();
}

thread_local bool tl_early_depth_found = false;

int check_early_depth_ir(std::string &ir, std::string &) {
  tl_early_depth_found = false;
  auto lines = split_ed_lines(ir);
  std::map<int, std::string> md_body;
  int ep_id = -1;
  static const std::regex node_re(R"(^!(\d+)\s*=\s*!\{(.*)\}\s*$)");
  static const std::regex ep_re(R"(^!dx\.entryPoints\s*=\s*!\{!(\d+)\})");
  for (size_t i = 0; i < lines.size(); i++) {
    std::smatch m;
    if (lines[i].size() > 2 && lines[i][0] == '!' && std::isdigit((unsigned char)lines[i][1])) {
      if (std::regex_match(lines[i], m, node_re)) {
        md_body[std::atoi(m[1].str().c_str())] = m[2].str();
      }
    } else if (lines[i].rfind("!dx.entryPoints", 0) == 0 && std::regex_search(lines[i], m, ep_re)) {
      ep_id = std::atoi(m[1].str().c_str());
    }
  }
  if (ep_id < 0 || !md_body.count(ep_id)) return 0;
  auto ep_elems = split_ed_md(md_body[ep_id]);
  if (ep_elems.size() < 5) return 0;
  int props_id = parse_ed_md_ref(ep_elems[4]);
  if (props_id < 0 || !md_body.count(props_id)) return 0;
  auto props = split_ed_md(md_body[props_id]);
  for (size_t i = 0; i + 1 < props.size(); i += 2) {
    if (props[i] == "i32 0" && props[i + 1].rfind("i64 ", 0) == 0) {
      uint64_t shader_flags = std::strtoull(props[i + 1].c_str() + 4, nullptr, 10);
      tl_early_depth_found = (shader_flags & 8ull) != 0;
      break;
    }
  }
  return 0;
}

}

bool dxil_strip_early_depth_output(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced,
                                   std::string &err) {
  return dxil_transform_ir(code, size, out, replaced, err, rewrite_early_depth_ir, "D3D12MTL_DUMP_EARLY_DEPTH");
}

bool dxil_has_force_early_depth(const void *code, size_t size) {
  if (!code || size < 32) return false;
  tl_early_depth_found = false;
  std::vector<uint8_t> dummy;
  int rep = 0;
  std::string err;
  dxil_transform_ir(code, size, &dummy, &rep, err, check_early_depth_ir, nullptr);
  return tl_early_depth_found;
}

}
