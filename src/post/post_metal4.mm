#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <IOKit/ps/IOPSKeys.h>
#import <IOKit/ps/IOPowerSources.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include "anr_runtime.hpp"
#include "dxm_fg_next.hpp"
#include "tessera_post.h"
#include "../common/hud_common.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <strings.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

namespace tessera_post_internal {

static bool post_log_on() {
  static const bool on = [] {
    const char *v = getenv("TESSERA_POST_LOG");
    if (!v) v = getenv("TESSERA_VK_LOG");
    return v && atoi(v) != 0;
  }();
  return on;
}

#define BLOG(fmt, ...)                                                            \
  do {                                                                            \
    if (tessera_post_internal::post_log_on())                                     \
      fprintf(stderr, "[tessera-post] " fmt "\n", ##__VA_ARGS__);                 \
  } while (0)
#define BERR(fmt, ...) fprintf(stderr, "[tessera-post] ERR: " fmt "\n", ##__VA_ARGS__)

struct Queue {
  id<MTL4CommandQueue> mtl = nil;
};

struct Device {
  id<MTLDevice> mtl = nil;
  id<MTL4Compiler> compiler = nil;
  id<MTLResidencySet> residency = nil;
  std::mutex res_lock;
  std::unordered_set<const void *> tracked;
  bool dirty = false;

  void add(id<MTLAllocation> a) {
    if (!a || !residency) return;
    std::lock_guard<std::mutex> g(res_lock);
    const void *k = (__bridge const void *)a;
    if (tracked.insert(k).second) {
      [residency addAllocation:a];
      dirty = true;
    }
  }
  void remove(id<MTLAllocation> a) {
    if (!a || !residency) return;
    std::lock_guard<std::mutex> g(res_lock);
    const void *k = (__bridge const void *)a;
    if (tracked.erase(k)) {
      [residency removeAllocation:a];
      dirty = true;
    }
  }
  void commit_residency() {
    if (!residency) return;
    std::lock_guard<std::mutex> g(res_lock);
    if (dirty) {
      [residency commit];
      dirty = false;
    }
  }
};

inline void device_bury(Device *d, id<MTLAllocation> a) {
  if (d && a) d->remove(a);
}

struct PostAaParams {
  float strength;
  float crisp;
  uint32_t pad[2];
};

NSString *const kPostPresentSource = @R"(
#include <metal_stdlib>
using namespace metal;
struct V { float4 pos [[position]]; };
vertex V present_vs(uint vid [[vertex_id]]) {
  float2 uv = float2((vid << 1) & 2, vid & 2);
  V v;
  v.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
  return v;
}
fragment float4 present_fs(V in [[stage_in]], texture2d<float> src [[texture(0)]]) {
  uint2 p = min(uint2(in.pos.xy), uint2(src.get_width() - 1, src.get_height() - 1));
  return src.read(p);
}
struct PqEdrParams { float headroom; float ref_nits; float tonemap; float src_peak_nits; };
static inline float pq_encode_nits(float nits) {
  float y = clamp(nits * (1.0f / 10000.0f), 0.0f, 1.0f);
  float p = pow(y, 2610.0f / 16384.0f);
  return pow((3424.0f / 4096.0f + (2413.0f / 128.0f) * p) / (1.0f + (2392.0f / 128.0f) * p), 2523.0f / 32.0f);
}
static inline float pq_decode_nits(float pq) {
  float p = pow(clamp(pq, 0.0f, 1.0f), 32.0f / 2523.0f);
  float num = max(p - (3424.0f / 4096.0f), 0.0f);
  float den = max((2413.0f / 128.0f) - (2392.0f / 128.0f) * p, 1e-6f);
  return 10000.0f * pow(num / den, 16384.0f / 2610.0f);
}
fragment float4 present_pq_edr_fs(V in [[stage_in]], texture2d<float> src [[texture(0)]],
                                  constant PqEdrParams &P [[buffer(0)]]) {
  uint2 pos = min(uint2(in.pos.xy), uint2(src.get_width() - 1, src.get_height() - 1));
  float4 s = src.read(pos);
  float3 pq = clamp(s.rgb, 0.0f, 1.0f);
  float3 p = pow(pq, float3(32.0f / 2523.0f));
  float3 num = max(p - (3424.0f / 4096.0f), 0.0f);
  float3 den = max((2413.0f / 128.0f) - (2392.0f / 128.0f) * p, 1e-6f);
  float3 nits = 10000.0f * pow(num / den, float3(16384.0f / 2610.0f));
  float H = clamp(P.headroom, 1.0f, 16.0f);
  float ref = max(P.ref_nits, 1.0f);
  // V1: ITU-R BT.2390-10 Hermite EETF in PQ domain.
  if (P.tonemap > 0.5f) {
    float peak_src = clamp(P.src_peak_nits > 1.0f ? P.src_peak_nits : 1000.0f, ref, 10000.0f);
    float peak_dst = clamp(H * ref, 80.0f, 10000.0f);
    float E1_lin = max(nits.r, max(nits.g, nits.b));
    if (peak_src > peak_dst && E1_lin > 1e-4f) {
      float pq_src_max = max(pq_encode_nits(peak_src), 1e-5f);
      float maxLum = clamp(pq_encode_nits(peak_dst) / pq_src_max, 0.05f, 1.0f);
      float E1 = clamp(pq_encode_nits(E1_lin) / pq_src_max, 0.0f, 1.0f);
      float KS = 1.5f * maxLum - 0.5f;
      if (E1 > KS) {
        float b = clamp((E1 - KS) / max(1.0f - KS, 1e-5f), 0.0f, 1.0f);
        float b2 = b * b, b3 = b2 * b;
        float E2 = (2.0f * b3 - 3.0f * b2 + 1.0f) * KS + (b3 - 2.0f * b2 + b) * (1.0f - KS) + (-2.0f * b3 + 3.0f * b2) * maxLum;
        float E2_lin = pq_decode_nits(E2 * pq_src_max);
        nits *= (E2_lin / E1_lin);
      }
    }
  }
  float3 c2020 = nits * (1.0f / ref);
  float3 cp3 = float3(
       1.34357825f * c2020.r - 0.28217967f * c2020.g - 0.06139858f * c2020.b,
      -0.06529745f * c2020.r + 1.07578792f * c2020.g - 0.01049047f * c2020.b,
       0.00282179f * c2020.r - 0.01959849f * c2020.g + 1.01677671f * c2020.b);
  cp3 = select(cp3, float3(0.0f), !isfinite(cp3));
  return float4(clamp(cp3, -H, P.tonemap > 0.5f ? H : 16.0f), 1.0f);
}
)";

NSString *const kPostFlowFgSource = @R"(
#include <metal_stdlib>
using namespace metal;
struct FlowP { uint radius, has_init, enc; float lambda; };
inline float luma(float3 c) { return dot(c, float3(0.299f, 0.587f, 0.114f)); }
kernel void flow_luma(texture2d<float, access::read> src [[texture(0)]],
                      texture2d<float, access::write> dst [[texture(1)]],
                      constant FlowP &p [[buffer(0)]], uint2 g [[thread_position_in_grid]]) {
  if (g.x >= dst.get_width() || g.y >= dst.get_height()) return;
  const uint2 hi = uint2(src.get_width() - 1, src.get_height() - 1);
  float s = 0;
  for (uint y = 0; y < 4; y++)
    for (uint x = 0; x < 4; x++) {
      float3 c = src.read(min(g * 4u + uint2(x, y), hi)).rgb;
      c = select(c, float3(0), !isfinite(c));
      if (p.enc == 0u) c = c / (1.f + c);
      s += luma(clamp(c, 0.f, 1.f));
    }
  dst.write(float4(s / 16.f), g);
}
kernel void flow_down(texture2d<float, access::read> src [[texture(0)]],
                      texture2d<float, access::write> dst [[texture(1)]],
                      uint2 g [[thread_position_in_grid]]) {
  if (g.x >= dst.get_width() || g.y >= dst.get_height()) return;
  const uint2 hi = uint2(src.get_width() - 1, src.get_height() - 1);
  float s = src.read(min(g * 2u, hi)).x + src.read(min(g * 2u + uint2(1, 0), hi)).x +
            src.read(min(g * 2u + uint2(0, 1), hi)).x + src.read(min(g * 2u + uint2(1, 1), hi)).x;
  dst.write(float4(s * 0.25f), g);
}
kernel void flow_search(texture2d<float, access::read> cur [[texture(0)]],
                        texture2d<float, access::read> prev [[texture(1)]],
                        texture2d<float, access::read> init [[texture(2)]],
                        texture2d<float, access::write> out [[texture(3)]],
                        constant FlowP &p [[buffer(0)]], uint2 g [[thread_position_in_grid]]) {
  const int2 sz = int2(cur.get_width(), cur.get_height());
  if (int(g.x) >= sz.x || int(g.y) >= sz.y) return;
  int2 base = int2(0);
  if (p.has_init != 0u) {
    const uint2 ih = uint2(init.get_width() - 1, init.get_height() - 1);
    base = int2(round(init.read(min(g / 2u, ih)).xy * 2.f));
  }
  float c[9];
  for (int k = 0; k < 9; k++)
    c[k] = cur.read(uint2(clamp(int2(g) + int2(k % 3 - 1, k / 3 - 1), int2(0), sz - 1))).x;
  const int r = int(p.radius);
  float best = INFINITY;
  int2 bd = base;
  for (int dy = -r; dy <= r; dy++)
    for (int dx = -r; dx <= r; dx++) {
      const int2 d = base + int2(dx, dy);
      float cost = p.lambda * float(abs(d.x) + abs(d.y));
      for (int k = 0; k < 9; k++)
        cost += abs(c[k] - prev.read(uint2(clamp(int2(g) + d + int2(k % 3 - 1, k / 3 - 1), int2(0), sz - 1))).x);
      if (cost < best) { best = cost; bd = d; }
    }
  out.write(float4(float2(bd), 0, 0), g);
}
inline float3 pq_encode_scrgb(float3 linear) {
  float3 y = max(linear, 0.0f) * (80.0f / 10000.0f);
  float3 p = pow(clamp(y, 0.0f, 1.0f), float3(2610.0f / 16384.0f));
  return pow((3424.0f / 4096.0f + (2413.0f / 128.0f) * p) / (1.0f + (2392.0f / 128.0f) * p),
             float3(2523.0f / 32.0f));
}
inline float3 pq_decode_scrgb(float3 code) {
  float3 p = pow(clamp(code, 0.0f, 1.0f), float3(32.0f / 2523.0f));
  return pow(max(p - 3424.0f / 4096.0f, 0.0f) / max(2413.0f / 128.0f - (2392.0f / 128.0f) * p, 1e-7f),
             float3(16384.0f / 2610.0f)) * (10000.0f / 80.0f);
}
kernel void fg_prep_inputs(texture2d<float, access::read> src [[texture(0)]],
                           texture2d<float, access::read> mv_low [[texture(1)]],
                           texture2d<float, access::write> color_out [[texture(2)]],
                           texture2d<float, access::write> depth_out [[texture(3)]],
                           texture2d<float, access::write> mv_out [[texture(4)]],
                           constant FlowP &p [[buffer(0)]],
                           uint2 g [[thread_position_in_grid]]) {
  if (g.x >= color_out.get_width() || g.y >= color_out.get_height()) return;
  uint2 sp = min(g, uint2(src.get_width() - 1, src.get_height() - 1));
  float4 c = src.read(sp);
  // GAP-D-02: DxmFgRuntime operates in perceptual space; encode scRGB linear -> PQ on import.
  if (p.has_init != 0u) c.rgb = pq_encode_scrgb(select(c.rgb, float3(0.0f), !isfinite(c.rgb)));
  color_out.write(c, g);
  depth_out.write(float4(0.5f, 0.f, 0.f, 0.f), g);
  uint2 mp = min(g / 4u, uint2(mv_low.get_width() - 1, mv_low.get_height() - 1));
  float2 mv = mv_low.read(mp).xy;
  mv_out.write(float4(mv * 4.0f, 0.f, 0.f), g);
}
kernel void fg_pq_to_scrgb(texture2d<float, access::read> src [[texture(0)]],
                           texture2d<float, access::write> dst [[texture(1)]],
                           uint2 g [[thread_position_in_grid]]) {
  if (g.x >= dst.get_width() || g.y >= dst.get_height()) return;
  float4 c = src.read(g);
  dst.write(float4(pq_decode_scrgb(c.rgb), c.a), g);
}
)";

