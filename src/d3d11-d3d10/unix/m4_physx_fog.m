#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <os/lock.h>

#include "m4_physx_fog.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  float time_sec;
  float dt;
  float strength;
  float aspect;
  uint32_t full_w;
  uint32_t full_h;
  uint32_t half_w;
  uint32_t half_h;
  uint32_t fluid_w;
  uint32_t fluid_h;
  uint32_t reset_fluid;
  uint32_t pad;
} M4FogParams;

typedef struct {
  const void *dev;
  MTLPixelFormat fmt;
  id<MTLRenderPipelineState> pso;
} M4FogCompEntry;

static os_unfair_lock g_fog_lock = OS_UNFAIR_LOCK_INIT;
static id<MTLDevice> g_fog_dev = nil;
static id<MTLComputePipelineState> g_pso_stats = nil;
static id<MTLComputePipelineState> g_pso_advect = nil;
static id<MTLComputePipelineState> g_pso_ray = nil;
static id<MTLLibrary> g_fog_lib = nil;
static M4FogCompEntry g_comp_cache[8];
static int g_comp_cache_n = 0;

static id<MTL4ArgumentTable> g_tbl_stats[4] = {nil, nil, nil, nil};
static id<MTL4ArgumentTable> g_tbl_advect[4] = {nil, nil, nil, nil};
static id<MTL4ArgumentTable> g_tbl_ray[4] = {nil, nil, nil, nil};
static id<MTL4ArgumentTable> g_tbl_comp[4] = {nil, nil, nil, nil};

static id<MTLBuffer> g_stats_buf = nil;
static id<MTLBuffer> g_params_ring[4] = {nil, nil, nil, nil};
static uint32_t g_ring_idx = 0;

static id<MTLTexture> g_vel[2] = {nil, nil};
static id<MTLTexture> g_wake[2] = {nil, nil};
static id<MTLTexture> g_prev_depth[2] = {nil, nil};
static id<MTLTexture> g_fog_tex = nil;
static id<MTLTexture> g_half_depth = nil;
static uint32_t g_half_w = 0, g_half_h = 0;
static uint32_t g_ping = 0;
static bool g_fluid_inited = false;
static double g_t0 = 0.0;
static double g_prev_t = 0.0;
static uint64_t g_frame_count = 0;

static id<MTLTexture> g_tracked_depth = nil;
static uint32_t g_tracked_w = 0, g_tracked_h = 0;
static uint64_t g_depth_frame_gen = 0;
static uint64_t g_last_applied_gen = 0;

static _Atomic bool g_fog_active = true;
static _Atomic bool g_prev_hotkey = false;
static _Atomic double g_last_toggle_t = 0.0;

static const uint32_t kFluidW = 160u;
static const uint32_t kFluidH = 90u;

