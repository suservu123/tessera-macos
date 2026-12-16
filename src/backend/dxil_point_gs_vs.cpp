#include "dxil_point_gs_vs.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_disassemble(const void *code, size_t size, std::string *out);
bool dxil_assemble_ir(const std::string &ir, std::vector<uint8_t> *out, std::string &err);

namespace {

std::vector<std::string> split_pg_lines(const std::string &s) {
  std::vector<std::string> v;
  size_t a = 0;
  while (a <= s.size()) {
    size_t b = s.find('\n', a);
    if (b == std::string::npos) b = s.size();
    std::string l(s, a, b - a);
    if (!l.empty() && l.back() == '\r') l.pop_back();
    v.push_back(std::move(l));
    if (b == s.size()) break;
    a = b + 1;
  }
  return v;
}

std::string trim_pg(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_pg_md(const std::string &body) {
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
      elems.push_back(trim_pg(body.substr(start, i - start)));
      start = i + 1;
    }
  }
  if (start <= body.size()) {
    std::string t = trim_pg(body.substr(start));
    if (!t.empty()) elems.push_back(std::move(t));
  }
  return elems;
}

std::string join_pg_md(const std::vector<std::string> &v) {
  std::string r;
  for (size_t i = 0; i < v.size(); i++) {
    if (i) r += ", ";
    r += v[i];
  }
  return r;
}

int parse_pg_ref(const std::string &tok) {
  std::string t = trim_pg(tok);
  if (t.size() < 2 || t[0] != '!') return -1;
  for (size_t i = 1; i < t.size(); i++)
    if (!std::isdigit((unsigned char)t[i])) return -1;
  return std::atoi(t.c_str() + 1);
}

int parse_pg_int(const std::string &tok, int def = -1) {
  std::string t = trim_pg(tok);
  size_t sp = t.find_last_of(' ');
  const char *p = (sp == std::string::npos) ? t.c_str() : t.c_str() + sp + 1;
  if ((*p >= '0' && *p <= '9') || *p == '-') return std::atoi(p);
  return def;
}

struct PgSigElem {
  int sig_id = -1;
  int md_id = -1;
  int comp_type = 9;
  int sysval = 0;
  int rows = 1;
  int cols = 1;
  int start_row = -1;
  int start_col = 0;
  std::string name;
};

struct PgMod {
  std::string datalayout;
  std::string triple;
  std::map<std::string, std::string> types;
  std::vector<std::string> type_order;
  std::vector<std::string> globals;
  std::vector<std::string> body_lines;
  std::map<int, std::string> attrs;
  std::map<std::string, std::pair<std::string, std::string>> decls;
  std::vector<std::string> decl_order;
  std::map<int, std::string> md;
  int max_md = 0;
  int ep_id = -1;
  int sm_id = -1;
  int res_id = -1;
  int ver_id = -1;
  int valver_id = -1;
  int sigs_id = -1;
  int prop_id = -1;
  int sm_minor = 0;
  std::string stage;
  bool ok = false;
};