NSString *const kPostFxaaSource = @R"(
#include <metal_stdlib>
using namespace metal;
struct PostAaParams { float strength; float crisp; uint2 pad; };
static inline float3 aa_sanitize(float3 c) {
  return select(float3(0.0f), max(c, float3(0.0f)), isfinite(c));
}
static inline float aa_luma(float3 c, bool hdr) {
  float y = dot(aa_sanitize(c), float3(0.299f, 0.587f, 0.114f));
  return hdr ? y / (1.0f + y) : y;
}
static inline float3 aa_rd(texture2d<float, access::sample> src, uint2 gid, int dx, int dy, int W, int H) {
  return aa_sanitize(src.read(uint2(clamp((int)gid.x + dx, 0, W - 1), clamp((int)gid.y + dy, 0, H - 1))).rgb);
}
kernel void dxm_fxaa(texture2d<float, access::sample> src [[texture(0)]],
                     texture2d<float, access::write> dst [[texture(1)]],
                     constant PostAaParams &P [[buffer(1)]],
                     uint2 gid [[thread_position_in_grid]]) {
  const int W = (int)dst.get_width(), H = (int)dst.get_height();
  if ((int)gid.x >= W || (int)gid.y >= H) return;
  constexpr sampler smp(coord::normalized, address::clamp_to_edge, filter::linear);
  const bool hdr = P.pad[0] != 0u;
  const float2 px = 1.0f / float2(W, H);
  const float2 uv = (float2(gid) + 0.5f) * px;
  const float3 cM = aa_rd(src, gid, 0, 0, W, H);
  const float lM = aa_luma(cM, hdr), lN = aa_luma(aa_rd(src, gid, 0, -1, W, H), hdr), lS = aa_luma(aa_rd(src, gid, 0, 1, W, H), hdr);
  const float lW = aa_luma(aa_rd(src, gid, -1, 0, W, H), hdr), lE = aa_luma(aa_rd(src, gid, 1, 0, W, H), hdr);
  const float rmax = max(lM, max(max(lN, lS), max(lW, lE)));
  const float rmin = min(lM, min(min(lN, lS), min(lW, lE)));
  const float range = rmax - rmin;
  if (range < max(0.0312f, rmax * 0.125f)) { dst.write(float4(cM, 1.0f), gid); return; }
  const float lNW = aa_luma(aa_rd(src, gid, -1, -1, W, H), hdr), lNE = aa_luma(aa_rd(src, gid, 1, -1, W, H), hdr);
  const float lSW = aa_luma(aa_rd(src, gid, -1, 1, W, H), hdr), lSE = aa_luma(aa_rd(src, gid, 1, 1, W, H), hdr);
  const float lNS = lN + lS, lWE = lW + lE;
  const float edgeH1 = -2.0f * lM + lNS, edgeV1 = -2.0f * lM + lWE;
  const float lNESE = lNE + lSE, lNWNE = lNW + lNE, lNWSW = lNW + lSW, lSWSE = lSW + lSE;
  const float edgeH2 = -2.0f * lE + lNESE, edgeV2 = -2.0f * lN + lNWNE;
  const float edgeH3 = -2.0f * lW + lNWSW, edgeV3 = -2.0f * lS + lSWSE;
  const float edgeH = fabs(edgeH3) + fabs(edgeH1) * 2.0f + fabs(edgeH2);
  const float edgeV = fabs(edgeV3) + fabs(edgeV1) * 2.0f + fabs(edgeV2);
  const bool horz = edgeH >= edgeV;
  float lengthSign = horz ? px.y : px.x;
  float lA = horz ? lN : lW, lB = horz ? lS : lE;
  const float subpixA = (lNS + lWE) * 2.0f + (lNWSW + lNESE);
  const float subpixB = subpixA * (1.0f / 12.0f) - lM;
  const float gradA = lA - lM, gradB = lB - lM;
  float lAA = lA + lM, lBB = lB + lM;
  const bool pairA = fabs(gradA) >= fabs(gradB);
  const float gradient = max(fabs(gradA), fabs(gradB));
  if (pairA) lengthSign = -lengthSign;
  const float subpixC = saturate(fabs(subpixB) / range);
  float2 posB = uv;
  const float2 offNP = horz ? float2(px.x, 0.0f) : float2(0.0f, px.y);
  if (horz) posB.y += lengthSign * 0.5f; else posB.x += lengthSign * 0.5f;
  float2 posN = posB - offNP, posP = posB + offNP;
  const float subpixF = (-2.0f * subpixC + 3.0f) * subpixC * subpixC;
  float endN = aa_luma(src.sample(smp, posN, level(0)).rgb, hdr);
  float endP = aa_luma(src.sample(smp, posP, level(0)).rgb, hdr);
  if (!pairA) lAA = lBB;
  const float gradScaled = gradient * 0.25f;
  const float lMM = lM - lAA * 0.5f;
  const bool lMMneg = lMM < 0.0f;
  endN -= lAA * 0.5f; endP -= lAA * 0.5f;
  bool doneN = fabs(endN) >= gradScaled, doneP = fabs(endP) >= gradScaled;
  if (!doneN) posN -= offNP;
  if (!doneP) posP += offNP;
  const float steps[10] = {1.0f, 1.0f, 1.0f, 1.0f, 1.5f, 2.0f, 2.0f, 2.0f, 4.0f, 8.0f};
  for (int i = 0; i < 10 && (!doneN || !doneP); i++) {
    if (!doneN) endN = aa_luma(src.sample(smp, posN, level(0)).rgb, hdr);
    if (!doneP) endP = aa_luma(src.sample(smp, posP, level(0)).rgb, hdr);
    if (!doneN) endN -= lAA * 0.5f;
    if (!doneP) endP -= lAA * 0.5f;
    doneN = fabs(endN) >= gradScaled;
    doneP = fabs(endP) >= gradScaled;
    if (!doneN) posN -= offNP * steps[i];
    if (!doneP) posP += offNP * steps[i];
  }
  float dstN = horz ? uv.x - posN.x : uv.y - posN.y;
  float dstP = horz ? posP.x - uv.x : posP.y - uv.y;
  const bool dirN = dstN < dstP;
  const float endSel = dirN ? endN : endP;
  const float spanLen = dstP + dstN;
  const float dstMin = dirN ? dstN : dstP;
  const bool goodSpan = (endSel < 0.0f) != lMMneg;
  const float pixelOffset = dstMin * (-1.0f / spanLen) + 0.5f;
  const float offGood = goodSpan ? pixelOffset : 0.0f;
  const float offSub = max(offGood, subpixF * subpixF * P.strength);
  float2 posM = uv;
  if (horz) posM.y += offSub * lengthSign; else posM.x += offSub * lengthSign;
  dst.write(float4(aa_sanitize(src.sample(smp, posM, level(0)).rgb), 1.0f), gid);
}
)";

std::atomic<bool> g_app_active{true};
std::atomic<uint32_t> g_post_shader_tasks{0};

struct HudState {
  std::string api_label;
  std::string backend_label = "Metal 4";
  double last_update = 0.0;
  double cpu_last = 0.0;
  uint64_t calls = 0, calls_at_last = 0, fg_gen_at_last = 0;
  tessera_hud::Low1Tracker low1;

