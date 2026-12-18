#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <os/lock.h>

#include "m4_diag.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

extern char **environ;

static os_unfair_lock g_d11_diag_lock = OS_UNFAIR_LOCK_INIT;
static _Atomic bool g_d11_rec = false;
static _Atomic bool g_d11_prev_key = false;
static _Atomic double g_d11_last_toggle = 0.0;
static _Atomic double g_d11_saved_until = 0.0;
static _Atomic uint32_t g_d11_seq = 0;

static char g_d11_dir[1024] = {0};
static char g_d11_dev_name[128] = {0};
static FILE *g_d11_csv = NULL;
static double g_d11_t0 = 0.0;
static double g_d11_prev_ts = 0.0;
static double g_d11_last_shot_ts = 0.0;
static uint64_t g_d11_frames = 0;
static uint32_t g_d11_shots = 0;
static uint32_t g_d11_w = 0, g_d11_h = 0;
static uint64_t g_d11_peak_vram = 0;
static int g_d11_peak_therm = 0;
static M4DiagCounters g_d11_c0 = {0};
static M4DiagCounters g_d11_c_prev = {0};
static double *g_d11_dts = NULL;
static size_t g_d11_dts_n = 0, g_d11_dts_cap = 0;
static bool g_d11_atexit = false;

static void d11_mkdir_p(const char *path) {
  char tmp[1024];
  size_t n = strlcpy(tmp, path, sizeof(tmp));
  if (n >= sizeof(tmp)) return;
  for (size_t i = 1; i < n; i++) {
    if (tmp[i] == '/') {
      tmp[i] = '\0';
      mkdir(tmp, 0755);
      tmp[i] = '/';
    }
  }
  mkdir(tmp, 0755);
}

static const char *d11_diag_root(char *buf, size_t cap) {
  const char *e = getenv("TESSERA_DIAG_DIR");
  if (!e || !*e) e = getenv("D3D12MTL_DIAG_DIR");
  if (e && *e) {
    strlcpy(buf, e, cap);
    return buf;
  }
  const char *home = getenv("HOME");
  snprintf(buf, cap, "%s/Desktop/tessera-diag", home ? home : "/tmp");
  return buf;
}

static const char *d11_app_tag(void) {
  const char *a = getenv("TESSERA_DIAG_APPID");
  if (!a || !*a) a = getenv("SteamAppId");
  if (!a || !*a) a = getenv("SteamGameId");
  return (a && *a) ? a : "d3d11";
}

bool m4_diag_enabled(void) {
  static int cached = -1;
  if (__builtin_expect(cached < 0, 0)) {
    const char *e = getenv("TESSERA_DIAG");
    if (!e || !*e) e = getenv("D3D12MTL_DIAG");
    cached = (e && e[0] != '\0' && e[0] != '0') ? 1 : 0;
  }
  return cached != 0;
}

bool m4_diag_is_recording(void) {
  return atomic_load_explicit(&g_d11_rec, memory_order_acquire);
}

static bool d11_poll_hotkey(void) {
  bool f10 = CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x6D);
  bool opt = CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x3A) ||
             CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x3D);
  bool key_d = CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x02);
  bool ctrl = CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x3B) ||
              CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x3E);
  bool cmd = CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x37) ||
             CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x36);
  bool down = f10 || (opt && key_d && !ctrl && !cmd);
  bool prev = atomic_exchange_explicit(&g_d11_prev_key, down, memory_order_acq_rel);
  return down && !prev;
}

static int cmp_double(const void *a, const void *b) {
  double da = *(const double *)a, db = *(const double *)b;
  return (da > db) - (da < db);
}

