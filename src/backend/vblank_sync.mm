#include "vblank_sync.hpp"
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#import <CoreVideo/CoreVideo.h>
#import <QuartzCore/QuartzCore.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace d3d12mtl::backend {

namespace {

struct VBlankState {
  std::mutex lock;
  std::condition_variable cv;
  CVDisplayLinkRef link = nullptr;
  uint64_t seq = 0;
  double last_wait_t = 0.0;
  double hz = 60.0;
  bool running = false;
  bool shutting_down = false;
};

static VBlankState &vb_state() {
  static auto *s = new VBlankState;
  return *s;
}

static CVReturn vblank_callback(CVDisplayLinkRef link, const CVTimeStamp *,
                                const CVTimeStamp *out_ts, CVOptionFlags,
                                CVOptionFlags *, void *) {
  VBlankState &s = vb_state();
  bool should_stop = false;
  {
    std::lock_guard<std::mutex> g(s.lock);
    s.seq++;
    if (out_ts && out_ts->videoRefreshPeriod > 0 && out_ts->videoTimeScale > 0) {
      const double cur_hz = (double)out_ts->videoTimeScale / (double)out_ts->videoRefreshPeriod;
      if (cur_hz >= 24.0 && cur_hz <= 480.0) s.hz = cur_hz;
    }
    const double now = CACurrentMediaTime();
    if (s.last_wait_t > 0.0 && now - s.last_wait_t > 2.0) {
      should_stop = true;
      s.running = false;
    }
  }
  s.cv.notify_all();
  if (should_stop && link) CVDisplayLinkStop(link);
  return kCVReturnSuccess;
}

static bool ensure_link_started_locked(VBlankState &s) {
  if (s.shutting_down) return false;
  if (!s.link) {
    CVDisplayLinkRef dl = nullptr;
    if (CVDisplayLinkCreateWithActiveCGDisplays(&dl) != kCVReturnSuccess || !dl)
      return false;
    CVDisplayLinkSetOutputCallback(dl, vblank_callback, nullptr);
    const CVTime nom = CVDisplayLinkGetNominalOutputVideoRefreshPeriod(dl);
    if (!(nom.flags & kCVTimeIsIndefinite) && nom.timeValue > 0 && nom.timeScale > 0) {
      const double nhz = (double)nom.timeScale / (double)nom.timeValue;
      if (nhz >= 24.0 && nhz <= 480.0) s.hz = nhz;
    }
    s.link = dl;
  }
  if (!s.running) {
    if (CVDisplayLinkStart(s.link) == kCVReturnSuccess) s.running = true;
  }
  return s.running;
}

}

uint32_t vblank_wait_next(uint32_t timeout_ms) {
  VBlankState &s = vb_state();
  const uint32_t clamp_ms = std::clamp<uint32_t>(timeout_ms ? timeout_ms : 50u, 4u, 200u);
  std::unique_lock<std::mutex> lk(s.lock);
  s.last_wait_t = CACurrentMediaTime();
  if (ensure_link_started_locked(s)) {
    const uint64_t target = s.seq + 1;
    s.cv.wait_for(lk, std::chrono::milliseconds(clamp_ms), [&] {
      return s.seq >= target || s.shutting_down;
    });
    return 0;
  }
  const double fallback_hz = (s.hz >= 24.0 && s.hz <= 480.0) ? s.hz : 60.0;
  lk.unlock();
  const uint64_t us = (uint64_t)(1000000.0 / fallback_hz);
  std::this_thread::sleep_for(std::chrono::microseconds(us));
  return 0;
}

double vblank_refresh_hz() {
  VBlankState &s = vb_state();
  std::lock_guard<std::mutex> g(s.lock);
  return s.hz;
}

void vblank_shutdown() {
  VBlankState &s = vb_state();
  CVDisplayLinkRef dl = nullptr;
  {
    std::lock_guard<std::mutex> g(s.lock);
    s.shutting_down = true;
    s.running = false;
    dl = s.link;
    s.link = nullptr;
  }
  s.cv.notify_all();
  if (dl) {
    CVDisplayLinkStop(dl);
    CVDisplayLinkRelease(dl);
  }
}

}
#pragma clang diagnostic pop
