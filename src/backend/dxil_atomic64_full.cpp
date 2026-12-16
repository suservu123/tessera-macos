#include "dxil_atomic64_full.hpp"

#include <algorithm>
#include <cctype>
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

static constexpr uint32_t kLockSpace = 2147420100u;
thread_local bool g_a64_full_need_lock = false;

int enc6_a64(char c) {
  if (c >= 'a' && c <= 'z') return c - 'a';
  if (c >= 'A' && c <= 'Z') return 26 + (c - 'A');
  if (c >= '0' && c <= '9') return 52 + (c - '0');
  if (c == '.') return 62;
  if (c == '_') return 63;
  return -1;
}

bool bc_has_tok_a64(const uint8_t *buf, size_t len, const char *needle) {
  const size_t nlen = std::strlen(needle);
  if (!nlen || nlen > 30 || len < nlen) return false;
  for (size_t i = 0; i + nlen <= len; i++) {
    if (buf[i] == (uint8_t)needle[0] && std::memcmp(buf + i, needle, nlen) == 0) return true;
  }
  uint8_t codes[32];
  for (size_t i = 0; i < nlen; i++) {
    int v = enc6_a64(needle[i]);
    if (v < 0) return false;
    codes[i] = (uint8_t)v;
  }
  const size_t total_bits = nlen * 6;
  for (unsigned shift = 0; shift < 8; shift++) {
    const size_t span = (shift + total_bits + 7) / 8;
    if (span > len) continue;
    uint8_t pat[32] = {}, mask[32] = {};
    for (size_t i = 0; i < nlen; i++) {
      for (unsigned b = 0; b < 6; b++) {
        const size_t bp = shift + i * 6 + b;
        mask[bp >> 3] |= (uint8_t)(1u << (bp & 7u));
        if (codes[i] & (1u << b)) pat[bp >> 3] |= (uint8_t)(1u << (bp & 7u));
      }
    }
    const size_t lim = len - span;
    for (size_t pos = 0; pos <= lim; pos++) {
      if ((buf[pos] & mask[0]) != pat[0]) continue;
      if (span > 1 && (buf[pos + 1] & mask[1]) != pat[1]) continue;
      bool ok = true;
      for (size_t k = 2; k < span; k++) {
        if ((buf[pos + k] & mask[k]) != pat[k]) { ok = false; break; }
      }
      if (ok) return true;
    }
  }
  return false;
}

