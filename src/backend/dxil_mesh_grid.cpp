#include "dxil_mesh_grid.hpp"

#include <algorithm>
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

thread_local bool g_mg_add_off = false;
thread_local bool g_mg_used_cb = false;

std::vector<std::string> split_mg_lines(const std::string &s) {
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

std::string join_mg_lines(const std::vector<std::string> &v) {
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

std::string trim_mg(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_mg_md(const std::string &body) {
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
        fields.push_back(trim_mg(body.substr(start, i - start)));
        start = i + 1;
      }
    }
  }
  if (start <= body.size()) fields.push_back(trim_mg(body.substr(start)));
  return fields;
}

int parse_mg_md_ref(const std::string &s) {
  size_t p = s.find('!');
  if (p == std::string::npos || p + 1 >= s.size() || s[p + 1] < '0' || s[p + 1] > '9') return -1;
  return std::atoi(s.c_str() + p + 1);
}

int parse_mg_int(const std::string &s, int def = 0) {
  size_t p = s.find_last_of(' ');
  const char *c = (p == std::string::npos) ? s.c_str() : s.c_str() + p + 1;
  if ((*c >= '0' && *c <= '9') || *c == '-') return std::atoi(c);
  return def;
}

int rewrite_mesh_grid_ir(std::string &ir, std::string &err) {
  g_mg_used_cb = false;
  const bool want_gid = g_mg_add_off && ir.find("@dx.op.groupId.i32") != std::string::npos;
  const bool has_dm = ir.find("@dx.op.dispatchMesh.") != std::string::npos;
  const bool has_mc = ir.find("@dx.op.setMeshOutputCounts") != std::string::npos;
  if (!want_gid && !has_dm && !has_mc) return 0;

  auto lines = split_mg_lines(ir);
  std::map<int, std::string> md_body;
  std::map<int, size_t> md_line;
  int max_md = 0, ep_id = -1, res_root_id = -1, sm_id = -1;
  static const std::regex node_re(R"(^!(\d+)\s*=\s*!\{(.*)\}\s*$)");
  static const std::regex ep_re(R"(^!dx\.entryPoints\s*=\s*!\{!(\d+)\})");
  static const std::regex res_re(R"(^!dx\.resources\s*=\s*!\{!(\d+)\})");
  static const std::regex sm_re(R"(^!dx\.shaderModel\s*=\s*!\{!(\d+)\})");
  for (size_t i = 0; i < lines.size(); i++) {
    const auto &l = lines[i];
    std::smatch m;
    if (l.rfind("!dx.entryPoints", 0) == 0 && std::regex_search(l, m, ep_re)) ep_id = std::atoi(m[1].str().c_str());
    else if (l.rfind("!dx.resources", 0) == 0 && std::regex_search(l, m, res_re)) res_root_id = std::atoi(m[1].str().c_str());
    else if (l.rfind("!dx.shaderModel", 0) == 0 && std::regex_search(l, m, sm_re)) sm_id = std::atoi(m[1].str().c_str());
    else if (!l.empty() && l[0] == '!' && std::regex_match(l, m, node_re)) {
      int id = std::atoi(m[1].str().c_str());
      if (id > max_md) max_md = id;
      md_body[id] = m[2].str();
      md_line[id] = i;
    }
  }
  if (ep_id < 0 || !md_body.count(ep_id)) return 0;
  auto epf = split_mg_md(md_body[ep_id]);
  if (epf.size() < 5) return 0;
  bool is_sm66 = false;
  if (sm_id >= 0 && md_body.count(sm_id)) {
    auto sf = split_mg_md(md_body[sm_id]);
    if (sf.size() >= 3) {
      int smaj = parse_mg_int(sf[1], 6), smin = parse_mg_int(sf[2], 5);
      if (smaj > 6 || (smaj == 6 && smin >= 6)) is_sm66 = true;
    }
  }
  int num_threads = 1;
  int prop_id = parse_mg_md_ref(epf[4]);
  if (prop_id >= 0 && md_body.count(prop_id)) {
    auto pf = split_mg_md(md_body[prop_id]);
    for (size_t i = 0; i + 1 < pf.size(); i += 2) {
      const int tag = parse_mg_int(pf[i], -1);
      if (tag == 4 || tag == 9) {
        int tid = parse_mg_md_ref(pf[i + 1]);
        if (tag == 9 && tid >= 0 && md_body.count(tid)) {
          auto sf = split_mg_md(md_body[tid]);
          tid = sf.empty() ? -1 : parse_mg_md_ref(sf[0]);
        }
        if (tid >= 0 && md_body.count(tid)) {
          auto tf = split_mg_md(md_body[tid]);
          if (tf.size() >= 3) {
            num_threads = std::max(1, parse_mg_int(tf[0], 1)) *
                          std::max(1, parse_mg_int(tf[1], 1)) *
                          std::max(1, parse_mg_int(tf[2], 1));
          }
        }
      } else if (tag == 10) {
        int aid = parse_mg_md_ref(pf[i + 1]);
        if (aid >= 0 && md_body.count(aid)) {
          auto sf = split_mg_md(md_body[aid]);
          if (sf.size() >= 2) {
            int tid = parse_mg_md_ref(sf[0]);
            if (tid >= 0 && md_body.count(tid)) {
              auto tf = split_mg_md(md_body[tid]);
              if (tf.size() >= 3) {
                num_threads = std::max(1, parse_mg_int(tf[0], 1)) *
                              std::max(1, parse_mg_int(tf[1], 1)) *
                              std::max(1, parse_mg_int(tf[2], 1));
              }
            }
          }
        }
      }
    }
  }
  const bool need_dm = has_dm && num_threads > 1;
  const bool need_mc = has_mc && num_threads > 1;
  if (!want_gid && !need_dm && !need_mc) return 0;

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

  uint32_t cb_rid = 0;
  std::vector<std::string> new_md;
  int next_md = max_md + 1;
  const std::string cb_ty = "%dx.types.d3dmtl_mg_cb";
  const bool use_as2 = ir.find("addrspace(2)* undef") != std::string::npos;
  const std::string cb_ptr = use_as2 ? " addrspace(2)* undef" : "* undef";
  bool added_res_root = false;
  std::string new_res_ref;

  if (want_gid) {
    int cb_list_id = -1;
    std::string srv_slot = "null", uav_slot = "null", cb_slot = "null", smp_slot = "null";
    if (res_root_id >= 0 && md_body.count(res_root_id)) {
      auto rf = split_mg_md(md_body[res_root_id]);
      if (rf.size() >= 4) {
        srv_slot = rf[0]; uav_slot = rf[1]; cb_slot = rf[2]; smp_slot = rf[3];
        cb_list_id = parse_mg_md_ref(rf[2]);
        if (cb_list_id >= 0 && md_body.count(cb_list_id))
          cb_rid = (uint32_t)split_mg_md(md_body[cb_list_id]).size();
      }
    }
    int cb_node_id = next_md++;
    new_md.push_back("!" + std::to_string(cb_node_id) + " = !{i32 " + std::to_string(cb_rid) + ", " + cb_ty +
                     cb_ptr + ", !\"D3DMTL_MG_CB\", i32 " + std::to_string(kMeshGridSpace) +
                     ", i32 0, i32 1, i32 16, null}");
    if (cb_list_id >= 0 && md_body.count(cb_list_id)) {
      std::string &cl = lines[md_line[cb_list_id]];
      cl.insert(cl.rfind('}'), ", !" + std::to_string(cb_node_id));
    } else {
      int nl = next_md++;
      new_md.push_back("!" + std::to_string(nl) + " = !{!" + std::to_string(cb_node_id) + "}");
      cb_slot = "!" + std::to_string(nl);
    }
    if (res_root_id >= 0 && md_body.count(res_root_id)) {
      lines[md_line[res_root_id]] = "!" + std::to_string(res_root_id) + " = !{" + srv_slot + ", " + uav_slot +
                                    ", " + cb_slot + ", " + smp_slot + "}";
    } else {
      int nr = next_md++;
      new_md.push_back("!" + std::to_string(nr) + " = !{" + srv_slot + ", " + uav_slot + ", " + cb_slot + ", " + smp_slot + "}");
      new_res_ref = "!" + std::to_string(nr);
      added_res_root = true;
      auto ef = epf;
      ef[3] = new_res_ref;
      std::string eb = "!" + std::to_string(ep_id) + " = !{";
      for (size_t i = 0; i < ef.size(); i++) { if (i) eb += ", "; eb += ef[i]; }
      eb += "}";
      lines[md_line[ep_id]] = eb;
    }
  }

  static const std::regex gid_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+i32\s+@dx\.op\.groupId\.i32\(i32\s+94,\s*i32\s+([^)]+)\)(.*)$)");
  static const std::regex dm_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+(@dx\.op\.dispatchMesh\.[^(]+)\(i32\s+173,\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*([^;]+?)\)\s*(;.*)?$)");
  static const std::regex mc_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.setMeshOutputCounts\(i32\s+168,\s*i32\s+([^,]+),\s*i32\s+([^)]+)\)(.*)$)");
  static const std::regex label_re(R"(^; <label>:(\d+).*)");
  static const std::regex named_label_re(R"(^([A-Za-z0-9_.$]+):(?:\s*;.*)?$)");

  std::unordered_map<std::string, std::string> struct_bodies;
  static const std::regex stdef_re(R"(^(%[\w.$-]+)\s*=\s*type\s*\{(.*)\}\s*$)");
  for (const auto &l : lines) {
    std::smatch sm;
    if (!l.empty() && l[0] == '%' && std::regex_match(l, sm, stdef_re)) {
      struct_bodies[sm[1].str()] = sm[2].str();
    }
  }
  struct PayLeaf {
    std::string gep_idx;
    std::string ty;
  };
  auto collect_leaves = [&](const std::string &root_ty, std::vector<PayLeaf> &leaves) {
    auto rec = [&](auto &&self, const std::string &t, const std::string &idx_path) -> bool {
      if (leaves.size() >= 128) return false;
      std::string tt = trim_mg(t);
      if (tt == "i32" || tt == "float" || tt == "i16" || tt == "half" || tt == "i64" || tt == "double" || tt == "i8") {
        leaves.push_back({idx_path, tt});
        return true;
      }
      if (!tt.empty() && tt[0] == '[') {
        size_t xpos = tt.find(" x ");
        if (xpos == std::string::npos || tt.back() != ']') return false;
        int n = std::atoi(tt.c_str() + 1);
        std::string ety = trim_mg(tt.substr(xpos + 3, tt.size() - xpos - 4));
        if (n <= 0 || n > 128) return false;
        for (int k = 0; k < n; k++) {
          if (!self(self, ety, idx_path + ", i32 " + std::to_string(k))) return false;
        }
        return true;
      }
      auto it = struct_bodies.find(tt);
      if (it == struct_bodies.end()) return false;
      auto flds = split_mg_md(it->second);
      for (size_t k = 0; k < flds.size(); k++) {
        if (!self(self, flds[k], idx_path + ", i32 " + std::to_string(k))) return false;
      }
      return !flds.empty();
    };
    if (!rec(rec, root_ty, "i32 0")) leaves.clear();
  };

  std::unordered_map<std::string, std::string> local_pay_allocas;
  std::unordered_map<std::string, std::string> local_pay_types;
  if (need_dm) {
    for (size_t i = def_line; i < end_line; i++) {
      std::smatch dm;
      if (lines[i].find("@dx.op.dispatchMesh.") != std::string::npos && std::regex_match(lines[i], dm, dm_re)) {
        std::string pay = trim_mg(dm[6].str());
        if (pay.find("addrspace(3)") == std::string::npos) {
          size_t star = pay.rfind('*');
          if (star != std::string::npos) {
            std::string pty = trim_mg(pay.substr(0, star));
            std::string rest = trim_mg(pay.substr(star + 1));
            size_t sp = rest.find_last_of(" \t");
            std::string pptr = (sp == std::string::npos) ? rest : rest.substr(sp + 1);
            if (!pty.empty() && !pptr.empty() && pptr[0] == '%') {
              std::vector<PayLeaf> tmp;
              collect_leaves(pty, tmp);
              if (!tmp.empty() && !local_pay_allocas.count(pptr)) {
                local_pay_allocas[pptr] = "%__mg_loc" + std::to_string(local_pay_allocas.size() + 1);
                local_pay_types[pptr] = pty;
              }
            }
          }
        }
      }
    }
  }
  auto subst_reg = [](std::string s, const std::string &from, const std::string &to) {
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
      const bool ok_before = (pos == 0 || (!std::isalnum((unsigned char)s[pos - 1]) && s[pos - 1] != '_' && s[pos - 1] != '.' && s[pos - 1] != '%'));
      const size_t end = pos + from.size();
      const bool ok_after = (end >= s.size() || (!std::isalnum((unsigned char)s[end]) && s[end] != '_' && s[end] != '.'));
      if (ok_before && ok_after) {
        s.replace(pos, from.size(), to);
        pos += to.size();
      } else {
        pos = end;
      }
    }
    return s;
  };

  std::vector<std::string> out;
  out.reserve(lines.size() + 128);
  std::string cur_orig = "0";
  std::map<std::string, std::string> last_block;
  int uid = 0, count = 0;
  bool used_gid = false, used_dm = false, used_mc = false;
  std::vector<std::string> dm_pay_globs;

  for (size_t i = 0; i < lines.size(); i++) {
    if (i == pro_line) {
      if (want_gid) {
        if (is_sm66) {
          out.push_back("  %__mg_cb0 = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 " +
                        std::to_string(kMeshGridSpace) + ", i8 2 }, i32 0, i1 false)");
          out.push_back("  %__mg_cb = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %__mg_cb0, %dx.types.ResourceProperties { i32 13, i32 16 })");
        } else {
          out.push_back("  %__mg_cb = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 " +
                        std::to_string(cb_rid) + ", i32 0, i1 false)");
        }
        out.push_back("  %__mg_r0 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %__mg_cb, i32 0)");
        out.push_back("  %__mg_ox = extractvalue %dx.types.CBufRet.i32 %__mg_r0, 0");
        out.push_back("  %__mg_oy = extractvalue %dx.types.CBufRet.i32 %__mg_r0, 1");
        out.push_back("  %__mg_oz = extractvalue %dx.types.CBufRet.i32 %__mg_r0, 2");
        used_gid = true;
      }
      if (need_dm || need_mc) {
        for (const auto &kv : local_pay_allocas) {
          out.push_back("  " + kv.second + " = alloca " + local_pay_types[kv.first] + ", align 4");
        }
        out.push_back("  %__mg_tid = call i32 @dx.op.flattenedThreadIdInGroup.i32(i32 96)");
        out.push_back("  %__mg_t0 = icmp eq i32 %__mg_tid, 0");
        out.push_back("  br i1 %__mg_t0, label %__mg_init, label %__mg_init_d");
        out.push_back("__mg_init:");
        if (need_dm) {
          out.push_back("  store i32 2147483647, i32 addrspace(3)* getelementptr inbounds ([4 x i32], [4 x i32] addrspace(3)* @__mg_dm, i32 0, i32 3), align 4");
        }
        if (need_mc) {
          out.push_back("  store i32 2147483647, i32 addrspace(3)* getelementptr inbounds ([3 x i32], [3 x i32] addrspace(3)* @__mg_mc, i32 0, i32 2), align 4");
        }
        out.push_back("  br label %__mg_init_d");
        out.push_back("__mg_init_d:");
        out.push_back("  call void @dx.op.barrier(i32 80, i32 9)");
        last_block["0"] = "__mg_init_d";
      }
    }
    const std::string &l = lines[i];
    if (i >= def_line && i < end_line) {
      std::smatch lm;
      if (i == def_line) cur_orig = "0";
      else if (l.compare(0, 10, "; <label>:") == 0 && std::regex_match(l, lm, label_re)) cur_orig = lm[1].str();
      else if (!l.empty() && l[0] != ' ' && l[0] != ';' && l[0] != '!' && l[0] != '}' &&
               std::regex_match(l, lm, named_label_re))
        cur_orig = lm[1].str();

      std::smatch m;
      if (want_gid && l.find("@dx.op.groupId.i32") != std::string::npos && std::regex_match(l, m, gid_re)) {
        const std::string ind = m[1].str(), dst = m[2].str(), dim = trim_mg(m[3].str()), tail = m[4].str();
        const std::string id = std::to_string(++uid);
        out.push_back(ind + "%__mg_g" + id + " = call i32 @dx.op.groupId.i32(i32 94, i32 " + dim + ")" + tail);
        std::string off_v;
        if (dim == "0") off_v = "%__mg_ox";
        else if (dim == "1") off_v = "%__mg_oy";
        else if (dim == "2") off_v = "%__mg_oz";
        else {
          out.push_back(ind + "%__mg_d0_" + id + " = icmp eq i32 " + dim + ", 0");
          out.push_back(ind + "%__mg_d1_" + id + " = icmp eq i32 " + dim + ", 1");
          out.push_back(ind + "%__mg_s0_" + id + " = select i1 %__mg_d1_" + id + ", i32 %__mg_oy, i32 %__mg_oz");
          out.push_back(ind + "%__mg_s1_" + id + " = select i1 %__mg_d0_" + id + ", i32 %__mg_ox, i32 %__mg_s0_" + id);
          off_v = "%__mg_s1_" + id;
        }
        out.push_back(ind + dst + " = add i32 %__mg_g" + id + ", " + off_v);
        count++;
        continue;
      }
      if (need_dm && l.find("@dx.op.dispatchMesh.") != std::string::npos && std::regex_match(l, m, dm_re)) {
        const std::string ind = m[1].str(), fn = m[2].str();
        const std::string gx = trim_mg(m[3].str()), gy = trim_mg(m[4].str()), gz = trim_mg(m[5].str());
        const std::string pay = trim_mg(m[6].str()), tail = m[7].str();
        const std::string id = std::to_string(++uid);
        std::string pay_ty, pay_ptr;
        if (pay.find("addrspace(3)") == std::string::npos) {
          size_t star = pay.rfind('*');
          if (star != std::string::npos) {
            pay_ty = trim_mg(pay.substr(0, star));
            std::string rest = trim_mg(pay.substr(star + 1));
            size_t sp = rest.find_last_of(" \t");
            pay_ptr = (sp == std::string::npos) ? rest : rest.substr(sp + 1);
          }
        }
        std::vector<PayLeaf> pay_leaves;
        const bool has_loc = !pay_ptr.empty() && local_pay_allocas.count(pay_ptr) != 0;
        if (has_loc) collect_leaves(pay_ty, pay_leaves);
        const bool stage_pay = has_loc && !pay_leaves.empty();
        const std::string loc_ptr = stage_pay ? local_pay_allocas[pay_ptr] : std::string();
        out.push_back(ind + "%__mg_du" + id + " = atomicrmw umin i32 addrspace(3)* getelementptr inbounds ([4 x i32], [4 x i32] addrspace(3)* @__mg_dm, i32 0, i32 3), i32 %__mg_tid monotonic");
        out.push_back(ind + "call void @dx.op.barrier(i32 80, i32 9)");
        out.push_back(ind + "%__mg_dw" + id + " = load i32, i32 addrspace(3)* getelementptr inbounds ([4 x i32], [4 x i32] addrspace(3)* @__mg_dm, i32 0, i32 3), align 4");
        out.push_back(ind + "%__mg_di" + id + " = icmp eq i32 %__mg_tid, %__mg_dw" + id);
        out.push_back(ind + "br i1 %__mg_di" + id + ", label %__mg_ds" + id + ", label %__mg_de" + id);
        out.push_back("__mg_ds" + id + ":");
        out.push_back(ind + "store i32 " + gx + ", i32 addrspace(3)* getelementptr inbounds ([4 x i32], [4 x i32] addrspace(3)* @__mg_dm, i32 0, i32 0), align 4");
        out.push_back(ind + "store i32 " + gy + ", i32 addrspace(3)* getelementptr inbounds ([4 x i32], [4 x i32] addrspace(3)* @__mg_dm, i32 0, i32 1), align 4");
        out.push_back(ind + "store i32 " + gz + ", i32 addrspace(3)* getelementptr inbounds ([4 x i32], [4 x i32] addrspace(3)* @__mg_dm, i32 0, i32 2), align 4");
        if (stage_pay) {
          for (size_t w = 0; w < pay_leaves.size(); w++) {
            const std::string ws = std::to_string(w);
            const auto &lf = pay_leaves[w];
            out.push_back(ind + "%__mg_psp" + id + "_" + ws + " = getelementptr inbounds " + pay_ty + ", " + pay_ty + "* " + loc_ptr + ", " + lf.gep_idx);
            out.push_back(ind + "%__mg_psv" + id + "_" + ws + " = load " + lf.ty + ", " + lf.ty + "* %__mg_psp" + id + "_" + ws);
            out.push_back(ind + "%__mg_psd" + id + "_" + ws + " = getelementptr inbounds " + pay_ty + ", " + pay_ty + "* " + pay_ptr + ", " + lf.gep_idx);
            out.push_back(ind + "store " + lf.ty + " %__mg_psv" + id + "_" + ws + ", " + lf.ty + "* %__mg_psd" + id + "_" + ws);
          }
        }
        out.push_back(ind + "br label %__mg_de" + id);
        out.push_back("__mg_de" + id + ":");
        out.push_back(ind + "call void @dx.op.barrier(i32 80, i32 9)");
        out.push_back(ind + "%__mg_dx" + id + " = load i32, i32 addrspace(3)* getelementptr inbounds ([4 x i32], [4 x i32] addrspace(3)* @__mg_dm, i32 0, i32 0), align 4");
        out.push_back(ind + "%__mg_dy" + id + " = load i32, i32 addrspace(3)* getelementptr inbounds ([4 x i32], [4 x i32] addrspace(3)* @__mg_dm, i32 0, i32 1), align 4");
        out.push_back(ind + "%__mg_dz" + id + " = load i32, i32 addrspace(3)* getelementptr inbounds ([4 x i32], [4 x i32] addrspace(3)* @__mg_dm, i32 0, i32 2), align 4");
        out.push_back(ind + "call void " + fn + "(i32 173, i32 %__mg_dx" + id + ", i32 %__mg_dy" + id + ", i32 %__mg_dz" + id + ", " + pay + ")" + tail);
        last_block[cur_orig] = "__mg_de" + id;
        used_dm = true;
        count++;
        continue;
      }
      if (need_mc && l.find("@dx.op.setMeshOutputCounts") != std::string::npos && std::regex_match(l, m, mc_re)) {
        const std::string ind = m[1].str(), vc = trim_mg(m[2].str()), pc = trim_mg(m[3].str()), tail = m[4].str();
        const std::string id = std::to_string(++uid);
        out.push_back(ind + "%__mg_mu" + id + " = atomicrmw umin i32 addrspace(3)* getelementptr inbounds ([3 x i32], [3 x i32] addrspace(3)* @__mg_mc, i32 0, i32 2), i32 %__mg_tid monotonic");
        out.push_back(ind + "call void @dx.op.barrier(i32 80, i32 9)");
        out.push_back(ind + "%__mg_mw" + id + " = load i32, i32 addrspace(3)* getelementptr inbounds ([3 x i32], [3 x i32] addrspace(3)* @__mg_mc, i32 0, i32 2), align 4");
        out.push_back(ind + "%__mg_mi" + id + " = icmp eq i32 %__mg_tid, %__mg_mw" + id);
        out.push_back(ind + "br i1 %__mg_mi" + id + ", label %__mg_ms" + id + ", label %__mg_me" + id);
        out.push_back("__mg_ms" + id + ":");
        out.push_back(ind + "store i32 " + vc + ", i32 addrspace(3)* getelementptr inbounds ([3 x i32], [3 x i32] addrspace(3)* @__mg_mc, i32 0, i32 0), align 4");
        out.push_back(ind + "store i32 " + pc + ", i32 addrspace(3)* getelementptr inbounds ([3 x i32], [3 x i32] addrspace(3)* @__mg_mc, i32 0, i32 1), align 4");
        out.push_back(ind + "br label %__mg_me" + id);
        out.push_back("__mg_me" + id + ":");
        out.push_back(ind + "call void @dx.op.barrier(i32 80, i32 9)");
        out.push_back(ind + "%__mg_mv" + id + " = load i32, i32 addrspace(3)* getelementptr inbounds ([3 x i32], [3 x i32] addrspace(3)* @__mg_mc, i32 0, i32 0), align 4");
        out.push_back(ind + "%__mg_mp" + id + " = load i32, i32 addrspace(3)* getelementptr inbounds ([3 x i32], [3 x i32] addrspace(3)* @__mg_mc, i32 0, i32 1), align 4");
        out.push_back(ind + "call void @dx.op.setMeshOutputCounts(i32 168, i32 %__mg_mv" + id + ", i32 %__mg_mp" + id + ")" + tail);
        last_block[cur_orig] = "__mg_me" + id;
        used_mc = true;
        count++;
        continue;
      }
    }
    if (i >= pro_line && i < end_line && !local_pay_allocas.empty()) {
      std::string ml = l;
      for (const auto &kv : local_pay_allocas) {
        if (ml.find(kv.first + " = ") == std::string::npos) ml = subst_reg(ml, kv.first, kv.second);
      }
      out.push_back(std::move(ml));
    } else {
      out.push_back(l);
    }
  }

  if (count == 0) return 0;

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

  if (added_res_root) out.push_back("!dx.resources = !{" + new_res_ref + "}");
  for (const auto &nn : new_md) out.push_back(nn);

  std::string text = join_mg_lines(out) + "\n";

  auto add_type = [&](const std::string &decl, const std::string &name) {
    if (text.find(name + " = type") != std::string::npos) return;
    size_t at = text.find("\n%");
    if (at == std::string::npos) at = text.find("\ndefine ");
    if (at != std::string::npos) text.insert(at + 1, decl + "\n");
  };
  if (used_gid) {
    add_type("%dx.types.Handle = type { i8* }", "%dx.types.Handle");
    add_type("%dx.types.CBufRet.i32 = type { i32, i32, i32, i32 }", "%dx.types.CBufRet.i32");
    add_type(cb_ty + " = type { [1 x <4 x i32>] }", cb_ty);
    if (is_sm66) {
      add_type("%dx.types.ResBind = type { i32, i32, i32, i8 }", "%dx.types.ResBind");
      add_type("%dx.types.ResourceProperties = type { i32, i32 }", "%dx.types.ResourceProperties");
    }
  }
  if (used_dm || used_mc) {
    std::string globs;
    if (used_dm) globs += "@__mg_dm = internal addrspace(3) global [4 x i32] undef, align 4\n";
    if (used_mc) globs += "@__mg_mc = internal addrspace(3) global [3 x i32] undef, align 4\n";
    for (const auto &pg : dm_pay_globs) globs += pg;
    size_t at = text.find("\ndefine ");
    if (at != std::string::npos) text.insert(at + 1, globs);
  }

  int max_attr = 10;
  static const std::regex attr_re(R"(attributes #(\d+) =)");
  for (auto it = std::sregex_iterator(text.begin(), text.end(), attr_re); it != std::sregex_iterator(); ++it) {
    max_attr = std::max(max_attr, std::stoi((*it)[1]));
  }
  const std::string a_nw = "#" + std::to_string(max_attr + 1);
  const std::string a_ro = "#" + std::to_string(max_attr + 2);
  const std::string a_rn = "#" + std::to_string(max_attr + 3);
  std::string decls;
  if (used_gid) {
    if (!is_sm66 && text.find("declare %dx.types.Handle @dx.op.createHandle(") == std::string::npos)
      decls += "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) " + a_ro + "\n";
    if (is_sm66 && text.find("declare %dx.types.Handle @dx.op.createHandleFromBinding(") == std::string::npos)
      decls += "declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) " + a_rn + "\n";
    if (is_sm66 && text.find("declare %dx.types.Handle @dx.op.annotateHandle(") == std::string::npos)
      decls += "declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) " + a_rn + "\n";
    if (text.find("declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(") == std::string::npos)
      decls += "declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32, %dx.types.Handle, i32) " + a_ro + "\n";
  }
  if (used_dm || used_mc) {
    if (text.find("declare i32 @dx.op.flattenedThreadIdInGroup.i32(") == std::string::npos)
      decls += "declare i32 @dx.op.flattenedThreadIdInGroup.i32(i32) " + a_rn + "\n";
    if (text.find("declare void @dx.op.barrier(") == std::string::npos)
      decls += "declare void @dx.op.barrier(i32, i32) " + a_nw + "\n";
  }
  if (!decls.empty()) {
    decls += "attributes " + a_nw + " = { nounwind }\n";
    decls += "attributes " + a_ro + " = { nounwind readonly }\n";
    decls += "attributes " + a_rn + " = { nounwind readnone }\n";
    size_t at = text.find("\nattributes ");
    if (at == std::string::npos) at = text.find("\n!");
    if (at != std::string::npos) text.insert(at + 1, decls);
  }

  g_mg_used_cb = used_gid;
  ir = std::move(text);
  return count;
}