  void update(const TesseraPostStats &st, bool upscale_on, bool aa_on,
              int fg_mode, bool fg_next, uint32_t hdr_mode, float edr_hr) {
    calls++;
    const double now = CACurrentMediaTime();
    low1.note_frame(now);
    if (last_update == 0.0) {
      last_update = now;
      calls_at_last = calls;
      fg_gen_at_last = st.fg_generated_frames;
      tessera_hud::sample_process_cpu_pct(0.0, cpu_last);
      tessera_hud::shared_power_telemetry().prime();
      return;
    }
    if (now - last_update < 0.5) return;

    std::lock_guard<std::mutex> g(tessera_hud::shared_hud_lock());
    auto &svc = tessera_hud::shared_hud_service();
    if (!svc.init("D3D12MTL_HUD_LINES")) return;

    const double dt = now - last_update;
    const double real_fps = (double)(calls - calls_at_last) / dt;
    const double gen_fps = st.fg_generated_frames >= fg_gen_at_last
                               ? (double)(st.fg_generated_frames - fg_gen_at_last) / dt
                               : 0.0;
    calls_at_last = calls;
    fg_gen_at_last = st.fg_generated_frames;
    last_update = now;

    double cpu_mhz = 0.0, cpu_w = 0.0, gpu_mhz = 0.0, gpu_w = 0.0, gpu_busy_pct = -1.0;
    tessera_hud::shared_power_telemetry().sample(dt, &cpu_mhz, &cpu_w, &gpu_mhz, &gpu_w, &gpu_busy_pct);
    const double cpu_pct = tessera_hud::sample_process_cpu_pct(dt, cpu_last);
    const bool detail = tessera_hud::hud_detail_env_default();
    const bool fg_active = fg_mode >= 2 && gen_fps > 0.5;

    std::string api = api_label.empty() ? "Metal" : api_label;
    if (auto pos = api.find(" -> "); pos != std::string::npos) api = api.substr(0, pos);
    const uint32_t compiling = g_post_shader_tasks.load(std::memory_order_relaxed);
    char shader_buf[48];
    snprintf(shader_buf, sizeof(shader_buf), "%u shader task%s", compiling, compiling == 1 ? "" : "s");

    char b[96];
    std::vector<tessera_hud::HudLine> lines;
    if (!detail) {

      lines.push_back({"io.github.tessera-macos.api", api, shader_buf,
                       compiling ? tessera_hud::kHudOrange : UINT32_MAX});
      tessera_hud::format_pct_power(b, sizeof(b), cpu_pct, 0.0, cpu_w, false);
      lines.push_back({"io.github.tessera-macos.cpu", "CPU usage", b, cpu_pct > 90.0 ? tessera_hud::kHudOrange : UINT32_MAX});
      tessera_hud::format_pct_power(b, sizeof(b), gpu_busy_pct, 0.0, gpu_w, false);
      lines.push_back({"io.github.tessera-macos.gpu", "GPU usage", b, gpu_busy_pct > 95.0 ? tessera_hud::kHudOrange : UINT32_MAX});
      if (upscale_on && st.last_input_w && st.last_input_h) {
        snprintf(b, sizeof(b), "%ux%u", st.last_input_w, st.last_input_h);
        lines.push_back({"io.github.tessera-macos.sr", "MetalFX", b, tessera_hud::kHudGreen});
      }
      if (fg_active) {
        snprintf(b, sizeof(b), "%dx", fg_mode >= 3 ? 3 : 2);
        lines.push_back({"io.github.tessera-macos.fg", fg_next ? "DXM-FG" : "ANR", b, tessera_hud::kHudGreen});
      }
      if (hdr_mode != 0) {
        lines.push_back({"io.github.tessera-macos.hdr", "HDR", hdr_mode == 2 ? "HDR10" : "scRGB", tessera_hud::kHudGreen});
      }
    } else {

      lines.push_back({"io.github.tessera-macos.api", api, shader_buf,
                       compiling ? tessera_hud::kHudOrange : UINT32_MAX});
      tessera_hud::format_pct_power(b, sizeof(b), cpu_pct, cpu_mhz, cpu_w, true);
      lines.push_back({"io.github.tessera-macos.cpu", "CPU usage", b, cpu_pct > 90.0 ? tessera_hud::kHudOrange : UINT32_MAX});
      tessera_hud::format_pct_power(b, sizeof(b), gpu_busy_pct, gpu_mhz, gpu_w, true);
      lines.push_back({"io.github.tessera-macos.gpu", "GPU usage", b, gpu_busy_pct > 95.0 ? tessera_hud::kHudOrange : UINT32_MAX});
      double low1_fps = 0.0, p99_ms = 0.0;
      if (low1.compute(&low1_fps, &p99_ms)) {
        snprintf(b, sizeof(b), "%.0f fps (%.1f ms)", low1_fps, p99_ms);
        lines.push_back({"io.github.tessera-macos.low1", "1% Low", b, low1_fps < 30.0 ? tessera_hud::kHudOrange : UINT32_MAX});
      }
      if (upscale_on && st.last_input_w && st.last_output_w) {
        snprintf(b, sizeof(b), "%s  %ux%u -> %ux%u",
                 tessera_hud::upscale_preset_name(st.last_input_w, st.last_output_w),
                 st.last_input_w, st.last_input_h, st.last_output_w, st.last_output_h);
        lines.push_back({"io.github.tessera-macos.sr", "MetalFX", b, tessera_hud::kHudGreen});
      } else {
        if (st.last_output_w && st.last_output_h) snprintf(b, sizeof(b), "Native  %ux%u", st.last_output_w, st.last_output_h);
        else snprintf(b, sizeof(b), "Native");
        lines.push_back({"io.github.tessera-macos.sr", "Upscaler", b});
      }
      if (fg_active) {
        snprintf(b, sizeof(b), "%dx  %.0f -> %.0f fps", fg_mode >= 3 ? 3 : 2, real_fps, real_fps + gen_fps);
        lines.push_back({"io.github.tessera-macos.fg", fg_next ? "DXM-FG" : "ANR", b, tessera_hud::kHudGreen});
      } else {
        lines.push_back({"io.github.tessera-macos.fg", fg_next ? "DXM-FG" : "ANR", "Inactive", tessera_hud::kHudRed});
      }
      if (hdr_mode == 2) {
        snprintf(b, sizeof(b), "HDR10  EDR %.1fx", edr_hr);
        lines.push_back({"io.github.tessera-macos.hdr", "HDR", b, tessera_hud::kHudGreen});
      } else if (hdr_mode == 1) {
        snprintf(b, sizeof(b), "scRGB  EDR %.1fx", edr_hr);
        lines.push_back({"io.github.tessera-macos.hdr", "HDR", b, tessera_hud::kHudGreen});
      } else {
        lines.push_back({"io.github.tessera-macos.hdr", "HDR", "SDR"});
      }
      const NSProcessInfoThermalState ts = [NSProcessInfo processInfo].thermalState;
      static const char *const kTherm[] = {"Nominal", "Fair", "Serious", "Critical"};
      const int ti = std::clamp((int)ts, 0, 3);
      const uint32_t tcol = ti >= 3 ? tessera_hud::kHudRed : ti == 2 ? tessera_hud::kHudOrange : UINT32_MAX;
      lines.push_back({"io.github.tessera-macos.thermal", "Thermal", kTherm[ti], tcol});
    }
    svc.set_lines(lines);
  }
};

float half_to_float(uint16_t h) {
  uint32_t s = (h >> 15) & 1, e = (h >> 10) & 0x1f, m = h & 0x3ff;
  float v = e == 0 ? m / 1024.0f / 16384.0f : e == 31 ? 65504.0f : (1.0f + m / 1024.0f) * std::ldexp(1.0f, (int)e - 15);
  return s ? -v : v;
}

void pack_anr_frame_constants(uint32_t uw, uint32_t uh, uint32_t rw, uint32_t rh, float mv_sx, float mv_sy,
                              bool state_valid, uint8_t out[204]) {
  memset(out, 0, 204);
  const float values[8] = {0.1f, 1000.0f, 0.1f, 1000.0f, mv_sx * (float)uw / (float)std::max(1u, rw),
                           mv_sy * (float)uh / (float)std::max(1u, rh), 0.0f, 0.0f};
  memcpy(out, values, sizeof(values));
  const uint32_t flags = 128u | (state_valid ? 256u : 0u);
  memcpy(out + 32, &flags, sizeof(flags));
  const uint32_t sizes[] = {uw, uh, uw, uh, 0, 0, 0, 0, 0, 0};
  memcpy(out + 36, sizes, sizeof(sizes));
  const float camera[] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0,
                          1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  memcpy(out + 76, camera, sizeof(camera));
}

struct FlowFgState {
  uint32_t w = 0, h = 0;
  anr::Encoding enc = anr::Encoding::SRGB8;
  bool use_next = true;
  bool scrgb_pq = false;
  id<MTLComputePipelineState> pso_luma = nil, pso_down = nil, pso_search = nil, pso_prep = nil, pso_pq_scrgb = nil;
  id<MTLTexture> pyr[2][3] = {};
  id<MTLTexture> mv[3] = {};
  id<MTLTexture> anr_color = nil, anr_depth = nil, anr_motion = nil;
  id<MTLTexture> gen[2] = {};
  id<MTLTexture> gen_pq[2] = {};
  id<MTL4ArgumentTable> args[10] = {};
  id<MTLBuffer> flow_params = nil;
  int cur = 0;
  unsigned frame_slot = 0;
  bool have_prev = false;
  bool fg_primed = false;
  bool init_failed = false;
  std::unique_ptr<d3d12mtl::backend::DxmFgRuntime> dxm_rt;
  std::unique_ptr<anr::Runtime> anr_rt;
};

}

using namespace tessera_post_internal;

struct TesseraPost {
  Device dev;
  Queue q;
  CAMetalLayer *layer = nil;
  TesseraPostConfig cfg = {};
  std::string anr_dir_str;
  std::string api_label_str;

  id<MTLSharedEvent> pq_ev = nil;
  std::atomic<uint64_t> pq_val{0};
  std::atomic<bool> pq_forced{false};
  std::atomic<bool> shutting_down{false};
  std::atomic<double> pq_progress_t{0.0};
  std::atomic<uint64_t> pq_seen{0};
  std::vector<std::pair<id<MTL4CommandAllocator>, uint64_t>> allocs;
  std::vector<id> graveyard;
  std::mutex watch_lock;
  std::thread watchdog_thread;

  id<MTLLibrary> present_lib = nil;
  id<MTLRenderPipelineState> pso_sdr = nil;
  MTLPixelFormat pso_sdr_fmt = MTLPixelFormatInvalid;
  id<MTLRenderPipelineState> pso_pq_edr = nil;
  id<MTL4ArgumentTable> present_args = nil;
  id<MTL4ArgumentTable> aa_args = nil;
  id<MTLComputePipelineState> pso_aa = nil;
  id<MTLBuffer> hdr_params = nil;
  id<MTLBuffer> aa_params = nil;
  id<MTLBuffer> probe_buf = nil;
  bool hdr10_active = false;
  bool scrgb_active = false;
  std::shared_ptr<std::atomic<float>> edr_headroom = std::make_shared<std::atomic<float>>(4.0f);
  std::shared_ptr<std::atomic<bool>> edr_busy = std::make_shared<std::atomic<bool>>(false);
  double edr_poll_t = 0.0;
  double last_present_t = 0.0;
  double dt_ema = 1.0 / 60.0;

  id<MTLTexture> priv_src = nil;
  id<MTLTexture> aa_tex = nil;
  id<MTL4FXSpatialScaler> up_sc = nil;
  id<MTLTexture> up_tex = nil;
  id<MTLFence> up_fence = nil;

  std::unique_ptr<FlowFgState> fg;

  id obs_resign = nil;
  id obs_become = nil;
  HudState hud;
  TesseraPostStats stats = {};
  double fps_t0 = 0.0;
  uint64_t fps_n = 0;
  double cur_fps = 0.0;
  bool stall_tested = false;
};

