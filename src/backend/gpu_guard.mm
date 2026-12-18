#include "gpu_guard.hpp"
#include "backend.hpp"
#include "pso_qos.hpp"
#include "rt_pool.hpp"
#include "../common/flight_recorder.h"
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <limits.h>
#include <mach/mach.h>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

namespace d3d12mtl::backend {

void evict_mem_lib_cache_pressure();
void reclaim_pso_memory(bool drained);

namespace {

struct QueueWatch {
  uint64_t pending_commit = 0;
  uint64_t pending_submit = 0;
  double pending_since = 0.0;
  uint32_t stall_strikes = 0;
};

struct GuardState {
  std::mutex lock;
  std::unordered_map<Queue *, QueueWatch> queues;
  std::deque<double> oom_times;
  bool watchdog_started = false;
  bool refused_loaded = false;
  std::string refused_path;
  std::unordered_set<uint64_t> refused_hashes;
  std::mutex refused_lock;
};

GuardState &gs() {
  static auto *s = new GuardState;
  return *s;
}

std::atomic<bool> g_tripped{false};

double watchdog_timeout_s() {
  static const double v = []() -> double {
    const char *e = getenv("D3D12MTL_GPU_WATCHDOG_S");
    if (!e || !*e) return 12.0;
    const double d = atof(e);
    if (d <= 0.0) return 0.0;
    return std::clamp(d, 2.0, 120.0);
  }();
  return v;
}

bool guard_exit_enabled() {
  static const bool on = []() -> bool {
    const char *e = getenv("D3D12MTL_GPU_GUARD_EXIT");
    if (!e || !*e) return true;
    return e[0] != '0';
  }();
  return on;
}

bool self_mem_exit_enabled() {
  static const bool on = []() -> bool {
    const char *e = getenv("D3D12MTL_SELF_MEM_EXIT");
    if (!e || !*e) return false;
    return e[0] != '0';
  }();
  return on;
}

bool refused_shaders_enabled() {
  static const bool on = []() -> bool {
    const char *e = getenv("D3D12MTL_REFUSED_SHADERS");
    if (!e || !*e) return true;
    return e[0] != '0';
  }();
  return on;
}

void wake_all_queues_locked(GuardState &s) {
  for (auto &kv : s.queues) {
    Queue *q = kv.first;
    if (q && q->timeline) {
      const uint64_t target = std::max<uint64_t>(q->submits, q->timeline.signaledValue + 1ull);
      q->timeline.signaledValue = target;
    }
  }
}

void trip_guard(const char *kind, int exit_code, const char *detail, bool may_exit) {
  const bool first = !g_tripped.exchange(true, std::memory_order_acq_rel);
  if (first) {
    BERR("[RED] gpu_guard tripped (%s, code=%d): %s", kind, exit_code, detail ? detail : "");
    gpu_guard_write_exit_reason(kind, exit_code, detail);
    d3d12mtl::tessera_flight_dump(stderr);
    {
      std::lock_guard<std::mutex> g(gs().lock);
      wake_all_queues_locked(gs());
    }
    fflush(stderr);
    if (may_exit && guard_exit_enabled()) {
      _exit(exit_code);
    }
  }
}

void start_watchdog_locked(GuardState &s) {
  if (s.watchdog_started) return;
  const double lim_s = watchdog_timeout_s();
  if (lim_s <= 0.0) return;
  s.watchdog_started = true;
  std::thread([lim_s]() {
    pso_qos_pin_ecore("tessera.gpu_guard");
    for (;;) {
      usleep(1000000);
      if (g_tripped.load(std::memory_order_acquire)) break;
      const double now = CACurrentMediaTime();
      Queue *hung_q = nullptr;
      uint64_t hung_submit = 0;
      double hung_elapsed = 0.0;
      {
        std::lock_guard<std::mutex> g(gs().lock);
        for (auto &kv : gs().queues) {
          Queue *q = kv.first;
          QueueWatch &w = kv.second;
          if (!q || w.pending_since <= 0.0) continue;
          const uint64_t issued = q->commits_issued.load(std::memory_order_acquire);
          const uint64_t done = q->commits_done.load(std::memory_order_acquire);
          if (done >= issued) {
            w.pending_since = 0.0;
            w.stall_strikes = 0;
            continue;
          }
          const double el = now - w.pending_since;
          if (el >= lim_s) {
            w.stall_strikes++;
            if (w.stall_strikes >= 2u) {
              hung_q = q;
              hung_submit = w.pending_submit;
              hung_elapsed = el;
              break;
            }
          } else {
            w.stall_strikes = 0;
          }
        }
      }
      if (hung_q) {
        char msg[256];
        snprintf(msg, sizeof(msg), "queue %p submit %llu stalled for %.1fs (limit %.1fs)",
                 (void *)hung_q, (unsigned long long)hung_submit, hung_elapsed, lim_s);
        trip_guard("gpu-stall", 88, msg, true);
        break;
      }
    }
  }).detach();
}

void load_refused_locked(GuardState &s) {
  if (s.refused_loaded) return;
  s.refused_loaded = true;
  const char *env_dir = getenv("D3D12MTL_CACHE_DIR");
  std::string dir;
  if (env_dir && *env_dir) {
    dir = env_dir;
  } else {
    char buf[PATH_MAX];
    const size_t n = confstr(_CS_DARWIN_USER_CACHE_DIR, buf, sizeof(buf));
    if (n > 0 && n < sizeof(buf)) {
      dir = std::string(buf) + "/d3d12mtl";
    } else if (const char *h = getenv("HOME"); h && *h) {
      dir = std::string(h) + "/Library/Caches/d3d12mtl";
    }
  }
  if (dir.empty()) return;
  mkdir(dir.c_str(), 0755);
  s.refused_path = dir + "/refused_shaders.txt";
  FILE *f = fopen(s.refused_path.c_str(), "rb");
  if (!f) return;
  char line[256];
  while (fgets(line, sizeof(line), f)) {
    unsigned long long h = 0;
    if (sscanf(line, "%llx", &h) == 1 && h != 0) {
      s.refused_hashes.insert((uint64_t)h);
    }
  }
  fclose(f);
  if (!s.refused_hashes.empty()) {
    BLOG("gpu_guard: loaded %zu quarantined shader hash(es) from %s",
         s.refused_hashes.size(), s.refused_path.c_str());
  }
}

void trim_device_pressure(Device *d) {
  if (!d) return;
  d->unpin_residency();
  rt_pool_drain(d);
  reap_graves(d);
  d->trim_zero_buf(true);
  evict_mem_lib_cache_pressure();
  reclaim_pso_memory(true);
}

}

bool gpu_guard_tripped() {
  return g_tripped.load(std::memory_order_acquire);
}

void gpu_guard_register_queue(Queue *q) {
  if (!q) return;
  std::lock_guard<std::mutex> g(gs().lock);
  gs().queues.emplace(q, QueueWatch{});
}

void gpu_guard_unregister_queue(Queue *q) {
  if (!q) return;
  std::lock_guard<std::mutex> g(gs().lock);
  gs().queues.erase(q);
}

void gpu_guard_note_commit(Queue *q, uint64_t commit_id, uint64_t submit_id) {
  if (!q) return;
  std::lock_guard<std::mutex> g(gs().lock);
  start_watchdog_locked(gs());
  QueueWatch &w = gs().queues[q];
  w.pending_commit = commit_id;
  w.pending_submit = submit_id;
  if (w.pending_since <= 0.0) w.pending_since = CACurrentMediaTime();
}

void gpu_guard_note_complete(Queue *q, uint64_t commit_id, NSError *err) {
  if (!q) return;
  const double now = CACurrentMediaTime();
  bool fatal_err = false;
  bool oom_burst = false;
  int exit_code = 89;
  std::string desc;
  {
    std::lock_guard<std::mutex> g(gs().lock);
    auto it = gs().queues.find(q);
    if (it != gs().queues.end()) {
      QueueWatch &w = it->second;
      w.stall_strikes = 0;
      if (commit_id >= w.pending_commit || q->commits_done.load(std::memory_order_acquire) >= q->commits_issued.load(std::memory_order_acquire)) {
        w.pending_since = 0.0;
      } else {
        w.pending_since = now;
      }
    }
    if (err) {
      const long code = (long)err.code;
      const char *raw = err.localizedDescription ? err.localizedDescription.UTF8String : "unknown";
      desc = std::string("code=") + std::to_string(code) + " " + raw;
      const bool is_revoked = (code == 7 || code == 8) || (strstr(raw, "revoked") != nullptr) || (strstr(raw, "Revoked") != nullptr);
      const bool is_timeout = (code == 2) || (strstr(raw, "timed out") != nullptr) || (strstr(raw, "Timeout") != nullptr);
      const bool is_fault = (code == 10) || (strstr(raw, "Page Fault") != nullptr) || (strstr(raw, "page fault") != nullptr);
      const bool is_oom = (code == 11) || (strstr(raw, "Out of Memory") != nullptr) || (strstr(raw, "out of memory") != nullptr);
      if (is_revoked || is_timeout || is_fault) {
        fatal_err = true;
        exit_code = is_timeout ? 88 : 89;
      } else if (is_oom) {
        gs().oom_times.push_back(now);
        while (!gs().oom_times.empty() && now - gs().oom_times.front() > 60.0) gs().oom_times.pop_front();
        if (gs().oom_times.size() >= 16u) {
          oom_burst = true;
          exit_code = 72;
        }
      }
    }
  }
  if (fatal_err) {
    trip_guard(exit_code == 88 ? "gpu-stall" : "gpu-error", exit_code, desc.c_str(), true);
  } else if (oom_burst) {
    trip_guard("gpu-memory", exit_code, desc.c_str(), true);
  }
}

uint32_t gpu_guard_dispatch_clamp_limit() {
  static const uint32_t lim = []() -> uint32_t {
    const char *e = getenv("D3D12MTL_DISPATCH_CLAMP");
    if (!e || !*e) return 4194304u;
    const long long v = atoll(e);
    if (v <= 0) return 0u;
    return (uint32_t)std::min<long long>(v, 67108864ll);
  }();
  return lim;
}

bool gpu_guard_check_dispatch_limit(uint32_t x, uint32_t y, uint32_t z, const char *pso_name) {
  const uint32_t lim = gpu_guard_dispatch_clamp_limit();
  if (lim == 0u) return true;
  bool over = (x > lim || y > lim || z > lim);
  uint64_t total = 0;
  if (!over) {
    total = (uint64_t)x * (uint64_t)y;
    if (total > lim) over = true;
    else {
      total *= (uint64_t)z;
      if (total > lim) over = true;
    }
  }
  if (!over) return true;
  static std::atomic<int> logs{0};
  if (logs.fetch_add(1, std::memory_order_relaxed) < 16) {
    BERR("[RED] dispatch clamp: skipped runaway Dispatch(%u, %u, %u) > %u groups (pso=%s)",
         x, y, z, lim, pso_name ? pso_name : "?");
  }
  return false;
}

uint64_t gpu_guard_phys_footprint_bytes() {
  task_vm_info_data_t vm{};
  mach_msg_type_number_t cnt = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm, &cnt) == KERN_SUCCESS) {
    return (uint64_t)vm.phys_footprint;
  }
  return 0;
}

