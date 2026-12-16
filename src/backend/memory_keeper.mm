#include "memory_keeper.hpp"
#include "backend.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <unordered_map>

namespace d3d12mtl::backend {

namespace {

struct LockedRange {
  void *addr = nullptr;
  size_t len = 0;
};

struct KeeperDeviceState {
  uint64_t budget_bytes = 0;
  uint64_t locked_bytes = 0;
  std::unordered_map<uintptr_t, LockedRange> buffers;
};

std::mutex &keeper_lock() {
  static auto *m = new std::mutex;
  return *m;
}

std::unordered_map<Device *, KeeperDeviceState> &keeper_map() {
  static auto *m = new std::unordered_map<Device *, KeeperDeviceState>;
  return *m;
}

uint64_t physical_memory_bytes() {
  uint64_t mem = 0;
  size_t sz = sizeof(mem);
  if (sysctlbyname("hw.memsize", &mem, &sz, nullptr, 0) == 0 && mem > 0) return mem;
  return 16ull << 30;
}

uint64_t resolve_keep_memory_bytes() {
  const char *e = getenv("D3D12MTL_KEEP_MEMORY_MB");
  if (!e || !e[0]) e = getenv("DXMT_KEEP_MEMORY_MB");
  if (!e || !e[0]) return 0;
  const uint64_t phys = physical_memory_bytes();
  const uint64_t hard_cap = (phys * 3ull) / 4ull;
  if (strcasecmp(e, "auto") == 0) {
    const uint64_t gb = (phys + (1ull << 29)) >> 30;
    const uint64_t mb = (gb == 16ull) ? 6000ull : std::max<uint64_t>(gb * 375ull, 2000ull);
    return std::min<uint64_t>(mb << 20, hard_cap);
  }
  const uint64_t mb = strtoull(e, nullptr, 10);
  if (mb == 0) return 0;
  return std::min<uint64_t>(mb << 20, hard_cap);
}

}

void memory_keeper_init_device(Device *d) {
  if (!d) return;
  const uint64_t budget = resolve_keep_memory_bytes();
  if (!budget) return;
  {
    std::lock_guard<std::mutex> g(keeper_lock());
    auto &st = keeper_map()[d];
    st.budget_bytes = budget;
    st.locked_bytes = 0;
  }
  if (d->residency && !d->residency_pinned.exchange(true, std::memory_order_acq_rel)) {
    std::lock_guard<std::mutex> g(d->residency_commit_lock);
    [d->residency requestResidency];
  }
  BLOG("memory keeper: keeping up to %llu MB resident in RAM", (unsigned long long)(budget >> 20));
}

void memory_keeper_destroy_device(Device *d) {
  if (!d) return;
  d->unpin_residency();
  std::unordered_map<uintptr_t, LockedRange> to_unlock;
  {
    std::lock_guard<std::mutex> g(keeper_lock());
    auto it = keeper_map().find(d);
    if (it == keeper_map().end()) return;
    to_unlock.swap(it->second.buffers);
    keeper_map().erase(it);
  }
  for (const auto &kv : to_unlock) {
    if (kv.second.addr && kv.second.len) munlock(kv.second.addr, kv.second.len);
  }
}

void memory_keeper_track_buffer(Device *d, id<MTLBuffer> buf) {
  if (!d || !buf || buf.storageMode != MTLStorageModeShared || !buf.contents) return;
  const size_t len = (size_t)buf.length;
  if (len < 65536u) return;
  const uintptr_t key = reinterpret_cast<uintptr_t>((__bridge void *)buf);
  void *ptr = buf.contents;
  {
    std::lock_guard<std::mutex> g(keeper_lock());
    auto it = keeper_map().find(d);
    if (it == keeper_map().end() || it->second.budget_bytes == 0) return;
    if (it->second.locked_bytes + len > it->second.budget_bytes) return;
    if (it->second.buffers.count(key)) return;
  }
  if (mlock(ptr, len) == 0) {
    std::lock_guard<std::mutex> g(keeper_lock());
    auto it = keeper_map().find(d);
    if (it != keeper_map().end() && it->second.locked_bytes + len <= it->second.budget_bytes &&
        !it->second.buffers.count(key)) {
      it->second.buffers[key] = {ptr, len};
      it->second.locked_bytes += len;
    } else {
      munlock(ptr, len);
    }
  }
}

void memory_keeper_untrack_buffer(Device *d, id<MTLBuffer> buf) {
  if (!d || !buf) return;
  const uintptr_t key = reinterpret_cast<uintptr_t>((__bridge void *)buf);
  LockedRange range{};
  {
    std::lock_guard<std::mutex> g(keeper_lock());
    auto it = keeper_map().find(d);
    if (it == keeper_map().end()) return;
    auto bit = it->second.buffers.find(key);
    if (bit == it->second.buffers.end()) return;
    range = bit->second;
    it->second.locked_bytes = it->second.locked_bytes >= range.len ? (it->second.locked_bytes - range.len) : 0;
    it->second.buffers.erase(bit);
  }
  if (range.addr && range.len) munlock(range.addr, range.len);
}

uint64_t memory_keeper_locked_bytes(Device *d) {
  if (!d) return 0;
  std::lock_guard<std::mutex> g(keeper_lock());
  auto it = keeper_map().find(d);
  return it != keeper_map().end() ? it->second.locked_bytes : 0;
}

}
