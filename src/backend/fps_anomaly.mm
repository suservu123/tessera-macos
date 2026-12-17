#include "fps_anomaly.hpp"
#include "present_internal.hpp"
#import <Foundation/Foundation.h>
#include <algorithm>
#include <atomic>
#include <mutex>

namespace d3d12mtl::backend {

extern std::atomic<uint32_t> g_pso_in_flight;

namespace {

struct AnomalyTracker {
  std::mutex lock;
  double window_t0 = 0.0;
  uint32_t window_frames = 0;
  double baseline_fps = 0.0;
  double last_report_t = 0.0;
};

static AnomalyTracker &tracker() {
  static auto *t = new AnomalyTracker;
  return *t;
}

}

void fps_anomaly_note_present(Device *d, double now_s) {
  static const bool enabled = [] {
    const char *e = getenv("D3D12MTL_FPS_ANOMALY");
    return !e || e[0] != '0';
  }();
  if (!enabled || now_s <= 0.0) return;

  AnomalyTracker &t = tracker();
  std::lock_guard<std::mutex> g(t.lock);
  if (t.window_t0 <= 0.0) {
    t.window_t0 = now_s;
    t.window_frames = 1;
    return;
  }
  t.window_frames++;
  const double dt = now_s - t.window_t0;
  if (dt < 1.0) return;

  const double cur_fps = (double)t.window_frames / dt;
  t.window_t0 = now_s;
  t.window_frames = 0;

  if (t.baseline_fps <= 0.0) {
    t.baseline_fps = cur_fps;
    return;
  }

  const bool sharp_drop = t.baseline_fps >= 24.0 && cur_fps < t.baseline_fps * 0.58 &&
                          (t.baseline_fps - cur_fps) >= 12.0;
  if (sharp_drop && (now_s - t.last_report_t) >= 5.0) {
    t.last_report_t = now_s;
    const PowerThermalSnapshot pt = pacing_power_thermal_snapshot();
    const bool lp = [[NSProcessInfo processInfo] isLowPowerModeEnabled];
    const uint32_t mp = d ? d->mem_pressure.load(std::memory_order_relaxed) : 0u;
    const uint32_t pso_q = g_pso_in_flight.load(std::memory_order_relaxed);
    BLOG("anomaly: FPS fell from %.1f to %.1f (thermal=%d low_power=%d battery=%d mem_pressure=%u pso_inflight=%u)",
         t.baseline_fps, cur_fps, pt.thermal_state, lp ? 1 : 0, pt.on_battery ? 1 : 0, mp, pso_q);
  }
  const double alpha = (cur_fps > t.baseline_fps) ? 0.25 : 0.08;
  t.baseline_fps += alpha * (cur_fps - t.baseline_fps);
}

}
