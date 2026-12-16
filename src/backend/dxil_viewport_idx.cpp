#include "dxil_viewport_idx.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);

namespace {

bool mem_contains(const void *hay, size_t hay_n, const char *needle) {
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

std::vector<std::string> split_vpi_lines(const std::string &s) {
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

std::string join_vpi_lines(const std::vector<std::string> &v) {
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

std::string trim_vpi(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_md_elems(const std::string &body) {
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
      elems.push_back(trim_vpi(body.substr(start, i - start)));
      start = i + 1;
    }
  }
  if (start <= body.size()) {
    std::string tail = trim_vpi(body.substr(start));
    if (!tail.empty()) elems.push_back(std::move(tail));
  }
  return elems;
}

bool parse_md_ref(const std::string &tok, int *out_id) {
  if (tok.size() < 2 || tok[0] != '!') return false;
  for (size_t i = 1; i < tok.size(); i++)
    if (!std::isdigit((unsigned char)tok[i])) return false;
  *out_id = std::stoi(tok.substr(1));
  return true;
}

bool parse_typed_int(const std::string &tok, int *out_v) {
  static const std::regex re(R"(^i(?:8|32|64)\s+(-?\d+)$)");
  std::smatch m;
  if (!std::regex_match(tok, m, re)) return false;
  *out_v = std::stoi(m[1].str());
  return true;
}

struct MdTable {
  std::map<int, std::string> nodes;
  std::map<int, size_t> line_idx;
  int max_id = 0;
  int entry_id = -1;
};

MdTable parse_md_table(const std::vector<std::string> &lines) {
  MdTable t;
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

bool ir_is_pixel_shader(const std::string &ir) {
  return ir.find("!\"ps\"") != std::string::npos;
}

bool ir_is_sm66_plus(const std::string &ir) {
  static const std::regex re(R"(^!\d+\s*=\s*!\{!\"[a-z]+\",\s*i32\s+(\d+),\s*i32\s+(\d+)\}\s*$)");
  for (const auto &l : split_vpi_lines(ir)) {
    std::smatch m;
    if (std::regex_match(l, m, re)) {
      int maj = std::stoi(m[1].str()), min = std::stoi(m[2].str());
      return maj > 6 || (maj == 6 && min >= 6);
    }
  }
  return false;
}

int max_attr_id(const std::vector<std::string> &lines) {
  int m = 0;
  static const std::regex re(R"(^attributes #(\d+) =)");
  for (const auto &l : lines) {
    std::smatch sm;
    if (std::regex_search(l, sm, re)) m = std::max(m, std::stoi(sm[1].str()));
  }
  return m;
}

void ensure_type_def(std::vector<std::string> &lines, const std::string &prefix, const std::string &def) {
  for (const auto &l : lines)
    if (l.find(prefix) != std::string::npos) return;
  size_t pos = 0;
  for (size_t i = 0; i < lines.size(); i++) {
    if (lines[i].rfind("target ", 0) == 0 || lines[i].rfind("%", 0) == 0) pos = i + 1;
    if (lines[i].rfind("define ", 0) == 0) { if (!pos) pos = i; break; }
  }
  lines.insert(lines.begin() + (ptrdiff_t)pos, def);
}

void ensure_decl_line(std::vector<std::string> &lines, const std::string &prefix, const std::string &decl) {
  for (const auto &l : lines)
    if (l.find(prefix) != std::string::npos) return;
  size_t pos = lines.size();
  for (size_t i = 0; i < lines.size(); i++) {
    if (lines[i].rfind("attributes ", 0) == 0 || lines[i].rfind("!", 0) == 0) { pos = i; break; }
  }
  lines.insert(lines.begin() + (ptrdiff_t)pos, decl);
}

struct PsPatchCtx {
  bool producer_has_vpi = false;
  bool needs_vpd_cb = false;
};

thread_local PsPatchCtx *g_ps_ctx = nullptr;

int rewrite_ps_vpi_and_depth_ir(std::string &ir, std::string &err) {
  if (!g_ps_ctx) return 0;
  if (!ir_is_pixel_shader(ir)) return 0;
  const bool prod_vpi = g_ps_ctx->producer_has_vpi;
  const bool has_vpi_str = mem_contains(ir.data(), ir.size(), "SV_ViewportArrayIndex") ||
                           mem_contains(ir.data(), ir.size(), "VIEWPORTARRAYINDEX") ||
                           ir.find(", i8 5,") != std::string::npos;
  const bool has_depth_str = mem_contains(ir.data(), ir.size(), "SV_Depth") ||
                             mem_contains(ir.data(), ir.size(), "!\"DEPTH\"") ||
                             ir.find(", i8 17,") != std::string::npos ||
                             ir.find(", i8 18,") != std::string::npos ||
                             ir.find(", i8 19,") != std::string::npos;
  if (!has_vpi_str && !has_depth_str) return 0;

  auto lines = split_vpi_lines(ir);
  MdTable md = parse_md_table(lines);
  if (md.entry_id < 0 || !md.nodes.count(md.entry_id)) return 0;
  auto ep = split_md_elems(md.nodes[md.entry_id]);
  if (ep.size() < 5) return 0;
  int sigs_id = -1;
  if (!parse_md_ref(ep[2], &sigs_id) || !md.nodes.count(sigs_id)) return 0;
  auto sigs = split_md_elems(md.nodes[sigs_id]);
  if (sigs.size() < 3) return 0;

  int in_list_id = -1, out_list_id = -1;
  parse_md_ref(sigs[0], &in_list_id);
  parse_md_ref(sigs[1], &out_list_id);

  int vpi_in_node = -1;
  int vpi_in_sig_id = -1;
  int max_in_sig_id = -1;
  bool row30_used = false;
  std::vector<std::string> in_refs;
  if (in_list_id >= 0 && md.nodes.count(in_list_id)) {
    in_refs = split_md_elems(md.nodes[in_list_id]);
    for (const auto &r : in_refs) {
      int nid = -1;
      if (!parse_md_ref(r, &nid) || !md.nodes.count(nid)) continue;
      auto el = split_md_elems(md.nodes[nid]);
      if (el.size() < 11) continue;
      int sid = -1, sv = -1, srow = -1;
      parse_typed_int(el[0], &sid);
      parse_typed_int(el[3], &sv);
      parse_typed_int(el[8], &srow);
      if (sid > max_in_sig_id) max_in_sig_id = sid;
      if (srow == 30) row30_used = true;
      if (sv == 5 || el[1] == "!\"SV_ViewportArrayIndex\"") {
        vpi_in_node = nid;
        vpi_in_sig_id = sid;
      }
    }
  }

  int depth_out_sig_id = -1;
  if (out_list_id >= 0 && md.nodes.count(out_list_id)) {
    for (const auto &r : split_md_elems(md.nodes[out_list_id])) {
      int nid = -1;
      if (!parse_md_ref(r, &nid) || !md.nodes.count(nid)) continue;
      auto el = split_md_elems(md.nodes[nid]);
      if (el.size() < 11) continue;
      int sid = -1, sv = -1;
      parse_typed_int(el[0], &sid);
      parse_typed_int(el[3], &sv);
      if (sv == 17 || sv == 18 || sv == 19) {
        depth_out_sig_id = sid;
        break;
      }
    }
  }

  const bool do_vpi_remap = prod_vpi && vpi_in_node >= 0 && !row30_used;
  const bool do_depth_clamp = depth_out_sig_id >= 0;
  if (!do_vpi_remap && !do_depth_clamp) return 0;

  int next_id = md.max_id + 1;
  std::vector<std::string> extra_md;

  int idx0_id = -1;
  for (const auto &kv : md.nodes) {
    if (trim_vpi(kv.second) == "i32 0") { idx0_id = kv.first; break; }
  }
  auto get_idx0 = [&]() -> std::string {
    if (idx0_id < 0) {
      idx0_id = next_id++;
      extra_md.push_back("!" + std::to_string(idx0_id) + " = !{i32 0}");
    }
    return "!" + std::to_string(idx0_id);
  };

  int clamp_vpi_sig_id = -1;
  if (do_vpi_remap) {
    lines[md.line_idx[vpi_in_node]] =
        "!" + std::to_string(vpi_in_node) + " = !{i32 " + std::to_string(vpi_in_sig_id) +
        ", !\"D3DMTL_VPI\", i8 5, i8 0, " + get_idx0() + ", i8 1, i32 1, i8 1, i32 30, i8 0, null}";
    clamp_vpi_sig_id = vpi_in_sig_id;
  } else if (do_depth_clamp && prod_vpi && !row30_used) {
    clamp_vpi_sig_id = max_in_sig_id + 1;
    int new_el_id = next_id++;
    extra_md.push_back("!" + std::to_string(new_el_id) + " = !{i32 " + std::to_string(clamp_vpi_sig_id) +
                       ", !\"D3DMTL_VPI\", i8 5, i8 0, " + get_idx0() + ", i8 1, i32 1, i8 1, i32 30, i8 0, null}");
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

  bool sm66 = ir_is_sm66_plus(ir);
  int vpd_cb_rid = 0;
  std::string new_res_ref = ep[3];

  if (do_depth_clamp) {
    g_ps_ctx->needs_vpd_cb = true;
    std::string srv_slot = "null", uav_slot = "null", cb_slot = "null", smp_slot = "null";
    std::vector<std::string> existing_cb_refs;
    int res_id = -1;
    if (parse_md_ref(ep[3], &res_id) && md.nodes.count(res_id)) {
      auto rv = split_md_elems(md.nodes[res_id]);
      if (rv.size() >= 4) {
        srv_slot = rv[0]; uav_slot = rv[1]; cb_slot = rv[2]; smp_slot = rv[3];
        int cbl_id = -1;
        if (parse_md_ref(cb_slot, &cbl_id) && md.nodes.count(cbl_id)) {
          existing_cb_refs = split_md_elems(md.nodes[cbl_id]);
          for (const auto &cr : existing_cb_refs) {
            int cn = -1;
            if (!parse_md_ref(cr, &cn) || !md.nodes.count(cn)) continue;
            auto ce = split_md_elems(md.nodes[cn]);
            int rid = -1;
            if (!ce.empty() && parse_typed_int(ce[0], &rid)) vpd_cb_rid = std::max(vpd_cb_rid, rid + 1);
          }
        }
      }
    }

    if (!sm66) {
      const bool use_as2 = ir.find("addrspace(2)* undef") != std::string::npos;
      const std::string ptr_suf = use_as2 ? " addrspace(2)* undef" : "* undef";
      int cb_md = next_id++;
      extra_md.push_back("!" + std::to_string(cb_md) + " = !{i32 " + std::to_string(vpd_cb_rid) +
                         ", %dx.types.d3dmtl_vpd_cb" + ptr_suf + ", !\"D3DMTL_VPD_CB\", i32 " +
                         std::to_string(kVpDepthSpace) + ", i32 0, i32 1, i32 256, null}");
      std::string cbl;
      for (const auto &r : existing_cb_refs) { if (!cbl.empty()) cbl += ", "; cbl += r; }
      if (!cbl.empty()) cbl += ", ";
      cbl += "!" + std::to_string(cb_md);
      int new_cbl = next_id++;
      extra_md.push_back("!" + std::to_string(new_cbl) + " = !{" + cbl + "}");
      int new_res_id = next_id++;
      extra_md.push_back("!" + std::to_string(new_res_id) + " = !{" + srv_slot + ", " + uav_slot + ", !" +
                         std::to_string(new_cbl) + ", " + smp_slot + "}");
      new_res_ref = "!" + std::to_string(new_res_id);
      ep[3] = new_res_ref;
      lines[md.line_idx[md.entry_id]] =
          "!" + std::to_string(md.entry_id) + " = !{" + ep[0] + ", " + ep[1] + ", " + ep[2] + ", " + ep[3] + ", " + ep[4] + "}";
    }

    std::string ep_fn;
    {
      static const std::regex fn_re(R"(@([A-Za-z0-9_.$]+|"[^"]+"))");
      std::smatch fm;
      if (std::regex_search(ep[0], fm, fn_re)) ep_fn = fm[0].str();
    }

    static const std::regex st_re(
        R"(^(\s*)call void @dx\.op\.storeOutput\.f32\(i32 5, i32 (\d+), i32 ([^,]+), i8 (\d+), float ([^)]+)\).*$)");
    std::vector<std::string> pro;
    if (sm66) {
      pro.push_back("  %__vpd_cb0 = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 " +
                    std::to_string(kVpDepthSpace) + ", i8 2 }, i32 0, i1 false)");
      pro.push_back("  %__vpd_cb = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %__vpd_cb0, %dx.types.ResourceProperties { i32 13, i32 0 })");
    } else {
      pro.push_back("  %__vpd_cb = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 " +
                    std::to_string(vpd_cb_rid) + ", i32 0, i1 false)");
    }
    std::string idx_expr = "0";
    if (clamp_vpi_sig_id >= 0) {
      pro.push_back("  %__vpd_raw = call i32 @dx.op.loadInput.i32(i32 4, i32 " + std::to_string(clamp_vpi_sig_id) +
                    ", i32 0, i8 0, i32 undef)");
      pro.push_back("  %__vpd_ok = icmp ult i32 %__vpd_raw, 16");
      pro.push_back("  %__vpd_idx = select i1 %__vpd_ok, i32 %__vpd_raw, i32 0");
      idx_expr = "%__vpd_idx";
    }
    pro.push_back("  %__vpd_row = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle %__vpd_cb, i32 " +
                  idx_expr + ")");
    pro.push_back("  %__vpd_lo = extractvalue %dx.types.CBufRet.f32 %__vpd_row, 0");
    pro.push_back("  %__vpd_hi = extractvalue %dx.types.CBufRet.f32 %__vpd_row, 1");

    std::vector<std::string> out_lines;
    out_lines.reserve(lines.size() + 32);
    bool in_ep = false;
    bool pending_pro = false;
    bool inserted_pro = false;
    int uid = 0;
    for (const auto &l : lines) {
      if (trim_vpi(l).rfind("!dx.viewIdState = ", 0) == 0) continue;
      if (l.rfind("define ", 0) == 0 && !ep_fn.empty() && l.find(ep_fn + "(") != std::string::npos) {
        in_ep = true;
        out_lines.push_back(l);
        if (l.find('{') != std::string::npos) pending_pro = true;
        continue;
      }
      if (in_ep && !inserted_pro && !pending_pro && l.find('{') != std::string::npos) {
        out_lines.push_back(l);
        pending_pro = true;
        continue;
      }
      if (in_ep && pending_pro) {
        std::string tl = trim_vpi(l);
        if (tl.empty()) {
          out_lines.push_back(l);
          continue;
        }
        if (tl.back() == ':') {
          out_lines.push_back(l);
          for (const auto &pl : pro) out_lines.push_back(pl);
          pending_pro = false;
          inserted_pro = true;
          continue;
        }
        for (const auto &pl : pro) out_lines.push_back(pl);
        pending_pro = false;
        inserted_pro = true;
      }
      if (in_ep && l == "}") in_ep = false;
      std::smatch sm;
      if (in_ep && l.find("@dx.op.storeOutput.f32(") != std::string::npos && std::regex_match(l, sm, st_re)) {
        int sid = std::stoi(sm[2].str());
        if (sid == depth_out_sig_id) {
          const std::string ind = sm[1].str();
          const std::string row = trim_vpi(sm[3].str());
          const std::string col = sm[4].str();
          const std::string val = trim_vpi(sm[5].str());
          const std::string p = "%__vpd_c" + std::to_string(++uid) + "_";
          out_lines.push_back(ind + p + "bi = bitcast float " + val + " to i32");
          out_lines.push_back(ind + p + "ab = and i32 " + p + "bi, 2147483647");
          out_lines.push_back(ind + p + "nan = icmp ugt i32 " + p + "ab, 2139095040");
          out_lines.push_back(ind + p + "v0 = select i1 " + p + "nan, float %__vpd_lo, float " + val);
          out_lines.push_back(ind + p + "lt = fcmp olt float " + p + "v0, %__vpd_lo");
          out_lines.push_back(ind + p + "a = select i1 " + p + "lt, float %__vpd_lo, float " + p + "v0");
          out_lines.push_back(ind + p + "gt = fcmp ogt float " + p + "a, %__vpd_hi");
          out_lines.push_back(ind + p + "b = select i1 " + p + "gt, float %__vpd_hi, float " + p + "a");
          out_lines.push_back(ind + "call void @dx.op.storeOutput.f32(i32 5, i32 " + std::to_string(sid) +
                              ", i32 " + row + ", i8 " + col + ", float " + p + "b)");
          continue;
        }
      }
      out_lines.push_back(l);
    }
    lines.swap(out_lines);
    if (!inserted_pro) { err = "vpd: entry point not found"; return -1; }

    int next_attr = max_attr_id(lines) + 1;
    std::string a_ro = "#" + std::to_string(next_attr++);
    std::string a_rn = "#" + std::to_string(next_attr++);
    ensure_type_def(lines, "%dx.types.Handle =", "%dx.types.Handle = type { i8* }");
    ensure_type_def(lines, "%dx.types.CBufRet.f32 =", "%dx.types.CBufRet.f32 = type { float, float, float, float }");
    if (!sm66) {
      ensure_type_def(lines, "%dx.types.d3dmtl_vpd_cb =", "%dx.types.d3dmtl_vpd_cb = type { [16 x <4 x float>] }");
      ensure_decl_line(lines, "declare %dx.types.Handle @dx.op.createHandle(",
                       "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) " + a_ro);
    } else {
      ensure_type_def(lines, "%dx.types.ResBind =", "%dx.types.ResBind = type { i32, i32, i32, i8 }");
      ensure_type_def(lines, "%dx.types.ResourceProperties =", "%dx.types.ResourceProperties = type { i32, i32 }");
      ensure_decl_line(lines, "declare %dx.types.Handle @dx.op.createHandleFromBinding(",
                       "declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) " + a_rn);
      ensure_decl_line(lines, "declare %dx.types.Handle @dx.op.annotateHandle(",
                       "declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) " + a_rn);
    }
    ensure_decl_line(lines, "declare %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(",
                     "declare %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32, %dx.types.Handle, i32) " + a_ro);
    if (clamp_vpi_sig_id >= 0) {
      ensure_decl_line(lines, "declare i32 @dx.op.loadInput.i32(",
                       "declare i32 @dx.op.loadInput.i32(i32, i32, i32, i8, i32) " + a_rn);
    }
    size_t attr_pos = lines.size();
    for (size_t i = 0; i < lines.size(); i++) {
      if (lines[i].rfind("!", 0) == 0) { attr_pos = i; break; }
    }
    lines.insert(lines.begin() + (ptrdiff_t)attr_pos, "attributes " + a_rn + " = { nounwind readnone }");
    lines.insert(lines.begin() + (ptrdiff_t)attr_pos, "attributes " + a_ro + " = { nounwind readonly }");
    if (!sm66) {
      bool updated_res_named = false;
      for (auto &l : lines) {
        if (l.rfind("!dx.resources = ", 0) == 0) {
          l = "!dx.resources = !{" + new_res_ref + "}";
          updated_res_named = true;
          break;
        }
      }
      if (!updated_res_named) lines.push_back("!dx.resources = !{" + new_res_ref + "}");
    }
  } else {
    std::vector<std::string> cleaned;
    cleaned.reserve(lines.size());
    for (const auto &l : lines) {
      if (trim_vpi(l).rfind("!dx.viewIdState = ", 0) == 0) continue;
      cleaned.push_back(l);
    }
    lines.swap(cleaned);
  }

  for (const auto &em : extra_md) lines.push_back(em);
  ir = join_vpi_lines(lines);
  return 1;
}

}

bool bytecode_mentions_vpi(const void *code, size_t size) {
  return mem_contains(code, size, "SV_ViewportArrayIndex") || mem_contains(code, size, "VIEWPORTARRAYINDEX");
}

bool bytecode_mentions_depth_out(const void *code, size_t size) {
  return mem_contains(code, size, "SV_Depth") || mem_contains(code, size, "DEPTH");
}

int rewrite_dxil_vpi_producer(std::string &ir) {
  if (ir_is_pixel_shader(ir)) return 0;
  if (!mem_contains(ir.data(), ir.size(), "SV_ViewportArrayIndex") &&
      !mem_contains(ir.data(), ir.size(), "VIEWPORTARRAYINDEX") &&
      ir.find(", i8 5,") == std::string::npos) return 0;

  auto lines = split_vpi_lines(ir);
  MdTable md = parse_md_table(lines);
  if (md.entry_id < 0 || !md.nodes.count(md.entry_id)) return 0;
  auto ep = split_md_elems(md.nodes[md.entry_id]);
  if (ep.size() < 5) return 0;
  int sigs_id = -1;
  if (!parse_md_ref(ep[2], &sigs_id) || !md.nodes.count(sigs_id)) return 0;
  auto sigs = split_md_elems(md.nodes[sigs_id]);
  if (sigs.size() < 3) return 0;

  int out_list_id = -1;
  bool is_prim_sig = false;
  if (!parse_md_ref(sigs[1], &out_list_id) || !md.nodes.count(out_list_id)) out_list_id = -1;
  int prim_list_id = -1;
  if (!parse_md_ref(sigs[2], &prim_list_id) || !md.nodes.count(prim_list_id)) prim_list_id = -1;

  int target_list_id = -1;
  int vpi_sig_id = -1;
  int max_sig_id = -1;
  bool row30_used = false;
  std::vector<std::string> out_refs;

  auto scan_list = [&](int lid, bool prim) -> bool {
    if (lid < 0 || !md.nodes.count(lid)) return false;
    auto refs = split_md_elems(md.nodes[lid]);
    int found_sid = -1, max_sid = -1;
    bool r30 = false;
    for (const auto &r : refs) {
      int nid = -1;
      if (!parse_md_ref(r, &nid) || !md.nodes.count(nid)) continue;
      auto el = split_md_elems(md.nodes[nid]);
      if (el.size() < 11) continue;
      int sid = -1, sv = -1, srow = -1;
      parse_typed_int(el[0], &sid);
      parse_typed_int(el[3], &sv);
      parse_typed_int(el[8], &srow);
      if (sid > max_sid) max_sid = sid;
      if (srow == 30) r30 = true;
      if (sv == 5 || el[1] == "!\"SV_ViewportArrayIndex\"") found_sid = sid;
    }
    if (found_sid >= 0) {
      target_list_id = lid;
      is_prim_sig = prim;
      vpi_sig_id = found_sid;
      max_sig_id = max_sid;
      row30_used = r30;
      out_refs = std::move(refs);
      return true;
    }
    return false;
  };

  if (!scan_list(out_list_id, false) && !scan_list(prim_list_id, true)) return 0;

  int next_id = md.max_id + 1;
  std::vector<std::string> extra_md;
  int raw_sig_id = -1;
  if (!row30_used && !is_prim_sig) {
    int idx0_id = -1;
    for (const auto &kv : md.nodes) {
      if (trim_vpi(kv.second) == "i32 0") { idx0_id = kv.first; break; }
    }
    if (idx0_id < 0) {
      idx0_id = next_id++;
      extra_md.push_back("!" + std::to_string(idx0_id) + " = !{i32 0}");
    }
    raw_sig_id = max_sig_id + 1;
    int new_el_id = next_id++;
    extra_md.push_back("!" + std::to_string(new_el_id) + " = !{i32 " + std::to_string(raw_sig_id) +
                       ", !\"D3DMTL_VPI\", i8 5, i8 0, !" + std::to_string(idx0_id) +
                       ", i8 1, i32 1, i8 1, i32 30, i8 0, null}");
    out_refs.push_back("!" + std::to_string(new_el_id));
    std::string body;
    for (size_t i = 0; i < out_refs.size(); i++) {
      if (i) body += ", ";
      body += out_refs[i];
    }
    lines[md.line_idx[target_list_id]] = "!" + std::to_string(target_list_id) + " = !{" + body + "}";
  }

  static const std::regex st_out_re(
      R"(^(\s*)call void @dx\.op\.storeOutput\.i32\(i32 5, i32 (\d+), i32 ([^,]+), i8 (\d+), i32 ([^)]+)\).*$)");
  static const std::regex st_vo_re(
      R"(^(\s*)call void @dx\.op\.storeVertexOutput\.i32\(i32 171, i32 (\d+), i32 ([^,]+), i8 (\d+), i32 ([^,]+), i32 ([^)]+)\).*$)");
  static const std::regex st_po_re(
      R"(^(\s*)call void @dx\.op\.storePrimitiveOutput\.i32\(i32 172, i32 (\d+), i32 ([^,]+), i8 (\d+), i32 ([^,]+), i32 ([^)]+)\).*$)");

  int count = 0;
  int uid = 0;
  std::vector<std::string> out_lines;
  out_lines.reserve(lines.size() + 32);
  for (const auto &l : lines) {
    if (trim_vpi(l).rfind("!dx.viewIdState = ", 0) == 0) continue;
    std::smatch sm;
    if (!is_prim_sig && l.find("@dx.op.storeOutput.i32(") != std::string::npos && std::regex_match(l, sm, st_out_re)) {
      if (std::stoi(sm[2].str()) == vpi_sig_id) {
        const std::string ind = sm[1].str();
        const std::string row = trim_vpi(sm[3].str());
        const std::string col = sm[4].str();
        const std::string val = trim_vpi(sm[5].str());
        const std::string p = "%__vpi_p" + std::to_string(++uid) + "_";
        out_lines.push_back(ind + p + "ok = icmp ult i32 " + val + ", 16");
        out_lines.push_back(ind + p + "cl = select i1 " + p + "ok, i32 " + val + ", i32 0");
        out_lines.push_back(ind + "call void @dx.op.storeOutput.i32(i32 5, i32 " + std::to_string(vpi_sig_id) +
                            ", i32 " + row + ", i8 " + col + ", i32 " + p + "cl)");
        if (raw_sig_id >= 0) {
          out_lines.push_back(ind + "call void @dx.op.storeOutput.i32(i32 5, i32 " + std::to_string(raw_sig_id) +
                              ", i32 0, i8 0, i32 " + val + ")");
        }
        count++;
        continue;
      }
    }
    if (!is_prim_sig && l.find("@dx.op.storeVertexOutput.i32(") != std::string::npos && std::regex_match(l, sm, st_vo_re)) {
      if (std::stoi(sm[2].str()) == vpi_sig_id) {
        const std::string ind = sm[1].str();
        const std::string row = trim_vpi(sm[3].str());
        const std::string col = sm[4].str();
        const std::string val = trim_vpi(sm[5].str());
        const std::string vidx = trim_vpi(sm[6].str());
        const std::string p = "%__vpi_p" + std::to_string(++uid) + "_";
        out_lines.push_back(ind + p + "ok = icmp ult i32 " + val + ", 16");
        out_lines.push_back(ind + p + "cl = select i1 " + p + "ok, i32 " + val + ", i32 0");
        out_lines.push_back(ind + "call void @dx.op.storeVertexOutput.i32(i32 171, i32 " + std::to_string(vpi_sig_id) +
                            ", i32 " + row + ", i8 " + col + ", i32 " + p + "cl, i32 " + vidx + ")");
        if (raw_sig_id >= 0) {
          out_lines.push_back(ind + "call void @dx.op.storeVertexOutput.i32(i32 171, i32 " + std::to_string(raw_sig_id) +
                              ", i32 0, i8 0, i32 " + val + ", i32 " + vidx + ")");
        }
        count++;
        continue;
      }
    }
    if (is_prim_sig && l.find("@dx.op.storePrimitiveOutput.i32(") != std::string::npos && std::regex_match(l, sm, st_po_re)) {
      if (std::stoi(sm[2].str()) == vpi_sig_id) {
        const std::string ind = sm[1].str();
        const std::string row = trim_vpi(sm[3].str());
        const std::string col = sm[4].str();
        const std::string val = trim_vpi(sm[5].str());
        const std::string pidx = trim_vpi(sm[6].str());
        const std::string p = "%__vpi_p" + std::to_string(++uid) + "_";
        out_lines.push_back(ind + p + "ok = icmp ult i32 " + val + ", 16");
        out_lines.push_back(ind + p + "cl = select i1 " + p + "ok, i32 " + val + ", i32 0");
        out_lines.push_back(ind + "call void @dx.op.storePrimitiveOutput.i32(i32 172, i32 " + std::to_string(vpi_sig_id) +
                            ", i32 " + row + ", i8 " + col + ", i32 " + p + "cl, i32 " + pidx + ")");
        count++;
        continue;
      }
    }
    out_lines.push_back(l);
  }
  if (!count) return 0;
  for (const auto &em : extra_md) out_lines.push_back(em);
  ir = join_vpi_lines(out_lines);
  return count;
}

bool dxil_patch_ps_vpi_and_depth(const void *code, size_t size, bool producer_has_vpi, bool *out_needs_vpd_cb,
                                 std::vector<uint8_t> *out, std::string &err) {
  if (out_needs_vpd_cb) *out_needs_vpd_cb = false;
  PsPatchCtx ctx;
  ctx.producer_has_vpi = producer_has_vpi;
  g_ps_ctx = &ctx;
  int replaced = 0;
  bool ok = dxil_transform_ir(code, size, out, &replaced, err, rewrite_ps_vpi_and_depth_ir, "D3D12MTL_DUMP_VPI");
  g_ps_ctx = nullptr;
  if (out_needs_vpd_cb) *out_needs_vpd_cb = ok && replaced > 0 && ctx.needs_vpd_cb;
  return ok && replaced > 0;
}

}
