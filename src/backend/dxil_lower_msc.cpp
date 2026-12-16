#include "dxil_lower_msc.hpp"
#include "dxil_viewport_idx.hpp"
#include "d3d12mtl_abi.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);

namespace {

std::vector<std::string> split_ir_lines(const std::string &s) {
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

std::string trim_copy(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) a++;
  while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}

int max_attr_group(const std::string &ir) {
  int m = 0;
  static const std::regex re(R"(attributes #(\d+) =)");
  for (std::sregex_iterator it(ir.begin(), ir.end(), re), end; it != end; ++it)
    m = std::max(m, std::stoi((*it)[1].str()));
  return m;
}

void insert_decls_and_attrs(std::string &ir, const std::vector<std::string> &decls, const std::vector<std::string> &attrs,
                            const std::vector<std::string> &globals = {}) {
  if (!globals.empty()) {
    size_t at = ir.find("\ndefine ");
    if (at == std::string::npos) at = ir.find("define ");
    if (at != std::string::npos) {
      std::string gblk;
      for (const auto &g : globals) gblk += g + "\n";
      ir.insert(at == 0 ? 0 : at + 1, gblk);
    }
  }
  if (!decls.empty() || !attrs.empty()) {
    std::string blk;
    for (const auto &d : decls) {
      size_t paren = d.find('(');
      std::string key = paren != std::string::npos ? d.substr(0, paren + 1) : d;
      if (ir.find(key) == std::string::npos) blk += d + "\n";
    }
    for (const auto &a : attrs) blk += a + "\n";
    if (!blk.empty()) {
      size_t at = ir.find("\nattributes ");
      if (at == std::string::npos) at = ir.find("\n!");
      if (at != std::string::npos) ir.insert(at + 1, blk);
      else ir += "\n" + blk;
    }
  }
}

int rewrite_gs_empty_topology(std::string &ir) {
  if (ir.find("!\"gs\"") == std::string::npos) return 0;
  static const std::regex gs_prop_re(R"((!\d+\s*=\s*!\{i32\s+\d+,\s*i32\s+\d+,\s*i32\s+)0(,\s*i32\s+)0(,\s*i32\s+\d+\}))");
  if (!std::regex_search(ir, gs_prop_re)) return 0;
  ir = std::regex_replace(ir, gs_prop_re, "$11$21$3");
  return 1;
}

int rewrite_mesh_outputs(std::string &ir) {
  if (ir.find("!\"ms\"") == std::string::npos || ir.find("@dx.op.storeVertexOutput.") == std::string::npos) return 0;

  auto lines = split_ir_lines(ir);
  static const std::regex svo_re(
      R"(^\s*call void @dx\.op\.storeVertexOutput\.(f32|i32|f16|i16)\(i32 171, i32 (\d+), i32 ([^,]+), i8 (\d+), (float|i32|half|i16) ([^,]+), i32 ([^)]+)\))");
  static const std::regex label_re(R"(^; <label>:(\d+).*)");
  static const std::regex named_label_re(R"(^([A-Za-z0-9_.$]+):(?:\s*;.*)?$)");

  bool dynamic_row = false;
  bool multi_block = false;
  std::string cur_bb = "0";
  std::map<std::tuple<int, int, int>, std::set<std::string>> blocks_of_comp;
  bool in_fn = false;

  for (const auto &l : lines) {
    if (l.rfind("define void @", 0) == 0) {
      in_fn = true;
      cur_bb = "0";
      continue;
    }
    if (in_fn && l == "}") {
      in_fn = false;
      continue;
    }
    if (!in_fn) continue;
    std::smatch lm;
    if (l.rfind("; <label>:", 0) == 0 && std::regex_match(l, lm, label_re)) cur_bb = lm[1].str();
    else if (!l.empty() && l[0] != ' ' && l[0] != ';' && l[0] != '!' && std::regex_match(l, lm, named_label_re))
      cur_bb = lm[1].str();

    std::smatch sm;
    if (std::regex_search(l, sm, svo_re)) {
      int sig_id = std::stoi(sm[2].str());
      std::string row_s = trim_copy(sm[3].str());
      int col = std::stoi(sm[4].str());
      bool is_num = !row_s.empty() && std::all_of(row_s.begin(), row_s.end(), [](char c) { return std::isdigit((unsigned char)c); });
      if (!is_num) {
        dynamic_row = true;
      } else {
        int r = std::stoi(row_s);
        auto &bs = blocks_of_comp[{sig_id, r, col}];
        bs.insert(cur_bb);
      }
    }
  }

  std::map<std::pair<int, int>, std::set<std::string>> blocks_of_attr;
  for (const auto &[k, bs] : blocks_of_comp) {
    auto &all_b = blocks_of_attr[{std::get<0>(k), std::get<1>(k)}];
    all_b.insert(bs.begin(), bs.end());
    if (all_b.size() > 1) multi_block = true;
  }
  if (!dynamic_row && !multi_block) return 0;

  std::map<std::string, std::string> md;
  for (const auto &l : lines) {
    if (l.size() > 2 && l[0] == '!' && std::isdigit((unsigned char)l[1])) {
      size_t eq = l.find(" = ");
      if (eq != std::string::npos) md[trim_copy(l.substr(0, eq))] = trim_copy(l.substr(eq + 3));
    }
  }

  std::string ep_line;
  for (const auto &l : lines) {
    if (l.rfind("!dx.entryPoints = ", 0) == 0) {
      static const std::regex ref_re(R"(!\d+)");
      std::smatch m;
      if (std::regex_search(l, m, ref_re) && md.count(m[0].str())) ep_line = md[m[0].str()];
      break;
    }
  }
  if (ep_line.empty()) return 0;

  std::vector<std::string> ep_refs;
  {
    static const std::regex ref_re(R"(!\d+)");
    for (std::sregex_iterator it(ep_line.begin(), ep_line.end(), ref_re), end; it != end; ++it)
      ep_refs.push_back((*it)[0].str());
  }
  if (ep_refs.size() < 2) return 0;
  std::string sigs_tuple = md[ep_refs[0]];
  std::string props_tuple = md[ep_refs.back()];

  uint32_t num_threads = 1, max_verts = 0;
  {
    static const std::regex tag9_re(R"(i32\s+9,\s*(!\d+))");
    std::smatch m;
    if (std::regex_search(props_tuple, m, tag9_re) && md.count(m[1].str())) {
      std::string ms_node = md[m[1].str()];
      static const std::regex ms_re(R"(!\{(!\d+),\s*i32\s+(\d+),\s*i32\s+(\d+),\s*i32\s+(\d+))");
      std::smatch mm;
      if (std::regex_search(ms_node, mm, ms_re)) {
        max_verts = (uint32_t)std::stoul(mm[2].str());
        if (md.count(mm[1].str())) {
          std::string tg = md[mm[1].str()];
          static const std::regex tg_re(R"(!\{i32\s+(\d+),\s*i32\s+(\d+),\s*i32\s+(\d+)\})");
          std::smatch tm;
          if (std::regex_search(tg, tm, tg_re))
            num_threads = (uint32_t)std::stoul(tm[1].str()) * (uint32_t)std::stoul(tm[2].str()) * (uint32_t)std::stoul(tm[3].str());
        }
      }
    }
  }
  if (!max_verts || max_verts > 256) return 0;

  struct OutSigElem {
    int id = 0;
    std::string suffix = "f32";
    std::string llvm_ty = "float";
    int rows = 1;
    int cols = 4;
    int base_vec = 0;
  };
  std::map<int, OutSigElem> sig_elems;
  int total_vecs = 0;
  {
    static const std::regex sigs_re(R"(!\{(?:null|!\d+),\s*(!\d+))");
    std::smatch m;
    if (std::regex_search(sigs_tuple, m, sigs_re) && md.count(m[1].str())) {
      std::string out_list = md[m[1].str()];
      static const std::regex ref_re(R"(!\d+)");
      static const std::regex elem_re(
          R"(!\{i32\s+(\d+),\s*!\"[^\"]*\",\s*i8\s+(\d+),\s*i8\s+\d+,\s*!\d+,\s*i8\s+\d+,\s*i32\s+(\d+),\s*i8\s+(\d+))");
      for (std::sregex_iterator it(out_list.begin(), out_list.end(), ref_re), end; it != end; ++it) {
        std::string en = md[(*it)[0].str()];
        std::smatch em;
        if (std::regex_search(en, em, elem_re)) {
          OutSigElem e;
          e.id = std::stoi(em[1].str());
          int comp_ty = std::stoi(em[2].str());
          e.rows = std::max(1, std::stoi(em[3].str()));
          e.cols = std::clamp(std::stoi(em[4].str()), 1, 4);
          if (comp_ty == 8 || comp_ty == 9) { e.suffix = "f32"; e.llvm_ty = "float"; }
          else if (comp_ty == 2 || comp_ty == 3) { e.suffix = "i16"; e.llvm_ty = "i16"; }
          else if (comp_ty == 6 || comp_ty == 7) { e.suffix = "f16"; e.llvm_ty = "half"; }
          else { e.suffix = "i32"; e.llvm_ty = "i32"; }
          e.base_vec = total_vecs;
          total_vecs += e.rows;
          sig_elems[e.id] = e;
        }
      }
    }
  }
  if (sig_elems.empty() || total_vecs <= 0) return 0;

  const uint32_t total_scalars = max_verts * (uint32_t)total_vecs * 4u;
  if (total_scalars * 4u > 24576u) return 0;

  std::vector<std::string> out;
  out.reserve(lines.size() + 256);
  int uid = 0;
  int attr_base = max_attr_group(ir);
  std::string attr_nw = "#" + std::to_string(attr_base + 1);
  std::string attr_rn = "#" + std::to_string(attr_base + 2);
  std::vector<std::string> decls, attrs, globals;
  globals.push_back("@d3dmtl_ms_vbuf = internal unnamed_addr addrspace(3) global [" + std::to_string(total_scalars) +
                    " x i32] undef, align 4");
  globals.push_back("@d3dmtl_ms_vcnt = internal unnamed_addr addrspace(3) global i32 undef, align 4");

  bool need_barrier = false;
  bool need_flat_tid = num_threads > 1;
  std::set<std::string> used_svo_suffixes;

  static const std::regex smc_re(R"(^\s*call void @dx\.op\.setMeshOutputCounts\(i32 168, i32 ([^,]+), i32 ([^)]+)\))");
  in_fn = false;
  bool zeroed_entry = false;
  int rewritten = 0;

  for (size_t i = 0; i < lines.size(); i++) {
    const std::string &l = lines[i];
    if (l.rfind("define void @", 0) == 0) {
      in_fn = true;
      zeroed_entry = false;
      out.push_back(l);
      continue;
    }
    if (in_fn && !zeroed_entry) {
      zeroed_entry = true;
      if (num_threads == 1) {
        out.push_back("  store i32 0, i32 addrspace(3)* @d3dmtl_ms_vcnt, align 4");
      } else {
        std::string tid = "%d3dmtl_ms_tid0";
        out.push_back("  " + tid + " = call i32 @dx.op.flattenedThreadIdInGroup.i32(i32 96)");
        out.push_back("  %d3dmtl_ms_is0 = icmp eq i32 " + tid + ", 0");
        out.push_back("  br i1 %d3dmtl_ms_is0, label %d3dmtl_ms_z0, label %d3dmtl_ms_z1");
        out.push_back("d3dmtl_ms_z0:");
        out.push_back("  store i32 0, i32 addrspace(3)* @d3dmtl_ms_vcnt, align 4");
        out.push_back("  br label %d3dmtl_ms_z1");
        out.push_back("d3dmtl_ms_z1:");
        out.push_back("  call void @dx.op.barrier(i32 80, i32 9)");
        need_barrier = true;
      }
    }
    if (in_fn && l == "}") {
      in_fn = false;
      out.push_back(l);
      continue;
    }
    if (in_fn) {
      std::smatch sm;
      if (std::regex_search(l, sm, smc_re)) {
        std::string vcnt = trim_copy(sm[1].str());
        out.push_back(l);
        out.push_back("  store i32 " + vcnt + ", i32 addrspace(3)* @d3dmtl_ms_vcnt, align 4");
        rewritten++;
        continue;
      }
      if (std::regex_search(l, sm, svo_re)) {
        int sig_id = std::stoi(sm[2].str());
        auto it = sig_elems.find(sig_id);
        if (it != sig_elems.end()) {
          const auto &se = it->second;
          std::string row_s = trim_copy(sm[3].str());
          int col = std::stoi(sm[4].str());
          std::string val_ty = sm[5].str();
          std::string val_s = trim_copy(sm[6].str());
          std::string vtx_s = trim_copy(sm[7].str());
          std::string u = std::to_string(uid++);

          std::string ival = val_s;
          if (val_ty == "float") {
            ival = "%d3dmtl_ms_bc" + u;
            out.push_back("  " + ival + " = bitcast float " + val_s + " to i32");
          } else if (val_ty == "half") {
            std::string h16 = "%d3dmtl_ms_bh" + u;
            ival = "%d3dmtl_ms_bc" + u;
            out.push_back("  " + h16 + " = bitcast half " + val_s + " to i16");
            out.push_back("  " + ival + " = zext i16 " + h16 + " to i32");
          } else if (val_ty == "i16") {
            ival = "%d3dmtl_ms_bc" + u;
            out.push_back("  " + ival + " = zext i16 " + val_s + " to i32");
          }

          out.push_back("  %d3dmtl_ms_vm" + u + " = mul i32 " + vtx_s + ", " + std::to_string(total_vecs * 4));
          out.push_back("  %d3dmtl_ms_ra" + u + " = add i32 " + row_s + ", " + std::to_string(se.base_vec));
          out.push_back("  %d3dmtl_ms_rm" + u + " = shl i32 %d3dmtl_ms_ra" + u + ", 2");
          out.push_back("  %d3dmtl_ms_idxa" + u + " = add i32 %d3dmtl_ms_vm" + u + ", %d3dmtl_ms_rm" + u);
          out.push_back("  %d3dmtl_ms_idx" + u + " = add i32 %d3dmtl_ms_idxa" + u + ", " + std::to_string(col));
          out.push_back("  %d3dmtl_ms_ptr" + u + " = getelementptr inbounds [" + std::to_string(total_scalars) +
                        " x i32], [" + std::to_string(total_scalars) + " x i32] addrspace(3)* @d3dmtl_ms_vbuf, i32 0, i32 %d3dmtl_ms_idx" + u);
          out.push_back("  store i32 " + ival + ", i32 addrspace(3)* %d3dmtl_ms_ptr" + u + ", align 4");
          rewritten++;
          continue;
        }
      }
      if (trim_copy(l) == "ret void") {
        std::string f = std::to_string(uid++);
        if (num_threads > 1) {
          out.push_back("  call void @dx.op.barrier(i32 80, i32 9)");
          need_barrier = true;
        }
        std::string start_v = "0";
        if (num_threads > 1) {
          start_v = "%d3dmtl_ms_ftid" + f;
          out.push_back("  " + start_v + " = call i32 @dx.op.flattenedThreadIdInGroup.i32(i32 96)");
        }
        out.push_back("  %d3dmtl_ms_n" + f + " = load i32, i32 addrspace(3)* @d3dmtl_ms_vcnt, align 4");
        out.push_back("  %d3dmtl_ms_go" + f + " = icmp ult i32 " + start_v + ", %d3dmtl_ms_n" + f);
        out.push_back("  br i1 %d3dmtl_ms_go" + f + ", label %d3dmtl_ms_loop" + f + ", label %d3dmtl_ms_done" + f);
        out.push_back("d3dmtl_ms_loop" + f + ":");
        out.push_back("  %d3dmtl_ms_v" + f + " = phi i32 [ " + start_v + ", %" +
                      ([&]() -> std::string {
                        for (int k = (int)out.size() - 2; k >= 0; k--) {
                          std::smatch lm;
                          if (out[k].rfind("define void @", 0) == 0) return "0";
                          if (out[k].rfind("; <label>:", 0) == 0 && std::regex_match(out[k], lm, label_re)) return lm[1].str();
                          if (!out[k].empty() && out[k][0] != ' ' && out[k][0] != ';' && out[k][0] != '!' &&
                              std::regex_match(out[k], lm, named_label_re))
                            return lm[1].str();
                        }
                        return "0";
                      })() +
                      " ], [ %d3dmtl_ms_vnext" + f + ", %d3dmtl_ms_loop" + f + " ]");
        out.push_back("  %d3dmtl_ms_vbase" + f + " = mul i32 %d3dmtl_ms_v" + f + ", " + std::to_string(total_vecs * 4));
        for (const auto &[sid, se] : sig_elems) {
          used_svo_suffixes.insert(se.suffix);
          for (int r = 0; r < se.rows; r++) {
            for (int c = 0; c < se.cols; c++) {
              std::string tag = f + "_" + std::to_string(sid) + "_" + std::to_string(r) + "_" + std::to_string(c);
              int off = (se.base_vec + r) * 4 + c;
              out.push_back("  %d3dmtl_ms_fo" + tag + " = add i32 %d3dmtl_ms_vbase" + f + ", " + std::to_string(off));
              out.push_back("  %d3dmtl_ms_fp" + tag + " = getelementptr inbounds [" + std::to_string(total_scalars) +
                            " x i32], [" + std::to_string(total_scalars) +
                            " x i32] addrspace(3)* @d3dmtl_ms_vbuf, i32 0, i32 %d3dmtl_ms_fo" + tag);
              out.push_back("  %d3dmtl_ms_fv" + tag + " = load i32, i32 addrspace(3)* %d3dmtl_ms_fp" + tag + ", align 4");
              std::string out_val = "%d3dmtl_ms_fv" + tag;
              if (se.llvm_ty == "float") {
                out_val = "%d3dmtl_ms_ff" + tag;
                out.push_back("  " + out_val + " = bitcast i32 %d3dmtl_ms_fv" + tag + " to float");
              } else if (se.llvm_ty == "half") {
                std::string t16 = "%d3dmtl_ms_ft" + tag;
                out_val = "%d3dmtl_ms_ff" + tag;
                out.push_back("  " + t16 + " = trunc i32 %d3dmtl_ms_fv" + tag + " to i16");
                out.push_back("  " + out_val + " = bitcast i16 " + t16 + " to half");
              } else if (se.llvm_ty == "i16") {
                out_val = "%d3dmtl_ms_ff" + tag;
                out.push_back("  " + out_val + " = trunc i32 %d3dmtl_ms_fv" + tag + " to i16");
              }
              out.push_back("  call void @dx.op.storeVertexOutput." + se.suffix + "(i32 171, i32 " + std::to_string(sid) +
                            ", i32 " + std::to_string(r) + ", i8 " + std::to_string(c) + ", " + se.llvm_ty + " " + out_val +
                            ", i32 %d3dmtl_ms_v" + f + ")");
            }
          }
        }
        out.push_back("  %d3dmtl_ms_vnext" + f + " = add i32 %d3dmtl_ms_v" + f + ", " + std::to_string(num_threads));
        out.push_back("  %d3dmtl_ms_more" + f + " = icmp ult i32 %d3dmtl_ms_vnext" + f + ", %d3dmtl_ms_n" + f);
        out.push_back("  br i1 %d3dmtl_ms_more" + f + ", label %d3dmtl_ms_loop" + f + ", label %d3dmtl_ms_done" + f);
        out.push_back("d3dmtl_ms_done" + f + ":");
        out.push_back("  ret void");
        rewritten++;
        continue;
      }
    }
    out.push_back(l);
  }

  if (!rewritten) return 0;

  std::string joined;
  joined.reserve(ir.size() + 4096);
  for (const auto &l : out) {
    if (trim_copy(l).rfind("!dx.viewIdState = ", 0) == 0) continue;
    joined += l;
    joined += '\n';
  }
  bool need_nw = false, need_rn = false;
  if (need_barrier) {
    decls.push_back("declare void @dx.op.barrier(i32, i32) " + attr_nw);
    need_nw = true;
  }
  if (need_flat_tid) {
    decls.push_back("declare i32 @dx.op.flattenedThreadIdInGroup.i32(i32) " + attr_rn);
    need_rn = true;
  }
  for (const auto &suf : used_svo_suffixes) {
    std::string ty = suf == "f32" ? "float" : suf == "f16" ? "half" : suf;
    decls.push_back("declare void @dx.op.storeVertexOutput." + suf + "(i32, i32, i32, i8, " + ty + ", i32) " + attr_nw);
    need_nw = true;
  }
  if (need_nw) attrs.push_back("attributes " + attr_nw + " = { nounwind }");
  if (need_rn) attrs.push_back("attributes " + attr_rn + " = { nounwind readnone }");

  insert_decls_and_attrs(joined, decls, attrs, globals);
  ir.swap(joined);
  return rewritten;
}

int rewrite_scalar_intrinsics_and_wave64(std::string &ir) {
  const bool has_special = ir.find("@dx.op.isSpecialFloat.") != std::string::npos;
  const bool has_two_outs = ir.find("@dx.op.binaryWithTwoOuts.i32") != std::string::npos ||
                            ir.find("@dx.op.binaryWithCarryOrBorrow.i32") != std::string::npos;
  const bool has_bitcast = ir.find("@dx.op.bitcast") != std::string::npos;
  const bool has_wave64 = ir.find(".i64(i32 11") != std::string::npos || ir.find(".i64(i32 12") != std::string::npos ||
                          ir.find(".i64(i32 13") != std::string::npos || ir.find(".i64(i32 165") != std::string::npos;
  if (!has_special && !has_two_outs && !has_bitcast && !has_wave64) return 0;

  auto lines = split_ir_lines(ir);
  std::vector<std::string> out;
  out.reserve(lines.size() + 256);

  static const std::regex is_norm_f32_re(
      R"(^\s*(%[\w.$]+)\s*=\s*call i1 @dx\.op\.isSpecialFloat\.f32\(i32 11,\s*float\s+([^)]+)\))");
  static const std::regex is_norm_f16_re(
      R"(^\s*(%[\w.$]+)\s*=\s*call i1 @dx\.op\.isSpecialFloat\.f16\(i32 11,\s*half\s+([^)]+)\))");
  static const std::regex two_outs_re(
      R"(^\s*(%[\w.$]+)\s*=\s*call (%[\w.$]+) @dx\.op\.binaryWithTwoOuts\.i32\(i32 (41|42|43),\s*i32\s+([^,]+),\s*i32\s+([^)]+)\))");
  static const std::regex carry_re(
      R"(^\s*(%[\w.$]+)\s*=\s*call (%[\w.$]+) @dx\.op\.binaryWithCarryOrBorrow\.i32\(i32 (44|45),\s*i32\s+([^,]+),\s*i32\s+([^)]+)\))");
  static const std::regex bc_i32_f32_re(
      R"(^\s*(%[\w.$]+)\s*=\s*call float @dx\.op\.bitcastI32toF32\(i32 126,\s*i32\s+([^)]+)\))");
  static const std::regex bc_f32_i32_re(
      R"(^\s*(%[\w.$]+)\s*=\s*call i32 @dx\.op\.bitcastF32toI32\(i32 127,\s*float\s+([^)]+)\))");
  static const std::regex bc_i16_f16_re(
      R"(^\s*(%[\w.$]+)\s*=\s*call half @dx\.op\.bitcastI16toF16\(i32 124,\s*i16\s+([^)]+)\))");
  static const std::regex bc_f16_i16_re(
      R"(^\s*(%[\w.$]+)\s*=\s*call i16 @dx\.op\.bitcastF16toI16\(i32 125,\s*half\s+([^)]+)\))");

  static const std::regex wave_read_first64_re(
      R"(^\s*(%[\w.$]+)\s*=\s*call i64 @dx\.op\.waveReadLaneFirst\.i64\(i32 118,\s*i64\s+([^)]+)\))");
  static const std::regex wave_read_at64_re(
      R"(^\s*(%[\w.$]+)\s*=\s*call i64 @dx\.op\.waveReadLaneAt\.i64\(i32 117,\s*i64\s+([^,]+),\s*i32\s+([^)]+)\))");
  static const std::regex wave_all_eq64_re(
      R"(^\s*(%[\w.$]+)\s*=\s*call i1 @dx\.op\.waveAllEqual\.i64\(i32 115,\s*i64\s+([^)]+)\))");
  static const std::regex wave_bit64_re(
      R"(^\s*(%[\w.$]+)\s*=\s*call i64 @dx\.op\.waveActiveBit\.i64\(i32 120,\s*i64\s+([^,]+),\s*i8\s+(\d+)\))");
  static const std::regex wave_active64_re(
      R"(^\s*(%[\w.$]+)\s*=\s*call i64 @dx\.op\.waveActiveOp\.i64\(i32 119,\s*i64\s+([^,]+),\s*i8\s+(\d+),\s*i8\s+(\d+)\))");
  static const std::regex wave_prefix64_re(
      R"(^\s*(%[\w.$]+)\s*=\s*call i64 @dx\.op\.wavePrefixOp\.i64\(i32 121,\s*i64\s+([^,]+),\s*i8\s+(\d+),\s*i8\s+(\d+)\))");
  static const std::regex wave_match64_re(
      R"(^\s*(%[\w.$]+)\s*=\s*call (%[\w.$]+) @dx\.op\.waveMatch\.i64\(i32 165,\s*i64\s+([^)]+)\))");
  static const std::regex quad_at64_re(
      R"(^\s*(%[\w.$]+)\s*=\s*call i64 @dx\.op\.quadReadLaneAt\.i64\(i32 122,\s*i64\s+([^,]+),\s*i32\s+([^)]+)\))");
  static const std::regex quad_op64_re(
      R"(^\s*(%[\w.$]+)\s*=\s*call i64 @dx\.op\.quadOp\.i64\(i32 123,\s*i64\s+([^,]+),\s*i8\s+(\d+)\))");

  static const std::regex label_re(R"(^; <label>:(\d+).*)");
  static const std::regex named_label_re(R"(^([A-Za-z0-9_.$]+):(?:\s*;.*)?$)");

  int uid = 0;
  int n_rewrites = 0;
  std::string cur_orig_bb = "0";
  std::string cur_live_bb = "0";
  std::map<std::string, std::string> last_block;
  bool in_fn = false;

  bool need_read_first32 = false, need_read_at32 = false, need_all_eq32 = false, need_all_true = false;
  bool need_bit32 = false, need_ballot = false, need_lane_idx = false, need_quad_at32 = false, need_quad_op32 = false;
  bool need_four_i32_type = false;

  auto split64 = [&](const std::string &val, const std::string &u, std::string &lo, std::string &hi) {
    lo = "%d3dmtl_lo_" + u;
    hi = "%d3dmtl_hi_" + u;
    out.push_back("  " + lo + " = trunc i64 " + val + " to i32");
    out.push_back("  %d3dmtl_s64_" + u + " = lshr i64 " + val + ", 32");
    out.push_back("  " + hi + " = trunc i64 %d3dmtl_s64_" + u + " to i32");
  };
  auto join64 = [&](const std::string &dst, const std::string &lo, const std::string &hi, const std::string &u) {
    out.push_back("  %d3dmtl_zlo_" + u + " = zext i32 " + lo + " to i64");
    out.push_back("  %d3dmtl_zhi_" + u + " = zext i32 " + hi + " to i64");
    out.push_back("  %d3dmtl_shi_" + u + " = shl nuw i64 %d3dmtl_zhi_" + u + ", 32");
    out.push_back("  " + dst + " = or i64 %d3dmtl_shi_" + u + ", %d3dmtl_zlo_" + u);
  };

  for (const auto &l : lines) {
    if (l.rfind("declare ", 0) == 0) {
      if (l.find("@dx.op.binaryWithTwoOuts.i32(") != std::string::npos ||
          l.find("@dx.op.binaryWithCarryOrBorrow.i32(") != std::string::npos ||
          l.find("@dx.op.bitcastI32toF32(") != std::string::npos ||
          l.find("@dx.op.bitcastF32toI32(") != std::string::npos ||
          l.find("@dx.op.bitcastI16toF16(") != std::string::npos ||
          l.find("@dx.op.bitcastF16toI16(") != std::string::npos ||
          l.find("@dx.op.waveReadLaneFirst.i64(") != std::string::npos ||
          l.find("@dx.op.waveReadLaneAt.i64(") != std::string::npos ||
          l.find("@dx.op.waveAllEqual.i64(") != std::string::npos ||
          l.find("@dx.op.waveActiveBit.i64(") != std::string::npos ||
          l.find("@dx.op.waveActiveOp.i64(") != std::string::npos ||
          l.find("@dx.op.wavePrefixOp.i64(") != std::string::npos ||
          l.find("@dx.op.waveMatch.i64(") != std::string::npos ||
          l.find("@dx.op.quadReadLaneAt.i64(") != std::string::npos ||
          l.find("@dx.op.quadOp.i64(") != std::string::npos) {
        continue;
      }
    }

    if (l.rfind("define ", 0) == 0) {
      in_fn = true;
      cur_orig_bb = "0";
      cur_live_bb = "0";
      out.push_back(l);
      continue;
    }
    if (in_fn && l == "}") {
      in_fn = false;
      out.push_back(l);
      continue;
    }
    if (in_fn) {
      std::smatch lm;
      if (l.rfind("; <label>:", 0) == 0 && std::regex_match(l, lm, label_re)) {
        cur_orig_bb = lm[1].str();
        cur_live_bb = cur_orig_bb;
      } else if (!l.empty() && l[0] != ' ' && l[0] != ';' && l[0] != '!' && std::regex_match(l, lm, named_label_re)) {
        cur_orig_bb = lm[1].str();
        cur_live_bb = cur_orig_bb;
      }

      std::smatch m;
      if (has_special && std::regex_search(l, m, is_norm_f32_re)) {
        std::string dst = m[1].str(), x = trim_copy(m[2].str()), u = std::to_string(uid++);
        out.push_back("  %d3dmtl_in_b" + u + " = bitcast float " + x + " to i32");
        out.push_back("  %d3dmtl_in_e" + u + " = and i32 %d3dmtl_in_b" + u + ", 2139095040");
        out.push_back("  %d3dmtl_in_nz" + u + " = icmp ne i32 %d3dmtl_in_e" + u + ", 0");
        out.push_back("  %d3dmtl_in_ni" + u + " = icmp ne i32 %d3dmtl_in_e" + u + ", 2139095040");
        out.push_back("  " + dst + " = and i1 %d3dmtl_in_nz" + u + ", %d3dmtl_in_ni" + u);
        n_rewrites++;
        continue;
      }
      if (has_special && std::regex_search(l, m, is_norm_f16_re)) {
        std::string dst = m[1].str(), x = trim_copy(m[2].str()), u = std::to_string(uid++);
        out.push_back("  %d3dmtl_in_b" + u + " = bitcast half " + x + " to i16");
        out.push_back("  %d3dmtl_in_e" + u + " = and i16 %d3dmtl_in_b" + u + ", 31744");
        out.push_back("  %d3dmtl_in_nz" + u + " = icmp ne i16 %d3dmtl_in_e" + u + ", 0");
        out.push_back("  %d3dmtl_in_ni" + u + " = icmp ne i16 %d3dmtl_in_e" + u + ", 31744");
        out.push_back("  " + dst + " = and i1 %d3dmtl_in_nz" + u + ", %d3dmtl_in_ni" + u);
        n_rewrites++;
        continue;
      }
      if (has_bitcast && std::regex_search(l, m, bc_i32_f32_re)) {
        out.push_back("  " + m[1].str() + " = bitcast i32 " + trim_copy(m[2].str()) + " to float");
        n_rewrites++;
        continue;
      }
      if (has_bitcast && std::regex_search(l, m, bc_f32_i32_re)) {
        out.push_back("  " + m[1].str() + " = bitcast float " + trim_copy(m[2].str()) + " to i32");
        n_rewrites++;
        continue;
      }
      if (has_bitcast && std::regex_search(l, m, bc_i16_f16_re)) {
        out.push_back("  " + m[1].str() + " = bitcast i16 " + trim_copy(m[2].str()) + " to half");
        n_rewrites++;
        continue;
      }
      if (has_bitcast && std::regex_search(l, m, bc_f16_i16_re)) {
        out.push_back("  " + m[1].str() + " = bitcast half " + trim_copy(m[2].str()) + " to i16");
        n_rewrites++;
        continue;
      }
      if (has_two_outs && std::regex_search(l, m, two_outs_re)) {
        std::string dst = m[1].str(), rty = m[2].str();
        int op = std::stoi(m[3].str());
        std::string a = trim_copy(m[4].str()), b = trim_copy(m[5].str()), u = std::to_string(uid++);
        std::string r0, r1;
        if (op == 41 || op == 42) {
          std::string ext = (op == 41) ? "sext" : "zext";
          out.push_back("  %d3dmtl_a64_" + u + " = " + ext + " i32 " + a + " to i64");
          out.push_back("  %d3dmtl_b64_" + u + " = " + ext + " i32 " + b + " to i64");
          out.push_back("  %d3dmtl_p64_" + u + " = mul i64 %d3dmtl_a64_" + u + ", %d3dmtl_b64_" + u);
          out.push_back("  %d3dmtl_ph_" + u + " = lshr i64 %d3dmtl_p64_" + u + ", 32");
          r0 = "%d3dmtl_hi_" + u;
          r1 = "%d3dmtl_lo_" + u;
          out.push_back("  " + r0 + " = trunc i64 %d3dmtl_ph_" + u + " to i32");
          out.push_back("  " + r1 + " = trunc i64 %d3dmtl_p64_" + u + " to i32");
        } else {
          out.push_back("  %d3dmtl_z_" + u + " = icmp eq i32 " + b + ", 0");
          out.push_back("  %d3dmtl_sd_" + u + " = select i1 %d3dmtl_z_" + u + ", i32 1, i32 " + b);
          out.push_back("  %d3dmtl_q0_" + u + " = udiv i32 " + a + ", %d3dmtl_sd_" + u);
          out.push_back("  %d3dmtl_r0_" + u + " = urem i32 " + a + ", %d3dmtl_sd_" + u);
          r0 = "%d3dmtl_q_" + u;
          r1 = "%d3dmtl_r_" + u;
          out.push_back("  " + r0 + " = select i1 %d3dmtl_z_" + u + ", i32 -1, i32 %d3dmtl_q0_" + u);
          out.push_back("  " + r1 + " = select i1 %d3dmtl_z_" + u + ", i32 -1, i32 %d3dmtl_r0_" + u);
        }
        out.push_back("  %d3dmtl_ins0_" + u + " = insertvalue " + rty + " undef, i32 " + r0 + ", 0");
        out.push_back("  " + dst + " = insertvalue " + rty + " %d3dmtl_ins0_" + u + ", i32 " + r1 + ", 1");
        n_rewrites++;
        continue;
      }
      if (has_two_outs && std::regex_search(l, m, carry_re)) {
        std::string dst = m[1].str(), rty = m[2].str();
        int op = std::stoi(m[3].str());
        std::string a = trim_copy(m[4].str()), b = trim_copy(m[5].str()), u = std::to_string(uid++);
        std::string r0 = "%d3dmtl_cb0_" + u, r1 = "%d3dmtl_cb1_" + u;
        if (op == 44) {
          out.push_back("  " + r0 + " = add i32 " + a + ", " + b);
          out.push_back("  " + r1 + " = icmp ult i32 " + r0 + ", " + a);
        } else {
          out.push_back("  " + r0 + " = sub i32 " + a + ", " + b);
          out.push_back("  " + r1 + " = icmp ult i32 " + a + ", " + b);
        }
        out.push_back("  %d3dmtl_ins0_" + u + " = insertvalue " + rty + " undef, i32 " + r0 + ", 0");
        out.push_back("  " + dst + " = insertvalue " + rty + " %d3dmtl_ins0_" + u + ", i1 " + r1 + ", 1");
        n_rewrites++;
        continue;
      }

      if (has_wave64 && std::regex_search(l, m, wave_read_first64_re)) {
        std::string dst = m[1].str(), val = trim_copy(m[2].str()), u = std::to_string(uid++);
        std::string lo, hi;
        split64(val, u, lo, hi);
        out.push_back("  %d3dmtl_rfl_" + u + " = call i32 @dx.op.waveReadLaneFirst.i32(i32 118, i32 " + lo + ")");
        out.push_back("  %d3dmtl_rfh_" + u + " = call i32 @dx.op.waveReadLaneFirst.i32(i32 118, i32 " + hi + ")");
        join64(dst, "%d3dmtl_rfl_" + u, "%d3dmtl_rfh_" + u, u);
        need_read_first32 = true;
        n_rewrites++;
        continue;
      }
      if (has_wave64 && std::regex_search(l, m, wave_read_at64_re)) {
        std::string dst = m[1].str(), val = trim_copy(m[2].str()), lane = trim_copy(m[3].str()), u = std::to_string(uid++);
        std::string lo, hi;
        split64(val, u, lo, hi);
        out.push_back("  %d3dmtl_ral_" + u + " = call i32 @dx.op.waveReadLaneAt.i32(i32 117, i32 " + lo + ", i32 " + lane + ")");
        out.push_back("  %d3dmtl_rah_" + u + " = call i32 @dx.op.waveReadLaneAt.i32(i32 117, i32 " + hi + ", i32 " + lane + ")");
        join64(dst, "%d3dmtl_ral_" + u, "%d3dmtl_rah_" + u, u);
        need_read_at32 = true;
        n_rewrites++;
        continue;
      }
      if (has_wave64 && std::regex_search(l, m, quad_at64_re)) {
        std::string dst = m[1].str(), val = trim_copy(m[2].str()), lane = trim_copy(m[3].str()), u = std::to_string(uid++);
        std::string lo, hi;
        split64(val, u, lo, hi);
        out.push_back("  %d3dmtl_qal_" + u + " = call i32 @dx.op.quadReadLaneAt.i32(i32 122, i32 " + lo + ", i32 " + lane + ")");
        out.push_back("  %d3dmtl_qah_" + u + " = call i32 @dx.op.quadReadLaneAt.i32(i32 122, i32 " + hi + ", i32 " + lane + ")");
        join64(dst, "%d3dmtl_qal_" + u, "%d3dmtl_qah_" + u, u);
        need_quad_at32 = true;
        n_rewrites++;
        continue;
      }
      if (has_wave64 && std::regex_search(l, m, quad_op64_re)) {
        std::string dst = m[1].str(), val = trim_copy(m[2].str()), kind = m[3].str(), u = std::to_string(uid++);
        std::string lo, hi;
        split64(val, u, lo, hi);
        out.push_back("  %d3dmtl_qol_" + u + " = call i32 @dx.op.quadOp.i32(i32 123, i32 " + lo + ", i8 " + kind + ")");
        out.push_back("  %d3dmtl_qoh_" + u + " = call i32 @dx.op.quadOp.i32(i32 123, i32 " + hi + ", i8 " + kind + ")");
        join64(dst, "%d3dmtl_qol_" + u, "%d3dmtl_qoh_" + u, u);
        need_quad_op32 = true;
        n_rewrites++;
        continue;
      }
      if (has_wave64 && std::regex_search(l, m, wave_all_eq64_re)) {
        std::string dst = m[1].str(), val = trim_copy(m[2].str()), u = std::to_string(uid++);
        std::string lo, hi;
        split64(val, u, lo, hi);
        out.push_back("  %d3dmtl_eql_" + u + " = call i1 @dx.op.waveAllEqual.i32(i32 115, i32 " + lo + ")");
        out.push_back("  %d3dmtl_eqh_" + u + " = call i1 @dx.op.waveAllEqual.i32(i32 115, i32 " + hi + ")");
        out.push_back("  %d3dmtl_eqb_" + u + " = and i1 %d3dmtl_eql_" + u + ", %d3dmtl_eqh_" + u);
        out.push_back("  " + dst + " = call i1 @dx.op.waveAllTrue(i32 114, i1 %d3dmtl_eqb_" + u + ")");
        need_all_eq32 = true;
        need_all_true = true;
        n_rewrites++;
        continue;
      }
      if (has_wave64 && std::regex_search(l, m, wave_bit64_re)) {
        std::string dst = m[1].str(), val = trim_copy(m[2].str()), bop = m[3].str(), u = std::to_string(uid++);
        std::string lo, hi;
        split64(val, u, lo, hi);
        out.push_back("  %d3dmtl_wbl_" + u + " = call i32 @dx.op.waveActiveBit.i32(i32 120, i32 " + lo + ", i8 " + bop + ")");
        out.push_back("  %d3dmtl_wbh_" + u + " = call i32 @dx.op.waveActiveBit.i32(i32 120, i32 " + hi + ", i8 " + bop + ")");
        join64(dst, "%d3dmtl_wbl_" + u, "%d3dmtl_wbh_" + u, u);
        need_bit32 = true;
        n_rewrites++;
        continue;
      }
      if (has_wave64 && (std::regex_search(l, m, wave_active64_re) || std::regex_search(l, m, wave_prefix64_re))) {
        const bool is_prefix = l.find("@dx.op.wavePrefixOp.i64") != std::string::npos;
        std::string dst = m[1].str(), val = trim_copy(m[2].str());
        int op_kind = std::stoi(m[3].str());
        int sign_kind = std::stoi(m[4].str());
        std::string u = std::to_string(uid++);

        std::string lo, hi;
        split64(val, u, lo, hi);
        out.push_back("  %d3dmtl_bal_" + u + " = call %dx.types.fouri32 @dx.op.waveActiveBallot(i32 116, i1 true)");
        out.push_back("  %d3dmtl_mask0_" + u + " = extractvalue %dx.types.fouri32 %d3dmtl_bal_" + u + ", 0");
        std::string mask_var = "%d3dmtl_mask0_" + u;
        if (is_prefix) {
          out.push_back("  %d3dmtl_my_" + u + " = call i32 @dx.op.waveGetLaneIndex(i32 111)");
          out.push_back("  %d3dmtl_pbit_" + u + " = shl i32 1, %d3dmtl_my_" + u);
          out.push_back("  %d3dmtl_pm_" + u + " = sub i32 %d3dmtl_pbit_" + u + ", 1");
          out.push_back("  %d3dmtl_pmask_" + u + " = and i32 %d3dmtl_mask0_" + u + ", %d3dmtl_pm_" + u);
          mask_var = "%d3dmtl_pmask_" + u;
          need_lane_idx = true;
        }
        std::string init_val = "0";
        if (op_kind == 3) init_val = "1";
        else if (op_kind == 1) init_val = (sign_kind == 0) ? "9223372036854775807" : "-1";
        else if (op_kind == 2) init_val = (sign_kind == 0) ? "-9223372036854775808" : "0";

        std::string loop_bb = "d3dmtl_wl_" + u;
        std::string body_bb = "d3dmtl_wb_" + u;
        std::string next_bb = "d3dmtl_wn_" + u;
        std::string done_bb = "d3dmtl_wd_" + u;
        out.push_back("  br label %" + loop_bb);
        out.push_back(loop_bb + ":");
        out.push_back("  %d3dmtl_wi_" + u + " = phi i32 [ 0, %" + cur_live_bb + " ], [ %d3dmtl_win_" + u + ", %" + next_bb + " ]");
        out.push_back("  %d3dmtl_wa_" + u + " = phi i64 [ " + init_val + ", %" + cur_live_bb + " ], [ %d3dmtl_wan_" + u + ", %" + next_bb + " ]");
        out.push_back("  %d3dmtl_wrl_" + u + " = call i32 @dx.op.waveReadLaneAt.i32(i32 117, i32 " + lo + ", i32 %d3dmtl_wi_" + u + ")");
        out.push_back("  %d3dmtl_wrh_" + u + " = call i32 @dx.op.waveReadLaneAt.i32(i32 117, i32 " + hi + ", i32 %d3dmtl_wi_" + u + ")");
        out.push_back("  %d3dmtl_lbit_" + u + " = shl i32 1, %d3dmtl_wi_" + u);
        out.push_back("  %d3dmtl_land_" + u + " = and i32 " + mask_var + ", %d3dmtl_lbit_" + u);
        out.push_back("  %d3dmtl_lact_" + u + " = icmp ne i32 %d3dmtl_land_" + u + ", 0");
        out.push_back("  br i1 %d3dmtl_lact_" + u + ", label %" + body_bb + ", label %" + next_bb);
        out.push_back(body_bb + ":");
        std::string elem64 = "%d3dmtl_we64_" + u;
        join64(elem64, "%d3dmtl_wrl_" + u, "%d3dmtl_wrh_" + u, u + "_e");
        std::string comb = "%d3dmtl_wc_" + u;
        if (op_kind == 0) {
          out.push_back("  " + comb + " = add i64 %d3dmtl_wa_" + u + ", " + elem64);
        } else if (op_kind == 3) {
          out.push_back("  " + comb + " = mul i64 %d3dmtl_wa_" + u + ", " + elem64);
        } else if (op_kind == 1) {
          std::string cmp = (sign_kind == 0) ? "slt" : "ult";
          out.push_back("  %d3dmtl_wcmp_" + u + " = icmp " + cmp + " i64 " + elem64 + ", %d3dmtl_wa_" + u);
          out.push_back("  " + comb + " = select i1 %d3dmtl_wcmp_" + u + ", i64 " + elem64 + ", i64 %d3dmtl_wa_" + u);
        } else {
          std::string cmp = (sign_kind == 0) ? "sgt" : "ugt";
          out.push_back("  %d3dmtl_wcmp_" + u + " = icmp " + cmp + " i64 " + elem64 + ", %d3dmtl_wa_" + u);
          out.push_back("  " + comb + " = select i1 %d3dmtl_wcmp_" + u + ", i64 " + elem64 + ", i64 %d3dmtl_wa_" + u);
        }
        out.push_back("  br label %" + next_bb);
        out.push_back(next_bb + ":");
        out.push_back("  %d3dmtl_wan_" + u + " = phi i64 [ %d3dmtl_wa_" + u + ", %" + loop_bb + " ], [ " + comb + ", %" + body_bb + " ]");
        out.push_back("  %d3dmtl_win_" + u + " = add nuw nsw i32 %d3dmtl_wi_" + u + ", 1");
        out.push_back("  %d3dmtl_wmore_" + u + " = icmp ult i32 %d3dmtl_win_" + u + ", 32");
        out.push_back("  br i1 %d3dmtl_wmore_" + u + ", label %" + loop_bb + ", label %" + done_bb);
        out.push_back(done_bb + ":");
        out.push_back("  " + dst + " = add i64 %d3dmtl_wan_" + u + ", 0");

        cur_live_bb = done_bb;
        last_block[cur_orig_bb] = done_bb;
        need_ballot = true;
        need_read_at32 = true;
        need_four_i32_type = true;
        n_rewrites++;
        continue;
      }
      if (has_wave64 && std::regex_search(l, m, wave_match64_re)) {
        std::string dst = m[1].str(), rty = m[2].str(), val = trim_copy(m[3].str()), u = std::to_string(uid++);
        std::string lo, hi;
        split64(val, u, lo, hi);
        out.push_back("  %d3dmtl_mbal_" + u + " = call %dx.types.fouri32 @dx.op.waveActiveBallot(i32 116, i1 true)");
        out.push_back("  %d3dmtl_mmask_" + u + " = extractvalue %dx.types.fouri32 %d3dmtl_mbal_" + u + ", 0");
        std::string loop_bb = "d3dmtl_ml_" + u;
        std::string done_bb = "d3dmtl_md_" + u;
        out.push_back("  br label %" + loop_bb);
        out.push_back(loop_bb + ":");
        out.push_back("  %d3dmtl_mi_" + u + " = phi i32 [ 0, %" + cur_live_bb + " ], [ %d3dmtl_min_" + u + ", %" + loop_bb + " ]");
        out.push_back("  %d3dmtl_ma_" + u + " = phi i32 [ 0, %" + cur_live_bb + " ], [ %d3dmtl_man_" + u + ", %" + loop_bb + " ]");
        out.push_back("  %d3dmtl_mrl_" + u + " = call i32 @dx.op.waveReadLaneAt.i32(i32 117, i32 " + lo + ", i32 %d3dmtl_mi_" + u + ")");
        out.push_back("  %d3dmtl_mrh_" + u + " = call i32 @dx.op.waveReadLaneAt.i32(i32 117, i32 " + hi + ", i32 %d3dmtl_mi_" + u + ")");
        out.push_back("  %d3dmtl_meql_" + u + " = icmp eq i32 %d3dmtl_mrl_" + u + ", " + lo);
        out.push_back("  %d3dmtl_meqh_" + u + " = icmp eq i32 %d3dmtl_mrh_" + u + ", " + hi);
        out.push_back("  %d3dmtl_meq_" + u + " = and i1 %d3dmtl_meql_" + u + ", %d3dmtl_meqh_" + u);
        out.push_back("  %d3dmtl_mbit_" + u + " = shl i32 1, %d3dmtl_mi_" + u);
        out.push_back("  %d3dmtl_mact_" + u + " = and i32 %d3dmtl_mmask_" + u + ", %d3dmtl_mbit_" + u);
        out.push_back("  %d3dmtl_madd_" + u + " = select i1 %d3dmtl_meq_" + u + ", i32 %d3dmtl_mact_" + u + ", i32 0");
        out.push_back("  %d3dmtl_man_" + u + " = or i32 %d3dmtl_ma_" + u + ", %d3dmtl_madd_" + u);
        out.push_back("  %d3dmtl_min_" + u + " = add nuw nsw i32 %d3dmtl_mi_" + u + ", 1");
        out.push_back("  %d3dmtl_mmore_" + u + " = icmp ult i32 %d3dmtl_min_" + u + ", 32");
        out.push_back("  br i1 %d3dmtl_mmore_" + u + ", label %" + loop_bb + ", label %" + done_bb);
        out.push_back(done_bb + ":");
        out.push_back("  %d3dmtl_mr0_" + u + " = insertvalue " + rty + " undef, i32 %d3dmtl_man_" + u + ", 0");
        out.push_back("  %d3dmtl_mr1_" + u + " = insertvalue " + rty + " %d3dmtl_mr0_" + u + ", i32 0, 1");
        out.push_back("  %d3dmtl_mr2_" + u + " = insertvalue " + rty + " %d3dmtl_mr1_" + u + ", i32 0, 2");
        out.push_back("  " + dst + " = insertvalue " + rty + " %d3dmtl_mr2_" + u + ", i32 0, 3");

        cur_live_bb = done_bb;
        last_block[cur_orig_bb] = done_bb;
        need_ballot = true;
        need_read_at32 = true;
        need_four_i32_type = true;
        n_rewrites++;
        continue;
      }
    }
    out.push_back(l);
  }

  if (!n_rewrites) return 0;

  if (!last_block.empty()) {
    for (auto &l : out) {
      if (l.find(" = phi ") == std::string::npos) continue;
      for (const auto &[orig, last] : last_block) {
        std::string f1 = ", %" + orig + " ]", t1 = ", %" + last + " ]";
        for (size_t at = 0; (at = l.find(f1, at)) != std::string::npos; at += t1.size()) l.replace(at, f1.size(), t1);
        std::string f2 = ", %" + orig + "]", t2 = ", %" + last + "]";
        for (size_t at = 0; (at = l.find(f2, at)) != std::string::npos; at += t2.size()) l.replace(at, f2.size(), t2);
      }
    }
  }

  std::string joined;
  joined.reserve(ir.size() + 4096);
  for (const auto &l : out) {
    joined += l;
    joined += '\n';
  }

  std::vector<std::string> globals;
  if (need_four_i32_type && joined.find("%dx.types.fouri32 = type ") == std::string::npos)
    globals.push_back("%dx.types.fouri32 = type { i32, i32, i32, i32 }");

  int attr_base = max_attr_group(joined);
  std::string attr_nw = "#" + std::to_string(attr_base + 1);
  std::string attr_rn = "#" + std::to_string(attr_base + 2);
  bool used_nw = false, used_rn = false;
  std::vector<std::string> decls, attrs;
  if (need_read_first32) { decls.push_back("declare i32 @dx.op.waveReadLaneFirst.i32(i32, i32) " + attr_nw); used_nw = true; }
  if (need_read_at32) { decls.push_back("declare i32 @dx.op.waveReadLaneAt.i32(i32, i32, i32) " + attr_nw); used_nw = true; }
  if (need_all_eq32) { decls.push_back("declare i1 @dx.op.waveAllEqual.i32(i32, i32) " + attr_nw); used_nw = true; }
  if (need_all_true) { decls.push_back("declare i1 @dx.op.waveAllTrue(i32, i1) " + attr_nw); used_nw = true; }
  if (need_bit32) { decls.push_back("declare i32 @dx.op.waveActiveBit.i32(i32, i32, i8) " + attr_nw); used_nw = true; }
  if (need_ballot) { decls.push_back("declare %dx.types.fouri32 @dx.op.waveActiveBallot(i32, i1) " + attr_nw); used_nw = true; }
  if (need_quad_at32) { decls.push_back("declare i32 @dx.op.quadReadLaneAt.i32(i32, i32, i32) " + attr_nw); used_nw = true; }
  if (need_quad_op32) { decls.push_back("declare i32 @dx.op.quadOp.i32(i32, i32, i8) " + attr_nw); used_nw = true; }
  if (need_lane_idx) { decls.push_back("declare i32 @dx.op.waveGetLaneIndex(i32) " + attr_rn); used_rn = true; }
  if (used_nw) attrs.push_back("attributes " + attr_nw + " = { nounwind }");
  if (used_rn) attrs.push_back("attributes " + attr_rn + " = { nounwind readnone }");

  insert_decls_and_attrs(joined, decls, attrs, globals);
  ir.swap(joined);
  return n_rewrites;
}

int rewrite_all_msc_lowering(std::string &ir, std::string &) {
  int total = 0;
  total += rewrite_gs_empty_topology(ir);
  total += rewrite_mesh_outputs(ir);
  total += rewrite_scalar_intrinsics_and_wave64(ir);
  total += rewrite_dxil_vpi_producer(ir);
  return total;
}

}

