static const char *const kDxmFsrSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct FsrParams {
  uint rw, rh, W, H;
  uint prev_rw, prev_rh;
  float jx, jy;
  float djx, djy;
  float mvx, mvy;
  float pre_exp;
  uint flags;
  float max_n, gamma, depth_thr, ks, eps, ex;
  float pixfix, rcas;
  uint col_ox, col_oy, dep_ox, dep_oy;
  uint mv_ox, mv_oy, mv_w, mv_h;
  uint out_ox, out_oy;
};

constant uint kReset       = 1u << 0;
constant uint kReversed    = 1u << 1;
constant uint kJitteredMV  = 1u << 2;
constant uint kOutputResMV = 1u << 3;
constant uint kHasExposure = 1u << 4;

static inline half3 tm(half3 c) { half m = max(max(c.r, c.g), c.b); return c / (1.0h + m); }
static inline half3 itm(half3 t) { half m = max(max(t.r, t.g), t.b); return t / max(1.0h - m, 2e-3h); }
static inline half3 to_ycocg(half3 c) {
  return half3(0.25h * c.r + 0.5h * c.g + 0.25h * c.b,
               0.5h * c.r - 0.5h * c.b,
               -0.25h * c.r + 0.5h * c.g - 0.25h * c.b);
}
static inline half3 from_ycocg(half3 y) { return half3(y.x + y.y - y.z, y.x + y.z, y.x - y.y - y.z); }
static inline float lanczos2(float d) {
  float x2 = d * d;
  if (x2 >= 4.0f) return 0.0f;
  float a = 0.4f * x2 - 1.0f, b = 0.25f * x2 - 1.0f;
  return (1.5625f * a * a - 0.5625f) * b * b;
}

static inline half resolve_exposure(constant FsrParams &P, texture2d<half, access::read> expo) {
  half eff_exp = half(P.pre_exp);
  if ((P.flags & kHasExposure) != 0u) {
    half e = expo.read(uint2(0, 0)).x;
    if (isfinite(e) && e > 1e-4h) eff_exp = min(e, 65000.0h);
  }
  return eff_exp;
}

static inline float2 read_mv_for_render_px(texture2d<float, access::read> motion,
                                           constant FsrParams &P, int2 rp) {
  float2 u = (float2(rp) + 0.5f) * (float2(float(P.mv_w), float(P.mv_h)) / float2(float(P.rw), float(P.rh)));
  int2 mp = clamp(int2(floor(u)), int2(0), int2(int(P.mv_w) - 1, int(P.mv_h) - 1));
  float2 mv = motion.read(uint2(mp) + uint2(P.mv_ox, P.mv_oy)).xy * float2(P.mvx, P.mvy);
  if ((P.flags & kJitteredMV) != 0u) {
    mv -= float2(P.djx, P.djy);
  }
  return mv;
}

static inline half4 sample_history(texture2d<half, access::sample> h, float2 p) {
  constexpr sampler lin(coord::normalized, address::clamp_to_edge, filter::linear);
  const float2 tsz = float2(float(h.get_width()), float(h.get_height()));
  float2 c = floor(p - 0.5f) + 0.5f;
  float2 f = p - c, f2 = f * f, f3 = f2 * f;
  float2 w0 = -0.5f * f3 + f2 - 0.5f * f;
  float2 w1 = 1.5f * f3 - 2.5f * f2 + 1.0f;
  float2 w2 = -1.5f * f3 + 2.0f * f2 + 0.5f * f;
  float2 w3 = 0.5f * f3 - 0.5f * f2;
  float2 w12 = w1 + w2;
  float2 t12 = (c + w2 / w12) / tsz, t0 = (c - 1.0f) / tsz, t3 = (c + 2.0f) / tsz;
  half4 r = h.sample(lin, float2(t12.x, t0.y)) * half(w12.x * w0.y)
          + h.sample(lin, float2(t0.x, t12.y)) * half(w0.x * w12.y)
          + h.sample(lin, float2(t12.x, t12.y)) * half(w12.x * w12.y)
          + h.sample(lin, float2(t3.x, t12.y)) * half(w3.x * w12.y)
          + h.sample(lin, float2(t12.x, t3.y)) * half(w12.x * w3.y);
  float sum = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
  half4 b = h.sample(lin, float2(t12.x, t12.y));
  return half4(r.rgb / half(max(sum, 1e-3f)), b.a);
}

