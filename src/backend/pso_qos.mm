#include "pso_qos.hpp"
#include "backend.hpp"
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <pthread.h>
#include <pthread/qos.h>
#include <sys/sysctl.h>
#import <QuartzCore/QuartzCore.h>

namespace d3d12mtl::backend {

extern std::atomic<uint32_t> g_pso_in_flight;

namespace {

enum class PsoQosPolicy : uint8_t {
  Auto = 0,
  Background = 1,
  Utility = 2,
  Fast = 3,
};

PsoQosPolicy parse_policy() {
  const char *e = getenv("D3D12MTL_PSO_QOS");
  if (!e || !*e) return PsoQosPolicy::Auto;
  if (!strcmp(e, "bg") || !strcmp(e, "background") || !strcmp(e, "ecore")) return PsoQosPolicy::Background;
  if (!strcmp(e, "utility") || !strcmp(e, "util")) return PsoQosPolicy::Utility;
  if (!strcmp(e, "fast") || !strcmp(e, "burst") || !strcmp(e, "pcore")) return PsoQosPolicy::Fast;
  return PsoQosPolicy::Auto;
}

int max_compile_override() {
  const char *e = getenv("D3D12MTL_MAX_COMPILE");
  if (!e || !*e) return -1;
  return e[0] == '0' ? 0 : 1;
}

struct QosState {
  std::mutex lock;
  double window_t0 = 0.0;
  double last_present_t = 0.0;
  uint32_t window_frames = 0;
  uint32_t total_presents = 0;
  uint32_t active_windows = 0;
  bool max_compile_on = true;
};

QosState &state() {
  static auto *s = new QosState;
  return *s;
}

std::atomic<uint8_t> g_tier{(uint8_t)PsoQosTier::Utility};
std::atomic<int> g_gpu_busy_pct{-1};
std::atomic<void (*)()> g_wake_cb{nullptr};

void apply_tier(Device *d, PsoQosTier tier, bool want_max_compile, uint32_t in_flight) {
  const uint8_t prev = g_tier.exchange((uint8_t)tier, std::memory_order_acq_rel);
  const int ov = max_compile_override();
  const bool eff_max = (ov >= 0) ? (ov != 0) : want_max_compile;
  QosState &st = state();
  if (d && d->mtl && st.max_compile_on != eff_max) {
    d->mtl.shouldMaximizeConcurrentCompilation = eff_max ? YES : NO;
    st.max_compile_on = eff_max;
  }
  if (prev != (uint8_t)tier) {
    if (tier != PsoQosTier::Background) {
      if (auto cb = g_wake_cb.load(std::memory_order_acquire)) cb();
    }
    static std::atomic<int> logs{0};
    if (logs.fetch_add(1, std::memory_order_relaxed) < 20) {
      const char *name = tier == PsoQosTier::Burst ? "burst(P-cores)"
                       : tier == PsoQosTier::Background ? "gameplay-bg(E-cores)"
                                                        : "utility";
      BLOG("pso_qos: -> %s (max_compile=%d, ecore_workers=%u, in_flight=%u)",
           name, eff_max ? 1 : 0, pso_qos_ecore_limit(), in_flight);
    }
  }
}

}

PsoQosTier pso_qos_current_tier() {
  static const PsoQosPolicy pol = parse_policy();
  if (pol == PsoQosPolicy::Background) return PsoQosTier::Background;
  if (pol == PsoQosPolicy::Utility) return PsoQosTier::Utility;
  if (pol == PsoQosPolicy::Fast) return PsoQosTier::Burst;
  return (PsoQosTier)g_tier.load(std::memory_order_acquire);
}

void pso_qos_apply_worker(PsoQosTier *last_applied) {
  const PsoQosTier cur = pso_qos_current_tier();
  if (last_applied && *last_applied == cur) return;
  qos_class_t qc = QOS_CLASS_UTILITY;
  if (cur == PsoQosTier::Burst) qc = QOS_CLASS_USER_INITIATED;
  else if (cur == PsoQosTier::Background) qc = QOS_CLASS_BACKGROUND;
  pthread_set_qos_class_self_np(qc, 0);
  if (last_applied) *last_applied = cur;
}

void pso_qos_note_enqueue(Device *d, uint32_t in_flight) {
  static const PsoQosPolicy pol = parse_policy();
  if (pol != PsoQosPolicy::Auto) {
    QosState &st = state();
    std::lock_guard<std::mutex> g(st.lock);
    apply_tier(d, pso_qos_current_tier(), pol == PsoQosPolicy::Fast, in_flight);
    return;
  }
  if (in_flight < 4u) return;
  QosState &st = state();
  std::lock_guard<std::mutex> g(st.lock);
  const double now = CACurrentMediaTime();
  const bool presenting = st.last_present_t > 0.0 && (now - st.last_present_t) < 0.35;
  if (!presenting) {
    st.active_windows = 0;
    apply_tier(d, PsoQosTier::Burst, true, in_flight);
  } else if (st.total_presents < 30u && in_flight >= 24u) {
    st.active_windows = 0;
    apply_tier(d, PsoQosTier::Burst, true, in_flight);
  }
}

void pso_qos_note_gpu_busy(double gpu_busy_pct) {
  if (gpu_busy_pct < 0.0) gpu_busy_pct = 0.0;
  if (gpu_busy_pct > 100.0) gpu_busy_pct = 100.0;
  g_gpu_busy_pct.store((int)gpu_busy_pct, std::memory_order_relaxed);
}

void pso_qos_note_present(Device *d, double now_s) {
  if (now_s <= 0.0) return;
  static const PsoQosPolicy pol = parse_policy();
  if (pol != PsoQosPolicy::Auto) {
    QosState &st = state();
    std::lock_guard<std::mutex> g(st.lock);
    apply_tier(d, pso_qos_current_tier(), pol == PsoQosPolicy::Fast, g_pso_in_flight.load(std::memory_order_relaxed));
    return;
  }
  QosState &st = state();
  std::lock_guard<std::mutex> g(st.lock);
  st.total_presents++;
  st.last_present_t = now_s;
  if (st.window_t0 <= 0.0) {
    st.window_t0 = now_s;
    st.window_frames = 1;
    return;
  }
  st.window_frames++;
  const double dt = now_s - st.window_t0;
  if (dt < 0.5) return;
  const double fps = (double)st.window_frames / dt;
  st.window_t0 = now_s;
  st.window_frames = 0;
  const uint32_t in_flight = g_pso_in_flight.load(std::memory_order_relaxed);
  const int gpu_pct = g_gpu_busy_pct.load(std::memory_order_relaxed);
  const bool loading_burst = (in_flight >= 64u) && (gpu_pct >= 0 && gpu_pct < 45);
  if (fps >= 10.0 && st.total_presents >= 30u && !loading_burst) {
    if (st.active_windows < 4u) st.active_windows++;
  } else {
    st.active_windows = 0;
  }
  if (st.active_windows >= 2u) {
    apply_tier(d, PsoQosTier::Background, false, in_flight);
  } else if (in_flight >= 32u) {
    apply_tier(d, PsoQosTier::Burst, true, in_flight);
  } else {
    apply_tier(d, PsoQosTier::Utility, false, in_flight);
  }
}

unsigned pso_qos_ecore_limit() {
  static const unsigned limit = []() -> unsigned {
    if (const char *e = getenv("D3D12MTL_PSO_ECORE_WORKERS"); e && *e) {
      int v = atoi(e);
      if (v >= 1) return (unsigned)std::min(v, 16);
    }
    uint32_t ec = 0;
    size_t sz = sizeof(ec);
    if (sysctlbyname("hw.perflevel1.physicalcpu", &ec, &sz, nullptr, 0) == 0 && ec >= 1u) {
      return std::min(ec, 16u);
    }
    return 2u;
  }();
  return limit;
}

bool pso_qos_ecore_housekeeping_enabled() {
  static const bool enabled = []() -> bool {
    const char *e = getenv("D3D12MTL_ECORE_HOUSEKEEPING");
    if (!e || !*e) return true;
    return e[0] != '0';
  }();
  return enabled;
}

void pso_qos_pin_ecore(const char *thread_name) {
  if (thread_name && *thread_name) pthread_setname_np(thread_name);
  pthread_set_qos_class_self_np(
      pso_qos_ecore_housekeeping_enabled() ? QOS_CLASS_BACKGROUND : QOS_CLASS_UTILITY, 0);
}

void pso_qos_set_wake_callback(void (*cb)()) {
  g_wake_cb.store(cb, std::memory_order_release);
}

}
