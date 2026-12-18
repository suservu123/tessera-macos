#pragma once
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <tuple>
#include <mutex>
#include "occlusion_queries.hpp"
#include "rt_copy_decode.hpp"
#include "dxil_so_gs.hpp"
#include <shared_mutex>
#include <condition_variable>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "d3d12mtl_abi.h"
#import <QuartzCore/QuartzCore.h>

namespace d3d12mtl::backend {

inline bool g_log = getenv("D3D12MTL_LOG") != nullptr;
#define BLOG(...) do { if (::d3d12mtl::backend::g_log) { fprintf(stderr, "d3d12mtl[backend]: " __VA_ARGS__); fputc('\n', stderr); } } while (0)
#define BERR(...) do { fprintf(stderr, "d3d12mtl[backend] error: " __VA_ARGS__); fputc('\n', stderr); } while (0)

template <class T> d3dmtl_handle retain(T obj) { return (d3dmtl_handle)(uintptr_t)(__bridge_retained void *)obj; }
template <class T> T borrow(d3dmtl_handle h) { return (__bridge T)(void *)(uintptr_t)h; }
inline void release(d3dmtl_handle h) { if (h) (void)(__bridge_transfer id)(void *)(uintptr_t)h; }

extern std::atomic<uint64_t> g_residency_us, g_residency_commits, g_throttle_us, g_replay_us, g_commit_us;
struct Device;
struct Queue;
void device_bury(Device *d, id<MTLAllocation> obj);

struct QueueMutex {
  std::timed_mutex m;
  std::atomic<uint64_t> owner{0};
  std::atomic<void *> owner_pc{nullptr};
  std::atomic<double> since{0};
  void lock();
  bool try_lock();
  void unlock() { owner = 0; owner_pc = nullptr; m.unlock(); }
};
struct PsoArchiveState {
  id<MTL4Compiler> archive_compiler = nil;
  id<MTL4Archive> archive = nil;
  id<MTL4Archive> delta_archive = nil;
  id<MTL4PipelineDataSetSerializer> serializer = nil;
  std::string path;
  std::string delta_path;
  std::string manifest_path;
  uint64_t base_file_size = 0;
  std::mutex flush_lock;
  std::mutex manifest_lock;
  std::unordered_set<uint64_t> manifest_hashes;
  std::vector<std::vector<uint8_t>> manifest_pending;
  uint64_t max_manifest = 8192;
  std::atomic<bool> capture_enabled{false};
  std::atomic<bool> serializer_alive{false};
  std::atomic<bool> serializer_poisoned{false};
  std::atomic<bool> prewarm_stop{false};
  std::atomic<bool> async_flush_queued{false};
  std::atomic<uint64_t> captured{0};
  std::atomic<uint64_t> dirty{0};
  std::atomic<uint64_t> prewarm_compiled{0};
  std::atomic<uint64_t> prewarm_total{0};
  std::atomic<double> last_flush{0.0};
  std::atomic<double> last_compile_t{0.0};
  uint64_t max_psos = 16384;
};
struct CounterHeapSlice {
  id<MTL4CounterHeap> heap = nil;
  uint32_t heap_idx = 0;
  uint32_t base = 0;
  uint32_t count = 0;
  explicit operator bool() const { return heap != nil && count > 0; }
};

struct CounterHeapPool {
  static constexpr uint32_t kMaxHeaps = 4;
  static constexpr uint32_t kHeapCap = 4096;
  static constexpr uint32_t kSliceUnit = 512;
  static constexpr uint32_t kUnitsPerHeap = kHeapCap / kSliceUnit;

  std::mutex lock;
  struct Entry {
    id<MTL4CounterHeap> heap = nil;
    uint8_t used_mask = 0;
  };
  Entry heaps[kMaxHeaps];
  uint32_t allocated = 0;

  CounterHeapSlice acquire(id<MTLDevice> mtl, uint32_t want, NSError **out_err = nil) {
    if (!mtl) return {};
    uint32_t units = (want + kSliceUnit - 1) / kSliceUnit;
    if (units == 0) units = 1;
    if (units > kUnitsPerHeap) units = kUnitsPerHeap;
    const uint8_t need_mask = (uint8_t)((1u << units) - 1u);
    std::lock_guard<std::mutex> g(lock);
    auto find_run = [&](uint32_t hi) -> int {
      for (uint32_t u = 0; u + units <= kUnitsPerHeap; u++) {
        uint8_t m = (uint8_t)(need_mask << u);
        if ((heaps[hi].used_mask & m) == 0) {
          heaps[hi].used_mask |= m;
          return (int)u;
        }
      }
      return -1;
    };
    for (uint32_t hi = 0; hi < allocated; hi++) {
      int u = find_run(hi);
      if (u >= 0) return {heaps[hi].heap, hi, (uint32_t)u * kSliceUnit, units * kSliceUnit};
    }
    if (allocated >= kMaxHeaps) return {};
    MTL4CounterHeapDescriptor *hd = [MTL4CounterHeapDescriptor new];
    hd.type = MTL4CounterHeapTypeTimestamp;
    hd.count = kHeapCap;
    id<MTL4CounterHeap> h = [mtl newCounterHeapWithDescriptor:hd error:out_err];
    if (!h) return {};
    const uint32_t hi = allocated++;
    heaps[hi].heap = h;
    heaps[hi].used_mask = need_mask;
    return {h, hi, 0, units * kSliceUnit};
  }

  void release(CounterHeapSlice &s) {
    if (!s.heap || !s.count) return;
    std::lock_guard<std::mutex> g(lock);
    if (s.heap_idx < allocated) {
      uint32_t u0 = s.base / kSliceUnit;
      uint32_t units = (s.count + kSliceUnit - 1) / kSliceUnit;
      if (u0 + units <= kUnitsPerHeap) {
        uint8_t m = (uint8_t)(((1u << units) - 1u) << u0);
        heaps[s.heap_idx].used_mask &= (uint8_t)~m;
      }
    }
    s = {};
  }

