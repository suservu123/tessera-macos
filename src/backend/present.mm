#include <unistd.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <fcntl.h>
#include "present_internal.hpp"
#include "diag_capture.hpp"
#include "pso_qos.hpp"
#include "vblank_sync.hpp"
#include "../common/flight_recorder.h"
#include <mach/mach.h>
#include <malloc/malloc.h>
#include <sys/sysctl.h>
#include <cmath>

#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/QuartzCore.h>
#import <MetalFX/MetalFX.h>
#include <dlfcn.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <cstring>
#include <map>
#include <thread>
#include <unordered_set>
#include <algorithm>

namespace d3d12mtl::backend {

namespace {

struct MacdrvFunctions {
  void (*init_display_devices)(int);
  void *(*get_win_data)(uint64_t hwnd);
  void (*release_win_data)(void *data);
  void *(*get_cocoa_window)(uint64_t hwnd, int require_on_screen);
  void *(*create_metal_device)(void);
  void (*release_metal_device)(void *device);
  void *(*view_create_metal_view)(void *view, void *device);
  void *(*view_get_metal_layer)(void *metal_view);
  void (*view_release_metal_view)(void *metal_view);
  void *on_main_thread;
};

const MacdrvFunctions *macdrv() { return (const MacdrvFunctions *)dlsym(RTLD_DEFAULT, "macdrv_functions"); }

NSString *const kPresentSource = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct V { float4 pos [[position]]; };\n"
"vertex V present_vs(uint vid [[vertex_id]]) {\n"
"  float2 uv = float2((vid << 1) & 2, vid & 2);\n"
"  V v; v.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); return v; }\n"
"struct PresentParams {\n"
"  float headroom, ref_nits, tonemap, src_peak_nits;\n"
"  float gamma, contrast, vibrance, dither_amp;\n"
"  uint colorblind_mode, lut_enabled, frame_idx, scale_nearest;\n"
"  float vp_x, vp_y, vp_w, vp_h;\n"
"};\n"
"static inline float ign_noise(float2 p, uint f) {\n"
"  float2 q = p + float2(float(f & 63u) * 5.588238f, float((f >> 6u) & 63u) * 7.123456f);\n"
"  float n1 = fract(52.9829189f * fract(dot(q, float2(0.06711056f, 0.00583715f))));\n"
"  float n2 = fract(52.9829189f * fract(dot(q + float2(17.0f, 31.0f), float2(0.06711056f, 0.00583715f))));\n"
"  return (n1 + n2) - 1.0f;\n"
"}\n"
"static inline float3 apply_daltonize(float3 c, uint mode) {\n"
"  float L = 17.8824f * c.r + 43.5161f * c.g + 4.11935f * c.b;\n"
"  float M = 3.45565f * c.r + 27.1554f * c.g + 3.86714f * c.b;\n"
"  float S = 0.0299566f * c.r + 0.184309f * c.g + 1.46709f * c.b;\n"
"  float l = L, m = M, s = S;\n"
"  if (mode == 1u) l = 2.02344f * M - 2.52581f * S;\n"
"  else if (mode == 2u) m = 0.494207f * L + 1.24827f * S;\n"
"  else if (mode == 3u) s = -0.395913f * L + 0.801109f * M;\n"
"  float3 sim = float3(\n"
"       0.0809444f * l - 0.130504f * m + 0.116721f * s,\n"
"      -0.0102485f * l + 0.0540193f * m - 0.113615f * s,\n"
"      -0.000365297f * l - 0.00412161f * m + 0.693511f * s);\n"
"  float3 err = c - sim;\n"
"  float3 shift = float3(0.0f, 0.7f * err.r + err.g, 0.7f * err.r + err.b);\n"
"  return c + shift;\n"
"}\n"
"static inline float3 apply_post_fx(float3 c, constant PresentParams &P, texture3d<float> lut, float2 pos, bool hdr) {\n"
"  if (P.lut_enabled != 0u) {\n"
"    constexpr sampler ls(filter::linear, address::clamp_to_edge);\n"
"    float3 lc = lut.sample(ls, clamp(c, 0.0f, 1.0f)).rgb;\n"
"    c = hdr ? mix(c, lc, float3(all(c <= 1.0f))) : lc;\n"
"  }\n"
"  if (fabs(P.contrast - 1.0f) > 1e-4f) c = (c - 0.5f) * P.contrast + 0.5f;\n"
"  if (fabs(P.vibrance) > 1e-4f) {\n"
"    float l = dot(c, float3(0.2126f, 0.7152f, 0.0722f));\n"
"    float mx = max(c.r, max(c.g, c.b)), mn = min(c.r, min(c.g, c.b));\n"
"    float sat = mx - mn;\n"
"    c = mix(float3(l), c, 1.0f + P.vibrance * (1.0f - clamp(sat, 0.0f, 1.0f)));\n"
"  }\n"
"  if (fabs(P.gamma - 1.0f) > 1e-4f) c = sign(c) * pow(max(abs(c), 1e-6f), float3(1.0f / max(P.gamma, 0.1f)));\n"
"  if (P.colorblind_mode >= 1u && P.colorblind_mode <= 3u) c = apply_daltonize(c, P.colorblind_mode);\n"
"  if (P.dither_amp > 0.0f) c += ign_noise(pos, P.frame_idx) * P.dither_amp;\n"
"  return hdr ? c : clamp(c, 0.0f, 1.0f);\n"
"}\n"
"static inline float4 sample_src(texture2d<float> src, constant PresentParams &P, float2 pos) {\n"
"  float2 local = pos - float2(P.vp_x, P.vp_y);\n"
"  uint sw = src.get_width(), sh = src.get_height();\n"
"  if (uint(P.vp_w + 0.5f) == sw && uint(P.vp_h + 0.5f) == sh) {\n"
"    uint2 sp = min(uint2(max(local, 0.0f)), uint2(sw - 1u, sh - 1u));\n"
"    return src.read(sp);\n"
"  }\n"
"  float2 uv = local / max(float2(P.vp_w, P.vp_h), 1.0f);\n"
"  if (P.scale_nearest != 0u) {\n"
"    uint2 sp = min(uint2(clamp(uv * float2(sw, sh), 0.0f, float2(sw - 1u, sh - 1u))), uint2(sw - 1u, sh - 1u));\n"
"    return src.read(sp);\n"
"  }\n"
"  constexpr sampler lin(filter::linear, address::clamp_to_edge);\n"
"  return src.sample(lin, uv);\n"
"}\n"
"static inline float pq_encode_nits(float nits) {\n"
"  float y = clamp(nits * (1.0f / 10000.0f), 0.0f, 1.0f);\n"
"  float p = pow(y, 2610.0f / 16384.0f);\n"
"  return pow((3424.0f / 4096.0f + (2413.0f / 128.0f) * p) / (1.0f + (2392.0f / 128.0f) * p), 2523.0f / 32.0f);\n"
"}\n"
"static inline float pq_decode_nits(float pq) {\n"
"  float p = pow(clamp(pq, 0.0f, 1.0f), 32.0f / 2523.0f);\n"
"  float num = max(p - (3424.0f / 4096.0f), 0.0f);\n"
"  float den = max((2413.0f / 128.0f) - (2392.0f / 128.0f) * p, 1e-6f);\n"
"  return 10000.0f * pow(num / den, 16384.0f / 2610.0f);\n"
"}\n"
"fragment float4 present_fs(V in [[stage_in]], texture2d<float> src [[texture(0)]],\n"
"                           texture3d<float> lut [[texture(1)]], constant PresentParams &P [[buffer(0)]]) {\n"
"  float4 s = sample_src(src, P, in.pos.xy);\n"
"  bool any_fx = P.lut_enabled != 0u || P.colorblind_mode != 0u || P.dither_amp > 0.0f ||\n"
"                fabs(P.gamma - 1.0f) > 1e-4f || fabs(P.contrast - 1.0f) > 1e-4f || fabs(P.vibrance) > 1e-4f;\n"
"  if (any_fx) s.rgb = apply_post_fx(s.rgb, P, lut, in.pos.xy, false);\n"
"  return s;\n"
"}\n"
"fragment float4 present_pq_edr_fs(V in [[stage_in]], texture2d<float> src [[texture(0)]],\n"
"                                  texture3d<float> lut [[texture(1)]], constant PresentParams &P [[buffer(0)]]) {\n"
"  float4 s = sample_src(src, P, in.pos.xy);\n"
"  float3 pq = clamp(s.rgb, 0.0f, 1.0f);\n"
"  float3 p = pow(pq, float3(32.0f / 2523.0f));\n"
"  float3 num = max(p - (3424.0f / 4096.0f), 0.0f);\n"
"  float3 den = max((2413.0f / 128.0f) - (2392.0f / 128.0f) * p, 1e-6f);\n"
"  float3 nits = 10000.0f * pow(num / den, float3(16384.0f / 2610.0f));\n"
"  float H = clamp(P.headroom, 1.0f, 16.0f);\n"
"  float ref = max(P.ref_nits, 1.0f);\n"
"  // V1: ITU-R BT.2390-10 Hermite EETF in PQ domain (preserves hue & highlight roll-off).\n"
"  if (P.tonemap > 0.5f) {\n"
"    float peak_src = clamp(P.src_peak_nits, ref, 10000.0f);\n"
"    float peak_dst = clamp(H * ref, 80.0f, 10000.0f);\n"
"    float E1_lin = max(nits.r, max(nits.g, nits.b));\n"
"    if (peak_src > peak_dst && E1_lin > 1e-4f) {\n"
"      float pq_src_max = max(pq_encode_nits(peak_src), 1e-5f);\n"
"      float maxLum = clamp(pq_encode_nits(peak_dst) / pq_src_max, 0.05f, 1.0f);\n"
"      float E1 = clamp(pq_encode_nits(E1_lin) / pq_src_max, 0.0f, 1.0f);\n"
"      float KS = 1.5f * maxLum - 0.5f;\n"
"      if (E1 > KS) {\n"
"        float b = clamp((E1 - KS) / max(1.0f - KS, 1e-5f), 0.0f, 1.0f);\n"
"        float b2 = b * b, b3 = b2 * b;\n"
"        float E2 = (2.0f * b3 - 3.0f * b2 + 1.0f) * KS + (b3 - 2.0f * b2 + b) * (1.0f - KS) + (-2.0f * b3 + 3.0f * b2) * maxLum;\n"
"        float E2_lin = pq_decode_nits(E2 * pq_src_max);\n"
"        nits *= (E2_lin / E1_lin);\n"
"      }\n"
"    }\n"
"  }\n"
"  float3 c2020 = nits * (1.0f / ref);\n"
"  // V1: direct BT.2020 -> Extended Linear Display P3 (native wide gamut on Apple XDR / Studio Display).\n"
"  float3 cp3 = float3(\n"
"       1.34357825f * c2020.r - 0.28217967f * c2020.g - 0.06139858f * c2020.b,\n"
"      -0.06529745f * c2020.r + 1.07578792f * c2020.g - 0.01049047f * c2020.b,\n"
"       0.00282179f * c2020.r - 0.01959849f * c2020.g + 1.01677671f * c2020.b);\n"
"  cp3 = select(cp3, float3(0.0f), !isfinite(cp3));\n"
"  bool any_fx = P.lut_enabled != 0u || P.colorblind_mode != 0u ||\n"
"                fabs(P.gamma - 1.0f) > 1e-4f || fabs(P.contrast - 1.0f) > 1e-4f || fabs(P.vibrance) > 1e-4f;\n"
"  if (any_fx) cp3 = apply_post_fx(cp3, P, lut, in.pos.xy, true);\n"
"  return float4(clamp(cp3, -H, P.tonemap > 0.5f ? H : 16.0f), 1.0f);\n"
"}\n"
"struct OsdV { float4 pos [[position]]; float2 uv; };\n"
"vertex OsdV present_osd_vs(uint vid [[vertex_id]]) {\n"
"  float2 uv = float2((vid << 1) & 2, vid & 2);\n"
"  OsdV v; v.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); v.uv = uv; return v;\n"
"}\n"
"#define R_(a,b,c,d,e) (((a)<<4u)|((b)<<3u)|((c)<<2u)|((d)<<1u)|(e))\n"
"#define G56(r0,r1,r2,r3,r4,r5) (((r0)<<25u)|((r1)<<20u)|((r2)<<15u)|((r3)<<10u)|((r4)<<5u)|(r5))\n"
"static inline uint glyph56(uint ch) {\n"
"  switch (ch) {\n"
"  case 'F': return G56(R_(1,1,1,1,1), R_(1,0,0,0,0), R_(1,1,1,1,0), R_(1,0,0,0,0), R_(1,0,0,0,0), R_(1,0,0,0,0));\n"
"  case 'G': return G56(R_(0,1,1,1,0), R_(1,0,0,0,0), R_(1,0,1,1,1), R_(1,0,0,0,1), R_(1,0,0,0,1), R_(0,1,1,1,0));\n"
"  case ':': return G56(R_(0,0,0,0,0), R_(0,0,1,0,0), R_(0,0,0,0,0), R_(0,0,0,0,0), R_(0,0,1,0,0), R_(0,0,0,0,0));\n"
"  case 'A': return G56(R_(0,1,1,1,0), R_(1,0,0,0,1), R_(1,0,0,0,1), R_(1,1,1,1,1), R_(1,0,0,0,1), R_(1,0,0,0,1));\n"
"  case 'N': return G56(R_(1,0,0,0,1), R_(1,1,0,0,1), R_(1,0,1,0,1), R_(1,0,0,1,1), R_(1,0,0,0,1), R_(1,0,0,0,1));\n"
"  case 'R': return G56(R_(1,1,1,1,0), R_(1,0,0,0,1), R_(1,1,1,1,0), R_(1,0,1,0,0), R_(1,0,0,1,0), R_(1,0,0,0,1));\n"
"  case 'M': return G56(R_(1,0,0,0,1), R_(1,1,0,1,1), R_(1,0,1,0,1), R_(1,0,0,0,1), R_(1,0,0,0,1), R_(1,0,0,0,1));\n"
"  case 'E': return G56(R_(1,1,1,1,1), R_(1,0,0,0,0), R_(1,1,1,1,0), R_(1,0,0,0,0), R_(1,0,0,0,0), R_(1,1,1,1,1));\n"
"  case 'T': return G56(R_(1,1,1,1,1), R_(0,0,1,0,0), R_(0,0,1,0,0), R_(0,0,1,0,0), R_(0,0,1,0,0), R_(0,0,1,0,0));\n"
"  case 'L': return G56(R_(1,0,0,0,0), R_(1,0,0,0,0), R_(1,0,0,0,0), R_(1,0,0,0,0), R_(1,0,0,0,0), R_(1,1,1,1,1));\n"
"  case 'X': return G56(R_(1,0,0,0,1), R_(0,1,0,1,0), R_(0,0,1,0,0), R_(0,1,0,1,0), R_(1,0,0,0,1), R_(1,0,0,0,1));\n"
"  case 'O': return G56(R_(0,1,1,1,0), R_(1,0,0,0,1), R_(1,0,0,0,1), R_(1,0,0,0,1), R_(1,0,0,0,1), R_(0,1,1,1,0));\n"
"  case 'D': return G56(R_(1,1,1,1,0), R_(1,0,0,0,1), R_(1,0,0,0,1), R_(1,0,0,0,1), R_(1,0,0,0,1), R_(1,1,1,1,0));\n"
"  case 'I': return G56(R_(1,1,1,1,1), R_(0,0,1,0,0), R_(0,0,1,0,0), R_(0,0,1,0,0), R_(0,0,1,0,0), R_(1,1,1,1,1));\n"
"  case 'C': return G56(R_(0,1,1,1,0), R_(1,0,0,0,1), R_(1,0,0,0,0), R_(1,0,0,0,0), R_(1,0,0,0,1), R_(0,1,1,1,0));\n"
"  case 'S': return G56(R_(0,1,1,1,1), R_(1,0,0,0,0), R_(0,1,1,1,0), R_(0,0,0,0,1), R_(0,0,0,0,1), R_(1,1,1,1,0));\n"
"  case 'V': return G56(R_(1,0,0,0,1), R_(1,0,0,0,1), R_(1,0,0,0,1), R_(1,0,0,0,1), R_(0,1,0,1,0), R_(0,0,1,0,0));\n"
"  case 'U': return G56(R_(1,0,0,0,1), R_(1,0,0,0,1), R_(1,0,0,0,1), R_(1,0,0,0,1), R_(1,0,0,0,1), R_(0,1,1,1,0));\n"
"  case '1': return G56(R_(0,0,1,0,0), R_(0,1,1,0,0), R_(0,0,1,0,0), R_(0,0,1,0,0), R_(0,0,1,0,0), R_(0,1,1,1,0));\n"
"  case '2': return G56(R_(0,1,1,1,0), R_(1,0,0,0,1), R_(0,0,0,1,0), R_(0,0,1,0,0), R_(0,1,0,0,0), R_(1,1,1,1,1));\n"
"  case '3': return G56(R_(1,1,1,1,0), R_(0,0,0,0,1), R_(0,1,1,1,0), R_(0,0,0,0,1), R_(0,0,0,0,1), R_(1,1,1,1,0));\n"
"  case '4': return G56(R_(1,0,0,1,0), R_(1,0,0,1,0), R_(1,0,0,1,0), R_(1,1,1,1,1), R_(0,0,0,1,0), R_(0,0,0,1,0));\n"
"  default: return 0u;\n"
"  }\n"
"}\n"
"struct OsdParams { int mode; uint pad0, pad1, pad2; };\n"
"fragment float4 present_osd_fs(OsdV in [[stage_in]], constant OsdParams &P [[buffer(0)]]) {\n"
"  const float2 sz = float2(180.0, 26.0);\n"
"  float2 p = in.uv * sz;\n"
"  float2 q = abs(p - 0.5 * sz) - (0.5 * sz - float2(5.0));\n"
"  float dist = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - 5.0;\n"
"  if (dist > 0.5) discard_fragment();\n"
"  float edge = clamp(0.5 - dist, 0.0, 1.0);\n"
"  float3 accent = P.mode == 100 ? float3(0.98, 0.22, 0.24)\n"
"                : P.mode == 101 ? float3(0.18, 0.92, 0.52)\n"
"                : P.mode >= 1 ? float3(0.18, 0.92, 0.52) : float3(1.0, 0.55, 0.20);\n"
"  float3 col = p.x < 6.0 ? accent : float3(0.06, 0.08, 0.11);\n"
"  float a = (p.x < 6.0 ? 0.95 : 0.86) * edge;\n"
"  int gx = int((p.x - 14.0) * 0.5), gy = int((p.y - 7.0) * 0.5);\n"
"  if (gx >= 0 && gy >= 0 && gy < 6) {\n"
"    int ci = gx / 6, cc = gx % 6;\n"
"    if (cc < 5 && ci < 14) {\n"
"      const constant char *s = P.mode == 100 ? \"DIAG: REC     \"\n"
"                             : P.mode == 101 ? \"DIAG: SAVED   \"\n"
"                             : P.mode == 0   ? \"FG: OFF       \"\n"
"                             : P.mode < 0    ? \"FG: AUTO      \"\n"
"                             : P.pad0 != 0   ? (P.mode >= 4 ? \"FG: DXM 4X    \" : P.mode == 3 ? \"FG: DXM 3X    \" : \"FG: DXM 2X    \")\n"
"                                             : (P.mode >= 4 ? \"FG: ANR 4X    \" : P.mode == 3 ? \"FG: ANR 3X    \" : \"FG: ANR 2X    \");\n"
"      uint g = glyph56(uint(uchar(s[ci])));\n"
"      if ((g >> uint((5 - gy) * 5 + (4 - cc))) & 1u) { col = float3(0.97, 0.99, 1.0); a = 0.98 * edge; }\n"
"    }\n"
"  }\n"
"  return float4(col, a);\n"
"}\n";

}

uint32_t bytes_per_pixel(MTLPixelFormat f) {
  switch (f) {
  case MTLPixelFormatBGRA8Unorm: case MTLPixelFormatBGRA8Unorm_sRGB: case MTLPixelFormatRGBA8Unorm:
  case MTLPixelFormatRGBA8Unorm_sRGB: case MTLPixelFormatRGB10A2Unorm: case MTLPixelFormatBGR10A2Unorm: return 4;
  case MTLPixelFormatRGBA16Float: return 8;
  default: return 0;
  }
}

float half_to_float(uint16_t h) {
  uint32_t s = (h >> 15) & 1, e = (h >> 10) & 0x1f, m = h & 0x3ff;
  float v = e == 0 ? m / 1024.0f / 16384.0f : e == 31 ? 65504.0f : (1.0f + m / 1024.0f) * std::ldexp(1.0f, (int)e - 15);
  return s ? -v : v;
}

void write_screenshot(const char *dir, uint64_t n, id<MTLBuffer> buf, MTLPixelFormat f, uint32_t w, uint32_t h, uint32_t bpr,
                      uint32_t scale) {
  std::string path = std::string(dir) + "/frame" + std::to_string(n) + (scale == 1 ? "_full" : "") + ".ppm";
  FILE *out = fopen(path.c_str(), "wb");
  if (!out) return;
  uint32_t ow = w / scale, oh = h / scale;
  fprintf(out, "P6\n%u %u\n255\n", ow, oh);
  const uint8_t *base = (const uint8_t *)buf.contents;
  for (uint32_t y = 0; y < oh; y++)
    for (uint32_t x = 0; x < ow; x++) {
      const uint8_t *p = base + (size_t)(y * scale) * bpr + (size_t)(x * scale) * bytes_per_pixel(f);
      uint8_t rgb[3];
      uint32_t v;
      switch (f) {
      case MTLPixelFormatBGRA8Unorm: case MTLPixelFormatBGRA8Unorm_sRGB: rgb[0] = p[2]; rgb[1] = p[1]; rgb[2] = p[0]; break;
      case MTLPixelFormatRGB10A2Unorm:
        memcpy(&v, p, 4);
        rgb[0] = (uint8_t)((v & 0x3ff) >> 2); rgb[1] = (uint8_t)(((v >> 10) & 0x3ff) >> 2); rgb[2] = (uint8_t)(((v >> 20) & 0x3ff) >> 2);
        break;
      case MTLPixelFormatBGR10A2Unorm:
        memcpy(&v, p, 4);
        rgb[2] = (uint8_t)((v & 0x3ff) >> 2); rgb[1] = (uint8_t)(((v >> 10) & 0x3ff) >> 2); rgb[0] = (uint8_t)(((v >> 20) & 0x3ff) >> 2);
        break;
      case MTLPixelFormatRGBA16Float:
        for (int c = 0; c < 3; c++) {
          uint16_t hv;
          memcpy(&hv, p + c * 2, 2);
          float fv = std::min(1.0f, std::max(0.0f, half_to_float(hv)));
          rgb[c] = (uint8_t)(std::pow(fv, 1.0f / 2.2f) * 255.0f + 0.5f);
        }
        break;
      default: rgb[0] = p[0]; rgb[1] = p[1]; rgb[2] = p[2]; break;
      }
      fwrite(rgb, 1, 3, out);
    }
  fclose(out);
  BLOG("screenshot %s (%ux%u, format %lu)", path.c_str(), ow, oh, (unsigned long)f);
}

namespace {

bool screen_supports_edr() {
  if (const char *e = getenv("D3D12MTL_HDR"); e && e[0] == '0') return false;
  if (Class screen = NSClassFromString(@"NSScreen")) {
    id main = [screen valueForKey:@"mainScreen"];
    NSNumber *v = main ? [main valueForKey:@"maximumPotentialExtendedDynamicRangeColorComponentValue"] : nil;
    if (v && v.doubleValue > 1.01) return true;
  }
  return false;
}

id<MTLRenderPipelineState> present_pso(Device *d, MTLPixelFormat fmt, bool pq_edr, std::string &error) {
  static std::mutex &lock = *new std::mutex;
  struct Entry { const void *dev; MTLPixelFormat fmt; bool pq_edr; id<MTLRenderPipelineState> pso; };
  static auto &cache = *new std::vector<Entry>;
  const void *dev_key = (__bridge const void *)d->mtl;
  {
    std::lock_guard<std::mutex> g(lock);
    for (const auto &e : cache)
      if (e.dev == dev_key && e.fmt == fmt && e.pq_edr == pq_edr) return e.pso;
  }
  NSError *err = nil;
  MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
  ld.source = kPresentSource;
  id<MTLLibrary> lib = [d->compiler newLibraryWithDescriptor:ld error:&err];
  if (!lib) { error = std::string("present shader: ") + err.localizedDescription.UTF8String; return nil; }
  MTL4LibraryFunctionDescriptor *vf = [MTL4LibraryFunctionDescriptor new];
  vf.library = lib; vf.name = @"present_vs";
  MTL4LibraryFunctionDescriptor *ff = [MTL4LibraryFunctionDescriptor new];
  ff.library = lib; ff.name = pq_edr ? @"present_pq_edr_fs" : @"present_fs";
  MTL4RenderPipelineDescriptor *rpd = [MTL4RenderPipelineDescriptor new];
  rpd.vertexFunctionDescriptor = vf;
  rpd.fragmentFunctionDescriptor = ff;
  rpd.colorAttachments[0].pixelFormat = fmt;
  id<MTLRenderPipelineState> pso = [d->compiler newRenderPipelineStateWithDescriptor:rpd compilerTaskOptions:nil error:&err];
  if (!pso) { error = std::string("present pipeline: ") + err.localizedDescription.UTF8String; return nil; }
  {
    std::lock_guard<std::mutex> g(lock);
    if (cache.size() >= 16) cache.erase(cache.begin());
    cache.push_back({dev_key, fmt, pq_edr, pso});
  }
  return pso;
}

void fill_adapter(id<MTLDevice> mtl, d3dmtl_device_create *a) {
  snprintf(a->name, sizeof(a->name), "%s", mtl.name.UTF8String);
  a->recommended_working_set = mtl.recommendedMaxWorkingSetSize;
  a->max_buffer_length = mtl.maxBufferLength;
  a->current_allocated = mtl.currentAllocatedSize;
  uint64_t ram = 0;
  size_t len = sizeof(ram);
  if (sysctlbyname("hw.memsize", &ram, &len, nullptr, 0) == 0) a->total_memory = ram;
  task_vm_info_data_t vm;
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm, &count) == KERN_SUCCESS) a->process_footprint = vm.phys_footprint;
  a->supports_metal4 = [mtl supportsFamily:MTLGPUFamilyMetal4];

