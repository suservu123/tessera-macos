// d3d12mtl Metal 4 backend — heaps, buffers, textures, tiled resources, views, samplers, and graveyard.
// SPDX-License-Identifier: LGPL-2.1-or-later
#include "backend.hpp"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace d3d12mtl::backend {

const d3d12mtl_host_hooks *g_host_hooks = nullptr; // d3d12mtl_set_host_hooks (Linux engine), else null

namespace {

constexpr uint64_t kTypedViewTail = 512;
std::atomic<uint64_t> g_views_made{0};
std::atomic<uint64_t> g_views_pooled{0};
std::atomic<uint64_t> g_views_object{0};

std::mutex &g_view_slab_lock = *new std::mutex;
std::unordered_map<uint32_t, std::pair<Device *, uint32_t>> &g_view_slabs =
    *new std::unordered_map<uint32_t, std::pair<Device *, uint32_t>>;
std::atomic<uint32_t> g_next_view_slab_id{1};

static bool view_pool_enabled() {
  static const bool on = [] {
    const char *e = getenv("D3D12MTL_VIEW_POOL");
    if (e) return e[0] != '0';
    return true;
  }();
  return on;
}

static inline d3dmtl_handle encode_view_pool_handle(uint32_t global_slab_id, uint32_t slot) {
  return ((uint64_t)global_slab_id << 20) | ((uint64_t)(slot & 0x7FFFFu) << 1) | 1ull;
}

static inline bool decode_view_pool_handle(d3dmtl_handle h, uint32_t *out_gid, uint32_t *out_slot) {
  if ((h & 1ull) == 0) return false;
  *out_gid = (uint32_t)(h >> 20);
  *out_slot = (uint32_t)((h >> 1) & 0x7FFFFu);
  return *out_gid != 0;
}

// Strict lock order: g_view_slab_lock -> d->grave_lock -> d->view_pool.lock.
API_AVAILABLE(macos(26.0))
static bool view_pool_alloc_slot(Device *d, id<MTLTextureViewPool> __strong *out_pool, uint32_t *out_slab_idx,
                                 uint32_t *out_slot, d3dmtl_handle *out_handle) {
  auto try_pop = [&]() -> bool {
    std::lock_guard<std::mutex> g(d->view_pool.lock);
    for (uint32_t i = 0; i < (uint32_t)d->view_pool.slabs.size(); i++) {
      auto &s = d->view_pool.slabs[i];
      if (!s.free_slots.empty()) {
        uint32_t slot = s.free_slots.back();
        s.free_slots.pop_back();
        *out_pool = s.pool;
        *out_slab_idx = i;
        *out_slot = slot;
        *out_handle = encode_view_pool_handle(s.global_id, slot);
        return true;
      }
    }
    return false;
  };
  if (try_pop()) return true;
  // Reclaim GPU-finished view slots before allocating another 4096-slot pool.
  view_pool_reap(d);
  if (try_pop()) return true;

  MTLResourceViewPoolDescriptor *pd = [MTLResourceViewPoolDescriptor new];
  pd.resourceViewCount = ViewPoolManager::kChunkSlots;
  pd.label = @"d3d12mtl texture view pool";
  NSError *err = nil;
  id<MTLTextureViewPool> pool = [d->mtl newTextureViewPoolWithDescriptor:pd error:&err];
  if (!pool) {
    static std::atomic<int> logged{0};
    if (logged++ < 4)
      BERR("newTextureViewPoolWithDescriptor failed (%s); falling back to MTLTexture views",
           err ? err.localizedDescription.UTF8String : "unknown");
    return false;
  }
  const uint32_t gid = g_next_view_slab_id.fetch_add(1, std::memory_order_relaxed);
  std::lock_guard<std::mutex> gg(g_view_slab_lock);
  std::lock_guard<std::mutex> vp(d->view_pool.lock);
  const uint32_t local_idx = (uint32_t)d->view_pool.slabs.size();
  ViewPoolManager::Slab slab;
  slab.pool = pool;
  slab.global_id = gid;
  slab.free_slots.reserve(ViewPoolManager::kChunkSlots - 1);
  for (uint32_t s = ViewPoolManager::kChunkSlots - 1; s >= 1; s--) slab.free_slots.push_back(s);
  d->view_pool.slabs.push_back(std::move(slab));
  g_view_slabs[gid] = {d, local_idx};
  *out_pool = pool;
  *out_slab_idx = local_idx;
  *out_slot = 0;
  *out_handle = encode_view_pool_handle(gid, 0);
  return true;
}

static void view_pool_return_immediate(Device *d, uint32_t slab_idx, uint32_t slot) {
  std::lock_guard<std::mutex> vp(d->view_pool.lock);
  if (slab_idx < d->view_pool.slabs.size()) d->view_pool.slabs[slab_idx].free_slots.push_back(slot);
}

void placed_fallback(const char *what, uint64_t size, uint64_t offset, uint64_t heap_size) {
  static std::atomic<int> n{0};
  if (n++ < 10)
    BERR("placed %s of %llu bytes at %llu could not go into its heap of %llu bytes: own memory (no aliasing)", what,
         (unsigned long long)size, (unsigned long long)offset, (unsigned long long)heap_size);
}

// ID3D12Heap -> MTLHeap of placement type: placed resources go to their D3D12 offsets and alias as
// in D3D12. Untracked: our barriers order the GPU work. The heap is resident as a whole.
// D3D12 heaps start 64 KB-aligned in GPU address space (Unreal's transient allocator aligns absolute
// addresses: heap address + offset). Every heap gets 64 KB more, and placed resources go `pad` bytes
// further in, so that D3D12 offset 0 is 64 KB-aligned.
std::mutex &heap_pad_lock = *new std::mutex;
std::unordered_map<void *, uint64_t> &heap_pads = *new std::unordered_map<void *, uint64_t>;

uint64_t heap_pad(id<MTLHeap> h) {
  std::lock_guard<std::mutex> g(heap_pad_lock);
  auto it = heap_pads.find((__bridge void *)h);
  return it == heap_pads.end() ? 0 : it->second;
}

} // namespace

bool has_depth(MTLPixelFormat f) {
  return f == MTLPixelFormatDepth16Unorm || f == MTLPixelFormatDepth32Float || f == MTLPixelFormatDepth24Unorm_Stencil8 ||
         f == MTLPixelFormatDepth32Float_Stencil8;
}

bool has_stencil(MTLPixelFormat f) {
  return f == MTLPixelFormatStencil8 || f == MTLPixelFormatDepth24Unorm_Stencil8 || f == MTLPixelFormatDepth32Float_Stencil8;
}

uint64_t views_made() { return g_views_made.load(); }

void view_pool_stats(uint64_t *pooled, uint64_t *objects) {
  if (pooled) *pooled = g_views_pooled.load(std::memory_order_relaxed);
  if (objects) *objects = g_views_object.load(std::memory_order_relaxed);
}