bool gpu_guard_exceeds_footprint_cap(Device *d, uint64_t add_bytes) {
  static const uint64_t phys_mem = (uint64_t)[NSProcessInfo processInfo].physicalMemory;
  static const uint64_t hard_limit = []() -> uint64_t {
    if (const char *e = getenv("D3D12MTL_MEM_LIMIT_MB"); e && *e) {
      const long long mb = atoll(e);
      return mb <= 0 ? 0ull : (uint64_t)mb * 1024ull * 1024ull;
    }
    if (!phys_mem) return 0ull;
    return (phys_mem * 84ull) / 100ull;
  }();
  if (!hard_limit) return false;
  static const uint64_t soft_limit = (phys_mem * 74ull) / 100ull;

  static std::atomic<double> last_check_t{0.0};
  static std::atomic<uint64_t> cached_fp{0};
  const double now = CACurrentMediaTime();
  uint64_t fp = cached_fp.load(std::memory_order_relaxed);
  double prev_t = last_check_t.load(std::memory_order_relaxed);
  if (add_bytes >= (16ull << 20) || now - prev_t >= 0.1 || fp == 0) {
    fp = gpu_guard_phys_footprint_bytes();
    cached_fp.store(fp, std::memory_order_relaxed);
    last_check_t.store(now, std::memory_order_relaxed);
  }
  if (!fp) return false;

  if (fp + add_bytes > soft_limit) {
    static std::atomic<double> last_trim_t{0.0};
    double pt = last_trim_t.load(std::memory_order_relaxed);
    if (now - pt >= 0.35 && last_trim_t.compare_exchange_weak(pt, now, std::memory_order_relaxed)) {
      trim_device_pressure(d);
    }
  }
  if (fp + add_bytes <= hard_limit) return false;

  trim_device_pressure(d);
  fp = gpu_guard_phys_footprint_bytes();
  cached_fp.store(fp, std::memory_order_relaxed);
  if (fp + add_bytes <= hard_limit) return false;

  static std::atomic<int> logs{0};
  if (logs.fetch_add(1, std::memory_order_relaxed) < 20) {
    BERR("[RED] phys_footprint guard: rejecting %.1f MB alloc (footprint=%.0f MB, limit=%.0f MB of %.0f MB RAM)",
         (double)add_bytes / 1048576.0, (double)fp / 1048576.0,
         (double)hard_limit / 1048576.0, (double)phys_mem / 1048576.0);
  }
  if (self_mem_exit_enabled() && phys_mem > 0 && fp > (phys_mem * 92ull) / 100ull) {
    char msg[256];
    snprintf(msg, sizeof(msg), "phys_footprint %.0f MB exceeded 92%% of %.0f MB RAM",
             (double)fp / 1048576.0, (double)phys_mem / 1048576.0);
    trip_guard("memory-limit", 86, msg, true);
  }
  return true;
}

