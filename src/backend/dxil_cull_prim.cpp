#include "dxil_cull_prim.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);
bool dxil_assemble_ir(const std::string &ir, std::vector<uint8_t> *out, std::string &err);

namespace {

thread_local bool g_cp_dup_clip = false;
thread_local bool g_cp_rename_cull = false;
thread_local bool g_cp_rename_clip = false;
thread_local int g_cp_pid_row = -1;
thread_local bool g_cp_stage_io_output = false;

bool cp_mem_contains(const void *buf, size_t len, const char *needle) {
  if (!buf || !len || !needle) return false;
  const size_t nlen = std::strlen(needle);
  if (!nlen || nlen > len) return false;
  const auto *p = static_cast<const uint8_t *>(buf);
  for (size_t i = 0; i + nlen <= len; i++) {
    if (std::memcmp(p + i, needle, nlen) == 0) return true;
  }
  return false;
}

std::vector<std::string> split_cp_lines(const std::string &s) {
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

std::string join_cp_lines(const std::vector<std::string> &v) {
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

std::string trim_cp(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_cp_md(const std::string &body) {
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
        fields.push_back(trim_cp(body.substr(start, i - start)));
        start = i + 1;
      }
    }
  }
  if (start <= body.size()) fields.push_back(trim_cp(body.substr(start)));
  return fields;
}

std::string join_cp_md(const std::vector<std::string> &fields) {
  std::string r;
  for (size_t i = 0; i < fields.size(); i++) {
    if (i) r += ", ";
    r += fields[i];
  }
  return r;
}

int parse_cp_md_ref(const std::string &s) {
  size_t p = s.find('!');
  if (p == std::string::npos || p + 1 >= s.size() || s[p + 1] < '0' || s[p + 1] > '9') return -1;
  return std::atoi(s.c_str() + p + 1);
}

int parse_cp_int(const std::string &s, int def = 0) {
  size_t p = s.find_last_of(' ');
  const char *c = (p == std::string::npos) ? s.c_str() : s.c_str() + p + 1;
  if ((*c >= '0' && *c <= '9') || *c == '-') return std::atoi(c);
  return def;
}

struct CpMd {
  std::map<int, std::string> body;
  std::map<int, size_t> line;
  int max_id = 0;
  int ep_id = -1;
  int sigs_id = -1;
  int prop_id = -1;
  std::string entry_fn;
};

bool parse_cp_md(const std::vector<std::string> &lines, CpMd &m) {
  static const std::regex node_re(R"(^!(\d+)\s*=\s*!\{(.*)\}\s*$)");
  static const std::regex ep_re(R"(^!dx\.entryPoints\s*=\s*!\{!(\d+)\})");
  for (size_t i = 0; i < lines.size(); i++) {
    const auto &l = lines[i];
    std::smatch sm;
    if (l.rfind("!dx.entryPoints", 0) == 0 && std::regex_search(l, sm, ep_re)) {
      m.ep_id = std::atoi(sm[1].str().c_str());
    } else if (!l.empty() && l[0] == '!' && std::regex_match(l, sm, node_re)) {
      int id = std::atoi(sm[1].str().c_str());
      if (id > m.max_id) m.max_id = id;
      m.body[id] = sm[2].str();
      m.line[id] = i;
    }
  }
  if (m.ep_id < 0 || !m.body.count(m.ep_id)) return false;
  auto epf = split_cp_md(m.body[m.ep_id]);
  if (epf.size() < 5) return false;
  size_t at = epf[0].find('@');
  if (at != std::string::npos) {
    size_t end = epf[0].find_first_of(" \t,)", at + 1);
    m.entry_fn = epf[0].substr(at, end == std::string::npos ? std::string::npos : end - at);
  }
  m.sigs_id = parse_cp_md_ref(epf[2]);
  m.prop_id = parse_cp_md_ref(epf[4]);
  return !m.entry_fn.empty() && m.sigs_id >= 0 && m.body.count(m.sigs_id);
}

struct SigElem {
  int md_id = -1;
  int sig_id = -1;
  std::string name;
  int comp_type = 0;
  int sysval = 0;
  std::string sem_idx;
  int interp = 0;
  int rows = 1;
  int cols = 1;
  int start_row = -1;
  int start_col = -1;
  std::string extra;
  std::vector<std::string> fields;
};

std::vector<SigElem> parse_sig_list(const CpMd &m, int list_id) {
  std::vector<SigElem> res;
  if (list_id < 0 || !m.body.count(list_id)) return res;
  for (const auto &tok : split_cp_md(m.body.at(list_id))) {
    int id = parse_cp_md_ref(tok);
    if (id < 0 || !m.body.count(id)) continue;
    auto f = split_cp_md(m.body.at(id));
    if (f.size() < 10) continue;
    SigElem e;
    e.md_id = id;
    e.sig_id = parse_cp_int(f[0], -1);
    e.name = f[1];
    e.comp_type = parse_cp_int(f[2], 0);
    e.sysval = parse_cp_int(f[3], 0);
    e.sem_idx = f[4];
    e.interp = parse_cp_int(f[5], 0);
    e.rows = parse_cp_int(f[6], 1);
    e.cols = parse_cp_int(f[7], 1);
    e.start_row = parse_cp_int(f[8], -1);
    e.start_col = parse_cp_int(f[9], -1);
    e.extra = f.size() > 10 ? f[10] : "null";
    e.fields = std::move(f);
    res.push_back(std::move(e));
  }
  return res;
}

std::string zero_for_type(const std::string &ty) {
  if (ty == "float" || ty == "half") return "0.000000e+00";
  if (ty == "i1") return "false";
  return "0";
}

void emit_behind_check(std::vector<std::string> &out, const std::string &ind, const std::string &p,
                       const std::string &val, std::string &res_reg) {
  out.push_back(ind + p + "bi = bitcast float " + val + " to i32");
  out.push_back(ind + p + "gt = icmp ugt i32 " + p + "bi, 2139095040");
  out.push_back(ind + p + "nz = icmp ne i32 " + p + "bi, -2147483648");
  out.push_back(ind + p + "beh = and i1 " + p + "gt, " + p + "nz");
  res_reg = p + "beh";
}

int max_cp_attr_id(const std::vector<std::string> &lines) {
  static const std::regex attr_re(R"(^attributes\s+#(\d+)\s*=)");
  int mx = 0;
  for (const auto &l : lines) {
    std::smatch sm;
    if (l.rfind("attributes ", 0) == 0 && std::regex_search(l, sm, attr_re)) {
      mx = std::max(mx, std::atoi(sm[1].str().c_str()));
    }
  }
  return mx;
}

void ensure_cp_decl(std::vector<std::string> &lines, const std::string &prefix, const std::string &decl) {
  for (const auto &l : lines) {
    if (l.rfind("declare ", 0) == 0 && l.find(prefix) != std::string::npos) return;
  }
  size_t pos = lines.size();
  for (size_t i = 0; i < lines.size(); i++) {
    if (lines[i].rfind("attributes ", 0) == 0 || lines[i].rfind("!", 0) == 0) { pos = i; break; }
  }
  lines.insert(lines.begin() + (ptrdiff_t)pos, decl);
}

void insert_cp_globals(std::vector<std::string> &lines, const std::vector<std::string> &globals) {
  if (globals.empty()) return;
  size_t pos = 0;
  for (size_t i = 0; i < lines.size(); i++) {
    if (lines[i].rfind("define ", 0) == 0) { pos = i; break; }
  }
  lines.insert(lines.begin() + (ptrdiff_t)pos, globals.begin(), globals.end());
}

void fix_split_block_phis(std::vector<std::string> &fn_lines,
                          const std::unordered_map<std::string, std::string> &remap,
                          size_t start_idx = 0) {
  if (remap.empty()) return;
  for (size_t idx = start_idx; idx < fn_lines.size(); idx++) {
    auto &l = fn_lines[idx];
    if (l.find(" = phi ") == std::string::npos) continue;
    for (const auto &kv : remap) {
      const char *suffixes[2] = {" ]", "]"};
      for (const char *suf : suffixes) {
        const std::string needle = ", %" + kv.first + suf;
        const std::string repl = ", %" + kv.second + suf;
        size_t pos = 0;
        while ((pos = l.find(needle, pos)) != std::string::npos) {
          l.replace(pos, needle.size(), repl);
          pos += repl.size();
        }
      }
    }
  }
}

int rewrite_gs_cull_ir(std::string &ir, std::string &err) {
  auto lines = split_cp_lines(ir);
  CpMd md;
  if (!parse_cp_md(lines, md)) return 0;
  if (md.prop_id < 0 || !md.body.count(md.prop_id)) return 0;
  auto pf = split_cp_md(md.body[md.prop_id]);
  int gs_md_id = -1;
  for (size_t i = 0; i + 1 < pf.size(); i += 2) {
    if (parse_cp_int(pf[i], -1) == 1) {
      gs_md_id = parse_cp_md_ref(pf[i + 1]);
      break;
    }
  }
  if (gs_md_id < 0 || !md.body.count(gs_md_id)) return 0;
  auto gsf = split_cp_md(md.body[gs_md_id]);
  if (gsf.size() < 4) return 0;
  const int orig_max_verts = parse_cp_int(gsf[1], 0);
  const int stream_mask = parse_cp_int(gsf[2], 1);
  const int out_topo = parse_cp_int(gsf[3], 0);
  if (orig_max_verts <= 0 || stream_mask != 1) return 0;
  const int vpp = (out_topo == 1) ? 1 : (out_topo == 3 ? 2 : (out_topo == 5 ? 3 : 0));
  if (vpp == 0) return 0;

  auto sigs = split_cp_md(md.body[md.sigs_id]);
  if (sigs.size() < 2) return 0;
  const int out_list_id = parse_cp_md_ref(sigs[1]);
  auto out_elems = parse_sig_list(md, out_list_id);
  if (out_elems.empty()) return 0;

  std::map<std::tuple<int, int, int>, int> cull_bit;
  int next_cbit = 0;
  for (auto &e : out_elems) {
    if (e.sysval == 7) {
      for (int r = 0; r < e.rows; r++) {
        for (int c = 0; c < e.cols; c++) {
          if (next_cbit < 8) cull_bit[{e.sig_id, r, c}] = next_cbit++;
        }
      }
    }
  }
  if (next_cbit == 0) return 0;

  size_t def_line = lines.size(), end_line = lines.size();
  for (size_t i = 0; i < lines.size(); i++) {
    if (lines[i].rfind("define ", 0) == 0 && lines[i].find(md.entry_fn + "(") != std::string::npos) {
      def_line = i;
      for (size_t j = i + 1; j < lines.size(); j++) {
        if (lines[j] == "}") { end_line = j; break; }
      }
      break;
    }
  }
  if (def_line >= lines.size() || end_line >= lines.size()) return 0;

  static const std::regex st_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.storeOutput\.(f32|i32|f16|i16|i1)\(i32\s+5,\s*i32\s+(\d+),\s*i32\s+(\d+),\s*i8\s+(\d+),\s*(float|i32|half|i16|i1)\s+([^)]+)\).*$)");
  static const std::regex emit_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.(emitStream|cutStream|emitThenCutStream)\(i32\s+(97|98|99),\s*i8\s+(\d+)\).*$)");
  static const std::regex num_lbl_re(R"(^;\s*<label>:(\d+).*)");
  static const std::regex nam_lbl_re(R"(^([A-Za-z0-9_.$]+):(?:\s*;.*)?$)");

  struct Slot {
    int sig_id;
    int row;
    int col;
    std::string ty;
    std::string suf;
    int id;
  };
  std::map<std::tuple<int, int, int>, int> slot_idx;
  std::vector<Slot> slots;
  for (size_t i = def_line; i < end_line; i++) {
    if (lines[i].find("@dx.op.storeOutput.") == std::string::npos) continue;
    std::smatch sm;
    if (!std::regex_match(lines[i], sm, st_re)) {
      err = "gs_cull: dynamic row storeOutput";
      return 0;
    }
    int sid = std::atoi(sm[3].str().c_str());
    int row = std::atoi(sm[4].str().c_str());
    int col = std::atoi(sm[5].str().c_str());
    auto key = std::make_tuple(sid, row, col);
    if (!slot_idx.count(key)) {
      int id = (int)slots.size();
      slot_idx[key] = id;
      slots.push_back({sid, row, col, sm[6].str(), sm[2].str(), id});
    }
  }
  if (slots.empty()) return 0;

  for (const auto &e : out_elems) {
    if (e.sysval == 7) {
      auto f = e.fields;
      f[1] = "!\"__D3DMTL_CULL\"";
      f[3] = "i8 0";
      lines[md.line[e.md_id]] = "!" + std::to_string(e.md_id) + " = !{" + join_cp_md(f) + "}";
    }
  }
  int new_max_verts = orig_max_verts;
  if (vpp == 2 && orig_max_verts > 1) new_max_verts = std::min(1024, std::max(orig_max_verts, (orig_max_verts - 1) * 2));
  if (vpp == 3 && orig_max_verts > 2) new_max_verts = std::min(1024, std::max(orig_max_verts, (orig_max_verts - 2) * 3));
  gsf[1] = "i32 " + std::to_string(new_max_verts);
  lines[md.line[gs_md_id]] = "!" + std::to_string(gs_md_id) + " = !{" + join_cp_md(gsf) + "}";

  size_t pro_line = end_line;
  for (size_t j = def_line + 1; j < end_line; j++) {
    if (!lines[j].empty() && lines[j][0] == ' ' && lines[j].find(" = alloca ") == std::string::npos) {
      pro_line = j;
      break;
    }
  }
  if (pro_line >= end_line) return 0;

  std::vector<std::string> pro;
  pro.push_back("  %__gc_cm = alloca i32");
  pro.push_back("  store i32 0, i32* %__gc_cm");
  if (vpp >= 2) {
    pro.push_back("  %__gc_p0m = alloca i32");
    pro.push_back("  store i32 0, i32* %__gc_p0m");
    pro.push_back("  %__gc_len = alloca i32");
    pro.push_back("  store i32 0, i32* %__gc_len");
  }
  if (vpp == 3) {
    pro.push_back("  %__gc_p1m = alloca i32");
    pro.push_back("  store i32 0, i32* %__gc_p1m");
  }
  for (const auto &s : slots) {
    const std::string z = zero_for_type(s.ty);
    const std::string k = std::to_string(s.id);
    pro.push_back("  %__gc_c_" + k + " = alloca " + s.ty);
    pro.push_back("  store " + s.ty + " " + z + ", " + s.ty + "* %__gc_c_" + k);
    if (vpp >= 2) {
      pro.push_back("  %__gc_p0_" + k + " = alloca " + s.ty);
      pro.push_back("  store " + s.ty + " " + z + ", " + s.ty + "* %__gc_p0_" + k);
    }
    if (vpp == 3) {
      pro.push_back("  %__gc_p1_" + k + " = alloca " + s.ty);
      pro.push_back("  store " + s.ty + " " + z + ", " + s.ty + "* %__gc_p1_" + k);
    }
  }

  std::vector<std::string> fn_out;
  std::unordered_map<std::string, std::string> blk_remap;
  std::string cur_orig_blk = "0";
  int uid = 0;
  bool need_cut_decl = false;

  auto emit_vertex_from = [&](const std::string &ind, const std::string &tag, const std::string &pfx,
                              const std::string &stream) {
    for (const auto &s : slots) {
      const std::string k = std::to_string(s.id);
      const std::string r = "%__gc_" + tag + "_" + k;
      fn_out.push_back(ind + r + " = load " + s.ty + ", " + s.ty + "* %__gc_" + pfx + "_" + k);
      fn_out.push_back(ind + "call void @dx.op.storeOutput." + s.suf + "(i32 5, i32 " + std::to_string(s.sig_id) +
                       ", i32 " + std::to_string(s.row) + ", i8 " + std::to_string(s.col) + ", " + s.ty + " " + r + ")");
    }
    fn_out.push_back(ind + "call void @dx.op.emitStream(i32 97, i8 " + stream + ")");
  };

  for (size_t i = def_line; i <= end_line; i++) {
    if (i == pro_line) {
      for (const auto &pl : pro) fn_out.push_back(pl);
    }
    const auto &l = lines[i];
    std::smatch sm;
    if (std::regex_match(l, sm, num_lbl_re)) {
      cur_orig_blk = sm[1].str();
      fn_out.push_back(l);
      continue;
    }
    if (std::regex_match(l, sm, nam_lbl_re)) {
      cur_orig_blk = sm[1].str();
      fn_out.push_back(l);
      continue;
    }
    if (l.find("@dx.op.storeOutput.") != std::string::npos && std::regex_match(l, sm, st_re)) {
      const std::string ind = sm[1].str();
      int sid = std::atoi(sm[3].str().c_str());
      int row = std::atoi(sm[4].str().c_str());
      int col = std::atoi(sm[5].str().c_str());
      const std::string ty = sm[6].str();
      const std::string val = trim_cp(sm[7].str());
      int id = slot_idx[{sid, row, col}];
      fn_out.push_back(ind + "store " + ty + " " + val + ", " + ty + "* %__gc_c_" + std::to_string(id));
      auto cit = cull_bit.find({sid, row, col});
      if (cit != cull_bit.end() && ty == "float") {
        const int bit = 1 << cit->second;
        const std::string p = "%__gc_cb" + std::to_string(++uid) + "_";
        std::string beh;
        emit_behind_check(fn_out, ind, p, val, beh);
        fn_out.push_back(ind + p + "old = load i32, i32* %__gc_cm");
        fn_out.push_back(ind + p + "clr = and i32 " + p + "old, " + std::to_string(~bit));
        fn_out.push_back(ind + p + "set = or i32 " + p + "clr, " + std::to_string(bit));
        fn_out.push_back(ind + p + "nxt = select i1 " + beh + ", i32 " + p + "set, i32 " + p + "clr");
        fn_out.push_back(ind + "store i32 " + p + "nxt, i32* %__gc_cm");
      }
      continue;
    }
    if (l.find("@dx.op.") != std::string::npos && std::regex_match(l, sm, emit_re)) {
      const std::string ind = sm[1].str();
      const std::string op = sm[2].str();
      const std::string stream = sm[4].str();
      if (op == "cutStream") {
        if (vpp >= 2) fn_out.push_back(ind + "store i32 0, i32* %__gc_len");
        continue;
      }
      const bool is_cut = (op == "emitThenCutStream");
      const std::string id = std::to_string(++uid);
      const std::string p = "%__gc_e" + id + "_";
      const std::string end_lbl = "__gc_e" + id + "_end";
      if (vpp == 1) {
        const std::string do_lbl = "__gc_e" + id + "_do";
        fn_out.push_back(ind + p + "m = load i32, i32* %__gc_cm");
        fn_out.push_back(ind + p + "ok = icmp eq i32 " + p + "m, 0");
        fn_out.push_back(ind + "br i1 " + p + "ok, label %" + do_lbl + ", label %" + end_lbl);
        fn_out.push_back(do_lbl + ":");
        emit_vertex_from(ind, "v" + id, "c", stream);
        fn_out.push_back(ind + "br label %" + end_lbl);
        fn_out.push_back(end_lbl + ":");
        blk_remap[cur_orig_blk] = end_lbl;
      } else if (vpp == 2) {
        need_cut_decl = true;
        const std::string do_lbl = "__gc_e" + id + "_do";
        const std::string sh_lbl = "__gc_e" + id + "_sh";
        fn_out.push_back(ind + p + "len = load i32, i32* %__gc_len");
        fn_out.push_back(ind + p + "m0 = load i32, i32* %__gc_p0m");
        fn_out.push_back(ind + p + "mc = load i32, i32* %__gc_cm");
        fn_out.push_back(ind + p + "has = icmp uge i32 " + p + "len, 1");
        fn_out.push_back(ind + p + "all = and i32 " + p + "m0, " + p + "mc");
        fn_out.push_back(ind + p + "keep = icmp eq i32 " + p + "all, 0");
        fn_out.push_back(ind + p + "go = and i1 " + p + "has, " + p + "keep");
        fn_out.push_back(ind + "br i1 " + p + "go, label %" + do_lbl + ", label %" + sh_lbl);
        fn_out.push_back(do_lbl + ":");
        emit_vertex_from(ind, "l0_" + id, "p0", stream);
        emit_vertex_from(ind, "l1_" + id, "c", stream);
        fn_out.push_back(ind + "call void @dx.op.cutStream(i32 98, i8 " + stream + ")");
        fn_out.push_back(ind + "br label %" + sh_lbl);
        fn_out.push_back(sh_lbl + ":");
        if (is_cut) {
          fn_out.push_back(ind + "store i32 0, i32* %__gc_len");
        } else {
          for (const auto &s : slots) {
            const std::string k = std::to_string(s.id);
            fn_out.push_back(ind + p + "sc_" + k + " = load " + s.ty + ", " + s.ty + "* %__gc_c_" + k);
            fn_out.push_back(ind + "store " + s.ty + " " + p + "sc_" + k + ", " + s.ty + "* %__gc_p0_" + k);
          }
          fn_out.push_back(ind + "store i32 " + p + "mc, i32* %__gc_p0m");
          fn_out.push_back(ind + p + "nlen = add i32 " + p + "len, 1");
          fn_out.push_back(ind + "store i32 " + p + "nlen, i32* %__gc_len");
        }
        blk_remap[cur_orig_blk] = sh_lbl;
      } else {
        need_cut_decl = true;
        const std::string do_lbl = "__gc_e" + id + "_do";
        const std::string ev_lbl = "__gc_e" + id + "_ev";
        const std::string od_lbl = "__gc_e" + id + "_od";
        const std::string sh_lbl = "__gc_e" + id + "_sh";
        fn_out.push_back(ind + p + "len = load i32, i32* %__gc_len");
        fn_out.push_back(ind + p + "m0 = load i32, i32* %__gc_p0m");
        fn_out.push_back(ind + p + "m1 = load i32, i32* %__gc_p1m");
        fn_out.push_back(ind + p + "mc = load i32, i32* %__gc_cm");
        fn_out.push_back(ind + p + "has = icmp uge i32 " + p + "len, 2");
        fn_out.push_back(ind + p + "a01 = and i32 " + p + "m0, " + p + "m1");
        fn_out.push_back(ind + p + "all = and i32 " + p + "a01, " + p + "mc");
        fn_out.push_back(ind + p + "keep = icmp eq i32 " + p + "all, 0");
        fn_out.push_back(ind + p + "go = and i1 " + p + "has, " + p + "keep");
        fn_out.push_back(ind + "br i1 " + p + "go, label %" + do_lbl + ", label %" + sh_lbl);
        fn_out.push_back(do_lbl + ":");
        fn_out.push_back(ind + p + "par = and i32 " + p + "len, 1");
        fn_out.push_back(ind + p + "odd = icmp ne i32 " + p + "par, 0");
        fn_out.push_back(ind + "br i1 " + p + "odd, label %" + od_lbl + ", label %" + ev_lbl);
        fn_out.push_back(ev_lbl + ":");
        emit_vertex_from(ind, "te0_" + id, "p0", stream);
        emit_vertex_from(ind, "te1_" + id, "p1", stream);
        emit_vertex_from(ind, "te2_" + id, "c", stream);
        fn_out.push_back(ind + "call void @dx.op.cutStream(i32 98, i8 " + stream + ")");
        fn_out.push_back(ind + "br label %" + sh_lbl);
        fn_out.push_back(od_lbl + ":");
        emit_vertex_from(ind, "to0_" + id, "p0", stream);
        emit_vertex_from(ind, "to1_" + id, "c", stream);
        emit_vertex_from(ind, "to2_" + id, "p1", stream);
        fn_out.push_back(ind + "call void @dx.op.cutStream(i32 98, i8 " + stream + ")");
        fn_out.push_back(ind + "br label %" + sh_lbl);
        fn_out.push_back(sh_lbl + ":");
        if (is_cut) {
          fn_out.push_back(ind + "store i32 0, i32* %__gc_len");
        } else {
          for (const auto &s : slots) {
            const std::string k = std::to_string(s.id);
            fn_out.push_back(ind + p + "s1_" + k + " = load " + s.ty + ", " + s.ty + "* %__gc_p1_" + k);
            fn_out.push_back(ind + "store " + s.ty + " " + p + "s1_" + k + ", " + s.ty + "* %__gc_p0_" + k);
            fn_out.push_back(ind + p + "sc_" + k + " = load " + s.ty + ", " + s.ty + "* %__gc_c_" + k);
            fn_out.push_back(ind + "store " + s.ty + " " + p + "sc_" + k + ", " + s.ty + "* %__gc_p1_" + k);
          }
          fn_out.push_back(ind + "store i32 " + p + "m1, i32* %__gc_p0m");
          fn_out.push_back(ind + "store i32 " + p + "mc, i32* %__gc_p1m");
          fn_out.push_back(ind + p + "nlen = add i32 " + p + "len, 1");
          fn_out.push_back(ind + "store i32 " + p + "nlen, i32* %__gc_len");
        }
        blk_remap[cur_orig_blk] = sh_lbl;
      }
      continue;
    }
    fn_out.push_back(l);
  }
  fix_split_block_phis(fn_out, blk_remap);

  std::vector<std::string> out_lines;
  out_lines.reserve(lines.size() + fn_out.size());
  for (size_t i = 0; i < def_line; i++) {
    if (trim_cp(lines[i]).rfind("!dx.viewIdState = ", 0) == 0) continue;
    out_lines.push_back(lines[i]);
  }
  for (auto &fl : fn_out) out_lines.push_back(std::move(fl));
  for (size_t i = end_line + 1; i < lines.size(); i++) {
    if (trim_cp(lines[i]).rfind("!dx.viewIdState = ", 0) == 0) continue;
    out_lines.push_back(lines[i]);
  }
  if (need_cut_decl) {
    const int aid = max_cp_attr_id(out_lines) + 1;
    const std::string a_nw = "#" + std::to_string(aid);
    ensure_cp_decl(out_lines, "@dx.op.cutStream(", "declare void @dx.op.cutStream(i32, i8) " + a_nw);
    size_t ap = out_lines.size();
    for (size_t i = 0; i < out_lines.size(); i++) {
      if (out_lines[i].rfind("!", 0) == 0) { ap = i; break; }
    }
    out_lines.insert(out_lines.begin() + (ptrdiff_t)ap, "attributes " + a_nw + " = { nounwind }");
  }
  ir = join_cp_lines(out_lines);
  return 1;
}