uint64_t mg_hash(const void *code, size_t size, bool add_off) {
  uint64_t h = 14695981039346656037ull;
  const auto *b = static_cast<const uint8_t *>(code);
  for (size_t i = 0; i < size; i++) { h ^= b[i]; h *= 1099511628211ull; }
  h ^= (uint64_t)add_off;
  h *= 1099511628211ull;
  return h;
}

struct MgCache {
  std::vector<uint8_t> bytes;
  bool used_cb = false;
  int replaced = 0;
};

}

bool dxil_patch_mesh_grid(const void *code, size_t size, bool add_group_offset,
                          std::vector<uint8_t> *out, bool *out_uses_grid_cb, int *replaced, std::string &err) {
  if (replaced) *replaced = 0;
  if (out_uses_grid_cb) *out_uses_grid_cb = false;
  if (!code || size < 32 || !out) return false;
  const uint64_t hk = mg_hash(code, size, add_group_offset);
  static std::mutex mu;
  static std::unordered_map<uint64_t, MgCache> cache;
  {
    std::lock_guard<std::mutex> g(mu);
    auto it = cache.find(hk);
    if (it != cache.end()) {
      if (it->second.replaced > 0) *out = it->second.bytes;
      if (out_uses_grid_cb) *out_uses_grid_cb = it->second.used_cb;
      if (replaced) *replaced = it->second.replaced;
      return true;
    }
  }
  g_mg_add_off = add_group_offset;
  g_mg_used_cb = false;
  int rep = 0;
  bool ok = dxil_transform_ir(code, size, out, &rep, err, rewrite_mesh_grid_ir, "D3D12MTL_DUMP_MESH_GRID");
  bool ucb = g_mg_used_cb;
  if (ok) {
    if (replaced) *replaced = rep;
    if (out_uses_grid_cb) *out_uses_grid_cb = ucb;
    std::lock_guard<std::mutex> g(mu);
    if (cache.size() < 2048) cache[hk] = {rep > 0 ? *out : std::vector<uint8_t>{}, ucb, rep};
  }
  return ok;
}

}
