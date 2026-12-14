// d3d12mtl Metal 4 backend — shared internals. SPDX-License-Identifier: LGPL-2.1-or-later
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

// CPU time counters for the fps log (backend.mm, cpu_stats).
extern std::atomic<uint64_t> g_residency_us, g_residency_commits, g_throttle_us, g_replay_us, g_commit_us;
struct Device;
struct Queue;
void device_bury(Device *d, id<MTLAllocation> obj);

// A queue's lock that remembers its holder (thread and caller), so a stall can say who holds it.
struct QueueMutex {
  std::timed_mutex m; // waiters block (immediate wake-up); after 3 s the holder is logged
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
  id<MTL4PipelineDataSetSerializer> serializer = nil;
  std::string path;
  std::string manifest_path;
  std::mutex flush_lock;
  std::mutex manifest_lock;
  std::unordered_set<uint64_t> manifest_hashes;
  std::vector<std::vector<uint8_t>> manifest_pending;
  uint64_t max_manifest = 8192;
  std::atomic<bool> capture_enabled{false};
  std::atomic<bool> serializer_alive{false};
  std::atomic<bool> serializer_poisoned{false};
  std::atomic<bool> prewarm_stop{false};
  std::atomic<uint64_t> captured{0};
  std::atomic<uint64_t> dirty{0};
  std::atomic<uint64_t> prewarm_compiled{0};
  std::atomic<uint64_t> prewarm_total{0};
  std::atomic<double> last_flush{0.0};
  uint64_t max_psos = 4096;
};
struct CounterHeapSlice {
  id<MTL4CounterHeap> heap = nil;
  uint32_t heap_idx = 0;
  uint32_t base = 0;
  uint32_t count = 0;
  explicit operator bool() const { return heap != nil && count > 0; }
};

// Shared MTL4CounterHeap pool guarding Apple AGX's ~31-32 per-process hardware ceiling.
// Allocates at most kMaxHeaps (8) x 4096-entry timestamp heaps sliced in 512-entry units (64 units max).
struct CounterHeapPool {
  static constexpr uint32_t kMaxHeaps = 8;
  static constexpr uint32_t kHeapCap = 4096;
  static constexpr uint32_t kSliceUnit = 512;
  static constexpr uint32_t kUnitsPerHeap = kHeapCap / kSliceUnit; // 8

  std::mutex lock;
  struct Entry {
    id<MTL4CounterHeap> heap = nil;
    uint8_t used_mask = 0; // bit i = unit i in use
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
  id<MTL4Compiler> compiler; // plain MTL4Compiler (no serializer; immune to gpuarchiver LMDB limits)
  // P1.1 (GAP-B-08): bounded persistent Metal 4 binary PSO archive + serializer per game/GPU/OS.
  std::shared_ptr<PsoArchiveState> pso_archive_state;
  void flush_pso_archive(bool force = false);
  uint32_t apple_family = 0;
  // One residency set holds every resource of the device; it is attached to every queue.
  // Metal 4 has no per-encoder useResource, so this is what keeps resources resident.
  // Staging (add/remove) is decoupled from [residency commit] and the 1 Hz Residency Heartbeat (MUL-06).
  id<MTLResidencySet> residency;
  std::mutex residency_stage_lock;
  std::mutex residency_commit_lock;
  std::vector<id<MTLAllocation>> residency_adds;
  std::vector<id<MTLAllocation>> residency_removes;
  std::atomic<bool> residency_dirty{false};
  std::atomic<double> last_submit_time{0.0};
  std::atomic<uint32_t> mem_pressure{0}; // 0=normal, 1=warn, 2=critical
  std::atomic<bool> heartbeat_stop{false};
  std::mutex heartbeat_lock;
  std::condition_variable heartbeat_cv;
  std::thread heartbeat_thread;
  dispatch_source_t mem_pressure_src = nil;
  void start_residency_heartbeat();
  void stop_residency_heartbeat();
  ~Device();
  // D3D12 committed resources start zeroed; Metal textures start with old memory. Render-target
  // and depth textures are cleared to zero by the next submit on any queue (before its work).
  std::mutex zero_lock;
  std::vector<id<MTLTexture>> zero_pending;
  struct A64HeaderInit { id<MTLBuffer> buf; uint32_t pitch; uint64_t size; };
  std::vector<A64HeaderInit> a64_init_pending; // compact atomic64 vis-buffers needing pitch header + zeroing
  id<MTLBuffer> a64_hdr_scratch;
  id<MTL4CommandQueue> zero_queue;      // clears them (zero_new_textures), lazily created
  id<MTL4CommandAllocator> zero_alloc;
  id<MTLSharedEvent> zero_event;
  uint64_t zero_serial = 0;

