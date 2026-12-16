#include "dxil_patch_id.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <regex>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);

namespace {

bool mem_contains_ci(const void *hay, size_t hay_n, const char *needle) {
  if (!hay || !needle) return false;
  const size_t nn = std::strlen(needle);
  if (!nn || hay_n < nn) return false;
  const auto *p = static_cast<const uint8_t *>(hay);
  const int n0 = std::tolower((unsigned char)needle[0]);
  for (size_t i = 0; i + nn <= hay_n; i++) {
    if (std::tolower(p[i]) != n0) continue;
    bool ok = true;
    for (size_t j = 1; j < nn; j++) {
      if (std::tolower(p[i + j]) != std::tolower((unsigned char)needle[j])) { ok = false; break; }
    }
    if (ok) return true;
  }
  return false;
}

std::vector<std::string> split_pid_lines(const std::string &s) {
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

std::string join_pid_lines(const std::vector<std::string> &v) {
  std::string r;
  size_t n = 0;
  for (const auto &l : v) n += l.size() + 1;
  r.reserve(n);
  for (size_t i = 0; i < v.size(); i++) {
    r += v[i];
    if (i + 1 < v.size()) r += '\n';
  }
  return r;
}

std::string trim_pid(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_pid_md(const std::string &body) {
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
      elems.push_back(trim_pid(body.substr(start, i - start)));
      start = i + 1;
    }
  }
  if (start <= body.size()) {
    std::string tail = trim_pid(body.substr(start));
    if (!tail.empty()) elems.push_back(std::move(tail));
  }
  return elems;
}

bool parse_pid_ref(const std::string &tok, int *out_id) {
  if (tok.size() < 2 || tok[0] != '!') return false;
  for (size_t i = 1; i < tok.size(); i++)
    if (!std::isdigit((unsigned char)tok[i])) return false;
  *out_id = std::stoi(tok.substr(1));
  return true;
}

bool parse_pid_int(const std::string &tok, int *out_v) {
  static const std::regex re(R"(^i(?:8|32|64)\s+(-?\d+)$)");
  std::smatch m;
  if (!std::regex_match(tok, m, re)) return false;
  *out_v = std::stoi(m[1].str());
  return true;
}

struct PidMd {
  std::map<int, std::string> nodes;
  std::map<int, size_t> line_idx;
  int max_id = 0;
  int entry_id = -1;
};

PidMd parse_pid_table(const std::vector<std::string> &lines) {
  PidMd t;
  static const std::regex node_re(R"(^!(\d+)\s*=\s*!\{(.*)\}\s*$)");
  static const std::regex ep_re(R"(^!dx\.entryPoints\s*=\s*!\{!(\d+)\})");
  for (size_t i = 0; i < lines.size(); i++) {
    std::smatch m;
    if (std::regex_match(lines[i], m, node_re)) {
      int id = std::stoi(m[1].str());
      t.nodes[id] = m[2].str();
      t.line_idx[id] = i;
      if (id > t.max_id) t.max_id = id;
    } else if (std::regex_search(lines[i], m, ep_re)) {
      t.entry_id = std::stoi(m[1].str());
    }
  }
  return t;
}

int max_pid_attr(const std::vector<std::string> &lines) {
  int m = 0;
  static const std::regex re(R"(^attributes #(\d+) =)");
  for (const auto &l : lines) {
    std::smatch sm;
    if (std::regex_search(l, sm, re)) m = std::max(m, std::stoi(sm[1].str()));
  }
  return m;
}

void ensure_pid_decl(std::vector<std::string> &lines, const std::string &prefix, const std::string &decl) {
  for (const auto &l : lines)
    if (l.find(prefix) != std::string::npos) return;
  size_t pos = lines.size();
  for (size_t i = 0; i < lines.size(); i++) {
    if (lines[i].rfind("attributes ", 0) == 0 || lines[i].rfind("!", 0) == 0) { pos = i; break; }
  }
  lines.insert(lines.begin() + (ptrdiff_t)pos, decl);
}

int rewrite_ds_emit_patch_id_ir(std::string &ir, std::string &) {
  if (ir.find("!\"ds\"") == std::string::npos) return 0;
  auto lines = split_pid_lines(ir);
  PidMd md = parse_pid_table(lines);
  if (md.entry_id < 0 || !md.nodes.count(md.entry_id)) return 0;
  auto ep = split_pid_md(md.nodes[md.entry_id]);
  if (ep.size() < 5) return 0;
  int sigs_id = -1;
  if (!parse_pid_ref(ep[2], &sigs_id) || !md.nodes.count(sigs_id)) return 0;
  auto sigs = split_pid_md(md.nodes[sigs_id]);
  if (sigs.size() < 3) return 0;
  int out_list_id = -1;
  if (!parse_pid_ref(sigs[1], &out_list_id) || !md.nodes.count(out_list_id)) return 0;

  auto out_refs = split_pid_md(md.nodes[out_list_id]);
  int max_sid = -1;
  bool row29_used = false;
  for (const auto &r : out_refs) {
    int nid = -1;
    if (!parse_pid_ref(r, &nid) || !md.nodes.count(nid)) continue;
    auto el = split_pid_md(md.nodes[nid]);
    if (el.size() < 11) continue;
    int sid = -1, srow = -1;
    parse_pid_int(el[0], &sid);
    parse_pid_int(el[8], &srow);
    if (sid > max_sid) max_sid = sid;
    if (srow == 29) row29_used = true;
    if (el[1] == "!\"D3DMTL_PID\"") return 0;
  }
  if (row29_used) return 0;

  int next_id = md.max_id + 1;
  std::vector<std::string> extra_md;
  int idx0_id = -1;
  for (const auto &kv : md.nodes) {
    if (trim_pid(kv.second) == "i32 0") { idx0_id = kv.first; break; }
  }
  if (idx0_id < 0) {
    idx0_id = next_id++;
    extra_md.push_back("!" + std::to_string(idx0_id) + " = !{i32 0}");
  }
  const int pid_sid = max_sid + 1;
  const int new_el_id = next_id++;
  extra_md.push_back("!" + std::to_string(new_el_id) + " = !{i32 " + std::to_string(pid_sid) +
                     ", !\"D3DMTL_PID\", i8 5, i8 0, !" + std::to_string(idx0_id) +
                     ", i8 1, i32 1, i8 1, i32 29, i8 0, null}");
  out_refs.push_back("!" + std::to_string(new_el_id));
  std::string body;
  for (size_t i = 0; i < out_refs.size(); i++) {
    if (i) body += ", ";
    body += out_refs[i];
  }
  lines[md.line_idx[out_list_id]] = "!" + std::to_string(out_list_id) + " = !{" + body + "}";

  std::string ep_fn;
  {
    static const std::regex fn_re(R"(@([A-Za-z0-9_.$]+|"[^"]+"))");
    std::smatch fm;
    if (std::regex_search(ep[0], fm, fn_re)) ep_fn = fm[0].str();
  }

  std::vector<std::string> out_lines;
  out_lines.reserve(lines.size() + 24);
  bool in_ep = false;
  int uid = 0;
  for (const auto &l : lines) {
    if (trim_pid(l).rfind("!dx.viewIdState = ", 0) == 0) continue;
    if (l.rfind("define ", 0) == 0 && !ep_fn.empty() && l.find(ep_fn + "(") != std::string::npos) in_ep = true;
    if (in_ep && trim_pid(l) == "ret void") {
      size_t ws = 0;
      while (ws < l.size() && (l[ws] == ' ' || l[ws] == '\t')) ws++;
      std::string ind = l.substr(0, ws);
      std::string v = "%__ds_pid_" + std::to_string(++uid);
      out_lines.push_back(ind + v + " = call i32 @dx.op.primitiveID.i32(i32 108)");
      out_lines.push_back(ind + "call void @dx.op.storeOutput.i32(i32 5, i32 " + std::to_string(pid_sid) +
                          ", i32 0, i8 0, i32 " + v + ")");
      out_lines.push_back(l);
      continue;
    }
    if (in_ep && l == "}") in_ep = false;
    out_lines.push_back(l);
  }
  if (!uid) return 0;

  int next_attr = max_pid_attr(out_lines) + 1;
  std::string a_rn = "#" + std::to_string(next_attr++);
  std::string a_nw = "#" + std::to_string(next_attr++);
  ensure_pid_decl(out_lines, "declare i32 @dx.op.primitiveID.i32(",
                  "declare i32 @dx.op.primitiveID.i32(i32) " + a_rn);
  ensure_pid_decl(out_lines, "declare void @dx.op.storeOutput.i32(",
                  "declare void @dx.op.storeOutput.i32(i32, i32, i32, i8, i32) " + a_nw);
  size_t attr_pos = out_lines.size();
  for (size_t i = 0; i < out_lines.size(); i++) {
    if (out_lines[i].rfind("!", 0) == 0) { attr_pos = i; break; }
  }
  out_lines.insert(out_lines.begin() + (ptrdiff_t)attr_pos, "attributes " + a_nw + " = { nounwind }");
  out_lines.insert(out_lines.begin() + (ptrdiff_t)attr_pos, "attributes " + a_rn + " = { nounwind readnone }");
  for (const auto &em : extra_md) out_lines.push_back(em);
  ir = join_pid_lines(out_lines);
  return uid;
}

int rewrite_ps_read_patch_id_ir(std::string &ir, std::string &) {
  if (ir.find("!\"ps\"") == std::string::npos) return 0;
  auto lines = split_pid_lines(ir);
  PidMd md = parse_pid_table(lines);
  if (md.entry_id < 0 || !md.nodes.count(md.entry_id)) return 0;
  auto ep = split_pid_md(md.nodes[md.entry_id]);
  if (ep.size() < 5) return 0;
  int sigs_id = -1;
  if (!parse_pid_ref(ep[2], &sigs_id) || !md.nodes.count(sigs_id)) return 0;
  auto sigs = split_pid_md(md.nodes[sigs_id]);
  if (sigs.size() < 3) return 0;

  int in_list_id = -1;
  parse_pid_ref(sigs[0], &in_list_id);

  int pid_in_node = -1;
  int pid_in_sid = -1;
  int max_in_sid = -1;
  bool row29_used = false;
  std::vector<std::string> in_refs;
  if (in_list_id >= 0 && md.nodes.count(in_list_id)) {
    in_refs = split_pid_md(md.nodes[in_list_id]);
    for (const auto &r : in_refs) {
      int nid = -1;
      if (!parse_pid_ref(r, &nid) || !md.nodes.count(nid)) continue;
      auto el = split_pid_md(md.nodes[nid]);
      if (el.size() < 11) continue;
      int sid = -1, sv = -1, srow = -1;
      parse_pid_int(el[0], &sid);
      parse_pid_int(el[3], &sv);
      parse_pid_int(el[8], &srow);
      if (sid > max_in_sid) max_in_sid = sid;
      if (srow == 29) row29_used = true;
      if (sv == 10) {
        pid_in_node = nid;
        pid_in_sid = sid;
      }
    }
  }
  const bool has_prim_op = ir.find("@dx.op.primitiveID.i32(") != std::string::npos;
  if (pid_in_node < 0 && !has_prim_op) return 0;
  if (row29_used) return 0;

  int next_id = md.max_id + 1;
  std::vector<std::string> extra_md;
  int idx0_id = -1;
  for (const auto &kv : md.nodes) {
    if (trim_pid(kv.second) == "i32 0") { idx0_id = kv.first; break; }
  }
  if (idx0_id < 0) {
    idx0_id = next_id++;
    extra_md.push_back("!" + std::to_string(idx0_id) + " = !{i32 0}");
  }

  if (pid_in_node >= 0) {
    lines[md.line_idx[pid_in_node]] =
        "!" + std::to_string(pid_in_node) + " = !{i32 " + std::to_string(pid_in_sid) +
        ", !\"D3DMTL_PID\", i8 5, i8 0, !" + std::to_string(idx0_id) + ", i8 1, i32 1, i8 1, i32 29, i8 0, null}";
  } else {
    pid_in_sid = max_in_sid + 1;
    int new_el_id = next_id++;
    extra_md.push_back("!" + std::to_string(new_el_id) + " = !{i32 " + std::to_string(pid_in_sid) +
                       ", !\"D3DMTL_PID\", i8 5, i8 0, !" + std::to_string(idx0_id) +
                       ", i8 1, i32 1, i8 1, i32 29, i8 0, null}");
    in_refs.push_back("!" + std::to_string(new_el_id));
    std::string body;
    for (size_t i = 0; i < in_refs.size(); i++) {
      if (i) body += ", ";
      body += in_refs[i];
    }
    if (in_list_id >= 0 && md.line_idx.count(in_list_id)) {
      lines[md.line_idx[in_list_id]] = "!" + std::to_string(in_list_id) + " = !{" + body + "}";
    } else {
      int nl = next_id++;
      extra_md.push_back("!" + std::to_string(nl) + " = !{" + body + "}");
      sigs[0] = "!" + std::to_string(nl);
      lines[md.line_idx[sigs_id]] =
          "!" + std::to_string(sigs_id) + " = !{" + sigs[0] + ", " + sigs[1] + ", " + sigs[2] + "}";
    }
  }

  static const std::regex pid_call_re(R"(^(\s*)(%[\w.]+)\s*=\s*call\s+i32\s+@dx\.op\.primitiveID\.i32\(i32\s+108\).*$)");
  std::vector<std::string> out_lines;
  out_lines.reserve(lines.size() + 8);
  bool added_load = false;
  for (const auto &l : lines) {
    if (trim_pid(l).rfind("!dx.viewIdState = ", 0) == 0) continue;
    std::smatch sm;
    if (has_prim_op && l.find("@dx.op.primitiveID.i32(") != std::string::npos && std::regex_match(l, sm, pid_call_re)) {
      out_lines.push_back(sm[1].str() + sm[2].str() + " = call i32 @dx.op.loadInput.i32(i32 4, i32 " +
                          std::to_string(pid_in_sid) + ", i32 0, i8 0, i32 undef)");
      added_load = true;
      continue;
    }
    if (has_prim_op && l.rfind("declare i32 @dx.op.primitiveID.i32(", 0) == 0) continue;
    out_lines.push_back(l);
  }
  if (added_load) {
    int next_attr = max_pid_attr(out_lines) + 1;
    std::string a_rn = "#" + std::to_string(next_attr++);
    ensure_pid_decl(out_lines, "declare i32 @dx.op.loadInput.i32(",
                    "declare i32 @dx.op.loadInput.i32(i32, i32, i32, i8, i32) " + a_rn);
    size_t attr_pos = out_lines.size();
    for (size_t i = 0; i < out_lines.size(); i++) {
      if (out_lines[i].rfind("!", 0) == 0) { attr_pos = i; break; }
    }
    out_lines.insert(out_lines.begin() + (ptrdiff_t)attr_pos, "attributes " + a_rn + " = { nounwind readnone }");
  }
  for (const auto &em : extra_md) out_lines.push_back(em);
  ir = join_pid_lines(out_lines);
  return 1;
}

thread_local int g_gs_pid_row = -1;
thread_local int g_gs_pid_col = 0;

int rewrite_gs_emit_prim_id_attr_ir(std::string &ir, std::string &) {
  g_gs_pid_row = -1;
  g_gs_pid_col = 0;
  auto lines = split_pid_lines(ir);
  PidMd md = parse_pid_table(lines);
  if (md.entry_id < 0 || !md.nodes.count(md.entry_id)) return 0;
  auto ep = split_pid_md(md.nodes[md.entry_id]);
  if (ep.size() < 3) return 0;
  int sigs_id = -1;
  if (!parse_pid_ref(ep[2], &sigs_id) || !md.nodes.count(sigs_id)) return 0;
  auto sigs = split_pid_md(md.nodes[sigs_id]);
  if (sigs.size() < 2) return 0;
  int out_list_id = -1;
  if (!parse_pid_ref(sigs[1], &out_list_id) || !md.nodes.count(out_list_id)) return 0;
  auto out_refs = split_pid_md(md.nodes[out_list_id]);
  int max_row = -1;
  int pid_node = -1;
  std::vector<std::string> pid_fields;
  for (const auto &r : out_refs) {
    int nid = -1;
    if (!parse_pid_ref(r, &nid) || !md.nodes.count(nid)) continue;
    auto ef = split_pid_md(md.nodes[nid]);
    if (ef.size() < 10) continue;
    int sv = -1, rows = 1, sr = -1;
    parse_pid_int(ef[3], &sv);
    parse_pid_int(ef[6], &rows);
    parse_pid_int(ef[8], &sr);
    if (sr >= 0) max_row = std::max(max_row, sr + std::max(1, rows) - 1);
    if (sv == 10) {
      pid_node = nid;
      pid_fields = std::move(ef);
    }
  }
  if (pid_node < 0 || !md.line_idx.count(pid_node)) return 0;
  int sr = -1, sc = 0;
  parse_pid_int(pid_fields[8], &sr);
  parse_pid_int(pid_fields[9], &sc);
  if (sr < 0) { sr = max_row + 1; sc = 0; }
  g_gs_pid_row = sr;
  g_gs_pid_col = sc;
  int next_id = md.max_id + 1;
  std::vector<std::string> extra_md;
  int idx0_id = next_id++;
  extra_md.push_back("!" + std::to_string(idx0_id) + " = !{i32 0}");
  int um_id = next_id++;
  extra_md.push_back("!" + std::to_string(um_id) + " = !{i32 3, i32 1}");
  pid_fields[1] = "!\"D3DMTL_GS_PID\"";
  pid_fields[3] = "i8 0";
  pid_fields[4] = "!" + std::to_string(idx0_id);
  pid_fields[5] = "i8 1";
  pid_fields[8] = "i32 " + std::to_string(sr);
  pid_fields[9] = "i8 " + std::to_string(sc);
  if (pid_fields.size() > 10) pid_fields[10] = "!" + std::to_string(um_id);
  else pid_fields.push_back("!" + std::to_string(um_id));
  std::string rebuilt;
  for (size_t i = 0; i < pid_fields.size(); i++) {
    if (i) rebuilt += ", ";
    rebuilt += pid_fields[i];
  }
  lines[md.line_idx[pid_node]] = "!" + std::to_string(pid_node) + " = !{" + rebuilt + "}";
  std::vector<std::string> out_lines;
  out_lines.reserve(lines.size() + 4);
  for (const auto &l : lines) {
    if (trim_pid(l).rfind("!dx.viewIdState = ", 0) == 0) continue;
    out_lines.push_back(l);
  }
  for (const auto &em : extra_md) out_lines.push_back(em);
  ir = join_pid_lines(out_lines);
  return 1;
}

int rewrite_ps_read_gs_prim_id_attr_ir(std::string &ir, std::string &) {
  if (g_gs_pid_row < 0) return 0;
  auto lines = split_pid_lines(ir);
  PidMd md = parse_pid_table(lines);
  if (md.entry_id < 0 || !md.nodes.count(md.entry_id)) return 0;
  auto ep = split_pid_md(md.nodes[md.entry_id]);
  if (ep.size() < 3) return 0;
  int sigs_id = -1;
  if (!parse_pid_ref(ep[2], &sigs_id) || !md.nodes.count(sigs_id)) return 0;
  auto sigs = split_pid_md(md.nodes[sigs_id]);
  if (sigs.size() < 2) return 0;
  const bool has_prim_op = (ir.find("@dx.op.primitiveID.i32(") != std::string::npos);
  int in_list_id = -1;
  std::vector<std::string> in_refs;
  if (parse_pid_ref(sigs[0], &in_list_id) && md.nodes.count(in_list_id)) {
    in_refs = split_pid_md(md.nodes[in_list_id]);
  }
  int pid_in_node = -1, pid_in_sid = -1, max_in_sid = -1;
  for (const auto &r : in_refs) {
    int nid = -1;
    if (!parse_pid_ref(r, &nid) || !md.nodes.count(nid)) continue;
    auto ef = split_pid_md(md.nodes[nid]);
    if (ef.size() < 10) continue;
    int sid = -1, sv = -1;
    parse_pid_int(ef[0], &sid);
    parse_pid_int(ef[3], &sv);
    if (sid > max_in_sid) max_in_sid = sid;
    if (sv == 10) {
      pid_in_node = nid;
      pid_in_sid = sid;
    }
  }
  const bool uses_pid_in = (pid_in_sid >= 0) &&
      (ir.find("@dx.op.loadInput.i32(i32 4, i32 " + std::to_string(pid_in_sid) + ",") != std::string::npos);
  if (!has_prim_op && !uses_pid_in) return 0;
  int next_id = md.max_id + 1;
  std::vector<std::string> extra_md;
  int idx0_id = next_id++;
  extra_md.push_back("!" + std::to_string(idx0_id) + " = !{i32 0}");
  int um_id = next_id++;
  extra_md.push_back("!" + std::to_string(um_id) + " = !{i32 3, i32 1}");
  if (pid_in_node >= 0 && md.line_idx.count(pid_in_node)) {
    lines[md.line_idx[pid_in_node]] =
        "!" + std::to_string(pid_in_node) + " = !{i32 " + std::to_string(pid_in_sid) +
        ", !\"D3DMTL_GS_PID\", i8 5, i8 0, !" + std::to_string(idx0_id) +
        ", i8 1, i32 1, i8 1, i32 " + std::to_string(g_gs_pid_row) + ", i8 " +
        std::to_string(g_gs_pid_col) + ", !" + std::to_string(um_id) + "}";
  } else {
    pid_in_sid = max_in_sid + 1;
    int new_el_id = next_id++;
    extra_md.push_back("!" + std::to_string(new_el_id) + " = !{i32 " + std::to_string(pid_in_sid) +
                       ", !\"D3DMTL_GS_PID\", i8 5, i8 0, !" + std::to_string(idx0_id) +
                       ", i8 1, i32 1, i8 1, i32 " + std::to_string(g_gs_pid_row) + ", i8 " +
                       std::to_string(g_gs_pid_col) + ", !" + std::to_string(um_id) + "}");
    in_refs.push_back("!" + std::to_string(new_el_id));
    std::string body;
    for (size_t i = 0; i < in_refs.size(); i++) {
      if (i) body += ", ";
      body += in_refs[i];
    }
    if (in_list_id >= 0 && md.line_idx.count(in_list_id)) {
      lines[md.line_idx[in_list_id]] = "!" + std::to_string(in_list_id) + " = !{" + body + "}";
    } else {
      int nl = next_id++;
      extra_md.push_back("!" + std::to_string(nl) + " = !{" + body + "}");
      sigs[0] = "!" + std::to_string(nl);
      lines[md.line_idx[sigs_id]] =
          "!" + std::to_string(sigs_id) + " = !{" + sigs[0] + ", " + sigs[1] + ", " + sigs[2] + "}";
    }
  }
  static const std::regex pid_call_re(R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+i32\s+@dx\.op\.primitiveID\.i32\(i32\s+108\).*$)");
  std::vector<std::string> out_lines;
  out_lines.reserve(lines.size() + 8);
  bool added_load = false;
  for (const auto &l : lines) {
    if (trim_pid(l).rfind("!dx.viewIdState = ", 0) == 0) continue;
    std::smatch sm;
    if (has_prim_op && l.find("@dx.op.primitiveID.i32(") != std::string::npos && std::regex_match(l, sm, pid_call_re)) {
      out_lines.push_back(sm[1].str() + sm[2].str() + " = call i32 @dx.op.loadInput.i32(i32 4, i32 " +
                          std::to_string(pid_in_sid) + ", i32 0, i8 0, i32 undef)");
      added_load = true;
      continue;
    }
    if (has_prim_op && l.rfind("declare i32 @dx.op.primitiveID.i32(", 0) == 0) continue;
    out_lines.push_back(l);
  }
  if (added_load) {
    int next_attr = max_pid_attr(out_lines) + 1;
    std::string a_rn = "#" + std::to_string(next_attr++);
    ensure_pid_decl(out_lines, "declare i32 @dx.op.loadInput.i32(",
                    "declare i32 @dx.op.loadInput.i32(i32, i32, i32, i8, i32) " + a_rn);
    size_t attr_pos = out_lines.size();
    for (size_t i = 0; i < out_lines.size(); i++) {
      if (out_lines[i].rfind("!", 0) == 0) { attr_pos = i; break; }
    }
    out_lines.insert(out_lines.begin() + (ptrdiff_t)attr_pos, "attributes " + a_rn + " = { nounwind readnone }");
  }
  for (const auto &em : extra_md) out_lines.push_back(em);
  ir = join_pid_lines(out_lines);
  return 1;
}

}