  a->edr_headroom_x100 = 100;
  if (Class screen = NSClassFromString(@"NSScreen")) {
    id main = [screen valueForKey:@"mainScreen"];
    NSNumber *v = main ? [main valueForKey:@"maximumPotentialExtendedDynamicRangeColorComponentValue"] : nil;
    if (v && v.doubleValue > 1.0) a->edr_headroom_x100 = (uint32_t)(v.doubleValue * 100.0);
  }
  a->argument_buffers_tier = (uint32_t)mtl.argumentBuffersSupport;
  a->gpu_family_apple = 0;
  for (int n = 12; n >= 1; n--)
    if ([mtl supportsFamily:(MTLGPUFamily)(MTLGPUFamilyApple1 + n - 1)]) { a->gpu_family_apple = n; break; }
}

}

uint32_t adapter_info(d3dmtl_device_create *a) {
  id<MTLDevice> mtl = MTLCreateSystemDefaultDevice();
  if (!mtl) return D3DMTL_E_FAIL;
  fill_adapter(mtl, a);
  return D3DMTL_OK;
}

bool swapchain_is_hdr10_pq(const SwapChain *S, id<MTLTexture> src) {
  if (!S || !src) return false;
  const bool is_rgb10 = src.pixelFormat == MTLPixelFormatRGB10A2Unorm || src.pixelFormat == MTLPixelFormatBGR10A2Unorm;
  if (!is_rgb10) return false;

  return S->color_space == 12;
}