std::vector<std::string> split_lines_a64(const std::string &s) {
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

std::string join_lines_a64(const std::vector<std::string> &v) {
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

std::string trim_a64(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_md_a64(const std::string &body) {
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
      elems.push_back(trim_a64(body.substr(start, i - start)));
      start = i + 1;
    }
  }
  if (start <= body.size()) {
    std::string tail = trim_a64(body.substr(start));
    if (!tail.empty()) elems.push_back(std::move(tail));
  }
  return elems;
}

int parse_md_ref_a64(const std::string &tok) {
  if (tok.size() < 2 || tok[0] != '!') return -1;
  for (size_t i = 1; i < tok.size(); i++)
    if (!std::isdigit((unsigned char)tok[i])) return -1;
  return std::atoi(tok.c_str() + 1);
}

int parse_md_int_a64(const std::string &tok, int def = 0) {
  size_t sp = tok.find(' ');
  if (sp == std::string::npos) return def;
  return std::atoi(tok.c_str() + sp + 1);
}

struct UavRec {
  int node_id = -1;
  int rid = -1;
  int space = 0;
  int base_reg = 0;
  int kind = 0;
  std::string global_name;
};

struct HandleMeta {
  int kind = 11;
  int space = -1;
  int reg = -1;
  int rid = -1;
  uint32_t tag = 0;
  std::string base_var;
  std::string global_name;
  bool is_heap = false;
  bool needs_raw_conv = false;
};

bool is_tex_or_typed(int kind) {
  return kind == 1 || kind == 2 || kind == 4 || kind == 6 || kind == 7 || kind == 10;
}

void emit_i64_op(std::vector<std::string> &out, const std::string &ind, const std::string &p, int op, bool is_cas,
                 const std::string &old64, const std::string &val, const std::string &cmp, std::string &out_new64,
                 std::string &out_eq) {
  if (is_cas) {
    out.push_back(ind + p + "eq = icmp eq i64 " + old64 + ", " + cmp);
    out.push_back(ind + p + "nw = select i1 " + p + "eq, i64 " + val + ", i64 " + old64);
    out_new64 = p + "nw";
    out_eq = p + "eq";
    return;
  }
  switch (op) {
  case 0:
    out.push_back(ind + p + "nw = add i64 " + old64 + ", " + val);
    out_new64 = p + "nw";
    break;
  case 1:
    out.push_back(ind + p + "nw = and i64 " + old64 + ", " + val);
    out_new64 = p + "nw";
    break;
  case 2:
    out.push_back(ind + p + "nw = or i64 " + old64 + ", " + val);
    out_new64 = p + "nw";
    break;
  case 3:
    out.push_back(ind + p + "nw = xor i64 " + old64 + ", " + val);
    out_new64 = p + "nw";
    break;
  case 4:
    out.push_back(ind + p + "c = icmp slt i64 " + val + ", " + old64);
    out.push_back(ind + p + "nw = select i1 " + p + "c, i64 " + val + ", i64 " + old64);
    out_new64 = p + "nw";
    break;
  case 5:
    out.push_back(ind + p + "c = icmp sgt i64 " + val + ", " + old64);
    out.push_back(ind + p + "nw = select i1 " + p + "c, i64 " + val + ", i64 " + old64);
    out_new64 = p + "nw";
    break;
  case 6:
    out.push_back(ind + p + "c = icmp ult i64 " + val + ", " + old64);
    out.push_back(ind + p + "nw = select i1 " + p + "c, i64 " + val + ", i64 " + old64);
    out_new64 = p + "nw";
    break;
  case 7:
    out.push_back(ind + p + "c = icmp ugt i64 " + val + ", " + old64);
    out.push_back(ind + p + "nw = select i1 " + p + "c, i64 " + val + ", i64 " + old64);
    out_new64 = p + "nw";
    break;
  case 8:
  default:
    out_new64 = val;
    break;
  }
}

int rmw_op_code(const std::string &op) {
  if (op == "add") return 0;
  if (op == "and") return 1;
  if (op == "or") return 2;
  if (op == "xor") return 3;
  if (op == "min") return 4;
  if (op == "max") return 5;
  if (op == "umin") return 6;
  if (op == "umax") return 7;
  if (op == "xchg") return 8;
  return -1;
}

int rewrite_a64_full_ir(std::string &ir, std::string &err) {
  (void)err;
  g_a64_full_need_lock = false;
  const bool has_res_bin = ir.find("@dx.op.atomicBinOp.i64(") != std::string::npos;
  const bool has_res_cas = ir.find("@dx.op.atomicCompareExchange.i64(") != std::string::npos;
  const bool has_gs_rmw = ir.find("atomicrmw ") != std::string::npos && ir.find("i64 addrspace(3)*") != std::string::npos;
  const bool has_gs_cas = ir.find("cmpxchg ") != std::string::npos && ir.find("i64 addrspace(3)*") != std::string::npos;
  if (!has_res_bin && !has_res_cas && !has_gs_rmw && !has_gs_cas) return 0;

  auto lines = split_lines_a64(ir);

  std::unordered_map<int, size_t> md_line;
  int max_md = 0;
  static const std::regex md_def_re(R"(^!(\d+)\s*=\s*!\{(.*)\}\s*$)");
  for (size_t i = 0; i < lines.size(); i++) {
    std::smatch m;
    if (lines[i].size() > 2 && lines[i][0] == '!' && std::isdigit((unsigned char)lines[i][1]) &&
        std::regex_match(lines[i], m, md_def_re)) {
      int id = std::atoi(m[1].str().c_str());
      md_line[id] = i;
      if (id > max_md) max_md = id;
    }
  }

  bool is_lib = false;
  bool is_sm66 = (ir.find("@dx.op.createHandleFromBinding") != std::string::npos ||
                  ir.find("@dx.op.createHandleFromHeap") != std::string::npos ||
                  ir.find("@dx.op.annotateHandle") != std::string::npos);
  for (const auto &l : lines) {
    if (l.rfind("!dx.shaderModel = !{!", 0) == 0) {
      size_t p = l.find('!', 16);
      int sid = (p != std::string::npos) ? std::atoi(l.c_str() + p + 1) : -1;
      auto it = md_line.find(sid);
      if (it != md_line.end()) {
        const std::string &sl = lines[it->second];
        if (sl.find("!\"lib\"") != std::string::npos) is_lib = true;
        std::smatch sm;
        if (std::regex_search(sl, sm, std::regex(R"(i32\s+(\d+),\s*i32\s+(\d+))"))) {
          int maj = std::atoi(sm[1].str().c_str());
          int min = std::atoi(sm[2].str().c_str());
          if (maj > 6 || (maj == 6 && min >= 6)) is_sm66 = true;
        }
      }
    }
  }
  if (ir.find("dx.op.createHandleForLib") != std::string::npos) is_lib = true;

  int res_root_id = -1;
  int uav_list_id = -1;
  std::vector<UavRec> uav_recs;
  int max_uav_rid = -1;
  for (const auto &l : lines) {
    std::smatch m;
    if (l.rfind("!dx.resources = !{!", 0) == 0 && std::regex_match(l, m, std::regex(R"(^!dx\.resources\s*=\s*!\{!(\d+)\}.*)"))) {
      res_root_id = std::atoi(m[1].str().c_str());
      break;
    }
  }
  if (res_root_id >= 0 && md_line.count(res_root_id)) {
    const std::string &rl = lines[md_line[res_root_id]];
    size_t ob = rl.find("!{"), cb = rl.rfind('}');
    if (ob != std::string::npos && cb != std::string::npos) {
      auto slots = split_md_a64(rl.substr(ob + 2, cb - ob - 2));
      if (slots.size() >= 2) uav_list_id = parse_md_ref_a64(slots[1]);
    }
  }
  if (uav_list_id >= 0 && md_line.count(uav_list_id)) {
    const std::string &ul = lines[md_line[uav_list_id]];
    size_t ob = ul.find("!{"), cb = ul.rfind('}');
    if (ob != std::string::npos && cb != std::string::npos) {
      auto refs = split_md_a64(ul.substr(ob + 2, cb - ob - 2));
      for (const auto &rf : refs) {
        int nid = parse_md_ref_a64(rf);
        if (nid < 0 || !md_line.count(nid)) continue;
        const std::string &rec = lines[md_line[nid]];
        size_t o2 = rec.find("!{"), c2 = rec.rfind('}');
        if (o2 == std::string::npos || c2 == std::string::npos) continue;
        auto f = split_md_a64(rec.substr(o2 + 2, c2 - o2 - 2));
        if (f.size() < 11) continue;
        UavRec u;
        u.node_id = nid;
        u.rid = parse_md_int_a64(f[0], -1);
        u.space = parse_md_int_a64(f[3], 0);
        u.base_reg = parse_md_int_a64(f[4], 0);
        u.kind = parse_md_int_a64(f[6], 11);
        size_t atp = f[1].find('@');
        if (atp != std::string::npos) u.global_name = trim_a64(f[1].substr(atp));
        if (u.rid > max_uav_rid) max_uav_rid = u.rid;
        uav_recs.push_back(u);
      }
    }
  }

  static const std::regex ab_re(
      R"(^(\s*)(?:(%[\w.$-]+)\s*=\s*)?call\s+i64\s+@dx\.op\.atomicBinOp\.i64\(i32\s+78,\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i64\s+([^)]+)\)(?:\s*#\d+)?(?:\s*;.*)?$)");
  static const std::regex cas_re(
      R"(^(\s*)(?:(%[\w.$-]+)\s*=\s*)?call\s+i64\s+@dx\.op\.atomicCompareExchange\.i64\(i32\s+79,\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i64\s+([^,]+),\s*i64\s+([^)]+)\)(?:\s*#\d+)?(?:\s*;.*)?$)");
  static const std::regex rmw_re(
      R"(^(\s*)(?:(%[\w.$-]+)\s*=\s*)?atomicrmw\s+(?:volatile\s+)?(add|and|or|xor|min|max|umin|umax|xchg)\s+i64\s+addrspace\(3\)\*\s+(.+),\s*i64\s+([^,\s]+)\s+(?:singlethread\s+)?([a-z_]+)(?:\s*;.*)?$)");
  static const std::regex gcas_re(
      R"(^(\s*)(?:(%[\w.$-]+)\s*=\s*)?cmpxchg\s+(?:weak\s+)?(?:volatile\s+)?i64\s+addrspace\(3\)\*\s+(.+),\s*i64\s+([^,]+),\s*i64\s+([^,\s]+)\s+(?:singlethread\s+)?([a-z_]+)\s+([a-z_]+)(?:\s*;.*)?$)");
  static const std::regex bind_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*call\s+%dx\.types\.Handle\s+@dx\.op\.createHandleFromBinding\(i32\s+217,\s*%dx\.types\.ResBind\s*\{\s*i32\s+(\d+),\s*i32\s+(\d+),\s*i32\s+(\d+),\s*i8\s+1\s*\}.*)");
  static const std::regex heap_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*call\s+%dx\.types\.Handle\s+@dx\.op\.createHandleFromHeap\(i32\s+218,\s*i32\s+([^,]+),\s*i1\s+false,.*)");
  static const std::regex annot_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+%dx\.types\.Handle\s+@dx\.op\.annotateHandle\(i32\s+216,\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*%dx\.types\.ResourceProperties\s*\{\s*i32\s+(\d+),\s*i32\s+(\d+)\s*\}\)(.*)$)");
  static const std::regex ch57_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*call\s+%dx\.types\.Handle\s+@dx\.op\.createHandle\(i32\s+57,\s*i8\s+1,\s*i32\s+(\d+),.*)");
  static const std::regex load_glb_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*load\s+[^,]+,\s*[^*]+\*\s+(@(?:"[^"]+"|[\w.$-]+))(?:\s*,.*)?$)");
  static const std::regex gep_glb_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*getelementptr\b.*?\*\s+(@(?:"[^"]+"|[\w.$-]+))\s*,.*)");
  static const std::regex chlib_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*call\s+%dx\.types\.Handle\s+@"?dx\.op\.createHandleForLib\.[^(]+\(i32\s+160,\s*.+?\s+(%[\w.$-]+)\).*$)");
  static const std::regex load_tex_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+%dx\.types\.ResRet\.i32\s+@dx\.op\.textureLoad\.i32\(i32\s+66,\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^)]+)\)(.*)$)");
  static const std::regex store_tex_re(
      R"(^(\s*)call\s+void\s+@dx\.op\.textureStore\.i32\(i32\s+67,\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i8\s+([^)]+)\)(.*)$)");
  static const std::regex load_buf_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+%dx\.types\.ResRet\.i32\s+@dx\.op\.bufferLoad\.i32\(i32\s+68,\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*i32\s+([^,]+),\s*i32\s+([^)]+)\)(.*)$)");
  static const std::regex store_buf_re(
      R"(^(\s*)call\s+void\s+@dx\.op\.bufferStore\.i32\(i32\s+69,\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i8\s+([^)]+)\)(.*)$)");
  static const std::regex name_re(R"(%[\w.$-]+)");

  std::unordered_map<std::string, int> var_uses;
  std::unordered_map<std::string, std::pair<int, int>> bind_map;
  std::set<std::string> heap_set;
  std::unordered_map<std::string, std::string> val_to_global;
  std::unordered_map<std::string, HandleMeta> handles;
  uint32_t next_tag = 1;

  for (const auto &l : lines) {
    for (auto it = std::sregex_iterator(l.begin(), l.end(), name_re); it != std::sregex_iterator(); ++it)
      var_uses[it->str()]++;
    std::smatch m;
    if (l.find("@dx.op.createHandleFromBinding(") != std::string::npos && std::regex_match(l, m, bind_re)) {
      bind_map[m[1].str()] = {std::atoi(m[4].str().c_str()), std::atoi(m[2].str().c_str())};
    } else if (l.find("@dx.op.createHandleFromHeap(") != std::string::npos && std::regex_match(l, m, heap_re)) {
      heap_set.insert(m[1].str());
    } else if (l.find("getelementptr") != std::string::npos && std::regex_match(l, m, gep_glb_re)) {
      val_to_global[m[1].str()] = m[2].str();
    } else if (l.find(" = load ") != std::string::npos && std::regex_match(l, m, load_glb_re)) {
      val_to_global[m[1].str()] = m[2].str();
    } else if (l.find(" = load ") != std::string::npos) {
      static const std::regex load_ptr_re(R"(^\s*(%[\w.$-]+)\s*=\s*load\s+[^,]+,\s*[^*]+\*\s+(%[\w.$-]+)(?:\s*,.*)?$)");
      if (std::regex_match(l, m, load_ptr_re)) {
        auto git = val_to_global.find(m[2].str());
        if (git != val_to_global.end()) val_to_global[m[1].str()] = git->second;
      }
    } else if (l.find("@dx.op.annotateHandle(") != std::string::npos && std::regex_match(l, m, annot_re)) {
      HandleMeta hm;
      hm.base_var = m[3].str();
      hm.kind = std::atoi(m[4].str().c_str()) & 0xff;
      hm.tag = next_tag++;
      if (bind_map.count(hm.base_var)) {
        hm.space = bind_map[hm.base_var].first;
        hm.reg = bind_map[hm.base_var].second;
      } else if (heap_set.count(hm.base_var)) {
        hm.is_heap = true;
      }
      handles[m[2].str()] = hm;
    } else if (l.find("@dx.op.createHandle(") != std::string::npos && std::regex_match(l, m, ch57_re)) {
      HandleMeta hm;
      hm.rid = std::atoi(m[2].str().c_str());
      hm.tag = next_tag++;
      for (const auto &u : uav_recs) {
        if (u.rid == hm.rid) {
          hm.kind = u.kind;
          hm.space = u.space;
          hm.reg = u.base_reg;
          break;
        }
      }
      handles[m[1].str()] = hm;
    } else if (l.find("dx.op.createHandleForLib") != std::string::npos && std::regex_match(l, m, chlib_re)) {
      HandleMeta hm;
      hm.tag = next_tag++;
      auto git = val_to_global.find(m[2].str());
      if (git != val_to_global.end()) {
        hm.global_name = git->second;
        for (const auto &u : uav_recs) {
          if (u.global_name == hm.global_name) {
            hm.rid = u.rid;
            hm.kind = u.kind;
            hm.space = u.space;
            hm.reg = u.base_reg;
            break;
          }
        }
      }
      handles[m[1].str()] = hm;
    }
  }

  std::set<std::string> atomic_handles;
  std::unordered_map<std::string, int> handle_mono_op;
  std::set<size_t> fn_has_res_atomic;
  std::set<size_t> fn_has_gs_atomic;
  size_t cur_fn_idx = (size_t)-1;
  bool any_res_atomic = false;
  bool any_gs_atomic = false;

  for (size_t i = 0; i < lines.size(); i++) {
    const auto &l = lines[i];
    if (l.rfind("define ", 0) == 0) cur_fn_idx = i;
    if (l == "}") cur_fn_idx = (size_t)-1;
    std::smatch m;
    if (has_res_bin && l.find("@dx.op.atomicBinOp.i64(") != std::string::npos && std::regex_match(l, m, ab_re)) {
      const std::string dst = m[2].str();
      const std::string h = m[3].str();
      const int op = std::atoi(m[4].str().c_str());
      atomic_handles.insert(h);
      any_res_atomic = true;
      if (cur_fn_idx != (size_t)-1) fn_has_res_atomic.insert(cur_fn_idx);
      const bool dst_used = !dst.empty() && var_uses[dst] > 1;
      auto it = handle_mono_op.find(h);
      if (dst_used || (op != 6 && op != 7)) {
        handle_mono_op[h] = -1;
      } else if (it == handle_mono_op.end()) {
        handle_mono_op[h] = op;
      } else if (it->second != op) {
        it->second = -1;
      }
    } else if (has_res_cas && l.find("@dx.op.atomicCompareExchange.i64(") != std::string::npos && std::regex_match(l, m, cas_re)) {
      const std::string h = m[3].str();
      atomic_handles.insert(h);
      handle_mono_op[h] = -1;
      any_res_atomic = true;
      if (cur_fn_idx != (size_t)-1) fn_has_res_atomic.insert(cur_fn_idx);
    } else if (has_gs_rmw && l.find("atomicrmw ") != std::string::npos && l.find("i64 addrspace(3)*") != std::string::npos &&
               std::regex_match(l, m, rmw_re)) {
      any_gs_atomic = true;
      if (cur_fn_idx != (size_t)-1) fn_has_gs_atomic.insert(cur_fn_idx);
    } else if (has_gs_cas && l.find("cmpxchg ") != std::string::npos && l.find("i64 addrspace(3)*") != std::string::npos &&
               std::regex_match(l, m, gcas_re)) {
      any_gs_atomic = true;
      if (cur_fn_idx != (size_t)-1) fn_has_gs_atomic.insert(cur_fn_idx);
    }
  }

  if (!any_res_atomic && !any_gs_atomic) return 0;

  std::set<std::string> conv_handles;
  std::set<std::pair<int, int>> conv_binds;
  std::set<int> conv_rids;
  std::set<std::string> conv_globals;
  for (const auto &h : atomic_handles) {
    auto it = handles.find(h);
    if (it != handles.end() && is_tex_or_typed(it->second.kind)) {
      it->second.needs_raw_conv = true;
      conv_handles.insert(h);
      if (it->second.space >= 0 && it->second.reg >= 0) conv_binds.insert({it->second.space, it->second.reg});
      if (it->second.rid >= 0) conv_rids.insert(it->second.rid);
      if (!it->second.global_name.empty()) conv_globals.insert(it->second.global_name);
    }
  }
  for (auto &[h, hm] : handles) {
    if (conv_handles.count(h)) continue;
    if (is_tex_or_typed(hm.kind)) {
      if ((hm.space >= 0 && hm.reg >= 0 && conv_binds.count({hm.space, hm.reg})) ||
          (hm.rid >= 0 && conv_rids.count(hm.rid)) ||
          (!hm.global_name.empty() && conv_globals.count(hm.global_name))) {
        hm.needs_raw_conv = true;
        conv_handles.insert(h);
      }
    }
  }

  int lock_rid = max_uav_rid + 1;
  bool use_raw_load = false;
  bool use_raw_store = false;
  bool use_barrier = false;
  bool use_gid = false;
  bool use_ray_idx = false;
  bool use_bin32 = false;
  bool use_cas32 = false;
  bool use_wave = false;

  std::vector<std::string> out;
  out.reserve(lines.size() + 256);
  int uid = 0;
  int fn_uid = 0;

  static const std::regex label_cmt_re(R"(^; <label>:(\d+).*)");
  static const std::regex label_def_re(R"(^([A-Za-z0-9_.$"-]+):\s*(?:;.*)?$)");

  auto emit_offset_for_handle = [&](std::vector<std::string> &dst_out, const std::string &ind, const std::string &p,
                                    const std::string &h, const HandleMeta &hm, const std::string &c0,
                                    const std::string &c1, const std::string &c2, std::string &lo_c0,
                                    std::string &lo_c1, std::string &hi_c0, std::string &hi_c1,
                                    std::string &hash_seed) {
    if (hm.kind == 12) {
      const std::string off1 = (c1 == "undef") ? "0" : c1;
      lo_c0 = c0;
      lo_c1 = off1;
      hi_c0 = c0;
      dst_out.push_back(ind + p + "c1h = add i32 " + off1 + ", 4");
      hi_c1 = p + "c1h";
      dst_out.push_back(ind + p + "hs0 = mul i32 " + c0 + ", 17");
      dst_out.push_back(ind + p + "hs1 = add i32 " + p + "hs0, " + off1);
      hash_seed = p + "hs1";
      return;
    }
    if (hm.kind == 11) {
      lo_c0 = c0;
      lo_c1 = "undef";
      dst_out.push_back(ind + p + "hi = add i32 " + c0 + ", 4");
      hi_c0 = p + "hi";
      hi_c1 = "undef";
      hash_seed = c0;
      return;
    }
    if (hm.kind == 10) {
      dst_out.push_back(ind + p + "lo = shl i32 " + c0 + ", 3");
      dst_out.push_back(ind + p + "hi = add i32 " + p + "lo, 4");
      lo_c0 = p + "lo";
      lo_c1 = "undef";
      hi_c0 = p + "hi";
      hi_c1 = "undef";
      hash_seed = p + "lo";
      return;
    }
    dst_out.push_back(ind + p + "col = shl i32 " + c0 + ", 3");
    if (hm.kind == 1) {
      dst_out.push_back(ind + p + "lo = add i32 " + p + "col, 256");
    } else if (hm.kind == 2 || hm.kind == 6) {
      use_raw_load = true;
      dst_out.push_back(ind + p + "hdr = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle " +
                        h + ", i32 0, i32 undef, i8 1, i32 4)");
      dst_out.push_back(ind + p + "rp = extractvalue %dx.types.ResRet.i32 " + p + "hdr, 0");
      dst_out.push_back(ind + p + "row = mul i32 " + c1 + ", " + p + "rp");
      dst_out.push_back(ind + p + "lo0 = add i32 " + p + "row, " + p + "col");
      dst_out.push_back(ind + p + "lo = add i32 " + p + "lo0, 256");
    } else {
      use_raw_load = true;
      dst_out.push_back(ind + p + "hdr = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle " +
                        h + ", i32 0, i32 undef, i8 3, i32 4)");
      dst_out.push_back(ind + p + "rp = extractvalue %dx.types.ResRet.i32 " + p + "hdr, 0");
      dst_out.push_back(ind + p + "sp = extractvalue %dx.types.ResRet.i32 " + p + "hdr, 1");
      dst_out.push_back(ind + p + "sl = mul i32 " + c2 + ", " + p + "sp");
      dst_out.push_back(ind + p + "row = mul i32 " + c1 + ", " + p + "rp");
      dst_out.push_back(ind + p + "lo0 = add i32 " + p + "sl, " + p + "row");
      dst_out.push_back(ind + p + "lo1 = add i32 " + p + "lo0, " + p + "col");
      dst_out.push_back(ind + p + "lo = add i32 " + p + "lo1, 256");
    }
    dst_out.push_back(ind + p + "hi = add i32 " + p + "lo, 4");
    lo_c0 = p + "lo";
    lo_c1 = "undef";
    hi_c0 = p + "hi";
    hi_c1 = "undef";
    hash_seed = p + "lo";
  };

  size_t i = 0;
  int replaced = 0;
  while (i < lines.size()) {
    if (lines[i].rfind("define ", 0) != 0) {
      out.push_back(lines[i]);
      i++;
      continue;
    }
    const size_t fn_start = i;
    size_t fn_end = i;
    while (fn_end < lines.size() && lines[fn_end] != "}") fn_end++;
    if (fn_end >= lines.size()) {
      while (i < lines.size()) out.push_back(lines[i++]);
      break;
    }

    const bool this_res = fn_has_res_atomic.count(fn_start) != 0;
    const bool this_gs = fn_has_gs_atomic.count(fn_start) != 0;
    if (!this_res && !this_gs) {
      for (size_t k = fn_start; k <= fn_end; k++) out.push_back(lines[k]);
      i = fn_end + 1;
      continue;
    }

    std::vector<std::string> fout;
    fout.reserve((fn_end - fn_start + 1) * 4);
    std::string cur_orig = "0";
    std::unordered_map<std::string, std::string> last_block;
    const std::string lh_name = "%__a64_lh_" + std::to_string(++fn_uid);
    bool emitted_res_prologue = false;

    auto emit_res_prologue = [&]() {
      if (emitted_res_prologue || (!this_res && !this_gs)) return;
      emitted_res_prologue = true;
      g_a64_full_need_lock = true;
      if (is_lib) {
        fout.push_back("  " + lh_name + "_lv = load %struct.RWByteAddressBuffer, %struct.RWByteAddressBuffer* @__a64_lock_buf, align 4");
        fout.push_back("  " + lh_name + " = call %dx.types.Handle @dx.op.createHandleForLib.struct.RWByteAddressBuffer(i32 160, %struct.RWByteAddressBuffer " +
                       lh_name + "_lv)");
      } else if (is_sm66) {
        fout.push_back("  " + lh_name + "_b = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 " +
                       std::to_string(kLockSpace) + ", i8 1 }, i32 0, i1 false)");
        fout.push_back("  " + lh_name + " = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle " +
                       lh_name + "_b, %dx.types.ResourceProperties { i32 4107, i32 0 })");
      } else {
        fout.push_back("  " + lh_name + " = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 1, i32 " +
                       std::to_string(lock_rid) + ", i32 0, i1 false)");
      }
    };

    for (size_t k = fn_start; k <= fn_end; k++) {
      const std::string &l = lines[k];
      if (k == fn_start) {
        fout.push_back(l);
        continue;
      }
      if (k == fn_end) {
        fout.push_back(l);
        continue;
      }
      std::smatch m;
      if (l.rfind("; <label>:", 0) == 0 && std::regex_match(l, m, label_cmt_re)) {
        cur_orig = m[1].str();
        fout.push_back(l);
        continue;
      }
      if (!l.empty() && l[0] != ' ' && l[0] != '\t' && l[0] != ';' && std::regex_match(l, m, label_def_re)) {
        cur_orig = m[1].str();
        fout.push_back(l);
        continue;
      }
      if (!emitted_res_prologue) {
        emit_res_prologue();
      }

      if (l.find("@dx.op.annotateHandle(") != std::string::npos && std::regex_match(l, m, annot_re)) {
        if (conv_handles.count(m[2].str())) {
          fout.push_back(m[1].str() + m[2].str() +
                         " = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle " + m[3].str() +
                         ", %dx.types.ResourceProperties { i32 4107, i32 0 })" + m[6].str());
          continue;
        }
      }

      if (l.find("@dx.op.textureLoad.i32(") != std::string::npos && std::regex_match(l, m, load_tex_re) &&
          conv_handles.count(m[3].str())) {
        const std::string ind = m[1].str(), dst = m[2].str(), h = m[3].str();
        const std::string c0 = trim_a64(m[5].str()), c1 = trim_a64(m[6].str()), c2 = trim_a64(m[7].str());
        const std::string p = "%__a64tl_" + std::to_string(++uid) + "_";
        std::string lo0, lo1, hi0, hi1, hs;
        emit_offset_for_handle(fout, ind, p, h, handles[h], c0, c1, c2, lo0, lo1, hi0, hi1, hs);
        use_raw_load = true;
        fout.push_back(ind + dst + " = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle " +
                       h + ", i32 " + lo0 + ", i32 undef, i8 3, i32 4)");
        continue;
      }
      if (l.find("@dx.op.textureStore.i32(") != std::string::npos && std::regex_match(l, m, store_tex_re) &&
          conv_handles.count(m[2].str())) {
        const std::string ind = m[1].str(), h = m[2].str();
        const std::string c0 = trim_a64(m[3].str()), c1 = trim_a64(m[4].str()), c2 = trim_a64(m[5].str());
        const std::string v0 = trim_a64(m[6].str()), v1 = trim_a64(m[7].str());
        const std::string p = "%__a64ts_" + std::to_string(++uid) + "_";
        std::string lo0, lo1, hi0, hi1, hs;
        emit_offset_for_handle(fout, ind, p, h, handles[h], c0, c1, c2, lo0, lo1, hi0, hi1, hs);
        use_raw_store = true;
        fout.push_back(ind + "call void @dx.op.rawBufferStore.i32(i32 140, %dx.types.Handle " + h + ", i32 " + lo0 +
                       ", i32 undef, i32 " + v0 + ", i32 " + v1 + ", i32 undef, i32 undef, i8 3, i32 4)");
        continue;
      }
      if (l.find("@dx.op.bufferLoad.i32(") != std::string::npos && std::regex_match(l, m, load_buf_re) &&
          conv_handles.count(m[3].str())) {
        const std::string ind = m[1].str(), dst = m[2].str(), h = m[3].str();
        const std::string c0 = trim_a64(m[4].str());
        const std::string p = "%__a64bl_" + std::to_string(++uid) + "_";
        fout.push_back(ind + p + "lo = shl i32 " + c0 + ", 3");
        use_raw_load = true;
        fout.push_back(ind + dst + " = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle " +
                       h + ", i32 " + p + "lo, i32 undef, i8 3, i32 4)");
        continue;
      }
      if (l.find("@dx.op.bufferStore.i32(") != std::string::npos && std::regex_match(l, m, store_buf_re) &&
          conv_handles.count(m[2].str())) {
        const std::string ind = m[1].str(), h = m[2].str();
        const std::string c0 = trim_a64(m[3].str());
        const std::string v0 = trim_a64(m[5].str()), v1 = trim_a64(m[6].str());
        const std::string p = "%__a64bs_" + std::to_string(++uid) + "_";
        fout.push_back(ind + p + "lo = shl i32 " + c0 + ", 3");
        use_raw_store = true;
        fout.push_back(ind + "call void @dx.op.rawBufferStore.i32(i32 140, %dx.types.Handle " + h + ", i32 " + p +
                       "lo, i32 undef, i32 " + v0 + ", i32 " + v1 + ", i32 undef, i32 undef, i8 3, i32 4)");
        continue;
      }

      bool is_res_bin_hit = has_res_bin && l.find("@dx.op.atomicBinOp.i64(") != std::string::npos && std::regex_match(l, m, ab_re);
      bool is_res_cas_hit = !is_res_bin_hit && has_res_cas && l.find("@dx.op.atomicCompareExchange.i64(") != std::string::npos &&
                            std::regex_match(l, m, cas_re);
      if (is_res_bin_hit || is_res_cas_hit) {
        const std::string ind = m[1].str();
        const std::string dst = m[2].str();
        const std::string h = m[3].str();
        int op = 0;
        std::string c0, c1, c2, cmp, val;
        if (is_res_bin_hit) {
          op = std::atoi(m[4].str().c_str());
          c0 = trim_a64(m[5].str());
          c1 = trim_a64(m[6].str());
          c2 = trim_a64(m[7].str());
          val = trim_a64(m[8].str());
        } else {
          c0 = trim_a64(m[4].str());
          c1 = trim_a64(m[5].str());
          c2 = trim_a64(m[6].str());
          cmp = trim_a64(m[7].str());
          val = trim_a64(m[8].str());
        }
        HandleMeta hm;
        if (handles.count(h)) hm = handles[h];
        else if (c1 != "undef") hm.kind = 12;
        else hm.kind = 11;

        const std::string id = std::to_string(++uid);
        const std::string p = "%__a64_" + id + "_";
        const std::string b = "__a64_" + id + "_";
        std::string lo0, lo1, hi0, hi1, hseed;
        emit_offset_for_handle(fout, ind, p, h, hm, c0, c1, c2, lo0, lo1, hi0, hi1, hseed);

        const bool dst_used = !dst.empty() && var_uses[dst] > 1;
        const int mono = handle_mono_op.count(h) ? handle_mono_op[h] : -1;
        const bool fast_skip = is_res_bin_hit && !dst_used && (mono == 6 || mono == 7);

        if (fast_skip) {
          use_raw_load = true;
          fout.push_back(ind + p + "fsh = lshr i64 " + val + ", 32");
          fout.push_back(ind + p + "fvh = trunc i64 " + p + "fsh to i32");
          fout.push_back(ind + p + "fld = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle " +
                         h + ", i32 " + hi0 + ", i32 " + hi1 + ", i8 1, i32 4)");
          fout.push_back(ind + p + "fch = extractvalue %dx.types.ResRet.i32 " + p + "fld, 0");
          const char *pred = (mono == 7) ? "ult" : "ugt";
          fout.push_back(ind + p + "fsk = icmp " + std::string(pred) + " i32 " + p + "fvh, " + p + "fch");
          fout.push_back(ind + "br i1 " + p + "fsk, label %" + b + "ex, label %" + b + "pre");
        } else {
          fout.push_back(ind + "br label %" + b + "pre");
        }

        fout.push_back(b + "pre:");
        use_cas32 = true;
        use_bin32 = true;
        use_barrier = true;
        fout.push_back(ind + p + "h1 = lshr i32 " + hseed + ", 16");
        fout.push_back(ind + p + "h2 = xor i32 " + hseed + ", " + p + "h1");
        fout.push_back(ind + p + "h3 = mul i32 " + p + "h2, -2048144789");
        fout.push_back(ind + p + "h4 = lshr i32 " + p + "h3, 13");
        fout.push_back(ind + p + "h5 = xor i32 " + p + "h3, " + p + "h4");
        fout.push_back(ind + p + "h6 = shl i32 " + p + "h5, 2");
        fout.push_back(ind + p + "loff = and i32 " + p + "h6, 262140");
        if (is_lib) {
          use_ray_idx = true;
          fout.push_back(ind + p + "rx = call i32 @dx.op.dispatchRaysIndex.i32(i32 145, i8 0)");
          fout.push_back(ind + p + "me = and i32 " + p + "rx, 31");
          fout.push_back(ind + "br label %" + b + "lp");

          fout.push_back(b + "lp:");
          fout.push_back(ind + p + "cur = phi i32 [ 0, %" + b + "pre ], [ " + p + "cn, %" + b + "la ]");
          if (dst_used) {
            fout.push_back(ind + p + "acc = phi i64 [ 0, %" + b + "pre ], [ " + p + "rn, %" + b + "la ]");
          }
          fout.push_back(ind + p + "more = icmp ult i32 " + p + "cur, 32");
          fout.push_back(ind + "br i1 " + p + "more, label %" + b + "bd, label %" + b + "ex");

          fout.push_back(b + "bd:");
          fout.push_back(ind + p + "cn = add i32 " + p + "cur, 1");
          fout.push_back(ind + p + "isme = icmp eq i32 " + p + "me, " + p + "cur");
          fout.push_back(ind + "br i1 " + p + "isme, label %" + b + "spin, label %" + b + "la");
        } else {
          use_wave = true;
          fout.push_back(ind + p + "me = call i32 @dx.op.waveGetLaneIndex(i32 111)");
          fout.push_back(ind + p + "bal = call %dx.types.fouri32 @dx.op.waveActiveBallot(i32 116, i1 true)");
          fout.push_back(ind + p + "m0 = extractvalue %dx.types.fouri32 " + p + "bal, 0");
          fout.push_back(ind + "br label %" + b + "lp");

          fout.push_back(b + "lp:");
          fout.push_back(ind + p + "msk = phi i32 [ " + p + "m0, %" + b + "pre ], [ " + p + "mnx, %" + b + "la ]");
          if (dst_used) {
            fout.push_back(ind + p + "acc = phi i64 [ 0, %" + b + "pre ], [ " + p + "rn, %" + b + "la ]");
          }
          fout.push_back(ind + p + "more = icmp ne i32 " + p + "msk, 0");
          fout.push_back(ind + "br i1 " + p + "more, label %" + b + "bd, label %" + b + "ex");

          fout.push_back(b + "bd:");
          fout.push_back(ind + p + "cur = call i32 @dx.op.unaryBits.i32(i32 32, i32 " + p + "msk)");
          fout.push_back(ind + p + "ms1 = sub i32 " + p + "msk, 1");
          fout.push_back(ind + p + "mnx = and i32 " + p + "msk, " + p + "ms1");
          fout.push_back(ind + p + "isme = icmp eq i32 " + p + "me, " + p + "cur");
          fout.push_back(ind + "br i1 " + p + "isme, label %" + b + "spin, label %" + b + "la");
        }

        fout.push_back(b + "spin:");
        fout.push_back(ind + p + "lk = call i32 @dx.op.atomicCompareExchange.i32(i32 79, %dx.types.Handle " + lh_name +
                       ", i32 " + p + "loff, i32 undef, i32 undef, i32 0, i32 1)");
        fout.push_back(ind + p + "won = icmp eq i32 " + p + "lk, 0");
        fout.push_back(ind + "br i1 " + p + "won, label %" + b + "cr, label %" + b + "spin");

        fout.push_back(b + "cr:");
        fout.push_back(ind + "call void @dx.op.barrier(i32 80, i32 2)");
        fout.push_back(ind + p + "olo = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle " + h +
                       ", i32 2, i32 " + lo0 + ", i32 " + lo1 + ", i32 undef, i32 0)");
        fout.push_back(ind + p + "ohi = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle " + h +
                       ", i32 2, i32 " + hi0 + ", i32 " + hi1 + ", i32 undef, i32 0)");
        fout.push_back(ind + p + "zlo = zext i32 " + p + "olo to i64");
        fout.push_back(ind + p + "zhi = zext i32 " + p + "ohi to i64");
        fout.push_back(ind + p + "sh = shl i64 " + p + "zhi, 32");
        fout.push_back(ind + p + "old = or i64 " + p + "sh, " + p + "zlo");
        std::string new64, eq_unused;
        emit_i64_op(fout, ind, p, op, is_res_cas_hit, p + "old", val, cmp, new64, eq_unused);
        fout.push_back(ind + p + "nlo = trunc i64 " + new64 + " to i32");
        fout.push_back(ind + p + "nsr = lshr i64 " + new64 + ", 32");
        fout.push_back(ind + p + "nhi = trunc i64 " + p + "nsr to i32");
        fout.push_back(ind + p + "w0 = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle " + h +
                       ", i32 8, i32 " + lo0 + ", i32 " + lo1 + ", i32 undef, i32 " + p + "nlo)");
        fout.push_back(ind + p + "w1 = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle " + h +
                       ", i32 8, i32 " + hi0 + ", i32 " + hi1 + ", i32 undef, i32 " + p + "nhi)");
        fout.push_back(ind + "call void @dx.op.barrier(i32 80, i32 2)");
        fout.push_back(ind + p + "z0 = sub i32 " + p + "w0, " + p + "w0");
        fout.push_back(ind + p + "z1 = sub i32 " + p + "w1, " + p + "w1");
        fout.push_back(ind + p + "zr = or i32 " + p + "z0, " + p + "z1");
        fout.push_back(ind + p + "ul = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle " + lh_name +
                       ", i32 8, i32 " + p + "loff, i32 undef, i32 undef, i32 " + p + "zr)");
        fout.push_back(ind + "br label %" + b + "la");

        fout.push_back(b + "la:");
        if (dst_used) {
          fout.push_back(ind + p + "rn = phi i64 [ " + p + "acc, %" + b + "bd ], [ " + p + "old, %" + b + "cr ]");
        }
        fout.push_back(ind + "br label %" + b + "lp");

        fout.push_back(b + "ex:");
        if (dst_used) {
          fout.push_back(ind + dst + " = add i64 " + p + "acc, 0");
        } else if (!dst.empty()) {
          fout.push_back(ind + dst + " = add i64 0, 0");
        }
        last_block[cur_orig] = b + "ex";
        replaced++;
        continue;
      }

      bool is_gs_rmw_hit = has_gs_rmw && l.find("atomicrmw ") != std::string::npos &&
                           l.find("i64 addrspace(3)*") != std::string::npos && std::regex_match(l, m, rmw_re);
      bool is_gs_cas_hit = !is_gs_rmw_hit && has_gs_cas && l.find("cmpxchg ") != std::string::npos &&
                           l.find("i64 addrspace(3)*") != std::string::npos && std::regex_match(l, m, gcas_re);
      if (is_gs_rmw_hit || is_gs_cas_hit) {
        const std::string ind = m[1].str();
        const std::string dst = m[2].str();
        int op = 0;
        std::string ptr, cmp, val;
        if (is_gs_rmw_hit) {
          op = rmw_op_code(m[3].str());
          ptr = trim_a64(m[4].str());
          val = trim_a64(m[5].str());
        } else {
          ptr = trim_a64(m[3].str());
          cmp = trim_a64(m[4].str());
          val = trim_a64(m[5].str());
        }
        const bool dst_used = !dst.empty() && var_uses[dst] > 1;
        const std::string id = std::to_string(++uid);
        const std::string p = "%__a64g_" + id + "_";
        const std::string b = "__a64g_" + id + "_";
        use_barrier = true;

        fout.push_back(ind + "br label %" + b + "pre");

        fout.push_back(b + "pre:");
        use_wave = true;
        use_gid = true;
        use_cas32 = true;
        use_bin32 = true;
        fout.push_back(ind + p + "gx = call i32 @dx.op.groupId.i32(i32 94, i32 0)");
        fout.push_back(ind + p + "gy = call i32 @dx.op.groupId.i32(i32 94, i32 1)");
        fout.push_back(ind + p + "gz = call i32 @dx.op.groupId.i32(i32 94, i32 2)");
        fout.push_back(ind + p + "gm1 = mul i32 " + p + "gy, 131");
        fout.push_back(ind + p + "gm2 = mul i32 " + p + "gz, 17389");
        fout.push_back(ind + p + "gh0 = xor i32 " + p + "gx, " + p + "gm1");
        fout.push_back(ind + p + "gh1 = xor i32 " + p + "gh0, " + p + "gm2");
        fout.push_back(ind + p + "gh2 = xor i32 " + p + "gh1, 1640531527");
        fout.push_back(ind + p + "gh3 = shl i32 " + p + "gh2, 2");
        fout.push_back(ind + p + "loff = and i32 " + p + "gh3, 262140");
        fout.push_back(ind + p + "me = call i32 @dx.op.waveGetLaneIndex(i32 111)");
        fout.push_back(ind + p + "bal = call %dx.types.fouri32 @dx.op.waveActiveBallot(i32 116, i1 true)");
        fout.push_back(ind + p + "m0 = extractvalue %dx.types.fouri32 " + p + "bal, 0");
        fout.push_back(ind + "br label %" + b + "lp");

        fout.push_back(b + "lp:");
        fout.push_back(ind + p + "msk = phi i32 [ " + p + "m0, %" + b + "pre ], [ " + p + "mnx, %" + b + "la ]");
        if (dst_used) {
          fout.push_back(ind + p + "acc = phi i64 [ 0, %" + b + "pre ], [ " + p + "rn, %" + b + "la ]");
          if (is_gs_cas_hit) {
            fout.push_back(ind + p + "eqa = phi i1 [ false, %" + b + "pre ], [ " + p + "eqn, %" + b + "la ]");
          }
        }
        fout.push_back(ind + p + "more = icmp ne i32 " + p + "msk, 0");
        fout.push_back(ind + "br i1 " + p + "more, label %" + b + "bd, label %" + b + "ex");

        fout.push_back(b + "bd:");
        fout.push_back(ind + p + "cur = call i32 @dx.op.unaryBits.i32(i32 32, i32 " + p + "msk)");
        fout.push_back(ind + p + "ms1 = sub i32 " + p + "msk, 1");
        fout.push_back(ind + p + "mnx = and i32 " + p + "msk, " + p + "ms1");
        fout.push_back(ind + p + "isme = icmp eq i32 " + p + "me, " + p + "cur");
        fout.push_back(ind + "br i1 " + p + "isme, label %" + b + "spin, label %" + b + "la");

        fout.push_back(b + "spin:");
        fout.push_back(ind + p + "lk = call i32 @dx.op.atomicCompareExchange.i32(i32 79, %dx.types.Handle " + lh_name +
                       ", i32 " + p + "loff, i32 undef, i32 undef, i32 0, i32 1)");
        fout.push_back(ind + p + "won = icmp eq i32 " + p + "lk, 0");
        fout.push_back(ind + "br i1 " + p + "won, label %" + b + "cr, label %" + b + "spin");

        fout.push_back(b + "cr:");
        fout.push_back(ind + "call void @dx.op.barrier(i32 80, i32 2)");
        fout.push_back(ind + p + "old = load i64, i64 addrspace(3)* " + ptr + ", align 8");
        std::string new64, eq_var;
        emit_i64_op(fout, ind, p, op, is_gs_cas_hit, p + "old", val, cmp, new64, eq_var);
        fout.push_back(ind + "store i64 " + new64 + ", i64 addrspace(3)* " + ptr + ", align 8");
        fout.push_back(ind + "call void @dx.op.barrier(i32 80, i32 2)");
        fout.push_back(ind + p + "ul = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle " + lh_name +
                       ", i32 8, i32 " + p + "loff, i32 undef, i32 undef, i32 0)");
        fout.push_back(ind + "br label %" + b + "la");

        fout.push_back(b + "la:");
        if (dst_used) {
          fout.push_back(ind + p + "rn = phi i64 [ " + p + "acc, %" + b + "bd ], [ " + p + "old, %" + b + "cr ]");
          if (is_gs_cas_hit) {
            fout.push_back(ind + p + "eqn = phi i1 [ " + p + "eqa, %" + b + "bd ], [ " + eq_var + ", %" + b + "cr ]");
          }
        }
        fout.push_back(ind + "br label %" + b + "lp");

        fout.push_back(b + "ex:");
        if (dst_used) {
          if (is_gs_cas_hit) {
            fout.push_back(ind + p + "iv0 = insertvalue { i64, i1 } undef, i64 " + p + "acc, 0");
            fout.push_back(ind + dst + " = insertvalue { i64, i1 } " + p + "iv0, i1 " + p + "eqa, 1");
          } else {
            fout.push_back(ind + dst + " = add i64 " + p + "acc, 0");
          }
        } else if (!dst.empty()) {
          if (is_gs_cas_hit) {
            fout.push_back(ind + dst + " = insertvalue { i64, i1 } undef, i64 0, 0");
          } else {
            fout.push_back(ind + dst + " = add i64 0, 0");
          }
        }
        last_block[cur_orig] = b + "ex";
        replaced++;
        continue;
      }

      fout.push_back(l);
    }

    if (!last_block.empty()) {
      for (std::string &fl : fout) {
        if (fl.find(" = phi ") == std::string::npos) continue;
        if (fl.find("%__a64") != std::string::npos && fl.find(" = phi ") > fl.find("%__a64")) continue;
        for (const auto &[orig, repl] : last_block) {
          const std::string needle = ", %" + orig + " ]";
          const std::string with = ", %" + repl + " ]";
          for (size_t pos = 0; (pos = fl.find(needle, pos)) != std::string::npos; pos += with.size())
            fl.replace(pos, needle.size(), with);
        }
      }
    }

    for (auto &fl : fout) out.push_back(std::move(fl));
    i = fn_end + 1;
  }

  if (!replaced) return 0;

  std::vector<std::string> cleaned;
  cleaned.reserve(out.size());
  for (const auto &l : out) {
    if (l.rfind("declare i64 @dx.op.atomicBinOp.i64(", 0) == 0) continue;
    if (l.rfind("declare i64 @dx.op.atomicCompareExchange.i64(", 0) == 0) continue;
    cleaned.push_back(l);
  }
  out.swap(cleaned);

  std::unordered_map<int, size_t> out_md;
  max_md = 0;
  for (size_t k = 0; k < out.size(); k++) {
    std::smatch m;
    if (out[k].size() > 2 && out[k][0] == '!' && std::isdigit((unsigned char)out[k][1]) &&
        std::regex_match(out[k], m, md_def_re)) {
      int id = std::atoi(m[1].str().c_str());
      out_md[id] = k;
      if (id > max_md) max_md = id;
    }
  }

  for (const auto &u : uav_recs) {
    bool patch_this = conv_rids.count(u.rid) || conv_binds.count({u.space, u.base_reg}) ||
                      (!u.global_name.empty() && conv_globals.count(u.global_name));
    if (!patch_this || !out_md.count(u.node_id)) continue;
    std::string &r = out[out_md[u.node_id]];
    size_t ob = r.find("!{"), cb = r.rfind('}');
    if (ob == std::string::npos || cb == std::string::npos) continue;
    auto f = split_md_a64(r.substr(ob + 2, cb - ob - 2));
    if (f.size() < 11) continue;
    f[6] = "i32 11";
    f[9] = "i1 false";
    f[10] = "null";
    std::string nb;
    for (size_t j = 0; j < f.size(); j++) nb += (j ? ", " : "") + f[j];
    r = r.substr(0, ob + 2) + nb + r.substr(cb);
  }

  std::vector<std::string> new_md;
  bool added_res_root = false;
  std::string new_res_ref;
  if (g_a64_full_need_lock) {
    const int lock_node = ++max_md;
    const std::string ptr_tok = is_lib ? "%struct.RWByteAddressBuffer* @__a64_lock_buf" : "%struct.RWByteAddressBuffer* undef";
    new_md.push_back("!" + std::to_string(lock_node) + " = !{i32 " + std::to_string(lock_rid) + ", " + ptr_tok +
                     ", !\"__a64_lock_buf\", i32 " + std::to_string(kLockSpace) + ", i32 0, i32 1, i32 11, i1 false, i1 false, i1 false, null}");
    if (uav_list_id >= 0 && out_md.count(uav_list_id)) {
      std::string &ul = out[out_md[uav_list_id]];
      size_t cb = ul.rfind('}');
      if (cb != std::string::npos) {
        bool empty = ul.find("!{}") != std::string::npos;
        ul.insert(cb, (empty ? "" : ", ") + std::string("!") + std::to_string(lock_node));
      }
    } else if (res_root_id >= 0 && out_md.count(res_root_id)) {
      const int new_ul = ++max_md;
      new_md.push_back("!" + std::to_string(new_ul) + " = !{!" + std::to_string(lock_node) + "}");
      std::string &rl = out[out_md[res_root_id]];
      size_t ob = rl.find("!{"), cb = rl.rfind('}');
      if (ob != std::string::npos && cb != std::string::npos) {
        auto slots = split_md_a64(rl.substr(ob + 2, cb - ob - 2));
        if (slots.size() >= 2) {
          slots[1] = "!" + std::to_string(new_ul);
          std::string nb;
          for (size_t j = 0; j < slots.size(); j++) nb += (j ? ", " : "") + slots[j];
          rl = rl.substr(0, ob + 2) + nb + rl.substr(cb);
        }
      }
    } else {
      const int new_ul = ++max_md;
      const int new_rr = ++max_md;
      new_md.push_back("!" + std::to_string(new_ul) + " = !{!" + std::to_string(lock_node) + "}");
      new_md.push_back("!" + std::to_string(new_rr) + " = !{null, !" + std::to_string(new_ul) + ", null, null}");
      added_res_root = true;
      new_res_ref = "!" + std::to_string(new_rr);
    }
  }

  constexpr uint64_t kClearFlags = (1ull << 22) | (1ull << 23) | (1ull << 24) | (1ull << 25) | (1ull << 27) | (1ull << 28);
  static const std::regex ep_ref_re(R"(!(\d+))");
  static const std::regex flag_pair_re(R"((i32\s+0,\s*i64\s+)(\d+))");
  for (size_t k = 0; k < out.size(); k++) {
    if (out[k].rfind("!dx.entryPoints = !{", 0) != 0) continue;
    for (auto it = std::sregex_iterator(out[k].begin() + 19, out[k].end(), ep_ref_re);
         it != std::sregex_iterator(); ++it) {
      int eid = std::atoi((*it)[1].str().c_str());
      if (!out_md.count(eid)) continue;
      const std::string &ep = out[out_md[eid]];
      size_t ob = ep.find("!{"), cb = ep.rfind('}');
      if (ob == std::string::npos || cb == std::string::npos) continue;
      auto f = split_md_a64(ep.substr(ob + 2, cb - ob - 2));
      if (f.size() < 5) continue;
      int pid = parse_md_ref_a64(f[4]);
      if (pid < 0 || !out_md.count(pid)) continue;
      std::string &p = out[out_md[pid]];
      std::smatch fm;
      if (std::regex_search(p, fm, flag_pair_re)) {
        uint64_t cur = std::strtoull(fm[2].str().c_str(), nullptr, 10);
        uint64_t nv = (cur & ~kClearFlags) | (use_wave ? (1ull << 19) : 0ull);
        if (nv != cur) p.replace((size_t)fm.position(2), (size_t)fm.length(2), std::to_string(nv));
      }
    }
  }

  if (added_res_root) out.push_back("!dx.resources = !{" + new_res_ref + "}");
  for (const auto &nn : new_md) out.push_back(nn);

  std::string text = join_lines_a64(out) + "\n";

  auto add_type = [&](const std::string &decl, const std::string &name) {
    if (text.find(name + " = type") != std::string::npos) return;
    size_t at = text.find("\n%");
    if (at == std::string::npos) at = text.find("\n@");
    if (at == std::string::npos) at = text.find("\ndefine ");
    if (at != std::string::npos) text.insert(at + 1, decl + "\n");
  };
  if (g_a64_full_need_lock) {
    add_type("%dx.types.Handle = type { i8* }", "%dx.types.Handle");
    add_type("%struct.RWByteAddressBuffer = type { i32 }", "%struct.RWByteAddressBuffer");
    if (is_sm66 && !is_lib) {
      add_type("%dx.types.ResBind = type { i32, i32, i32, i8 }", "%dx.types.ResBind");
      add_type("%dx.types.ResourceProperties = type { i32, i32 }", "%dx.types.ResourceProperties");
    }
  }
  if (use_raw_load) {
    add_type("%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }", "%dx.types.ResRet.i32");
  }
  if (use_wave) {
    add_type("%dx.types.fouri32 = type { i32, i32, i32, i32 }", "%dx.types.fouri32");
  }

  std::string globals;
  if (g_a64_full_need_lock && is_lib && text.find("@__a64_lock_buf =") == std::string::npos) {
    globals += "@__a64_lock_buf = external constant %struct.RWByteAddressBuffer, align 4\n";
  }
  if (!globals.empty()) {
    size_t at = text.find("\ndefine ");
    if (at != std::string::npos) text.insert(at + 1, globals);
  }

  int max_attr = 10;
  static const std::regex attr_re(R"(attributes #(\d+) =)");
  for (auto it = std::sregex_iterator(text.begin(), text.end(), attr_re); it != std::sregex_iterator(); ++it) {
    max_attr = std::max(max_attr, std::stoi((*it)[1]));
  }
  const std::string a_rw = "#" + std::to_string(max_attr + 1);
  const std::string a_ro = "#" + std::to_string(max_attr + 2);
  const std::string a_rn = "#" + std::to_string(max_attr + 3);
  const std::string a_nd = "#" + std::to_string(max_attr + 4);

  std::string decls;
  if (g_a64_full_need_lock) {
    if (is_lib) {
      if (text.find("declare %dx.types.Handle @dx.op.createHandleForLib.struct.RWByteAddressBuffer(") == std::string::npos)
        decls += "declare %dx.types.Handle @dx.op.createHandleForLib.struct.RWByteAddressBuffer(i32, %struct.RWByteAddressBuffer) " + a_ro + "\n";
    } else if (is_sm66) {
      if (text.find("declare %dx.types.Handle @dx.op.createHandleFromBinding(") == std::string::npos)
        decls += "declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) " + a_rn + "\n";
      if (text.find("declare %dx.types.Handle @dx.op.annotateHandle(") == std::string::npos)
        decls += "declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) " + a_rn + "\n";
    } else {
      if (text.find("declare %dx.types.Handle @dx.op.createHandle(") == std::string::npos)
        decls += "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) " + a_ro + "\n";
    }
  }
  if (use_bin32 && text.find("declare i32 @dx.op.atomicBinOp.i32(") == std::string::npos)
    decls += "declare i32 @dx.op.atomicBinOp.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32) " + a_rw + "\n";
  if (use_cas32 && text.find("declare i32 @dx.op.atomicCompareExchange.i32(") == std::string::npos)
    decls += "declare i32 @dx.op.atomicCompareExchange.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32) " + a_rw + "\n";
  if (use_raw_load && text.find("declare %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(") == std::string::npos)
    decls += "declare %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32, %dx.types.Handle, i32, i32, i8, i32) " + a_ro + "\n";
  if (use_raw_store && text.find("declare void @dx.op.rawBufferStore.i32(") == std::string::npos)
    decls += "declare void @dx.op.rawBufferStore.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i8, i32) " + a_rw + "\n";
  if (use_barrier && text.find("declare void @dx.op.barrier(") == std::string::npos)
    decls += "declare void @dx.op.barrier(i32, i32) " + a_nd + "\n";
  if (use_gid && text.find("declare i32 @dx.op.groupId.i32(") == std::string::npos)
    decls += "declare i32 @dx.op.groupId.i32(i32, i32) " + a_rn + "\n";
  if (use_ray_idx && text.find("declare i32 @dx.op.dispatchRaysIndex.i32(") == std::string::npos)
    decls += "declare i32 @dx.op.dispatchRaysIndex.i32(i32, i8) " + a_rn + "\n";
  if (use_wave) {
    if (text.find("declare i32 @dx.op.waveGetLaneIndex(") == std::string::npos)
      decls += "declare i32 @dx.op.waveGetLaneIndex(i32) " + a_rn + "\n";
    if (text.find("declare %dx.types.fouri32 @dx.op.waveActiveBallot(") == std::string::npos)
      decls += "declare %dx.types.fouri32 @dx.op.waveActiveBallot(i32, i1) " + a_rw + "\n";
    if (text.find("declare i32 @dx.op.unaryBits.i32(") == std::string::npos)
      decls += "declare i32 @dx.op.unaryBits.i32(i32, i32) " + a_rn + "\n";
  }

  if (!decls.empty()) {
    decls += "attributes " + a_rw + " = { nounwind }\n";
    decls += "attributes " + a_ro + " = { nounwind readonly }\n";
    decls += "attributes " + a_rn + " = { nounwind readnone }\n";
    decls += "attributes " + a_nd + " = { noduplicate nounwind }\n";
    size_t at = text.find("\nattributes ");
    if (at == std::string::npos) at = text.find("\n!");
    if (at != std::string::npos) text.insert(at + 1, decls);
  }

  ir.swap(text);
  return replaced;
}

}

