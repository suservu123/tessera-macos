#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include "diag_capture.hpp"
#include "backend.hpp"
#include "present_internal.hpp"
#include "pso_qos.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern char **environ;

namespace d3d12mtl::backend {

namespace {

std::atomic<bool> g_recording{false};
std::atomic<bool> g_full_recording{false};
std::atomic<double> g_saved_until{0.0};
std::atomic<double> g_rec_start_ts{0.0};
std::atomic<double> g_last_toggle_ts{0.0};
std::atomic<bool> g_prev_cg_down{false};
std::atomic<uint32_t> g_session_seq{0};

std::mutex &g_diag_mu = *new std::mutex;
std::string &g_session_dir = *new std::string;
std::string &g_shader_dir = *new std::string;
std::string &g_pending_shot_path = *new std::string;
FILE *g_timeline_fp = nullptr;
std::vector<double> &g_dt_ms = *new std::vector<double>;
double g_prev_frame_ts = 0.0;
double g_last_shot_ts = 0.0;
uint64_t g_rec_frames = 0;
uint32_t g_shot_count = 0;
uint32_t g_last_w = 0, g_last_h = 0;
bool g_last_hdr10 = false;
std::string &g_dev_name = *new std::string;
uint64_t g_peak_vram_mb = 0;
int g_peak_thermal = 0;
bool g_atexit_reg = false;

constexpr uint32_t kMaxPeriodicShots = 30;
constexpr double kPeriodicShotIntervalSec = 1.0;
constexpr double kMaxRecordSec = 120.0;

void mkdir_p(const std::string &path) {
  std::string cur;
  for (size_t i = 0; i < path.size(); i++) {
    cur.push_back(path[i]);
    if (path[i] == '/' && cur.size() > 1) mkdir(cur.c_str(), 0755);
  }
  if (!cur.empty()) mkdir(cur.c_str(), 0755);
}

std::string diag_root_dir() {
  if (const char *e = getenv("D3D12MTL_DIAG_DIR"); e && *e) return std::string(e);
  if (const char *e = getenv("TESSERA_DIAG_DIR"); e && *e) return std::string(e);
  const char *home = getenv("HOME");
  return std::string(home ? home : "/tmp") + "/Desktop/tessera-diag";
}

std::string diag_app_tag() {
  const char *a = getenv("TESSERA_DIAG_APPID");
  if (!a || !*a) a = getenv("SteamAppId");
  if (!a || !*a) a = getenv("SteamGameId");
  if (a && *a) return std::string(a);
  return "app";
}

std::string timestamp_slug() {
  std::time_t t = std::time(nullptr);
  std::tm tm{};
  localtime_r(&t, &tm);
  char buf[32];
  snprintf(buf, sizeof(buf), "%04d%02d%02d_%02d%02d%02d",
           tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
           tm.tm_hour, tm.tm_min, tm.tm_sec);
  return std::string(buf);
}

bool poll_cg_diag_hotkey() {
  const bool f10 = CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x6D);
  const bool opt = CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x3A) ||
                   CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x3D);
  const bool key_d = CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x02);
  const bool ctrl = CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x3B) ||
                    CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x3E);
  const bool cmd = CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x37) ||
                   CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, 0x36);
  const bool down = f10 || (opt && key_d && !ctrl && !cmd);
  const bool prev = g_prev_cg_down.exchange(down, std::memory_order_acq_rel);
  return down && !prev;
}

float pq_to_srgb_u8_f(float pq) {
  float v = std::clamp(pq, 0.0f, 1.0f);
  const float m1 = 0.1593017578125f;
  const float m2 = 78.84375f;
  const float c1 = 0.8359375f;
  const float c2 = 18.8515625f;
  const float c3 = 18.6875f;
  float p = powf(v, 1.0f / m2);
  float num = std::max(0.0f, p - c1);
  float den = std::max(1e-6f, c2 - c3 * p);
  float nits = powf(num / den, 1.0f / m1) * 10000.0f;
  float lin = nits / 203.0f;
  float mapped = lin / (1.0f + lin * 0.25f);
  return powf(std::clamp(mapped, 0.0f, 1.0f), 1.0f / 2.2f);
}

float diag_h2f(uint16_t h) {
  __fp16 v;
  memcpy(&v, &h, 2);
  return (float)v;
}