static void apply_layer_colorspace(CAMetalLayer *layer, uint32_t cs) {

  const bool edr = (cs == 12 || cs == 1);
  CFStringRef name = (cs == 12) ? kCGColorSpaceExtendedLinearDisplayP3
                   : (cs == 1)  ? kCGColorSpaceExtendedLinearSRGB
                                : kCGColorSpaceSRGB;
  CGColorSpaceRef space = CGColorSpaceCreateWithName(name);
  layer.colorspace = space;
  CGColorSpaceRelease(space);
  layer.wantsExtendedDynamicRangeContent = edr;
  layer.EDRMetadata = nil;
  BLOG("swap chain: colour space %u (%s)", cs,
       cs == 12 ? "HDR10 PQ -> Extended Linear Display P3 EDR (BT.2390)"
       : cs == 1 ? "scRGB, Extended Linear sRGB EDR" : "SDR sRGB");
}

static void refresh_edr_headroom(SwapChain *S, bool force = false) {
  if (!S || !S->layer) return;
  const double now = CACurrentMediaTime();
  if (!force && now - S->edr_poll_t < 0.15) return;
  if (S->edr_busy->exchange(true, std::memory_order_acq_rel)) return;
  S->edr_poll_t = now;
  CAMetalLayer *layer = S->layer;
  auto hr = S->edr_headroom;
  auto bs = S->backing_scale;
  auto hz = S->refresh_hz;
  auto busy = S->edr_busy;
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      @try {
        id scr = nil;
        id view = (id)layer.delegate;
        if (view && [view respondsToSelector:sel_registerName("window")]) {
          id win = ((id (*)(id, SEL))objc_msgSend)(view, sel_registerName("window"));
          if (win && [win respondsToSelector:sel_registerName("screen")])
            scr = ((id (*)(id, SEL))objc_msgSend)(win, sel_registerName("screen"));
        }
        if (!scr) {
          if (Class screenCls = NSClassFromString(@"NSScreen"))
            scr = [screenCls valueForKey:@"mainScreen"];
        }
        NSNumber *v = scr ? [scr valueForKey:@"maximumExtendedDynamicRangeColorComponentValue"] : nil;
        const float h = (v && v.doubleValue > 1.0) ? (float)std::clamp(v.doubleValue, 1.0, 16.0) : 1.0f;
        const float prev = hr->exchange(h, std::memory_order_relaxed);
        if (std::fabs(h - prev) >= 0.25f)
          BLOG("swap chain: live EDR headroom %.2fx -> %.2fx", prev, h);
        NSNumber *sf = scr ? [scr valueForKey:@"backingScaleFactor"] : nil;
        if (sf && sf.doubleValue >= 0.5 && sf.doubleValue <= 4.0)
          bs->store((float)sf.doubleValue, std::memory_order_relaxed);
        NSNumber *mfps = scr ? [scr valueForKey:@"maximumFramesPerSecond"] : nil;
        if (mfps && mfps.doubleValue >= 24.0 && mfps.doubleValue <= 360.0)
          hz->store((float)mfps.doubleValue, std::memory_order_relaxed);
      } @catch (id) {}
    }
    busy->store(false, std::memory_order_release);
  });
}

struct PresentParamsCPU {
  float headroom, ref_nits, tonemap, src_peak_nits;
  float gamma, contrast, vibrance, dither_amp;
  uint32_t colorblind_mode, lut_enabled, frame_idx, scale_nearest;
  float vp_x, vp_y, vp_w, vp_h;
};

static id<MTLTexture> dummy_lut_texture(Device *d) {
  static std::mutex &lk = *new std::mutex;
  static std::unordered_map<const void *, id<MTLTexture>> &m = *new std::unordered_map<const void *, id<MTLTexture>>;
  std::lock_guard<std::mutex> g(lk);
  const void *k = (__bridge const void *)d->mtl;
  if (auto it = m.find(k); it != m.end()) return it->second;
  MTLTextureDescriptor *td = [MTLTextureDescriptor new];
  td.textureType = MTLTextureType3D;
  td.pixelFormat = MTLPixelFormatRGBA16Float;
  td.width = td.height = td.depth = 1;
  td.usage = MTLTextureUsageShaderRead;
  td.storageMode = MTLStorageModeShared;
  id<MTLTexture> t = [d->mtl newTextureWithDescriptor:td];
  if (t) {
    uint16_t px[4] = {0, 0, 0, 0x3c00};
    [t replaceRegion:MTLRegionMake3D(0, 0, 0, 1, 1, 1) mipmapLevel:0 slice:0 withBytes:px bytesPerRow:8 bytesPerImage:8];
    d->add(t);
    d->commit_residency();
  }
  m[k] = t;
  return t;
}

static id<MTLTexture> load_cube_lut_3d(Device *d, const char *path) {
  if (!path || !*path) return nil;
  FILE *f = fopen(path, "r");
  if (!f) { BERR("LUT: failed to open '%s'", path); return nil; }
  int sz = 0;
  std::vector<float> vals;
  char line[256];
  while (fgets(line, sizeof(line), f)) {
    char *s = line;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '#' || *s == '\n' || *s == '\r' || !*s) continue;
    if (strncmp(s, "LUT_3D_SIZE", 11) == 0) {
      sz = atoi(s + 11);
      if (sz < 2 || sz > 65) { fclose(f); BERR("LUT: invalid LUT_3D_SIZE %d", sz); return nil; }
      vals.reserve((size_t)sz * sz * sz * 3);
      continue;
    }
    if (isalpha((unsigned char)*s)) continue;
    float r = 0, g = 0, b = 0;
    if (sscanf(s, "%f %f %f", &r, &g, &b) == 3) {
      vals.push_back(r); vals.push_back(g); vals.push_back(b);
    }
  }
  fclose(f);
  if (sz < 2 || vals.size() < (size_t)sz * sz * sz * 3) {
    BERR("LUT: incomplete .cube data in '%s' (got %zu triplets, want %zu)", path, vals.size() / 3, (size_t)sz * sz * sz);
    return nil;
  }
  std::vector<uint16_t> f16((size_t)sz * sz * sz * 4);
  auto f2h = [](float x) -> uint16_t { __fp16 h = (__fp16)x; uint16_t u; memcpy(&u, &h, 2); return u; };
  for (size_t i = 0; i < (size_t)sz * sz * sz; i++) {
    f16[i * 4 + 0] = f2h(vals[i * 3 + 0]);
    f16[i * 4 + 1] = f2h(vals[i * 3 + 1]);
    f16[i * 4 + 2] = f2h(vals[i * 3 + 2]);
    f16[i * 4 + 3] = 0x3c00;
  }
  MTLTextureDescriptor *td = [MTLTextureDescriptor new];
  td.textureType = MTLTextureType3D;
  td.pixelFormat = MTLPixelFormatRGBA16Float;
  td.width = td.height = td.depth = (NSUInteger)sz;
  td.usage = MTLTextureUsageShaderRead;
  td.storageMode = MTLStorageModeShared;
  id<MTLTexture> tex = [d->mtl newTextureWithDescriptor:td];
  if (tex) {
    [tex replaceRegion:MTLRegionMake3D(0, 0, 0, (NSUInteger)sz, (NSUInteger)sz, (NSUInteger)sz)
           mipmapLevel:0 slice:0 withBytes:f16.data()
           bytesPerRow:(NSUInteger)sz * 8 bytesPerImage:(NSUInteger)sz * (NSUInteger)sz * 8];
    d->add(tex);
    d->commit_residency();
    BLOG("LUT: loaded %dx%dx%d 3D .cube LUT from '%s'", sz, sz, sz, path);
  }
  return tex;
}

static uint32_t parse_colorblind_mode() {
  const char *e = getenv("D3D12MTL_COLORBLIND");
  if (!e || !*e) return 0u;
  if (strcasecmp(e, "protan") == 0 || strcasecmp(e, "protanopia") == 0 || strcmp(e, "1") == 0) return 1u;
  if (strcasecmp(e, "deutan") == 0 || strcasecmp(e, "deuteranopia") == 0 || strcmp(e, "2") == 0) return 2u;
  if (strcasecmp(e, "tritan") == 0 || strcasecmp(e, "tritanopia") == 0 || strcmp(e, "3") == 0) return 3u;
  return 0u;
}

static MTLViewport compute_present_viewport(uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h,
                                            bool *out_nearest, bool *out_need_clear) {
  *out_nearest = false;
  *out_need_clear = false;
  MTLViewport vp = {0, 0, (double)dst_w, (double)dst_h, 0, 1};
  const char *sm = getenv("D3D12MTL_SCALE_MODE");
  if (!sm || !*sm || strcasecmp(sm, "stretch") == 0 || !src_w || !src_h || !dst_w || !dst_h) return vp;
  if (strcasecmp(sm, "integer") == 0) {
    const uint32_t k = std::max(1u, std::min(dst_w / src_w, dst_h / src_h));
    const double vw = (double)(src_w * k), vh = (double)(src_h * k);
    if (vw <= dst_w && vh <= dst_h) {
      vp.originX = std::floor(((double)dst_w - vw) * 0.5);
      vp.originY = std::floor(((double)dst_h - vh) * 0.5);
      vp.width = vw;
      vp.height = vh;
      *out_nearest = true;
      *out_need_clear = (vw < dst_w || vh < dst_h);
      return vp;
    }
  }
  const double sa = (double)src_w / (double)src_h;
  const double da = (double)dst_w / (double)dst_h;
  if (strcasecmp(sm, "fit") == 0) {
    if (std::fabs(sa - da) > 1e-3) {
      if (sa > da) {
        vp.height = std::round((double)dst_w / sa);
        vp.originY = std::floor(((double)dst_h - vp.height) * 0.5);
      } else {
        vp.width = std::round((double)dst_h * sa);
        vp.originX = std::floor(((double)dst_w - vp.width) * 0.5);
      }
      *out_need_clear = true;
    }
  } else if (strcasecmp(sm, "fill") == 0) {
    if (std::fabs(sa - da) > 1e-3) {
      if (sa > da) {
        vp.width = std::round((double)dst_h * sa);
        vp.originX = std::floor(((double)dst_w - vp.width) * 0.5);
      } else {
        vp.height = std::round((double)dst_w / sa);
        vp.originY = std::floor(((double)dst_h - vp.height) * 0.5);
      }
    }
  }
  return vp;
}

static void write_present_params(SwapChain *S, const MTLViewport &vp, bool scale_nearest, MTLPixelFormat dst_fmt,
                                 id<MTLBuffer> dst_buf = nil) {
  id<MTLBuffer> target = dst_buf ? dst_buf : (S ? S->hdr_params : nil);
  if (!S || !target) return;
  if (!S->lut_loaded) {
    S->lut_loaded = true;
    if (const char *lp = getenv("D3D12MTL_LUT")) S->lut_tex = load_cube_lut_3d(S->device, lp);
  }
  const float raw_hr = S->edr_headroom->load(std::memory_order_relaxed);
  const float eff_hr = S->probe ? raw_hr : pacing_battery_edr_cap(raw_hr);
  const bool dither_on = !S->probe && (live_value("D3D12MTL_DITHER", 1.0) > 0.5);
  float dither_amp = 0.0f;
  if (dither_on && !S->hdr10_active) {
    if (dst_fmt == MTLPixelFormatBGRA8Unorm || dst_fmt == MTLPixelFormatRGBA8Unorm ||
        dst_fmt == MTLPixelFormatBGRA8Unorm_sRGB || dst_fmt == MTLPixelFormatRGBA8Unorm_sRGB)
      dither_amp = 1.0f / 255.0f;
    else if (dst_fmt == MTLPixelFormatRGB10A2Unorm || dst_fmt == MTLPixelFormatBGR10A2Unorm)
      dither_amp = 1.0f / 1023.0f;
  }
  PresentParamsCPU p{};
  p.headroom = eff_hr;
  p.ref_nits = (float)live_value("D3D12MTL_HDR_REF_NITS", 203.0);
  p.tonemap = (float)live_value("D3D12MTL_HDR_TONEMAP", 1.0);
  p.src_peak_nits = std::max(S->hdr_max_cll, S->hdr_max_mastering);
  if (p.src_peak_nits < 203.0f) p.src_peak_nits = 1000.0f;
  p.gamma = (float)live_value("D3D12MTL_GAMMA", 1.0);
  p.contrast = (float)live_value("D3D12MTL_CONTRAST", 1.0);
  p.vibrance = (float)live_value("D3D12MTL_VIBRANCE", 0.0);
  p.dither_amp = dither_amp;
  p.colorblind_mode = parse_colorblind_mode();
  p.lut_enabled = S->lut_tex ? 1u : 0u;
  p.frame_idx = (uint32_t)S->presents;
  p.scale_nearest = scale_nearest ? 1u : 0u;
  p.vp_x = (float)vp.originX;
  p.vp_y = (float)vp.originY;
  p.vp_w = (float)vp.width;
  p.vp_h = (float)vp.height;
  memcpy(target.contents, &p, sizeof(p));
}

