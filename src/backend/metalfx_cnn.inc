namespace {

struct DxmCnnParams {
  float strength;
  float crisp;
  uint32_t pad[2];
};
static_assert(sizeof(DxmCnnParams) == 16, "DxmCnnParams ABI");

struct DxmSrV2Params {
  float strength;
  float temporal_weight;
  float denoise_weight;
  float chroma_weight;
  float mv_scale_x;
  float mv_scale_y;
  float scale_norm;
  uint32_t mv_dim;
  uint32_t color_enc;
  uint32_t flags;
  float hist_exp_ratio;
  uint32_t pad1;
};
static_assert(sizeof(DxmSrV2Params) == 48, "DxmSrV2Params ABI");

struct DxmSrV2DedithParams {
  uint32_t in_w;
  uint32_t in_h;
  uint32_t off_x;
  uint32_t off_y;
};
static_assert(sizeof(DxmSrV2DedithParams) == 16, "DxmSrV2DedithParams ABI");

static constexpr uint32_t kDxmSrV2FlagHistoryValid = 1u << 0;
static constexpr uint32_t kDxmSrV2FlagHasMotion    = 1u << 1;
static constexpr uint32_t kDxmSrV2FlagDeepReuse    = 1u << 2;
static constexpr uint32_t kDxmSrV2FlagSpecGuard    = 1u << 3;
static constexpr uint32_t kDxmSrV2FlagHasReactive  = 1u << 4;
static constexpr uint32_t kDxmSrV2FlagCtxReused    = 1u << 5;

#include "metalfx_v5_weights.inc"

#include "metalfx_next_weights.inc"

NSString *const kDxmFastCnnSource = @R"(
#include <metal_stdlib>
using namespace metal;

struct DxmCnnParams {
  float strength;
  float crisp;
  uint pad[2];
};

static constexpr constant float kLogScale = 0.0813755f;
static constexpr constant float kInvLogScale = 12.288711f;

static inline half4 lrelu4(half4 z) {
  return select(z * 0.125h, z, z >= 0.0h);
}

// RG11B10Float max finite is 65024 (R/G) and 64512 (10-bit B); bright SSR/specular peaks above that arrive as +Inf.
// Map NaN/-Inf/<0 -> 0 while clamping +Inf -> 64000 so highlights stay bright instead of 0*Inf = NaN -> black rings.
static inline float3 sanitize_hdr3(float3 c) {
  return select(float3(0.0f), min(c, float3(64000.0f)), c >= float3(0.0f));
}

static inline float3 decode_color_f(float3 rgb, uint enc) {
  rgb = sanitize_hdr3(rgb);
  if (enc == 1u) {
    rgb = clamp(rgb, 0.0f, 1.0f);
    return select(pow((rgb + 0.055f) * (1.0f / 1.055f), float3(2.4f)), rgb * (1.0f / 12.92f), rgb <= 0.04045f);
  }
  if (enc == 2u) {
    float3 p = pow(clamp(rgb, 0.0f, 1.0f), float3(32.0f / 2523.0f));
    return pow(max(p - 3424.0f / 4096.0f, 0.0f) / max(2413.0f / 128.0f - (2392.0f / 128.0f) * p, 1e-7f),
               float3(16384.0f / 2610.0f)) * (10000.0f / 203.0f);
  }
  return rgb;
}

static inline float3 encode_color_f(float3 rgb, uint enc) {
  rgb = sanitize_hdr3(rgb);
  if (enc == 1u) {
    rgb = clamp(rgb, 0.0f, 1.0f);
    return select(1.055f * pow(rgb, float3(1.0f / 2.4f)) - 0.055f, 12.92f * rgb, rgb <= 0.0031308f);
  }
  if (enc == 2u) {
    float3 y = clamp(rgb * (203.0f / 10000.0f), 0.0f, 1.0f);
    float3 p = pow(y, float3(2610.0f / 16384.0f));
    return pow((3424.0f / 4096.0f + (2413.0f / 128.0f) * p) / (1.0f + (2392.0f / 128.0f) * p), float3(2523.0f / 32.0f));
  }
  return rgb;
}

static inline float rgb_to_mulaw_lin(float3 rgb) {
  rgb = sanitize_hdr3(rgb);
  float yl = 0.25f * rgb.r + 0.5f * rgb.g + 0.25f * rgb.b;
  return fast::log2(150.0f * yl + 1.0f) * kLogScale;
}

static inline float rgb_to_mulaw_enc(float3 rgb, uint enc) {
  rgb = decode_color_f(rgb, enc);
  float yl = 0.25f * rgb.r + 0.5f * rgb.g + 0.25f * rgb.b;
  return fast::log2(150.0f * yl + 1.0f) * kLogScale;
}

// How far past the local 3x3 min/max (mu-law luma) a sharpened value may go. Half the range at low contrast,
// a smaller share at high contrast where overshoot shows as a bright or dark halo (idea from MAKO's scaler).
static inline float halo_env(float rng) {
  return min(0.5f * rng, 0.02f + 0.25f * rng);
}

template <bool SpatialEnc>
static inline half4 apply_clean_landing_t(texture2d<half, access::sample> src,
                                          threadgroup const half *y_tile,
                                          threadgroup const half *y_tent,
                                          uint2 tid2,
                                          uint2 gid2,
                                          float dv_cnn,
                                          constant DxmCnnParams &P) {
  const uint enc = SpatialEnc ? P.pad[0] : 0u;
  const bool hi_scale = P.pad[1] != 0u;
  uint iy = tid2.y + 3u, ix = tid2.x + 3u;
  uint ty = tid2.y + 2u, tx = tid2.x + 2u;
  uint row = (iy - 1u) * 22u + (ix - 1u);
  half y_ul = y_tile[row + 0u],  y_u = y_tile[row + 1u],  y_ur = y_tile[row + 2u];
  half y_l  = y_tile[row + 22u], yc  = y_tile[row + 23u], y_r  = y_tile[row + 24u];
  half y_dl = y_tile[row + 44u], y_d = y_tile[row + 45u], y_dr = y_tile[row + 46u];
  half mn_nb = min(min(min(y_ul, y_u), min(y_ur, y_l)), min(min(y_r, y_dl), min(y_d, y_dr)));
  half mx_nb = max(max(max(y_ul, y_u), max(y_ur, y_l)), max(max(y_r, y_dl), max(y_d, y_dr)));
  half mn = min(mn_nb, yc);
  half mx = max(mx_nb, yc);
  float rng = (float)mx - (float)mn;

  // 1) 4-Axis Coherent Line / Grass-Blade Guard
  half span = max(yc - mn, mx - yc);
  bool is_line = false;
  if (span > 0.006h) {
    half thr_hi = mn + 0.45h * (yc - mn);
    half thr_lo = mx - 0.45h * (mx - yc);
    bool bright_l = ((yc - mn) > (mx - yc)) &&
                    ((min(y_l, y_r) >= thr_hi) || (min(y_u, y_d) >= thr_hi) ||
                     (min(y_ul, y_dr) >= thr_hi) || (min(y_ur, y_dl) >= thr_hi));
    bool dark_l   = ((mx - yc) >= (yc - mn)) &&
                    ((max(y_l, y_r) <= thr_lo) || (max(y_u, y_d) <= thr_lo) ||
                     (max(y_ul, y_dr) <= thr_lo) || (max(y_ur, y_dl) <= thr_lo));
    is_line = bright_l || dark_l;
  }

  // 2) Directional Gradient Coherence
  uint tc = ty * 20u + tx;
  float yt = (float)y_tent[tc];
  float gx_1 = (float)y_tent[tc + 1u]  - (float)y_tent[tc - 1u];
  float gy_1 = (float)y_tent[tc + 20u] - (float)y_tent[tc - 20u];
  float gx_2 = 0.5f * ((float)y_tent[tc + 2u]  - (float)y_tent[tc - 2u]);
  float gy_2 = 0.5f * ((float)y_tent[tc + 40u] - (float)y_tent[tc - 40u]);
  float gx_w = 0.55f * gx_1 + 0.45f * gx_2;
  float gy_w = 0.55f * gy_1 + 0.45f * gy_2;
  float g2 = gx_w * gx_w + gy_w * gy_w;
  float gmag = fast::sqrt(g2);

  float coh = clamp(gmag / (0.40f * rng + 1e-4f), 0.0f, 1.0f);

  // 3) Targeted Stochastic Shadow Stipple Denoiser vs Crisp Foliage Preservation:
  // Dissolve incoherent VSM shadow stipple & isolated 1-px salt-and-pepper noise without
  // blurring coherent sunlit grass, foliage, hair, or fine surface textures.
  float hf_dev = abs((float)yc - yt);
  float shadow_hi = hi_scale ? 0.52f : 0.46f;
  float shadow_zone = 1.0f - smoothstep(0.24f, shadow_hi, yt);
  float outlier_zone = 1.0f - smoothstep(0.55f, 0.75f, yt); // never treat bright HDR specular peaks as shadow stipple
  float incoh = (1.0f - smoothstep(0.16f, 0.44f, coh)) * (is_line ? 0.0f : 1.0f);
  float is_outlier = (((yc > mx_nb || yc < mn_nb) && !is_line) ? 1.0f : 0.0f) * outlier_zone;
  float stipple = clamp(shadow_zone * incoh * smoothstep(0.008f, hi_scale ? 0.042f : 0.050f, hf_dev) + 0.65f * is_outlier * incoh, 0.0f, 1.0f);

  float sil_damp = smoothstep(0.14f, 0.30f, rng) * smoothstep(0.60f, 0.86f, coh);

  float foliage_crisp = (1.0f - stipple) * (1.0f - sil_damp) *
                        smoothstep(0.012f, 0.060f, rng) * (1.0f - smoothstep(0.22f, 0.36f, rng));
  float dy_v4 = P.crisp * foliage_crisp * ((float)yc - yt);

  half4 rgba = src.read(gid2);
  float3 rgb_base = SpatialEnc ? decode_color_f(float3(rgba.rgb), enc) : sanitize_hdr3(float3(rgba.rgb));
  float yc_clean = is_outlier > 0.5f ? mix((float)yc, clamp((float)yc, (float)mn_nb, (float)mx_nb), 0.75f * incoh * is_outlier) : (float)yc;
  float v_base = mix(yc_clean, yt, 0.78f * stipple);

  if (stipple > 0.08f && g2 <= 1e-3f) {
    // Integer 3x3 tent average in linear RGB instead of hardware filter::linear (hardware bilinear on an +Inf
    // RG11B10Float neighbour produces 0*Inf = NaN inside the texture unit before shader clamping).
    const int w = (int)src.get_width(), h = (int)src.get_height();
    float3 c_acc = float3(0.0f);
    for (int dy = -1; dy <= 1; dy++) {
      int sy = clamp((int)gid2.y + dy, 0, h - 1);
      float wy = (dy == 0) ? 0.5f : 0.25f;
      for (int dx = -1; dx <= 1; dx++) {
        int sx = clamp((int)gid2.x + dx, 0, w - 1);
        float wxy = wy * ((dx == 0) ? 0.5f : 0.25f);
        float3 sc = float3(src.read(uint2(sx, sy)).rgb);
        c_acc += wxy * (SpatialEnc ? decode_color_f(sc, enc) : sanitize_hdr3(sc));
      }
    }
    rgb_base = mix(rgb_base, c_acc, 0.65f * stipple);
  }

  // Single-pass fused v4 + v5 halo clamp & exp2 reconstruction (eliminates duplicate log2/3x3/exp2).
  float e = halo_env(rng);
  float lo = (float)mn - e, hi = (float)mx + e;
  float v_new = max(0.0f, clamp(v_base + dy_v4, lo, hi));
  if (dv_cnn != 0.0f) v_new = max(0.0f, clamp(v_new + dv_cnn, lo, hi));
  float yl_new = (fast::exp2(v_new * kInvLogScale) - 1.0f) * (1.0f / 150.0f);

  float yl_old = 0.25f * rgb_base.r + 0.5f * rgb_base.g + 0.25f * rgb_base.b;
  float ratio = (yl_old > 1e-5f) ? (yl_new / yl_old) : 1.0f;
  float3 rgb_out = SpatialEnc ? encode_color_f(rgb_base * ratio, enc) : clamp(rgb_base * ratio, 0.0f, 64000.0f);
  return half4((half)rgb_out.r, (half)rgb_out.g, (half)rgb_out.b, rgba.a);
}
// DXM-SR v4: the landing alone, no CNN residual (D3D12MTL_MFX_NN=0).
kernel void dxm_clean_sr_v4(texture2d<half, access::sample> src [[texture(0)]],
                            texture2d<half, access::write>  dst [[texture(1)]],
                            constant DxmCnnParams &P            [[buffer(1)]],
                            uint2 tid2 [[thread_position_in_threadgroup]],
                            uint2 gid2 [[thread_position_in_grid]],
                            uint2 tg2  [[threadgroup_position_in_grid]]) {
  threadgroup half y_tile[22 * 22];
  threadgroup half y_tent[20 * 20];

  const int w = (int)src.get_width();
  const int h = (int)src.get_height();
  const int base_x = (int)(tg2.x * 16u) - 3;
  const int base_y = (int)(tg2.y * 16u) - 3;
  const uint flat = tid2.y * 16u + tid2.x;

  for (uint idx = flat; idx < 484u; idx += 256u) {
    int ly = (int)(idx / 22u), lx = (int)(idx % 22u);
    int gx = clamp(base_x + lx, 0, w - 1);
    int gy = clamp(base_y + ly, 0, h - 1);
    y_tile[idx] = (half)rgb_to_mulaw_lin(float3(src.read(uint2(gx, gy)).rgb));
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  for (uint idx = flat; idx < 400u; idx += 256u) {
    uint ty = idx / 20u, tx = idx % 20u;
    uint r = ty * 22u + tx;
    half r0 = y_tile[r + 0u]  + 2.0h * y_tile[r + 1u]  + y_tile[r + 2u];
    half r1 = y_tile[r + 22u] + 2.0h * y_tile[r + 23u] + y_tile[r + 24u];
    half r2 = y_tile[r + 44u] + 2.0h * y_tile[r + 45u] + y_tile[r + 46u];
    y_tent[idx] = (r0 + 2.0h * r1 + r2) * 0.0625h;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  if ((int)gid2.x >= w || (int)gid2.y >= h) return;
  dst.write(apply_clean_landing_t<false>(src, y_tile, y_tent, tid2, gid2, 0.0f, P), gid2);
}

kernel void dxm_clean_sr_v4_spatial(texture2d<half, access::sample> src [[texture(0)]],
                                    texture2d<half, access::write>  dst [[texture(1)]],
                                    constant DxmCnnParams &P            [[buffer(1)]],
                                    uint2 tid2 [[thread_position_in_threadgroup]],
                                    uint2 gid2 [[thread_position_in_grid]],
                                    uint2 tg2  [[threadgroup_position_in_grid]]) {
  threadgroup half y_tile[22 * 22];
  threadgroup half y_tent[20 * 20];
  const int w = (int)src.get_width(), h = (int)src.get_height();
  const int base_x = (int)(tg2.x * 16u) - 3, base_y = (int)(tg2.y * 16u) - 3;
  const uint flat = tid2.y * 16u + tid2.x;
  for (uint idx = flat; idx < 484u; idx += 256u) {
    int ly = (int)(idx / 22u), lx = (int)(idx % 22u);
    y_tile[idx] = (half)rgb_to_mulaw_enc(float3(src.read(uint2(clamp(base_x + lx, 0, w - 1), clamp(base_y + ly, 0, h - 1))).rgb), P.pad[0]);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  for (uint idx = flat; idx < 400u; idx += 256u) {
    uint ty = idx / 20u, tx = idx % 20u, r = ty * 22u + tx;
    half r0 = y_tile[r + 0u]  + 2.0h * y_tile[r + 1u]  + y_tile[r + 2u];
    half r1 = y_tile[r + 22u] + 2.0h * y_tile[r + 23u] + y_tile[r + 24u];
    half r2 = y_tile[r + 44u] + 2.0h * y_tile[r + 45u] + y_tile[r + 46u];
    y_tent[idx] = (r0 + 2.0h * r1 + r2) * 0.0625h;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if ((int)gid2.x >= w || (int)gid2.y >= h) return;
  dst.write(apply_clean_landing_t<true>(src, y_tile, y_tent, tid2, gid2, 0.0f, P), gid2);
}
// DXM-SR v5: v4 landing + a learned sep8 luma CNN residual (trained on MetalFX vs native frames).
struct DxmV5W {
  half4 c1[9][2]; half4 c1b[2];
  half4 d2[9][2]; half4 d2b[2];
  half4 p2[8][2]; half4 p2b[2];
  half4 d3[9][2]; half4 d3b[2];
  half4 p3[8][2]; half4 p3b[2];
  half4 hw[2];    half  hb; half pad[3];
};

static inline void v5_pw(half4 xl, half4 xh, constant half4 (*p)[2], constant half4 *b, thread half4 &ol, thread half4 &oh) {
  ol = lrelu4(b[0] + half4(dot(xl, p[0][0]) + dot(xh, p[0][1]), dot(xl, p[1][0]) + dot(xh, p[1][1]),
                           dot(xl, p[2][0]) + dot(xh, p[2][1]), dot(xl, p[3][0]) + dot(xh, p[3][1])));
  oh = lrelu4(b[1] + half4(dot(xl, p[4][0]) + dot(xh, p[4][1]), dot(xl, p[5][0]) + dot(xh, p[5][1]),
                           dot(xl, p[6][0]) + dot(xh, p[6][1]), dot(xl, p[7][0]) + dot(xh, p[7][1])));
}

kernel void dxm_clean_sr_v5(texture2d<half, access::sample> src [[texture(0)]],
                            texture2d<half, access::write>  dst [[texture(1)]],
                            constant DxmV5W &V                  [[buffer(0)]],
                            constant DxmCnnParams &P            [[buffer(1)]],
                            uint2 tid2 [[thread_position_in_threadgroup]],
                            uint2 gid2 [[thread_position_in_grid]],
                            uint2 tg2  [[threadgroup_position_in_grid]]) {
  threadgroup half y_tile[22 * 22];
  threadgroup half y_tent[20 * 20];
  threadgroup half4 f1_lo[20 * 20], f1_hi[20 * 20];
  threadgroup half4 f2_lo[18 * 18], f2_hi[18 * 18];

  const int w = (int)src.get_width();
  const int h = (int)src.get_height();
  const int base_x = (int)(tg2.x * 16u) - 3;
  const int base_y = (int)(tg2.y * 16u) - 3;
  const uint flat = tid2.y * 16u + tid2.x;

  for (uint idx = flat; idx < 484u; idx += 256u) {
    int ly = (int)(idx / 22u), lx = (int)(idx % 22u);
    int gx = clamp(base_x + lx, 0, w - 1);
    int gy = clamp(base_y + ly, 0, h - 1);
    y_tile[idx] = (half)rgb_to_mulaw_lin(float3(src.read(uint2(gx, gy)).rgb));
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  // Layer 1 (3x3, 1 -> 8) on 20x20, and the v4 landing's tent on the same grid
  for (uint idx = flat; idx < 400u; idx += 256u) {
    uint ty = idx / 20u, tx = idx % 20u;
    uint r = ty * 22u + tx;
    half t[9] = {y_tile[r], y_tile[r + 1u], y_tile[r + 2u], y_tile[r + 22u], y_tile[r + 23u], y_tile[r + 24u],
                 y_tile[r + 44u], y_tile[r + 45u], y_tile[r + 46u]};
    y_tent[idx] = ((t[0] + 2.0h * t[1] + t[2]) + 2.0h * (t[3] + 2.0h * t[4] + t[5]) + (t[6] + 2.0h * t[7] + t[8])) * 0.0625h;
    half4 sl = V.c1b[0], sh = V.c1b[1];
    for (uint k = 0; k < 9u; k++) { sl = fma(half4(t[k]), V.c1[k][0], sl); sh = fma(half4(t[k]), V.c1[k][1], sh); }
    f1_lo[idx] = lrelu4(sl); f1_hi[idx] = lrelu4(sh);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  // Layer 2 (depthwise 3x3 + pointwise 8x8) on 18x18
  for (uint idx = flat; idx < 324u; idx += 256u) {
    uint my = idx / 18u, mx = idx % 18u;
    uint r = my * 20u + mx;
    half4 dl = V.d2b[0], dh = V.d2b[1];
    for (uint ky = 0; ky < 3u; ky++) for (uint kx = 0; kx < 3u; kx++) {
      uint q = r + ky * 20u + kx, k = ky * 3u + kx;
      dl = fma(f1_lo[q], V.d2[k][0], dl); dh = fma(f1_hi[q], V.d2[k][1], dh);
    }
    half4 ol, oh; v5_pw(dl, dh, V.p2, V.p2b, ol, oh);
    f2_lo[idx] = ol; f2_hi[idx] = oh;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  if ((int)gid2.x >= w || (int)gid2.y >= h) return;

  // Layer 3 (depthwise 3x3 + pointwise 8x8) + head (8 -> 1) in registers
  uint r = tid2.y * 18u + tid2.x;
  half4 dl = V.d3b[0], dh = V.d3b[1];
  for (uint ky = 0; ky < 3u; ky++) for (uint kx = 0; kx < 3u; kx++) {
    uint q = r + ky * 18u + kx, k = ky * 3u + kx;
    dl = fma(f2_lo[q], V.d3[k][0], dl); dh = fma(f2_hi[q], V.d3[k][1], dh);
  }
  half4 ol, oh; v5_pw(dl, dh, V.p3, V.p3b, ol, oh);
  float dv = clamp((float)(V.hb + dot(ol, V.hw[0]) + dot(oh, V.hw[1])) * P.strength, -0.25f, 0.25f);
  dst.write(apply_clean_landing_t<false>(src, y_tile, y_tent, tid2, gid2, dv, P), gid2);
}

kernel void dxm_clean_sr_v5_spatial(texture2d<half, access::sample> src [[texture(0)]],
                                    texture2d<half, access::write>  dst [[texture(1)]],
                                    constant DxmV5W &V                  [[buffer(0)]],
                                    constant DxmCnnParams &P            [[buffer(1)]],
                                    uint2 tid2 [[thread_position_in_threadgroup]],
                                    uint2 gid2 [[thread_position_in_grid]],
                                    uint2 tg2  [[threadgroup_position_in_grid]]) {
  threadgroup half y_tile[22 * 22];
  threadgroup half y_tent[20 * 20];
  threadgroup half4 f1_lo[20 * 20], f1_hi[20 * 20];
  threadgroup half4 f2_lo[18 * 18], f2_hi[18 * 18];
  const int w = (int)src.get_width(), h = (int)src.get_height();
  const int base_x = (int)(tg2.x * 16u) - 3, base_y = (int)(tg2.y * 16u) - 3;
  const uint flat = tid2.y * 16u + tid2.x;
  for (uint idx = flat; idx < 484u; idx += 256u) {
    int ly = (int)(idx / 22u), lx = (int)(idx % 22u);
    y_tile[idx] = (half)rgb_to_mulaw_enc(float3(src.read(uint2(clamp(base_x + lx, 0, w - 1), clamp(base_y + ly, 0, h - 1))).rgb), P.pad[0]);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  for (uint idx = flat; idx < 400u; idx += 256u) {
    uint ty = idx / 20u, tx = idx % 20u, r = ty * 22u + tx;
    half t[9] = {y_tile[r], y_tile[r + 1u], y_tile[r + 2u], y_tile[r + 22u], y_tile[r + 23u], y_tile[r + 24u],
                 y_tile[r + 44u], y_tile[r + 45u], y_tile[r + 46u]};
    y_tent[idx] = ((t[0] + 2.0h * t[1] + t[2]) + 2.0h * (t[3] + 2.0h * t[4] + t[5]) + (t[6] + 2.0h * t[7] + t[8])) * 0.0625h;
    half4 sl = V.c1b[0], sh = V.c1b[1];
    for (uint k = 0; k < 9u; k++) { sl = fma(half4(t[k]), V.c1[k][0], sl); sh = fma(half4(t[k]), V.c1[k][1], sh); }
    f1_lo[idx] = lrelu4(sl); f1_hi[idx] = lrelu4(sh);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  for (uint idx = flat; idx < 324u; idx += 256u) {
    uint my = idx / 18u, mx = idx % 18u, r = my * 20u + mx;
    half4 dl = V.d2b[0], dh = V.d2b[1];
    for (uint ky = 0; ky < 3u; ky++) for (uint kx = 0; kx < 3u; kx++) {
      uint q = r + ky * 20u + kx, k = ky * 3u + kx;
      dl = fma(f1_lo[q], V.d2[k][0], dl); dh = fma(f1_hi[q], V.d2[k][1], dh);
    }
    half4 ol, oh; v5_pw(dl, dh, V.p2, V.p2b, ol, oh);
    f2_lo[idx] = ol; f2_hi[idx] = oh;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if ((int)gid2.x >= w || (int)gid2.y >= h) return;
  uint r = tid2.y * 18u + tid2.x;
  half4 dl = V.d3b[0], dh = V.d3b[1];
  for (uint ky = 0; ky < 3u; ky++) for (uint kx = 0; kx < 3u; kx++) {
    uint q = r + ky * 18u + kx, k = ky * 3u + kx;
    dl = fma(f2_lo[q], V.d3[k][0], dl); dh = fma(f2_hi[q], V.d3[k][1], dh);
  }
  half4 ol, oh; v5_pw(dl, dh, V.p3, V.p3b, ol, oh);
  float dv = clamp((float)(V.hb + dot(ol, V.hw[0]) + dot(oh, V.hw[1])) * P.strength, -0.25f, 0.25f);
  dst.write(apply_clean_landing_t<true>(src, y_tile, y_tent, tid2, gid2, dv, P), gid2);
}

// dxm_fxaa: FXAA 3.11 (quality 12 search) on the game's image before MetalFX's spatial scaler (-dxm-aa, for games whose
// own anti-aliasing is off or weak). P.strength = sub-pixel amount, P.pad[0] = 1 for HDR (luma compressed y / (1 + y)).
static inline float aa_luma(float3 c, bool hdr) {
  float y = dot(sanitize_hdr3(c), float3(0.299f, 0.587f, 0.114f));
  return hdr ? y / (1.0f + y) : y;
}

kernel void dxm_fxaa(texture2d<float, access::sample> src [[texture(0)]],
                     texture2d<float, access::write> dst [[texture(1)]],
                     constant DxmCnnParams &P [[buffer(1)]],
                     uint2 gid [[thread_position_in_grid]]) {
  const int W = (int)dst.get_width(), H = (int)dst.get_height();
  if ((int)gid.x >= W || (int)gid.y >= H) return;
  constexpr sampler smp(coord::normalized, address::clamp_to_edge, filter::linear);
  const bool hdr = P.pad[0] != 0u;
  const float2 px = 1.0f / float2(W, H);
  const float2 uv = (float2(gid) + 0.5f) * px;
  auto rd = [&](int dx, int dy) {
    return sanitize_hdr3(src.read(uint2(clamp((int)gid.x + dx, 0, W - 1), clamp((int)gid.y + dy, 0, H - 1))).rgb);
  };
  const float3 cM = rd(0, 0);
  const float lM = aa_luma(cM, hdr), lN = aa_luma(rd(0, -1), hdr), lS = aa_luma(rd(0, 1), hdr);
  const float lW = aa_luma(rd(-1, 0), hdr), lE = aa_luma(rd(1, 0), hdr);
  const float rmax = max(lM, max(max(lN, lS), max(lW, lE)));
  const float rmin = min(lM, min(min(lN, lS), min(lW, lE)));
  const float range = rmax - rmin;
  if (range < max(0.0312f, rmax * 0.125f)) { dst.write(float4(cM, 1.0f), gid); return; }
  const float lNW = aa_luma(rd(-1, -1), hdr), lNE = aa_luma(rd(1, -1), hdr);
  const float lSW = aa_luma(rd(-1, 1), hdr), lSE = aa_luma(rd(1, 1), hdr);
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
  dst.write(float4(sanitize_hdr3(src.sample(smp, posM, level(0)).rgb), 1.0f), gid);
}

// ============================================================================
// DXM-SR Next: MS2L-C8 (~0.65 ms) & V3 Temporal MS2L-C8-InvB12 + YCoCg (~1.15 ms)
// ============================================================================
struct DxmSrMs2lW {
  half4 c1[9][2];
  half4 c1b[2];
  half4 d2[9][2];     // [tap][0] = dil=1 sharp (5x5 RF), [tap][1] = dil=2 context/denoise (7x7 RF)
  half4 d2b[2];
  half4 p2_col[8][2]; // column-major vector FMA 8x8
  half4 p2b[2];
  half4 hw[2];
  half4 hb;
  half4 pad;
};

struct DxmSrV2CtxW {
  half4 d1[9];
  half4 d1b;
  half4 p1[16];
  half4 p1b[4];
  half4 d2[9][4];
  half4 d2b[4];
  half4 head[4][4];
  half4 hb;
  half4 scale_bias;
  half4 scale_film;
  half4 pad;
};

struct DxmSrV2TnrW {
  half4 c1[9][2];
  half4 c1b[2];
  half4 d2[9][2];
  half4 d2b[2];
  half4 p2_col[8][3];
  half4 p2b[3];
  half4 p3_col[12][2];
  half4 p3b[2];
  half4 hw_dv[2];
  half4 hw_den[2];
  half4 hb;     // .x=dv_b, .y=den_b, .z=mv_temp_w, .w=mv_dv_w
  half4 pad[2];
};

struct DxmSrV2Params {
  float strength;
  float temporal_weight;
  float denoise_weight;
  float chroma_weight;
  float mv_scale_x;
  float mv_scale_y;
  float scale_norm;
  uint mv_dim;
  uint color_enc;
  uint flags;
  float hist_exp_ratio;
  uint pad1;
};

struct DxmSrV2DedithParams {
  uint in_w;
  uint in_h;
  uint off_x;
  uint off_y;
};

static inline half3 dxm_sanitize_hdr3_h(half3 c) {
  return select(half3(0.0h), min(c, half3(64000.0h)), c >= half3(0.0h));
}

static inline half dxm_rgb_to_mulaw_h(half3 rgb) {
  float yl = 0.25f * float(rgb.r) + 0.5f * float(rgb.g) + 0.25f * float(rgb.b);
  return half(fast::log2(150.0f * yl + 1.0f) * kLogScale);
}

static inline half4 dxm_sigmoid4(half4 x) {
  half4 xc = clamp(x, half4(-10.0h), half4(10.0h));
  return half4(1.0h) / (half4(1.0h) + exp(-xc));
}

static inline half dxm_sigmoid1(half x) {
  half xc = clamp(x, -10.0h, 10.0h);
  return 1.0h / (1.0h + exp(-xc));
}

static inline half2 dxm_rgb_to_cocg_norm(half3 rgb) {
  float3 c = float3(rgb);
  float yl = 0.25f * c.r + 0.5f * c.g + 0.25f * c.b;
  float inv_y = (yl > 1e-4f) ? (1.0f / (yl + 0.01f)) : 0.0f;
  return half2(half((c.r - c.b) * inv_y), half((c.g - 0.5f * (c.r + c.b)) * inv_y));
}

static inline float3 dxm_ycocg_norm_to_rgb(float yl_new, half2 cocg) {
  float scale = yl_new + 0.01f;
  float co = float(cocg.x) * scale;
  float cg = float(cocg.y) * scale;
  float tmp = yl_new - 0.5f * cg;
  return clamp(float3(tmp + 0.5f * co, yl_new + 0.5f * cg, tmp - 0.5f * co), 0.0f, 64000.0f);
}

static inline half dxm_halo_env_h(half rng) {
  return min(0.5h * rng, 0.02h + 0.25h * rng);
}

static inline uint2 dxm_border_coord_22_3(uint b) {
  if (b < 66u) return uint2(b % 22u, b / 22u);
  b -= 66u;
  if (b < 96u) {
    uint row = b / 6u, col = b % 6u;
    return uint2(col < 3u ? col : (16u + col), 3u + row);
  }
  b -= 96u;
  return uint2(b % 22u, 19u + b / 22u);
}

static inline void dxm_pw8_col_lrelu(half4 xl, half4 xh, constant half4 (*w_col)[2], constant half4 *b,
                                     thread half4 &ol, thread half4 &oh) {
  half4 al = b[0], ah = b[1];
  al = fma(half4(xl.x), w_col[0][0], al); ah = fma(half4(xl.x), w_col[0][1], ah);
  al = fma(half4(xl.y), w_col[1][0], al); ah = fma(half4(xl.y), w_col[1][1], ah);
  al = fma(half4(xl.z), w_col[2][0], al); ah = fma(half4(xl.z), w_col[2][1], ah);
  al = fma(half4(xl.w), w_col[3][0], al); ah = fma(half4(xl.w), w_col[3][1], ah);
  al = fma(half4(xh.x), w_col[4][0], al); ah = fma(half4(xh.x), w_col[4][1], ah);
  al = fma(half4(xh.y), w_col[5][0], al); ah = fma(half4(xh.y), w_col[5][1], ah);
  al = fma(half4(xh.z), w_col[6][0], al); ah = fma(half4(xh.z), w_col[6][1], ah);
  al = fma(half4(xh.w), w_col[7][0], al); ah = fma(half4(xh.w), w_col[7][1], ah);
  ol = lrelu4(al);
  oh = lrelu4(ah);
}

static inline void dxm_pw8_to_12_lrelu(half4 xl, half4 xh, constant half4 (*w_col)[3], constant half4 *b,
                                       thread half4 &e0, thread half4 &e1, thread half4 &e2) {
  half4 a0 = b[0], a1 = b[1], a2 = b[2];
  a0 = fma(half4(xl.x), w_col[0][0], a0); a1 = fma(half4(xl.x), w_col[0][1], a1); a2 = fma(half4(xl.x), w_col[0][2], a2);
  a0 = fma(half4(xl.y), w_col[1][0], a0); a1 = fma(half4(xl.y), w_col[1][1], a1); a2 = fma(half4(xl.y), w_col[1][2], a2);
  a0 = fma(half4(xl.z), w_col[2][0], a0); a1 = fma(half4(xl.z), w_col[2][1], a1); a2 = fma(half4(xl.z), w_col[2][2], a2);
  a0 = fma(half4(xl.w), w_col[3][0], a0); a1 = fma(half4(xl.w), w_col[3][1], a1); a2 = fma(half4(xl.w), w_col[3][2], a2);
  a0 = fma(half4(xh.x), w_col[4][0], a0); a1 = fma(half4(xh.x), w_col[4][1], a1); a2 = fma(half4(xh.x), w_col[4][2], a2);
  a0 = fma(half4(xh.y), w_col[5][0], a0); a1 = fma(half4(xh.y), w_col[5][1], a1); a2 = fma(half4(xh.y), w_col[5][2], a2);
  a0 = fma(half4(xh.z), w_col[6][0], a0); a1 = fma(half4(xh.z), w_col[6][1], a1); a2 = fma(half4(xh.z), w_col[6][2], a2);
  a0 = fma(half4(xh.w), w_col[7][0], a0); a1 = fma(half4(xh.w), w_col[7][1], a1); a2 = fma(half4(xh.w), w_col[7][2], a2);
  e0 = lrelu4(a0); e1 = lrelu4(a1); e2 = lrelu4(a2);
}

static inline void dxm_pw12_to_8_lrelu(half4 e0, half4 e1, half4 e2, constant half4 (*w_col)[2], constant half4 *b,
                                       thread half4 &ol, thread half4 &oh) {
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
  ol = lrelu4(al);
  oh = lrelu4(ah);
}

template <bool SpatialEnc>
static inline void dxm_ms2l_c8_body(texture2d<half, access::sample> src,
                                    texture2d<half, access::write> dst,
                                    constant DxmSrMs2lW &V,
                                    constant DxmCnnParams &P,
                                    threadgroup half *y_tile,
                                    threadgroup half4 *f_lo,
                                    threadgroup half4 *f_hi,
                                    uint2 tid2, uint2 gid2, uint2 tg2) {
  const int w = int(src.get_width()), h = int(src.get_height());
  const int base_x = int(tg2.x * 16u) - 3, base_y = int(tg2.y * 16u) - 3;
  const uint flat = tid2.y * 16u + tid2.x;
  const uint enc = SpatialEnc ? P.pad[0] : 0u;

  half4 raw_c = src.read(uint2(clamp(int(gid2.x), 0, w - 1), clamp(int(gid2.y), 0, h - 1)));
  half3 rgb_lin = SpatialEnc ? half3(decode_color_f(float3(raw_c.rgb), enc)) : dxm_sanitize_hdr3_h(raw_c.rgb);
  y_tile[(tid2.y + 3u) * 22u + (tid2.x + 3u)] = dxm_rgb_to_mulaw_h(rgb_lin);

  if (flat < 228u) {
    uint2 bc = dxm_border_coord_22_3(flat);
    half3 hr = src.read(uint2(clamp(base_x + int(bc.x), 0, w - 1), clamp(base_y + int(bc.y), 0, h - 1))).rgb;
    half3 hlin = SpatialEnc ? half3(decode_color_f(float3(hr), enc)) : dxm_sanitize_hdr3_h(hr);
    y_tile[bc.y * 22u + bc.x] = dxm_rgb_to_mulaw_h(hlin);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  for (uint idx = flat; idx < 400u; idx += 256u) {
    uint ty = idx / 20u, tx = idx % 20u, r = ty * 22u + tx;
    half t0 = y_tile[r + 0u],  t1 = y_tile[r + 1u],  t2 = y_tile[r + 2u];
    half t3 = y_tile[r + 22u], t4 = y_tile[r + 23u], t5 = y_tile[r + 24u];
    half t6 = y_tile[r + 44u], t7 = y_tile[r + 45u], t8 = y_tile[r + 46u];
    half4 sh = V.c1b[1];
    sh = fma(half4(t0), V.c1[0][1], sh); sh = fma(half4(t1), V.c1[1][1], sh); sh = fma(half4(t2), V.c1[2][1], sh);
    sh = fma(half4(t3), V.c1[3][1], sh); sh = fma(half4(t4), V.c1[4][1], sh); sh = fma(half4(t5), V.c1[5][1], sh);
    sh = fma(half4(t6), V.c1[6][1], sh); sh = fma(half4(t7), V.c1[7][1], sh); sh = fma(half4(t8), V.c1[8][1], sh);
    f_hi[idx] = lrelu4(sh);
    if (tx >= 1u && tx <= 18u && ty >= 1u && ty <= 18u) {
      half4 sl = V.c1b[0];
      sl = fma(half4(t0), V.c1[0][0], sl); sl = fma(half4(t1), V.c1[1][0], sl); sl = fma(half4(t2), V.c1[2][0], sl);
      sl = fma(half4(t3), V.c1[3][0], sl); sl = fma(half4(t4), V.c1[4][0], sl); sl = fma(half4(t5), V.c1[5][0], sl);
      sl = fma(half4(t6), V.c1[6][0], sl); sl = fma(half4(t7), V.c1[7][0], sl); sl = fma(half4(t8), V.c1[8][0], sl);
      f_lo[(ty - 1u) * 18u + (tx - 1u)] = lrelu4(sl);
    }
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  if (int(gid2.x) >= w || int(gid2.y) >= h) return;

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

  half4 ol, oh;
  dxm_pw8_col_lrelu(dl, dh, V.p2_col, V.p2b, ol, oh);
  float dv = clamp(float(V.hb.x + dot(ol, V.hw[0]) + dot(oh, V.hw[1])) * P.strength, -0.25f, 0.25f);

  uint cy = tid2.y + 3u, cx = tid2.x + 3u;
  uint r0 = (cy - 1u) * 22u + (cx - 1u), r1 = cy * 22u + (cx - 1u), r2 = (cy + 1u) * 22u + (cx - 1u);
  half y_ul = y_tile[r0], y_u = y_tile[r0 + 1u], y_ur = y_tile[r0 + 2u];
  half y_l  = y_tile[r1], yc  = y_tile[r1 + 1u], y_r  = y_tile[r1 + 2u];
  half y_dl = y_tile[r2], y_d = y_tile[r2 + 1u], y_dr = y_tile[r2 + 2u];
  half mn = min(min(min(min(y_ul, y_u), min(y_ur, y_l)), min(min(y_r, y_dl), min(y_d, y_dr))), yc);
  half mx = max(max(max(max(y_ul, y_u), max(y_ur, y_l)), max(max(y_r, y_dl), max(y_d, y_dr))), yc);
  float rng = float(mx) - float(mn);
  float e = halo_env(rng);
  float v_new = max(0.0f, clamp(float(yc) + dv, float(mn) - e, float(mx) + e));
  float yl_new = (fast::exp2(v_new * kInvLogScale) - 1.0f) * (1.0f / 150.0f);
  float3 rgb_f = float3(rgb_lin);
  float yl_old = 0.25f * rgb_f.r + 0.5f * rgb_f.g + 0.25f * rgb_f.b;
  float ratio = (yl_old > 1e-5f) ? clamp(yl_new / yl_old, 0.0f, 8.0f) : 1.0f;
  float3 rgb_out = SpatialEnc ? encode_color_f(rgb_f * ratio, enc) : clamp(rgb_f * ratio, 0.0f, 64000.0f);
  dst.write(half4(half(rgb_out.r), half(rgb_out.g), half(rgb_out.b), raw_c.a), gid2);
}

kernel void dxm_sr_next_ms2l_c8(texture2d<half, access::sample> src [[texture(0)]],
                                texture2d<half, access::write>  dst [[texture(1)]],
                                constant DxmSrMs2lW &V              [[buffer(0)]],
                                constant DxmCnnParams &P            [[buffer(1)]],
                                uint2 tid2 [[thread_position_in_threadgroup]],
                                uint2 gid2 [[thread_position_in_grid]],
                                uint2 tg2  [[threadgroup_position_in_grid]]) {
  threadgroup half  y_tile[22 * 22];
  threadgroup half4 f_lo[18 * 18];
  threadgroup half4 f_hi[20 * 20];
  dxm_ms2l_c8_body<false>(src, dst, V, P, y_tile, f_lo, f_hi, tid2, gid2, tg2);
}

kernel void dxm_sr_next_ms2l_c8_spatial(texture2d<half, access::sample> src [[texture(0)]],
                                        texture2d<half, access::write>  dst [[texture(1)]],
                                        constant DxmSrMs2lW &V              [[buffer(0)]],
                                        constant DxmCnnParams &P            [[buffer(1)]],
                                        uint2 tid2 [[thread_position_in_threadgroup]],
                                        uint2 gid2 [[thread_position_in_grid]],
                                        uint2 tg2  [[threadgroup_position_in_grid]]) {
  threadgroup half  y_tile[22 * 22];
  threadgroup half4 f_lo[18 * 18];
  threadgroup half4 f_hi[20 * 20];
  dxm_ms2l_c8_body<true>(src, dst, V, P, y_tile, f_lo, f_hi, tid2, gid2, tg2);
}

// V4.2 Pre-Pass: Render-Res Strict 2x2 Periodic Bayer De-dither (~0.08 ms, bit-exact passthrough on non-dither pixels).
kernel void dxm_sr_v2_pre_dedither(texture2d<half, access::read>  src [[texture(0)]],
                                   texture2d<half, access::write> dst [[texture(1)]],
                                   constant DxmSrV2DedithParams &P    [[buffer(1)]],
                                   uint2 tid2 [[thread_position_in_threadgroup]],
                                   uint2 gid2 [[thread_position_in_grid]],
                                   uint2 tg2  [[threadgroup_position_in_grid]]) {
  threadgroup half y_tile[22 * 22];
  threadgroup half d_tile[18 * 18];

  const int iw = int(P.in_w), ih = int(P.in_h);
  const int base_x = int(tg2.x * 16u) - 3, base_y = int(tg2.y * 16u) - 3;
  const uint flat = tid2.y * 16u + tid2.x;

  for (uint idx = flat; idx < 484u; idx += 256u) {
    uint lx = idx % 22u, ly = idx / 22u;
    uint sx = P.off_x + uint(clamp(base_x + int(lx), 0, max(iw - 1, 0)));
    uint sy = P.off_y + uint(clamp(base_y + int(ly), 0, max(ih - 1, 0)));
    y_tile[idx] = dxm_rgb_to_mulaw_h(dxm_sanitize_hdr3_h(src.read(uint2(sx, sy)).rgb));
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  for (uint idx = flat; idx < 324u; idx += 256u) {
    uint tx = idx % 18u, ty = idx / 18u;
    uint c = (ty + 2u) * 22u + (tx + 2u);
    half yc  = y_tile[c];
    half yL  = y_tile[c - 1u],  yR  = y_tile[c + 1u];
    half yU  = y_tile[c - 22u], yD  = y_tile[c + 22u];
    half yL2 = y_tile[c - 2u],  yR2 = y_tile[c + 2u];
    half yU2 = y_tile[c - 44u], yD2 = y_tile[c + 44u];
    half ext_dark   = max(0.0h, min(min(yL - yc, yR - yc), min(yU - yc, yD - yc)));
    half ext_bright = max(0.0h, min(min(yc - yL, yc - yR), min(yc - yU, yc - yD)));
    half ext = max(ext_dark, ext_bright);
    half score = 0.0h;
    if (ext > 0.020h) {
      bool is_dark = (ext_dark >= ext_bright);
      half rep_x = is_dark ? max(max(0.0h, yL - yL2), max(0.0h, yR - yR2))
                           : max(max(0.0h, yL2 - yL), max(0.0h, yR2 - yR));
      half rep_y = is_dark ? max(max(0.0h, yU - yU2), max(0.0h, yD - yD2))
                           : max(max(0.0h, yU2 - yU), max(0.0h, yD2 - yD));
      half ext_gate = smoothstep(0.025h, 0.080h, ext);
      half rep_gate = smoothstep(0.30h * ext, 0.65h * ext, min(rep_x, rep_y));
      half p2_err = max(min(abs(yc - yL2), abs(yc - yR2)),
                        min(abs(yc - yU2), abs(yc - yD2)));
      half p2_gate = 1.0h - smoothstep(0.35h * ext, 0.75h * ext, p2_err);
      score = ext_gate * rep_gate * p2_gate;
    }
    d_tile[idx] = score;
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  if (gid2.x >= P.in_w || gid2.y >= P.in_h) return;

  uint dc = (tid2.y + 1u) * 18u + (tid2.x + 1u);
  half d_c  = d_tile[dc];
  half d_l  = d_tile[dc - 1u],  d_r  = d_tile[dc + 1u];
  half d_u  = d_tile[dc - 18u], d_d  = d_tile[dc + 18u];
  half d_ul = d_tile[dc - 19u], d_ur = d_tile[dc - 17u];
  half d_dl = d_tile[dc + 17u], d_dr = d_tile[dc + 19u];
  half bayer_w = max(d_c, max(0.5h * (d_l + d_r), max(0.5h * (d_u + d_d), 0.25h * (d_ul + d_ur + d_dl + d_dr))));

  half4 raw_c = src.read(uint2(P.off_x + gid2.x, P.off_y + gid2.y));
  if (bayer_w > 0.01h) {
    uint x0 = P.off_x + uint(max(int(gid2.x) - 1, 0));
    uint x1 = P.off_x + gid2.x;
    uint x2 = P.off_x + uint(min(int(gid2.x) + 1, max(iw - 1, 0)));
    uint y0 = P.off_y + uint(max(int(gid2.y) - 1, 0));
    uint y1 = P.off_y + gid2.y;
    uint y2 = P.off_y + uint(min(int(gid2.y) + 1, max(ih - 1, 0)));
    float3 c_c  = float3(dxm_sanitize_hdr3_h(raw_c.rgb));
    float3 c_l  = float3(dxm_sanitize_hdr3_h(src.read(uint2(x0, y1)).rgb));
    float3 c_r  = float3(dxm_sanitize_hdr3_h(src.read(uint2(x2, y1)).rgb));
    float3 c_u  = float3(dxm_sanitize_hdr3_h(src.read(uint2(x1, y0)).rgb));
    float3 c_d  = float3(dxm_sanitize_hdr3_h(src.read(uint2(x1, y2)).rgb));
    float3 c_ul = float3(dxm_sanitize_hdr3_h(src.read(uint2(x0, y0)).rgb));
    float3 c_ur = float3(dxm_sanitize_hdr3_h(src.read(uint2(x2, y0)).rgb));
    float3 c_dl = float3(dxm_sanitize_hdr3_h(src.read(uint2(x0, y2)).rgb));
    float3 c_dr = float3(dxm_sanitize_hdr3_h(src.read(uint2(x2, y2)).rgb));
    float3 rgb_tent = (4.0f * c_c + 2.0f * (c_l + c_r + c_u + c_d) + (c_ul + c_ur + c_dl + c_dr)) * (1.0f / 16.0f);
    float3 rgb_out = mix(c_c, rgb_tent, float(bayer_w));
    dst.write(half4(half(rgb_out.r), half(rgb_out.g), half(rgb_out.b), raw_c.a), gid2);
  } else {
    dst.write(raw_c, gid2);
  }
}

// V4 Pass 1: Quarter-Res 4-tap 2x2 Box 16-ch Context Mini-UNet + Uniform ScalarFiLM (~0.072 ms, maxTG=1024, 28x28 eff RF).
kernel void dxm_sr_v2_context(texture2d<half, access::sample> curr    [[texture(0)]],
                              texture2d<half, access::write>  ctx_out [[texture(1)]],
                              constant DxmSrV2CtxW &W                 [[buffer(0)]],
                              constant DxmSrV2Params &P               [[buffer(1)]],
                              uint2 tid2 [[thread_position_in_threadgroup]],
                              uint2 gid2 [[thread_position_in_grid]],
                              uint2 tg2  [[threadgroup_position_in_grid]]) {
  threadgroup half4 q_tile[20 * 20];
  threadgroup half4 f1_0[18 * 18];
  threadgroup half4 f1_1[18 * 18];
  threadgroup half4 f1_2[18 * 18];
  threadgroup half4 f1_3[18 * 18];

  constexpr sampler lin_smp(coord::normalized, address::clamp_to_edge, filter::linear);
  const int qw = int(ctx_out.get_width()), qh = int(ctx_out.get_height());
  const int fw = int(curr.get_width()), fh = int(curr.get_height());
  const float2 inv_full = float2(1.0f / float(fw), 1.0f / float(fh));
  const int base_x = int(tg2.x * 16u) - 2, base_y = int(tg2.y * 16u) - 2;
  const uint flat = tid2.y * 16u + tid2.x;

  for (uint idx = flat; idx < 400u; idx += 256u) {
    int cx = clamp(base_x + int(idx % 20u), 0, qw - 1);
    int cy = clamp(base_y + int(idx / 20u), 0, qh - 1);
    float2 base = float2(float(cx * 4), float(cy * 4));
    half3 s00 = dxm_sanitize_hdr3_h(curr.sample(lin_smp, (base + float2(1.0f, 1.0f)) * inv_full, level(0)).rgb);
    half3 s10 = dxm_sanitize_hdr3_h(curr.sample(lin_smp, (base + float2(3.0f, 1.0f)) * inv_full, level(0)).rgb);
    half3 s01 = dxm_sanitize_hdr3_h(curr.sample(lin_smp, (base + float2(1.0f, 3.0f)) * inv_full, level(0)).rgb);
    half3 s11 = dxm_sanitize_hdr3_h(curr.sample(lin_smp, (base + float2(3.0f, 3.0f)) * inv_full, level(0)).rgb);
    half y00 = dxm_rgb_to_mulaw_h(s00), y10 = dxm_rgb_to_mulaw_h(s10);
    half y01 = dxm_rgb_to_mulaw_h(s01), y11 = dxm_rgb_to_mulaw_h(s11);
    half mean_y = (y00 + y10 + y01 + y11) * 0.25h;
    half contrast_y = (abs(y00 - mean_y) + abs(y10 - mean_y) + abs(y01 - mean_y) + abs(y11 - mean_y)) * 0.5h;
    half dark_w = 1.0h - smoothstep(0.20h, 0.55h, mean_y);
    half2 cocg_a = dxm_rgb_to_cocg_norm((s00 + s10 + s01 + s11) * 0.25h);
    half chroma_e = clamp(abs(cocg_a.x) + abs(cocg_a.y), 0.0h, 4.0h) * 0.25h;
    q_tile[idx] = half4(mean_y, contrast_y, dark_w, chroma_e);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  for (uint idx = flat; idx < 324u; idx += 256u) {
    uint r0 = (idx / 18u) * 20u + (idx % 18u);
    half4 d = W.d1b;
    d = fma(q_tile[r0 + 0u],  W.d1[0], d); d = fma(q_tile[r0 + 1u],  W.d1[1], d); d = fma(q_tile[r0 + 2u],  W.d1[2], d);
    d = fma(q_tile[r0 + 20u], W.d1[3], d); d = fma(q_tile[r0 + 21u], W.d1[4], d); d = fma(q_tile[r0 + 22u], W.d1[5], d);
    d = fma(q_tile[r0 + 40u], W.d1[6], d); d = fma(q_tile[r0 + 41u], W.d1[7], d); d = fma(q_tile[r0 + 42u], W.d1[8], d);
    f1_0[idx] = lrelu4(W.p1b[0] + half4(dot(d, W.p1[0]),  dot(d, W.p1[1]),  dot(d, W.p1[2]),  dot(d, W.p1[3])));
    f1_1[idx] = lrelu4(W.p1b[1] + half4(dot(d, W.p1[4]),  dot(d, W.p1[5]),  dot(d, W.p1[6]),  dot(d, W.p1[7])));
    f1_2[idx] = lrelu4(W.p1b[2] + half4(dot(d, W.p1[8]),  dot(d, W.p1[9]),  dot(d, W.p1[10]), dot(d, W.p1[11])));
    f1_3[idx] = lrelu4(W.p1b[3] + half4(dot(d, W.p1[12]), dot(d, W.p1[13]), dot(d, W.p1[14]), dot(d, W.p1[15])));
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  if (int(gid2.x) >= qw || int(gid2.y) >= qh) return;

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
  d0 = lrelu4(d0); d1 = lrelu4(d1); d2 = lrelu4(d2); d3 = lrelu4(d3);

  half4 base_logits = W.hb + half4(
      dot(d0, W.head[0][0]) + dot(d1, W.head[0][1]) + dot(d2, W.head[0][2]) + dot(d3, W.head[0][3]),
      dot(d0, W.head[1][0]) + dot(d1, W.head[1][1]) + dot(d2, W.head[1][2]) + dot(d3, W.head[1][3]),
      dot(d0, W.head[2][0]) + dot(d1, W.head[2][1]) + dot(d2, W.head[2][2]) + dot(d3, W.head[2][3]),
      dot(d0, W.head[3][0]) + dot(d1, W.head[3][1]) + dot(d2, W.head[3][2]) + dot(d3, W.head[3][3]));
  half s = half(clamp(P.scale_norm, 0.0f, 1.0f));
  half4 logits = fma(base_logits, half4(1.0h) + clamp(s * W.scale_film, half4(-0.5h), half4(0.5h)), s * W.scale_bias);
  half4 sig = dxm_sigmoid4(logits);
  ctx_out.write(half4(0.35h + sig.x, sig.y, sig.z, sig.w), gid2);
}

// V2 Pass 2: Full-Res Temporal MS2L-C8 + Context + YCoCg Chroma Stabilization (~0.70-0.80 ms).
// Uses access::read on motion texture so all float formats (RG16F, RG32F, RGBA16F) validate cleanly.
// Writes directly to dst (output) + compressed RG11B10F hist_out to eliminate extra copy pass and halve history BW.
kernel void dxm_sr_v2_tnr(texture2d<half, access::sample>  curr     [[texture(0)]],
                          texture2d<half, access::sample>  prev_out [[texture(1)]],
                          texture2d<float, access::read>   motion   [[texture(2)]],
                          texture2d<half, access::sample>  ctx_in   [[texture(3)]],
                          texture2d<half, access::write>   dst      [[texture(4)]],
                          texture2d<half, access::write>   hist_out [[texture(5)]],
                          texture2d<float, access::read>   reactive [[texture(6)]],
                          constant DxmSrV2TnrW &V                   [[buffer(0)]],
                          constant DxmSrV2Params &P                 [[buffer(1)]],
                          uint2 tid2 [[thread_position_in_threadgroup]],
                          uint2 gid2 [[thread_position_in_grid]],
                          uint2 tg2  [[threadgroup_position_in_grid]]) {
  threadgroup half  y_tile[22 * 22];
  threadgroup half4 f_lo[18 * 18];
  threadgroup half4 f_hi[20 * 20];

  const int w = int(curr.get_width()), h = int(curr.get_height());
  const int base_x = int(tg2.x * 16u) - 3, base_y = int(tg2.y * 16u) - 3;
  const uint flat = tid2.y * 16u + tid2.x;

  half4 raw_c = curr.read(uint2(clamp(int(gid2.x), 0, w - 1), clamp(int(gid2.y), 0, h - 1)));
  half3 rgb_curr = dxm_sanitize_hdr3_h(raw_c.rgb);
  y_tile[(tid2.y + 3u) * 22u + (tid2.x + 3u)] = dxm_rgb_to_mulaw_h(rgb_curr);

  if (flat < 228u) {
    uint2 bc = dxm_border_coord_22_3(flat);
    half3 hr = curr.read(uint2(clamp(base_x + int(bc.x), 0, w - 1), clamp(base_y + int(bc.y), 0, h - 1))).rgb;
    y_tile[bc.y * 22u + bc.x] = dxm_rgb_to_mulaw_h(dxm_sanitize_hdr3_h(hr));
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  for (uint idx = flat; idx < 400u; idx += 256u) {
    uint ty = idx / 20u, tx = idx % 20u, r = ty * 22u + tx;
    half t0 = y_tile[r + 0u],  t1 = y_tile[r + 1u],  t2 = y_tile[r + 2u];
    half t3 = y_tile[r + 22u], t4 = y_tile[r + 23u], t5 = y_tile[r + 24u];
    half t6 = y_tile[r + 44u], t7 = y_tile[r + 45u], t8 = y_tile[r + 46u];
    half4 sh = V.c1b[1];
    sh = fma(half4(t0), V.c1[0][1], sh); sh = fma(half4(t1), V.c1[1][1], sh); sh = fma(half4(t2), V.c1[2][1], sh);
    sh = fma(half4(t3), V.c1[3][1], sh); sh = fma(half4(t4), V.c1[4][1], sh); sh = fma(half4(t5), V.c1[5][1], sh);
    sh = fma(half4(t6), V.c1[6][1], sh); sh = fma(half4(t7), V.c1[7][1], sh); sh = fma(half4(t8), V.c1[8][1], sh);
    f_hi[idx] = lrelu4(sh);
    if (tx >= 1u && tx <= 18u && ty >= 1u && ty <= 18u) {
      half4 sl = V.c1b[0];
      sl = fma(half4(t0), V.c1[0][0], sl); sl = fma(half4(t1), V.c1[1][0], sl); sl = fma(half4(t2), V.c1[2][0], sl);
      sl = fma(half4(t3), V.c1[3][0], sl); sl = fma(half4(t4), V.c1[4][0], sl); sl = fma(half4(t5), V.c1[5][0], sl);
      sl = fma(half4(t6), V.c1[6][0], sl); sl = fma(half4(t7), V.c1[7][0], sl); sl = fma(half4(t8), V.c1[8][0], sl);
      f_lo[(ty - 1u) * 18u + (tx - 1u)] = lrelu4(sl);
    }
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  if (int(gid2.x) >= w || int(gid2.y) >= h) return;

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
  dxm_pw8_to_12_lrelu(dl, dh, V.p2_col, V.p2b, e0, e1, e2);
  dxm_pw12_to_8_lrelu(e0, e1, e2, V.p3_col, V.p3b, ol, oh);
  ol = f_lo[rl + 19u] + ol;
  oh = f_hi[rh + 42u] + oh;
  half dv_raw = clamp(V.hb.x + dot(ol, V.hw_dv[0]) + dot(oh, V.hw_dv[1]), -0.25h, 0.25h);
  half den_local = dxm_sigmoid1(V.hb.y + dot(ol, V.hw_den[0]) + dot(oh, V.hw_den[1]));

  uint cy = tid2.y + 3u, cx = tid2.x + 3u;
  uint r0 = (cy - 1u) * 22u + (cx - 1u), r1 = cy * 22u + (cx - 1u), r2 = (cy + 1u) * 22u + (cx - 1u);
  half y_ul = y_tile[r0], y_u = y_tile[r0 + 1u], y_ur = y_tile[r0 + 2u];
  half y_l  = y_tile[r1], yc  = y_tile[r1 + 1u], y_r  = y_tile[r1 + 2u];
  half y_dl = y_tile[r2], y_d = y_tile[r2 + 1u], y_dr = y_tile[r2 + 2u];

  half4 n_a = half4(y_l, y_u, y_ul, y_ur);
  half4 n_b = half4(y_r, y_d, y_dr, y_dl);
  half4 lo4 = min(n_a, n_b), hi4 = max(n_a, n_b);
  half mn = min(min(min(lo4.x, lo4.y), min(lo4.z, lo4.w)), yc);
  half mx = max(max(max(hi4.x, hi4.y), max(hi4.z, hi4.w)), yc);
  half rng = mx - mn;

  // V4 Vectorized FP16 4-direction edge-aligned anti-aliasing filter + variance stats!
  half4 w4 = 1.0h / (abs(n_a - n_b) + 0.02h);
  half4 m4 = 0.5h * (n_a + n_b);
  half y_dir = dot(w4, m4) / (w4.x + w4.y + w4.z + w4.w);
  half yt = 0.5h * yc + 0.5h * y_dir;
  half mu_h = ((n_a.x + n_a.y + n_a.z + n_a.w) + (n_b.x + n_b.y + n_b.z + n_b.w) + yc) * (1.0h / 9.0h);
  half4 da = n_a - mu_h, db = n_b - mu_h;
  half dc = yc - mu_h;
  half sigma_h = fast::sqrt(max((dot(da, da) + dot(db, db) + dc * dc) * (1.0h / 9.0h), 1e-6h));

  // Motion-warped UV + mv_mag (zero extra texture reads!) + Motion-Warped DeepReuse ctx_in!
  constexpr sampler lin_smp(coord::normalized, address::clamp_to_edge, filter::linear);
  float2 uv = (float2(gid2) + 0.5f) / float2(float(w), float(h));
  float2 uv_prev = uv;
  half mv_mag = 0.0h;
  half mv_move = 0.0h;
  if ((P.flags & 2u) != 0u) {
    int mw = (P.mv_dim != 0u) ? min(int(P.mv_dim & 0xFFFFu), int(motion.get_width())) : int(motion.get_width());
    int mh = (P.mv_dim != 0u) ? min(int(P.mv_dim >> 16u), int(motion.get_height())) : int(motion.get_height());
    uint2 mc = uint2(clamp(int(uv.x * float(mw)), 0, max(mw - 1, 0)),
                     clamp(int(uv.y * float(mh)), 0, max(mh - 1, 0)));
    float2 mv_raw = motion.read(mc).xy;
    float2 mv = (isfinite(mv_raw.x) && isfinite(mv_raw.y)) ? mv_raw : float2(0.0f);
    float2 mv_uv = mv * float2(P.mv_scale_x, P.mv_scale_y);
    uv_prev = uv + mv_uv;
    float mv_px = length(mv_uv * float2(float(w), float(h)));
    mv_mag = half(clamp(mv_px * (1.0f / 16.0f), 0.0f, 1.0f));
    mv_move = half(smoothstep(0.15f, 2.5f, mv_px));
  }
  bool in_bounds = (uv_prev.x >= 0.0f && uv_prev.x <= 1.0f && uv_prev.y >= 0.0f && uv_prev.y <= 1.0f);
  float2 uv_ctx = ((P.flags & 32u) != 0u && in_bounds) ? uv_prev : uv;
  half4 ctx = ctx_in.sample(lin_smp, uv_ctx, level(0));

  // V4.2 Motion Anti-Shimmer across all upscaled presets (Quality..Ultra Perf; 0 on Native AA).
  half hi_scale = smoothstep(0.10h, 0.55h, half(P.scale_norm));
  half shimmer_motion = hi_scale * mv_move;
  half thin_hf = smoothstep(0.012h, 0.055h, abs(yc - y_dir));
  half em_lo = 0.68h + 0.08h * hi_scale;
  half em_hi = 0.88h + 0.08h * hi_scale;

  half reactive_val = 0.0h;
  if ((P.flags & 16u) != 0u) {
    int rw = (P.mv_dim != 0u) ? min(int(P.mv_dim & 0xFFFFu), int(reactive.get_width())) : int(reactive.get_width());
    int rh = (P.mv_dim != 0u) ? min(int(P.mv_dim >> 16u), int(reactive.get_height())) : int(reactive.get_height());
    int rx = clamp(int(uv.x * float(rw)), 0, max(rw - 1, 0));
    int ry = clamp(int(uv.y * float(rh)), 0, max(rh - 1, 0));
    // 5-tap cross dilation on reactive mask catches animated emissives/hologram fringes cleanly at low cost.
    reactive_val = half(max(
        reactive.read(uint2(rx, ry)).x,
        max(max(reactive.read(uint2(max(rx - 1, 0), ry)).x, reactive.read(uint2(min(rx + 1, max(rw - 1, 0)), ry)).x),
            max(reactive.read(uint2(rx, max(ry - 1, 0))).x, reactive.read(uint2(rx, min(ry + 1, max(rh - 1, 0)))).x))));
  }
  half reactive_gate = 1.0h - smoothstep(0.05h, 0.35h, reactive_val);

  half2 cocg_c = dxm_rgb_to_cocg_norm(rgb_curr);
  half y_acc = yc;
  half2 cocg_acc = cocg_c;
  half w_t_used = 0.0h;

  if ((P.flags & 1u) != 0u && P.temporal_weight > 0.0f && reactive_gate > 0.001h && in_bounds) {
    float exp_r = (isfinite(P.hist_exp_ratio) && P.hist_exp_ratio > 0.0f)
                      ? clamp(P.hist_exp_ratio, 0.125f, 8.0f)
                      : 1.0f;
    half3 rgb_prev_raw = dxm_sanitize_hdr3_h(prev_out.sample(lin_smp, uv_prev, level(0)).rgb);
    half3 rgb_prev = dxm_sanitize_hdr3_h(half3(float3(rgb_prev_raw) * exp_r));
    half y_prev = dxm_rgb_to_mulaw_h(rgb_prev);
    half sig_k = 1.20h + 0.55h * shimmer_motion * thin_hf;
    half c_lo = max(mn, mu_h - sig_k * sigma_h);
    half c_hi = min(mx, mu_h + sig_k * sigma_h);
    half y_prev_c = clamp(y_prev, c_lo, c_hi);
    half disocc = abs(y_prev - yc);
    half rng_c = min(rng, 0.16h);
    half dis_boost = 0.032h * shimmer_motion * thin_hf;
    half disocc_gate = 1.0h - smoothstep(0.025h + 0.18h * rng_c + dis_boost, 0.080h + 0.40h * rng_c + dis_boost, disocc);
    half2 cocg_p = dxm_rgb_to_cocg_norm(rgb_prev);
    half c_diff = abs(cocg_p.x - cocg_c.x) + abs(cocg_p.y - cocg_c.y);
    half chroma_gate = 1.0h - smoothstep(0.16h + 0.08h * shimmer_motion, 0.48h + 0.14h * shimmer_motion, c_diff);
    half emissive_edge = smoothstep(em_lo, em_hi, max(yc, y_prev)) * smoothstep(0.12h, 0.30h, rng);
    half mv_mod = mix(clamp(1.0h + V.hb.z * mv_mag, 0.25h, 1.25h),
                      clamp(1.0h + 0.35h * V.hb.z * mv_mag, 0.70h, 1.10h), shimmer_motion);
    half w_t = clamp(half(P.temporal_weight) * ctx.z * mv_mod * disocc_gate * chroma_gate * reactive_gate * (1.0h - 0.90h * emissive_edge), 0.0h, 0.85h);
    w_t_used = w_t;
    y_acc = mix(yc, y_prev_c, w_t);
    if (P.chroma_weight > 0.0f) {
      half w_c = clamp(w_t * 1.15h * max(ctx.w, 0.75h) * half(P.chroma_weight), 0.0h, 0.88h);
      cocg_acc = mix(cocg_c, cocg_p, w_c);
    }
  }

  half low_conf = in_bounds ? (1.0h - smoothstep(0.15h, 0.50h, w_t_used)) : 1.0h;
  half pan_damp = clamp(shimmer_motion * (0.45h + 0.55h * max(thin_hf, low_conf)), 0.0h, 0.92h);
  half em_spatial = smoothstep(em_lo, em_hi, mx) * smoothstep(0.12h, 0.30h, rng);
  half spec_protect = ((P.flags & 8u) != 0u)
                          ? max(smoothstep(0.70h + 0.08h * hi_scale, 0.90h + 0.08h * hi_scale, yt), 0.85h * em_spatial)
                          : 0.0h;
  half w_den_base = clamp(half(P.denoise_weight) * (0.5h * ctx.y + 0.5h * den_local), 0.0h, 0.85h);
  half w_den = min(0.92h, w_den_base + 0.48h * shimmer_motion * (0.40h + 0.60h * max(thin_hf, low_conf))) * (1.0h - spec_protect) * reactive_gate;
  half v_clean = mix(y_acc, yt, w_den);

  // Zero-bandwidth 5-tap Bounded RCAS from y_tile SRAM (attenuates on high contrast & during camera pan).
  half y_cross_min = min(yc, min(min(y_l, y_r), min(y_u, y_d)));
  half y_cross_max = max(yc, max(max(y_l, y_r), max(y_u, y_d)));
  half y_hp = yc - 0.25h * (y_l + y_r + y_u + y_d);
  half rcas_lobe = 1.0h / (1.0h + 4.0h * (y_cross_max - y_cross_min));
  half rcas_gate = (1.0h - pan_damp) * (1.0h - 0.85h * em_spatial) * reactive_gate * (0.35h + 0.65h * hi_scale);
  half dv_rcas = clamp(y_hp * rcas_lobe * (0.22h * ctx.x) * rcas_gate, -0.06h, 0.06h);

  half e = dxm_halo_env_h(rng) * (1.0h - 0.70h * max(em_spatial, 1.0h - reactive_gate)) * (1.0h - 0.70h * pan_damp);
  half dv_mv_mod = clamp(1.0h + V.hb.w * mv_mag, 0.50h, 1.50h) * (1.0h - pan_damp);
  half v_new = max(0.0h, clamp(v_clean + (dv_raw * ctx.x * dv_mv_mod + dv_rcas) * half(P.strength), mn - e, mx + e));
  // Decoupled FP32 HDR outputs: hist_out = pure unsharpened temporally accumulated RGB, dst = final sharpened RGB!
  float yl_hist = (fast::exp2(max(0.0f, float(y_acc)) * kInvLogScale) - 1.0f) * (1.0f / 150.0f);
  float3 rgb_hist = dxm_ycocg_norm_to_rgb(yl_hist, cocg_acc);
  hist_out.write(half4(half(rgb_hist.r), half(rgb_hist.g), half(rgb_hist.b), raw_c.a), gid2);

  float yl_new = (fast::exp2(float(v_new) * kInvLogScale) - 1.0f) * (1.0f / 150.0f);
  float3 rgb_out = dxm_ycocg_norm_to_rgb(yl_new, cocg_acc);
  dst.write(half4(half(rgb_out.r), half(rgb_out.g), half(rgb_out.b), raw_c.a), gid2);
}
)";

struct DxmCnnState {
  id<MTLComputePipelineState> pso_v4;
  id<MTLComputePipelineState> pso_v5;
  id<MTLComputePipelineState> pso_v4_spatial;
  id<MTLComputePipelineState> pso_v5_spatial;
  id<MTLComputePipelineState> pso_ms2l;
  id<MTLComputePipelineState> pso_ms2l_spatial;
  id<MTLComputePipelineState> pso_v2_dedith;
  id<MTLComputePipelineState> pso_v2_ctx;
  id<MTLComputePipelineState> pso_v2_tnr;
  id<MTLComputePipelineState> pso_aa;
  id<MTLBuffer> weights_v5;
  id<MTLBuffer> weights_ms2l;
  id<MTLBuffer> weights_v2_ctx;
  id<MTLBuffer> weights_v2_tnr;
  struct Scratch {
    MTLPixelFormat fmt = MTLPixelFormatInvalid;
    NSUInteger w = 0, h = 0;
    id<MTLTexture> mfx_out[3] = {};
    id<MTLTexture> cnn_out = nil;
    id<MTLTexture> v2_ctx = nil;
    id<MTLTexture> v2_hist[2] = {};
    uint32_t mfx_slot = 0;
    uint32_t v2_hist_idx = 0;
    uint32_t v2_frame_idx = 0;
    bool v2_has_hist = false;
    bool v2_has_ctx = false;
    float v2_last_pre_exposure = 1.0f;
    id<MTLTexture> v2_lr_clean = nil;
    MTLPixelFormat v2_lr_fmt = MTLPixelFormatInvalid;
    NSUInteger v2_lr_w = 0, v2_lr_h = 0;
  };
  std::vector<Scratch> scratch;
  std::unordered_map<Queue *, id<MTL4ArgumentTable>> q_args;
};

static bool dxm_v2_fmt_supports_write(MTLPixelFormat fmt) {
  switch (fmt) {
    case MTLPixelFormatRGBA16Float:
    case MTLPixelFormatRG11B10Float:
    case MTLPixelFormatRGBA8Unorm:
    case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatRGB10A2Unorm:
    case MTLPixelFormatRGBA32Float:
      return true;
    default:
      return false;
  }
}

[[maybe_unused]] static bool dxm_v2_ensure_lr_clean(Device *d, DxmCnnState::Scratch *sc, MTLPixelFormat fmt, NSUInteger w, NSUInteger h) {
  if (!d || !sc || !w || !h || !dxm_v2_fmt_supports_write(fmt)) return false;
  if (sc->v2_lr_clean && sc->v2_lr_fmt == fmt && sc->v2_lr_w == w && sc->v2_lr_h == h) return true;
  if (sc->v2_lr_clean) {
    device_bury(d, sc->v2_lr_clean);
    sc->v2_lr_clean = nil;
  }
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
  td.storageMode = MTLStorageModePrivate;
  td.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  id<MTLTexture> t = [d->mtl newTextureWithDescriptor:td];
  if (!t) {
    sc->v2_lr_fmt = MTLPixelFormatInvalid;
    sc->v2_lr_w = 0;
    sc->v2_lr_h = 0;
    return false;
  }
  d->add(t);
  d->commit_residency();
  sc->v2_lr_clean = t;
  sc->v2_lr_fmt = fmt;
  sc->v2_lr_w = w;
  sc->v2_lr_h = h;
  return true;
}

DxmCnnState *dxm_cnn_for(Device *d, Queue *q, MTLPixelFormat fmt, NSUInteger w, NSUInteger h,
                         DxmCnnState::Scratch **scratch_out, id<MTL4ArgumentTable> *args_out) {
  static std::mutex &lock = *new std::mutex;
  static auto &by_dev = *new std::unordered_map<Device *, DxmCnnState *>;
  std::lock_guard<std::mutex> g(lock);
  DxmCnnState *st = by_dev[d];
  bool need_residency = false;
  if (!st) {
    st = new DxmCnnState{};
    NSError *err = nil;
    MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
    ld.source = kDxmFastCnnSource;
    id<MTLLibrary> lib = [d->compiler newLibraryWithDescriptor:ld error:&err];
    if (!lib) {
      BERR("DXM-SR library compile failed: %s", err.localizedDescription.UTF8String);
      by_dev[d] = st;
      return nullptr;
    }
    auto make_pso = [&](NSString *fn_name) -> id<MTLComputePipelineState> {
      MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
      fd.library = lib;
      fd.name = fn_name;
      MTL4ComputePipelineDescriptor *cpd = [MTL4ComputePipelineDescriptor new];
      cpd.computeFunctionDescriptor = fd;
      cpd.requiredThreadsPerThreadgroup = MTLSizeMake(16, 16, 1);
      cpd.threadGroupSizeIsMultipleOfThreadExecutionWidth = YES;
      return [d->compiler newComputePipelineStateWithDescriptor:cpd compilerTaskOptions:nil error:&err];
    };
    st->pso_v4 = make_pso(@"dxm_clean_sr_v4");
    st->pso_v5 = make_pso(@"dxm_clean_sr_v5");
    st->pso_v4_spatial = make_pso(@"dxm_clean_sr_v4_spatial");
    st->pso_v5_spatial = make_pso(@"dxm_clean_sr_v5_spatial");
    st->pso_ms2l = make_pso(@"dxm_sr_next_ms2l_c8");
    st->pso_ms2l_spatial = make_pso(@"dxm_sr_next_ms2l_c8_spatial");
    st->pso_v2_dedith = make_pso(@"dxm_sr_v2_pre_dedither");
    st->pso_v2_ctx = make_pso(@"dxm_sr_v2_context");
    st->pso_v2_tnr = make_pso(@"dxm_sr_v2_tnr");
    st->pso_aa = make_pso(@"dxm_fxaa");
    if (!st->pso_v4) {
      BERR("DXM-SR PSO compile failed: %s", err.localizedDescription.UTF8String);
      by_dev[d] = st;
      return nullptr;
    }
    auto make_wbuf = [&](const void *bytes, size_t len) -> id<MTLBuffer> {
      id<MTLBuffer> b = [d->mtl newBufferWithBytes:bytes
                                            length:len
                                           options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
      if (b) { d->add(b); need_residency = true; }
      return b;
    };
    st->weights_v5     = make_wbuf(kDxmV5WeightsBits, sizeof(kDxmV5WeightsBits));
    st->weights_ms2l   = make_wbuf(kDxmSrMs2lC8WeightsBits, sizeof(kDxmSrMs2lC8WeightsBits));
    st->weights_v2_ctx = make_wbuf(kDxmSrV2CtxWeightsBits, sizeof(kDxmSrV2CtxWeightsBits));
    st->weights_v2_tnr = make_wbuf(kDxmSrV2TnrWeightsBits, sizeof(kDxmSrV2TnrWeightsBits));
    by_dev[d] = st;
    BLOG("DXM-SR pipelines ready (v5 %s, MS2L-C8 %s, V4.2-TNR %s)",
         st->pso_v5 ? "ok" : "FAILED",
         st->pso_ms2l ? "ok" : "FAILED",
         (st->pso_v2_ctx && st->pso_v2_tnr) ? "ok" : "FAILED");
  }
  if (!st->pso_v4) return nullptr;

  id<MTL4ArgumentTable> qa = st->q_args[q];
  if (!qa) {
    MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
    atd.maxTextureBindCount = 12;
    atd.maxBufferBindCount = 2;
    NSError *err = nil;
    qa = [d->mtl newArgumentTableWithDescriptor:atd error:&err];
    if (!qa) return nullptr;
    st->q_args[q] = qa;
  }

  if (!scratch_out) {
    if (need_residency) d->commit_residency();
    *args_out = qa;
    return st;
  }

  for (auto &s : st->scratch) {
    if (s.fmt == fmt && s.w == w && s.h == h) {
      if (need_residency) d->commit_residency();
      *scratch_out = &s;
      *args_out = qa;
      return st;
    }
  }
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
  td.storageMode = MTLStorageModePrivate;
  td.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
  id<MTLTexture> t_mfx0 = [d->mtl newTextureWithDescriptor:td];
  id<MTLTexture> t_mfx1 = [d->mtl newTextureWithDescriptor:td];
  id<MTLTexture> t_mfx2 = [d->mtl newTextureWithDescriptor:td];
  id<MTLTexture> t_cnn  = [d->mtl newTextureWithDescriptor:td];

  MTLTextureDescriptor *htd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG11B10Float
                                                                                 width:w
                                                                                height:h
                                                                             mipmapped:NO];
  htd.storageMode = MTLStorageModePrivate;
  htd.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  htd.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  id<MTLTexture> t_h0  = [d->mtl newTextureWithDescriptor:htd];
  id<MTLTexture> t_h1  = [d->mtl newTextureWithDescriptor:htd];

  MTLTextureDescriptor *ctd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                 width:(w + 3) / 4
                                                                                height:(h + 3) / 4
                                                                             mipmapped:NO];
  ctd.storageMode = MTLStorageModePrivate;
  ctd.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  ctd.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  id<MTLTexture> t_ctx = [d->mtl newTextureWithDescriptor:ctd];

  if (!t_mfx0 || !t_mfx1 || !t_mfx2 || !t_cnn || !t_h0 || !t_h1 || !t_ctx) return nullptr;
  d->add(t_mfx0);
  d->add(t_mfx1);
  d->add(t_mfx2);
  d->add(t_cnn);
  d->add(t_h0);
  d->add(t_h1);
  d->add(t_ctx);
  d->commit_residency();
  if (st->scratch.size() >= 2) {
    auto &old = st->scratch.front();
    for (int i = 0; i < 3; i++) device_bury(d, old.mfx_out[i]);
    device_bury(d, old.cnn_out);
    device_bury(d, old.v2_ctx);
    for (int i = 0; i < 2; i++) device_bury(d, old.v2_hist[i]);
    if (old.v2_lr_clean)   device_bury(d, old.v2_lr_clean);
    st->scratch.erase(st->scratch.begin());
  }
  DxmCnnState::Scratch ns{};
  ns.fmt = fmt;
  ns.w = w;
  ns.h = h;
  ns.mfx_out[0] = t_mfx0;
  ns.mfx_out[1] = t_mfx1;
  ns.mfx_out[2] = t_mfx2;
  ns.cnn_out = t_cnn;
  ns.v2_ctx = t_ctx;
  ns.v2_hist[0] = t_h0;
  ns.v2_hist[1] = t_h1;
  st->scratch.push_back(std::move(ns));
  *scratch_out = &st->scratch.back();
  *args_out = qa;
  return st;
}

}
