#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#include "tessera_post.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mach/mach.h>
#include <mutex>
#include <pthread.h>
#include <pthread/qos.h>
#include <unordered_map>
#include <unordered_set>

namespace {

bool qos_disabled() {
  static const bool off = [] {
    const char *v = getenv("TESSERA_POST_QOS");
    if (!v) v = getenv("TESSERA_VK_QOS");
    if (!v) v = getenv("D3D12MTL_QOS");
    return v && atoi(v) == 0;
  }();
  return off;
}

bool log_enabled() {
  static const bool on = [] {
    const char *v = getenv("TESSERA_POST_LOG");
    if (!v) v = getenv("TESSERA_VK_LOG");
    return v && atoi(v) != 0;
  }();
  return on;
}

bool is_system_helper_thread(const char *name) {
  if (!name || !*name) return false;
  static const char *const kPrefixes[] = {
      "com.apple.", "CVDisplayLink", "caulk", "AURemoteIO", "HALC", "MTL", "gputools", "org.khronos.",
      "d3d12mtl.pso", "d3d12mtl.present_watchdog", "d3d12mtl.stall_watchdog", "tessera.",
      "winecoreaudio", "winebus",
  };
  for (const char *p : kPrefixes)
    if (strncmp(name, p, strlen(p)) == 0) return true;
  if (strstr(name, "-compile") != nullptr) return true;
  return false;
}

}

extern "C" {

bool tessera_qos_is_enabled(void) {
  return !qos_disabled();
}

void tessera_qos_enable(void) {
  static std::once_flag once;
  std::call_once(once, [] {
    if (qos_disabled()) return;
    task_category_policy_data_t cat = {TASK_FOREGROUND_APPLICATION};
    kern_return_t kr1 = task_policy_set(mach_task_self(), TASK_CATEGORY_POLICY, (task_policy_t)&cat,
                                        TASK_CATEGORY_POLICY_COUNT);
    task_qos_policy qpol = {LATENCY_QOS_TIER_0, THROUGHPUT_QOS_TIER_0};
    kern_return_t kr2 = task_policy_set(mach_task_self(), TASK_BASE_QOS_POLICY, (task_policy_t)&qpol,
                                        TASK_QOS_POLICY_COUNT);
    if (log_enabled()) {
      fprintf(stderr, "[tessera-post] P-core task QoS policy: foreground=%d tier0=%d\n", (int)kr1, (int)kr2);
    }
  });
}

void tessera_qos_promote_thread(const char *role) {
  static thread_local bool done = false;
  if (done) return;
  done = true;
  tessera_qos_enable();
  if (qos_disabled()) return;

  int rc = pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
  pthread_override_t ov = pthread_override_qos_class_start_np(pthread_self(), QOS_CLASS_USER_INTERACTIVE, 0);
  thread_background_policy_data_t bg = {0};
  thread_port_t self_port = mach_thread_self();
  thread_policy_set(self_port, THREAD_BACKGROUND_POLICY, (thread_policy_t)&bg, THREAD_BACKGROUND_POLICY_COUNT);
  mach_port_deallocate(mach_task_self(), self_port);

  int policy = 0;
  sched_param sp = {};
  if (rc != 0 && pthread_getschedparam(pthread_self(), &policy, &sp) == 0) {

    sp.sched_priority = sched_get_priority_max(policy);
    pthread_setschedparam(pthread_self(), policy, &sp);
  }
  if (log_enabled()) {
    fprintf(stderr, "[tessera-post] promoted %s thread %p -> USER_INTERACTIVE (override=%s, prio=%d)\n",
            role ? role : "render", (void *)pthread_self(), ov ? "on" : "off", sp.sched_priority);
  }
}

void tessera_qos_sweep_threads(void) {
  if (qos_disabled()) return;
  static std::atomic<double> last_sweep{0.0};
  const double now = CACurrentMediaTime();
  double prev = last_sweep.load(std::memory_order_relaxed);
  if (now - prev < 2.0 || !last_sweep.compare_exchange_strong(prev, now, std::memory_order_relaxed)) return;

  tessera_qos_enable();
  static std::mutex &ov_lock = *new std::mutex;
  static auto &overrides = *new std::unordered_map<uint64_t, pthread_override_t>;

  thread_act_array_t threads = nullptr;
  mach_msg_type_number_t count = 0;
  if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS || !threads) return;

  unsigned promoted = 0;
  {
    std::lock_guard<std::mutex> g(ov_lock);

    std::unordered_set<uint64_t> live_tids;
    live_tids.reserve(count);
    for (mach_msg_type_number_t i = 0; i < count; i++) {
      pthread_t pt = pthread_from_mach_thread_np(threads[i]);
      if (pt) {
        uint64_t tid = 0;
        if (pthread_threadid_np(pt, &tid) == 0 && tid != 0) live_tids.insert(tid);
      }
    }
    for (auto it = overrides.begin(); it != overrides.end();) {
      if (!live_tids.count(it->first)) {
        if (it->second) pthread_override_qos_class_end_np(it->second);
        it = overrides.erase(it);
      } else {
        ++it;
      }
    }
    for (mach_msg_type_number_t i = 0; i < count; i++) {
      pthread_t pt = pthread_from_mach_thread_np(threads[i]);
      if (pt && pt != pthread_self()) {
        uint64_t tid = 0;
        if (pthread_threadid_np(pt, &tid) == 0 && tid != 0 && !overrides.count(tid) &&
            overrides.size() < 256) {
          char tname[64] = {};
          pthread_getname_np(pt, tname, sizeof(tname));
          if (!is_system_helper_thread(tname)) {
            qos_class_t qcls = QOS_CLASS_UNSPECIFIED;
            int rel = 0;
            pthread_get_qos_class_np(pt, &qcls, &rel);
            int pol = 0;
            sched_param sp = {};
            pthread_getschedparam(pt, &pol, &sp);
            if (qcls == QOS_CLASS_BACKGROUND || qcls == QOS_CLASS_UTILITY || qcls == QOS_CLASS_DEFAULT ||
                qcls == QOS_CLASS_UNSPECIFIED || sp.sched_priority < 37) {
              thread_background_policy_data_t bg = {0};
              thread_policy_set(threads[i], THREAD_BACKGROUND_POLICY, (thread_policy_t)&bg,
                                THREAD_BACKGROUND_POLICY_COUNT);
              if (pthread_override_t ov = pthread_override_qos_class_start_np(pt, QOS_CLASS_USER_INITIATED, 0)) {
                overrides.emplace(tid, ov);
                promoted++;
              }
              if (sp.sched_priority > 0 && sp.sched_priority < 37) {
                sp.sched_priority = std::min(sched_get_priority_max(pol), 37);
                pthread_setschedparam(pt, pol, &sp);
              }
            }
          }
        }
      }
      mach_port_deallocate(mach_task_self(), threads[i]);
    }
  }
  vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(thread_act_t));
  if (promoted > 0 && log_enabled()) {
    fprintf(stderr, "[tessera-post] P-core QoS sweep: promoted %u worker thread(s) off E-cores\n", promoted);
  }
}

}