static void d11_write_log_tail(const char *dst_path) {
  const char *lp = getenv("STEAMPLAY_LOG");
  if (!lp || !*lp) return;
  FILE *in = fopen(lp, "rb");
  if (!in) return;
  fseek(in, 0, SEEK_END);
  long sz = ftell(in);
  long start = sz > 131072 ? sz - 131072 : 0;
  fseek(in, start, SEEK_SET);
  size_t len = (size_t)(sz - start);
  char *buf = (char *)malloc(len + 1);
  if (buf) {
    size_t got = fread(buf, 1, len, in);
    buf[got] = '\0';
    size_t lines = 0, cut = 0;
    for (size_t i = got; i > 0; i--) {
      if (buf[i - 1] == '\n') {
        if (++lines >= 350) { cut = i; break; }
      }
    }
    FILE *out = fopen(dst_path, "wb");
    if (out) {
      fwrite(buf + cut, 1, got - cut, out);
      fclose(out);
    }
    free(buf);
  }
  fclose(in);
}

static void d11_finalize_locked(double now, const M4DiagCounters *end_c) {
  if (!atomic_exchange_explicit(&g_d11_rec, false, memory_order_acq_rel)) return;
  double elapsed = now - g_d11_t0;
  if (elapsed < 0.001) elapsed = 0.001;
  uint64_t frames = g_d11_frames;
  char dir[1024];
  strlcpy(dir, g_d11_dir, sizeof(dir));
  char dev[128];
  strlcpy(dev, g_d11_dev_name, sizeof(dev));
  uint32_t w = g_d11_w, h = g_d11_h, shots = g_d11_shots;
  uint64_t peak_vram = g_d11_peak_vram;
  int peak_therm = g_d11_peak_therm;
  M4DiagCounters c0 = g_d11_c0;
  M4DiagCounters c1 = end_c ? *end_c : g_d11_c_prev;
  double *dts = g_d11_dts;
  size_t dts_n = g_d11_dts_n;
  g_d11_dts = NULL;
  g_d11_dts_n = 0;
  g_d11_dts_cap = 0;
  if (g_d11_csv) {
    fclose(g_d11_csv);
    g_d11_csv = NULL;
  }
  atomic_store_explicit(&g_d11_saved_until, now + 3.2, memory_order_release);

  char dir_copy[1024], dev_copy[128];
  strlcpy(dir_copy, dir, sizeof(dir_copy));
  strlcpy(dev_copy, dev, sizeof(dev_copy));
  NSString *nsDir = [[NSString stringWithUTF8String:dir_copy] retain];
  NSString *nsDev = [[NSString stringWithUTF8String:dev_copy] retain];
  const char *ec_env = getenv("D3D12MTL_ECORE_HOUSEKEEPING");
  qos_class_t io_qos = (ec_env && ec_env[0] == '0') ? QOS_CLASS_UTILITY : QOS_CLASS_BACKGROUND;
  dispatch_async(dispatch_get_global_queue(io_qos, 0), ^{
    const char *dpath = [nsDir UTF8String];
    char path[1200];
    snprintf(path, sizeof(path), "%s/log_tail.txt", dpath);
    d11_write_log_tail(path);

    double best = 0, med = 0, p95 = 0, p99 = 0, worst = 0;
    if (dts && dts_n > 0) {
      qsort(dts, dts_n, sizeof(double), cmp_double);
      best = dts[0];
      med = dts[dts_n / 2];
      p95 = dts[(size_t)(dts_n * 0.95)];
      size_t i99 = (size_t)(dts_n * 0.99);
      if (i99 >= dts_n) i99 = dts_n - 1;
      p99 = dts[i99];
      worst = dts[dts_n - 1];
    }
    free(dts);

    uint64_t d_cb_res = c1.cb_res_commits - c0.cb_res_commits;
    uint64_t d_gl_res = c1.global_res_commits - c0.global_res_commits;
    uint64_t d_allocs = c1.cb_res_allocs - c0.cb_res_allocs;
    uint64_t d_skips = c1.client_res_skips - c0.client_res_skips;
    uint64_t d_bars = c1.barriers - c0.barriers;

    snprintf(path, sizeof(path), "%s/d3d11_profile.txt", dpath);
    FILE *pf = fopen(path, "wb");
    if (pf) {
      double invf = 1.0 / (double)(frames ? frames : 1);
      fprintf(pf, "d3d11-d3d10 Metal 4 Profile (%.2fs, %llu frames)\n", elapsed, (unsigned long long)frames);
      fprintf(pf, "  cb_res_commits:     %llu (%.2f/f)\n", (unsigned long long)d_cb_res, d_cb_res * invf);
      fprintf(pf, "  global_res_commits: %llu (%.2f/f)\n", (unsigned long long)d_gl_res, d_gl_res * invf);
      fprintf(pf, "  cb_res_allocs:      %llu (%.2f/f)\n", (unsigned long long)d_allocs, d_allocs * invf);
      fprintf(pf, "  client_res_skips:   %llu (%.2f/f)\n", (unsigned long long)d_skips, d_skips * invf);
      fprintf(pf, "  barriers:           %llu (%.2f/f)\n", (unsigned long long)d_bars, d_bars * invf);
      fclose(pf);
    }

    snprintf(path, sizeof(path), "%s/summary.txt", dpath);
    FILE *sf = fopen(path, "wb");
    if (sf) {
      fprintf(sf, "Tessera-macos Scene Diagnostic Bundle\n");
      fprintf(sf, "=====================================\n");
      fprintf(sf, "AppID: %s\n", d11_app_tag());
      fprintf(sf, "API: Direct3D 11 / 10 -> Metal 4\n");
      fprintf(sf, "GPU: %s\n", [nsDev length] ? [nsDev UTF8String] : "Apple Silicon");
      fprintf(sf, "Drawable: %ux%u\n", w, h);
      fprintf(sf, "Duration: %.2f s\n", elapsed);
      fprintf(sf, "Frames: %llu (avg %.2f fps)\n", (unsigned long long)frames, frames / elapsed);
      fprintf(sf, "FrameTime ms: best=%.2f median=%.2f p95=%.2f p99=%.2f worst=%.2f\n", best, med, p95, p99, worst);
      fprintf(sf, "Peak Metal Allocated: %llu MB\n", (unsigned long long)peak_vram);
      fprintf(sf, "Peak Thermal State: %d\n", peak_therm);
      fprintf(sf, "Frame PNGs Captured: %u\n", shots);
      fprintf(sf, "\nEnvironment:\n");
      if (environ) {
        for (char **ep = environ; *ep; ++ep) {
          if (strncmp(*ep, "TESSERA_", 8) == 0 || strncmp(*ep, "D3D12MTL_", 9) == 0 ||
              strncmp(*ep, "D3D12METAL_", 11) == 0 || strncmp(*ep, "MTL_", 4) == 0) {
            fprintf(sf, "  %s\n", *ep);
          }
        }
      }
      fclose(sf);
    }
    fprintf(stderr, "d3d11-m4: DIAG SAVED (%llu frames, %.1fs, avg %.1f fps) -> %s\n",
            (unsigned long long)frames, elapsed, frames / elapsed, dpath);
    [nsDir release];
    [nsDev release];
  });
}