void update_hdr_params(SwapChain *S) {
  if (!S || !S->hdr_params) return;
  if (S->hdr10_active || (CACurrentMediaTime() - S->edr_poll_t) >= 2.0) refresh_edr_headroom(S);
  MTLViewport vp = {0, 0, (double)std::max(1u, S->width), (double)std::max(1u, S->height), 0, 1};
  write_present_params(S, vp, false, S->layer ? S->layer.pixelFormat : MTLPixelFormatBGRA8Unorm);
}

double present_display_refresh_hz(SwapChain *S) {
  if (!S || !S->refresh_hz) return 120.0;
  const float hz = S->refresh_hz->load(std::memory_order_relaxed);
  if (hz >= 24.0f && hz <= 360.0f) return (double)hz;
  return 120.0;
}

id<MTLTexture> present_lut_texture(SwapChain *S) {
  if (!S) return nil;
  return S->lut_tex ? S->lut_tex : dummy_lut_texture(S->device);
}

MTLViewport present_prepare_pass(SwapChain *S, uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h,
                                 MTLPixelFormat dst_fmt, bool *out_need_clear, id<MTLBuffer> dst_params) {
  bool scale_nearest = false, need_clear = false;
  MTLViewport vp = compute_present_viewport(src_w, src_h, dst_w, dst_h, &scale_nearest, &need_clear);
  write_present_params(S, vp, scale_nearest, dst_fmt, dst_params);
  if (out_need_clear) *out_need_clear = need_clear;
  return vp;
}

static void sync_swapchain_hdr10_mode(SwapChain *S, id<MTLTexture> src) {
  const bool want_hdr10 = swapchain_is_hdr10_pq(S, src);
  if (want_hdr10 == S->hdr10_active) return;
  fg_queue_idle(S);
  std::string error;
  if (want_hdr10) {
    if (!S->pso_pq_edr) S->pso_pq_edr = present_pso(S->device, MTLPixelFormatRGBA16Float, true, error);
    if (!S->pso_pq_edr) { BERR("%s", error.c_str()); return; }
    S->layer.pixelFormat = MTLPixelFormatRGBA16Float;
    apply_layer_colorspace(S->layer, 12u);
    S->hdr10_active = true;
    BLOG("swap chain: switched 10-bit output to HDR10 PQ -> Extended Linear EDR (cs=%u)", S->color_space);
  } else {
    const MTLPixelFormat fmt = S->color_space == 1 ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGR10A2Unorm;
    id<MTLRenderPipelineState> pso = present_pso(S->device, fmt, false, error);
    if (!pso) { BERR("%s", error.c_str()); return; }
    S->pso = pso;
    S->layer.pixelFormat = fmt;
    apply_layer_colorspace(S->layer, S->color_space == 1 ? 1u : 0u);
    S->hdr10_active = false;
    BLOG("swap chain: restored 10-bit output to SDR sRGB (cs=%u)", S->color_space);
  }
}

static void sync_layer_retina_bounds(CAMetalLayer *layer, uint32_t width, uint32_t height) {
  if (!layer || !width || !height) return;
  layer.contentsGravity = kCAGravityResize;
  CALayer *super_layer = layer.superlayer;
  if (super_layer) {
    CGRect sb = super_layer.bounds;
    CGRect lb = layer.bounds;
    if (sb.size.width > 0 && sb.size.height > 0 && lb.size.width > 0 && lb.size.height > 0) {
      const double rx = sb.size.width / lb.size.width;
      const double ry = sb.size.height / lb.size.height;
      if (rx > 1.75 && rx < 2.25 && ry > 1.75 && ry < 2.25) {
        layer.frame = sb;
      }
    }
  }
  layer.drawableSize = CGSizeMake(width, height);
  if (layer.bounds.size.width > 0 && layer.bounds.size.height > 0) {
    const CGFloat sx = (CGFloat)width / layer.bounds.size.width;
    const CGFloat sy = (CGFloat)height / layer.bounds.size.height;
    layer.contentsScale = fmax((CGFloat)1.0, fmax(sx, sy));
  }
}

uint32_t swapchain_create(d3dmtl_swapchain_create *a) {
  ensure_app_lifecycle_observers();
  Device *d = dev(a->device);
  const MacdrvFunctions *m = macdrv();
  if (!m || !m->get_win_data || !m->view_create_metal_view || !m->view_get_metal_layer) {
    snprintf(a->error, sizeof(a->error), "winemac.drv's macdrv_functions not found (window output needs Wine's Mac driver)");
    BERR("%s", a->error);
    return D3DMTL_E_FAIL;
  }
  void *data = m->get_win_data(a->hwnd);
  if (!data) {
    snprintf(a->error, sizeof(a->error), "no Mac window data for HWND %#llx", (unsigned long long)a->hwnd);
    BERR("%s", a->error);
    return D3DMTL_E_FAIL;
  }
  void *client_view = ((void **)data)[3];
  void *metal_view = client_view ? m->view_create_metal_view(client_view, (__bridge void *)d->mtl) : nullptr;
  m->release_win_data(data);
  if (!metal_view) {
    snprintf(a->error, sizeof(a->error), "could not create a Metal view in the window");
    BERR("%s", a->error);
    return D3DMTL_E_FAIL;
  }
  CAMetalLayer *layer = (__bridge CAMetalLayer *)m->view_get_metal_layer(metal_view);

  std::string error;
  id<MTLRenderPipelineState> pso = present_pso(d, (MTLPixelFormat)a->layer_format, false, error);
  if (!pso) {
    snprintf(a->error, sizeof(a->error), "%s", error.c_str());
    if (m->view_release_metal_view) m->view_release_metal_view(metal_view);
    return D3DMTL_E_FAIL;
  }
  MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
  atd.maxTextureBindCount = 2;
  atd.maxBufferBindCount = 1;
  NSError *err = nil;
  id<MTL4ArgumentTable> args = [d->mtl newArgumentTableWithDescriptor:atd error:&err];

  const uint32_t init_cs = (MTLPixelFormat)a->layer_format == MTLPixelFormatRGBA16Float ? 1u : 0u;
  layer.device = d->mtl;
  layer.pixelFormat = (MTLPixelFormat)a->layer_format;

  apply_layer_colorspace(layer, init_cs);
  bool probing = getenv("D3D12MTL_PRESENT_PROBE") != nullptr;
  layer.framebufferOnly = !probing;
  layer.opaque = YES;
  sync_layer_retina_bounds(layer, a->width, a->height);
  layer.maximumDrawableCount = 3;
  layer.allowsNextDrawableTimeout = YES;

  auto *S = new SwapChain;
  S->device = d;
  S->metal_view = metal_view;
  S->layer = layer;
  S->pso = pso;
  S->args = args;
  S->width = a->width;
  S->height = a->height;
  S->color_space = init_cs;
  S->edr_capable = screen_supports_edr();
  S->hdr10_active = false;
  S->hdr_params = [d->mtl newBufferWithLength:sizeof(PresentParamsCPU) options:MTLResourceStorageModeShared];
  if (S->hdr_params) {
    PresentParamsCPU init_p{};
    init_p.headroom = 1.0f;
    init_p.ref_nits = 203.0f;
    init_p.tonemap = 1.0f;
    init_p.src_peak_nits = 1000.0f;
    init_p.gamma = 1.0f;
    init_p.contrast = 1.0f;
    init_p.vp_w = (float)std::max(1u, a->width);
    init_p.vp_h = (float)std::max(1u, a->height);
    memcpy(S->hdr_params.contents, &init_p, sizeof(init_p));
    d->add(S->hdr_params);
    d->commit_residency();
    [S->args setAddress:S->hdr_params.gpuAddress atIndex:0];
  }
  if (id<MTLTexture> dlut = dummy_lut_texture(d)) [S->args setTexture:dlut.gpuResourceID atIndex:1];
  refresh_edr_headroom(S, true);
  if (probing) {
    S->probe = [d->mtl newBufferWithLength:16 options:MTLResourceStorageModeShared];
    d->add(S->probe);
  }
  a->swapchain = (d3dmtl_handle)(uintptr_t)S;
  BLOG("swap chain %ux%u on HWND %#llx (edr_capable=%d)", a->width, a->height, (unsigned long long)a->hwnd, (int)S->edr_capable);
  return D3DMTL_OK;
}

static std::mutex &pq_watch_lock() { static std::mutex &m = *new std::mutex; return m; }
static std::unordered_set<SwapChain *> &pq_watched() { static auto &s = *new std::unordered_set<SwapChain *>; return s; }
static void pq_watch(SwapChain *S) {
  std::lock_guard<std::mutex> g(pq_watch_lock());
  pq_watched().insert(S);
  static bool started = false;
  if (started) return;
  started = true;
  std::thread([] {
    pso_qos_pin_ecore("d3d12mtl.present_watchdog");
    for (;;) {
      usleep(250000);
      std::lock_guard<std::mutex> g(pq_watch_lock());
      const double now = CACurrentMediaTime();
      for (SwapChain *S : pq_watched()) {
        id<MTLSharedEvent> ev = S->pq_ev;
        if (!ev || S->pq_forced.load()) continue;
        const uint64_t sig = ev.signaledValue, want = S->pq_val.load();
        if (sig != S->pq_seen || sig >= want) { S->pq_seen = sig; S->pq_progress_t = now; continue; }
        if (now - S->pq_progress_t < 1.0) continue;
        BERR("present: the present queue made no progress for %.1f s (at %llu of %llu; a drawable not handed back?): "
             "releasing the game queue, a new present queue follows",
             now - S->pq_progress_t, (unsigned long long)sig, (unsigned long long)want);
        S->pq_forced.store(true);
        ev.signaledValue = want;
      }
    }
  }).detach();
}
static void pq_unwatch(SwapChain *S) {
  std::lock_guard<std::mutex> g(pq_watch_lock());
  pq_watched().erase(S);
}

static std::atomic<double> g_present_t{0};
static std::atomic<SwapChain *> g_present_sc{nullptr};
static void stall_dump(SwapChain *S, double idle) {
  BERR("STALL: no present for %.1f s (presents %llu, generated %llu, fg_paused %d)", idle, (unsigned long long)S->presents,
       (unsigned long long)S->fg_generated, (int)S->fg_paused);
  if (S->pq_ev)
    BERR("STALL: present queue event %llu of %llu, forced %d, latency marks %zu (front %llu)", (unsigned long long)S->pq_ev.signaledValue,
         (unsigned long long)S->pq_val.load(), (int)S->pq_forced.load(), S->latency_marks.size(),
         S->latency_marks.empty() ? 0ull : (unsigned long long)S->latency_marks.front());
  if (Device *d = S->device) {
    if (d->zero_event)
      BERR("STALL: zero_event %llu of zero_serial %llu", (unsigned long long)d->zero_event.signaledValue, (unsigned long long)d->zero_serial);
    if (d->mfx_m3_event)
      BERR("STALL: mfx_m3_event %llu of %llu", (unsigned long long)d->mfx_m3_event.signaledValue, (unsigned long long)d->mfx_m3_seq);
    if (d->rt_m3_event)
      BERR("STALL: rt_m3_event %llu of %llu", (unsigned long long)d->rt_m3_event.signaledValue, (unsigned long long)d->rt_m3_seq);
    for (Queue *q : d->queues)
      BERR("STALL: queue %p: submits %llu, timeline %llu, commits issued %llu done %llu, waited since commit %d, def %zu, pwait %zu, bcb %zu, ob %d, bsig %zu",
           (void *)q, (unsigned long long)q->submits, (unsigned long long)(q->timeline ? q->timeline.signaledValue : 0),
           (unsigned long long)q->commits_issued.load(), (unsigned long long)q->commits_done.load(), (int)q->waited_since_commit.load(),
           q->deferred.size(), q->pending_waits.size(), q->batched_cbs.size(), q->open_batch ? 1 : 0, q->batched_signals.size());
    dump_sync_state(0);
  }
  thread_act_array_t th; mach_msg_type_number_t n = 0;
  if (task_threads(mach_task_self(), &th, &n) != KERN_SUCCESS) return;
  const mach_port_t me = mach_thread_self();
  struct Stack { mach_port_t t; int depth; uint64_t pc[24]; };
  std::vector<Stack> st(n);
  for (mach_msg_type_number_t i = 0; i < n; i++) {
    st[i].t = th[i]; st[i].depth = 0;
    if (th[i] == me || thread_suspend(th[i]) != KERN_SUCCESS) continue;
    arm_thread_state64_t ts; mach_msg_type_number_t cnt = ARM_THREAD_STATE64_COUNT;
    if (thread_get_state(th[i], ARM_THREAD_STATE64, (thread_state_t)&ts, &cnt) == KERN_SUCCESS) {
      st[i].pc[st[i].depth++] = arm_thread_state64_get_pc(ts);
      uint64_t fp = arm_thread_state64_get_fp(ts);
      while (st[i].depth < 24 && fp && !(fp & 7)) {
        vm_size_t got = 0; uint64_t fr[2];
        if (vm_read_overwrite(mach_task_self(), fp, 16, (vm_address_t)fr, &got) != KERN_SUCCESS || got != 16 || !fr[1]) break;
        st[i].pc[st[i].depth++] = fr[1];
        if (fr[0] <= fp) break;
        fp = fr[0];
      }
    }
    thread_resume(th[i]);
  }
  for (mach_msg_type_number_t i = 0; i < n; i++) {
    char name[64] = ""; pthread_t pt = pthread_from_mach_thread_np(st[i].t);
    if (pt) pthread_getname_np(pt, name, sizeof name);
    BERR("STALL: thread %u '%s'%s", (unsigned)i, name, st[i].t == me ? " (watchdog)" : "");
    for (int k = 0; k < st[i].depth; k++) {
      Dl_info di; const bool ok = dladdr((void *)st[i].pc[k], &di) && di.dli_sname;
      BERR("STALL:   #%d %#llx %s", k, (unsigned long long)st[i].pc[k], ok ? di.dli_sname : "?");
    }
    mach_port_deallocate(mach_task_self(), st[i].t);
  }
  mach_port_deallocate(mach_task_self(), me);
  vm_deallocate(mach_task_self(), (vm_address_t)th, n * sizeof(thread_t));
  d3d12mtl::tessera_flight_dump(stderr);
}
static void stall_note_present(SwapChain *S) {
  g_present_t.store(CACurrentMediaTime());
  g_present_sc.store(S);
  static std::once_flag once;
  std::call_once(once, [] {
    static const double ms = getenv("D3D12MTL_STALL_MS") ? atof(getenv("D3D12MTL_STALL_MS")) : 6000.0;
    if (ms <= 0) return;
    std::thread([] {
      pso_qos_pin_ecore("d3d12mtl.stall_watchdog");
      double dumped_for = 0;
      for (;;) {
        usleep(500000);
        SwapChain *S = g_present_sc.load();
        const double t = g_present_t.load(), idle = CACurrentMediaTime() - t;
        if (!S || idle * 1000.0 < ms || t == dumped_for || !present_app_active()) continue;
        dumped_for = t;
        stall_dump(S, idle);
      }
    }).detach();
  });
}

