#include "ps_rootconst_spec.hpp"
#include "backend.hpp"

#include <atomic>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace d3d12mtl::backend {

namespace {

constexpr uint32_t kSpecStableThreshold = 32u;
constexpr uint32_t kSpecMaxRootBytes = 256u;

struct PsSpecEntry {
  uint64_t last_hash = 0;
  uint32_t stable_count = 0;
  uint32_t changes = 0;
  bool qualified = false;
  std::vector<uint8_t> snapshot;
};

std::mutex &ps_spec_lock() {
  static auto *m = new std::mutex;
  return *m;
}

std::unordered_map<Pipeline *, PsSpecEntry> &ps_spec_map() {
  static auto *m = new std::unordered_map<Pipeline *, PsSpecEntry>;
  return *m;
}

std::atomic<uint64_t> g_ps_spec_hits{0};

uint64_t fnv1a_bytes(const uint8_t *data, uint32_t len) {
  uint64_t h = 14695981039346656037ull;
  for (uint32_t i = 0; i < len; i++) {
    h ^= data[i];
    h *= 1099511628211ull;
  }
  return h ? h : 1ull;
}

}

void ps_spec_observe_draw(Device *d, Pipeline *p, const uint8_t *root_bytes, uint32_t root_size) {
  if (!d || !p || !p->has_ps || !root_bytes || !root_size || root_size > kSpecMaxRootBytes) return;
  if (live_value("D3D12MTL_PS_SPEC", 1.0) <= 0.0) return;
  const uint64_t h = fnv1a_bytes(root_bytes, root_size);
  std::lock_guard<std::mutex> g(ps_spec_lock());
  auto &e = ps_spec_map()[p];
  if (e.changes > 8u) return;
  if (e.last_hash == h) {
    if (e.stable_count < kSpecStableThreshold) {
      if (++e.stable_count == kSpecStableThreshold && !e.qualified) {
        e.qualified = true;
        e.snapshot.assign(root_bytes, root_bytes + root_size);
        g_ps_spec_hits.fetch_add(1, std::memory_order_relaxed);
      }
    }
  } else {
    if (e.last_hash != 0) e.changes++;
    e.last_hash = h;
    e.stable_count = 1;
    e.qualified = false;
    e.snapshot.clear();
  }
}

void ps_spec_forget_pipeline(Pipeline *p) {
  if (!p) return;
  std::lock_guard<std::mutex> g(ps_spec_lock());
  ps_spec_map().erase(p);
}

uint64_t ps_spec_stable_hits() {
  return g_ps_spec_hits.load(std::memory_order_relaxed);
}

}
