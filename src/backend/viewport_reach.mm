#include "viewport_reach.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <regex>
#include <string>
#include <unordered_map>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_transform_ir(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err,
                       int (*rw)(std::string &, std::string &), const char *dump_env);
bool vrs_dxbc_to_dxil(const void *dxbc, size_t size, std::vector<uint8_t> *out, std::string &error);
bool convert_vertex_for_vp_reach(Device *d, RootSignature *rs, const void *code, size_t size,
                                 uint32_t topo_class, id<MTLLibrary> __strong *out_lib,
                                 NSString *__strong *out_name, std::string &error);
id<MTLRenderPipelineState> compile_vrs_rpd(Device *d, MTL4RenderPipelineDescriptor *rpd, std::string &error);

struct ViewportReachState {
  MTL4RenderPipelineDescriptor *rpd = nil;
  RootSignature *rs = nullptr;
  std::vector<uint8_t> vs_src;
  uint32_t topo_class = 3u;
  std::unordered_map<uint64_t, id<MTLRenderPipelineState>> cache;
  std::mutex lock;
};

namespace {

thread_local ViewportReachParams g_vpr_params;

std::string f32_hex(float f) {
  double d = (double)f;
  uint64_t bits = 0;
  std::memcpy(&bits, &d, 8);
  char buf[32];
  std::snprintf(buf, sizeof(buf), "0x%016llx", (unsigned long long)bits);
  return buf;
}

uint64_t hash_vpr_params(float sx, float bx, float sy, float by) {
  uint32_t u[4];
  std::memcpy(&u[0], &sx, 4);
  std::memcpy(&u[1], &bx, 4);
  std::memcpy(&u[2], &sy, 4);
  std::memcpy(&u[3], &by, 4);
  uint64_t h = 14695981039346656037ull;
  for (uint32_t v : u) {
    h ^= v;
    h *= 1099511628211ull;
  }
  return h ? h : 1ull;
}

int rewrite_vs_vp_remap_ir(std::string &ir, std::string &) {
  const ViewportReachParams P = g_vpr_params;
  std::vector<std::string> lines;
  size_t a = 0;
  while (a <= ir.size()) {
    size_t b = ir.find('\n', a);
    if (b == std::string::npos) b = ir.size();
    std::string line(ir, a, b - a);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    lines.push_back(std::move(line));
    if (b == ir.size()) break;
    a = b + 1;
  }

  std::unordered_map<int, std::string> md;
  static const std::regex md_re(R"(^!(\d+)\s*=\s*!\{(.*)\}\s*$)");
  int ep_node = -1;
  static const std::regex ep_re(R"(^!dx\.entryPoints\s*=\s*!\{!(\d+)\})");
  for (const auto &l : lines) {
    std::smatch m;
    if (ep_node < 0 && l.rfind("!dx.entryPoints", 0) == 0 && std::regex_search(l, m, ep_re)) {
      ep_node = std::atoi(m[1].str().c_str());
    } else if (!l.empty() && l[0] == '!' && std::regex_match(l, m, md_re)) {
      md[std::atoi(m[1].str().c_str())] = m[2].str();
    }
  }

  int sv_pos_sig = -1;
  auto extract_refs = [](const std::string &body) {
    std::vector<int> refs;
    static const std::regex ref_re(R"(!(\d+))");
    auto it = std::sregex_iterator(body.begin(), body.end(), ref_re);
    auto end = std::sregex_iterator();
    for (; it != end; ++it) refs.push_back(std::atoi((*it)[1].str().c_str()));
    return refs;
  };
  if (ep_node >= 0 && md.count(ep_node)) {
    auto ep_refs = extract_refs(md[ep_node]);
    if (!ep_refs.empty() && md.count(ep_refs[0])) {
      std::string sig_body = md[ep_refs[0]];
      std::vector<std::string> parts;
      size_t p = 0;
      while (p <= sig_body.size()) {
        size_t c = sig_body.find(',', p);
        if (c == std::string::npos) c = sig_body.size();
        parts.push_back(sig_body.substr(p, c - p));
        if (c == sig_body.size()) break;
        p = c + 1;
      }
      if (parts.size() >= 2) {
        auto out_refs = extract_refs(parts[1]);
        if (!out_refs.empty() && md.count(out_refs[0])) {
          auto elem_refs = extract_refs(md[out_refs[0]]);
          static const std::regex pos_re(R"(^\s*i32\s+(\d+),\s*!"SV_Position",\s*i8\s+9,\s*i8\s+3,)");
          for (int eid : elem_refs) {
            auto it = md.find(eid);
            std::smatch m;
            if (it != md.end() && std::regex_search(it->second, m, pos_re)) {
              sv_pos_sig = std::atoi(m[1].str().c_str());
              break;
            }
          }
        }
      }
    }
  }
  if (sv_pos_sig < 0) return 0;

  static const std::regex st_re(
      R"(^(\s*)(?:tail\s+)?call\s+void\s+@dx\.op\.storeOutput\.f32\(i32\s+5,\s*i32\s+(\d+),\s*i32\s+([^,]+),\s*i8\s+([0123]),\s*float\s+([^)]+)\)(.*)$)");
  const bool need_x = (P.sx != 1.0f || P.bx != 0.0f);
  const bool need_y = (P.sy != 1.0f || P.by != 0.0f);
  const bool need_w = (P.bx != 0.0f || P.by != 0.0f);
  if (!need_x && !need_y) return 0;

  std::vector<std::string> out;
  out.reserve(lines.size() + 32);
  int count = 0;
  int uid = 0;
  struct PendingStore {
    bool valid = false;
    std::string ind, sig, row, val, tail;
  };
  PendingStore px, py;
  std::string last_w;

  auto emit_axis = [&](const PendingStore &ps, int col, float s, float b, const std::string &wval) {
    std::string cur = ps.val;
    if (s != 1.0f) {
      std::string t = "%__vpr_s" + std::to_string(++uid);
      out.push_back(ps.ind + t + " = fmul float " + cur + ", " + f32_hex(s));
      cur = t;
    }
    if (b != 0.0f && !wval.empty()) {
      std::string bw = "%__vpr_bw" + std::to_string(++uid);
      std::string ad = "%__vpr_ad" + std::to_string(++uid);
      out.push_back(ps.ind + bw + " = fmul float " + wval + ", " + f32_hex(b));
      out.push_back(ps.ind + ad + " = fadd float " + cur + ", " + bw);
      cur = ad;
    }
    out.push_back(ps.ind + "call void @dx.op.storeOutput.f32(i32 5, i32 " + ps.sig + ", i32 " + ps.row +
                  ", i8 " + std::to_string(col) + ", float " + cur + ")" + ps.tail);
    count++;
  };

  for (const auto &l : lines) {
    if (!l.empty() && (l.back() == ':' || l == "}")) {
      if (px.valid) { emit_axis(px, 0, P.sx, P.bx, last_w); px.valid = false; }
      if (py.valid) { emit_axis(py, 1, P.sy, P.by, last_w); py.valid = false; }
      last_w.clear();
    }
    std::smatch m;
    if (l.find("@dx.op.storeOutput.f32(") != std::string::npos && std::regex_match(l, m, st_re) &&
        std::atoi(m[2].str().c_str()) == sv_pos_sig) {
      const int col = std::atoi(m[4].str().c_str());
      if (col == 0 && need_x) {
        PendingStore ps{true, m[1].str(), m[2].str(), m[3].str(), m[5].str(), m[6].str()};
        if (need_w && last_w.empty()) { px = ps; continue; }
        emit_axis(ps, 0, P.sx, P.bx, last_w);
        continue;
      }
      if (col == 1 && need_y) {
        PendingStore ps{true, m[1].str(), m[2].str(), m[3].str(), m[5].str(), m[6].str()};
        if (need_w && last_w.empty()) { py = ps; continue; }
        emit_axis(ps, 1, P.sy, P.by, last_w);
        continue;
      }
      if (col == 3) {
        last_w = m[5].str();
        if (px.valid) { emit_axis(px, 0, P.sx, P.bx, last_w); px.valid = false; }
        if (py.valid) { emit_axis(py, 1, P.sy, P.by, last_w); py.valid = false; }
        out.push_back(l);
        continue;
      }
    }
    if (l.find("ret void") != std::string::npos || l.find("br ") != std::string::npos) {
      if (px.valid) { emit_axis(px, 0, P.sx, P.bx, last_w); px.valid = false; }
      if (py.valid) { emit_axis(py, 1, P.sy, P.by, last_w); py.valid = false; }
    }
    out.push_back(l);
  }
  if (!count) return 0;

  size_t total = 0;
  for (const auto &l : out) total += l.size() + 1;
  std::string joined;
  joined.reserve(total);
  for (size_t i = 0; i < out.size(); i++) {
    joined += out[i];
    if (i + 1 < out.size()) joined.push_back('\n');
  }
  ir.swap(joined);
  return count;
}

}