void view_pool_shutdown(Device *d) {
  if (!d) return;
  std::lock_guard<std::mutex> gg(g_view_slab_lock);
  std::lock_guard<std::mutex> vp(d->view_pool.lock);
  for (const auto &s : d->view_pool.slabs) g_view_slabs.erase(s.global_id);
  d->view_pool.slabs.clear();
  d->view_pool.graves.clear();
}

void view_pool_reap(Device *d) {
  if (!d) return;
  std::lock_guard<std::mutex> gg(d->grave_lock);
  std::lock_guard<std::mutex> vp(d->view_pool.lock);
  while (!d->view_pool.graves.empty()) {
    const auto &gr = d->view_pool.graves.front();
    bool done = true;
    for (const auto &w : gr.wait) {
      if (std::find(d->queues.begin(), d->queues.end(), w.first) == d->queues.end()) continue;
      uint64_t target = std::min<uint64_t>(w.second, w.first->submits);
      if (w.first->timeline.signaledValue < target) { done = false; break; }
    }
    if (!done) break;
    if (gr.slab_idx < d->view_pool.slabs.size())
      d->view_pool.slabs[gr.slab_idx].free_slots.push_back(gr.slot);
    d->view_pool.graves.pop_front();
  }
}

void view_pool_release(d3dmtl_handle h) {
  uint32_t gid = 0, slot = 0;
  if (!decode_view_pool_handle(h, &gid, &slot)) return;
  std::lock_guard<std::mutex> gg(g_view_slab_lock);
  auto it = g_view_slabs.find(gid);
  if (it == g_view_slabs.end()) return;
  Device *d = it->second.first;
  const uint32_t local_idx = it->second.second;
  std::lock_guard<std::mutex> dg(d->grave_lock);
  std::vector<std::pair<Queue *, uint64_t>> wait;
  wait.reserve(d->queues.size());
  for (Queue *q : d->queues) wait.push_back({q, q->submits + 1});
  std::lock_guard<std::mutex> vp(d->view_pool.lock);
  if (local_idx < d->view_pool.slabs.size())
    d->view_pool.graves.push_back({local_idx, slot, std::move(wait)});
}

// MUL-11 (KK_WORKAROUND_20): 95% WorkingSet E_OUTOFMEMORY cap on macOS < 27 (or explicit
// D3D12MTL_VRAM_CAP_PCT) to prevent jetsam / kernel kills under UMA pressure.
static bool exceeds_working_set_cap(Device *d, uint64_t add_bytes) {
  static const int cap_pct = [] {
    if (const char *e = getenv("D3D12MTL_VRAM_CAP_PCT")) return std::clamp(atoi(e), 0, 100);
    if (@available(macOS 27.0, *)) return 0; // macOS 27+ has improved UMA pager; opt-in via env
    return 95;
  }();
  if (cap_pct <= 0 || !d || !d->mtl) return false;
  const uint64_t limit = (uint64_t)d->mtl.recommendedMaxWorkingSetSize * (uint64_t)cap_pct / 100ull;
  if (!limit) return false;
  if ((uint64_t)d->mtl.currentAllocatedSize + add_bytes <= limit) return false;
  // Reclaim deferred graves & temporary pools before rejecting.
  reap_graves(d);
  d->trim_zero_buf(true);
  evict_mem_lib_cache_pressure();
  if ((uint64_t)d->mtl.currentAllocatedSize + add_bytes <= limit) return false;
  BERR("VRAM cap (%d%% of %.0f MB): rejecting %.1f MB allocation (allocated=%.0f MB)",
       cap_pct, (double)d->mtl.recommendedMaxWorkingSetSize / 1048576.0,
       (double)add_bytes / 1048576.0, (double)d->mtl.currentAllocatedSize / 1048576.0);
  return true;
}

// MUL-09: one-time probe verifying placement-sparse mip-tail support on first sparse texture.
static void probe_sparse_tail_once(Device *d) {
  static std::once_flag once;
  std::call_once(once, [d] {
    if (@available(macOS 26.4, *)) {
      if (!d || !d->mtl || !d->mtl.supportsPlacementSparse) return;
      MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                    width:256 height:256 mipmapped:YES];
      td.storageMode = MTLStorageModePrivate;
      td.usage = MTLTextureUsageShaderRead;
      td.placementSparsePageSize = MTLSparsePageSize64;
      id<MTLTexture> tex = [d->mtl newTextureWithDescriptor:td];
      if (!tex || tex.tailSizeInBytes == 0) return;
      MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
      hd.type = MTLHeapTypePlacement;
      hd.size = std::max<NSUInteger>(65536, tex.tailSizeInBytes);
      hd.storageMode = MTLStorageModePrivate;
      hd.maxCompatiblePlacementSparsePageSize = MTLSparsePageSize64;
      id<MTLHeap> heap = [d->mtl newHeapWithDescriptor:hd];
      if (!heap) return;
      BLOG("MUL-09 sparse mip-tail probe: firstMip=%lu tailBytes=%lu (placement-sparse ready)",
           (unsigned long)tex.firstMipmapInTail, (unsigned long)tex.tailSizeInBytes);
    }
  });
}

uint32_t heap_create(d3dmtl_heap_create *a) {
  Device *d = dev(a->device);
  if (exceeds_working_set_cap(d, a->size + 65536)) return D3DMTL_E_OUTOFMEMORY;
  MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
  hd.type = MTLHeapTypePlacement;
  hd.size = a->size + 65536;
  hd.storageMode = a->storage == D3DMTL_STORAGE_SHARED ? MTLStorageModeShared : MTLStorageModePrivate;
  hd.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  // Private heaps can back tiles of reserved resources (UpdateTileMappings): 64 KiB sparse pages.
  if (@available(macOS 26.4, *))
    if (d->mtl.supportsPlacementSparse && hd.storageMode == MTLStorageModePrivate) {
      hd.maxCompatiblePlacementSparsePageSize = MTLSparsePageSize64;
      hd.size = (hd.size + 65535) & ~(NSUInteger)65535;
    }
  id<MTLHeap> h = [d->mtl newHeapWithDescriptor:hd];
  if (!h) return D3DMTL_E_OUTOFMEMORY;
  uint64_t pad = 0;
  {
    MTLResourceOptions o = (hd.storageMode == MTLStorageModeShared ? MTLResourceStorageModeShared : MTLResourceStorageModePrivate) |
                           MTLResourceHazardTrackingModeUntracked;
    id<MTLBuffer> probe = [h newBufferWithLength:256 options:o offset:0];
    if (probe) pad = (65536 - probe.gpuAddress % 65536) % 65536;
  }
  {
    std::lock_guard<std::mutex> g(heap_pad_lock);
    heap_pads[(__bridge void *)h] = pad;
  }
  d->add(h);
  a->heap = retain(h);
  return D3DMTL_OK;
}