static inline half3 apply_rcas_5tap(half3 c, half3 n, half3 s, half3 e, half3 w, float sharpness) {
  half l_c = c.g;
  half l_n = n.g, l_s = s.g, l_e = e.g, l_w = w.g;
  half mn4 = min(min(l_n, l_s), min(l_e, l_w));
  half mx4 = max(max(l_n, l_s), max(l_e, l_w));
  half hit_min = min(mn4, l_c) / max(4.0h * mx4, 1e-4h);
  half hit_max = (1.0h - max(mx4, l_c)) / max(4.0h * mn4 - 4.0h, -1e-4h);
  half lobe = max(-hit_min, hit_max);
  half w_lobe = clamp(lobe, -0.1875h, 0.0h) * half(sharpness);
  half3 sum = (n + s + e + w) * w_lobe + c;
  return clamp(sum / (1.0h + 4.0h * w_lobe), half3(0.0h), half3(0.999h));
}

// -----------------------------------------------------------------------------
// 1-Pass Fused 16x16 (11.00 KB on-chip threadgroup memory):
//   tile_col[24*24] (4,608 B) + tile_dep[24*24] (2,304 B) + tile_mv[24*24] (2,304 B)
//   + tile_out[16*16] (2,048 B) = 11,264 B
// Fuses closest-3x3 depth/MV dilation + full-res thin-edge pixfix + Lanczos2
// temporal accumulation + optional 5-tap AMD RCAS in a single Metal 4 dispatch.
// -----------------------------------------------------------------------------
static inline void fsr_fused_core(threadgroup const half4 *tile_col,
                                  threadgroup const float *tile_dep,
                                  threadgroup const half2 *tile_mv,
                                  threadgroup half4       *tile_out,
                                  int2 tbase,
                                  float2 rscale,
                                  half eff_exp,
                                  texture2d<half, access::sample> hist_in,
                                  texture2d<half, access::write>  hist_out,
                                  texture2d<half, access::write>  out,
                                  texture2d<half, access::read>   depth_hist_in,
                                  texture2d<half, access::write>  depth_hist_out,
                                  constant FsrParams &P,
                                  uint2 gid,
                                  uint2 tid,
                                  uint2 tg) {
  const bool in_bounds = (gid.x < P.W && gid.y < P.H);
  half3 result = half3(0.0h);

  if (in_bounds) {
    const float2 outc = float2(gid) + 0.5f;
    const float2 rpos = outc * rscale;
    const float2 u = rpos - 0.5f - float2(P.jx, P.jy);
    const int2 base = int2(floor(u));
    const float2 fr = u - float2(base);
    const int2 tb = base - 1 - tbase;

    const int2 rp = clamp(int2(floor(rpos)), int2(0), int2(int(P.rw) - 1, int(P.rh) - 1));
    const int2 lp = clamp(rp - tbase, int2(1), int2(22));
    const bool rev = (P.flags & kReversed) != 0u;
    float best_d = rev ? -1.0f : 3.0e38f;
    float worst_d = rev ? 3.0e38f : -1.0f;
    int best_idx = lp.y * 24 + lp.x;
    for (int dy = -1; dy <= 1; dy++) {
      int row = (lp.y + dy) * 24;
      for (int dx = -1; dx <= 1; dx++) {
        int idx = row + (lp.x + dx);
        float dval = tile_dep[idx];
        if (rev ? (dval > best_d) : (dval < best_d)) { best_d = dval; best_idx = idx; }
        if (rev ? (dval < worst_d) : (dval > worst_d)) { worst_d = dval; }
      }
    }
    const float2 d_mv = float2(tile_mv[best_idx]);
    const half dep_edge = half(clamp((fabs(best_d - worst_d) / max(max(fabs(best_d), fabs(worst_d)), 1e-5f)) * 4.0f, 0.0f, 1.0f));

    float pf = 0.0f;
    if (P.pixfix > 0.001f) {
      auto tluma = [&](int ix, int iy) -> half {
        half3 c = tile_col[iy * 24 + ix].rgb;
        return 0.25h * c.r + 0.5h * c.g + 0.25h * c.b;
      };
      half lc = tluma(lp.x, lp.y);
      half lh = abs(2.0h * lc - tluma(lp.x - 1, lp.y) - tluma(lp.x + 1, lp.y));
      half lv = abs(2.0h * lc - tluma(lp.x, lp.y - 1) - tluma(lp.x, lp.y + 1));
      half thin_edge = max(clamp(max(lh, lv) * 2.5h, 0.0h, 1.0h), dep_edge * 0.5h);
      pf = clamp(float(thin_edge) * P.pixfix, 0.0f, 1.0f);
    }
    const float ks_eff = P.ks * (1.0f + 0.35f * pf);

    half3 tap[4][4];
    float wx[4], wy[4];
    for (int i = 0; i < 4; i++) {
      wx[i] = lanczos2((float(i - 1) - fr.x) * ks_eff);
      wy[i] = lanczos2((float(i - 1) - fr.y) * ks_eff);
    }
    for (int j = 0; j < 4; j++) {
      int ty = clamp(tb.y + j, 0, 23);
      for (int i = 0; i < 4; i++) {
        int tx = clamp(tb.x + i, 0, 23);
        tap[j][i] = tile_col[ty * 24 + tx].rgb;
      }
    }

    float wsum = 0.0f, wwide = 0.0f;
    float3 acc = float3(0.0f), accw = float3(0.0f);
    for (int j = 0; j < 4; j++) {
      for (int i = 0; i < 4; i++) {
        float w = wx[i] * wy[j]; wsum += w; acc += w * float3(tap[j][i]);
        float ww = lanczos2(float(i - 1) - fr.x) * lanczos2(float(j - 1) - fr.y); wwide += ww; accw += ww * float3(tap[j][i]);
      }
    }
    wsum = max(wsum, 0.0f);
    const float eps = P.eps;
    float3 cn = acc / max(wsum, 1e-4f), cw = accw / max(wwide, 1e-4f);
    half3 cur = half3((wsum * cn + eps * cw) / max(wsum + eps, 1e-4f));
    wsum += eps;

    const int ox = (fr.x >= 0.5f) ? 1 : 0, oy = (fr.y >= 0.5f) ? 1 : 0;
    half3 mn = half3(1e4h), mx = half3(-1e4h);
    half3 m1 = half3(0.0h), m2 = half3(0.0h);
    half3 ymn = half3(1e4h), ymx = half3(-1e4h);
    for (int j = 0; j < 3; j++) {
      for (int i = 0; i < 3; i++) {
        half3 c = tap[j + oy][i + ox];
        mn = min(mn, c); mx = max(mx, c);
        half3 y = to_ycocg(c);
        m1 += y; m2 += y * y; ymn = min(ymn, y); ymx = max(ymx, y);
      }
    }
    m1 *= (1.0h / 9.0h);
    half3 sigma = sqrt(max(m2 * (1.0h / 9.0h) - m1 * m1, half3(1e-6h)));
    cur = clamp(cur, mn, mx);

    const float2 prev_out = outc + d_mv / rscale;
    bool valid = (P.flags & kReset) == 0u;
    valid = valid && prev_out.x >= 0.0f && prev_out.y >= 0.0f && prev_out.x < float(P.W) && prev_out.y < float(P.H);
    if (valid) {
      int2 po = clamp(int2(floor(prev_out)), int2(0), int2(int(P.W) - 1, int(P.H) - 1));
      float dp = float(depth_hist_in.read(uint2(po)).x);
      float rel = fabs(best_d - dp) / max(max(fabs(best_d), fabs(dp)), 1e-6f);
      valid = rel < P.depth_thr;
    }

    result = cur;
    half n_new = half(clamp(wsum, 0.02f, 1.5f));
    if (valid) {
      half4 hs = sample_history(hist_in, prev_out);
      half3 hy = to_ycocg(hs.rgb);
      half n_prev = hs.a;
      half g = mix(half(P.gamma), max(1.15h, half(P.gamma) * 0.65h), half(pf));
      const half3 ex = half(P.ex) * (ymx - ymn);
      half3 lo = max(ymn - ex, m1 - g * sigma), hi = min(ymx + ex, m1 + g * sigma);
      half3 hc = clamp(hy, lo, hi);
      half dist = abs(hy.x - hc.x) / (hi.x - lo.x + 0.03h);
      half2 chroma_d = abs(hy.yz - hc.yz) / (hi.yz - lo.yz + 0.03h);
      dist = max(dist, max(chroma_d.x, chroma_d.y));
      half n_eff = n_prev * (1.0h - clamp(dist * 2.0h, 0.0h, 1.0h));
      half w_c = half(clamp(wsum, 0.02f, 1.5f)) * (1.0h + 0.25h * half(pf));
      half a = w_c / (n_eff + w_c);
      n_new = min(n_eff + w_c, half(P.max_n));
      result = mix(from_ycocg(hc), cur, a);
    }

    hist_out.write(half4(result, n_new), gid);
    depth_hist_out.write(half4(half(clamp(best_d, -65000.0f, 65000.0f)), 0.0h, 0.0h, 0.0h), gid);
  }

  half3 final_tm = result;
  if (P.rcas > 0.001f) {
    tile_out[tid.y * 16u + tid.x] = half4(result, 1.0h);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (!in_bounds) return;
    const int max_tx = min(15, int(P.W) - 1 - int(tg.x * 16u));
    const int max_ty = min(15, int(P.H) - 1 - int(tg.y * 16u));
    const int tx = int(tid.x), ty = int(tid.y);
    half3 n = tile_out[clamp(ty - 1, 0, max_ty) * 16 + tx].rgb;
    half3 s = tile_out[clamp(ty + 1, 0, max_ty) * 16 + tx].rgb;
    half3 w = tile_out[ty * 16 + clamp(tx - 1, 0, max_tx)].rgb;
    half3 e = tile_out[ty * 16 + clamp(tx + 1, 0, max_tx)].rgb;
    final_tm = apply_rcas_5tap(result, n, s, e, w, P.rcas);
  } else {
    if (!in_bounds) return;
  }
  out.write(half4(itm(final_tm) / eff_exp, 1.0h), gid + uint2(P.out_ox, P.out_oy));
}

