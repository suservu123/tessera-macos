#include "dxil_tess_ref.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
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

namespace {

std::vector<std::string> split_tr_lines(const std::string &s) {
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

std::string join_tr_lines(const std::vector<std::string> &v) {
  size_t n = 0;
  for (const auto &l : v) n += l.size() + 1;
  std::string out;
  out.reserve(n);
  for (size_t i = 0; i < v.size(); i++) {
    out += v[i];
    if (i + 1 < v.size()) out.push_back('\n');
  }
  return out;
}

std::string trim_tr(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_tr_md(const std::string &body) {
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
        fields.push_back(trim_tr(body.substr(start, i - start)));
        start = i + 1;
      }
    }
  }
  if (start <= body.size()) {
    std::string tail = trim_tr(body.substr(start));
    if (!tail.empty()) fields.push_back(std::move(tail));
  }
  return fields;
}

std::string join_tr_md(const std::vector<std::string> &fields) {
  std::string r;
  for (size_t i = 0; i < fields.size(); i++) {
    if (i) r += ", ";
    r += fields[i];
  }
  return r;
}

int parse_tr_ref(const std::string &s) {
  size_t p = s.find('!');
  if (p == std::string::npos || p + 1 >= s.size() || !std::isdigit((unsigned char)s[p + 1])) return -1;
  return std::atoi(s.c_str() + p + 1);
}

int parse_tr_int(const std::string &s, int def = 0) {
  size_t p = s.find_last_of(' ');
  const char *c = (p == std::string::npos) ? s.c_str() : s.c_str() + p + 1;
  if ((*c >= '0' && *c <= '9') || *c == '-') return std::atoi(c);
  return def;
}

float parse_tr_float(const std::string &s, float def = 64.0f) {
  size_t p = s.find_last_of(' ');
  std::string tok = trim_tr((p == std::string::npos) ? s : s.substr(p + 1));
  if (tok.size() > 2 && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X')) {
    uint64_t bits = std::strtoull(tok.c_str() + 2, nullptr, 16);
    double d = 0.0;
    std::memcpy(&d, &bits, 8);
    return (float)d;
  }
  char *end = nullptr;
  float f = std::strtof(tok.c_str(), &end);
  if (end && end != tok.c_str() && std::isfinite(f)) return f;
  return def;
}

struct TrMd {
  std::map<int, std::string> body;
  std::map<int, size_t> line;
  int max_id = 0;
  int ep_id = -1;
  int sm_id = -1;
  int ver_id = -1;
  int res_root_id = -1;
  int sigs_id = -1;
  int prop_id = -1;
  int dxil_maj = 1, dxil_min = 0;
  bool is_sm66 = false;
  std::string entry_fn;
};

bool parse_tr_md(const std::vector<std::string> &lines, TrMd &m, bool allow_null_ep = false) {
  static const std::regex node_re(R"(^!(\d+)\s*=\s*!\{(.*)\}\s*$)");
  static const std::regex ep_re(R"(^!dx\.entryPoints\s*=\s*!\{!(\d+)\})");
  static const std::regex sm_re(R"(^!dx\.shaderModel\s*=\s*!\{!(\d+)\})");
  static const std::regex ver_re(R"(^!dx\.version\s*=\s*!\{!(\d+)\})");
  static const std::regex res_re(R"(^!dx\.resources\s*=\s*!\{!(\d+)\})");
  for (size_t i = 0; i < lines.size(); i++) {
    const auto &l = lines[i];
    std::smatch sm;
    if (l.rfind("!dx.entryPoints", 0) == 0 && std::regex_search(l, sm, ep_re)) m.ep_id = std::atoi(sm[1].str().c_str());
    else if (l.rfind("!dx.shaderModel", 0) == 0 && std::regex_search(l, sm, sm_re)) m.sm_id = std::atoi(sm[1].str().c_str());
    else if (l.rfind("!dx.version", 0) == 0 && std::regex_search(l, sm, ver_re)) m.ver_id = std::atoi(sm[1].str().c_str());
    else if (l.rfind("!dx.resources", 0) == 0 && std::regex_search(l, sm, res_re)) m.res_root_id = std::atoi(sm[1].str().c_str());
    else if (!l.empty() && l[0] == '!' && std::regex_match(l, sm, node_re)) {
      int id = std::atoi(sm[1].str().c_str());
      if (id > m.max_id) m.max_id = id;
      m.body[id] = sm[2].str();
      m.line[id] = i;
    }
  }
  if (m.ver_id >= 0 && m.body.count(m.ver_id)) {
    auto vf = split_tr_md(m.body[m.ver_id]);
    if (vf.size() >= 2) {
      m.dxil_maj = parse_tr_int(vf[0], 1);
      m.dxil_min = parse_tr_int(vf[1], 0);
      m.is_sm66 = (m.dxil_maj > 1 || m.dxil_min >= 6);
    }
  }
  if (m.ep_id < 0 || !m.body.count(m.ep_id)) return false;
  auto epf = split_tr_md(m.body[m.ep_id]);
  if (epf.size() < 5) return false;
  size_t at = epf[0].find('@');
  if (at != std::string::npos) {
    size_t end = epf[0].find_first_of(" \t,)", at + 1);
    m.entry_fn = epf[0].substr(at, end == std::string::npos ? std::string::npos : end - at);
  }
  m.sigs_id = parse_tr_ref(epf[2]);
  if (m.res_root_id < 0) m.res_root_id = parse_tr_ref(epf[3]);
  m.prop_id = parse_tr_ref(epf[4]);
  return (allow_null_ep || !m.entry_fn.empty()) && m.sigs_id >= 0 && m.body.count(m.sigs_id);
}

struct TrSigElem {
  int md_id = -1;
  int sig_id = -1;
  std::string name;
  int comp_type = 0;
  int sysval = 0;
  int sem_idx_base = 0;
  std::vector<int> sem_indices;
  int interp = 0;
  int rows = 1;
  int cols = 1;
  int start_row = -1;
  int start_col = -1;
  std::vector<std::string> fields;
};

std::vector<TrSigElem> parse_tr_sig_list(const TrMd &m, int list_id) {
  std::vector<TrSigElem> res;
  if (list_id < 0 || !m.body.count(list_id)) return res;
  for (const auto &tok : split_tr_md(m.body.at(list_id))) {
    int id = parse_tr_ref(tok);
    if (id < 0 || !m.body.count(id)) continue;
    auto f = split_tr_md(m.body.at(id));
    if (f.size() < 10) continue;
    TrSigElem e;
    e.md_id = id;
    e.sig_id = parse_tr_int(f[0], -1);
    e.name = f[1];
    e.comp_type = parse_tr_int(f[2], 0);
    e.sysval = parse_tr_int(f[3], 0);
    int sid_md = parse_tr_ref(f[4]);
    if (sid_md >= 0 && m.body.count(sid_md)) {
      auto sf = split_tr_md(m.body.at(sid_md));
      if (!sf.empty()) {
        e.sem_idx_base = parse_tr_int(sf[0], 0);
        for (const auto &s : sf) e.sem_indices.push_back(parse_tr_int(s, 0));
      }
    }
    e.interp = parse_tr_int(f[5], 0);
    e.rows = parse_tr_int(f[6], 1);
    e.cols = parse_tr_int(f[7], 1);
    e.start_row = parse_tr_int(f[8], -1);
    e.start_col = parse_tr_int(f[9], -1);
    e.fields = std::move(f);
    res.push_back(std::move(e));
  }
  return res;
}

bool ir_has_unsupported_ops(const std::string &ir) {
  if (ir.find("@dx.op.wave") != std::string::npos) return true;
  if (ir.find("@dx.op.quad") != std::string::npos) return true;
  return false;
}

int max_tr_attr_id(const std::vector<std::string> &lines) {
  static const std::regex re(R"(^attributes\s+#(\d+)\s*=)");
  int mx = 0;
  for (const auto &l : lines) {
    std::smatch sm;
    if (l.rfind("attributes ", 0) == 0 && std::regex_search(l, sm, re)) {
      mx = std::max(mx, std::atoi(sm[1].str().c_str()));
    }
  }
  return mx;
}

void add_tr_type(std::string &text, const std::string &decl, const std::string &name) {
  if (text.find(name + " = type") != std::string::npos) return;
  size_t at = text.find("\n%");
  if (at == std::string::npos) at = text.find("\ndefine ");
  if (at != std::string::npos) text.insert(at + 1, decl + "\n");
}

void fix_tr_phis(std::vector<std::string> &out, size_t start_idx, const std::string &old_blk, const std::string &new_blk) {
  const char *sufs[2] = {" ]", "]"};
  for (size_t i = start_idx; i < out.size(); i++) {
    if (out[i].find(" = phi ") == std::string::npos) continue;
    for (const char *suf : sufs) {
      std::string needle = ", %" + old_blk + suf;
      std::string repl = ", %" + new_blk + suf;
      size_t pos = 0;
      while ((pos = out[i].find(needle, pos)) != std::string::npos) {
        out[i].replace(pos, needle.size(), repl);
        pos += repl.size();
      }
    }
  }
}

struct AddedResIds {
  uint32_t cb_rid = 0;
  uint32_t srv_rid[4] = {};
  uint32_t uav_rid[4] = {};
  bool added_res_root = false;
  std::string new_res_ref;
};