uint32_t buffer_create(d3dmtl_buffer_create *a) {
  Device *d = dev(a->device);
  MTLResourceOptions opts = MTLResourceHazardTrackingModeUntracked |
      (a->storage == D3DMTL_STORAGE_SHARED ? MTLResourceStorageModeShared : MTLResourceStorageModePrivate);
  id<MTLBuffer> b = nil;
  a->placed = 0;
  // Typed buffer views are texture buffers whose width encodes the element offset (16 k + offset,
  // see buffer_view_create): they need up to 15 elements (240 bytes) past the view's end.
  const uint64_t padded = a->size + kTypedViewTail;
  const bool host_shared = g_host_hooks && a->storage == D3DMTL_STORAGE_SHARED;
  if (a->sparse) { // a reserved buffer: 64 KiB tiles, mapped by UpdateTileMappings
    if (@available(macOS 26.4, *)) {
      const uint64_t len = (std::max<uint64_t>(a->size, 65536) + 65535) & ~65535ull;
      b = [d->mtl newBufferWithLength:len options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked
                  placementSparsePageSize:MTLSparsePageSize64];
    }
    if (!b) return D3DMTL_E_OUTOFMEMORY;
    d->add(b);
    d->register_buffer(b);
    a->gpu_address = b.gpuAddress;
    a->cpu_address = 0;
    a->buffer = retain(b);
    return D3DMTL_OK;
  }
  if (a->heap && !host_shared) { // a placed resource: in the heap at its offset (its memory may alias other resources')
    id<MTLHeap> heap = borrow<id<MTLHeap>>(a->heap);
    const uint64_t at = a->heap_offset + heap_pad(heap);
    const MTLStorageMode want_mode = a->storage == D3DMTL_STORAGE_SHARED ? MTLStorageModeShared : MTLStorageModePrivate;
    if (heap.storageMode == want_mode)
      b = [heap newBufferWithLength:(at + padded <= heap.size ? padded : a->size) options:opts offset:at];
    if (b) a->placed = 1;
    else placed_fallback("buffer", a->size, a->heap_offset, heap.size);
  }
  if (!b && host_shared) { // memory the PE side can reach (the guest's), wrapped without a copy
    const d3d12mtl_host_hooks *h = g_host_hooks;
    const uint64_t page = h->page_size ? h->page_size : 16384;
    const uint64_t len = (padded + page - 1) / page * page;
    void *mem = h->alloc_shared(len);
    if (!mem) return D3DMTL_E_OUTOFMEMORY;
    b = [d->mtl newBufferWithBytesNoCopy:mem length:len options:opts
                             deallocator:^(void *p, NSUInteger n) { h->free_shared(p, n); }];
    if (!b) {
      BERR("buffer_create: newBufferWithBytesNoCopy(%p, %llu) failed", mem, (unsigned long long)len);
      h->free_shared(mem, len);
      return D3DMTL_E_OUTOFMEMORY;
    }
    d->add(b);
  }
  if (!b) {
    if (exceeds_working_set_cap(d, padded)) return D3DMTL_E_OUTOFMEMORY;
    b = [d->mtl newBufferWithLength:padded options:opts];
    if (!b) return D3DMTL_E_OUTOFMEMORY;
    d->add(b);
  }
  d->register_buffer(b);
  a->gpu_address = b.gpuAddress;
  a->cpu_address = a->storage != D3DMTL_STORAGE_SHARED ? 0
                   : g_host_hooks ? g_host_hooks->pe_address(b.contents) : (uint64_t)(uintptr_t)b.contents;
  a->buffer = retain(b);
  return D3DMTL_OK;
}