uint32_t swapchain_destroy(d3dmtl_handle_arg *a) {
  auto *S = reinterpret_cast<SwapChain *>((uintptr_t)a->handle);
  if (!S) return D3DMTL_OK;
  S->fg_shutting_down.store(true, std::memory_order_release);
  pq_unwatch(S);
  { SwapChain *e = S; g_present_sc.compare_exchange_strong(e, nullptr); }
  if (S->pq_ev) {
    const uint64_t want = S->pq_val.load(std::memory_order_acquire);
    bool done = S->pq_ev.signaledValue >= want;
    for (int i = 0; !done && i < 5 && !S->pq_forced.load(std::memory_order_acquire); i++) {
      done = [S->pq_ev waitUntilSignaledValue:want timeoutMS:100];
    }
    if (!done && S->pq_ev.signaledValue < want) {
      S->pq_forced.store(true, std::memory_order_release);
      S->pq_ev.signaledValue = want;
    }
  }
  if (S->probe && (S->probe_queue || S->pq)) {
    if (S->probe_queue) [S->probe_queue->timeline waitUntilSignaledValue:S->probe_done_at timeoutMS:1000];
    const uint8_t *px = (const uint8_t *)S->probe.contents;
    fprintf(stderr, "d3d12mtl present probe: drawable pixel (4,4) of the last frame = B%u G%u R%u A%u\n", px[0], px[1],
            px[2], px[3]);
    S->device->remove(S->probe);
  }
  fg_queue_idle(S);
  fg_destroy(S);
  if (S->hdr_params) { S->device->remove(S->hdr_params); S->hdr_params = nil; }
  if (S->lut_tex) { S->device->remove(S->lut_tex); S->lut_tex = nil; }
  const MacdrvFunctions *m = macdrv();
  if (m && m->view_release_metal_view && S->metal_view) m->view_release_metal_view(S->metal_view);
  delete S;
  return D3DMTL_OK;
}

static void capture_tick(SwapChain *S) {
  if (const char *cdir = getenv("D3D12MTL_CAPTURE_DIR")) {
    static int state = 0;
    MTLCaptureManager *cm = [MTLCaptureManager sharedCaptureManager];
    std::string trig = std::string(cdir) + "/capture";
    if (state == 1) {
      [cm stopCapture];
      state = 0;
      BLOG("capture stopped at present %llu", (unsigned long long)S->presents);
    } else if (access(trig.c_str(), F_OK) == 0) {
      unlink(trig.c_str());
      MTLCaptureDescriptor *cd = [MTLCaptureDescriptor new];
      cd.captureObject = S->device->mtl;
      cd.destination = MTLCaptureDestinationGPUTraceDocument;
      std::string out = std::string(cdir) + "/frame" + std::to_string(S->presents) + ".gputrace";
      cd.outputURL = [NSURL fileURLWithPath:@(out.c_str())];
      NSError *err = nil;
      if ([cm startCaptureWithDescriptor:cd error:&err]) {
        state = 1;
        BLOG("capture started: %s", out.c_str());
      } else {
        BERR("capture failed: %s", err.localizedDescription.UTF8String);
      }
    }
  }
}

uint32_t swapchain_resize(d3dmtl_swapchain_resize *a) {
  auto *S = reinterpret_cast<SwapChain *>((uintptr_t)a->swapchain);
  if (a->hdr_meta_valid) {
    if (a->hdr_max_mastering_nits >= 80.0f) S->hdr_max_mastering = a->hdr_max_mastering_nits;
    if (a->hdr_min_mastering_nits >= 0.0f) S->hdr_min_mastering = a->hdr_min_mastering_nits;
    if (a->hdr_max_cll >= 80.0f) S->hdr_max_cll = a->hdr_max_cll;
    if (a->hdr_max_fall > 0.0f) S->hdr_max_fall = a->hdr_max_fall;
    BLOG("swap chain: HDR10 metadata updated (MaxMastering=%.0f MaxCLL=%.0f MaxFALL=%.0f)",
         S->hdr_max_mastering, S->hdr_max_cll, S->hdr_max_fall);
    if (!a->width && !a->color_space && !a->layer_format) return D3DMTL_OK;
  }
  fg_queue_idle(S);
  if (a->color_space) S->color_space = a->color_space - 1;
  const bool want_hdr10 = (S->color_space == 12);
  MTLPixelFormat target_fmt = want_hdr10 ? MTLPixelFormatRGBA16Float
                            : a->layer_format ? (MTLPixelFormat)a->layer_format
                                              : S->layer.pixelFormat;
  if (target_fmt != S->layer.pixelFormat || want_hdr10 != S->hdr10_active) {
    std::string error;
    if (want_hdr10) {
      if (!S->pso_pq_edr) S->pso_pq_edr = present_pso(S->device, MTLPixelFormatRGBA16Float, true, error);
      if (!S->pso_pq_edr) { BERR("%s", error.c_str()); return D3DMTL_E_FAIL; }
    } else {
      id<MTLRenderPipelineState> pso = present_pso(S->device, target_fmt, false, error);
      if (!pso) { BERR("%s", error.c_str()); return D3DMTL_E_FAIL; }
      S->pso = pso;
    }
    S->layer.pixelFormat = target_fmt;
    S->hdr10_active = want_hdr10;
  }
  if (a->color_space) {
    apply_layer_colorspace(S->layer, S->color_space);
  }
  if (want_hdr10) refresh_edr_headroom(S, true);
  if (a->width) {
    S->width = a->width;
    S->height = a->height;
    sync_layer_retina_bounds(S->layer, a->width, a->height);
  }
  return D3DMTL_OK;
}

void draw_fg_osd(Device *d, id<MTL4RenderCommandEncoder> enc, MTLPixelFormat dst_fmt, uint32_t dst_w, uint32_t dst_h) {
  int mode = 0;
  float alpha = 0;
  const bool show_fg = fg_osd_state(&mode, &alpha) && alpha > 0.01f;
  float diag_pulse = 0;
  const int diag_st = diag_osd_state(&diag_pulse);
  if ((!show_fg && !diag_st) || dst_w < 200 || dst_h < 80) return;

  struct OsdCache {
    const void *dev;
    MTLPixelFormat fmt;
    id<MTLRenderPipelineState> pso;
    id<MTLBuffer> buf;
    id<MTL4ArgumentTable> args[12];
  };
  static std::mutex &lock = *new std::mutex;
  static auto &cache = *new std::vector<OsdCache>;
  const void *dev_key = (__bridge const void *)d->mtl;
  OsdCache item{};
  {
    std::lock_guard<std::mutex> g(lock);
    for (const auto &c : cache)
      if (c.dev == dev_key && c.fmt == dst_fmt) { item = c; break; }
  }
  if (!item.pso) {
    NSError *err = nil;
    MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
    ld.source = kPresentSource;
    id<MTLLibrary> lib = [d->compiler newLibraryWithDescriptor:ld error:&err];
    if (!lib) return;
    MTL4LibraryFunctionDescriptor *vf = [MTL4LibraryFunctionDescriptor new];
    vf.library = lib; vf.name = @"present_osd_vs";
    MTL4LibraryFunctionDescriptor *ff = [MTL4LibraryFunctionDescriptor new];
    ff.library = lib; ff.name = @"present_osd_fs";
    MTL4RenderPipelineDescriptor *rpd = [MTL4RenderPipelineDescriptor new];
    rpd.vertexFunctionDescriptor = vf;
    rpd.fragmentFunctionDescriptor = ff;
    rpd.colorAttachments[0].pixelFormat = dst_fmt;
    rpd.colorAttachments[0].blendingState = MTL4BlendStateEnabled;
    rpd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
    rpd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
    rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    rpd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
    rpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    id<MTLRenderPipelineState> pso = [d->compiler newRenderPipelineStateWithDescriptor:rpd compilerTaskOptions:nil error:&err];
    if (!pso) return;
    id<MTLBuffer> buf = [d->mtl newBufferWithLength:12 * 16 options:MTLResourceStorageModeShared];
    if (!buf) return;
    const int modes[5] = {2, 3, 4, 0, -1};
    for (int i = 0; i < 10; i++) {
      int32_t cell[4] = {modes[i % 5], i >= 5 ? 1 : 0, 0, 0};
      memcpy((uint8_t *)buf.contents + i * 16, cell, 16);
    }
    int32_t dcell0[4] = {100, 0, 0, 0};
    int32_t dcell1[4] = {101, 0, 0, 0};
    memcpy((uint8_t *)buf.contents + 10 * 16, dcell0, 16);
    memcpy((uint8_t *)buf.contents + 11 * 16, dcell1, 16);
    d->add(buf);
    d->commit_residency();
    MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
    atd.maxBufferBindCount = 1;
    item = {dev_key, dst_fmt, pso, buf, {}};
    for (int i = 0; i < 12; i++) {
      item.args[i] = [d->mtl newArgumentTableWithDescriptor:atd error:&err];
      if (!item.args[i]) return;
      [item.args[i] setAddress:buf.gpuAddress + (uint64_t)(i * 16) atIndex:0];
    }
    std::lock_guard<std::mutex> g(lock);
    if (cache.size() >= 8) cache.erase(cache.begin());
    cache.push_back(item);
  }

  const double scale = dst_w >= 2400 ? 2.0 : 1.0;
  [enc setRenderPipelineState:item.pso];
  if (show_fg) {
    const char *eng = getenv("D3D12MTL_FG_ENGINE");
    const bool is_dxm = !(eng && (strcasecmp(eng, "anr") == 0 || strcasecmp(eng, "legacy") == 0 || strcmp(eng, "0") == 0));
    const int base_idx = mode >= 4 ? 2 : mode == 3 ? 1 : mode >= 1 ? 0 : mode == 0 ? 3 : 4;
    const int idx = base_idx + (is_dxm ? 5 : 0);
    [enc setArgumentTable:item.args[idx] atStages:MTLRenderStageFragment];
    [enc setViewport:(MTLViewport){24.0 * scale, 24.0 * scale, 288.0 * scale, 44.0 * scale, 0, 1}];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  }
  if (diag_st) {
    const double y0 = show_fg ? 76.0 : 24.0;
    [enc setArgumentTable:item.args[diag_st == 1 ? 10 : 11] atStages:MTLRenderStageFragment];
    [enc setViewport:(MTLViewport){24.0 * scale, y0 * scale, 288.0 * scale, 44.0 * scale, 0, 1}];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  }
}