  void stats(uint32_t *out_heaps, uint32_t *out_units) {
    std::lock_guard<std::mutex> g(lock);
    if (out_heaps) *out_heaps = allocated;
    if (out_units) {
      uint32_t u = 0;
      for (uint32_t i = 0; i < allocated; i++) u += (uint32_t)__builtin_popcount((unsigned)heaps[i].used_mask);
      *out_units = u;
    }
  }
};

struct ViewPoolManager {
  static constexpr uint32_t kChunkSlots = 4096;
  struct Slab {
    id<MTLTextureViewPool> pool API_AVAILABLE(macos(26.0)) = nil;
    uint32_t global_id = 0;
    std::vector<uint32_t> free_slots;
  };
  struct ViewGrave {
    uint32_t slab_idx = 0;
    uint32_t slot = 0;
    std::vector<std::pair<Queue *, uint64_t>> wait;
  };
  std::mutex lock;
  std::vector<Slab> slabs;
  std::deque<ViewGrave> graves;
};

void view_pool_shutdown(Device *d);
void view_pool_release(d3dmtl_handle h);
void view_pool_reap(Device *d);
void view_pool_stats(uint64_t *pooled, uint64_t *objects);
void nan_scan_present(bool sync_flush = false);

struct Device {
  id<MTLDevice> mtl;
  id<MTL4Compiler> compiler;
  uint32_t coherent_threads_budget = 16384u;

  std::shared_ptr<PsoArchiveState> pso_archive_state;
  void flush_pso_archive(bool force = false);
  uint32_t apple_family = 0;

  id<MTLResidencySet> residency;
  std::mutex residency_stage_lock;
  std::mutex residency_commit_lock;
  std::vector<id<MTLAllocation>> residency_adds;
  std::vector<id<MTLAllocation>> residency_removes;
  std::atomic<bool> residency_dirty{false};
  std::atomic<bool> residency_pinned{false};
  std::atomic<bool> uses_tbo_offset{false};
  struct PreTboView {
    id<MTLBuffer> buf;
    id<MTLTextureViewPool> pool;
    uint64_t base;
    uint32_t pixel_format;
    uint32_t element_size;
    uint32_t elements;
    uint32_t flags;
    uint32_t slot;
    bool writable;
  };
  std::mutex pre_tbo_lock;
  std::vector<PreTboView> pre_tbo_views;
  std::atomic<double> last_submit_time{0.0};
  std::atomic<uint32_t> mem_pressure{0};
  std::atomic<bool> heartbeat_stop{false};
  std::mutex heartbeat_lock;
  std::condition_variable heartbeat_cv;
  std::thread heartbeat_thread;
  dispatch_source_t mem_pressure_src = nil;
  void start_residency_heartbeat();
  void unpin_residency();
  void stop_residency_heartbeat();
  ~Device();

  std::mutex zero_lock;
  std::vector<id<MTLTexture>> zero_pending;
  struct A64HeaderInit { id<MTLBuffer> buf; uint32_t pitch; uint32_t slice_pitch; uint64_t size; };
  std::vector<A64HeaderInit> a64_init_pending;
  std::atomic<bool> zero_has_pending{false};
  std::mutex zero_submit_lock;
  struct ZeroSlot {
    id<MTL4CommandAllocator> alloc = nil;
    id<MTLBuffer> hdr_scratch = nil;
    uint64_t done_at = 0;
  };
  static constexpr size_t kZeroSlots = 4;
  ZeroSlot zero_slots[kZeroSlots] = {};
  id<MTL4CommandQueue> zero_queue;
  id<MTLSharedEvent> zero_event;
  std::atomic<uint64_t> zero_serial{0};

  std::mutex hsr_depth_lock;
  std::unordered_map<uint64_t, id<MTLTexture>> hsr_depth_pool;
  struct DummyRtEntry {
    uint32_t w, h, fmt, samples, layers;
    id<MTLTexture> tex;
  };
  std::mutex dummy_rt_lock;
  std::vector<DummyRtEntry> dummy_rt_pool;

  std::mutex a64_tex_lock;
  std::unordered_map<uint64_t, id<MTLTexture>> a64_tex_by_va;
  void register_a64_texture(uint64_t buf_va, id<MTLTexture> t) {
    if (!buf_va || !t) return;
    std::lock_guard<std::mutex> g(a64_tex_lock);
    a64_tex_by_va[buf_va] = t;
  }
  bool unregister_a64_texture(uint64_t buf_va, id<MTLTexture> t = nil) {
    if (!buf_va) return false;
    std::lock_guard<std::mutex> g(a64_tex_lock);
    auto it = a64_tex_by_va.find(buf_va);
    if (it == a64_tex_by_va.end()) return false;
    if (t && it->second != t) return false;
    a64_tex_by_va.erase(it);
    return true;
  }
  id<MTLTexture> find_a64_texture(uint64_t buf_va) {
    if (!buf_va) return nil;
    std::lock_guard<std::mutex> g(a64_tex_lock);
    auto it = a64_tex_by_va.find(buf_va);
    return it == a64_tex_by_va.end() ? nil : it->second;
  }

  std::mutex clear_pso_lock;
  std::unordered_map<uint64_t, id<MTLRenderPipelineState>> clear_psos;

  std::mutex dsv_clear_lock;
  std::unordered_map<uint32_t, id<MTLRenderPipelineState>> dsv_clear_psos;
  id<MTLDepthStencilState> dsv_clear_dss[4] = {};

  std::mutex vrs_lock;
  std::unordered_map<uint64_t, id<MTLRasterizationRateMap>> vrs_maps;

  std::mutex clear_uav_pso_lock;
  id<MTLComputePipelineState> clear_uav_psos[9] = {};

  std::mutex vis_lock;
  std::unordered_set<VisSlotKey, VisSlotHash> vis_written_slots;
  id<MTLComputePipelineState> vis_accum_pso;

  std::mutex zero_buf_lock;
  id<MTLBuffer> zero_buf;
  double zero_buf_last_used = 0.0;
  id<MTLBuffer> zeros(uint64_t bytes) {
    id<MTLBuffer> old = nil;
    id<MTLBuffer> cur = nil;
    {
      std::lock_guard<std::mutex> g(zero_buf_lock);
      if (!zero_buf || zero_buf.length < bytes) {
        old = zero_buf;
        uint64_t size = std::max<uint64_t>(bytes, 1u << 20);
        size = (size + (1u << 20) - 1) & ~(uint64_t)((1u << 20) - 1);
        zero_buf = [mtl newBufferWithLength:size options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];
        memset(zero_buf.contents, 0, size);
        add(zero_buf);
      }
      zero_buf_last_used = CACurrentMediaTime();
      cur = zero_buf;
    }
    if (old) device_bury(this, old);
    return cur;
  }
  void trim_zero_buf(bool force = false) {
    id<MTLBuffer> old = nil;
    {
      std::lock_guard<std::mutex> g(zero_buf_lock);
      if (zero_buf && zero_buf.length > (16ull << 20) &&
          (force || (CACurrentMediaTime() - zero_buf_last_used) > 15.0)) {
        old = zero_buf;
        zero_buf = nil;
      }
    }
    if (old) device_bury(this, old);
  }