bool bc_contains_char6_or_ascii(const uint8_t *buf, size_t len, const char *needle) {
  const size_t nlen = strlen(needle);
  if (nlen == 0 || len < nlen) return false;
  if (memmem(buf, len, needle, nlen) != nullptr) return true;
  auto enc6 = [](char c) -> int {
    if (c >= 'a' && c <= 'z') return c - 'a';
    if (c >= 'A' && c <= 'Z') return (c - 'A') + 26;
    if (c >= '0' && c <= '9') return (c - '0') + 52;
    if (c == '.') return 62;
    if (c == '_') return 63;
    return -1;
  };
  if (nlen > 32) return false;
  uint8_t codes[32];
  for (size_t i = 0; i < nlen; i++) {
    int v = enc6(needle[i]);
    if (v < 0) return false;
    codes[i] = (uint8_t)v;
  }
  const size_t total_bits = nlen * 6;
  for (unsigned shift = 0; shift < 8; shift++) {
    const size_t byte_span = (shift + total_bits + 7) / 8;
    if (byte_span > len) continue;
    uint8_t pat[32] = {};
    uint8_t mask[32] = {};
    for (size_t i = 0; i < nlen; i++) {
      const uint8_t v = codes[i];
      for (unsigned b = 0; b < 6; b++) {
        const size_t bit_pos = shift + i * 6 + b;
        const size_t bi = bit_pos >> 3;
        const unsigned bo = bit_pos & 7u;
        mask[bi] |= (uint8_t)(1u << bo);
        if (v & (1u << b)) pat[bi] |= (uint8_t)(1u << bo);
      }
    }
    const uint8_t m0 = mask[0], p0 = pat[0];
    const uint8_t m1 = byte_span > 1 ? mask[1] : 0, p1 = byte_span > 1 ? pat[1] : 0;
    const size_t lim = len - byte_span;
    for (size_t pos = 0; pos <= lim; pos++) {
      if ((buf[pos] & m0) != p0) continue;
      if (byte_span > 1 && (buf[pos + 1] & m1) != p1) continue;
      bool ok = true;
      for (size_t k = 2; k < byte_span; k++) {
        if ((buf[pos + k] & mask[k]) != pat[k]) {
          ok = false;
          break;
        }
      }
      if (ok) return true;
    }
  }
  return false;
}