static NSString *const kPhysxFogShaderSrc =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct FogParams {\n"
     "  float time_sec;\n"
     "  float dt;\n"
     "  float strength;\n"
     "  float aspect;\n"
     "  uint full_w;\n"
     "  uint full_h;\n"
     "  uint half_w;\n"
     "  uint half_h;\n"
     "  uint fluid_w;\n"
     "  uint fluid_h;\n"
     "  uint reset_fluid;\n"
     "  uint pad;\n"
     "};\n"
     "struct FogStats {\n"
     "  float is_rev_z;\n"
     "  float scene_valid;\n"
     "  float smooth_blend;\n"
     "  float near_ref;\n"
     "};\n"
     "static inline float rel_depth(float d, float rev_z, float near_ref) {\n"
     "  float near_d = rev_z > 0.5 ? d : (1.0 - d);\n"
     "  return clamp(near_ref / max(near_d, 1e-6), 0.05, 8.0);\n"
     "}\n"
     "static inline float hash31(float3 p) {\n"
     "  p = fract(p * 0.1031);\n"
     "  p += dot(p, p.yzx + 33.33);\n"
     "  return fract((p.x + p.y) * p.z);\n"
     "}\n"
     "static inline float noise3(float3 x) {\n"
     "  float3 i = floor(x);\n"
     "  float3 f = fract(x);\n"
     "  f = f * f * (3.0 - 2.0 * f);\n"
     "  float n000 = hash31(i + float3(0,0,0));\n"
     "  float n100 = hash31(i + float3(1,0,0));\n"
     "  float n010 = hash31(i + float3(0,1,0));\n"
     "  float n110 = hash31(i + float3(1,1,0));\n"
     "  float n001 = hash31(i + float3(0,0,1));\n"
     "  float n101 = hash31(i + float3(1,0,1));\n"
     "  float n011 = hash31(i + float3(0,1,1));\n"
     "  float n111 = hash31(i + float3(1,1,1));\n"
     "  float nx00 = mix(n000, n100, f.x);\n"
     "  float nx10 = mix(n010, n110, f.x);\n"
     "  float nx01 = mix(n001, n101, f.x);\n"
     "  float nx11 = mix(n011, n111, f.x);\n"
     "  float nxy0 = mix(nx00, nx10, f.y);\n"
     "  float nxy1 = mix(nx01, nx11, f.y);\n"
     "  return mix(nxy0, nxy1, f.z);\n"
     "}\n"
     "static inline float fbm3(float3 p) {\n"
     "  float v = 0.0;\n"
     "  v += 0.56 * noise3(p);\n"
     "  p = p * 2.07 + float3(13.7, 7.1, 19.3);\n"
     "  v += 0.29 * noise3(p);\n"
     "  p = p * 2.03 + float3(5.3, 17.9, 11.1);\n"
     "  v += 0.15 * noise3(p);\n"
     "  return clamp((v - 0.30) / 0.40, 0.0, 1.0);\n"
     "}\n"
     "static inline float ign(uint2 p, float t) {\n"
     "  float2 q = float2(p) + fract(t * 60.0) * 5.588238;\n"
     "  return fract(52.9829189 * fract(dot(q, float2(0.06711056, 0.00583715))));\n"
     "}\n"
     "kernel void fog_stats(depth2d<float, access::sample> depth_tex [[texture(0)]],\n"
     "                      device FogStats *stats [[buffer(0)]],\n"
     "                      constant FogParams &p [[buffer(1)]],\n"
     "                      uint tid [[thread_index_in_threadgroup]]) {\n"
     "  constexpr sampler s_near(address::clamp_to_edge, filter::nearest);\n"
     "  threadgroup float s_val[144];\n"
     "  threadgroup uint s_ok[144];\n"
     "  uint gx = tid % 16u;\n"
     "  uint gy = tid / 16u;\n"
     "  float2 uv = (float2(gx, gy) + 0.5) / float2(16.0, 9.0);\n"
     "  float d = depth_tex.sample(s_near, uv);\n"
     "  uint ok = (d > 1e-6 && d < 0.999999 && isfinite(d)) ? 1u : 0u;\n"
     "  s_val[tid] = d;\n"
     "  s_ok[tid] = ok;\n"
     "  threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "  if (tid == 0u) {\n"
     "    uint cnt = 0u;\n"
     "    float dmin = 1.0, dmax = 0.0;\n"
     "    float top_sum = 0.0, bot_sum = 0.0;\n"
     "    uint top_n = 0u, bot_n = 0u;\n"
     "    for (uint i = 0u; i < 144u; i++) {\n"
     "      if (s_ok[i] != 0u) {\n"
     "        float v = s_val[i];\n"
     "        cnt++;\n"
     "        dmin = min(dmin, v);\n"
     "        dmax = max(dmax, v);\n"
     "        uint r = i / 16u;\n"
     "        if (r <= 2u) { top_sum += v; top_n++; }\n"
     "        if (r >= 5u) { bot_sum += v; bot_n++; }\n"
     "      }\n"
     "    }\n"
     "    float prev_rev = stats->is_rev_z;\n"
     "    float prev_blend = stats->smooth_blend;\n"
     "    float prev_ref = stats->near_ref > 1e-6 ? stats->near_ref : 0.015;\n"
     "    float valid = (cnt >= 16u && (dmax - dmin) > 1e-5) ? 1.0 : 0.0;\n"
     "    float rev = prev_rev;\n"
     "    if (valid > 0.5 && top_n > 4u && bot_n > 4u) {\n"
     "      float at = top_sum / float(top_n);\n"
     "      float ab = bot_sum / float(bot_n);\n"
     "      if (ab > at + 1e-5) rev = 1.0;\n"
     "      else if (at > ab + 1e-5) rev = 0.0;\n"
     "    }\n"
     "    float ref_sum = 0.0;\n"
     "    uint ref_n = 0u;\n"
     "    if (valid > 0.5) {\n"
     "      for (uint i = 64u; i < 144u; i++) {\n"
     "        if (s_ok[i] != 0u) {\n"
     "          float nd = rev > 0.5 ? s_val[i] : (1.0 - s_val[i]);\n"
     "          if (nd > 1e-5 && nd < 0.99) { ref_sum += log(nd); ref_n++; }\n"
     "        }\n"
     "      }\n"
     "    }\n"
     "    float target_ref = (ref_n > 8u) ? clamp(exp(ref_sum / float(ref_n)), 0.0002, 0.25) : prev_ref;\n"
     "    float nref = (p.reset_fluid != 0u) ? target_ref : mix(prev_ref, target_ref, 0.08);\n"
     "    float rate = valid > 0.5 ? 0.16 : 0.38;\n"
     "    float blend = (p.reset_fluid != 0u) ? valid : mix(prev_blend, valid, rate);\n"
     "    stats->is_rev_z = rev;\n"
     "    stats->scene_valid = valid;\n"
     "    stats->smooth_blend = clamp(blend, 0.0, 1.0);\n"
     "    stats->near_ref = nref;\n"
     "  }\n"
     "}\n"
     "kernel void fog_advect(depth2d<float, access::sample> depth_tex [[texture(0)]],\n"
     "                       texture2d<float, access::sample> prev_vel [[texture(1)]],\n"
     "                       texture2d<float, access::sample> prev_wake [[texture(2)]],\n"
     "                       texture2d<float, access::sample> prev_z [[texture(3)]],\n"
     "                       texture2d<float, access::write> out_vel [[texture(4)]],\n"
     "                       texture2d<float, access::write> out_wake [[texture(5)]],\n"
     "                       texture2d<float, access::write> out_z [[texture(6)]],\n"
     "                       device const FogStats *stats [[buffer(0)]],\n"
     "                       constant FogParams &p [[buffer(1)]],\n"
     "                       uint2 gid [[thread_position_in_grid]]) {\n"
     "  if (gid.x >= p.fluid_w || gid.y >= p.fluid_h) return;\n"
     "  constexpr sampler s_near(address::clamp_to_edge, filter::nearest);\n"
     "  constexpr sampler s_lin(address::clamp_to_edge, filter::linear);\n"
     "  float2 inv = 1.0 / float2(p.fluid_w, p.fluid_h);\n"
     "  float2 uv = (float2(gid) + 0.5) * inv;\n"
     "  float rev = stats->is_rev_z;\n"
     "  float nref = stats->near_ref;\n"
     "  float zc = rel_depth(depth_tex.sample(s_near, uv), rev, nref);\n"
     "  out_z.write(float4(zc, 0.0, 0.0, 1.0), gid);\n"
     "  if (p.reset_fluid != 0u || stats->smooth_blend < 0.01) {\n"
     "    out_vel.write(float4(0.0), gid);\n"
     "    out_wake.write(float4(0.0), gid);\n"
     "    return;\n"
     "  }\n"
     "  float zl = rel_depth(depth_tex.sample(s_near, uv - float2(inv.x, 0.0)), rev, nref);\n"
     "  float zr = rel_depth(depth_tex.sample(s_near, uv + float2(inv.x, 0.0)), rev, nref);\n"
     "  float zu = rel_depth(depth_tex.sample(s_near, uv - float2(0.0, inv.y)), rev, nref);\n"
     "  float zd = rel_depth(depth_tex.sample(s_near, uv + float2(0.0, inv.y)), rev, nref);\n"
     "  float zp = prev_z.sample(s_lin, uv).x;\n"
     "  float dz = zp - zc;\n"
     "  float2 v_here = prev_vel.sample(s_lin, uv).xy;\n"
     "  float2 bt_uv = clamp(uv - v_here * p.dt * 0.25, float2(0.002), float2(0.998));\n"
     "  float2 v = prev_vel.sample(s_lin, bt_uv).xy * 0.945;\n"
     "  float w = prev_wake.sample(s_lin, bt_uv).x * 0.962;\n"
     "  float2 vL = prev_vel.sample(s_lin, uv - float2(inv.x, 0.0)).xy;\n"
     "  float2 vR = prev_vel.sample(s_lin, uv + float2(inv.x, 0.0)).xy;\n"
     "  float2 vU = prev_vel.sample(s_lin, uv - float2(0.0, inv.y)).xy;\n"
     "  float2 vD = prev_vel.sample(s_lin, uv + float2(0.0, inv.y)).xy;\n"
     "  float curl = (vR.y - vL.y) - (vD.x - vU.x);\n"
     "  v += float2(-v.y, v.x) * clamp(curl * 0.45, -0.45, 0.45) * p.dt * 9.0;\n"
     "  float min_z = min(zc, zp);\n"
     "  float adz = abs(dz);\n"
     "  if (adz > 0.045 && adz < 3.5 && min_z < 2.2) {\n"
     "    float2 gz = float2(zr - zl, zd - zu);\n"
     "    float glen = length(gz);\n"
     "    if (glen > 0.015) {\n"
     "      float2 dir = gz / glen;\n"
     "      float2 swirl = float2(-dir.y, dir.x);\n"
     "      float mag = clamp(adz * 1.4, 0.0, 1.35) * smoothstep(2.2, 0.35, min_z);\n"
     "      float sign_s = dz >= 0.0 ? 1.0 : -1.0;\n"
     "      v += (dir * 0.65 * sign_s + swirl * 0.65) * mag;\n"
     "      w = min(1.8, w + mag * 0.75);\n"
     "    }\n"
     "  }\n"
     "  v = clamp(v, float2(-2.4), float2(2.4));\n"
     "  out_vel.write(float4(v, 0.0, 1.0), gid);\n"
     "  out_wake.write(float4(w, 0.0, 0.0, 1.0), gid);\n"
     "}\n"
     "kernel void fog_raymarch(depth2d<float, access::sample> depth_tex [[texture(0)]],\n"
     "                         texture2d<float, access::sample> color_tex [[texture(1)]],\n"
     "                         texture2d<float, access::sample> vel_tex [[texture(2)]],\n"
     "                         texture2d<float, access::sample> wake_tex [[texture(3)]],\n"
     "                         texture2d<float, access::write> out_fog [[texture(4)]],\n"
     "                         texture2d<float, access::write> out_hdepth [[texture(5)]],\n"
     "                         device const FogStats *stats [[buffer(0)]],\n"
     "                         constant FogParams &p [[buffer(1)]],\n"
     "                         uint2 gid [[thread_position_in_grid]]) {\n"
     "  if (gid.x >= p.half_w || gid.y >= p.half_h) return;\n"
     "  constexpr sampler s_near(address::clamp_to_edge, filter::nearest);\n"
     "  constexpr sampler s_lin(address::clamp_to_edge, filter::linear);\n"
     "  float2 uv = (float2(gid) + 0.5) / float2(p.half_w, p.half_h);\n"
     "  float rev = stats->is_rev_z;\n"
     "  float nref = stats->near_ref;\n"
     "  float z_scene = rel_depth(depth_tex.sample(s_near, uv), rev, nref);\n"
     "  out_hdepth.write(float4(z_scene, 0.0, 0.0, 1.0), gid);\n"
     "  float blend = stats->smooth_blend * p.strength;\n"
     "  float hud_fade = smoothstep(0.18, 0.36, uv.y);\n"
     "  if (blend < 0.002 || hud_fade < 0.002 || z_scene < 0.36) {\n"
     "    out_fog.write(float4(0.0), gid);\n"
     "    return;\n"
     "  }\n"
     "  float2 vel = vel_tex.sample(s_lin, uv).xy;\n"
     "  float wake = wake_tex.sample(s_lin, uv).x;\n"
     "  float z0 = 0.34;\n"
     "  float z1 = min(z_scene, 3.8);\n"
     "  float span = max(0.0, z1 - z0);\n"
     "  if (span < 0.06) {\n"
     "    out_fog.write(float4(0.0), gid);\n"
     "    return;\n"
     "  }\n"
     "  float ndc_x = uv.x * 2.0 - 1.0;\n"
     "  float ndc_y = 1.0 - uv.y * 2.0;\n"
     "  float trans = 1.0;\n"
     "  float lit_acc = 0.0;\n"
     "  float t = p.time_sec;\n"
     "  float ground_bank = smoothstep(0.32, 0.78, uv.y);\n"
     "  float rising_plume = smoothstep(0.20, 0.60, uv.y);\n"
     "  float ds = span / 5.0;\n"
     "  for (int i = 0; i < 5; i++) {\n"
     "    float f = (float(i) + 0.5) / 5.0;\n"
     "    float zs = z0 + f * span;\n"
     "    float z_env = smoothstep(0.36, 0.92, zs) * (1.0 - smoothstep(2.3, 3.8, zs));\n"
     "    if (z_env < 0.01) continue;\n"
     "    float3 wp = float3(ndc_x * zs * p.aspect * 2.5, ndc_y * zs * 2.5, zs * 2.6);\n"
     "    float3 q = wp * 1.08 + float3(t * 0.42 - vel.x * 2.1, -t * 0.20 - vel.y * 2.1, t * 0.14);\n"
     "    float3 warp = float3(noise3(q * 0.95), noise3(q * 0.95 + float3(5.2, 1.3, 2.8)), noise3(q * 0.95 + float3(1.7, 9.2, 4.1))) - 0.5;\n"
     "    float3 qw = q + warp * 2.05;\n"
     "    float n = fbm3(qw);\n"
     "    float tendril = fbm3(qw * 2.1 + float3(-t * 0.48, t * 0.36, t * 0.18));\n"
     "    float billow = pow(smoothstep(0.36, 0.80, n + wake * 0.18), 1.35);\n"
     "    float wisps = pow(smoothstep(0.42, 0.84, tendril + wake * 0.14), 1.45);\n"
     "    float cloud = billow * 0.78 + wisps * 0.62;\n"
     "    float h_mask = mix(ground_bank, rising_plume, clamp(wake * 0.75 + wisps * 0.45, 0.0, 1.0));\n"
     "    float d_loc = cloud * h_mask * z_env * (1.0 + wake * 1.15) * hud_fade;\n"
     "    if (d_loc > 0.005) {\n"
     "      float n_up = noise3(qw * 1.15 + float3(0.24, 0.55, -0.10));\n"
     "      float rim = clamp(0.76 + (n - n_up) * 2.35 + wisps * 0.25 + (1.0 - f) * 0.14, 0.38, 1.55);\n"
     "      float step_a = 1.0 - exp(-d_loc * ds * 1.18 * blend);\n"
     "      lit_acc += trans * step_a * rim;\n"
     "      trans *= (1.0 - step_a);\n"
     "      if (trans < 0.22) break;\n"
     "    }\n"
     "  }\n"
     "  float alpha = clamp(1.0 - trans, 0.0, 0.72 * clamp(p.strength, 0.2, 1.8));\n"
     "  if (alpha < 0.004) {\n"
     "    out_fog.write(float4(0.0), gid);\n"
     "    return;\n"
     "  }\n"
     "  float2 off = float2(0.028, 0.038);\n"
     "  float3 c0 = color_tex.sample(s_lin, clamp(uv + float2(0.0, -0.055), 0.01, 0.99)).rgb;\n"
     "  float3 c1 = color_tex.sample(s_lin, clamp(uv + float2(-off.x, -off.y), 0.01, 0.99)).rgb;\n"
     "  float3 c2 = color_tex.sample(s_lin, clamp(uv + float2(off.x, -off.y), 0.01, 0.99)).rgb;\n"
     "  float3 amb = (c0 * 0.44 + c1 * 0.28 + c2 * 0.28);\n"
     "  float luma = dot(amb, float3(0.299, 0.587, 0.114));\n"
     "  float3 gotham = float3(0.78, 0.86, 0.97);\n"
     "  float3 fog_col = mix(gotham * (0.48 + luma * 0.78), amb * 1.28 + float3(0.18, 0.22, 0.28), 0.34);\n"
     "  float light_norm = clamp(lit_acc / max(alpha, 0.001), 0.52, 1.48);\n"
     "  fog_col *= light_norm;\n"
     "  fog_col = min(fog_col, float3(0.97));\n"
     "  out_fog.write(float4(fog_col * alpha, alpha), gid);\n"
     "}\n"
     "struct VOut {\n"
     "  float4 pos [[position]];\n"
     "  float2 uv;\n"
     "};\n"
     "vertex VOut fog_comp_vs(uint vid [[vertex_id]]) {\n"
     "  float2 p = float2((vid == 1u) ? 3.0 : -1.0, (vid == 2u) ? -3.0 : 1.0);\n"
     "  VOut o;\n"
     "  o.pos = float4(p, 0.0, 1.0);\n"
     "  o.uv = float2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);\n"
     "  return o;\n"
     "}\n"
     "fragment float4 fog_comp_fs(VOut in [[stage_in]],\n"
     "                            texture2d<float, access::sample> fog_tex [[texture(0)]],\n"
     "                            texture2d<float, access::sample> half_z [[texture(1)]],\n"
     "                            depth2d<float, access::sample> depth_tex [[texture(2)]],\n"
     "                            device const FogStats *stats [[buffer(0)]]) {\n"
     "  constexpr sampler s_near(address::clamp_to_edge, filter::nearest);\n"
     "  constexpr sampler s_lin(address::clamp_to_edge, filter::linear);\n"
     "  if (stats->smooth_blend < 0.002) return float4(0.0);\n"
     "  float zc = rel_depth(depth_tex.sample(s_near, in.uv), stats->is_rev_z, stats->near_ref);\n"
     "  float2 ts = 1.0 / float2(fog_tex.get_width(), fog_tex.get_height());\n"
     "  float2 offs[5] = { float2(0.0, 0.0), float2(-1.0, -1.0), float2(1.0, -1.0), float2(-1.0, 1.0), float2(1.0, 1.0) };\n"
     "  float wts[5] = { 0.36, 0.16, 0.16, 0.16, 0.16 };\n"
     "  float4 acc = float4(0.0);\n"
     "  float wsum = 0.0;\n"
     "  for (int i = 0; i < 5; i++) {\n"
     "    float2 suv = clamp(in.uv + offs[i] * ts, float2(0.001), float2(0.999));\n"
     "    float zh = half_z.sample(s_near, suv).x;\n"
     "    float w = wts[i] / (0.04 + abs(zc - zh) * 2.5);\n"
     "    acc += fog_tex.sample(s_lin, suv) * w;\n"
     "    wsum += w;\n"
     "  }\n"
     "  return acc / max(wsum, 0.0001);\n"
     "}\n";

bool
m4_physx_fog_enabled(void) {
  static int cached = -1;
  if (__builtin_expect(cached < 0, 0)) {
    const char *e = getenv("TESSERA_PHYSX_FOG");
    cached = (e && e[0] != '\0' && e[0] != '0') ? 1 : 0;
  }
  return cached != 0;
}

static bool
m4_physx_fog_debug(void) {
  static int cached = -1;
  if (__builtin_expect(cached < 0, 0)) {
    const char *e = getenv("TESSERA_PHYSX_FOG_DEBUG");
    cached = (e && e[0] != '\0' && e[0] != '0') ? 1 : 0;
  }
  return cached != 0;
}

static float
m4_physx_fog_strength(void) {
  static float cached = -1.0f;
  if (__builtin_expect(cached < 0.0f, 0)) {
    const char *e = getenv("TESSERA_PHYSX_FOG_STRENGTH");
    float v = (e && e[0]) ? strtof(e, NULL) : 1.0f;
    if (!(v > 0.05f && v <= 3.0f)) v = 1.0f;
    cached = v;
  }
  return cached;
}

static bool
m4_physx_fog_is_depth_fmt(MTLPixelFormat fmt) {
  return fmt == MTLPixelFormatDepth32Float ||
         fmt == MTLPixelFormatDepth32Float_Stencil8 ||
         fmt == MTLPixelFormatDepth24Unorm_Stencil8 ||
         fmt == MTLPixelFormatDepth16Unorm;
}

bool
m4_physx_fog_should_make_depth_readable(const MTLTextureDescriptor *desc) {
  if (!m4_physx_fog_enabled() || !desc) return false;
  if (desc.textureType != MTLTextureType2D || desc.sampleCount != 1) return false;
  if (!m4_physx_fog_is_depth_fmt(desc.pixelFormat)) return false;
  if (desc.width < 640 || desc.height < 360) return false;
  return (desc.width * 10u) > (desc.height * 11u);
}

void
m4_physx_fog_track_depth(id<MTLTexture> depth_tex, MTLStoreAction store_action) {
  if (!m4_physx_fog_enabled() || !depth_tex) return;
  if (store_action == MTLStoreActionDontCare) return;
  if (depth_tex.textureType != MTLTextureType2D || depth_tex.sampleCount != 1) return;
  if (!(depth_tex.usage & MTLTextureUsageShaderRead)) return;
  if (!m4_physx_fog_is_depth_fmt(depth_tex.pixelFormat)) return;
  uint32_t w = (uint32_t)depth_tex.width;
  uint32_t h = (uint32_t)depth_tex.height;
  if (w < 640u || h < 360u || (w * 10u) <= (h * 11u)) return;

  os_unfair_lock_lock(&g_fog_lock);
  if (!g_tracked_depth || g_last_applied_gen == g_depth_frame_gen ||
      (uint64_t)w * h >= (uint64_t)g_tracked_w * g_tracked_h) {
    if (g_tracked_depth != depth_tex) {
      [g_tracked_depth release];
      g_tracked_depth = [depth_tex retain];
    }
    g_tracked_w = w;
    g_tracked_h = h;
    g_depth_frame_gen++;
  }
  os_unfair_lock_unlock(&g_fog_lock);
}

static void
m4_physx_fog_poll_hotkey(void) {
  bool opt = CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x3A) ||
             CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x3D);
  bool key_f = CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x03);
  bool ctrl = CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x3B) ||
              CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x3E);
  bool cmd = CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x37) ||
             CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x36);
  bool down = opt && key_f && !ctrl && !cmd;
  bool prev = atomic_exchange_explicit(&g_prev_hotkey, down, memory_order_acq_rel);
  if (down && !prev) {
    double now = CACurrentMediaTime();
    double last = atomic_load_explicit(&g_last_toggle_t, memory_order_relaxed);
    if (now - last > 0.35) {
      atomic_store_explicit(&g_last_toggle_t, now, memory_order_relaxed);
      bool cur = atomic_load_explicit(&g_fog_active, memory_order_acquire);
      atomic_store_explicit(&g_fog_active, !cur, memory_order_release);
      fprintf(stderr, "tessera: physx-fog %s\n", !cur ? "ON" : "OFF");
    }
  }
}