std::shared_ptr<ViewportReachState> viewport_reach_make_state(
    MTL4RenderPipelineDescriptor *rpd, RootSignature *rs,
    const void *vs_src, size_t vs_size, uint32_t topo_class) {
  if (!rpd || !rs || !vs_src || !vs_size) return nullptr;
  auto st = std::make_shared<ViewportReachState>();
  st->rpd = [rpd copy];
  st->rs = rs;
  const auto *b = static_cast<const uint8_t *>(vs_src);
  st->vs_src.assign(b, b + vs_size);
  st->topo_class = topo_class;
  return st;
}

bool viewport_reach_compute(Pipeline *p, const d3dmtl_cmd_set_viewports &vps,
                            uint32_t rt_w, uint32_t rt_h, ViewportReachParams *out) {
  if (!p || !p->vp_reach_state || vps.count != 1u || !out) return false;
  const float *v = vps.vp[0];
  if (v[2] <= 0.0f || v[3] <= 0.0f) return false;
  const bool extreme =
      (v[2] > 16384.0f || v[3] > 16384.0f || v[0] < -16384.0f || v[1] < -16384.0f ||
       (v[0] + v[2]) > 16384.0f || (v[1] + v[3]) > 16384.0f);
  if (extreme && rt_w > 0u && rt_h > 0u) {
    const double vx = (double)v[0], vy = (double)v[1], vw = (double)v[2], vh = (double)v[3];
    const double rw = (double)rt_w, rh = (double)rt_h;
    if (vx + vw <= 0.0 || vy + vh <= 0.0 || vx >= rw || vy >= rh) return false;
    out->sx = (float)(vw / rw);
    out->bx = (float)((2.0 * vx + vw - rw) / rw);
    out->sy = (float)(vh / rh);
    out->by = (float)((rh - 2.0 * vy - vh) / rh);
    out->mtl_x = 0.0;
    out->mtl_y = 0.0;
    out->mtl_w = rw;
    out->mtl_h = rh;
    out->key = hash_vpr_params(out->sx, out->bx, out->sy, out->by);
    return true;
  }
  if (v[3] >= 2048.0f && v[3] <= 8192.0f && v[2] * 8.0f <= v[3]) {
    out->sx = 1.0f;
    out->bx = 0.0f;
    out->sy = 0.5f;
    out->by = 0.0f;
    out->mtl_x = (double)v[0];
    out->mtl_y = (double)v[1] - (double)v[3] * 0.5;
    out->mtl_w = (double)v[2];
    out->mtl_h = (double)v[3] * 2.0;
    out->key = hash_vpr_params(out->sx, out->bx, out->sy, out->by);
    return true;
  }
  return false;
}