void blit_to_drawable(SwapChain *S, id<MTL4CommandBuffer> cb, id<MTLTexture> tex, id<CAMetalDrawable> drawable) {
  bool scale_nearest = false, need_clear = false;
  MTLViewport vp = compute_present_viewport((uint32_t)tex.width, (uint32_t)tex.height,
                                            (uint32_t)drawable.texture.width, (uint32_t)drawable.texture.height,
                                            &scale_nearest, &need_clear);
  write_present_params(S, vp, scale_nearest, drawable.texture.pixelFormat);
  MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
  pass.colorAttachments[0].texture = drawable.texture;
  pass.colorAttachments[0].loadAction = need_clear ? MTLLoadActionClear : MTLLoadActionDontCare;
  pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
  pass.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTL4RenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
  [enc barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageFragment visibilityOptions:MTL4VisibilityOptionDevice];
  [enc setRenderPipelineState:(S->hdr10_active && S->pso_pq_edr) ? S->pso_pq_edr : S->pso];
  [S->args setTexture:tex.gpuResourceID atIndex:0];
  if (id<MTLTexture> lt = S->lut_tex ? S->lut_tex : dummy_lut_texture(S->device))
    [S->args setTexture:lt.gpuResourceID atIndex:1];
  if (S->hdr_params) [S->args setAddress:S->hdr_params.gpuAddress atIndex:0];
  [enc setArgumentTable:S->args atStages:MTLRenderStageFragment];
  [enc setViewport:vp];
  [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  draw_fg_osd(S->device, enc, drawable.texture.pixelFormat, (uint32_t)drawable.texture.width, (uint32_t)drawable.texture.height);
  [enc endEncoding];
}

bool upscale_prepare(SwapChain *S, id<MTLTexture> src) {
  CGSize b = S->layer.bounds.size;
  const char *retina = getenv("WINE_MAC_RETINA");
  double k = 1.0;
  if (retina && atoi(retina) > 0) {
    refresh_edr_headroom(S);
    const float cached_scale = S->backing_scale->load(std::memory_order_relaxed);
    if (cached_scale >= 0.5f) {
      k = (double)cached_scale;
    } else if (CGDisplayModeRef m = CGDisplayCopyDisplayMode(CGMainDisplayID())) {
      if (CGDisplayModeGetWidth(m)) k = (double)CGDisplayModeGetPixelWidth(m) / CGDisplayModeGetWidth(m);
      CGDisplayModeRelease(m);
    }
  }
  const NSUInteger ow = (NSUInteger)lround(b.width * k), oh = (NSUInteger)lround(b.height * k);
  const bool want = live_value("D3D12MTL_UPSCALE", 0) > 0 && ow > src.width && oh > src.height && ow <= 16384 && oh <= 16384;
  if (!want) {
    if (S->up_active) {
      S->layer.drawableSize = CGSizeMake(src.width, src.height);
      if (b.width > 0) S->layer.contentsScale = src.width / b.width;
      S->up_active = false;
    }
    return false;
  }
  id<MTL4FXSpatialScaler> sc = S->up_sc;
  if (!sc || sc.inputWidth != src.width || sc.inputHeight != src.height || sc.outputWidth != ow || sc.outputHeight != oh ||
      sc.colorTextureFormat != src.pixelFormat) {
    Device *d = S->device;
    MTLFXSpatialScalerDescriptor *sd = [MTLFXSpatialScalerDescriptor new];
    sd.colorTextureFormat = sd.outputTextureFormat = src.pixelFormat;
    sd.inputWidth = src.width;
    sd.inputHeight = src.height;
    sd.outputWidth = ow;
    sd.outputHeight = oh;
    sd.colorProcessingMode = src.pixelFormat == MTLPixelFormatRGBA16Float ? MTLFXSpatialScalerColorProcessingModeHDR
                                                                         : MTLFXSpatialScalerColorProcessingModePerceptual;
    sc = [sd newSpatialScalerWithDevice:d->mtl compiler:d->compiler];
    if (S->up_tex) d->remove(S->up_tex);
    if (S->up_sr) d->remove(S->up_sr);
    if (S->up_aa) d->remove(S->up_aa);
    S->up_tex = S->up_sr = S->up_aa = nil;
    S->up_sc = sc;
    if (sc) {
      MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:src.pixelFormat width:ow height:oh mipmapped:NO];
      td.storageMode = MTLStorageModePrivate;
      td.usage = sc.outputTextureUsage | MTLTextureUsageShaderRead;
      S->up_tex = [d->mtl newTextureWithDescriptor:td];
      td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
      S->up_sr = [d->mtl newTextureWithDescriptor:td];
      MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:src.pixelFormat width:src.width height:src.height mipmapped:NO];
      ad.storageMode = MTLStorageModePrivate;
      ad.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
      S->up_aa = [d->mtl newTextureWithDescriptor:ad];
      if (S->up_tex) d->add(S->up_tex);
      if (S->up_sr) d->add(S->up_sr);
      if (S->up_aa) d->add(S->up_aa);
      d->commit_residency();
      if (!S->up_fence) S->up_fence = [d->mtl newFence];
    }
    BLOG("upscale: MetalFX spatial + DXM-SR %lux%lu -> %lux%lu (format %lu): %s", (unsigned long)src.width, (unsigned long)src.height,
         (unsigned long)ow, (unsigned long)oh, (unsigned long)src.pixelFormat, sc && S->up_tex ? "ok" : "FAILED");
  }
  if (!sc || !S->up_tex) return false;
  if (!S->up_active || S->layer.drawableSize.width != ow || S->layer.drawableSize.height != oh) {
    S->layer.drawableSize = CGSizeMake(ow, oh);
    if (b.width > 0) S->layer.contentsScale = ow / b.width;
    S->up_active = true;
  }
  return true;
}

