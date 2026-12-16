#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <pthread.h>
#include <vector>

namespace d3d12mtl {

enum FlightOp : uint32_t {
  FLIGHT_SUBMIT = 1,
  FLIGHT_PRESENT = 2,
  FLIGHT_ZERO_TEX = 3,
  FLIGHT_FENCE_WAIT = 4,
  FLIGHT_TIMESTAMP = 5,
};

struct FlightEvent {
  uint64_t cntvct = 0;
  uint32_t op = 0;
  uint32_t tag = 0;
  uint64_t a = 0;
  uint64_t b = 0;
};

struct FlightRing {
  static constexpr uint32_t kSize = 64;
  uint64_t tid = 0;
  std::atomic<uint32_t> write_idx{0};
  FlightEvent events[kSize] = {};
};

inline uint64_t flight_cntvct() {
#if defined(__aarch64__)
  uint64_t v = 0;
  __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
  return v;
#else
  return 0;
#endif
}

inline uint64_t flight_cntfrq() {
#if defined(__aarch64__)
  uint64_t f = 0;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
  return f ? f : 24000000ull;
#else
  return 1000000000ull;
#endif
}

inline std::mutex &flight_registry_lock() {
  static auto *m = new std::mutex;
  return *m;
}

inline std::vector<FlightRing *> &flight_registry() {
  static auto *v = new std::vector<FlightRing *>;
  return *v;
}

inline FlightRing *flight_tls_ring() {
  static thread_local FlightRing *ring = []() -> FlightRing * {
    auto *r = new FlightRing();
    uint64_t tid = 0;
    pthread_threadid_np(nullptr, &tid);
    r->tid = tid;
    std::lock_guard<std::mutex> g(flight_registry_lock());
    if (flight_registry().size() < 256) flight_registry().push_back(r);
    return r;
  }();
  return ring;
}

inline void tessera_flight_log(uint32_t op, uint32_t tag = 0, uint64_t a = 0, uint64_t b = 0) {
  FlightRing *r = flight_tls_ring();
  const uint32_t idx = r->write_idx.load(std::memory_order_relaxed);
  FlightEvent &e = r->events[idx & (FlightRing::kSize - 1u)];
  e.cntvct = flight_cntvct();
  e.op = op;
  e.tag = tag;
  e.a = a;
  e.b = b;
  r->write_idx.store(idx + 1u, std::memory_order_release);
}

inline const char *flight_op_name(uint32_t op) {
  switch (op) {
  case FLIGHT_SUBMIT: return "SUBMIT";
  case FLIGHT_PRESENT: return "PRESENT";
  case FLIGHT_ZERO_TEX: return "ZERO_TEX";
  case FLIGHT_FENCE_WAIT: return "FENCE_WAIT";
  case FLIGHT_TIMESTAMP: return "TIMESTAMP";
  default: return "OP";
  }
}

inline void tessera_flight_dump(FILE *out) {
  if (!out) return;
  const uint64_t now = flight_cntvct();
  const double freq = (double)flight_cntfrq();
  std::lock_guard<std::mutex> g(flight_registry_lock());
  fprintf(out, "d3d12mtl flight recorder (TLS rings=%zu):\n", flight_registry().size());
  for (FlightRing *r : flight_registry()) {
    const uint32_t w = r->write_idx.load(std::memory_order_acquire);
    if (!w) continue;
    const uint32_t count = w < 8u ? w : 8u;
    fprintf(out, "  tid %#llx (total=%u):", (unsigned long long)r->tid, w);
    for (uint32_t i = count; i > 0; i--) {
      const FlightEvent &e = r->events[(w - i) & (FlightRing::kSize - 1u)];
      const double ago_ms = (now >= e.cntvct) ? ((double)(now - e.cntvct) * 1000.0 / freq) : 0.0;
      fprintf(out, " [%s tag=%u a=%#llx b=%llu -%.1fms]", flight_op_name(e.op), e.tag,
              (unsigned long long)e.a, (unsigned long long)e.b, ago_ms);
    }
    fprintf(out, "\n");
  }
}

}