id<MTLRenderPipelineState> viewport_reach_get_or_compile_pso(
    Device *d, Pipeline *p, const ViewportReachParams &params) {
  if (!d || !p || !p->vp_reach_state || !params.key) return nil;
  auto &st = *p->vp_reach_state;
  std::lock_guard<std::mutex> g(st.lock);
  if (auto it = st.cache.find(params.key); it != st.cache.end()) return it->second;
  if (st.cache.size() >= 64u || st.vs_src.empty() || !st.rs || !st.rpd) return nil;

  const void *sp = st.vs_src.data();
  size_t sn = st.vs_src.size();
  std::vector<uint8_t> dxil_buf, patched_buf;
  std::string err;
  if (sn >= 32 && std::memcmp(sp, "DXBC", 4) == 0) {
    bool is_sm5 = false;
    uint32_t parts = 0;
    std::memcpy(&parts, (const uint8_t *)sp + 28, 4);
    for (uint32_t i = 0; i < parts && 32 + (size_t)i * 4 + 4 <= sn; i++) {
      uint32_t off = 0;
      std::memcpy(&off, (const uint8_t *)sp + 32 + i * 4, 4);
      if ((size_t)off + 4 <= sn && (std::memcmp((const uint8_t *)sp + off, "SHEX", 4) == 0 ||
                                    std::memcmp((const uint8_t *)sp + off, "SHDR", 4) == 0)) {
        is_sm5 = true;
        break;
      }
    }
    if (is_sm5) {
      if (!vrs_dxbc_to_dxil(sp, sn, &dxil_buf, err)) { st.cache[params.key] = nil; return nil; }
      sp = dxil_buf.data();
      sn = dxil_buf.size();
    }
  }

  g_vpr_params = params;
  int rep = 0;
  if (!dxil_transform_ir(sp, sn, &patched_buf, &rep, err, rewrite_vs_vp_remap_ir, "D3D12MTL_DUMP_VPR_IR") || rep <= 0) {
    st.cache[params.key] = nil;
    return nil;
  }
  id<MTLLibrary> vsLib = nil;
  NSString *vsName = nil;
  if (!convert_vertex_for_vp_reach(d, st.rs, patched_buf.data(), patched_buf.size(), st.topo_class, &vsLib, &vsName, err)) {
    st.cache[params.key] = nil;
    return nil;
  }
  MTL4RenderPipelineDescriptor *rpd = [st.rpd copy];
  MTL4LibraryFunctionDescriptor *vf = [MTL4LibraryFunctionDescriptor new];
  vf.library = vsLib;
  vf.name = vsName;
  rpd.vertexFunctionDescriptor = vf;
  id<MTLRenderPipelineState> pso = compile_vrs_rpd(d, rpd, err);
  st.cache[params.key] = pso;
  return pso;
}

}
