#include "dxil_sm67.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <regex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);

namespace {

std::vector<std::string> split_s67_lines(const std::string &s) {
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

std::string trim_s67(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_s67_md(const std::string &body) {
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
        out.push_back(trim_s67(body.substr(st, i - st)));
        st = i + 1;
      }
    }
  }
  if (st <= body.size()) out.push_back(trim_s67(body.substr(st)));
  return out;
}

int parse_s67_ref(const std::string &s) {
  size_t p = s.find('!');
  if (p == std::string::npos || p + 1 >= s.size() || s[p + 1] < '0' || s[p + 1] > '9') return -1;
  return std::atoi(s.c_str() + p + 1);
}

int parse_s67_int(const std::string &s, int def = 0) {
  size_t p = s.find_last_of(' ');
  const char *c = (p == std::string::npos) ? s.c_str() : s.c_str() + p + 1;
  if ((*c >= '0' && *c <= '9') || *c == '-') return std::atoi(c);
  return def;
}

int rw_sm67(std::string &ir, std::string &err) {
  const bool has_qvote = ir.find("@dx.op.quadVote.") != std::string::npos;
  const bool has_graw = ir.find("@dx.op.textureGatherRaw.") != std::string::npos;
  const bool has_tload = ir.find("@dx.op.textureLoad.") != std::string::npos;
  if (!has_qvote && !has_graw && !has_tload) return 0;

  auto lines = split_s67_lines(ir);
  std::unordered_map<int, std::string> md_body;
  int ep_id = -1;
  std::string stage;
  int sm_maj = 6, sm_min = 0;
  static const std::regex md_re(R"(^!(\d+)\s*=\s*(?:distinct\s+)?!\{(.*)\}\s*$)");
  static const std::regex ep_re(R"(^!dx\.entryPoints\s*=\s*!\{!(\d+)\}\s*$)");
  static const std::regex sm_re(R"(^!\d+\s*=\s*!\{!\"([a-z]+)\",\s*i32\s+(\d+),\s*i32\s+(\d+)\}\s*$)");
  for (const auto &l : lines) {
    std::smatch m;
    if (l.rfind("!dx.entryPoints", 0) == 0 && std::regex_match(l, m, ep_re)) ep_id = std::atoi(m[1].str().c_str());
    else if (!l.empty() && l[0] == '!' && std::regex_match(l, m, md_re)) md_body[std::atoi(m[1].str().c_str())] = m[2].str();
    if (stage.empty() && !l.empty() && l[0] == '!' && std::regex_match(l, m, sm_re)) {
      stage = m[1].str();
      sm_maj = std::atoi(m[2].str().c_str());
      sm_min = std::atoi(m[3].str().c_str());
    }
  }
  const bool is_sm67 = (sm_maj > 6) || (sm_maj == 6 && sm_min >= 7);

  uint32_t tg_x = 0, tg_y = 0, tg_z = 0;
  if (stage == "cs" && ep_id >= 0 && md_body.count(ep_id)) {
    auto epf = split_s67_md(md_body[ep_id]);
    if (epf.size() >= 5) {
      int pid = parse_s67_ref(epf[4]);
      if (pid >= 0 && md_body.count(pid)) {
        auto pf = split_s67_md(md_body[pid]);
        for (size_t i = 0; i + 1 < pf.size(); i += 2) {
          if (parse_s67_int(pf[i], -1) == 4) {
            int tid = parse_s67_ref(pf[i + 1]);
            if (tid >= 0 && md_body.count(tid)) {
              auto tf = split_s67_md(md_body[tid]);
              if (tf.size() >= 3) {
                tg_x = (uint32_t)std::max(1, parse_s67_int(tf[0], 1));
                tg_y = (uint32_t)std::max(1, parse_s67_int(tf[1], 1));
                tg_z = (uint32_t)std::max(1, parse_s67_int(tf[2], 1));
              }
            }
          }
        }
      }
    }
  }
  const bool do_cs_qvote = has_qvote && stage == "cs" && tg_x >= 2 && (tg_x % 2 == 0) &&
                           tg_y >= 2 && (tg_y % 2 == 0) && (tg_x * tg_y * tg_z <= 1024u) &&
                           ir.find("@dx.op.deriv") == std::string::npos;

  static const std::regex qvote_re(
      R"(^(\s*)(%[A-Za-z0-9_.$]+)\s*=\s*(?:tail\s+)?call\s+i1\s+@dx\.op\.quadVote\.i1\(i32\s+222,\s*i1\s+([^,]+),\s*i8\s+(\d+)\).*$)");
  static const std::regex tload_re(
      R"(^(\s*)(%[A-Za-z0-9_.$]+)\s*=\s*(?:tail\s+)?call\s+(%dx\.types\.ResRet\.[A-Za-z0-9_]+)\s+@dx\.op\.textureLoad\.([A-Za-z0-9_]+)\(i32\s+66,\s*%dx\.types\.Handle\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^)]+)\).*$)");
  static const std::regex graw_re(
      R"(^(\s*)(%[A-Za-z0-9_.$]+)\s*=\s*(?:tail\s+)?call\s+%dx\.types\.ResRet\.(i16|i32|i64)\s+@dx\.op\.textureGatherRaw\.(i16|i32|i64)\(i32\s+223,\s*%dx\.types\.Handle\s+([^,]+),\s*%dx\.types\.Handle\s+([^,]+),\s*float\s+([^,]+),\s*float\s+([^,]+),\s*float\s+([^,]+),\s*float\s+([^,]+),\s*i32\s+([^,]+),\s*i32\s+([^)]+)\).*$)");

  std::unordered_set<std::string> graw16_handles, graw64_handles;
  if (has_graw) {
    for (const auto &l : lines) {
      std::smatch m;
      if (l.find("@dx.op.textureGatherRaw.") != std::string::npos && std::regex_match(l, m, graw_re)) {
        if (m[3].str() == "i16") graw16_handles.insert(trim_s67(m[5].str()));
        else if (m[3].str() == "i64") graw64_handles.insert(trim_s67(m[5].str()));
      }
    }
  }

  size_t def_line = lines.size(), end_line = lines.size(), pro_line = lines.size();
  if (do_cs_qvote) {
    for (size_t i = 0; i < lines.size(); i++) {
      std::string tl = trim_s67(lines[i]);
      if (tl.rfind("define void @", 0) == 0 && tl.back() == '{') { def_line = i; break; }
    }
    if (def_line < lines.size()) {
      for (size_t i = def_line + 1; i < lines.size(); i++) {
        if (trim_s67(lines[i]) == "}") { end_line = i; break; }
      }
      pro_line = def_line + 1;
      while (pro_line < end_line) {
        std::string tl = trim_s67(lines[pro_line]);
        if (tl.empty() || tl[0] == ';' || tl.back() == ':' || tl.find(" = alloca ") != std::string::npos) {
          pro_line++;
          continue;
        }
        break;
      }
    }
  }

  const uint32_t tg_total = tg_x * tg_y * tg_z;
  std::vector<std::string> out;
  out.reserve(lines.size() + 64);
  int changes = 0;
  int uid = 0;
  bool need_tg_global = false;
  bool need_tid_decl = false;
  bool need_bar_decl = false;
  bool need_gather_i32_decl = false;
  bool need_resret_i32 = false;
  bool used_cs_qvote = false;

  for (size_t i = 0; i < lines.size(); i++) {
    if (do_cs_qvote && i == pro_line) {
      used_cs_qvote = true;
      need_tg_global = true;
      need_tid_decl = true;
      need_bar_decl = true;
      out.push_back("  %__s67_tx = call i32 @dx.op.threadIdInGroup.i32(i32 95, i32 0)");
      out.push_back("  %__s67_ty = call i32 @dx.op.threadIdInGroup.i32(i32 95, i32 1)");
      out.push_back("  %__s67_tz = call i32 @dx.op.threadIdInGroup.i32(i32 95, i32 2)");
      out.push_back("  %__s67_zy = mul i32 %__s67_tz, " + std::to_string(tg_y));
      out.push_back("  %__s67_r0 = add i32 %__s67_zy, %__s67_ty");
      out.push_back("  %__s67_rx = mul i32 %__s67_r0, " + std::to_string(tg_x));
      out.push_back("  %__s67_idx = add i32 %__s67_rx, %__s67_tx");
      out.push_back("  %__s67_qx = and i32 %__s67_tx, -2");
      out.push_back("  %__s67_qy = and i32 %__s67_ty, -2");
      out.push_back("  %__s67_qr = add i32 %__s67_zy, %__s67_qy");
      out.push_back("  %__s67_qb = mul i32 %__s67_qr, " + std::to_string(tg_x));
      out.push_back("  %__s67_q00 = add i32 %__s67_qb, %__s67_qx");
      out.push_back("  %__s67_q10 = add i32 %__s67_q00, 1");
      out.push_back("  %__s67_q01 = add i32 %__s67_q00, " + std::to_string(tg_x));
      out.push_back("  %__s67_q11 = add i32 %__s67_q01, 1");
    }
    const std::string &l = lines[i];

    if (!graw16_handles.empty() || !graw64_handles.empty()) {
      size_t eq = l.find(" = ");
      if (eq != std::string::npos && l.find("@dx.op.annotateHandle(") != std::string::npos) {
        std::string lhs = trim_s67(l.substr(0, eq));
        if (graw16_handles.count(lhs)) {
          std::string mod = l;
          size_t at = mod.find("i32 259 }");
          if (at != std::string::npos) {
            mod.replace(at, 9, "i32 261 }");
            out.push_back(mod);
            changes++;
            continue;
          }
        } else if (graw64_handles.count(lhs)) {
          std::string mod = l;
          size_t at = mod.find("i32 261 }");
          if (at != std::string::npos) {
            mod.replace(at, 9, "i32 517 }");
            out.push_back(mod);
            changes++;
            continue;
          }
        }
      }
    }

    std::smatch m;
    if (do_cs_qvote && l.find("@dx.op.quadVote.") != std::string::npos && std::regex_match(l, m, qvote_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string cond = trim_s67(m[3].str());
      const int op = std::atoi(m[4].str().c_str());
      const std::string id = std::to_string(uid++);
      const std::string arr_ty = "[" + std::to_string(tg_total) + " x i32]";
      out.push_back(ind + "%__s67_qvz_" + id + " = zext i1 " + cond + " to i32");
      out.push_back(ind + "%__s67_qvp_" + id + " = getelementptr inbounds " + arr_ty + ", " + arr_ty +
                    " addrspace(3)* @__d3dmtl_s67_qvote_tg, i32 0, i32 %__s67_idx");
      out.push_back(ind + "store i32 %__s67_qvz_" + id + ", i32 addrspace(3)* %__s67_qvp_" + id + ", align 4");
      out.push_back(ind + "call void @dx.op.barrier(i32 80, i32 9)");
      out.push_back(ind + "%__s67_qp00_" + id + " = getelementptr inbounds " + arr_ty + ", " + arr_ty +
                    " addrspace(3)* @__d3dmtl_s67_qvote_tg, i32 0, i32 %__s67_q00");
      out.push_back(ind + "%__s67_qp10_" + id + " = getelementptr inbounds " + arr_ty + ", " + arr_ty +
                    " addrspace(3)* @__d3dmtl_s67_qvote_tg, i32 0, i32 %__s67_q10");
      out.push_back(ind + "%__s67_qp01_" + id + " = getelementptr inbounds " + arr_ty + ", " + arr_ty +
                    " addrspace(3)* @__d3dmtl_s67_qvote_tg, i32 0, i32 %__s67_q01");
      out.push_back(ind + "%__s67_qp11_" + id + " = getelementptr inbounds " + arr_ty + ", " + arr_ty +
                    " addrspace(3)* @__d3dmtl_s67_qvote_tg, i32 0, i32 %__s67_q11");
      out.push_back(ind + "%__s67_v00_" + id + " = load i32, i32 addrspace(3)* %__s67_qp00_" + id + ", align 4");
      out.push_back(ind + "%__s67_v10_" + id + " = load i32, i32 addrspace(3)* %__s67_qp10_" + id + ", align 4");
      out.push_back(ind + "%__s67_v01_" + id + " = load i32, i32 addrspace(3)* %__s67_qp01_" + id + ", align 4");
      out.push_back(ind + "%__s67_v11_" + id + " = load i32, i32 addrspace(3)* %__s67_qp11_" + id + ", align 4");
      out.push_back(ind + "call void @dx.op.barrier(i32 80, i32 9)");
      const std::string comb = (op == 1) ? "and" : "or";
      out.push_back(ind + "%__s67_c0_" + id + " = " + comb + " i32 %__s67_v00_" + id + ", %__s67_v10_" + id);
      out.push_back(ind + "%__s67_c1_" + id + " = " + comb + " i32 %__s67_v01_" + id + ", %__s67_v11_" + id);
      out.push_back(ind + "%__s67_c2_" + id + " = " + comb + " i32 %__s67_c0_" + id + ", %__s67_c1_" + id);
      out.push_back(ind + dst + " = icmp ne i32 %__s67_c2_" + id + ", 0");
      changes++;
      continue;
    }

    if (is_sm67 && has_tload && l.find("@dx.op.textureLoad.") != std::string::npos && std::regex_match(l, m, tload_re)) {
      std::string offs[3] = {trim_s67(m[10].str()), trim_s67(m[11].str()), trim_s67(m[12].str())};
      bool any_dyn = false;
      for (int k = 0; k < 3; k++) {
        if (!offs[k].empty() && offs[k][0] == '%') any_dyn = true;
      }
      if (any_dyn) {
        const std::string ind = m[1].str();
        std::string noff[3];
        for (int k = 0; k < 3; k++) {
          if (!offs[k].empty() && offs[k][0] == '%') {
            std::string id = std::to_string(uid++);
            out.push_back(ind + "%__s67_os_" + id + " = shl i32 " + offs[k] + ", 28");
            out.push_back(ind + "%__s67_oa_" + id + " = ashr i32 %__s67_os_" + id + ", 28");
            noff[k] = "%__s67_oa_" + id;
          } else {
            noff[k] = offs[k];
          }
        }
        out.push_back(ind + m[2].str() + " = call " + m[3].str() + " @dx.op.textureLoad." + m[4].str() +
                      "(i32 66, %dx.types.Handle " + trim_s67(m[5].str()) + ", i32 " + trim_s67(m[6].str()) +
                      ", i32 " + trim_s67(m[7].str()) + ", i32 " + trim_s67(m[8].str()) + ", i32 " + trim_s67(m[9].str()) +
                      ", i32 " + noff[0] + ", i32 " + noff[1] + ", i32 " + noff[2] + ")");
        changes++;
        continue;
      }
    }

    if (has_graw && l.find("@dx.op.textureGatherRaw.") != std::string::npos && std::regex_match(l, m, graw_re)) {
      const std::string ind = m[1].str();
      const std::string dst = m[2].str();
      const std::string ty = m[3].str();
      const std::string srv = trim_s67(m[5].str());
      const std::string smp = trim_s67(m[6].str());
      const std::string args = "%dx.types.Handle " + srv + ", %dx.types.Handle " + smp +
                               ", float " + trim_s67(m[7].str()) + ", float " + trim_s67(m[8].str()) +
                               ", float " + trim_s67(m[9].str()) + ", float " + trim_s67(m[10].str()) +
                               ", i32 " + trim_s67(m[11].str()) + ", i32 " + trim_s67(m[12].str());
      const std::string id = std::to_string(uid++);
      need_gather_i32_decl = true;
      need_resret_i32 = true;
      if (ty == "i32") {
        out.push_back(ind + dst + " = call %dx.types.ResRet.i32 @dx.op.textureGather.i32(i32 73, " + args + ", i32 0)");
      } else if (ty == "i16") {
        out.push_back(ind + "%__s67_g32_" + id + " = call %dx.types.ResRet.i32 @dx.op.textureGather.i32(i32 73, " + args + ", i32 0)");
        std::string cur = "undef";
        for (int k = 0; k < 4; k++) {
          std::string ks = std::to_string(k);
          out.push_back(ind + "%__s67_ge_" + id + "_" + ks + " = extractvalue %dx.types.ResRet.i32 %__s67_g32_" + id + ", " + ks);
          out.push_back(ind + "%__s67_gt_" + id + "_" + ks + " = trunc i32 %__s67_ge_" + id + "_" + ks + " to i16");
          std::string nxt = "%__s67_gi_" + id + "_" + ks;
          out.push_back(ind + nxt + " = insertvalue %dx.types.ResRet.i16 " + cur + ", i16 %__s67_gt_" + id + "_" + ks + ", " + ks);
          cur = nxt;
        }
        out.push_back(ind + "%__s67_gs_" + id + " = extractvalue %dx.types.ResRet.i32 %__s67_g32_" + id + ", 4");
        out.push_back(ind + dst + " = insertvalue %dx.types.ResRet.i16 " + cur + ", i32 %__s67_gs_" + id + ", 4");
      } else {
        out.push_back(ind + "%__s67_glo_" + id + " = call %dx.types.ResRet.i32 @dx.op.textureGather.i32(i32 73, " + args + ", i32 0)");
        out.push_back(ind + "%__s67_ghi_" + id + " = call %dx.types.ResRet.i32 @dx.op.textureGather.i32(i32 73, " + args + ", i32 1)");
        std::string cur = "undef";
        for (int k = 0; k < 4; k++) {
          std::string ks = std::to_string(k);
          out.push_back(ind + "%__s67_el_" + id + "_" + ks + " = extractvalue %dx.types.ResRet.i32 %__s67_glo_" + id + ", " + ks);
          out.push_back(ind + "%__s67_eh_" + id + "_" + ks + " = extractvalue %dx.types.ResRet.i32 %__s67_ghi_" + id + ", " + ks);
          out.push_back(ind + "%__s67_zl_" + id + "_" + ks + " = zext i32 %__s67_el_" + id + "_" + ks + " to i64");
          out.push_back(ind + "%__s67_zh_" + id + "_" + ks + " = zext i32 %__s67_eh_" + id + "_" + ks + " to i64");
          out.push_back(ind + "%__s67_sh_" + id + "_" + ks + " = shl i64 %__s67_zh_" + id + "_" + ks + ", 32");
          out.push_back(ind + "%__s67_or_" + id + "_" + ks + " = or i64 %__s67_sh_" + id + "_" + ks + ", %__s67_zl_" + id + "_" + ks);
          std::string nxt = "%__s67_gi_" + id + "_" + ks;
          out.push_back(ind + nxt + " = insertvalue %dx.types.ResRet.i64 " + cur + ", i64 %__s67_or_" + id + "_" + ks + ", " + ks);
          cur = nxt;
        }
        out.push_back(ind + "%__s67_gs_" + id + " = extractvalue %dx.types.ResRet.i32 %__s67_glo_" + id + ", 4");
        out.push_back(ind + dst + " = insertvalue %dx.types.ResRet.i64 " + cur + ", i32 %__s67_gs_" + id + ", 4");
      }
      changes++;
      continue;
    }

    if (has_graw && l.rfind("declare ", 0) == 0 && l.find("@dx.op.textureGatherRaw.") != std::string::npos) continue;
    if (used_cs_qvote && l.rfind("declare ", 0) == 0 && l.find("@dx.op.quadVote.") != std::string::npos) continue;

    out.push_back(l);
  }
  if (changes == 0) return 0;

  std::string text;
  text.reserve(ir.size() + 2048);
  for (const auto &l : out) { text += l; text += '\n'; }

  auto insert_before_define = [&](const std::string &decl) {
    size_t at = text.find("\ndefine ");
    if (at == std::string::npos) at = text.find("define ");
    if (at != std::string::npos) text.insert(at == 0 ? 0 : at + 1, decl + "\n");
  };
  if (need_resret_i32 && text.find("%dx.types.ResRet.i32 = type ") == std::string::npos)
    insert_before_define("%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }");
  if (need_tg_global) {
    const std::string arr_ty = "[" + std::to_string(tg_total) + " x i32]";
    insert_before_define("@__d3dmtl_s67_qvote_tg = internal addrspace(3) global " + arr_ty + " undef, align 4");
  }

  int max_attr = 10;
  static const std::regex attr_re(R"(attributes #(\d+) =)");
  for (auto it = std::sregex_iterator(text.begin(), text.end(), attr_re); it != std::sregex_iterator(); ++it)
    max_attr = std::max(max_attr, std::stoi((*it)[1]));
  const std::string a_rn = "#" + std::to_string(max_attr + 1);
  const std::string a_ro = "#" + std::to_string(max_attr + 2);
  const std::string a_bar = "#" + std::to_string(max_attr + 3);
  bool nrn = false, nro = false, nbar = false;
  std::string decls;
  if (need_tid_decl && text.find("declare i32 @dx.op.threadIdInGroup.i32(") == std::string::npos) {
    decls += "declare i32 @dx.op.threadIdInGroup.i32(i32, i32) " + a_rn + "\n";
    nrn = true;
  }
  if (need_bar_decl && text.find("declare void @dx.op.barrier(") == std::string::npos) {
    decls += "declare void @dx.op.barrier(i32, i32) " + a_bar + "\n";
    nbar = true;
  }
  if (need_gather_i32_decl && text.find("declare %dx.types.ResRet.i32 @dx.op.textureGather.i32(") == std::string::npos) {
    decls += "declare %dx.types.ResRet.i32 @dx.op.textureGather.i32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32) " + a_ro + "\n";
    nro = true;
  }
  if (!decls.empty()) {
    std::string attrs;
    if (nrn) attrs += "attributes " + a_rn + " = { nounwind readnone }\n";
    if (nro) attrs += "attributes " + a_ro + " = { nounwind readonly }\n";
    if (nbar) attrs += "attributes " + a_bar + " = { noduplicate nounwind }\n";
    size_t at = text.find("\nattributes ");
    if (at == std::string::npos) at = text.find("\n!");
    if (at != std::string::npos) text.insert(at + 1, decls + attrs);
  }
  ir.swap(text);
  (void)err;
  return changes;
}

}