uint32_t texture_create(d3dmtl_texture_create *a) {
  Device *d = dev(a->device);
  MTLTextureDescriptor *td = [MTLTextureDescriptor new];
  static const MTLTextureType kinds[] = {MTLTextureType1D, MTLTextureType1DArray, MTLTextureType2D,
                                         MTLTextureType2DArray, MTLTextureType2DMultisample,
                                         MTLTextureType2DMultisampleArray, MTLTextureType3D};
  if (a->kind >= sizeof(kinds) / sizeof(kinds[0])) return D3DMTL_E_INVALIDARG;
  td.textureType = kinds[a->kind];
  td.pixelFormat = (MTLPixelFormat)a->pixel_format;
  td.width = a->width;
  td.height = a->height;
  if (a->kind == D3DMTL_TEX_3D) td.depth = a->depth_or_array;
  else td.arrayLength = a->depth_or_array;
  td.mipmapLevelCount = a->mip_levels;
  td.sampleCount = metal_sample_count(d->mtl, a->sample_count);
  MTLTextureUsage usage = 0;
  if (a->usage & D3DMTL_TEX_USAGE_SHADER_READ) usage |= MTLTextureUsageShaderRead;
  if (a->usage & D3DMTL_TEX_USAGE_SHADER_WRITE) usage |= MTLTextureUsageShaderWrite;
  if (a->usage & D3DMTL_TEX_USAGE_RENDER_TARGET) usage |= MTLTextureUsageRenderTarget;
  if (a->usage & D3DMTL_TEX_USAGE_PIXEL_FORMAT_VIEW) usage |= MTLTextureUsagePixelFormatView;
  // D3D12MTL_ATOMIC64_EMU=1: a single-level 2D RG32Uint UAV (UE's 64-bit Nanite visibility buffer)
  // lives in a buffer, so rewritten shaders (dxil_patch.cpp) can reach its words as a raw/ROV buffer.
  // Compact layout (D3D12MTL_A64_COMPACT=1, default): 256-byte header (row pitch in word 0), texture at
  // offset 256 with cache-staggered bytesPerRow (58-87% less VRAM, no L1 set aliasing).
  if (emulate_atomic64(d) && a->storage != D3DMTL_STORAGE_SHARED && a->pixel_format == MTLPixelFormatRG32Uint &&
      (usage & MTLTextureUsageShaderWrite) &&
      a->kind == D3DMTL_TEX_2D && a->mip_levels <= 1 && a->depth_or_array <= 1 && a->sample_count <= 1) {
    const bool compact = a64_compact();
    NSUInteger align = std::max<NSUInteger>(kA64HeaderBytes, [d->mtl minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatRG32Uint]);
    NSUInteger pitch = 0, offset = 0;
    if (compact) {
      pitch = a64_compact_pitch(a->width);
      if (pitch % align) pitch = ((pitch + align - 1) / align) * align;
      offset = align; // 256 on Apple Silicon (alignment is 16)
    } else if ((uint64_t)a->width * 8 <= a64_pitch()) {
      pitch = a64_pitch();
      offset = 0;
    }
    const uint64_t size = pitch ? (uint64_t)offset + (uint64_t)pitch * a->height : 0;
    if (pitch && size <= UINT32_MAX) {
      if (a->heap_size == UINT64_MAX) { // size query: it gets memory of its own anyway (not placed)
        a->heap_size = size;
        a->heap_align = 65536;
        return D3DMTL_OK;
      }
      a->placed = 0;
      id<MTLBuffer> buf = [d->mtl newBufferWithLength:size options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked];
      if (!buf) return D3DMTL_E_OUTOFMEMORY;
      td.usage = usage | MTLTextureUsageRenderTarget;
      td.storageMode = MTLStorageModePrivate;
      td.hazardTrackingMode = MTLHazardTrackingModeUntracked;
      id<MTLTexture> t = [buf newTextureWithDescriptor:td offset:offset bytesPerRow:pitch];
      if (!t) return D3DMTL_E_OUTOFMEMORY;
      d->add(buf);
      d->add(t);
      d->register_a64_texture(buf.gpuAddress, t);
      if (compact) {
        std::lock_guard<std::mutex> g(d->zero_lock);
        d->a64_init_pending.push_back({buf, (uint32_t)pitch, size});
      }
      a->resource_id = t.gpuResourceID._impl;
      a->texture = retain(t);
      a->buffer_va = buf.gpuAddress;
      a->buffer_size = size;
      static std::atomic<int> logged{0};
      if (logged++ < 10)
        BLOG("64-bit atomic emulation: %ux%u RG32Uint UAV texture in a buffer (%s, offset %lu, pitch %lu)", a->width, a->height,
             compact ? "compact" : "fixed", (unsigned long)offset, (unsigned long)pitch);
      return D3DMTL_OK;
    }
  }
  const bool size_only = a->heap_size == UINT64_MAX; // D3DMTL_CALL_TEXTURE_SIZE
  const bool in_heap = a->heap && !size_only;
  bool added_rt = false; // render-target usage only for the zero-initialising clear
  // UAV-only textures are zero-initialised too (see zero_new_textures), which needs a render
  // pass: common colour formats get render-target usage for that.
  if ((usage & MTLTextureUsageShaderWrite) && !(usage & MTLTextureUsageRenderTarget) && a->storage != D3DMTL_STORAGE_SHARED &&
      !a->heap && !size_only) { // placed textures are not zeroed (D3D12 leaves them undefined; aliases share the memory)
    const auto f = (MTLPixelFormat)a->pixel_format;
    if (f != MTLPixelFormatInvalid && f < 130 && !has_depth(f) && !has_stencil(f)) {
      usage |= MTLTextureUsageRenderTarget;
      added_rt = true;
    }
  }
  td.usage = usage;
  td.storageMode = a->storage == D3DMTL_STORAGE_SHARED ? MTLStorageModeShared : MTLStorageModePrivate;
  td.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  if (a->usage & D3DMTL_TEX_USAGE_SPARSE) { // a reserved texture: placement sparse, tiles mapped by UpdateTileMappings
    if (@available(macOS 26.4, *)) {
      td.placementSparsePageSize = MTLSparsePageSize64;
      td.storageMode = MTLStorageModePrivate;
      id<MTLTexture> t = [d->mtl newTextureWithDescriptor:td];
      if (!t) return D3DMTL_E_OUTOFMEMORY;
      d->add(t);
      MTLSize ts = [d->mtl sparseTileSizeWithTextureType:td.textureType pixelFormat:td.pixelFormat sampleCount:td.sampleCount
                                          sparsePageSize:MTLSparsePageSize64];
      a->sparse_tile_w = (uint32_t)ts.width; a->sparse_tile_h = (uint32_t)ts.height; a->sparse_tile_d = (uint32_t)ts.depth;
      a->first_mip_in_tail = (uint32_t)t.firstMipmapInTail;
      a->tail_size_bytes = (uint32_t)t.tailSizeInBytes;
      if (t.tailSizeInBytes > 0) probe_sparse_tail_once(d);
      a->placed = 0;
      a->resource_id = t.gpuResourceID._impl;
      a->texture = retain(t);
      return D3DMTL_OK;
    }
    return D3DMTL_E_FAIL;
  }
  // Shader-writable textures without lossless compression: a UAV-written texture read back
  // through a descriptor returned stale contents while a blit of it saw the written data.
  if (usage & MTLTextureUsageShaderWrite) {
    td.allowGPUOptimizedContents = NO;
  } else {
    // MUL-07: opt-in hardware Lossy RT compression (-dxm-lossy-rt / D3D12MTL_LOSSY_RT=1),
    // STRICTLY gated on Apple8+ (M2/M3/M4+) — NEVER enabled on Apple7 (M1).
    static const bool want_lossy_rt = getenv("D3D12MTL_LOSSY_RT") && atoi(getenv("D3D12MTL_LOSSY_RT")) != 0;
    const auto pf = (MTLPixelFormat)a->pixel_format;
    const bool lossy_fmt = pf == MTLPixelFormatRGBA8Unorm || pf == MTLPixelFormatRGBA8Unorm_sRGB ||
                           pf == MTLPixelFormatBGRA8Unorm || pf == MTLPixelFormatBGRA8Unorm_sRGB ||
                           pf == MTLPixelFormatRGB10A2Unorm || pf == MTLPixelFormatRG11B10Float ||
                           pf == MTLPixelFormatRGBA16Float;
    if (want_lossy_rt && d->apple_family >= 8 && !in_heap && !added_rt &&
        (usage & MTLTextureUsageRenderTarget) && td.storageMode == MTLStorageModePrivate &&
        a->sample_count <= 1 && lossy_fmt) {
      td.compressionType = MTLTextureCompressionTypeLossy;
      td.allowGPUOptimizedContents = YES;
    }
  }
  if (size_only) {
    MTLSizeAndAlign sa = [d->mtl heapTextureSizeAndAlignWithDescriptor:td];
    a->heap_size = sa.size;
    a->heap_align = sa.align;
    return D3DMTL_OK;
  }
  id<MTLTexture> t = nil;
  a->placed = 0;
  if (in_heap) {
    id<MTLHeap> heap = borrow<id<MTLHeap>>(a->heap);
    if (heap.storageMode == td.storageMode) t = [heap newTextureWithDescriptor:td offset:a->heap_offset + heap_pad(heap)];
    if (t) {
      a->placed = 1;
      a->resource_id = t.gpuResourceID._impl;
      a->texture = retain(t);
      return D3DMTL_OK; // the heap is resident; no zeroing
    }
    placed_fallback("texture", [d->mtl heapTextureSizeAndAlignWithDescriptor:td].size, a->heap_offset, heap.size);
  }
  if (exceeds_working_set_cap(d, (uint64_t)[d->mtl heapTextureSizeAndAlignWithDescriptor:td].size))
    return D3DMTL_E_OUTOFMEMORY;
  t = [d->mtl newTextureWithDescriptor:td];
  if (!t && added_rt) { // a format Metal will not render to: no zeroing clear then
    usage &= ~MTLTextureUsageRenderTarget;
    td.usage = usage;
    t = [d->mtl newTextureWithDescriptor:td];
  }
  if (!t) return D3DMTL_E_OUTOFMEMORY;
  d->add(t);
  if ((usage & MTLTextureUsageRenderTarget) && td.storageMode == MTLStorageModePrivate) {
    std::lock_guard<std::mutex> g(d->zero_lock);
    d->zero_pending.push_back(t);
  }
  a->resource_id = t.gpuResourceID._impl;
  a->texture = retain(t);
  return D3DMTL_OK;
}

