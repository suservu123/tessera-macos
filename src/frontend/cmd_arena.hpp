#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace d3d12mtl {

class Device;
class CommandList;

struct DeviceRecordingArena {
  static constexpr uint64_t kBlockBytes = 65536ull;
  static constexpr uint64_t kCapBytes = 256ull * 1024ull * 1024ull;

  static std::atomic<uint64_t> &used_for(Device *d) {
    static std::mutex mu;
    static std::unordered_map<Device *, std::atomic<uint64_t> *> map;
    std::lock_guard<std::mutex> g(mu);
    auto *&p = map[d];
    if (!p) p = new std::atomic<uint64_t>(0);
    return *p;
  }

  static bool has_room(Device *d, uint64_t bytes) {
    return used_for(d).load(std::memory_order_acquire) + bytes <= kCapBytes;
  }

  static bool try_reserve(Device *d, uint64_t bytes) {
    auto &u = used_for(d);
    uint64_t cur = u.load(std::memory_order_relaxed);
    while (cur + bytes <= kCapBytes) {
      if (u.compare_exchange_weak(cur, cur + bytes, std::memory_order_acq_rel, std::memory_order_relaxed))
        return true;
    }
    return false;
  }

  static void release(Device *d, uint64_t bytes) {
    if (!bytes) return;
    auto &u = used_for(d);
    uint64_t cur = u.load(std::memory_order_relaxed);
    while (true) {
      const uint64_t next = cur >= bytes ? cur - bytes : 0;
      if (u.compare_exchange_weak(cur, next, std::memory_order_acq_rel, std::memory_order_relaxed))
        return;
    }
  }
};

}