AddedResIds inject_tess_resources(std::vector<std::string> &lines, TrMd &md,
                                  int &next_md, std::vector<std::string> &new_md,
                                  bool want_cb, int num_srvs, int num_uavs, bool use_as2) {
  AddedResIds r{};
  int srv_list_id = -1, uav_list_id = -1, cb_list_id = -1;
  std::string srv_slot = "null", uav_slot = "null", cb_slot = "null", smp_slot = "null";
  uint32_t srv_count = 0, uav_count = 0, cb_count = 0;
  if (md.res_root_id >= 0 && md.body.count(md.res_root_id)) {
    auto rf = split_tr_md(md.body[md.res_root_id]);
    if (rf.size() >= 4) {
      srv_slot = rf[0]; uav_slot = rf[1]; cb_slot = rf[2]; smp_slot = rf[3];
      srv_list_id = parse_tr_ref(rf[0]);
      uav_list_id = parse_tr_ref(rf[1]);
      cb_list_id = parse_tr_ref(rf[2]);
      if (srv_list_id >= 0 && md.body.count(srv_list_id)) srv_count = (uint32_t)split_tr_md(md.body[srv_list_id]).size();
      if (uav_list_id >= 0 && md.body.count(uav_list_id)) uav_count = (uint32_t)split_tr_md(md.body[uav_list_id]).size();
      if (cb_list_id >= 0 && md.body.count(cb_list_id)) cb_count = (uint32_t)split_tr_md(md.body[cb_list_id]).size();
    }
  }
  const std::string cb_ptr = use_as2 ? " addrspace(2)* undef" : "* undef";
  std::vector<std::string> add_srvs, add_uavs;
  for (int i = 0; i < num_srvs; i++) {
    r.srv_rid[i] = srv_count++;
    int id = next_md++;
    new_md.push_back("!" + std::to_string(id) + " = !{i32 " + std::to_string(r.srv_rid[i]) +
                     ", %dx.types.d3dmtl_tr_raw* undef, !\"D3DMTL_TR_T" + std::to_string(i) + "\", i32 " +
                     std::to_string(kTessRefSpace) + ", i32 " + std::to_string(i) + ", i32 1, i32 11, i32 0, null}");
    add_srvs.push_back("!" + std::to_string(id));
  }
  for (int i = 0; i < num_uavs; i++) {
    r.uav_rid[i] = uav_count++;
    int id = next_md++;
    new_md.push_back("!" + std::to_string(id) + " = !{i32 " + std::to_string(r.uav_rid[i]) +
                     ", %dx.types.d3dmtl_tr_rw* undef, !\"D3DMTL_TR_U" + std::to_string(i) + "\", i32 " +
                     std::to_string(kTessRefSpace) + ", i32 " + std::to_string(i) +
                     ", i32 1, i32 11, i1 false, i1 false, i1 false, null}");
    add_uavs.push_back("!" + std::to_string(id));
  }
  int cb_node_id = -1;
  if (want_cb) {
    r.cb_rid = cb_count++;
    cb_node_id = next_md++;
    new_md.push_back("!" + std::to_string(cb_node_id) + " = !{i32 " + std::to_string(r.cb_rid) +
                     ", %dx.types.d3dmtl_tr_cb" + cb_ptr + ", !\"D3DMTL_TR_CB\", i32 " +
                     std::to_string(kTessRefSpace) + ", i32 0, i32 1, i32 128, null}");
  }
  if (!add_srvs.empty()) {
    if (srv_list_id >= 0 && md.body.count(srv_list_id)) {
      std::string &sl = lines[md.line[srv_list_id]];
      std::string ins;
      for (const auto &s : add_srvs) ins += ", " + s;
      sl.insert(sl.rfind('}'), ins);
    } else {
      int nl = next_md++;
      new_md.push_back("!" + std::to_string(nl) + " = !{" + join_tr_md(add_srvs) + "}");
      srv_slot = "!" + std::to_string(nl);
    }
  }
  if (!add_uavs.empty()) {
    if (uav_list_id >= 0 && md.body.count(uav_list_id)) {
      std::string &ul = lines[md.line[uav_list_id]];
      std::string ins;
      for (const auto &s : add_uavs) ins += ", " + s;
      ul.insert(ul.rfind('}'), ins);
    } else {
      int nl = next_md++;
      new_md.push_back("!" + std::to_string(nl) + " = !{" + join_tr_md(add_uavs) + "}");
      uav_slot = "!" + std::to_string(nl);
    }
  }
  if (cb_node_id >= 0) {
    if (cb_list_id >= 0 && md.body.count(cb_list_id)) {
      std::string &cl = lines[md.line[cb_list_id]];
      cl.insert(cl.rfind('}'), ", !" + std::to_string(cb_node_id));
    } else {
      int nl = next_md++;
      new_md.push_back("!" + std::to_string(nl) + " = !{!" + std::to_string(cb_node_id) + "}");
      cb_slot = "!" + std::to_string(nl);
    }
  }
  if (md.res_root_id >= 0 && md.body.count(md.res_root_id)) {
    lines[md.line[md.res_root_id]] = "!" + std::to_string(md.res_root_id) + " = !{" + srv_slot + ", " + uav_slot +
                                     ", " + cb_slot + ", " + smp_slot + "}";
  } else {
    int nr = next_md++;
    new_md.push_back("!" + std::to_string(nr) + " = !{" + srv_slot + ", " + uav_slot + ", " + cb_slot + ", " + smp_slot + "}");
    r.new_res_ref = "!" + std::to_string(nr);
    r.added_res_root = true;
    auto epf = split_tr_md(md.body[md.ep_id]);
    if (epf.size() >= 4) {
      epf[3] = r.new_res_ref;
      lines[md.line[md.ep_id]] = "!" + std::to_string(md.ep_id) + " = !{" + join_tr_md(epf) + "}";
    }
  }
  return r;
}

void emit_handle_init(std::vector<std::string> &out, bool is_sm66, const std::string &var,
                      uint8_t cls, uint32_t rid, uint32_t reg, uint32_t prop0, uint32_t prop1) {
  if (is_sm66) {
    out.push_back("  " + var + "b = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 " +
                  std::to_string(reg) + ", i32 " + std::to_string(reg) + ", i32 " + std::to_string(kTessRefSpace) +
                  ", i8 " + std::to_string(cls) + " }, i32 " + std::to_string(reg) + ", i1 false)");
    out.push_back("  " + var + " = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle " + var +
                  "b, %dx.types.ResourceProperties { i32 " + std::to_string(prop0) + ", i32 " + std::to_string(prop1) + " })");
  } else {
    out.push_back("  " + var + " = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 " + std::to_string(cls) +
                  ", i32 " + std::to_string(rid) + ", i32 " + std::to_string(reg) + ", i1 false)");
  }
}

void emit_store_dword_val(std::vector<std::string> &out, const std::string &ind, const std::string &p,
                          const std::string &uav_h, const std::string &byte_off,
                          const std::string &ty, const std::string &val) {
  std::string w = val;
  if (ty == "float") {
    out.push_back(ind + p + "bc = bitcast float " + val + " to i32");
    w = p + "bc";
  } else if (ty == "half") {
    out.push_back(ind + p + "b16 = bitcast half " + val + " to i16");
    out.push_back(ind + p + "bc = zext i16 " + p + "b16 to i32");
    w = p + "bc";
  } else if (ty == "i16") {
    out.push_back(ind + p + "bc = zext i16 " + val + " to i32");
    w = p + "bc";
  } else if (ty == "i1") {
    out.push_back(ind + p + "bc = zext i1 " + val + " to i32");
    w = p + "bc";
  }
  out.push_back(ind + "call void @dx.op.bufferStore.i32(i32 69, %dx.types.Handle " + uav_h +
                ", i32 " + byte_off + ", i32 undef, i32 " + w + ", i32 undef, i32 undef, i32 undef, i8 1)");
}

void emit_extract_dword_val(std::vector<std::string> &out, const std::string &ind, const std::string &p,
                            const std::string &rr, uint32_t lane,
                            const std::string &ty, const std::string &dst) {
  if (ty == "i32") {
    out.push_back(ind + dst + " = extractvalue %dx.types.ResRet.i32 " + rr + ", " + std::to_string(lane));
  } else {
    out.push_back(ind + p + "w = extractvalue %dx.types.ResRet.i32 " + rr + ", " + std::to_string(lane));
    if (ty == "float") {
      out.push_back(ind + dst + " = bitcast i32 " + p + "w to float");
    } else if (ty == "half") {
      out.push_back(ind + p + "h16 = trunc i32 " + p + "w to i16");
      out.push_back(ind + dst + " = bitcast i16 " + p + "h16 to half");
    } else if (ty == "i16") {
      out.push_back(ind + dst + " = trunc i32 " + p + "w to i16");
    } else if (ty == "i1") {
      out.push_back(ind + dst + " = icmp ne i32 " + p + "w, 0");
    } else {
      out.push_back(ind + dst + " = add i32 0, " + p + "w");
    }
  }
}

void emit_load_dword_val(std::vector<std::string> &out, const std::string &ind, const std::string &p,
                         const std::string &res_h, const std::string &byte_off,
                         const std::string &ty, const std::string &dst) {
  out.push_back(ind + p + "rr = call %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32 68, %dx.types.Handle " + res_h +
                ", i32 " + byte_off + ", i32 undef)");
  emit_extract_dword_val(out, ind, p, p + "rr", 0u, ty, dst);
}

std::string emit_slot_dwords(std::vector<std::string> &out, const std::string &ind, const std::string &p,
                             int base_slot, const std::string &row_str, int col) {
  std::string rs = trim_tr(row_str);
  bool is_const = !rs.empty() && std::all_of(rs.begin(), rs.end(), [](unsigned char c) { return std::isdigit(c); });
  if (is_const) {
    int r = std::atoi(rs.c_str());
    return std::to_string(base_slot + r * 4 + col);
  }
  out.push_back(ind + p + "r4 = shl i32 " + rs + ", 2");
  out.push_back(ind + p + "sl = add i32 " + p + "r4, " + std::to_string(base_slot + col));
  return p + "sl";
}

void finalize_cs_decls(std::string &text, bool is_sm66, bool need_cb, bool need_bload, bool need_bstore,
                       bool need_tid, bool need_gid, bool need_gtid) {
  add_tr_type(text, "%dx.types.Handle = type { i8* }", "%dx.types.Handle");
  if (need_bload) add_tr_type(text, "%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }", "%dx.types.ResRet.i32");
  if (need_cb) {
    add_tr_type(text, "%dx.types.CBufRet.i32 = type { i32, i32, i32, i32 }", "%dx.types.CBufRet.i32");
    add_tr_type(text, "%dx.types.d3dmtl_tr_cb = type { [8 x <4 x i32>] }", "%dx.types.d3dmtl_tr_cb");
  }
  add_tr_type(text, "%dx.types.d3dmtl_tr_raw = type { i32 }", "%dx.types.d3dmtl_tr_raw");
  add_tr_type(text, "%dx.types.d3dmtl_tr_rw = type { i32 }", "%dx.types.d3dmtl_tr_rw");
  if (is_sm66) {
    add_tr_type(text, "%dx.types.ResBind = type { i32, i32, i32, i8 }", "%dx.types.ResBind");
    add_tr_type(text, "%dx.types.ResourceProperties = type { i32, i32 }", "%dx.types.ResourceProperties");
  }
  auto lines = split_tr_lines(text);
  int ma = max_tr_attr_id(lines) + 10;
  std::string a_ro = "#" + std::to_string(ma + 1);
  std::string a_rn = "#" + std::to_string(ma + 2);
  std::string a_nw = "#" + std::to_string(ma + 3);
  std::string decls;
  if (!is_sm66 && text.find("declare %dx.types.Handle @dx.op.createHandle(") == std::string::npos)
    decls += "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) " + a_ro + "\n";
  if (is_sm66 && text.find("declare %dx.types.Handle @dx.op.createHandleFromBinding(") == std::string::npos)
    decls += "declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) " + a_rn + "\n";
  if (is_sm66 && text.find("declare %dx.types.Handle @dx.op.annotateHandle(") == std::string::npos)
    decls += "declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) " + a_rn + "\n";
  if (need_cb && text.find("declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(") == std::string::npos)
    decls += "declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32, %dx.types.Handle, i32) " + a_ro + "\n";
  if (need_bload && text.find("declare %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(") == std::string::npos)
    decls += "declare %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32, %dx.types.Handle, i32, i32) " + a_ro + "\n";
  if (need_bstore && text.find("declare void @dx.op.bufferStore.i32(") == std::string::npos)
    decls += "declare void @dx.op.bufferStore.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i8) " + a_nw + "\n";
  if (need_tid && text.find("declare i32 @dx.op.threadId.i32(") == std::string::npos)
    decls += "declare i32 @dx.op.threadId.i32(i32, i32) " + a_rn + "\n";
  if (need_gid && text.find("declare i32 @dx.op.groupId.i32(") == std::string::npos)
    decls += "declare i32 @dx.op.groupId.i32(i32, i32) " + a_rn + "\n";
  if (need_gtid && text.find("declare i32 @dx.op.threadIdInGroup.i32(") == std::string::npos)
    decls += "declare i32 @dx.op.threadIdInGroup.i32(i32, i32) " + a_rn + "\n";
  if (!decls.empty()) {
    size_t at = text.find("\ndeclare ");
    if (at == std::string::npos) at = text.find("\nattributes ");
    if (at == std::string::npos) at = text.find("\n!");
    if (at != std::string::npos) text.insert(at + 1, decls);
    else text += "\n" + decls;
  }
  text += "\nattributes " + a_ro + " = { nounwind readonly }\n";
  text += "attributes " + a_rn + " = { nounwind readnone }\n";
  text += "attributes " + a_nw + " = { nounwind }\n";
}