uint8_t to_u8(float v) {
  return (uint8_t)std::clamp<int>((int)lrintf(std::clamp(v, 0.0f, 1.0f) * 255.0f), 0, 255);
}

void unpack_pixel_rgba8(MTLPixelFormat f, const uint8_t *p, bool hdr10, uint8_t out[4]) {
  out[0] = out[1] = out[2] = 0;
  out[3] = 255;
  switch (f) {
  case MTLPixelFormatBGRA8Unorm:
  case MTLPixelFormatBGRA8Unorm_sRGB:
    out[0] = p[2]; out[1] = p[1]; out[2] = p[0]; out[3] = 255;
    return;
  case MTLPixelFormatRGBA8Unorm:
  case MTLPixelFormatRGBA8Unorm_sRGB:
    out[0] = p[0]; out[1] = p[1]; out[2] = p[2]; out[3] = 255;
    return;
  case MTLPixelFormatRGB10A2Unorm: {
    uint32_t v = 0;
    memcpy(&v, p, 4);
    float r = (v & 1023u) / 1023.0f;
    float g = ((v >> 10) & 1023u) / 1023.0f;
    float b = ((v >> 20) & 1023u) / 1023.0f;
    if (hdr10) { r = pq_to_srgb_u8_f(r); g = pq_to_srgb_u8_f(g); b = pq_to_srgb_u8_f(b); }
    out[0] = to_u8(r); out[1] = to_u8(g); out[2] = to_u8(b); out[3] = 255;
    return;
  }
  case MTLPixelFormatBGR10A2Unorm: {
    uint32_t v = 0;
    memcpy(&v, p, 4);
    float b = (v & 1023u) / 1023.0f;
    float g = ((v >> 10) & 1023u) / 1023.0f;
    float r = ((v >> 20) & 1023u) / 1023.0f;
    if (hdr10) { r = pq_to_srgb_u8_f(r); g = pq_to_srgb_u8_f(g); b = pq_to_srgb_u8_f(b); }
    out[0] = to_u8(r); out[1] = to_u8(g); out[2] = to_u8(b); out[3] = 255;
    return;
  }
  case MTLPixelFormatRGBA16Float: {
    const uint16_t *h = (const uint16_t *)p;
    for (int i = 0; i < 3; i++) {
      float v = diag_h2f(h[i]);
      if (!std::isfinite(v)) v = 0.0f;
      v = std::max(0.0f, v);
      v = v / (1.0f + v * 0.25f);
      out[i] = to_u8(powf(std::clamp(v, 0.0f, 1.0f), 1.0f / 2.2f));
    }
    out[3] = 255;
    return;
  }
  default:
    return;
  }
}

void write_log_tail(const std::string &dst_path) {
  const char *lp = getenv("STEAMPLAY_LOG");
  if (!lp || !*lp) return;
  FILE *in = fopen(lp, "rb");
  if (!in) return;
  fseek(in, 0, SEEK_END);
  long sz = ftell(in);
  long start = sz > 131072 ? sz - 131072 : 0;
  fseek(in, start, SEEK_SET);
  std::string buf((size_t)(sz - start), '\0');
  if (!buf.empty()) fread(buf.data(), 1, buf.size(), in);
  fclose(in);
  std::vector<size_t> nl;
  for (size_t i = 0; i < buf.size(); i++) if (buf[i] == '\n') nl.push_back(i);
  size_t cut = 0;
  if (nl.size() > 350) cut = nl[nl.size() - 350] + 1;
  FILE *out = fopen(dst_path.c_str(), "wb");
  if (out) {
    fwrite(buf.data() + cut, 1, buf.size() - cut, out);
    fclose(out);
  }
}