namespace {

id<MTLRenderPipelineState> make_present_pso(TesseraPost *P, MTLPixelFormat fmt, bool pq_edr) {
  NSError *err = nil;
  if (!P->present_lib) {
    MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
    ld.source = kPostPresentSource;
    P->present_lib = [P->dev.compiler newLibraryWithDescriptor:ld error:&err];
    if (!P->present_lib) {
      BERR("present shader compile failed: %s", err.localizedDescription.UTF8String);
      return nil;
    }
  }
  MTL4LibraryFunctionDescriptor *vf = [MTL4LibraryFunctionDescriptor new];
  vf.library = P->present_lib;
  vf.name = @"present_vs";
  MTL4LibraryFunctionDescriptor *ff = [MTL4LibraryFunctionDescriptor new];
  ff.library = P->present_lib;
  ff.name = pq_edr ? @"present_pq_edr_fs" : @"present_fs";
  MTL4RenderPipelineDescriptor *rpd = [MTL4RenderPipelineDescriptor new];
  rpd.vertexFunctionDescriptor = vf;
  rpd.fragmentFunctionDescriptor = ff;
  rpd.colorAttachments[0].pixelFormat = fmt;
  id<MTLRenderPipelineState> pso = [P->dev.compiler newRenderPipelineStateWithDescriptor:rpd
                                                                     compilerTaskOptions:nil
                                                                                   error:&err];
  if (!pso) BERR("present PSO (fmt=%lu pq=%d) failed: %s", (unsigned long)fmt, (int)pq_edr, err.localizedDescription.UTF8String);
  return pso;
}

id<MTL4CommandAllocator> acquire_alloc(TesseraPost *P) {
  const uint64_t done = P->pq_ev ? P->pq_ev.signaledValue : 0;
  for (auto &a : P->allocs) {
    if (a.second <= done) {
      [a.first reset];
      a.second = UINT64_MAX;
      return a.first;
    }
  }
  id<MTL4CommandAllocator> alloc = [P->dev.mtl newCommandAllocator];
  P->allocs.push_back({alloc, UINT64_MAX});
  return alloc;
}

void rebuild_queue_after_watchdog(TesseraPost *P) {
  std::lock_guard<std::mutex> g(P->watch_lock);
  if (P->q.mtl) P->graveyard.push_back(P->q.mtl);
  if (P->pq_ev) P->graveyard.push_back(P->pq_ev);
  for (auto &a : P->allocs) P->graveyard.push_back(a.first);
  P->allocs.clear();
  P->q.mtl = [P->dev.mtl newMTL4CommandQueue];
  if (P->dev.residency) [P->q.mtl addResidencySet:P->dev.residency];
  P->pq_ev = [P->dev.mtl newSharedEvent];
  P->pq_val.store(0);
  P->pq_seen.store(0);
  P->pq_progress_t.store(CACurrentMediaTime());
  P->pq_forced.store(false);
}

void ensure_private_tex(Device &dev, __strong id<MTLTexture> &slot, MTLPixelFormat fmt, NSUInteger w, NSUInteger h,
                        MTLTextureUsage usage) {
  if (slot && slot.width == w && slot.height == h && slot.pixelFormat == fmt && (slot.usage & usage) == usage) return;
  if (slot) dev.remove(slot);
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
  td.storageMode = MTLStorageModePrivate;
  td.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  td.usage = usage;
  slot = [dev.mtl newTextureWithDescriptor:td];
  if (slot) dev.add(slot);
}

std::string resolve_anr_dir(const TesseraPost *P) {
  if (!P->anr_dir_str.empty()) {
    std::string m = P->anr_dir_str + "/manifest.json";
    if (access(m.c_str(), R_OK) == 0) return P->anr_dir_str;
  }
  if (const char *env = getenv("FSR4_ANR_RUNTIME"); env && *env) {
    std::string m = std::string(env) + "/manifest.json";
    if (access(m.c_str(), R_OK) == 0) return env;
  }
  if (const char *home = getenv("HOME"); home && *home) {
    std::string def = std::string(home) + "/projects/protium-release/anr_runtime_v20";
    if (access((def + "/manifest.json").c_str(), R_OK) == 0) return def;
  }
  return {};
}

bool ensure_fg_state(TesseraPost *P, uint32_t w, uint32_t h, TesseraColorSpace cs) {
  const bool want_next = P->cfg.fg_use_next;
  const uint32_t min_w = want_next ? 64u : 640u;
  const uint32_t min_h = want_next ? 64u : 360u;
  if (P->cfg.fg_mode < 2 || w < min_w || h < min_h) return false;

  anr::Encoding enc = (cs == TESSERA_CS_HDR10_PQ) ? anr::Encoding::PQ10
                    : (cs == TESSERA_CS_SCRGB_LINEAR) ? anr::Encoding::SCRGB16
                    : anr::Encoding::SRGB8;
  if (P->fg && P->fg->w == w && P->fg->h == h && P->fg->enc == enc && P->fg->use_next == want_next) {
    return (want_next ? (P->fg->dxm_rt != nullptr) : (P->fg->anr_rt != nullptr)) && !P->fg->init_failed;
  }
  if (P->fg) {
    for (auto &row : P->fg->pyr) for (id<MTLTexture> t : row) if (t) P->dev.remove(t);
    for (id<MTLTexture> t : P->fg->mv) if (t) P->dev.remove(t);
    if (P->fg->anr_color) P->dev.remove(P->fg->anr_color);
    if (P->fg->anr_depth) P->dev.remove(P->fg->anr_depth);
    if (P->fg->anr_motion) P->dev.remove(P->fg->anr_motion);
    for (id<MTLTexture> t : P->fg->gen) if (t) P->dev.remove(t);
    for (id<MTLTexture> t : P->fg->gen_pq) if (t) P->dev.remove(t);
    if (P->fg->flow_params) P->dev.remove(P->fg->flow_params);
    P->fg.reset();
  }

  P->fg = std::make_unique<FlowFgState>();
  FlowFgState *F = P->fg.get();
  F->w = w;
  F->h = h;
  F->enc = enc;
  F->use_next = want_next;
  F->scrgb_pq = want_next && (enc == anr::Encoding::SCRGB16);

  MTLPixelFormat fg_cfmt = (enc == anr::Encoding::PQ10) ? MTLPixelFormatRGB10A2Unorm
                         : (enc == anr::Encoding::SCRGB16) ? MTLPixelFormatRGBA16Float
                         : MTLPixelFormatRGBA8Unorm;

  MTLPixelFormat rt_cfmt = F->scrgb_pq ? MTLPixelFormatRGB10A2Unorm : fg_cfmt;

  std::string err_str;
  if (want_next) {
    auto rt = std::make_unique<d3d12mtl::backend::DxmFgRuntime>();
    if (!rt->initialize(P->dev.mtl, P->dev.compiler, w, h, rt_cfmt,
                        [P](id<MTLAllocation> a) { P->dev.add(a); },
                        [P](id<MTLAllocation> a) { P->dev.remove(a); },
                        err_str)) {
      BERR("DXM-FG Next initialize(%ux%u) failed: %s", w, h, err_str.c_str());
      F->init_failed = true;
      return false;
    }
    F->dxm_rt = std::move(rt);
  } else {
    std::string rdir = resolve_anr_dir(P);
    if (rdir.empty()) {
      F->init_failed = true;
      return false;
    }
    auto rt = std::make_unique<anr::Runtime>(P->dev.mtl, rdir);
    anr::PhaseMode pmode = (P->cfg.fg_mode >= 3) ? anr::PhaseMode::ThreeX : anr::PhaseMode::TwoX;
    if (!rt->initialize(err_str, w, h, enc, pmode)) {
      BERR("ANR FG initialize(%ux%u) failed: %s", w, h, err_str.c_str());
      F->init_failed = true;
      return false;
    }
    F->anr_rt = std::move(rt);
  }

  NSError *err = nil;
  MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
  ld.source = kPostFlowFgSource;
  id<MTLLibrary> lib = [P->dev.compiler newLibraryWithDescriptor:ld error:&err];
  auto mk = [&](NSString *name) -> id<MTLComputePipelineState> {
    if (!lib) return nil;
    MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
    fd.library = lib;
    fd.name = name;
    MTL4ComputePipelineDescriptor *cpd = [MTL4ComputePipelineDescriptor new];
    cpd.computeFunctionDescriptor = fd;
    return [P->dev.compiler newComputePipelineStateWithDescriptor:cpd compilerTaskOptions:nil error:&err];
  };
  F->pso_luma = mk(@"flow_luma");
  F->pso_down = mk(@"flow_down");
  F->pso_search = mk(@"flow_search");
  F->pso_prep = mk(@"fg_prep_inputs");
  F->pso_pq_scrgb = mk(@"fg_pq_to_scrgb");

  auto mk_tex = [&](MTLPixelFormat fmt, uint32_t tw, uint32_t th) -> id<MTLTexture> {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:std::max(1u, tw)
                                                                                 height:std::max(1u, th) mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> t = [P->dev.mtl newTextureWithDescriptor:td];
    if (t) P->dev.add(t);
    return t;
  };
  for (int l = 0; l < 3; l++) {
    uint32_t lw = (w + (4u << l) - 1) / (4u << l);
    uint32_t lh = (h + (4u << l) - 1) / (4u << l);
    F->pyr[0][l] = mk_tex(MTLPixelFormatR16Float, lw, lh);
    F->pyr[1][l] = mk_tex(MTLPixelFormatR16Float, lw, lh);
    F->mv[l] = mk_tex(MTLPixelFormatRG16Float, lw, lh);
  }
  if (!want_next) {
    F->anr_color = mk_tex(fg_cfmt, w, h);
    F->anr_depth = mk_tex(MTLPixelFormatR32Float, w, h);
  }
  F->anr_motion = mk_tex(MTLPixelFormatRG16Float, w, h);
  F->gen[0] = mk_tex(fg_cfmt, w, h);
  F->gen[1] = mk_tex(fg_cfmt, w, h);
  if (F->scrgb_pq) {
    F->gen_pq[0] = mk_tex(MTLPixelFormatRGB10A2Unorm, w, h);
    F->gen_pq[1] = mk_tex(MTLPixelFormatRGB10A2Unorm, w, h);
  }
  F->flow_params = [P->dev.mtl newBufferWithLength:5 * 16 options:MTLResourceStorageModeShared];
  if (F->flow_params) P->dev.add(F->flow_params);

  MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
  atd.maxBufferBindCount = 1;
  atd.maxTextureBindCount = 5;
  for (auto &a : F->args) a = [P->dev.mtl newArgumentTableWithDescriptor:atd error:&err];
  P->dev.commit_residency();

  const bool io_ok = want_next ? (F->anr_motion != nil) : (F->anr_color != nil && F->anr_depth != nil && F->anr_motion != nil);
  if (!F->pso_luma || !F->pso_down || !F->pso_search || !F->pso_prep || !io_ok || !F->gen[0] || !F->flow_params) {
    F->init_failed = true;
    F->dxm_rt.reset();
    F->anr_rt.reset();
    return false;
  }
  BLOG("%s %dx ready (%ux%u, enc=%d)", want_next ? "DXM-FG Next v3.2" : "ANR FG-V.B20", P->cfg.fg_mode, w, h, (int)enc);
  return true;
}

void read_probe_pixel(TesseraPost *P, MTLPixelFormat fmt, uint32_t *out_rgba) {
  if (!P->probe_buf) return;
  const uint8_t *p = (const uint8_t *)P->probe_buf.contents;
  float lin[4] = {0, 0, 0, 1};
  uint8_t rgba[4] = {0, 0, 0, 255};
  switch (fmt) {
  case MTLPixelFormatBGRA8Unorm:
  case MTLPixelFormatBGRA8Unorm_sRGB:
    rgba[0] = p[2]; rgba[1] = p[1]; rgba[2] = p[0]; rgba[3] = p[3];
    for (int i = 0; i < 4; i++) lin[i] = rgba[i] / 255.0f;
    break;
  case MTLPixelFormatRGBA8Unorm:
  case MTLPixelFormatRGBA8Unorm_sRGB:
    memcpy(rgba, p, 4);
    for (int i = 0; i < 4; i++) lin[i] = rgba[i] / 255.0f;
    break;
  case MTLPixelFormatRGB10A2Unorm: {
    uint32_t v = 0;
    memcpy(&v, p, 4);
    lin[0] = (v & 0x3ffu) / 1023.0f;
    lin[1] = ((v >> 10) & 0x3ffu) / 1023.0f;
    lin[2] = ((v >> 20) & 0x3ffu) / 1023.0f;
    lin[3] = ((v >> 30) & 0x3u) / 3.0f;
    for (int i = 0; i < 4; i++) rgba[i] = (uint8_t)std::clamp((int)lroundf(lin[i] * 255.0f), 0, 255);
    break;
  }
  case MTLPixelFormatRGBA16Float:
    for (int i = 0; i < 4; i++) {
      uint16_t hv = 0;
      memcpy(&hv, p + i * 2, 2);
      lin[i] = half_to_float(hv);
      rgba[i] = (uint8_t)std::clamp((int)lroundf(lin[i] * 255.0f), 0, 255);
    }
    break;
  default:
    memcpy(rgba, p, 4);
    break;
  }
  uint32_t packed = (uint32_t)rgba[0] | ((uint32_t)rgba[1] << 8) | ((uint32_t)rgba[2] << 16) | ((uint32_t)rgba[3] << 24);
  P->stats.last_probe_rgba = packed;
  memcpy(P->stats.last_probe_linear, lin, sizeof(lin));
  if (out_rgba) *out_rgba = packed;
}

void present_single_texture(TesseraPost *P, id<MTLTexture> tex, id<CAMetalDrawable> drawable, double min_dur,
                            bool do_probe, bool simulate_stall, uint32_t *out_probe_rgba) {
  id<MTL4CommandAllocator> alloc = acquire_alloc(P);
  id<MTL4CommandBuffer> cb = [P->dev.mtl newCommandBuffer];
  [cb beginCommandBufferWithAllocator:alloc];
  if (id<MTLResidencySet> lrs = P->layer.residencySet) [cb useResidencySet:lrs];
  if (P->dev.residency) [cb useResidencySet:P->dev.residency];

  MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
  pass.colorAttachments[0].texture = drawable.texture;
  pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
  pass.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTL4RenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
  [enc barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageFragment visibilityOptions:MTL4VisibilityOptionDevice];
  [enc setRenderPipelineState:(P->hdr10_active && P->pso_pq_edr) ? P->pso_pq_edr : P->pso_sdr];
  [P->present_args setTexture:tex.gpuResourceID atIndex:0];
  if (P->hdr_params) [P->present_args setAddress:P->hdr_params.gpuAddress atIndex:0];
  [enc setArgumentTable:P->present_args atStages:MTLRenderStageFragment];
  [enc setViewport:(MTLViewport){0, 0, (double)drawable.texture.width, (double)drawable.texture.height, 0, 1}];
  [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  [enc endEncoding];

  if (do_probe && P->probe_buf) {
    id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce barrierAfterQueueStages:MTLStageFragment beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
    uint32_t px = std::min<uint32_t>(4, (uint32_t)drawable.texture.width - 1);
    uint32_t py = std::min<uint32_t>(4, (uint32_t)drawable.texture.height - 1);
    [ce copyFromTexture:drawable.texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(px, py, 0)
             sourceSize:MTLSizeMake(1, 1, 1) toBuffer:P->probe_buf destinationOffset:0
     destinationBytesPerRow:16 destinationBytesPerImage:16];
    [ce endEncoding];
  }
  [cb endCommandBuffer];

  [P->q.mtl waitForDrawable:drawable];
  id<MTL4CommandBuffer> cbs[] = {cb};
  [P->q.mtl commit:cbs count:1];
  [P->q.mtl signalDrawable:drawable];
  if (min_dur > 0.0) [drawable presentAfterMinimumDuration:min_dur];
  else [drawable present];

  const uint64_t val = P->pq_val.fetch_add(1) + 1;
  if (!simulate_stall) {
    [P->q.mtl signalEvent:P->pq_ev value:val];
  }
  for (auto &a : P->allocs)
    if (a.first == alloc) { a.second = val; break; }

  if (simulate_stall || do_probe) {
    const uint64_t timeout_ms = simulate_stall ? std::max<uint64_t>(2000, P->cfg.test_stall_ms * 10ULL) : 2000;
    [P->pq_ev waitUntilSignaledValue:val timeoutMS:timeout_ms];
    if (do_probe && !simulate_stall) read_probe_pixel(P, drawable.texture.pixelFormat, out_probe_rgba);
  }
}

}

extern "C" {

void tessera_post_config_from_env(TesseraPostConfig *cfg) {
  if (!cfg) return;
  memset(cfg, 0, sizeof(*cfg));
  auto env3 = [](const char *a, const char *b, const char *c) -> const char * {
    const char *v = a ? getenv(a) : nullptr;
    if (!v && b) v = getenv(b);
    if (!v && c) v = getenv(c);
    return v;
  };
  auto env_bool = [&](const char *a, const char *b, const char *c, bool def) {
    const char *v = env3(a, b, c);
    return v ? (atoi(v) != 0) : def;
  };
  auto env_float = [&](const char *a, const char *b, const char *c, float def) {
    const char *v = env3(a, b, c);
    return v ? (float)atof(v) : def;
  };
  cfg->upscale = env_bool("TESSERA_POST_UPSCALE", "TESSERA_VK_UPSCALE", "D3D12MTL_UPSCALE", false);
  cfg->aa_amount = env_float("TESSERA_POST_AA", "TESSERA_VK_AA", "D3D12MTL_AA", 0.0f);
  if (env_bool("TESSERA_POST_FG", "TESSERA_VK_FG", "D3D12MTL_FG_FORCE", false)) {
    const char *m = env3("TESSERA_POST_FG_MODE", "TESSERA_VK_FG_MODE", "D3D12MTL_ANR_FG");
    cfg->fg_mode = (m && atoi(m) >= 3) ? 3 : 2;
  }
  const char *eng = env3("TESSERA_POST_FG_ENGINE", "TESSERA_VK_FG_ENGINE", "D3D12MTL_FG_ENGINE");
  cfg->fg_use_next = !(eng && (strcasecmp(eng, "anr") == 0 || strcasecmp(eng, "legacy") == 0 || strcmp(eng, "0") == 0));

  cfg->force_hdr10 = env_bool("TESSERA_POST_HDR", "TESSERA_VK_HDR", nullptr, false);
  cfg->hud = env_bool("TESSERA_POST_HUD", "TESSERA_VK_HUD", "MTL_HUD_ENABLED", false);
  cfg->allow_tearing = env_bool("TESSERA_POST_ALLOW_TEARING", "TESSERA_VK_ALLOW_TEARING", "D3D12MTL_ALLOW_TEARING", false);
  cfg->probe_pixel = env_bool("TESSERA_POST_PROBE", "TESSERA_VK_PROBE", "D3D12MTL_PRESENT_PROBE", false);
  if (const char *s = env3("TESSERA_POST_TEST_STALL_MS", "TESSERA_VK_TEST_STALL_MS", nullptr)) {
    cfg->test_stall_ms = (uint32_t)std::max(0, atoi(s));
  }
  cfg->anr_dir = getenv("FSR4_ANR_RUNTIME");
  cfg->api_label = "Metal 4";
}

TesseraPost *tessera_post_create(id<MTLDevice> device, CAMetalLayer *layer, const TesseraPostConfig *cfg) {
  if (!device || !layer) return nullptr;

  auto *P = new TesseraPost();
  NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
  P->obs_resign = [nc addObserverForName:NSApplicationDidResignActiveNotification
                                  object:nil
                                   queue:nil
                              usingBlock:^(NSNotification *) { g_app_active.store(false, std::memory_order_release); }];
  P->obs_become = [nc addObserverForName:NSApplicationDidBecomeActiveNotification
                                  object:nil
                                   queue:nil
                              usingBlock:^(NSNotification *) { g_app_active.store(true, std::memory_order_release); }];
  P->dev.mtl = device;
  P->layer = layer;
  if (cfg) {
    P->cfg = *cfg;
    if (cfg->anr_dir) P->anr_dir_str = cfg->anr_dir;
    if (cfg->api_label) P->api_label_str = cfg->api_label;
  } else {
    tessera_post_config_from_env(&P->cfg);
  }
  P->hud.api_label = P->api_label_str;

  NSError *err = nil;

  static char kPostSharedCompilerKey = 0;
  static std::mutex &post_comp_lock = *new std::mutex;
  if (P->cfg.shared_compiler) {
    P->dev.compiler = (__bridge id<MTL4Compiler>)P->cfg.shared_compiler;
  } else {
    std::lock_guard<std::mutex> cg(post_comp_lock);
    P->dev.compiler = objc_getAssociatedObject(device, &kPostSharedCompilerKey);
    if (!P->dev.compiler) {
      MTL4CompilerDescriptor *cd = [MTL4CompilerDescriptor new];
      P->dev.compiler = [device newCompilerWithDescriptor:cd error:&err];
      if (P->dev.compiler) {
        objc_setAssociatedObject(device, &kPostSharedCompilerKey, P->dev.compiler, OBJC_ASSOCIATION_RETAIN);
      }
    }
  }
  if (!P->dev.compiler) {
    BERR("MTL4Compiler creation failed: %s", err ? err.localizedDescription.UTF8String : "unknown");
    delete P;
    return nullptr;
  }

  MTLResidencySetDescriptor *rsd = [MTLResidencySetDescriptor new];
  rsd.initialCapacity = 128;
  P->dev.residency = [device newResidencySetWithDescriptor:rsd error:&err];
  P->q.mtl = [device newMTL4CommandQueue];
  if (!P->q.mtl) {
    BERR("MTL4CommandQueue creation failed");
    delete P;
    return nullptr;
  }
  if (P->dev.residency) [P->q.mtl addResidencySet:P->dev.residency];
  P->pq_ev = [device newSharedEvent];
  P->pq_progress_t.store(CACurrentMediaTime());

  MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
  atd.maxTextureBindCount = 1;
  atd.maxBufferBindCount = 1;
  P->present_args = [device newArgumentTableWithDescriptor:atd error:&err];
  MTL4ArgumentTableDescriptor *aad = [MTL4ArgumentTableDescriptor new];
  aad.maxTextureBindCount = 2;
  aad.maxBufferBindCount = 2;
  P->aa_args = [device newArgumentTableWithDescriptor:aad error:&err];
  P->hdr_params = [device newBufferWithLength:16 options:MTLResourceStorageModeShared];
  P->aa_params = [device newBufferWithLength:32 options:MTLResourceStorageModeShared];
  if (P->cfg.probe_pixel) P->probe_buf = [device newBufferWithLength:32 options:MTLResourceStorageModeShared];
  if (P->hdr_params) {
    float hp[4] = {4.0f, 203.0f, 1.0f, 0.0f};
    memcpy(P->hdr_params.contents, hp, sizeof(hp));
    P->dev.add(P->hdr_params);
  }
  if (P->aa_params) P->dev.add(P->aa_params);
  if (P->probe_buf) P->dev.add(P->probe_buf);
  P->dev.commit_residency();

  layer.device = device;
  layer.framebufferOnly = NO;
  layer.allowsNextDrawableTimeout = YES;
  layer.displaySyncEnabled = P->cfg.allow_tearing ? NO : YES;

  P->watchdog_thread = std::thread([P] {
    const double limit_s = P->cfg.test_stall_ms > 0 ? (P->cfg.test_stall_ms / 1000.0) : 1.0;
    const useconds_t sleep_us = P->cfg.test_stall_ms > 0 ? 10000 : 100000;
    while (!P->shutting_down.load(std::memory_order_acquire)) {
      usleep(sleep_us);
      std::lock_guard<std::mutex> g(P->watch_lock);
      if (!P->pq_ev) continue;
      const uint64_t target = P->pq_val.load(std::memory_order_acquire);
      const uint64_t done = P->pq_ev.signaledValue;
      const double now = CACurrentMediaTime();
      if (done >= target) {
        P->pq_seen.store(done);
        P->pq_progress_t.store(now);
        continue;
      }
      if (done != P->pq_seen.load()) {
        P->pq_seen.store(done);
        P->pq_progress_t.store(now);
        continue;
      }
      if (now - P->pq_progress_t.load() >= limit_s) {
        BERR("present watchdog: queue stalled for %.0f ms (done=%llu target=%llu) -> recovering",
             (now - P->pq_progress_t.load()) * 1000.0, (unsigned long long)done, (unsigned long long)target);
        P->pq_ev.signaledValue = target;
        P->pq_forced.store(true, std::memory_order_release);
        P->stats.watchdog_recoveries++;
        P->pq_progress_t.store(now);
      }
    }
  });

  return P;
}

void tessera_post_resize(TesseraPost *P, uint32_t w, uint32_t h) {
  if (!P || !w || !h) return;
  P->layer.drawableSize = CGSizeMake(w, h);
  if (P->fg) {
    P->fg->have_prev = false;
    P->fg->fg_primed = false;
  }
}

void tessera_post_wait_event(TesseraPost *P, id<MTLSharedEvent> event, uint64_t value) {
  if (!P || !P->q.mtl || !event || value == 0) return;
  [P->q.mtl waitForEvent:event value:value];
}

static void refresh_post_edr_headroom(TesseraPost *P, bool force = false) {
  if (!P || !P->hdr_params) return;

  const char *ov = getenv("TESSERA_POST_HDR_HEADROOM");
  if (!ov) ov = getenv("D3D12MTL_HDR_HEADROOM");
  if (ov && atof(ov) >= 1.0) {
    P->edr_headroom->store((float)std::clamp(atof(ov), 1.0, 16.0), std::memory_order_relaxed);
  } else if (!P->cfg.probe_pixel) {
    const double now = CACurrentMediaTime();
    if ((force || now - P->edr_poll_t >= 0.5) && !P->edr_busy->exchange(true, std::memory_order_acq_rel)) {
      P->edr_poll_t = now;
      CAMetalLayer *layer = P->layer;
      auto hr = P->edr_headroom;
      auto busy = P->edr_busy;
      dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
          @try {
            NSScreen *scr = nil;
            id view = (id)layer.delegate;
            if (view && [view respondsToSelector:@selector(window)]) {
              NSWindow *win = ((NSWindow *(*)(id, SEL))objc_msgSend)(view, @selector(window));
              if (win) scr = win.screen;
            }
            if (!scr) scr = [NSScreen mainScreen];
            const double val = scr ? (double)scr.maximumExtendedDynamicRangeColorComponentValue : 1.0;
            const float h = val > 1.0 ? (float)std::clamp(val, 1.0, 16.0) : 1.0f;
            hr->store(h, std::memory_order_relaxed);
          } @catch (id) {}
        }
        busy->store(false, std::memory_order_release);
      });
    }
  }
  const float ref_nits = getenv("D3D12MTL_HDR_REF_NITS") ? (float)atof(getenv("D3D12MTL_HDR_REF_NITS")) : 203.0f;
  const float tonemap = getenv("D3D12MTL_HDR_TONEMAP") ? (float)atof(getenv("D3D12MTL_HDR_TONEMAP")) : 1.0f;
  float hr_val = P->edr_headroom->load(std::memory_order_relaxed);
  if (!P->cfg.probe_pixel) {

    static double bat_t = 0.0;
    static bool bat_on = false;
    const double now_b = CACurrentMediaTime();
    if (now_b - bat_t >= 2.0) {
      bat_t = now_b;
      if (CFTypeRef ps = IOPSCopyPowerSourcesInfo()) {
        CFStringRef src = IOPSGetProvidingPowerSourceType(ps);
        bat_on = src && CFEqual(src, CFSTR(kIOPSBatteryPowerValue));
        CFRelease(ps);
      }
    }
    if (bat_on) {
      const char *bh = getenv("D3D12MTL_BATTERY_HDR");
      if (bh && strcasecmp(bh, "sdr") == 0) hr_val = 1.0f;
      else if (!bh || (strcasecmp(bh, "off") != 0 && strcasecmp(bh, "full") != 0 && strcmp(bh, "0") != 0))
        hr_val = std::min(hr_val, 1.85f);
    }
  }
  const float hp[4] = {hr_val, ref_nits, tonemap, 1000.0f};
  memcpy(P->hdr_params.contents, hp, sizeof(hp));
}