void gpu_guard_check_wired_before_commit(Device *d) {
  if (!d || !d->mtl) return;
  const uint64_t rec = (uint64_t)d->mtl.recommendedMaxWorkingSetSize;
  const uint64_t cur = (uint64_t)d->mtl.currentAllocatedSize;
  if (!rec || cur <= (rec * 92ull) / 100ull) return;
  static std::atomic<double> last_t{0.0};
  const double now = CACurrentMediaTime();
  double prev = last_t.load(std::memory_order_relaxed);
  if (now - prev >= 0.5 && last_t.compare_exchange_weak(prev, now, std::memory_order_relaxed)) {
    BERR("gpu_guard: Metal allocated %.0f MB > 92%% of %.0f MB working set before commit; trimming",
         (double)cur / 1048576.0, (double)rec / 1048576.0);
    trim_device_pressure(d);
  }
}

bool gpu_guard_shader_is_refused(uint64_t hash) {
  if (!hash || !refused_shaders_enabled()) return false;
  std::lock_guard<std::mutex> g(gs().refused_lock);
  load_refused_locked(gs());
  return gs().refused_hashes.find(hash) != gs().refused_hashes.end();
}

void gpu_guard_shader_record_refused(uint64_t hash, const char *stage_tag, const char *reason) {
  if (!hash || !refused_shaders_enabled()) return;
  std::lock_guard<std::mutex> g(gs().refused_lock);
  load_refused_locked(gs());
  if (!gs().refused_hashes.insert(hash).second) return;
  BERR("gpu_guard: quarantining faulting shader %016llx (%s): %s",
       (unsigned long long)hash, stage_tag ? stage_tag : "?", reason ? reason : "fault");
  if (gs().refused_path.empty()) return;
  int fd = open(gs().refused_path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
  if (fd >= 0) {
    char line[256];
    int n = snprintf(line, sizeof(line), "%016llx %s %s\n",
                     (unsigned long long)hash, stage_tag ? stage_tag : "?", reason ? reason : "fault");
    if (n > 0) (void)write(fd, line, (size_t)std::min<int>(n, (int)sizeof(line) - 1));
    fsync(fd);
    close(fd);
  }
}

void gpu_guard_write_exit_reason(const char *kind, int exit_code, const char *detail) {
  const char *path = getenv("D3D12MTL_EXIT_REASON");
  if (!path || !*path) return;
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) return;
  char line[512];
  int n = snprintf(line, sizeof(line), "v1 %s %d %d %lld %s\n",
                   kind ? kind : "unknown", exit_code, (int)getpid(),
                   (long long)time(nullptr), detail ? detail : "");
  if (n > 0) (void)write(fd, line, (size_t)std::min<int>(n, (int)sizeof(line) - 1));
  fsync(fd);
  close(fd);
}

}