bool dxil_needs_a64_full(const void *code, size_t size) {
  const auto *p = static_cast<const uint8_t *>(code);
  if (!p || size < 32) return false;
  if (std::memcmp(p, "DXBC", 4) == 0) {
    uint32_t n = 0;
    std::memcpy(&n, p + 28, 4);
    for (uint32_t i = 0; i < n && 32 + (size_t)i * 4 + 4 <= size; i++) {
      uint32_t off = 0;
      std::memcpy(&off, p + 32 + i * 4, 4);
      if ((size_t)off + 16 <= size && std::memcmp(p + off, "SFI0", 4) == 0) {
        uint64_t f = 0;
        std::memcpy(&f, p + off + 8, 8);
        constexpr uint64_t kMask = 0x0800ull | 0x8000ull | (1ull << 22) | (1ull << 23) | (1ull << 24) | (1ull << 25) | (1ull << 27) | (1ull << 28);
        if ((f & kMask) != 0) return true;
      }
    }
  }
  return bc_has_tok_a64(p, size, "atomicBinOp.i64") ||
         bc_has_tok_a64(p, size, "atomicCompareExchange.i64");
}

bool dxil_emulate_i64_atomics_full(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced,
                                   bool *needs_lock_buf, std::string &err) {
  g_a64_full_need_lock = false;
  bool ok = dxil_transform_ir(code, size, out, replaced, err, rewrite_a64_full_ir, "D3D12MTL_DUMP_A64_IR");
  if (needs_lock_buf) *needs_lock_buf = ok && replaced && *replaced > 0 && g_a64_full_need_lock;
  g_a64_full_need_lock = false;
  return ok;
}

}