void set_cs_shader_model_and_props(std::vector<std::string> &lines, TrMd &md,
                                   int &next_md, std::vector<std::string> &new_md,
                                   const std::string &fn_name, uint32_t tx, uint32_t ty, uint32_t tz,
                                   const std::string &new_res_ref, bool added_res_root) {
  if (md.sm_id >= 0 && md.body.count(md.sm_id)) {
    auto smf = split_tr_md(md.body[md.sm_id]);
    if (smf.size() >= 3) {
      smf[0] = "!\"cs\"";
      lines[md.line[md.sm_id]] = "!" + std::to_string(md.sm_id) + " = !{" + join_tr_md(smf) + "}";
    }
  }
  int nt_id = next_md++;
  new_md.push_back("!" + std::to_string(nt_id) + " = !{i32 " + std::to_string(tx) + ", i32 " +
                   std::to_string(ty) + ", i32 " + std::to_string(tz) + "}");
  std::vector<std::string> new_props;
  if (md.prop_id >= 0 && md.body.count(md.prop_id)) {
    auto pf = split_tr_md(md.body[md.prop_id]);
    for (size_t i = 0; i + 1 < pf.size(); i += 2) {
      int tag = parse_tr_int(pf[i], -1);
      if (tag == 0) {
        new_props.push_back(pf[i]);
        new_props.push_back(pf[i + 1]);
      }
    }
  }
  new_props.push_back("i32 4");
  new_props.push_back("!" + std::to_string(nt_id));
  int prop_nid = next_md++;
  new_md.push_back("!" + std::to_string(prop_nid) + " = !{" + join_tr_md(new_props) + "}");
  auto epf = split_tr_md(md.body[md.ep_id]);
  if (epf.size() >= 5) {
    std::string raw_nm = fn_name;
    if (!raw_nm.empty() && raw_nm[0] == '@') raw_nm = raw_nm.substr(1);
    epf[0] = "void ()* " + fn_name;
    epf[1] = "!\"" + raw_nm + "\"";
    epf[2] = "null";
    if (added_res_root) epf[3] = new_res_ref;
    epf[4] = "!" + std::to_string(prop_nid);
    lines[md.line[md.ep_id]] = "!" + std::to_string(md.ep_id) + " = !{" + join_tr_md(epf) + "}";
  }
  for (auto &l : lines) {
    if (l.rfind("!dx.viewIdState", 0) == 0) l.clear();
  }
}

void strip_function_def(std::vector<std::string> &lines, const std::string &fn_name) {
  std::vector<std::string> out;
  out.reserve(lines.size());
  const std::string ref_tok = "void ()* " + fn_name;
  bool skipping = false;
  for (auto l : lines) {
    if (!skipping && l.rfind("define ", 0) == 0 && l.find(fn_name + "(") != std::string::npos) {
      skipping = true;
      continue;
    }
    if (skipping) {
      if (l == "}") skipping = false;
      continue;
    }
    if (!l.empty() && l[0] == '!') {
      size_t pos = l.find(ref_tok);
      if (pos != std::string::npos) l.replace(pos, ref_tok.size(), "null");
    }
    out.push_back(std::move(l));
  }
  lines.swap(out);
}

struct LowerCtx {
  TessRefPlan plan;
  std::string hs_cp_fn;
  std::string hs_pc_fn;
  bool need_pid = false;
  bool gs_has_pid = false;
  bool fail = false;
  std::string why;
};

thread_local LowerCtx *g_tr_ctx = nullptr;

int inspect_gs_pid_ir(std::string &ir, std::string &) {
  if (ir.find("@dx.op.primitiveID.i32(") != std::string::npos) g_tr_ctx->gs_has_pid = true;
  return 0;
}

int inspect_hs_ir(std::string &ir, std::string &err) {
  if (ir_has_unsupported_ops(ir)) { err = "unsupported wave/quad op in HS"; g_tr_ctx->fail = true; return 0; }
  auto lines = split_tr_lines(ir);
  TrMd md;
  if (!parse_tr_md(lines, md, true)) { err = "bad HS metadata"; g_tr_ctx->fail = true; return 0; }
  if (md.prop_id < 0 || !md.body.count(md.prop_id)) { err = "no HS props"; g_tr_ctx->fail = true; return 0; }
  auto pf = split_tr_md(md.body[md.prop_id]);
  int hs_p = -1;
  for (size_t i = 0; i + 1 < pf.size(); i += 2) {
    if (parse_tr_int(pf[i], -1) == 3) { hs_p = parse_tr_ref(pf[i + 1]); break; }
  }
  if (hs_p < 0 || !md.body.count(hs_p)) { err = "no HS tag 3 prop"; g_tr_ctx->fail = true; return 0; }
  auto hf = split_tr_md(md.body[hs_p]);
  if (hf.size() < 7) { err = "short HS prop"; g_tr_ctx->fail = true; return 0; }
  size_t at = hf[0].find('@');
  if (at == std::string::npos) { err = "no PC func in HS"; g_tr_ctx->fail = true; return 0; }
  size_t end = hf[0].find_first_of(" \t,)", at + 1);
  g_tr_ctx->hs_cp_fn = md.entry_fn;
  g_tr_ctx->plan.pass_through_hs = md.entry_fn.empty();
  g_tr_ctx->hs_pc_fn = hf[0].substr(at, end == std::string::npos ? std::string::npos : end - at);
  g_tr_ctx->plan.in_cp = (uint32_t)std::max(1, parse_tr_int(hf[1], 1));
  g_tr_ctx->plan.out_cp = (uint32_t)std::max(1, parse_tr_int(hf[2], 1));
  g_tr_ctx->plan.domain = (uint32_t)parse_tr_int(hf[3], 0);
  g_tr_ctx->plan.partitioning = (uint32_t)parse_tr_int(hf[4], 0);
  g_tr_ctx->plan.output_prim = (uint32_t)parse_tr_int(hf[5], 0);
  float mf = parse_tr_float(hf[6], 64.0f);
  if (!(mf > 0.0f)) mf = 64.0f;
  g_tr_ctx->plan.max_tess_factor = mf;
  if (g_tr_ctx->plan.domain < 1u || g_tr_ctx->plan.domain > 3u ||
      g_tr_ctx->plan.partitioning < 1u || g_tr_ctx->plan.partitioning > 4u ||
      g_tr_ctx->plan.output_prim < 1u || g_tr_ctx->plan.output_prim > 4u) {
    err = "unsupported HS domain/part/prim";
    g_tr_ctx->fail = true;
    return 0;
  }
  g_tr_ctx->plan.corners_per_prim = g_tr_ctx->plan.output_prim == 1u ? 1u
                                  : g_tr_ctx->plan.output_prim == 2u ? 2u : 3u;
  auto sigs = split_tr_md(md.body[md.sigs_id]);
  if (sigs.size() < 3) { err = "HS sigs < 3"; g_tr_ctx->fail = true; return 0; }
  auto in_e = parse_tr_sig_list(md, parse_tr_ref(sigs[0]));
  auto out_e = parse_tr_sig_list(md, parse_tr_ref(sigs[1]));
  auto pc_e = parse_tr_sig_list(md, parse_tr_ref(sigs[2]));
  uint32_t vs_rows = 1, cp_rows = 1, pc_extra_rows = 0;
  for (const auto &e : in_e) if (e.start_row >= 0) vs_rows = std::max<uint32_t>(vs_rows, (uint32_t)(e.start_row + e.rows));
  for (const auto &e : out_e) if (e.start_row >= 0) cp_rows = std::max<uint32_t>(cp_rows, (uint32_t)(e.start_row + e.rows));
  for (const auto &e : pc_e) {
    if (e.sysval != 25 && e.sysval != 26 && e.start_row >= 0)
      pc_extra_rows = std::max<uint32_t>(pc_extra_rows, (uint32_t)(e.start_row + e.rows));
  }
  g_tr_ctx->plan.vs_stride_dwords = vs_rows * 4u;
  g_tr_ctx->plan.cp_stride_dwords = cp_rows * 4u;
  g_tr_ctx->plan.pc_stride_dwords = 8u + pc_extra_rows * 4u;
  return 0;
}

