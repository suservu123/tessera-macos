#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include "present_internal.hpp"
#include "anr_runtime.hpp"
#include "dxm_fg_next.hpp"
#include "fg_pacer.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

namespace d3d12mtl::backend {

struct AnrConvert {
  uint32_t width, height, rw, rh, encoding, reversed;
  float white_nits;
  uint32_t ui_mode;
  float ui_noise_floor;
  uint32_t anr_w, anr_h;
  float sharp;
  uint32_t flags;
  float mv_px;
  float clean_nits;
  float phase;
  float mv_out_x;
  float mv_out_y;
  uint32_t menu_slot;
};
static_assert(sizeof(AnrConvert) == 76, "AnrConvert ABI");

struct FgPacerShared {
  std::mutex lock;
  FgPacer worker_pacer;
  std::mutex inflight_mtx;
  std::condition_variable inflight_cv;
  int inflight_jobs = 0;
  double last_t = 0.0;
  double sum[2] = {}, sum2[2] = {}, mx[2] = {};
  int n[2] = {};
  std::vector<double> all_dts;
};

static void attach_fg_presented_handler(id<CAMetalDrawable> drw, std::shared_ptr<FgPacerShared> ps_keep,
                                        bool pace_log_keep, bool real_keep,
                                        double submit_keep, double input_keep,
                                        std::shared_ptr<std::atomic<float>> scan_keep,
                                        std::shared_ptr<std::atomic<float>> tot_keep) {
  if (!drw || !ps_keep) return;
  [drw addPresentedHandler:^(id<MTLDrawable> presented) {
    const double t = presented.presentedTime;
    if (t <= 0.0 || !ps_keep) return;
    if (real_keep) pacing_note_presented_latency(scan_keep, tot_keep, t, submit_keep, input_keep);
    std::lock_guard<std::mutex> pg(ps_keep->lock);
    ps_keep->worker_pacer.note_presented_time(t);
    if (pace_log_keep) {
      if (ps_keep->last_t > 0.0) {
        const double dt = (t - ps_keep->last_t) * 1000.0;
        if (dt > 0.0 && dt < 500.0) {
          const int k = real_keep ? 1 : 0;
          ps_keep->sum[k] += dt;
          ps_keep->sum2[k] += dt * dt;
          ps_keep->mx[k] = std::max(ps_keep->mx[k], dt);
          ps_keep->n[k]++;
          if (ps_keep->all_dts.size() < 4096) ps_keep->all_dts.push_back(dt);
          if (ps_keep->n[0] + ps_keep->n[1] >= 120 && ps_keep->n[0] > 0 && ps_keep->n[1] > 0) {
            const double m0 = ps_keep->sum[0] / ps_keep->n[0];
            const double m1 = ps_keep->sum[1] / ps_keep->n[1];
            double p95 = 0.0, p99 = 0.0;
            if (!ps_keep->all_dts.empty()) {
              std::sort(ps_keep->all_dts.begin(), ps_keep->all_dts.end());
              const size_t sz = ps_keep->all_dts.size();
              p95 = ps_keep->all_dts[std::min(sz - 1, (size_t)(sz * 0.95))];
              p99 = ps_keep->all_dts[std::min(sz - 1, (size_t)(sz * 0.99))];
            }
            BLOG("pacing (%.0f Hz%s, reord=%llu): shown %d | gen mean %.2f sd %.2f max %.2f | real mean %.2f sd %.2f max %.2f | p95 %.2f p99 %.2f ms",
                 ps_keep->worker_pacer.refresh_hz, ps_keep->worker_pacer.is_vrr ? " VRR" : "",
                 (unsigned long long)ps_keep->worker_pacer.reordered_presents,
                 ps_keep->n[0] + ps_keep->n[1],
                 m0, std::sqrt(std::max(0.0, ps_keep->sum2[0] / ps_keep->n[0] - m0 * m0)), ps_keep->mx[0],
                 m1, std::sqrt(std::max(0.0, ps_keep->sum2[1] / ps_keep->n[1] - m1 * m1)), ps_keep->mx[1],
                 p95, p99);
            ps_keep->sum[0] = ps_keep->sum[1] = ps_keep->sum2[0] = ps_keep->sum2[1] = ps_keep->mx[0] = ps_keep->mx[1] = 0.0;
            ps_keep->n[0] = ps_keep->n[1] = 0;
            ps_keep->all_dts.clear();
          }
        }
      }
      ps_keep->last_t = t;
    }
  }];
}

struct AnrState {
  std::unique_ptr<anr::Runtime> rt;
  std::unique_ptr<DxmFgRuntime> dxm_rt;
  bool use_next = false;
  id<MTLComputePipelineState> pso_import = nil, pso_import_dm = nil, pso_import_cd = nil, pso_import_d = nil, pso_export = nil;
  id<MTLComputePipelineState> pso_menu_detect = nil;
  id<MTLTexture> color = nil, depth = nil, motion = nil, generated = nil;
  id<MTLTexture> out[2][3] = {};
  id<MTLTexture> real_copy[2] = {};
  id<MTLBuffer> constants[4] = {};
  id<MTLBuffer> menu_buf = nil;
  id<MTLBuffer> present_hdr[2] = {};
  id<MTL4ArgumentTable> import_args[4] = {}, export_args[4][3] = {}, menu_args[4] = {};
  id<MTL4ArgumentTable> present_args[2][4] = {};
  id<MTL4CommandQueue> pq = nil;
  id<MTLSharedEvent> pq_ev = nil;
  uint64_t pq_val = 0;
  std::atomic<uint64_t> set_free_at[2] = {};
  std::vector<std::pair<id<MTL4CommandAllocator>, uint64_t>> pq_allocs;
  dispatch_queue_t worker = nil;
  std::atomic<int> pending_jobs{0};
  FgPacer game_pacer;
  std::shared_ptr<FgPacerShared> pacer_shared = std::make_shared<FgPacerShared>();
  unsigned next_set = 0;
  uint64_t slot_done[4] = {};
  unsigned next_slot = 0;
  uint64_t menu_done[4] = {};
  uint64_t menu_seq[4] = {};
  uint64_t menu_next_seq = 0;
  uint64_t menu_last_eval_seq = 0;
  unsigned menu_next_slot = 0;
  d3d12mtl::FgMenuHysteresis menu_hyst;
  uint32_t w = 0, h = 0;
  uint32_t aw = 0, ah = 0;
  int color_enc = -1;
  MTLPixelFormat out_fmt = MTLPixelFormatInvalid;
  MTLPixelFormat src_fmt = MTLPixelFormatInvalid;
  MTLPixelFormat int_fmt = MTLPixelFormatInvalid;
  std::atomic<bool> have_history{false};
  bool swap_pending = false;
  bool prev_real_ok = false;
  std::atomic<bool> shutting_down{false};
  double last_wall = 0;
  std::string fail_key;

  void wait_idle() {
    if (worker) dispatch_sync(worker, ^{});
    if (pq_ev && pq_ev.signaledValue < pq_val) {
      bool done = false;
      for (int i = 0; !done && i < 5; i++) {
        done = [pq_ev waitUntilSignaledValue:pq_val timeoutMS:100];
      }
      if (!done) {
        BERR("ANR frame generation: present queue did not finish in 0.5 s");
        if (shutting_down.load(std::memory_order_acquire) && pq_ev.signaledValue < pq_val) {
          pq_ev.signaledValue = pq_val;
        }
      }
    }
  }

  void release_gpu(Device *d) {
    shutting_down.store(true, std::memory_order_release);
    if (pacer_shared) pacer_shared->inflight_cv.notify_all();
    wait_idle();
    shutting_down.store(false, std::memory_order_release);
    for (id<MTLTexture> __strong *t : {&color, &depth, &motion, &generated,
                                       &out[0][0], &out[0][1], &out[0][2],
                                       &out[1][0], &out[1][1], &out[1][2],
                                       &real_copy[0], &real_copy[1]}) {
      if (*t) { d->remove(*t); *t = nil; }
    }
    if (menu_buf) { d->remove(menu_buf); menu_buf = nil; }
    for (int i = 0; i < 4; i++) {
      if (constants[i]) { d->remove(constants[i]); constants[i] = nil; }
      import_args[i] = nil;
      menu_args[i] = nil;
      export_args[i][0] = export_args[i][1] = export_args[i][2] = nil;
      slot_done[i] = 0;
      menu_done[i] = 0;
      menu_seq[i] = 0;
    }
    menu_next_seq = 0;
    menu_last_eval_seq = 0;
    menu_next_slot = 0;
    menu_hyst.reset();
    pso_menu_detect = nil;
    for (int s = 0; s < 2; s++) {
      set_free_at[s] = 0;
      if (present_hdr[s]) { d->remove(present_hdr[s]); present_hdr[s] = nil; }
      for (int k = 0; k < 4; k++) present_args[s][k] = nil;
    }
    pending_jobs.store(0, std::memory_order_release);
    game_pacer.reset();
    if (pacer_shared) {
      {
        std::lock_guard<std::mutex> il(pacer_shared->inflight_mtx);
        pacer_shared->inflight_jobs = 0;
      }
      pacer_shared->inflight_cv.notify_all();
      std::lock_guard<std::mutex> pg(pacer_shared->lock);
      pacer_shared->worker_pacer.reset();
    }
    rt.reset();
    dxm_rt.reset();
    use_next = false;
    have_history = false;
    swap_pending = false;
  }
};

void fg_queue_idle(SwapChain *S) {
  const bool was_shutting_down = S->fg_shutting_down.exchange(true, std::memory_order_acq_rel);
  if (S->anr) {
    S->anr->shutting_down.store(true, std::memory_order_release);
    if (S->anr->pacer_shared) S->anr->pacer_shared->inflight_cv.notify_all();
    S->anr->wait_idle();
    if (!was_shutting_down) S->anr->shutting_down.store(false, std::memory_order_release);
  }
  if (!was_shutting_down) S->fg_shutting_down.store(false, std::memory_order_release);
}

void fg_invalidate_history(SwapChain *S) {
  if (!S) return;
  if (S->anr) {
    S->anr->have_history.store(false, std::memory_order_release);
    S->anr->game_pacer.reset();
    if (S->anr->pacer_shared) {
      std::lock_guard<std::mutex> pg(S->anr->pacer_shared->lock);
      S->anr->pacer_shared->worker_pacer.reset();
    }
  }
}

static void flow_destroy(SwapChain *S);
void fg_destroy(SwapChain *S) {
  flow_destroy(S);
  if (S && S->anr) {
    S->anr->release_gpu(S->device);
    delete S->anr;
    S->anr = nullptr;
  }
}

namespace {
struct FgFrame {
  id<MTLTexture> depth, motion, hudless;
  d3dmtl_cmd_metalfx_fg_prepare p;
  bool estimated = false;
  uint64_t seq = 0;
};
std::mutex &fg_lock = *new std::mutex;
FgFrame fg_latest;
uint64_t fg_taken = 0;

NSString *const kAnrHelpersSource = @R"(
#include <metal_stdlib>
using namespace metal;
struct AnrConvert {
  uint width, height, renderWidth, renderHeight;
  uint encoding, depthReversed;
  float whiteNits;
  uint uiMode;
  float uiNoiseFloor;
  uint anrWidth, anrHeight;
  float sharp;
  uint flags;
  float mvPx;
  float cleanNits;
  float phase;
  float mvOutX;
  float mvOutY;
  uint menuSlot;
};
inline bool scaled(constant AnrConvert &p) { return p.anrWidth != p.width || p.anrHeight != p.height; }
inline float3 sanitize_hdr3(float3 c, float cap = 64000.f) {
  return select(float3(0.f), min(c, float3(cap)), c >= float3(0.f));
}
inline float4 sanitize_hdr4(float4 c, float cap = 64000.f) {
  return float4(sanitize_hdr3(c.rgb, cap), select(0.f, min(c.a, cap), c.a >= 0.f));
}
// Bilinear fetch from a read-only texture at a pixel-centre position `pos` (in that texture's pixels).
inline float4 bilinear(texture2d<float, access::read> t, float2 pos) {
  float2 q = pos - .5f;
  float2 f = fract(q);
  int2 i = int2(floor(q));
  int2 hi = int2(t.get_width() - 1, t.get_height() - 1);
  float4 a = sanitize_hdr4(t.read(uint2(clamp(i, int2(0), hi))));
  float4 b = sanitize_hdr4(t.read(uint2(clamp(i + int2(1, 0), int2(0), hi))));
  float4 c = sanitize_hdr4(t.read(uint2(clamp(i + int2(0, 1), int2(0), hi))));
  float4 d = sanitize_hdr4(t.read(uint2(clamp(i + int2(1, 1), int2(0), hi))));
  return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}
inline float3 pq_encode(float3 linear, float nits) {
  float3 y = max(linear, 0.f) * (nits / 10000.f);
  float3 p = pow(clamp(y, 0.f, 1.f), float3(2610.f / 16384.f));
  return pow((3424.f / 4096.f + (2413.f / 128.f) * p) / (1.f + (2392.f / 128.f) * p), float3(2523.f / 32.f));
}
inline float3 pq_decode(float3 code, float nits) {
  float3 p = pow(clamp(code, 0.f, 1.f), float3(32.f / 2523.f));
  return pow(max(p - 3424.f / 4096.f, 0.f) / max(2413.f / 128.f - (2392.f / 128.f) * p, 1.e-7f), float3(16384.f / 2610.f)) * (10000.f / nits);
}
inline float3 srgb_decode(float3 v) { return select(pow((max(v, 0.f) + .055f) / 1.055f, float3(2.4f)), v / 12.92f, v <= .04045f); }
inline float3 srgb_encode(float3 v) { return select(1.055f * pow(max(v, 0.f), float3(1.f / 2.4f)) - .055f, 12.92f * v, v <= .0031308f); }
inline uint2 depth_motion_coord(uint2 gid, constant AnrConvert &p) {
  if (p.renderWidth == p.anrWidth && p.renderHeight == p.anrHeight) return gid;
  return min(uint2((float2(gid) + .5f) * float2(p.renderWidth, p.renderHeight) / float2(p.anrWidth, p.anrHeight)),
             uint2(p.renderWidth - 1u, p.renderHeight - 1u));
}

// encoding bits:
//   0..1 : 0 = linear scRGB HDR, 1 = SDR sRGB code, 2 = HDR10 PQ code
//   bit 3 (8)  : V.B20 native passthrough
//   bit 4 (16) : cleanColor texture has hardware _sRGB format (.read() returns linear)
//   bit 5 (32) : ui texture has hardware _sRGB format (.read() returns linear)
//   bit 6 (64) : output texture expects linear RGB (because swapchain source was _sRGB)

// Tracking overlay (D3D12MTL_ANR_DEBUG). Depth is compared both ways
// (d and 1 - d, 10 % relative tolerance) so reversed-Z precision near 0 (distant geometry vs sky) and near 1 both hold.
inline bool rel_close(float a, float b, float tol) {
  return abs(a - b) / max(max(abs(a), abs(b)), 1.e-6f) < tol;
}
inline bool same_surface(float a, float b, float tol) { return rel_close(a, b, tol) || rel_close(1.f - a, 1.f - b, tol); }
struct Track { float2 mv; uint flags; }; // flags: 1 silhouette halo, 2 un-vectored motion, 4 motion boundary on one surface
inline Track track(texture2d<float, access::read> depth, texture2d<float, access::read> motion, uint2 c, bool reversed, float px) {
  const int2 ext = int2(depth.get_width(), depth.get_height());
  const float z = depth.read(c).x;
  float2 mv = motion.read(c).xy;
  mv = select(mv, float2(0), !isfinite(mv));
  float zc = z; float2 mc = mv, msum = float2(0);
  int ns = 0, nmove = 0; bool halo = false, bound = false;
  for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
    if (dx == 0 && dy == 0) continue;
    const uint2 n = uint2(clamp(int2(c) + int2(dx, dy), int2(0), ext - 1));
    const float zn = depth.read(n).x;
    float2 mn = motion.read(n).xy;
    mn = select(mn, float2(0), !isfinite(mn));
    if (same_surface(z, zn, 0.1f)) {
      ns++; msum += mn;
      if (length(mn) > 0.5f * px) nmove++;
      if (length(mn - mv) > 2.f * px) bound = true;
    } else if (!same_surface(z, zn, 0.2f)) {
      halo = true;
      const bool nearer = reversed ? zn > zc : zn < zc;
      if (nearer && isfinite(zn) && zn != (reversed ? 0.f : 1.f)) { zc = zn; mc = mn; }
    }
  }
  Track t; t.mv = mv; t.flags = 0;
  if (halo) { t.flags |= 1u; t.mv = mc; }
  if (length(mv) < 0.01f * px && nmove >= 5) { t.flags |= 2u; if (!halo) t.mv = msum / float(ns); }
  if (bound && !halo) t.flags |= 4u;
  return t;
}
kernel void anr_import(texture2d<float, access::read> color       [[texture(0)]],
                       texture2d<float, access::read> depth       [[texture(1)]],
                       texture2d<float, access::read> motion      [[texture(2)]],
                       texture2d<float, access::write> pq         [[texture(3)]],
                       texture2d<float, access::write> depthCopy  [[texture(4)]],
                       texture2d<float, access::write> motionCopy [[texture(5)]],
                       constant AnrConvert &p [[buffer(0)]], uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.anrWidth || gid.y >= p.anrHeight) return;
  const uint enc = p.encoding & 3u;
  const bool nativePass = (p.encoding & 8u) != 0u;
  float3 rgb = scaled(p) ? bilinear(color, (float2(gid) + .5f) * float2(p.width, p.height) / float2(p.anrWidth, p.anrHeight)).rgb
                         : sanitize_hdr3(color.read(gid).rgb);
  if ((p.encoding & 16u) != 0u && enc == 1u) rgb = srgb_encode(rgb);
  if ((p.encoding & 128u) != 0u) rgb = pq_encode(rgb, p.cleanNits);
  if (!nativePass) {
    if (enc == 1u) rgb = srgb_decode(rgb);
    if (enc != 2u) rgb = pq_encode(rgb, p.whiteNits);
  }
  rgb = sanitize_hdr3(rgb, (enc == 0u && nativePass) ? 64000.f : 1.f);
  pq.write(float4(rgb, 1.f), gid);
  uint2 low = depth_motion_coord(gid, p);
  float z = depth.read(low).x;
  if (!isfinite(z)) z = p.depthReversed ? 0.f : 1.f;
  depthCopy.write(float4(z, 0.f, 0.f, 0.f), gid);
  float2 mv = motion.read(low).xy;
  mv = select(mv, float2(0), !isfinite(mv));
  if ((p.flags & 2u) != 0u) mv = track(depth, motion, low, p.depthReversed != 0u, p.mvPx).mv; // reprojection guards
  motionCopy.write(float4(mv, 0.f, 0.f), gid);
}