id<MTLTexture> upscale_encode(SwapChain *S, Queue *q, id<MTL4CommandBuffer> cb, id<MTLTexture> src) {
  id<MTL4FXSpatialScaler> sc = S->up_sc;

  if (S->up_aa && dxm_aa_encode(S->device, q, cb, src, S->up_aa)) src = S->up_aa;

  id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
  [ce barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageDispatch | MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
  [ce updateFence:S->up_fence afterEncoderStages:MTLStageDispatch | MTLStageBlit];
  [ce endEncoding];
  sc.colorTexture = src;
  sc.outputTexture = S->up_tex;
  sc.inputContentWidth = src.width;
  sc.inputContentHeight = src.height;
  sc.fence = S->up_fence;
  [sc encodeToCommandBuffer:cb];

  const MTLPixelFormat pf = S->up_tex.pixelFormat;
  const uint32_t sr_enc = (pf == MTLPixelFormatRGBA16Float || pf == MTLPixelFormatBGRA8Unorm_sRGB || pf == MTLPixelFormatRGBA8Unorm_sRGB)
                            ? 0u
                            : swapchain_is_hdr10_pq(S, S->up_tex) ? 2u : 1u;
  const bool sr = S->up_sr && dxm_sr_encode(S->device, q, cb, S->up_tex, S->up_sr, sr_enc);
  hud_note_upscale((uint32_t)src.width, (uint32_t)src.height, (uint32_t)S->up_tex.width, (uint32_t)S->up_tex.height, sr);
  return sr ? S->up_sr : S->up_tex;
}

static uint32_t swapchain_present_impl(d3dmtl_swapchain_present *a, bool *generated) {
  ensure_app_lifecycle_observers();
  auto *S = reinterpret_cast<SwapChain *>((uintptr_t)a->swapchain);
  d3d12mtl::tessera_flight_log(d3d12mtl::FLIGHT_PRESENT, a->sync_interval, a->flags, S ? S->presents : 0);
  Queue *q = que(a->queue);
  id<MTLTexture> src = borrow<id<MTLTexture>>(a->texture);
  if (a->flags & D3DMTL_PRESENT_FG_CYCLE) fg_cycle_hotkey_mode("Win32");
  if (a->flags & D3DMTL_PRESENT_LATENCY_SET) {
    const uint32_t lat = (a->flags >> D3DMTL_PRESENT_LATENCY_SHIFT) & D3DMTL_PRESENT_LATENCY_MASK;
    S->reflex_latency = lat ? (int)lat : -1;
  }
  if (a->flags & D3DMTL_PRESENT_REFLEX_SET) {
    const int new_rm = (a->flags & D3DMTL_PRESENT_REFLEX_ON)
                           ? ((a->flags & D3DMTL_PRESENT_REFLEX_BOOST) ? 2 : 1)
                           : 0;
    if (S->reflex_mode != new_rm) {
      BLOG("Apple Low Latency (DXM-LL): Reflex mode -> %s",
           new_rm == 2 ? "On + Boost" : new_rm == 1 ? "On" : "Off");
      S->reflex_mode = new_rm;
    }
  }
  S->reflex_sleep_active = (a->flags & D3DMTL_PRESENT_REFLEX_SLEEP) != 0;

  if (!present_app_active() && !S->probe) {
    S->layer.displaySyncEnabled = NO;
    fg_invalidate_history(S);
    if (!S->bg_demoted) {
      S->bg_demoted = true;
      demote_pcore_overrides();
    }
    if (fg_capture_enabled() && src) {
      fg_capture_present_bg(S, q, src);
    } else {
      const double bg_fps = std::clamp(live_value("D3D12MTL_BG_FPS", 15.0), 1.0, 120.0);
      usleep((useconds_t)llround(1000000.0 / bg_fps));
    }
    S->presents++;
    return D3DMTL_OK;
  }
  S->bg_demoted = false;

  sync_swapchain_hdr10_mode(S, src);
  update_hdr_params(S);
  const int ll_mode = pacing_effective_low_latency(S);
  S->layer.displaySyncEnabled = pacing_display_sync(a->sync_interval, ll_mode);

  {
    static std::atomic<double> last_trim{0.0};
    const double now_t = CACurrentMediaTime();
    double prev_t = last_trim.load(std::memory_order_relaxed);
    if (now_t - prev_t >= 20.0 && last_trim.compare_exchange_strong(prev_t, now_t))
      reclaim_pso_memory(false);
  }

  capture_tick(S);
  diag_on_present_begin(S, q, src, a->flags);
  peek_present();
  flush_batched_cbs(q);
  if (fg_try_present(S, q, src)) { diag_capture_if_pending(S, q, src); *generated = true; return D3DMTL_OK; }

  fg_queue_idle(S);

  const NSUInteger want_drw = (pacing_effective_low_latency(S) >= 1 && !S->probe && !pacing_heavy_gpu()) ? 2u : 3u;
  if (S->layer.maximumDrawableCount != want_drw) {
    if (want_drw < S->layer.maximumDrawableCount && S->pq && S->pq_ev && S->pq_ev.signaledValue < S->pq_val)
      [S->pq_ev waitUntilSignaledValue:S->pq_val timeoutMS:100];
    S->layer.maximumDrawableCount = want_drw;
  }
  const bool upscale = upscale_prepare(S, src);
  if (!S->probe && pacing_window_hidden() && live_value("D3D12MTL_OCCLUDED_PACE", 1.0) > 0.0) {
    vblank_wait_next(50u);
    return D3DMTL_OK;
  }
  const double t_draw = CACurrentMediaTime();
  id<CAMetalDrawable> drawable = [S->layer nextDrawable];
  const double waited = CACurrentMediaTime() - t_draw;
  if (waited > 0.00015) S->present_hold_s += (waited - 0.00015);
  if (waited > 0.2)
    BLOG("present: nextDrawable took %.0f ms (%s)%s", waited * 1000, pacing_state_text().c_str(), drawable ? "" : ", none");
  if (!drawable) {
    static std::atomic<double> last_no_drw_log{0.0};
    const double now_nd = CACurrentMediaTime();
    double prev_nd = last_no_drw_log.load(std::memory_order_relaxed);
    if (now_nd - prev_nd >= 2.0 && last_no_drw_log.compare_exchange_strong(prev_nd, now_nd)) {
      BERR("present: no drawable (window hidden, occluded, or backpressured); skipping present");
    }
    if (waited < 0.004) usleep(4000);
    return D3DMTL_OK;
  }

  std::lock_guard<QueueMutex> g(q->lock);
  q->device->commit_residency();

  const bool pq_forced_env = (getenv("D3D12MTL_PRESENT_QUEUE") != nullptr) || (getenv("D3D12MTL_TEST_PQ_STALL") != nullptr);
  const bool own_pq = pq_forced_env ? (live_value("D3D12MTL_PRESENT_QUEUE", 1) != 0)
                                    : (ll_mode >= 2 ? false : (live_value("D3D12MTL_PRESENT_QUEUE", 1) != 0));
  if (S->pq && S->pq_forced.load()) {
    std::lock_guard<std::mutex> wg(pq_watch_lock());
    S->pq_graveyard.push_back(S->pq);
    S->pq_graveyard.push_back(S->pq_ev);
    for (auto &a : S->pq_allocs) S->pq_graveyard.push_back(a.first);
    S->pq_allocs.clear();
    S->pq = nil;
    S->pq_ev = nil;
    S->pq_val = 0;
    S->pq_prev_done = 0;
    S->pq_seen = 0;
    S->pq_forced.store(false);
  }
  if (own_pq && !S->pq) {
    id<MTL4CommandQueue> nq = [q->device->mtl newMTL4CommandQueue];
    [nq addResidencySet:q->device->residency];
    id<MTLSharedEvent> nev = [q->device->mtl newSharedEvent];
    {
      std::lock_guard<std::mutex> wg(pq_watch_lock());
      S->pq = nq;
      S->pq_ev = nev;
      S->pq_progress_t = CACurrentMediaTime();
    }
    pq_watch(S);
    BLOG("present: on its own queue (D3D12MTL_PRESENT_QUEUE)");
  }
  id<MTL4CommandAllocator> alloc = nil;
  if (own_pq) {
    const uint64_t done = S->pq_ev.signaledValue;
    for (auto &a : S->pq_allocs)
      if (a.second <= done) { a.first = recycle_allocator(q->device->mtl, a.first); a.second = UINT64_MAX; alloc = a.first; break; }
    if (!alloc) { alloc = [q->device->mtl newCommandAllocator]; S->pq_allocs.push_back({alloc, UINT64_MAX}); }
  } else {
    alloc = q->acquire_allocator();
  }
  id<MTL4CommandBuffer> cb = [q->device->mtl newCommandBuffer];
  [cb beginCommandBufferWithAllocator:alloc];

  if (id<MTLResidencySet> rs = S->layer.residencySet) [cb useResidencySet:rs];
  id<MTLTexture> shown = src;
  if (upscale) {
    if (id<MTLResidencySet> rs = q->device->residency) [cb useResidencySet:rs];
    shown = upscale_encode(S, q, cb, src);
  }
  bool scale_nearest = false, need_clear = false;
  MTLViewport vp = compute_present_viewport((uint32_t)shown.width, (uint32_t)shown.height,
                                            (uint32_t)drawable.texture.width, (uint32_t)drawable.texture.height,
                                            &scale_nearest, &need_clear);
  write_present_params(S, vp, scale_nearest, drawable.texture.pixelFormat);
  MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
  pass.colorAttachments[0].texture = drawable.texture;
  pass.colorAttachments[0].loadAction = need_clear ? MTLLoadActionClear : MTLLoadActionDontCare;
  pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
  pass.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTL4RenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];

  [enc barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageFragment visibilityOptions:MTL4VisibilityOptionDevice];
  if (upscale) [enc waitForFence:S->up_fence beforeEncoderStages:MTLStageFragment];
  [enc setRenderPipelineState:(S->hdr10_active && S->pso_pq_edr) ? S->pso_pq_edr : S->pso];
  [S->args setTexture:shown.gpuResourceID atIndex:0];
  if (id<MTLTexture> lt = S->lut_tex ? S->lut_tex : dummy_lut_texture(S->device))
    [S->args setTexture:lt.gpuResourceID atIndex:1];
  if (S->hdr_params) [S->args setAddress:S->hdr_params.gpuAddress atIndex:0];
  [enc setArgumentTable:S->args atStages:MTLRenderStageFragment];
  [enc setViewport:vp];
  [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  draw_fg_osd(S->device, enc, drawable.texture.pixelFormat, (uint32_t)drawable.texture.width, (uint32_t)drawable.texture.height);
  [enc endEncoding];

  static const char *shot_dir = getenv("D3D12MTL_SCREENSHOT_DIR");
  static const int shot_every = getenv("D3D12MTL_SCREENSHOT_EVERY") ? atoi(getenv("D3D12MTL_SCREENSHOT_EVERY")) : 0;
  id<MTLBuffer> shot = nil;
  uint32_t shot_bpr = 0;

  bool full_shot = false;
  if (shot_dir) {
    std::string trig = std::string(shot_dir) + "/shot";
    if (access(trig.c_str(), F_OK) == 0) { unlink(trig.c_str()); full_shot = true; }
  }
  if (shot_dir && (full_shot || (shot_every > 0 && S->presents % shot_every == (uint64_t)shot_every - 1))) {
    shot_bpr = (uint32_t)(shown.width * bytes_per_pixel(shown.pixelFormat));
    if (shot_bpr) {
      shot = [S->device->mtl newBufferWithLength:(NSUInteger)shot_bpr * shown.height options:MTLResourceStorageModeShared];
      S->device->add(shot);
      S->device->commit_residency();
      if (id<MTLResidencySet> rs = S->device->residency) [cb useResidencySet:rs];
      id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
      [ce barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
      [ce copyFromTexture:shown sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(shown.width, shown.height, 1) toBuffer:shot destinationOffset:0
      destinationBytesPerRow:shot_bpr destinationBytesPerImage:(NSUInteger)shot_bpr * shown.height];
      [ce endEncoding];
    }
  }
  std::string diag_shot_path;
  id<MTLBuffer> diag_shot = nil;
  uint32_t diag_shot_bpr = 0;
  if (diag_wants_frame_capture(&diag_shot_path)) {
    const uint32_t bpp = bytes_per_pixel(shown.pixelFormat);
    if (bpp) {
      diag_shot_bpr = ((uint32_t)shown.width * bpp + 255u) & ~255u;
      diag_shot = [S->device->mtl newBufferWithLength:(NSUInteger)diag_shot_bpr * shown.height options:MTLResourceStorageModeShared];
      if (diag_shot) {
        S->device->add(diag_shot);
        S->device->commit_residency();
        if (id<MTLResidencySet> rs = S->device->residency) [cb useResidencySet:rs];
        id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
        [ce copyFromTexture:shown sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                 sourceSize:MTLSizeMake(shown.width, shown.height, 1) toBuffer:diag_shot destinationOffset:0
        destinationBytesPerRow:diag_shot_bpr destinationBytesPerImage:(NSUInteger)diag_shot_bpr * shown.height];
        [ce endEncoding];
      }
    }
  }
  if (S->probe) {
    id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce barrierAfterQueueStages:MTLStageFragment beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
    [ce copyFromTexture:drawable.texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(4, 4, 0)
             sourceSize:MTLSizeMake(1, 1, 1) toBuffer:S->probe destinationOffset:0 destinationBytesPerRow:16
     destinationBytesPerImage:16];
    [ce endEncoding];
  }
  [cb endCommandBuffer];

  const double tw0 = CACurrentMediaTime();
  if (own_pq) {
    flush_queue_waits_now(q);

    [S->pq waitForEvent:q->timeline value:q->submits];

    static const long stall_at = getenv("D3D12MTL_TEST_PQ_STALL") ? atol(getenv("D3D12MTL_TEST_PQ_STALL")) : 0;
    if (stall_at > 0 && S->presents + 1 == (uint64_t)stall_at) {
      static id<MTLSharedEvent> never = [q->device->mtl newSharedEvent];
      BLOG("present: test stall of the present queue at present %ld", stall_at);
      [S->pq waitForEvent:never value:1];
    }
    [S->pq waitForDrawable:drawable];
    id<MTL4CommandBuffer> cbs[] = {cb};
    [S->pq commit:cbs count:1];
    trace_present(q, tw0, CACurrentMediaTime());
    [S->pq signalDrawable:drawable];
    pacing_present_drawable(S, drawable, a->sync_interval);
    [S->pq signalEvent:S->pq_ev value:++S->pq_val];
    for (auto &a : S->pq_allocs)
      if (a.first == alloc) a.second = S->pq_val;

    if (S->pq_prev_done) [q->mtl waitForEvent:S->pq_ev value:S->pq_prev_done];
    S->pq_prev_done = S->pq_val;
  } else {
    flush_queue_waits_now(q);

    if (S->pq && S->pq_ev && S->pq_prev_done > 0) {
      [q->mtl waitForEvent:S->pq_ev value:S->pq_prev_done];
      S->pq_prev_done = 0;
    }
    [q->mtl waitForDrawable:drawable];
    id<MTL4CommandBuffer> cbs[] = {cb};
    [q->mtl commit:cbs count:1 options:commit_options(q)];
    trace_present(q, tw0, CACurrentMediaTime());
    [q->mtl signalDrawable:drawable];
    pacing_present_drawable(S, drawable, a->sync_interval);
    q->submits++;
    [q->mtl signalEvent:q->timeline value:q->submits];
    q->release_allocator(alloc, q->submits);
    S->pq_prev_done = 0;
  }
  S->probe_queue = q;
  S->probe_done_at = q->submits;
  if (own_pq) {
    S->probe_queue = nullptr;
    if (S->probe) [S->pq_ev waitUntilSignaledValue:S->pq_val timeoutMS:2000];
  }
  if (diag_shot) {
    diag_submit_frame_buffer(S->device, own_pq ? S->pq_ev : q->timeline, own_pq ? (uint64_t)S->pq_val : q->submits,
                             diag_shot, shown.pixelFormat, (uint32_t)shown.width, (uint32_t)shown.height,
                             diag_shot_bpr, S->hdr10_active, std::move(diag_shot_path));
  }
  if (shot) {
    if (own_pq) [S->pq_ev waitUntilSignaledValue:S->pq_val timeoutMS:5000];
    else [q->timeline waitUntilSignaledValue:q->submits timeoutMS:5000];
    write_screenshot(shot_dir, S->presents + 1, shot, shown.pixelFormat, (uint32_t)shown.width, (uint32_t)shown.height, shot_bpr,
                     full_shot ? 1 : 4);
    S->device->remove(shot);
  }

  {

    double now = CACurrentMediaTime();
    if (S->fps_t0 == 0) S->fps_t0 = S->fps_last = now;
    S->fps_worst = std::max(S->fps_worst, now - S->fps_last);
    S->fps_last = now;
    S->fps_n++;
    if (now - S->fps_t0 >= 5.0) {
      uint64_t zf, zw, su, sn;
      cpu_stats(&zf, &zw, &su, &sn);
      BLOG("fps: %.1f%s (avg %.1f ms, worst %.1f ms, sync %u); CPU in submits %.1f ms/frame (%llu submits), zeroing new textures %llu x %.1f ms",
           S->fps_n / (now - S->fps_t0), live_tag().c_str(), 1000 * (now - S->fps_t0) / S->fps_n, 1000 * S->fps_worst, a->sync_interval, su / 1000.0 / S->fps_n,
           (unsigned long long)sn, (unsigned long long)zf, zf ? zw / 1000.0 / zf : 0.0);
      {

        Device *md = S->device;
        size_t graves = 0, chunks = 0, chunk_mb = 0, allocs = 0, alloc_mb = 0;
        {
          std::lock_guard<std::mutex> g(md->grave_lock);
          graves = md->graves.size();
          for (Queue *q : md->queues) {
            chunks += q->chunks.size();
            for (auto &c : q->chunks) chunk_mb += c.buf.length;
            allocs += q->allocators.size();
            for (auto &al : q->allocators) alloc_mb += al.alloc.allocatedSize;
          }
        }
        size_t res_n, res_mb;
        {
          std::lock_guard<std::mutex> g(md->residency_commit_lock);
          res_n = md->residency.allocationCount;
          res_mb = md->residency.allocatedSize;
        }
        BLOG("memory: device %.0f MB, resident %zu allocations %.0f MB, graves %zu, upload chunks %zu (%.0f MB), allocators %zu (%.0f MB, %llu dropped), views made %llu, shader libraries %.0f MB (%llu evicted)",
             md->mtl.currentAllocatedSize / 1048576.0, res_n, res_mb / 1048576.0, graves, chunks, chunk_mb / 1048576.0, allocs, alloc_mb / 1048576.0, (unsigned long long)g_allocators_dropped.load(),
             (unsigned long long)views_made(), g_mem_lib_bytes.load() / 1048576.0, (unsigned long long)g_mem_lib_evicted.load());
      }
      {
        uint64_t gu, gc, gn;
        gpu_gap_stats(&gu, &gc, &gn);
        const uint64_t ge = gpu_gap_encode_us();
        BLOG("gpu idle: %.1f ms over %.1f s in %llu gaps (%.1f ms per frame); %.1f ms of it waiting for work the CPU committed late "
             "(%.1f ms while we encoded it); %llu early chunk commits",
             gu / 1000.0, now - S->fps_t0, (unsigned long long)gn, gu / 1000.0 / std::max<uint64_t>(1, S->fps_n), gc / 1000.0,
             ge / 1000.0, (unsigned long long)gpu_chunks());
        uint64_t kw, kp, ko;
        gpu_gap_kinds(&kw, &kp, &ko);
        uint64_t wm, wp;
        gpu_wait_counts(&wm, &wp);
        BLOG("gpu idle with work already committed: %.1f ms after event waits, %.1f ms before presents, %.1f ms other (per frame); "
             "GPU event waits a frame: %.1f already reached when queued, %.1f not yet",
             kw / 1000.0 / std::max<uint64_t>(1, S->fps_n), kp / 1000.0 / std::max<uint64_t>(1, S->fps_n),
             ko / 1000.0 / std::max<uint64_t>(1, S->fps_n), wm / (double)std::max<uint64_t>(1, S->fps_n),
             wp / (double)std::max<uint64_t>(1, S->fps_n));
        {
          std::string pp = pass_profile_report((double)S->fps_n);
          if (!pp.empty()) BLOG("%s", pp.c_str());
        }
        double wa, ww;
        uint64_t wn;
        fence_wake_stats(&wa, &ww, &wn);
        if (wn) BLOG("fence wake-ups: %llu CPU waits saw the GPU's signal %.0f us late on average (worst %.0f us)", (unsigned long long)wn, wa, ww);
      }
      BLOG("cpu: replay %.1f ms, end+commit %.1f ms, residency commits %llu (%.1f ms), throttle waits %.1f ms over %.1f s",
           g_replay_us.exchange(0) / 1000.0, g_commit_us.exchange(0) / 1000.0,
           (unsigned long long)g_residency_commits.exchange(0), g_residency_us.exchange(0) / 1000.0, g_throttle_us.exchange(0) / 1000.0,
           now - S->fps_t0);
      uint64_t mh, mm, mu;
      msc_stats(&mh, &mm, &mu);
      static uint64_t last_mh = 0, last_mm = 0;
      if (mh != last_mh || mm != last_mm)
      {
        uint64_t pn, pu;
        pso_stats(&pn, &pu);
        BLOG("shaders: %llu converted by MSC (%.1f s CPU in all), %llu from the shader cache; %llu pipelines compiled by Metal (%.1f s); "
             "background: %llu pipelines, %llu not ready within the grace period, command lists waited %llu times (%.1f s), "
             "%llu draws skipped",
             (unsigned long long)mm, mu / 1e6, (unsigned long long)mh, (unsigned long long)pn, pu / 1e6,
             (unsigned long long)g_async_psos.load(), (unsigned long long)g_async_late.load(), (unsigned long long)g_async_waits.load(),
             g_async_wait_us.load() / 1e6, (unsigned long long)g_async_skips.load());
      }
      last_mh = mh;
      last_mm = mm;
      S->fps_t0 = now;
      S->fps_n = 0;
      S->fps_worst = 0;
    }
  }
  if (++S->presents % 300 == 1) {
    task_vm_info_data_t vm{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm, &count);
    BLOG("present #%llu (%ux%u): Metal allocated %.0f MB, process footprint %.0f MB, residency %.0f MB",
         (unsigned long long)S->presents, S->width, S->height, S->device->mtl.currentAllocatedSize / 1048576.0,
         vm.phys_footprint / 1048576.0, S->device->residency.allocatedSize / 1048576.0);

    if (getenv("D3D12MTL_MEMDUMP")) {
      NSArray<id<MTLAllocation>> *all;
      {
        std::lock_guard<std::mutex> g(S->device->residency_commit_lock);
        all = S->device->residency.allAllocations;
      }
      std::vector<std::pair<uint64_t, std::string>> v;
      std::map<std::string, std::pair<uint64_t, uint64_t>> groups;
      for (id<MTLAllocation> a in all) {
        uint64_t size = a.allocatedSize;
        char d[200];
        if ([(id)a conformsToProtocol:@protocol(MTLTexture)]) {
          id<MTLTexture> t = (id<MTLTexture>)a;
          snprintf(d, sizeof(d), "texture %lux%lux%lu fmt %lu mips %lu type %lu", (unsigned long)t.width, (unsigned long)t.height,
                   (unsigned long)std::max(t.depth, t.arrayLength), (unsigned long)t.pixelFormat, (unsigned long)t.mipmapLevelCount,
                   (unsigned long)t.textureType);
          groups[t.storageMode == MTLStorageModePrivate ? "textures (private)" : "textures (shared)"].first += size;
          groups[t.storageMode == MTLStorageModePrivate ? "textures (private)" : "textures (shared)"].second++;
        } else if ([(id)a conformsToProtocol:@protocol(MTLHeap)]) {
          id<MTLHeap> h = (id<MTLHeap>)a;
          snprintf(d, sizeof(d), "heap %lu %s %s", (unsigned long)h.size, h.storageMode == MTLStorageModePrivate ? "private" : "shared",
                   h.label ? h.label.UTF8String : "");
          std::string k = h.storageMode == MTLStorageModePrivate ? "heaps (private)" : "heaps (shared)";
          groups[k].first += size;
          groups[k].second++;
        } else if ([(id)a conformsToProtocol:@protocol(MTLBuffer)]) {
          id<MTLBuffer> b = (id<MTLBuffer>)a;
          snprintf(d, sizeof(d), "buffer %lu %s %s", (unsigned long)b.length, b.storageMode == MTLStorageModePrivate ? "private" : "shared",
                   b.label ? b.label.UTF8String : "");
          std::string k = b.storageMode == MTLStorageModePrivate ? "buffers (private)" : "buffers (shared)";
          if (b.label) k += std::string(" ") + b.label.UTF8String;
          groups[k].first += size;
          groups[k].second++;
        } else {
          snprintf(d, sizeof(d), "alloc %llu", (unsigned long long)size);
          groups["other"].first += size;
          groups["other"].second++;
        }
        v.push_back({size, d});
      }
      std::sort(v.begin(), v.end(), [](auto &x, auto &y) { return x.first > y.first; });
      for (auto &g : groups) BLOG("memdump: %s: %llu allocations, %.0f MB", g.first.c_str(), (unsigned long long)g.second.second, g.second.first / 1048576.0);
      for (size_t i = 0; i < v.size() && i < 40; i++) BLOG("memdump: %.1f MB %s", v[i].first / 1048576.0, v[i].second.c_str());
    }
  }
  return D3DMTL_OK;
}

static void sync_app_identity(SwapChain *S) {
  if (!S->layer) return;
  static double last = 0;
  const double now = CACurrentMediaTime();
  if (now - last < 1.0) return;
  last = now;
  static std::atomic<bool> busy{false};
  if (busy.exchange(true)) return;
  CAMetalLayer *layer = S->layer;
  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      @try {
        Class nsAppCls = NSClassFromString(@"NSApplication");
        if (!nsAppCls) { busy = false; return; }
        auto msg_o = [](id o, const char *sel) { return ((id (*)(id, SEL))objc_msgSend)(o, sel_registerName(sel)); };
        id app = msg_o((id)nsAppCls, "sharedApplication");
        id view = (id)layer.delegate;
        id win = view && [view respondsToSelector:sel_registerName("window")] ? msg_o(view, "window") : nil;
        NSString *raw = win && [win respondsToSelector:sel_registerName("title")] ? (NSString *)msg_o(win, "title") : nil;
        NSString *title = raw ? [raw stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]] : nil;
        static std::string &last_title = *new std::string;
        if (title && title.length > 0 && last_title != title.UTF8String) {
          last_title = title.UTF8String;
          using GetAsnFn = const void *(*)(void);
          using SetItemFn = int32_t (*)(int32_t, const void *, CFStringRef, CFTypeRef, CFDictionaryRef *);
          static void *cs = dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_LAZY);
          static auto get_asn = (GetAsnFn)(cs ? dlsym(cs, "_LSGetCurrentApplicationASN") : nullptr);
          static auto set_item = (SetItemFn)(cs ? dlsym(cs, "_LSSetApplicationInformationItem") : nullptr);
          static CFStringRef *k_name = (CFStringRef *)(cs ? dlsym(cs, "_kLSDisplayNameKey") : nullptr);
          if (get_asn && set_item && k_name && *k_name) {
            if (const void *asn = get_asn())
              set_item(-2  , asn, *k_name, (__bridge CFStringRef)title, nullptr);
          }

          id menu = app && [app respondsToSelector:sel_registerName("mainMenu")] ? msg_o(app, "mainMenu") : nil;
          if (menu && [menu respondsToSelector:sel_registerName("numberOfItems")] &&
              ((NSInteger (*)(id, SEL))objc_msgSend)(menu, sel_registerName("numberOfItems")) > 0) {
            id item0 = ((id (*)(id, SEL, NSInteger))objc_msgSend)(menu, sel_registerName("itemAtIndex:"), 0);
            if (item0 && [item0 respondsToSelector:sel_registerName("setTitle:")])
              ((void (*)(id, SEL, id))objc_msgSend)(item0, sel_registerName("setTitle:"), title);
            id sub = item0 && [item0 respondsToSelector:sel_registerName("submenu")] ? msg_o(item0, "submenu") : nil;
            if (sub && [sub respondsToSelector:sel_registerName("setTitle:")])
              ((void (*)(id, SEL, id))objc_msgSend)(sub, sel_registerName("setTitle:"), title);
          }
          BLOG("app identity: set macOS display name to \"%s\"", last_title.c_str());
        }

        id icon = app && [app respondsToSelector:sel_registerName("applicationIconImage")] ? msg_o(app, "applicationIconImage") : nil;
        if (win && icon && [win respondsToSelector:sel_registerName("setMiniwindowImage:")])
          ((void (*)(id, SEL, id))objc_msgSend)(win, sel_registerName("setMiniwindowImage:"), icon);
      } @catch (id) {}
    }
    busy = false;
  });
}