static void d11_atexit_flush(void) {
  if (!atomic_load_explicit(&g_d11_rec, memory_order_acquire)) return;
  os_unfair_lock_lock(&g_d11_diag_lock);
  d11_finalize_locked(CACurrentMediaTime(), NULL);
  os_unfair_lock_unlock(&g_d11_diag_lock);
}

void m4_diag_on_present(id<MTLDevice> dev, uint32_t w, uint32_t h, const M4DiagCounters *counters,
                        char *out_shot_path, size_t out_shot_cap) {
  if (out_shot_path && out_shot_cap) out_shot_path[0] = '\0';
  if (!m4_diag_enabled()) return;

  double now = CACurrentMediaTime();
  bool toggle = false;
  if (d11_poll_hotkey()) {
    double prev = atomic_load_explicit(&g_d11_last_toggle, memory_order_relaxed);
    if (now - prev >= 0.35) {
      atomic_store_explicit(&g_d11_last_toggle, now, memory_order_relaxed);
      toggle = true;
    }
  }

  os_unfair_lock_lock(&g_d11_diag_lock);
  if (toggle) {
    if (!atomic_load_explicit(&g_d11_rec, memory_order_acquire)) {
      if (!g_d11_atexit) {
        g_d11_atexit = true;
        atexit(d11_atexit_flush);
      }
      uint32_t seq = atomic_fetch_add_explicit(&g_d11_seq, 1, memory_order_relaxed) + 1;
      char root[512];
      d11_diag_root(root, sizeof(root));
      time_t t = time(NULL);
      struct tm tm;
      localtime_r(&t, &tm);
      snprintf(g_d11_dir, sizeof(g_d11_dir), "%s/%s_%04d%02d%02d_%02d%02d%02d_%u",
               root, d11_app_tag(),
               tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
               tm.tm_hour, tm.tm_min, tm.tm_sec, seq);
      char fdir[1100];
      snprintf(fdir, sizeof(fdir), "%s/frames", g_d11_dir);
      d11_mkdir_p(fdir);
      strlcpy(g_d11_dev_name, dev ? [[dev name] UTF8String] : "Apple Silicon", sizeof(g_d11_dev_name));
      g_d11_t0 = now;
      g_d11_prev_ts = now;
      g_d11_last_shot_ts = now;
      g_d11_frames = 0;
      g_d11_shots = 1;
      g_d11_w = w;
      g_d11_h = h;
      g_d11_peak_vram = 0;
      g_d11_peak_therm = 0;
      if (counters) { g_d11_c0 = *counters; g_d11_c_prev = *counters; }
      free(g_d11_dts);
      g_d11_dts = NULL;
      g_d11_dts_n = 0;
      g_d11_dts_cap = 0;
      char csvp[1100];
      snprintf(csvp, sizeof(csvp), "%s/timeline.csv", g_d11_dir);
      g_d11_csv = fopen(csvp, "wb");
      if (g_d11_csv) fprintf(g_d11_csv, "frame,elapsed_s,dt_ms,fps,vram_mb,thermal,cb_res_commits,barriers,w,h\n");
      atomic_store_explicit(&g_d11_saved_until, 0.0, memory_order_release);
      atomic_store_explicit(&g_d11_rec, true, memory_order_release);
      if (out_shot_path && out_shot_cap)
        snprintf(out_shot_path, out_shot_cap, "%s/frames/frame_0000_start.png", g_d11_dir);
      fprintf(stderr, "d3d11-m4: DIAG REC started -> %s (press Option+D or F10 again to stop)\n", g_d11_dir);
    } else {
      if (out_shot_path && out_shot_cap)
        snprintf(out_shot_path, out_shot_cap, "%s/frames/frame_end.png", g_d11_dir);
      g_d11_shots++;
      d11_finalize_locked(now, counters);
    }
    os_unfair_lock_unlock(&g_d11_diag_lock);
    return;
  }

  if (!atomic_load_explicit(&g_d11_rec, memory_order_acquire)) {
    os_unfair_lock_unlock(&g_d11_diag_lock);
    return;
  }

  double dt = g_d11_frames > 0 ? (now - g_d11_prev_ts) * 1000.0 : 0.0;
  g_d11_prev_ts = now;
  double elapsed = now - g_d11_t0;
  if (g_d11_frames > 0 && dt > 0.0 && dt < 10000.0) {
    if (g_d11_dts_n >= g_d11_dts_cap) {
      size_t nc = g_d11_dts_cap ? g_d11_dts_cap * 2 : 1024;
      double *nd = (double *)realloc(g_d11_dts, nc * sizeof(double));
      if (nd) { g_d11_dts = nd; g_d11_dts_cap = nc; }
    }
    if (g_d11_dts_n < g_d11_dts_cap) g_d11_dts[g_d11_dts_n++] = dt;
  }
  g_d11_frames++;
  g_d11_w = w;
  g_d11_h = h;
  uint64_t vram_mb = dev ? (uint64_t)[dev currentAllocatedSize] / (1024ull * 1024ull) : 0;
  int therm = (int)[[NSProcessInfo processInfo] thermalState];
  if (vram_mb > g_d11_peak_vram) g_d11_peak_vram = vram_mb;
  if (therm > g_d11_peak_therm) g_d11_peak_therm = therm;
  uint64_t d_res = 0, d_bar = 0;
  if (counters) {
    d_res = counters->cb_res_commits - g_d11_c_prev.cb_res_commits;
    d_bar = counters->barriers - g_d11_c_prev.barriers;
    g_d11_c_prev = *counters;
  }
  if (g_d11_csv) {
    double fps = dt > 0.01 ? (1000.0 / dt) : 0.0;
    fprintf(g_d11_csv, "%llu,%.4f,%.3f,%.2f,%llu,%d,%llu,%llu,%u,%u\n",
            (unsigned long long)g_d11_frames, elapsed, dt, fps,
            (unsigned long long)vram_mb, therm,
            (unsigned long long)d_res, (unsigned long long)d_bar, w, h);
  }
  if (out_shot_path && out_shot_cap && g_d11_shots < 30 && (now - g_d11_last_shot_ts) >= 1.0) {
    g_d11_last_shot_ts = now;
    snprintf(out_shot_path, out_shot_cap, "%s/frames/frame_%04u_%.1fs.png", g_d11_dir, g_d11_shots, elapsed);
    g_d11_shots++;
  }
  if (elapsed >= 120.0) {
    if (out_shot_path && out_shot_cap && out_shot_path[0] == '\0')
      snprintf(out_shot_path, out_shot_cap, "%s/frames/frame_end.png", g_d11_dir);
    g_d11_shots++;
    d11_finalize_locked(now, counters);
  }
  os_unfair_lock_unlock(&g_d11_diag_lock);
}