kernel void anr_import_dm(texture2d<float, access::read> depth       [[texture(1)]],
                          texture2d<float, access::read> motion      [[texture(2)]],
                          texture2d<float, access::write> depthCopy  [[texture(4)]],
                          texture2d<float, access::write> motionCopy [[texture(5)]],
                          constant AnrConvert &p [[buffer(0)]], uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.anrWidth || gid.y >= p.anrHeight) return;
  uint2 low = depth_motion_coord(gid, p);
  float z = depth.read(low).x;
  if (!isfinite(z)) z = p.depthReversed ? 0.f : 1.f;
  depthCopy.write(float4(z, 0.f, 0.f, 0.f), gid);
  float2 mv = motion.read(low).xy;
  mv = select(mv, float2(0), !isfinite(mv));
  if ((p.flags & 2u) != 0u) mv = track(depth, motion, low, p.depthReversed != 0u, p.mvPx).mv; // reprojection guards
  motionCopy.write(float4(mv, 0.f, 0.f), gid);
}

kernel void anr_import_cd(texture2d<float, access::read> color      [[texture(0)]],
                          texture2d<float, access::read> depth      [[texture(1)]],
                          texture2d<float, access::write> pq        [[texture(2)]],
                          texture2d<float, access::write> depthCopy [[texture(3)]],
                          constant AnrConvert &p [[buffer(0)]], uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.anrWidth || gid.y >= p.anrHeight) return;
  const uint enc = p.encoding & 3u;
  const bool nativePass = (p.encoding & 8u) != 0u;
  float3 rgb = scaled(p) ? bilinear(color, (float2(gid) + .5f) * float2(p.width, p.height) / float2(p.anrWidth, p.anrHeight)).rgb
                         : sanitize_hdr3(color.read(gid).rgb);
  if ((p.encoding & 16u) != 0u && enc == 1u) rgb = srgb_encode(rgb);
  if ((p.encoding & 128u) != 0u) rgb = pq_encode(rgb, p.cleanNits);
  if (!nativePass) {
    if (enc == 1u) rgb = srgb_decode(rgb);
    if (enc != 2u) rgb = pq_encode(rgb, p.whiteNits);
  }
  rgb = sanitize_hdr3(rgb, (enc == 0u && nativePass) ? 64000.f : 1.f);
  pq.write(float4(rgb, 1.f), gid);
  uint2 low = depth_motion_coord(gid, p);
  float z = depth.read(low).x;
  if (!isfinite(z)) z = p.depthReversed ? 0.f : 1.f;
  depthCopy.write(float4(z, 0.f, 0.f, 0.f), gid);
}

kernel void anr_import_d(texture2d<float, access::read> depth      [[texture(0)]],
                         texture2d<float, access::write> depthCopy [[texture(1)]],
                         constant AnrConvert &p [[buffer(0)]], uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.anrWidth || gid.y >= p.anrHeight) return;
  uint2 low = depth_motion_coord(gid, p);
  float z = depth.read(low).x;
  if (!isfinite(z)) z = p.depthReversed ? 0.f : 1.f;
  depthCopy.write(float4(z, 0.f, 0.f, 0.f), gid);
}

inline float3 eval_clean_out(texture2d<float, access::read> tex, float2 pos, constant AnrConvert &p) {
  const uint enc = p.encoding & 3u;
  float3 c = bilinear(tex, pos).rgb;
  if ((p.encoding & 16u) != 0u && enc == 1u) c = srgb_encode(c);
  if ((p.encoding & 128u) != 0u) c = pq_encode(c, p.cleanNits);
  return sanitize_hdr3(c, enc == 0u ? 64000.f : 1.f);
}
inline float3 eval_prev_out(texture2d<float, access::read> tex, float2 pos, constant AnrConvert &p) {
  const uint enc = p.encoding & 3u;
  float3 c = bilinear(tex, pos).rgb;
  if ((p.encoding & 32u) != 0u && enc == 1u) c = srgb_encode(c);
  return sanitize_hdr3(c, enc == 0u ? 64000.f : 1.f);
}

// 32x32 screen-tile UI / Fullscreen Menu detector (10 stratified interior points per tile, encoding-matched).
kernel void anr_menu_detect(texture2d<float, access::read> uiBack     [[texture(0)]],
                            texture2d<float, access::read> hudLess    [[texture(1)]],
                            device atomic_uint            *outTiles   [[buffer(0)]],
                            constant AnrConvert           &p          [[buffer(1)]],
                            uint2 gid [[thread_position_in_grid]],
                            uint  tid [[thread_index_in_threadgroup]]) {
  threadgroup atomic_uint tgHits;
  if (tid == 0u) {
    atomic_store_explicit(&tgHits, 0u, memory_order_relaxed);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  if (gid.x < 32u && gid.y < 32u && p.width > 0u && p.height > 0u) {
    const uint enc = p.encoding & 3u;
    const float2 fwh = float2(float(p.width), float(p.height));
    const float2 org = fwh * 0.03f;
    const float2 tileSz = (fwh * 0.94f) * (1.0f / 32.0f);
    const float2 tileMin = org + float2(gid) * tileSz;
    const uint2 hi = uint2(p.width - 1u, p.height - 1u);
    // Reject post-HUDLess UE5 film grain / 10-bit dithering (~1-5/255): require either a strong UI tap
    // (> 22/255) or >= 3 of 10 interior taps above 8/255.
    const float softThr = max(p.uiNoiseFloor * 3.0f, 8.0f / 255.0f);
    const float hardThr = max(p.uiNoiseFloor * 8.0f, 22.0f / 255.0f);

    bool hit = false;
    uint softHits = 0u;
    for (uint sy = 0u; sy < 2u && !hit; ++sy) {
      const float fy = (float(sy) + 0.5f) * 0.5f;
      for (uint sx = 0u; sx < 5u; ++sx) {
        const float fx = (float(sx) + 0.5f) * 0.2f;
        const uint2 c = min(uint2(max(tileMin + float2(fx, fy) * tileSz, float2(0.0f))), hi);
        float3 b = uiBack.read(c).rgb;
        float3 h = hudLess.read(c).rgb;
        if (!all(isfinite(b)) || !all(isfinite(h))) continue;
        if ((p.encoding & 32u) != 0u && enc == 1u) b = srgb_encode(b);
        if ((p.encoding & 16u) != 0u && enc == 1u) h = srgb_encode(h);
        if ((p.encoding & 128u) != 0u) h = pq_encode(h, p.cleanNits);
        const float mag = (enc == 0u) ? max(1.0f, max(max(b.x, b.y), max(b.z, max(h.x, max(h.y, h.z))))) : 1.0f;
        const float3 d = abs(b - h);
        const float dm = max(d.x, max(d.y, d.z));
        if (dm > hardThr * mag) {
          hit = true;
          break;
        }
        if (dm > softThr * mag && ++softHits >= 3u) {
          hit = true;
          break;
        }
      }
    }
    if (hit) atomic_fetch_add_explicit(&tgHits, 1u, memory_order_relaxed);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);

  if (tid == 0u) {
    const uint h = atomic_load_explicit(&tgHits, memory_order_relaxed);
    if (h > 0u) atomic_fetch_add_explicit(&outTiles[p.menuSlot & 3u], h, memory_order_relaxed);
  }
}

kernel void anr_export(texture2d<float, access::read> pq          [[texture(0)]],
                       texture2d<float, access::write> output     [[texture(1)]],
                       texture2d<float, access::read> cleanColor  [[texture(2)]],
                       texture2d<float, access::read> ui          [[texture(3)]],
                       texture2d<float, access::read> prevColor   [[texture(4)]],
                       texture2d<float, access::read> trkDepth    [[texture(5)]],
                       texture2d<float, access::read> trkMotion   [[texture(6)]],
                       texture2d<float, access::read> phaseMotion [[texture(7)]],
                       constant AnrConvert &p [[buffer(0)]], uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.width || gid.y >= p.height) return;
  const uint enc = p.encoding & 3u;
  const bool nativePass = (p.encoding & 8u) != 0u;
  float3 rgb;
  if (scaled(p)) {
    // The network ran smaller: bilinear back to the output size, then contrast-adaptive sharpening
    // (5 taps one output pixel apart, limited to the neighbourhood's range), in the network's encoding.
    const float2 k = float2(p.anrWidth, p.anrHeight) / float2(p.width, p.height);
    const float2 c0 = (float2(gid) + .5f) * k;
    float3 c = bilinear(pq, c0).rgb;
    if (p.sharp > 0.f) {
      float3 n = bilinear(pq, c0 - float2(0, k.y)).rgb, s = bilinear(pq, c0 + float2(0, k.y)).rgb;
      float3 w = bilinear(pq, c0 - float2(k.x, 0)).rgb, e = bilinear(pq, c0 + float2(k.x, 0)).rgb;
      float3 mn = min(c, min(min(n, s), min(w, e))), mx = max(c, max(max(n, s), max(w, e)));
      float3 amp = sqrt(clamp(min(mn, max(1.f - mx, 0.f)) / max(mx, 1.e-4f), 0.f, 1.f));
      float3 wt = -amp * (0.125f * p.sharp);
      c = clamp((c + wt * (n + s + w + e)) / (1.f + 4.f * wt), mn, mx);
    }
    rgb = c;
  } else {
    rgb = pq.read(gid).rgb;
  }
  if (!nativePass && enc != 2u) {
    rgb = pq_decode(rgb, p.whiteNits);
    if (enc == 1u) rgb = srgb_encode(rgb);
  }
  // Clean-room Bidirectional Laplacian High-Frequency Detail Restore + Coherent Real-Frame Blend
  // for reduced-scale FG (D3D12MTL_ANR_SCALE < 1.0, gated by D3D12MTL_FG_DETAIL=1 -> flag bit 2).
  if (scaled(p) && (p.flags & 4u) != 0u) {
    const float alpha = clamp(p.phase, 0.0f, 1.0f);
    float2 mv10 = float2(0.0f);
    if ((p.flags & 16u) != 0u && phaseMotion.get_width() > 1u && phaseMotion.get_height() > 1u) {
      const float2 hp = (float2(gid) + 0.5f) * float2(phaseMotion.get_width(), phaseMotion.get_height()) /
                        float2(p.width, p.height);
      const float2 mv_net = bilinear(phaseMotion, hp).xy;
      mv10 = select(mv_net * (float2(p.width, p.height) / float2(max(p.anrWidth, 1u), max(p.anrHeight, 1u))),
                    float2(0.0f), !isfinite(mv_net));
    } else if (trkMotion.get_width() > 0u && trkMotion.get_height() > 0u) {
      const uint2 mc = min(uint2((float2(gid) + 0.5f) * float2(trkMotion.get_width(), trkMotion.get_height()) /
                                 float2(p.width, p.height)),
                           uint2(trkMotion.get_width() - 1u, trkMotion.get_height() - 1u));
      const float2 mv_raw = trkMotion.read(mc).xy;
      mv10 = select(mv_raw * float2(p.mvOutX, p.mvOutY), float2(0.0f), !isfinite(mv_raw));
    }

    const float2 fp = float2(gid) + 0.5f;
    const float2 pos1 = fp - (1.0f - alpha) * mv10;
    const float2 pos0 = fp + alpha * mv10;
    const float2 rad = 0.5f * max(float2(p.width, p.height) / float2(max(p.anrWidth, 1u), max(p.anrHeight, 1u)),
                                  float2(1.0f));
    const bool in1 = pos1.x >= 0.5f && pos1.x <= float(p.width) - 0.5f &&
                     pos1.y >= 0.5f && pos1.y <= float(p.height) - 0.5f;
    const bool in0 = ((p.flags & 8u) != 0u) &&
                     pos0.x >= 0.5f && pos0.x <= float(p.width) - 0.5f &&
                     pos0.y >= 0.5f && pos0.y <= float(p.height) - 0.5f;
    const float norm_mag = (enc == 0u) ? max(1.0f, max(rgb.x, max(rgb.y, rgb.z))) : 1.0f;

    float3 N = rgb, Nr = rgb, hfN = float3(0.0f);
    float wN = 0.0f;
    if (in1) {
      N = eval_clean_out(cleanColor, pos1, p);
      Nr = 0.25f * (eval_clean_out(cleanColor, pos1 + float2(-rad.x, -rad.y), p) +
                    eval_clean_out(cleanColor, pos1 + float2( rad.x, -rad.y), p) +
                    eval_clean_out(cleanColor, pos1 + float2(-rad.x,  rad.y), p) +
                    eval_clean_out(cleanColor, pos1 + float2( rad.x,  rad.y), p));
      hfN = N - Nr;
      const float eN = (abs(Nr.x - rgb.x) + abs(Nr.y - rgb.y) + abs(Nr.z - rgb.z)) / (3.0f * norm_mag);
      wN = 2.0f * alpha * clamp(1.0f - 7.0f * eN, 0.0f, 1.0f);
    }

    float3 P = rgb, Pr = rgb, hfP = float3(0.0f);
    float wP = 0.0f;
    if (in0) {
      P = eval_prev_out(prevColor, pos0, p);
      Pr = 0.25f * (eval_prev_out(prevColor, pos0 + float2(-rad.x, -rad.y), p) +
                    eval_prev_out(prevColor, pos0 + float2( rad.x, -rad.y), p) +
                    eval_prev_out(prevColor, pos0 + float2(-rad.x,  rad.y), p) +
                    eval_prev_out(prevColor, pos0 + float2( rad.x,  rad.y), p));
      hfP = P - Pr;
      const float eP = (abs(Pr.x - rgb.x) + abs(Pr.y - rgb.y) + abs(Pr.z - rgb.z)) / (3.0f * norm_mag);
      wP = 2.0f * (1.0f - alpha) * clamp(1.0f - 7.0f * eP, 0.0f, 1.0f);
    }

    const float wSum = wN + wP;
    if (wSum > 1e-4f) {
      const float wNorm = min(wSum, 1.0f) / wSum;
      rgb = sanitize_hdr3(rgb + 0.90f * wNorm * (wN * hfN + wP * hfP), enc == 0u ? 64000.f : 1.f);
    }
    if (in0 && in1) {
      const float eNP = (abs(N.x - P.x) + abs(N.y - P.y) + abs(N.z - P.z)) / (3.0f * norm_mag);
      const float wReal = clamp(1.0f - 10.0f * eNP, 0.0f, 1.0f) * min(clamp(wN, 0.0f, 1.0f), clamp(wP, 0.0f, 1.0f));
      if (wReal > 1e-3f) {
        rgb = mix(rgb, mix(P, N, alpha), 0.80f * wReal);
      }
    }
  }
  const uint uiMode = p.uiMode & 255u;
  if (uiMode == 2u) {
    float4 hud = ui.read(gid);
    float3 clean = cleanColor.read(gid).rgb;
    if ((p.encoding & 32u) != 0u && enc == 1u) hud.rgb = srgb_encode(hud.rgb);
    if ((p.encoding & 16u) != 0u && enc == 1u) clean = srgb_encode(clean);
    if ((p.encoding & 128u) != 0u) clean = pq_encode(clean, p.cleanNits);
    if (all(isfinite(hud.rgb)) && all(isfinite(clean))) {
      float3 delta = hud.rgb - clean;
      float uiDiff = max(abs(delta.x), max(abs(delta.y), abs(delta.z)));
      float upper = max(1.f, max(max(clean.x, max(clean.y, clean.z)), max(hud.x, max(hud.y, hud.z))));
      float lowerB = min(0.f, min(min(clean.x, min(clean.y, clean.z)), min(hud.x, min(hud.y, hud.z))));
      float uiMag = max(upper, -lowerB);
      float3 room = select(max(clean - float3(lowerB), float3(1.e-7f)),
                           max(float3(upper) - clean, float3(1.e-7f)), delta >= 0.f);
      float3 lowerOp = abs(delta) / room;
      float lower = max(lowerOp.x, max(lowerOp.y, lowerOp.z));
      float flr = max(p.uiNoiseFloor, 1.e-7f) * uiMag;
      float contrast = smoothstep(flr, 8.f * flr, uiDiff);
      float uiOp = clamp(lower * 1.2f, 0.f, 1.f) * contrast;
      rgb = hud.rgb + (1.f - uiOp) * (rgb - clean);
    }
  }
  if (uiMode == 3u) {
    // No HUD-less image (estimated motion): pixels whose 3x3 neighbourhood did not change between the two
    // real frames (HUD, text, crosshairs, a still scene) keep the real frame instead of the warped blend
    // (idea from MAKO FG's static-overlay stage).
    float d = 0.f;
    float3 cur = cleanColor.read(gid).rgb;
    for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
      const uint2 c = uint2(clamp(int2(gid) + int2(dx, dy), int2(0), int2(p.width - 1, p.height - 1)));
      const float3 a = cleanColor.read(c).rgb, b = prevColor.read(c).rgb;
      d = max(d, max(abs(a.x - b.x), max(abs(a.y - b.y), abs(a.z - b.z))));
    }
    if ((p.encoding & 16u) != 0u && enc == 1u) cur = srgb_encode(cur);
    if ((p.encoding & 128u) != 0u) cur = pq_encode(cur, p.cleanNits);
    const float flr = max(p.uiNoiseFloor, 1.e-7f) * max(1.f, max(cur.x, max(cur.y, cur.z)));
    const float keep = 1.f - smoothstep(0.25f * flr, flr, d);
    if (isfinite(d) && all(isfinite(cur))) rgb = mix(rgb, cur, keep);
  }
  if ((p.flags & 1u) != 0u) { // tracking overlay: red = silhouette halo, magenta = un-vectored motion, cyan = motion boundary
    const uint2 tc = min(uint2((float2(gid) + .5f) * float2(p.anrWidth, p.anrHeight) / float2(p.width, p.height)),
                         uint2(p.anrWidth - 1u, p.anrHeight - 1u));
    const uint f = track(trkDepth, trkMotion, tc, p.depthReversed != 0u, p.mvPx).flags;
    const float3 tint = (f & 1u) ? float3(1, 0, 0) : (f & 2u) ? float3(1, 0, 1) : (f & 4u) ? float3(0, 1, 1) : float3(0);
    rgb = mix(rgb, tint, f ? 0.55f : 0.f);
  }
  if ((p.encoding & 64u) != 0u && enc == 1u) rgb = srgb_decode(rgb);
  output.write(float4(rgb, 1.f), gid);
}
)";
}

void fg_record_impl(const d3dmtl_cmd_metalfx_fg_prepare *c, id<MTLTexture> depth, id<MTLTexture> motion,
                    id<MTLTexture> hudless) {
  std::lock_guard<std::mutex> g(fg_lock);
  fg_latest.depth = depth;
  fg_latest.motion = motion;
  fg_latest.hudless = hudless;
  fg_latest.p = *c;
  fg_latest.seq++;
}