bool parse_pg_mod(const std::string &ir, PgMod &m) {
  auto lines = split_pg_lines(ir);
  static const std::regex type_re(R"(^(%[\w.$"-]+)\s*=\s*type\s+(.+)$)");
  static const std::regex attr_re(R"(^attributes\s+#(\d+)\s*=\s*(\{.*\})\s*$)");
  static const std::regex decl_re(R"(^declare\s+(.+?@([A-Za-z0-9_.$]+)\([^)]*\))(?:\s+#(\d+))?\s*$)");
  static const std::regex md_re(R"(^!(\d+)\s*=\s*!\{(.*)\}\s*$)");
  static const std::regex named_re(R"(^!(dx\.[A-Za-z0-9_]+)\s*=\s*!\{!(\d+)\}\s*$)");

  int define_count = 0;
  bool in_fn = false;
  for (const auto &raw : lines) {
    std::string l = raw;
    if (in_fn) {
      if (l == "}") { in_fn = false; continue; }
      m.body_lines.push_back(l);
      continue;
    }
    if (l.rfind("target datalayout =", 0) == 0) { m.datalayout = l; continue; }
    if (l.rfind("target triple =", 0) == 0) { m.triple = l; continue; }
    if (l.rfind("define ", 0) == 0) {
      define_count++;
      if (define_count > 1) return false;
      in_fn = true;
      continue;
    }
    std::smatch sm;
    if (l.rfind("%", 0) == 0 && std::regex_match(l, sm, type_re)) {
      std::string tn = sm[1].str();
      if (!m.types.count(tn)) m.type_order.push_back(tn);
      m.types[tn] = sm[2].str();
      continue;
    }
    if (l.rfind("@", 0) == 0) {
      m.globals.push_back(l);
      continue;
    }
    if (l.rfind("declare ", 0) == 0 && std::regex_match(l, sm, decl_re)) {
      std::string sig = sm[1].str();
      std::string fn = sm[2].str();
      std::string aid = sm[3].matched ? sm[3].str() : "";
      if (!m.decls.count(fn)) m.decl_order.push_back(fn);
      m.decls[fn] = {sig, aid};
      continue;
    }
    if (l.rfind("attributes #", 0) == 0 && std::regex_match(l, sm, attr_re)) {
      m.attrs[std::atoi(sm[1].str().c_str())] = sm[2].str();
      continue;
    }
    if (l.rfind("!dx.", 0) == 0 && std::regex_match(l, sm, named_re)) {
      std::string k = sm[1].str();
      int id = std::atoi(sm[2].str().c_str());
      if (k == "dx.entryPoints") m.ep_id = id;
      else if (k == "dx.shaderModel") m.sm_id = id;
      else if (k == "dx.resources") m.res_id = id;
      else if (k == "dx.version") m.ver_id = id;
      else if (k == "dx.valver") m.valver_id = id;
      continue;
    }
    if (l.rfind("!", 0) == 0 && std::regex_match(l, sm, md_re)) {
      int id = std::atoi(sm[1].str().c_str());
      m.md[id] = sm[2].str();
      if (id > m.max_md) m.max_md = id;
      continue;
    }
  }
  if (define_count != 1 || m.ep_id < 0 || !m.md.count(m.ep_id)) return false;
  if (m.sm_id >= 0 && m.md.count(m.sm_id)) {
    auto sf = split_pg_md(m.md[m.sm_id]);
    if (sf.size() >= 3) {
      m.stage = sf[0];
      m.sm_minor = parse_pg_int(sf[2], 0);
    }
  }
  auto ep = split_pg_md(m.md[m.ep_id]);
  if (ep.size() < 5) return false;
  m.sigs_id = parse_pg_ref(ep[2]);
  m.prop_id = parse_pg_ref(ep[4]);
  if (m.sigs_id < 0 || !m.md.count(m.sigs_id)) return false;
  m.ok = true;
  return true;
}

std::vector<PgSigElem> parse_pg_sig_list(const PgMod &m, int list_id) {
  std::vector<PgSigElem> out;
  if (list_id < 0 || !m.md.count(list_id)) return out;
  for (const auto &r : split_pg_md(m.md.at(list_id))) {
    int nid = parse_pg_ref(r);
    if (nid < 0 || !m.md.count(nid)) continue;
    auto f = split_pg_md(m.md.at(nid));
    if (f.size() < 10) continue;
    PgSigElem e;
    e.md_id = nid;
    e.sig_id = parse_pg_int(f[0], -1);
    e.name = f[1];
    e.comp_type = parse_pg_int(f[2], 9);
    e.sysval = parse_pg_int(f[3], 0);
    e.rows = parse_pg_int(f[6], 1);
    e.cols = parse_pg_int(f[7], 1);
    e.start_row = parse_pg_int(f[8], -1);
    e.start_col = parse_pg_int(f[9], 0);
    out.push_back(std::move(e));
  }
  return out;
}

std::string shift_md_refs(const std::string &s, int off) {
  std::string out;
  out.reserve(s.size() + 16);
  bool in_str = false;
  for (size_t i = 0; i < s.size(); i++) {
    char c = s[i];
    if (c == '"' && (i == 0 || s[i - 1] != '\\')) { in_str = !in_str; out.push_back(c); continue; }
    if (!in_str && c == '!' && i + 1 < s.size() && std::isdigit((unsigned char)s[i + 1])) {
      size_t j = i + 1;
      while (j < s.size() && std::isdigit((unsigned char)s[j])) j++;
      int id = std::atoi(s.substr(i + 1, j - (i + 1)).c_str());
      out += "!" + std::to_string(id + off);
      i = j - 1;
      continue;
    }
    out.push_back(c);
  }
  return out;
}

bool is_ident_char(char c) {
  return std::isalnum((unsigned char)c) || c == '_' || c == '.' || c == '$' || c == '-';
}

std::string rename_ssa_tokens(const std::string &line, const std::string &pfx, const std::set<std::string> &type_names) {
  std::string out;
  out.reserve(line.size() + 16);
  bool in_str = false;
  for (size_t i = 0; i < line.size(); i++) {
    char c = line[i];
    if (c == ';' && !in_str) break;
    if (c == '"' && (i == 0 || line[i - 1] != '\\')) { in_str = !in_str; out.push_back(c); continue; }
    if (!in_str && c == '%' && i + 1 < line.size()) {
      if (line[i + 1] == '"') {
        size_t j = i + 2;
        while (j < line.size() && line[j] != '"') j++;
        if (j < line.size()) j++;
        std::string tok = line.substr(i, j - i);
        if (type_names.count(tok)) out += tok;
        else out += "%\"" + pfx + tok.substr(2);
        i = j - 1;
        continue;
      }
      if (is_ident_char(line[i + 1])) {
        size_t j = i + 1;
        while (j < line.size() && is_ident_char(line[j])) j++;
        std::string tok = line.substr(i, j - i);
        if (type_names.count(tok)) out += tok;
        else out += "%" + pfx + tok.substr(1);
        i = j - 1;
        continue;
      }
    }
    out.push_back(c);
  }
  return out;
}