void finalize_session_locked(double now, bool trigger_end_peek) {
  if (!g_recording.exchange(false, std::memory_order_acq_rel)) return;
  g_full_recording.store(false, std::memory_order_release);

  const double elapsed = std::max(0.001, now - g_rec_start_ts.load(std::memory_order_relaxed));
  const uint64_t frames = g_rec_frames;
  std::string dir = g_session_dir;
  std::vector<double> dts;
  dts.swap(g_dt_ms);
  if (g_timeline_fp) {
    fclose(g_timeline_fp);
    g_timeline_fp = nullptr;
  }
  const uint32_t w = g_last_w, h = g_last_h;
  const bool hdr10 = g_last_hdr10;
  const std::string dev = g_dev_name;
  const uint64_t peak_vram = g_peak_vram_mb;
  const int peak_therm = g_peak_thermal;
  const uint32_t shots = g_shot_count;

  if (trigger_end_peek && elapsed >= 1.5) {
    std::string end_layers = dir + "/layers_end";
    mkdir_p(end_layers);
    peek_arm_dir(end_layers, "end", true);
  }

  std::string pp = pass_profile_report((double)std::max<uint64_t>(1, frames));
  g_saved_until.store(now + 3.2, std::memory_order_release);

  std::thread([dir, elapsed, frames, dts = std::move(dts), pp = std::move(pp),
               w, h, hdr10, dev, peak_vram, peak_therm, shots]() mutable {
    pso_qos_pin_ecore("tessera.diag_io");
    if (!pp.empty()) {
      FILE *pf = fopen((dir + "/gpu_profile.txt").c_str(), "wb");
      if (pf) {
        fprintf(pf, "%s\n", pp.c_str());
        fclose(pf);
      }
    }
    write_log_tail(dir + "/log_tail.txt");

    double avg_fps = frames / elapsed;
    double med = 0, p95 = 0, p99 = 0, worst = 0, best = 0;
    if (!dts.empty()) {
      std::sort(dts.begin(), dts.end());
      best = dts.front();
      med = dts[dts.size() / 2];
      p95 = dts[(size_t)(dts.size() * 0.95)];
      p99 = dts[(size_t)std::min(dts.size() - 1, (size_t)(dts.size() * 0.99))];
      worst = dts.back();
    }

    FILE *sf = fopen((dir + "/summary.txt").c_str(), "wb");
    if (sf) {
      fprintf(sf, "Tessera-macos Scene Diagnostic Bundle\n");
      fprintf(sf, "=====================================\n");
      fprintf(sf, "AppID: %s\n", diag_app_tag().c_str());
      fprintf(sf, "API: Direct3D 12 -> Metal 4\n");
      fprintf(sf, "GPU: %s\n", dev.empty() ? "Apple Silicon" : dev.c_str());
      fprintf(sf, "Swapchain: %ux%u (%s)\n", w, h, hdr10 ? "HDR10 PQ" : "SDR");
      fprintf(sf, "Duration: %.2f s\n", elapsed);
      fprintf(sf, "Frames: %llu (avg %.2f fps)\n", (unsigned long long)frames, avg_fps);
      fprintf(sf, "FrameTime ms: best=%.2f median=%.2f p95=%.2f p99=%.2f worst=%.2f\n", best, med, p95, p99, worst);
      fprintf(sf, "Peak Metal Allocated: %llu MB\n", (unsigned long long)peak_vram);
      fprintf(sf, "Peak Thermal State: %d\n", peak_therm);
      fprintf(sf, "Frame PNGs Captured: %u\n", shots);
      fprintf(sf, "\nFiles:\n");
      fprintf(sf, "  summary.txt          - this report\n");
      fprintf(sf, "  timeline.csv         - per-frame FPS/dt/VRAM/thermal timeline\n");
      fprintf(sf, "  gpu_profile.txt      - MTL4CounterHeap GPU pass & transition breakdown\n");
      fprintf(sf, "  nan_scan.txt         - GPU NaN/Inf/HDR spike scan\n");
      fprintf(sf, "  layers_start/        - GPU render target & UAV pass readbacks at start\n");
      if (elapsed >= 1.5) fprintf(sf, "  layers_end/          - GPU render target & UAV pass readbacks at stop\n");
      fprintf(sf, "  frames/              - swapchain PNG snapshots (start, 1/sec, end)\n");
      if (diag_full_enabled()) fprintf(sf, "  shaders/             - DXIL shaders compiled during recording\n");
      fprintf(sf, "  log_tail.txt         - recent game/runtime log tail\n");
      fprintf(sf, "\nEnvironment:\n");
      if (environ) {
        for (char **ep = environ; *ep; ++ep) {
          if (strncmp(*ep, "D3D12MTL_", 9) == 0 || strncmp(*ep, "D3D12METAL_", 11) == 0 ||
              strncmp(*ep, "TESSERA_", 8) == 0 || strncmp(*ep, "MTL_", 4) == 0 ||
              strncmp(*ep, "WINE_DXMSYNC", 12) == 0 || strncmp(*ep, "FEX_", 4) == 0 ||
              strncmp(*ep, "CROSSARCH_", 10) == 0) {
            fprintf(sf, "  %s\n", *ep);
          }
        }
      }
      fclose(sf);
    }
    BLOG("DIAG SAVED (%llu frames, %.1fs, avg %.1f fps) -> %s",
         (unsigned long long)frames, elapsed, avg_fps, dir.c_str());
  }).detach();
}

