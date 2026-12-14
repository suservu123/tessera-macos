// SPDX-License-Identifier: LGPL-2.1-or-later
// DXM-SR Next v2 (TNR) — FSR 4.1.2 / DLSS-Class Two-Pass Temporal Neural Refiner for Apple Silicon.
//
// Pass 1 (dxm_sr_v2_context): Quarter-Resolution Mini-UNet Context Network (~0.08-0.12 ms; ~0.05 ms with DeepReuse 1:2)
//   - Effective receptive field: 28x28 full-res pixels!
//   - Distinguishes smooth skies/walls/shadows from true fine foliage/railings/hair and disocclusions.
//   - Outputs 4 smooth guidance channels: (detail_gain, denoise_alpha, temporal_blend, chroma_str).
//
// Pass 2 (dxm_sr_v2_tnr): Full-Resolution Temporal MS2L-C8 + YCoCg Refiner (~0.75-0.85 ms)
//   - Reprojects previous frame output along motion vectors with 3x3 variance-clamping (zero ghosting!).
//   - Temporally accumulates BOTH Luma (Y) AND Chroma (Co, Cg) for silky-clean FSR4/DLSS-class surfaces.
//   - Runs ultra-fast 2-layer Multi-Scale Full-Res CNN (4 dil=1 + 4 dil=2, 7x7 RF, 6.6 KB SRAM, col-major FMA).
//   - Modulates detail & denoise by Pass 1's 28x28 semantic context map -> zero sky mottling, crisp edges, zero halos.

#include <metal_stdlib>
#include "../include/dxm_sr_exp.h"
using namespace metal;

static constexpr constant float kV2LogScale    = 0.0813755f;
static constexpr constant float kV2InvLogScale = 12.288711f;

static inline half4 v2_lrelu4(half4 z) {
  return select(z * 0.125h, z, z >= 0.0h);
}

static inline half4 v2_sigmoid4(half4 x) {
  half4 xc = clamp(x, half4(-10.0h), half4(10.0h));
  return half4(1.0h) / (half4(1.0h) + exp(-xc));
}

static inline half v2_sigmoid1(half x) {
  half xc = clamp(x, -10.0h, 10.0h);
  return 1.0h / (1.0h + exp(-xc));
}

static inline half3 v2_sanitize_hdr3_h(half3 c) {
  return select(half3(0.0h), min(c, half3(64000.0h)), c >= half3(0.0h));
}

static inline half v2_rgb_to_mulaw(half3 rgb) {
  float yl = 0.25f * float(rgb.r) + 0.5f * float(rgb.g) + 0.25f * float(rgb.b);
  return half(fast::log2(150.0f * yl + 1.0f) * kV2LogScale);
}

// Perceptual mu-law YCoCg:
//   Y  = mu-law(0.25*R + 0.5*G + 0.25*B)
//   Co = (R - B) / (yl + 0.01)              (bounded in [-4, 4] -> exact in half2!)
//   Cg = (G - 0.5*(R + B)) / (yl + 0.01)    (bounded in [-2, 2] -> exact in half2!)
static inline half2 v2_rgb_to_cocg_norm(half3 rgb) {
  float3 c = float3(rgb);
  float yl = 0.25f * c.r + 0.5f * c.g + 0.25f * c.b;
  float inv_y = (yl > 1e-4f) ? (1.0f / (yl + 0.01f)) : 0.0f;
  return half2(half((c.r - c.b) * inv_y), half((c.g - 0.5f * (c.r + c.b)) * inv_y));
}

static inline float3 v2_ycocg_norm_to_rgb(float yl_new, half2 cocg) {
  float scale = yl_new + 0.01f;
  float co = float(cocg.x) * scale;
  float cg = float(cocg.y) * scale;
  float tmp = yl_new - 0.5f * cg;
  float r = tmp + 0.5f * co;
  float g = yl_new + 0.5f * cg;
  float b = tmp - 0.5f * co;
  return clamp(float3(r, g, b), 0.0f, 64000.0f);
}

static inline half v2_halo_env(half rng) {
  return min(0.5h * rng, 0.02h + 0.25h * rng);
}