static bool fg_take(FgFrame *out) {
  std::lock_guard<std::mutex> g(fg_lock);
  if (!fg_latest.seq || fg_latest.seq == fg_taken) return false;
  fg_taken = fg_latest.seq;
  *out = fg_latest;
  return true;
}

static void fg_count_and_log(SwapChain *S, uint32_t mult = 2, const char *engine = "ANR 2x");

static bool is_srgb_tex_format(MTLPixelFormat fmt) {
  return fmt == MTLPixelFormatBGRA8Unorm_sRGB || fmt == MTLPixelFormatRGBA8Unorm_sRGB;
}

static MTLPixelFormat anr_writeable_out_format(MTLPixelFormat fmt) {
  switch (fmt) {
  case MTLPixelFormatBGRA8Unorm: return MTLPixelFormatBGRA8Unorm;
  case MTLPixelFormatRGBA8Unorm: return MTLPixelFormatRGBA8Unorm;
  case MTLPixelFormatRGB10A2Unorm:
  case MTLPixelFormatBGR10A2Unorm: return MTLPixelFormatRGB10A2Unorm;
  case MTLPixelFormatRGBA16Float:
  case MTLPixelFormatBGRA8Unorm_sRGB:
  case MTLPixelFormatRGBA8Unorm_sRGB: return MTLPixelFormatRGBA16Float;
  default: return MTLPixelFormatRGBA8Unorm;
  }
}

static bool format_matches_anr_v2_native(MTLPixelFormat fmt, anr::Encoding enc) {
  switch (enc) {
  case anr::Encoding::SRGB8: return fmt == MTLPixelFormatRGBA8Unorm || fmt == MTLPixelFormatBGRA8Unorm;
  case anr::Encoding::SCRGB16: return fmt == MTLPixelFormatRGBA16Float;
  case anr::Encoding::PQ10:
  default: return fmt == MTLPixelFormatRGB10A2Unorm;
  }
}

static std::string resolve_anr_runtime_dir(uint32_t w, uint32_t h) {
  NSString *root = nil;
  if (const char *env = getenv("FSR4_ANR_RUNTIME"); env && *env) {
    root = [NSString stringWithUTF8String:env];
  } else {
    root = [NSHomeDirectory() stringByAppendingPathComponent:@"projects/protium-release/anr_runtime_v20"];
  }
  NSFileManager *fm = NSFileManager.defaultManager;
  NSString *manifest = [root stringByAppendingPathComponent:@"manifest.json"];
  if ([fm fileExistsAtPath:manifest]) return root.UTF8String;
  NSString *prof = [root stringByAppendingPathComponent:[NSString stringWithFormat:@"%ux%u", w, h]];
  if ([fm fileExistsAtPath:[prof stringByAppendingPathComponent:@"manifest.json"]]) return prof.UTF8String;
  return "";
}

static bool fg_use_next() {
  const char *e = getenv("D3D12MTL_FG_ENGINE");
  if (!e || !*e) return false;
  if (strcasecmp(e, "next") == 0 || strcasecmp(e, "dxm") == 0 || strcmp(e, "1") == 0) return true;
  return false;
}

const char *fg_engine_label() {
  return fg_use_next() ? "DXM-FG" : "ANR";
}

namespace {
constexpr int kHotkeyUnset = -999;
std::atomic<int> g_hotkey_mode{kHotkeyUnset};
std::atomic<double> g_last_hotkey_ts{0.0};
std::atomic<double> g_osd_until{0.0};
std::atomic<int> g_osd_mode{2};
std::atomic<bool> g_game_has_mfg{false};
std::atomic<bool> g_fg_active{false};

const char *fg_mode_name(int m) {
  if (fg_use_next()) return m >= 3 ? "DXM-FG 3x" : "DXM-FG 2x";
  return m >= 3 ? "ANR 3x" : "ANR 2x";
}
}

bool fg_hotkey_enabled() {
  if (const char *e = getenv("D3D12MTL_GAME_HAS_MFG"); e && *e) return e[0] == '0';
  return !g_game_has_mfg.load(std::memory_order_acquire);
}

static const char *fg_state_file() {
  static const char *f = getenv("D3D12MTL_ANR_FG") ? nullptr : getenv("D3D12MTL_FG_STATE");
  return f && *f ? f : nullptr;
}

static void fg_load_saved_mode() {
  static std::once_flag loaded;
  std::call_once(loaded, [] {
    if (const char *f = fg_state_file())
      if (FILE *fp = fopen(f, "r")) {
        int m = 0;
        if (fscanf(fp, "%d", &m) == 1 && (m == 2 || m == 3)) {
          int unset = kHotkeyUnset;
          if (g_hotkey_mode.compare_exchange_strong(unset, m))
            BLOG("frame generation: %s %dx, as picked last time (%s)", fg_engine_label(), m, f);
        }
        fclose(fp);
      }
  });
}

int fg_effective_mode() {
  if (!fg_use_next() && resolve_anr_runtime_dir(1920, 1080).empty()) return -1;
  fg_load_saved_mode();
  const int hk = g_hotkey_mode.load(std::memory_order_acquire);
  if (hk == 2 || hk == 3) return hk;
  const int v = (int)std::lround(live_value("D3D12MTL_ANR_FG", 2.0));
  if (v <= 0) return -1;
  return v >= 3 ? 3 : 2;
}

void fg_cycle_hotkey_mode(const char *source) {
  if (!fg_hotkey_enabled()) return;
  if (!g_fg_active.load(std::memory_order_acquire) && live_value("D3D12MTL_FG_FORCE", 0) <= 0) return;
  const double now = CACurrentMediaTime();
  const double prev = g_last_hotkey_ts.load(std::memory_order_relaxed);
  if (now - prev < 0.22) return;
  g_last_hotkey_ts.store(now, std::memory_order_relaxed);

  const int cur = fg_effective_mode();
  if (cur < 0) return;
  const int next = (cur >= 3) ? 2 : 3;
  g_hotkey_mode.store(next, std::memory_order_release);
  g_osd_mode.store(next, std::memory_order_release);
  g_osd_until.store(now + 2.6, std::memory_order_release);
  if (const char *f = fg_state_file())
    if (FILE *fp = fopen(f, "w")) { fprintf(fp, "%d\n", next); fclose(fp); }
  BERR("Frame generation hotkey (%s): %s -> %s (press Option+G or F9 to switch 2x <-> 3x)",
       source ? source : "key", fg_mode_name(cur), fg_mode_name(next));
}

void fg_game_mode(int mode, bool game_has_mfg) {
  g_game_has_mfg.store(game_has_mfg, std::memory_order_release);
  if (game_has_mfg) {
    g_osd_until.store(0.0, std::memory_order_release);
    static std::atomic<int> last_mfg{0};
    if (last_mfg.exchange(mode) == mode) return;
    g_hotkey_mode.store(mode, std::memory_order_release);
    BERR("Frame generation: game menu selected %s (native MFG active; Option+G disabled, no OSD)", fg_mode_name(mode));
    return;
  }
  fg_load_saved_mode();
  int unset = kHotkeyUnset;
  if (g_hotkey_mode.compare_exchange_strong(unset, mode)) {
    BERR("Frame generation: game menu enabled %s (no native MFG; Option+G / F9 switches 2x <-> 3x)", fg_mode_name(mode));
  }
}

bool fg_osd_state(int *mode_out, float *alpha_out) {
  const double until = g_osd_until.load(std::memory_order_acquire);
  if (until <= 0.0) return false;
  const double rem = until - CACurrentMediaTime();
  if (rem <= 0.0) return false;
  if (mode_out) *mode_out = g_osd_mode.load(std::memory_order_acquire);
  if (alpha_out) *alpha_out = (float)std::clamp(rem / 0.35, 0.0, 1.0);
  return true;
}

static void pack_anr_frame_constants(uint32_t uw, uint32_t uh, uint32_t rw, uint32_t rh, float mv_sx, float mv_sy,
                                     float jx, float jy, float near_p, float far_p, bool depth_rev, bool state_valid,
                                     uint8_t out[204]) {
  memset(out, 0, 204);
  const float values[] = {
      near_p, far_p, near_p, far_p,
      mv_sx * (float)uw / (float)std::max(1u, rw),
      mv_sy * (float)uh / (float)std::max(1u, rh),
      jx, jy,
  };
  memcpy(out, values, sizeof(values));
  const uint32_t flags = 128u | (depth_rev ? 1u : 0u) | (state_valid ? 256u : 0u);
  memcpy(out + 32, &flags, sizeof(flags));
  const uint32_t sizes[] = {uw, uh, uw, uh, 0, 0, 0, 0, 0, 0};
  memcpy(out + 36, sizes, sizeof(sizes));
  const float camera[] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  memcpy(out + 76, camera, sizeof(camera));
}