int rewrite_ms_cull_clip_ir(std::string &ir, std::string &) {
  auto lines = split_cp_lines(ir);
  CpMd md;
  if (!parse_cp_md(lines, md)) return 0;
  if (md.prop_id < 0 || !md.body.count(md.prop_id)) return 0;
  auto pf = split_cp_md(md.body[md.prop_id]);
  int ms_md_id = -1;
  for (size_t i = 0; i + 1 < pf.size(); i += 2) {
    if (parse_cp_int(pf[i], -1) == 9) {
      ms_md_id = parse_cp_md_ref(pf[i + 1]);
      break;
    }
  }
  if (ms_md_id < 0 || !md.body.count(ms_md_id)) return 0;
  auto msf = split_cp_md(md.body[ms_md_id]);
  if (msf.size() < 4) return 0;
  int nt_id = parse_cp_md_ref(msf[0]);
  int total_threads = 1;
  if (nt_id >= 0 && md.body.count(nt_id)) {
    auto ntf = split_cp_md(md.body[nt_id]);
    if (ntf.size() >= 3) {
      total_threads = std::max(1, parse_cp_int(ntf[0], 1) * parse_cp_int(ntf[1], 1) * parse_cp_int(ntf[2], 1));
    }
  }
  const int max_verts = parse_cp_int(msf[1], 0);
  const int max_prims = parse_cp_int(msf[2], 0);
  const int out_topo = parse_cp_int(msf[3], 0);
  const int vpp = (out_topo == 1) ? 2 : (out_topo == 2 ? 3 : 0);

  auto sigs = split_cp_md(md.body[md.sigs_id]);
  if (sigs.size() < 3) return 0;
  const int vout_list_id = parse_cp_md_ref(sigs[1]);
  const int pout_list_id = parse_cp_md_ref(sigs[2]);
  auto vout_elems = parse_sig_list(md, vout_list_id);
  auto pout_elems = parse_sig_list(md, pout_list_id);

  std::map<std::tuple<int, int, int>, int> cull_bit;
  int next_cbit = 0;
  std::vector<SigElem> clip_elems;
  int max_sig_id = -1;
  int max_used_row = -1;
  for (const auto &e : vout_elems) {
    if (e.sig_id > max_sig_id) max_sig_id = e.sig_id;
    if (e.start_row >= 0) max_used_row = std::max(max_used_row, e.start_row + e.rows - 1);
    if (e.sysval == 7) {
      for (int r = 0; r < e.rows; r++)
        for (int c = 0; c < e.cols; c++)
          if (next_cbit < 8) cull_bit[{e.sig_id, r, c}] = next_cbit++;
    } else if (e.sysval == 6 && g_cp_dup_clip) {
      clip_elems.push_back(e);
    }
  }
  int cull_prim_sig_id = -1;
  bool had_cull_prim = false;
  for (const auto &pe : pout_elems) {
    if (pe.sysval == 30) {
      cull_prim_sig_id = pe.sig_id;
      had_cull_prim = true;
    }
  }
  const bool line_degen = (vpp == 2) && (next_cbit > 0 || had_cull_prim) && max_verts > 0 && max_prims > 0;
  const bool do_cull = ((next_cbit > 0 && max_verts > 0 && max_prims > 0 && vpp >= 2) || line_degen);
  const bool do_clip = !clip_elems.empty();
  if (!do_cull && !do_clip) return 0;

  std::vector<std::string> extra_md;
  int next_md = md.max_id + 1;
  std::unordered_map<int, int> clip_dup_sig;
  if (do_clip && vout_list_id >= 0) {
    auto vlist_toks = split_cp_md(md.body[vout_list_id]);
    for (const auto &ce : clip_elems) {
      const int new_sid = ++max_sig_id;
      const int new_mid = next_md++;
      clip_dup_sig[ce.sig_id] = new_sid;
      auto df = ce.fields;
      df[0] = "i32 " + std::to_string(new_sid);
      df[1] = "!\"__D3DMTL_CLIP\"";
      df[3] = "i8 0";
      extra_md.push_back("!" + std::to_string(new_mid) + " = !{" + join_cp_md(df) + "}");
      vlist_toks.push_back("!" + std::to_string(new_mid));

      auto of = ce.fields;
      const int moved_row = max_used_row + 1;
      max_used_row += ce.rows;
      of[8] = "i32 " + std::to_string(moved_row);
      of[9] = "i8 0";
      lines[md.line[ce.md_id]] = "!" + std::to_string(ce.md_id) + " = !{" + join_cp_md(of) + "}";
    }
    lines[md.line[vout_list_id]] = "!" + std::to_string(vout_list_id) + " = !{" + join_cp_md(vlist_toks) + "}";
  }

  if (do_cull) {
    for (const auto &e : vout_elems) {
      if (e.sysval == 7) {
        auto f = e.fields;
        f[1] = "!\"__D3DMTL_CULL\"";
        f[3] = "i8 0";
        lines[md.line[e.md_id]] = "!" + std::to_string(e.md_id) + " = !{" + join_cp_md(f) + "}";
      }
    }
    if (line_degen) {
      if (had_cull_prim && pout_list_id >= 0 && md.body.count(pout_list_id)) {
        std::vector<std::string> kept;
        for (const auto &pe : pout_elems) {
          if (pe.sysval != 30) kept.push_back("!" + std::to_string(pe.md_id));
        }
        if (kept.empty()) {
          sigs[2] = "null";
          lines[md.line[md.sigs_id]] = "!" + std::to_string(md.sigs_id) + " = !{" + join_cp_md(sigs) + "}";
        } else {
          lines[md.line[pout_list_id]] = "!" + std::to_string(pout_list_id) + " = !{" + join_cp_md(kept) + "}";
        }
      }
    } else if (!had_cull_prim) {
      int max_psig = -1;
      for (const auto &pe : pout_elems) {
        if (pe.sig_id > max_psig) max_psig = pe.sig_id;
      }
      cull_prim_sig_id = max_psig + 1;
      const int idx_mid = next_md++;
      const int use_mid = next_md++;
      const int cp_mid = next_md++;
      extra_md.push_back("!" + std::to_string(idx_mid) + " = !{i32 0}");
      extra_md.push_back("!" + std::to_string(use_mid) + " = !{i32 3, i32 1}");
      extra_md.push_back("!" + std::to_string(cp_mid) + " = !{i32 " + std::to_string(cull_prim_sig_id) +
                         ", !\"SV_CullPrimitive\", i8 1, i8 30, !" + std::to_string(idx_mid) +
                         ", i8 1, i32 1, i8 1, i32 -1, i8 -1, !" + std::to_string(use_mid) + "}");
      if (pout_list_id >= 0 && md.body.count(pout_list_id)) {
        auto ptoks = split_cp_md(md.body[pout_list_id]);
        ptoks.push_back("!" + std::to_string(cp_mid));
        lines[md.line[pout_list_id]] = "!" + std::to_string(pout_list_id) + " = !{" + join_cp_md(ptoks) + "}";
      } else {
        const int new_plist = next_md++;
        extra_md.push_back("!" + std::to_string(new_plist) + " = !{!" + std::to_string(cp_mid) + "}");
        sigs[2] = "!" + std::to_string(new_plist);
        lines[md.line[md.sigs_id]] = "!" + std::to_string(md.sigs_id) + " = !{" + join_cp_md(sigs) + "}";
      }
    }
  }

  size_t def_line = lines.size(), end_line = lines.size();
  for (size_t i = 0; i < lines.size(); i++) {
    if (lines[i].rfind("define ", 0) == 0 && lines[i].find(md.entry_fn + "(") != std::string::npos) {
      def_line = i;
      for (size_t j = i + 1; j < lines.size(); j++) {
        if (lines[j] == "}") { end_line = j; break; }
      }
      break;
    }
  }
  if (def_line >= lines.size() || end_line >= lines.size()) return 0;

  size_t pro_line = end_line;
  for (size_t j = def_line + 1; j < end_line; j++) {
    if (!lines[j].empty() && lines[j][0] == ' ' && lines[j].find(" = alloca ") == std::string::npos) {
      pro_line = j;
      break;
    }
  }
  if (pro_line >= end_line) return 0;

  static const std::regex svo_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.storeVertexOutput\.f32\(i32\s+171,\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i8\s+(\d+),\s*float\s+([^,]+),\s*i32\s+([^)]+)\).*$)");
  static const std::regex spo_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.storePrimitiveOutput\.(i32|i1)\(i32\s+172,\s*i32\s+(\d+),\s*i32\s+[^,]+,\s*i8\s+[^,]+,\s*(i32|i1)\s+([^,]+),\s*i32\s+([^)]+)\).*$)");
  static const std::regex ei_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.emitIndices\(i32\s+169,\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^)]+)\).*$)");
  static const std::regex mc_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.setMeshOutputCounts\(i32\s+168,\s*i32\s+([^,]+),\s*i32\s+([^)]+)\).*$)");
  static const std::regex ret_re(R"(^(\s*)ret\s+void\s*$)");
  static const std::regex num_lbl_re(R"(^;\s*<label>:(\d+).*)");
  static const std::regex nam_lbl_re(R"(^([A-Za-z0-9_.$]+):(?:\s*;.*)?$)");

  const std::string mv_s = std::to_string(max_verts);
  const std::string mp_s = std::to_string(max_prims);
  const std::string vpp_s = std::to_string(vpp);
  const std::string tt_s = std::to_string(total_threads);

  std::vector<std::string> pro;
  std::string pro_end_lbl;
  if (do_cull) {
    pro.push_back("  %__mc_tid = call i32 @dx.op.flattenedThreadIdInGroup.i32(i32 96)");
    pro.push_back("  %__mc_t0 = icmp eq i32 %__mc_tid, 0");
    pro.push_back("  br i1 %__mc_t0, label %__mc_z0, label %__mc_zv_h");
    pro.push_back("__mc_z0:");
    pro.push_back("  store i32 0, i32 addrspace(3)* @__mc_pcount, align 4");
    pro.push_back("  br label %__mc_zv_h");
    pro.push_back("__mc_zv_h:");
    pro.push_back("  %__mc_vi = phi i32 [ %__mc_tid, %__mc_z0 ], [ %__mc_tid, %entry_split_src ], [ %__mc_vn, %__mc_zv_b ]");
    pro.push_back("  %__mc_vc = icmp ult i32 %__mc_vi, " + mv_s);
    pro.push_back("  br i1 %__mc_vc, label %__mc_zv_b, label %__mc_zv_d");
    pro.push_back("__mc_zv_b:");
    pro.push_back("  %__mc_vp = getelementptr inbounds [" + mv_s + " x i32], [" + mv_s +
                  " x i32] addrspace(3)* @__mc_cmask, i32 0, i32 %__mc_vi");
    pro.push_back("  store i32 0, i32 addrspace(3)* %__mc_vp, align 4");
    pro.push_back("  %__mc_vn = add i32 %__mc_vi, " + tt_s);
    pro.push_back("  br label %__mc_zv_h");
    pro.push_back("__mc_zv_d:");
    if (had_cull_prim) {
      pro.push_back("  br label %__mc_zp_h");
      pro.push_back("__mc_zp_h:");
      pro.push_back("  %__mc_pi = phi i32 [ %__mc_tid, %__mc_zv_d ], [ %__mc_pn, %__mc_zp_b ]");
      pro.push_back("  %__mc_pc = icmp ult i32 %__mc_pi, " + mp_s);
      pro.push_back("  br i1 %__mc_pc, label %__mc_zp_b, label %__mc_zp_d");
      pro.push_back("__mc_zp_b:");
      pro.push_back("  %__mc_pp = getelementptr inbounds [" + mp_s + " x i32], [" + mp_s +
                    " x i32] addrspace(3)* @__mc_cull, i32 0, i32 %__mc_pi");
      pro.push_back("  store i32 0, i32 addrspace(3)* %__mc_pp, align 4");
      pro.push_back("  %__mc_pn = add i32 %__mc_pi, " + tt_s);
      pro.push_back("  br label %__mc_zp_h");
      pro.push_back("__mc_zp_d:");
      pro_end_lbl = "__mc_zp_d";
    } else {
      pro_end_lbl = "__mc_zv_d";
    }
    pro.push_back("  call void @dx.op.barrier(i32 80, i32 8)");
  }

  std::vector<std::string> fn_out;
  std::unordered_map<std::string, std::string> blk_remap;
  std::string entry_lbl = "0";
  bool found_entry_lbl = false;
  std::string cur_orig_blk;
  size_t post_pro_idx = 0;
  int uid = 0;

  for (size_t i = def_line; i <= end_line; i++) {
    const auto &l = lines[i];
    std::smatch sm;
    if (i > def_line && i < pro_line) {
      if (std::regex_match(l, sm, num_lbl_re)) { entry_lbl = sm[1].str(); found_entry_lbl = true; }
      else if (std::regex_match(l, sm, nam_lbl_re)) { entry_lbl = sm[1].str(); found_entry_lbl = true; }
    }
    if (i == pro_line && do_cull) {
      if (!found_entry_lbl) entry_lbl = "0";
      cur_orig_blk = entry_lbl;
      for (auto pl : pro) {
        size_t pos = pl.find("entry_split_src");
        if (pos != std::string::npos) pl.replace(pos, 15, entry_lbl);
        fn_out.push_back(std::move(pl));
      }
      post_pro_idx = fn_out.size();
      blk_remap[entry_lbl] = pro_end_lbl;
    }
    if (i >= pro_line) {
      if (std::regex_match(l, sm, num_lbl_re)) {
        cur_orig_blk = sm[1].str();
        fn_out.push_back(l);
        continue;
      }
      if (std::regex_match(l, sm, nam_lbl_re)) {
        cur_orig_blk = sm[1].str();
        fn_out.push_back(l);
        continue;
      }
    }
    if (l.find("@dx.op.storeVertexOutput.f32(") != std::string::npos && std::regex_match(l, sm, svo_re)) {
      const std::string ind = sm[1].str();
      const int sid = std::atoi(sm[2].str().c_str());
      const std::string row_s = trim_cp(sm[3].str());
      const int col = std::atoi(sm[4].str().c_str());
      const std::string val = trim_cp(sm[5].str());
      const std::string vidx = trim_cp(sm[6].str());
      fn_out.push_back(l);
      auto dcit = clip_dup_sig.find(sid);
      if (dcit != clip_dup_sig.end()) {
        fn_out.push_back(ind + "call void @dx.op.storeVertexOutput.f32(i32 171, i32 " + std::to_string(dcit->second) +
                         ", i32 " + row_s + ", i8 " + std::to_string(col) + ", float " + val + ", i32 " + vidx + ")");
      }
      if (do_cull) {
        int row = parse_cp_int(row_s, 0);
        auto cit = cull_bit.find({sid, row, col});
        if (cit != cull_bit.end()) {
          const int bit = 1 << cit->second;
          const std::string p = "%__mc_cb" + std::to_string(++uid) + "_";
          std::string beh;
          emit_behind_check(fn_out, ind, p, val, beh);
          fn_out.push_back(ind + p + "bit = select i1 " + beh + ", i32 " + std::to_string(bit) + ", i32 0");
          fn_out.push_back(ind + p + "ptr = getelementptr inbounds [" + mv_s + " x i32], [" + mv_s +
                           " x i32] addrspace(3)* @__mc_cmask, i32 0, i32 " + vidx);
          fn_out.push_back(ind + p + "old = atomicrmw or i32 addrspace(3)* " + p + "ptr, i32 " + p + "bit acq_rel");
        }
      }
      continue;
    }
    if (do_cull && l.find("@dx.op.setMeshOutputCounts(") != std::string::npos && std::regex_match(l, sm, mc_re)) {
      const std::string ind = sm[1].str();
      const std::string np = trim_cp(sm[3].str());
      fn_out.push_back(l);
      fn_out.push_back(ind + "store i32 " + np + ", i32 addrspace(3)* @__mc_pcount, align 4");
      continue;
    }
    if (do_cull && l.find("@dx.op.emitIndices(") != std::string::npos && std::regex_match(l, sm, ei_re)) {
      const std::string ind = sm[1].str();
      const std::string pidx = trim_cp(sm[2].str());
      const std::string v0 = trim_cp(sm[3].str());
      const std::string v1 = trim_cp(sm[4].str());
      const std::string v2 = trim_cp(sm[5].str());
      const std::string p = "%__mc_ei" + std::to_string(++uid) + "_";
      if (!line_degen) fn_out.push_back(l);
      const std::string arr_ty = "[" + mp_s + " x [" + vpp_s + " x i32]]";
      fn_out.push_back(ind + p + "p0 = getelementptr inbounds " + arr_ty + ", " + arr_ty +
                       " addrspace(3)* @__mc_idx, i32 0, i32 " + pidx + ", i32 0");
      fn_out.push_back(ind + "store i32 " + v0 + ", i32 addrspace(3)* " + p + "p0, align 4");
      fn_out.push_back(ind + p + "p1 = getelementptr inbounds " + arr_ty + ", " + arr_ty +
                       " addrspace(3)* @__mc_idx, i32 0, i32 " + pidx + ", i32 1");
      fn_out.push_back(ind + "store i32 " + v1 + ", i32 addrspace(3)* " + p + "p1, align 4");
      if (vpp == 3) {
        fn_out.push_back(ind + p + "p2 = getelementptr inbounds " + arr_ty + ", " + arr_ty +
                         " addrspace(3)* @__mc_idx, i32 0, i32 " + pidx + ", i32 2");
        fn_out.push_back(ind + "store i32 " + v2 + ", i32 addrspace(3)* " + p + "p2, align 4");
      }
      continue;
    }
    if (do_cull && had_cull_prim && l.find("@dx.op.storePrimitiveOutput.") != std::string::npos &&
        std::regex_match(l, sm, spo_re)) {
      const int sid = std::atoi(sm[3].str().c_str());
      if (sid == cull_prim_sig_id) {
        const std::string ind = sm[1].str();
        const std::string ty = sm[4].str();
        const std::string val = trim_cp(sm[5].str());
        const std::string pidx = trim_cp(sm[6].str());
        const std::string p = "%__mc_cp" + std::to_string(++uid) + "_";
        std::string v32 = val;
        if (ty == "i1") {
          fn_out.push_back(ind + p + "z = zext i1 " + val + " to i32");
          v32 = p + "z";
        }
        fn_out.push_back(ind + p + "ptr = getelementptr inbounds [" + mp_s + " x i32], [" + mp_s +
                         " x i32] addrspace(3)* @__mc_cull, i32 0, i32 " + pidx);
        fn_out.push_back(ind + "store i32 " + v32 + ", i32 addrspace(3)* " + p + "ptr, align 4");
        continue;
      }
    }
    if (do_cull && std::regex_match(l, sm, ret_re)) {
      const std::string ind = sm[1].str();
      const std::string id = std::to_string(++uid);
      const std::string p = "%__mc_ep" + id + "_";
      const std::string h_lbl = "__mc_ep" + id + "_h";
      const std::string b_lbl = "__mc_ep" + id + "_b";
      const std::string d_lbl = "__mc_ep" + id + "_d";
      const std::string arr_ty = "[" + mp_s + " x [" + vpp_s + " x i32]]";
      const std::string pred_lbl = blk_remap.count(cur_orig_blk) ? blk_remap[cur_orig_blk] : cur_orig_blk;
      fn_out.push_back(ind + "call void @dx.op.barrier(i32 80, i32 8)");
      fn_out.push_back(ind + p + "np = load i32, i32 addrspace(3)* @__mc_pcount, align 4");
      fn_out.push_back(ind + "br label %" + h_lbl);
      fn_out.push_back(h_lbl + ":");
      fn_out.push_back(ind + p + "i = phi i32 [ %__mc_tid, %" + pred_lbl + " ], [ " + p + "n, %" + b_lbl + " ]");
      fn_out.push_back(ind + p + "c = icmp ult i32 " + p + "i, " + p + "np");
      fn_out.push_back(ind + "br i1 " + p + "c, label %" + b_lbl + ", label %" + d_lbl);
      fn_out.push_back(b_lbl + ":");
      fn_out.push_back(ind + p + "ip0 = getelementptr inbounds " + arr_ty + ", " + arr_ty +
                       " addrspace(3)* @__mc_idx, i32 0, i32 " + p + "i, i32 0");
      fn_out.push_back(ind + p + "v0 = load i32, i32 addrspace(3)* " + p + "ip0, align 4");
      fn_out.push_back(ind + p + "ip1 = getelementptr inbounds " + arr_ty + ", " + arr_ty +
                       " addrspace(3)* @__mc_idx, i32 0, i32 " + p + "i, i32 1");
      fn_out.push_back(ind + p + "v1 = load i32, i32 addrspace(3)* " + p + "ip1, align 4");
      fn_out.push_back(ind + p + "mp0 = getelementptr inbounds [" + mv_s + " x i32], [" + mv_s +
                       " x i32] addrspace(3)* @__mc_cmask, i32 0, i32 " + p + "v0");
      fn_out.push_back(ind + p + "m0 = load i32, i32 addrspace(3)* " + p + "mp0, align 4");
      fn_out.push_back(ind + p + "mp1 = getelementptr inbounds [" + mv_s + " x i32], [" + mv_s +
                       " x i32] addrspace(3)* @__mc_cmask, i32 0, i32 " + p + "v1");
      fn_out.push_back(ind + p + "m1 = load i32, i32 addrspace(3)* " + p + "mp1, align 4");
      fn_out.push_back(ind + p + "ma = and i32 " + p + "m0, " + p + "m1");
      std::string mask_reg = p + "ma";
      if (vpp == 3) {
        fn_out.push_back(ind + p + "ip2 = getelementptr inbounds " + arr_ty + ", " + arr_ty +
                         " addrspace(3)* @__mc_idx, i32 0, i32 " + p + "i, i32 2");
        fn_out.push_back(ind + p + "v2 = load i32, i32 addrspace(3)* " + p + "ip2, align 4");
        fn_out.push_back(ind + p + "mp2 = getelementptr inbounds [" + mv_s + " x i32], [" + mv_s +
                         " x i32] addrspace(3)* @__mc_cmask, i32 0, i32 " + p + "v2");
        fn_out.push_back(ind + p + "m2 = load i32, i32 addrspace(3)* " + p + "mp2, align 4");
        fn_out.push_back(ind + p + "mb = and i32 " + p + "ma, " + p + "m2");
        mask_reg = p + "mb";
      }
      fn_out.push_back(ind + p + "cd = icmp ne i32 " + mask_reg + ", 0");
      std::string final_cull = p + "cd";
      if (had_cull_prim) {
        fn_out.push_back(ind + p + "op = getelementptr inbounds [" + mp_s + " x i32], [" + mp_s +
                         " x i32] addrspace(3)* @__mc_cull, i32 0, i32 " + p + "i");
        fn_out.push_back(ind + p + "ov = load i32, i32 addrspace(3)* " + p + "op, align 4");
        fn_out.push_back(ind + p + "ob = icmp ne i32 " + p + "ov, 0");
        fn_out.push_back(ind + p + "fc = or i1 " + p + "ob, " + p + "cd");
        final_cull = p + "fc";
      }
      if (line_degen) {
        fn_out.push_back(ind + p + "v1f = select i1 " + final_cull + ", i32 " + p + "v0, i32 " + p + "v1");
        fn_out.push_back(ind + "call void @dx.op.emitIndices(i32 169, i32 " + p + "i, i32 " + p + "v0, i32 " + p +
                         "v1f, i32 0)");
      } else {
        fn_out.push_back(ind + p + "f32 = zext i1 " + final_cull + " to i32");
        fn_out.push_back(ind + "call void @dx.op.storePrimitiveOutput.i32(i32 172, i32 " +
                         std::to_string(cull_prim_sig_id) + ", i32 0, i8 0, i32 " + p + "f32, i32 " + p + "i)");
      }
      fn_out.push_back(ind + p + "n = add i32 " + p + "i, " + tt_s);
      fn_out.push_back(ind + "br label %" + h_lbl);
      fn_out.push_back(d_lbl + ":");
      fn_out.push_back(l);
      continue;
    }
    fn_out.push_back(l);
  }
  fix_split_block_phis(fn_out, blk_remap, post_pro_idx);

  std::vector<std::string> out_lines;
  out_lines.reserve(lines.size() + fn_out.size() + extra_md.size() + 16);
  for (size_t i = 0; i < def_line; i++) {
    if (trim_cp(lines[i]).rfind("!dx.viewIdState = ", 0) == 0) continue;
    out_lines.push_back(lines[i]);
  }
  for (auto &fl : fn_out) out_lines.push_back(std::move(fl));
  for (size_t i = end_line + 1; i < lines.size(); i++) {
    if (trim_cp(lines[i]).rfind("!dx.viewIdState = ", 0) == 0) continue;
    out_lines.push_back(lines[i]);
  }
  if (do_cull) {
    std::vector<std::string> globs;
    globs.push_back("@__mc_cmask = internal addrspace(3) global [" + mv_s + " x i32] undef, align 4");
    globs.push_back("@__mc_idx = internal addrspace(3) global [" + mp_s + " x [" + vpp_s + " x i32]] undef, align 4");
    globs.push_back("@__mc_pcount = internal addrspace(3) global i32 undef, align 4");
    if (had_cull_prim) {
      globs.push_back("@__mc_cull = internal addrspace(3) global [" + mp_s + " x i32] undef, align 4");
    }
    insert_cp_globals(out_lines, globs);
    int aid = max_cp_attr_id(out_lines) + 1;
    std::string a_rn = "#" + std::to_string(aid++);
    std::string a_nw = "#" + std::to_string(aid++);
    std::string a_nb = "#" + std::to_string(aid++);
    ensure_cp_decl(out_lines, "@dx.op.flattenedThreadIdInGroup.i32(",
                   "declare i32 @dx.op.flattenedThreadIdInGroup.i32(i32) " + a_rn);
    ensure_cp_decl(out_lines, "@dx.op.barrier(", "declare void @dx.op.barrier(i32, i32) " + a_nb);
    if (!line_degen) {
      ensure_cp_decl(out_lines, "@dx.op.storePrimitiveOutput.i32(",
                     "declare void @dx.op.storePrimitiveOutput.i32(i32, i32, i32, i8, i32, i32) " + a_nw);
    }
    size_t ap = out_lines.size();
    for (size_t i = 0; i < out_lines.size(); i++) {
      if (out_lines[i].rfind("!", 0) == 0) { ap = i; break; }
    }
    out_lines.insert(out_lines.begin() + (ptrdiff_t)ap, "attributes " + a_nb + " = { noduplicate nounwind }");
    out_lines.insert(out_lines.begin() + (ptrdiff_t)ap, "attributes " + a_nw + " = { nounwind }");
    out_lines.insert(out_lines.begin() + (ptrdiff_t)ap, "attributes " + a_rn + " = { nounwind readnone }");
  }
  for (const auto &em : extra_md) out_lines.push_back(em);
  ir = join_cp_lines(out_lines);
  return 1;
}