  // Cached memoryless Depth32Float textures for opaque attachment-less Nanite HSR passes (0 bytes RAM).
  std::mutex hsr_depth_lock;
  std::unordered_map<uint64_t, id<MTLTexture>> hsr_depth_pool;

  // Buffer-backed RG32Uint textures (64-bit atomic emulation) indexed by their backing buffer's gpuAddress,
  // so attachment-less Nanite HW raster passes can bind them as colorAttachments[0] for tile-local FBF.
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

  // All-zero buffer, the source of zero UAV clears of textures (copies, no upload). It only
  // grows; replaced buffers stay alive (in-flight copies may read them).
  // Rect clears of render targets: a draw per rect with this pipeline (per format and samples)
  std::mutex clear_pso_lock;
  std::unordered_map<uint64_t, id<MTLRenderPipelineState>> clear_psos;
  // Rect clears of depth/stencil targets (per sample count + clear flags)
  std::mutex dsv_clear_lock;
  std::unordered_map<uint32_t, id<MTLRenderPipelineState>> dsv_clear_psos;
  id<MTLDepthStencilState> dsv_clear_dss[4] = {};
  // Opt-in VRS Tier 1 rasterization rate maps (D3D12MTL_VRS_VRR=1)
  std::mutex vrs_lock;
  std::unordered_map<uint64_t, id<MTLRasterizationRateMap>> vrs_maps;
  // Compute ClearUAV pipelines (D3D12MTL_CLEAR_UAV_CS): [type 0=2D,1=2DArray,2=3D]*3 + [elem 0=float,1=uint,2=sint]
  std::mutex clear_uav_pso_lock;
  id<MTLComputePipelineState> clear_uav_psos[9] = {};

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