void diag_atexit_flush() {
  if (!g_recording.load(std::memory_order_acquire)) return;
  std::lock_guard<std::mutex> g(g_diag_mu);
  finalize_session_locked(CACurrentMediaTime(), false);
}

void start_session_locked(SwapChain *S, id<MTLTexture> shown, double now) {
  if (!g_atexit_reg) {
    g_atexit_reg = true;
    std::atexit(diag_atexit_flush);
  }
  const uint32_t seq = g_session_seq.fetch_add(1, std::memory_order_relaxed) + 1;
  std::string dir = diag_root_dir() + "/" + diag_app_tag() + "_" + timestamp_slug() + "_" + std::to_string(seq);
  mkdir_p(dir);
  mkdir_p(dir + "/frames");
  mkdir_p(dir + "/layers_start");
  if (diag_full_enabled()) {
    mkdir_p(dir + "/shaders");
    g_shader_dir = dir + "/shaders";
  } else {
    g_shader_dir.clear();
  }

  g_session_dir = dir;
  g_dt_ms.clear();
  g_dt_ms.reserve(2048);
  g_rec_frames = 0;
  g_shot_count = 0;
  g_prev_frame_ts = now;
  g_last_shot_ts = now;
  g_peak_vram_mb = 0;
  g_peak_thermal = 0;
  g_last_w = shown ? (uint32_t)shown.width : (S ? S->width : 0);
  g_last_h = shown ? (uint32_t)shown.height : (S ? S->height : 0);
  g_last_hdr10 = S ? S->hdr10_active : false;
  if (S && S->device && S->device->mtl) g_dev_name = S->device->mtl.name.UTF8String;

  (void)pass_profile_report(1.0);
  g_timeline_fp = fopen((dir + "/timeline.csv").c_str(), "wb");
  if (g_timeline_fp) {
    fprintf(g_timeline_fp, "frame,elapsed_s,dt_ms,fps,vram_mb,thermal,hdr10,w,h\n");
  }

  g_rec_start_ts.store(now, std::memory_order_release);
  g_recording.store(true, std::memory_order_release);
  g_full_recording.store(diag_full_enabled(), std::memory_order_release);
  g_saved_until.store(0.0, std::memory_order_release);

  g_pending_shot_path = dir + "/frames/frame_0000_start.png";
  g_shot_count = 1;
  peek_arm_dir(dir + "/layers_start", "start", true);
  nan_scan_arm_dir(dir);
  BLOG("DIAG REC started -> %s (press Option+D or F10 again to stop)", dir.c_str());
}

}

bool diag_enabled() {
  static const bool on = [] {
    const char *e = getenv("D3D12MTL_DIAG");
    if (!e || !*e) e = getenv("TESSERA_DIAG");
    return e && e[0] != '\0' && e[0] != '0';
  }();
  return on;
}

bool diag_full_enabled() {
  static const bool full = [] {
    const char *e = getenv("D3D12MTL_DIAG");
    if (!e || !*e) e = getenv("TESSERA_DIAG");
    return e && (strcasecmp(e, "full") == 0 || strcmp(e, "2") == 0);
  }();
  return full;
}

bool diag_is_recording() {
  return g_recording.load(std::memory_order_acquire);
}

std::string diag_shader_dump_dir() {
  if (!g_full_recording.load(std::memory_order_acquire)) return {};
  std::lock_guard<std::mutex> g(g_diag_mu);
  return g_shader_dir;
}

