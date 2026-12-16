#include "dxil_null_uav_guard.hpp"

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

int enc6_nug(char c) {
  if (c >= 'a' && c <= 'z') return c - 'a';
  if (c >= 'A' && c <= 'Z') return 26 + (c - 'A');
  if (c >= '0' && c <= '9') return 52 + (c - '0');
  if (c == '.') return 62;
  if (c == '_') return 63;
  return -1;
}

bool bc_has_tok_nug(const uint8_t *buf, size_t len, const char *needle) {
  const size_t nlen = std::strlen(needle);
  if (!nlen || nlen > 30 || len < nlen) return false;
  for (size_t i = 0; i + nlen <= len; i++) {
    if (buf[i] == (uint8_t)needle[0] && std::memcmp(buf + i, needle, nlen) == 0) return true;
  }
  uint8_t codes[32];
  for (size_t i = 0; i < nlen; i++) {
    int v = enc6_nug(needle[i]);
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

std::string strip_comment(const std::string &line) {
  bool in_str = false;
  for (size_t i = 0; i < line.size(); i++) {
    if (line[i] == '"' && (i == 0 || line[i - 1] != '\\')) in_str = !in_str;
    else if (line[i] == ';' && !in_str) return line.substr(0, i);
  }
  return line;
}

  std::string rtrim_s(const std::string &s) {
  size_t b = s.size();
  while (b > 0 && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(0, b);
}

std::string trim_s(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_lines_nug(const std::string &s) {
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

std::string join_lines_nug(const std::vector<std::string> &v) {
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

int rewrite_null_heap_uav_ir(std::string &ir, std::string &) {
  if (ir.find("@dx.op.createHandleFromHeap(") == std::string::npos) return 0;
  if (ir.find("@dx.op.rawBufferLoad.") == std::string::npos &&
      ir.find("@dx.op.rawBufferStore.") == std::string::npos) return 0;

  auto lines = split_lines_nug(ir);
  std::set<std::string> heap_handles;
  std::set<std::string> struct_uav_handles;
  std::set<std::string> coherent_tbo_handles;
  static const std::regex heap_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*call\s+%dx\.types\.Handle\s+@dx\.op\.createHandleFromHeap\(i32\s+218,\s*i32\s+[^,]+,\s*i1\s+false,)");
  static const std::regex ann_re(
      R"(^\s*(%[\w.$-]+)\s*=\s*call\s+%dx\.types\.Handle\s+@dx\.op\.annotateHandle\(i32\s+216,\s*%dx\.types\.Handle\s+(%[\w.$-]+),\s*%dx\.types\.ResourceProperties\s*\{\s*i32\s+(\d+),)");
  for (const auto &l : lines) {
    const std::string c = trim_s(strip_comment(l));
    std::smatch m;
    if (c.find("@dx.op.createHandleFromHeap(") != std::string::npos && std::regex_search(c, m, heap_re)) {
      heap_handles.insert(m[1].str());
    } else if (c.find("@dx.op.annotateHandle(") != std::string::npos && std::regex_search(c, m, ann_re)) {
      const std::string base = m[2].str();
      const uint32_t basic = (uint32_t)std::strtoul(m[3].str().c_str(), nullptr, 10);
      const uint32_t kind = basic & 0xffu;
      if (heap_handles.count(base) && (kind == 11u || kind == 12u)) {
        struct_uav_handles.insert(m[1].str());
      } else if ((basic & 0x1000u) != 0 && (basic & 0x4000u) != 0 && kind == 10u) {
        coherent_tbo_handles.insert(m[1].str());
      }
    }
  }
  if (struct_uav_handles.empty() && coherent_tbo_handles.empty()) return 0;

  static const std::regex load_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+(%dx\.types\.ResRet\.[\w.]+)\s+(@dx\.op\.rawBufferLoad\.[\w.]+)\(i32\s+139,\s*%dx\.types\.Handle\s+(%[\w.$-]+),(.+)\)$)");
  static const std::regex store_re(
      R"(^(\s*)call\s+void\s+(@dx\.op\.rawBufferStore\.[\w.]+)\(i32\s+140,\s*%dx\.types\.Handle\s+(%[\w.$-]+),(.+)\)$)");
  static const std::regex tbo_load_re(
      R"(^(\s*)(%[\w.$-]+)\s*=\s*call\s+%dx\.types\.ResRet\.[\w.]+\s+@dx\.op\.bufferLoad\.[\w.]+\(i32\s+68,\s*%dx\.types\.Handle\s+(%[\w.$-]+),)");
  static const std::regex bb_re(R"(^([\w.$-]+):(?:\s*;.*)?$)");

  std::vector<std::string> out;
  out.reserve(lines.size() + 128);
  int count = 0;
  int uid = 0;
  std::string cur_bb;
  std::map<std::string, std::string> bb_remap;
  std::set<size_t> own_phis;
  bool in_fn = false;
  size_t fn_start_idx = 0;
  bool fn_first_stmt = false;

  auto patch_fn_phis = [&]() {
    if (bb_remap.empty()) return;
    for (size_t i = fn_start_idx; i < out.size(); i++) {
      if (own_phis.count(i)) continue;
      if (out[i].find(" = phi ") == std::string::npos) continue;
      for (const auto &kv : bb_remap) {
        std::string needle = ", %" + kv.first + " ]";
        std::string repl = ", %" + kv.second + " ]";
        size_t pos = 0;
        while ((pos = out[i].find(needle, pos)) != std::string::npos) {
          out[i].replace(pos, needle.size(), repl);
          pos += repl.size();
        }
        std::string needle2 = ", %" + kv.first + "]";
        std::string repl2 = ", %" + kv.second + "]";
        pos = 0;
        while ((pos = out[i].find(needle2, pos)) != std::string::npos) {
          out[i].replace(pos, needle2.size(), repl2);
          pos += repl2.size();
        }
      }
    }
    bb_remap.clear();
    own_phis.clear();
  };

  for (const auto &l : lines) {
    if (l.rfind("define ", 0) == 0 && l.find('{') != std::string::npos) {
      in_fn = true;
      fn_start_idx = out.size();
      fn_first_stmt = true;
      cur_bb = "0";
      bb_remap.clear();
      own_phis.clear();
      out.push_back(l);
      continue;
    }
    if (in_fn && l == "}") {
      patch_fn_phis();
      in_fn = false;
      out.push_back(l);
      continue;
    }
    if (in_fn) {
      std::smatch bm;
      if (std::regex_match(l, bm, bb_re)) {
        cur_bb = bm[1].str();
        if (fn_first_stmt) {
          fn_first_stmt = false;
        }
        out.push_back(l);
        continue;
      }
      if (fn_first_stmt && !trim_s(strip_comment(l)).empty()) {
        fn_first_stmt = false;
      }
      const std::string c = rtrim_s(strip_comment(l));
      const std::string ct = trim_s(c);
      std::smatch m;
      if (ct.find("@dx.op.rawBufferStore.") != std::string::npos && std::regex_match(c, m, store_re)) {
        const std::string ind = m[1].str();
        const std::string h = m[3].str();
        if (struct_uav_handles.count(h)) {
          const int id = ++uid;
          const std::string p = "%__nug_" + std::to_string(id) + "_";
          const std::string l_do = "__nug_st_" + std::to_string(id);
          const std::string l_done = "__nug_dn_" + std::to_string(id);
          out.push_back(ind + p + "d = call %dx.types.Dimensions @dx.op.getDimensions(i32 72, %dx.types.Handle " + h + ", i32 undef)");
          out.push_back(ind + p + "n = extractvalue %dx.types.Dimensions " + p + "d, 0");
          out.push_back(ind + p + "ok = icmp ne i32 " + p + "n, 0");
          out.push_back(ind + "br i1 " + p + "ok, label %" + l_do + ", label %" + l_done);
          out.push_back(l_do + ":");
          out.push_back(ind + "call void " + m[2].str() + "(i32 140, %dx.types.Handle " + h + "," + m[4].str() + ")");
          out.push_back(ind + "br label %" + l_done);
          out.push_back(l_done + ":");
          if (!cur_bb.empty()) {
            std::string orig = cur_bb;
            for (auto &kv : bb_remap) {
              if (kv.second == cur_bb) kv.second = l_done;
            }
            bb_remap[orig] = l_done;
          }
          cur_bb = l_done;
          count++;
          continue;
        }
      } else if (ct.find("@dx.op.rawBufferLoad.") != std::string::npos && std::regex_match(c, m, load_re)) {
        const std::string ind = m[1].str();
        const std::string dst = m[2].str();
        const std::string rty = m[3].str();
        const std::string fn = m[4].str();
        const std::string h = m[5].str();
        const std::string rest = m[6].str();
        if (struct_uav_handles.count(h)) {
          const int id = ++uid;
          const std::string p = "%__nug_" + std::to_string(id) + "_";
          const std::string l_do = "__nug_ld_" + std::to_string(id);
          const std::string l_done = "__nug_ldn_" + std::to_string(id);
          std::string pred_bb = cur_bb;
          out.push_back(ind + p + "d = call %dx.types.Dimensions @dx.op.getDimensions(i32 72, %dx.types.Handle " + h + ", i32 undef)");
          out.push_back(ind + p + "n = extractvalue %dx.types.Dimensions " + p + "d, 0");
          out.push_back(ind + p + "ok = icmp ne i32 " + p + "n, 0");
          out.push_back(ind + "br i1 " + p + "ok, label %" + l_do + ", label %" + l_done);
          out.push_back(l_do + ":");
          out.push_back(ind + p + "v = call " + rty + " " + fn + "(i32 139, %dx.types.Handle " + h + "," + rest + ")");
          out.push_back(ind + "br label %" + l_done);
          out.push_back(l_done + ":");
          own_phis.insert(out.size());
          out.push_back(ind + dst + " = phi " + rty + " [ " + p + "v, %" + l_do + " ], [ zeroinitializer, %" + pred_bb + " ]");
          if (!cur_bb.empty()) {
            std::string orig = cur_bb;
            for (auto &kv : bb_remap) {
              if (kv.second == cur_bb) kv.second = l_done;
            }
            bb_remap[orig] = l_done;
          }
          cur_bb = l_done;
          count++;
          continue;
        }
      } else if (!coherent_tbo_handles.empty() && ct.find("@dx.op.bufferLoad.") != std::string::npos &&
                 std::regex_search(c, m, tbo_load_re) && coherent_tbo_handles.count(m[3].str())) {
        out.push_back(m[1].str() + "call void @dx.op.barrier(i32 80, i32 2)");
        out.push_back(l);
        count++;
        continue;
      }
    }
    out.push_back(l);
  }
  if (!count) return 0;

  bool has_dim_ty = false;
  bool has_dim_decl = false;
  bool has_bar_decl = false;
  bool need_bar_decl = false;
  std::string rn_attr = "#0";
  std::string rw_attr = "#2";
  for (const auto &l : out) {
    if (l.find("%dx.types.Dimensions = type") != std::string::npos) has_dim_ty = true;
    if (l.find("declare %dx.types.Dimensions @dx.op.getDimensions(") != std::string::npos) has_dim_decl = true;
    if (l.find("declare void @dx.op.barrier(") != std::string::npos) has_bar_decl = true;
    if (l.find("@dx.op.barrier(i32 80,") != std::string::npos) need_bar_decl = true;
    if (l.rfind("declare ", 0) == 0 && l.find("@dx.op.rawBufferLoad.") != std::string::npos) {
      size_t p = l.rfind(" #");
      if (p != std::string::npos) rn_attr = trim_s(l.substr(p + 1));
    }
    if (l.rfind("declare ", 0) == 0 && l.find("@dx.op.rawBufferStore.") != std::string::npos) {
      size_t p = l.rfind(" #");
      if (p != std::string::npos) rw_attr = trim_s(l.substr(p + 1));
    }
  }
  std::vector<std::string> final_lines;
  final_lines.reserve(out.size() + 6);
  bool inserted_ty = has_dim_ty;
  bool inserted_decl = has_dim_decl;
  bool inserted_bar = has_bar_decl || !need_bar_decl;
  for (const auto &l : out) {
    if (!inserted_ty && l.find("%dx.types.Handle = type") != std::string::npos) {
      final_lines.push_back(l);
      final_lines.push_back("%dx.types.Dimensions = type { i32, i32, i32, i32 }");
      inserted_ty = true;
      continue;
    }
    if ((!inserted_decl || !inserted_bar) && l.rfind("declare ", 0) == 0) {
      if (!inserted_decl) {
        final_lines.push_back("declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32) " + rn_attr);
        inserted_decl = true;
      }
      if (!inserted_bar) {
        final_lines.push_back("declare void @dx.op.barrier(i32, i32) " + rw_attr);
        inserted_bar = true;
      }
    }
    final_lines.push_back(l);
  }
  if (!inserted_decl) {
    final_lines.push_back("declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32) " + rn_attr);
  }
  if (!inserted_bar) {
    final_lines.push_back("declare void @dx.op.barrier(i32, i32) " + rw_attr);
  }
  ir = join_lines_nug(final_lines);
  return count;
}

}

bool dxil_needs_null_uav_guard(const void *code, size_t size) {
  if (!code || size < 32) return false;
  const auto *b = static_cast<const uint8_t *>(code);
  return bc_has_tok_nug(b, size, "createHandleFromHeap") &&
         (bc_has_tok_nug(b, size, "rawBufferStore") || bc_has_tok_nug(b, size, "rawBufferLoad"));
}

bool dxil_guard_null_heap_uav(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced,
                              std::string &err) {
  return dxil_transform_ir(code, size, out, replaced, err, rewrite_null_heap_uav_ir, "D3D12MTL_DUMP_NULL_UAV_GUARD");
}

}