  id<MTLBuffer> tess_tables; // MSC's tessellator lookup tables, made with the first tessellation pipeline
  // Ray tracing: the MTLAccelerationStructure a D3D12 acceleration structure buffer address stands for (the 64-bit id
  // shaders need is written at that address; see rt_build_as).
  std::mutex as_lock;
  std::unordered_map<uint64_t, id<MTLAccelerationStructure>> as_by_va;
  // Apple9+ uses Metal 4 AS descriptors; Apple7/8 (M1/M2) bridges to Metal 3's AS encoder via MTLSharedEvent.
  bool has_mtl4_rt = false;
  id<MTLCommandQueue> rt_m3_queue;
  id<MTLSharedEvent> rt_m3_event;
  uint64_t rt_m3_seq = 0;
  std::mutex buf_va_lock;
  std::map<uint64_t, id<MTLBuffer>> buf_by_va;
  void register_buffer(id<MTLBuffer> b) {
    if (!b || !b.length) return;
    std::lock_guard<std::mutex> g(buf_va_lock);
    buf_by_va[b.gpuAddress] = b;
  }
  void unregister_buffer(id<MTLBuffer> b) {
    if (!b) return;
    std::lock_guard<std::mutex> g(buf_va_lock);
    buf_by_va.erase(b.gpuAddress);
  }
  bool find_buffer(uint64_t va, id<MTLBuffer> *out_buf, uint64_t *out_off) {
    std::lock_guard<std::mutex> g(buf_va_lock);
    auto it = buf_by_va.upper_bound(va);
    if (it == buf_by_va.begin()) return false;
    --it;
    if (va >= it->first + it->second.length) return false;
    *out_buf = it->second;
    *out_off = va - it->first;
    return true;
  }
  std::mutex mfx_m3_lock;
  id<MTLCommandQueue> mfx_m3_queue;
  id<MTLSharedEvent> mfx_m3_event;
  uint64_t mfx_m3_seq = 0;
  std::mutex cpu_io_lock;
  id<MTLCommandQueue> cpu_io_queue = nil;
  CounterHeapPool counter_pool;
  ViewPoolManager view_pool;
  uint32_t f16_overflow_mask = 0; // bit0=RGBA16F, bit1=RG11B10F overflow to +Inf (D3D12MTL_DIAG_PROBE)
  // MetalFX temporal denoised scaler (DLSS ray reconstruction), per configuration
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
  // Destroyed resources stay alive (and resident) until every queue has finished the work submitted
  // before the destroy, as Windows does: games release resources right after ExecuteCommandLists.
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

bool allocator_fit(); // D3D12MTL_ALLOC_FIT, live
uint64_t lib_cache_cap(); // D3D12MTL_LIB_CACHE_MB (live), bytes, 0 = no cap
// DXM-SR (metalfx_cnn.inc) on an upscaled image: in (shader read) -> out (shader write), same size, in a compute encoder
// of cb that waits for all earlier work of the queue. Reads D3D12MTL_MFX_SR / _CRISP / _NN (live). False when off.
bool dxm_sr_encode(Device *d, Queue *q, id<MTL4CommandBuffer> cb, id<MTLTexture> in, id<MTLTexture> out, uint32_t color_enc = 0);
// FXAA (D3D12MTL_AA, live) in -> out, same size and format: false when off
bool dxm_aa_encode(Device *d, Queue *q, id<MTL4CommandBuffer> cb, id<MTLTexture> in, id<MTLTexture> out);
extern std::atomic<uint64_t> g_mem_lib_bytes, g_mem_lib_evicted; // shader.mm
void evict_mem_lib_cache_pressure(); // shader.mm: drop in-memory MTLLibrary cache on macOS memory pressure
void reclaim_pso_memory(bool drained); // shader.mm: reclaim temporary PSO job zone + idle malloc pages
void pso_pool_drain_device(Device *d); // shader.mm: cancel queued & await running async PSO jobs for `d`
void demote_pcore_overrides();       // backend.mm: release P-core QoS overrides on background/eco mode
inline Device::~Device() {
  pso_pool_drain_device(this);
  nan_scan_present(true);
  if (pso_archive_state) pso_archive_state->prewarm_stop.store(true, std::memory_order_release);
  flush_pso_archive(true);
  stop_residency_heartbeat();
  view_pool_shutdown(this);
}
uint64_t allocator_cap();      // per-allocator cap in bytes, 0 = no cap (D3D12MTL_ALLOC_CAP_MB, live, default 96)
uint64_t allocator_pool_cap(); // total idle allocator pool cap in bytes, 0 = legacy 64-count cap (D3D12MTL_ALLOC_POOL_MB, live, default 128 on <=16 GB Macs, 256 on >16 GB)
extern std::atomic<uint64_t> g_allocators_dropped;
// A finished allocator ready for reuse: reset, or a new one in its place when it has grown past the cap.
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
  // Internal timeline: value N is signalled after the N-th submit. Allocators and upload
  // chunks are recycled once the submit that used them has completed.
  id<MTLSharedEvent> timeline;
  uint64_t submits = 0;
  uint64_t zero_waited = 0; // highest Device::zero_serial awaited by this queue
  struct PendingWait { id<MTLSharedEvent> ev; uint64_t val; };
  struct DeferredOp {
    id<MTL4CommandBuffer> cb; // non-nil = command buffer commit; nil = standalone queue_signal
    MTL4CommitOptions *opts = nil;
    uint64_t timeline_val = 0;
    std::vector<PendingWait> waits;
    id<MTLSharedEvent> sig_ev;
    uint64_t sig_val = 0;
  };
  std::vector<PendingWait> pending_waits;
  std::deque<DeferredOp> deferred;
  // Track B (D3D12MTL_CB_BATCH): coalesce consecutive ready CBs (and their fence signals) into multi-CB commits.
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
  std::unordered_map<const void *, uint64_t> self_signaled; // highest value this queue itself signaled per MTLSharedEvent
  void *open_batch = nullptr; // backend.mm OpenBatch*: open CB + Replayer kept across consecutive submits
  std::atomic<bool> has_batched{false};
  uint64_t batched_draws = 0, batched_dispatches = 0, batched_encoders = 0;
  uint32_t trim_tick = 0;
  // Command buffers committed and finished (feedback) on this queue: how much work the GPU has queued.
  std::atomic<uint64_t> commits_issued{0}, commits_done{0};
  std::atomic<bool> waited_since_commit{false};
  std::vector<d3dmtl_write_immediate> wi_carry; // markers of earlier submits not written yet (under lock)
  // D3D12MTL_PASS_PROFILE (live): GPU timestamps after every encoder, backed by Device::counter_pool.
  CounterHeapSlice ts_slice;
  std::vector<std::string> ts_labels;
  uint32_t ts_next = 0;
  bool ts_failed = false; // a GPU event wait (queue_wait) was queued since the last commit
  // MUL-12: real D3D12_QUERY_TYPE_TIMESTAMP slice from Device::counter_pool.
  CounterHeapSlice query_ts_slice;
  uint32_t query_ts_next = 0;
  bool query_ts_failed = false;
  struct Pooled {
    id<MTL4CommandAllocator> alloc;
    uint64_t done_at;
    uint64_t peak_stream = 0;
    double last_used = 0.0;
  };
  std::vector<Pooled> allocators;
  struct Chunk { id<MTLBuffer> buf; uint64_t done_at; double last_used = 0.0; };
  std::vector<Chunk> chunks;
  // Encoders snapshot argument table bindings when a draw is encoded, so one table per queue
  // serves every draw (verified by tests/m1_triangle: two draws, two root constant values).
  id<MTL4ArgumentTable> args;
  id<MTLFence> late_fence; // D3D12MTL_LATE_VERTEX: updated after a render pass's vertex stage
  QueueMutex lock;
  // ExecuteIndirect pre-pass: its own pipeline and argument table (index 0 = parameters).
  id<MTLComputePipelineState> ei_prepare, ei_prepare_batch, ei_prepare_batch_flat, ei_mesh, write_immediate, resolve_queries, resolve_queries_batch;
  id<MTLComputePipelineState> eval_predication;
  id<MTLComputePipelineState> rt_write_header, rt_convert_instances; // acceleration structure helpers
  std::atomic<bool> sparse_dirty{false}; // tile mappings changed since an encoder last waited for them
  id<MTL4ArgumentTable> aux_args;
  // ExecuteIndirect statistics (see encode_ei_prepass): per command, the largest work its arguments
  // asked for and the active count, written by the pre-pass kernel; read when the GPU stalls.
  static constexpr uint32_t kEiSlots = 4096;
  id<MTLBuffer> ei_stats;
  std::map<std::tuple<uint32_t, uint32_t, uint32_t>, id<MTLTexture>> resolve_scratch; // format, width, height
  id<MTLBuffer> zero_vb; // read by vertex shader inputs the input layout lacks (they read 0, as in D3D12)
  struct EiSlot { uint64_t submit; uint32_t pso, kind, max_count; };
  EiSlot ei_info[kEiSlots] = {};
  uint32_t ei_next = 0;