int rewrite_vs_dup_clip_ir(std::string &ir, std::string &) {
  auto lines = split_cp_lines(ir);
  CpMd md;
  if (!parse_cp_md(lines, md)) return 0;
  auto sigs = split_cp_md(md.body[md.sigs_id]);
  if (sigs.size() < 2) return 0;
  const int out_list_id = parse_cp_md_ref(sigs[1]);
  auto out_elems = parse_sig_list(md, out_list_id);
  std::vector<SigElem> clip_elems;
  int max_sig_id = -1, max_used_row = -1;
  for (const auto &e : out_elems) {
    if (e.sig_id > max_sig_id) max_sig_id = e.sig_id;
    if (e.start_row >= 0) max_used_row = std::max(max_used_row, e.start_row + e.rows - 1);
    if (e.sysval == 6) clip_elems.push_back(e);
  }
  if (clip_elems.empty()) return 0;

  std::vector<std::string> extra_md;
  int next_md = md.max_id + 1;
  std::unordered_map<int, int> clip_dup_sig;
  auto vlist_toks = split_cp_md(md.body[out_list_id]);
  for (const auto &ce : clip_elems) {
    const int new_sid = ++max_sig_id;
    const int new_mid = next_md++;
    clip_dup_sig[ce.sig_id] = new_sid;
    auto df = ce.fields;
    df[0] = "i32 " + std::to_string(new_sid);
    df[1] = "!\"__D3DMTL_CLIP\"";
    df[3] = "i8 0";
    extra_md.push_back("!" + std::to_string(new_mid) + " = !{" + join_cp_md(df) + "}");
    vlist_toks.push_back("!" + std::to_string(new_mid));

    auto of = ce.fields;
    const int moved_row = max_used_row + 1;
    max_used_row += ce.rows;
    of[8] = "i32 " + std::to_string(moved_row);
    of[9] = "i8 0";
    lines[md.line[ce.md_id]] = "!" + std::to_string(ce.md_id) + " = !{" + join_cp_md(of) + "}";
  }
  lines[md.line[out_list_id]] = "!" + std::to_string(out_list_id) + " = !{" + join_cp_md(vlist_toks) + "}";

  static const std::regex st_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.storeOutput\.f32\(i32\s+5,\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i8\s+(\d+),\s*float\s+([^)]+)\).*$)");
  std::vector<std::string> out_lines;
  out_lines.reserve(lines.size() + extra_md.size() + 16);
  for (const auto &l : lines) {
    if (trim_cp(l).rfind("!dx.viewIdState = ", 0) == 0) continue;
    out_lines.push_back(l);
    std::smatch sm;
    if (l.find("@dx.op.storeOutput.f32(") != std::string::npos && std::regex_match(l, sm, st_re)) {
      int sid = std::atoi(sm[2].str().c_str());
      auto it = clip_dup_sig.find(sid);
      if (it != clip_dup_sig.end()) {
        out_lines.push_back(sm[1].str() + "call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(it->second) +
                            ", i32 " + trim_cp(sm[3].str()) + ", i8 " + sm[4].str() + ", float " + trim_cp(sm[5].str()) + ")");
      }
    }
  }
  for (const auto &em : extra_md) out_lines.push_back(em);
  ir = join_cp_lines(out_lines);
  return 1;
}