bool parse_label_line(const std::string &line, std::string &label_out) {
  static const std::regex anon_re(R"(^;\s*<label>:(\d+)\b.*$)");
  static const std::regex named_re(R"(^([A-Za-z0-9_.$"-]+):(?:\s*;.*)?\s*$)");
  std::smatch sm;
  if (std::regex_match(line, sm, anon_re)) {
    label_out = sm[1].str();
    return true;
  }
  if (std::regex_match(line, sm, named_re)) {
    label_out = sm[1].str();
    return true;
  }
  return false;
}

std::string strip_line_comment(const std::string &line) {
  bool in_str = false;
  for (size_t i = 0; i < line.size(); i++) {
    if (line[i] == '"' && (i == 0 || line[i - 1] != '\\')) in_str = !in_str;
    if (!in_str && line[i] == ';') return line.substr(0, i);
  }
  return line;
}

void collect_reachable_md(const PgMod &m, int root, std::set<int> &vis) {
  if (root < 0 || vis.count(root) || !m.md.count(root)) return;
  vis.insert(root);
  const std::string &b = m.md.at(root);
  bool in_str = false;
  for (size_t i = 0; i < b.size(); i++) {
    char c = b[i];
    if (c == '"' && (i == 0 || b[i - 1] != '\\')) { in_str = !in_str; continue; }
    if (!in_str && c == '!' && i + 1 < b.size() && std::isdigit((unsigned char)b[i + 1])) {
      size_t j = i + 1;
      while (j < b.size() && std::isdigit((unsigned char)b[j])) j++;
      int child = std::atoi(b.substr(i + 1, j - (i + 1)).c_str());
      collect_reachable_md(m, child, vis);
      i = j - 1;
    }
  }
}

}