int rewrite_vs_to_cs_ir(std::string &ir, std::string &err) {
  if (ir_has_unsupported_ops(ir)) { err = "unsupported wave/quad op in VS"; g_tr_ctx->fail = true; return 0; }
  auto lines = split_tr_lines(ir);
  TrMd md;
  if (!parse_tr_md(lines, md)) { err = "bad VS metadata"; g_tr_ctx->fail = true; return 0; }
  auto sigs = split_tr_md(md.body[md.sigs_id]);
  if (sigs.size() < 2) { err = "VS sigs < 2"; g_tr_ctx->fail = true; return 0; }
  auto in_e = parse_tr_sig_list(md, parse_tr_ref(sigs[0]));
  auto out_e = parse_tr_sig_list(md, parse_tr_ref(sigs[1]));

  std::map<int, int> in_sysval;
  for (const auto &e : in_e) {
    if (e.sysval != 1 && e.sysval != 2) {
      err = "VS uses IA vertex input";
      g_tr_ctx->fail = true;
      return 0;
    }
    in_sysval[e.sig_id] = e.sysval;
  }
  std::map<int, TrSigElem> out_map;
  uint32_t vs_rows = g_tr_ctx->plan.vs_stride_dwords / 4u;
  for (const auto &e : out_e) {
    out_map[e.sig_id] = e;
    if (e.start_row >= 0) vs_rows = std::max<uint32_t>(vs_rows, (uint32_t)(e.start_row + e.rows));
  }
  g_tr_ctx->plan.vs_stride_dwords = std::max<uint32_t>(4u, vs_rows * 4u);

  int next_md = md.max_id + 1;
  std::vector<std::string> new_md;
  const bool use_as2 = ir.find("addrspace(2)* undef") != std::string::npos;
  AddedResIds rids = inject_tess_resources(lines, md, next_md, new_md, true, 1, 1, use_as2);
  set_cs_shader_model_and_props(lines, md, next_md, new_md, md.entry_fn, 64, 1, 1, rids.new_res_ref, rids.added_res_root);

  static const std::regex ld_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+(float|i32|half|i16|i1)\s+@dx\.op\.loadInput\.([fi]\d+)\(i32\s+4,\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i8\s+(\d+),\s*i32\s+([^)]+)\).*$)");
  static const std::regex st_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.storeOutput\.([fi]\d+)\(i32\s+5,\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i8\s+(\d+),\s*(float|i32|half|i16|i1)\s+([^)]+)\).*$)");

  std::vector<std::string> out;
  out.reserve(lines.size() + 96);
  bool in_entry = false, prolog_done = false;
  size_t entry_out_start = 0;
  std::string entry_lbl = "0";
  int uid = 0;
  const uint32_t stride_d = g_tr_ctx->plan.vs_stride_dwords;

  for (const auto &l : lines) {
    if (l.rfind("declare ", 0) == 0 &&
        (l.find("@dx.op.loadInput.") != std::string::npos || l.find("@dx.op.storeOutput.") != std::string::npos)) {
      continue;
    }
    if (l.rfind("define ", 0) == 0 && l.find(md.entry_fn + "(") != std::string::npos) {
      in_entry = true;
      prolog_done = false;
      entry_out_start = out.size();
      out.push_back(l);
      continue;
    }
    if (in_entry && !prolog_done) {
      std::string tr = trim_tr(l);
      if ((!tr.empty() && tr.back() == ':') || tr.rfind("; <label>:", 0) == 0 || l.find(" = alloca ") != std::string::npos) {
        if (!tr.empty() && tr.back() == ':' && entry_lbl == "0") entry_lbl = tr.substr(0, tr.size() - 1);
        out.push_back(l);
        continue;
      }
      prolog_done = true;
      emit_handle_init(out, md.is_sm66, "%__tr_cb", 2, rids.cb_rid, 0, 13, 128);
      emit_handle_init(out, md.is_sm66, "%__tr_ib", 0, rids.srv_rid[0], 0, 11, 0);
      emit_handle_init(out, md.is_sm66, "%__tr_vo", 1, rids.uav_rid[0], 0, 4107, 0);
      out.push_back("  %__tr_r0 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %__tr_cb, i32 0)");
      out.push_back("  %__tr_sv = extractvalue %dx.types.CBufRet.i32 %__tr_r0, 2");
      out.push_back("  %__tr_si = extractvalue %dx.types.CBufRet.i32 %__tr_r0, 3");
      out.push_back("  %__tr_r1 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %__tr_cb, i32 1)");
      out.push_back("  %__tr_incp = extractvalue %dx.types.CBufRet.i32 %__tr_r1, 0");
      out.push_back("  %__tr_ppi = extractvalue %dx.types.CBufRet.i32 %__tr_r1, 2");
      out.push_back("  %__tr_totp = extractvalue %dx.types.CBufRet.i32 %__tr_r1, 3");
      out.push_back("  %__tr_r4 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %__tr_cb, i32 4)");
      out.push_back("  %__tr_idxed = extractvalue %dx.types.CBufRet.i32 %__tr_r4, 0");
      out.push_back("  %__tr_ibst = extractvalue %dx.types.CBufRet.i32 %__tr_r4, 2");
      out.push_back("  %__tr_ibsz = extractvalue %dx.types.CBufRet.i32 %__tr_r4, 3");
      out.push_back("  %__tr_r5 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %__tr_cb, i32 5)");
      out.push_back("  %__tr_bp = extractvalue %dx.types.CBufRet.i32 %__tr_r5, 1");
      out.push_back("  %__tr_totv = mul i32 %__tr_totp, %__tr_incp");
      out.push_back("  %__tr_gid = call i32 @dx.op.threadId.i32(i32 93, i32 0)");
      out.push_back("  %__tr_inb = icmp ult i32 %__tr_gid, %__tr_totv");
      out.push_back("  br i1 %__tr_inb, label %__tr_ok, label %__tr_exit");
      out.push_back("__tr_exit:");
      out.push_back("  ret void");
      out.push_back("__tr_ok:");
      out.push_back("  %__tr_pg = udiv i32 %__tr_gid, %__tr_incp");
      out.push_back("  %__tr_cp = urem i32 %__tr_gid, %__tr_incp");
      out.push_back("  %__tr_pga = add i32 %__tr_bp, %__tr_pg");
      out.push_back("  %__tr_inst = udiv i32 %__tr_pga, %__tr_ppi");
      out.push_back("  %__tr_lp = urem i32 %__tr_pga, %__tr_ppi");
      out.push_back("  %__tr_loc0 = mul i32 %__tr_lp, %__tr_incp");
      out.push_back("  %__tr_loc = add i32 %__tr_loc0, %__tr_cp");
      out.push_back("  %__tr_isidx = icmp ne i32 %__tr_idxed, 0");
      out.push_back("  br i1 %__tr_isidx, label %__tr_doidx, label %__tr_vid_m");
      out.push_back("__tr_doidx:");
      out.push_back("  %__tr_iidx = add i32 %__tr_sv, %__tr_loc");
      out.push_back("  %__tr_ibbo = mul i32 %__tr_iidx, %__tr_ibst");
      out.push_back("  %__tr_ibok = icmp ult i32 %__tr_ibbo, %__tr_ibsz");
      out.push_back("  br i1 %__tr_ibok, label %__tr_ibld, label %__tr_vid_m");
      out.push_back("__tr_ibld:");
      out.push_back("  %__tr_ibbo4 = and i32 %__tr_ibbo, -4");
      out.push_back("  %__tr_ibr = call %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32 68, %dx.types.Handle %__tr_ib, i32 %__tr_ibbo4, i32 undef)");
      out.push_back("  %__tr_ibw = extractvalue %dx.types.ResRet.i32 %__tr_ibr, 0");
      out.push_back("  %__tr_is16 = icmp eq i32 %__tr_ibst, 2");
      out.push_back("  %__tr_sh = and i32 %__tr_ibbo, 2");
      out.push_back("  %__tr_shb = shl i32 %__tr_sh, 3");
      out.push_back("  %__tr_w16a = lshr i32 %__tr_ibw, %__tr_shb");
      out.push_back("  %__tr_w16 = and i32 %__tr_w16a, 65535");
      out.push_back("  %__tr_idxv = select i1 %__tr_is16, i32 %__tr_w16, i32 %__tr_ibw");
      out.push_back("  br label %__tr_vid_m");
      out.push_back("__tr_vid_m:");
      out.push_back("  %__tr_vid = phi i32 [ %__tr_loc, %__tr_ok ], [ 0, %__tr_doidx ], [ %__tr_idxv, %__tr_ibld ]");
      out.push_back("  %__tr_iid = add i32 0, %__tr_inst");
      out.push_back("  %__tr_vbase = mul i32 %__tr_gid, " + std::to_string(stride_d));
    }
    if (in_entry && l == "}") {
      fix_tr_phis(out, entry_out_start, entry_lbl, "__tr_vid_m");
      in_entry = false;
      out.push_back(l);
      continue;
    }
    std::smatch sm;
    if (in_entry && l.find("@dx.op.loadInput.") != std::string::npos && std::regex_match(l, sm, ld_re)) {
      int sid = std::atoi(sm[5].str().c_str());
      int sv = in_sysval.count(sid) ? in_sysval[sid] : 0;
      const std::string src = (sv == 2) ? "%__tr_iid" : "%__tr_vid";
      out.push_back(sm[1].str() + sm[2].str() + " = add i32 0, " + src);
      continue;
    }
    if (in_entry && l.find("@dx.op.storeOutput.") != std::string::npos && std::regex_match(l, sm, st_re)) {
      int sid = std::atoi(sm[3].str().c_str());
      int col = std::atoi(sm[5].str().c_str());
      auto it = out_map.find(sid);
      if (it == out_map.end() || it->second.start_row < 0) continue;
      const std::string ind = sm[1].str();
      const std::string p = "%__tr_vs" + std::to_string(++uid) + "_";
      const int base_sl = it->second.start_row * 4 + it->second.start_col;
      std::string sl = emit_slot_dwords(out, ind, p, base_sl, sm[4].str(), col);
      out.push_back(ind + p + "dw = add i32 %__tr_vbase, " + sl);
      out.push_back(ind + p + "bo = shl i32 " + p + "dw, 2");
      emit_store_dword_val(out, ind, p, "%__tr_vo", p + "bo", sm[6].str(), trim_tr(sm[7].str()));
      continue;
    }
    out.push_back(l);
  }
  if (rids.added_res_root) out.push_back("!dx.resources = !{" + rids.new_res_ref + "}");
  for (const auto &nm : new_md) out.push_back(nm);
  std::string text = join_tr_lines(out);
  finalize_cs_decls(text, md.is_sm66, true, true, true, true, false, false);
  ir.swap(text);
  return 1;
}

int rewrite_hs_cp_to_cs_ir(std::string &ir, std::string &err) {
  auto lines = split_tr_lines(ir);
  strip_function_def(lines, g_tr_ctx->hs_pc_fn);
  TrMd md;
  if (!parse_tr_md(lines, md)) { err = "bad HS CP metadata"; g_tr_ctx->fail = true; return 0; }
  auto sigs = split_tr_md(md.body[md.sigs_id]);
  auto in_e = parse_tr_sig_list(md, parse_tr_ref(sigs[0]));
  auto out_e = parse_tr_sig_list(md, parse_tr_ref(sigs[1]));
  std::map<int, TrSigElem> in_map, out_map;
  for (const auto &e : in_e) in_map[e.sig_id] = e;
  for (const auto &e : out_e) out_map[e.sig_id] = e;

  int next_md = md.max_id + 1;
  std::vector<std::string> new_md;
  const bool use_as2 = ir.find("addrspace(2)* undef") != std::string::npos;
  AddedResIds rids = inject_tess_resources(lines, md, next_md, new_md, true, 1, 1, use_as2);
  set_cs_shader_model_and_props(lines, md, next_md, new_md, g_tr_ctx->hs_cp_fn, g_tr_ctx->plan.out_cp, 1, 1,
                                rids.new_res_ref, rids.added_res_root);

  static const std::regex ld_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+(float|i32|half|i16|i1)\s+@dx\.op\.loadInput\.([fi]\d+)\(i32\s+4,\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i8\s+(\d+),\s*i32\s+([^)]+)\).*$)");
  static const std::regex st_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.storeOutput\.([fi]\d+)\(i32\s+5,\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i8\s+(\d+),\s*(float|i32|half|i16|i1)\s+([^)]+)\).*$)");
  static const std::regex cpid_re(R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+i32\s+@dx\.op\.outputControlPointID\.i32\(i32\s+107\).*$)");
  static const std::regex pid_re(R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+i32\s+@dx\.op\.primitiveID\.i32\(i32\s+108\).*$)");

  std::vector<std::string> out;
  out.reserve(lines.size() + 64);
  bool in_entry = false, prolog_done = false;
  int uid = 0;
  const uint32_t in_cp = g_tr_ctx->plan.in_cp;
  const uint32_t out_cp = g_tr_ctx->plan.out_cp;
  const uint32_t vs_st = g_tr_ctx->plan.vs_stride_dwords;
  const uint32_t cp_st = g_tr_ctx->plan.cp_stride_dwords;

  for (const auto &l : lines) {
    if (l.rfind("declare ", 0) == 0 &&
        (l.find("@dx.op.loadInput.") != std::string::npos ||
         l.find("@dx.op.storeOutput.") != std::string::npos ||
         l.find("@dx.op.outputControlPointID.") != std::string::npos ||
         l.find("@dx.op.primitiveID.") != std::string::npos ||
         l.find("@dx.op.loadOutputControlPoint.") != std::string::npos ||
         l.find("@dx.op.storePatchConstant.") != std::string::npos)) {
      continue;
    }
    if (l.rfind("define ", 0) == 0 && l.find(g_tr_ctx->hs_cp_fn + "(") != std::string::npos) {
      in_entry = true;
      prolog_done = false;
      out.push_back(l);
      continue;
    }
    if (in_entry && !prolog_done) {
      std::string tr = trim_tr(l);
      if ((!tr.empty() && tr.back() == ':') || tr.rfind("; <label>:", 0) == 0 || l.find(" = alloca ") != std::string::npos) {
        out.push_back(l);
        continue;
      }
      prolog_done = true;
      emit_handle_init(out, md.is_sm66, "%__tr_cb", 2, rids.cb_rid, 0, 13, 128);
      emit_handle_init(out, md.is_sm66, "%__tr_vi", 0, rids.srv_rid[0], 0, 11, 0);
      emit_handle_init(out, md.is_sm66, "%__tr_co", 1, rids.uav_rid[0], 0, 4107, 0);
      out.push_back("  %__tr_r1 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %__tr_cb, i32 1)");
      out.push_back("  %__tr_ppi = extractvalue %dx.types.CBufRet.i32 %__tr_r1, 2");
      out.push_back("  %__tr_r5 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %__tr_cb, i32 5)");
      out.push_back("  %__tr_bp = extractvalue %dx.types.CBufRet.i32 %__tr_r5, 1");
      out.push_back("  %__tr_pg = call i32 @dx.op.groupId.i32(i32 94, i32 0)");
      out.push_back("  %__tr_cid = call i32 @dx.op.threadIdInGroup.i32(i32 95, i32 0)");
      out.push_back("  %__tr_pga = add i32 %__tr_bp, %__tr_pg");
      out.push_back("  %__tr_lp = urem i32 %__tr_pga, %__tr_ppi");
      out.push_back("  %__tr_vpb = mul i32 %__tr_pg, " + std::to_string(in_cp));
      out.push_back("  %__tr_cp0 = mul i32 %__tr_pg, " + std::to_string(out_cp));
      out.push_back("  %__tr_cp1 = add i32 %__tr_cp0, %__tr_cid");
      out.push_back("  %__tr_cbase = mul i32 %__tr_cp1, " + std::to_string(cp_st));
    }
    if (in_entry && l == "}") {
      in_entry = false;
      out.push_back(l);
      continue;
    }
    std::smatch sm;
    if (in_entry && l.find("@dx.op.outputControlPointID.") != std::string::npos && std::regex_match(l, sm, cpid_re)) {
      out.push_back(sm[1].str() + sm[2].str() + " = add i32 0, %__tr_cid");
      continue;
    }
    if (in_entry && l.find("@dx.op.primitiveID.") != std::string::npos && std::regex_match(l, sm, pid_re)) {
      out.push_back(sm[1].str() + sm[2].str() + " = add i32 0, %__tr_lp");
      continue;
    }
    if (in_entry && l.find("@dx.op.loadInput.") != std::string::npos && std::regex_match(l, sm, ld_re)) {
      int sid = std::atoi(sm[5].str().c_str());
      int col = std::atoi(sm[7].str().c_str());
      auto it = in_map.find(sid);
      if (it == in_map.end() || it->second.start_row < 0) continue;
      const std::string ind = sm[1].str();
      const std::string p = "%__tr_hl" + std::to_string(++uid) + "_";
      std::string vidx = trim_tr(sm[8].str());
      if (vidx == "undef") vidx = "0";
      out.push_back(ind + p + "vi = add i32 %__tr_vpb, " + vidx);
      out.push_back(ind + p + "vb = mul i32 " + p + "vi, " + std::to_string(vs_st));
      const int base_sl = it->second.start_row * 4 + it->second.start_col;
      std::string sl = emit_slot_dwords(out, ind, p, base_sl, sm[6].str(), col);
      out.push_back(ind + p + "dw = add i32 " + p + "vb, " + sl);
      out.push_back(ind + p + "bo = shl i32 " + p + "dw, 2");
      emit_load_dword_val(out, ind, p, "%__tr_vi", p + "bo", sm[3].str(), sm[2].str());
      continue;
    }
    if (in_entry && l.find("@dx.op.storeOutput.") != std::string::npos && std::regex_match(l, sm, st_re)) {
      int sid = std::atoi(sm[3].str().c_str());
      int col = std::atoi(sm[5].str().c_str());
      auto it = out_map.find(sid);
      if (it == out_map.end() || it->second.start_row < 0) continue;
      const std::string ind = sm[1].str();
      const std::string p = "%__tr_hs" + std::to_string(++uid) + "_";
      const int base_sl = it->second.start_row * 4 + it->second.start_col;
      std::string sl = emit_slot_dwords(out, ind, p, base_sl, sm[4].str(), col);
      out.push_back(ind + p + "dw = add i32 %__tr_cbase, " + sl);
      out.push_back(ind + p + "bo = shl i32 " + p + "dw, 2");
      emit_store_dword_val(out, ind, p, "%__tr_co", p + "bo", sm[6].str(), trim_tr(sm[7].str()));
      continue;
    }
    out.push_back(l);
  }
  if (rids.added_res_root) out.push_back("!dx.resources = !{" + rids.new_res_ref + "}");
  for (const auto &nm : new_md) out.push_back(nm);
  std::string text = join_tr_lines(out);
  finalize_cs_decls(text, md.is_sm66, true, true, true, false, true, true);
  ir.swap(text);
  return 1;
}