int rewrite_ps_cull_clip_ir(std::string &ir, std::string &) {
  auto lines = split_cp_lines(ir);
  CpMd md;
  if (!parse_cp_md(lines, md)) return 0;
  auto sigs = split_cp_md(md.body[md.sigs_id]);
  if (sigs.empty()) return 0;
  const int in_list_id = parse_cp_md_ref(sigs[0]);
  auto in_elems = parse_sig_list(md, in_list_id);
  int count = 0;
  int max_sig_id = -1;
  int pid_sig_id = -1;
  for (const auto &e : in_elems) {
    if (e.sig_id > max_sig_id) max_sig_id = e.sig_id;
    if (g_cp_rename_cull && e.sysval == 7) {
      auto f = e.fields;
      f[1] = "!\"__D3DMTL_CULL\"";
      f[3] = "i8 0";
      lines[md.line[e.md_id]] = "!" + std::to_string(e.md_id) + " = !{" + join_cp_md(f) + "}";
      count++;
    } else if (g_cp_rename_clip && e.sysval == 6) {
      auto f = e.fields;
      f[1] = "!\"__D3DMTL_CLIP\"";
      f[3] = "i8 0";
      lines[md.line[e.md_id]] = "!" + std::to_string(e.md_id) + " = !{" + join_cp_md(f) + "}";
      count++;
    } else if (g_cp_pid_row >= 0 && e.sysval == 10) {
      auto f = e.fields;
      f[1] = "!\"__D3DMTL_PID\"";
      f[3] = "i8 0";
      f[5] = "i8 1";
      f[8] = "i32 " + std::to_string(g_cp_pid_row);
      f[9] = "i8 0";
      lines[md.line[e.md_id]] = "!" + std::to_string(e.md_id) + " = !{" + join_cp_md(f) + "}";
      pid_sig_id = e.sig_id;
      count++;
    }
  }
  const bool has_pid_op = (g_cp_pid_row >= 0) && (ir.find("@dx.op.primitiveID.i32") != std::string::npos);
  std::vector<std::string> extra_md;
  if (has_pid_op && pid_sig_id < 0) {
    pid_sig_id = max_sig_id + 1;
    int next_md = md.max_id + 1;
    const int idx_mid = next_md++;
    const int pid_mid = next_md++;
    extra_md.push_back("!" + std::to_string(idx_mid) + " = !{i32 0}");
    extra_md.push_back("!" + std::to_string(pid_mid) + " = !{i32 " + std::to_string(pid_sig_id) +
                       ", !\"__D3DMTL_PID\", i8 5, i8 0, !" + std::to_string(idx_mid) +
                       ", i8 1, i32 1, i8 1, i32 " + std::to_string(g_cp_pid_row) + ", i8 0, null}");
    if (in_list_id >= 0 && md.body.count(in_list_id)) {
      auto itoks = split_cp_md(md.body[in_list_id]);
      itoks.push_back("!" + std::to_string(pid_mid));
      lines[md.line[in_list_id]] = "!" + std::to_string(in_list_id) + " = !{" + join_cp_md(itoks) + "}";
    } else {
      const int nl = next_md++;
      extra_md.push_back("!" + std::to_string(nl) + " = !{!" + std::to_string(pid_mid) + "}");
      sigs[0] = "!" + std::to_string(nl);
      lines[md.line[md.sigs_id]] = "!" + std::to_string(md.sigs_id) + " = !{" + join_cp_md(sigs) + "}";
    }
  }
  if (!count && !has_pid_op) return 0;

  static const std::regex pid_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+i32\s+@dx\.op\.primitiveID\.i32\(i32\s+108\).*$)");
  std::vector<std::string> out_lines;
  out_lines.reserve(lines.size() + extra_md.size() + 8);
  bool need_load_decl = false;
  for (const auto &l : lines) {
    if (trim_cp(l).rfind("!dx.viewIdState = ", 0) == 0) continue;
    std::smatch sm;
    if (has_pid_op && l.find("@dx.op.primitiveID.i32") != std::string::npos && std::regex_match(l, sm, pid_re)) {
      out_lines.push_back(sm[1].str() + sm[2].str() + " = call i32 @dx.op.loadInput.i32(i32 4, i32 " +
                          std::to_string(pid_sig_id) + ", i32 0, i8 0, i32 undef)");
      need_load_decl = true;
      count++;
      continue;
    }
    if (has_pid_op && l.rfind("declare i32 @dx.op.primitiveID.i32(", 0) == 0) continue;
    out_lines.push_back(l);
  }
  if (need_load_decl) {
    const int aid = max_cp_attr_id(out_lines) + 1;
    const std::string a_rn = "#" + std::to_string(aid);
    ensure_cp_decl(out_lines, "@dx.op.loadInput.i32(",
                   "declare i32 @dx.op.loadInput.i32(i32, i32, i32, i8, i32) " + a_rn);
    size_t ap = out_lines.size();
    for (size_t i = 0; i < out_lines.size(); i++) {
      if (out_lines[i].rfind("!", 0) == 0) { ap = i; break; }
    }
    out_lines.insert(out_lines.begin() + (ptrdiff_t)ap, "attributes " + a_rn + " = { nounwind readnone }");
  }
  for (const auto &em : extra_md) out_lines.push_back(em);
  ir = join_cp_lines(out_lines);
  return count;
}