  id<MTLBuffer> tess_tables;

  std::mutex as_lock;
  std::unordered_map<uint64_t, id<MTLAccelerationStructure>> as_by_va;
  std::unordered_map<uint64_t, RtAsMeta> as_meta_by_va;
  std::unordered_map<uint64_t, RtSerRecord> ser_as_by_va;
  std::vector<RtSerRecord> ser_as_history;
  std::vector<RtPendingDeserTlas> pending_deser_tlas;
  id<MTLComputePipelineState> rt_unpack_pso;

  bool has_mtl4_rt = false;
  id<MTLCommandQueue> rt_m3_queue;
  id<MTLSharedEvent> rt_m3_event;
  uint64_t rt_m3_seq = 0;
  std::mutex buf_va_lock;
  std::multimap<uint64_t, id<MTLBuffer>> buf_by_va;
  uint64_t max_buf_len = 0;
  void register_buffer(id<MTLBuffer> b) {
    if (!b || !b.length) return;
    std::lock_guard<std::mutex> g(buf_va_lock);
    buf_by_va.emplace(b.gpuAddress, b);
    if (b.length > max_buf_len) max_buf_len = b.length;
  }
  void unregister_buffer(id<MTLBuffer> b) {
    if (!b) return;
    std::lock_guard<std::mutex> g(buf_va_lock);
    auto range = buf_by_va.equal_range(b.gpuAddress);
    for (auto it = range.first; it != range.second; ++it) {
      if (it->second == b) {
        buf_by_va.erase(it);
        break;
      }
    }
  }
  bool find_buffer(uint64_t va, id<MTLBuffer> *out_buf, uint64_t *out_off) {
    std::lock_guard<std::mutex> g(buf_va_lock);
    auto it = buf_by_va.upper_bound(va);
    const uint64_t min_start = va > max_buf_len ? va - max_buf_len : 0;
    while (it != buf_by_va.begin()) {
      --it;
      if (va < it->first + it->second.length) {
        *out_buf = it->second;
        *out_off = va - it->first;
        return true;
      }
      if (it->first < min_start) break;
    }
    return false;
  }
  std::mutex mfx_m3_lock;
  id<MTLCommandQueue> mfx_m3_queue;
  id<MTLSharedEvent> mfx_m3_event;
  uint64_t mfx_m3_seq = 0;
  std::mutex cpu_io_lock;
  id<MTLCommandQueue> cpu_io_queue = nil;
  CounterHeapPool counter_pool;
  ViewPoolManager view_pool;
  uint32_t f16_overflow_mask = 0;

  std::mutex denoise_lock;
  std::vector<std::pair<std::array<uint64_t, 15>, id<MTL4FXTemporalDenoisedScaler>>> denoisers;
  id<MTLFence> denoise_fences[4] = {};
  uint32_t denoise_fence_idx = 0;
  void add(id<MTLAllocation> a) {
    if (!a) return;
    std::lock_guard<std::mutex> g(residency_stage_lock);
    residency_adds.push_back(a);
    residency_dirty.store(true, std::memory_order_release);
  }
  void remove(id<MTLAllocation> a) {
    if (!a) return;
    std::lock_guard<std::mutex> g(residency_stage_lock);
    residency_removes.push_back(a);
    residency_dirty.store(true, std::memory_order_release);
  }

  std::mutex grave_lock;
  std::vector<Queue *> queues;
  struct Grave { d3dmtl_handle h; std::vector<std::pair<Queue *, uint64_t>> wait; };
  std::deque<Grave> graves;
  void commit_residency() {
    if (!residency_dirty.load(std::memory_order_acquire)) return;
    std::vector<id<MTLAllocation>> adds, rems;
    {
      std::lock_guard<std::mutex> g(residency_stage_lock);
      if (!residency_dirty.load(std::memory_order_relaxed)) return;
      adds.swap(residency_adds);
      rems.swap(residency_removes);
      residency_dirty.store(false, std::memory_order_release);
    }
    std::lock_guard<std::mutex> cg(residency_commit_lock);
    double t0 = CACurrentMediaTime();
    for (id<MTLAllocation> a : adds) [residency addAllocation:a];
    for (id<MTLAllocation> a : rems) [residency removeAllocation:a];
    [residency commit];
    g_residency_us += (uint64_t)((CACurrentMediaTime() - t0) * 1e6);
    g_residency_commits++;
  }
};

inline Device *dev(d3dmtl_handle h) { return reinterpret_cast<Device *>((uintptr_t)h); }

constexpr uint64_t kUploadChunk = 1 << 20;

bool allocator_fit();
uint64_t lib_cache_cap();

bool dxm_aa_encode(Device *d, Queue *q, id<MTL4CommandBuffer> cb, id<MTLTexture> in, id<MTLTexture> out);
extern std::atomic<uint64_t> g_mem_lib_bytes, g_mem_lib_evicted;
void evict_mem_lib_cache_pressure(uint64_t keep_bytes = (8ull << 20));
void reclaim_pso_memory(bool drained);
dispatch_queue_t reclaim_dispatch_queue();
void async_release_objc(std::vector<id> &&objs);
void async_release_handles(std::vector<d3dmtl_handle> &&handles);
void pso_pool_drain_device(Device *d);
void dxr_device_cleanup(Device *d);
void demote_pcore_overrides();
inline Device::~Device() {
  dxr_device_cleanup(this);
  pso_pool_drain_device(this);
  nan_scan_present(true);
  if (pso_archive_state) pso_archive_state->prewarm_stop.store(true, std::memory_order_release);
  flush_pso_archive(true);
  stop_residency_heartbeat();
  view_pool_shutdown(this);
}
uint64_t allocator_cap();
uint64_t allocator_pool_cap();
extern std::atomic<uint64_t> g_allocators_dropped;

inline id<MTL4CommandAllocator> recycle_allocator(id<MTLDevice> dev, id<MTL4CommandAllocator> a) {
  const uint64_t cap = allocator_cap();
  if (cap && a.allocatedSize > cap) {
    g_allocators_dropped.fetch_add(1, std::memory_order_relaxed);
    return [dev newCommandAllocator];
  }
  [a reset];
  return a;
}

struct Queue {
  Device *device;
  id<MTL4CommandQueue> mtl;