bool dxil_fuse_vs_point_gs(const void *vs_dxil, size_t vs_size,
                           const void *gs_dxil, size_t gs_size,
                           std::vector<uint8_t> *out_vs,
                           uint32_t *out_inst_count,
                           int *out_pid_row,
                           int *out_pid_col,
                           std::string &err) {
  if (!vs_dxil || !vs_size || !gs_dxil || !gs_size || !out_vs) return false;
  std::string vs_ir, gs_ir;
  if (!dxil_disassemble(vs_dxil, vs_size, &vs_ir) || !dxil_disassemble(gs_dxil, gs_size, &gs_ir)) {
    err = "disassemble failed";
    return false;
  }
  if (gs_ir.find("@dx.op.cutStream") != std::string::npos ||
      gs_ir.find("@dx.op.emitThenCutStream") != std::string::npos ||
      gs_ir.find("@dx.op.createHandleFromBinding") != std::string::npos ||
      gs_ir.find("@dx.op.createHandleFromHeap") != std::string::npos ||
      gs_ir.find("@dx.op.primitiveID.i32") != std::string::npos) {
    return false;
  }

  PgMod vm, gm;
  if (!parse_pg_mod(vs_ir, vm) || !parse_pg_mod(gs_ir, gm)) return false;
  if (vm.stage != "!\"vs\"" || gm.stage != "!\"gs\"") return false;
  if (gm.prop_id < 0 || !gm.md.count(gm.prop_id)) return false;

  int gs_in_prim = 0, gs_max_v = 0, gs_stream_mask = 0, gs_out_topo = 0, gs_inst = 1;
  {
    auto pf = split_pg_md(gm.md[gm.prop_id]);
    bool found = false;
    for (size_t i = 0; i + 1 < pf.size(); i += 2) {
      if (parse_pg_int(pf[i], -1) == 1) {
        int gid = parse_pg_ref(pf[i + 1]);
        if (gid >= 0 && gm.md.count(gid)) {
          auto gf = split_pg_md(gm.md[gid]);
          if (gf.size() >= 5) {
            gs_in_prim = parse_pg_int(gf[0], 0);
            gs_max_v = parse_pg_int(gf[1], 0);
            gs_stream_mask = parse_pg_int(gf[2], 0);
            gs_out_topo = parse_pg_int(gf[3], 0);
            gs_inst = std::max(1, parse_pg_int(gf[4], 1));
            found = true;
          }
        }
        break;
      }
    }
    if (!found) return false;
  }
  if (gs_in_prim != 1 || gs_max_v != 1 || gs_stream_mask != 1 || gs_out_topo != 1) return false;

  auto vs_sigs = split_pg_md(vm.md[vm.sigs_id]);
  auto gs_sigs = split_pg_md(gm.md[gm.sigs_id]);
  if (vs_sigs.size() < 2 || gs_sigs.size() < 2) return false;
  const int vs_in_id = parse_pg_ref(vs_sigs[0]);
  const int vs_out_id = parse_pg_ref(vs_sigs[1]);
  const int gs_in_id = parse_pg_ref(gs_sigs[0]);
  const int gs_out_id = parse_pg_ref(gs_sigs[1]);

  auto vs_in = parse_pg_sig_list(vm, vs_in_id);
  auto vs_out = parse_pg_sig_list(vm, vs_out_id);
  auto gs_in = parse_pg_sig_list(gm, gs_in_id);
  auto gs_out = parse_pg_sig_list(gm, gs_out_id);

  std::map<int, PgSigElem> vs_out_map, gs_in_map;
  for (const auto &e : vs_out) {
    if (e.start_row < 0 || e.start_row + e.rows > 32) return false;
    vs_out_map[e.sig_id] = e;
  }
  for (const auto &e : gs_in) {
    if (e.start_row < 0 || e.start_row + e.rows > 32) return false;
    gs_in_map[e.sig_id] = e;
  }

  int pos_out_sid = -1;
  int pid_out_md = -1;
  int pid_out_row = -1, pid_out_col = 0;
  int max_gs_out_row = -1;
  for (const auto &e : gs_out) {
    if (e.start_row >= 0) max_gs_out_row = std::max(max_gs_out_row, e.start_row + std::max(1, e.rows) - 1);
    if (e.sysval == 3) pos_out_sid = e.sig_id;
    if (e.sysval == 10) {
      pid_out_md = e.md_id;
      pid_out_row = e.start_row;
      pid_out_col = e.start_col;
    }
  }
  if (pid_out_md >= 0 && pid_out_row < 0) {
    pid_out_row = max_gs_out_row + 1;
    pid_out_col = 0;
  }

  std::set<std::string> type_names;
  std::vector<std::string> merged_types;
  std::map<std::string, std::string> merged_type_map;
  for (const auto &tn : vm.type_order) {
    type_names.insert(tn);
    merged_types.push_back(tn);
    merged_type_map[tn] = vm.types[tn];
  }
  for (const auto &tn : gm.type_order) {
    type_names.insert(tn);
    if (merged_type_map.count(tn)) {
      if (merged_type_map[tn] != gm.types[tn]) return false;
    } else {
      merged_types.push_back(tn);
      merged_type_map[tn] = gm.types[tn];
    }
  }

  std::vector<std::string> merged_globals = vm.globals;
  std::set<std::string> seen_globals(vm.globals.begin(), vm.globals.end());
  for (const auto &g : gm.globals) {
    if (!seen_globals.count(g)) {
      merged_globals.push_back(g);
      seen_globals.insert(g);
    }
  }

  const int gs_md_off = vm.max_md + 32;
  std::map<int, std::string> out_md;
  int next_md = gs_md_off + gm.max_md + 32;

  std::set<int> vs_keep_md;
  if (vs_in_id >= 0) collect_reachable_md(vm, vs_in_id, vs_keep_md);
  if (vm.res_id >= 0) collect_reachable_md(vm, vm.res_id, vs_keep_md);
  for (int id : vs_keep_md) out_md[id] = vm.md[id];

  std::set<int> gs_keep_md;
  if (gs_out_id >= 0) collect_reachable_md(gm, gs_out_id, gs_keep_md);
  if (gm.res_id >= 0) collect_reachable_md(gm, gm.res_id, gs_keep_md);
  for (int id : gs_keep_md) out_md[id + gs_md_off] = shift_md_refs(gm.md[id], gs_md_off);

  int vs_rc[4] = {0, 0, 0, 0};
  std::vector<std::string> res_lists[4];
  if (vm.res_id >= 0 && vm.md.count(vm.res_id)) {
    auto vr = split_pg_md(vm.md[vm.res_id]);
    for (int c = 0; c < 4 && c < (int)vr.size(); c++) {
      int lid = parse_pg_ref(vr[c]);
      if (lid >= 0 && vm.md.count(lid)) {
        auto entries = split_pg_md(vm.md[lid]);
        vs_rc[c] = (int)entries.size();
        for (const auto &e : entries) res_lists[c].push_back(e);
      }
    }
  }
  if (gm.res_id >= 0 && gm.md.count(gm.res_id)) {
    auto gr = split_pg_md(gm.md[gm.res_id]);
    for (int c = 0; c < 4 && c < (int)gr.size(); c++) {
      int lid = parse_pg_ref(gr[c]);
      if (lid >= 0 && gm.md.count(lid)) {
        auto entries = split_pg_md(gm.md[lid]);
        for (const auto &e : entries) {
          int eid = parse_pg_ref(e);
          if (eid < 0 || !gm.md.count(eid)) continue;
          int shifted_eid = eid + gs_md_off;
          if (vs_rc[c] > 0) {
            auto ef = split_pg_md(out_md[shifted_eid]);
            if (!ef.empty()) {
              int old_rid = parse_pg_int(ef[0], 0);
              ef[0] = "i32 " + std::to_string(old_rid + vs_rc[c]);
              out_md[shifted_eid] = join_pg_md(ef);
            }
          }
          res_lists[c].push_back("!" + std::to_string(shifted_eid));
        }
      }
    }
  }
  int merged_res_id = -1;
  bool any_res = !res_lists[0].empty() || !res_lists[1].empty() || !res_lists[2].empty() || !res_lists[3].empty();
  if (any_res) {
    std::string rf[4];
    for (int c = 0; c < 4; c++) {
      if (res_lists[c].empty()) {
        rf[c] = "null";
      } else {
        int lid = next_md++;
        out_md[lid] = join_pg_md(res_lists[c]);
        rf[c] = "!" + std::to_string(lid);
      }
    }
    merged_res_id = next_md++;
    out_md[merged_res_id] = rf[0] + ", " + rf[1] + ", " + rf[2] + ", " + rf[3];
  }

  const bool gs_uses_iid = (gs_ir.find("@dx.op.gsInstanceID.i32(") != std::string::npos);
  int iid_sig_id = -1;
  int max_vs_in_sid = -1;
  for (const auto &e : vs_in) {
    if (e.sig_id > max_vs_in_sid) max_vs_in_sid = e.sig_id;
    if (e.sysval == 2) iid_sig_id = e.sig_id;
  }
  int fused_in_list_id = vs_in_id;
  if (gs_uses_iid && iid_sig_id < 0) {
    iid_sig_id = max_vs_in_sid + 1;
    int idx0_md = next_md++;
    out_md[idx0_md] = "i32 0";
    int um_md = next_md++;
    out_md[um_md] = "i32 3, i32 1";
    int iid_el_md = next_md++;
    out_md[iid_el_md] = "i32 " + std::to_string(iid_sig_id) + ", !\"SV_InstanceID\", i8 5, i8 2, !" +
                        std::to_string(idx0_md) + ", i8 0, i32 1, i8 1, i32 -1, i8 -1, !" + std::to_string(um_md);
    std::vector<std::string> in_refs;
    if (vs_in_id >= 0 && out_md.count(vs_in_id)) in_refs = split_pg_md(out_md[vs_in_id]);
    in_refs.push_back("!" + std::to_string(iid_el_md));
    fused_in_list_id = next_md++;
    out_md[fused_in_list_id] = join_pg_md(in_refs);
  }

  int fused_out_list_id = (gs_out_id >= 0) ? (gs_out_id + gs_md_off) : -1;
  if (pid_out_md >= 0) {
    int shifted_pid = pid_out_md + gs_md_off;
    auto ef = split_pg_md(out_md[shifted_pid]);
    if (ef.size() >= 10) {
      int idx0_md = next_md++;
      out_md[idx0_md] = "i32 0";
      int um_md = next_md++;
      out_md[um_md] = "i32 3, i32 1";
      ef[1] = "!\"D3DMTL_GS_PID\"";
      ef[3] = "i8 0";
      ef[4] = "!" + std::to_string(idx0_md);
      ef[5] = "i8 1";
      ef[8] = "i32 " + std::to_string(pid_out_row);
      ef[9] = "i8 " + std::to_string(pid_out_col);
      if (ef.size() > 10) ef[10] = "!" + std::to_string(um_md);
      else ef.push_back("!" + std::to_string(um_md));
      out_md[shifted_pid] = join_pg_md(ef);
    }
  }

  static const std::regex store_out_re(
      R"(^\s*(?:tail\s+)?call\s+void\s+@dx\.op\.storeOutput\.(f32|i32|i16|f16)\(i32\s+5,\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i8\s+(\d+),\s*(?:float|i32|i16|half)\s+([^)]+)\)\s*$)");
  static const std::regex load_in_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+(float|i32|i16|half)\s+@dx\.op\.loadInput\.(f32|i32|i16|f16)\(i32\s+4,\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i8\s+(\d+),\s*i32\s+[^)]+\)\s*$)");
  static const std::regex gs_iid_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+i32\s+@dx\.op\.gsInstanceID\.i32\(i32\s+\d+\)\s*$)");
  static const std::regex emit_re(
      R"(^\s*(?:tail\s+)?call\s+void\s+@dx\.op\.emitStream\(i32\s+97,\s*i8\s+(\d+)\)\s*$)");
  static const std::regex create_h_re(
      R"(^(.*@dx\.op\.createHandle\(i32\s+57,\s*i8\s+)(\d+)(,\s*i32\s+)(\d+)(,.*)$)");

  int uid = 0;
  std::string vs_first_label = "v_0";
  bool vs_starts_with_label = false;
  for (const auto &raw : vm.body_lines) {
    std::string tr = trim_pg(raw);
    if (tr.empty()) continue;
    std::string lbl;
    if (parse_label_line(raw, lbl)) { vs_first_label = "v_" + lbl; vs_starts_with_label = true; }
    else if (tr[0] == ';') continue;
    break;
  }
  std::string gs_first_label = "g_0";
  bool gs_starts_with_label = false;
  for (const auto &raw : gm.body_lines) {
    std::string tr = trim_pg(raw);
    if (tr.empty()) continue;
    std::string lbl;
    if (parse_label_line(raw, lbl)) { gs_first_label = "g_" + lbl; gs_starts_with_label = true; }
    else if (tr[0] == ';') continue;
    break;
  }

  std::vector<std::string> body;
  body.push_back("  %__io = alloca [128 x i32], align 4");
  body.push_back("  %__emitted = alloca i1, align 1");
  body.push_back("  store i1 false, i1* %__emitted, align 1");
  body.push_back("  br label %" + vs_first_label);
  if (!vs_starts_with_label) body.push_back(vs_first_label + ":");

  for (const auto &raw : vm.body_lines) {
    std::string lbl;
    if (parse_label_line(raw, lbl)) {
      body.push_back("v_" + lbl + ":");
      continue;
    }
    std::string clean = trim_pg(strip_line_comment(raw));
    if (clean.empty()) continue;
    std::string rn = trim_pg(rename_ssa_tokens(raw, "v_", type_names));
    if (rn == "ret void") {
      body.push_back("  br label %" + gs_first_label);
      continue;
    }
    std::smatch sm;
    if (rn.find("@dx.op.storeOutput.") != std::string::npos && std::regex_match(rn, sm, store_out_re)) {
      std::string ty = sm[1].str();
      int sid = std::atoi(sm[2].str().c_str());
      std::string row_expr = trim_pg(sm[3].str());
      int col_off = std::atoi(sm[4].str().c_str());
      std::string val = trim_pg(sm[5].str());
      auto it = vs_out_map.find(sid);
      if (it == vs_out_map.end()) return false;
      const int sr = it->second.start_row;
      const int sc = it->second.start_col + col_off;
      std::string slot_v;
      if (row_expr == "0") {
        slot_v = std::to_string(sr * 4 + sc);
      } else {
        std::string r_add = "%__vr" + std::to_string(++uid);
        std::string r_mul = "%__vm" + std::to_string(++uid);
        std::string r_s = "%__vs" + std::to_string(++uid);
        body.push_back("  " + r_add + " = add i32 " + row_expr + ", " + std::to_string(sr));
        body.push_back("  " + r_mul + " = shl i32 " + r_add + ", 2");
        body.push_back("  " + r_s + " = add i32 " + r_mul + ", " + std::to_string(sc));
        slot_v = r_s;
      }
      std::string bits = val;
      if (ty == "f32") {
        bits = "%__vb" + std::to_string(++uid);
        body.push_back("  " + bits + " = bitcast float " + val + " to i32");
      } else if (ty == "i16") {
        bits = "%__vb" + std::to_string(++uid);
        body.push_back("  " + bits + " = zext i16 " + val + " to i32");
      } else if (ty == "f16") {
        std::string b16 = "%__vh" + std::to_string(++uid);
        bits = "%__vb" + std::to_string(++uid);
        body.push_back("  " + b16 + " = bitcast half " + val + " to i16");
        body.push_back("  " + bits + " = zext i16 " + b16 + " to i32");
      }
      std::string gep = "%__vp" + std::to_string(++uid);
      body.push_back("  " + gep + " = getelementptr inbounds [128 x i32], [128 x i32]* %__io, i32 0, i32 " + slot_v);
      body.push_back("  store i32 " + bits + ", i32* " + gep + ", align 4");
      continue;
    }
    body.push_back("  " + rn);
  }

  if (!gs_starts_with_label) body.push_back(gs_first_label + ":");
  bool gs_emits = false;
  for (const auto &raw : gm.body_lines) {
    std::string lbl;
    if (parse_label_line(raw, lbl)) {
      body.push_back("g_" + lbl + ":");
      continue;
    }
    std::string clean = trim_pg(strip_line_comment(raw));
    if (clean.empty()) continue;
    std::string rn = trim_pg(rename_ssa_tokens(raw, "g_", type_names));
    if (rn == "ret void") {
      body.push_back("  br label %__fuse_exit");
      continue;
    }
    std::smatch sm;
    if (rn.find("@dx.op.createHandle(") != std::string::npos && std::regex_match(rn, sm, create_h_re)) {
      int rc = std::atoi(sm[2].str().c_str());
      int rid = std::atoi(sm[4].str().c_str());
      if (rc >= 0 && rc < 4 && vs_rc[rc] > 0) {
        rn = sm[1].str() + sm[2].str() + sm[3].str() + std::to_string(rid + vs_rc[rc]) + sm[5].str();
      }
      body.push_back("  " + rn);
      continue;
    }
    if (rn.find("@dx.op.gsInstanceID.i32(") != std::string::npos && std::regex_match(rn, sm, gs_iid_re)) {
      body.push_back("  " + sm[1].str() + " = call i32 @dx.op.loadInput.i32(i32 4, i32 " +
                     std::to_string(iid_sig_id) + ", i32 0, i8 0, i32 undef)");
      continue;
    }
    if (rn.find("@dx.op.emitStream(") != std::string::npos && std::regex_match(rn, sm, emit_re)) {
      gs_emits = true;
      body.push_back("  store i1 true, i1* %__emitted, align 1");
      continue;
    }
    if (rn.find("@dx.op.loadInput.") != std::string::npos && std::regex_match(rn, sm, load_in_re)) {
      std::string dst = sm[1].str();
      std::string ty = sm[3].str();
      int sid = std::atoi(sm[4].str().c_str());
      std::string row_expr = trim_pg(sm[5].str());
      int col_off = std::atoi(sm[6].str().c_str());
      auto it = gs_in_map.find(sid);
      if (it == gs_in_map.end()) return false;
      const int sr = it->second.start_row;
      const int sc = it->second.start_col + col_off;
      std::string slot_v;
      if (row_expr == "0") {
        slot_v = std::to_string(sr * 4 + sc);
      } else {
        std::string r_add = "%__gr" + std::to_string(++uid);
        std::string r_mul = "%__gm" + std::to_string(++uid);
        std::string r_s = "%__gs" + std::to_string(++uid);
        body.push_back("  " + r_add + " = add i32 " + row_expr + ", " + std::to_string(sr));
        body.push_back("  " + r_mul + " = shl i32 " + r_add + ", 2");
        body.push_back("  " + r_s + " = add i32 " + r_mul + ", " + std::to_string(sc));
        slot_v = r_s;
      }
      std::string gep = "%__gp" + std::to_string(++uid);
      body.push_back("  " + gep + " = getelementptr inbounds [128 x i32], [128 x i32]* %__io, i32 0, i32 " + slot_v);
      if (ty == "i32") {
        body.push_back("  " + dst + " = load i32, i32* " + gep + ", align 4");
      } else if (ty == "f32") {
        std::string ld = "%__gl" + std::to_string(++uid);
        body.push_back("  " + ld + " = load i32, i32* " + gep + ", align 4");
        body.push_back("  " + dst + " = bitcast i32 " + ld + " to float");
      } else if (ty == "i16") {
        std::string ld = "%__gl" + std::to_string(++uid);
        body.push_back("  " + ld + " = load i32, i32* " + gep + ", align 4");
        body.push_back("  " + dst + " = trunc i32 " + ld + " to i16");
      } else if (ty == "f16") {
        std::string ld = "%__gl" + std::to_string(++uid);
        std::string tr = "%__gt" + std::to_string(++uid);
        body.push_back("  " + ld + " = load i32, i32* " + gep + ", align 4");
        body.push_back("  " + tr + " = trunc i32 " + ld + " to i16");
        body.push_back("  " + dst + " = bitcast i16 " + tr + " to half");
      }
      continue;
    }
    body.push_back("  " + rn);
  }

  body.push_back("__fuse_exit:");
  if (pos_out_sid >= 0) {
    body.push_back("  %__em_v = load i1, i1* %__emitted, align 1");
    body.push_back("  br i1 %__em_v, label %__fuse_ret, label %__fuse_kill");
    body.push_back("__fuse_kill:");
    for (int c = 0; c < 4; c++) {
      body.push_back("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(pos_out_sid) +
                     ", i32 0, i8 " + std::to_string(c) + ", float 0x7ff8000000000000)");
    }
    body.push_back("  br label %__fuse_ret");
    body.push_back("__fuse_ret:");
  }
  body.push_back("  ret void");
  (void)gs_emits;

  std::map<std::string, int> attr_str_to_id;
  std::vector<std::string> attr_list;
  auto get_attr = [&](const std::string &astr) -> std::string {
    if (astr.empty()) return "";
    auto it = attr_str_to_id.find(astr);
    if (it != attr_str_to_id.end()) return "#" + std::to_string(it->second);
    int id = (int)attr_list.size();
    attr_str_to_id[astr] = id;
    attr_list.push_back(astr);
    return "#" + std::to_string(id);
  };

  std::map<std::string, std::pair<std::string, std::string>> merged_decls;
  std::vector<std::string> merged_decl_order;
  auto add_decls_from = [&](const PgMod &mod) {
    for (const auto &fn : mod.decl_order) {
      if (fn == "dx.op.emitStream" || fn == "dx.op.gsInstanceID.i32") continue;
      if (merged_decls.count(fn)) continue;
      const auto &p = mod.decls.at(fn);
      std::string astr;
      if (!p.second.empty()) {
        int old_a = std::atoi(p.second.c_str());
        auto ait = mod.attrs.find(old_a);
        if (ait != mod.attrs.end()) astr = ait->second;
      }
      merged_decl_order.push_back(fn);
      merged_decls[fn] = {p.first, get_attr(astr)};
    }
  };
  add_decls_from(vm);
  add_decls_from(gm);
  if (gs_uses_iid && !merged_decls.count("dx.op.loadInput.i32")) {
    merged_decl_order.push_back("dx.op.loadInput.i32");
    merged_decls["dx.op.loadInput.i32"] = {"i32 @dx.op.loadInput.i32(i32, i32, i32, i8, i32)",
                                           get_attr("{ nounwind readnone }")};
  }
  if (pos_out_sid >= 0 && !merged_decls.count("dx.op.storeOutput.f32")) {
    merged_decl_order.push_back("dx.op.storeOutput.f32");
    merged_decls["dx.op.storeOutput.f32"] = {"void @dx.op.storeOutput.f32(i32, i32, i32, i8, float)",
                                             get_attr("{ nounwind }")};
  }

  int ver_id = next_md++;
  out_md[ver_id] = "i32 1, i32 0";
  int valver_id = next_md++;
  out_md[valver_id] = (vm.valver_id >= 0 && vm.md.count(vm.valver_id)) ? vm.md[vm.valver_id] : "i32 1, i32 7";
  int sm_id = next_md++;
  out_md[sm_id] = "!\"vs\", i32 6, i32 " + std::to_string(std::max(vm.sm_minor, gm.sm_minor));
  int sigs_id = next_md++;
  out_md[sigs_id] = (fused_in_list_id >= 0 ? ("!" + std::to_string(fused_in_list_id)) : "null") + ", " +
                    (fused_out_list_id >= 0 ? ("!" + std::to_string(fused_out_list_id)) : "null") + ", null";
  int ep_id = next_md++;
  out_md[ep_id] = "void ()* @main, !\"main\", !" + std::to_string(sigs_id) + ", " +
                  (merged_res_id >= 0 ? ("!" + std::to_string(merged_res_id)) : "null") + ", null";

  std::string ir;
  ir.reserve(vs_ir.size() + gs_ir.size() + 4096);
  if (!vm.datalayout.empty()) ir += vm.datalayout + "\n";
  if (!vm.triple.empty()) ir += vm.triple + "\n\n";
  for (const auto &tn : merged_types) ir += tn + " = type " + merged_type_map[tn] + "\n";
  if (!merged_types.empty()) ir += "\n";
  for (const auto &g : merged_globals) ir += g + "\n";
  if (!merged_globals.empty()) ir += "\n";
  ir += "define void @main() {\n";
  for (const auto &bl : body) ir += bl + "\n";
  ir += "}\n\n";
  for (const auto &fn : merged_decl_order) {
    const auto &d = merged_decls[fn];
    ir += "declare " + d.first;
    if (!d.second.empty()) ir += " " + d.second;
    ir += "\n";
  }
  ir += "\n";
  for (size_t i = 0; i < attr_list.size(); i++) {
    ir += "attributes #" + std::to_string(i) + " = " + attr_list[i] + "\n";
  }
  ir += "\n!dx.version = !{!" + std::to_string(ver_id) + "}\n";
  ir += "!dx.valver = !{!" + std::to_string(valver_id) + "}\n";
  ir += "!dx.shaderModel = !{!" + std::to_string(sm_id) + "}\n";
  if (merged_res_id >= 0) ir += "!dx.resources = !{!" + std::to_string(merged_res_id) + "}\n";
  ir += "!dx.entryPoints = !{!" + std::to_string(ep_id) + "}\n\n";
  for (const auto &kv : out_md) {
    ir += "!" + std::to_string(kv.first) + " = !{" + kv.second + "}\n";
  }

  if (const char *dp = std::getenv("D3D12MTL_DUMP_PTGS_VS")) {
    std::ofstream ofs(dp);
    if (ofs) ofs << ir;
  }

  if (!dxil_assemble_ir(ir, out_vs, err)) return false;
  if (out_inst_count) *out_inst_count = (uint32_t)gs_inst;
  if (out_pid_row) *out_pid_row = pid_out_row;
  if (out_pid_col) *out_pid_col = pid_out_col;
  return true;
}

}