struct VsSynthCtx {
  std::vector<SigElem> orig_elems;
  std::vector<SigElem> moved_elems;
  std::map<std::string, std::string> sem_idx_body;
  int max_used_row = -1;
};
thread_local VsSynthCtx *g_vs_synth_ctx = nullptr;

int rewrite_vs_rename_cull_ir(std::string &ir, std::string &) {
  auto lines = split_cp_lines(ir);
  CpMd md;
  if (!parse_cp_md(lines, md)) return 0;
  auto sigs = split_cp_md(md.body[md.sigs_id]);
  if (sigs.size() < 2) return 0;
  const int out_list_id = parse_cp_md_ref(sigs[1]);
  auto out_elems = parse_sig_list(md, out_list_id);
  int max_row = -1;
  int cull_count = 0;
  for (const auto &e : out_elems) {
    if (e.start_row >= 0) max_row = std::max(max_row, e.start_row + e.rows - 1);
    if (e.sysval == 7) cull_count++;
  }
  if (!cull_count) return 0;

  if (g_vs_synth_ctx) {
    g_vs_synth_ctx->orig_elems = out_elems;
    g_vs_synth_ctx->moved_elems = out_elems;
    g_vs_synth_ctx->sem_idx_body.clear();
    for (const auto &e : out_elems) {
      int sid = parse_cp_md_ref(e.sem_idx);
      if (sid >= 0 && md.body.count(sid)) g_vs_synth_ctx->sem_idx_body[e.sem_idx] = md.body[sid];
    }
  }
  std::set<int> used_rows;
  for (const auto &e : out_elems) {
    if (e.sysval != 7 && e.sysval != 6 && e.start_row >= 0) {
      for (int r = 0; r < e.rows; r++) used_rows.insert(e.start_row + r);
    }
  }
  for (size_t i = 0; i < out_elems.size(); i++) {
    const auto &e = out_elems[i];
    if (e.sysval == 7 || e.sysval == 6) {
      auto f = e.fields;
      bool can_keep = (e.start_row >= 0 && e.start_col == 0);
      if (can_keep) {
        for (int r = 0; r < e.rows; r++) {
          if (used_rows.count(e.start_row + r)) { can_keep = false; break; }
        }
      }
      int nr = e.start_row;
      if (!can_keep) {
        nr = 0;
        while (true) {
          bool ok_r = true;
          for (int r = 0; r < e.rows; r++) {
            if (used_rows.count(nr + r)) { ok_r = false; break; }
          }
          if (ok_r) break;
          nr++;
        }
      }
      for (int r = 0; r < e.rows; r++) used_rows.insert(nr + r);
      max_row = std::max(max_row, nr + e.rows - 1);
      const std::string rname = (e.sysval == 7) ? "!\"__D3DMTL_CULL\"" : "!\"__D3DMTL_CLIP\"";
      f[1] = rname;
      f[3] = "i8 0";
      f[8] = "i32 " + std::to_string(nr);
      f[9] = "i8 0";
      lines[md.line[e.md_id]] = "!" + std::to_string(e.md_id) + " = !{" + join_cp_md(f) + "}";
      if (g_vs_synth_ctx) {
        auto &me = g_vs_synth_ctx->moved_elems[i];
        me.name = rname;
        me.sysval = 0;
        me.start_row = nr;
        me.start_col = 0;
      }
    }
  }
  if (g_vs_synth_ctx) g_vs_synth_ctx->max_used_row = max_row;

  std::vector<std::string> out_lines;
  out_lines.reserve(lines.size());
  for (const auto &l : lines) {
    if (trim_cp(l).rfind("!dx.viewIdState = ", 0) == 0) continue;
    out_lines.push_back(l);
  }
  ir = join_cp_lines(out_lines);
  return cull_count;
}