  id<MTLSharedEvent> timeline;
  uint64_t submits = 0;
  uint64_t zero_waited = 0;
  struct PendingWait { id<MTLSharedEvent> ev; uint64_t val; };
  struct DeferredOp {
    id<MTL4CommandBuffer> cb;
    MTL4CommitOptions *opts = nil;
    uint64_t timeline_val = 0;
    std::vector<PendingWait> waits;
    id<MTLSharedEvent> sig_ev;
    uint64_t sig_val = 0;
  };
  std::vector<PendingWait> pending_waits;
  std::deque<DeferredOp> deferred;

  struct BatchedCb {
    id<MTL4CommandBuffer> cb = nil;
    uint64_t submit_id = 0;
  };
  struct BatchedSig {
    id<MTLSharedEvent> ev = nil;
    uint64_t val = 0;
  };
  std::vector<BatchedCb> batched_cbs;
  std::vector<BatchedSig> batched_signals;
  std::unordered_map<const void *, uint64_t> self_signaled;
  void *open_batch = nullptr;
  std::atomic<bool> has_batched{false};
  uint64_t batched_draws = 0, batched_dispatches = 0, batched_encoders = 0;
  uint32_t trim_tick = 0;

  std::atomic<uint64_t> commits_issued{0}, commits_done{0};
  std::atomic<uint64_t> last_gpu_end_ticks{0}, last_gpu_dur_ticks{0}, cbtime_last_ticks{0};
  std::atomic<bool> waited_since_commit{false};
  std::vector<d3dmtl_write_immediate> wi_carry;

  CounterHeapSlice ts_slice;
  std::vector<std::string> ts_labels;
  uint32_t ts_next = 0;
  bool ts_failed = false;

  CounterHeapSlice query_ts_slice;
  uint32_t query_ts_next = 0;
  bool query_ts_failed = false;
  bool query_ts_warmed = false;
  id<MTLBuffer> query_ts_warm_buf;
  struct Pooled {
    id<MTL4CommandAllocator> alloc;
    uint64_t done_at;
    uint64_t peak_stream = 0;
    double last_used = 0.0;
  };
  std::vector<Pooled> allocators;
  struct Chunk { id<MTLBuffer> buf; uint64_t done_at; double last_used = 0.0; };
  std::vector<Chunk> chunks;

  id<MTL4ArgumentTable> args;
  id<MTLFence> late_fence;
  QueueMutex lock;

  id<MTLComputePipelineState> ei_prepare, ei_prepare_batch, ei_prepare_batch_flat, ei_mesh, write_immediate, resolve_queries, resolve_queries_batch;
  id<MTLComputePipelineState> eval_predication;
  id<MTLComputePipelineState> ia_rewrite_indices;
  id<MTLComputePipelineState> rt_write_header, rt_convert_instances;
  std::atomic<bool> sparse_dirty{false};
  std::atomic<bool> pressure_trim{false};
  id<MTL4ArgumentTable> aux_args;
  id<MTL4ArgumentTable> db_emu_args;

  static constexpr uint32_t kEiSlots = 4096;
  id<MTLBuffer> ei_stats;
  std::map<std::tuple<uint32_t, uint32_t, uint32_t>, id<MTLTexture>> resolve_scratch;
  id<MTLBuffer> zero_vb;
  id<MTLBuffer> ia_expand_ib = nil;
  id<MTLBuffer> zero_ib;
  id<MTLBuffer> vis_scratch;
  uint32_t vis_scratch_next = 0;
  struct EiSlot { uint64_t submit; uint32_t pso, kind, max_count; };
  EiSlot ei_info[kEiSlots] = {};
  uint32_t ei_next = 0;

  uint64_t sparse_unmap_submits = 0;

  void release_allocator(id<MTL4CommandAllocator> alloc, uint64_t done_at, uint64_t peak_stream = 0) {
    if (done_at <= sparse_unmap_submits) return;
    allocators.push_back({alloc, done_at, peak_stream, CACurrentMediaTime()});
  }

  void invalidate_allocators_for_sparse_unmap() {
    sparse_unmap_submits = std::max(sparse_unmap_submits, submits);
    const uint64_t completed = timeline.signaledValue;
    std::vector<id> drop;
    for (size_t i = allocators.size(); i-- > 0;) {
      if (allocators[i].done_at <= completed) {
        if (allocators[i].alloc) drop.push_back(allocators[i].alloc);
        allocators.erase(allocators.begin() + i);
      }
    }
    if (!drop.empty()) async_release_objc(std::move(drop));
  }

  id<MTL4CommandAllocator> acquire_allocator(uint64_t bytes = 0, uint64_t *out_peak = nullptr) {
    uint64_t completed = timeline.signaledValue;
    std::vector<id> drop;
    for (size_t i = allocators.size(); i-- > 0;) {
      if (allocators[i].done_at <= completed && allocators[i].done_at <= sparse_unmap_submits) {
        if (allocators[i].alloc) drop.push_back(allocators[i].alloc);
        allocators.erase(allocators.begin() + i);
      }
    }
    const uint64_t cap = allocator_cap();
    if (allocator_fit()) {
      size_t best_fit = SIZE_MAX, best_grow = SIZE_MAX, best_small = SIZE_MAX;
      uint64_t best_fit_sz = UINT64_MAX, best_grow_sz = 0, best_small_sz = UINT64_MAX;
      double best_fit_ts = -1.0, best_grow_ts = -1.0, best_small_ts = -1.0;
      for (size_t i = 0; i < allocators.size(); i++) {
        if (allocators[i].done_at > completed) continue;
        const uint64_t sz = allocators[i].alloc.allocatedSize;
        if (cap && sz > cap) continue;
        const double ts = allocators[i].last_used;
        const uint64_t sz_bucket = sz >> 18;
        if (bytes == 0) {
          const uint64_t cur_bucket = best_small_sz >> 18;
          if (best_small == SIZE_MAX || sz_bucket < cur_bucket || (sz_bucket == cur_bucket && ts > best_small_ts)) {
            best_small = i; best_small_sz = sz; best_small_ts = ts;
          }
        } else if (allocators[i].peak_stream >= bytes) {
          if ((sz > (4ull << 20)) && (allocators[i].peak_stream > bytes * 4)) continue;
          const uint64_t cur_bucket = best_fit_sz >> 18;
          if (best_fit == SIZE_MAX || sz_bucket < cur_bucket || (sz_bucket == cur_bucket && ts > best_fit_ts)) {
            best_fit = i; best_fit_sz = sz; best_fit_ts = ts;
          }
        } else {
          const uint64_t cur_bucket = best_grow_sz >> 18;
          if (best_grow == SIZE_MAX || sz_bucket > cur_bucket || (sz_bucket == cur_bucket && ts > best_grow_ts)) {
            best_grow = i; best_grow_sz = sz; best_grow_ts = ts;
          }
        }
      }
      if (!drop.empty()) async_release_objc(std::move(drop));
      const size_t pick = (bytes == 0) ? best_small : (best_fit != SIZE_MAX ? best_fit : best_grow);
      if (pick != SIZE_MAX) {
        id<MTL4CommandAllocator> a = allocators[pick].alloc;
        const uint64_t pk = allocators[pick].peak_stream;
        allocators.erase(allocators.begin() + pick);
        if (out_peak) *out_peak = bytes > pk ? bytes : pk;
        [a reset];
        return a;
      }
      if (out_peak) *out_peak = bytes;
      return [device->mtl newCommandAllocator];
    }
    for (size_t i = 0; i < allocators.size();) {
      if (allocators[i].done_at <= completed) {
        id<MTL4CommandAllocator> a = allocators[i].alloc;
        const uint64_t pk = allocators[i].peak_stream;
        allocators.erase(allocators.begin() + i);
        if (cap && a.allocatedSize > cap) {
          g_allocators_dropped.fetch_add(1, std::memory_order_relaxed);
          if (a) drop.push_back(a);
          continue;
        }
        if (!drop.empty()) async_release_objc(std::move(drop));
        if (out_peak) *out_peak = bytes > pk ? bytes : pk;
        [a reset];
        return a;
      }
      i++;
    }
    if (!drop.empty()) async_release_objc(std::move(drop));
    if (out_peak) *out_peak = bytes;
    return [device->mtl newCommandAllocator];
  }