int rewrite_hs_pc_to_cs_ir(std::string &ir, std::string &err) {
  auto lines = split_tr_lines(ir);
  if (!g_tr_ctx->hs_cp_fn.empty()) strip_function_def(lines, g_tr_ctx->hs_cp_fn);
  TrMd md;
  if (!parse_tr_md(lines, md, true)) { err = "bad HS PC metadata"; g_tr_ctx->fail = true; return 0; }
  auto sigs = split_tr_md(md.body[md.sigs_id]);
  auto in_e = parse_tr_sig_list(md, parse_tr_ref(sigs[0]));
  auto out_e = parse_tr_sig_list(md, parse_tr_ref(sigs[1]));
  auto pc_e = parse_tr_sig_list(md, parse_tr_ref(sigs[2]));
  std::map<int, TrSigElem> in_map, out_map, pc_map;
  for (const auto &e : in_e) in_map[e.sig_id] = e;
  for (const auto &e : out_e) out_map[e.sig_id] = e;
  for (const auto &e : pc_e) pc_map[e.sig_id] = e;

  int next_md = md.max_id + 1;
  std::vector<std::string> new_md;
  const bool use_as2 = ir.find("addrspace(2)* undef") != std::string::npos;
  AddedResIds rids = inject_tess_resources(lines, md, next_md, new_md, true, 2, 2, use_as2);
  const std::string pc_orig_fn = g_tr_ctx->hs_pc_fn;
  const std::string pc_clean_fn = "@tr_pc";
  const std::string pc_ref_tok = "void ()* " + pc_orig_fn;
  for (auto &l : lines) {
    if (!l.empty() && l[0] == '!') {
      size_t pos = l.find(pc_ref_tok);
      if (pos != std::string::npos) l.replace(pos, pc_ref_tok.size(), "null");
    }
  }
  set_cs_shader_model_and_props(lines, md, next_md, new_md, pc_clean_fn, 64, 1, 1,
                                rids.new_res_ref, rids.added_res_root);

  static const std::regex ld_in_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+(float|i32|half|i16|i1)\s+@dx\.op\.loadInput\.([fi]\d+)\(i32\s+4,\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i8\s+(\d+),\s*i32\s+([^)]+)\).*$)");
  static const std::regex ld_ocp_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+(float|i32|half|i16|i1)\s+@dx\.op\.loadOutputControlPoint\.([fi]\d+)\(i32\s+103,\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i8\s+(\d+),\s*i32\s+([^)]+)\).*$)");
  static const std::regex st_pc_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.storePatchConstant\.([fi]\d+)\(i32\s+106,\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i8\s+(\d+),\s*(float|i32|half|i16|i1)\s+([^)]+)\).*$)");
  static const std::regex pid_re(R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+i32\s+@dx\.op\.primitiveID\.i32\(i32\s+108\).*$)");

  std::vector<std::string> out;
  out.reserve(lines.size() + 64);
  bool in_entry = false, prolog_done = false;
  size_t entry_out_start = 0;
  std::string pc_entry_lbl = "0";
  int uid = 0;
  const uint32_t in_cp = g_tr_ctx->plan.in_cp;
  const uint32_t out_cp = g_tr_ctx->plan.out_cp;
  const uint32_t vs_st = g_tr_ctx->plan.vs_stride_dwords;
  const uint32_t cp_st = g_tr_ctx->plan.cp_stride_dwords;
  const uint32_t pc_st = g_tr_ctx->plan.pc_stride_dwords;
  const bool iso_swap = (g_tr_ctx->plan.domain == 1u) && (ir.find("!\"dxbc2dxil") != std::string::npos);

  for (const auto &l : lines) {
    if (l.rfind("declare ", 0) == 0 &&
        (l.find("@dx.op.loadInput.") != std::string::npos ||
         l.find("@dx.op.storeOutput.") != std::string::npos ||
         l.find("@dx.op.outputControlPointID.") != std::string::npos ||
         l.find("@dx.op.primitiveID.") != std::string::npos ||
         l.find("@dx.op.loadOutputControlPoint.") != std::string::npos ||
         l.find("@dx.op.storePatchConstant.") != std::string::npos)) {
      continue;
    }
    if (l.rfind("define ", 0) == 0 && l.find(pc_orig_fn + "(") != std::string::npos) {
      in_entry = true;
      prolog_done = false;
      entry_out_start = out.size();
      std::string dl = l;
      size_t p = dl.find(pc_orig_fn + "(");
      if (p != std::string::npos) dl.replace(p, pc_orig_fn.size(), pc_clean_fn);
      out.push_back(dl);
      continue;
    }
    if (in_entry && !prolog_done) {
      std::string tr = trim_tr(l);
      if ((!tr.empty() && tr.back() == ':') || tr.rfind("; <label>:", 0) == 0 || l.find(" = alloca ") != std::string::npos) {
        if (!tr.empty() && tr.back() == ':' && pc_entry_lbl == "0") pc_entry_lbl = tr.substr(0, tr.size() - 1);
        out.push_back(l);
        continue;
      }
      prolog_done = true;
      emit_handle_init(out, md.is_sm66, "%__tr_cb", 2, rids.cb_rid, 0, 13, 128);
      emit_handle_init(out, md.is_sm66, "%__tr_vi", 0, rids.srv_rid[0], 0, 11, 0);
      emit_handle_init(out, md.is_sm66, "%__tr_ci", 0, rids.srv_rid[1], 1, 11, 0);
      emit_handle_init(out, md.is_sm66, "%__tr_po", 1, rids.uav_rid[0], 0, 4107, 0);
      emit_handle_init(out, md.is_sm66, "%__tr_fo", 1, rids.uav_rid[1], 1, 4107, 0);
      out.push_back("  %__tr_r1 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %__tr_cb, i32 1)");
      out.push_back("  %__tr_ppi = extractvalue %dx.types.CBufRet.i32 %__tr_r1, 2");
      out.push_back("  %__tr_totp = extractvalue %dx.types.CBufRet.i32 %__tr_r1, 3");
      out.push_back("  %__tr_r5 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %__tr_cb, i32 5)");
      out.push_back("  %__tr_bp = extractvalue %dx.types.CBufRet.i32 %__tr_r5, 1");
      out.push_back("  %__tr_pg = call i32 @dx.op.threadId.i32(i32 93, i32 0)");
      out.push_back("  %__tr_inb = icmp ult i32 %__tr_pg, %__tr_totp");
      out.push_back("  br i1 %__tr_inb, label %__tr_ok, label %__tr_exit");
      out.push_back("__tr_exit:");
      out.push_back("  ret void");
      out.push_back("__tr_ok:");
      out.push_back("  %__tr_pga = add i32 %__tr_bp, %__tr_pg");
      out.push_back("  %__tr_lp = urem i32 %__tr_pga, %__tr_ppi");
      out.push_back("  %__tr_vpb = mul i32 %__tr_pg, " + std::to_string(in_cp));
      out.push_back("  %__tr_cpb = mul i32 %__tr_pg, " + std::to_string(out_cp));
      out.push_back("  %__tr_cpbo = mul i32 %__tr_pg, " + std::to_string(out_cp * cp_st * 4u));
      out.push_back("  %__tr_pbase = mul i32 %__tr_pg, " + std::to_string(pc_st));
      out.push_back("  %__tr_pbo = mul i32 %__tr_pg, " + std::to_string(pc_st * 4u));
      out.push_back("  %__tr_fbase = shl i32 %__tr_pg, 3");
    }
    if (in_entry && l == "}") {
      fix_tr_phis(out, entry_out_start, pc_entry_lbl, "__tr_ok");
      in_entry = false;
      out.push_back(l);
      continue;
    }
    std::smatch sm;
    if (in_entry && l.find("@dx.op.primitiveID.") != std::string::npos && std::regex_match(l, sm, pid_re)) {
      out.push_back(sm[1].str() + sm[2].str() + " = add i32 0, %__tr_lp");
      continue;
    }
    if (in_entry && l.find("@dx.op.loadInput.") != std::string::npos && std::regex_match(l, sm, ld_in_re)) {
      int sid = std::atoi(sm[5].str().c_str());
      int col = std::atoi(sm[7].str().c_str());
      auto it = in_map.find(sid);
      if (it == in_map.end() || it->second.start_row < 0) continue;
      const std::string ind = sm[1].str();
      const std::string p = "%__tr_pl" + std::to_string(++uid) + "_";
      std::string vidx = trim_tr(sm[8].str());
      if (vidx == "undef") vidx = "0";
      out.push_back(ind + p + "vi = add i32 %__tr_vpb, " + vidx);
      out.push_back(ind + p + "vb = mul i32 " + p + "vi, " + std::to_string(vs_st));
      const int base_sl = it->second.start_row * 4 + it->second.start_col;
      std::string sl = emit_slot_dwords(out, ind, p, base_sl, sm[6].str(), col);
      out.push_back(ind + p + "dw = add i32 " + p + "vb, " + sl);
      out.push_back(ind + p + "bo = shl i32 " + p + "dw, 2");
      emit_load_dword_val(out, ind, p, "%__tr_vi", p + "bo", sm[3].str(), sm[2].str());
      continue;
    }
    if (in_entry && l.find("@dx.op.loadOutputControlPoint.") != std::string::npos && std::regex_match(l, sm, ld_ocp_re)) {
      int sid = std::atoi(sm[5].str().c_str());
      int col = std::atoi(sm[7].str().c_str());
      auto it = out_map.find(sid);
      if (it == out_map.end() || it->second.start_row < 0) continue;
      const std::string ind = sm[1].str();
      const std::string p = "%__tr_ol" + std::to_string(++uid) + "_";
      std::string cidx = trim_tr(sm[8].str());
      if (cidx == "undef") cidx = "0";
      const int base_sl = it->second.start_row * 4 + it->second.start_col;
      std::string rstr = trim_tr(sm[6].str());
      const bool c_const = !cidx.empty() && std::all_of(cidx.begin(), cidx.end(), [](unsigned char c) { return std::isdigit(c); });
      const bool r_const = !rstr.empty() && std::all_of(rstr.begin(), rstr.end(), [](unsigned char c) { return std::isdigit(c); });
      std::string bo_reg;
      if (c_const && r_const) {
        const uint32_t off_b = ((uint32_t)std::atoi(cidx.c_str()) * cp_st + (uint32_t)(base_sl + std::atoi(rstr.c_str()) * 4 + col)) * 4u;
        if (off_b == 0u) {
          bo_reg = "%__tr_cpbo";
        } else {
          out.push_back(ind + p + "bo = add i32 %__tr_cpbo, " + std::to_string(off_b));
          bo_reg = p + "bo";
        }
      } else {
        out.push_back(ind + p + "ci = add i32 %__tr_cpb, " + cidx);
        out.push_back(ind + p + "cb = mul i32 " + p + "ci, " + std::to_string(cp_st));
        std::string sl = emit_slot_dwords(out, ind, p, base_sl, rstr, col);
        out.push_back(ind + p + "dw = add i32 " + p + "cb, " + sl);
        out.push_back(ind + p + "bo = shl i32 " + p + "dw, 2");
        bo_reg = p + "bo";
      }
      emit_load_dword_val(out, ind, p, "%__tr_ci", bo_reg, sm[3].str(), sm[2].str());
      continue;
    }
    if (in_entry && l.find("@dx.op.storePatchConstant.") != std::string::npos && std::regex_match(l, sm, st_pc_re)) {
      int sid = std::atoi(sm[3].str().c_str());
      int col = std::atoi(sm[5].str().c_str());
      auto it = pc_map.find(sid);
      if (it == pc_map.end()) continue;
      const auto &e = it->second;
      const std::string ind = sm[1].str();
      const std::string p = "%__tr_ps" + std::to_string(++uid) + "_";
      const std::string ty = sm[6].str();
      const std::string val = trim_tr(sm[7].str());
      if (e.sysval == 25 || e.sysval == 26) {
        const int base_off = (e.sysval == 26 ? 4 : 0);
        const int fbase = base_off + e.sem_idx_base;
        std::string rs = trim_tr(sm[4].str());
        bool is_c = !rs.empty() && std::all_of(rs.begin(), rs.end(), [](unsigned char c) { return std::isdigit(c); });
        std::string fidx;
        int const_iv = -1;
        if (is_c) {
          int rv = std::atoi(rs.c_str());
          if (e.cols == 1 && rv >= 0 && rv < (int)e.sem_indices.size()) const_iv = base_off + e.sem_indices[rv];
          else const_iv = fbase + rv * e.cols + col;
          fidx = std::to_string(const_iv);
        } else {
          bool non_contig = false;
          if (e.cols == 1 && e.sem_indices.size() >= 2) {
            for (size_t k = 1; k < e.sem_indices.size(); k++) {
              if (e.sem_indices[k] != e.sem_indices[0] + (int)k) { non_contig = true; break; }
            }
          }
          if (non_contig) {
            std::string cur = std::to_string(base_off + e.sem_indices.back());
            for (int k = (int)e.sem_indices.size() - 2; k >= 0; k--) {
              std::string ck = p + "fc" + std::to_string(k);
              std::string sk = p + "fs" + std::to_string(k);
              out.push_back(ind + ck + " = icmp eq i32 " + rs + ", " + std::to_string(k));
              out.push_back(ind + sk + " = select i1 " + ck + ", i32 " + std::to_string(base_off + e.sem_indices[k]) +
                            ", i32 " + cur);
              cur = sk;
            }
            fidx = cur;
          } else if (e.cols == 1) {
            out.push_back(ind + p + "fi0 = add i32 " + rs + ", " + std::to_string(fbase + col));
            fidx = p + "fi0";
          } else {
            out.push_back(ind + p + "fm = mul i32 " + rs + ", " + std::to_string(e.cols));
            out.push_back(ind + p + "fi0 = add i32 " + p + "fm, " + std::to_string(fbase + col));
            fidx = p + "fi0";
          }
        }
        std::string ffidx = fidx;
        if (iso_swap && e.sysval == 25) {
          if (is_c) {
            if (const_iv == 0 || const_iv == 1) ffidx = std::to_string(1 - const_iv);
          } else {
            out.push_back(ind + p + "fx = xor i32 " + fidx + ", 1");
            ffidx = p + "fx";
          }
        }
        out.push_back(ind + p + "fdw = add i32 %__tr_fbase, " + ffidx);
        out.push_back(ind + p + "fbo = shl i32 " + p + "fdw, 2");
        emit_store_dword_val(out, ind, p + "f", "%__tr_fo", p + "fbo", ty, val);
        out.push_back(ind + p + "pdw = add i32 %__tr_pbase, " + fidx);
        out.push_back(ind + p + "pbo = shl i32 " + p + "pdw, 2");
        emit_store_dword_val(out, ind, p + "p", "%__tr_po", p + "pbo", ty, val);
      } else if (e.start_row >= 0) {
        const int base_sl = 8 + e.start_row * 4 + e.start_col;
        std::string sl = emit_slot_dwords(out, ind, p, base_sl, sm[4].str(), col);
        out.push_back(ind + p + "dw = add i32 %__tr_pbase, " + sl);
        out.push_back(ind + p + "bo = shl i32 " + p + "dw, 2");
        emit_store_dword_val(out, ind, p, "%__tr_po", p + "bo", ty, val);
      }
      continue;
    }
    out.push_back(l);
  }
  if (rids.added_res_root) out.push_back("!dx.resources = !{" + rids.new_res_ref + "}");
  for (const auto &nm : new_md) out.push_back(nm);
  std::string text = join_tr_lines(out);
  finalize_cs_decls(text, md.is_sm66, true, true, true, true, false, false);
  ir.swap(text);
  return 1;
}

