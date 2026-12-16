#include "depth_bias_emu.hpp"
#include "depth_copy.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace d3d12mtl::backend {

struct DepthBiasEmuState {
  bool is_mesh = false;
  uint32_t fixed_vp = 0u;
  MTL4RenderPipelineDescriptor *rpd = nil;
  MTL4MeshRenderPipelineDescriptor *mpd = nil;
  id<MTLRenderPipelineState> pso = nil;
  std::mutex lock;
};

namespace {

id<MTLLibrary> get_depth_bias_ps_library(Device *d) {
  static std::mutex lock;
  static std::unordered_map<void *, id<MTLLibrary>> cache;
  std::lock_guard<std::mutex> g(lock);
  void *k = (__bridge void *)d->mtl;
  if (auto it = cache.find(k); it != cache.end()) return it->second;
  NSString *src =
      @"#include <metal_stdlib>\n"
      @"using namespace metal;\n"
      @"struct DepthBiasCB {\n"
      @"  float bias;\n"
      @"  float slope;\n"
      @"  float clamp_val;\n"
      @"  float unit;\n"
      @"  uint mode;\n"
      @"  uint vp_count;\n"
      @"  uint fixed_vp;\n"
      @"  uint pad;\n"
      @"  float2 vp_z[16];\n"
      @"};\n"
      @"struct DepthBiasOut { float depth [[depth(any)]]; };\n"
      @"fragment DepthBiasOut d3d12mtl_depth_bias_ps(\n"
      @"    float4 pos [[position]],\n"
      @"    constant DepthBiasCB &cb [[buffer(0)]]) {\n"
      @"  float z = pos.z;\n"
      @"  uint vpi = cb.fixed_vp < cb.vp_count ? cb.fixed_vp : 0u;\n"
      @"  float lo = cb.vp_z[vpi].x;\n"
      @"  float hi = cb.vp_z[vpi].y;\n"
      @"  float s = max(fabs(dfdx(z)), fabs(dfdy(z)));\n"
      @"  float scaled = (cb.slope != 0.0f || isnan(cb.slope)) ? (cb.slope * s) : cb.slope;\n"
      @"  float u = cb.unit;\n"
      @"  if (cb.mode == 2u) {\n"
      @"    float az = fabs(z);\n"
      @"    if (az == 0.0f) {\n"
      @"      u = 0.0f;\n"
      @"    } else {\n"
      @"      uint bits = as_type<uint>(az);\n"
      @"      int expv = int((bits >> 23) & 0xffu) - 127;\n"
      @"      int uexp = expv - 23;\n"
      @"      if (uexp < -126) u = 0.0f;\n"
      @"      else u = as_type<float>(uint(uexp + 127) << 23);\n"
      @"    }\n"
      @"  }\n"
      @"  float val = cb.bias * u + scaled;\n"
      @"  if (cb.clamp_val > 0.0f) {\n"
      @"    val = isnan(val) ? cb.clamp_val : min(cb.clamp_val, val);\n"
      @"  } else if (cb.clamp_val < 0.0f) {\n"
      @"    val = isnan(val) ? cb.clamp_val : max(cb.clamp_val, val);\n"
      @"  }\n"
      @"  float out_z = z + val;\n"
      @"  if (isnan(out_z)) out_z = lo;\n"
      @"  else out_z = min(hi, max(lo, out_z));\n"
      @"  return { out_z };\n"
      @"}\n";
  MTLCompileOptions *opts = [MTLCompileOptions new];
  if (@available(macOS 15.0, *)) {
    opts.mathMode = MTLMathModeSafe;
  }
  NSError *err = nil;
  id<MTLLibrary> lib = [d->mtl newLibraryWithSource:src options:opts error:&err];
  if (!lib) BERR("depth_bias_emu shader compile failed: %s", err ? err.localizedDescription.UTF8String : "unknown");
  if (lib) cache[k] = lib;
  return lib;
}

}

std::shared_ptr<DepthBiasEmuState> depth_bias_make_state(MTL4RenderPipelineDescriptor *rpd, uint32_t fixed_vp) {
  if (!rpd) return nullptr;
  auto st = std::make_shared<DepthBiasEmuState>();
  st->is_mesh = false;
  st->fixed_vp = fixed_vp;
  st->rpd = [rpd copy];
  return st;
}

std::shared_ptr<DepthBiasEmuState> depth_bias_make_mesh_state(MTL4MeshRenderPipelineDescriptor *mpd, uint32_t fixed_vp) {
  if (!mpd) return nullptr;
  auto st = std::make_shared<DepthBiasEmuState>();
  st->is_mesh = true;
  st->fixed_vp = fixed_vp;
  st->mpd = [mpd copy];
  return st;
}

