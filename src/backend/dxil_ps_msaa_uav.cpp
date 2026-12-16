#include "dxil_ps_msaa_uav.hpp"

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

int enc6_pmu(char c) {
  if (c >= 'a' && c <= 'z') return c - 'a';
  if (c >= 'A' && c <= 'Z') return 26 + (c - 'A');
  if (c >= '0' && c <= '9') return 52 + (c - '0');
  if (c == '.') return 62;
  if (c == '_') return 63;
  return -1;
}

bool bc_has_tok_pmu(const uint8_t *buf, size_t len, const char *needle) {
  const size_t nlen = std::strlen(needle);
  if (!nlen || nlen > 30 || len < nlen) return false;
  for (size_t i = 0; i + nlen <= len; i++) {
    if (buf[i] == (uint8_t)needle[0] && std::memcmp(buf + i, needle, nlen) == 0) return true;
  }
  uint8_t codes[32];
  for (size_t i = 0; i < nlen; i++) {
    int v = enc6_pmu(needle[i]);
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

std::string strip_comment_pmu(const std::string &line) {
  bool in_str = false;
  for (size_t i = 0; i < line.size(); i++) {
    if (line[i] == '"' && (i == 0 || line[i - 1] != '\\')) in_str = !in_str;
    else if (line[i] == ';' && !in_str) return line.substr(0, i);
  }
  return line;
}

std::string trim_pmu(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_lines_pmu(const std::string &s) {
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

std::string join_lines_pmu(const std::vector<std::string> &v) {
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

bool is_uav_write_call(const std::string &c) {
  return c.find("@dx.op.atomicBinOp.") != std::string::npos ||
         c.find("@dx.op.atomicCompareExchange.") != std::string::npos ||
         c.find("@dx.op.bufferStore.") != std::string::npos ||
         c.find("@dx.op.rawBufferStore.") != std::string::npos ||
         c.find("@dx.op.textureStore.") != std::string::npos ||
         c.find("@dx.op.bufferUpdateCounter(") != std::string::npos;
}

bool has_sample_freq_input(const std::vector<std::string> &lines) {
  std::map<std::string, std::string> mds;
  static const std::regex md_re(R"(^(!\d+)\s*=\s*!\{(.*)\}$)");
  for (const auto &l : lines) {
    if (l.find("SampleFrequency=1") != std::string::npos) return true;
    std::smatch m;
    if (!l.empty() && l[0] == '!' && std::regex_match(l, m, md_re)) mds[m[1].str()] = m[2].str();
  }
  std::string ep_list;
  for (const auto &l : lines) {
    if (l.rfind("!dx.entryPoints = !{", 0) == 0) {
      size_t a = l.find('!', 16);
      size_t b = l.find_first_of(",}", a);
      if (a != std::string::npos && b != std::string::npos) ep_list = trim_pmu(l.substr(a, b - a));
      break;
    }
  }
  auto it_ep = mds.find(ep_list);
  if (it_ep == mds.end()) return false;
  std::vector<std::string> parts;
  {
    const std::string &s = it_ep->second;
    size_t p = 0;
    while (p < s.size()) {
      size_t c = s.find(',', p);
      if (c == std::string::npos) c = s.size();
      parts.push_back(trim_pmu(s.substr(p, c - p)));
      p = c + 1;
    }
  }
  if (parts.size() < 3 || parts[2].empty() || parts[2][0] != '!') return false;
  auto it_sig = mds.find(parts[2]);
  if (it_sig == mds.end()) return false;
  size_t c0 = it_sig->second.find(',');
  std::string in_md = trim_pmu(c0 == std::string::npos ? it_sig->second : it_sig->second.substr(0, c0));
  auto it_in = mds.find(in_md);
  if (it_in == mds.end()) return false;
  static const std::regex elem_re(R"(!\d+)");
  static const std::regex sys_re(R"(i32\s+\d+\s*,\s*!"[^"]*"\s*,\s*i8\s+\d+\s*,\s*i8\s+(\d+)\s*,)");
  static const std::regex interp_re(R"(,\s*i8\s+(\d+)\s*,\s*i32\s+\d+\s*,\s*i8\s+\d+\s*,)");
  for (std::sregex_iterator it(it_in->second.begin(), it_in->second.end(), elem_re), ed; it != ed; ++it) {
    auto it_el = mds.find(it->str());
    if (it_el == mds.end()) continue;
    if (it_el->second.find("\"SV_SampleIndex\"") != std::string::npos) return true;
    std::smatch sm;
    if (std::regex_search(it_el->second, sm, sys_re)) {
      if (std::atoi(sm[1].str().c_str()) == 10) return true;
    }
    std::smatch im;
    if (std::regex_search(it_el->second, im, interp_re)) {
      int mode = std::atoi(im[1].str().c_str());
      if (mode == 5 || mode == 7) return true;
    }
  }
  return false;
}

std::string find_decl_attr_pmu(const std::vector<std::string> &lines) {
  static const std::regex attr_re(R"(\s+(#\d+)\s*$)");
  for (const auto &l : lines) {
    if (l.rfind("declare ", 0) == 0 && l.find("@dx.op.") != std::string::npos) {
      std::smatch m;
      if (std::regex_search(l, m, attr_re)) return m[1].str();
    }
  }
  return "nounwind readnone";
}

int rewrite_ps_msaa_uav_ir(std::string &ir, std::string &) {
  if (ir.find("@dx.op.sampleIndex(") != std::string::npos) return 0;
  if (ir.find("@dx.op.evalSampleIndex(") != std::string::npos) return 0;
  if (!is_uav_write_call(ir)) return 0;

  auto lines = split_lines_pmu(ir);
  if (has_sample_freq_input(lines)) return 0;

  static const std::regex val_call_re(R"(^(\s*)(%[\w.$-]+)\s*=\s*(call\s+([^\s]+)\s+@dx\.op\.[^;]+?)\s*$)");
  static const std::regex void_call_re(R"(^(\s*)(call\s+void\s+@dx\.op\.[^;]+?)\s*$)");
  static const std::regex disc_re(R"(^(\s*)call\s+void\s+@dx\.op\.discard\(i32\s+82,\s*i1\s+([^)]+)\)\s*$)");
  static const std::regex lbl_re(R"(^([A-Za-z0-9_.$-]+):(?:\s*;.*)?$)");
  static const std::regex num_lbl_re(R"(^\s*;\s*<label>:(\d+)\b.*$)");

  struct FnFlags { bool has_uav = false; bool has_disc = false; };
  std::vector<FnFlags> fn_flags;
  {
    bool f = false;
    FnFlags fl;
    for (const auto &l : lines) {
      if (l.rfind("define ", 0) == 0 && l.find('{') != std::string::npos) { f = true; fl = {}; }
      else if (f) {
        if (l == "}") { fn_flags.push_back(fl); f = false; }
        else {
          const std::string c = strip_comment_pmu(l);
          if (is_uav_write_call(c)) fl.has_uav = true;
          if (c.find("@dx.op.discard(") != std::string::npos) fl.has_disc = true;
        }
      }
    }
  }

  std::vector<std::string> out;
  out.reserve(lines.size() + 64);

  bool in_fn = false;
  FnFlags cur_fl;
  bool fn_injected = false;
  size_t fn_start_idx = 0;
  std::string cur_bb;
  std::map<std::string, std::string> bb_tail;
  std::set<std::string> own_phis;
  int uid = 0;
  int count = 0;
  size_t fn_idx = 0;

  auto emit_prologue = [&](bool has_disc) {
    if (has_disc) {
      out.push_back("  %__pmu_alive = alloca i1");
      out.push_back("  store i1 true, i1* %__pmu_alive");
    }
    out.push_back("  %__pmu_sid = call i32 @dx.op.sampleIndex(i32 90)");
    out.push_back("  %__pmu_cov = call i32 @dx.op.coverage(i32 91)");
    out.push_back("  %__pmu_bit = shl i32 1, %__pmu_sid");
    out.push_back("  %__pmu_low = add i32 %__pmu_bit, -1");
    out.push_back("  %__pmu_msk = and i32 %__pmu_cov, %__pmu_low");
    out.push_back("  %__pmu_rep = icmp eq i32 %__pmu_msk, 0");
  };

  auto patch_fn_phis = [&]() {
    if (bb_tail.empty()) return;
    for (size_t i = fn_start_idx; i < out.size(); i++) {
      if (own_phis.count(out[i])) continue;
      if (out[i].find(" = phi ") == std::string::npos) continue;
      for (const auto &kv : bb_tail) {
        const std::string from = ", %" + kv.first + " ]";
        const std::string to = ", %" + kv.second + " ]";
        size_t pos = 0;
        while ((pos = out[i].find(from, pos)) != std::string::npos) {
          out[i].replace(pos, from.size(), to);
          pos += to.size();
        }
      }
    }
  };

  for (size_t li = 0; li < lines.size(); li++) {
    const std::string &l = lines[li];
    if (!in_fn && l.rfind("define ", 0) == 0 && l.find('{') != std::string::npos) {
      in_fn = true;
      cur_fl = fn_idx < fn_flags.size() ? fn_flags[fn_idx] : FnFlags{};
      fn_idx++;
      fn_injected = false;
      fn_start_idx = out.size();
      cur_bb = "0";
      bb_tail.clear();
      own_phis.clear();
      out.push_back(l);
      if (cur_fl.has_uav) {
        bool next_has_lbl = false;
        for (size_t k = li + 1; k < lines.size(); k++) {
          const std::string tc = trim_pmu(strip_comment_pmu(lines[k]));
          if (tc.empty()) continue;
          std::smatch lm;
          if (std::regex_match(lines[k], lm, lbl_re)) next_has_lbl = true;
          break;
        }
        if (!next_has_lbl) {
          emit_prologue(cur_fl.has_disc);
          out.push_back("  br label %__pmu_body");
          out.push_back("__pmu_body:");
          bb_tail["0"] = "__pmu_body";
          cur_bb = "__pmu_body";
          fn_injected = true;
        }
      }
      continue;
    }
    if (in_fn && l == "}") {
      patch_fn_phis();
      in_fn = false;
      out.push_back(l);
      continue;
    }
    if (!in_fn || !cur_fl.has_uav) {
      out.push_back(l);
      continue;
    }

    std::smatch lm;
    if (std::regex_match(l, lm, lbl_re)) {
      cur_bb = lm[1].str();
      out.push_back(l);
      if (!fn_injected) {
        emit_prologue(cur_fl.has_disc);
        fn_injected = true;
      }
      continue;
    }
    if (std::regex_match(l, lm, num_lbl_re)) {
      cur_bb = lm[1].str();
      out.push_back(l);
      continue;
    }

    const std::string c = strip_comment_pmu(l);
    if (cur_fl.has_disc && c.find("@dx.op.discard(") != std::string::npos) {
      std::smatch dm;
      if (std::regex_match(c, dm, disc_re)) {
        const std::string ind = dm[1].str();
        const std::string cond = trim_pmu(dm[2].str());
        const int id = ++uid;
        out.push_back(l);
        out.push_back(ind + "%__pmu_al_" + std::to_string(id) + " = load i1, i1* %__pmu_alive");
        out.push_back(ind + "%__pmu_nc_" + std::to_string(id) + " = xor i1 " + cond + ", true");
        out.push_back(ind + "%__pmu_na_" + std::to_string(id) + " = and i1 %__pmu_al_" + std::to_string(id) +
                      ", %__pmu_nc_" + std::to_string(id));
        out.push_back(ind + "store i1 %__pmu_na_" + std::to_string(id) + ", i1* %__pmu_alive");
        continue;
      }
    }

    if (is_uav_write_call(c)) {
      std::smatch vm;
      if (std::regex_match(c, vm, val_call_re)) {
        const std::string ind = vm[1].str();
        const std::string dst = vm[2].str();
        const std::string rhs = vm[3].str();
        const std::string rty = vm[4].str();
        const int id = ++uid;
        const std::string do_bb = "__pmu_do_" + std::to_string(id);
        const std::string dn_bb = "__pmu_dn_" + std::to_string(id);
        const std::string tmp = "%__pmu_v_" + std::to_string(id);
        const std::string prev_bb = cur_bb;
        std::string cond_var = "%__pmu_rep";
        if (cur_fl.has_disc) {
          out.push_back(ind + "%__pmu_ck_" + std::to_string(id) + " = load i1, i1* %__pmu_alive");
          out.push_back(ind + "%__pmu_go_" + std::to_string(id) + " = and i1 %__pmu_rep, %__pmu_ck_" + std::to_string(id));
          cond_var = "%__pmu_go_" + std::to_string(id);
        }
        out.push_back(ind + "br i1 " + cond_var + ", label %" + do_bb + ", label %" + dn_bb);
        out.push_back(do_bb + ":");
        out.push_back(ind + tmp + " = " + rhs);
        out.push_back(ind + "br label %" + dn_bb);
        out.push_back(dn_bb + ":");
        const std::string phi_line = ind + dst + " = phi " + rty + " [ " + tmp + ", %" + do_bb + " ], [ 0, %" + prev_bb + " ]";
        out.push_back(phi_line);
        own_phis.insert(phi_line);
        std::string orig = prev_bb;
        for (const auto &kv : bb_tail)
          if (kv.second == prev_bb) { orig = kv.first; break; }
        bb_tail[orig] = dn_bb;
        cur_bb = dn_bb;
        count++;
        continue;
      }
      if (std::regex_match(c, vm, void_call_re)) {
        const std::string ind = vm[1].str();
        const std::string rhs = vm[2].str();
        const int id = ++uid;
        const std::string do_bb = "__pmu_do_" + std::to_string(id);
        const std::string dn_bb = "__pmu_dn_" + std::to_string(id);
        const std::string prev_bb = cur_bb;
        std::string cond_var = "%__pmu_rep";
        if (cur_fl.has_disc) {
          out.push_back(ind + "%__pmu_ck_" + std::to_string(id) + " = load i1, i1* %__pmu_alive");
          out.push_back(ind + "%__pmu_go_" + std::to_string(id) + " = and i1 %__pmu_rep, %__pmu_ck_" + std::to_string(id));
          cond_var = "%__pmu_go_" + std::to_string(id);
        }
        out.push_back(ind + "br i1 " + cond_var + ", label %" + do_bb + ", label %" + dn_bb);
        out.push_back(do_bb + ":");
        out.push_back(ind + rhs);
        out.push_back(ind + "br label %" + dn_bb);
        out.push_back(dn_bb + ":");
        std::string orig = prev_bb;
        for (const auto &kv : bb_tail)
          if (kv.second == prev_bb) { orig = kv.first; break; }
        bb_tail[orig] = dn_bb;
        cur_bb = dn_bb;
        count++;
        continue;
      }
    }

    out.push_back(l);
  }

  if (!count) return 0;

  const std::string attr = find_decl_attr_pmu(lines);
  bool has_si = false, has_cov = false;
  for (const auto &l : out) {
    if (l.find("declare i32 @dx.op.sampleIndex(") != std::string::npos) has_si = true;
    if (l.find("declare i32 @dx.op.coverage(") != std::string::npos) has_cov = true;
  }
  size_t ins = out.size();
  for (size_t i = 0; i < out.size(); i++) {
    if (!out[i].empty() && out[i][0] == '!') { ins = i; break; }
  }
  if (!has_cov) out.insert(out.begin() + (ptrdiff_t)ins, "declare i32 @dx.op.coverage(i32) " + attr);
  if (!has_si) out.insert(out.begin() + (ptrdiff_t)ins, "declare i32 @dx.op.sampleIndex(i32) " + attr);

  ir = join_lines_pmu(out);
  return count;
}

}

bool dxil_ps_has_uav_writes(const void *code, size_t size) {
  if (!code || size < 32) return false;
  const auto *b = static_cast<const uint8_t *>(code);
  return bc_has_tok_pmu(b, size, "atomicBinOp") ||
         bc_has_tok_pmu(b, size, "atomicCompareExchange") ||
         bc_has_tok_pmu(b, size, "bufferStore") ||
         bc_has_tok_pmu(b, size, "rawBufferStore") ||
         bc_has_tok_pmu(b, size, "textureStore") ||
         bc_has_tok_pmu(b, size, "bufferUpdateCounter");
}

bool dxil_ps_msaa_gate_uav_writes(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced,
                                  std::string &err) {
  if (replaced) *replaced = 0;
  if (!dxil_ps_has_uav_writes(code, size)) return true;
  return dxil_transform_ir(code, size, out, replaced, err, rewrite_ps_msaa_uav_ir, "D3D12MTL_DUMP_PS_MSAA_UAV");
}

}