bool dxil_patch_sm67(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err) {
  if (replaced) *replaced = 0;
  if (!code || size < 32) return true;
  const auto *b = static_cast<const uint8_t *>(code);
  auto has_tok = [](const uint8_t *buf, size_t len, const char *needle) {
    const size_t nlen = std::strlen(needle);
    if (!nlen || nlen > 30 || len < nlen) return false;
    for (size_t i = 0; i + nlen <= len; i++)
      if (buf[i] == (uint8_t)needle[0] && std::memcmp(buf + i, needle, nlen) == 0) return true;
    uint8_t codes[32];
    for (size_t i = 0; i < nlen; i++) {
      char c = needle[i];
      int v = (c >= 'a' && c <= 'z') ? (c - 'a') : (c >= 'A' && c <= 'Z') ? (26 + c - 'A') : (c >= '0' && c <= '9') ? (52 + c - '0') : (c == '.') ? 62 : (c == '_') ? 63 : -1;
      if (v < 0) return false;
      codes[i] = (uint8_t)v;
    }
    const size_t total_bits = nlen * 6;
    for (unsigned shift = 0; shift < 8; shift++) {
      const size_t span = (shift + total_bits + 7) / 8;
      if (span > len) continue;
      uint8_t pat[32] = {}, mask[32] = {};
      for (size_t i = 0; i < nlen; i++)
        for (unsigned bb = 0; bb < 6; bb++) {
          const size_t bp = shift + i * 6 + bb;
          mask[bp >> 3] |= (uint8_t)(1u << (bp & 7u));
          if (codes[i] & (1u << bb)) pat[bp >> 3] |= (uint8_t)(1u << (bp & 7u));
        }
      for (size_t pos = 0; pos + span <= len; pos++) {
        if ((buf[pos] & mask[0]) != pat[0]) continue;
        bool ok = true;
        for (size_t k = 1; k < span; k++) if ((buf[pos + k] & mask[k]) != pat[k]) { ok = false; break; }
        if (ok) return true;
      }
    }
    return false;
  };
  if (!has_tok(b, size, "quadVote") && !has_tok(b, size, "textureGatherRaw") && !has_tok(b, size, "textureLoad"))
    return true;
  return dxil_transform_ir(code, size, out, replaced, err, rw_sm67, "D3D12MTL_DUMP_SM67");
}

}
