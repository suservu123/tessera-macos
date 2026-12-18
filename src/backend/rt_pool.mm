#include "rt_pool.hpp"
#include "backend.hpp"
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace d3d12mtl::backend {

namespace {

struct RtPoolKey {
  uint32_t texture_type;
  uint32_t pixel_format;
  uint32_t width;
  uint32_t height;
  uint32_t depth;
  uint32_t mip_levels;
  uint32_t array_length;
  uint32_t sample_count;
  uint32_t usage;
  uint32_t compression_type;
  bool operator==(const RtPoolKey &o) const {
    return texture_type == o.texture_type && pixel_format == o.pixel_format &&
           width == o.width && height == o.height && depth == o.depth &&
           mip_levels == o.mip_levels && array_length == o.array_length &&
           sample_count == o.sample_count && usage == o.usage &&
           compression_type == o.compression_type;
  }
};

struct RtPoolEntry {
  RtPoolKey key;
  id<MTLTexture> tex;
  uint64_t bytes;
};

struct RtDevicePool {
  std::mutex lock;
  std::vector<RtPoolEntry> entries;
  uint64_t total_bytes = 0;
  uint64_t hits = 0;
  uint64_t recycles = 0;
};

static std::mutex &rt_pools_lock() {
  static auto *m = new std::mutex;
  return *m;
}

static std::unordered_map<Device *, std::shared_ptr<RtDevicePool>> &rt_pools() {
  static auto *m = new std::unordered_map<Device *, std::shared_ptr<RtDevicePool>>;
  return *m;
}

static bool rt_pool_enabled() {
  static const bool on = [] {
    const char *e = getenv("D3D12MTL_RT_POOL");
    return !e || e[0] != '0';
  }();
  return on;
}

static std::shared_ptr<RtDevicePool> pool_for(Device *d, bool create) {
  if (!d) return nullptr;
  std::lock_guard<std::mutex> g(rt_pools_lock());
  auto it = rt_pools().find(d);
  if (it != rt_pools().end()) return it->second;
  if (!create) return nullptr;
  auto p = std::make_shared<RtDevicePool>();
  rt_pools()[d] = p;
  return p;
}

static RtPoolKey key_from_desc(MTLTextureDescriptor *td) {
  RtPoolKey k{};
  k.texture_type = (uint32_t)td.textureType;
  k.pixel_format = (uint32_t)td.pixelFormat;
  k.width = (uint32_t)td.width;
  k.height = (uint32_t)td.height;
  k.depth = (uint32_t)td.depth;
  k.mip_levels = (uint32_t)td.mipmapLevelCount;
  k.array_length = (uint32_t)td.arrayLength;
  k.sample_count = (uint32_t)td.sampleCount;
  k.usage = (uint32_t)td.usage;
  k.compression_type = (uint32_t)td.compressionType;
  return k;
}

static RtPoolKey key_from_tex(id<MTLTexture> tex) {
  RtPoolKey k{};
  k.texture_type = (uint32_t)tex.textureType;
  k.pixel_format = (uint32_t)tex.pixelFormat;
  k.width = (uint32_t)tex.width;
  k.height = (uint32_t)tex.height;
  k.depth = (uint32_t)tex.depth;
  k.mip_levels = (uint32_t)tex.mipmapLevelCount;
  k.array_length = (uint32_t)tex.arrayLength;
  k.sample_count = (uint32_t)tex.sampleCount;
  k.usage = (uint32_t)tex.usage;
  k.compression_type = (uint32_t)tex.compressionType;
  return k;
}

constexpr size_t kMaxPoolEntries = 16;
constexpr uint64_t kMaxSingleBytes = 64ull << 20;
constexpr uint64_t kMaxTotalBytes = 192ull << 20;

}

id<MTLTexture> rt_pool_acquire(Device *d, MTLTextureDescriptor *td) {
  if (!rt_pool_enabled() || !d || !td) return nil;
  if (td.storageMode != MTLStorageModePrivate) return nil;
  if (!(td.usage & MTLTextureUsageRenderTarget)) return nil;
  if (td.hazardTrackingMode != MTLHazardTrackingModeUntracked) return nil;
  auto pool = pool_for(d, false);
  if (!pool) return nil;
  const RtPoolKey want = key_from_desc(td);
  std::lock_guard<std::mutex> g(pool->lock);
  for (size_t i = pool->entries.size(); i > 0; i--) {
    if (pool->entries[i - 1].key == want) {
      id<MTLTexture> t = pool->entries[i - 1].tex;
      const uint64_t sz = pool->entries[i - 1].bytes;
      pool->entries.erase(pool->entries.begin() + (ptrdiff_t)(i - 1));
      pool->total_bytes = pool->total_bytes >= sz ? pool->total_bytes - sz : 0;
      pool->hits++;
      return t;
    }
  }
  return nil;
}

bool rt_pool_recycle(Device *d, id<MTLTexture> tex) {
  if (!rt_pool_enabled() || !d || !tex) return false;
  if (d->mem_pressure.load(std::memory_order_acquire) >= 1u) return false;
  if (tex.storageMode != MTLStorageModePrivate) return false;
  if (!(tex.usage & MTLTextureUsageRenderTarget)) return false;
  if (tex.parentTexture != nil || tex.buffer != nil || tex.heap != nil) return false;
  if (tex.isSparse || tex.shareable) return false;
  if (tex.width < 16 || tex.height < 16) return false;
  const uint64_t sz = (uint64_t)tex.allocatedSize;
  if (sz == 0 || sz > kMaxSingleBytes) return false;
  auto pool = pool_for(d, true);
  if (!pool) return false;
  std::vector<id<MTLTexture>> evicted;
  {
    std::lock_guard<std::mutex> g(pool->lock);
    while (pool->entries.size() >= kMaxPoolEntries || pool->total_bytes + sz > kMaxTotalBytes) {
      if (pool->entries.empty()) break;
      evicted.push_back(pool->entries.front().tex);
      const uint64_t esz = pool->entries.front().bytes;
      pool->total_bytes = pool->total_bytes >= esz ? pool->total_bytes - esz : 0;
      pool->entries.erase(pool->entries.begin());
    }
    pool->entries.push_back({key_from_tex(tex), tex, sz});
    pool->total_bytes += sz;
    pool->recycles++;
  }
  if (!evicted.empty()) {
    std::vector<id> drop;
    drop.reserve(evicted.size());
    for (id<MTLTexture> et : evicted) {
      d->remove(et);
      drop.push_back(et);
    }
    d->commit_residency();
    evicted.clear();
    async_release_objc(std::move(drop));
  }
  return true;
}

void rt_pool_drain(Device *d, bool sync_release) {
  auto pool = pool_for(d, false);
  if (!pool) return;
  std::vector<id<MTLTexture>> evicted;
  {
    std::lock_guard<std::mutex> g(pool->lock);
    evicted.reserve(pool->entries.size());
    for (auto &e : pool->entries) evicted.push_back(e.tex);
    pool->entries.clear();
    pool->total_bytes = 0;
  }
  if (!evicted.empty()) {
    std::vector<id> drop;
    if (!sync_release) drop.reserve(evicted.size());
    for (id<MTLTexture> et : evicted) {
      d->remove(et);
      if (!sync_release) drop.push_back(et);
    }
    d->commit_residency();
    if (!sync_release) {
      evicted.clear();
      async_release_objc(std::move(drop));
    }
  }
}

void rt_pool_shutdown_device(Device *d) {
  if (!d) return;
  std::shared_ptr<RtDevicePool> pool;
  {
    std::lock_guard<std::mutex> g(rt_pools_lock());
    auto it = rt_pools().find(d);
    if (it != rt_pools().end()) {
      pool = std::move(it->second);
      rt_pools().erase(it);
    }
  }
  if (!pool) return;
  std::lock_guard<std::mutex> g(pool->lock);
  for (auto &e : pool->entries) d->remove(e.tex);
  pool->entries.clear();
  pool->total_bytes = 0;
}

}