static id<MTLTexture>
m4_fog_new_tex(id<MTLDevice> dev, MTLPixelFormat fmt, uint32_t w, uint32_t h) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
  d.storageMode = MTLStorageModePrivate;
  d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  return [dev newTextureWithDescriptor:d];
}

static bool
m4_fog_ensure_device(id<MTLDevice> dev, uint32_t full_w, uint32_t full_h) {
  if (g_fog_dev != dev || !g_pso_stats || !g_pso_advect || !g_pso_ray) {
    [g_pso_stats release]; g_pso_stats = nil;
    [g_pso_advect release]; g_pso_advect = nil;
    [g_pso_ray release]; g_pso_ray = nil;
    [g_fog_lib release]; g_fog_lib = nil;
    for (int i = 0; i < g_comp_cache_n; i++) [g_comp_cache[i].pso release];
    g_comp_cache_n = 0;
    for (int i = 0; i < 4; i++) {
      [g_tbl_stats[i] release]; g_tbl_stats[i] = nil;
      [g_tbl_advect[i] release]; g_tbl_advect[i] = nil;
      [g_tbl_ray[i] release]; g_tbl_ray[i] = nil;
      [g_tbl_comp[i] release]; g_tbl_comp[i] = nil;
      [g_params_ring[i] release]; g_params_ring[i] = nil;
    }
    [g_stats_buf release]; g_stats_buf = nil;
    for (int i = 0; i < 2; i++) {
      [g_vel[i] release]; g_vel[i] = nil;
      [g_wake[i] release]; g_wake[i] = nil;
      [g_prev_depth[i] release]; g_prev_depth[i] = nil;
    }
    [g_fog_tex release]; g_fog_tex = nil;
    [g_half_depth release]; g_half_depth = nil;
    g_half_w = g_half_h = 0;
    g_fluid_inited = false;

    NSError *err = nil;
    MTL4CompilerDescriptor *cd = [[MTL4CompilerDescriptor alloc] init];
    id<MTL4Compiler> comp = [dev newCompilerWithDescriptor:cd error:&err];
    [cd release];
    if (!comp) return false;
    MTL4LibraryDescriptor *ld = [[MTL4LibraryDescriptor alloc] init];
    ld.source = kPhysxFogShaderSrc;
    id<MTLLibrary> lib = [comp newLibraryWithDescriptor:ld error:&err];
    [ld release];
    [comp release];
    if (!lib) {
      fprintf(stderr, "tessera: physx-fog shader compile failed: %s\n",
              err ? [[err localizedDescription] UTF8String] : "unknown");
      return false;
    }

    id<MTLFunction> f0 = [lib newFunctionWithName:@"fog_stats"];
    id<MTLFunction> f1 = [lib newFunctionWithName:@"fog_advect"];
    id<MTLFunction> f2 = [lib newFunctionWithName:@"fog_raymarch"];
    id<MTLComputePipelineState> p0 = f0 ? [dev newComputePipelineStateWithFunction:f0 error:&err] : nil;
    id<MTLComputePipelineState> p1 = f1 ? [dev newComputePipelineStateWithFunction:f1 error:&err] : nil;
    id<MTLComputePipelineState> p2 = f2 ? [dev newComputePipelineStateWithFunction:f2 error:&err] : nil;
    [f0 release]; [f1 release]; [f2 release];
    if (!p0 || !p1 || !p2) {
      [p0 release]; [p1 release]; [p2 release]; [lib release];
      return false;
    }

    MTL4ArgumentTableDescriptor *td = [[MTL4ArgumentTableDescriptor alloc] init];
    td.maxBufferBindCount = 2;
    td.maxTextureBindCount = 8;
    td.maxSamplerStateBindCount = 0;
    for (int i = 0; i < 4; i++) {
      g_tbl_stats[i] = [dev newArgumentTableWithDescriptor:td error:&err];
      g_tbl_advect[i] = [dev newArgumentTableWithDescriptor:td error:&err];
      g_tbl_ray[i] = [dev newArgumentTableWithDescriptor:td error:&err];
      g_tbl_comp[i] = [dev newArgumentTableWithDescriptor:td error:&err];
    }
    [td release];

    g_stats_buf = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    if (g_stats_buf) {
      float *sf = (float *)[g_stats_buf contents];
      sf[0] = 0.0f; sf[1] = 0.0f; sf[2] = 0.0f; sf[3] = 0.015f;
    }
    for (int i = 0; i < 4; i++)
      g_params_ring[i] = [dev newBufferWithLength:sizeof(M4FogParams) options:MTLResourceStorageModeShared];
    for (int i = 0; i < 2; i++) {
      g_vel[i] = m4_fog_new_tex(dev, MTLPixelFormatRG16Float, kFluidW, kFluidH);
      g_wake[i] = m4_fog_new_tex(dev, MTLPixelFormatR16Float, kFluidW, kFluidH);
      g_prev_depth[i] = m4_fog_new_tex(dev, MTLPixelFormatR16Float, kFluidW, kFluidH);
    }

    g_fog_dev = dev;
    g_fog_lib = lib;
    g_pso_stats = p0;
    g_pso_advect = p1;
    g_pso_ray = p2;
  }

  uint32_t hw = (full_w + 1u) >> 1;
  uint32_t hh = (full_h + 1u) >> 1;
  if (hw < 64u) hw = 64u;
  if (hh < 64u) hh = 64u;
  if (!g_fog_tex || !g_half_depth || g_half_w != hw || g_half_h != hh) {
    [g_fog_tex release];
    [g_half_depth release];
    g_fog_tex = m4_fog_new_tex(dev, MTLPixelFormatRGBA16Float, hw, hh);
    g_half_depth = m4_fog_new_tex(dev, MTLPixelFormatR16Float, hw, hh);
    g_half_w = hw;
    g_half_h = hh;
  }

  return g_pso_stats && g_pso_advect && g_pso_ray && g_tbl_stats[0] && g_tbl_advect[0] &&
         g_tbl_ray[0] && g_tbl_comp[0] && g_stats_buf && g_params_ring[0] &&
         g_vel[0] && g_vel[1] && g_wake[0] && g_wake[1] && g_prev_depth[0] && g_prev_depth[1] &&
         g_fog_tex && g_half_depth;
}

