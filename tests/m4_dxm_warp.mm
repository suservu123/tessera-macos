#import <AppKit/AppKit.h>
#include "dxm_warp.hpp"
#include <cstdio>
#include <cstring>
#include <vector>

using namespace d3d12mtl::backend;
namespace d3d12mtl::backend { double live_value(const char *, double def) { return def; } }

static int failures = 0;
#define CHECK(c, ...) do { bool ok = (c); printf("%s: ", ok ? "PASS" : "FAIL"); printf(__VA_ARGS__); puts(""); failures += !ok; } while (0)

struct Mat { double v[4][4]; };
static Mat mul(const Mat &a, const Mat &b) {
  Mat r{};
  for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) for (int k = 0; k < 4; k++) r.v[i][j] += a.v[i][k] * b.v[k][j];
  return r;
}
// Row vectors, reversed infinite depth, camera turned right by yaw and up by pitch since the previous frame.
static void clip_to_prev(double yaw, double pitch, double aspect, float out[16]) {
  const double f = 1.0, n = 0.1, cy = cos(yaw), sy = sin(yaw), cp = cos(pitch), sp = sin(pitch);
  const Mat inv_proj = {{{aspect / f, 0, 0, 0}, {0, 1 / f, 0, 0}, {0, 0, 0, 1 / n}, {0, 0, 1, 0}}};
  const Mat proj = {{{f / aspect, 0, 0, 0}, {0, f, 0, 0}, {0, 0, 0, 1}, {0, 0, n, 0}}};
  const Mat ry = {{{cy, 0, -sy, 0}, {0, 1, 0, 0}, {sy, 0, cy, 0}, {0, 0, 0, 1}}};
  const Mat rx = {{{1, 0, 0, 0}, {0, cp, -sp, 0}, {0, sp, cp, 0}, {0, 0, 0, 1}}};
  const Mat m = mul(mul(mul(inv_proj, rx), ry), proj);
  for (int i = 0; i < 16; i++) out[i] = (float)m.v[i / 4][i % 4];
}

static void tracker_tests() {
  for (int lag = 0; lag < 3; lag++) {
    WarpTracker t;
    const double gx = 0.0015, gy = -0.002, dt = 1 / 30.0;
    std::vector<double> mx, my;
    double sx = 0, sy = 0;
    auto speed = [](int f, double p) { return 12 + 9 * sin(f * 0.37 + p); };
    for (int f = 0; f < 60; f++) {
      for (int i = 1; i <= 4; i++) t.mouse(f * dt + i * dt / 4 - 1e-4, speed(f, 0) / 4, speed(f, 2) / 4);
      mx.push_back(speed(f, 0)); my.push_back(speed(f, 2));
      sx = f >= lag ? gx * mx[f - lag] : 0; sy = f >= lag ? gy * my[f - lag] : 0;
      t.frame((f + 1) * dt, (float)sx, (float)sy, false);
    }
    double wx = 0, wy = 0;
    for (int k = 0; k < lag; k++) { wx += gx * mx[59 - k]; wy += gy * my[59 - k]; }
    const double want = (wx * sx + wy * sy) / (sx * sx + sy * sy), got = t.amount(60 * dt + 0.001);
    CHECK(t.locked() && fabs(got - want) < 0.05, "tracker finds a mouse lag of %d frames (amount %.3f, expected %.3f)", lag, got, want);
    t.mouse(60 * dt + 0.004, -10, 0);
    const double back = t.amount(60 * dt + 0.005), dw = -10 * gx * sx / (sx * sx + sy * sy);
    CHECK(fabs(back - got - dw) < 0.05, "a late move back pulls the picture back (%.3f)", back - got);
    CHECK(t.amount(60 * dt + 1) == 0, "an old frame is not moved");
    t.frame(61 * dt, 0.01f, 0, true);
    CHECK(t.amount(61 * dt + 0.01) == 0, "a scene cut is not moved");
  }
  WarpTracker still;
  for (int f = 0; f < 60; f++) still.frame(f / 30.0, 0.02f, 0, false);
  CHECK(!still.locked() && still.amount(2.0) == 0, "camera moving without the mouse (gamepad, cutscene) is not moved");
}