bool bytecode_mentions_prim_id(const void *code, size_t size) {
  return mem_contains_ci(code, size, "SV_PrimitiveID");
}

bool dxil_patch_ds_emit_patch_id(const void *code, size_t size, std::vector<uint8_t> *out, std::string &err) {
  int replaced = 0;
  return dxil_transform_ir(code, size, out, &replaced, err, rewrite_ds_emit_patch_id_ir, "D3D12MTL_DUMP_PID_DS") &&
         replaced > 0;
}

bool dxil_patch_ps_read_patch_id(const void *code, size_t size, std::vector<uint8_t> *out, std::string &err) {
  int replaced = 0;
  return dxil_transform_ir(code, size, out, &replaced, err, rewrite_ps_read_patch_id_ir, "D3D12MTL_DUMP_PID_PS") &&
         replaced > 0;
}

bool dxil_patch_gs_emit_prim_id_attr(const void *code, size_t size, std::vector<uint8_t> *out, int *out_row, int *out_col, std::string &err) {
  int replaced = 0;
  bool ok = dxil_transform_ir(code, size, out, &replaced, err, rewrite_gs_emit_prim_id_attr_ir, "D3D12MTL_DUMP_GSPID_GS") &&
            replaced > 0 && g_gs_pid_row >= 0;
  if (ok) {
    if (out_row) *out_row = g_gs_pid_row;
    if (out_col) *out_col = g_gs_pid_col;
  }
  return ok;
}

bool dxil_patch_ps_read_gs_prim_id_attr(const void *code, size_t size, int pid_row, int pid_col, std::vector<uint8_t> *out, std::string &err) {
  g_gs_pid_row = pid_row;
  g_gs_pid_col = pid_col;
  int replaced = 0;
  return dxil_transform_ir(code, size, out, &replaced, err, rewrite_ps_read_gs_prim_id_attr_ir, "D3D12MTL_DUMP_GSPID_PS") &&
         replaced > 0;
}

}