static uint32_t texture_subresource_io(d3dmtl_texture_subresource_io *a, bool write) {
  if (!a || !a->device || !a->texture || !a->data_ptr) return D3DMTL_E_INVALIDARG;
  if (!a->w || !a->h || !a->d) return D3DMTL_OK;
  Device *d = dev(a->device);
  id<MTLTexture> tex = borrow<id<MTLTexture>>(a->texture);
  if (!tex) return D3DMTL_E_INVALIDARG;
  if (a->level >= tex.mipmapLevelCount) return D3DMTL_E_INVALIDARG;
  const bool is_3d = (tex.textureType == MTLTextureType3D);
  NSUInteger max_slices = is_3d ? 1 : tex.arrayLength;
  if (tex.textureType == MTLTextureTypeCube || tex.textureType == MTLTextureTypeCubeArray) max_slices *= 6;
  if (a->slice >= max_slices) return D3DMTL_E_INVALIDARG;

  const NSUInteger mip_w = std::max<NSUInteger>(1, tex.width >> a->level);
  const NSUInteger mip_h = std::max<NSUInteger>(1, tex.height >> a->level);
  const NSUInteger mip_d = is_3d ? std::max<NSUInteger>(1, tex.depth >> a->level) : 1;
  if (a->x >= mip_w || a->y >= mip_h || a->z >= mip_d) return D3DMTL_E_INVALIDARG;
  const NSUInteger w = std::min<NSUInteger>(a->w, mip_w - a->x);
  const NSUInteger h = std::min<NSUInteger>(a->h, mip_h - a->y);
  const NSUInteger depth = std::min<NSUInteger>(a->d, mip_d - a->z);
  if (!w || !h || !depth) return D3DMTL_OK;

  const uint32_t blk = a->block_size ? a->block_size : 1u;
  const uint32_t bsz = a->block_bytes ? a->block_bytes : 4u;
  const NSUInteger bw = (w + blk - 1) / blk;
  const NSUInteger bh = (h + blk - 1) / blk;
  const NSUInteger min_bpr = bw * bsz;
  const NSUInteger caller_bpr = a->row_pitch >= min_bpr ? a->row_pitch : min_bpr;
  const NSUInteger caller_bpi = a->depth_pitch >= caller_bpr * bh ? a->depth_pitch : caller_bpr * bh;
  uint8_t *user_ptr = reinterpret_cast<uint8_t *>((uintptr_t)a->data_ptr);

  if (tex.storageMode == MTLStorageModeShared) {
    const MTLRegion region = MTLRegionMake3D(a->x, a->y, a->z, w, h, depth);
    const bool direct_ok = (caller_bpr % bsz == 0) && (!is_3d || (caller_bpi % bsz == 0));
    if (direct_ok) {
      const NSUInteger bpi = is_3d ? caller_bpi : 0;
      if (write)
        [tex replaceRegion:region mipmapLevel:a->level slice:a->slice withBytes:user_ptr bytesPerRow:caller_bpr bytesPerImage:bpi];
      else
        [tex getBytes:user_ptr bytesPerRow:caller_bpr bytesPerImage:bpi fromRegion:region mipmapLevel:a->level slice:a->slice];
      return D3DMTL_OK;
    }
    const NSUInteger pack_bpr = min_bpr;
    const NSUInteger pack_bpi = pack_bpr * bh;
    std::vector<uint8_t> tmp(pack_bpi * depth);
    if (write) {
      for (NSUInteger z = 0; z < depth; z++)
        for (NSUInteger r = 0; r < bh; r++)
          memcpy(tmp.data() + z * pack_bpi + r * pack_bpr, user_ptr + z * caller_bpi + r * caller_bpr, min_bpr);
      [tex replaceRegion:region mipmapLevel:a->level slice:a->slice withBytes:tmp.data()
             bytesPerRow:pack_bpr bytesPerImage:(is_3d ? pack_bpi : 0)];
    } else {
      [tex getBytes:tmp.data() bytesPerRow:pack_bpr bytesPerImage:(is_3d ? pack_bpi : 0)
         fromRegion:region mipmapLevel:a->level slice:a->slice];
      for (NSUInteger z = 0; z < depth; z++)
        for (NSUInteger r = 0; r < bh; r++)
          memcpy(user_ptr + z * caller_bpi + r * caller_bpr, tmp.data() + z * pack_bpi + r * pack_bpr, min_bpr);
    }
    return D3DMTL_OK;
  }

  // Private texture fallback: drain pending zero-clear if this texture is queued, then stage via shared MTLBuffer.
  {
    bool pending = false;
    {
      std::lock_guard<std::mutex> zg(d->zero_lock);
      for (id<MTLTexture> zt : d->zero_pending) {
        if (zt == tex) { pending = true; break; }
      }
    }
    if (pending) flush_zero_pending(d);
  }
  const NSUInteger align = std::max<NSUInteger>(bsz, 256);
  const NSUInteger stage_bpr = (min_bpr + align - 1) & ~(align - 1);
  const NSUInteger stage_bpi = stage_bpr * bh;
  const NSUInteger stage_bytes = std::max<NSUInteger>(stage_bpi * depth, 256);
  id<MTLBuffer> tmp = [d->mtl newBufferWithLength:stage_bytes options:MTLResourceStorageModeShared];
  if (!tmp) return D3DMTL_E_OUTOFMEMORY;
  uint8_t *tmp_ptr = static_cast<uint8_t *>(tmp.contents);
  if (write) {
    for (NSUInteger z = 0; z < depth; z++)
      for (NSUInteger r = 0; r < bh; r++)
        memcpy(tmp_ptr + z * stage_bpi + r * stage_bpr, user_ptr + z * caller_bpi + r * caller_bpr, min_bpr);
  }
  {
    std::lock_guard<std::mutex> g(d->cpu_io_lock);
    if (!d->cpu_io_queue) d->cpu_io_queue = [d->mtl newCommandQueue];
    if (!d->cpu_io_queue) return D3DMTL_E_FAIL;
    id<MTLCommandBuffer> cb = [d->cpu_io_queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    if (write) {
      [blit copyFromBuffer:tmp
              sourceOffset:0
         sourceBytesPerRow:stage_bpr
       sourceBytesPerImage:stage_bpi
                sourceSize:MTLSizeMake(w, h, depth)
                 toTexture:tex
          destinationSlice:a->slice
          destinationLevel:a->level
         destinationOrigin:MTLOriginMake(a->x, a->y, a->z)];
    } else {
      [blit copyFromTexture:tex
                sourceSlice:a->slice
                sourceLevel:a->level
               sourceOrigin:MTLOriginMake(a->x, a->y, a->z)
                 sourceSize:MTLSizeMake(w, h, depth)
                   toBuffer:tmp
          destinationOffset:0
     destinationBytesPerRow:stage_bpr
   destinationBytesPerImage:stage_bpi];
    }
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status == MTLCommandBufferStatusError) {
      BERR("texture_%s_subresource blit failed: %s", write ? "write" : "read",
           cb.error ? cb.error.localizedDescription.UTF8String : "unknown");
      return D3DMTL_E_FAIL;
    }
  }
  if (!write) {
    for (NSUInteger z = 0; z < depth; z++)
      for (NSUInteger r = 0; r < bh; r++)
        memcpy(user_ptr + z * caller_bpi + r * caller_bpr, tmp_ptr + z * stage_bpi + r * stage_bpr, min_bpr);
  }
  return D3DMTL_OK;
}

