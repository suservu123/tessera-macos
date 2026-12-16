#include "dxil_denorm_preserve.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <regex>
#include <string>
#include <unordered_set>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);

namespace {

std::vector<std::string> split_dp_lines(const std::string &s) {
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

std::string trim_dp(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
  return s.substr(a, b - a);
}

const char *kHelpersIR = R"IR(
define internal float @__d3dmtl_fp32_round(i32 %sign, i32 %exp, i32 %sig) {
entry:
  %ovf0 = icmp sge i32 %exp, 255
  br i1 %ovf0, label %ret_inf, label %chk_sub
ret_inf:
  %inf_bits = or i32 %sign, 2139095040
  %inf_f = bitcast i32 %inf_bits to float
  ret float %inf_f
chk_sub:
  %is_sub = icmp sle i32 %exp, 0
  br i1 %is_sub, label %do_sub, label %do_round
do_sub:
  %too_small = icmp sle i32 %exp, -24
  br i1 %too_small, label %ret_zero, label %shift_sub
ret_zero:
  %zf = bitcast i32 %sign to float
  ret float %zf
shift_sub:
  %sh = sub i32 1, %exp
  %one_sh = shl i32 1, %sh
  %mask = sub i32 %one_sh, 1
  %lost = and i32 %sig, %mask
  %has_lost = icmp ne i32 %lost, 0
  %st = zext i1 %has_lost to i32
  %shifted = lshr i32 %sig, %sh
  %sig_sub = or i32 %shifted, %st
  br label %do_round
do_round:
  %e_cur = phi i32 [ %exp, %chk_sub ], [ 0, %shift_sub ]
  %s_cur = phi i32 [ %sig, %chk_sub ], [ %sig_sub, %shift_sub ]
  %frac24 = lshr i32 %s_cur, 3
  %grs = and i32 %s_cur, 7
  %gt4 = icmp ugt i32 %grs, 4
  %eq4 = icmp eq i32 %grs, 4
  %odd = and i32 %frac24, 1
  %is_odd = icmp ne i32 %odd, 0
  %tie_up = and i1 %eq4, %is_odd
  %rup = or i1 %gt4, %tie_up
  %rup32 = zext i1 %rup to i32
  %rounded = add i32 %frac24, %rup32
  %ez = icmp eq i32 %e_cur, 0
  %em1 = sub i32 %e_cur, 1
  %ebase = select i1 %ez, i32 0, i32 %em1
  %esh = shl i32 %ebase, 23
  %mag = add i32 %esh, %rounded
  %ovf1 = icmp uge i32 %mag, 2139095040
  %mag_clamped = select i1 %ovf1, i32 2139095040, i32 %mag
  %out_bits = or i32 %sign, %mag_clamped
  %out_f = bitcast i32 %out_bits to float
  ret float %out_f
}

define internal i32 @__d3dmtl_fp32_clz26(i32 %v) {
entry:
  %c16 = icmp ult i32 %v, 2048
  %v16 = shl i32 %v, 16
  %v1 = select i1 %c16, i32 %v16, i32 %v
  %s1 = select i1 %c16, i32 16, i32 0
  %c8 = icmp ult i32 %v1, 524288
  %v8 = shl i32 %v1, 8
  %v2 = select i1 %c8, i32 %v8, i32 %v1
  %s2a = add i32 %s1, 8
  %s2 = select i1 %c8, i32 %s2a, i32 %s1
  %c4 = icmp ult i32 %v2, 8388608
  %v4 = shl i32 %v2, 4
  %v3 = select i1 %c4, i32 %v4, i32 %v2
  %s3a = add i32 %s2, 4
  %s3 = select i1 %c4, i32 %s3a, i32 %s2
  %c2 = icmp ult i32 %v3, 33554432
  %v2s = shl i32 %v3, 2
  %v4r = select i1 %c2, i32 %v2s, i32 %v3
  %s4a = add i32 %s3, 2
  %s4 = select i1 %c2, i32 %s4a, i32 %s3
  %c1 = icmp ult i32 %v4r, 67108864
  %s5a = add i32 %s4, 1
  %s5 = select i1 %c1, i32 %s5a, i32 %s4
  ret i32 %s5
}

define internal float @__d3dmtl_fp32_add(float %a, float %b) {
entry:
  %ia = bitcast float %a to i32
  %ib = bitcast float %b to i32
  %sa0 = and i32 %ia, -2147483648
  %sb0 = and i32 %ib, -2147483648
  %aa0 = and i32 %ia, 2147483647
  %ab0 = and i32 %ib, 2147483647
  %nan_a = icmp ugt i32 %aa0, 2139095040
  %nan_b = icmp ugt i32 %ab0, 2139095040
  %any_nan = or i1 %nan_a, %nan_b
  br i1 %any_nan, label %ret_nan, label %chk_inf
ret_nan:
  %nan_f = bitcast i32 2143289344 to float
  ret float %nan_f
chk_inf:
  %inf_a = icmp eq i32 %aa0, 2139095040
  %inf_b = icmp eq i32 %ab0, 2139095040
  %any_inf = or i1 %inf_a, %inf_b
  br i1 %any_inf, label %do_inf, label %chk_zero
do_inf:
  %both_inf = and i1 %inf_a, %inf_b
  %diff_s = icmp ne i32 %sa0, %sb0
  %inf_nan = and i1 %both_inf, %diff_s
  br i1 %inf_nan, label %ret_nan, label %ret_inf_sel
ret_inf_sel:
  %inf_res = select i1 %inf_a, float %a, float %b
  ret float %inf_res
chk_zero:
  %za = icmp eq i32 %aa0, 0
  %zb = icmp eq i32 %ab0, 0
  %both_z = and i1 %za, %zb
  br i1 %both_z, label %ret_z, label %chk_one_z
ret_z:
  %sz = and i32 %sa0, %sb0
  %zf = bitcast i32 %sz to float
  ret float %zf
chk_one_z:
  %any_z = or i1 %za, %zb
  br i1 %any_z, label %ret_nz, label %order
ret_nz:
  %nz_res = select i1 %za, float %b, float %a
  ret float %nz_res
order:
  %sw = icmp ult i32 %aa0, %ab0
  %sa = select i1 %sw, i32 %sb0, i32 %sa0
  %sb = select i1 %sw, i32 %sa0, i32 %sb0
  %aa = select i1 %sw, i32 %ab0, i32 %aa0
  %ab = select i1 %sw, i32 %aa0, i32 %ab0
  %ea_raw = lshr i32 %aa, 23
  %eb_raw = lshr i32 %ab, 23
  %fa = and i32 %aa, 8388607
  %fb = and i32 %ab, 8388607
  %ea_sub = icmp eq i32 %ea_raw, 0
  %eb_sub = icmp eq i32 %eb_raw, 0
  %ea = select i1 %ea_sub, i32 1, i32 %ea_raw
  %eb = select i1 %eb_sub, i32 1, i32 %eb_raw
  %fa_n = or i32 %fa, 8388608
  %fb_n = or i32 %fb, 8388608
  %ma = select i1 %ea_sub, i32 %fa, i32 %fa_n
  %mb = select i1 %eb_sub, i32 %fb, i32 %fb_n
  %ma3 = shl i32 %ma, 3
  %mb3 = shl i32 %mb, 3
  %diff = sub i32 %ea, %eb
  %big_diff = icmp uge i32 %diff, 28
  %diff_c = select i1 %big_diff, i32 0, i32 %diff
  %one_d = shl i32 1, %diff_c
  %dmask = sub i32 %one_d, 1
  %dlost = and i32 %mb3, %dmask
  %has_dl = icmp ne i32 %dlost, 0
  %dst = zext i1 %has_dl to i32
  %mb_sh = lshr i32 %mb3, %diff_c
  %mb_al0 = or i32 %mb_sh, %dst
  %mb_al = select i1 %big_diff, i32 1, i32 %mb_al0
  %same_s = icmp eq i32 %sa, %sb
  br i1 %same_s, label %do_add, label %do_sub
do_add:
  %sum = add i32 %ma3, %mb_al
  %carry = icmp uge i32 %sum, 134217728
  br i1 %carry, label %add_carry, label %norm
add_carry:
  %c_st = and i32 %sum, 1
  %c_sh = lshr i32 %sum, 1
  %c_sig = or i32 %c_sh, %c_st
  %c_exp = add i32 %ea, 1
  %r_c = call float @__d3dmtl_fp32_round(i32 %sa, i32 %c_exp, i32 %c_sig)
  ret float %r_c
do_sub:
  %eq_m = icmp eq i32 %ma3, %mb_al
  br i1 %eq_m, label %ret_pz, label %sub_nz
ret_pz:
  ret float 0.000000e+00
sub_nz:
  %dsum = sub i32 %ma3, %mb_al
  br label %norm
norm:
  %val = phi i32 [ %sum, %do_add ], [ %dsum, %sub_nz ]
  %lz = call i32 @__d3dmtl_fp32_clz26(i32 %val)
  %nsig = shl i32 %val, %lz
  %nexp = sub i32 %ea, %lz
  %res = call float @__d3dmtl_fp32_round(i32 %sa, i32 %nexp, i32 %nsig)
  ret float %res
}

define internal float @__d3dmtl_fp32_sub(float %a, float %b) {
entry:
  %ib = bitcast float %b to i32
  %nb = xor i32 %ib, -2147483648
  %fb = bitcast i32 %nb to float
  %res = call float @__d3dmtl_fp32_add(float %a, float %fb)
  ret float %res
}

define internal float @__d3dmtl_fp32_mul(float %a, float %b) {
entry:
  %ia = bitcast float %a to i32
  %ib = bitcast float %b to i32
  %sx = xor i32 %ia, %ib
  %sign = and i32 %sx, -2147483648
  %aa = and i32 %ia, 2147483647
  %ab = and i32 %ib, 2147483647
  %nan_a = icmp ugt i32 %aa, 2139095040
  %nan_b = icmp ugt i32 %ab, 2139095040
  %any_nan = or i1 %nan_a, %nan_b
  br i1 %any_nan, label %ret_nan, label %chk_inf
ret_nan:
  %nan_f = bitcast i32 2143289344 to float
  ret float %nan_f
chk_inf:
  %inf_a = icmp eq i32 %aa, 2139095040
  %inf_b = icmp eq i32 %ab, 2139095040
  %za = icmp eq i32 %aa, 0
  %zb = icmp eq i32 %ab, 0
  %any_inf = or i1 %inf_a, %inf_b
  %any_z = or i1 %za, %zb
  br i1 %any_inf, label %do_inf, label %chk_z
do_inf:
  br i1 %any_z, label %ret_nan, label %ret_inf
ret_inf:
  %inf_b32 = or i32 %sign, 2139095040
  %inf_f = bitcast i32 %inf_b32 to float
  ret float %inf_f
chk_z:
  br i1 %any_z, label %ret_z, label %body
ret_z:
  %zf = bitcast i32 %sign to float
  ret float %zf
body:
  %ea_raw = lshr i32 %aa, 23
  %eb_raw = lshr i32 %ab, 23
  %fa = and i32 %aa, 8388607
  %fb = and i32 %ab, 8388607
  %ea_sub = icmp eq i32 %ea_raw, 0
  %eb_sub = icmp eq i32 %eb_raw, 0
  %fa3 = shl i32 %fa, 3
  %fb3 = shl i32 %fb, 3
  %fa3_nz = select i1 %ea_sub, i32 %fa3, i32 67108864
  %fb3_nz = select i1 %eb_sub, i32 %fb3, i32 67108864
  %lza = call i32 @__d3dmtl_fp32_clz26(i32 %fa3_nz)
  %lzb = call i32 @__d3dmtl_fp32_clz26(i32 %fb3_nz)
  %ma_sub = shl i32 %fa, %lza
  %mb_sub = shl i32 %fb, %lzb
  %ea_sub_v = sub i32 1, %lza
  %eb_sub_v = sub i32 1, %lzb
  %ma_nor = or i32 %fa, 8388608
  %mb_nor = or i32 %fb, 8388608
  %ma = select i1 %ea_sub, i32 %ma_sub, i32 %ma_nor
  %mb = select i1 %eb_sub, i32 %mb_sub, i32 %mb_nor
  %ea = select i1 %ea_sub, i32 %ea_sub_v, i32 %ea_raw
  %eb = select i1 %eb_sub, i32 %eb_sub_v, i32 %eb_raw
  %ma64 = zext i32 %ma to i64
  %mb64 = zext i32 %mb to i64
  %prod = mul i64 %ma64, %mb64
  %esum = add i32 %ea, %eb
  %exp0 = sub i32 %esum, 127
  %hi = icmp uge i64 %prod, 140737488355328
  %sh64 = select i1 %hi, i64 21, i64 20
  %mask64 = select i1 %hi, i64 2097151, i64 1048575
  %exp1 = add i32 %exp0, 1
  %exp = select i1 %hi, i32 %exp1, i32 %exp0
  %lost64 = and i64 %prod, %mask64
  %has_l = icmp ne i64 %lost64, 0
  %st32 = zext i1 %has_l to i32
  %psh = lshr i64 %prod, %sh64
  %p32 = trunc i64 %psh to i32
  %sig = or i32 %p32, %st32
  %res = call float @__d3dmtl_fp32_round(i32 %sign, i32 %exp, i32 %sig)
  ret float %res
}

define internal float @__d3dmtl_fp32_div(float %a, float %b) {
entry:
  %ia = bitcast float %a to i32
  %ib = bitcast float %b to i32
  %sx = xor i32 %ia, %ib
  %sign = and i32 %sx, -2147483648
  %aa = and i32 %ia, 2147483647
  %ab = and i32 %ib, 2147483647
  %nan_a = icmp ugt i32 %aa, 2139095040
  %nan_b = icmp ugt i32 %ab, 2139095040
  %any_nan = or i1 %nan_a, %nan_b
  br i1 %any_nan, label %ret_nan, label %chk_inf_a
ret_nan:
  %nan_f = bitcast i32 2143289344 to float
  ret float %nan_f
chk_inf_a:
  %inf_a = icmp eq i32 %aa, 2139095040
  %inf_b = icmp eq i32 %ab, 2139095040
  br i1 %inf_a, label %do_inf_a, label %chk_inf_b
do_inf_a:
  br i1 %inf_b, label %ret_nan, label %ret_inf
ret_inf:
  %inf_b32 = or i32 %sign, 2139095040
  %inf_f = bitcast i32 %inf_b32 to float
  ret float %inf_f
chk_inf_b:
  br i1 %inf_b, label %ret_z, label %chk_z
ret_z:
  %zf = bitcast i32 %sign to float
  ret float %zf
chk_z:
  %za = icmp eq i32 %aa, 0
  %zb = icmp eq i32 %ab, 0
  br i1 %zb, label %do_zb, label %chk_za
do_zb:
  br i1 %za, label %ret_nan, label %ret_inf
chk_za:
  br i1 %za, label %ret_z, label %body
body:
  %ea_raw = lshr i32 %aa, 23
  %eb_raw = lshr i32 %ab, 23
  %fa = and i32 %aa, 8388607
  %fb = and i32 %ab, 8388607
  %ea_sub = icmp eq i32 %ea_raw, 0
  %eb_sub = icmp eq i32 %eb_raw, 0
  %fa3 = shl i32 %fa, 3
  %fb3 = shl i32 %fb, 3
  %fa3_nz = select i1 %ea_sub, i32 %fa3, i32 67108864
  %fb3_nz = select i1 %eb_sub, i32 %fb3, i32 67108864
  %lza = call i32 @__d3dmtl_fp32_clz26(i32 %fa3_nz)
  %lzb = call i32 @__d3dmtl_fp32_clz26(i32 %fb3_nz)
  %ma_sub = shl i32 %fa, %lza
  %mb_sub = shl i32 %fb, %lzb
  %ea_sub_v = sub i32 1, %lza
  %eb_sub_v = sub i32 1, %lzb
  %ma_nor = or i32 %fa, 8388608
  %mb_nor = or i32 %fb, 8388608
  %ma = select i1 %ea_sub, i32 %ma_sub, i32 %ma_nor
  %mb = select i1 %eb_sub, i32 %mb_sub, i32 %mb_nor
  %ea = select i1 %ea_sub, i32 %ea_sub_v, i32 %ea_raw
  %eb = select i1 %eb_sub, i32 %eb_sub_v, i32 %eb_raw
  %ediff = sub i32 %ea, %eb
  %exp0 = add i32 %ediff, 127
  %lt = icmp ult i32 %ma, %mb
  %ma2 = shl i32 %ma, 1
  %rem0 = select i1 %lt, i32 %ma2, i32 %ma
  %exp_m1 = sub i32 %exp0, 1
  %exp = select i1 %lt, i32 %exp_m1, i32 %exp0
  br label %loop
loop:
  %it = phi i32 [ 0, %body ], [ %it_n, %loop ]
  %q = phi i32 [ 0, %body ], [ %q_n, %loop ]
  %rem = phi i32 [ %rem0, %body ], [ %rem_n, %loop ]
  %q2 = shl i32 %q, 1
  %ge = icmp uge i32 %rem, %mb
  %rem_sub = sub i32 %rem, %mb
  %rem_after = select i1 %ge, i32 %rem_sub, i32 %rem
  %q_bit = zext i1 %ge to i32
  %q_n = or i32 %q2, %q_bit
  %rem_n = shl i32 %rem_after, 1
  %it_n = add i32 %it, 1
  %done = icmp eq i32 %it_n, 26
  br i1 %done, label %after, label %loop
after:
  %has_r = icmp ne i32 %rem_after, 0
  %st = zext i1 %has_r to i32
  %q_sh = shl i32 %q_n, 1
  %sig = or i32 %q_sh, %st
  %res = call float @__d3dmtl_fp32_round(i32 %sign, i32 %exp, i32 %sig)
  ret float %res
}
)IR";

int rw_denorm_preserve(std::string &ir, std::string &err) {
  if (ir.find("\"fp32-denorm-mode\"=\"preserve\"") == std::string::npos) return 0;

  auto lines = split_dp_lines(ir);
  static const std::regex attr_re(R"(^attributes #(\d+)\s*=\s*\{(.*)$)");
  static const std::regex def_re(R"(^define\s+.*#(\d+)\s*\{\s*$)");
  static const std::regex bin_re(
      R"(^(\s*)(%[A-Za-z0-9_.$]+)\s*=\s*(fadd|fsub|fmul|fdiv)(?:\s+(?:fast|nnan|ninf|nsz|arcp))*\s+float\s+([^,]+),\s*([^,!]+?)(?:,\s*!.*)?$)");
  static const std::regex mad_re(
      R"(^(\s*)(%[A-Za-z0-9_.$]+)\s*=\s*(?:tail\s+)?call\s+float\s+@dx\.op\.tertiary\.f32\(i32\s+46,\s*float\s+([^,]+),\s*float\s+([^,]+),\s*float\s+([^)]+)\).*$)");

  std::unordered_set<int> preserve_attrs;
  for (const auto &l : lines) {
    std::smatch m;
    if (l.rfind("attributes #", 0) == 0 && std::regex_match(l, m, attr_re)) {
      if (l.find("\"fp32-denorm-mode\"=\"preserve\"") != std::string::npos)
        preserve_attrs.insert(std::atoi(m[1].str().c_str()));
    }
  }
  if (preserve_attrs.empty()) return 0;

  std::vector<std::string> out;
  out.reserve(lines.size() + 64);
  bool in_preserve = false;
  int changes = 0;
  int uid = 0;

  for (const auto &l : lines) {
    std::smatch m;
    if (l.rfind("define ", 0) == 0) {
      in_preserve = false;
      if (std::regex_match(l, m, def_re)) {
        if (preserve_attrs.count(std::atoi(m[1].str().c_str()))) in_preserve = true;
      }
      out.push_back(l);
      continue;
    }
    if (in_preserve && trim_dp(l) == "}") {
      in_preserve = false;
      out.push_back(l);
      continue;
    }
    if (in_preserve) {
      if ((l.find(" = fadd ") != std::string::npos || l.find(" = fsub ") != std::string::npos ||
           l.find(" = fmul ") != std::string::npos || l.find(" = fdiv ") != std::string::npos) &&
          std::regex_match(l, m, bin_re)) {
        const std::string ind = m[1].str();
        const std::string dst = m[2].str();
        const std::string op = m[3].str();
        const std::string lhs = trim_dp(m[4].str());
        const std::string rhs = trim_dp(m[5].str());
        const char *fn = (op == "fadd")   ? "@__d3dmtl_fp32_add"
                         : (op == "fsub") ? "@__d3dmtl_fp32_sub"
                         : (op == "fmul") ? "@__d3dmtl_fp32_mul"
                                          : "@__d3dmtl_fp32_div";
        out.push_back(ind + dst + " = call float " + fn + "(float " + lhs + ", float " + rhs + ")");
        changes++;
        continue;
      }
      if (l.find("@dx.op.tertiary.f32(") != std::string::npos && std::regex_match(l, m, mad_re)) {
        const std::string ind = m[1].str();
        const std::string dst = m[2].str();
        const std::string a = trim_dp(m[3].str());
        const std::string b = trim_dp(m[4].str());
        const std::string c = trim_dp(m[5].str());
        const std::string tmp = "%__dp_mad_" + std::to_string(uid++);
        out.push_back(ind + tmp + " = call float @__d3dmtl_fp32_mul(float " + a + ", float " + b + ")");
        out.push_back(ind + dst + " = call float @__d3dmtl_fp32_add(float " + tmp + ", float " + c + ")");
        changes++;
        continue;
      }
    }
    out.push_back(l);
  }
  if (changes == 0) return 0;

  std::string text;
  text.reserve(ir.size() + 8192);
  for (const auto &l : out) { text += l; text += '\n'; }
  size_t at = text.find("\nattributes ");
  if (at == std::string::npos) at = text.find("\n!");
  if (at != std::string::npos) text.insert(at + 1, std::string(kHelpersIR) + "\n");
  else text += kHelpersIR;
  ir.swap(text);
  (void)err;
  return changes;
}

}