int rewrite_ds_to_vs_ir(std::string &ir, std::string &err) {
  if (ir_has_unsupported_ops(ir)) { err = "unsupported wave/quad op in DS"; g_tr_ctx->fail = true; return 0; }
  auto lines = split_tr_lines(ir);
  TrMd md;
  if (!parse_tr_md(lines, md)) { err = "bad DS metadata"; g_tr_ctx->fail = true; return 0; }
  auto sigs = split_tr_md(md.body[md.sigs_id]);
  if (sigs.size() < 3) { err = "DS sigs < 3"; g_tr_ctx->fail = true; return 0; }
  const int out_list_id = parse_tr_ref(sigs[1]);
  auto in_e = parse_tr_sig_list(md, parse_tr_ref(sigs[0]));
  auto out_e = parse_tr_sig_list(md, out_list_id);
  auto pc_e = parse_tr_sig_list(md, parse_tr_ref(sigs[2]));
  std::map<int, TrSigElem> in_map, pc_map;
  for (const auto &e : in_e) in_map[e.sig_id] = e;
  for (const auto &e : pc_e) pc_map[e.sig_id] = e;

  int next_md = md.max_id + 1;
  std::vector<std::string> new_md;
  const bool use_as2 = ir.find("addrspace(2)* undef") != std::string::npos;
  AddedResIds rids = inject_tess_resources(lines, md, next_md, new_md, false, 3, 0, use_as2);

  int vid_idx_md = next_md++;
  new_md.push_back("!" + std::to_string(vid_idx_md) + " = !{i32 0}");
  int vid_el_md = next_md++;
  new_md.push_back("!" + std::to_string(vid_el_md) + " = !{i32 0, !\"SV_VertexID\", i8 5, i8 1, !" +
                   std::to_string(vid_idx_md) + ", i8 0, i32 1, i8 1, i32 -1, i8 -1, null}");
  int in_list_nid = next_md++;
  new_md.push_back("!" + std::to_string(in_list_nid) + " = !{!" + std::to_string(vid_el_md) + "}");

  int pid_sig_id = -1;
  if (g_tr_ctx->need_pid) {
    int max_sig = -1, max_row = -1;
    for (const auto &e : out_e) {
      if (e.sig_id > max_sig) max_sig = e.sig_id;
      if (e.start_row >= 0) max_row = std::max(max_row, e.start_row + e.rows - 1);
    }
    pid_sig_id = max_sig + 1;
    g_tr_ctx->plan.pid_row = max_row + 1;
    int pid_idx_md = next_md++;
    new_md.push_back("!" + std::to_string(pid_idx_md) + " = !{i32 0}");
    int pid_um_md = next_md++;
    new_md.push_back("!" + std::to_string(pid_um_md) + " = !{i32 3, i32 1}");
    int pid_el_md = next_md++;
    new_md.push_back("!" + std::to_string(pid_el_md) + " = !{i32 " + std::to_string(pid_sig_id) +
                     ", !\"__D3DMTL_PID\", i8 5, i8 0, !" + std::to_string(pid_idx_md) +
                     ", i8 1, i32 1, i8 1, i32 " + std::to_string(g_tr_ctx->plan.pid_row) + ", i8 0, !" +
                     std::to_string(pid_um_md) + "}");
    if (out_list_id >= 0 && md.body.count(out_list_id)) {
      std::string &ol = lines[md.line[out_list_id]];
      ol.insert(ol.rfind('}'), ", !" + std::to_string(pid_el_md));
    }
  }
  lines[md.line[md.sigs_id]] = "!" + std::to_string(md.sigs_id) + " = !{!" + std::to_string(in_list_nid) +
                               ", " + sigs[1] + ", null}";
  if (md.sm_id >= 0 && md.body.count(md.sm_id)) {
    auto smf = split_tr_md(md.body[md.sm_id]);
    if (smf.size() >= 3) {
      smf[0] = "!\"vs\"";
      lines[md.line[md.sm_id]] = "!" + std::to_string(md.sm_id) + " = !{" + join_tr_md(smf) + "}";
    }
  }
  std::string new_prop_ref = "null";
  if (md.prop_id >= 0 && md.body.count(md.prop_id)) {
    auto pf = split_tr_md(md.body[md.prop_id]);
    std::vector<std::string> keep;
    for (size_t i = 0; i + 1 < pf.size(); i += 2) {
      int tag = parse_tr_int(pf[i], -1);
      if (tag == 0) { keep.push_back(pf[i]); keep.push_back(pf[i + 1]); }
    }
    if (!keep.empty()) {
      int pn = next_md++;
      new_md.push_back("!" + std::to_string(pn) + " = !{" + join_tr_md(keep) + "}");
      new_prop_ref = "!" + std::to_string(pn);
    }
  }
  auto epf = split_tr_md(md.body[md.ep_id]);
  if (epf.size() >= 5) {
    if (rids.added_res_root) epf[3] = rids.new_res_ref;
    epf[4] = new_prop_ref;
    lines[md.line[md.ep_id]] = "!" + std::to_string(md.ep_id) + " = !{" + join_tr_md(epf) + "}";
  }

  static const std::regex ld_pc_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+(float|i32|half|i16|i1)\s+@dx\.op\.loadPatchConstant\.([fi]\d+)\(i32\s+104,\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i8\s+(\d+)\).*$)");
  static const std::regex dom_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+float\s+@dx\.op\.domainLocation\.f32\(i32\s+105,\s*i8\s+(\d+)\).*$)");
  static const std::regex pid_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+i32\s+@dx\.op\.primitiveID\.i32\(i32\s+108\).*$)");

  std::vector<std::string> out;
  out.reserve(lines.size() + 64);
  bool in_entry = false, prolog_done = false;
  int uid = 0;
  std::unordered_map<uint32_t, std::string> blk_cp_rr;
  std::unordered_map<uint32_t, std::string> blk_cp_rr_f;
  bool used_bload_f32 = false;
  const uint32_t out_cp = g_tr_ctx->plan.out_cp;
  const uint32_t cp_st = g_tr_ctx->plan.cp_stride_dwords;
  const uint32_t pc_st = g_tr_ctx->plan.pc_stride_dwords;
  const bool is_tri = (g_tr_ctx->plan.domain == 2u);

  for (const auto &l : lines) {
    if (l.rfind("!dx.viewIdState =", 0) == 0) continue;
    if (l.rfind("declare ", 0) == 0 &&
        (l.find("@dx.op.domainLocation.") != std::string::npos ||
         l.find("@dx.op.loadPatchConstant.") != std::string::npos ||
         l.find("@dx.op.primitiveID.") != std::string::npos)) {
      continue;
    }
    if (l.rfind("define ", 0) == 0 && l.find(md.entry_fn + "(") != std::string::npos) {
      in_entry = true;
      prolog_done = false;
      blk_cp_rr.clear();
      blk_cp_rr_f.clear();
      out.push_back(l);
      continue;
    }
    if (in_entry && !prolog_done) {
      std::string tr = trim_tr(l);
      if ((!tr.empty() && tr.back() == ':') || tr.rfind("; <label>:", 0) == 0 || l.find(" = alloca ") != std::string::npos) {
        out.push_back(l);
        continue;
      }
      prolog_done = true;
      emit_handle_init(out, md.is_sm66, "%__tr_ev", 0, rids.srv_rid[0], 0, 11, 0);
      emit_handle_init(out, md.is_sm66, "%__tr_ci", 0, rids.srv_rid[1], 1, 11, 0);
      emit_handle_init(out, md.is_sm66, "%__tr_pi", 0, rids.srv_rid[2], 2, 11, 0);
      out.push_back("  %__tr_vid = call i32 @dx.op.loadInput.i32(i32 4, i32 0, i32 0, i8 0, i32 undef)");
      out.push_back("  %__tr_ebo = shl i32 %__tr_vid, 4");
      out.push_back("  %__tr_er = call %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32 68, %dx.types.Handle %__tr_ev, i32 %__tr_ebo, i32 undef)");
      out.push_back("  %__tr_uw = extractvalue %dx.types.ResRet.i32 %__tr_er, 0");
      out.push_back("  %__tr_vw = extractvalue %dx.types.ResRet.i32 %__tr_er, 1");
      out.push_back("  %__tr_pg = extractvalue %dx.types.ResRet.i32 %__tr_er, 2");
      out.push_back("  %__tr_lp = extractvalue %dx.types.ResRet.i32 %__tr_er, 3");
      out.push_back("  %__tr_u = bitcast i32 %__tr_uw to float");
      out.push_back("  %__tr_v = bitcast i32 %__tr_vw to float");
      if (is_tri) {
        out.push_back("  %__tr_w0 = fsub float 1.000000e+00, %__tr_u");
        out.push_back("  %__tr_w = fsub float %__tr_w0, %__tr_v");
      } else {
        out.push_back("  %__tr_w = fadd float 0.000000e+00, 0.000000e+00");
      }
      out.push_back("  %__tr_cpb = mul i32 %__tr_pg, " + std::to_string(out_cp));
      out.push_back("  %__tr_cpbo = mul i32 %__tr_pg, " + std::to_string(out_cp * cp_st * 4u));
      out.push_back("  %__tr_pbase = mul i32 %__tr_pg, " + std::to_string(pc_st));
      out.push_back("  %__tr_pbo = mul i32 %__tr_pg, " + std::to_string(pc_st * 4u));
    }
    if (in_entry) {
      std::string tr = trim_tr(l);
      if ((!tr.empty() && tr.back() == ':') || tr.rfind("; <label>:", 0) == 0 ||
          tr.rfind("br ", 0) == 0 || tr.rfind("switch ", 0) == 0 || tr.rfind("ret ", 0) == 0) {
        blk_cp_rr.clear();
        blk_cp_rr_f.clear();
      }
    }
    if (in_entry && l == "}") {
      in_entry = false;
      blk_cp_rr.clear();
      blk_cp_rr_f.clear();
      out.push_back(l);
      continue;
    }
    if (in_entry && pid_sig_id >= 0 && trim_tr(l) == "ret void") {
      out.push_back("  call void @dx.op.storeOutput.i32(i32 5, i32 " + std::to_string(pid_sig_id) +
                    ", i32 0, i8 0, i32 %__tr_lp)");
      out.push_back(l);
      continue;
    }
    std::smatch sm;
    if (in_entry && l.find("@dx.op.domainLocation.") != std::string::npos && std::regex_match(l, sm, dom_re)) {
      int col = std::atoi(sm[3].str().c_str());
      const char *reg = (col == 0) ? "%__tr_u" : (col == 1) ? "%__tr_v" : "%__tr_w";
      out.push_back(sm[1].str() + sm[2].str() + " = fadd float 0.000000e+00, " + reg);
      continue;
    }
    if (in_entry && l.find("@dx.op.primitiveID.") != std::string::npos && std::regex_match(l, sm, pid_re)) {
      out.push_back(sm[1].str() + sm[2].str() + " = add i32 0, %__tr_lp");
      continue;
    }
    auto parse_fast_load_in = [&](const std::string &ln, std::string &ind_o, std::string &dst_o, std::string &ty_o,
                                  int &sid_o, std::string &row_o, int &col_o, std::string &cidx_o) -> bool {
      size_t lp = ln.find("@dx.op.loadInput.");
      if (lp == std::string::npos) return false;
      size_t eq = ln.find(" = ");
      if (eq == std::string::npos || eq > lp) return false;
      size_t ws = 0;
      while (ws < eq && (ln[ws] == ' ' || ln[ws] == '\t')) ws++;
      ind_o = ln.substr(0, ws);
      dst_o = trim_tr(ln.substr(ws, eq - ws));
      if (dst_o.empty() || dst_o[0] != '%') return false;
      size_t call_p = ln.find("call ", eq + 3);
      if (call_p == std::string::npos || call_p > lp) return false;
      ty_o = trim_tr(ln.substr(call_p + 5, lp - (call_p + 5)));
      size_t op = ln.find('(', lp);
      size_t cp = (op != std::string::npos) ? ln.find(')', op + 1) : std::string::npos;
      if (op == std::string::npos || cp == std::string::npos) return false;
      auto args = split_tr_md(ln.substr(op + 1, cp - op - 1));
      if (args.size() != 5) return false;
      if (parse_tr_int(args[0], -1) != 4) return false;
      sid_o = parse_tr_int(args[1], -1);
      if (sid_o < 0) return false;
      size_t rsp = args[2].find(' ');
      if (rsp == std::string::npos) return false;
      row_o = trim_tr(args[2].substr(rsp + 1));
      col_o = parse_tr_int(args[3], -1);
      if (col_o < 0) return false;
      size_t csp = args[4].find(' ');
      if (csp == std::string::npos) return false;
      cidx_o = trim_tr(args[4].substr(csp + 1));
      return true;
    };
    std::string fi_ind, fi_dst, fi_ty, fi_row, fi_cidx;
    int fi_sid = -1, fi_col = -1;
    if (in_entry && l.find("@dx.op.loadInput.") != std::string::npos &&
        parse_fast_load_in(l, fi_ind, fi_dst, fi_ty, fi_sid, fi_row, fi_col, fi_cidx)) {
      int sid = fi_sid;
      int col = fi_col;
      auto it = in_map.find(sid);
      if (it == in_map.end() || it->second.start_row < 0) continue;
      const std::string ind = fi_ind;
      const std::string p = "%__tr_dl" + std::to_string(++uid) + "_";
      std::string cidx = fi_cidx;
      if (cidx == "undef") cidx = "0";
      const int base_sl = it->second.start_row * 4 + it->second.start_col;
      std::string rstr = fi_row;
      const bool c_const = !cidx.empty() && std::all_of(cidx.begin(), cidx.end(), [](unsigned char c) { return std::isdigit(c); });
      const bool r_const = !rstr.empty() && std::all_of(rstr.begin(), rstr.end(), [](unsigned char c) { return std::isdigit(c); });
      if (c_const && r_const) {
        const uint32_t dw = (uint32_t)std::atoi(cidx.c_str()) * cp_st + (uint32_t)(base_sl + std::atoi(rstr.c_str()) * 4 + col);
        const uint32_t grp = dw & ~3u;
        const uint32_t lane = dw & 3u;
        if (fi_ty == "float" && !blk_cp_rr.count(grp)) {
          auto cit = blk_cp_rr_f.find(grp);
          std::string rr;
          if (cit != blk_cp_rr_f.end()) {
            rr = cit->second;
          } else {
            const uint32_t off_b = grp * 4u;
            std::string bo_reg;
            if (off_b == 0u) {
              bo_reg = "%__tr_cpbo";
            } else {
              out.push_back(ind + p + "bo = add i32 %__tr_cpbo, " + std::to_string(off_b));
              bo_reg = p + "bo";
            }
            rr = p + "rrf";
            out.push_back(ind + rr + " = call %dx.types.ResRet.f32 @dx.op.bufferLoad.f32(i32 68, %dx.types.Handle %__tr_ci, i32 " + bo_reg + ", i32 undef)");
            blk_cp_rr_f[grp] = rr;
            used_bload_f32 = true;
          }
          out.push_back(ind + fi_dst + " = extractvalue %dx.types.ResRet.f32 " + rr + ", " + std::to_string(lane));
        } else {
          auto cit = blk_cp_rr.find(grp);
          std::string rr;
          if (cit != blk_cp_rr.end()) {
            rr = cit->second;
          } else {
            const uint32_t off_b = grp * 4u;
            std::string bo_reg;
            if (off_b == 0u) {
              bo_reg = "%__tr_cpbo";
            } else {
              out.push_back(ind + p + "bo = add i32 %__tr_cpbo, " + std::to_string(off_b));
              bo_reg = p + "bo";
            }
            rr = p + "rr";
            out.push_back(ind + rr + " = call %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32 68, %dx.types.Handle %__tr_ci, i32 " + bo_reg + ", i32 undef)");
            blk_cp_rr[grp] = rr;
          }
          emit_extract_dword_val(out, ind, p, rr, lane, fi_ty, fi_dst);
        }
      } else {
        out.push_back(ind + p + "ci = add i32 %__tr_cpb, " + cidx);
        out.push_back(ind + p + "cb = mul i32 " + p + "ci, " + std::to_string(cp_st));
        std::string sl = emit_slot_dwords(out, ind, p, base_sl, rstr, col);
        out.push_back(ind + p + "dw = add i32 " + p + "cb, " + sl);
        out.push_back(ind + p + "bo = shl i32 " + p + "dw, 2");
        emit_load_dword_val(out, ind, p, "%__tr_ci", p + "bo", fi_ty, fi_dst);
      }
      continue;
    }
    if (in_entry && l.find("@dx.op.loadPatchConstant.") != std::string::npos && std::regex_match(l, sm, ld_pc_re)) {
      int sid = std::atoi(sm[5].str().c_str());
      int col = std::atoi(sm[7].str().c_str());
      auto it = pc_map.find(sid);
      if (it == pc_map.end()) continue;
      const auto &e = it->second;
      const std::string ind = sm[1].str();
      const std::string p = "%__tr_dp" + std::to_string(++uid) + "_";
      std::string sl;
      if (e.sysval == 25 || e.sysval == 26) {
        const int base_off = (e.sysval == 26 ? 4 : 0);
        const int fbase = base_off + e.sem_idx_base;
        std::string rs = trim_tr(sm[6].str());
        bool is_c = !rs.empty() && std::all_of(rs.begin(), rs.end(), [](unsigned char c) { return std::isdigit(c); });
        if (is_c) {
          int rv = std::atoi(rs.c_str());
          int iv = (e.cols == 1 && rv >= 0 && rv < (int)e.sem_indices.size())
                       ? (base_off + e.sem_indices[rv])
                       : (fbase + rv * e.cols + col);
          sl = std::to_string(iv);
        } else {
          bool non_contig = false;
          if (e.cols == 1 && e.sem_indices.size() >= 2) {
            for (size_t k = 1; k < e.sem_indices.size(); k++) {
              if (e.sem_indices[k] != e.sem_indices[0] + (int)k) { non_contig = true; break; }
            }
          }
          if (non_contig) {
            std::string cur = std::to_string(base_off + e.sem_indices.back());
            for (int k = (int)e.sem_indices.size() - 2; k >= 0; k--) {
              std::string ck = p + "fc" + std::to_string(k);
              std::string sk = p + "fs" + std::to_string(k);
              out.push_back(ind + ck + " = icmp eq i32 " + rs + ", " + std::to_string(k));
              out.push_back(ind + sk + " = select i1 " + ck + ", i32 " + std::to_string(base_off + e.sem_indices[k]) +
                            ", i32 " + cur);
              cur = sk;
            }
            sl = cur;
          } else if (e.cols == 1) {
            out.push_back(ind + p + "fi = add i32 " + rs + ", " + std::to_string(fbase + col));
            sl = p + "fi";
          } else {
            out.push_back(ind + p + "fm = mul i32 " + rs + ", " + std::to_string(e.cols));
            out.push_back(ind + p + "fi = add i32 " + p + "fm, " + std::to_string(fbase + col));
            sl = p + "fi";
          }
        }
      } else if (e.start_row >= 0) {
        const int base_sl = 8 + e.start_row * 4 + e.start_col;
        sl = emit_slot_dwords(out, ind, p, base_sl, sm[6].str(), col);
      } else {
        continue;
      }
      out.push_back(ind + p + "dw = add i32 %__tr_pbase, " + sl);
      out.push_back(ind + p + "bo = shl i32 " + p + "dw, 2");
      emit_load_dword_val(out, ind, p, "%__tr_pi", p + "bo", sm[3].str(), sm[2].str());
      continue;
    }
    out.push_back(l);
  }
  if (rids.added_res_root) out.push_back("!dx.resources = !{" + rids.new_res_ref + "}");
  for (const auto &nm : new_md) out.push_back(nm);
  std::string text = join_tr_lines(out);
  finalize_cs_decls(text, md.is_sm66, false, true, false, false, false, false);
  if (used_bload_f32) add_tr_type(text, "%dx.types.ResRet.f32 = type { float, float, float, float, i32 }", "%dx.types.ResRet.f32");
  auto fl = split_tr_lines(text);
  int ma = max_tr_attr_id(fl) + 1;
  std::string a_rn = "#" + std::to_string(ma);
  std::string a_nw = "#" + std::to_string(ma + 1);
  std::string a_ro = "#" + std::to_string(ma + 2);
  std::string extra_d;
  if (text.find("declare i32 @dx.op.loadInput.i32(") == std::string::npos)
    extra_d += "declare i32 @dx.op.loadInput.i32(i32, i32, i32, i8, i32) " + a_rn + "\n";
  if (pid_sig_id >= 0 && text.find("declare void @dx.op.storeOutput.i32(") == std::string::npos)
    extra_d += "declare void @dx.op.storeOutput.i32(i32, i32, i32, i8, i32) " + a_nw + "\n";
  if (used_bload_f32 && text.find("declare %dx.types.ResRet.f32 @dx.op.bufferLoad.f32(") == std::string::npos)
    extra_d += "declare %dx.types.ResRet.f32 @dx.op.bufferLoad.f32(i32, %dx.types.Handle, i32, i32) " + a_ro + "\n";
  if (!extra_d.empty()) {
    size_t at = text.find("\ndeclare ");
    if (at != std::string::npos) text.insert(at + 1, extra_d);
    text += "\nattributes " + a_rn + " = { nounwind readnone }\n";
    text += "attributes " + a_nw + " = { nounwind }\n";
    if (used_bload_f32) text += "attributes " + a_ro + " = { nounwind readonly }\n";
  }
  ir.swap(text);
  return 1;
}