static NSString *const kD11DiagOsdSrc = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct V { float4 pos [[position]]; float2 uv; };\n"
"vertex V d11_diag_vs(uint vid [[vertex_id]]) {\n"
"  float2 uv = float2((vid << 1) & 2, vid & 2);\n"
"  V o; o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = uv; return o;\n"
"}\n"
"#define R_(a,b,c,d,e) (((a)<<4u)|((b)<<3u)|((c)<<2u)|((d)<<1u)|(e))\n"
"#define G56(r0,r1,r2,r3,r4,r5) (((r0)<<25u)|((r1)<<20u)|((r2)<<15u)|((r3)<<10u)|((r4)<<5u)|(r5))\n"
"static inline uint glyph56(uint ch) {\n"
"  switch (ch) {\n"
"  case 'D': return G56(R_(1,1,1,1,0),R_(1,0,0,0,1),R_(1,0,0,0,1),R_(1,0,0,0,1),R_(1,0,0,0,1),R_(1,1,1,1,0));\n"
"  case 'I': return G56(R_(1,1,1,1,1),R_(0,0,1,0,0),R_(0,0,1,0,0),R_(0,0,1,0,0),R_(0,0,1,0,0),R_(1,1,1,1,1));\n"
"  case 'A': return G56(R_(0,1,1,1,0),R_(1,0,0,0,1),R_(1,0,0,0,1),R_(1,1,1,1,1),R_(1,0,0,0,1),R_(1,0,0,0,1));\n"
"  case 'G': return G56(R_(0,1,1,1,0),R_(1,0,0,0,0),R_(1,0,1,1,1),R_(1,0,0,0,1),R_(1,0,0,0,1),R_(0,1,1,1,0));\n"
"  case ':': return G56(R_(0,0,0,0,0),R_(0,0,1,0,0),R_(0,0,0,0,0),R_(0,0,0,0,0),R_(0,0,1,0,0),R_(0,0,0,0,0));\n"
"  case 'R': return G56(R_(1,1,1,1,0),R_(1,0,0,0,1),R_(1,1,1,1,0),R_(1,0,1,0,0),R_(1,0,0,1,0),R_(1,0,0,0,1));\n"
"  case 'E': return G56(R_(1,1,1,1,1),R_(1,0,0,0,0),R_(1,1,1,1,0),R_(1,0,0,0,0),R_(1,0,0,0,0),R_(1,1,1,1,1));\n"
"  case 'C': return G56(R_(0,1,1,1,0),R_(1,0,0,0,1),R_(1,0,0,0,0),R_(1,0,0,0,0),R_(1,0,0,0,1),R_(0,1,1,1,0));\n"
"  case 'S': return G56(R_(0,1,1,1,1),R_(1,0,0,0,0),R_(0,1,1,1,0),R_(0,0,0,0,1),R_(0,0,0,0,1),R_(1,1,1,1,0));\n"
"  case 'V': return G56(R_(1,0,0,0,1),R_(1,0,0,0,1),R_(1,0,0,0,1),R_(1,0,0,0,1),R_(0,1,0,1,0),R_(0,0,1,0,0));\n"
"  default: return 0u;\n"
"  }\n"
"}\n"
"fragment float4 d11_diag_fs_rec(V in [[stage_in]]) {\n"
"  const float2 sz = float2(180.0, 26.0);\n"
"  float2 p = in.uv * sz;\n"
"  float2 q = abs(p - 0.5 * sz) - (0.5 * sz - float2(5.0));\n"
"  float dist = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - 5.0;\n"
"  if (dist > 0.5) discard_fragment();\n"
"  float edge = clamp(0.5 - dist, 0.0, 1.0);\n"
"  float3 col = p.x < 6.0 ? float3(0.98, 0.22, 0.24) : float3(0.06, 0.08, 0.11);\n"
"  float a = (p.x < 6.0 ? 0.95 : 0.86) * edge;\n"
"  int gx = int((p.x - 14.0) * 0.5), gy = int((p.y - 7.0) * 0.5);\n"
"  if (gx >= 0 && gy >= 0 && gy < 6) {\n"
"    int ci = gx / 6, cc = gx % 6;\n"
"    const constant char *s = \"DIAG: REC     \";\n"
"    if (cc < 5 && ci < 14 && ((glyph56(uint(uchar(s[ci]))) >> uint((5 - gy) * 5 + (4 - cc))) & 1u)) { col = float3(0.97, 0.99, 1.0); a = 0.98 * edge; }\n"
"  }\n"
"  return float4(col, a);\n"
"}\n"
"fragment float4 d11_diag_fs_saved(V in [[stage_in]]) {\n"
"  const float2 sz = float2(180.0, 26.0);\n"
"  float2 p = in.uv * sz;\n"
"  float2 q = abs(p - 0.5 * sz) - (0.5 * sz - float2(5.0));\n"
"  float dist = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - 5.0;\n"
"  if (dist > 0.5) discard_fragment();\n"
"  float edge = clamp(0.5 - dist, 0.0, 1.0);\n"
"  float3 col = p.x < 6.0 ? float3(0.18, 0.92, 0.52) : float3(0.06, 0.08, 0.11);\n"
"  float a = (p.x < 6.0 ? 0.95 : 0.86) * edge;\n"
"  int gx = int((p.x - 14.0) * 0.5), gy = int((p.y - 7.0) * 0.5);\n"
"  if (gx >= 0 && gy >= 0 && gy < 6) {\n"
"    int ci = gx / 6, cc = gx % 6;\n"
"    const constant char *s = \"DIAG: SAVED   \";\n"
"    if (cc < 5 && ci < 14 && ((glyph56(uint(uchar(s[ci]))) >> uint((5 - gy) * 5 + (4 - cc))) & 1u)) { col = float3(0.97, 0.99, 1.0); a = 0.98 * edge; }\n"
"  }\n"
"  return float4(col, a);\n"
"}\n";