bool depth_bias_needs_emu(Pipeline *p, id<MTLTexture> dsv_tex, uint32_t depth_clip_mode,
                          const d3dmtl_cmd_set_viewports &vps,
                          float db, float dbs, float dbc, uint32_t *out_mode, float *out_unit) {
  if (out_mode) *out_mode = 0u;
  if (out_unit) *out_unit = 0.0f;
  if (!p || !p->db_emu_state || !dsv_tex || !p->depth_stencil_desc.depth_enable) return false;
  const bool has_bias = (db != 0.0f) || std::isnan(db) || (dbs != 0.0f) || std::isnan(dbs);
  if (!has_bias) return false;
  (void)dbc;
  const MTLPixelFormat pf = dsv_tex.pixelFormat;
  if (pf == MTLPixelFormatDepth16Unorm) {
    if (out_mode) *out_mode = 1u;
    if (out_unit) *out_unit = 1.0f / 65535.0f;
    return true;
  }
  if (is_d24_depth_texture(dsv_tex)) {
    if (out_mode) *out_mode = 1u;
    if (out_unit) *out_unit = 1.0f / 16777215.0f;
    return true;
  }
  bool vp_narrow = false;
  const uint32_t vpi = p->db_emu_state->fixed_vp;
  if (vps.count > 0u) {
    const uint32_t idx = vpi < vps.count ? vpi : 0u;
    const float lo = std::min(vps.vp[idx][4], vps.vp[idx][5]);
    const float hi = std::max(vps.vp[idx][4], vps.vp[idx][5]);
    if (lo > 0.0f || hi < 1.0f) vp_narrow = true;
  }
  if (depth_clip_mode == (uint32_t)MTLDepthClipModeClamp || vp_narrow || !std::isfinite(dbs) || !std::isfinite(db)) {
    if (out_mode) *out_mode = 2u;
    if (out_unit) *out_unit = 0.0f;
    return true;
  }
  return false;
}

id<MTLRenderPipelineState> depth_bias_get_or_compile_pso(Device *d, Pipeline *p) {
  if (!d || !p || !p->db_emu_state) return nil;
  auto &st = *p->db_emu_state;
  std::lock_guard<std::mutex> g(st.lock);
  if (st.pso) return st.pso;
  id<MTLLibrary> lib = get_depth_bias_ps_library(d);
  if (!lib) return nil;
  MTL4LibraryFunctionDescriptor *ff = [MTL4LibraryFunctionDescriptor new];
  ff.library = lib;
  ff.name = @"d3d12mtl_depth_bias_ps";
  NSError *err = nil;
  if (st.is_mesh && st.mpd) {
    MTL4MeshRenderPipelineDescriptor *mpd = [st.mpd copy];
    mpd.fragmentFunctionDescriptor = ff;
    st.pso = [d->compiler newRenderPipelineStateWithDescriptor:mpd compilerTaskOptions:nil error:&err];
  } else if (!st.is_mesh && st.rpd) {
    MTL4RenderPipelineDescriptor *rpd = [st.rpd copy];
    rpd.fragmentFunctionDescriptor = ff;
    st.pso = [d->compiler newRenderPipelineStateWithDescriptor:rpd compilerTaskOptions:nil error:&err];
  }
  if (!st.pso) BERR("depth_bias_emu PSO compile failed: %s", err ? err.localizedDescription.UTF8String : "unknown");
  return st.pso;
}

void depth_bias_fill_cb(DepthBiasEmuCB *cb, Pipeline *p, const d3dmtl_cmd_set_viewports &vps,
                        float db, float dbs, float dbc, uint32_t mode, float unit) {
  std::memset(cb, 0, sizeof(*cb));
  cb->bias = db;
  cb->slope = dbs;
  cb->clamp_val = dbc;
  cb->unit = unit;
  cb->mode = mode;
  uint32_t n = std::min<uint32_t>(vps.count, D3DMTL_MAX_VIEWPORTS);
  if (n == 0u) {
    cb->vp_count = 1u;
    cb->vp_z[0][0] = 0.0f;
    cb->vp_z[0][1] = 1.0f;
  } else {
    cb->vp_count = n;
    for (uint32_t i = 0; i < n; i++) {
      cb->vp_z[i][0] = std::min(vps.vp[i][4], vps.vp[i][5]);
      cb->vp_z[i][1] = std::max(vps.vp[i][4], vps.vp[i][5]);
    }
  }
  cb->fixed_vp = (p && p->db_emu_state) ? p->db_emu_state->fixed_vp : 0u;
}

}