  id<MTL4CommandAllocator> acquire_batch_allocator() {
    uint64_t completed = timeline.signaledValue;
    std::vector<id> drop;
    for (size_t i = allocators.size(); i-- > 0;) {
      if (allocators[i].done_at <= completed && allocators[i].done_at <= sparse_unmap_submits) {
        if (allocators[i].alloc) drop.push_back(allocators[i].alloc);
        allocators.erase(allocators.begin() + i);
      }
    }
    if (!drop.empty()) async_release_objc(std::move(drop));
    const uint64_t cap = allocator_cap();
    size_t best = SIZE_MAX;
    double best_ts = -1.0;
    for (size_t i = 0; i < allocators.size(); i++) {
      if (allocators[i].done_at > completed) continue;
      const uint64_t sz = allocators[i].alloc.allocatedSize;
      if (cap && sz > cap) continue;
      const double ts = allocators[i].last_used;
      if (best == SIZE_MAX || ts > best_ts) {
        best = i; best_ts = ts;
      }
    }
    if (best != SIZE_MAX) {
      id<MTL4CommandAllocator> a = allocators[best].alloc;
      allocators.erase(allocators.begin() + best);
      [a reset];
      return a;
    }
    return [device->mtl newCommandAllocator];
  }

  void trim_chunks() {
    uint64_t completed = timeline.signaledValue, idle = 0;
    const double now = CACurrentMediaTime();
    const uint32_t pressure = device->mem_pressure.load(std::memory_order_acquire);
    const uint64_t idle_budget = pressure >= 1u ? (4ull << 20) : (32ull << 20);
    size_t kept_warm = 0;
    bool removed_any = false;
    std::vector<id> drop;
    for (size_t i = chunks.size(); i-- > 0;) {
      if (chunks[i].done_at > completed) continue;
      uint64_t len = chunks[i].buf.length;
      const bool cold = (chunks[i].last_used > 0.0 && (now - chunks[i].last_used) > (pressure >= 1u ? 2.0 : 10.0));
      if (len > kUploadChunk || idle + len > idle_budget || (cold && kept_warm >= 1)) {
        device->remove(chunks[i].buf);
        device->unregister_buffer(chunks[i].buf);
        if (chunks[i].buf) drop.push_back(chunks[i].buf);
        chunks.erase(chunks.begin() + i);
        removed_any = true;
      } else {
        idle += len;
        kept_warm++;
      }
    }
    if (removed_any) device->commit_residency();
    if (pressure >= 1u) device->trim_zero_buf(true);
    else device->trim_zero_buf(false);
    const uint64_t cap = allocator_cap();
    if (cap) {
      for (size_t i = allocators.size(); i-- > 0;) {
        if (allocators[i].done_at <= completed && allocators[i].alloc.allocatedSize > cap) {
          if (allocators[i].alloc) drop.push_back(allocators[i].alloc);
          allocators.erase(allocators.begin() + i);
          g_allocators_dropped.fetch_add(1, std::memory_order_relaxed);
        }
      }
    }
    const uint64_t pool_cap = allocator_pool_cap();
    if (pool_cap) {
      const double now = CACurrentMediaTime();
      constexpr double kStaleSec = 10.0;
      size_t idle_cnt = 0;
      uint64_t total_bytes = 0;
      for (const auto &a : allocators) {
        total_bytes += a.alloc.allocatedSize;
        if (a.done_at <= completed) idle_cnt++;
      }
      while (idle_cnt > 2 && (total_bytes > pool_cap || allocators.size() > 64)) {
        const double stale = (pressure >= 1u || total_bytes > pool_cap || (allocators.size() > 64 && idle_cnt > 8)) ? 2.0 : kStaleSec;
        size_t victim = SIZE_MAX;
        uint64_t victim_sz = 0;
        for (size_t i = 0; i < allocators.size(); i++) {
          if (allocators[i].done_at > completed) continue;
          if (now - allocators[i].last_used < stale) continue;
          const uint64_t sz = allocators[i].alloc.allocatedSize;
          if (victim == SIZE_MAX || sz > victim_sz) { victim = i; victim_sz = sz; }
        }
        if (victim == SIZE_MAX) break;
        total_bytes -= victim_sz;
        idle_cnt--;
        if (allocators[victim].alloc) drop.push_back(allocators[victim].alloc);
        allocators.erase(allocators.begin() + victim);
        g_allocators_dropped.fetch_add(1, std::memory_order_relaxed);
      }
    } else if (allocators.size() > 64) {
      for (size_t i = allocators.size(); i-- > 0 && allocators.size() > 64;) {
        if (allocators[i].done_at <= completed) {
          if (allocators[i].alloc) drop.push_back(allocators[i].alloc);
          allocators.erase(allocators.begin() + i);
        }
      }
    }
    if (!drop.empty()) async_release_objc(std::move(drop));
  }