uint32_t texture_write_subresource(d3dmtl_texture_subresource_io *a) { return texture_subresource_io(a, true); }
uint32_t texture_read_subresource(d3dmtl_texture_subresource_io *a) { return texture_subresource_io(a, false); }

// Frees the graves whose queues have finished the work submitted before the destroy.
// Snapshots grow monotonically per queue, so the oldest graves finish first.
void reap_graves(Device *d) {
  {
  std::lock_guard<std::mutex> g(d->grave_lock);
  while (!d->graves.empty()) {
    const Device::Grave &gr = d->graves.front();
    bool done = true;
    for (auto &w : gr.wait) {
      if (std::find(d->queues.begin(), d->queues.end(), w.first) == d->queues.end()) continue; // queue gone
      uint64_t target = std::min<uint64_t>(w.second, w.first->submits);
      if (w.first->timeline.signaledValue < target) { done = false; break; }
    }
    if (!done) break;
    d->remove(borrow<id<MTLAllocation>>(gr.h));
    release(gr.h);
    d->graves.pop_front();
  }
  }
  view_pool_reap(d);
}

void device_bury(Device *d, id<MTLAllocation> obj) {
  if (!d || !obj) return;
  std::lock_guard<std::mutex> g(d->grave_lock);
  Device::Grave gr{retain(obj), {}};
  for (Queue *q : d->queues) gr.wait.push_back({q, q->submits + 1});
  d->graves.push_back(std::move(gr));
}

uint32_t update_tile_mappings(d3dmtl_tile_mapping_update *a) {
  Queue *q = que(a->queue);
  std::lock_guard<QueueMutex> g(q->lock);
  if (@available(macOS 26.4, *)) {
    flush_queue_waits_now(q);
    q->device->commit_residency();
    id<MTLHeap> heap = a->heap ? borrow<id<MTLHeap>>(a->heap) : nil;
    const auto *ops = reinterpret_cast<const d3dmtl_tile_op *>((uintptr_t)a->ops);
    auto mode = [](uint32_t map) { return map ? MTLSparseTextureMappingModeMap : MTLSparseTextureMappingModeUnmap; };
    if (a->is_buffer) {
      id<MTLBuffer> buf = borrow<id<MTLBuffer>>(a->resource);
      std::vector<MTL4UpdateSparseBufferMappingOperation> m(a->count);
      for (uint32_t i = 0; i < a->count; i++)
        m[i] = {mode(ops[i].map), NSMakeRange(ops[i].buf_offset, ops[i].buf_count), (NSUInteger)ops[i].heap_offset};
      if (!m.empty()) [q->mtl updateBufferMappings:buf heap:heap operations:m.data() count:m.size()];
    } else {
      id<MTLTexture> tex = borrow<id<MTLTexture>>(a->resource);
      std::vector<MTL4UpdateSparseTextureMappingOperation> m(a->count);
      for (uint32_t i = 0; i < a->count; i++) {
        const bool tail = ops[i].level == tex.firstMipmapInTail;
        m[i] = {mode(ops[i].map), MTLRegionMake3D(ops[i].x, tail ? 0 : ops[i].y, ops[i].z, ops[i].w, tail ? 1 : ops[i].h, ops[i].d),
                (NSUInteger)ops[i].level, (NSUInteger)ops[i].slice, (NSUInteger)ops[i].heap_offset};
      }
      if (!m.empty()) [q->mtl updateTextureMappings:tex heap:heap operations:m.data() count:m.size()];
    }
    q->sparse_dirty.store(true, std::memory_order_release);
    return D3DMTL_OK;
  }
  return D3DMTL_E_FAIL;
}

uint32_t copy_tile_mappings(d3dmtl_tile_mapping_copy *a) {
  Queue *q = que(a->queue);
  std::lock_guard<QueueMutex> g(q->lock);
  if (@available(macOS 26.4, *)) {
    flush_queue_waits_now(q);
    q->device->commit_residency();
    const auto *ops = reinterpret_cast<const d3dmtl_tile_copy_op *>((uintptr_t)a->ops);
    if (a->is_buffer) {
      id<MTLBuffer> src = borrow<id<MTLBuffer>>(a->src), dst = borrow<id<MTLBuffer>>(a->dst);
      std::vector<MTL4CopySparseBufferMappingOperation> m(a->count);
      for (uint32_t i = 0; i < a->count; i++) m[i] = {NSMakeRange(ops[i].src_offset, ops[i].count), (NSUInteger)ops[i].dst_offset};
      if (!m.empty()) [q->mtl copyBufferMappingsFromBuffer:src toBuffer:dst operations:m.data() count:m.size()];
    } else {
      id<MTLTexture> src = borrow<id<MTLTexture>>(a->src), dst = borrow<id<MTLTexture>>(a->dst);
      std::vector<MTL4CopySparseTextureMappingOperation> m(a->count);
      for (uint32_t i = 0; i < a->count; i++) {
        const bool stail = ops[i].src_level == src.firstMipmapInTail, dtail = ops[i].dst_level == dst.firstMipmapInTail;
        m[i] = {MTLRegionMake3D(ops[i].src_x, stail ? 0 : ops[i].src_y, ops[i].src_z, ops[i].w, stail ? 1 : ops[i].h, ops[i].d),
                (NSUInteger)ops[i].src_level, (NSUInteger)ops[i].src_slice,
                MTLOriginMake(ops[i].dst_x, dtail ? 0 : ops[i].dst_y, ops[i].dst_z), (NSUInteger)ops[i].dst_level,
                (NSUInteger)ops[i].dst_slice};
      }
      if (!m.empty()) [q->mtl copyTextureMappingsFromTexture:src toTexture:dst operations:m.data() count:m.size()];
    }
    q->sparse_dirty.store(true, std::memory_order_release);
    return D3DMTL_OK;
  }
  return D3DMTL_E_FAIL;
}