kernel void fsr_fused_16x16(texture2d<half, access::read>   color          [[texture(0)]],
                            texture2d<float, access::read>  depth          [[texture(1)]],
                            texture2d<float, access::read>  motion         [[texture(2)]],
                            texture2d<half, access::sample> hist_in        [[texture(3)]],
                            texture2d<half, access::write>  hist_out       [[texture(4)]],
                            texture2d<half, access::write>  out            [[texture(5)]],
                            texture2d<half, access::read>   depth_hist_in  [[texture(6)]],
                            texture2d<half, access::write>  depth_hist_out [[texture(7)]],
                            texture2d<half, access::read>   expo           [[texture(8)]],
                            constant FsrParams &P                          [[buffer(0)]],
                            uint2 gid [[thread_position_in_grid]],
                            uint2 tid [[thread_position_in_threadgroup]],
                            uint2 tg  [[threadgroup_position_in_grid]]) {
  threadgroup half4 tile_col[24 * 24];
  threadgroup float tile_dep[24 * 24];
  threadgroup half2 tile_mv [24 * 24];
  threadgroup half4 tile_out[16 * 16];

  const float2 rscale = float2(float(P.rw) / float(P.W), float(P.rh) / float(P.H));
  const float2 u0 = (float2(tg * 16u) + 0.5f) * rscale - 0.5f - float2(P.jx, P.jy);
  const int2 tbase = int2(floor(u0)) - 1;
  const half eff_exp = resolve_exposure(P, expo);
  const uint flat = tid.y * 16u + tid.x;
  const int2 rmax = int2(int(P.rw) - 1, int(P.rh) - 1);

  for (uint idx = flat; idx < 576u; idx += 256u) {
    int2 q = clamp(tbase + int2(int(idx % 24u), int(idx / 24u)), int2(0), rmax);
    half3 c = clamp(color.read(uint2(q) + uint2(P.col_ox, P.col_oy)).rgb * eff_exp, half3(0.0h), half3(60000.0h));
    tile_col[idx] = half4(tm(c), 1.0h);
    tile_dep[idx] = depth.read(uint2(q) + uint2(P.dep_ox, P.dep_oy)).x;
    tile_mv[idx] = half2(read_mv_for_render_px(motion, P, q));
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  fsr_fused_core(tile_col, tile_dep, tile_mv, tile_out, tbase, rscale, eff_exp,
                 hist_in, hist_out, out, depth_hist_in, depth_hist_out, P, gid, tid, tg);
}

kernel void fsr_fused_16x16_depth(texture2d<half, access::read>   color          [[texture(0)]],
                                  depth2d<float, access::read>    depth          [[texture(1)]],
                                  texture2d<float, access::read>  motion         [[texture(2)]],
                                  texture2d<half, access::sample> hist_in        [[texture(3)]],
                                  texture2d<half, access::write>  hist_out       [[texture(4)]],
                                  texture2d<half, access::write>  out            [[texture(5)]],
                                  texture2d<half, access::read>   depth_hist_in  [[texture(6)]],
                                  texture2d<half, access::write>  depth_hist_out [[texture(7)]],
                                  texture2d<half, access::read>   expo           [[texture(8)]],
                                  constant FsrParams &P                          [[buffer(0)]],
                                  uint2 gid [[thread_position_in_grid]],
                                  uint2 tid [[thread_position_in_threadgroup]],
                                  uint2 tg  [[threadgroup_position_in_grid]]) {
  threadgroup half4 tile_col[24 * 24];
  threadgroup float tile_dep[24 * 24];
  threadgroup half2 tile_mv [24 * 24];
  threadgroup half4 tile_out[16 * 16];

  const float2 rscale = float2(float(P.rw) / float(P.W), float(P.rh) / float(P.H));
  const float2 u0 = (float2(tg * 16u) + 0.5f) * rscale - 0.5f - float2(P.jx, P.jy);
  const int2 tbase = int2(floor(u0)) - 1;
  const half eff_exp = resolve_exposure(P, expo);
  const uint flat = tid.y * 16u + tid.x;
  const int2 rmax = int2(int(P.rw) - 1, int(P.rh) - 1);

  for (uint idx = flat; idx < 576u; idx += 256u) {
    int2 q = clamp(tbase + int2(int(idx % 24u), int(idx / 24u)), int2(0), rmax);
    half3 c = clamp(color.read(uint2(q) + uint2(P.col_ox, P.col_oy)).rgb * eff_exp, half3(0.0h), half3(60000.0h));
    tile_col[idx] = half4(tm(c), 1.0h);
    tile_dep[idx] = depth.read(uint2(q) + uint2(P.dep_ox, P.dep_oy));
    tile_mv[idx] = half2(read_mv_for_render_px(motion, P, q));
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  fsr_fused_core(tile_col, tile_dep, tile_mv, tile_out, tbase, rscale, eff_exp,
                 hist_in, hist_out, out, depth_hist_in, depth_hist_out, P, gid, tid, tg);
}

// -----------------------------------------------------------------------------
// 2-Pass Fallback (opt-out via D3D12MTL_DXMFSR_FUSED=0)
// -----------------------------------------------------------------------------
kernel void fsr_prep(texture2d<float, access::read> depth [[texture(0)]],
                     texture2d<float, access::read> motion [[texture(1)]],
                     texture2d<float, access::write> dil [[texture(2)]],
                     constant FsrParams &P [[buffer(0)]],
                     uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= P.rw || gid.y >= P.rh) return;
  const bool rev = (P.flags & kReversed) != 0u;
  float best = rev ? -1.0f : 3.0e38f;
  int2 bp = int2(gid);
  const int2 rmax = int2(int(P.rw) - 1, int(P.rh) - 1);
  for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
    int2 q = clamp(int2(gid) + int2(dx, dy), int2(0), rmax);
    float d = depth.read(uint2(q) + uint2(P.dep_ox, P.dep_oy)).x;
    if (rev ? (d > best) : (d < best)) { best = d; bp = q; }
  }
  float2 mv = read_mv_for_render_px(motion, P, bp);
  dil.write(float4(mv, best, 0.0f), gid);
}