std::string build_synth_cull_gs_ir(const VsSynthCtx &ctx, uint32_t topology_class, bool ps_reads_cull, bool ps_reads_prim_id,
                                   int *out_pid_row, bool ps_reads_clip) {
  const int vpp = (topology_class == 1u) ? 1 : (topology_class == 2u ? 2 : 3);
  const int in_prim = vpp;
  const int out_topo = (vpp == 1) ? 1 : (vpp == 2 ? 3 : 5);

  auto comp_ty = [](int ct, std::string &ty, std::string &suf) {
    switch (ct) {
    case 1: ty = "i1"; suf = "i1"; break;
    case 2: case 3: ty = "i16"; suf = "i16"; break;
    case 4: case 5: ty = "i32"; suf = "i32"; break;
    case 8: ty = "half"; suf = "f16"; break;
    default: ty = "float"; suf = "f32"; break;
    }
  };

  struct CullRef { int sig_id, row, col, bit; };
  std::vector<CullRef> culls;
  int next_bit = 0;
  for (size_t i = 0; i < ctx.orig_elems.size(); i++) {
    if (ctx.orig_elems[i].sysval == 7) {
      const auto &e = ctx.moved_elems[i];
      for (int r = 0; r < e.rows; r++)
        for (int c = 0; c < e.cols; c++)
          if (next_bit < 8) culls.push_back({e.sig_id, r, c, next_bit++});
    }
  }

  struct OutCopy {
    int in_sig_id;
    int out_sig_id;
    int comp_type;
    int rows;
    int cols;
    int in_row_base;
    int in_col_base;
  };
  std::vector<SigElem> gs_out_elems;
  std::vector<OutCopy> copies;
  std::map<std::string, std::string> extra_idx_body;
  int max_out_row = -1;
  int next_out_sig = 0;
  int next_clip_sem = 0;
  int base_out_row = -1;
  for (size_t i = 0; i < ctx.orig_elems.size(); i++) {
    const auto &e = ctx.orig_elems[i];
    const bool keep_orig_row = (e.sysval != 6 && e.sysval != 7) ||
                               (e.sysval == 7 && ps_reads_cull) ||
                               (e.sysval == 6 && ps_reads_clip);
    if (keep_orig_row && e.start_row >= 0) {
      base_out_row = std::max(base_out_row, e.start_row + e.rows - 1);
    }
  }
  max_out_row = base_out_row;
  for (size_t i = 0; i < ctx.orig_elems.size(); i++) {
    const bool is_cull = (ctx.orig_elems[i].sysval == 7);
    const bool is_clip = (ctx.orig_elems[i].sysval == 6);
    if (is_cull && !ps_reads_cull) continue;
    if (is_clip) {
      const SigElem &src_e = ctx.orig_elems[i];
      if (ps_reads_clip) {
        SigElem ce = src_e;
        ce.name = "!\"__D3DMTL_CLIP\"";
        ce.sysval = 0;
        ce.sig_id = next_out_sig++;
        if (ce.start_row >= 0) max_out_row = std::max(max_out_row, ce.start_row + ce.rows - 1);
        copies.push_back({ctx.moved_elems[i].sig_id, ce.sig_id, ce.comp_type, ce.rows, ce.cols, 0, 0});
        gs_out_elems.push_back(std::move(ce));
      }
      for (int r = 0; r < src_e.rows; r++) {
        for (int c = 0; c < src_e.cols; c++) {
          SigElem oe = src_e;
          oe.sig_id = next_out_sig++;
          oe.rows = 1;
          oe.cols = 1;
          oe.start_row = max_out_row + 1;
          oe.start_col = 0;
          max_out_row = oe.start_row;
          std::string key = "!__clip_idx_" + std::to_string(next_clip_sem);
          extra_idx_body[key] = "i32 " + std::to_string(next_clip_sem);
          oe.sem_idx = key;
          next_clip_sem++;
          copies.push_back({ctx.moved_elems[i].sig_id, oe.sig_id, oe.comp_type, 1, 1, r, c});
          gs_out_elems.push_back(std::move(oe));
        }
      }
      continue;
    }
    SigElem oe = is_cull ? ctx.orig_elems[i] : ctx.moved_elems[i];
    if (is_cull) {
      oe.name = "!\"__D3DMTL_CULL\"";
      oe.sysval = 0;
    }
    oe.sig_id = next_out_sig++;
    if (oe.start_row >= 0) max_out_row = std::max(max_out_row, oe.start_row + oe.rows - 1);
    copies.push_back({ctx.moved_elems[i].sig_id, oe.sig_id, oe.comp_type, oe.rows, oe.cols, 0, 0});
    gs_out_elems.push_back(std::move(oe));
  }
  int pid_out_sig = -1;
  if (out_pid_row) *out_pid_row = -1;
  if (ps_reads_prim_id) {
    pid_out_sig = next_out_sig++;
    const int pid_row = max_out_row + 1;
    if (out_pid_row) *out_pid_row = pid_row;
    SigElem pe;
    pe.sig_id = pid_out_sig;
    pe.name = "!\"__D3DMTL_PID\"";
    pe.comp_type = 5;
    pe.sysval = 0;
    pe.sem_idx = "!__pid_idx";
    pe.interp = 1;
    pe.rows = 1;
    pe.cols = 1;
    pe.start_row = pid_row;
    pe.start_col = 0;
    gs_out_elems.push_back(std::move(pe));
  }

  std::set<std::string> used_load_sufs, used_store_sufs;
  std::vector<std::string> body;
  body.push_back("target datalayout = \"e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64\"");
  body.push_back("target triple = \"dxil-ms-dx\"");
  body.push_back("");
  body.push_back("define void @main() {");

  std::vector<std::string> vmasks;
  used_load_sufs.insert("f32");
  for (int v = 0; v < vpp; v++) {
    std::string cur = "0";
    for (size_t ci = 0; ci < culls.size(); ci++) {
      const auto &cr = culls[ci];
      const std::string p = "%c_" + std::to_string(v) + "_" + std::to_string(ci) + "_";
      body.push_back("  " + p + "d = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(cr.sig_id) +
                     ", i32 " + std::to_string(cr.row) + ", i8 " + std::to_string(cr.col) + ", i32 " + std::to_string(v) + ")");
      std::string beh;
      emit_behind_check(body, "  ", p, p + "d", beh);
      body.push_back("  " + p + "b = select i1 " + beh + ", i32 " + std::to_string(1 << cr.bit) + ", i32 0");
      if (cur == "0") {
        cur = p + "b";
      } else {
        body.push_back("  " + p + "m = or i32 " + cur + ", " + p + "b");
        cur = p + "m";
      }
    }
    vmasks.push_back(cur);
  }
  std::string all_m = vmasks[0];
  for (int v = 1; v < vpp; v++) {
    std::string nm = "%am_" + std::to_string(v);
    body.push_back("  " + nm + " = and i32 " + all_m + ", " + vmasks[v]);
    all_m = nm;
  }
  body.push_back("  %keep = icmp eq i32 " + all_m + ", 0");
  body.push_back("  br i1 %keep, label %emit, label %done");
  body.push_back("emit:");
  if (pid_out_sig >= 0) {
    body.push_back("  %pid = call i32 @dx.op.primitiveID.i32(i32 108)");
    used_store_sufs.insert("i32");
  }
  for (int v = 0; v < vpp; v++) {
    for (size_t k = 0; k < copies.size(); k++) {
      const auto &cp = copies[k];
      std::string ty, suf;
      comp_ty(cp.comp_type, ty, suf);
      used_load_sufs.insert(suf);
      used_store_sufs.insert(suf);
      for (int r = 0; r < cp.rows; r++) {
        for (int c = 0; c < cp.cols; c++) {
          const std::string reg = "%v_" + std::to_string(v) + "_" + std::to_string(k) + "_" + std::to_string(r) + "_" + std::to_string(c);
          body.push_back("  " + reg + " = call " + ty + " @dx.op.loadInput." + suf + "(i32 4, i32 " +
                         std::to_string(cp.in_sig_id) + ", i32 " + std::to_string(cp.in_row_base + r) + ", i8 " +
                         std::to_string(cp.in_col_base + c) + ", i32 " + std::to_string(v) + ")");
          body.push_back("  call void @dx.op.storeOutput." + suf + "(i32 5, i32 " + std::to_string(cp.out_sig_id) +
                         ", i32 " + std::to_string(r) + ", i8 " + std::to_string(c) + ", " + ty + " " + reg + ")");
        }
      }
    }
    if (pid_out_sig >= 0) {
      body.push_back("  call void @dx.op.storeOutput.i32(i32 5, i32 " + std::to_string(pid_out_sig) +
                     ", i32 0, i8 0, i32 %pid)");
    }
    body.push_back("  call void @dx.op.emitStream(i32 97, i8 0)");
  }
  if (vpp >= 2) body.push_back("  call void @dx.op.cutStream(i32 98, i8 0)");
  body.push_back("  br label %done");
  body.push_back("done:");
  body.push_back("  ret void");
  body.push_back("}");
  body.push_back("");

  auto ty_for_suf = [](const std::string &suf) -> std::string {
    if (suf == "f32") return "float";
    if (suf == "f16") return "half";
    return suf;
  };
  for (const auto &suf : used_load_sufs) {
    body.push_back("declare " + ty_for_suf(suf) + " @dx.op.loadInput." + suf + "(i32, i32, i32, i8, i32) #1");
  }
  for (const auto &suf : used_store_sufs) {
    body.push_back("declare void @dx.op.storeOutput." + suf + "(i32, i32, i32, i8, " + ty_for_suf(suf) + ") #0");
  }
  if (pid_out_sig >= 0) body.push_back("declare i32 @dx.op.primitiveID.i32(i32) #1");
  body.push_back("declare void @dx.op.emitStream(i32, i8) #0");
  if (vpp >= 2) body.push_back("declare void @dx.op.cutStream(i32, i8) #0");
  body.push_back("attributes #0 = { nounwind }");
  body.push_back("attributes #1 = { nounwind readnone }");
  body.push_back("");

  int nid = 0;
  std::vector<std::string> md;
  auto add_md = [&](const std::string &s) {
    int id = nid++;
    md.push_back("!" + std::to_string(id) + " = !{" + s + "}");
    return id;
  };
  int m_ver = add_md("i32 1, i32 0");
  int m_val = add_md("i32 1, i32 9");
  int m_sm = add_md("!\"gs\", i32 6, i32 0");
  std::unordered_map<std::string, int> idx_cache;
  auto get_idx_md = [&](const std::string &key) {
    auto it = idx_cache.find(key);
    if (it != idx_cache.end()) return it->second;
    std::string b = "i32 0";
    auto ebit = extra_idx_body.find(key);
    if (ebit != extra_idx_body.end()) b = ebit->second;
    else {
      auto bit = ctx.sem_idx_body.find(key);
      if (bit != ctx.sem_idx_body.end()) b = bit->second;
    }
    int id = add_md(b);
    idx_cache[key] = id;
    return id;
  };

  std::vector<std::string> in_refs, out_refs;
  for (const auto &e : ctx.moved_elems) {
    int im = get_idx_md(e.sem_idx);
    int em = add_md("i32 " + std::to_string(e.sig_id) + ", " + e.name + ", i8 " + std::to_string(e.comp_type) +
                    ", i8 " + std::to_string(e.sysval) + ", !" + std::to_string(im) + ", i8 " + std::to_string(e.interp) +
                    ", i32 " + std::to_string(e.rows) + ", i8 " + std::to_string(e.cols) +
                    ", i32 " + std::to_string(e.start_row) + ", i8 " + std::to_string(e.start_col) + ", null");
    in_refs.push_back("!" + std::to_string(em));
  }
  for (const auto &e : gs_out_elems) {
    int im = get_idx_md(e.sem_idx);
    int mask = (1 << std::min(e.cols, 4)) - 1;
    int um = add_md("i32 3, i32 " + std::to_string(mask));
    int em = add_md("i32 " + std::to_string(e.sig_id) + ", " + e.name + ", i8 " + std::to_string(e.comp_type) +
                    ", i8 " + std::to_string(e.sysval) + ", !" + std::to_string(im) + ", i8 " + std::to_string(e.interp) +
                    ", i32 " + std::to_string(e.rows) + ", i8 " + std::to_string(e.cols) +
                    ", i32 " + std::to_string(e.start_row) + ", i8 " + std::to_string(e.start_col) + ", !" + std::to_string(um));
    out_refs.push_back("!" + std::to_string(em));
  }
  int m_in_list = add_md(join_cp_md(in_refs));
  int m_out_list = add_md(join_cp_md(out_refs));
  int m_sigs = add_md("!" + std::to_string(m_in_list) + ", !" + std::to_string(m_out_list) + ", null");
  int total_out_scalars = 0;
  for (const auto &e : gs_out_elems) total_out_scalars += e.rows * e.cols;
  const int gs_max_verts = (vpp == 2) ? std::min(129, std::max(2, 1024 / std::max(1, total_out_scalars))) : vpp;
  int m_gsst = add_md("i32 " + std::to_string(in_prim) + ", i32 " + std::to_string(gs_max_verts) + ", i32 1, i32 " +
                      std::to_string(out_topo) + ", i32 1");
  int m_props = add_md("i32 1, !" + std::to_string(m_gsst));
  int m_ep = add_md("void ()* @main, !\"main\", !" + std::to_string(m_sigs) + ", null, !" + std::to_string(m_props));

  body.push_back("!dx.version = !{!" + std::to_string(m_ver) + "}");
  body.push_back("!dx.valver = !{!" + std::to_string(m_val) + "}");
  body.push_back("!dx.shaderModel = !{!" + std::to_string(m_sm) + "}");
  body.push_back("!dx.entryPoints = !{!" + std::to_string(m_ep) + "}");
  for (const auto &ml : md) body.push_back(ml);
  return join_cp_lines(body);
}

}