bool dxil_needs_msc_lowering(const void *code, size_t size) {
  const auto *p = static_cast<const uint8_t *>(code);
  if (!p || size < 32 || memcmp(p, "DXBC", 4) != 0) return false;
  uint32_t parts = 0;
  memcpy(&parts, p + 28, 4);
  for (uint32_t i = 0; i < parts && 32 + 4ull * (i + 1) <= size; i++) {
    uint32_t off = 0, len = 0;
    memcpy(&off, p + 32 + 4 * i, 4);
    if (off + 8ull > size) continue;
    memcpy(&len, p + off + 4, 4);
    if (off + 8ull + len > size) continue;
    const uint8_t *d = p + off + 8;
    if (!memcmp(p + off, "DXIL", 4) && len >= 4) {
      uint32_t ver = 0;
      memcpy(&ver, d, 4);
      uint32_t ty = (ver >> 16) & 0xffffu;
      if (ty == 2 || ty == 13) return true;
    } else if (!memcmp(p + off, "SFI0", 4) && len >= 8) {
      uint64_t f = 0;
      memcpy(&f, d, 8);
      if ((f & 0x4000ull) && (f & 0x8000ull)) return true;
    }
  }
  auto has_tok = [&](const char *needle) { return bc_contains_char6_or_ascii(p, size, needle); };
  return has_tok("isSpecialFloat") || has_tok("binaryWithTwoOuts") || has_tok("binaryWithCarryOrBorrow") ||
         has_tok("bitcastI32toF32") || has_tok("bitcastF32toI32") || has_tok("bitcastI16toF16") ||
         has_tok("bitcastF16toI16") || has_tok("waveActiveOp.i64") || has_tok("wavePrefixOp.i64") ||
         has_tok("waveActiveBit.i64") || has_tok("waveReadLane") || has_tok("waveAllEqual.i64") ||
         has_tok("waveMatch.i64") || has_tok("quadReadLaneAt.i64") || has_tok("quadOp.i64") ||
         has_tok("SV_ViewportArrayIndex");
}

bool dxil_lower_for_msc(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err) {
  return dxil_transform_ir(code, size, out, replaced, err, rewrite_all_msc_lowering, "D3D12MTL_DUMP_MSC_LOWER_IR");
}

}