  void throttle(uint64_t ahead = 64) {
    if (submits <= ahead) return;
    if (timeline.signaledValue >= submits - ahead) return;
    double t0 = CACurrentMediaTime();
    bool ok = [timeline waitUntilSignaledValue:submits - ahead timeoutMS:100];
    g_throttle_us += (uint64_t)((CACurrentMediaTime() - t0) * 1e6);
    if (!ok) {
      static int n;
      if (n++ < 20) fprintf(stderr, "d3d12mtl[backend]: queue %p is %llu submits ahead of the GPU; not waiting longer\n",
                            (void *)this, (unsigned long long)(submits - timeline.signaledValue));
    }
  }

  id<MTLBuffer> acquire_chunk(uint64_t min_size) {
    uint64_t completed = timeline.signaledValue;

    for (size_t i = chunks.size(); i-- > 0;) {
      if (chunks[i].done_at <= completed && chunks[i].buf.length >= min_size) {
        id<MTLBuffer> b = chunks[i].buf;
        chunks.erase(chunks.begin() + i);
        return b;
      }
    }
    id<MTLBuffer> b = [device->mtl newBufferWithLength:std::max(min_size, kUploadChunk)
                                               options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    b.label = @"d3d12mtl upload";
    device->add(b);
    device->register_buffer(b);
    return b;
  }
};

inline Queue *que(d3dmtl_handle h) { return reinterpret_cast<Queue *>((uintptr_t)h); }

constexpr uint32_t kMetalVertexBufferSlots = 24;

struct RootSignature;
struct Pipeline;
struct PsoFormatVariants;

struct AsyncPso {
  enum State : uint8_t { Queued = 0, Running = 1, Done = 2 };
  std::mutex m;
  std::condition_variable cv;
  std::atomic<Pipeline *> real{nullptr};
  std::function<Pipeline *()> create;
  uint64_t dev_handle = 0;
  uint8_t state = Queued;
  bool destroy_on_done = false;
  Pipeline *ready() const { return real.load(std::memory_order_acquire); }
  Pipeline *wait();
  void destroy_async();
};
Pipeline *resolve_pso(Pipeline *p, bool can_skip);
inline bool rt_remap_pso_on() {
  static const bool on = !getenv("D3D12MTL_RT_REMAP") || atoi(getenv("D3D12MTL_RT_REMAP")) != 0;
  return on;
}

extern std::atomic<uint64_t> g_async_psos, g_async_late, g_async_waits, g_async_wait_us, g_async_skips;
struct Pipeline {
  id<MTLRenderPipelineState> pso;
  id<MTLDepthStencilState> depth_stencil;
  d3dmtl_depth_stencil depth_stencil_desc = {};
  id<MTLDepthStencilState> depth_stencil_ro[16] = {};
  bool depth_bounds = false;
  bool ps_early_depth = false;
  uint8_t vi_count = 0;
  bool vi_masking = false;
  bool vi_writes_vpi = false;
  bool vi_writes_rtai = false;
  uint8_t vi_vp[4] = {};
  uint8_t vi_rt[4] = {};
  Pipeline *vi_variants[4] = {};
  id<MTLComputePipelineState> compute;
  MTLSize threads = MTLSizeMake(1, 1, 1);

  bool placeholder = false;
  uint32_t samples = 1;
  uint8_t rt_mask = 0;
  uint32_t rt_format[D3DMTL_MAX_RTS] = {};
  bool rt_remap_inherited = false;
  std::string name;
  uint32_t id = 0;
  bool probe = false;
  bool writes_uav = true;
  bool vs_reads = true;
  bool has_ps = false;
  bool a64_hsr = false;
  bool a64_fbf = false;
  uint32_t a64_fbf_top = 0;
  int32_t a64_fbf_index = -1;

  bool gs = false;
  uint32_t gs_vertex_size = 0, gs_max_prims = 0, gs_instance_count = 1;
  bool gs_point_safe = false;
  uint32_t ib_strip_cut = 0;
  bool vs_cull_gs = false;
  bool vs_cull_has_flat = false;
  uint32_t gs_inst_mult = 1;

  bool tess = false;
  bool tess_has_gs = false;
  uint32_t tess_prim = 0, tess_patches = 0, tess_control_points = 0, tess_threads_per_patch = 0;

  bool stream_out = false;
  bool so_no_raster = false;
  bool so_gs_two_pass = false;
  uint32_t so_max_verts = 1;
  uint32_t so_cb_offset = 0, so_vid_srv_offset = 0, so_uav_offset[D3DMTL_MAX_SO_SLOTS] = {};
  uint32_t so_static_offset = UINT32_MAX, so_orig_size = 0, so_top_size = 0;
  uint32_t so_strides[D3DMTL_MAX_SO_SLOTS] = {};
  uint32_t so_per_vertex_vb_mask = 0;
  uint64_t so_static_va = 0;
  SoGsPlan so_gs_plan;

  bool vpd_depth = false;
  bool uses_float_blend = false;
  uint32_t float_blend_rows[D3DMTL_MAX_RTS][4] = {};
  uint32_t vpd_cb_offset = 0;
  uint32_t vpd_static_offset = UINT32_MAX, vpd_orig_size = 0, vpd_top_size = 0;
  uint64_t vpd_static_va = 0;

  bool uses_sidecar = false;
  bool raster_line_emu = false;
  bool conservative_raster = false;
  bool centered_msaa = false;
  uint8_t forced_sample_count = 0;
  uint8_t storage_sample_count = 1;
  struct SidecarLayout {
    uint32_t cb_offset = 0;
    uint32_t srv_sc_offset = 0;
    uint32_t smp_sc_offset = 0;
    uint32_t res_pool_offset = 0;
    uint32_t static_smp_sc_offset = 0;
    uint32_t vrs_img_offset = UINT32_MAX;
    uint32_t a64_lock_offset = UINT32_MAX;
    uint32_t vpd_cb_offset = UINT32_MAX;
    uint32_t static_offset = UINT32_MAX;
    uint32_t orig_size = 0;
    uint32_t total_size = 0;
    uint64_t static_va = 0;
    uint64_t static_smp_sc_va = 0;
    uint32_t num_static_samplers = 0;
    uint32_t num_params = 0;
    uint32_t param_offsets[32] = {};
    uint8_t param_is_table[32] = {};
    uint8_t param_is_sampler[32] = {};
  } sc_layout;