static id<MTLRenderPipelineState>
m4_fog_get_comp_pso(id<MTLDevice> dev, MTLPixelFormat fmt) {
  for (int i = 0; i < g_comp_cache_n; i++) {
    if (g_comp_cache[i].dev == (const void *)dev && g_comp_cache[i].fmt == fmt)
      return g_comp_cache[i].pso;
  }
  if (!g_fog_lib) return nil;
  NSError *err = nil;
  MTL4CompilerDescriptor *cd = [[MTL4CompilerDescriptor alloc] init];
  id<MTL4Compiler> comp = [dev newCompilerWithDescriptor:cd error:&err];
  [cd release];
  if (!comp) return nil;
  MTL4LibraryFunctionDescriptor *vf = [[MTL4LibraryFunctionDescriptor alloc] init];
  vf.library = g_fog_lib; vf.name = @"fog_comp_vs";
  MTL4LibraryFunctionDescriptor *ff = [[MTL4LibraryFunctionDescriptor alloc] init];
  ff.library = g_fog_lib; ff.name = @"fog_comp_fs";
  MTL4RenderPipelineDescriptor *rpd = [[MTL4RenderPipelineDescriptor alloc] init];
  rpd.vertexFunctionDescriptor = vf;
  rpd.fragmentFunctionDescriptor = ff;
  rpd.colorAttachments[0].pixelFormat = fmt;
  rpd.colorAttachments[0].blendingState = MTL4BlendStateEnabled;
  rpd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
  rpd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
  rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
  rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
  rpd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
  rpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
  id<MTLRenderPipelineState> pso = [comp newRenderPipelineStateWithDescriptor:rpd compilerTaskOptions:nil error:&err];
  [rpd release]; [vf release]; [ff release]; [comp release];
  if (pso && g_comp_cache_n < 8) {
    g_comp_cache[g_comp_cache_n++] = (M4FogCompEntry){(const void *)dev, fmt, pso};
  }
  return pso;
}