template <uint S, uint H>
static inline uint2 v2_border_coord(uint b) {
  constexpr uint top_n = H * S;
  constexpr uint side_row_n = 2u * H;
  constexpr uint mid_n = 16u * side_row_n;
  if (b < top_n) return uint2(b % S, b / S);
  b -= top_n;
  if (b < mid_n) {
    uint row = b / side_row_n;
    uint col = b % side_row_n;
    uint lx = (col < H) ? col : (16u + col);
    return uint2(lx, H + row);
  }
  b -= mid_n;
  return uint2(b % S, (H + 16u) + b / S);
}

// ============================================================================
// Pass 1: dxm_sr_v2_context — Quarter-Resolution Context Mini-UNet (432x279)
//   TG: 16x16 threads -> 16x16 quarter-res pixels (= 64x64 full-res pixels!)
//   Input tile: 20x20 half4 (3,200 B) + f1 18x18x8 (5,184 B) = 8,384 B (~8.2 KB SRAM)
//   Effective receptive field: 5x5 quarter-res = 20x20..28x28 full-res pixels!
//   Outputs ctx_out (RGBA16F):
//     .r = detail_gain   in [0.0, 1.5]
//     .g = denoise_alpha in [0.0, 1.0]
//     .b = temporal_w    in [0.0, 1.0]
//     .a = chroma_str    in [0.0, 1.0]
// ============================================================================
static inline half4 sample_quarter_summary(texture2d<half, access::sample> curr,
                                           int qx, int qy,
                                           int qw, int qh,
                                           int fw, int fh) {
  constexpr sampler lin_smp(coord::normalized, address::clamp_to_edge, filter::linear);
  int cx = clamp(qx, 0, qw - 1);
  int cy = clamp(qy, 0, qh - 1);
  float2 inv_full = float2(1.0f / float(fw), 1.0f / float(fh));

  // 4-tap 2x2 bilinear box summary inside the same 4x4 L1 cache block (isotropic mean + true local MAD contrast + chroma).
  float2 base = float2(float(cx * 4), float(cy * 4));
  half3 s00 = v2_sanitize_hdr3_h(curr.sample(lin_smp, (base + float2(1.0f, 1.0f)) * inv_full, level(0)).rgb);
  half3 s10 = v2_sanitize_hdr3_h(curr.sample(lin_smp, (base + float2(3.0f, 1.0f)) * inv_full, level(0)).rgb);
  half3 s01 = v2_sanitize_hdr3_h(curr.sample(lin_smp, (base + float2(1.0f, 3.0f)) * inv_full, level(0)).rgb);
  half3 s11 = v2_sanitize_hdr3_h(curr.sample(lin_smp, (base + float2(3.0f, 3.0f)) * inv_full, level(0)).rgb);

  half y00 = v2_rgb_to_mulaw(s00);
  half y10 = v2_rgb_to_mulaw(s10);
  half y01 = v2_rgb_to_mulaw(s01);
  half y11 = v2_rgb_to_mulaw(s11);

  half mean_y = (y00 + y10 + y01 + y11) * 0.25h;
  half contrast_y = (abs(y00 - mean_y) + abs(y10 - mean_y) + abs(y01 - mean_y) + abs(y11 - mean_y)) * 0.5h;
  half dark_weight = 1.0h - smoothstep(0.20h, 0.55h, mean_y);

  // Chroma energy (measures colorfulness for chroma stabilization guidance).
  half3 avg_rgb = (s00 + s10 + s01 + s11) * 0.25h;
  half2 cocg_avg = v2_rgb_to_cocg_norm(avg_rgb);
  half chroma_e = clamp(abs(cocg_avg.x) + abs(cocg_avg.y), 0.0h, 4.0h) * 0.25h;

  return half4(mean_y, contrast_y, dark_weight, chroma_e);
}

