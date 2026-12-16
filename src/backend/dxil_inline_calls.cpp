#include "dxil_inline_calls.hpp"

#include <cctype>
#include <regex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace d3d12mtl::backend {

namespace {

std::vector<std::string> split_il_lines(const std::string &s) {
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

std::string join_il_lines(const std::vector<std::string> &v) {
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

struct CalleeDef {
  std::vector<std::string> body;
  std::unordered_set<std::string> locals;
  std::string first_label;
  int block_count = 0;
  int ret_count = 0;
  bool simple_single_block = false;
  size_t start_line = 0;
  size_t end_line = 0;
};

bool is_id_char(char c) {
  return std::isalnum((unsigned char)c) || c == '_' || c == '.' || c == '$' || c == '-';
}

std::string rename_locals(const std::string &line, const std::unordered_set<std::string> &locals, const std::string &pfx) {
  if (locals.empty()) return line;
  std::string res;
  res.reserve(line.size() + 32);
  size_t i = 0;
  const size_t n = line.size();
  while (i < n) {
    if (line[i] == ';') {
      res.append(line, i, n - i);
      break;
    }
    if (line[i] == '%') {
      size_t j = i + 1;
      while (j < n && is_id_char(line[j])) j++;
      if (j > i + 1) {
        std::string tok = line.substr(i + 1, j - (i + 1));
        if (locals.count(tok)) {
          res += "%" + pfx + tok;
          i = j;
          continue;
        }
      }
    }
    res.push_back(line[i]);
    i++;
  }
  return res;
}

bool match_call_void(const std::string &line, std::string &ind, std::string &name) {
  static const std::regex re(R"(^(\s*)call\s+void\s+@([A-Za-z0-9_.$]+)\(\)(?:\s*#\d+)?(?:\s*;.*)?$)");
  std::smatch m;
  if (!std::regex_match(line, m, re)) return false;
  ind = m[1].str();
  name = m[2].str();
  return true;
}

bool match_label_line(const std::string &line, std::string &lbl) {
  static const std::regex re(R"(^([A-Za-z0-9_.$]+):(?:\s*;.*)?$)");
  std::smatch m;
  if (!std::regex_match(line, m, re)) return false;
  lbl = m[1].str();
  return true;
}

bool match_ret_void(const std::string &line) {
  static const std::regex re(R"(^\s*ret\s+void(?:\s*;.*)?$)");
  return std::regex_match(line, re);
}

void emit_inlined(const std::string &name, const std::unordered_map<std::string, CalleeDef> &callees,
                  int depth, const std::string &ind, std::vector<std::string> &out, int &uid) {
  if (depth >= 32) return;
  auto it = callees.find(name);
  if (it == callees.end()) {
    out.push_back(ind + "call void @" + name + "()");
    return;
  }
  const CalleeDef &c = it->second;
  const std::string pfx = "__il" + std::to_string(++uid) + "_";
  const std::string ret_lbl = pfx + "ret";

  if (!c.simple_single_block && !c.first_label.empty()) {
    out.push_back(ind + "br label %" + pfx + c.first_label);
  }

  for (size_t i = 0; i < c.body.size(); i++) {
    const std::string &bl = c.body[i];
    std::string lbl;
    if (match_label_line(bl, lbl)) {
      if (!c.simple_single_block) out.push_back(pfx + lbl + ":");
      continue;
    }
    if (match_ret_void(bl)) {
      if (!c.simple_single_block) out.push_back(ind + "br label %" + ret_lbl);
      continue;
    }
    std::string sub_ind, sub_name;
    if (match_call_void(bl, sub_ind, sub_name) && callees.count(sub_name)) {
      emit_inlined(sub_name, callees, depth + 1, ind, out, uid);
      continue;
    }
    out.push_back(rename_locals(bl, c.locals, pfx));
  }

  if (!c.simple_single_block) {
    out.push_back(ret_lbl + ":");
  }
}

}

int rewrite_dxil_inline_calls(std::string &ir) {
  if (ir.find("define internal void @") == std::string::npos) return 0;

  auto lines = split_il_lines(ir);
  static const std::regex def_re(R"(^define\s+internal\s+void\s+@([A-Za-z0-9_.$]+)\(\)[^{]*\{$)");
  static const std::regex lhs_re(R"(^\s*%([A-Za-z0-9_.$-]+)\s*=)");

  std::unordered_map<std::string, CalleeDef> callees;
  for (size_t i = 0; i < lines.size(); i++) {
    std::smatch m;
    if (lines[i].rfind("define internal void @", 0) == 0 && std::regex_match(lines[i], m, def_re)) {
      CalleeDef c;
      c.start_line = i;
      size_t j = i + 1;
      while (j < lines.size() && lines[j] != "}") {
        const std::string &bl = lines[j];
        c.body.push_back(bl);
        std::string lbl;
        std::smatch lm;
        if (match_label_line(bl, lbl)) {
          if (c.first_label.empty()) c.first_label = lbl;
          c.locals.insert(lbl);
          c.block_count++;
        } else if (match_ret_void(bl)) {
          c.ret_count++;
        } else if (std::regex_search(bl, lm, lhs_re)) {
          c.locals.insert(lm[1].str());
        }
        j++;
      }
      if (j < lines.size() && lines[j] == "}") {
        c.end_line = j;
        if (c.block_count <= 1 && c.ret_count == 1 && !c.body.empty() && match_ret_void(c.body.back())) {
          c.simple_single_block = true;
        }
        callees[m[1].str()] = std::move(c);
        i = j;
      }
    }
  }
  if (callees.empty()) return 0;

  std::vector<bool> skip_line(lines.size(), false);
  for (const auto &kv : callees) {
    for (size_t k = kv.second.start_line; k <= kv.second.end_line; k++) skip_line[k] = true;
  }

  int count = 0;
  int uid = 0;
  std::vector<std::string> out;
  out.reserve(lines.size() + 256);
  for (size_t i = 0; i < lines.size(); i++) {
    if (skip_line[i]) continue;
    std::string ind, cname;
    if (match_call_void(lines[i], ind, cname) && callees.count(cname)) {
      emit_inlined(cname, callees, 0, ind, out, uid);
      count++;
      continue;
    }
    out.push_back(lines[i]);
  }
  if (!count) return 0;
  ir = join_il_lines(out);
  return count;
}

}