static bool anr_fg_present(SwapChain *S, Queue *q, id<MTLTexture> src, const FgFrame &f, int mult, bool *primed) {
  *primed = false;
  Device *d = S->device;
  id<MTLTexture> depth = f.depth, motion = f.motion;
  const d3dmtl_cmd_metalfx_fg_prepare &p = f.p;
  if (!std::isfinite(p.mv_scale_x) || !std::isfinite(p.mv_scale_y) || p.mv_scale_x == 0.f || p.mv_scale_y == 0.f)
    return false;

  const uint32_t uw = (uint32_t)src.width, uh = (uint32_t)src.height;
  const uint32_t rw = std::min<uint32_t>(p.render_w ? p.render_w : (uint32_t)depth.width, (uint32_t)depth.width);
  const uint32_t rh = std::min<uint32_t>(p.render_h ? p.render_h : (uint32_t)depth.height, (uint32_t)depth.height);
  if (!uw || !uh || !rw || !rh || rw > uw || rh > uh) return false;

  const bool hdr10_pq = swapchain_is_hdr10_pq(S, src);
  const int color_enc = (src.pixelFormat == MTLPixelFormatRGBA16Float) ? 0
                      : hdr10_pq ? 2
                      : 1;
  const MTLPixelFormat out_fmt = anr_writeable_out_format(src.pixelFormat);

  bool use_next = fg_use_next();
  std::string rdir;
  if (!use_next) {
    rdir = resolve_anr_runtime_dir(uw, uh);
    if (rdir.empty()) {
      const char *forced = getenv("D3D12MTL_FG_ENGINE");
      if (!(forced && (strcasecmp(forced, "anr") == 0 || strcasecmp(forced, "legacy") == 0 || strcmp(forced, "0") == 0))) {
        use_next = true;
      }
    }
  }

  const double anr_scale = std::clamp(live_value("D3D12MTL_ANR_SCALE", use_next ? 1.0 : 0.8), 0.25, 1.0);
  uint32_t aw = uw, ah = uh;
  if (anr_scale < 0.999) {
    aw = std::max<uint32_t>(use_next ? 64u : 640u, (uint32_t)std::lround(uw * anr_scale));
    ah = std::max<uint32_t>(use_next ? 64u : 360u, (uint32_t)std::lround(uh * anr_scale));
    if (aw >= uw || ah >= uh) aw = uw, ah = uh;
  }
  const bool anr_scaled = aw != uw || ah != uh;

  if (!S->anr) S->anr = new AnrState{};
  AnrState *A = S->anr;
  const bool has_rt = use_next ? (A->dxm_rt != nullptr) : (A->rt != nullptr);
  const bool need_init = !has_rt || A->use_next != use_next || A->w != uw || A->h != uh || A->aw != aw || A->ah != ah ||
                         A->color_enc != color_enc || A->out_fmt != out_fmt || A->src_fmt != src.pixelFormat;
  if (need_init) {
    char key_buf[128];
    snprintf(key_buf, sizeof(key_buf), "%d:%ux%u:%ux%u:%d:%lu:%lu", use_next ? 1 : 0, uw, uh, aw, ah, color_enc, (unsigned long)out_fmt,
             (unsigned long)src.pixelFormat);
    if (A->fail_key == key_buf) return false;

    if (!use_next && rdir.empty()) {
      BERR("ANR frame generation: runtime not found (set FSR4_ANR_RUNTIME or place ~/projects/protium-release/anr_runtime_v20); presenting the real frames only");
      A->fail_key = key_buf;
      return false;
    }

    if (A->rt || A->dxm_rt) {
      A->wait_idle();
      for (int i = 0; i < 4; i++)
        if (A->slot_done[i] && q->timeline.signaledValue < A->slot_done[i])
          [q->timeline waitUntilSignaledValue:A->slot_done[i] timeoutMS:2000];
      A->release_gpu(d);
    }

    std::unique_ptr<anr::Runtime> rt;
    std::unique_ptr<DxmFgRuntime> dxm_rt;
    MTLPixelFormat int_fmt = MTLPixelFormatRGBA8Unorm;
    if (use_next) {
      int_fmt = color_enc == 0 ? MTLPixelFormatRGBA16Float
              : (color_enc == 2 || out_fmt == MTLPixelFormatRGB10A2Unorm) ? MTLPixelFormatRGB10A2Unorm
              : (out_fmt == MTLPixelFormatBGRA8Unorm ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGBA8Unorm);
      dxm_rt = std::make_unique<DxmFgRuntime>();
      std::string err;
      if (!dxm_rt->initialize(d->mtl, d->compiler, aw, ah, int_fmt,
                              [d](id<MTLAllocation> a) { d->add(a); },
                              [d](id<MTLAllocation> a) { d->remove(a); },
                              err)) {
        BERR("DXM-FG Next frame generation: init %ux%u failed (%s); presenting real frames only", aw, ah, err.c_str());
        A->fail_key = key_buf;
        return false;
      }
    } else {
      rt = std::make_unique<anr::Runtime>(d->mtl, rdir);
      const anr::Encoding v2_enc = color_enc == 1 ? anr::Encoding::SRGB8
                                 : color_enc == 0 ? anr::Encoding::SCRGB16
                                                  : anr::Encoding::PQ10;
      std::string err;
      if (!rt->initialize(err, aw, ah, v2_enc, anr::PhaseMode::ThreeX)) {
        BERR("ANR frame generation: init %ux%u failed (%s); falling back to MetalFX", aw, ah, err.c_str());
        A->fail_key = key_buf;
        return false;
      }
      int_fmt = !rt->is_v2() ? MTLPixelFormatRGB10A2Unorm
              : rt->encoding() == anr::Encoding::SRGB8 ? MTLPixelFormatRGBA8Unorm
              : rt->encoding() == anr::Encoding::SCRGB16 ? MTLPixelFormatRGBA16Float
                                                         : MTLPixelFormatRGB10A2Unorm;
    }

    NSError *merr = nil;
    MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
    ld.source = kAnrHelpersSource;
    id<MTLLibrary> hlib = [d->compiler newLibraryWithDescriptor:ld error:&merr];
    auto make_pso = [&](NSString *name) -> id<MTLComputePipelineState> {
      if (!hlib) return nil;
      MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
      fd.library = hlib;
      fd.name = name;
      MTL4ComputePipelineDescriptor *cpd = [MTL4ComputePipelineDescriptor new];
      cpd.computeFunctionDescriptor = fd;
      cpd.maxTotalThreadsPerThreadgroup = 256;
      cpd.threadGroupSizeIsMultipleOfThreadExecutionWidth = YES;
      return [d->compiler newComputePipelineStateWithDescriptor:cpd compilerTaskOptions:nil error:&merr];
    };
    A->pso_import = make_pso(@"anr_import");
    A->pso_import_dm = make_pso(@"anr_import_dm");
    A->pso_import_cd = make_pso(@"anr_import_cd");
    A->pso_import_d = make_pso(@"anr_import_d");
    A->pso_export = make_pso(@"anr_export");
    A->pso_menu_detect = make_pso(@"anr_menu_detect");

    auto mk_tex = [&](MTLPixelFormat fmt, MTLTextureUsage extra = MTLTextureUsageShaderWrite, bool net = false) -> id<MTLTexture> {
      MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:net ? aw : uw
                                                                                   height:net ? ah : uh mipmapped:NO];
      td.storageMode = MTLStorageModePrivate;
      td.usage = MTLTextureUsageShaderRead | extra;
      id<MTLTexture> t = [d->mtl newTextureWithDescriptor:td];
      if (t) d->add(t);
      return t;
    };
    if (!use_next) {
      A->color = mk_tex(int_fmt, MTLTextureUsageShaderWrite, true);
      A->depth = mk_tex(MTLPixelFormatR32Float, MTLTextureUsageShaderWrite, true);
      A->motion = mk_tex(MTLPixelFormatRG16Float, MTLTextureUsageShaderWrite, true);
    }

    for (int s = 0; s < 2; s++) {
      A->out[s][0] = mk_tex(out_fmt, MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget);
      A->real_copy[s] = mk_tex(src.pixelFormat, 0);
    }

    if (!A->pq) {
      A->pq = [d->mtl newMTL4CommandQueue];
      [A->pq addResidencySet:d->residency];
      A->pq_ev = [d->mtl newSharedEvent];
      A->worker = dispatch_queue_create("d3d12mtl.anr_present",
                                        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
    }

    bool ok_slots = (A->pq != nil && A->pq_ev != nil && A->worker != nil && A->pacer_shared != nullptr);
    A->menu_buf = [d->mtl newBufferWithLength:64 options:MTLResourceStorageModeShared];
    if (A->menu_buf) {
      memset(A->menu_buf.contents, 0, 64);
      d->add(A->menu_buf);
    } else {
      ok_slots = false;
    }
    for (int i = 0; i < 4; i++) {

      A->constants[i] = [d->mtl newBufferWithLength:4 * 128 options:MTLResourceStorageModeShared];
      if (A->constants[i]) d->add(A->constants[i]);
      else ok_slots = false;
      MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
      atd.maxBufferBindCount = 2;
      atd.maxTextureBindCount = 8;
      A->import_args[i] = [d->mtl newArgumentTableWithDescriptor:atd error:&merr];
      A->menu_args[i] = [d->mtl newArgumentTableWithDescriptor:atd error:&merr];
      for (int k = 0; k < 3; k++) {
        A->export_args[i][k] = [d->mtl newArgumentTableWithDescriptor:atd error:&merr];
        if (!A->export_args[i][k]) ok_slots = false;
      }
      if (!A->import_args[i] || !A->menu_args[i]) ok_slots = false;
      A->slot_done[i] = 0;
      A->menu_done[i] = 0;
      A->menu_seq[i] = 0;
    }
    MTL4ArgumentTableDescriptor *patd = [MTL4ArgumentTableDescriptor new];
    patd.maxTextureBindCount = 2;
    patd.maxBufferBindCount = 1;
    for (int s = 0; s < 2; s++) {
      A->present_hdr[s] = [d->mtl newBufferWithLength:64 options:MTLResourceStorageModeShared];
      if (A->present_hdr[s]) d->add(A->present_hdr[s]);
      else ok_slots = false;
      for (int k = 0; k < 4; k++) {
        A->present_args[s][k] = [d->mtl newArgumentTableWithDescriptor:patd error:&merr];
        if (!A->present_args[s][k]) ok_slots = false;
      }
    }
    if (!A->pso_import || !A->pso_import_dm || !A->pso_import_cd || !A->pso_import_d || !A->pso_export || !A->pso_menu_detect ||
        (!use_next && (!A->color || !A->depth || !A->motion)) ||
        !A->out[0][0] || !A->out[1][0] ||
        !A->real_copy[0] || !A->real_copy[1] || !ok_slots) {
      BERR("%s frame generation: helper pipeline/texture allocation failed; presenting the real frames only",
           use_next ? "DXM-FG Next" : "ANR");
      A->release_gpu(d);
      A->fail_key = key_buf;
      return false;
    }

    A->rt = std::move(rt);
    A->dxm_rt = std::move(dxm_rt);
    A->use_next = use_next;
    A->w = uw;
    A->h = uh;
    A->aw = aw;
    A->ah = ah;
    A->color_enc = color_enc;
    A->out_fmt = out_fmt;
    A->src_fmt = src.pixelFormat;
    A->int_fmt = int_fmt;
    A->fail_key.clear();
    A->have_history = false;
    A->swap_pending = false;
    const int eff_m = mult >= 3 ? 3 : 2;
    const char *hk_note = fg_hotkey_enabled() ? "Option+G / F9 switches 2x <-> 3x" : "game MFG menu controls multiplier";
    if (use_next) {
      BERR("DXM-FG Next v5.3 (Metal 4 built-in) ready at %ux%u, network %ux%u (render %ux%u, encoding %s, mode %dx; %s)",
           uw, uh, aw, ah, rw, rh, color_enc == 1 ? "srgb8" : color_enc == 0 ? "scrgb16" : "pq10", eff_m, hk_note);
    } else {
      BERR("ANR frame generation: %s (%s) ready at %ux%u, network %ux%u (render %ux%u, encoding %s, mode %dx; %s)",
           A->rt->release_name().c_str(), A->rt->backend_name().c_str(), uw, uh, aw, ah, rw, rh,
           color_enc == 1 ? "srgb8" : color_enc == 0 ? "scrgb16" : "pq10", eff_m, hk_note);
    }
  }
  d->commit_residency();

  float near_p = p.near_plane, far_p = p.far_plane;
  if (!std::isfinite(near_p) || near_p > 1e8f) near_p = 1e6f;
  if (!std::isfinite(far_p) || far_p > 1e8f) far_p = 1e6f;
  if (near_p > 0.f && far_p > 0.f && near_p > far_p) std::swap(near_p, far_p);
  if (!(near_p > 0.f)) near_p = 0.1f;
  if (!(far_p > near_p)) far_p = std::max(near_p * 10000.f, 100000.f);
  const float jx = std::isfinite(p.jitter_x) ? std::clamp(p.jitter_x, -0.5f, 0.5f) : 0.f;
  const float jy = std::isfinite(p.jitter_y) ? std::clamp(p.jitter_y, -0.5f, 0.5f) : 0.f;
  const bool depth_rev = (p.flags & D3DMTL_MFX_DEPTH_REVERSED) != 0;

  const double now = CACurrentMediaTime();
  const bool gap = A->last_wall > 0 && (now - A->last_wall) > 0.5;
  A->last_wall = now;
  const bool do_prime = !A->have_history || ((p.flags & D3DMTL_MFX_RESET) != 0) || gap;

  const bool use_hudless = f.hudless && f.hudless != src && f.hudless.width == src.width && f.hudless.height == src.height &&
                           (f.hudless.usage & MTLTextureUsageShaderRead) && live_value("D3D12MTL_ANR_UI", 1.0) > 0.0;
  {
    static uint64_t last_sig;
    const uint64_t sig = ((uint64_t)src.pixelFormat << 32) ^ (f.hudless ? (uint64_t)f.hudless.pixelFormat : 1u) ^ ((uint64_t)use_hudless << 20);
    if (sig != last_sig) {
      last_sig = sig;
      BERR("ANR colour: back buffer format %d, HUD-less %s %d, %s", (int)src.pixelFormat, f.hudless ? "format" : "none", f.hudless ? (int)f.hudless.pixelFormat : 0,
           use_hudless ? "HUD-less used for the UI" : "HUD kept by static pixels / not separated");
    }
  }
  id<MTLTexture> clean_src = use_hudless ? f.hudless : src;
  id<MTLTexture> ui_src = use_hudless ? src : nil;

  const bool game_dlssg = (f.p.flags & (D3DMTL_MFX_FG_SKIP_ONE | D3DMTL_MFX_FG_SKIP_TWO)) != 0;

  const bool dxm_hud_lock = use_next && !use_hudless && live_value("D3D12MTL_FG_HUD", 1.0) > 0.0;
  const bool keep_static = !use_next && !use_hudless && (f.estimated || game_dlssg) && A->prev_real_ok &&
                           live_value("D3D12MTL_ANR_ASYNC_PRESENT", 1.0) > 0.0 && live_value("D3D12MTL_FG_HUD", 1.0) > 0.0;
  const uint32_t ui_mode = use_hudless ? 2u : keep_static ? 3u : 0u;

  const bool is_v2 = !use_next && A->rt->is_v2();
  const int eff_mult = (!use_next && !is_v2) ? 2 : (mult >= 3 ? 3 : 2);
  const bool clean_srgb = is_srgb_tex_format(clean_src.pixelFormat);
  const bool ui_srgb = is_srgb_tex_format(src.pixelFormat);
  const bool out_linear = is_srgb_tex_format(src.pixelFormat);

  const bool clean_lin = use_hudless && live_value("D3D12MTL_ANR_CLEAN_LIN", 0.0) > 0.0 && color_enc == 2 && (clean_src.pixelFormat == MTLPixelFormatRG11B10Float || clean_src.pixelFormat == MTLPixelFormatRGBA16Float);
  const float clean_nits = (float)live_value("D3D12MTL_ANR_CLEAN_NITS", 203.0);
  const bool detail_restore = live_value("D3D12MTL_FG_DETAIL", 1.0) > 0.0;
  const bool menu_detect_on = use_hudless && A->pso_menu_detect && A->menu_buf &&
                              live_value("D3D12MTL_FG_MENU_DETECT", 1.0) > 0.0;

  const bool native_pass = use_next ? (color_enc != 0) : is_v2;
  const bool color_native = !use_next && !clean_srgb && (is_v2 ? format_matches_anr_v2_native(clean_src.pixelFormat, A->rt->encoding())
                                                               : (color_enc == 2 && clean_src.pixelFormat == MTLPixelFormatRGB10A2Unorm));
  const bool dm_native = !use_next && depth.pixelFormat == MTLPixelFormatR32Float && motion.pixelFormat == MTLPixelFormatRG16Float &&
                         rw == uw && rh == uh;

  const bool tracking = live_value("D3D12MTL_ANR_DEBUG", 0.0) > 0.0;
  const bool guards = live_value("D3D12MTL_ANR_GUARD", use_next ? 0.0 : 1.0) > 0.0;
  const bool direct_import = !use_next && !anr_scaled && !guards && color_native && dm_native;
  const bool dm_only_import = !use_next && !anr_scaled && !direct_import && is_v2 && color_native;
  const bool direct_export = !anr_scaled && !tracking && (ui_mode == 0) && !out_linear &&
                             (use_next ? (color_enc != 0)
                                       : (is_v2 ? format_matches_anr_v2_native(out_fmt, A->rt->encoding())
                                                : (color_enc == 2 && out_fmt == MTLPixelFormatRGB10A2Unorm)));

  const uint32_t mv_w = std::min<uint32_t>(rw, (uint32_t)motion.width);
  const uint32_t mv_h = std::min<uint32_t>(rh, (uint32_t)motion.height);
  const bool dxm_direct_mv = use_next && !anr_scaled && !guards && !tracking &&
                             (motion.usage & MTLTextureUsageShaderRead) != 0 && mv_w > 0 && mv_h > 0;
  const bool dxm_blit_c = use_next && !anr_scaled && native_pass && !clean_srgb && !clean_lin &&
                          clean_src.pixelFormat == A->int_fmt &&
                          clean_src.width == aw && clean_src.height == ah;
  const bool dxm_blit_d = use_next && !anr_scaled && depth.pixelFormat == MTLPixelFormatR32Float &&
                          rw == aw && rh == ah && depth.width == aw && depth.height == ah;
  const bool dxm_scene_cut = live_value("D3D12MTL_FG_SCENECUT", 1.0) > 0.0;

  const float noise_floor = (src.pixelFormat == MTLPixelFormatRGBA16Float) ? 1.e-4f
                          : (src.pixelFormat == MTLPixelFormatRGB10A2Unorm || src.pixelFormat == MTLPixelFormatBGR10A2Unorm)
                              ? (2.5f / 1023.f)
                              : (2.5f / 255.f);
  const uint32_t enc_bits = (uint32_t)color_enc | (native_pass ? 8u : 0u) | (clean_srgb ? 16u : 0u) | (ui_srgb ? 32u : 0u) |
                            (out_linear ? 64u : 0u) | (clean_lin ? 128u : 0u);

  if (menu_detect_on) {
    const uint64_t done_tl = q->timeline.signaledValue;
    int best_s = -1;
    uint64_t best_seq = A->menu_last_eval_seq;
    for (int s = 0; s < 4; ++s) {
      if (A->menu_done[s] > 0 && done_tl >= A->menu_done[s] && A->menu_seq[s] > best_seq) {
        best_seq = A->menu_seq[s];
        best_s = s;
      }
    }
    if (best_s >= 0) {
      A->menu_last_eval_seq = best_seq;
      const uint32_t cov_tiles = ((const uint32_t *)A->menu_buf.contents)[best_s];
      if (A->menu_hyst.update(cov_tiles)) {
        BLOG("Frame generation %s (UI covers %u%% of the screen, %u/1024 tiles)",
             A->menu_hyst.paused ? "paused for fullscreen UI/menu: real frames shown"
                                 : "resumed after UI/menu closed",
             A->menu_hyst.coverage_percent(), cov_tiles);
      }
    }
    S->fg_menu_paused = A->menu_hyst.paused;
    if (A->menu_hyst.paused) {
      A->wait_idle();
      A->have_history = false;
      A->prev_real_ok = false;
      std::lock_guard<QueueMutex> mg(q->lock);
      const unsigned mslot = A->menu_next_slot;
      A->menu_next_slot = (mslot + 1) & 3u;
      if (A->menu_done[mslot] == 0 || q->timeline.signaledValue >= A->menu_done[mslot]) {
        AnrConvert mconv = {uw, uh, rw, rh, enc_bits, depth_rev ? 1u : 0u, 203.f, ui_mode, noise_floor,
                            aw, ah, 0.f, 0u, 1.f, clean_nits, 0.5f, 1.f, 1.f, mslot};
        memcpy(A->constants[mslot].contents, &mconv, sizeof(mconv));
        ((uint32_t *)A->menu_buf.contents)[mslot] = 0u;
        id<MTL4CommandAllocator> ma = q->acquire_allocator();
        id<MTL4CommandBuffer> mcb = [d->mtl newCommandBuffer];
        [mcb beginCommandBufferWithAllocator:ma];
        id<MTL4ComputeCommandEncoder> mce = [mcb computeCommandEncoder];
        [mce barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
        id<MTL4ArgumentTable> mat = A->menu_args[mslot];
        [mat setTexture:src.gpuResourceID atIndex:0];
        [mat setTexture:clean_src.gpuResourceID atIndex:1];
        [mat setAddress:A->menu_buf.gpuAddress atIndex:0];
        [mat setAddress:A->constants[mslot].gpuAddress atIndex:1];
        [mce setComputePipelineState:A->pso_menu_detect];
        [mce setArgumentTable:mat];
        [mce dispatchThreadgroups:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [mce endEncoding];
        [mcb endCommandBuffer];
        id<MTL4CommandBuffer> mcbs[] = {mcb};
        [q->mtl commit:mcbs count:1 options:commit_options(q)];
        q->submits++;
        [q->mtl signalEvent:q->timeline value:q->submits];
        q->release_allocator(ma, q->submits);
        A->menu_done[mslot] = q->submits;
        A->menu_seq[mslot] = ++A->menu_next_seq;
      }
      return false;
    }
  } else {
    A->menu_hyst.reset();
    S->fg_menu_paused = false;
  }

  const unsigned phase_cnt = (unsigned)(eff_mult - 1);

  {
    bool need_commit = false;
    auto mk_lazy = [&](MTLPixelFormat fmt, uint32_t tw, uint32_t th, MTLTextureUsage usage) -> id<MTLTexture> {
      MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:tw height:th mipmapped:NO];
      td.storageMode = MTLStorageModePrivate;
      td.usage = MTLTextureUsageShaderRead | usage;
      id<MTLTexture> t = [d->mtl newTextureWithDescriptor:td];
      if (t) { d->add(t); need_commit = true; }
      return t;
    };
    if (!dxm_direct_mv && !A->motion) {
      A->motion = mk_lazy(MTLPixelFormatRG16Float, aw, ah, MTLTextureUsageShaderWrite);
      if (!A->motion) return false;
    }
    if (!direct_export && !A->generated) {
      A->generated = mk_lazy(A->int_fmt, aw, ah, MTLTextureUsageShaderWrite);
      if (!A->generated) return false;
    }
    for (unsigned k = 1; k < phase_cnt; ++k) {
      for (int s = 0; s < 2; ++s) {
        if (!A->out[s][k]) {
          A->out[s][k] = mk_lazy(A->out_fmt, uw, uh, MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget);
          if (!A->out[s][k]) return false;
        }
      }
    }
    if (need_commit) d->commit_residency();
  }

  const unsigned set_idx = A->next_set;
  const bool async_present = live_value("D3D12MTL_ANR_ASYNC_PRESENT", 1.0) > 0.0;
  const int ll_mode = pacing_effective_low_latency(S);

  if (S->layer && S->layer.maximumDrawableCount < 3) S->layer.maximumDrawableCount = 3;

  const int env_fg_q = (int)live_value("D3D12MTL_FG_QUEUE_DEPTH", -1.0);
  const int target_depth = (env_fg_q >= 1) ? std::clamp(env_fg_q, 1, 2) : (ll_mode >= 1 ? 1 : 2);
  double this_backlog = 0.0;
  if (!do_prime && async_present) {
    const double tw0 = CACurrentMediaTime();
    bool acquired = false;
    {
      std::unique_lock<std::mutex> il(A->pacer_shared->inflight_mtx);
      for (int attempt = 0; attempt < 6; attempt++) {
        if (A->pacer_shared->inflight_jobs < target_depth) {
          A->pacer_shared->inflight_jobs++;
          acquired = true;
          break;
        }
        if (!present_fg_allowed() || A->shutting_down.load(std::memory_order_acquire) ||
            S->fg_shutting_down.load(std::memory_order_acquire))
          break;
        A->pacer_shared->inflight_cv.wait_for(il, std::chrono::milliseconds(100), [&] {
          return A->pacer_shared->inflight_jobs < target_depth ||
                 A->shutting_down.load(std::memory_order_acquire) ||
                 S->fg_shutting_down.load(std::memory_order_acquire);
        });
      }
    }
    if (!acquired) {
      this_backlog = CACurrentMediaTime() - tw0;
      S->fg_wait_backlog += this_backlog;
      S->fg_prev_backlog = this_backlog;
      A->have_history = false;
      return false;
    }
    const uint64_t need_ev = A->set_free_at[set_idx].load();
    if (need_ev && A->pq_ev.signaledValue < need_ev)
      [A->pq_ev waitUntilSignaledValue:need_ev timeoutMS:300];
    this_backlog = CACurrentMediaTime() - tw0;
    S->fg_wait_backlog += this_backlog;
  }
  S->fg_prev_backlog = this_backlog;
  S->present_hold_s += this_backlog;

  const double tl0 = CACurrentMediaTime();
  std::unique_lock<QueueMutex> g(q->lock);
  const unsigned slot = A->next_slot;
  A->next_slot = (slot + 1) & 3u;
  if (A->slot_done[slot] && q->timeline.signaledValue < A->slot_done[slot])
    [q->timeline waitUntilSignaledValue:A->slot_done[slot] timeoutMS:1000];
  const double gpu_slot_wait = CACurrentMediaTime() - tl0;
  S->fg_wait_gpu += gpu_slot_wait;
  S->present_hold_s += gpu_slot_wait;

  if (A->swap_pending) {
    if (use_next) A->dxm_rt->swap_history();
    else A->rt->swap_history();
    A->swap_pending = false;
  }
  if (use_next) A->dxm_rt->set_frame_slot(slot);
  else A->rt->set_frame_slot(slot);

  const float eff_mv_sx = p.mv_scale_x * (float)aw / (float)std::max(1u, rw);
  const float eff_mv_sy = p.mv_scale_y * (float)ah / (float)std::max(1u, rh);
  const float out_mv_sx = p.mv_scale_x * (float)uw / (float)std::max(1u, rw);
  const float out_mv_sy = p.mv_scale_y * (float)uh / (float)std::max(1u, rh);
  const float anr_sharp = anr_scaled ? (float)std::clamp(live_value("D3D12MTL_ANR_SHARP", 2.0), 0.0, 4.0) : 0.f;
  const bool can_use_prev_real = A->prev_real_ok && async_present;
  const uint32_t conv_flags = (tracking ? 1u : 0u) | (guards ? 2u : 0u) | (detail_restore ? 4u : 0u) |
                              (can_use_prev_real ? 8u : 0u) | (use_next ? 16u : 0u);
  const double phases[3] = {
      eff_mult == 4 ? 0.25 : (eff_mult == 3 ? (1.0 / 3.0) : 0.5),
      eff_mult == 4 ? 0.50 : (2.0 / 3.0),
      0.75,
  };
  AnrConvert conv = {uw, uh, rw, rh, enc_bits, depth_rev ? 1u : 0u, 203.f, ui_mode, noise_floor, aw, ah, anr_sharp,
                     conv_flags, 1.f / std::max(std::fabs(p.mv_scale_x), 1.e-6f), clean_nits,
                     (float)phases[0], out_mv_sx, out_mv_sy, slot};
  memcpy(A->constants[slot].contents, &conv, sizeof(conv));
  for (unsigned k = 0; k < 3u; ++k) {
    AnrConvert pconv = conv;
    pconv.phase = (float)phases[k];
    memcpy((uint8_t *)A->constants[slot].contents + (size_t)(k + 1u) * 128u, &pconv, sizeof(pconv));
  }
  uint8_t hard_frame[204];
  if (!use_next)
    pack_anr_frame_constants(aw, ah, rw, rh, p.mv_scale_x, p.mv_scale_y, jx, jy, near_p, far_p, depth_rev, !do_prime, hard_frame);

  auto submit = [&](id<MTL4CommandBuffer> cb, id<MTL4CommandAllocator> alloc, id<CAMetalDrawable> drawable, double after) {
    [cb endCommandBuffer];
    if (drawable) [q->mtl waitForDrawable:drawable];
    id<MTL4CommandBuffer> cbs[] = {cb};
    [q->mtl commit:cbs count:1 options:commit_options(q)];
    if (drawable) {
      [q->mtl signalDrawable:drawable];
      if (after > 0) [drawable presentAfterMinimumDuration:after];
      else [drawable present];
    }
    q->submits++;
    [q->mtl signalEvent:q->timeline value:q->submits];
    q->release_allocator(alloc, q->submits);
  };

  const MTLSize h_groups = MTLSizeMake((uw + 15) / 16, (uh + 15) / 16, 1);
  const MTLSize n_groups = MTLSizeMake((aw + 15) / 16, (ah + 15) / 16, 1);
  const MTLSize h_threads = MTLSizeMake(16, 16, 1);
  const bool record_menu = menu_detect_on && (A->menu_done[slot] == 0 || q->timeline.signaledValue >= A->menu_done[slot]);
  auto dispatch_menu_in_enc = [&](id<MTL4ComputeCommandEncoder> enc) {
    if (!record_menu) return;
    ((uint32_t *)A->menu_buf.contents)[slot] = 0u;
    id<MTL4ArgumentTable> mat = A->menu_args[slot];
    [mat setTexture:src.gpuResourceID atIndex:0];
    [mat setTexture:clean_src.gpuResourceID atIndex:1];
    [mat setAddress:A->menu_buf.gpuAddress atIndex:0];
    [mat setAddress:A->constants[slot].gpuAddress atIndex:1];
    [enc setComputePipelineState:A->pso_menu_detect];
    [enc setArgumentTable:mat];
    [enc dispatchThreadgroups:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
  };

  anr::FrameExtras extras;
  if (use_next) {
    extras.import = ^(id encoder) {
      auto enc = (id<MTL4ComputeCommandEncoder>)encoder;
      id<MTLTexture> dst_c = A->dxm_rt->current_color();
      id<MTLTexture> dst_d = A->dxm_rt->current_depth();
      if (dxm_direct_mv && dxm_blit_c && dxm_blit_d) {
        [enc copyFromTexture:clean_src toTexture:dst_c];
        [enc copyFromTexture:depth toTexture:dst_d];
      } else if (dxm_direct_mv && dxm_blit_c) {
        [enc copyFromTexture:clean_src toTexture:dst_c];
        id<MTL4ArgumentTable> args = A->import_args[slot];
        [args setAddress:A->constants[slot].gpuAddress atIndex:0];
        [args setTexture:depth.gpuResourceID atIndex:0];
        [args setTexture:dst_d.gpuResourceID atIndex:1];
        [enc setComputePipelineState:A->pso_import_d];
        [enc setArgumentTable:args];
        [enc dispatchThreadgroups:n_groups threadsPerThreadgroup:h_threads];
      } else if (dxm_direct_mv) {
        id<MTL4ArgumentTable> args = A->import_args[slot];
        [args setAddress:A->constants[slot].gpuAddress atIndex:0];
        [args setTexture:clean_src.gpuResourceID atIndex:0];
        [args setTexture:depth.gpuResourceID atIndex:1];
        [args setTexture:dst_c.gpuResourceID atIndex:2];
        [args setTexture:dst_d.gpuResourceID atIndex:3];
        [enc setComputePipelineState:A->pso_import_cd];
        [enc setArgumentTable:args];
        [enc dispatchThreadgroups:n_groups threadsPerThreadgroup:h_threads];
      } else {
        id<MTL4ArgumentTable> args = A->import_args[slot];
        [args setAddress:A->constants[slot].gpuAddress atIndex:0];
        id<MTLTexture> texs[6] = {clean_src, depth, motion, dst_c, dst_d, A->motion};
        for (unsigned i = 0; i < 6; i++) [args setTexture:texs[i].gpuResourceID atIndex:i];
        [enc setComputePipelineState:A->pso_import];
        [enc setArgumentTable:args];
        [enc dispatchThreadgroups:n_groups threadsPerThreadgroup:h_threads];
      }
      dispatch_menu_in_enc(enc);
    };
  } else if (!direct_import || record_menu) {
    extras.import = ^(id encoder) {
      auto enc = (id<MTL4ComputeCommandEncoder>)encoder;
      if (!direct_import) {
        id<MTL4ArgumentTable> args = A->import_args[slot];
        [args setAddress:A->constants[slot].gpuAddress atIndex:0];
        id<MTLTexture> texs[6] = {clean_src, depth, motion, A->color, A->depth, A->motion};
        for (unsigned i = 0; i < 6; i++) [args setTexture:texs[i].gpuResourceID atIndex:i];
        [enc setComputePipelineState:dm_only_import ? A->pso_import_dm : A->pso_import];
        [enc setArgumentTable:args];
        [enc dispatchThreadgroups:n_groups threadsPerThreadgroup:h_threads];
      }
      dispatch_menu_in_enc(enc);
    };
  }
  if (!direct_export) {
    extras.exportPhase = ^(id encoder, unsigned phase) {
      auto enc = (id<MTL4ComputeCommandEncoder>)encoder;
      const unsigned pidx = std::min(phase, 2u);
      id<MTL4ArgumentTable> args = A->export_args[slot][pidx];
      [args setAddress:A->constants[slot].gpuAddress + (size_t)(pidx + 1u) * 128u atIndex:0];
      id<MTLTexture> dst = A->out[set_idx][pidx];
      id<MTLTexture> trk_d = use_next ? A->dxm_rt->current_depth() : A->depth;
      id<MTLTexture> trk_m = A->motion ?: motion;
      id<MTLTexture> ph_m = (use_next && A->dxm_rt->phase_motion()) ? A->dxm_rt->phase_motion() : trk_m;
      id<MTLTexture> prev_c = can_use_prev_real ? A->real_copy[set_idx ^ 1u] : clean_src;
      id<MTLTexture> texs[8] = {A->generated, dst, clean_src, ui_src ?: clean_src, prev_c, trk_d, trk_m, ph_m};
      for (unsigned i = 0; i < 8; i++) [args setTexture:texs[i].gpuResourceID atIndex:i];
      [enc setComputePipelineState:A->pso_export];
      [enc setArgumentTable:args];
      [enc dispatchThreadgroups:h_groups threadsPerThreadgroup:h_threads];
    };
  }

  id<MTLTexture> pair_c = (direct_import || dm_only_import) ? clean_src : A->color;
  id<MTLTexture> pair_d = direct_import ? depth : A->depth;
  id<MTLTexture> pair_m = direct_import ? motion : A->motion;
  id<MTLTexture> dxm_mv = dxm_direct_mv ? motion : A->motion;
  const uint32_t dxm_mv_w = dxm_direct_mv ? mv_w : 0u;
  const uint32_t dxm_mv_h = dxm_direct_mv ? mv_h : 0u;

  if (do_prime) {
    id<MTL4CommandAllocator> alloc0 = q->acquire_allocator();
    id<MTL4CommandBuffer> cb0 = [d->mtl newCommandBuffer];
    [cb0 beginCommandBufferWithAllocator:alloc0];
    std::string err;
    bool ok = false;
    if (use_next) {
      A->dxm_rt->reset_history();
      ok = A->dxm_rt->encode_frame(cb0, dxm_mv, eff_mv_sx, eff_mv_sy, depth_rev,
                                   dxm_hud_lock, 0.004f, nullptr, nullptr, 0, err, extras,
                                   dxm_mv_w, dxm_mv_h, dxm_scene_cut, detail_restore);
    } else {
      ok = A->rt->reset_history(cb0, true, err) &&
           A->rt->encode_frame(cb0, pair_c, pair_d, pair_m, hard_frame, sizeof(hard_frame), nullptr, nullptr, 0, err, extras);
    }
    submit(cb0, alloc0, nil, 0);
    A->slot_done[slot] = q->submits;
    if (record_menu) {
      A->menu_done[slot] = q->submits;
      A->menu_seq[slot] = ++A->menu_next_seq;
    }
    if (!ok) {
      BERR("%s frame generation: prime failed (%s)", use_next ? "DXM-FG Next" : "ANR", err.c_str());
      A->have_history = false;
      return false;
    }
    A->have_history = true;
    A->swap_pending = true;
    A->prev_real_ok = false;
    *primed = true;
    return false;
  }

  id<MTLTexture> targets[3] = {
      direct_export ? A->out[set_idx][0] : A->generated,
      (phase_cnt > 1u) ? (direct_export ? A->out[set_idx][1] : A->generated) : nil,
      (phase_cnt > 2u) ? (direct_export ? A->out[set_idx][2] : A->generated) : nil,
  };

  if (async_present) {
    A->next_set = (set_idx + 1) & 1u;
    id<MTL4CommandAllocator> alloc1 = q->acquire_allocator();
    id<MTL4CommandBuffer> cb1 = [d->mtl newCommandBuffer];
    [cb1 beginCommandBufferWithAllocator:alloc1];

    extras.retire = ^(id encoder) {
      [(id<MTL4ComputeCommandEncoder>)encoder copyFromTexture:src toTexture:A->real_copy[set_idx]];
    };
    std::string err;
    const bool ok = use_next
        ? A->dxm_rt->encode_frame(cb1, dxm_mv, eff_mv_sx, eff_mv_sy, depth_rev,
                                  dxm_hud_lock, 0.004f, phases, targets, phase_cnt, err, extras,
                                  dxm_mv_w, dxm_mv_h, dxm_scene_cut, detail_restore)
        : A->rt->encode_frame(cb1, pair_c, pair_d, pair_m, hard_frame, sizeof(hard_frame), phases, targets, phase_cnt, err, extras);
    if (!ok) {
      BERR("%s frame generation: encode failed (%s); resetting history", use_next ? "DXM-FG Next" : "ANR", err.c_str());
      submit(cb1, alloc1, nil, 0);
      A->slot_done[slot] = q->submits;
      A->have_history = false;
      {
        std::lock_guard<std::mutex> il(A->pacer_shared->inflight_mtx);
        if (A->pacer_shared->inflight_jobs > 0) A->pacer_shared->inflight_jobs--;
      }
      A->pacer_shared->inflight_cv.notify_all();
      return false;
    }
    submit(cb1, alloc1, nil, 0);
    const uint64_t ready_val = q->submits;
    A->slot_done[slot] = ready_val;
    if (record_menu) {
      A->menu_done[slot] = ready_val;
      A->menu_seq[slot] = ++A->menu_next_seq;
    }
    A->prev_real_ok = true;
    A->have_history = true;
    A->swap_pending = true;
    S->fg_generated += phase_cnt;
    S->presents++;
    const uint64_t cur_present = S->presents;

    if (const char *dir = getenv("D3D12MTL_SCREENSHOT_DIR")) {
      std::string trig = std::string(dir) + "/shot";
      bool full = access(trig.c_str(), F_OK) == 0;
      if (full) unlink(trig.c_str());
      if (full || cur_present % 300 == 299) {
        uint32_t bpr_real = (uint32_t)(src.width * bytes_per_pixel(src.pixelFormat));
        uint32_t bpr_gen = (uint32_t)(A->out[set_idx][0].width * bytes_per_pixel(A->out[set_idx][0].pixelFormat));
        if (bpr_real && bpr_gen) {
          id<MTLBuffer> b_real = [d->mtl newBufferWithLength:(NSUInteger)bpr_real * src.height options:MTLResourceStorageModeShared];
          id<MTLBuffer> b_gen[3] = {};
          d->add(b_real);
          for (unsigned k = 0; k < phase_cnt; k++) {
            b_gen[k] = [d->mtl newBufferWithLength:(NSUInteger)bpr_gen * uh options:MTLResourceStorageModeShared];
            d->add(b_gen[k]);
          }
          d->commit_residency();
          id<MTL4CommandAllocator> alloc_s = q->acquire_allocator();
          id<MTL4CommandBuffer> cb_s = [d->mtl newCommandBuffer];
          [cb_s beginCommandBufferWithAllocator:alloc_s];
          id<MTL4ComputeCommandEncoder> ce = [cb_s computeCommandEncoder];
          [ce barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
          [ce copyFromTexture:A->real_copy[set_idx] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(uw, uh, 1) toBuffer:b_real destinationOffset:0
          destinationBytesPerRow:bpr_real destinationBytesPerImage:(NSUInteger)bpr_real * uh];
          for (unsigned k = 0; k < phase_cnt; k++) {
            [ce copyFromTexture:A->out[set_idx][k] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                     sourceSize:MTLSizeMake(uw, uh, 1) toBuffer:b_gen[k] destinationOffset:0
            destinationBytesPerRow:bpr_gen destinationBytesPerImage:(NSUInteger)bpr_gen * uh];
          }
          [ce endEncoding];
          submit(cb_s, alloc_s, nil, 0);
          [q->timeline waitUntilSignaledValue:q->submits timeoutMS:5000];
          const char *sub_names[3] = {"/gen", "/gen2", "/gen3"};
          for (unsigned k = 0; k < phase_cnt; k++) {
            std::string gdir = std::string(dir) + sub_names[k];
            mkdir(gdir.c_str(), 0755);
            write_screenshot(gdir.c_str(), cur_present, b_gen[k], A->out[set_idx][k].pixelFormat, uw, uh, bpr_gen, full ? 1 : 4);
            d->remove(b_gen[k]);
          }
          write_screenshot(dir, cur_present, b_real, src.pixelFormat, uw, uh, bpr_real, full ? 1 : 4);
          d->remove(b_real);
        }
      }
    }

    const double eff_period = S->fg_period > 0 ? S->fg_period : (p.frame_time_ms > 0 ? p.frame_time_ms / 1000.0 : 1.0 / 60.0);
    const double disp_hz = present_display_refresh_hz(S);
    const bool pace_log_on = live_value("D3D12MTL_PACE_LOG", 0) > 0;
    id<MTLSharedEvent> game_tl = q->timeline;
    id<MTLRenderPipelineState> rpso = (S->hdr10_active && S->pso_pq_edr) ? S->pso_pq_edr : S->pso;
    const bool probing = S->probe != nil;
    g.unlock();

    fg_count_and_log(S, (uint32_t)eff_mult,
                     use_next ? (eff_mult == 4 ? "DXM-FG 4x" : eff_mult == 3 ? "DXM-FG 3x" : "DXM-FG 2x")
                              : (eff_mult == 4 ? "ANR 4x" : eff_mult == 3 ? "ANR 3x" : "ANR 2x"));

    auto ps_ref = A->pacer_shared;
    auto ll_scan_ref = S->ll_scanout_ms;
    auto ll_tot_ref = S->ll_total_ms;
    const double t_submit = CACurrentMediaTime();
    const double t_input = (S->last_frame_input_t > 0.0 && S->last_frame_input_t <= t_submit) ? S->last_frame_input_t : t_submit;
    A->pending_jobs.fetch_add(1, std::memory_order_acq_rel);
    dispatch_async(A->worker, ^{
      const int rem_pending = std::max(0, A->pending_jobs.fetch_sub(1, std::memory_order_acq_rel) - 1);
      auto pq_alloc = [&]() -> id<MTL4CommandAllocator> {
        const uint64_t done = A->pq_ev.signaledValue;
        for (auto &a : A->pq_allocs)
          if (a.second <= done) { a.first = recycle_allocator(d->mtl, a.first); a.second = UINT64_MAX; return a.first; }
        id<MTL4CommandAllocator> a = [d->mtl newCommandAllocator];
        A->pq_allocs.push_back({a, UINT64_MAX});
        return a;
      };
      auto pq_blit_present = [&](id<MTLTexture> tex, id<MTL4ArgumentTable> arg_tbl, double after, bool is_real) {
        id<CAMetalDrawable> drw = nil;
        if (!A->shutting_down.load(std::memory_order_acquire) &&
            !S->fg_shutting_down.load(std::memory_order_acquire) &&
            (present_app_active() || probing)) {
          const double td0 = CACurrentMediaTime();
          drw = [S->layer nextDrawable];
          S->fg_wait_drawable += CACurrentMediaTime() - td0;
        }
        if (!drw) {
          if (A->shutting_down.load(std::memory_order_acquire) || S->fg_shutting_down.load(std::memory_order_acquire))
            return A->pq_val;
          const uint64_t sig = ++A->pq_val;
          [A->pq signalEvent:A->pq_ev value:sig];
          return sig;
        }
        id<MTL4CommandAllocator> pa = pq_alloc();
        id<MTL4CommandBuffer> pcb = [d->mtl newCommandBuffer];
        [pcb beginCommandBufferWithAllocator:pa];
        if (id<MTLResidencySet> rs = S->layer.residencySet) [pcb useResidencySet:rs];
        if (S->up_active) {
          tex = upscale_encode(S, q, pcb, tex);
          id<MTL4ComputeCommandEncoder> be = [pcb computeCommandEncoder];
          [be barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageFragment visibilityOptions:MTL4VisibilityOptionDevice];
          [be endEncoding];
        }
        bool need_clear = false;
        id<MTLBuffer> hdr_buf = A->present_hdr[set_idx] ? A->present_hdr[set_idx] : S->hdr_params;
        MTLViewport vp = present_prepare_pass(S, (uint32_t)tex.width, (uint32_t)tex.height,
                                              (uint32_t)drw.texture.width, (uint32_t)drw.texture.height,
                                              drw.texture.pixelFormat, &need_clear, hdr_buf);
        MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
        pass.colorAttachments[0].texture = drw.texture;
        pass.colorAttachments[0].loadAction = need_clear ? MTLLoadActionClear : MTLLoadActionDontCare;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTL4RenderCommandEncoder> renc = [pcb renderCommandEncoderWithDescriptor:pass];
        [renc barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageFragment visibilityOptions:MTL4VisibilityOptionDevice];
        [renc setRenderPipelineState:rpso];
        [arg_tbl setTexture:tex.gpuResourceID atIndex:0];
        if (id<MTLTexture> lt = present_lut_texture(S)) [arg_tbl setTexture:lt.gpuResourceID atIndex:1];
        if (hdr_buf) [arg_tbl setAddress:hdr_buf.gpuAddress atIndex:0];
        [renc setArgumentTable:arg_tbl atStages:MTLRenderStageFragment];
        [renc setViewport:vp];
        [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        draw_fg_osd(d, renc, drw.texture.pixelFormat, (uint32_t)drw.texture.width, (uint32_t)drw.texture.height);
        [renc endEncoding];
        [pcb endCommandBuffer];
        [A->pq waitForDrawable:drw];
        id<MTL4CommandBuffer> pcbs[] = {pcb};
        [A->pq commit:pcbs count:1];
        [A->pq signalDrawable:drw];

        attach_fg_presented_handler(drw, ps_ref, pace_log_on, is_real, t_submit, t_input, ll_scan_ref, ll_tot_ref);
        if (after > 0.0005 && (present_fg_allowed() || probing)) [drw presentAfterMinimumDuration:after];
        else [drw present];
        const uint64_t sig = ++A->pq_val;
        [A->pq signalEvent:A->pq_ev value:sig];
        for (auto &a : A->pq_allocs)
          if (a.first == pa) a.second = sig;
        return sig;
      };

      if (A->shutting_down.load(std::memory_order_acquire) || S->fg_shutting_down.load(std::memory_order_acquire)) {
        A->set_free_at[set_idx] = A->pq_val;
        {
          std::lock_guard<std::mutex> il(ps_ref->inflight_mtx);
          if (ps_ref->inflight_jobs > 0) ps_ref->inflight_jobs--;
        }
        ps_ref->inflight_cv.notify_all();
        return;
      }

      [A->pq waitForEvent:game_tl value:ready_val];
      double steps[4] = {};
      {
        std::lock_guard<std::mutex> pg(ps_ref->lock);
        ps_ref->worker_pacer.set_refresh_hz(disp_hz);
        ps_ref->worker_pacer.plan_frame_steps(eff_period, eff_mult, this_backlog, rem_pending, steps, ll_mode);
      }
      pq_blit_present(A->out[set_idx][0], A->present_args[set_idx][0], steps[0], false);
      for (unsigned k = 1; k < phase_cnt; k++)
        pq_blit_present(A->out[set_idx][k], A->present_args[set_idx][k], steps[k], false);
      A->set_free_at[set_idx] = pq_blit_present(A->real_copy[set_idx], A->present_args[set_idx][3], steps[phase_cnt], true);
      {
        std::lock_guard<std::mutex> il(ps_ref->inflight_mtx);
        if (ps_ref->inflight_jobs > 0) ps_ref->inflight_jobs--;
      }
      ps_ref->inflight_cv.notify_all();
    });
    return true;
  }

  A->prev_real_ok = false;
  const double t_gen0 = CACurrentMediaTime();
  id<CAMetalDrawable> gen0 = [S->layer nextDrawable];
  const double w_gen0 = CACurrentMediaTime() - t_gen0;
  S->fg_wait_drawable += w_gen0;
  if (w_gen0 > 0.00015) S->present_hold_s += (w_gen0 - 0.00015);
  if (!gen0) return false;

  id<MTL4CommandAllocator> alloc1 = q->acquire_allocator();
  id<MTL4CommandBuffer> cb1 = [d->mtl newCommandBuffer];
  [cb1 beginCommandBufferWithAllocator:alloc1];
  if (id<MTLResidencySet> rs = S->layer.residencySet) [cb1 useResidencySet:rs];
  std::string err;
  const bool ok = use_next
      ? A->dxm_rt->encode_frame(cb1, dxm_mv, eff_mv_sx, eff_mv_sy, depth_rev,
                                dxm_hud_lock, 0.004f, phases, targets, phase_cnt, err, extras,
                                dxm_mv_w, dxm_mv_h, dxm_scene_cut, detail_restore)
      : A->rt->encode_frame(cb1, pair_c, pair_d, pair_m, hard_frame, sizeof(hard_frame), phases, targets, phase_cnt, err, extras);
  if (!ok) {
    BERR("%s frame generation: encode failed (%s); resetting history", use_next ? "DXM-FG Next" : "ANR", err.c_str());
    submit(cb1, alloc1, nil, 0);
    A->slot_done[slot] = q->submits;
    A->have_history = false;
    return false;
  }
  blit_to_drawable(S, cb1, A->out[set_idx][0], gen0);
  submit(cb1, alloc1, gen0, 0);
  A->slot_done[slot] = q->submits;
  if (record_menu) {
    A->menu_done[slot] = q->submits;
    A->menu_seq[slot] = ++A->menu_next_seq;
  }
  A->have_history = true;
  A->swap_pending = true;
  S->fg_generated++;

  const double eff_period = S->fg_period > 0 ? S->fg_period : (p.frame_time_ms > 0 ? p.frame_time_ms / 1000.0 : 1.0 / 60.0);
  const double step = std::clamp(eff_period / (double)eff_mult, 1.0 / 360.0, 0.05);
  for (unsigned k = 1; k < phase_cnt; k++) {
    const double t_gk = CACurrentMediaTime();
    id<CAMetalDrawable> gk = [S->layer nextDrawable];
    S->fg_wait_drawable += CACurrentMediaTime() - t_gk;
    if (gk) {
      id<MTL4CommandAllocator> alloc_mid = q->acquire_allocator();
      id<MTL4CommandBuffer> cb_mid = [d->mtl newCommandBuffer];
      [cb_mid beginCommandBufferWithAllocator:alloc_mid];
      if (id<MTLResidencySet> rs = S->layer.residencySet) [cb_mid useResidencySet:rs];
      blit_to_drawable(S, cb_mid, A->out[set_idx][k], gk);
      submit(cb_mid, alloc_mid, gk, step);
      S->fg_generated++;
    }
  }
  const double t_real0 = CACurrentMediaTime();
  id<CAMetalDrawable> real = [S->layer nextDrawable];
  S->fg_wait_drawable += CACurrentMediaTime() - t_real0;
  if (real) {
    id<MTL4CommandAllocator> alloc2 = q->acquire_allocator();
    id<MTL4CommandBuffer> cb2 = [d->mtl newCommandBuffer];
    [cb2 beginCommandBufferWithAllocator:alloc2];
    if (id<MTLResidencySet> rs = S->layer.residencySet) [cb2 useResidencySet:rs];
    blit_to_drawable(S, cb2, src, real);
    submit(cb2, alloc2, real, step);
  }
  S->presents++;
  fg_count_and_log(S, (uint32_t)eff_mult,
                   use_next ? (eff_mult == 4 ? "DXM-FG 4x" : eff_mult == 3 ? "DXM-FG 3x" : "DXM-FG 2x")
                            : (eff_mult == 4 ? "ANR 4x" : eff_mult == 3 ? "ANR 3x" : "ANR 2x"));
  return true;
}

static bool fg_present(SwapChain *S, Queue *q, id<MTLTexture> src, const FgFrame &f) {
  const int eff_mode = fg_effective_mode();
  if (eff_mode < 0) {
    if (S->anr) { S->anr->wait_idle(); S->anr->have_history = false; }
    return false;
  }

  if (!S->anr) S->anr = new AnrState{};
  const double now_top = CACurrentMediaTime();
  S->fg_period = S->anr->game_pacer.record_real_arrival(now_top, S->fg_prev_backlog, f.p.frame_time_ms);
  S->fg_last = now_top;

  static const double min_fps = getenv("D3D12MTL_FG_MIN_FPS") ? atof(getenv("D3D12MTL_FG_MIN_FPS")) : 0;
  if (min_fps > 0 && S->fg_period > 0) {
    const double fps = 1.0 / S->fg_period;
    if (!S->fg_paused && fps < min_fps) {
      S->fg_paused = true;
      BLOG("Frame generation paused: %.1f real frames a second, below %.1f (D3D12MTL_FG_MIN_FPS)", fps, min_fps);
    } else if (S->fg_paused && fps > min_fps * 1.15) {
      S->fg_paused = false;
      BLOG("Frame generation resumed: %.1f real frames a second", fps);
    }
    if (S->fg_paused) {
      if (S->anr) { S->anr->wait_idle(); S->anr->have_history = false; }
      return false;
    }
  }

  if (live_value("D3D12MTL_FG_AUTO_STANDBY", 1.0) > 0.0 && live_value("D3D12MTL_FG_FORCE", 0.0) <= 0.0 &&
      S->fg_period > 0.0) {
    static std::mutex &sb_lock = *new std::mutex;
    struct StandbyState { uint32_t hi_streak = 0, lo_streak = 0; bool standby = false; };
    static auto &sb_map = *new std::unordered_map<SwapChain *, StandbyState>;
    const double disp_hz = std::max(60.0, present_display_refresh_hz(S));
    const double fps = 1.0 / S->fg_period;
    bool in_standby = false;
    {
      std::lock_guard<std::mutex> g(sb_lock);
      auto &st = sb_map[S];
      if (!st.standby) {
        if (fps >= disp_hz * 0.94) {
          if (++st.hi_streak >= 30u) {
            st.standby = true;
            st.lo_streak = 0;
            BLOG("Frame generation standby: native %.1f fps already near %.0f Hz display", fps, disp_hz);
          }
        } else {
          st.hi_streak = 0;
        }
      } else {
        if (fps < disp_hz * 0.85) {
          if (++st.lo_streak >= 8u) {
            st.standby = false;
            st.hi_streak = 0;
            BLOG("Frame generation resumed from standby: native %.1f fps", fps);
          }
        } else {
          st.lo_streak = 0;
        }
      }
      in_standby = st.standby;
    }
    if (in_standby) {
      if (S->anr) { S->anr->wait_idle(); S->anr->have_history = false; }
      return false;
    }
  }

  bool primed = false;
  if (anr_fg_present(S, q, src, f, eff_mode, &primed)) return true;
  return false;
}

static void fg_count_and_log(SwapChain *S, uint32_t mult, const char *engine) {
  S->fps_n += mult;
  const double t = CACurrentMediaTime();
  if (S->fps_t0 == 0) S->fps_t0 = t;
  if (t - S->fps_t0 < 5.0) return;
  const double real_frames = std::max(1.0, S->fps_n / (double)mult);
  BLOG("fps: %.1f%s displayed with %s frame generation (%.1f rendered; %llu generated so far); CPU waiting for drawables "
       "%.1f ms, game waiting for the frame generation thread %.1f ms, for the queue/GPU %.1f ms, in frame generation %.1f ms",
       S->fps_n / (t - S->fps_t0), live_tag().c_str(), engine, real_frames / (t - S->fps_t0), (unsigned long long)S->fg_generated,
       S->fg_wait_drawable * 1000 / real_frames, S->fg_wait_backlog * 1000 / real_frames, S->fg_wait_gpu * 1000 / real_frames,
       S->fg_cpu * 1000 / real_frames);
  S->fg_wait_drawable = 0;
  S->fg_wait_backlog = 0;
  S->fg_wait_gpu = 0;
  S->fg_cpu = 0;
  uint64_t gu, gc, gn;
  gpu_gap_stats(&gu, &gc, &gn);
  BLOG("gpu idle (game queue): %.1f ms over %.1f s in %llu gaps (%.1f ms per real frame); %.1f ms of it waiting for work the CPU "
       "committed late",
       gu / 1000.0, t - S->fps_t0, (unsigned long long)gn, gu / 1000.0 / real_frames, gc / 1000.0);
  {
    std::string pp = pass_profile_report(real_frames);
    if (!pp.empty()) BLOG("%s", pp.c_str());
  }
  S->fps_t0 = t;
  S->fps_n = 0;
}

namespace {
NSString *const kFlowSource = @R"(
#include <metal_stdlib>
using namespace metal;
struct FlowP { uint radius, has_init, enc; float lambda; };
inline float luma(float3 c) { return dot(c, float3(0.299f, 0.587f, 0.114f)); }
kernel void flow_luma(texture2d<float, access::read> src [[texture(0)]], texture2d<float, access::write> dst [[texture(1)]],
                      constant FlowP &p [[buffer(0)]], uint2 g [[thread_position_in_grid]]) {
  if (g.x >= dst.get_width() || g.y >= dst.get_height()) return;
  const uint2 hi = uint2(src.get_width() - 1, src.get_height() - 1);
  float s = 0;
  for (uint y = 0; y < 4; y++)
    for (uint x = 0; x < 4; x++) {
      float3 c = src.read(min(g * 4u + uint2(x, y), hi)).rgb;
      c = select(c, float3(0), !isfinite(c));
      if (p.enc == 0u) c = c / (1.f + c); // scRGB: tone-map before matching
      s += luma(clamp(c, 0.f, 1.f));
    }
  dst.write(float4(s / 16.f), g);
}
kernel void flow_down(texture2d<float, access::read> src [[texture(0)]], texture2d<float, access::write> dst [[texture(1)]],
                      uint2 g [[thread_position_in_grid]]) {
  if (g.x >= dst.get_width() || g.y >= dst.get_height()) return;
  const uint2 hi = uint2(src.get_width() - 1, src.get_height() - 1);
  float s = src.read(min(g * 2u, hi)).x + src.read(min(g * 2u + uint2(1, 0), hi)).x +
            src.read(min(g * 2u + uint2(0, 1), hi)).x + src.read(min(g * 2u + uint2(1, 1), hi)).x;
  dst.write(float4(s * .25f), g);
}
kernel void flow_search(texture2d<float, access::read> cur [[texture(0)]], texture2d<float, access::read> prev [[texture(1)]],
                        texture2d<float, access::read> init [[texture(2)]], texture2d<float, access::write> out [[texture(3)]],
                        constant FlowP &p [[buffer(0)]], uint2 g [[thread_position_in_grid]]) {
  const int2 sz = int2(cur.get_width(), cur.get_height());
  if (int(g.x) >= sz.x || int(g.y) >= sz.y) return;
  int2 base = int2(0);
  if (p.has_init != 0u) {
    const uint2 ih = uint2(init.get_width() - 1, init.get_height() - 1);
    base = int2(round(init.read(min(g / 2u, ih)).xy * 2.f));
  }
  float c[9];
  for (int k = 0; k < 9; k++) c[k] = cur.read(uint2(clamp(int2(g) + int2(k % 3 - 1, k / 3 - 1), int2(0), sz - 1))).x;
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
kernel void flow_fill(texture2d<float, access::write> dst [[texture(0)]], uint2 g [[thread_position_in_grid]]) {
  if (g.x < dst.get_width() && g.y < dst.get_height()) dst.write(float4(0.5f), g);
}
)";
}

struct FlowState {
  uint32_t w = 0, h = 0, enc = 0;
  id<MTLComputePipelineState> luma, down, search, fill;
  id<MTLTexture> pyr[2][3];
  id<MTLTexture> mv[3], depth;
  id<MTL4ArgumentTable> args[8];
  id<MTLBuffer> params;
  int cur = 0;
  bool have_prev = false;
};

static void flow_destroy(SwapChain *S) {
  if (!S || !S->flow) return;
  FlowState *F = S->flow;
  for (auto &l : F->pyr) for (id<MTLTexture> t : l) if (t) S->device->remove(t);
  for (id<MTLTexture> t : F->mv) if (t) S->device->remove(t);
  if (F->depth) S->device->remove(F->depth);
  if (F->params) S->device->remove(F->params);
  delete F;
  S->flow = nullptr;
}

static bool flow_frame(SwapChain *S, Queue *q, id<MTLTexture> src, FgFrame *f) {
  Device *d = S->device;
  const uint32_t enc = src.pixelFormat == MTLPixelFormatRGBA16Float ? 0u : 1u;
  FlowState *F = S->flow;
  if (!F || F->w != src.width || F->h != src.height || F->enc != enc) {
    flow_destroy(S);
    F = S->flow = new FlowState;
    F->w = (uint32_t)src.width;
    F->h = (uint32_t)src.height;
    F->enc = enc;
    NSError *err = nil;
    MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
    ld.source = kFlowSource;
    id<MTLLibrary> lib = [d->compiler newLibraryWithDescriptor:ld error:&err];
    auto pso = [&](NSString *name) -> id<MTLComputePipelineState> {
      if (!lib) return nil;
      MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
      fd.library = lib;
      fd.name = name;
      MTL4ComputePipelineDescriptor *cpd = [MTL4ComputePipelineDescriptor new];
      cpd.computeFunctionDescriptor = fd;
      return [d->compiler newComputePipelineStateWithDescriptor:cpd compilerTaskOptions:nil error:&err];
    };
    F->luma = pso(@"flow_luma");
    F->down = pso(@"flow_down");
    F->search = pso(@"flow_search");
    F->fill = pso(@"flow_fill");
    auto tex = [&](MTLPixelFormat fmt, uint32_t w, uint32_t h) -> id<MTLTexture> {
      MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:std::max(1u, w)
                                                                                   height:std::max(1u, h) mipmapped:NO];
      td.storageMode = MTLStorageModePrivate;
      td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
      id<MTLTexture> t = [d->mtl newTextureWithDescriptor:td];
      if (t) d->add(t);
      return t;
    };
    bool ok = F->luma && F->down && F->search && F->fill;
    for (int l = 0; l < 3; l++) {
      const uint32_t w = (F->w + (4u << l) - 1) / (4u << l), h = (F->h + (4u << l) - 1) / (4u << l);
      for (int i = 0; i < 2; i++) ok &= (F->pyr[i][l] = tex(MTLPixelFormatR16Float, w, h)) != nil;
      ok &= (F->mv[l] = tex(MTLPixelFormatRG16Float, w, h)) != nil;
    }
    ok &= (F->depth = tex(MTLPixelFormatR32Float, (uint32_t)F->mv[0].width, (uint32_t)F->mv[0].height)) != nil;
    F->params = [d->mtl newBufferWithLength:4 * 16 options:MTLResourceStorageModeShared];
    if (F->params) d->add(F->params);
    MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
    atd.maxBufferBindCount = 1;
    atd.maxTextureBindCount = 4;
    for (auto &a : F->args) ok &= (a = [d->mtl newArgumentTableWithDescriptor:atd error:&err]) != nil;
    BLOG("frame generation without the game's motion (D3D12MTL_FG_FORCE): motion estimated at %lux%lu: %s",
         (unsigned long)(F->mv[0] ? F->mv[0].width : 0), (unsigned long)(F->mv[0] ? F->mv[0].height : 0), ok && F->params ? "ok" : "FAILED");
    if (!ok || !F->params) { flow_destroy(S); return false; }
    d->commit_residency();
  }

  struct FlowP { uint32_t radius, has_init, enc; float lambda; };
  FlowP *pp = (FlowP *)F->params.contents;
  pp[0] = {0, 0, enc, 0};
  pp[1] = {4, 0, enc, 0.004f};
  pp[2] = {2, 1, enc, 0.004f};
  pp[3] = {2, 1, enc, 0.004f};
  const int c = F->cur, pv = c ^ 1;
  auto groups = [](id<MTLTexture> t) { return MTLSizeMake((t.width + 15) / 16, (t.height + 15) / 16, 1); };
  const MTLSize tg = MTLSizeMake(16, 16, 1);
  std::lock_guard<QueueMutex> g(q->lock);
  id<MTL4CommandAllocator> alloc = q->acquire_allocator();
  id<MTL4CommandBuffer> cb = [d->mtl newCommandBuffer];
  [cb beginCommandBufferWithAllocator:alloc];
  id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];

  [ce barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
  auto step = [&](int ai, id<MTLComputePipelineState> pso, std::initializer_list<id<MTLTexture>> ts, int pslot, id<MTLTexture> grid) {
    id<MTL4ArgumentTable> a = F->args[ai];
    unsigned i = 0;
    for (id<MTLTexture> t : ts) [a setTexture:t.gpuResourceID atIndex:i++];
    if (pslot >= 0) [a setAddress:F->params.gpuAddress + 16 * pslot atIndex:0];
    [ce setComputePipelineState:pso];
    [ce setArgumentTable:a];
    [ce dispatchThreadgroups:groups(grid) threadsPerThreadgroup:tg];
    [ce barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
  };
  if (!F->have_prev) step(0, F->fill, {F->depth}, -1, F->depth);
  step(1, F->luma, {src, F->pyr[c][0]}, 0, F->pyr[c][0]);
  step(2, F->down, {F->pyr[c][0], F->pyr[c][1]}, -1, F->pyr[c][1]);
  step(3, F->down, {F->pyr[c][1], F->pyr[c][2]}, -1, F->pyr[c][2]);
  if (F->have_prev) {
    step(4, F->search, {F->pyr[c][2], F->pyr[pv][2], F->pyr[c][2], F->mv[2]}, 1, F->mv[2]);
    step(5, F->search, {F->pyr[c][1], F->pyr[pv][1], F->mv[2], F->mv[1]}, 2, F->mv[1]);
    step(6, F->search, {F->pyr[c][0], F->pyr[pv][0], F->mv[1], F->mv[0]}, 3, F->mv[0]);
  }
  [ce endEncoding];
  [cb endCommandBuffer];
  id<MTL4CommandBuffer> cbs[] = {cb};
  [q->mtl commit:cbs count:1 options:commit_options(q)];
  q->submits++;
  [q->mtl signalEvent:q->timeline value:q->submits];
  q->release_allocator(alloc, q->submits);

  const bool first = !F->have_prev;
  F->have_prev = true;
  F->cur = pv;
  if (first) return false;
  memset(&f->p, 0, sizeof(f->p));
  f->depth = F->depth;
  f->motion = F->mv[0];
  f->hudless = nil;
  f->estimated = true;
  f->p.render_w = (uint32_t)F->mv[0].width;
  f->p.render_h = (uint32_t)F->mv[0].height;
  f->p.mv_scale_x = f->p.mv_scale_y = 1.f;
  f->p.near_plane = 0.1f;
  f->p.far_plane = 1000.f;
  f->p.flags = D3DMTL_MFX_FG_ENABLED;
  return true;
}

namespace {

struct FgCapHeader {
  uint32_t magic;
  uint32_t version;
  uint32_t burst_id;
  uint32_t frame_in_burst;
  uint32_t width;
  uint32_t height;
  uint32_t src_w;
  uint32_t src_h;
  uint32_t render_w;
  uint32_t render_h;
  uint32_t flags;
  uint32_t frame_seq;
  float mv_scale_x;
  float mv_scale_y;
  float jitter_x;
  float jitter_y;
  float near_plane;
  float far_plane;
  double wall_time;
};
static_assert(sizeof(FgCapHeader) == 80, "FgCapHeader ABI");

struct FgCapParams {
  uint32_t cap_w, cap_h;
  uint32_t src_w, src_h;
  uint32_t depth_w, depth_h;
  uint32_t mv_w, mv_h;
  float mv_mul_x, mv_mul_y;
  uint32_t enc_bits;
  uint32_t depth_rev;
  float clean_nits;
  float pad0;
};
static_assert(sizeof(FgCapParams) == 56, "FgCapParams ABI");

NSString *const kFgCapSource = @R"(
#include <metal_stdlib>
using namespace metal;
struct FgCapParams {
  uint cap_w, cap_h;
  uint src_w, src_h;
  uint depth_w, depth_h;
  uint mv_w, mv_h;
  float mv_mul_x, mv_mul_y;
  uint enc_bits;
  uint depth_rev;
  float clean_nits;
  float pad0;
};
inline float3 cap_san3(float3 c, float cap = 64000.f) {
  return select(float3(0.f), min(c, float3(cap)), c >= float3(0.f));
}
inline float4 cap_san4(float4 c, float cap = 64000.f) {
  return float4(cap_san3(c.rgb, cap), select(0.f, min(c.a, cap), c.a >= 0.f));
}
inline float3 cap_pq_encode(float3 linear, float nits) {
  float3 y = max(linear, 0.f) * (nits / 10000.f);
  float3 p = pow(clamp(y, 0.f, 1.f), float3(2610.f / 16384.f));
  return pow((3424.f / 4096.f + (2413.f / 128.f) * p) / (1.f + (2392.f / 128.f) * p), float3(2523.f / 32.f));
}
inline float3 cap_srgb_encode(float3 v) {
  return select(1.055f * pow(max(v, 0.f), float3(1.f / 2.4f)) - .055f, 12.92f * v, v <= .0031308f);
}
inline float4 cap_bilinear(texture2d<float, access::read> t, float2 pos) {
  float2 q = pos - .5f;
  float2 f = fract(q);
  int2 i = int2(floor(q));
  int2 hi = int2(int(t.get_width()) - 1, int(t.get_height()) - 1);
  float4 a = cap_san4(t.read(uint2(clamp(i, int2(0), hi))));
  float4 b = cap_san4(t.read(uint2(clamp(i + int2(1, 0), int2(0), hi))));
  float4 c = cap_san4(t.read(uint2(clamp(i + int2(0, 1), int2(0), hi))));
  float4 d = cap_san4(t.read(uint2(clamp(i + int2(1, 1), int2(0), hi))));
  return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}
inline uchar4 cap_to_u8(float3 rgb, uint enc, bool is_srgb, bool is_clean_lin, float clean_nits) {
  if (is_srgb && enc == 1u) rgb = cap_srgb_encode(rgb);
  if (is_clean_lin) rgb = cap_pq_encode(rgb, clean_nits);
  if (enc == 0u) rgb = cap_pq_encode(rgb, 203.f);
  rgb = clamp(cap_san3(rgb, 1.f), 0.f, 1.f);
  uint3 u = uint3(rgb * 255.f + 0.5f);
  return uchar4(uchar(u.x), uchar(u.y), uchar(u.z), 255u);
}

kernel void fg_cap_dm(texture2d<float, access::read> depth_in  [[texture(0)]],
                      texture2d<float, access::read> mv_in     [[texture(1)]],
                      texture2d<float, access::write> depth_out [[texture(2)]],
                      texture2d<half,  access::write> mv_out    [[texture(3)]],
                      constant FgCapParams &p [[buffer(0)]],
                      uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.cap_w || gid.y >= p.cap_h) return;
  uint2 dc = min(uint2((float2(gid) + .5f) * float2(p.depth_w, p.depth_h) / float2(p.cap_w, p.cap_h)),
                 uint2(min(p.depth_w, depth_in.get_width()) - 1u, min(p.depth_h, depth_in.get_height()) - 1u));
  float z = depth_in.read(dc).x;
  if (!isfinite(z)) z = p.depth_rev ? 0.f : 1.f;
  depth_out.write(float4(z, 0.f, 0.f, 0.f), gid);

  uint2 mc = min(uint2((float2(gid) + .5f) * float2(p.mv_w, p.mv_h) / float2(p.cap_w, p.cap_h)),
                 uint2(min(p.mv_w, mv_in.get_width()) - 1u, min(p.mv_h, mv_in.get_height()) - 1u));
  float2 mv = mv_in.read(mc).xy;
  mv = select(mv, float2(0.f), !isfinite(mv)) * float2(p.mv_mul_x, p.mv_mul_y);
  mv = clamp(mv, float2(-65000.f), float2(65000.f));
  mv_out.write(half4(half2(mv), half(0.0h), half(0.0h)), gid);
}

kernel void fg_cap_pack(texture2d<float, access::read> clean_src [[texture(0)]],
                        texture2d<float, access::read> hud_src   [[texture(1)]],
                        texture2d<float, access::read> depth_in  [[texture(2)]],
                        texture2d<float, access::read> mv_in     [[texture(3)]],
                        constant FgCapParams &p [[buffer(0)]],
                        device uchar4 *out_col  [[buffer(1)]],
                        device float  *out_dep  [[buffer(2)]],
                        device half2  *out_mv   [[buffer(3)]],
                        device uchar4 *out_hud  [[buffer(4)]],
                        uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.cap_w || gid.y >= p.cap_h) return;
  const uint idx = gid.y * p.cap_w + gid.x;
  const uint enc = p.enc_bits & 3u;
  const float2 cpos = (float2(gid) + .5f) * float2(p.src_w, p.src_h) / float2(p.cap_w, p.cap_h);
  float3 rgb = cap_bilinear(clean_src, cpos).rgb;
  out_col[idx] = cap_to_u8(rgb, enc, (p.enc_bits & 16u) != 0u, (p.enc_bits & 128u) != 0u, p.clean_nits);

  if ((p.enc_bits & 256u) != 0u) {
    float3 hrgb = cap_bilinear(hud_src, cpos).rgb;
    out_hud[idx] = cap_to_u8(hrgb, enc, (p.enc_bits & 32u) != 0u, false, p.clean_nits);
  }

  uint2 dc = min(uint2((float2(gid) + .5f) * float2(p.depth_w, p.depth_h) / float2(p.cap_w, p.cap_h)),
                 uint2(min(p.depth_w, depth_in.get_width()) - 1u, min(p.depth_h, depth_in.get_height()) - 1u));
  float z = depth_in.read(dc).x;
  if (!isfinite(z)) z = p.depth_rev ? 0.f : 1.f;
  out_dep[idx] = z;

  uint2 mc = min(uint2((float2(gid) + .5f) * float2(p.mv_w, p.mv_h) / float2(p.cap_w, p.cap_h)),
                 uint2(min(p.mv_w, mv_in.get_width()) - 1u, min(p.mv_h, mv_in.get_height()) - 1u));
  float2 mv = mv_in.read(mc).xy;
  mv = select(mv, float2(0.f), !isfinite(mv)) * float2(p.mv_mul_x, p.mv_mul_y);
  mv = clamp(mv, float2(-65000.f), float2(65000.f));
  out_mv[idx] = half2(mv);
}
)";

struct FgCapUpscaleSnap {
  id<MTLTexture> depth = nil, motion = nil;
  uint32_t render_w = 0, render_h = 0;
  float mv_scale_x = 1.f, mv_scale_y = 1.f;
  float jitter_x = 0.f, jitter_y = 0.f;
  uint32_t flags = 0;
  uint64_t seq = 0;
};

struct FgCapState {
  static constexpr uint32_t kMaxBurst = 8;
  static constexpr uint32_t kDmRing = 8;
  std::string dir;
  uint32_t cap_w = 864, cap_h = 560;
  uint32_t burst_len = 5, max_bursts = 180;
  double interval_s = 1.0;

  Device *dev = nil;
  id<MTLComputePipelineState> pso_dm = nil, pso_pack = nil;
  id<MTLTexture> dm_depth[kDmRing] = {}, dm_motion[kDmRing] = {};
  id<MTLBuffer> dm_params[kDmRing] = {};
  id<MTL4ArgumentTable> dm_args[kDmRing] = {};
  uint32_t dm_slot = 0;

  id<MTLBuffer> pack_params[kMaxBurst] = {};
  id<MTLBuffer> pack_out[kMaxBurst] = {};
  id<MTL4ArgumentTable> pack_args[kMaxBurst] = {};
  uint64_t slot_done[kMaxBurst] = {};
  FgCapHeader slot_hdr[kMaxBurst] = {};

  FgCapUpscaleSnap up_latest;
  uint64_t up_taken = 0;

  bool initialized = false;
  bool init_failed = false;
  int cur_slot = -1;
  uint32_t bursts_saved = 0;
  uint32_t frame_seq = 0;
  double last_burst_end = 0.0;
  double prev_wall = 0.0;
  std::mutex write_lock;
  std::vector<uint8_t> rgb_tmp;
};

FgCapState &fg_cap_state() {
  static auto *st = new FgCapState;
  return *st;
}

const char *fg_cap_dir_env() {
  static const char *d = []() -> const char * {
    const char *e = getenv("D3D12MTL_FG_CAPTURE_DIR");
    return (e && *e) ? e : nullptr;
  }();
  return d;
}

bool fg_cap_ensure_init(Device *d) {
  static std::mutex &init_lock = *new std::mutex;
  std::lock_guard<std::mutex> ig(init_lock);
  FgCapState &C = fg_cap_state();
  if (C.initialized && C.dev == d) return true;
  if (C.init_failed) return false;
  const char *dir = fg_cap_dir_env();
  if (!dir) return false;
  C.dir = dir;
  mkdir(dir, 0755);
  auto env_u = [](const char *k, uint32_t def, uint32_t lo, uint32_t hi) -> uint32_t {
    const char *e = getenv(k);
    if (!e || !*e) return def;
    long v = strtol(e, nullptr, 10);
    return (uint32_t)std::clamp<long>(v, (long)lo, (long)hi);
  };
  C.cap_w = env_u("D3D12MTL_FG_CAPTURE_W", 864, 64, 1920) & ~15u;
  C.cap_h = env_u("D3D12MTL_FG_CAPTURE_H", 560, 64, 1200) & ~15u;
  C.burst_len = env_u("D3D12MTL_FG_CAPTURE_BURST", 5, 2, FgCapState::kMaxBurst);
  C.max_bursts = env_u("D3D12MTL_FG_CAPTURE_MAX", 180, 1, 2000);
  C.interval_s = (double)env_u("D3D12MTL_FG_CAPTURE_INTERVAL_MS", 1000, 100, 30000) / 1000.0;

  NSError *merr = nil;
  MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
  ld.source = kFgCapSource;
  id<MTLLibrary> lib = [d->compiler newLibraryWithDescriptor:ld error:&merr];
  if (!lib) {
    BERR("fg_capture: shader compile failed: %s", merr ? merr.localizedDescription.UTF8String : "unknown");
    C.init_failed = true;
    return false;
  }
  auto mk_pso = [&](NSString *name) -> id<MTLComputePipelineState> {
    MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
    fd.library = lib;
    fd.name = name;
    MTL4ComputePipelineDescriptor *cpd = [MTL4ComputePipelineDescriptor new];
    cpd.computeFunctionDescriptor = fd;
    cpd.maxTotalThreadsPerThreadgroup = 256;
    cpd.threadGroupSizeIsMultipleOfThreadExecutionWidth = YES;
    return [d->compiler newComputePipelineStateWithDescriptor:cpd compilerTaskOptions:nil error:&merr];
  };
  C.pso_dm = mk_pso(@"fg_cap_dm");
  C.pso_pack = mk_pso(@"fg_cap_pack");
  if (!C.pso_dm || !C.pso_pack) {
    BERR("fg_capture: pipeline creation failed: %s", merr ? merr.localizedDescription.UTF8String : "unknown");
    C.init_failed = true;
    return false;
  }

  MTL4ArgumentTableDescriptor *atd_dm = [MTL4ArgumentTableDescriptor new];
  atd_dm.maxTextureBindCount = 4;
  atd_dm.maxBufferBindCount = 1;
  for (uint32_t i = 0; i < FgCapState::kDmRing; i++) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float
                                                                                  width:C.cap_w height:C.cap_h mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    C.dm_depth[i] = [d->mtl newTextureWithDescriptor:td];
    td.pixelFormat = MTLPixelFormatRG16Float;
    C.dm_motion[i] = [d->mtl newTextureWithDescriptor:td];
    C.dm_params[i] = [d->mtl newBufferWithLength:64 options:MTLResourceStorageModeShared];
    C.dm_args[i] = [d->mtl newArgumentTableWithDescriptor:atd_dm error:&merr];
    if (!C.dm_depth[i] || !C.dm_motion[i] || !C.dm_params[i] || !C.dm_args[i]) { C.init_failed = true; return false; }
    d->add(C.dm_depth[i]);
    d->add(C.dm_motion[i]);
    d->add(C.dm_params[i]);
  }

  const uint64_t npix = (uint64_t)C.cap_w * C.cap_h;
  const uint64_t slot_bytes = npix * 16ull;
  MTL4ArgumentTableDescriptor *atd_pk = [MTL4ArgumentTableDescriptor new];
  atd_pk.maxTextureBindCount = 4;
  atd_pk.maxBufferBindCount = 5;
  for (uint32_t i = 0; i < C.burst_len; i++) {
    C.pack_params[i] = [d->mtl newBufferWithLength:64 options:MTLResourceStorageModeShared];
    C.pack_out[i] = [d->mtl newBufferWithLength:(NSUInteger)slot_bytes options:MTLResourceStorageModeShared];
    C.pack_args[i] = [d->mtl newArgumentTableWithDescriptor:atd_pk error:&merr];
    if (!C.pack_params[i] || !C.pack_out[i] || !C.pack_args[i]) { C.init_failed = true; return false; }
    d->add(C.pack_params[i]);
    d->add(C.pack_out[i]);
  }
  d->commit_residency();
  C.dev = d;
  C.initialized = true;
  BLOG("fg_capture: ready dir=%s size=%ux%u burst=%u interval=%.2fs max=%u",
       C.dir.c_str(), C.cap_w, C.cap_h, C.burst_len, C.interval_s, C.max_bursts);
  return true;
}

void fg_cap_write_burst(FgCapState &C) {
  std::lock_guard<std::mutex> wg(C.write_lock);
  const uint64_t npix = (uint64_t)C.cap_w * C.cap_h;
  C.rgb_tmp.resize((size_t)(npix * 3ull));
  auto &rgb_tmp = C.rgb_tmp;
  bool all_ok = true;
  for (uint32_t k = 0; k < C.burst_len; k++) {
    const FgCapHeader &h = C.slot_hdr[k];
    char path[512];
    snprintf(path, sizeof(path), "%s/burst_%04u_f%u.fgc", C.dir.c_str(), h.burst_id, k);
    FILE *fp = fopen(path, "wb");
    if (!fp) { all_ok = false; continue; }
    const uint8_t *base = (const uint8_t *)C.pack_out[k].contents;
    const uint8_t *c4 = base;
    for (uint64_t i = 0; i < npix; i++) {
      rgb_tmp[i * 3 + 0] = c4[i * 4 + 0];
      rgb_tmp[i * 3 + 1] = c4[i * 4 + 1];
      rgb_tmp[i * 3 + 2] = c4[i * 4 + 2];
    }
    fwrite(&h, sizeof(h), 1, fp);
    fwrite(rgb_tmp.data(), 1, (size_t)(npix * 3ull), fp);
    fwrite(base + npix * 4ull, 1, (size_t)(npix * 4ull), fp);
    fwrite(base + npix * 8ull, 1, (size_t)(npix * 4ull), fp);
    if ((h.flags & 4u) != 0u) {
      const uint8_t *h4 = base + npix * 12ull;
      for (uint64_t i = 0; i < npix; i++) {
        rgb_tmp[i * 3 + 0] = h4[i * 4 + 0];
        rgb_tmp[i * 3 + 1] = h4[i * 4 + 1];
        rgb_tmp[i * 3 + 2] = h4[i * 4 + 2];
      }
      fwrite(rgb_tmp.data(), 1, (size_t)(npix * 3ull), fp);
    }
    fclose(fp);
  }
  if (all_ok) {
    C.bursts_saved++;
    if (C.bursts_saved <= 3 || (C.bursts_saved % 10u) == 0u || C.bursts_saved == C.max_bursts) {
      const FgCapHeader &h0 = C.slot_hdr[0];
      BLOG("fg_capture: saved burst #%u/%u (%ux%u, sep_hud=%u, depth_rev=%u, enc=%u, src=%s)",
           C.bursts_saved, C.max_bursts, C.cap_w, C.cap_h, (h0.flags >> 2) & 1u, h0.flags & 1u,
           (h0.flags >> 4) & 3u, (h0.flags & 64u) ? "flow_est" : (h0.flags & 8u) ? "upscale" : "fg_prepare");
    }
  }
}

void fg_capture_on_present(SwapChain *S, Queue *q, id<MTLTexture> src, const FgFrame *fg_opt) {
  if (!S || !q || !src) return;
  FgCapState &C = fg_cap_state();
  const uint32_t seq_now = ++C.frame_seq;
  if (live_value("D3D12MTL_FG_CAPTURE_ACTIVE", 1.0) <= 0.0) {
    C.cur_slot = -1;
    return;
  }
  if (C.bursts_saved >= C.max_bursts) {
    C.cur_slot = -1;
    return;
  }
  if (!fg_cap_ensure_init(S->device)) return;

  id<MTLTexture> depth = nil, motion = nil, hudless = nil;
  uint32_t rw = 0, rh = 0, depth_w = 0, depth_h = 0, mv_w = 0, mv_h = 0;
  float mv_sx = 1.f, mv_sy = 1.f, mv_mul_x = 1.f, mv_mul_y = 1.f;
  float jx = 0.f, jy = 0.f, near_p = 0.1f, far_p = 10000.f;
  bool depth_rev = true, is_reset = false, from_upscale = false, from_flow = false;

  if (fg_opt && fg_opt->depth && fg_opt->motion) {
    const auto &p = fg_opt->p;
    depth = fg_opt->depth;
    motion = fg_opt->motion;
    hudless = fg_opt->hudless;
    from_flow = fg_opt->estimated;
    rw = std::min<uint32_t>(p.render_w ? p.render_w : (uint32_t)depth.width, (uint32_t)depth.width);
    rh = std::min<uint32_t>(p.render_h ? p.render_h : (uint32_t)depth.height, (uint32_t)depth.height);
    depth_w = rw;
    depth_h = rh;
    mv_w = std::min<uint32_t>(p.render_w ? p.render_w : (uint32_t)motion.width, (uint32_t)motion.width);
    mv_h = std::min<uint32_t>(p.render_h ? p.render_h : (uint32_t)motion.height, (uint32_t)motion.height);
    mv_sx = std::isfinite(p.mv_scale_x) ? p.mv_scale_x : 1.f;
    mv_sy = std::isfinite(p.mv_scale_y) ? p.mv_scale_y : 1.f;
    mv_mul_x = mv_sx * (float)C.cap_w / (float)std::max(1u, mv_w);
    mv_mul_y = mv_sy * (float)C.cap_h / (float)std::max(1u, mv_h);
    jx = std::isfinite(p.jitter_x) ? p.jitter_x : 0.f;
    jy = std::isfinite(p.jitter_y) ? p.jitter_y : 0.f;
    near_p = std::isfinite(p.near_plane) ? p.near_plane : 0.1f;
    far_p = std::isfinite(p.far_plane) ? p.far_plane : 10000.f;
    depth_rev = (p.flags & D3DMTL_MFX_DEPTH_REVERSED) != 0;
    is_reset = (p.flags & D3DMTL_MFX_RESET) != 0;
  } else {
    FgCapUpscaleSnap snap;
    bool got_up = false;
    {
      std::lock_guard<std::mutex> g(fg_lock);
      if (C.up_latest.seq && C.up_latest.seq != C.up_taken && C.up_latest.depth && C.up_latest.motion) {
        C.up_taken = C.up_latest.seq;
        snap = C.up_latest;
        got_up = true;
      }
    }
    if (!got_up) { C.cur_slot = -1; return; }
    depth = snap.depth;
    motion = snap.motion;
    rw = snap.render_w;
    rh = snap.render_h;
    depth_w = C.cap_w;
    depth_h = C.cap_h;
    mv_w = C.cap_w;
    mv_h = C.cap_h;
    mv_sx = snap.mv_scale_x;
    mv_sy = snap.mv_scale_y;
    mv_mul_x = 1.f;
    mv_mul_y = 1.f;
    jx = snap.jitter_x;
    jy = snap.jitter_y;
    depth_rev = (snap.flags & D3DMTL_MFX_DEPTH_REVERSED) != 0;
    is_reset = (snap.flags & D3DMTL_MFX_RESET) != 0;
    from_upscale = true;
  }

  const double now = CACurrentMediaTime();
  if (C.cur_slot < 0) {
    if (is_reset || (C.last_burst_end > 0.0 && (now - C.last_burst_end) < C.interval_s)) return;
    C.cur_slot = 0;
  } else {
    if (is_reset || (now - C.prev_wall) > 0.30) {
      C.cur_slot = -1;
      C.last_burst_end = now;
      return;
    }
  }
  C.prev_wall = now;
  const uint32_t slot = (uint32_t)C.cur_slot;

  const bool use_hudless = hudless && hudless != src && hudless.width == src.width && hudless.height == src.height &&
                           (hudless.usage & MTLTextureUsageShaderRead);
  id<MTLTexture> clean_src = use_hudless ? hudless : src;
  const bool hdr10_pq = swapchain_is_hdr10_pq(S, src);
  const uint32_t color_enc = (src.pixelFormat == MTLPixelFormatRGBA16Float) ? 0u : hdr10_pq ? 2u : 1u;
  const bool clean_srgb = is_srgb_tex_format(clean_src.pixelFormat);
  const bool hud_srgb = is_srgb_tex_format(src.pixelFormat);
  const bool clean_lin = use_hudless && live_value("D3D12MTL_ANR_CLEAN_LIN", 0.0) > 0.0 && color_enc == 2u &&
                         (clean_src.pixelFormat == MTLPixelFormatRG11B10Float || clean_src.pixelFormat == MTLPixelFormatRGBA16Float);
  const float clean_nits = (float)live_value("D3D12MTL_ANR_CLEAN_NITS", 203.0);

  FgCapParams cp = {};
  cp.cap_w = C.cap_w;
  cp.cap_h = C.cap_h;
  cp.src_w = (uint32_t)src.width;
  cp.src_h = (uint32_t)src.height;
  cp.depth_w = depth_w;
  cp.depth_h = depth_h;
  cp.mv_w = mv_w;
  cp.mv_h = mv_h;
  cp.mv_mul_x = mv_mul_x;
  cp.mv_mul_y = mv_mul_y;
  cp.enc_bits = color_enc | (clean_srgb ? 16u : 0u) | (hud_srgb ? 32u : 0u) | (clean_lin ? 128u : 0u) | (use_hudless ? 256u : 0u);
  cp.depth_rev = depth_rev ? 1u : 0u;
  cp.clean_nits = clean_nits;
  memcpy(C.pack_params[slot].contents, &cp, sizeof(cp));

  FgCapHeader hdr = {};
  hdr.magic = 0x46474331u;
  hdr.version = 1u;
  hdr.burst_id = C.bursts_saved;
  hdr.frame_in_burst = slot;
  hdr.width = C.cap_w;
  hdr.height = C.cap_h;
  hdr.src_w = (uint32_t)src.width;
  hdr.src_h = (uint32_t)src.height;
  hdr.render_w = rw;
  hdr.render_h = rh;
  hdr.flags = (depth_rev ? 1u : 0u) | (is_reset ? 2u : 0u) | (use_hudless ? 4u : 0u) | (from_upscale ? 8u : 0u) |
              ((color_enc & 3u) << 4) | (from_flow ? 64u : 0u);
  hdr.frame_seq = seq_now;
  hdr.mv_scale_x = mv_sx;
  hdr.mv_scale_y = mv_sy;
  hdr.jitter_x = jx;
  hdr.jitter_y = jy;
  hdr.near_plane = near_p;
  hdr.far_plane = far_p;
  hdr.wall_time = now;
  C.slot_hdr[slot] = hdr;

  uint64_t wait_val = 0;
  {
    std::unique_lock<QueueMutex> g(q->lock);
    id<MTL4CommandAllocator> alloc = q->acquire_allocator();
    id<MTL4CommandBuffer> cb = [S->device->mtl newCommandBuffer];
    [cb beginCommandBufferWithAllocator:alloc];
    id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
    const uint64_t npix = (uint64_t)C.cap_w * C.cap_h;
    id<MTL4ArgumentTable> args = C.pack_args[slot];
    [args setTexture:clean_src.gpuResourceID atIndex:0];
    [args setTexture:src.gpuResourceID atIndex:1];
    [args setTexture:depth.gpuResourceID atIndex:2];
    [args setTexture:motion.gpuResourceID atIndex:3];
    [args setAddress:C.pack_params[slot].gpuAddress atIndex:0];
    [args setAddress:C.pack_out[slot].gpuAddress atIndex:1];
    [args setAddress:C.pack_out[slot].gpuAddress + npix * 4ull atIndex:2];
    [args setAddress:C.pack_out[slot].gpuAddress + npix * 8ull atIndex:3];
    [args setAddress:C.pack_out[slot].gpuAddress + npix * 12ull atIndex:4];
    [ce setComputePipelineState:C.pso_pack];
    [ce setArgumentTable:args];
    [ce dispatchThreadgroups:MTLSizeMake((C.cap_w + 15) / 16, (C.cap_h + 15) / 16, 1)
       threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
    [ce endEncoding];
    [cb endCommandBuffer];
    id<MTL4CommandBuffer> cbs[] = {cb};
    [q->mtl commit:cbs count:1 options:commit_options(q)];
    q->submits++;
    [q->mtl signalEvent:q->timeline value:q->submits];
    q->release_allocator(alloc, q->submits);
    C.slot_done[slot] = q->submits;
    wait_val = q->submits;
  }

  C.cur_slot++;
  if ((uint32_t)C.cur_slot >= C.burst_len) {
    if (wait_val && q->timeline.signaledValue < wait_val)
      [q->timeline waitUntilSignaledValue:wait_val timeoutMS:1500];
    fg_cap_write_burst(C);
    C.cur_slot = -1;
    C.last_burst_end = CACurrentMediaTime();
  }
}

}

bool fg_capture_enabled() {
  return fg_cap_dir_env() != nullptr;
}

void fg_capture_record_upscale(Device *d, Queue *q, id<MTL4CommandBuffer> cb,
                               const d3dmtl_cmd_metalfx_upscale *c,
                               id<MTLTexture> depth, id<MTLTexture> motion,
                               NSUInteger in_w, NSUInteger in_h, NSUInteger out_w, NSUInteger out_h) {
  (void)q;
  if (!fg_capture_enabled() || !d || !cb || !c || !depth || !motion) return;
  if (live_value("D3D12MTL_FG_CAPTURE_ACTIVE", 1.0) <= 0.0) return;
  if (!(depth.usage & MTLTextureUsageShaderRead) || !(motion.usage & MTLTextureUsageShaderRead)) return;
  FgCapState &C = fg_cap_state();
  if (C.bursts_saved >= C.max_bursts) return;
  if (!fg_cap_ensure_init(d)) return;

  const uint32_t s = C.dm_slot++ & (FgCapState::kDmRing - 1u);
  const bool disp_mv = (c->flags & D3DMTL_MFX_DISPLAY_RES_MV) != 0;
  const uint32_t dw = (uint32_t)std::max<NSUInteger>(1, std::min<NSUInteger>(in_w, depth.width));
  const uint32_t dh = (uint32_t)std::max<NSUInteger>(1, std::min<NSUInteger>(in_h, depth.height));
  const uint32_t mw = (uint32_t)std::max<NSUInteger>(1, std::min<NSUInteger>(disp_mv ? out_w : in_w, motion.width));
  const uint32_t mh = (uint32_t)std::max<NSUInteger>(1, std::min<NSUInteger>(disp_mv ? out_h : in_h, motion.height));
  const float mv_sx = std::isfinite(c->mv_scale_x) ? c->mv_scale_x : 1.f;
  const float mv_sy = std::isfinite(c->mv_scale_y) ? c->mv_scale_y : 1.f;

  FgCapParams cp = {};
  cp.cap_w = C.cap_w;
  cp.cap_h = C.cap_h;
  cp.depth_w = dw;
  cp.depth_h = dh;
  cp.mv_w = mw;
  cp.mv_h = mh;
  cp.mv_mul_x = mv_sx * (float)C.cap_w / (float)mw;
  cp.mv_mul_y = mv_sy * (float)C.cap_h / (float)mh;
  cp.depth_rev = (c->flags & D3DMTL_MFX_DEPTH_REVERSED) ? 1u : 0u;
  memcpy(C.dm_params[s].contents, &cp, sizeof(cp));

  id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
  [ce barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
  id<MTL4ArgumentTable> args = C.dm_args[s];
  [args setTexture:depth.gpuResourceID atIndex:0];
  [args setTexture:motion.gpuResourceID atIndex:1];
  [args setTexture:C.dm_depth[s].gpuResourceID atIndex:2];
  [args setTexture:C.dm_motion[s].gpuResourceID atIndex:3];
  [args setAddress:C.dm_params[s].gpuAddress atIndex:0];
  [ce setComputePipelineState:C.pso_dm];
  [ce setArgumentTable:args];
  [ce dispatchThreadgroups:MTLSizeMake((C.cap_w + 15) / 16, (C.cap_h + 15) / 16, 1)
     threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
  [ce endEncoding];

  std::lock_guard<std::mutex> g(fg_lock);
  C.up_latest.depth = C.dm_depth[s];
  C.up_latest.motion = C.dm_motion[s];
  C.up_latest.render_w = dw;
  C.up_latest.render_h = dh;
  C.up_latest.mv_scale_x = mv_sx;
  C.up_latest.mv_scale_y = mv_sy;
  C.up_latest.jitter_x = std::isfinite(c->jitter_x) ? c->jitter_x : 0.f;
  C.up_latest.jitter_y = std::isfinite(c->jitter_y) ? c->jitter_y : 0.f;
  C.up_latest.flags = c->flags;
  C.up_latest.seq++;
}

void fg_capture_present_bg(SwapChain *S, Queue *q, id<MTLTexture> src) {
  if (!fg_capture_enabled() || !src) return;
  FgFrame fgf;
  bool have_fgf = fg_take(&fgf);
  if (!have_fgf && live_value("D3D12MTL_FG_FORCE", 0) > 0 && live_value("D3D12MTL_FG_CAPTURE_ACTIVE", 1.0) > 0.0)
    have_fgf = flow_frame(S, q, src, &fgf);
  fg_capture_on_present(S, q, src, have_fgf ? &fgf : nullptr);
}

bool fg_try_present(SwapChain *S, Queue *q, id<MTLTexture> src) {
  struct CpuTime { SwapChain *S; double t0 = CACurrentMediaTime(); ~CpuTime() { S->fg_cpu += CACurrentMediaTime() - t0; } } cpu_time{S};
  FgFrame fgf;
  const bool taken = fg_take(&fgf);
  bool forced = false;
  if (fg_capture_enabled() && src) {
    if (!taken && live_value("D3D12MTL_FG_FORCE", 0) > 0 && live_value("D3D12MTL_FG_CAPTURE_ACTIVE", 1.0) > 0.0)
      forced = flow_frame(S, q, src, &fgf);
    fg_capture_on_present(S, q, src, (taken || forced) ? &fgf : nullptr);
    static const bool cap_only = getenv("D3D12MTL_FG_CAPTURE_ONLY") && getenv("D3D12MTL_FG_CAPTURE_ONLY")[0] == '1';
    if (cap_only) return false;
  }
  const bool allow = present_fg_allowed() || (S->probe != nil);
  if (taken) {
    const bool has_mfg = (fgf.p.flags & D3DMTL_MFX_FG_GAME_HAS_MFG) != 0;
    if (has_mfg || (fgf.p.flags & (D3DMTL_MFX_FG_SKIP_ONE | D3DMTL_MFX_FG_SKIP_TWO)))
      fg_game_mode((fgf.p.flags & D3DMTL_MFX_FG_WANT_3X) ? 3 : 2, has_mfg);
    else
      g_game_has_mfg.store(false, std::memory_order_release);
  }
  if (taken && live_value("D3D12MTL_PACE_LOG", 0) > 0) {
    static double last, sum, sum2, mx; static int n;
    const double t = CACurrentMediaTime();
    if (last > 0) {
      const double dt = (t - last) * 1000.0;
      sum += dt; sum2 += dt * dt; mx = std::max(mx, dt); n++;
      if (n >= 60) {
        const double mean = sum / n;
        BLOG("pacing: real frames %d, interval mean %.2f ms, sd %.2f ms, max %.2f ms", n, mean, sqrt(std::max(0.0, sum2 / n - mean * mean)), mx);
        sum = sum2 = mx = 0; n = 0;
      }
    }
    last = t;
  }
  if (!taken && !forced && allow && src && live_value("D3D12MTL_FG_FORCE", 0) > 0 && fg_effective_mode() > 0) {

    forced = flow_frame(S, q, src, &fgf);
  }
  const bool fg_on = allow && (taken || forced) && (fgf.p.flags & D3DMTL_MFX_FG_ENABLED) && fgf.depth && fgf.motion && src;
  g_fg_active.store(fg_on, std::memory_order_release);
  if (fg_on) S->layer.displaySyncEnabled = YES;

  if (fg_on) upscale_prepare(S, src);
  if (fg_on && fg_present(S, q, src, fgf)) return true;
  if (!fg_on) {
    if (S->anr) S->anr->have_history = false;
  }
  return false;
}

void fg_record(const d3dmtl_cmd_metalfx_fg_prepare *c, id<MTLTexture> depth, id<MTLTexture> motion,
               id<MTLTexture> hudless) {
  fg_record_impl(c, depth, motion, hudless);
}

}