bool dxil_uses_clip_distance(const void *code, size_t size) {
  return cp_mem_contains(code, size, "SV_ClipDistance") || cp_mem_contains(code, size, "CLIPDISTANCE");
}

bool dxil_uses_cull_primitive(const void *code, size_t size) {
  return cp_mem_contains(code, size, "SV_CullPrimitive") || cp_mem_contains(code, size, "CULLPRIMITIVE");
}

bool dxil_gs_cull_prim(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err) {
  return dxil_transform_ir(code, size, out, replaced, err, rewrite_gs_cull_ir, "D3D12MTL_DUMP_GS_CULL");
}

bool dxil_ms_cull_and_clip(const void *code, size_t size, bool dup_clip, std::vector<uint8_t> *out, int *replaced,
                           std::string &err) {
  g_cp_dup_clip = dup_clip;
  bool ok = dxil_transform_ir(code, size, out, replaced, err, rewrite_ms_cull_clip_ir, "D3D12MTL_DUMP_MS_CULL");
  g_cp_dup_clip = false;
  return ok;
}

bool dxil_vs_dup_clip(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err) {
  return dxil_transform_ir(code, size, out, replaced, err, rewrite_vs_dup_clip_ir, "D3D12MTL_DUMP_VS_CLIP");
}

bool dxil_ps_cull_and_clip(const void *code, size_t size, bool rename_cull, bool rename_clip, int pid_row,
                           std::vector<uint8_t> *out, int *replaced, std::string &err) {
  g_cp_rename_cull = rename_cull;
  g_cp_rename_clip = rename_clip;
  g_cp_pid_row = pid_row;
  bool ok = dxil_transform_ir(code, size, out, replaced, err, rewrite_ps_cull_clip_ir, "D3D12MTL_DUMP_PS_CULL");
  g_cp_rename_cull = false;
  g_cp_rename_clip = false;
  g_cp_pid_row = -1;
  return ok;
}

