#include "dxil_so_gs.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>
#include <regex>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);

namespace {

constexpr uint32_t kSoGsSpace = 0x7FFF0002u;

std::vector<std::string> split_lines(const std::string &s) {
  std::vector<std::string> v;
  size_t a = 0;
  while (a <= s.size()) {
    size_t b = s.find('\n', a);
    if (b == std::string::npos) b = s.size();
    std::string ln(s, a, b - a);
    if (!ln.empty() && ln.back() == '\r') ln.pop_back();
    v.push_back(std::move(ln));
    if (b == s.size()) break;
    a = b + 1;
  }
  return v;
}

std::string trim_ws(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
  return s.substr(a, b - a);
}

bool ci_eq(const std::string &a, const char *b) {
  size_t n = a.size();
  for (size_t i = 0; i < n; i++) {
    if (!b[i]) return false;
    if (std::tolower((unsigned char)a[i]) != std::tolower((unsigned char)b[i])) return false;
  }
  return b[n] == '\0';
}

struct MdTable {
  std::unordered_map<int, std::string> nodes;
  std::unordered_map<int, size_t> node_line;
  std::unordered_map<std::string, std::string> named;
  int max_id = 0;
};

MdTable parse_md(const std::vector<std::string> &lines) {
  MdTable t;
  static const std::regex num_re(R"(^!(\d+)\s*=\s*(?:distinct\s+)?!\{(.*)\}\s*$)");
  static const std::regex nam_re(R"(^!([A-Za-z0-9_.]+)\s*=\s*!\{(.*)\}\s*$)");
  for (size_t i = 0; i < lines.size(); i++) {
    const std::string &l = lines[i];
    if (l.empty() || l[0] != '!') continue;
    std::smatch m;
    if (std::regex_match(l, m, num_re)) {
      int id = std::stoi(m[1]);
      t.nodes[id] = m[2];
      t.node_line[id] = i;
      if (id > t.max_id) t.max_id = id;
    } else if (std::regex_match(l, m, nam_re)) {
      t.named[m[1]] = m[2];
    }
  }
  return t;
}

std::vector<std::string> split_md(const std::string &body) {
  std::vector<std::string> out;
  int depth = 0;
  bool in_str = false;
  size_t st = 0;
  for (size_t i = 0; i < body.size(); i++) {
    char c = body[i];
    if (c == '"' && (i == 0 || body[i - 1] != '\\')) in_str = !in_str;
    else if (!in_str) {
      if (c == '{' || c == '(' || c == '[') depth++;
      else if (c == '}' || c == ')' || c == ']') depth--;
      else if (c == ',' && depth == 0) {
        out.push_back(trim_ws(body.substr(st, i - st)));
        st = i + 1;
      }
    }
  }
  if (st <= body.size()) {
    std::string tail = trim_ws(body.substr(st));
    if (!tail.empty() || !out.empty()) out.push_back(tail);
  }
  return out;
}

bool parse_ref(const std::string &s, int *out) {
  std::string t = trim_ws(s);
  if (t.size() < 2 || t[0] != '!') return false;
  for (size_t i = 1; i < t.size(); i++) if (t[i] < '0' || t[i] > '9') return false;
  *out = std::stoi(t.substr(1));
  return true;
}

bool parse_int(const std::string &s, const char *ty, int64_t *out) {
  std::string t = trim_ws(s);
  std::string p = std::string(ty) + " ";
  if (t.rfind(p, 0) != 0) return false;
  const char *c = t.c_str() + p.size();
  char *end = nullptr;
  long long v = std::strtoll(c, &end, 10);
  if (end == c || *end != '\0') return false;
  *out = (int64_t)v;
  return true;
}

bool parse_str(const std::string &s, std::string *out) {
  std::string t = trim_ws(s);
  if (t.size() < 3 || t[0] != '!' || t[1] != '"' || t.back() != '"') return false;
  *out = t.substr(2, t.size() - 3);
  return true;
}

struct SigElem {
  int md_id = -1;
  int sig_id = -1;
  std::string name;
  int comp_type = 0;
  int sem_kind = 0;
  std::vector<int> sem_indices;
  int interp = 0;
  int rows = 1;
  int cols = 1;
  int start_row = -1;
  int start_col = -1;
  int stream = 0;
  std::string extra_ref = "null";
  std::vector<std::string> raw_fields;
};

bool parse_sig(const MdTable &md, int list_id, std::vector<SigElem> *out) {
  auto it = md.nodes.find(list_id);
  if (it == md.nodes.end()) return false;
  for (const std::string &ref : split_md(it->second)) {
    int eid = -1;
    if (!parse_ref(ref, &eid)) return false;
    auto eit = md.nodes.find(eid);
    if (eit == md.nodes.end()) return false;
    auto f = split_md(eit->second);
    if (f.size() < 11) return false;
    SigElem e;
    e.md_id = eid;
    e.raw_fields = f;
    int64_t v = 0;
    if (!parse_int(f[0], "i32", &v)) return false;
    e.sig_id = (int)v;
    if (!parse_str(f[1], &e.name)) return false;
    if (parse_int(f[2], "i8", &v)) e.comp_type = (int)v;
    if (parse_int(f[3], "i8", &v)) e.sem_kind = (int)v;
    int idx_id = -1;
    if (parse_ref(f[4], &idx_id) && md.nodes.count(idx_id)) {
      for (const std::string &sf : split_md(md.nodes.at(idx_id))) {
        if (parse_int(sf, "i32", &v)) e.sem_indices.push_back((int)v);
      }
    }
    if (parse_int(f[5], "i8", &v)) e.interp = (int)v;
    if (parse_int(f[6], "i32", &v)) e.rows = (int)v;
    if (parse_int(f[7], "i8", &v)) e.cols = (int)v;
    if (parse_int(f[8], "i32", &v)) e.start_row = (int)v;
    if (parse_int(f[9], "i8", &v)) e.start_col = (int)v;
    e.extra_ref = f[10];
    int ex_id = -1;
    if (parse_ref(f[10], &ex_id) && md.nodes.count(ex_id)) {
      auto ef = split_md(md.nodes.at(ex_id));
      for (size_t k = 0; k + 1 < ef.size(); k += 2) {
        int64_t tag = -1, sv = 0;
        if (parse_int(ef[k], "i32", &tag) && tag == 0 && parse_int(ef[k + 1], "i32", &sv)) {
          e.stream = (int)sv;
        }
      }
    }
    out->push_back(std::move(e));
  }
  return true;
}

thread_local int *g_vs_out_row = nullptr;
thread_local bool g_vs_fwd_vid = false;

int rw_vs_fwd_iid(std::string &ir, std::string &err) {
  auto fail = [&](const std::string &why) -> int { err = "vs fwd iid: " + why; return -1; };
  auto lines = split_lines(ir);
  MdTable md = parse_md(lines);

  auto ep_it = md.named.find("dx.entryPoints");
  if (ep_it == md.named.end()) return fail("no dx.entryPoints");
  auto ep_refs = split_md(ep_it->second);
  int ep_id = -1;
  if (ep_refs.size() != 1 || !parse_ref(ep_refs[0], &ep_id) || !md.nodes.count(ep_id)) return fail("bad ep");
  auto ep = split_md(md.nodes[ep_id]);
  if (ep.size() != 5) return fail("bad ep fields");
  int sigs_id = -1;
  if (!parse_ref(ep[2], &sigs_id) || !md.nodes.count(sigs_id)) return fail("bad sigs");
  auto sigs = split_md(md.nodes[sigs_id]);
  if (sigs.size() != 3) return fail("bad sigs fields");

  std::vector<SigElem> vs_in, vs_out;
  if (sigs[0] != "null") {
    int id = -1;
    if (!parse_ref(sigs[0], &id) || !parse_sig(md, id, &vs_in)) return fail("bad vs_in");
  }
  if (sigs[1] != "null") {
    int id = -1;
    if (!parse_ref(sigs[1], &id) || !parse_sig(md, id, &vs_out)) return fail("bad vs_out");
  }

  int existing_iid_sid = -1, existing_vid_sid = -1, max_in_sid = -1, max_in_row = -1;
  for (const auto &e : vs_in) {
    max_in_sid = std::max(max_in_sid, e.sig_id);
    if (e.start_row >= 0) max_in_row = std::max(max_in_row, e.start_row + e.rows - 1);
    if (e.sem_kind == 1) existing_vid_sid = e.sig_id;
    if (e.sem_kind == 2) existing_iid_sid = e.sig_id;
  }
  const int iid_in_sid = existing_iid_sid >= 0 ? existing_iid_sid : (max_in_sid + 1);
  const int vid_in_sid = existing_vid_sid >= 0 ? existing_vid_sid : (std::max(max_in_sid, iid_in_sid) + 1);

  int max_out_sid = -1, max_out_row = -1;
  for (const auto &e : vs_out) {
    max_out_sid = std::max(max_out_sid, e.sig_id);
    if (e.start_row >= 0) max_out_row = std::max(max_out_row, e.start_row + e.rows - 1);
  }
  const int iid_out_sid = max_out_sid + 1;
  const int iid_out_row = max_out_row + 1;
  if (g_vs_out_row) *g_vs_out_row = iid_out_row;

  int next_id = md.max_id + 1;
  std::vector<std::string> extra;
  auto get_zero = [&]() -> int {
    for (const auto &[id, c] : md.nodes) if (trim_ws(c) == "i32 0") return id;
    int id = next_id++;
    extra.push_back("!" + std::to_string(id) + " = !{i32 0}");
    md.nodes[id] = "i32 0";
    return id;
  };
  const int z_md = get_zero();

  std::string new_in_ref = sigs[0];
  const bool add_iid = existing_iid_sid < 0;
  const bool add_vid = g_vs_fwd_vid && existing_vid_sid < 0;
  if (add_iid || add_vid) {
    (void)max_in_row;
    std::string elems;
    for (const auto &e : vs_in) { if (!elems.empty()) elems += ", "; elems += "!" + std::to_string(e.md_id); }
    if (add_iid) {
      int m_id = next_id++;
      extra.push_back("!" + std::to_string(m_id) + " = !{i32 " + std::to_string(iid_in_sid) +
                      ", !\"SV_InstanceID\", i8 5, i8 2, !" + std::to_string(z_md) +
                      ", i8 0, i32 1, i8 1, i32 -1, i8 -1, null}");
      if (!elems.empty()) elems += ", ";
      elems += "!" + std::to_string(m_id);
    }
    if (add_vid) {
      int v_id = next_id++;
      extra.push_back("!" + std::to_string(v_id) + " = !{i32 " + std::to_string(vid_in_sid) +
                      ", !\"SV_VertexID\", i8 5, i8 1, !" + std::to_string(z_md) +
                      ", i8 0, i32 1, i8 1, i32 -1, i8 -1, null}");
      if (!elems.empty()) elems += ", ";
      elems += "!" + std::to_string(v_id);
    }
    int lid = next_id++;
    extra.push_back("!" + std::to_string(lid) + " = !{" + elems + "}");
    new_in_ref = "!" + std::to_string(lid);
  }

  int out_m_id = next_id++;
  extra.push_back("!" + std::to_string(out_m_id) + " = !{i32 " + std::to_string(iid_out_sid) +
                  ", !\"D3DMTL_SO_IID\", i8 5, i8 0, !" + std::to_string(z_md) +
                  ", i8 1, i32 1, i8 " + std::to_string(g_vs_fwd_vid ? 2 : 1) +
                  ", i32 " + std::to_string(iid_out_row) + ", i8 0, null}");
  std::string oelems;
  for (const auto &e : vs_out) { if (!oelems.empty()) oelems += ", "; oelems += "!" + std::to_string(e.md_id); }
  if (!oelems.empty()) oelems += ", ";
  oelems += "!" + std::to_string(out_m_id);
  int new_out_lid = next_id++;
  extra.push_back("!" + std::to_string(new_out_lid) + " = !{" + oelems + "}");
  int new_sigs_id = next_id++;
  extra.push_back("!" + std::to_string(new_sigs_id) + " = !{" + new_in_ref + ", !" + std::to_string(new_out_lid) + ", " + sigs[2] + "}");

  lines[md.node_line[ep_id]] = "!" + std::to_string(ep_id) + " = !{" + ep[0] + ", " + ep[1] + ", !" +
                               std::to_string(new_sigs_id) + ", " + ep[3] + ", " + ep[4] + "}";

  size_t def_line = std::string::npos, end_line = std::string::npos;
  for (size_t i = 0; i < lines.size(); i++) {
    std::string tl = trim_ws(lines[i]);
    if (tl.rfind("define void @", 0) == 0 && tl.back() == '{') { def_line = i; break; }
  }
  if (def_line == std::string::npos) return fail("no entry fn");
  for (size_t i = def_line + 1; i < lines.size(); i++) if (trim_ws(lines[i]) == "}") { end_line = i; break; }
  if (end_line == std::string::npos) return fail("no entry end");
  size_t pro_line = def_line + 1;
  while (pro_line < end_line) {
    std::string tl = trim_ws(lines[pro_line]);
    if (tl.empty() || tl[0] == ';' || tl.back() == ':' || tl.find(" = alloca ") != std::string::npos) {
      pro_line++;
      continue;
    }
    break;
  }

  std::string text;
  text.reserve(ir.size() + 1024);
  for (size_t i = 0; i < lines.size(); i++) {
    if (trim_ws(lines[i]).rfind("!dx.viewIdState = ", 0) == 0) continue;
    if (i == pro_line) {
      text += "  %d3dmtl_so_vs_iid = call i32 @dx.op.loadInput.i32(i32 4, i32 " + std::to_string(iid_in_sid) + ", i32 0, i8 0, i32 undef)\n";
      text += "  call void @dx.op.storeOutput.i32(i32 5, i32 " + std::to_string(iid_out_sid) + ", i32 0, i8 0, i32 %d3dmtl_so_vs_iid)\n";
      if (g_vs_fwd_vid) {
        text += "  %d3dmtl_so_vs_vid0 = call i32 @dx.op.loadInput.i32(i32 4, i32 " + std::to_string(vid_in_sid) + ", i32 0, i8 0, i32 undef)\n";
        text += "  %d3dmtl_so_vs_vid = add i32 %d3dmtl_so_vs_vid0, 1\n";
        text += "  call void @dx.op.storeOutput.i32(i32 5, i32 " + std::to_string(iid_out_sid) + ", i32 0, i8 1, i32 %d3dmtl_so_vs_vid)\n";
      }
    }
    text += lines[i];
    text += '\n';
  }
  for (const auto &e : extra) { text += e; text += '\n'; }

  int max_attr = 10;
  static const std::regex attr_re(R"(attributes #(\d+) =)");
  for (auto it = std::sregex_iterator(text.begin(), text.end(), attr_re); it != std::sregex_iterator(); ++it)
    max_attr = std::max(max_attr, std::stoi((*it)[1]));
  const std::string a_rw = "#" + std::to_string(max_attr + 1);
  const std::string a_rn = "#" + std::to_string(max_attr + 2);
  bool need_rw = false, need_rn = false;
  std::string decls;
  if (text.find("declare i32 @dx.op.loadInput.i32(") == std::string::npos) {
    decls += "declare i32 @dx.op.loadInput.i32(i32, i32, i32, i8, i32) " + a_rn + "\n";
    need_rn = true;
  }
  if (text.find("declare void @dx.op.storeOutput.i32(") == std::string::npos) {
    decls += "declare void @dx.op.storeOutput.i32(i32, i32, i32, i8, i32) " + a_rw + "\n";
    need_rw = true;
  }
  if (!decls.empty()) {
    std::string attrs;
    if (need_rw) attrs += "attributes " + a_rw + " = { nounwind }\n";
    if (need_rn) attrs += "attributes " + a_rn + " = { nounwind readnone }\n";
    size_t at = text.find("\nattributes ");
    if (at == std::string::npos) at = text.find("\n!");
    if (at != std::string::npos) text.insert(at + 1, decls + attrs);
  }
  ir.swap(text);
  return 1;
}

struct SoGsArgs {
  const d3dmtl_so_entry *entries;
  uint32_t num_entries;
  const uint32_t *strides;
  uint32_t rasterized_stream;
  int vs_iid_row;
  SoGsPlan *plan;
  uint32_t list_pid_vpp = 0;
};

thread_local const SoGsArgs *g_gs_args = nullptr;

int rw_so_gs(std::string &ir, std::string &err) {
  const SoGsArgs *args = g_gs_args;
  if (!args || !args->entries || !args->num_entries || !args->plan) return 0;
  auto fail = [&](const std::string &why) -> int { err = "so gs: " + why; return -1; };

  auto lines = split_lines(ir);
  MdTable md = parse_md(lines);

  auto sm_it = md.named.find("dx.shaderModel");
  if (sm_it == md.named.end()) return fail("no dx.shaderModel");
  auto sm_refs = split_md(sm_it->second);
  int sm_id = -1;
  if (sm_refs.size() != 1 || !parse_ref(sm_refs[0], &sm_id) || !md.nodes.count(sm_id)) return fail("bad sm");
  auto sm_f = split_md(md.nodes[sm_id]);
  std::string stage;
  int64_t sm_maj = 6, sm_min = 0;
  if (sm_f.size() < 3 || !parse_str(sm_f[0], &stage) || stage != "gs") return fail("not gs");
  parse_int(sm_f[1], "i32", &sm_maj);
  parse_int(sm_f[2], "i32", &sm_min);
  const bool sm66 = (sm_maj > 6) || (sm_maj == 6 && sm_min >= 6);

  auto ep_it = md.named.find("dx.entryPoints");
  if (ep_it == md.named.end()) return fail("no dx.entryPoints");
  auto ep_refs = split_md(ep_it->second);
  int ep_id = -1;
  if (ep_refs.size() != 1 || !parse_ref(ep_refs[0], &ep_id) || !md.nodes.count(ep_id)) return fail("bad ep");
  auto ep = split_md(md.nodes[ep_id]);
  if (ep.size() != 5) return fail("bad ep fields");
  int sigs_id = -1;
  if (!parse_ref(ep[2], &sigs_id) || !md.nodes.count(sigs_id)) return fail("bad sigs");
  auto sigs = split_md(md.nodes[sigs_id]);
  if (sigs.size() != 3 || sigs[1] == "null") return fail("no out sig");

  int old_props_id = -1, gs_prop_id = -1;
  int64_t in_prim = 1, max_verts = 1, stream_mask = 1, out_topo = 1, gs_inst_count = 1;
  if (ep[4] != "null" && parse_ref(ep[4], &old_props_id) && md.nodes.count(old_props_id)) {
    auto pf = split_md(md.nodes[old_props_id]);
    for (size_t i = 0; i + 1 < pf.size(); i += 2) {
      int64_t tag = -1;
      if (parse_int(pf[i], "i32", &tag) && tag == 1 && parse_ref(pf[i + 1], &gs_prop_id) && md.nodes.count(gs_prop_id)) {
        auto gf = split_md(md.nodes[gs_prop_id]);
        if (gf.size() >= 1) parse_int(gf[0], "i32", &in_prim);
        if (gf.size() >= 2) parse_int(gf[1], "i32", &max_verts);
        if (gf.size() >= 3) parse_int(gf[2], "i32", &stream_mask);
        if (gf.size() >= 4) parse_int(gf[3], "i32", &out_topo);
        if (gf.size() >= 5) parse_int(gf[4], "i32", &gs_inst_count);
      }
    }
  }
  if (max_verts < 1) max_verts = 1;
  if (gs_inst_count < 1) gs_inst_count = 1;
  const uint32_t out_vpp = (out_topo == 1) ? 1u : (out_topo == 3 ? 2u : 3u);

  std::vector<SigElem> gs_in, gs_out;
  if (sigs[0] != "null") {
    int id = -1;
    if (!parse_ref(sigs[0], &id) || !parse_sig(md, id, &gs_in)) return fail("bad gs_in");
  }
  {
    int id = -1;
    if (!parse_ref(sigs[1], &id) || !parse_sig(md, id, &gs_out)) return fail("bad gs_out");
  }

  std::unordered_map<int, int> sig_stream;
  std::unordered_map<int, int> sig_sem_kind;
  for (const auto &v : gs_out) {
    sig_stream[v.sig_id] = v.stream;
    sig_sem_kind[v.sig_id] = v.sem_kind;
  }

  SoGsPlan &plan = *args->plan;
  plan = {};
  plan.max_verts = (uint32_t)max_verts;
  plan.gs_inst_count = (uint32_t)gs_inst_count;
  plan.out_vpp = out_vpp;

  uint32_t slot_off[D3DMTL_MAX_SO_SLOTS] = {};
  uint32_t stream_word_cnt[4] = {};
  std::map<std::tuple<int, int, int>, uint16_t> comp_to_word;
  std::vector<uint16_t> stream_words_used[4];

  for (uint32_t i = 0; i < args->num_entries; i++) {
    const d3dmtl_so_entry &se = args->entries[i];
    if (se.stream >= 4u || se.output_slot >= D3DMTL_MAX_SO_SLOTS || se.component_count == 0) continue;
    const uint32_t base_off = slot_off[se.output_slot];
    slot_off[se.output_slot] += (uint32_t)se.component_count * 4u;
    plan.slot_stream[se.output_slot] = se.stream;
    plan.slot_active_mask |= (1u << se.output_slot);
    if (se.semantic[0] == '\0') continue;

    int matched_sid = -1, matched_row = -1;
    for (const auto &v : gs_out) {
      if ((uint32_t)v.stream != se.stream) continue;
      if (!ci_eq(v.name, se.semantic)) continue;
      for (size_t r = 0; r < v.sem_indices.size(); r++) {
        if ((uint32_t)v.sem_indices[r] == se.semantic_index) {
          matched_sid = v.sig_id;
          matched_row = (int)r;
          break;
        }
      }
      if (matched_sid >= 0) break;
    }
    if (matched_sid < 0 && ci_eq(se.semantic, "position") && se.semantic_index == 0) {
      for (const auto &v : gs_out) {
        if ((uint32_t)v.stream == se.stream && v.sem_kind == 3) {
          matched_sid = v.sig_id;
          matched_row = 0;
          break;
        }
      }
    }
    if (matched_sid < 0) continue;
    for (uint32_t k = 0; k < se.component_count; k++) {
      int col = (int)se.start_component + (int)k;
      auto key = std::make_tuple(matched_sid, matched_row, col);
      auto it = comp_to_word.find(key);
      uint16_t sw = 0;
      if (it == comp_to_word.end()) {
        sw = (uint16_t)stream_word_cnt[se.stream]++;
        comp_to_word[key] = sw;
        stream_words_used[se.stream].push_back(sw);
      } else {
        sw = it->second;
      }
      if (plan.copies.size() < kSoGsMaxCopies) {
        plan.copies.push_back({(uint8_t)se.stream, (uint8_t)se.output_slot,
                               (uint16_t)(base_off + k * 4u), sw, 0});
      }
    }
  }
  for (uint32_t s = 0; s < D3DMTL_MAX_SO_SLOTS; s++)
    plan.slot_strides[s] = (args->strides && args->strides[s]) ? args->strides[s] : slot_off[s];
  plan.stage_words = std::max({stream_word_cnt[0], stream_word_cnt[1], stream_word_cnt[2], stream_word_cnt[3], 1u});

  int max_in_sid = -1;
  for (const auto &e : gs_in) max_in_sid = std::max(max_in_sid, e.sig_id);
  const int iid_in_sid = max_in_sid + 1;

  std::string srv_slot = "null", uav_slot = "null", cbv_slot = "null", smp_slot = "null";
  std::vector<std::string> existing_uav_refs, existing_cb_refs;
  int max_uav_rid = -1, max_cb_rid = -1;
  if (ep[3] != "null") {
    int res_id = -1;
    if (!parse_ref(ep[3], &res_id) || !md.nodes.count(res_id)) return fail("bad res");
    auto rf = split_md(md.nodes[res_id]);
    if (rf.size() != 4) return fail("bad res fields");
    srv_slot = rf[0]; uav_slot = rf[1]; cbv_slot = rf[2]; smp_slot = rf[3];
    auto parse_rids = [&](const std::string &slot_ref, std::vector<std::string> &refs, int &max_rid) -> bool {
      if (slot_ref == "null") return true;
      int lid = -1;
      if (!parse_ref(slot_ref, &lid) || !md.nodes.count(lid)) return false;
      refs = split_md(md.nodes[lid]);
      for (const std::string &r : refs) {
        int rn = -1;
        if (!parse_ref(r, &rn) || !md.nodes.count(rn)) return false;
        auto f = split_md(md.nodes[rn]);
        int64_t rid = -1;
        if (f.empty() || !parse_int(f[0], "i32", &rid)) return false;
        max_rid = std::max(max_rid, (int)rid);
      }
      return true;
    };
    if (!parse_rids(uav_slot, existing_uav_refs, max_uav_rid) ||
        !parse_rids(cbv_slot, existing_cb_refs, max_cb_rid))
      return fail("bad res list");
  }
  const int so_cb_rid = max_cb_rid + 1;
  const int so_u0_rid = max_uav_rid + 1;
  const int so_u1_rid = max_uav_rid + 2;

  int next_id = md.max_id + 1;
  std::vector<std::string> extra;
  auto get_zero = [&]() -> int {
    for (const auto &[id, c] : md.nodes) if (trim_ws(c) == "i32 0") return id;
    int id = next_id++;
    extra.push_back("!" + std::to_string(id) + " = !{i32 0}");
    md.nodes[id] = "i32 0";
    return id;
  };
  const int z_md = get_zero();

  int iid_md = next_id++;
  extra.push_back("!" + std::to_string(iid_md) + " = !{i32 " + std::to_string(iid_in_sid) +
                  ", !\"D3DMTL_SO_IID\", i8 5, i8 0, !" + std::to_string(z_md) +
                  ", i8 1, i32 1, i8 " + std::to_string(args->list_pid_vpp ? 2 : 1) +
                  ", i32 " + std::to_string(args->vs_iid_row) + ", i8 0, null}");
  std::string in_elems;
  for (const auto &e : gs_in) { if (!in_elems.empty()) in_elems += ", "; in_elems += "!" + std::to_string(e.md_id); }
  if (!in_elems.empty()) in_elems += ", ";
  in_elems += "!" + std::to_string(iid_md);
  int new_in_lid = next_id++;
  extra.push_back("!" + std::to_string(new_in_lid) + " = !{" + in_elems + "}");

  const bool no_raster = (args->rasterized_stream == 0xffffffffu);
  const uint32_t rast_stream = args->rasterized_stream;

  std::string new_out_ref;
  if (no_raster) {
    int dummy_pos = next_id++;
    extra.push_back("!" + std::to_string(dummy_pos) +
                    " = !{i32 0, !\"SV_Position\", i8 9, i8 3, !" + std::to_string(z_md) +
                    ", i8 4, i32 1, i8 4, i32 0, i8 0, null}");
    int out_lid = next_id++;
    extra.push_back("!" + std::to_string(out_lid) + " = !{!" + std::to_string(dummy_pos) + "}");
    new_out_ref = "!" + std::to_string(out_lid);
  } else {
    std::string out_elems;
    for (const auto &v : gs_out) {
      if ((uint32_t)v.stream != rast_stream) continue;
      std::string ex_ref = v.extra_ref;
      if (v.stream != 0) {
        int ex_id = -1;
        if (parse_ref(v.extra_ref, &ex_id) && md.nodes.count(ex_id)) {
          auto ef = split_md(md.nodes[ex_id]);
          std::string nf;
          for (size_t k = 0; k + 1 < ef.size(); k += 2) {
            int64_t tag = -1;
            if (parse_int(ef[k], "i32", &tag) && tag == 0) continue;
            if (!nf.empty()) nf += ", ";
            nf += ef[k] + ", " + ef[k + 1];
          }
          if (nf.empty()) ex_ref = "null";
          else {
            int nid = next_id++;
            extra.push_back("!" + std::to_string(nid) + " = !{" + nf + "}");
            ex_ref = "!" + std::to_string(nid);
          }
        }
        int nid = next_id++;
        std::string row_s;
        for (size_t k = 0; k < 10; k++) { if (k) row_s += ", "; row_s += v.raw_fields[k]; }
        row_s += ", " + ex_ref;
        extra.push_back("!" + std::to_string(nid) + " = !{" + row_s + "}");
        if (!out_elems.empty()) out_elems += ", ";
        out_elems += "!" + std::to_string(nid);
      } else {
        if (!out_elems.empty()) out_elems += ", ";
        out_elems += "!" + std::to_string(v.md_id);
      }
    }
    if (out_elems.empty()) {
      int dummy_pos = next_id++;
      extra.push_back("!" + std::to_string(dummy_pos) +
                      " = !{i32 0, !\"SV_Position\", i8 9, i8 3, !" + std::to_string(z_md) +
                      ", i8 4, i32 1, i8 4, i32 0, i8 0, null}");
      out_elems = "!" + std::to_string(dummy_pos);
    }
    int out_lid = next_id++;
    extra.push_back("!" + std::to_string(out_lid) + " = !{" + out_elems + "}");
    new_out_ref = "!" + std::to_string(out_lid);
  }

  int new_sigs_id = next_id++;
  extra.push_back("!" + std::to_string(new_sigs_id) + " = !{!" + std::to_string(new_in_lid) + ", " + new_out_ref + ", " + sigs[2] + "}");

  std::string new_res_ref = ep[3];
  const std::string cb_ty_name = "%dx.types.d3dmtl_so_cb";
  const std::string uav_ty_name = "%\"struct.RWByteAddressBuffer\"";
  const bool use_addrspace2 = ir.find("addrspace(2)* undef") != std::string::npos;
  const std::string cb_ptr_suffix = use_addrspace2 ? " addrspace(2)* undef" : "* undef";
  bool added_res = false;
  if (!sm66) {
    added_res = true;
    int cb_md = next_id++;
    extra.push_back("!" + std::to_string(cb_md) + " = !{i32 " + std::to_string(so_cb_rid) + ", " +
                    cb_ty_name + cb_ptr_suffix + ", !\"D3DMTL_SO_CB\", i32 " + std::to_string(kSoGsSpace) +
                    ", i32 0, i32 1, i32 64, null}");
    std::string cbl;
    for (const std::string &r : existing_cb_refs) { if (!cbl.empty()) cbl += ", "; cbl += r; }
    if (!cbl.empty()) cbl += ", ";
    cbl += "!" + std::to_string(cb_md);
    int new_cbl = next_id++;
    extra.push_back("!" + std::to_string(new_cbl) + " = !{" + cbl + "}");

    int u0_md = next_id++;
    extra.push_back("!" + std::to_string(u0_md) + " = !{i32 " + std::to_string(so_u0_rid) + ", " +
                    uav_ty_name + "* undef, !\"D3DMTL_SO_U0\", i32 " + std::to_string(kSoGsSpace) +
                    ", i32 0, i32 1, i32 11, i1 false, i1 false, i1 false, null}");
    int u1_md = next_id++;
    extra.push_back("!" + std::to_string(u1_md) + " = !{i32 " + std::to_string(so_u1_rid) + ", " +
                    uav_ty_name + "* undef, !\"D3DMTL_SO_U1\", i32 " + std::to_string(kSoGsSpace) +
                    ", i32 1, i32 1, i32 11, i1 false, i1 false, i1 false, null}");
    std::string uavl;
    for (const std::string &r : existing_uav_refs) { if (!uavl.empty()) uavl += ", "; uavl += r; }
    if (!uavl.empty()) uavl += ", ";
    uavl += "!" + std::to_string(u0_md) + ", !" + std::to_string(u1_md);
    int new_uavl = next_id++;
    extra.push_back("!" + std::to_string(new_uavl) + " = !{" + uavl + "}");

    int new_res_id = next_id++;
    extra.push_back("!" + std::to_string(new_res_id) + " = !{" + srv_slot + ", !" + std::to_string(new_uavl) +
                    ", !" + std::to_string(new_cbl) + ", " + smp_slot + "}");
    new_res_ref = "!" + std::to_string(new_res_id);
  }

  int new_gs_prop = next_id++;
  uint32_t rast_scalars = 0;
  for (const auto &v : gs_out) {
    if ((uint32_t)v.stream == rast_stream) rast_scalars += (uint32_t)(v.rows * v.cols);
  }
  if (rast_scalars < 1u) rast_scalars = 4u;
  int64_t msc_mv = no_raster ? 1 : max_verts;
  if (!no_raster && out_topo == 1 && stream_mask > 1 && msc_mv < 129) {
    msc_mv = std::max<int64_t>(msc_mv, std::min<int64_t>(129, 1024 / (int64_t)rast_scalars));
  }
  const int64_t msc_topo = no_raster ? 1 : out_topo;
  extra.push_back("!" + std::to_string(new_gs_prop) + " = !{i32 " + std::to_string(in_prim) + ", i32 " +
                  std::to_string(msc_mv) + ", i32 1, i32 " + std::to_string(msc_topo) + ", i32 " +
                  std::to_string(gs_inst_count) + "}");

  constexpr int64_t kSoFlags = 0x10010ll;
  int new_props = next_id++;
  if (ep[4] == "null") {
    extra.push_back("!" + std::to_string(new_props) + " = !{i32 0, i64 " + std::to_string(kSoFlags) +
                    ", i32 1, !" + std::to_string(new_gs_prop) + "}");
  } else {
    auto pf = split_md(md.nodes[old_props_id]);
    bool patched_fl = false, patched_gs = false;
    for (size_t i = 0; i + 1 < pf.size(); i += 2) {
      int64_t tag = -1, fl = 0;
      if (parse_int(pf[i], "i32", &tag)) {
        if (tag == 0 && parse_int(pf[i + 1], "i64", &fl)) {
          pf[i + 1] = "i64 " + std::to_string(fl | kSoFlags);
          patched_fl = true;
        } else if (tag == 1) {
          pf[i + 1] = "!" + std::to_string(new_gs_prop);
          patched_gs = true;
        }
      }
    }
    if (!patched_fl) pf.insert(pf.begin(), {"i32 0", "i64 " + std::to_string(kSoFlags)});
    if (!patched_gs) { pf.push_back("i32 1"); pf.push_back("!" + std::to_string(new_gs_prop)); }
    std::string joined;
    for (size_t i = 0; i < pf.size(); i++) { if (i) joined += ", "; joined += pf[i]; }
    extra.push_back("!" + std::to_string(new_props) + " = !{" + joined + "}");
  }

  lines[md.node_line[ep_id]] = "!" + std::to_string(ep_id) + " = !{" + ep[0] + ", " + ep[1] + ", !" +
                               std::to_string(new_sigs_id) + ", " + new_res_ref + ", !" + std::to_string(new_props) + "}";
  bool updated_dx_res = false;
  if (added_res) {
    for (std::string &ln : lines) {
      if (trim_ws(ln).rfind("!dx.resources = !{", 0) == 0) {
        ln = "!dx.resources = !{" + new_res_ref + "}";
        updated_dx_res = true;
        break;
      }
    }
  }

  size_t def_line = std::string::npos, end_line = std::string::npos;
  for (size_t i = 0; i < lines.size(); i++) {
    std::string tl = trim_ws(lines[i]);
    if (tl.rfind("define void @", 0) == 0 && tl.back() == '{') { def_line = i; break; }
  }
  if (def_line == std::string::npos) return fail("no entry fn");
  for (size_t i = def_line + 1; i < lines.size(); i++) if (trim_ws(lines[i]) == "}") { end_line = i; break; }
  if (end_line == std::string::npos) return fail("no entry end");
  size_t pro_line = def_line + 1;
  while (pro_line < end_line) {
    std::string tl = trim_ws(lines[pro_line]);
    if (tl.empty() || tl[0] == ';' || tl.back() == ':' || tl.find(" = alloca ") != std::string::npos) {
      pro_line++;
      continue;
    }
    break;
  }

  const uint32_t vtx_stride_b = (1u + plan.stage_words) * 4u;
  const uint32_t inv_stride_b = (uint32_t)max_verts * vtx_stride_b;

  std::vector<std::string> pro;
  pro.push_back("  %d3dmtl_so_ec = alloca i32");
  pro.push_back("  store i32 0, i32* %d3dmtl_so_ec");
  pro.push_back("  %d3dmtl_so_cut = alloca i32");
  pro.push_back("  store i32 15, i32* %d3dmtl_so_cut");
  for (uint32_t st = 0; st < 4u; st++) {
    for (uint16_t w : stream_words_used[st]) {
      std::string vn = "%d3dmtl_so_v_" + std::to_string(st) + "_" + std::to_string(w);
      pro.push_back("  " + vn + " = alloca i32");
      pro.push_back("  store i32 0, i32* " + vn);
    }
  }
  pro.push_back("  %d3dmtl_so_diid = call i32 @dx.op.loadInput.i32(i32 4, i32 " + std::to_string(iid_in_sid) + ", i32 0, i8 0, i32 0)");
  if (args->list_pid_vpp > 0) {
    pro.push_back("  %d3dmtl_so_vidp1 = call i32 @dx.op.loadInput.i32(i32 4, i32 " + std::to_string(iid_in_sid) + ", i32 0, i8 1, i32 0)");
    pro.push_back("  %d3dmtl_so_vok = icmp ne i32 %d3dmtl_so_vidp1, 0");
    pro.push_back("  %d3dmtl_so_vid0 = sub i32 %d3dmtl_so_vidp1, 1");
    if (args->list_pid_vpp == 1u)
      pro.push_back("  %d3dmtl_so_pid = add i32 0, %d3dmtl_so_vid0");
    else
      pro.push_back("  %d3dmtl_so_pid = udiv i32 %d3dmtl_so_vid0, " + std::to_string(args->list_pid_vpp));
  } else {
    pro.push_back("  %d3dmtl_so_pid = call i32 @dx.op.primitiveID.i32(i32 108)");
  }
  if (gs_inst_count > 1)
    pro.push_back("  %d3dmtl_so_giid = call i32 @dx.op.gsInstanceID.i32(i32 100)");
  else
    pro.push_back("  %d3dmtl_so_giid = add i32 0, 0");
  if (sm66) {
    pro.push_back("  %d3dmtl_so_cb0 = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 " +
                  std::to_string(kSoGsSpace) + ", i8 2 }, i32 0, i1 false)");
    pro.push_back("  %d3dmtl_so_cb = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %d3dmtl_so_cb0, %dx.types.ResourceProperties { i32 13, i32 0 })");
    pro.push_back("  %d3dmtl_so_u0a = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 " +
                  std::to_string(kSoGsSpace) + ", i8 1 }, i32 0, i1 false)");
    pro.push_back("  %d3dmtl_so_u0 = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %d3dmtl_so_u0a, %dx.types.ResourceProperties { i32 4107, i32 0 })");
    pro.push_back("  %d3dmtl_so_u1a = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 1, i32 1, i32 " +
                  std::to_string(kSoGsSpace) + ", i8 1 }, i32 1, i1 false)");
    pro.push_back("  %d3dmtl_so_u1 = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %d3dmtl_so_u1a, %dx.types.ResourceProperties { i32 4107, i32 0 })");
  } else {
    pro.push_back("  %d3dmtl_so_cb = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 " + std::to_string(so_cb_rid) + ", i32 0, i1 false)");
    pro.push_back("  %d3dmtl_so_u0 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 1, i32 " + std::to_string(so_u0_rid) + ", i32 0, i1 false)");
    pro.push_back("  %d3dmtl_so_u1 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 1, i32 " + std::to_string(so_u1_rid) + ", i32 1, i1 false)");
  }
  pro.push_back("  %d3dmtl_so_r0 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %d3dmtl_so_cb, i32 0)");
  pro.push_back("  %d3dmtl_so_nip = extractvalue %dx.types.CBufRet.i32 %d3dmtl_so_r0, 0");
  pro.push_back("  %d3dmtl_so_gic = extractvalue %dx.types.CBufRet.i32 %d3dmtl_so_r0, 1");
  pro.push_back("  %d3dmtl_so_tinv = extractvalue %dx.types.CBufRet.i32 %d3dmtl_so_r0, 3");
  pro.push_back("  %d3dmtl_so_i0 = mul i32 %d3dmtl_so_diid, %d3dmtl_so_nip");
  pro.push_back("  %d3dmtl_so_i1 = add i32 %d3dmtl_so_i0, %d3dmtl_so_pid");
  pro.push_back("  %d3dmtl_so_i2 = mul i32 %d3dmtl_so_i1, %d3dmtl_so_gic");
  pro.push_back("  %d3dmtl_so_inv = add i32 %d3dmtl_so_i2, %d3dmtl_so_giid");
  if (args->list_pid_vpp > 0) {
    pro.push_back("  %d3dmtl_so_inv_lt = icmp ult i32 %d3dmtl_so_inv, %d3dmtl_so_tinv");
    pro.push_back("  %d3dmtl_so_inv_ok = and i1 %d3dmtl_so_inv_lt, %d3dmtl_so_vok");
  } else {
    pro.push_back("  %d3dmtl_so_inv_ok = icmp ult i32 %d3dmtl_so_inv, %d3dmtl_so_tinv");
  }
  pro.push_back("  %d3dmtl_so_inv_base = mul i32 %d3dmtl_so_inv, " + std::to_string(inv_stride_b));
  pro.push_back("  %d3dmtl_so_cnt_off = shl i32 %d3dmtl_so_inv, 2");

  static const std::regex store_re(
      R"(^\s*(?:tail\s+)?call void @dx\.op\.storeOutput\.(f32|i32)\(i32 5, i32 (\d+), i32 (\d+), i8 (\d+), (float|i32) ([^)]+)\))");
  static const std::regex store_any_re(R"(^\s*(?:tail\s+)?call void @dx\.op\.storeOutput\.)");
  static const std::regex stream_op_re(
      R"(^\s*(?:tail\s+)?call void @dx\.op\.(emitStream|cutStream|emitThenCutStream)\(i32 (97|98|99), i8 (\d+)\))");
  static const std::regex label_re(R"(^; <label>:(\d+).*)");
  static const std::regex named_label_re(R"(^([A-Za-z0-9_.$]+):(?:\s*;.*)?$)");

  std::vector<std::string> out;
  out.reserve(lines.size() + pro.size() + 256);
  std::string cur_orig = "0";
  std::map<std::string, std::string> last_block;
  int uid = 0;
  for (size_t i = 0; i < lines.size(); i++) {
    if (trim_ws(lines[i]).rfind("!dx.viewIdState = ", 0) == 0) continue;
    if (i == pro_line) {
      for (const std::string &pl : pro) out.push_back(pl);
    }
    const std::string &l = lines[i];
    if (i >= def_line && i < end_line) {
      std::smatch lm;
      if (i == def_line) cur_orig = "0";
      else if (l.compare(0, 10, "; <label>:") == 0 && std::regex_match(l, lm, label_re)) cur_orig = lm[1];
      else if (!l.empty() && l[0] != ' ' && l[0] != ';' && l[0] != '!' && l[0] != '}' && std::regex_match(l, lm, named_label_re))
        cur_orig = lm[1];

      std::smatch sm;
      if (std::regex_search(l, sm, store_re)) {
        int sid = std::stoi(sm[2]), row = std::stoi(sm[3]), col = std::stoi(sm[4]);
        int st = sig_stream.count(sid) ? sig_stream[sid] : 0;
        auto it = comp_to_word.find({sid, row, col});
        if (it != comp_to_word.end()) {
          std::string ival = trim_ws(sm[6]);
          if (sm[5] == "float") {
            std::string bv = "%d3dmtl_so_bc" + std::to_string(uid++);
            out.push_back("  " + bv + " = bitcast float " + ival + " to i32");
            ival = bv;
          }
          out.push_back("  store i32 " + ival + ", i32* %d3dmtl_so_v_" + std::to_string(st) + "_" + std::to_string(it->second));
        }
        if (no_raster || (uint32_t)st != rast_stream) continue;
        if (sig_sem_kind.count(sid) && sig_sem_kind[sid] == 3 && sm[5] == "float") {
          std::string pid = std::to_string(uid++);
          out.push_back("  %d3dmtl_so_pec_" + pid + " = load i32, i32* %d3dmtl_so_ec");
          out.push_back("  %d3dmtl_so_plt_" + pid + " = icmp ult i32 %d3dmtl_so_pec_" + pid + ", " + std::to_string(max_verts));
          out.push_back("  %d3dmtl_so_pv_" + pid + " = select i1 %d3dmtl_so_plt_" + pid + ", float " + trim_ws(sm[6]) + ", float 0x7FF8000000000000");
          out.push_back("  call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(sid) + ", i32 " + std::to_string(row) +
                        ", i8 " + std::to_string(col) + ", float %d3dmtl_so_pv_" + pid + ")");
          continue;
        }
      } else if (no_raster && std::regex_search(l, store_any_re)) {
        continue;
      } else if (std::regex_search(l, sm, stream_op_re)) {
        const std::string op = sm[1].str();
        const int st = std::stoi(sm[3]);
        const std::string id = std::to_string(uid++);
        if (op == "cutStream") {
          out.push_back("  %d3dmtl_so_cu0_" + id + " = load i32, i32* %d3dmtl_so_cut");
          out.push_back("  %d3dmtl_so_cu1_" + id + " = or i32 %d3dmtl_so_cu0_" + id + ", " + std::to_string(1 << st));
          out.push_back("  store i32 %d3dmtl_so_cu1_" + id + ", i32* %d3dmtl_so_cut");
          if (!no_raster && (uint32_t)st == rast_stream)
            out.push_back("  call void @dx.op.cutStream(i32 98, i8 0)");
          continue;
        }
        const bool is_and_cut = (op == "emitThenCutStream");
        out.push_back("  %d3dmtl_so_ec_" + id + " = load i32, i32* %d3dmtl_so_ec");
        out.push_back("  %d3dmtl_so_lt_" + id + " = icmp ult i32 %d3dmtl_so_ec_" + id + ", " + std::to_string(max_verts));
        out.push_back("  br i1 %d3dmtl_so_lt_" + id + ", label %d3dmtl_so_em_" + id + ", label %d3dmtl_so_en_" + id);
        out.push_back("d3dmtl_so_em_" + id + ":");
        out.push_back("  %d3dmtl_so_ec1_" + id + " = add i32 %d3dmtl_so_ec_" + id + ", 1");
        out.push_back("  store i32 %d3dmtl_so_ec1_" + id + ", i32* %d3dmtl_so_ec");
        out.push_back("  %d3dmtl_so_c0_" + id + " = load i32, i32* %d3dmtl_so_cut");
        out.push_back("  %d3dmtl_so_cb_" + id + " = lshr i32 %d3dmtl_so_c0_" + id + ", " + std::to_string(st));
        out.push_back("  %d3dmtl_so_cf_" + id + " = and i32 %d3dmtl_so_cb_" + id + ", 1");
        out.push_back("  %d3dmtl_so_t0_" + id + " = shl i32 %d3dmtl_so_cf_" + id + ", 2");
        out.push_back("  %d3dmtl_so_tg_" + id + " = or i32 %d3dmtl_so_t0_" + id + ", " + std::to_string((st & 3) | 8));
        if (is_and_cut)
          out.push_back("  %d3dmtl_so_c1_" + id + " = or i32 %d3dmtl_so_c0_" + id + ", " + std::to_string(1 << st));
        else
          out.push_back("  %d3dmtl_so_c1_" + id + " = and i32 %d3dmtl_so_c0_" + id + ", " + std::to_string(15 & ~(1 << st)));
        out.push_back("  store i32 %d3dmtl_so_c1_" + id + ", i32* %d3dmtl_so_cut");
        out.push_back("  br i1 %d3dmtl_so_inv_ok, label %d3dmtl_so_sw_" + id + ", label %d3dmtl_so_sr_" + id);
        out.push_back("d3dmtl_so_sw_" + id + ":");
        out.push_back("  %d3dmtl_so_vo_" + id + " = mul i32 %d3dmtl_so_ec_" + id + ", " + std::to_string(vtx_stride_b));
        out.push_back("  %d3dmtl_so_bo_" + id + " = add i32 %d3dmtl_so_inv_base, %d3dmtl_so_vo_" + id);
        out.push_back("  call void @dx.op.bufferStore.i32(i32 69, %dx.types.Handle %d3dmtl_so_u0, i32 %d3dmtl_so_bo_" + id +
                      ", i32 undef, i32 %d3dmtl_so_tg_" + id + ", i32 undef, i32 undef, i32 undef, i8 1)");
        if (st >= 0 && st < 4) {
          for (uint16_t w : stream_words_used[st]) {
            std::string wid = id + "_" + std::to_string(w);
            out.push_back("  %d3dmtl_so_wv_" + wid + " = load i32, i32* %d3dmtl_so_v_" + std::to_string(st) + "_" + std::to_string(w));
            out.push_back("  %d3dmtl_so_wo_" + wid + " = add i32 %d3dmtl_so_bo_" + id + ", " + std::to_string((1u + w) * 4u));
            out.push_back("  call void @dx.op.bufferStore.i32(i32 69, %dx.types.Handle %d3dmtl_so_u0, i32 %d3dmtl_so_wo_" + wid +
                          ", i32 undef, i32 %d3dmtl_so_wv_" + wid + ", i32 undef, i32 undef, i32 undef, i8 1)");
          }
        }
        out.push_back("  call void @dx.op.bufferStore.i32(i32 69, %dx.types.Handle %d3dmtl_so_u1, i32 %d3dmtl_so_cnt_off, i32 undef, i32 %d3dmtl_so_ec1_" +
                      id + ", i32 undef, i32 undef, i32 undef, i8 1)");
        out.push_back("  br label %d3dmtl_so_sr_" + id);
        out.push_back("d3dmtl_so_sr_" + id + ":");
        if (!no_raster && (uint32_t)st == rast_stream) {
          if (is_and_cut)
            out.push_back("  call void @dx.op.emitThenCutStream(i32 99, i8 0)");
          else
            out.push_back("  call void @dx.op.emitStream(i32 97, i8 0)");
        }
        out.push_back("  br label %d3dmtl_so_en_" + id);
        out.push_back("d3dmtl_so_en_" + id + ":");
        last_block[cur_orig] = "d3dmtl_so_en_" + id;
        continue;
      }
    }
    out.push_back(l);
  }
  if (!last_block.empty()) {
    for (std::string &l : out) {
      if (l.find(" = phi ") == std::string::npos) continue;
      for (auto &[orig, last] : last_block) {
        std::string f1 = ", %" + orig + " ]", t1 = ", %" + last + " ]";
        for (size_t at = 0; (at = l.find(f1, at)) != std::string::npos; at += t1.size()) l.replace(at, f1.size(), t1);
        std::string f2 = ", %" + orig + "]", t2 = ", %" + last + "]";
        for (size_t at = 0; (at = l.find(f2, at)) != std::string::npos; at += t2.size()) l.replace(at, f2.size(), t2);
      }
    }
  }

  std::string text;
  text.reserve(ir.size() + 4096);
  for (const std::string &l : out) { text += l; text += '\n'; }
  if (added_res && !updated_dx_res) {
    size_t ep_pos = text.find("!dx.entryPoints = ");
    if (ep_pos != std::string::npos) text.insert(ep_pos, "!dx.resources = !{" + new_res_ref + "}\n");
    else text += "!dx.resources = !{" + new_res_ref + "}\n";
  }
  for (const std::string &e : extra) { text += e; text += '\n'; }

  auto ensure_type = [&](const std::string &name, const std::string &decl) {
    if (text.find(name + " = type ") != std::string::npos) return;
    size_t at = text.find("\ndefine ");
    if (at == std::string::npos) at = text.find("define ");
    if (at != std::string::npos) text.insert(at == 0 ? 0 : at + 1, decl + "\n");
  };
  ensure_type("%dx.types.Handle", "%dx.types.Handle = type { i8* }");
  ensure_type("%dx.types.CBufRet.i32", "%dx.types.CBufRet.i32 = type { i32, i32, i32, i32 }");
  if (!sm66) {
    ensure_type(cb_ty_name, cb_ty_name + " = type { [64 x i8] }");
    ensure_type(uav_ty_name, uav_ty_name + " = type { i32 }");
  } else {
    ensure_type("%dx.types.ResBind", "%dx.types.ResBind = type { i32, i32, i32, i8 }");
    ensure_type("%dx.types.ResourceProperties", "%dx.types.ResourceProperties = type { i32, i32 }");
  }

  int max_attr = 10;
  static const std::regex attr_re(R"(attributes #(\d+) =)");
  for (auto it = std::sregex_iterator(text.begin(), text.end(), attr_re); it != std::sregex_iterator(); ++it)
    max_attr = std::max(max_attr, std::stoi((*it)[1]));
  const std::string a_rw = "#" + std::to_string(max_attr + 1);
  const std::string a_ro = "#" + std::to_string(max_attr + 2);
  const std::string a_rn = "#" + std::to_string(max_attr + 3);
  bool need_rw = false, need_ro = false, need_rn = false;
  std::string decls;
  auto ensure_decl = [&](const char *needle, const std::string &line, bool &flag, const std::string &attr) {
    if (text.find(needle) == std::string::npos) { decls += line + " " + attr + "\n"; flag = true; }
  };
  ensure_decl("declare i32 @dx.op.loadInput.i32(", "declare i32 @dx.op.loadInput.i32(i32, i32, i32, i8, i32)", need_rn, a_rn);
  if (!args->list_pid_vpp)
    ensure_decl("declare i32 @dx.op.primitiveID.i32(", "declare i32 @dx.op.primitiveID.i32(i32)", need_rn, a_rn);
  if (gs_inst_count > 1)
    ensure_decl("declare i32 @dx.op.gsInstanceID.i32(", "declare i32 @dx.op.gsInstanceID.i32(i32)", need_rn, a_rn);
  ensure_decl("declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(", "declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32, %dx.types.Handle, i32)", need_ro, a_ro);
  ensure_decl("declare void @dx.op.bufferStore.i32(", "declare void @dx.op.bufferStore.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i8)", need_rw, a_rw);
  if (sm66) {
    ensure_decl("declare %dx.types.Handle @dx.op.createHandleFromBinding(", "declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1)", need_rn, a_rn);
    ensure_decl("declare %dx.types.Handle @dx.op.annotateHandle(", "declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties)", need_rn, a_rn);
  } else {
    ensure_decl("declare %dx.types.Handle @dx.op.createHandle(", "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1)", need_ro, a_ro);
  }
  if (!decls.empty()) {
    std::string attrs;
    if (need_rw) attrs += "attributes " + a_rw + " = { nounwind }\n";
    if (need_ro) attrs += "attributes " + a_ro + " = { nounwind readonly }\n";
    if (need_rn) attrs += "attributes " + a_rn + " = { nounwind readnone }\n";
    size_t at = text.find("\nattributes ");
    if (at == std::string::npos) at = text.find("\n!");
    if (at != std::string::npos) text.insert(at + 1, decls + attrs);
  }
  ir.swap(text);
  return 1;
}

}