bool diag_write_png_rgba8(const std::string &path, const uint8_t *rgba, uint32_t w, uint32_t h, uint32_t bpr) {
  if (!rgba || !w || !h) return false;
  @autoreleasepool {
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    if (!cs) return false;
    CGDataProviderRef prov = CGDataProviderCreateWithData(nullptr, rgba, (size_t)bpr * h, nullptr);
    CGImageRef img = CGImageCreate(w, h, 8, 32, bpr, cs,
                                   (CGBitmapInfo)((uint32_t)kCGBitmapByteOrderDefault | (uint32_t)kCGImageAlphaNoneSkipLast),
                                   prov, nullptr, false, kCGRenderingIntentDefault);
    bool ok = false;
    if (img) {
      NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
      CGImageDestinationRef dst = CGImageDestinationCreateWithURL((__bridge CFURLRef)url,
                                                                  (__bridge CFStringRef)UTTypePNG.identifier,
                                                                  1, nullptr);
      if (dst) {
        CGImageDestinationAddImage(dst, img, nullptr);
        ok = CGImageDestinationFinalize(dst);
        CFRelease(dst);
      }
      CGImageRelease(img);
    }
    if (prov) CGDataProviderRelease(prov);
    CGColorSpaceRelease(cs);
    return ok;
  }
}

void diag_on_present_begin(SwapChain *S, Queue *q, id<MTLTexture> shown, uint32_t present_flags) {
  if (!diag_enabled()) return;
  const double now = CACurrentMediaTime();
  const bool cg_edge = poll_cg_diag_hotkey();
  const bool win_edge = (present_flags & D3DMTL_PRESENT_DIAG_TOGGLE) != 0;
  bool want_toggle = false;
  if (cg_edge || win_edge) {
    const double prev = g_last_toggle_ts.load(std::memory_order_relaxed);
    if (now - prev >= 0.35) {
      g_last_toggle_ts.store(now, std::memory_order_relaxed);
      want_toggle = true;
    }
  }

  std::lock_guard<std::mutex> g(g_diag_mu);
  if (want_toggle) {
    if (!g_recording.load(std::memory_order_acquire)) {
      start_session_locked(S, shown, now);
      return;
    } else {
      g_pending_shot_path = g_session_dir + "/frames/frame_end.png";
      g_shot_count++;
      finalize_session_locked(now, true);
      return;
    }
  }

  if (!g_recording.load(std::memory_order_acquire)) return;

  const double dt = (g_rec_frames > 0) ? (now - g_prev_frame_ts) * 1000.0 : 0.0;
  g_prev_frame_ts = now;
  const double elapsed = now - g_rec_start_ts.load(std::memory_order_relaxed);
  if (g_rec_frames > 0 && dt > 0.0 && dt < 10000.0) g_dt_ms.push_back(dt);
  g_rec_frames++;

  const uint64_t vram_mb = (S && S->device && S->device->mtl)
                               ? (uint64_t)S->device->mtl.currentAllocatedSize / (1024ull * 1024ull)
                               : 0;
  const int therm = (int)[NSProcessInfo processInfo].thermalState;
  if (vram_mb > g_peak_vram_mb) g_peak_vram_mb = vram_mb;
  if (therm > g_peak_thermal) g_peak_thermal = therm;
  g_last_w = shown ? (uint32_t)shown.width : g_last_w;
  g_last_h = shown ? (uint32_t)shown.height : g_last_h;
  g_last_hdr10 = S ? S->hdr10_active : g_last_hdr10;

  if (g_timeline_fp) {
    const double fps = dt > 0.01 ? (1000.0 / dt) : 0.0;
    fprintf(g_timeline_fp, "%llu,%.4f,%.3f,%.2f,%llu,%d,%d,%u,%u\n",
            (unsigned long long)g_rec_frames, elapsed, dt, fps,
            (unsigned long long)vram_mb, therm, g_last_hdr10 ? 1 : 0, g_last_w, g_last_h);
  }

  if (g_pending_shot_path.empty() && g_shot_count < kMaxPeriodicShots &&
      (now - g_last_shot_ts) >= kPeriodicShotIntervalSec) {
    g_last_shot_ts = now;
    char fname[64];
    snprintf(fname, sizeof(fname), "/frames/frame_%04u_%.1fs.png", g_shot_count, elapsed);
    g_pending_shot_path = g_session_dir + fname;
    g_shot_count++;
  }

  if (elapsed >= kMaxRecordSec) {
    g_pending_shot_path = g_session_dir + "/frames/frame_end.png";
    g_shot_count++;
    finalize_session_locked(now, true);
  }
}