kernel void fsr_prep_depth(depth2d<float, access::read> depth [[texture(0)]],
                           texture2d<float, access::read> motion [[texture(1)]],
                           texture2d<float, access::write> dil [[texture(2)]],
                           constant FsrParams &P [[buffer(0)]],
                           uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= P.rw || gid.y >= P.rh) return;
  const bool rev = (P.flags & kReversed) != 0u;
  float best = rev ? -1.0f : 3.0e38f;
  int2 bp = int2(gid);
  const int2 rmax = int2(int(P.rw) - 1, int(P.rh) - 1);
  for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
    int2 q = clamp(int2(gid) + int2(dx, dy), int2(0), rmax);
    float d = depth.read(uint2(q) + uint2(P.dep_ox, P.dep_oy));
    if (rev ? (d > best) : (d < best)) { best = d; bp = q; }
  }
  float2 mv = read_mv_for_render_px(motion, P, bp);
  dil.write(float4(mv, best, 0.0f), gid);
}

kernel void fsr_accum(texture2d<half, access::read> color [[texture(0)]],
                      texture2d<float, access::read> dil [[texture(1)]],
                      texture2d<float, access::read> dil_prev [[texture(2)]],
                      texture2d<half, access::sample> hist_in [[texture(3)]],
                      texture2d<half, access::write> hist_out [[texture(4)]],
                      texture2d<half, access::write> out [[texture(5)]],
                      texture2d<half, access::read> expo [[texture(6)]],
                      constant FsrParams &P [[buffer(0)]],
                      uint2 gid [[thread_position_in_grid]],
                      uint2 tid [[thread_position_in_threadgroup]],
                      uint2 tg [[threadgroup_position_in_grid]]) {
  threadgroup half4 tile[24 * 24];
  const float2 rscale = float2(float(P.rw) / float(P.W), float(P.rh) / float(P.H));
  const float2 u0 = (float2(tg * 16u) + 0.5f) * rscale - 0.5f - float2(P.jx, P.jy);
  const int2 tbase = int2(floor(u0)) - 1;
  const half eff_exp = resolve_exposure(P, expo);
  const uint flat = tid.y * 16u + tid.x;
  const int2 rmax = int2(int(P.rw) - 1, int(P.rh) - 1);
  for (uint idx = flat; idx < 576u; idx += 256u) {
    int2 q = clamp(tbase + int2(int(idx % 24u), int(idx / 24u)), int2(0), rmax);
    half3 c = clamp(color.read(uint2(q) + uint2(P.col_ox, P.col_oy)).rgb * eff_exp, half3(0.0h), half3(60000.0h));
    tile[idx] = half4(tm(c), 1.0h);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (gid.x >= P.W || gid.y >= P.H) return;

  const float2 outc = float2(gid) + 0.5f;
  const float2 rpos = outc * rscale;
  const float2 u = rpos - 0.5f - float2(P.jx, P.jy);
  const int2 base = int2(floor(u));
  const float2 fr = u - float2(base);
  const int2 tb = base - 1 - tbase;

  half3 tap[4][4];
  float wx[4], wy[4];
  for (int i = 0; i < 4; i++) { wx[i] = lanczos2((float(i - 1) - fr.x) * P.ks); wy[i] = lanczos2((float(i - 1) - fr.y) * P.ks); }
  for (int j = 0; j < 4; j++) {
    int ty = clamp(tb.y + j, 0, 23);
    for (int i = 0; i < 4; i++) {
      int tx = clamp(tb.x + i, 0, 23);
      tap[j][i] = tile[ty * 24 + tx].rgb;
    }
  }
  float wsum = 0.0f, wwide = 0.0f;
  float3 acc = float3(0.0f), accw = float3(0.0f);
  for (int j = 0; j < 4; j++) for (int i = 0; i < 4; i++) {
    float w = wx[i] * wy[j]; wsum += w; acc += w * float3(tap[j][i]);
    float ww = lanczos2(float(i - 1) - fr.x) * lanczos2(float(j - 1) - fr.y); wwide += ww; accw += ww * float3(tap[j][i]);
  }
  wsum = max(wsum, 0.0f);
  const float eps = P.eps;
  float3 cn = acc / max(wsum, 1e-4f), cw = accw / max(wwide, 1e-4f);
  half3 cur = half3((wsum * cn + eps * cw) / max(wsum + eps, 1e-4f));
  wsum += eps;

  const int ox = (fr.x >= 0.5f) ? 1 : 0, oy = (fr.y >= 0.5f) ? 1 : 0;
  half3 mn = half3(1e4h), mx = half3(-1e4h);
  half3 m1 = half3(0.0h), m2 = half3(0.0h);
  half3 ymn = half3(1e4h), ymx = half3(-1e4h);
  for (int j = 0; j < 3; j++) for (int i = 0; i < 3; i++) {
    half3 c = tap[j + oy][i + ox];
    mn = min(mn, c); mx = max(mx, c);
    half3 y = to_ycocg(c);
    m1 += y; m2 += y * y; ymn = min(ymn, y); ymx = max(ymx, y);
  }
  m1 *= (1.0h / 9.0h);
  half3 sigma = sqrt(max(m2 * (1.0h / 9.0h) - m1 * m1, half3(1e-6h)));
  cur = clamp(cur, mn, mx);

  const int2 rp = clamp(int2(floor(rpos)), int2(0), int2(int(P.rw) - 1, int(P.rh) - 1));
  const float4 d = dil.read(uint2(rp));
  const float2 prev_out = outc + d.xy / rscale;
  bool valid = (P.flags & kReset) == 0u;
  valid = valid && prev_out.x >= 0.0f && prev_out.y >= 0.0f && prev_out.x < float(P.W) && prev_out.y < float(P.H);
  if (valid && P.prev_rw > 0u && P.prev_rh > 0u) {
    float2 prev_rscale = float2(float(P.prev_rw) / float(P.W), float(P.prev_rh) / float(P.H));
    int2 pp = clamp(int2(floor(prev_out * prev_rscale)), int2(0), int2(int(P.prev_rw) - 1, int(P.prev_rh) - 1));
    float dp = dil_prev.read(uint2(pp)).z;
    float rel = fabs(d.z - dp) / max(max(fabs(d.z), fabs(dp)), 1e-6f);
    valid = rel < P.depth_thr;
  }

  half3 result = cur;
  half n_new = half(clamp(wsum, 0.02f, 1.5f));
  if (valid) {
    half4 hs = sample_history(hist_in, prev_out);
    half3 hrgb = hs.rgb;
    half n_prev = hs.a;
    half3 hy = to_ycocg(hrgb);
    half g = half(P.gamma);
    const half3 ex = half(P.ex) * (ymx - ymn);
    half3 lo = max(ymn - ex, m1 - g * sigma), hi = min(ymx + ex, m1 + g * sigma);
    half3 hc = clamp(hy, lo, hi);
    half dist = abs(hy.x - hc.x) / (hi.x - lo.x + 0.03h);
    half2 chroma_d = abs(hy.yz - hc.yz) / (hi.yz - lo.yz + 0.03h);
    dist = max(dist, max(chroma_d.x, chroma_d.y));
    half n_eff = n_prev * (1.0h - clamp(dist * 2.0h, 0.0h, 1.0h));
    half w_c = half(clamp(wsum, 0.02f, 1.5f));
    half a = w_c / (n_eff + w_c);
    n_new = min(n_eff + w_c, half(P.max_n));
    result = mix(from_ycocg(hc), cur, a);
  }
  hist_out.write(half4(result, n_new), gid);
  out.write(half4(itm(result) / eff_exp, 1.0h), gid + uint2(P.out_ox, P.out_oy));
}
)MSL";