  void release_allocator(id<MTL4CommandAllocator> alloc, uint64_t done_at, uint64_t peak_stream = 0) {
    allocators.push_back({alloc, done_at, peak_stream, CACurrentMediaTime()});
  }

  // A command allocator keeps the memory it has ever encoded into: reset marks it for reuse but never gives it back,
  // and over minutes of play it kept growing (Elden Ring: 57 allocators, 4.4 GB after load, +0.5 GB a minute).
  // One that has grown past D3D12MTL_ALLOC_CAP_MB (default 32) is dropped once finished, freeing its memory.
  // `bytes`: the size of the D3D12 command streams to encode (0: tiny/unknown). Size-tiered best-fit with MRU
  // tie-breaking keeps small/medium/large allocators isolated (preventing small submits from stealing large
  // allocators or bloating small ones), while letting unused surplus allocators age out after 5 s in trim_chunks.
  id<MTL4CommandAllocator> acquire_allocator(uint64_t bytes = 0, uint64_t *out_peak = nullptr) {
    uint64_t completed = timeline.signaledValue;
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
        const uint64_t sz_bucket = sz >> 18; // 256 KB buckets for MRU tie-break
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
          continue; // released here
        }
        if (out_peak) *out_peak = bytes > pk ? bytes : pk;
        [a reset];
        return a;
      }
      i++;
    }
    if (out_peak) *out_peak = bytes;
    return [device->mtl newCommandAllocator];
  }

  // OpenBatch merges multiple submits into one MTL4CommandBuffer and allocator; size-matching
  // against the first submit's byte count would reject every pooled batch allocator. Pick the
  // MRU finished allocator (<= cap) so hot batch allocators stay warm while surplus
  // loading-spike allocators cool and are reclaimed in trim_chunks().
  id<MTL4CommandAllocator> acquire_batch_allocator() {
    uint64_t completed = timeline.signaledValue;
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

  // UMA-01 / G7: Reverse MRU reuse keeps 1-2 hot upload chunks warm at the tail while burst chunks
  // from map loading cool at the front and are reclaimed after 10 s idle (or immediately under memory pressure).
  void trim_chunks() {
    uint64_t completed = timeline.signaledValue, idle = 0;
    const double now = CACurrentMediaTime();
    const uint32_t pressure = device->mem_pressure.load(std::memory_order_acquire);
    const uint64_t idle_budget = pressure >= 1u ? (4ull << 20) : (32ull << 20);
    size_t kept_warm = 0;
    for (size_t i = chunks.size(); i-- > 0;) {
      if (chunks[i].done_at > completed) continue;
      uint64_t len = chunks[i].buf.length;
      const bool cold = (chunks[i].last_used > 0.0 && (now - chunks[i].last_used) > (pressure >= 1u ? 2.0 : 10.0));
      if (len > kUploadChunk || idle + len > idle_budget || (cold && kept_warm >= 1)) {
        device->remove(chunks[i].buf);
        device->unregister_buffer(chunks[i].buf);
        chunks.erase(chunks.begin() + i);
      } else {
        idle += len;
        kept_warm++;
      }
    }
    if (pressure >= 1u) device->trim_zero_buf(true);
    else device->trim_zero_buf(false);
    const uint64_t cap = allocator_cap();
    if (cap) {
      for (size_t i = allocators.size(); i-- > 0;) {
        if (allocators[i].done_at <= completed && allocators[i].alloc.allocatedSize > cap) {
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
        allocators.erase(allocators.begin() + victim);
        g_allocators_dropped.fetch_add(1, std::memory_order_relaxed);
      }
    } else if (allocators.size() > 64) {
      for (size_t i = allocators.size(); i-- > 0 && allocators.size() > 64;)
        if (allocators[i].done_at <= completed) allocators.erase(allocators.begin() + i);
    }
  }

  // Keeps the CPU at most `ahead` submits in front of the GPU, so a stalled GPU does not let
  // upload memory and command buffers pile up without bound.
  // The wait is short: the GPU work it waits on may itself wait for a fence that this very CPU
  // thread signals after it returns (a 20 s wait here deadlocked level loading in UE).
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
    // UMA-01: reverse MRU scan so 1-2 hot chunks stay reused while old loading-burst chunks age out.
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

// Metal limits buffer bind points to 0..30 (31 total): 0..5 are MSC IR argument/uniform buffers,
// 6..29 are 24 physical vertex buffer slots, and 30 is the permanent zero vertex buffer.
// D3D12 IA slots 0..31 map 1:1 for 0..23 and remap unused physical slots when a PSO uses slots 24..31.
constexpr uint32_t kMetalVertexBufferSlots = 24;

// Converted shaders (shader.mm).
struct RootSignature;   // wraps IRRootSignature*
struct Pipeline;
// A pipeline being compiled on a background thread (shader.mm, D3D12MTL_ASYNC_PSO): the PSO handle the
// game got is a proxy whose `async` points here until the real pipeline exists.
struct AsyncPso {
  enum State : uint8_t { Queued = 0, Running = 1, Done = 2 };
  std::mutex m;
  std::condition_variable cv;
  std::atomic<Pipeline *> real{nullptr};
  std::function<Pipeline *()> create; // moved out when claimed by worker or wait()
  uint64_t dev_handle = 0;
  uint8_t state = Queued;
  bool destroy_on_done = false;       // set by pso_destroy() if still Queued/Running
  Pipeline *ready() const { return real.load(std::memory_order_acquire); }
  Pipeline *wait(); // claims & runs inline if still Queued, else blocks until Done (shader.mm)
  void destroy_async(); // cancels Queued job or awaits Running job and deletes real
};
Pipeline *resolve_pso(Pipeline *p, bool can_skip);
inline bool rt_remap_pso_on() {
  static const bool on = !getenv("D3D12MTL_RT_REMAP") || atoi(getenv("D3D12MTL_RT_REMAP")) != 0;
  return on;
}

extern std::atomic<uint64_t> g_async_psos, g_async_late, g_async_waits, g_async_wait_us, g_async_skips; // shader.mm // shader.mm: the real pipeline, or the proxy (a placeholder) to skip
struct Pipeline {
  id<MTLRenderPipelineState> pso;          // graphics
  id<MTLDepthStencilState> depth_stencil;  // graphics (nil = depth/stencil off)
  id<MTLComputePipelineState> compute;     // compute
  MTLSize threads = MTLSizeMake(1, 1, 1);  // compute: numthreads
  // The shader cannot run on this GPU (64-bit atomics on Apple7): the PSO exists so the game
  // keeps going, and its draws and dispatches are skipped.
  bool placeholder = false;
  uint32_t samples = 1; // graphics: raster sample count
  uint8_t rt_mask = 0;  // bit i = 1 if graphics PSO declares colorAttachments[i].pixelFormat != Invalid
  bool rt_remap_inherited = false; // compiled with MTL4LogicalToPhysicalColorAttachmentMappingStateInherited
  std::string name;  // shader entry points, for GPU error reports
  uint32_t id = 0; // creation order, in the log ("PSO #id")
  bool probe = false; // D3D12MTL_PROBE_PSO=h:<DXIL hash> (debugging)
  bool writes_uav = true; // a shader declares a UAV (render passes cannot merge across barriers)
  bool vs_reads = true;   // the vertex stage declares an SRV or UAV (reads more than constant and vertex buffers)
  bool a64_hsr = false;   // attachment-less Nanite PS with synthetic memoryless Reversed-Z HSR
  bool a64_fbf = false;   // attachment-less Nanite PS rewritten to tile-local framebuffer fetch (colorAttachments[0])
  uint32_t a64_fbf_top = 0;   // byte offset in graphics root arguments for the FBF target's root parameter
  int32_t a64_fbf_index = -1; // descriptor table index (>=0), or -1 for a root descriptor
  // Geometry shader emulated by a mesh pipeline (draws are drawMeshThreadgroups): the vertex
  // shader's output size and the geometry shader's input primitives per mesh threadgroup.
  bool gs = false;
  uint32_t gs_vertex_size = 0, gs_max_prims = 0, gs_instance_count = 1;
  uint32_t gs_inst_mult = 1; // >1 when a multi-face projection GS (e.g. 6-face cubemap) was collapsed into instanced VS
  // Tessellation emulated the same way (draw_tess): the hull shader's reflection; gs_max_prims is the
  // domain shader's (or geometry shader's, when tess_has_gs) input primitives per mesh threadgroup.
  bool tess = false;
  bool tess_has_gs = false;
  uint32_t tess_prim = 0, tess_patches = 0, tess_control_points = 0, tess_threads_per_patch = 0;
  // Stream Output (VS-only or VS+GS) emulated via raw UAV writes in private space kStreamOutSpace.
  bool stream_out = false;
  uint32_t so_max_verts = 1;
  uint32_t so_cb_offset = 0, so_uav_offset[D3DMTL_MAX_SO_SLOTS] = {};
  uint32_t so_static_offset = UINT32_MAX, so_orig_size = 0, so_top_size = 0;
  uint32_t so_strides[D3DMTL_MAX_SO_SLOTS] = {};
  uint64_t so_static_va = 0;
  // D3D12 mesh shader pipeline (DispatchMesh): the amplification (object) and mesh stages' numthreads; an object
  // size of 0,0,0 = no amplification shader.
  bool mesh = false;
  MTLSize mesh_threads = MTLSizeMake(1, 1, 1), object_threads = MTLSizeMake(0, 0, 0);
  bool has_high_vb = false;
  uint8_t vb_phys_to_d3d[kMetalVertexBufferSlots] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11,
                                                     12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23};
  std::shared_ptr<AsyncPso> async; // non-null: a proxy (placeholder = true) for a pipeline still compiling
};
using GraphicsPipeline = Pipeline;

MTL4CommitOptions *commit_options(Queue *q);
void flush_queue_waits_now(Queue *q);
void flush_batched_cbs(Queue *q);
bool trace_sync();
bool atomic64_emulation(); // dxil_patch.cpp: D3D12MTL_ATOMIC64_EMU=1
bool a64_rov();            // D3D12MTL_A64_ROV (default 0, opt-in): pixel shaders use rasterizer-ordered raw buffer
bool a64_v2();             // D3D12MTL_A64_V2 (default 1): branch after depth max + stale-winner re-check
bool a64_sw_xchg();        // D3D12MTL_A64_SW_XCHG (default 1, =0 for A64_V2): compute single-branch if (vh > oh) atomicExchange(lo, vl)
bool a64_compact();        // D3D12MTL_A64_COMPACT (default 1 unless D3D12MTL_A64_PITCH is set): staggered compact pitch
bool a64_hsr();            // D3D12MTL_A64_HSR (default 1, live): memoryless Depth32Float HSR for SV_Position.z PS
bool a64_hsr_masked();     // D3D12MTL_A64_HSR_MASKED (default 1): early-Z-test + late-Z-write for masked discard PS
bool a64_fbf();            // D3D12MTL_A64_FBF (default 0, opt-in): tile-local framebuffer fetch for attachment-less 64-bit PS
uint32_t a64_pitch();      // dxil_patch.cpp: legacy fixed row pitch (D3D12MTL_A64_PITCH)
uint32_t a64_compact_pitch(uint32_t width); // 256B aligned, non-multiple of 1024B to avoid L1 set aliasing
constexpr uint32_t kA64HeaderBytes = 256;
// The emulation is for GPUs without 64-bit atomics (Apple7 = M1). Apple8+ (M2 and later) keep the
// shaders' own 64-bit atomics; D3D12MTL_ATOMIC64_EMU=2 forces the emulation anyway (testing).
inline bool emulate_atomic64(const struct Device *d);
NSUInteger metal_sample_count(id<MTLDevice> dev, uint32_t n); // shader.mm
bool dxil_uses_i64_atomics(const void *code, size_t size);
bool dxil_disassemble(const void *code, size_t size, std::string *out);
bool cull_distance_fix();
bool dxil_uses_cull_distance(const void *code, size_t size); // dxil_patch.cpp: SV_CullDistance -> SV_ClipDistance
bool dxil_cull_to_clip(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err);
bool gs_passthrough_collapse_enabled(); // dxil_patch.cpp: collapse pass-through triangle GS into VS (D3D12MTL_GS_COLLAPSE)
bool dxil_collapse_passthrough_gs(const void *vs_code, size_t vs_size, const void *gs_code, size_t gs_size,
                                  std::vector<uint8_t> *out_vs, std::string &err);
bool gs_cubemap_collapse_enabled(); // dxil_patch.cpp: collapse 6-face cubemap projection GS into 6x instanced VS (D3D12MTL_GS_CUBEMAP_COLLAPSE)
bool dxil_peek_cubemap_gs_cb(const void *gs_code, size_t gs_size, uint32_t *cb_reg, uint32_t *cb_space, uint32_t *face_count);
bool dxil_collapse_cubemap_gs(const void *vs_code, size_t vs_size, const void *gs_code, size_t gs_size,
                              uint32_t alt_cb_space, std::vector<uint8_t> *out_vs, uint32_t *out_inst_mult, std::string &err);
bool ps_return_fix(); // dxil_patch.cpp: early returns -> discards in pixel shaders of PSOs that write no attachment
bool dxil_ps_returns_to_discards(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err);
bool vsm_earlyz_enabled(); // dxil_patch.cpp: plain textureLoad check before unused-result 32-bit texture UMax (D3D12MTL_VSM_EARLYZ)
bool dxil_uses_tex_uav(const void *code, size_t size);
bool dxil_vsm_earlyz(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err);
bool typed_offset_fix(); // dxil_patch.cpp: typed buffer views not 16-byte aligned (on unless D3D12MTL_TYPED_OFFSET=0)
bool dxil_uses_typed_buffers(const void *code, size_t size);
bool dxil_fix_typed_offsets(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err);
bool const_div_fix(); // dxil_patch.cpp: macOS 27.3 Metal miscompile of 32-bit constant dividends (on unless D3D12MTL_FIX_CONST_DIV=0)
bool dxil_opt_enabled(); // dxil_patch.cpp: safe single-pass DXIL IR algebraic optimizations (D3D12MTL_DXIL_OPT=1 default)
bool dxil_fix_const_div(const void *code, size_t size, std::vector<uint8_t> *out, int *replaced, std::string &err);
bool dxil_optimize_and_fix_const_div(const void *code, size_t size, bool do_opt, bool do_cdiv,
                                     std::vector<uint8_t> *out, int *opt_replaced, int *cdiv_replaced, std::string &err);
bool dxil_emulate_i64_atomics(const void *code, size_t size, bool is_ps, bool allow_hsr, bool allow_fbf,
                              std::vector<uint8_t> *out, int *replaced, bool *hsr_enabled, bool *fbf_enabled,
                              uint32_t *fbf_space, uint32_t *fbf_reg, std::string &err);
// D3D12 logic ops on integer render targets (Metal has none): the pixel shader stores op(value, target),
// the target read through MSC framebuffer fetch (SRVs in register space kLogicOpSpace). `ops`: per render
// target 0x100 | D3D12_LOGIC_OP, or 0. D3D12MTL_LOGIC_OPS=0 turns it off (needs libdxcompiler.dylib).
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
// backend.mm & resources.mm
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
void reap_graves(Device *d);
uint32_t update_tile_mappings(d3dmtl_tile_mapping_update *a);
uint32_t copy_tile_mappings(d3dmtl_tile_mapping_copy *a);
uint32_t resource_destroy(d3dmtl_resource_destroy *a);
uint32_t buffer_view_create(d3dmtl_buffer_view_create *a);
uint32_t texture_view_create(d3dmtl_texture_view_create *a);
uint32_t sampler_create(d3dmtl_sampler_create *a);

// raytracing.mm (DXR 1.1 acceleration structure descriptors and prebuild info)
constexpr uint64_t kRtInstanceStride = 72;
id<MTLAccelerationStructure> as_find(Device *d, uint64_t va);
void as_bury(Device *d, id<MTLAccelerationStructure> as);
MTL4AccelerationStructureDescriptor *make_as_descriptor(bool tlas, uint32_t build_flags, uint32_t count,
                                                        const d3dmtl_rt_geom_desc *geoms, uint64_t inst_va, bool for_prebuild);
MTLAccelerationStructureDescriptor *make_m3_as_descriptor(Device *d, bool tlas, uint32_t build_flags, uint32_t count,
                                                          const d3dmtl_rt_geom_desc *geoms, uint64_t inst_va,
                                                          id<MTLBuffer> count_buf, uint64_t count_off, bool for_prebuild);
uint32_t rt_prebuild_info(d3dmtl_rt_prebuild_info *a);

// metalfx.mm (MetalFX temporal upscale, DXM-SR CNN/Next, MetalFX temporal denoiser, FXAA)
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

// nanite.mm (Nanite page-request filtering & readback debugging)
bool nanite_check();
uint64_t nanite_mgr();
void nanite_note_copy(Queue *q, id<MTLBuffer> dst, uint64_t offset, uint64_t size);
bool nanite_pending(Queue *q);
void nanite_scan_done();

// peek.mm (D3D12MTL_PEEK_DIR per-render-pass frame debugging + GPU 1-frame NaN/Inf/HDR-spike scanner)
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

// hud.mm (Metal Performance HUD custom metrics)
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
// Work since the last call (HUD): draws, dispatches, encoders, GPU busy time of all submits (µs).
// GPU idle gaps since the last call (µs), the part where the next work was committed late (µs), count.
uint64_t gpu_chunks(); // early commits of submits being encoded, since the last call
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
void hud_gpu_stats(uint64_t *draws, uint64_t *dispatches, uint64_t *encoders, uint64_t *gpu_us); // pipelines queued or compiling in the background (shader.mm)
// present.mm
uint32_t adapter_info(d3dmtl_device_create *a);
uint32_t swapchain_create(d3dmtl_swapchain_create *a);
uint32_t swapchain_destroy(d3dmtl_handle_arg *a);
uint32_t swapchain_resize(d3dmtl_swapchain_resize *a);
uint32_t swapchain_present(d3dmtl_swapchain_present *a);
// MetalFX frame generation (present.mm): the newest FFX "prepare" (depth, motion vectors, camera),
// recorded at replay and used by the next present.
void fg_record(const d3dmtl_cmd_metalfx_fg_prepare *c, id<MTLTexture> depth, id<MTLTexture> motion,
               id<MTLTexture> hudless = nil);
// Optional G-buffer burst capture for FG training (active only when D3D12MTL_FG_CAPTURE_DIR is set).
bool fg_capture_enabled();
void fg_capture_record_upscale(Device *d, Queue *q, id<MTL4CommandBuffer> cb,
                               const d3dmtl_cmd_metalfx_upscale *c,
                               id<MTLTexture> depth, id<MTLTexture> motion,
                               NSUInteger in_w, NSUInteger in_h, NSUInteger out_w, NSUInteger out_h);

inline bool emulate_atomic64(const Device *d) {
  static const bool force = getenv("D3D12MTL_ATOMIC64_EMU") && getenv("D3D12MTL_ATOMIC64_EMU")[0] == '2';
  // Apple7 (M1) has no 64-bit atomics; Apple8 (M2) has them on buffers only, and Nanite's are on a 64-bit
  // texture (2026-12-02: emulated below Apple9 / M3 to be safe; native from M3 on, untested here).
  return atomic64_emulation() && (force || d->apple_family < 9);
}

} // namespace d3d12mtl::backend
