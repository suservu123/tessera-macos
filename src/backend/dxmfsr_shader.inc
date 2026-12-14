static const char *const kDxmFsrSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct FsrParams {
  uint rw, rh, W, H;
  float jx, jy, mvx, mvy;
  float pre_exp;
  uint flags;
  float max_n, gamma, depth_thr, ks, eps, ex;
  uint col_ox, col_oy, dep_ox, dep_oy;
  uint mv_ox, mv_oy, mv_w, mv_h;
  uint out_ox, out_oy, pad0, pad1;
};

constant uint kReset = 1u, kReversed = 2u, kNoHist = 4u;

static inline half3 tm(half3 c) { half m = max(max(c.r, c.g), c.b); return c / (1.0h + m); }
static inline half3 itm(half3 t) { half m = max(max(t.r, t.g), t.b); return t / max(1.0h - m, 2e-3h); }
static inline half3 to_ycocg(half3 c) {
  return half3(0.25h * c.r + 0.5h * c.g + 0.25h * c.b, 0.5h * c.r - 0.5h * c.b, -0.25h * c.r + 0.5h * c.g - 0.25h * c.b);
}
static inline half3 from_ycocg(half3 y) { return half3(y.x + y.y - y.z, y.x + y.z, y.x - y.y - y.z); }
static inline float lanczos2(float d) {
  float x2 = d * d;
  if (x2 >= 4.0f) return 0.0f;
  float a = 0.4f * x2 - 1.0f, b = 0.25f * x2 - 1.0f;
  return (1.5625f * a * a - 0.5625f) * b * b;
}

static inline void prep_body(float depth_best, int2 bp, constant FsrParams &P, texture2d<float, access::read> motion,
                             texture2d<float, access::write> dil, uint2 gid) {
  int2 mc = int2(bp.x * int(P.mv_w) / int(P.rw), bp.y * int(P.mv_h) / int(P.rh)) + int2(int(P.mv_ox), int(P.mv_oy));
  float2 mv = motion.read(uint2(mc)).xy * float2(P.mvx, P.mvy);
  dil.write(float4(mv, depth_best, 0.0f), gid);
}

kernel void fsr_prep(texture2d<float, access::read> depth [[texture(0)]],
                     texture2d<float, access::read> motion [[texture(1)]],
                     texture2d<float, access::write> dil [[texture(2)]],
                     constant FsrParams &P [[buffer(0)]],
                     uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= P.rw || gid.y >= P.rh) return;
  const bool rev = (P.flags & kReversed) != 0u;
  float best = rev ? -1.0f : 3.0e38f;
  int2 bp = int2(gid);
  for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
    int2 q = clamp(int2(gid) + int2(dx, dy), int2(0), int2(int(P.rw) - 1, int(P.rh) - 1));
    float d = depth.read(uint2(q) + uint2(P.dep_ox, P.dep_oy)).x;
    if (rev ? (d > best) : (d < best)) { best = d; bp = q; }
  }
  prep_body(best, bp, P, motion, dil, gid);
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
  for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
    int2 q = clamp(int2(gid) + int2(dx, dy), int2(0), int2(int(P.rw) - 1, int(P.rh) - 1));
    float d = depth.read(uint2(q) + uint2(P.dep_ox, P.dep_oy));
    if (rev ? (d > best) : (d < best)) { best = d; bp = q; }
  }
  prep_body(best, bp, P, motion, dil, gid);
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

kernel void fsr_accum(texture2d<half, access::read> color [[texture(0)]],
                      texture2d<float, access::read> dil [[texture(1)]],
                      texture2d<float, access::read> dil_prev [[texture(2)]],
                      texture2d<half, access::sample> hist_in [[texture(3)]],
                      texture2d<half, access::write> hist_out [[texture(4)]],
                      texture2d<half, access::write> out [[texture(5)]],
                      constant FsrParams &P [[buffer(0)]],
                      uint2 gid [[thread_position_in_grid]],
                      uint2 tid [[thread_position_in_threadgroup]],
                      uint2 tg [[threadgroup_position_in_grid]]) {
  threadgroup half4 tile[24 * 24];
  const float2 rscale = float2(float(P.rw) / float(P.W), float(P.rh) / float(P.H));
  const float2 u0 = (float2(tg * 16u) + 0.5f) * rscale - 0.5f - float2(P.jx, P.jy);
  const int2 tbase = int2(floor(u0)) - 1;
  const uint flat = tid.y * 16u + tid.x;
  for (uint idx = flat; idx < 576u; idx += 256u) {
    int2 q = clamp(tbase + int2(int(idx % 24u), int(idx / 24u)), int2(0), int2(int(P.rw) - 1, int(P.rh) - 1));
    half3 c = clamp(color.read(uint2(q) + uint2(P.col_ox, P.col_oy)).rgb * half(P.pre_exp), half3(0.0h), half3(60000.0h));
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
  for (int j = 0; j < 4; j++) for (int i = 0; i < 4; i++) tap[j][i] = tile[(tb.y + j) * 24 + (tb.x + i)].rgb;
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
  const float2 prev_rpos = rpos + d.xy;
  const float2 prev_out = outc + d.xy / rscale;
  bool valid = (P.flags & (kReset | kNoHist)) == 0u;
  valid = valid && prev_out.x >= 0.0f && prev_out.y >= 0.0f && prev_out.x < float(P.W) && prev_out.y < float(P.H);
  if (valid) {
    int2 pp = clamp(int2(floor(prev_rpos)), int2(0), int2(int(P.rw) - 1, int(P.rh) - 1));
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
  out.write(half4(itm(result) / half(P.pre_exp), 1.0h), gid + uint2(P.out_ox, P.out_oy));
}
)MSL";