bool bc_has_vbr6(const uint8_t *buf, size_t len, const char *needle) {
  const size_t nlen = std::strlen(needle);
  if (!nlen || nlen > 16 || len < nlen) return false;
  if (memmem(buf, len, needle, nlen)) return true;
  uint8_t bits[192];
  size_t nbits = 0;
  for (size_t i = 0; i < nlen; i++) {
    uint8_t v = (uint8_t)needle[i];
    if (v < 32) {
      for (unsigned b = 0; b < 6; b++) bits[nbits++] = (v >> b) & 1u;
    } else {
      uint8_t lo = (uint8_t)((v & 31u) | 32u);
      uint8_t hi = (uint8_t)(v >> 5);
      for (unsigned b = 0; b < 6; b++) bits[nbits++] = (lo >> b) & 1u;
      for (unsigned b = 0; b < 6; b++) bits[nbits++] = (hi >> b) & 1u;
    }
  }
  for (unsigned shift = 0; shift < 8; shift++) {
    const size_t span = (shift + nbits + 7) / 8;
    if (span > len) continue;
    uint8_t pat[32] = {}, mask[32] = {};
    for (size_t i = 0; i < nbits; i++) {
      const size_t bp = shift + i;
      mask[bp >> 3] |= (uint8_t)(1u << (bp & 7u));
      if (bits[i]) pat[bp >> 3] |= (uint8_t)(1u << (bp & 7u));
    }
    for (size_t pos = 0; pos + span <= len; pos++) {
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

bool dxil_patch_denorm_preserve(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced,
                                std::string &err) {
  if (replaced) *replaced = 0;
  if (!code || size < 32) return true;
  if (!bc_has_vbr6(static_cast<const uint8_t *>(code), size, "preserve")) return true;
  return dxil_transform_ir(code, size, out, replaced, err, rw_denorm_preserve, "D3D12MTL_DUMP_DENORM");
}

}