void m4_diag_draw_osd(id<MTLDevice> dev, id<MTL4CommandBuffer> cb, id<MTLTexture> dst) {
  if (!m4_diag_enabled() || !dev || !cb || !dst) return;
  int st = 0;
  if (atomic_load_explicit(&g_d11_rec, memory_order_acquire)) st = 1;
  else if (atomic_load_explicit(&g_d11_saved_until, memory_order_acquire) > CACurrentMediaTime()) st = 2;
  if (!st || dst.width < 200 || dst.height < 80) return;

  typedef struct {
    const void *dev;
    MTLPixelFormat fmt;
    id<MTLRenderPipelineState> pso_rec;
    id<MTLRenderPipelineState> pso_saved;
  } D11OsdEntry;
  static D11OsdEntry cache[8];
  static int cache_n = 0;
  static os_unfair_lock osd_lock = OS_UNFAIR_LOCK_INIT;

  MTLPixelFormat fmt = dst.pixelFormat;
  id<MTLRenderPipelineState> pso = nil;
  os_unfair_lock_lock(&osd_lock);
  for (int i = 0; i < cache_n; i++) {
    if (cache[i].dev == (const void *)dev && cache[i].fmt == fmt) {
      pso = (st == 1) ? cache[i].pso_rec : cache[i].pso_saved;
      break;
    }
  }
  os_unfair_lock_unlock(&osd_lock);

  if (!pso) {
    NSError *err = nil;
    MTL4CompilerDescriptor *cd = [[MTL4CompilerDescriptor alloc] init];
    id<MTL4Compiler> comp = [dev newCompilerWithDescriptor:cd error:&err];
    [cd release];
    if (!comp) return;
    MTL4LibraryDescriptor *ld = [[MTL4LibraryDescriptor alloc] init];
    ld.source = kD11DiagOsdSrc;
    id<MTLLibrary> lib = [comp newLibraryWithDescriptor:ld error:&err];
    [ld release];
    if (!lib) { [comp release]; return; }
    MTL4LibraryFunctionDescriptor *vf = [[MTL4LibraryFunctionDescriptor alloc] init];
    vf.library = lib; vf.name = @"d11_diag_vs";
    MTL4LibraryFunctionDescriptor *ff1 = [[MTL4LibraryFunctionDescriptor alloc] init];
    ff1.library = lib; ff1.name = @"d11_diag_fs_rec";
    MTL4LibraryFunctionDescriptor *ff2 = [[MTL4LibraryFunctionDescriptor alloc] init];
    ff2.library = lib; ff2.name = @"d11_diag_fs_saved";
    MTL4RenderPipelineDescriptor *rpd = [[MTL4RenderPipelineDescriptor alloc] init];
    rpd.vertexFunctionDescriptor = vf;
    rpd.colorAttachments[0].pixelFormat = fmt;
    rpd.colorAttachments[0].blendingState = MTL4BlendStateEnabled;
    rpd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
    rpd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
    rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    rpd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
    rpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    rpd.fragmentFunctionDescriptor = ff1;
    id<MTLRenderPipelineState> p1 = [comp newRenderPipelineStateWithDescriptor:rpd compilerTaskOptions:nil error:&err];
    rpd.fragmentFunctionDescriptor = ff2;
    id<MTLRenderPipelineState> p2 = [comp newRenderPipelineStateWithDescriptor:rpd compilerTaskOptions:nil error:&err];
    [rpd release]; [vf release]; [ff1 release]; [ff2 release]; [lib release]; [comp release];
    if (!p1 || !p2) { [p1 release]; [p2 release]; return; }
    os_unfair_lock_lock(&osd_lock);
    if (cache_n < 8) {
      cache[cache_n++] = (D11OsdEntry){(const void *)dev, fmt, p1, p2};
    }
    pso = (st == 1) ? p1 : p2;
    os_unfair_lock_unlock(&osd_lock);
  }

  MTL4RenderPassDescriptor *rp = [[MTL4RenderPassDescriptor alloc] init];
  rp.colorAttachments[0].texture = dst;
  rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTL4RenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
  [rp release];
  if (!enc) return;
  [enc barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageFragment visibilityOptions:MTL4VisibilityOptionDevice];
  [enc setRenderPipelineState:pso];
  double scale = dst.width >= 2400 ? 2.0 : 1.0;
  [enc setViewport:(MTLViewport){24.0 * scale, 24.0 * scale, 288.0 * scale, 44.0 * scale, 0.0, 1.0}];
  [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  [enc endEncoding];
}

static float d11_h2f(uint16_t h) {
  uint32_t s = (h >> 15) & 1u, e = (h >> 10) & 0x1fu, m = h & 0x3ffu;
  float v = e == 0 ? (float)m / 1024.0f / 16384.0f : e == 31 ? 65504.0f : (1.0f + (float)m / 1024.0f) * ldexpf(1.0f, (int)e - 15);
  return s ? -v : v;
}

static uint8_t d11_u8(float v) {
  if (v < 0.0f) v = 0.0f;
  if (v > 1.0f) v = 1.0f;
  return (uint8_t)lrintf(v * 255.0f);
}

void m4_diag_write_png_from_buf(const char *path, id<MTLBuffer> buf, MTLPixelFormat fmt,
                                uint32_t w, uint32_t h, uint32_t bpr) {
  if (!path || !*path || !buf || !w || !h) return;
  @autoreleasepool {
    const uint8_t *src = (const uint8_t *)[buf contents];
    if (!src) return;
    uint32_t obpr = w * 4u;
    uint8_t *rgba = (uint8_t *)malloc((size_t)obpr * h);
    if (!rgba) return;
    for (uint32_t y = 0; y < h; y++) {
      const uint8_t *sr = src + (size_t)y * bpr;
      uint8_t *dr = rgba + (size_t)y * obpr;
      for (uint32_t x = 0; x < w; x++) {
        uint8_t *o = dr + (size_t)x * 4u;
        o[3] = 255;
        if (fmt == MTLPixelFormatBGRA8Unorm || fmt == MTLPixelFormatBGRA8Unorm_sRGB) {
          const uint8_t *p = sr + (size_t)x * 4u;
          o[0] = p[2]; o[1] = p[1]; o[2] = p[0];
        } else if (fmt == MTLPixelFormatRGBA8Unorm || fmt == MTLPixelFormatRGBA8Unorm_sRGB) {
          const uint8_t *p = sr + (size_t)x * 4u;
          o[0] = p[0]; o[1] = p[1]; o[2] = p[2];
        } else if (fmt == MTLPixelFormatRGB10A2Unorm) {
          uint32_t v; memcpy(&v, sr + (size_t)x * 4u, 4);
          o[0] = d11_u8((v & 1023u) / 1023.0f);
          o[1] = d11_u8(((v >> 10) & 1023u) / 1023.0f);
          o[2] = d11_u8(((v >> 20) & 1023u) / 1023.0f);
        } else if (fmt == MTLPixelFormatBGR10A2Unorm) {
          uint32_t v; memcpy(&v, sr + (size_t)x * 4u, 4);
          o[2] = d11_u8((v & 1023u) / 1023.0f);
          o[1] = d11_u8(((v >> 10) & 1023u) / 1023.0f);
          o[0] = d11_u8(((v >> 20) & 1023u) / 1023.0f);
        } else if (fmt == MTLPixelFormatRGBA16Float) {
          const uint16_t *p = (const uint16_t *)(sr + (size_t)x * 8u);
          for (int c = 0; c < 3; c++) {
            float v = d11_h2f(p[c]);
            if (!isfinite(v) || v < 0.0f) v = 0.0f;
            v = v / (1.0f + v * 0.25f);
            o[c] = d11_u8(powf(v, 1.0f / 2.2f));
          }
        } else {
          o[0] = o[1] = o[2] = 0;
        }
      }
    }
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGDataProviderRef prov = CGDataProviderCreateWithData(NULL, rgba, (size_t)obpr * h, NULL);
    CGImageRef img = CGImageCreate(w, h, 8, 32, obpr, cs,
                                   kCGBitmapByteOrderDefault | kCGImageAlphaNoneSkipLast,
                                   prov, NULL, false, kCGRenderingIntentDefault);
    if (img) {
      NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path]];
      CGImageDestinationRef dst = CGImageDestinationCreateWithURL((__bridge CFURLRef)url,
                                                                  (__bridge CFStringRef)UTTypePNG.identifier,
                                                                  1, NULL);
      if (dst) {
        CGImageDestinationAddImage(dst, img, NULL);
        CGImageDestinationFinalize(dst);
        CFRelease(dst);
      }
      CGImageRelease(img);
    }
    if (prov) CGDataProviderRelease(prov);
    if (cs) CGColorSpaceRelease(cs);
    free(rgba);
  }
}