bool diag_wants_frame_capture(std::string *out_path) {
  if (!diag_enabled()) return false;
  std::lock_guard<std::mutex> g(g_diag_mu);
  if (g_pending_shot_path.empty()) return false;
  if (out_path) *out_path = std::move(g_pending_shot_path);
  g_pending_shot_path.clear();
  return true;
}

void diag_capture_if_pending(SwapChain *S, Queue *q, id<MTLTexture> src) {
  if (!diag_enabled() || !S || !q || !src || !S->device) return;
  std::string path;
  if (!diag_wants_frame_capture(&path)) return;
  const uint32_t bpp = bytes_per_pixel(src.pixelFormat);
  if (!bpp) return;
  const uint32_t w = (uint32_t)src.width, h = (uint32_t)src.height;
  const uint32_t bpr = (w * bpp + 255u) & ~255u;
  id<MTLBuffer> buf = [S->device->mtl newBufferWithLength:(NSUInteger)bpr * h options:MTLResourceStorageModeShared];
  if (!buf) return;
  std::lock_guard<QueueMutex> g(q->lock);
  S->device->add(buf);
  S->device->commit_residency();
  id<MTL4CommandAllocator> alloc = q->acquire_allocator();
  id<MTL4CommandBuffer> cb = [S->device->mtl newCommandBuffer];
  [cb beginCommandBufferWithAllocator:alloc];
  if (id<MTLResidencySet> rs = S->device->residency) [cb useResidencySet:rs];
  id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
  [ce barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
  [ce copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
           sourceSize:MTLSizeMake(w, h, 1) toBuffer:buf destinationOffset:0
  destinationBytesPerRow:bpr destinationBytesPerImage:(NSUInteger)bpr * h];
  [ce endEncoding];
  [cb endCommandBuffer];
  id<MTL4CommandBuffer> cbs[] = {cb};
  [q->mtl commit:cbs count:1];
  q->submits++;
  [q->mtl signalEvent:q->timeline value:q->submits];
  q->release_allocator(alloc, q->submits);
  diag_submit_frame_buffer(S->device, q->timeline, q->submits, buf, src.pixelFormat, w, h, bpr, S->hdr10_active, std::move(path));
}

void diag_submit_frame_buffer(Device *d, id<MTLSharedEvent> ev, uint64_t done_at, id<MTLBuffer> buf,
                              MTLPixelFormat fmt, uint32_t w, uint32_t h, uint32_t bpr, bool hdr10, std::string path) {
  if (!d || !ev || !buf || path.empty()) return;
  std::thread([d, ev, done_at, buf, fmt, w, h, bpr, hdr10, path = std::move(path)]() {
    pso_qos_pin_ecore("tessera.diag_io");
    @autoreleasepool {
      if ([ev waitUntilSignaledValue:done_at timeoutMS:2500]) {
        const uint32_t bpp = bytes_per_pixel(fmt);
        if (bpp) {
          const uint32_t out_bpr = w * 4u;
          std::vector<uint8_t> rgba((size_t)out_bpr * h);
          const uint8_t *src = (const uint8_t *)buf.contents;
          for (uint32_t y = 0; y < h; y++) {
            const uint8_t *sr = src + (size_t)y * bpr;
            uint8_t *dr = rgba.data() + (size_t)y * out_bpr;
            for (uint32_t x = 0; x < w; x++) unpack_pixel_rgba8(fmt, sr + (size_t)x * bpp, hdr10, dr + (size_t)x * 4u);
          }
          diag_write_png_rgba8(path, rgba.data(), w, h, out_bpr);
        }
      }
      d->remove(buf);
    }
  }).detach();
}

int diag_osd_state(float *pulse_out) {
  if (!diag_enabled()) return 0;
  const double now = CACurrentMediaTime();
  if (g_recording.load(std::memory_order_acquire)) {
    if (pulse_out) *pulse_out = 0.5f + 0.5f * sinf((float)(now * 4.5));
    return 1;
  }
  const double until = g_saved_until.load(std::memory_order_acquire);
  if (until > now) {
    if (pulse_out) *pulse_out = (float)std::clamp(until - now, 0.0, 1.0);
    return 2;
  }
  return 0;
}

}