uint32_t resource_destroy(d3dmtl_resource_destroy *a) {
  if (!a->resource) return D3DMTL_OK;
  Device *d = dev(a->device);
  id<MTLBuffer> a64_buf = nil;
  {
    id obj = borrow<id>(a->resource);
    if ([obj conformsToProtocol:@protocol(MTLTexture)]) {
      id<MTLTexture> t = (id<MTLTexture>)obj;
      if (t.buffer && t.textureType == MTLTextureType2D && t.pixelFormat == MTLPixelFormatRG32Uint &&
          d->unregister_a64_texture(t.buffer.gpuAddress, t)) {
        // texture_create() added both t.buffer and t to d->residency; bury t.buffer too so
        // reap_graves() removes it from MTLResidencySet and releases the 15-67 MB backing buffer.
        a64_buf = t.buffer;
      }
    } else if ([obj conformsToProtocol:@protocol(MTLBuffer)]) {
      id<MTLBuffer> b = (id<MTLBuffer>)obj;
      d->unregister_buffer(b);
      if (d->mtl.supportsRaytracing) {
        // acceleration structures built at addresses inside this buffer
        const uint64_t lo = b.gpuAddress, hi = lo + b.length;
        std::vector<id<MTLAccelerationStructure>> dead;
        {
          std::lock_guard<std::mutex> g(d->as_lock);
          for (auto it = d->as_by_va.begin(); it != d->as_by_va.end();) {
            if (it->first >= lo && it->first < hi) { dead.push_back(it->second); it = d->as_by_va.erase(it); }
            else ++it;
          }
        }
        for (auto as : dead) as_bury(d, as);
      }
    } else if ([obj conformsToProtocol:@protocol(MTLHeap)]) {
      std::lock_guard<std::mutex> g(heap_pad_lock);
      heap_pads.erase((__bridge void *)obj);
    }
  }
  {
    std::lock_guard<std::mutex> g(d->grave_lock);
    Device::Grave gr{a->resource, {}};
    // +1: a submit may be encoding on another thread right now
    for (Queue *q : d->queues) gr.wait.push_back({q, q->submits + 1});
    if (a64_buf) {
      Device::Grave buf_gr{retain(a64_buf), gr.wait};
      d->graves.push_back(std::move(gr));
      d->graves.push_back(std::move(buf_gr));
    } else {
      d->graves.push_back(std::move(gr));
    }
  }
  reap_graves(d);
  return D3DMTL_OK;
}

uint32_t buffer_view_create(d3dmtl_buffer_view_create *a) {
  Device *d = dev(a->device);
  id<MTLBuffer> buf = borrow<id<MTLBuffer>>(a->buffer);
  NSUInteger align = [d->mtl minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)a->pixel_format];
  uint64_t base = a->offset & ~(uint64_t)(align - 1);
  uint32_t elem_off = (uint32_t)((a->offset - base) / a->element_size);
  NSUInteger width = (NSUInteger)a->elements + elem_off;
  if (typed_offset_fix()) {
    // The shaders decode (width & 15) as element offset and (width & 16) as RGB32 emulation
    // (dxil_patch.cpp): width = 32 k + tag, k as small as covers the view within the buffer.
    const bool rgb32 = (a->flags & D3DMTL_BUF_VIEW_RGB32) != 0;
    const uint32_t tag = elem_off | (rgb32 ? 16u : 0u);
    const NSUInteger max_w = (buf.length - base) / a->element_size;
    const NSUInteger need = (NSUInteger)a->elements + elem_off;
    NSUInteger k = need > tag ? (need - tag + 31) / 32 : 0;
    if (32 * k + tag > max_w) k = max_w >= tag ? (max_w - tag) / 32 : 0;
    if (32 * k + tag <= max_w && (k || rgb32)) {
      width = 32 * k + tag;
    } else if ((width & 31) != tag) {
      static std::atomic<int> n{0};
      if (n++ < 10)
        BERR("typed buffer view: %u elements at offset %u (rgb32=%d) do not fit a 32 k + %u width in a %lu-byte buffer",
             a->elements, elem_off, (int)rgb32, tag, (unsigned long)buf.length);
    }
  }
  MTLTextureDescriptor *td = [MTLTextureDescriptor
      textureBufferDescriptorWithPixelFormat:(MTLPixelFormat)a->pixel_format
                                       width:width
                             resourceOptions:buf.resourceOptions
                                       usage:MTLTextureUsageShaderRead | (a->writable ? MTLTextureUsageShaderWrite : 0)];
  NSUInteger row = (width * a->element_size + align - 1) & ~(NSUInteger)(align - 1);
  if (view_pool_enabled()) {
    if (@available(macOS 26.0, *)) {
      id<MTLTextureViewPool> pool = nil;
      uint32_t slab_idx = 0, slot = 0;
      d3dmtl_handle vh = 0;
      if (view_pool_alloc_slot(d, &pool, &slab_idx, &slot, &vh)) {
        MTLResourceID rid = [pool setTextureViewFromBuffer:buf descriptor:td offset:base bytesPerRow:row atIndex:slot];
        if (rid._impl != 0) {
          static std::atomic<int> logged{0};
          if (logged++ < 50)
            BLOG("typed buffer view (pool): format %u, offset %llu, alignment %lu -> view at %llu + %u elements",
                 a->pixel_format, (unsigned long long)a->offset, (unsigned long)align, (unsigned long long)base, elem_off);
          a->resource_id = rid._impl;
          a->element_offset = elem_off;
          a->view = vh;
          g_views_made.fetch_add(1, std::memory_order_relaxed);
          g_views_pooled.fetch_add(1, std::memory_order_relaxed);
          return D3DMTL_OK;
        }
        view_pool_return_immediate(d, slab_idx, slot);
      }
    }
  }
  id<MTLTexture> t = [buf newTextureWithDescriptor:td offset:base bytesPerRow:row];
  if (!t) {
    BERR("typed buffer view (format %u, %u elements at %llu) failed", a->pixel_format, a->elements,
         (unsigned long long)a->offset);
    return D3DMTL_E_INVALIDARG;
  }
  static std::atomic<int> logged{0};
  if (logged++ < 50) // UE creates these every frame
    BLOG("typed buffer view: format %u, offset %llu, alignment %lu -> view at %llu + %u elements", a->pixel_format,
         (unsigned long long)a->offset, (unsigned long)align, (unsigned long long)base, elem_off);
  a->resource_id = t.gpuResourceID._impl;
  a->element_offset = elem_off;
  a->view = retain(t);
  g_views_made.fetch_add(1, std::memory_order_relaxed);
  g_views_object.fetch_add(1, std::memory_order_relaxed);
  return D3DMTL_OK;
}