int rewrite_gs_read_tess_pid_ir(std::string &ir, std::string &) {
  if (ir.find("@dx.op.primitiveID.i32(") == std::string::npos) return 0;
  auto lines = split_tr_lines(ir);
  TrMd md;
  if (!parse_tr_md(lines, md)) return 0;
  auto sigs = split_tr_md(md.body[md.sigs_id]);
  if (sigs.empty()) return 0;
  const int in_list_id = parse_tr_ref(sigs[0]);
  auto in_e = parse_tr_sig_list(md, in_list_id);
  int max_sig = -1;
  int pid_sig = -1;
  int old_pid_md_id = -1;
  for (const auto &e : in_e) {
    if (e.sig_id > max_sig) max_sig = e.sig_id;
    if (e.sysval == 10) {
      pid_sig = e.sig_id;
      old_pid_md_id = e.md_id;
    }
  }
  if (pid_sig < 0) pid_sig = max_sig + 1;
  int next_md = md.max_id + 1;
  std::vector<std::string> new_md;
  int idx_md = next_md++;
  new_md.push_back("!" + std::to_string(idx_md) + " = !{i32 0}");
  int um_md = next_md++;
  new_md.push_back("!" + std::to_string(um_md) + " = !{i32 3, i32 1}");
  int el_md = next_md++;
  new_md.push_back("!" + std::to_string(el_md) + " = !{i32 " + std::to_string(pid_sig) +
                   ", !\"__D3DMTL_PID\", i8 5, i8 0, !" + std::to_string(idx_md) +
                   ", i8 1, i32 1, i8 1, i32 " + std::to_string(g_tr_ctx->plan.pid_row) + ", i8 0, !" +
                   std::to_string(um_md) + "}");
  if (in_list_id >= 0 && md.body.count(in_list_id)) {
    auto refs = split_tr_md(md.body[in_list_id]);
    std::vector<std::string> kept;
    bool replaced = false;
    for (const auto &r : refs) {
      if (old_pid_md_id >= 0 && parse_tr_ref(r) == old_pid_md_id) {
        kept.push_back("!" + std::to_string(el_md));
        replaced = true;
      } else {
        kept.push_back(r);
      }
    }
    if (!replaced) kept.push_back("!" + std::to_string(el_md));
    lines[md.line[in_list_id]] = "!" + std::to_string(in_list_id) + " = !{" + join_tr_md(kept) + "}";
  } else {
    int nl = next_md++;
    new_md.push_back("!" + std::to_string(nl) + " = !{!" + std::to_string(el_md) + "}");
    sigs[0] = "!" + std::to_string(nl);
    lines[md.line[md.sigs_id]] = "!" + std::to_string(md.sigs_id) + " = !{" + join_tr_md(sigs) + "}";
  }
  static const std::regex pid_re(R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+i32\s+@dx\.op\.primitiveID\.i32\(i32\s+108\).*$)");
  int count = 0;
  std::vector<std::string> out;
  out.reserve(lines.size() + 8);
  for (const auto &l : lines) {
    if (l.rfind("!dx.viewIdState =", 0) == 0) continue;
    if (l.rfind("declare i32 @dx.op.primitiveID.i32(", 0) == 0) continue;
    std::smatch sm;
    if (l.find("@dx.op.primitiveID.i32(") != std::string::npos && std::regex_match(l, sm, pid_re)) {
      out.push_back(sm[1].str() + sm[2].str() + " = call i32 @dx.op.loadInput.i32(i32 4, i32 " +
                    std::to_string(pid_sig) + ", i32 0, i8 0, i32 0)");
      count++;
      continue;
    }
    out.push_back(l);
  }
  if (!count) return 0;
  for (const auto &nm : new_md) out.push_back(nm);
  std::string text = join_tr_lines(out);
  if (text.find("declare i32 @dx.op.loadInput.i32(") == std::string::npos) {
    int ma = max_tr_attr_id(out) + 1;
    std::string a_rn = "#" + std::to_string(ma);
    size_t at = text.find("\ndeclare ");
    if (at != std::string::npos) text.insert(at + 1, "declare i32 @dx.op.loadInput.i32(i32, i32, i32, i8, i32) " + a_rn + "\n");
    text += "\nattributes " + a_rn + " = { nounwind readnone }\n";
  }
  ir.swap(text);
  return count;
}

}