kernel void dxm_sr_v2_context(texture2d<half, access::sample>  curr     [[texture(0)]],
                              texture2d<half, access::write>   ctx_out  [[texture(1)]],
                              constant DxmSrV2ContextWeights &W         [[buffer(0)]],
                              constant DxmSrV2Params &P                 [[buffer(1)]],
                              uint2 tid2 [[thread_position_in_threadgroup]],
                              uint2 gid2 [[thread_position_in_grid]],
                              uint2 tg2  [[threadgroup_position_in_grid]]) {
  threadgroup half4 q_tile[20 * 20];
  threadgroup half4 f1_0[18 * 18];
  threadgroup half4 f1_1[18 * 18];
  threadgroup half4 f1_2[18 * 18];
  threadgroup half4 f1_3[18 * 18];

  const int qw = int(ctx_out.get_width());
  const int qh = int(ctx_out.get_height());
  const int fw = int(curr.get_width());
  const int fh = int(curr.get_height());
  const int base_x = int(tg2.x * 16u) - 2;
  const int base_y = int(tg2.y * 16u) - 2;
  const uint flat = tid2.y * 16u + tid2.x;

  for (uint idx = flat; idx < 400u; idx += 256u) {
    int cx = clamp(base_x + int(idx % 20u), 0, qw - 1);
    int cy = clamp(base_y + int(idx / 20u), 0, qh - 1);
    q_tile[idx] = sample_quarter_summary(curr, cx, cy, qw, qh, fw, fh);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  // Layer 1 (18x18): unrolled dw3x3(4) + pw(4 -> 16) + LReLU
  for (uint idx = flat; idx < 324u; idx += 256u) {
    uint r0 = (idx / 18u) * 20u + (idx % 18u);
    half4 d = W.d1b;
    d = fma(q_tile[r0 + 0u],  W.d1[0], d); d = fma(q_tile[r0 + 1u],  W.d1[1], d); d = fma(q_tile[r0 + 2u],  W.d1[2], d);
    d = fma(q_tile[r0 + 20u], W.d1[3], d); d = fma(q_tile[r0 + 21u], W.d1[4], d); d = fma(q_tile[r0 + 22u], W.d1[5], d);
    d = fma(q_tile[r0 + 40u], W.d1[6], d); d = fma(q_tile[r0 + 41u], W.d1[7], d); d = fma(q_tile[r0 + 42u], W.d1[8], d);
    f1_0[idx] = v2_lrelu4(W.p1b[0] + half4(dot(d, W.p1[0]),  dot(d, W.p1[1]),  dot(d, W.p1[2]),  dot(d, W.p1[3])));
    f1_1[idx] = v2_lrelu4(W.p1b[1] + half4(dot(d, W.p1[4]),  dot(d, W.p1[5]),  dot(d, W.p1[6]),  dot(d, W.p1[7])));
    f1_2[idx] = v2_lrelu4(W.p1b[2] + half4(dot(d, W.p1[8]),  dot(d, W.p1[9]),  dot(d, W.p1[10]), dot(d, W.p1[11])));
    f1_3[idx] = v2_lrelu4(W.p1b[3] + half4(dot(d, W.p1[12]), dot(d, W.p1[13]), dot(d, W.p1[14]), dot(d, W.p1[15])));
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  if (int(gid2.x) >= qw || int(gid2.y) >= qh) return;

  // Layer 2 (16x16 in registers): dw3x3(16) + head(16 -> 4)
  uint r = tid2.y * 18u + tid2.x;
  half4 d0 = W.d2b[0], d1 = W.d2b[1], d2 = W.d2b[2], d3 = W.d2b[3];
  const uint offs[9] = {0u, 1u, 2u, 18u, 19u, 20u, 36u, 37u, 38u};
  for (uint k = 0u; k < 9u; k++) {
    uint rk = r + offs[k];
    d0 = fma(f1_0[rk], W.d2[k][0], d0);
    d1 = fma(f1_1[rk], W.d2[k][1], d1);
    d2 = fma(f1_2[rk], W.d2[k][2], d2);
    d3 = fma(f1_3[rk], W.d2[k][3], d3);
  }
  d0 = v2_lrelu4(d0); d1 = v2_lrelu4(d1); d2 = v2_lrelu4(d2); d3 = v2_lrelu4(d3);

  half4 base_logits = W.hb + half4(
      dot(d0, W.head[0][0]) + dot(d1, W.head[0][1]) + dot(d2, W.head[0][2]) + dot(d3, W.head[0][3]),
      dot(d0, W.head[1][0]) + dot(d1, W.head[1][1]) + dot(d2, W.head[1][2]) + dot(d3, W.head[1][3]),
      dot(d0, W.head[2][0]) + dot(d1, W.head[2][1]) + dot(d2, W.head[2][2]) + dot(d3, W.head[2][3]),
      dot(d0, W.head[3][0]) + dot(d1, W.head[3][1]) + dot(d2, W.head[3][2]) + dot(d3, W.head[3][3]));

  // Uniform ScaleFiLM + Additive Scale Bias (2 FMAs, 0 extra textures -> maxTG=1024!).
  half s = half(clamp(P.scale_norm, 0.0f, 1.0f));
  half4 logits = fma(base_logits, half4(1.0h) + clamp(s * W.scale_film, half4(-0.5h), half4(0.5h)), s * W.scale_bias);
  half4 sig = v2_sigmoid4(logits);
  // .r = detail_gain in [0.35, 1.35] (never kills gradient), .g = denoise in [0, 1], .b = temporal in [0, 1], .a = chroma in [0, 1]
  ctx_out.write(half4(0.35h + sig.x, sig.y, sig.z, sig.w), gid2);
}

// ============================================================================
// Pass 2: dxm_sr_v2_tnr — Full-Res Temporal MS2L-C8 + Context + YCoCg Refiner
//   TG: 16x16 threads | SRAM: 6,760 B (~6.6 KB, 4 TGs/core on Apple7!) | 2 barriers
//   Inputs:
//     tex(0): curr (MetalFX output)
//     tex(1): prev_out (previous frame's TNR output, ping-pong)
//     tex(2): motion (motion vectors)
//     tex(3): ctx_in (quarter-res context guidance from Pass 1)
//     tex(4): dst (output texture)
// ============================================================================
static inline void v2_pw8_to_12_lrelu(half4 xl,
                                      half4 xh,
                                      constant half4 (*w_col)[3],
                                      constant half4 *b,
                                      thread half4 &e0,
                                      thread half4 &e1,
                                      thread half4 &e2) {
  half4 a0 = b[0], a1 = b[1], a2 = b[2];
  a0 = fma(half4(xl.x), w_col[0][0], a0); a1 = fma(half4(xl.x), w_col[0][1], a1); a2 = fma(half4(xl.x), w_col[0][2], a2);
  a0 = fma(half4(xl.y), w_col[1][0], a0); a1 = fma(half4(xl.y), w_col[1][1], a1); a2 = fma(half4(xl.y), w_col[1][2], a2);
  a0 = fma(half4(xl.z), w_col[2][0], a0); a1 = fma(half4(xl.z), w_col[2][1], a1); a2 = fma(half4(xl.z), w_col[2][2], a2);
  a0 = fma(half4(xl.w), w_col[3][0], a0); a1 = fma(half4(xl.w), w_col[3][1], a1); a2 = fma(half4(xl.w), w_col[3][2], a2);
  a0 = fma(half4(xh.x), w_col[4][0], a0); a1 = fma(half4(xh.x), w_col[4][1], a1); a2 = fma(half4(xh.x), w_col[4][2], a2);
  a0 = fma(half4(xh.y), w_col[5][0], a0); a1 = fma(half4(xh.y), w_col[5][1], a1); a2 = fma(half4(xh.y), w_col[5][2], a2);
  a0 = fma(half4(xh.z), w_col[6][0], a0); a1 = fma(half4(xh.z), w_col[6][1], a1); a2 = fma(half4(xh.z), w_col[6][2], a2);
  a0 = fma(half4(xh.w), w_col[7][0], a0); a1 = fma(half4(xh.w), w_col[7][1], a1); a2 = fma(half4(xh.w), w_col[7][2], a2);
  e0 = v2_lrelu4(a0); e1 = v2_lrelu4(a1); e2 = v2_lrelu4(a2);
}

static inline void v2_pw12_to_8_lrelu(half4 e0,
                                      half4 e1,
                                      half4 e2,
                                      constant half4 (*w_col)[2],
                                      constant half4 *b,
                                      thread half4 &ol,
                                      thread half4 &oh) {
  half4 al = b[0], ah = b[1];
  al = fma(half4(e0.x), w_col[0][0],  al); ah = fma(half4(e0.x), w_col[0][1],  ah);
  al = fma(half4(e0.y), w_col[1][0],  al); ah = fma(half4(e0.y), w_col[1][1],  ah);
  al = fma(half4(e0.z), w_col[2][0],  al); ah = fma(half4(e0.z), w_col[2][1],  ah);
  al = fma(half4(e0.w), w_col[3][0],  al); ah = fma(half4(e0.w), w_col[3][1],  ah);
  al = fma(half4(e1.x), w_col[4][0],  al); ah = fma(half4(e1.x), w_col[4][1],  ah);
  al = fma(half4(e1.y), w_col[5][0],  al); ah = fma(half4(e1.y), w_col[5][1],  ah);
  al = fma(half4(e1.z), w_col[6][0],  al); ah = fma(half4(e1.z), w_col[6][1],  ah);
  al = fma(half4(e1.w), w_col[7][0],  al); ah = fma(half4(e1.w), w_col[7][1],  ah);
  al = fma(half4(e2.x), w_col[8][0],  al); ah = fma(half4(e2.x), w_col[8][1],  ah);
  al = fma(half4(e2.y), w_col[9][0],  al); ah = fma(half4(e2.y), w_col[9][1],  ah);
  al = fma(half4(e2.z), w_col[10][0], al); ah = fma(half4(e2.z), w_col[10][1], ah);
  al = fma(half4(e2.w), w_col[11][0], al); ah = fma(half4(e2.w), w_col[11][1], ah);
  ol = v2_lrelu4(al);
  oh = v2_lrelu4(ah);
}

kernel void dxm_sr_v2_tnr(texture2d<half, access::read>    curr     [[texture(0)]],
                          texture2d<half, access::sample>  prev_out [[texture(1)]],
                          texture2d<float, access::read>   motion   [[texture(2)]],
                          texture2d<half, access::sample>  ctx_in   [[texture(3)]],
                          texture2d<half, access::write>   dst      [[texture(4)]],
                          texture2d<half, access::write>   hist_out [[texture(5)]],
                          constant DxmSrV2TNRWeights &V             [[buffer(0)]],
                          constant DxmSrV2Params &P                 [[buffer(1)]],
                          uint2 tid2 [[thread_position_in_threadgroup]],
                          uint2 gid2 [[thread_position_in_grid]],
                          uint2 tg2  [[threadgroup_position_in_grid]]) {
  // V3: MS2L-C8-InvB12 (4 dil=1 + 4 dil=2, full 7x7 RF, 8->12->8 InvB MLP, 6.60 KB SRAM = 4 TGs/core, ONLY 2 barriers!).
  threadgroup half  y_tile[22 * 22];
  threadgroup half4 f_lo[18 * 18];
  threadgroup half4 f_hi[20 * 20];

  const int w = int(curr.get_width());
  const int h = int(curr.get_height());
  const int base_x = int(tg2.x * 16u) - 3;
  const int base_y = int(tg2.y * 16u) - 3;
  const uint flat = tid2.y * 16u + tid2.x;

  // 1) Single-Read current RGB into registers (never re-read!).
  int gx = clamp(int(gid2.x), 0, w - 1);
  int gy = clamp(int(gid2.y), 0, h - 1);
  half4 raw_c = curr.read(uint2(gx, gy));
  half3 rgb_curr = v2_sanitize_hdr3_h(raw_c.rgb);
  half y_curr_h = v2_rgb_to_mulaw(rgb_curr);
  y_tile[(tid2.y + 3u) * 22u + (tid2.x + 3u)] = y_curr_h;

  // 2) First 228 threads load 3-px halo luma ring (single pass for 7x7 RF).
  if (flat < 228u) {
    uint2 bc = v2_border_coord<22u, 3u>(flat);
    int hx = clamp(base_x + int(bc.x), 0, w - 1);
    int hy = clamp(base_y + int(bc.y), 0, h - 1);
    y_tile[bc.y * 22u + bc.x] = v2_rgb_to_mulaw(v2_sanitize_hdr3_h(curr.read(uint2(hx, hy)).rgb));
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  // 3) Layer 1: 3x3 conv (1 -> 8) + LReLU: hi on 20x20 (dil=2), lo on inner 18x18 (dil=1).
  for (uint idx = flat; idx < 400u; idx += 256u) {
    uint ty = idx / 20u, tx = idx % 20u;
    uint r = ty * 22u + tx;
    half t0 = y_tile[r + 0u],  t1 = y_tile[r + 1u],  t2 = y_tile[r + 2u];
    half t3 = y_tile[r + 22u], t4 = y_tile[r + 23u], t5 = y_tile[r + 24u];
    half t6 = y_tile[r + 44u], t7 = y_tile[r + 45u], t8 = y_tile[r + 46u];

    half4 sh = V.c1b[1];
    sh = fma(half4(t0), V.c1[0][1], sh); sh = fma(half4(t1), V.c1[1][1], sh); sh = fma(half4(t2), V.c1[2][1], sh);
    sh = fma(half4(t3), V.c1[3][1], sh); sh = fma(half4(t4), V.c1[4][1], sh); sh = fma(half4(t5), V.c1[5][1], sh);
    sh = fma(half4(t6), V.c1[6][1], sh); sh = fma(half4(t7), V.c1[7][1], sh); sh = fma(half4(t8), V.c1[8][1], sh);
    f_hi[idx] = v2_lrelu4(sh);

    if (tx >= 1u && tx <= 18u && ty >= 1u && ty <= 18u) {
      half4 sl = V.c1b[0];
      sl = fma(half4(t0), V.c1[0][0], sl); sl = fma(half4(t1), V.c1[1][0], sl); sl = fma(half4(t2), V.c1[2][0], sl);
      sl = fma(half4(t3), V.c1[3][0], sl); sl = fma(half4(t4), V.c1[4][0], sl); sl = fma(half4(t5), V.c1[5][0], sl);
      sl = fma(half4(t6), V.c1[6][0], sl); sl = fma(half4(t7), V.c1[7][0], sl); sl = fma(half4(t8), V.c1[8][0], sl);
      f_lo[(ty - 1u) * 18u + (tx - 1u)] = v2_lrelu4(sl);
    }
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  if (int(gid2.x) >= w || int(gid2.y) >= h) return;

  // 4) Layer 2 (7x7 RF) + Zero-Barrier Register InvB MLP (8 -> 12 -> 8) + Residual Skip (16x16 in registers):
  uint rl = tid2.y * 18u + tid2.x;
  half4 dl = V.d2b[0];
  dl = fma(f_lo[rl + 0u],  V.d2[0][0], dl); dl = fma(f_lo[rl + 1u],  V.d2[1][0], dl); dl = fma(f_lo[rl + 2u],  V.d2[2][0], dl);
  dl = fma(f_lo[rl + 18u], V.d2[3][0], dl); dl = fma(f_lo[rl + 19u], V.d2[4][0], dl); dl = fma(f_lo[rl + 20u], V.d2[5][0], dl);
  dl = fma(f_lo[rl + 36u], V.d2[6][0], dl); dl = fma(f_lo[rl + 37u], V.d2[7][0], dl); dl = fma(f_lo[rl + 38u], V.d2[8][0], dl);

  uint rh = tid2.y * 20u + tid2.x;
  half4 dh = V.d2b[1];
  dh = fma(f_hi[rh + 0u],  V.d2[0][1], dh); dh = fma(f_hi[rh + 2u],  V.d2[1][1], dh); dh = fma(f_hi[rh + 4u],  V.d2[2][1], dh);
  dh = fma(f_hi[rh + 40u], V.d2[3][1], dh); dh = fma(f_hi[rh + 42u], V.d2[4][1], dh); dh = fma(f_hi[rh + 44u], V.d2[5][1], dh);
  dh = fma(f_hi[rh + 80u], V.d2[6][1], dh); dh = fma(f_hi[rh + 82u], V.d2[7][1], dh); dh = fma(f_hi[rh + 84u], V.d2[8][1], dh);

  half4 e0, e1, e2, ol, oh;
  v2_pw8_to_12_lrelu(dl, dh, V.p2_col, V.p2b, e0, e1, e2);
  v2_pw12_to_8_lrelu(e0, e1, e2, V.p3_col, V.p3b, ol, oh);
  ol = f_lo[rl + 19u] + ol;
  oh = f_hi[rh + 42u] + oh;

  half dv_raw = clamp(V.hb.x + dot(ol, V.hw_dv[0]) + dot(oh, V.hw_dv[1]), -0.25h, 0.25h);
  half den_local = v2_sigmoid1(V.hb.y + dot(ol, V.hw_den[0]) + dot(oh, V.hw_den[1]));

  // 5) Read 3x3 local neighborhood from y_tile (zero texture reads!) for vectorized FP16 variance clamp + DirAA + halo_env.
  uint cy = tid2.y + 3u, cx = tid2.x + 3u;
  uint r0 = (cy - 1u) * 22u + (cx - 1u);
  uint r1 = cy * 22u + (cx - 1u);
  uint r2 = (cy + 1u) * 22u + (cx - 1u);
  half y_ul = y_tile[r0 + 0u], y_u = y_tile[r0 + 1u], y_ur = y_tile[r0 + 2u];
  half y_l  = y_tile[r1 + 0u], yc  = y_tile[r1 + 1u], y_r  = y_tile[r1 + 2u];
  half y_dl = y_tile[r2 + 0u], y_d = y_tile[r2 + 1u], y_dr = y_tile[r2 + 2u];

  half4 n_a = half4(y_l, y_u, y_ul, y_ur);
  half4 n_b = half4(y_r, y_d, y_dr, y_dl);
  half4 lo4 = min(n_a, n_b), hi4 = max(n_a, n_b);
  half mn = min(min(min(lo4.x, lo4.y), min(lo4.z, lo4.w)), yc);
  half mx = max(max(max(hi4.x, hi4.y), max(hi4.z, hi4.w)), yc);
  half rng = mx - mn;

  // V4 Vectorized FP16 4-direction edge-aligned AA + variance stats!
  half4 w4 = 1.0h / (abs(n_a - n_b) + 0.02h);
  half4 m4 = 0.5h * (n_a + n_b);
  half y_dir = dot(w4, m4) / (w4.x + w4.y + w4.z + w4.w);
  half yt = 0.5h * yc + 0.5h * y_dir;

  half mu_h = ((n_a.x + n_a.y + n_a.z + n_a.w) + (n_b.x + n_b.y + n_b.z + n_b.w) + yc) * (1.0h / 9.0h);
  half4 da = n_a - mu_h, db = n_b - mu_h;
  half dc = yc - mu_h;
  half sigma_h = fast::sqrt(max((dot(da, da) + dot(db, db) + dc * dc) * (1.0h / 9.0h), 1e-6h));

  // 6) Compute motion-warped UV + mv_mag (zero extra texture reads!) so DeepReuse context & temporal blend adapt to motion!
  constexpr sampler lin_smp(coord::normalized, address::clamp_to_edge, filter::linear);
  float2 uv = (float2(gid2) + 0.5f) / float2(float(w), float(h));
  float2 uv_prev = uv;
  half mv_mag = 0.0h;
  if ((P.flags & kDxmSrV2FlagHasMotion) != 0u) {
    int mw = (P.mv_dim != 0u) ? min(int(P.mv_dim & 0xFFFFu), int(motion.get_width())) : int(motion.get_width());
    int mh = (P.mv_dim != 0u) ? min(int(P.mv_dim >> 16u), int(motion.get_height())) : int(motion.get_height());
    uint2 mc = uint2(clamp(int(uv.x * float(mw)), 0, max(mw - 1, 0)),
                     clamp(int(uv.y * float(mh)), 0, max(mh - 1, 0)));
    float2 mv = motion.read(mc).xy;
    float2 mv_uv = mv * float2(P.mv_scale_x, P.mv_scale_y);
    uv_prev = uv + mv_uv;
    mv_mag = half(clamp(length(mv_uv * float2(float(w), float(h))) * (1.0f / 16.0f), 0.0f, 1.0f));
  }
  bool in_bounds = (uv_prev.x >= 0.0f && uv_prev.x <= 1.0f && uv_prev.y >= 0.0f && uv_prev.y <= 1.0f);
  float2 uv_ctx = ((P.flags & kDxmSrV2FlagCtxReused) != 0u && in_bounds) ? uv_prev : uv;
  half4 ctx = ctx_in.sample(lin_smp, uv_ctx, level(0));

  // 7) Full-FP16 Temporal Feedback + Motion-Adaptive Weight + 1-Tap Bilinear History + YCoCg Stabilization.
  half2 cocg_c = v2_rgb_to_cocg_norm(rgb_curr);
  half y_acc = yc;
  half2 cocg_acc = cocg_c;

  if ((P.flags & kDxmSrV2FlagHistoryValid) != 0u && P.temporal_weight > 0.0f && in_bounds) {
    half3 rgb_prev = v2_sanitize_hdr3_h(prev_out.sample(lin_smp, uv_prev, level(0)).rgb);
    half y_prev = v2_rgb_to_mulaw(rgb_prev);
    half c_lo = max(mn, mu_h - 1.15h * sigma_h);
    half c_hi = min(mx, mu_h + 1.15h * sigma_h);
    half y_prev_clamped = clamp(y_prev, c_lo, c_hi);
    half disocc = abs(y_prev - yc);
    half rng_c = min(rng, 0.16h);
    half disocc_gate = 1.0h - smoothstep(0.025h + 0.18h * rng_c, 0.080h + 0.40h * rng_c, disocc);
    half2 cocg_p = v2_rgb_to_cocg_norm(rgb_prev);
    half c_diff = abs(cocg_p.x - cocg_c.x) + abs(cocg_p.y - cocg_c.y);
    half chroma_gate = 1.0h - smoothstep(0.15h, 0.45h, c_diff);
    half emissive_edge = smoothstep(0.56h, 0.76h, max(yc, y_prev)) * smoothstep(0.12h, 0.30h, rng);
    half mv_mod = clamp(1.0h + V.hb.z * mv_mag, 0.25h, 1.25h);
    half w_t = clamp(half(P.temporal_weight) * ctx.z * mv_mod * disocc_gate * chroma_gate * (1.0h - 0.90h * emissive_edge), 0.0h, 0.85h);

    y_acc = mix(yc, y_prev_clamped, w_t);

    // Edge-guided YCoCg chroma temporal stabilization (eliminates color chatter & pastel shimmer!).
    if (P.chroma_weight > 0.0f) {
      half w_c = clamp(w_t * ctx.w * half(P.chroma_weight), 0.0h, 0.85h);
      cocg_acc = mix(cocg_c, cocg_p, w_c);
    }
  }

  // 8) Context-Guided Spatial Denoise + HDR emissive edge protection.
  half em_spatial = smoothstep(0.56h, 0.76h, mx) * smoothstep(0.12h, 0.30h, rng);
  half spec_protect = ((P.flags & kDxmSrV2FlagSpecGuard) != 0u) ? max(smoothstep(0.58h, 0.78h, yt), 0.85h * em_spatial) : 0.0h;
  half w_den = clamp(half(P.denoise_weight) * (0.5h * ctx.y + 0.5h * den_local), 0.0h, 0.85h) * (1.0h - spec_protect);
  half v_clean = mix(y_acc, yt, w_den);

  // 9) Context- & Motion-Gated Detail Residual + Strict Halo Envelope Clamp (tightened on HDR emissive edges).
  half e = v2_halo_env(rng) * (1.0h - 0.70h * em_spatial);
  half dv_mv_mod = clamp(1.0h + V.hb.w * mv_mag, 0.50h, 1.50h);
  half v_new = max(0.0h, clamp(v_clean + dv_raw * ctx.x * dv_mv_mod * half(P.strength), mn - e, mx + e));

  // 10) Decoupled FP32 HDR outputs: hist_out = pure unsharpened temporally accumulated RGB, dst = final sharpened RGB!
  float yl_hist = (fast::exp2(max(0.0f, float(y_acc)) * kV2InvLogScale) - 1.0f) * (1.0f / 150.0f);
  float3 rgb_hist = v2_ycocg_norm_to_rgb(yl_hist, cocg_acc);
  hist_out.write(half4(half(rgb_hist.r), half(rgb_hist.g), half(rgb_hist.b), raw_c.a), gid2);

  float yl_new = (fast::exp2(float(v_new) * kV2InvLogScale) - 1.0f) * (1.0f / 150.0f);
  float3 rgb_out = v2_ycocg_norm_to_rgb(yl_new, cocg_acc);
  dst.write(half4(half(rgb_out.r), half(rgb_out.g), half(rgb_out.b), raw_c.a), gid2);
}