uint32_t texture_view_create(d3dmtl_texture_view_create *a) {
  Device *d = dev(a->device);
  id<MTLTexture> t = borrow<id<MTLTexture>>(a->texture);
  if (!t || a->pixel_format == 0) return D3DMTL_E_INVALIDARG;
  const NSUInteger total_mips = t.mipmapLevelCount;
  NSUInteger total_slices = (t.textureType == MTLTextureType3D) ? 1 : t.arrayLength;
  if (t.textureType == MTLTextureTypeCube || t.textureType == MTLTextureTypeCubeArray) total_slices *= 6;
  if (a->level_count == 0 || (uint64_t)a->level_start + a->level_count > total_mips) return D3DMTL_E_INVALIDARG;
  if (a->slice_count == 0 || (uint64_t)a->slice_start + a->slice_count > total_slices) return D3DMTL_E_INVALIDARG;
  const bool need_object = (a->view & D3DMTL_TEX_VIEW_NEED_OBJECT) != 0;
  if (!need_object && view_pool_enabled()) {
    if (@available(macOS 26.0, *)) {
      id<MTLTextureViewPool> pool = nil;
      uint32_t slab_idx = 0, slot = 0;
      d3dmtl_handle vh = 0;
      if (view_pool_alloc_slot(d, &pool, &slab_idx, &slot, &vh)) {
        MTLTextureViewDescriptor *vd = [MTLTextureViewDescriptor new];
        vd.pixelFormat = (MTLPixelFormat)a->pixel_format;
        vd.textureType = (MTLTextureType)a->texture_type;
        vd.levelRange = NSMakeRange(a->level_start, a->level_count);
        vd.sliceRange = NSMakeRange(a->slice_start, a->slice_count);
        if (a->pixel_format == MTLPixelFormatX32_Stencil8)
          vd.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleZero, MTLTextureSwizzleRed,
                                                     MTLTextureSwizzleZero, MTLTextureSwizzleOne);
        else
          vd.swizzle = MTLTextureSwizzleChannelsDefault;
        MTLResourceID rid = [pool setTextureView:t descriptor:vd atIndex:slot];
        if (rid._impl != 0) {
          a->resource_id = rid._impl;
          a->view = vh;
          g_views_made.fetch_add(1, std::memory_order_relaxed);
          g_views_pooled.fetch_add(1, std::memory_order_relaxed);
          return D3DMTL_OK;
        }
        view_pool_return_immediate(d, slab_idx, slot);
      }
    }
  }
  id<MTLTexture> v;
  if (a->pixel_format == MTLPixelFormatX32_Stencil8) // D3D12 stencil SRVs return the value in G
    v = [t newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8 textureType:(MTLTextureType)a->texture_type
                                  levels:NSMakeRange(a->level_start, a->level_count)
                                  slices:NSMakeRange(a->slice_start, a->slice_count)
                                 swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleZero, MTLTextureSwizzleRed,
                                                                       MTLTextureSwizzleZero, MTLTextureSwizzleOne)];
  else
    v = [t newTextureViewWithPixelFormat:(MTLPixelFormat)a->pixel_format
                             textureType:(MTLTextureType)a->texture_type
                                  levels:NSMakeRange(a->level_start, a->level_count)
                                  slices:NSMakeRange(a->slice_start, a->slice_count)];
  if (!v) {
    BERR("texture view (format %u, type %u, levels %u+%u, slices %u+%u) failed", a->pixel_format, a->texture_type,
         a->level_start, a->level_count, a->slice_start, a->slice_count);
    return D3DMTL_E_INVALIDARG;
  }
  a->resource_id = v.gpuResourceID._impl;
  a->view = retain(v);
  g_views_made.fetch_add(1, std::memory_order_relaxed);
  g_views_object.fetch_add(1, std::memory_order_relaxed);
  return D3DMTL_OK;
}

// D3D12_SAMPLER_DESC -> MTLSamplerState usable from argument buffers, cached by description.
uint32_t sampler_create(d3dmtl_sampler_create *a) {
  Device *d = dev(a->device);
  static std::mutex &lock = *new std::mutex;
  static std::vector<std::pair<std::vector<uint8_t>, id<MTLSamplerState>>> cache;
  std::vector<uint8_t> key((const uint8_t *)&a->filter, (const uint8_t *)&a->resource_id);
  std::lock_guard<std::mutex> g(lock);
  for (auto &e : cache)
    if (e.first == key) { a->resource_id = e.second.gpuResourceID._impl; return D3DMTL_OK; }

  // V5: driver-level 16x Anisotropic Filtering override (D3D12MTL_FORCE_AF) & LOD bias (D3D12MTL_LOD_BIAS).
  static const uint32_t force_af = [] {
    const char *e = getenv("D3D12MTL_FORCE_AF");
    if (!e) e = getenv("TESSERA_FORCE_AF");
    return e ? (uint32_t)std::clamp(atoi(e), 0, 16) : 0u;
  }();
  static const float lod_bias = [] {
    const char *e = getenv("D3D12MTL_LOD_BIAS");
    if (!e) e = getenv("TESSERA_LOD_BIAS");
    return e ? std::clamp((float)atof(e), -4.0f, 4.0f) : 0.0f;
  }();

  MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
  uint32_t f = a->filter;
  sd.mipFilter = (f & 0x1) ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest;
  sd.magFilter = (f & 0x4) ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
  sd.minFilter = (f & 0x10) ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
  uint32_t reduction = (f >> 7) & 3; // 1 = comparison (2/3 = min/max: not on Metal)
  if (f & 0x40) { // anisotropic
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.mipFilter = MTLSamplerMipFilterLinear;
    sd.maxAnisotropy = std::clamp<uint32_t>(std::max(a->max_anisotropy, force_af), 1, 16);
  } else if (force_af > 1 && reduction != 1 && (f & 0x15u) != 0u) {
    // Only upgrade linear-filtered non-comparison samplers (preserves point/LUT/shadow samplers).
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.mipFilter = MTLSamplerMipFilterLinear;
    sd.maxAnisotropy = force_af;
  }
  if (reduction == 1 && a->comparison >= 1 && a->comparison <= 8)
    sd.compareFunction = (MTLCompareFunction)(a->comparison - 1);
  auto mode = [](uint32_t m) {
    switch (m) {
    case 2: return MTLSamplerAddressModeMirrorRepeat;
    case 3: return MTLSamplerAddressModeClampToEdge;
    case 4: return MTLSamplerAddressModeClampToBorderColor;
    case 5: return MTLSamplerAddressModeMirrorClampToEdge;
    default: return MTLSamplerAddressModeRepeat;
    }
  };
  sd.sAddressMode = mode(a->address_u);
  sd.tAddressMode = mode(a->address_v);
  sd.rAddressMode = mode(a->address_w);
  // Metal has three border colours; take the nearest.
  const float *b = a->border_color;
  sd.borderColor = b[3] < 0.5f ? MTLSamplerBorderColorTransparentBlack
                 : (b[0] + b[1] + b[2]) > 1.5f ? MTLSamplerBorderColorOpaqueWhite : MTLSamplerBorderColorOpaqueBlack;
  if (getenv("D3D12MTL_TEST_BORDER_BLACK")) sd.borderColor = MTLSamplerBorderColorOpaqueBlack; // experiment
  sd.lodMinClamp = std::clamp(a->min_lod + lod_bias, 0.0f, std::max(0.0f, a->max_lod));
  sd.lodMaxClamp = a->max_lod;
  sd.supportArgumentBuffers = YES;
  id<MTLSamplerState> s = [d->mtl newSamplerStateWithDescriptor:sd];
  if (!s) return D3DMTL_E_FAIL;
  cache.emplace_back(key, s);
  a->resource_id = s.gpuResourceID._impl;
  return D3DMTL_OK;
}

} // namespace d3d12mtl::backend