bool dxil_tess_lower_pipeline(const void *vs_dxil, size_t vs_size,
                              const void *hs_dxil, size_t hs_size,
                              const void *ds_dxil, size_t ds_size,
                              const void *gs_dxil, size_t gs_size,
                              bool need_pid_for_ps,
                              TessRefLowered *out, std::string &err) {
  if (!vs_dxil || !vs_size || !hs_dxil || !hs_size || !ds_dxil || !ds_size || !out) return false;
  LowerCtx ctx;
  g_tr_ctx = &ctx;

  std::vector<uint8_t> dummy;
  int rep = 0;
  dxil_transform_ir(hs_dxil, hs_size, &dummy, &rep, err, inspect_hs_ir, nullptr);
  if (ctx.fail || (!ctx.plan.pass_through_hs && ctx.hs_cp_fn.empty()) || ctx.hs_pc_fn.empty()) {
    g_tr_ctx = nullptr;
    return false;
  }

  if (gs_dxil && gs_size) {
    std::string gs_check_err;
    std::vector<uint8_t> gdummy;
    int grep0 = 0;
    dxil_transform_ir(gs_dxil, gs_size, &gdummy, &grep0, gs_check_err, inspect_gs_pid_ir, nullptr);
  }
  ctx.need_pid = need_pid_for_ps || ctx.gs_has_pid;

  if (!dxil_transform_ir(vs_dxil, vs_size, &out->vs_cs, &rep, err, rewrite_vs_to_cs_ir, "D3D12MTL_DUMP_TESS_VS") ||
      ctx.fail || out->vs_cs.empty()) {
    g_tr_ctx = nullptr;
    return false;
  }
  if (ctx.plan.pass_through_hs) {
    ctx.plan.cp_stride_dwords = ctx.plan.vs_stride_dwords;
    out->hs_cp_cs.clear();
  } else if (!dxil_transform_ir(hs_dxil, hs_size, &out->hs_cp_cs, &rep, err, rewrite_hs_cp_to_cs_ir, "D3D12MTL_DUMP_TESS_HSCP") ||
             ctx.fail || out->hs_cp_cs.empty()) {
    g_tr_ctx = nullptr;
    return false;
  }
  if (!dxil_transform_ir(hs_dxil, hs_size, &out->hs_pc_cs, &rep, err, rewrite_hs_pc_to_cs_ir, "D3D12MTL_DUMP_TESS_HSPC") ||
      ctx.fail || out->hs_pc_cs.empty()) {
    g_tr_ctx = nullptr;
    return false;
  }
  if (!dxil_transform_ir(ds_dxil, ds_size, &out->ds_vs, &rep, err, rewrite_ds_to_vs_ir, "D3D12MTL_DUMP_TESS_DS") ||
      ctx.fail || out->ds_vs.empty()) {
    g_tr_ctx = nullptr;
    return false;
  }
  out->gs_was_patched = false;
  if (gs_dxil && gs_size && ctx.plan.pid_row >= 0) {
    int grep = 0;
    std::string gerr;
    if (dxil_transform_ir(gs_dxil, gs_size, &out->gs_patched, &grep, gerr, rewrite_gs_read_tess_pid_ir, "D3D12MTL_DUMP_TESS_GS") &&
        grep > 0 && !out->gs_patched.empty()) {
      out->gs_was_patched = true;
    }
  }
  out->plan = ctx.plan;
  g_tr_ctx = nullptr;
  return true;
}

}