bool tessera_post_present(TesseraPost *P, id<MTLTexture> src_tex, id<MTLAllocation> backing_alloc,
                          TesseraColorSpace color_space, uint32_t *out_probe_rgba) {
  if (!P || !src_tex || !P->layer) return false;
  tessera_qos_promote_thread("present");
  tessera_qos_sweep_threads();

  if (P->pq_forced.load(std::memory_order_acquire)) {
    rebuild_queue_after_watchdog(P);
  }

  if (!g_app_active.load(std::memory_order_acquire) && !P->cfg.probe_pixel) {
    P->layer.displaySyncEnabled = NO;
    if (P->fg) {
      P->fg->have_prev = false;
      P->fg->fg_primed = false;
    }
    usleep(16000);
    P->stats.presented_frames++;
    return true;
  }
  P->layer.displaySyncEnabled = P->cfg.allow_tearing ? NO : YES;

  if (backing_alloc) P->dev.add(backing_alloc);
  P->dev.add(src_tex);

  const bool want_hdr10 = (color_space == TESSERA_CS_HDR10_PQ) || P->cfg.force_hdr10;
  const bool want_scrgb = !want_hdr10 && (color_space == TESSERA_CS_SCRGB_LINEAR);
  if (want_hdr10 != P->hdr10_active || want_scrgb != P->scrgb_active) {
    if (want_hdr10) {
      if (!P->pso_pq_edr) P->pso_pq_edr = make_present_pso(P, MTLPixelFormatRGBA16Float, true);
      P->layer.pixelFormat = MTLPixelFormatRGBA16Float;
      CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceExtendedLinearDisplayP3);
      if (cs) { P->layer.colorspace = cs; CGColorSpaceRelease(cs); }
      P->layer.wantsExtendedDynamicRangeContent = YES;
      P->hdr10_active = true;
      P->scrgb_active = false;
      refresh_post_edr_headroom(P, true);
    } else if (want_scrgb) {
      P->layer.pixelFormat = MTLPixelFormatRGBA16Float;
      CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceExtendedLinearSRGB);
      if (cs) { P->layer.colorspace = cs; CGColorSpaceRelease(cs); }
      P->layer.wantsExtendedDynamicRangeContent = YES;
      P->hdr10_active = false;
      P->scrgb_active = true;
    } else {
      P->layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
      CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
      if (cs) { P->layer.colorspace = cs; CGColorSpaceRelease(cs); }
      P->layer.wantsExtendedDynamicRangeContent = NO;
      P->hdr10_active = false;
      P->scrgb_active = false;
    }
  }
  if (P->hdr10_active) refresh_post_edr_headroom(P);
  if (!P->hdr10_active) {
    MTLPixelFormat dfmt = P->layer.pixelFormat ? P->layer.pixelFormat : MTLPixelFormatBGRA8Unorm;
    if (!P->pso_sdr || P->pso_sdr_fmt != dfmt) {
      P->pso_sdr = make_present_pso(P, dfmt, false);
      P->pso_sdr_fmt = dfmt;
    }
  }
  if ((P->hdr10_active && !P->pso_pq_edr) || (!P->hdr10_active && !P->pso_sdr)) return false;

  CGSize b = P->layer.bounds.size;
  CGFloat scale = P->layer.contentsScale > 0 ? P->layer.contentsScale : 1.0;
  NSUInteger target_w = (b.width > 0) ? (NSUInteger)lround(b.width * scale) : src_tex.width;
  NSUInteger target_h = (b.height > 0) ? (NSUInteger)lround(b.height * scale) : src_tex.height;
  const bool want_upscale = P->cfg.upscale && target_w > src_tex.width && target_h > src_tex.height &&
                            target_w <= 16384 && target_h <= 16384;
  const bool want_aa = P->cfg.aa_amount > 0.001f;

  if (want_upscale) {
    if (P->layer.drawableSize.width != target_w || P->layer.drawableSize.height != target_h) {
      P->layer.drawableSize = CGSizeMake(target_w, target_h);
    }
  } else {
    target_w = src_tex.width;
    target_h = src_tex.height;
    if (P->layer.drawableSize.width != target_w || P->layer.drawableSize.height != target_h) {
      P->layer.drawableSize = CGSizeMake(target_w, target_h);
    }
  }

  id<MTLTexture> current = src_tex;
  bool need_pre_cb = (src_tex.storageMode != MTLStorageModePrivate && (want_upscale || want_aa || P->cfg.fg_mode >= 2)) ||
                     want_aa || want_upscale;
  bool did_upscale = false;
  bool did_aa = false;

  if (need_pre_cb) {
    if (want_aa && !P->pso_aa) {
      NSError *err = nil;
      MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
      ld.source = kPostFxaaSource;
      id<MTLLibrary> fxaa_lib = [P->dev.compiler newLibraryWithDescriptor:ld error:&err];
      if (fxaa_lib) {
        MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
        fd.library = fxaa_lib;
        fd.name = @"dxm_fxaa";
        MTL4ComputePipelineDescriptor *cpd = [MTL4ComputePipelineDescriptor new];
        cpd.computeFunctionDescriptor = fd;
        P->pso_aa = [P->dev.compiler newComputePipelineStateWithDescriptor:cpd compilerTaskOptions:nil error:&err];
      }
    }
    if (want_aa && P->pso_aa && P->aa_args && P->aa_params) {
      ensure_private_tex(P->dev, P->aa_tex, src_tex.pixelFormat, src_tex.width, src_tex.height,
                         MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    } else if (src_tex.storageMode != MTLStorageModePrivate) {
      ensure_private_tex(P->dev, P->priv_src, src_tex.pixelFormat, src_tex.width, src_tex.height,
                         MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    }

    if (want_upscale) {
      if (!P->up_sc || P->up_sc.inputWidth != src_tex.width || P->up_sc.inputHeight != src_tex.height ||
          P->up_sc.outputWidth != target_w || P->up_sc.outputHeight != target_h ||
          P->up_sc.colorTextureFormat != src_tex.pixelFormat) {
        MTLFXSpatialScalerDescriptor *sd = [MTLFXSpatialScalerDescriptor new];
        sd.colorTextureFormat = sd.outputTextureFormat = src_tex.pixelFormat;
        sd.inputWidth = src_tex.width;
        sd.inputHeight = src_tex.height;
        sd.outputWidth = target_w;
        sd.outputHeight = target_h;
        sd.colorProcessingMode = (src_tex.pixelFormat == MTLPixelFormatRGBA16Float)
                                     ? MTLFXSpatialScalerColorProcessingModeHDR
                                     : MTLFXSpatialScalerColorProcessingModePerceptual;
        P->up_sc = [sd newSpatialScalerWithDevice:P->dev.mtl compiler:P->dev.compiler];
        if (P->up_sc) {
          ensure_private_tex(P->dev, P->up_tex, src_tex.pixelFormat, target_w, target_h,
                             P->up_sc.outputTextureUsage | MTLTextureUsageShaderRead);
          if (!P->up_fence) P->up_fence = [P->dev.mtl newFence];
        }
      }
    }
    P->dev.commit_residency();

    id<MTL4CommandAllocator> pre_alloc = acquire_alloc(P);
    id<MTL4CommandBuffer> pre_cb = [P->dev.mtl newCommandBuffer];
    [pre_cb beginCommandBufferWithAllocator:pre_alloc];
    if (P->dev.residency) [pre_cb useResidencySet:P->dev.residency];

    if (want_aa && P->pso_aa && P->aa_args && P->aa_params && P->aa_tex) {
      PostAaParams *pp = (PostAaParams *)P->aa_params.contents;
      pp->strength = std::min(P->cfg.aa_amount, 1.0f);
      pp->crisp = 0.0f;
      pp->pad[0] = (color_space == TESSERA_CS_HDR10_PQ) ? 2u : (color_space == TESSERA_CS_SCRGB_LINEAR) ? 0u : 1u;
      pp->pad[1] = 0u;
      id<MTL4ComputeCommandEncoder> ce = [pre_cb computeCommandEncoder];
      [ce setComputePipelineState:P->pso_aa];
      [P->aa_args setTexture:current.gpuResourceID atIndex:0];
      [P->aa_args setTexture:P->aa_tex.gpuResourceID atIndex:1];
      [P->aa_args setAddress:P->aa_params.gpuAddress atIndex:1];
      [ce setArgumentTable:P->aa_args];
      [ce dispatchThreadgroups:MTLSizeMake((current.width + 15) / 16, (current.height + 15) / 16, 1)
         threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
      if (want_upscale && P->up_sc && P->up_tex) {
        [ce updateFence:P->up_fence afterEncoderStages:MTLStageDispatch];
      }
      [ce endEncoding];
      current = P->aa_tex;
      did_aa = true;
    } else if (current.storageMode != MTLStorageModePrivate && P->priv_src) {
      id<MTL4ComputeCommandEncoder> ce = [pre_cb computeCommandEncoder];
      [ce copyFromTexture:current sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(current.width, current.height, 1) toTexture:P->priv_src destinationSlice:0
         destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
      if (want_upscale && P->up_sc && P->up_tex) {
        [ce updateFence:P->up_fence afterEncoderStages:MTLStageBlit];
      }
      [ce endEncoding];
      current = P->priv_src;
    } else if (want_upscale && P->up_sc && P->up_tex) {
      id<MTL4ComputeCommandEncoder> ce = [pre_cb computeCommandEncoder];
      [ce updateFence:P->up_fence afterEncoderStages:MTLStageDispatch | MTLStageBlit];
      [ce endEncoding];
    }

    if (want_upscale && P->up_sc && P->up_tex) {
      P->up_sc.colorTexture = current;
      P->up_sc.outputTexture = P->up_tex;
      P->up_sc.inputContentWidth = current.width;
      P->up_sc.inputContentHeight = current.height;
      P->up_sc.fence = P->up_fence;
      [P->up_sc encodeToCommandBuffer:pre_cb];
      current = P->up_tex;
      did_upscale = true;
    }

    [pre_cb endCommandBuffer];
    id<MTL4CommandBuffer> cbs[] = {pre_cb};
    [P->q.mtl commit:cbs count:1];
    const uint64_t val = P->pq_val.fetch_add(1) + 1;
    [P->q.mtl signalEvent:P->pq_ev value:val];
    for (auto &a : P->allocs)
      if (a.first == pre_alloc) { a.second = val; break; }
  } else {
    P->dev.commit_residency();
  }

  const double now_present = CACurrentMediaTime();
  if (P->last_present_t > 0.0) {
    const double dt = now_present - P->last_present_t;
    if (dt >= 0.002 && dt <= 0.25) P->dt_ema = 0.8 * P->dt_ema + 0.2 * dt;
  }
  P->last_present_t = now_present;
  double fg_real_min_dur = 0.0;

  if (P->cfg.fg_mode >= 2 && ensure_fg_state(P, (uint32_t)current.width, (uint32_t)current.height, color_space)) {
    FlowFgState *F = P->fg.get();
    struct FlowP { uint32_t radius, has_init, enc; float lambda; };
    const uint32_t f_enc = (color_space == TESSERA_CS_SCRGB_LINEAR) ? 0u : 1u;
    FlowP *fp = (FlowP *)F->flow_params.contents;
    fp[0] = {0, 0, f_enc, 0.0f};
    fp[1] = {4, 0, f_enc, 0.004f};
    fp[2] = {2, 1, f_enc, 0.004f};
    fp[3] = {2, 1, f_enc, 0.004f};
    fp[4] = {0, F->scrgb_pq ? 1u : 0u, f_enc, 0.0f};

    const int cur = F->cur, prev = cur ^ 1;
    if (F->have_prev) {
      if (F->use_next) {
        if (!F->fg_primed) F->dxm_rt->reset_history();
        else F->dxm_rt->swap_history();
        F->dxm_rt->set_frame_slot(F->frame_slot++ & 3u);
      } else if (F->fg_primed && F->anr_rt) {
        F->anr_rt->swap_history();
      }
    }

    id<MTL4CommandAllocator> fg_alloc = acquire_alloc(P);
    id<MTL4CommandBuffer> fg_cb = [P->dev.mtl newCommandBuffer];
    [fg_cb beginCommandBufferWithAllocator:fg_alloc];
    if (P->dev.residency) [fg_cb useResidencySet:P->dev.residency];

    auto groups = [](id<MTLTexture> t) { return MTLSizeMake((t.width + 15) / 16, (t.height + 15) / 16, 1); };
    const MTLSize tg = MTLSizeMake(16, 16, 1);

    id<MTL4ComputeCommandEncoder> ce = [fg_cb computeCommandEncoder];
    [ce barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
    auto step = [&](int ai, id<MTLComputePipelineState> pso, std::initializer_list<id<MTLTexture>> ts, int pslot,
                    id<MTLTexture> grid) {
      id<MTL4ArgumentTable> a = F->args[ai];
      unsigned idx = 0;
      for (id<MTLTexture> t : ts) [a setTexture:t.gpuResourceID atIndex:idx++];
      if (pslot >= 0) [a setAddress:F->flow_params.gpuAddress + 16 * pslot atIndex:0];
      [ce setComputePipelineState:pso];
      [ce setArgumentTable:a];
      [ce dispatchThreadgroups:groups(grid) threadsPerThreadgroup:tg];
      [ce barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                  visibilityOptions:MTL4VisibilityOptionDevice];
    };
    step(0, F->pso_luma, {current, F->pyr[cur][0]}, 0, F->pyr[cur][0]);
    step(1, F->pso_down, {F->pyr[cur][0], F->pyr[cur][1]}, -1, F->pyr[cur][1]);
    step(2, F->pso_down, {F->pyr[cur][1], F->pyr[cur][2]}, -1, F->pyr[cur][2]);
    if (F->have_prev) {
      step(3, F->pso_search, {F->pyr[cur][2], F->pyr[prev][2], F->pyr[cur][2], F->mv[2]}, 1, F->mv[2]);
      step(4, F->pso_search, {F->pyr[cur][1], F->pyr[prev][1], F->mv[2], F->mv[1]}, 2, F->mv[1]);
      step(5, F->pso_search, {F->pyr[cur][0], F->pyr[prev][0], F->mv[1], F->mv[0]}, 3, F->mv[0]);
      id<MTLTexture> dst_col = F->use_next ? F->dxm_rt->current_color() : F->anr_color;
      id<MTLTexture> dst_dep = F->use_next ? F->dxm_rt->current_depth() : F->anr_depth;
      step(6, F->pso_prep, {current, F->mv[0], dst_col, dst_dep, F->anr_motion}, 4, dst_col);
    }
    [ce endEncoding];

    bool produced = false;
    unsigned phase_cnt = 0;
    if (F->have_prev) {
      const double phases_2x[1] = {0.5};
      const double phases_3x[2] = {1.0 / 3.0, 2.0 / 3.0};
      const double *phases = (P->cfg.fg_mode >= 3) ? phases_3x : phases_2x;
      id<MTLTexture> outs[2] = {F->scrgb_pq ? F->gen_pq[0] : F->gen[0], F->scrgb_pq ? F->gen_pq[1] : F->gen[1]};
      phase_cnt = F->fg_primed ? (P->cfg.fg_mode >= 3 ? 2u : 1u) : 0u;
      std::string err_str;
      if (F->use_next) {
        if (phase_cnt > 0) {
          if (F->dxm_rt->encode_frame(fg_cb, F->anr_motion, 1.0f, 1.0f,  true,
                                       true,  0.004f,
                                      phases, outs, phase_cnt, err_str)) {
            produced = true;
          } else {
            BERR("DXM-FG Next encode_frame failed: %s", err_str.c_str());
          }
        }
        F->fg_primed = true;
      } else {
        uint8_t hard_frame[204];
        pack_anr_frame_constants(F->w, F->h, F->w, F->h, 1.0f / (float)F->w, 1.0f / (float)F->h, F->fg_primed,
                                 hard_frame);
        if (F->anr_rt->encode_frame(fg_cb, F->anr_color, F->anr_depth, F->anr_motion, hard_frame, sizeof(hard_frame),
                                    phase_cnt ? phases : nullptr, phase_cnt ? outs : nullptr, phase_cnt, err_str)) {
          produced = (phase_cnt > 0);
          F->fg_primed = true;
        } else {
          BERR("ANR FG encode_frame failed: %s", err_str.c_str());
        }
      }

      if (produced && F->scrgb_pq && F->pso_pq_scrgb) {
        id<MTL4ComputeCommandEncoder> pce = [fg_cb computeCommandEncoder];
        [pce barrierAfterQueueStages:MTLStageDispatch beforeStages:MTLStageDispatch
                   visibilityOptions:MTL4VisibilityOptionDevice];
        for (unsigned p = 0; p < phase_cnt; p++) {
          id<MTL4ArgumentTable> a = F->args[7 + p];
          [a setTexture:F->gen_pq[p].gpuResourceID atIndex:0];
          [a setTexture:F->gen[p].gpuResourceID atIndex:1];
          [pce setComputePipelineState:F->pso_pq_scrgb];
          [pce setArgumentTable:a];
          [pce dispatchThreadgroups:groups(F->gen[p]) threadsPerThreadgroup:tg];
        }
        [pce endEncoding];
      }
    }

    [fg_cb endCommandBuffer];
    id<MTL4CommandBuffer> cbs[] = {fg_cb};
    [P->q.mtl commit:cbs count:1];
    const uint64_t val = P->pq_val.fetch_add(1) + 1;
    [P->q.mtl signalEvent:P->pq_ev value:val];
    for (auto &a : P->allocs)
      if (a.first == fg_alloc) { a.second = val; break; }

    F->cur = prev;
    F->have_prev = true;

    if (produced) {
      const double slot_dur = (P->cfg.allow_tearing || P->cfg.probe_pixel)
                                  ? 0.0
                                  : std::clamp(P->dt_ema / (double)(phase_cnt + 1), 0.003, 0.050);
      fg_real_min_dur = slot_dur;
      for (unsigned p = 0; p < phase_cnt; p++) {
        id<CAMetalDrawable> gdraw = [P->layer nextDrawable];
        if (gdraw) {
          present_single_texture(P, F->gen[p], gdraw, slot_dur, false, false, nullptr);
          P->stats.fg_generated_frames++;
        }
      }
    }
  }

  id<CAMetalDrawable> drawable = [P->layer nextDrawable];
  if (!drawable) return true;
  const bool sim_stall = (P->cfg.test_stall_ms > 0 && !P->stall_tested && P->stats.presented_frames >= 1);
  if (sim_stall) P->stall_tested = true;

  present_single_texture(P, current, drawable, fg_real_min_dur, P->cfg.probe_pixel, sim_stall, out_probe_rgba);

  P->stats.presented_frames++;
  if (did_upscale) P->stats.upscaled_frames++;
  if (did_aa) P->stats.aa_frames++;
  if (P->hdr10_active) P->stats.hdr_frames++;
  P->stats.last_input_w = (uint32_t)src_tex.width;
  P->stats.last_input_h = (uint32_t)src_tex.height;
  P->stats.last_output_w = (uint32_t)drawable.texture.width;
  P->stats.last_output_h = (uint32_t)drawable.texture.height;

  const double now = CACurrentMediaTime();
  if (P->fps_t0 == 0.0) P->fps_t0 = now;
  P->fps_n++;
  if (now - P->fps_t0 >= 1.0) {
    P->cur_fps = P->fps_n / (now - P->fps_t0);
    P->fps_t0 = now;
    P->fps_n = 0;
  }
  if (P->cfg.hud) {
    const uint32_t hdr_mode = P->hdr10_active ? 2u : (P->scrgb_active ? 1u : 0u);
    const float edr_hr = P->edr_headroom ? P->edr_headroom->load(std::memory_order_relaxed) : 1.0f;
    P->hud.update(P->stats, did_upscale, did_aa, P->cfg.fg_mode, P->cfg.fg_use_next, hdr_mode, edr_hr);
  }
  return true;
}

void tessera_post_shader_task_add(uint32_t count) {
  if (count) g_post_shader_tasks.fetch_add(count, std::memory_order_relaxed);
}

void tessera_post_shader_task_sub(uint32_t count) {
  if (!count) return;
  uint32_t cur = g_post_shader_tasks.load(std::memory_order_relaxed);
  while (cur > 0) {
    uint32_t next = cur > count ? cur - count : 0u;
    if (g_post_shader_tasks.compare_exchange_weak(cur, next, std::memory_order_relaxed)) break;
  }
}

uint32_t tessera_post_shader_tasks_in_flight(void) {
  return g_post_shader_tasks.load(std::memory_order_relaxed);
}

void tessera_post_hud_tick_simple(const char *api_label, const char *backend_label, TesseraColorSpace cs) {
  static const bool enabled = [] {
    const char *e = getenv("MTL_HUD_ENABLED");
    return e && e[0] == '1';
  }();
  if (!enabled) return;
  static std::mutex &m = *new std::mutex;
  std::lock_guard<std::mutex> lk(m);
  static HudState *h = new HudState;
  if (api_label && api_label[0] && h->api_label.empty()) h->api_label = api_label;
  if (backend_label && backend_label[0]) h->backend_label = backend_label;
  TesseraPostStats empty{};
  const uint32_t hdr_mode = (cs == TESSERA_CS_HDR10_PQ) ? 2u : (cs == TESSERA_CS_SCRGB_LINEAR) ? 1u : 0u;
  h->update(empty, false, false, 0, true, hdr_mode, 1.0f);
}

static bool tessera_str_contains_ci(const std::string &haystack, const char *needle) {
  if (!needle || !needle[0]) return false;
  const size_t nlen = strlen(needle);
  if (haystack.size() < nlen) return false;
  for (size_t i = 0; i + nlen <= haystack.size(); i++) {
    size_t j = 0;
    for (; j < nlen; j++) {
      unsigned char a = (unsigned char)haystack[i + j];
      unsigned char b = (unsigned char)needle[j];
      if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
      if (b >= 'A' && b <= 'Z') b = (unsigned char)(b - 'A' + 'a');
      if (a != b) break;
    }
    if (j == nlen) return true;
  }
  return false;
}

static bool tessera_is_launcher_cmdline(const std::string &cmdline) {
  static const char *const kHelpers[] = {
      "socialclubhelper.exe", "rockstarservice.exe", "rockstarsteamhelper.exe",
      "epicwebhelper.exe",    "epicgameslauncher.exe", "eadesktop.exe",
      "ealauncher.exe",       "eabackgroundservice.exe", "ubisoftconnect.exe",
      "upc.exe",              "steamwebhelper.exe",  "cefsubprocess.exe",
      "qtwebengineprocess.exe", "redlauncher.exe",   "redprelauncher.exe",
      "battle.net.exe",       "\\launcher.exe",      "/launcher.exe",
  };
  for (const char *h : kHelpers) {
    if (tessera_str_contains_ci(cmdline, h)) return true;
  }
  return false;
}

static bool tessera_is_wine_infra_cmdline(const std::string &cmdline) {
  static const char *const kInfra[] = {
      "wineboot.exe",    "services.exe",   "winedevice.exe",         "plugplay.exe",
      "svchost.exe",     "rpcss.exe",      "explorer.exe",           "conhost.exe",
      "tabtip.exe",      "steam.exe",      "crashpad_handler.exe",   "rockstarerrorhandler.exe",
      "playrdr2.exe",    "playgtav.exe",   "launcherpatcher.exe",    "start.exe",
      "rundll32.exe",    "msiexec.exe",    "reg.exe",                "regedit.exe",
      "cmd.exe",         "powershell.exe", "wscript.exe",
  };
  for (const char *s : kInfra) {
    if (tessera_str_contains_ci(cmdline, s)) return true;
  }
  return false;
}

static std::string tessera_read_pid_cmdline(pid_t pid) {
  if (pid <= 0) return {};
  int mib[3] = {CTL_KERN, KERN_PROCARGS2, pid};
  size_t sz = 0;
  if (sysctl(mib, 3, nullptr, &sz, nullptr, 0) != 0 || sz < sizeof(int) + 2) return {};
  if (sz > 16384) sz = 16384;
  std::string buf(sz, '\0');
  if (sysctl(mib, 3, buf.data(), &sz, nullptr, 0) != 0 || sz < sizeof(int) + 2) return {};
  std::string out;
  out.reserve(std::min<size_t>(sz, 1024));
  for (size_t i = sizeof(int); i < sz && out.size() < 1024; i++) {
    char c = buf[i];
    out.push_back(c == '\0' ? ' ' : c);
  }
  return out;
}

void tessera_bg_helper_pace(void *ca_metal_layer) {
  static const double target_fps = [] {
    const char *e = getenv("TESSERA_BG_HELPER_FPS");
    if (!e || !e[0]) return 4.0;
    double v = atof(e);
    return v > 0.0 ? std::clamp(v, 0.5, 60.0) : 0.0;
  }();
  if (target_fps <= 0.0) return;

  static const std::string self_cmdline = [] {
    std::string s;
    @autoreleasepool {
      NSArray<NSString *> *args = [NSProcessInfo processInfo].arguments;
      for (NSString *a in args) {
        if (!s.empty()) s.push_back(' ');
        const char *u = a.UTF8String;
        if (u) s.append(u);
      }
    }
    return s;
  }();
  static const bool is_helper = tessera_is_launcher_cmdline(self_cmdline);
  if (!is_helper) return;

  static std::atomic<bool> should_throttle{false};
  static std::atomic<bool> probe_inflight{false};
  static std::atomic<uint64_t> last_probe_ns{0};
  static std::atomic<bool> logged_once{false};

  const uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  const uint64_t prev_probe = last_probe_ns.load(std::memory_order_relaxed);
  if (prev_probe == 0 || now_ns - prev_probe >= 500000000ULL) {
    if (!probe_inflight.exchange(true, std::memory_order_acq_rel)) {
      last_probe_ns.store(now_ns, std::memory_order_relaxed);
      __weak CAMetalLayer *weak_layer = (__bridge CAMetalLayer *)ca_metal_layer;
      dispatch_async(dispatch_get_main_queue(), ^{
        bool throttle = false;
        @autoreleasepool {
          const pid_t my_pid = getpid();

          bool game_running = false;
          NSArray<NSRunningApplication *> *apps = [NSWorkspace sharedWorkspace].runningApplications;
          for (NSRunningApplication *app in apps) {
            const pid_t pid = app.processIdentifier;
            if (pid <= 0 || pid == my_pid) continue;
            NSString *loc = app.localizedName;
            NSString *exe = app.executableURL.path;
            const bool is_wine =
                (loc && [loc caseInsensitiveCompare:@"Wine"] == NSOrderedSame) ||
                (exe && exe.UTF8String && tessera_str_contains_ci(exe.UTF8String, "wine"));
            if (!is_wine) continue;
            std::string cmd = tessera_read_pid_cmdline(pid);
            if (!cmd.empty() && tessera_str_contains_ci(cmd, ".exe") &&
                !tessera_is_launcher_cmdline(cmd) && !tessera_is_wine_infra_cmdline(cmd)) {
              game_running = true;
              break;
            }
          }

          if (game_running) {
            NSRunningApplication *front = [NSWorkspace sharedWorkspace].frontmostApplication;
            const pid_t front_pid = front ? front.processIdentifier : 0;
            bool front_is_launcher = (front_pid == my_pid);
            if (!front_is_launcher && front_pid > 0) {
              std::string fcmd = tessera_read_pid_cmdline(front_pid);
              front_is_launcher = tessera_is_launcher_cmdline(fcmd);
            }

            bool win_visible = true;
            CAMetalLayer *layer = weak_layer;
            if (layer) {
              CALayer *cur = layer;
              for (int depth = 0; cur && depth < 16; depth++) {
                id del = cur.delegate;
                if ([del isKindOfClass:[NSView class]]) {
                  NSWindow *win = ((NSView *)del).window;
                  if (win) {
                    win_visible = win.isVisible && ((win.occlusionState & NSWindowOcclusionStateVisible) != 0);
                  }
                  break;
                }
                cur = cur.superlayer;
              }
            }
            throttle = (!win_visible) || (!front_is_launcher);
          }
        }
        should_throttle.store(throttle, std::memory_order_release);
        if (throttle && !logged_once.exchange(true, std::memory_order_relaxed)) {
          fprintf(stderr, "[tessera-post] throttling background launcher helper to %.1f FPS (pid=%d)\n",
                  target_fps, (int)getpid());
        }
        probe_inflight.store(false, std::memory_order_release);
      });
    }
  }

  static std::mutex &pace_lock = *new std::mutex;
  static uint64_t last_present_ns = 0;

  if (!should_throttle.load(std::memory_order_acquire)) {
    std::lock_guard<std::mutex> g(pace_lock);
    last_present_ns = 0;
    return;
  }

  const uint64_t min_interval_ns = (uint64_t)(1e9 / target_fps);
  uint64_t sleep_ns = 0;
  {
    std::lock_guard<std::mutex> g(pace_lock);
    if (last_present_ns != 0 && now_ns >= last_present_ns && now_ns - last_present_ns < min_interval_ns) {
      sleep_ns = min_interval_ns - (now_ns - last_present_ns);
    } else {
      last_present_ns = now_ns;
    }
  }
  if (sleep_ns > 0) {
    struct timespec ts;
    ts.tv_sec = (time_t)(sleep_ns / 1000000000ULL);
    ts.tv_nsec = (long)(sleep_ns % 1000000000ULL);
    nanosleep(&ts, nullptr);
    std::lock_guard<std::mutex> g(pace_lock);
    last_present_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  }
}

void tessera_post_get_stats(const TesseraPost *P, TesseraPostStats *out_stats) {
  if (!P || !out_stats) return;
  *out_stats = P->stats;
}

void tessera_post_destroy(TesseraPost *P) {
  if (!P) return;
  P->shutting_down.store(true, std::memory_order_release);
  if (P->watchdog_thread.joinable()) P->watchdog_thread.join();
  if (P->pq_ev) {
    const uint64_t val = P->pq_val.load(std::memory_order_acquire);
    [P->pq_ev waitUntilSignaledValue:val timeoutMS:500];
  }
  NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
  if (P->obs_resign) { [nc removeObserver:P->obs_resign]; P->obs_resign = nil; }
  if (P->obs_become) { [nc removeObserver:P->obs_become]; P->obs_become = nil; }
  delete P;
}

}
