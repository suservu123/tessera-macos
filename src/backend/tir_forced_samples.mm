#include "tir_forced_samples.hpp"
#include "../../include/d3d12mtl_sidecar.h"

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
bool vrs_dxbc_to_dxil(const void *dxbc, size_t size, std::vector<uint8_t> *out, std::string &error);
bool convert_fragment_for_vrs(Device *d, RootSignature *rs, bool also_vpd, const void *code, size_t size,
                              id<MTLLibrary> __strong *out_lib, NSString *__strong *out_name,
                              Pipeline::SidecarLayout *out_layout, std::string &error,
                              uint8_t ps_int_rt, uint32_t eff_sample_mask, uint32_t ps_rt_sc,
                              const uint8_t *ps_rt_kinds, bool ps_a2c);
id<MTLRenderPipelineState> compile_vrs_rpd(Device *d, MTL4RenderPipelineDescriptor *rpd, std::string &error);
id<MTLRenderPipelineState> compile_vrs_mpd(Device *d, MTL4MeshRenderPipelineDescriptor *mpd, std::string &error);

namespace {

int enc6_tir(char c) {
  if (c >= 'a' && c <= 'z') return c - 'a';
  if (c >= 'A' && c <= 'Z') return 26 + (c - 'A');
  if (c >= '0' && c <= '9') return 52 + (c - '0');
  if (c == '.') return 62;
  if (c == '_') return 63;
  return -1;
}

bool bc_has_tok_tir(const uint8_t *buf, size_t len, const char *needle) {
  const size_t nlen = std::strlen(needle);
  if (!nlen || nlen > 30 || len < nlen) return false;
  for (size_t i = 0; i + nlen <= len; i++) {
    if (buf[i] == (uint8_t)needle[0] && std::memcmp(buf + i, needle, nlen) == 0) return true;
  }
  uint8_t codes[32];
  for (size_t i = 0; i < nlen; i++) {
    int v = enc6_tir(needle[i]);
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

id<MTLLibrary> get_tir_library(Device *d) {
  static std::mutex lock;
  static std::unordered_map<void *, id<MTLLibrary>> cache;
  std::lock_guard<std::mutex> g(lock);
  void *k = (__bridge void *)d->mtl;
  if (auto it = cache.find(k); it != cache.end()) return it->second;
  NSString *src =
      @"#include <metal_stdlib>\n"
      @"using namespace metal;\n"
      @"struct TirCovCB {\n"
      @"  device atomic_uint *cov;\n"
      @"  uint width;\n"
      @"  uint height;\n"
      @"  uint shift;\n"
      @"  uint pad;\n"
      @"};\n"
      @"fragment void d3d12mtl_tir_cov_fs(\n"
      @"    float4 pos [[position]],\n"
      @"    uint mask [[sample_mask]],\n"
      @"    constant TirCovCB &cb [[buffer(0)]]) {\n"
      @"  uint x = uint(pos.x);\n"
      @"  uint y = uint(pos.y);\n"
      @"  if (x < cb.width && y < cb.height && mask != 0u) {\n"
      @"    atomic_fetch_or_explicit(&cb.cov[y * cb.width + x], (mask & 0xfu) << cb.shift, memory_order_relaxed);\n"
      @"  }\n"
      @"}\n"
      @"struct TirVsOut { float4 pos [[position]]; };\n"
      @"vertex TirVsOut d3d12mtl_tir_fs_vs(uint vid [[vertex_id]]) {\n"
      @"  float x = (vid == 1u) ? 3.0f : -1.0f;\n"
      @"  float y = (vid == 2u) ? -3.0f : 1.0f;\n"
      @"  return { float4(x, y, 0.5f, 1.0f) };\n"
      @"}\n";
  NSError *err = nil;
  id<MTLLibrary> lib = [d->mtl newLibraryWithSource:src options:nil error:&err];
  if (!lib) BERR("tir_forced_samples library compile failed: %s", err ? err.localizedDescription.UTF8String : "unknown");
  if (lib) cache[k] = lib;
  return lib;
}

std::vector<std::string> split_tir_lines(const std::string &s) {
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

std::string join_tir_lines(const std::vector<std::string> &v) {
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

std::string trim_tir(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
  return s.substr(a, b - a);
}

std::vector<std::string> split_tir_md(const std::string &body) {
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
        fields.push_back(trim_tir(body.substr(start, i - start)));
        start = i + 1;
      }
    }
  }
  if (start <= body.size()) fields.push_back(trim_tir(body.substr(start)));
  return fields;
}

std::string join_tir_md(const std::vector<std::string> &fields) {
  std::string r;
  for (size_t i = 0; i < fields.size(); i++) {
    if (i) r += ", ";
    r += fields[i];
  }
  return r;
}

int parse_tir_ref(const std::string &s) {
  size_t p = s.find('!');
  if (p == std::string::npos || p + 1 >= s.size() || s[p + 1] < '0' || s[p + 1] > '9') return -1;
  return std::atoi(s.c_str() + p + 1);
}

int parse_tir_int(const std::string &s, int def = 0) {
  size_t p = s.find_last_of(' ');
  const char *c = (p == std::string::npos) ? s.c_str() : s.c_str() + p + 1;
  if ((*c >= '0' && *c <= '9') || *c == '-') return std::atoi(c);
  return def;
}

thread_local bool g_tir_allow_no_cov = false;

int rewrite_tir_eval_ps_ir(std::string &ir, std::string &) {
  const bool has_cov = ir.find("@dx.op.coverage.i32(") != std::string::npos;
  if (!has_cov && !g_tir_allow_no_cov) return 0;
  auto lines = split_tir_lines(ir);
  std::map<int, std::string> md_body;
  std::map<int, size_t> md_line;
  int max_md = 0;
  int ep_id = -1;
  int res_root_id = -1;
  int sm_minor = 0;
  static const std::regex node_re(R"(^!(\d+)\s*=\s*!\{(.*)\}\s*$)");
  static const std::regex ep_re(R"(^!dx\.entryPoints\s*=\s*!\{!(\d+)\})");
  static const std::regex res_re(R"(^!dx\.resources\s*=\s*!\{!(\d+)\})");
  static const std::regex sm_re(R"(^!dx\.shaderModel\s*=\s*!\{!(\d+)\})");
  int sm_id = -1;
  for (size_t i = 0; i < lines.size(); i++) {
    const auto &l = lines[i];
    std::smatch sm;
    if (l.rfind("!dx.entryPoints", 0) == 0 && std::regex_search(l, sm, ep_re)) ep_id = std::atoi(sm[1].str().c_str());
    else if (l.rfind("!dx.resources", 0) == 0 && std::regex_search(l, sm, res_re)) res_root_id = std::atoi(sm[1].str().c_str());
    else if (l.rfind("!dx.shaderModel", 0) == 0 && std::regex_search(l, sm, sm_re)) sm_id = std::atoi(sm[1].str().c_str());
    else if (!l.empty() && l[0] == '!' && std::regex_match(l, sm, node_re)) {
      int id = std::atoi(sm[1].str().c_str());
      if (id > max_md) max_md = id;
      md_body[id] = sm[2].str();
      md_line[id] = i;
    }
  }
  if (ep_id < 0 || !md_body.count(ep_id)) return 0;
  if (sm_id >= 0 && md_body.count(sm_id)) {
    auto smf = split_tir_md(md_body[sm_id]);
    if (smf.size() >= 3) sm_minor = parse_tir_int(smf[2], 0);
  }
  const bool sm66 = sm_minor >= 6;
  auto epf = split_tir_md(md_body[ep_id]);
  if (epf.size() < 5) return 0;
  std::string entry_fn;
  size_t at = epf[0].find('@');
  if (at != std::string::npos) {
    size_t end = epf[0].find_first_of(" \t,)", at + 1);
    entry_fn = epf[0].substr(at, end == std::string::npos ? std::string::npos : end - at);
  }
  int sigs_id = parse_tir_ref(epf[2]);
  if (entry_fn.empty() || sigs_id < 0 || !md_body.count(sigs_id)) return 0;
  auto sigs = split_tir_md(md_body[sigs_id]);
  if (sigs.empty()) return 0;
  int in_list_id = parse_tir_ref(sigs[0]);
  int pos_sig = -1;
  int max_sig_id = -1;
  std::vector<std::string> in_refs;
  if (in_list_id >= 0 && md_body.count(in_list_id)) {
    for (const auto &tok : split_tir_md(md_body[in_list_id])) {
      int eid = parse_tir_ref(tok);
      if (eid < 0 || !md_body.count(eid)) continue;
      auto ef = split_tir_md(md_body[eid]);
      if (ef.size() < 10) continue;
      int sid = parse_tir_int(ef[0], -1);
      int sv = parse_tir_int(ef[3], 0);
      if (sid > max_sig_id) max_sig_id = sid;
      if (sv == 3) pos_sig = sid;
      else if (sv != 14) return 0;
      in_refs.push_back("!" + std::to_string(eid));
    }
  }

  int next_md = max_md + 1;
  std::vector<std::string> new_md;
  if (pos_sig < 0) {
    pos_sig = ++max_sig_id;
    int idx0 = next_md++;
    new_md.push_back("!" + std::to_string(idx0) + " = !{i32 0}");
    int um = next_md++;
    new_md.push_back("!" + std::to_string(um) + " = !{i32 3, i32 3}");
    int em = next_md++;
    new_md.push_back("!" + std::to_string(em) + " = !{i32 " + std::to_string(pos_sig) +
                     ", !\"SV_Position\", i8 9, i8 3, !" + std::to_string(idx0) + ", i8 4, i32 1, i8 4, i32 0, i8 0, !" +
                     std::to_string(um) + "}");
    in_refs.push_back("!" + std::to_string(em));
    int nl = next_md++;
    new_md.push_back("!" + std::to_string(nl) + " = !{" + join_tir_md(in_refs) + "}");
    sigs[0] = "!" + std::to_string(nl);
    lines[md_line[sigs_id]] = "!" + std::to_string(sigs_id) + " = !{" + join_tir_md(sigs) + "}";
  }

  int srv_list_id = -1, cb_list_id = -1;
  std::string srv_slot = "null", uav_slot = "null", cb_slot = "null", smp_slot = "null";
  int max_srv_rid = -1, max_cb_rid = -1;
  int ex_t4_rid = -1, ex_cb_rid = -1;
  if (res_root_id >= 0 && md_body.count(res_root_id)) {
    auto rf = split_tir_md(md_body[res_root_id]);
    if (rf.size() >= 4) {
      srv_slot = rf[0]; uav_slot = rf[1]; cb_slot = rf[2]; smp_slot = rf[3];
      srv_list_id = parse_tir_ref(srv_slot);
      cb_list_id = parse_tir_ref(cb_slot);
    }
  }
  if (srv_list_id >= 0 && md_body.count(srv_list_id)) {
    for (const auto &tok : split_tir_md(md_body[srv_list_id])) {
      int id = parse_tir_ref(tok);
      if (id < 0 || !md_body.count(id)) continue;
      auto f = split_tir_md(md_body[id]);
      if (f.size() < 6) continue;
      int rid = parse_tir_int(f[0], 0);
      uint32_t sp = (uint32_t)std::strtoul(f[3].substr(f[3].find_last_of(' ') + 1).c_str(), nullptr, 10);
      uint32_t reg = (uint32_t)parse_tir_int(f[4], 0);
      if (rid > max_srv_rid) max_srv_rid = rid;
      if (sp == D3DMTL_SIDECAR_SPACE && reg == 4u) ex_t4_rid = rid;
    }
  }
  if (cb_list_id >= 0 && md_body.count(cb_list_id)) {
    for (const auto &tok : split_tir_md(md_body[cb_list_id])) {
      int id = parse_tir_ref(tok);
      if (id < 0 || !md_body.count(id)) continue;
      auto f = split_tir_md(md_body[id]);
      if (f.size() < 6) continue;
      int rid = parse_tir_int(f[0], 0);
      uint32_t sp = (uint32_t)std::strtoul(f[3].substr(f[3].find_last_of(' ') + 1).c_str(), nullptr, 10);
      uint32_t reg = (uint32_t)parse_tir_int(f[4], 0);
      if (rid > max_cb_rid) max_cb_rid = rid;
      if (sp == D3DMTL_SIDECAR_SPACE && reg == 0u) ex_cb_rid = rid;
    }
  }
  const int t4_rid = ex_t4_rid >= 0 ? ex_t4_rid : (max_srv_rid + 1);
  const int cb_rid = ex_cb_rid >= 0 ? ex_cb_rid : (max_cb_rid + 1);

  bool has_handle_ty = false, has_resret_i32 = false, has_cbuf_i32 = false, has_resbind = false, has_resprops = false;
  bool has_raw_ty = false, has_cb_ty = false;
  bool has_ch = false, has_chfb = false, has_ah = false, has_cb_ld = false, has_rbl = false, has_bl = false, has_disc = false, has_ld_f32 = false;
  int max_attr = 0;
  static const std::regex attr_re(R"(^attributes\s+#(\d+)\s*=)");
  for (const auto &l : lines) {
    if (l.find("%dx.types.Handle =") != std::string::npos) has_handle_ty = true;
    if (l.find("%dx.types.ResRet.i32 =") != std::string::npos) has_resret_i32 = true;
    if (l.find("%dx.types.CBufRet.i32 =") != std::string::npos) has_cbuf_i32 = true;
    if (l.find("%dx.types.ResBind =") != std::string::npos) has_resbind = true;
    if (l.find("%dx.types.ResourceProperties =") != std::string::npos) has_resprops = true;
    if (l.find("%struct.ByteAddressBuffer =") != std::string::npos) has_raw_ty = true;
    if (l.find("%D3DMTL_SC_CB =") != std::string::npos) has_cb_ty = true;
    if (l.rfind("declare ", 0) == 0) {
      if (l.find("@dx.op.createHandle(") != std::string::npos) has_ch = true;
      if (l.find("@dx.op.createHandleFromBinding(") != std::string::npos) has_chfb = true;
      if (l.find("@dx.op.annotateHandle(") != std::string::npos) has_ah = true;
      if (l.find("@dx.op.cbufferLoadLegacy.i32(") != std::string::npos) has_cb_ld = true;
      if (l.find("@dx.op.rawBufferLoad.i32(") != std::string::npos) has_rbl = true;
      if (l.find("@dx.op.bufferLoad.i32(") != std::string::npos) has_bl = true;
      if (l.find("@dx.op.discard(") != std::string::npos) has_disc = true;
      if (l.find("@dx.op.loadInput.f32(") != std::string::npos) has_ld_f32 = true;
    }
    std::smatch am;
    if (l.rfind("attributes ", 0) == 0 && std::regex_search(l, am, attr_re)) {
      max_attr = std::max(max_attr, std::atoi(am[1].str().c_str()));
    }
  }

  if (ex_t4_rid < 0) {
    int t4_id = next_md++;
    new_md.push_back("!" + std::to_string(t4_id) + " = !{i32 " + std::to_string(t4_rid) +
                     ", %struct.ByteAddressBuffer* undef, !\"D3DMTL_SC_T4\", i32 " + std::to_string(D3DMTL_SIDECAR_SPACE) +
                     ", i32 4, i32 1, i32 11, i32 0, null}");
    if (srv_list_id >= 0 && md_line.count(srv_list_id)) {
      std::string &sl = lines[md_line[srv_list_id]];
      sl.insert(sl.rfind('}'), ", !" + std::to_string(t4_id));
    } else {
      int nl = next_md++;
      new_md.push_back("!" + std::to_string(nl) + " = !{!" + std::to_string(t4_id) + "}");
      srv_slot = "!" + std::to_string(nl);
    }
  }
  if (ex_cb_rid < 0) {
    int cb_id = next_md++;
    new_md.push_back("!" + std::to_string(cb_id) + " = !{i32 " + std::to_string(cb_rid) +
                     ", %D3DMTL_SC_CB* undef, !\"D3DMTL_SC_CB\", i32 " + std::to_string(D3DMTL_SIDECAR_SPACE) +
                     ", i32 0, i32 1, i32 512, null}");
    if (cb_list_id >= 0 && md_line.count(cb_list_id)) {
      std::string &cl = lines[md_line[cb_list_id]];
      cl.insert(cl.rfind('}'), ", !" + std::to_string(cb_id));
    } else {
      int nl = next_md++;
      new_md.push_back("!" + std::to_string(nl) + " = !{!" + std::to_string(cb_id) + "}");
      cb_slot = "!" + std::to_string(nl);
    }
  }
  bool added_res_root = false;
  std::string new_res_ref;
  if (res_root_id >= 0 && md_line.count(res_root_id)) {
    lines[md_line[res_root_id]] = "!" + std::to_string(res_root_id) + " = !{" + srv_slot + ", " + uav_slot +
                                  ", " + cb_slot + ", " + smp_slot + "}";
  } else {
    int nr = next_md++;
    new_md.push_back("!" + std::to_string(nr) + " = !{" + srv_slot + ", " + uav_slot + ", " + cb_slot + ", " + smp_slot + "}");
    added_res_root = true;
    new_res_ref = "!" + std::to_string(nr);
    epf[3] = new_res_ref;
    lines[md_line[ep_id]] = "!" + std::to_string(ep_id) + " = !{" + join_tir_md(epf) + "}";
  }

  size_t def_line = lines.size(), end_line = lines.size();
  for (size_t i = 0; i < lines.size(); i++) {
    if (lines[i].rfind("define ", 0) == 0 && lines[i].find(entry_fn + "(") != std::string::npos) {
      def_line = i;
      for (size_t j = i + 1; j < lines.size(); j++) {
        if (lines[j] == "}") { end_line = j; break; }
      }
      break;
    }
  }
  if (def_line >= lines.size() || end_line >= lines.size()) return 0;
  size_t pro_line = end_line;
  for (size_t j = def_line + 1; j < end_line; j++) {
    if (!lines[j].empty() && lines[j][0] == ' ' && lines[j].find(" = alloca ") == std::string::npos) {
      pro_line = j;
      break;
    }
  }
  if (pro_line >= end_line) return 0;

  std::vector<std::string> pro;
  if (sm66) {
    pro.push_back("  %__tir_cb0 = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 " +
                  std::to_string(D3DMTL_SIDECAR_SPACE) + ", i8 2 }, i32 0, i1 false)");
    pro.push_back("  %__tir_cb = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %__tir_cb0, %dx.types.ResourceProperties { i32 13, i32 512 })");
    pro.push_back("  %__tir_t40 = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 4, i32 4, i32 " +
                  std::to_string(D3DMTL_SIDECAR_SPACE) + ", i8 0 }, i32 4, i1 false)");
    pro.push_back("  %__tir_t4 = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %__tir_t40, %dx.types.ResourceProperties { i32 11, i32 0 })");
  } else {
    pro.push_back("  %__tir_cb = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 " + std::to_string(cb_rid) + ", i32 0, i1 false)");
    pro.push_back("  %__tir_t4 = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 " + std::to_string(t4_rid) + ", i32 4, i1 false)");
  }
  pro.push_back("  %__tir_r14 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %__tir_cb, i32 14)");
  pro.push_back("  %__tir_w = extractvalue %dx.types.CBufRet.i32 %__tir_r14, 0");
  pro.push_back("  %__tir_pxf = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(pos_sig) + ", i32 0, i8 0, i32 undef)");
  pro.push_back("  %__tir_pyf = call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(pos_sig) + ", i32 0, i8 1, i32 undef)");
  pro.push_back("  %__tir_px = fptoui float %__tir_pxf to i32");
  pro.push_back("  %__tir_py = fptoui float %__tir_pyf to i32");
  pro.push_back("  %__tir_row = mul i32 %__tir_py, %__tir_w");
  pro.push_back("  %__tir_idx = add i32 %__tir_row, %__tir_px");
  pro.push_back("  %__tir_bo = shl i32 %__tir_idx, 2");
  if (sm_minor >= 2) {
    pro.push_back("  %__tir_ld = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle %__tir_t4, i32 %__tir_bo, i32 undef, i8 1, i32 4)");
  } else {
    pro.push_back("  %__tir_ld = call %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32 68, %dx.types.Handle %__tir_t4, i32 %__tir_bo, i32 undef)");
  }
  pro.push_back("  %__tir_cov = extractvalue %dx.types.ResRet.i32 %__tir_ld, 0");
  pro.push_back("  %__tir_zero = icmp eq i32 %__tir_cov, 0");
  std::string entry_lbl = "0";
  if (!has_cov) {
    for (size_t j = def_line + 1; j < pro_line; j++) {
      std::string tr = trim_tir(lines[j]);
      if (!tr.empty() && tr.back() == ':') { entry_lbl = tr.substr(0, tr.size() - 1); break; }
    }
    pro.push_back("  br i1 %__tir_zero, label %__tir_dead, label %__tir_live");
    pro.push_back("__tir_dead:");
    pro.push_back("  call void @dx.op.discard(i32 82, i1 true)");
    pro.push_back("  ret void");
    pro.push_back("__tir_live:");
  } else {
    pro.push_back("  call void @dx.op.discard(i32 82, i1 %__tir_zero)");
  }

  static const std::regex cov_re(R"(^(\s*)(%[\w.$-]+)\s*=\s*(?:tail\s+)?call\s+i32\s+@dx\.op\.coverage\.i32\(i32\s+91\).*$)");
  std::vector<std::string> out_lines;
  out_lines.reserve(lines.size() + pro.size() + new_md.size() + 16);
  int replaced = 0;
  const std::string phi_old = ", %" + entry_lbl + "]";
  for (size_t i = 0; i < lines.size(); i++) {
    if (trim_tir(lines[i]).rfind("!dx.viewIdState = ", 0) == 0) continue;
    if (lines[i].rfind("declare ", 0) == 0 && lines[i].find("@dx.op.coverage.i32(") != std::string::npos) continue;
    if (i == pro_line) {
      for (const auto &pl : pro) out_lines.push_back(pl);
    }
    if (i >= pro_line && i < end_line && lines[i].find("@dx.op.coverage.i32(") != std::string::npos) {
      std::smatch sm;
      if (std::regex_match(lines[i], sm, cov_re)) {
        out_lines.push_back(sm[1].str() + sm[2].str() + " = add i32 0, %__tir_cov");
        replaced++;
        continue;
      }
    }
    if (!has_cov && i >= pro_line && i < end_line && lines[i].find(" = phi ") != std::string::npos) {
      std::string pl = lines[i];
      size_t pp = 0;
      while ((pp = pl.find(phi_old, pp)) != std::string::npos) {
        pl.replace(pp, phi_old.size(), ", %__tir_live]");
        pp += 14;
      }
      out_lines.push_back(std::move(pl));
      continue;
    }
    out_lines.push_back(lines[i]);
  }
  if (!replaced && !g_tir_allow_no_cov) return 0;
  if (!replaced) replaced = 1;

  std::vector<std::string> types;
  if (!has_handle_ty) types.push_back("%dx.types.Handle = type { i8* }");
  if (!has_resret_i32) types.push_back("%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }");
  if (!has_cbuf_i32) types.push_back("%dx.types.CBufRet.i32 = type { i32, i32, i32, i32 }");
  if (sm66 && !has_resbind) types.push_back("%dx.types.ResBind = type { i32, i32, i32, i8 }");
  if (sm66 && !has_resprops) types.push_back("%dx.types.ResourceProperties = type { i32, i32 }");
  if (!has_raw_ty) types.push_back("%struct.ByteAddressBuffer = type { i32 }");
  if (!has_cb_ty) types.push_back("%D3DMTL_SC_CB = type { [32 x <4 x i32>] }");
  if (!types.empty()) {
    size_t tp = 0;
    for (size_t i = 0; i < out_lines.size(); i++) {
      if (out_lines[i].rfind("define ", 0) == 0) { tp = i; break; }
    }
    out_lines.insert(out_lines.begin() + (ptrdiff_t)tp, types.begin(), types.end());
  }

  std::string a_nw = "#" + std::to_string(++max_attr);
  std::string a_rn = "#" + std::to_string(++max_attr);
  std::string a_ro = "#" + std::to_string(++max_attr);
  std::vector<std::string> decls;
  if (sm66) {
    if (!has_chfb) decls.push_back("declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) " + a_rn);
    if (!has_ah) decls.push_back("declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) " + a_rn);
  } else {
    if (!has_ch) decls.push_back("declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) " + a_rn);
  }
  if (!has_cb_ld) decls.push_back("declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32, %dx.types.Handle, i32) " + a_rn);
  if (sm_minor >= 2) {
    if (!has_rbl) decls.push_back("declare %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32, %dx.types.Handle, i32, i32, i8, i32) " + a_ro);
  } else {
    if (!has_bl) decls.push_back("declare %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32, %dx.types.Handle, i32, i32) " + a_ro);
  }
  if (!has_disc) decls.push_back("declare void @dx.op.discard(i32, i1) " + a_nw);
  if (!has_ld_f32) decls.push_back("declare float @dx.op.loadInput.f32(i32, i32, i32, i8, i32) " + a_rn);
  if (!decls.empty()) {
    size_t pos = out_lines.size();
    for (size_t i = 0; i < out_lines.size(); i++) {
      if (out_lines[i].rfind("attributes ", 0) == 0 || out_lines[i].rfind("!", 0) == 0) { pos = i; break; }
    }
    out_lines.insert(out_lines.begin() + (ptrdiff_t)pos, decls.begin(), decls.end());
    size_t apos = out_lines.size();
    for (size_t i = 0; i < out_lines.size(); i++) {
      if (out_lines[i].rfind("!", 0) == 0) { apos = i; break; }
    }
    out_lines.insert(out_lines.begin() + (ptrdiff_t)apos, "attributes " + a_ro + " = { nounwind readonly }");
    out_lines.insert(out_lines.begin() + (ptrdiff_t)apos, "attributes " + a_rn + " = { nounwind readnone }");
    out_lines.insert(out_lines.begin() + (ptrdiff_t)apos, "attributes " + a_nw + " = { nounwind }");
  }
  if (added_res_root) {
    size_t ep_pos = out_lines.size();
    for (size_t i = 0; i < out_lines.size(); i++) {
      if (out_lines[i].rfind("!dx.entryPoints", 0) == 0) { ep_pos = i; break; }
    }
    out_lines.insert(out_lines.begin() + (ptrdiff_t)ep_pos, "!dx.resources = !{" + new_res_ref + "}");
  }
  for (const auto &nm : new_md) out_lines.push_back(nm);
  ir = join_tir_lines(out_lines);
  return replaced;
}

}

bool dxil_ps_uses_coverage_input(const void *code, size_t size) {
  const auto *p = static_cast<const uint8_t *>(code);
  if (!p || size < 32 || std::memcmp(p, "DXBC", 4) != 0) return false;
  uint32_t parts = 0;
  std::memcpy(&parts, p + 28, 4);
  for (uint32_t i = 0; i < parts && 32 + (size_t)i * 4 + 4 <= size; i++) {
    uint32_t off = 0;
    std::memcpy(&off, p + 32 + i * 4, 4);
    if ((size_t)off + 4 <= size && (std::memcmp(p + off, "SHEX", 4) == 0 || std::memcmp(p + off, "SHDR", 4) == 0)) {
      return true;
    }
  }
  return bc_has_tok_tir(p, size, "SV_Coverage") || bc_has_tok_tir(p, size, "COVERAGE") ||
         bc_has_tok_tir(p, size, "dx.op.coverage") || bc_has_tok_tir(p, size, "coverage");
}

bool dxil_ps_uses_sample_index(const void *code, size_t size) {
  const auto *p = static_cast<const uint8_t *>(code);
  if (!p || size < 32 || std::memcmp(p, "DXBC", 4) != 0) return false;
  return bc_has_tok_tir(p, size, "SV_SampleIndex") || bc_has_tok_tir(p, size, "dx.op.sampleIndex") ||
         bc_has_tok_tir(p, size, "sampleIndex");
}

std::shared_ptr<TirState> tir_make_msaa8_sample_twopass() {
  auto st = std::make_shared<TirState>();
  st->forced_samples = 8u;
  st->sample_freq_twopass = true;
  return st;
}

std::shared_ptr<TirState> tir_build_state(
    Device *d, RootSignature *rs, uint32_t forced_samples,
    MTL4RenderPipelineDescriptor *base_rpd,
    MTL4MeshRenderPipelineDescriptor *base_mpd,
    const void *ps_code, size_t ps_size,
    uint8_t ps_int_rt, const uint8_t ps_rt_kinds[8],
    const d3dmtl_graphics_pso_create *a,
    std::string &error, bool allow_no_cov) {
  if (!d || !rs || !ps_code || !ps_size || (!base_rpd && !base_mpd)) return nullptr;
  id<MTLLibrary> lib = get_tir_library(d);
  if (!lib) return nullptr;

  const void *pp = ps_code;
  size_t pn = ps_size;
  std::vector<uint8_t> ps_dxil, ps_patched;
  if (pn >= 32 && std::memcmp(pp, "DXBC", 4) == 0) {
    bool is_sm5 = false;
    uint32_t parts = 0;
    std::memcpy(&parts, (const uint8_t *)pp + 28, 4);
    for (uint32_t i = 0; i < parts && 32 + (size_t)i * 4 + 4 <= pn; i++) {
      uint32_t off = 0;
      std::memcpy(&off, (const uint8_t *)pp + 32 + i * 4, 4);
      if ((size_t)off + 4 <= pn && (std::memcmp((const uint8_t *)pp + off, "SHEX", 4) == 0 ||
                                    std::memcmp((const uint8_t *)pp + off, "SHDR", 4) == 0)) {
        is_sm5 = true;
        break;
      }
    }
    if (is_sm5) {
      if (!vrs_dxbc_to_dxil(pp, pn, &ps_dxil, error)) return nullptr;
      pp = ps_dxil.data();
      pn = ps_dxil.size();
    }
  }

  int rep = 0;
  g_tir_allow_no_cov = allow_no_cov;
  bool tr_ok = dxil_transform_ir(pp, pn, &ps_patched, &rep, error, rewrite_tir_eval_ps_ir, "D3D12MTL_DUMP_TIR_PS");
  g_tir_allow_no_cov = false;
  if (!tr_ok || rep <= 0) {
    return nullptr;
  }

  uint32_t eval_sc = 1u;
  if (a->num_rts > 0u && a->sample_count > 1u) {
    eval_sc = a->sample_count;
    while (eval_sc > 1u && ![d->mtl supportsTextureSampleCount:eval_sc]) eval_sc >>= 1;
  }

  id<MTLLibrary> evalPsLib = nil;
  NSString *evalPsName = nil;
  Pipeline::SidecarLayout evalLayout{};
  if (!convert_fragment_for_vrs(d, rs, false, ps_patched.data(), ps_patched.size(), &evalPsLib, &evalPsName,
                                &evalLayout, error, ps_int_rt, ~0u, eval_sc, ps_rt_kinds, false)) {
    return nullptr;
  }

  MTL4LibraryFunctionDescriptor *cov_ff = [MTL4LibraryFunctionDescriptor new];
  cov_ff.library = lib;
  cov_ff.name = @"d3d12mtl_tir_cov_fs";

  id<MTLRenderPipelineState> cov_pso = nil;
  const bool is_mesh = (base_mpd != nil);
  if (is_mesh) {
    MTL4MeshRenderPipelineDescriptor *mpd = [base_mpd copy];
    for (uint32_t i = 0; i < D3DMTL_MAX_RTS; i++) {
      mpd.colorAttachments[i].pixelFormat = MTLPixelFormatInvalid;
    }
    mpd.rasterSampleCount = 4;
    mpd.fragmentFunctionDescriptor = cov_ff;
    cov_pso = compile_vrs_mpd(d, mpd, error);
  } else {
    MTL4RenderPipelineDescriptor *rpd = [base_rpd copy];
    for (uint32_t i = 0; i < D3DMTL_MAX_RTS; i++) {
      rpd.colorAttachments[i].pixelFormat = MTLPixelFormatInvalid;
    }
    rpd.rasterSampleCount = 4;
    rpd.fragmentFunctionDescriptor = cov_ff;
    cov_pso = compile_vrs_rpd(d, rpd, error);
  }
  if (!cov_pso) return nullptr;

  MTL4RenderPipelineDescriptor *epd = [MTL4RenderPipelineDescriptor new];
  MTL4LibraryFunctionDescriptor *ev_vf = [MTL4LibraryFunctionDescriptor new];
  ev_vf.library = lib;
  ev_vf.name = @"d3d12mtl_tir_fs_vs";
  MTL4LibraryFunctionDescriptor *ev_ff = [MTL4LibraryFunctionDescriptor new];
  ev_ff.library = evalPsLib;
  ev_ff.name = evalPsName;
  epd.vertexFunctionDescriptor = ev_vf;
  epd.fragmentFunctionDescriptor = ev_ff;
  epd.rasterSampleCount = eval_sc;
  epd.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
  for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++) {
    if (!a->rt_format[i]) continue;
    epd.colorAttachments[i].pixelFormat = (MTLPixelFormat)a->rt_format[i];
    epd.colorAttachments[i].writeMask = (MTLColorWriteMask)a->rt_write_mask[i];
  }
  id<MTLRenderPipelineState> eval_pso = compile_vrs_rpd(d, epd, error);
  if (!eval_pso) return nullptr;

  auto st = std::make_shared<TirState>();
  st->forced_samples = forced_samples;
  st->is_mesh = is_mesh;
  st->cov_pso = cov_pso;
  st->eval_pso = eval_pso;
  st->eval_sc_layout = evalLayout;
  return st;
}

id<MTLBuffer> tir_ensure_cov_buffer(Device *d, uint32_t width, uint32_t height) {
  static std::mutex lock;
  static std::unordered_map<Device *, id<MTLBuffer>> cache;
  const size_t need = std::max<size_t>(256u, ((size_t)width * height * 4u + 255u) & ~255ull);
  id<MTLBuffer> buf = nil;
  bool created = false;
  {
    std::lock_guard<std::mutex> g(lock);
    auto it = cache.find(d);
    if (it != cache.end() && it->second.length >= need) return it->second;
    buf = [d->mtl newBufferWithLength:need options:MTLResourceStorageModePrivate];
    if (buf) {
      d->add(buf);
      cache[d] = buf;
      created = true;
    }
  }
  if (created) d->commit_residency();
  return buf;
}

}