static double seen_x, seen_y;
static int handled;
@interface HandlesAll : NSApplication
@end
@implementation HandlesAll
- (void)sendEvent:(NSEvent *)e { handled++; }
@end

static void mouse_tests() {
  NSApplication *app = [HandlesAll sharedApplication];
  warp_watch_mouse([](double dx, double dy) { seen_x += dx; seen_y += dy; });
  CGEventRef e = CGEventCreateMouseEvent(nullptr, kCGEventMouseMoved, CGPointMake(10, 10), kCGMouseButtonLeft);
  CGEventSetIntegerValueField(e, kCGMouseEventDeltaX, 7);
  CGEventSetIntegerValueField(e, kCGMouseEventDeltaY, -3);
  [app sendEvent:[NSEvent eventWithCGEvent:e]];
  CFRelease(e);
  CHECK(seen_x == 7 && seen_y == -3 && handled == 1, "mouse motion is read and still reaches the app (%.0f, %.0f, %d)", seen_x, seen_y, handled);
}

int main() {
  @autoreleasepool {
    tracker_tests();
    mouse_tests();
    NSError *err = nil;
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    id<MTL4Compiler> compiler = [dev newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&err];
    id<MTL4CommandQueue> q = [dev newMTL4CommandQueue];
    id<MTL4CommandAllocator> alloc = [dev newCommandAllocator];
    id<MTLSharedEvent> ev = [dev newSharedEvent];
    uint64_t sig = 0;
    const uint32_t W = 1728, H = 1117;
    const double aspect = (double)W / H;
    std::vector<uint8_t> clean(W * H * 4), full;
    for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) {
      uint8_t *p = &clean[(y * W + x) * 4];
      p[0] = 60; p[1] = (uint8_t)(20 + y * 200 / H); p[2] = (uint8_t)(20 + x * 200 / W); p[3] = 255;
      if (abs((int)x - (int)W / 2) < 3 || abs((int)y - (int)H / 2) < 3) p[0] = 250;
    }
    full = clean;
    for (uint32_t y = 100; y < 160; y++) for (uint32_t x = 100; x < 400; x++) memset(&full[(y * W + x) * 4], 255, 4);
    std::vector<float> dz(W / 2 * (H / 2), 0.f);
    auto tex = [&](MTLPixelFormat f, uint32_t w, uint32_t h, const void *data) {
      MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];
      td.storageMode = MTLStorageModeShared;
      id<MTLTexture> t = [dev newTextureWithDescriptor:td];
      [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:data bytesPerRow:w * 4];
      return t;
    };
    id<MTLBuffer> rb = [dev newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared];
    id<MTLTexture> depth = tex(MTLPixelFormatR32Float, W / 2, H / 2, dz.data());
    for (MTLPixelFormat fmt : {MTLPixelFormatBGRA8Unorm, MTLPixelFormatBGRA8Unorm_sRGB}) {
      id<MTLTexture> tf = tex(fmt, W, H, full.data()), tc = tex(fmt, W, H, clean.data());
      DxmWarpRuntime rt;
      std::string e;
      if (!rt.initialize(dev, compiler, W, H, fmt, e)) { printf("FAIL: initialize: %s\n", e.c_str()); return 1; }
      id<MTLResidencySet> set = [dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&err];
      for (id<MTLAllocation> a : {(id<MTLAllocation>)tf, (id<MTLAllocation>)tc, (id<MTLAllocation>)depth, (id<MTLAllocation>)rb}) [set addAllocation:a];
      rt.residency(set, true);
      [set commit];
      double gpu_ms = 0;
      auto run = [&](double yaw, double pitch, float amount) {
        float m[16];
        clip_to_prev(yaw, pitch, aspect, m);
        [alloc reset];
        id<MTL4CommandBuffer> cb = [dev newCommandBuffer];
        [cb beginCommandBufferWithAllocator:alloc];
        [cb useResidencySet:set];
        id<MTLTexture> out = nil;
        for (int i = 0; i < 8; i++) out = rt.encode(cb, tf, tf, tc, depth, W / 2, H / 2, m, amount);
        id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
        [ce copyFromTexture:out sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
                   toBuffer:rb destinationOffset:0 destinationBytesPerRow:W * 4 destinationBytesPerImage:W * H * 4];
        [ce endEncoding];
        [cb endCommandBuffer];
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        MTL4CommitOptions *opt = [MTL4CommitOptions new];
        [opt addFeedbackHandler:^(id<MTL4CommitFeedback> f) {
          gpu_ms = (f.GPUEndTime - f.GPUStartTime) * 1000 / 8;
          if (f.error) { printf("FAIL: GPU: %s\n", f.error.localizedDescription.UTF8String); failures++; }
          dispatch_semaphore_signal(done);
        }];
        id<MTL4CommandBuffer> cbs[] = {cb};
        [q commit:cbs count:1 options:opt];
        [q signalEvent:ev value:++sig];
        if (![ev waitUntilSignaledValue:sig timeoutMS:5000]) { printf("FAIL: GPU timeout\n"); exit(1); }
        dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC));
        std::vector<uint8_t> r(W * H * 4);
        memcpy(r.data(), rb.contents, r.size());
        return r;
      };
      auto line_x = [&](const std::vector<uint8_t> &r) { double s = 0, n = 0; for (uint32_t x = 200; x < W - 200; x++) { double v = r[((H / 4 * 3) * W + x) * 4]; if (v > 100) { s += (v - 60) * (x + 0.5); n += v - 60; } } return s / n - W / 2.0; };
      auto line_y = [&](const std::vector<uint8_t> &r) { double s = 0, n = 0; for (uint32_t y = 200; y < H - 200; y++) { double v = r[(y * W + W / 4 * 3) * 4]; if (v > 100) { s += (v - 60) * (y + 0.5); n += v - 60; } } return s / n - H / 2.0; };
      const char *name = fmt == MTLPixelFormatBGRA8Unorm ? "BGRA8" : "BGRA8 sRGB";
      const auto same = run(0, 0, 1);
      int worst = 0;
      for (size_t i = 0; i < same.size(); i++) worst = std::max(worst, abs(same[i] - full[i]));
      CHECK(worst <= 1, "%s: no camera motion leaves the picture as it is (worst %d)", name, worst);
      const double px = tan(0.02) / aspect * W / 2, x0 = line_x(full), y0 = line_y(full);
      const auto right = run(0.02, 0, 1);
      CHECK(fabs(line_x(right) - x0 + px) < 1.0, "%s: turning right moves the picture left by %.1f px (expected %.1f)", name, x0 - line_x(right), px);
      const auto left = run(0.02, 0, -1);
      CHECK(fabs(line_x(left) - x0 - px) < 1.0, "%s: turning back moves it right by %.1f px", name, line_x(left) - x0);
      const auto half = run(0.02, 0, 0.5f);
      CHECK(fabs(line_x(half) - x0 + px / 2) < 1.0, "%s: half the motion is half the shift (%.1f px)", name, x0 - line_x(half));
      const auto up = run(0, 0.02, 1);
      const double py = tan(0.02) * H / 2;
      CHECK(fabs(line_y(up) - y0 - py) < 1.0, "%s: turning up moves the picture down by %.1f px (expected %.1f)", name, line_y(up) - y0, py);
      int moved = 0, ghost = 0, black = 0;
      for (uint32_t y = 100; y < 160; y++) for (uint32_t x = 100; x < 400; x++) moved += right[(y * W + x) * 4] != 255;
      for (uint32_t y = 90; y < 170; y++) for (uint32_t x = 60; x < 440; x++)
        if (y < 100 || y >= 160 || x < 100 || x >= 400) ghost += right[(y * W + x) * 4] > 120;
      for (uint32_t y = 0; y < H; y++) black += right[(y * W + W - 1) * 4 + 2] < 200;
      CHECK(moved == 0 && ghost == 0, "%s: the HUD stays and leaves no copy (%d moved, %d copied pixels)", name, moved, ghost);
      CHECK(black == 0, "%s: the uncovered screen edge is filled (%d holes)", name, black);
      printf("%s: %.3f ms of GPU time at %ux%u\n", name, gpu_ms, W, H);
    }
  }
  printf(failures ? "m4_dxm_warp: %d FAILED\n" : "m4_dxm_warp: all passed\n", failures);
  return failures != 0;
}