bool dxil_vs_synth_cull_gs(const void *vs_code, size_t vs_size, uint32_t topology_class, bool ps_reads_cull,
                           bool ps_reads_prim_id, std::vector<uint8_t> *out_vs, std::vector<uint8_t> *out_gs,
                           int *out_pid_row, std::string &err, bool *out_has_flat, bool ps_reads_clip) {
  if (out_pid_row) *out_pid_row = -1;
  if (out_has_flat) *out_has_flat = false;
  if (!vs_code || !vs_size || !out_vs || !out_gs || topology_class < 1u || topology_class > 3u) return false;
  VsSynthCtx ctx;
  g_vs_synth_ctx = &ctx;
  int rep = 0;
  bool ok = dxil_transform_ir(vs_code, vs_size, out_vs, &rep, err, rewrite_vs_rename_cull_ir, "D3D12MTL_DUMP_VS_CULL");
  g_vs_synth_ctx = nullptr;
  if (!ok || rep <= 0) return false;
  if (out_has_flat) {
    for (const auto &e : ctx.orig_elems) {
      if (e.sysval == 0 && (e.interp == 1 || (e.comp_type >= 1 && e.comp_type <= 5))) { *out_has_flat = true; break; }
    }
  }
  std::string gs_ir = build_synth_cull_gs_ir(ctx, topology_class, ps_reads_cull, ps_reads_prim_id, out_pid_row, ps_reads_clip);
  if (const char *dump = getenv("D3D12MTL_DUMP_SYNTH_GS")) {
    if (FILE *f = fopen(dump, "w")) { fwrite(gs_ir.data(), 1, gs_ir.size(), f); fclose(f); }
  }
  return dxil_assemble_ir(gs_ir, out_gs, err);
}

static int rewrite_stage_io_clip_cull_ir(std::string &ir, std::string &) {
  auto lines = split_cp_lines(ir);
  CpMd md;
  if (!parse_cp_md(lines, md)) return 0;
  auto sigs = split_cp_md(md.body[md.sigs_id]);
  const size_t idx = g_cp_stage_io_output ? 1u : 0u;
  if (sigs.size() <= idx) return 0;
  const int list_id = parse_cp_md_ref(sigs[idx]);
  auto elems = parse_sig_list(md, list_id);
  int count = 0;
  int next_md = md.max_id + 1;
  std::vector<std::string> new_refs;
  std::vector<std::string> new_md;
  new_refs.reserve(elems.size());
  for (const auto &e : elems) {
    if (e.sysval == 6 || e.sysval == 7) {
      auto f = e.fields;
      f[1] = (e.sysval == 7) ? "!\"__D3DMTL_CULL\"" : "!\"__D3DMTL_CLIP\"";
      f[3] = "i8 0";
      int nid = next_md++;
      new_md.push_back("!" + std::to_string(nid) + " = !{" + join_cp_md(f) + "}");
      new_refs.push_back("!" + std::to_string(nid));
      count++;
    } else {
      new_refs.push_back("!" + std::to_string(e.md_id));
    }
  }
  if (!count) return 0;
  int new_list_id = next_md++;
  new_md.push_back("!" + std::to_string(new_list_id) + " = !{" + join_cp_md(new_refs) + "}");
  sigs[idx] = "!" + std::to_string(new_list_id);
  lines[md.line[md.sigs_id]] = "!" + std::to_string(md.sigs_id) + " = !{" + join_cp_md(sigs) + "}";
  for (const auto &nm : new_md) lines.push_back(nm);
  ir = join_cp_lines(lines);
  return count;
}

bool dxil_rename_stage_io_clip_cull(const void *code, size_t size, bool is_output,
                                    std::vector<uint8_t> *out, int *replaced, std::string &err) {
  g_cp_stage_io_output = is_output;
  bool ok = dxil_transform_ir(code, size, out, replaced, err, rewrite_stage_io_clip_cull_ir, "D3D12MTL_DUMP_STAGE_IO_CC");
  g_cp_stage_io_output = false;
  return ok;
}

static int rewrite_gs_scalarize_clip_ir(std::string &ir, std::string &) {
  auto lines = split_cp_lines(ir);
  CpMd md;
  if (!parse_cp_md(lines, md)) return 0;
  auto sigs = split_cp_md(md.body[md.sigs_id]);
  if (sigs.size() < 2) return 0;
  const int out_list_id = parse_cp_md_ref(sigs[1]);
  auto out_elems = parse_sig_list(md, out_list_id);
  if (out_elems.empty()) return 0;

  bool need_split = false;
  int max_sig_id = -1;
  int max_row = -1;
  for (const auto &e : out_elems) {
    if (e.sig_id > max_sig_id) max_sig_id = e.sig_id;
    if (e.start_row >= 0) max_row = std::max(max_row, e.start_row + e.rows - 1);
    if (e.sysval == 6 && (e.rows > 1 || e.cols > 1 || e.start_col != 0)) need_split = true;
  }
  if (!need_split) return 0;

  std::map<std::tuple<int, int, int>, int> remap;
  std::vector<std::string> new_refs;
  std::vector<std::string> new_md;
  int next_md = md.max_id + 1;
  int next_sig = max_sig_id + 1;
  int next_sem = 0;

  for (const auto &e : out_elems) {
    if (e.sysval != 6) {
      new_refs.push_back("!" + std::to_string(e.md_id));
      continue;
    }
    for (int r = 0; r < e.rows; r++) {
      for (int c = 0; c < e.cols; c++) {
        int nsid = next_sig++;
        int nrow = ++max_row;
        int im = next_md++;
        new_md.push_back("!" + std::to_string(im) + " = !{i32 " + std::to_string(next_sem++) + "}");
        int um = next_md++;
        new_md.push_back("!" + std::to_string(um) + " = !{i32 3, i32 1}");
        auto f = e.fields;
        f[0] = "i32 " + std::to_string(nsid);
        f[1] = "!\"SV_ClipDistance\"";
        f[3] = "i8 6";
        f[4] = "!" + std::to_string(im);
        f[6] = "i32 1";
        f[7] = "i8 1";
        f[8] = "i32 " + std::to_string(nrow);
        f[9] = "i8 0";
        if (f.size() > 10) f[10] = "!" + std::to_string(um);
        else f.push_back("!" + std::to_string(um));
        int em = next_md++;
        new_md.push_back("!" + std::to_string(em) + " = !{" + join_cp_md(f) + "}");
        new_refs.push_back("!" + std::to_string(em));
        remap[{e.sig_id, r, c}] = nsid;
      }
    }
  }
  lines[md.line[out_list_id]] = "!" + std::to_string(out_list_id) + " = !{" + join_cp_md(new_refs) + "}";

  static const std::regex st_re(
      R"(^(\s*(?:tail\s+)?call\s+void\s+@dx\.op\.storeOutput\.f32\(i32\s+5,\s*i32\s+)(\d+)(,\s*i32\s+)(\d+)(,\s*i8\s+)(\d+)(,\s*float\s+[^)]+\).*)$)");
  int count = 0;
  for (auto &l : lines) {
    if (l.find("@dx.op.storeOutput.f32(") == std::string::npos) continue;
    std::smatch sm;
    if (std::regex_match(l, sm, st_re)) {
      int sid = std::atoi(sm[2].str().c_str());
      int row = std::atoi(sm[4].str().c_str());
      int col = std::atoi(sm[6].str().c_str());
      auto it = remap.find({sid, row, col});
      if (it != remap.end()) {
        l = sm[1].str() + std::to_string(it->second) + sm[3].str() + "0" + sm[5].str() + "0" + sm[7].str();
        count++;
      }
    }
  }
  if (!count) return 0;
  for (const auto &nm : new_md) lines.push_back(nm);
  ir = join_cp_lines(lines);
  return count;
}

bool dxil_gs_scalarize_clip_out(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced,
                                std::string &err) {
  return dxil_transform_ir(code, size, out, replaced, err, rewrite_gs_scalarize_clip_ir, "D3D12MTL_DUMP_GS_CLIP");
}

}