  bool mesh = false;
  bool mesh_grid_cb = false;
  uint32_t mg_cb_offset = 0;
  uint32_t mg_static_offset = UINT32_MAX, mg_orig_size = 0, mg_top_size = 0;
  uint64_t mg_static_va = 0;
  MTLSize mesh_threads = MTLSizeMake(1, 1, 1), object_threads = MTLSizeMake(0, 0, 0);
  bool has_high_vb = false;
  uint8_t vb_phys_to_d3d[kMetalVertexBufferSlots] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11,
                                                     12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23};
  std::shared_ptr<AsyncPso> async;
  std::shared_ptr<PsoFormatVariants> fmt_variants;
  std::shared_ptr<struct TboRebuild> tbo_rebuild;
  std::shared_ptr<struct VrsLazyState> vrs_state;
  std::shared_ptr<struct DepthBiasEmuState> db_emu_state;
  std::shared_ptr<struct ViewportReachState> vp_reach_state;
  std::shared_ptr<struct TirState> tir_state;
  std::shared_ptr<struct TessRefState> tess_ref;
  bool vrs_outputs_depth = false;
  bool vrs_baked = false;
  int vrs_prim_row = -1;
  bool cs_coherent_loop = false;
  Pipeline *split_rt_hi = nullptr;
  Pipeline *so_cull_companion = nullptr;
};
using GraphicsPipeline = Pipeline;
bool ensure_tbo_compute(Device *d, Pipeline *p);
bool ensure_tbo_graphics(Device *d, Pipeline *p);

MTL4CommitOptions *commit_options(Queue *q);
void flush_queue_waits_now(Queue *q);
void flush_batched_cbs(Queue *q);
void dump_sync_state(uint64_t event);
bool trace_sync();
bool atomic64_emulation();
bool a64_rov();
bool a64_v2();
bool a64_sw_xchg();
bool a64_compact();
bool a64_hsr();
bool a64_hsr_masked();
bool a64_fbf();
uint32_t a64_pitch();
uint32_t a64_compact_pitch(uint32_t width);
constexpr uint32_t kA64HeaderBytes = 256;

inline bool emulate_atomic64(const struct Device *d);
NSUInteger metal_sample_count(id<MTLDevice> dev, uint32_t n);
bool dxil_uses_i64_atomics(const void *code, size_t size);
bool dxil_disassemble(const void *code, size_t size, std::string *out);
bool cull_distance_fix();
bool dxil_uses_cull_distance(const void *code, size_t size);
bool dxil_cull_to_clip(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err);
bool gs_passthrough_collapse_enabled();
bool dxil_collapse_passthrough_gs(const void *vs_code, size_t vs_size, const void *gs_code, size_t gs_size,
                                  std::vector<uint8_t> *out_vs, std::string &err);
bool gs_cubemap_collapse_enabled();
bool dxil_peek_cubemap_gs_cb(const void *gs_code, size_t gs_size, uint32_t *cb_reg, uint32_t *cb_space, uint32_t *face_count);
bool dxil_collapse_cubemap_gs(const void *vs_code, size_t vs_size, const void *gs_code, size_t gs_size,
                              uint32_t alt_cb_space, std::vector<uint8_t> *out_vs, uint32_t *out_inst_mult, std::string &err);
bool ps_return_fix();
bool dxil_ps_returns_to_discards(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err);
bool vsm_earlyz_enabled();
bool dxil_uses_tex_uav(const void *code, size_t size);
bool dxil_vsm_earlyz(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err);
bool typed_offset_fix();
bool dxil_uses_typed_buffers(const void *code, size_t size);
bool dxil_fix_typed_offsets(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err);
bool const_div_fix();
bool dxil_opt_enabled();
bool dxil_fix_const_div(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err);
bool dxil_optimize_and_fix_const_div(const void *code, size_t size, bool do_opt, bool do_cdiv,
                                     std::vector<uint8_t> *out, int *opt_replaced, int *cdiv_replaced, std::string &err,
                                     bool do_conf = true);
bool dxil_emulate_i64_atomics(const void *code, size_t size, bool is_ps, bool allow_hsr, bool allow_fbf,
                              std::vector<uint8_t> *out, int *replaced, bool *hsr_enabled, bool *fbf_enabled,
                              uint32_t *fbf_space, uint32_t *fbf_reg, std::string &err);

constexpr uint32_t kLogicOpSpace = 0x4C4F50;
constexpr uint32_t kStreamOutSpace = 0x7FFF0002u;
bool logic_op_emulation();
bool dxil_emulate_logic_ops(const void *code, size_t size, const uint32_t *ops, std::vector<uint8_t> *out, int *replaced, std::string &err);
bool dxil_is_passthrough_point_gs(const void *vs_code, size_t vs_size, const void *gs_code, size_t gs_size);
bool dxil_emulate_stream_out(const void *code, size_t size, const d3dmtl_so_entry *entries, uint32_t num_entries,
                             const uint32_t strides[D3DMTL_MAX_SO_SLOTS], bool no_raster,
                             uint32_t out_strides[D3DMTL_MAX_SO_SLOTS], std::vector<uint8_t> *out, std::string &err,
                             uint32_t *out_max_verts = nullptr);
uint32_t rootsig_create(d3dmtl_rootsig_create *a);
uint32_t rootsig_destroy(d3dmtl_handle_arg *a);
uint32_t pso_create_graphics(d3dmtl_graphics_pso_create *a);
uint32_t pso_destroy(d3dmtl_handle_arg *a);
uint32_t pso_create_compute(d3dmtl_compute_pso_create *a);

extern const d3d12mtl_host_hooks *g_host_hooks;
extern std::atomic<uint64_t> g_exe_base;
bool has_depth(MTLPixelFormat f);
bool has_stencil(MTLPixelFormat f);
uint32_t heap_create(d3dmtl_heap_create *a);
uint32_t buffer_create(d3dmtl_buffer_create *a);
uint32_t texture_create(d3dmtl_texture_create *a);
uint32_t texture_write_subresource(d3dmtl_texture_subresource_io *a);
uint32_t texture_read_subresource(d3dmtl_texture_subresource_io *a);
void flush_zero_pending(Device *d);
void reap_graves(Device *d, bool sync_release = false);
uint32_t update_tile_mappings(d3dmtl_tile_mapping_update *a);
uint32_t copy_tile_mappings(d3dmtl_tile_mapping_copy *a);
uint32_t resource_destroy(d3dmtl_resource_destroy *a);
uint32_t buffer_view_create(d3dmtl_buffer_view_create *a);
uint32_t texture_view_create(d3dmtl_texture_view_create *a);
uint32_t sampler_create(d3dmtl_sampler_create *a);

constexpr uint64_t kRtInstanceStride = 72;
id<MTLAccelerationStructure> as_find(Device *d, uint64_t va);
void as_bury(Device *d, id<MTLAccelerationStructure> as);
MTL4AccelerationStructureDescriptor *make_as_descriptor(bool tlas, uint32_t build_flags, uint32_t count,
                                                        const d3dmtl_rt_geom_desc *geoms, uint64_t inst_va, bool for_prebuild);
MTLAccelerationStructureDescriptor *make_m3_as_descriptor(Device *d, bool tlas, uint32_t build_flags, uint32_t count,
                                                          const d3dmtl_rt_geom_desc *geoms, uint64_t inst_va,
                                                          id<MTLBuffer> count_buf, uint64_t count_off, bool for_prebuild);
uint32_t rt_prebuild_info(d3dmtl_rt_prebuild_info *a);

struct MetalfxReplayResult {
  bool encoded = false;
  uint32_t extra_encoders = 0;
};
MetalfxReplayResult metalfx_encode_upscale(
    Device *d, Queue *q, id<MTL4CommandBuffer> __strong *io_cb, const d3dmtl_cmd_metalfx_upscale *c,
    uint64_t (^alloc_upload)(uint64_t bytes, uint64_t align, void **cpu_out),
    void (^signal_fence)(id<MTLFence> fence),
    void (^mark_ts)(const char *label),
    void (^run_m3_bridge)(void (^encode_m3)(id<MTLCommandBuffer>)));
bool metalfx_encode_denoise(
    Device *d, Queue *q, id<MTL4CommandBuffer> cb, const d3dmtl_cmd_metalfx_denoise *c,
    void (^signal_fence)(id<MTLFence> fence));

bool nanite_check();
uint64_t nanite_mgr();
void nanite_note_copy(Queue *q, id<MTLBuffer> dst, uint64_t offset, uint64_t size);
bool nanite_pending(Queue *q);
void nanite_scan_done();

extern std::atomic<bool> peek_active;
extern std::atomic<bool> nan_scan_active;
bool peek_wanted(const std::string &names, uint32_t width = 0);
uint32_t peek_bpp(MTLPixelFormat f);
bool peek_reserve_bytes(uint64_t bytes);
void peek_push(Queue *q, uint64_t done_at, id<MTLBuffer> buf, MTLPixelFormat fmt,
               uint32_t w, uint32_t h, uint32_t bpr, uint32_t full_w, uint32_t full_h, std::string names);
void peek_present();
bool nan_scan_is_float_format(MTLPixelFormat fmt);
void nan_scan_init_device(Device *d);
bool nan_scan_encode(Queue *q, id<MTL4CommandBuffer> cb, id<MTLTexture> tex,
                     uint32_t level, uint32_t slice, const std::string &names, uint64_t done_at);
void probe_f16_overflow_once(Device *d);

void hud_tick(uint32_t width, uint32_t height, uint64_t fg_generated, bool fg_paused,
              uint32_t hdr_mode = 0, float edr_headroom = 1.0f, float hdr_max_cll = 0.0f);
void hud_note_upscale(uint32_t in_w, uint32_t in_h, uint32_t out_w, uint32_t out_h,
                      bool cnn_active = true, uint32_t tier_id = 0);
void hud_note_low_latency(int mode, float total_ms, float scanout_ms);
int pacing_active_low_latency();
bool pacing_heavy_gpu();
int fg_effective_mode();
const char *fg_engine_label();

struct HudOptStats {
  uint64_t draws = 0, dispatches = 0, encoders = 0, render_encoders = 0, barriers = 0;
  uint64_t gpu_us = 0, submits = 0, submit_us = 0, vram_bytes = 0, lib_bytes = 0;
};
void hud_opt_stats(HudOptStats *out);

void cpu_stats(uint64_t *zero_flushes, uint64_t *zero_wait_us, uint64_t *submit_us, uint64_t *submits);
void msc_stats(uint64_t *cache_hits, uint64_t *converted, uint64_t *convert_us);
void pso_stats(uint64_t *pipelines, uint64_t *compile_us);
uint32_t pso_in_flight();
std::shared_mutex &pso_compiler_rwlock();
void flush_pso_archive_state(const std::shared_ptr<PsoArchiveState> &st, bool force = false);
void pso_manifest_load_existing(const std::shared_ptr<PsoArchiveState> &st);
void pso_manifest_flush_locked(const std::shared_ptr<PsoArchiveState> &st);
void pso_manifest_start_prewarm(id<MTLDevice> mtl, id<MTL4Compiler> plain_compiler,
                                const std::shared_ptr<PsoArchiveState> &st);

uint64_t gpu_chunks();
double live_value(const char *name, double def);
void trace_present(Queue *q, double t_cpu0, double t_cpu1);
std::string live_tag();
uint64_t views_made();
uint64_t gpu_gap_encode_us();
std::string pass_profile_report(double frames);
void gpu_wait_counts(uint64_t *met, uint64_t *pending);
void gpu_gap_kinds(uint64_t *wait_us, uint64_t *present_us, uint64_t *other_us);
void fence_wake_stats(double *avg_us, double *worst_us, uint64_t *n);
void gpu_gap_stats(uint64_t *gap_us, uint64_t *cpu_us, uint64_t *n);
void hud_gpu_stats(uint64_t *draws, uint64_t *dispatches, uint64_t *encoders, uint64_t *gpu_us);

uint32_t adapter_info(d3dmtl_device_create *a);
uint32_t swapchain_create(d3dmtl_swapchain_create *a);
uint32_t swapchain_destroy(d3dmtl_handle_arg *a);
uint32_t swapchain_resize(d3dmtl_swapchain_resize *a);
uint32_t swapchain_present(d3dmtl_swapchain_present *a);

void fg_record(const d3dmtl_cmd_metalfx_fg_prepare *c, id<MTLTexture> depth, id<MTLTexture> motion,
               id<MTLTexture> hudless = nil);

bool fg_capture_enabled();
void fg_capture_record_upscale(Device *d, Queue *q, id<MTL4CommandBuffer> cb,
                               const d3dmtl_cmd_metalfx_upscale *c,
                               id<MTLTexture> depth, id<MTLTexture> motion,
                               NSUInteger in_w, NSUInteger in_h, NSUInteger out_w, NSUInteger out_h);

inline bool emulate_atomic64(const Device *d) {
  static const bool force = getenv("D3D12MTL_ATOMIC64_EMU") && getenv("D3D12MTL_ATOMIC64_EMU")[0] == '2';

  return atomic64_emulation() && (force || d->apple_family < 9);
}

}