uint32_t swapchain_present(d3dmtl_swapchain_present *a) {
  auto *S = reinterpret_cast<SwapChain *>((uintptr_t)a->swapchain);
  if (S) S->present_hold_s = 0.0;
  bool generated = false;
  uint32_t r = swapchain_present_impl(a, &generated);
  if (S) {
    stall_note_present(S);
    pacing_after_present(S, que(a->queue));
    const uint32_t hold16 = std::min<uint32_t>(65535u, S->last_present_hold_us);
    a->flags = (a->flags & 0x7FFFu) | D3DMTL_PRESENT_HOLD_VALID | (hold16 << D3DMTL_PRESENT_HOLD_SHIFT);
    const uint32_t hdr_mode = S->hdr10_active ? 2u : (S->color_space == 1 ? 1u : 0u);
    const float edr_hr = S->edr_headroom ? S->edr_headroom->load(std::memory_order_relaxed) : 1.0f;
    hud_note_low_latency(pacing_effective_low_latency(S),
                         S->ll_total_ms->load(std::memory_order_relaxed),
                         S->ll_scanout_ms->load(std::memory_order_relaxed));
    hud_tick(S->width, S->height, S->fg_generated, S->fg_paused || S->fg_menu_paused, hdr_mode, edr_hr, S->hdr_max_cll);
    capture_guard(S);
    sync_app_identity(S);
  }
  return r;
}

namespace {
struct MemTarget {
  id<MTLBuffer> buf;
  id<MTLTexture> tex;
  id<MTLRenderPipelineState> pso;
  id<MTL4ArgumentTable> args;
  uint64_t size;
  uint32_t stride, width, height, format, target;
};
std::mutex mem_targets_lock;
std::unordered_map<void *, MemTarget> *mem_targets = new std::unordered_map<void *, MemTarget>;
}

uint32_t present_to_memory(uint64_t queue, uint64_t texture, void *mem, uint64_t size, uint32_t stride, uint32_t width,
                           uint32_t height, uint32_t format, uint64_t *fence) {
  Queue *q = que(queue);
  id<MTLTexture> src = borrow<id<MTLTexture>>(texture);
  if (!q || !src || !mem) return D3DMTL_E_INVALIDARG;
  peek_present();
  Device *d = q->device;
  MemTarget t;
  {
    std::lock_guard<std::mutex> g(mem_targets_lock);
    auto it = mem_targets->find(mem);
    if (it != mem_targets->end() && (it->second.stride != stride || it->second.width != width ||
                                     it->second.height != height || it->second.format != (uint32_t)src.pixelFormat ||
                                     it->second.target != format))
      mem_targets->erase(it), it = mem_targets->end();
    if (it == mem_targets->end()) {
      MemTarget n{};
      n.buf = [d->mtl newBufferWithBytesNoCopy:mem length:size options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked
                                   deallocator:nil];
      if (!n.buf) return D3DMTL_E_OUTOFMEMORY;

      const MTLPixelFormat sf = src.pixelFormat, tf = (MTLPixelFormat)format;
      const bool copy = sf == tf || (tf == MTLPixelFormatBGRA8Unorm && sf == MTLPixelFormatBGRA8Unorm_sRGB) ||
                        (tf == MTLPixelFormatRGBA8Unorm && sf == MTLPixelFormatRGBA8Unorm_sRGB);
      MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:copy ? sf : tf
                                                                                   width:width height:height mipmapped:NO];
      td.storageMode = MTLStorageModeShared;
      td.usage = copy ? MTLTextureUsageShaderRead : MTLTextureUsageRenderTarget;
      n.tex = [n.buf newTextureWithDescriptor:td offset:0 bytesPerRow:stride];
      if (!n.tex) return D3DMTL_E_INVALIDARG;
      if (!copy) {
        std::string error;
        n.pso = present_pso(d, tf, false, error);
        MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
        atd.maxTextureBindCount = 1;
        NSError *err = nil;
        n.args = [d->mtl newArgumentTableWithDescriptor:atd error:&err];
        if (!n.pso || !n.args) {
          BERR("present_to_memory: no conversion pipeline for format %u: %s", (unsigned)sf, error.c_str());
          return D3DMTL_E_FAIL;
        }
      }
      n.size = size, n.stride = stride, n.width = width, n.height = height, n.format = (uint32_t)src.pixelFormat;
      n.target = format;
      d->add(n.buf);
      it = mem_targets->emplace(mem, n).first;
    }
    t = it->second;
  }
  const uint32_t w = std::min<uint32_t>(width, (uint32_t)src.width), h = std::min<uint32_t>(height, (uint32_t)src.height);
  uint64_t wait_for;
  {
    std::lock_guard<QueueMutex> g(q->lock);
    d->commit_residency();
    id<MTL4CommandAllocator> alloc = q->acquire_allocator();
    id<MTL4CommandBuffer> cb = [d->mtl newCommandBuffer];
    [cb beginCommandBufferWithAllocator:alloc];
    if (id<MTLResidencySet> rs = d->residency) [cb useResidencySet:rs];
    if (t.pso) {
      MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
      pass.colorAttachments[0].texture = t.tex;
      pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
      pass.colorAttachments[0].storeAction = MTLStoreActionStore;
      id<MTL4RenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
      [enc barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageFragment visibilityOptions:MTL4VisibilityOptionDevice];
      [enc setRenderPipelineState:t.pso];
      [t.args setTexture:src.gpuResourceID atIndex:0];
      [enc setArgumentTable:t.args atStages:MTLRenderStageFragment];
      [enc setViewport:(MTLViewport){0, 0, (double)w, (double)h, 0, 1}];
      [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      [enc endEncoding];
    } else {
      id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
      [ce barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
      [ce copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                toTexture:t.tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
      [ce endEncoding];
    }
    [cb endCommandBuffer];
    id<MTL4CommandBuffer> cbs[] = {cb};
    [q->mtl commit:cbs count:1 options:commit_options(q)];
    q->submits++;
    [q->mtl signalEvent:q->timeline value:q->submits];
    q->release_allocator(alloc, q->submits);
    wait_for = q->submits;
  }
  if (fence) {
    *fence = wait_for;
    return D3DMTL_OK;
  }
  if (![q->timeline waitUntilSignaledValue:wait_for timeoutMS:2000]) BERR("present_to_memory: GPU took over 2 s");
  return D3DMTL_OK;
}

uint32_t present_wait(uint64_t queue, uint64_t value) {
  Queue *q = que(queue);
  if (!q) return D3DMTL_E_INVALIDARG;
  if (![q->timeline waitUntilSignaledValue:value timeoutMS:2000]) {
    BERR("present_to_memory: GPU took over 2 s");
    return D3DMTL_E_TIMEOUT;
  }
  return D3DMTL_OK;
}

void present_forget(void *mem) {
  std::lock_guard<std::mutex> g(mem_targets_lock);
  mem_targets->erase(mem);
}

}

extern "C" __attribute__((visibility("default"))) uint32_t d3d12mtl_present_to_memory(uint64_t queue, uint64_t texture, void *mem,
                                                                                     uint64_t size, uint32_t stride,
                                                                                     uint32_t width, uint32_t height,
                                                                                     uint32_t format, uint64_t *fence) {
  @autoreleasepool { return d3d12mtl::backend::present_to_memory(queue, texture, mem, size, stride, width, height, format, fence); }
}
extern "C" __attribute__((visibility("default"))) uint32_t d3d12mtl_present_wait(uint64_t queue, uint64_t value) {
  return d3d12mtl::backend::present_wait(queue, value);
}
extern "C" __attribute__((visibility("default"))) void d3d12mtl_present_forget(void *mem) {
  d3d12mtl::backend::present_forget(mem);
}