void
m4_physx_fog_apply(id<MTLDevice> dev, id<MTL4CommandBuffer> cb, id<MTLTexture> dst,
                   M4PhysxFogUseResFn use_res, id cb_ctx) {
  if (!m4_physx_fog_enabled() || !dev || !cb || !dst) return;
  if (!(dst.usage & MTLTextureUsageShaderRead) || !(dst.usage & MTLTextureUsageRenderTarget)) return;
  uint32_t w = (uint32_t)dst.width;
  uint32_t h = (uint32_t)dst.height;
  if (w < 640u || h < 360u) return;

  m4_physx_fog_poll_hotkey();
  if (!atomic_load_explicit(&g_fog_active, memory_order_acquire)) return;

  os_unfair_lock_lock(&g_fog_lock);
  id<MTLTexture> depth_tex = g_tracked_depth ? [g_tracked_depth retain] : nil;
  bool has_fresh_depth = (depth_tex != nil && g_depth_frame_gen != g_last_applied_gen);
  g_last_applied_gen = g_depth_frame_gen;
  if (!has_fresh_depth) {
    g_fluid_inited = false;
    if (g_stats_buf) {
      float *sf = (float *)[g_stats_buf contents];
      sf[1] = 0.0f;
      sf[2] = 0.0f;
    }
    os_unfair_lock_unlock(&g_fog_lock);
    [depth_tex release];
    return;
  }

  if (!m4_fog_ensure_device(dev, w, h)) {
    os_unfair_lock_unlock(&g_fog_lock);
    [depth_tex release];
    return;
  }

  id<MTLRenderPipelineState> comp_pso = m4_fog_get_comp_pso(dev, dst.pixelFormat);
  if (!comp_pso) {
    os_unfair_lock_unlock(&g_fog_lock);
    [depth_tex release];
    return;
  }

  if (m4_physx_fog_debug() && ((g_frame_count % 120u) == 60u)) {
    const float *sf = (const float *)[g_stats_buf contents];
    fprintf(stderr, "tessera: physx-fog depth=%ux%u fmt=%lu rev=%.0f valid=%.0f blend=%.2f nref=%.5f\n",
            (unsigned)depth_tex.width, (unsigned)depth_tex.height, (unsigned long)depth_tex.pixelFormat,
            sf[0], sf[1], sf[2], sf[3]);
  }
  g_frame_count++;

  double now = CACurrentMediaTime();
  if (g_t0 == 0.0) g_t0 = now;
  float dt = (g_prev_t > 0.0) ? (float)(now - g_prev_t) : (1.0f / 60.0f);
  if (dt < 0.001f || dt > 0.1f) dt = 1.0f / 60.0f;
  g_prev_t = now;

  uint32_t ridx = g_ring_idx++ & 3u;
  id<MTLBuffer> pbuf = g_params_ring[ridx];
  M4FogParams *pm = (M4FogParams *)[pbuf contents];
  pm->time_sec = (float)(now - g_t0);
  pm->dt = dt;
  pm->strength = m4_physx_fog_strength();
  pm->aspect = (float)w / (float)h;
  pm->full_w = w;
  pm->full_h = h;
  pm->half_w = g_half_w;
  pm->half_h = g_half_h;
  pm->fluid_w = kFluidW;
  pm->fluid_h = kFluidH;
  pm->reset_fluid = g_fluid_inited ? 0u : 1u;
  pm->pad = 0u;
  g_fluid_inited = true;

  uint32_t src_i = g_ping;
  uint32_t dst_i = src_i ^ 1u;
  g_ping = dst_i;

  if (use_res) {
    use_res(cb_ctx, depth_tex);
    use_res(cb_ctx, dst);
    use_res(cb_ctx, g_stats_buf);
    use_res(cb_ctx, pbuf);
    use_res(cb_ctx, g_vel[src_i]);
    use_res(cb_ctx, g_vel[dst_i]);
    use_res(cb_ctx, g_wake[src_i]);
    use_res(cb_ctx, g_wake[dst_i]);
    use_res(cb_ctx, g_prev_depth[src_i]);
    use_res(cb_ctx, g_prev_depth[dst_i]);
    use_res(cb_ctx, g_fog_tex);
    use_res(cb_ctx, g_half_depth);
  }

  id<MTL4ArgumentTable> t_stats = g_tbl_stats[ridx];
  id<MTL4ArgumentTable> t_advect = g_tbl_advect[ridx];
  id<MTL4ArgumentTable> t_ray = g_tbl_ray[ridx];
  id<MTL4ArgumentTable> t_comp = g_tbl_comp[ridx];

  [t_stats setTexture:[depth_tex gpuResourceID] atIndex:0];
  [t_stats setAddress:[g_stats_buf gpuAddress] atIndex:0];
  [t_stats setAddress:[pbuf gpuAddress] atIndex:1];

  [t_advect setTexture:[depth_tex gpuResourceID] atIndex:0];
  [t_advect setTexture:[g_vel[src_i] gpuResourceID] atIndex:1];
  [t_advect setTexture:[g_wake[src_i] gpuResourceID] atIndex:2];
  [t_advect setTexture:[g_prev_depth[src_i] gpuResourceID] atIndex:3];
  [t_advect setTexture:[g_vel[dst_i] gpuResourceID] atIndex:4];
  [t_advect setTexture:[g_wake[dst_i] gpuResourceID] atIndex:5];
  [t_advect setTexture:[g_prev_depth[dst_i] gpuResourceID] atIndex:6];
  [t_advect setAddress:[g_stats_buf gpuAddress] atIndex:0];
  [t_advect setAddress:[pbuf gpuAddress] atIndex:1];

  [t_ray setTexture:[depth_tex gpuResourceID] atIndex:0];
  [t_ray setTexture:[dst gpuResourceID] atIndex:1];
  [t_ray setTexture:[g_vel[dst_i] gpuResourceID] atIndex:2];
  [t_ray setTexture:[g_wake[dst_i] gpuResourceID] atIndex:3];
  [t_ray setTexture:[g_fog_tex gpuResourceID] atIndex:4];
  [t_ray setTexture:[g_half_depth gpuResourceID] atIndex:5];
  [t_ray setAddress:[g_stats_buf gpuAddress] atIndex:0];
  [t_ray setAddress:[pbuf gpuAddress] atIndex:1];

  [t_comp setTexture:[g_fog_tex gpuResourceID] atIndex:0];
  [t_comp setTexture:[g_half_depth gpuResourceID] atIndex:1];
  [t_comp setTexture:[depth_tex gpuResourceID] atIndex:2];
  [t_comp setAddress:[g_stats_buf gpuAddress] atIndex:0];

  id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
  if (ce) {
    [ce barrierAfterQueueStages:MTLStageFragment | MTLStageDispatch | MTLStageBlit
                    beforeStages:MTLStageDispatch
               visibilityOptions:MTL4VisibilityOptionDevice];
    [ce setComputePipelineState:g_pso_stats];
    [ce setArgumentTable:t_stats];
    [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(144, 1, 1)];

    [ce barrierAfterEncoderStages:MTLStageDispatch
              beforeEncoderStages:MTLStageDispatch
                visibilityOptions:MTL4VisibilityOptionDevice];
    [ce setComputePipelineState:g_pso_advect];
    [ce setArgumentTable:t_advect];
    [ce dispatchThreadgroups:MTLSizeMake((kFluidW + 15u) / 16u, (kFluidH + 9u) / 10u, 1)
       threadsPerThreadgroup:MTLSizeMake(16, 10, 1)];

    [ce barrierAfterEncoderStages:MTLStageDispatch
              beforeEncoderStages:MTLStageDispatch
                visibilityOptions:MTL4VisibilityOptionDevice];
    [ce setComputePipelineState:g_pso_ray];
    [ce setArgumentTable:t_ray];
    [ce dispatchThreadgroups:MTLSizeMake((g_half_w + 7u) / 8u, (g_half_h + 7u) / 8u, 1)
       threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [ce endEncoding];
  }

  MTL4RenderPassDescriptor *rp = [[MTL4RenderPassDescriptor alloc] init];
  rp.colorAttachments[0].texture = dst;
  rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTL4RenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
  [rp release];
  if (re) {
    [re barrierAfterQueueStages:MTLStageDispatch
                   beforeStages:MTLStageFragment
              visibilityOptions:MTL4VisibilityOptionDevice];
    [re setRenderPipelineState:comp_pso];
    [re setArgumentTable:t_comp atStages:MTLRenderStageFragment];
    [re setViewport:(MTLViewport){0.0, 0.0, (double)w, (double)h, 0.0, 1.0}];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];
  }

  os_unfair_lock_unlock(&g_fog_lock);
  [depth_tex release];
}