bool dxil_vs_forward_instance_id(const void *code, size_t size, std::vector<uint8_t> *out,
                                 int *out_row, std::string &err, bool fwd_vid) {
  int row = 0;
  g_vs_out_row = &row;
  g_vs_fwd_vid = fwd_vid;
  int replaced = 0;
  bool ok = dxil_transform_ir(code, size, out, &replaced, err, rw_vs_fwd_iid, "D3D12MTL_DUMP_SO_VS");
  g_vs_out_row = nullptr;
  g_vs_fwd_vid = false;
  if (ok && out_row) *out_row = row;
  return ok && replaced > 0;
}

bool dxil_so_gs_rewrite(const void *code, size_t size, const d3dmtl_so_entry *entries, uint32_t num_entries,
                        const uint32_t strides[D3DMTL_MAX_SO_SLOTS], uint32_t rasterized_stream,
                        int vs_iid_row, SoGsPlan *out_plan, std::vector<uint8_t> *out, std::string &err,
                        uint32_t list_pid_vpp) {
  SoGsArgs a{entries, num_entries, strides, rasterized_stream, vs_iid_row, out_plan, list_pid_vpp};
  g_gs_args = &a;
  int replaced = 0;
  bool ok = dxil_transform_ir(code, size, out, &replaced, err, rw_so_gs, "D3D12MTL_DUMP_SO_GS");
  g_gs_args = nullptr;
  return ok && replaced > 0;
}

}
