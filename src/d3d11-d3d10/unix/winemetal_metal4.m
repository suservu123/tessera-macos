#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>
#include <stdatomic.h>
#include <os/lock.h>
#include <dispatch/dispatch.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <math.h>
#include <sys/stat.h>
#include <sys/sysctl.h>

#define WINEMETAL_API
#include "../winemetal_thunks.h"
#include "../airconv_thunks.h"
#include "winemetal_metal4.h"
#include "m4_func_meta.h"
#include "m4_idle_residency.h"
#include "m4_queue_guard.h"
#include "m4_residency_batch.h"
#include "m4_timestamp.h"
#include "m4_diag.h"
#include "m4_rgb32_unpack.h"
#include "m4_physx_fog.h"
#include "m4_taa_intercept.h"
#include "tessera_post.h"
#include "../../common/metal4_safety.h"

#define D3D11_M4_BUMP_INIT (256u << 10)
#define D3D11_M4_BUMP_MAX (4u << 20)
#define D3D11_M4_WARM_SLOTS 8
#define D3D11_M4_ALL_BARRIER_STAGES MTLStageAll
#define D3D11_M4_HAZARD_CAP 4096
#define D3D11_M4_PENDING_CAP 256
#define D3D11_M4_SEEN_CAP 512
#define D3D11_M4_INLINE_OPS 16

extern MTLPixelFormat to_metal_pixel_format(enum WMTPixelFormat format);

static _Atomic uint64_t g_stat_barriers, g_stat_all_barriers, g_stat_psos;
static _Atomic uint64_t g_stat_live_roots, g_stat_evicted_roots, g_stat_pending_evicts, g_stat_transient_sets;
static _Atomic uint64_t g_stat_live_cbs, g_stat_live_encoders;
static _Atomic uint64_t g_stat_cb_res_commits, g_stat_cb_res_allocs, g_stat_client_res_skips, g_stat_global_res_commits;
static _Atomic uint64_t g_prof_cbs, g_prof_slots_new, g_prof_bump_bytes, g_prof_commit_ns;

void
d3d11_m4_get_stats(uint64_t *queue_barriers, uint64_t *stage_all_barriers, uint64_t *m4_psos_compiled) {
  if (queue_barriers)
    *queue_barriers = g_stat_barriers;
  if (stage_all_barriers)
    *stage_all_barriers = g_stat_all_barriers;
  if (m4_psos_compiled)
    *m4_psos_compiled = g_stat_psos;
}

void
d3d11_m4_get_residency_stats(uint64_t *live_roots, uint64_t *evicted_roots, uint64_t *pending_evicts,
                             uint64_t *transient_sets) {
  if (live_roots)
    *live_roots = atomic_load(&g_stat_live_roots);
  if (evicted_roots)
    *evicted_roots = atomic_load(&g_stat_evicted_roots);
  if (pending_evicts)
    *pending_evicts = atomic_load(&g_stat_pending_evicts);
  if (transient_sets)
    *transient_sets = atomic_load(&g_stat_transient_sets);
}

void
d3d11_m4_get_client_residency_stats(uint64_t *cb_res_commits, uint64_t *client_res_skips) {
  if (cb_res_commits)
    *cb_res_commits = atomic_load_explicit(&g_stat_cb_res_commits, memory_order_relaxed);
  if (client_res_skips)
    *client_res_skips = atomic_load_explicit(&g_stat_client_res_skips, memory_order_relaxed);
}

void
d3d11_m4_get_live_objects(uint64_t *live_cbs, uint64_t *live_encoders) {
  if (live_cbs)
    *live_cbs = atomic_load_explicit(&g_stat_live_cbs, memory_order_acquire);
  if (live_encoders)
    *live_encoders = atomic_load_explicit(&g_stat_live_encoders, memory_order_acquire);
}

void
d3d11_m4_reset_stats(void) {
  g_stat_barriers = 0;
  g_stat_all_barriers = 0;
  g_stat_psos = 0;
  g_stat_evicted_roots = 0;
  g_stat_transient_sets = 0;
  atomic_store_explicit(&g_stat_cb_res_commits, 0, memory_order_relaxed);
  atomic_store_explicit(&g_stat_cb_res_allocs, 0, memory_order_relaxed);
  atomic_store_explicit(&g_stat_client_res_skips, 0, memory_order_relaxed);
  atomic_store_explicit(&g_stat_global_res_commits, 0, memory_order_relaxed);
}

#define D3D11_M4_EVICT_MAX_QUEUES 16

typedef struct {
  id<MTLAllocation> alloc;
  uint64_t alloc_bytes;
  D3D11M4QueueGuard *guards[D3D11_M4_EVICT_MAX_QUEUES];
  uint64_t values[D3D11_M4_EVICT_MAX_QUEUES];
  unsigned nq;
} D3D11M4PendingEvict;

@interface D3D11M4State : NSObject {
@public
  id<MTLDevice> device;
  id<MTL4Compiler> compiler;
  id<MTLResidencySet> residency;
  os_unfair_lock lock;
  D3D11M4QueueGuard *queue_guards[64];
  id<MTL4CommandQueue> active_queues[64];
  unsigned nqueues;
  id<MTLResidencySet> layer_res[16];
  unsigned layer_res_n;
  D3D11M4ResBatch res_batch;
  D3D11M4IdleResidency *idle_hb;
  _Atomic uint32_t res_needs_work;
  _Atomic uint32_t res_committing;
  D3D11M4PendingEvict *pending_evicts;
  size_t pending_evicts_n, pending_evicts_cap;
  id *deferred_releases;
  size_t deferred_releases_n, deferred_releases_cap;
  id<MTL4Archive> pso_archive;
  id<MTL4Archive> pso_delta_archive;
  id<MTL4PipelineDataSetSerializer> pso_serializer;
  id<MTL4Compiler> pso_archive_compiler;
  NSString *pso_archive_path;
  NSString *pso_delta_path;
  uint64_t pso_base_size;
  _Atomic uint64_t pso_dirty;
  _Atomic uint32_t pso_in_flight;
  _Atomic uint32_t pso_flush_queued;
  _Atomic uint64_t pso_last_compile_ms;
  _Atomic uint64_t pso_last_flush_ms;
  os_unfair_lock pso_flush_lock;
}
@end

@implementation D3D11M4State
- (void)dealloc {
  d3d11_m4_idle_residency_stop(idle_hb);
  idle_hb = NULL;
  if (residency) {
    for (size_t i = 0; i < pending_evicts_n; i++) {
      [residency removeAllocation:pending_evicts[i].alloc];
      d3d11_m4_res_batch_note_remove(&res_batch, pending_evicts[i].alloc_bytes);
    }
    if (d3d11_m4_res_batch_needs_work(&res_batch))
      [residency commit];
  }
  d3d11_m4_res_batch_destroy(&res_batch);
  for (size_t i = 0; i < pending_evicts_n; i++) {
    for (unsigned k = 0; k < pending_evicts[i].nq; k++)
      d3d11_m4_queue_guard_release(pending_evicts[i].guards[k]);
    [pending_evicts[i].alloc release];
  }
  free(pending_evicts);
  for (unsigned i = 0; i < nqueues; i++)
    d3d11_m4_queue_guard_release(queue_guards[i]);
  for (unsigned i = 0; i < layer_res_n; i++)
    [layer_res[i] release];
  for (size_t i = 0; i < deferred_releases_n; i++)
    [deferred_releases[i] release];
  free(deferred_releases);
  [residency release];
  [pso_archive_compiler release];
  [pso_serializer release];
  [pso_delta_archive release];
  [pso_archive release];
  [pso_archive_path release];
  [pso_delta_path release];
  [compiler release];
  [device release];
  [super dealloc];
}
@end

#define D3D11_M4_REG_TOMB ((id)(uintptr_t)1)

typedef struct {
  id key;
  D3D11M4State *state;
  id parent;
  const void *hazard_root;
  MTLGPUAddress gpu_addr;
  NSUInteger buf_len;
  uint64_t tex_res_id;
  uint64_t alloc_bytes;
  int32_t refs;
  uint32_t client_res_refs;
  uint8_t is_buffer;
  uint8_t is_texture;
  uint8_t in_global_res;
  uint8_t use_count;
} D3D11M4RegEntry;

typedef struct {
  BOOL found;
  const void *hazard_root;
  id<MTLAllocation> residency_root;
  MTLGPUAddress gpu_addr;
  NSUInteger buf_len;
  uint64_t tex_res_id;
  uint8_t is_buffer;
  uint8_t is_texture;
  uint8_t client_resident;
} D3D11M4ResMeta;

static inline uint64_t
res_id_to_u64(MTLResourceID rid) {
  uint64_t u = 0;
  memcpy(&u, &rid, sizeof(u));
  return u;
}

static inline MTLResourceID
u64_to_res_id(uint64_t u) {
  MTLResourceID rid = {0};
  memcpy(&rid, &u, sizeof(rid));
  return rid;
}

static os_unfair_lock g_lock = OS_UNFAIR_LOCK_INIT;
static _Atomic uint64_t g_reg_gen = 1;
static void d3d11_m4_commit_global_residency(D3D11M4State *s, BOOL force);
static NSMapTable *g_states;
static D3D11M4RegEntry *g_reg_tab;
static size_t g_reg_cap, g_reg_count, g_reg_used;

static inline size_t
reg_hash(const void *p) {
  uintptr_t x = (uintptr_t)p >> 4;
  x ^= x >> 16;
  x *= 0x45d9f3bu;
  x ^= x >> 16;
  return (size_t)x;
}

static void
reg_rehash_locked(size_t new_cap) {
  D3D11M4RegEntry *nt = calloc(new_cap, sizeof(*nt));
  if (!nt)
    return;
  size_t mask = new_cap - 1;
  size_t cnt = 0;
  for (size_t i = 0; i < g_reg_cap; i++) {
    id k = g_reg_tab[i].key;
    if (!k || k == D3D11_M4_REG_TOMB)
      continue;
    size_t idx = reg_hash((const void *)k) & mask;
    while (nt[idx].key)
      idx = (idx + 1) & mask;
    nt[idx] = g_reg_tab[i];
    cnt++;
  }
  free(g_reg_tab);
  g_reg_tab = nt;
  g_reg_cap = new_cap;
  g_reg_count = cnt;
  g_reg_used = cnt;
}

static D3D11M4RegEntry *
reg_find_locked(id key) {
  if (!g_reg_tab || !key || key == D3D11_M4_REG_TOMB)
    return NULL;
  size_t mask = g_reg_cap - 1;
  size_t idx = reg_hash((const void *)key) & mask;
  for (size_t n = 0; n < g_reg_cap; n++, idx = (idx + 1) & mask) {
    id k = g_reg_tab[idx].key;
    if (k == key)
      return &g_reg_tab[idx];
    if (!k)
      return NULL;
  }
  return NULL;
}

static D3D11M4RegEntry *
reg_insert_locked(id key) {
  if (!g_reg_tab)
    reg_rehash_locked(4096);
  else if (g_reg_used * 5 >= g_reg_cap * 3)
    reg_rehash_locked(g_reg_count * 3 >= g_reg_cap ? g_reg_cap * 2 : g_reg_cap);
  size_t mask = g_reg_cap - 1;
  size_t idx = reg_hash((const void *)key) & mask;
  size_t first_tomb = ~(size_t)0;
  for (size_t n = 0; n < g_reg_cap; n++, idx = (idx + 1) & mask) {
    id k = g_reg_tab[idx].key;
    if (k == key)
      return &g_reg_tab[idx];
    if (k == D3D11_M4_REG_TOMB) {
      if (first_tomb == ~(size_t)0)
        first_tomb = idx;
      continue;
    }
    if (!k) {
      size_t dst = first_tomb != ~(size_t)0 ? first_tomb : idx;
      if (first_tomb == ~(size_t)0)
        g_reg_used++;
      g_reg_count++;
      g_reg_tab[dst].key = key;
      return &g_reg_tab[dst];
    }
  }
  return NULL;
}

static void
reg_erase_locked(D3D11M4RegEntry *e) {
  e->key = D3D11_M4_REG_TOMB;
  e->state = nil;
  e->parent = nil;
  e->hazard_root = NULL;
  e->gpu_addr = 0;
  e->buf_len = 0;
  e->tex_res_id = 0;
  e->alloc_bytes = 0;
  e->refs = 0;
  e->client_res_refs = 0;
  e->is_buffer = 0;
  e->is_texture = 0;
  e->in_global_res = 0;
  e->use_count = 0;
  g_reg_count--;
  atomic_fetch_add_explicit(&g_reg_gen, 1, memory_order_release);
}

#define D3D11_M4_PTR_TOMB ((void *)(uintptr_t)1)
typedef struct {
  void **keys;
  size_t cap, count, used;
} D3D11M4PtrSet;

static void
ptrset_rehash(D3D11M4PtrSet *ps, size_t new_cap) {
  void **nt = calloc(new_cap, sizeof(void *));
  if (!nt)
    return;
  size_t mask = new_cap - 1;
  size_t cnt = 0;
  for (size_t i = 0; i < ps->cap; i++) {
    void *k = ps->keys[i];
    if (!k || k == D3D11_M4_PTR_TOMB)
      continue;
    size_t idx = reg_hash(k) & mask;
    while (nt[idx])
      idx = (idx + 1) & mask;
    nt[idx] = k;
    cnt++;
  }
  free(ps->keys);
  ps->keys = nt;
  ps->cap = new_cap;
  ps->count = cnt;
  ps->used = cnt;
}

static BOOL
ptrset_insert(D3D11M4PtrSet *ps, void *key) {
  if (!key || key == D3D11_M4_PTR_TOMB)
    return NO;
  if (!ps->keys)
    ptrset_rehash(ps, 256);
  else if (ps->used * 5 >= ps->cap * 3)
    ptrset_rehash(ps, ps->count * 3 >= ps->cap ? ps->cap * 2 : ps->cap);
  size_t mask = ps->cap - 1;
  size_t idx = reg_hash(key) & mask;
  size_t first_tomb = ~(size_t)0;
  for (size_t n = 0; n < ps->cap; n++, idx = (idx + 1) & mask) {
    void *k = ps->keys[idx];
    if (k == key)
      return NO;
    if (k == D3D11_M4_PTR_TOMB) {
      if (first_tomb == ~(size_t)0)
        first_tomb = idx;
      continue;
    }
    if (!k) {
      size_t dst = first_tomb != ~(size_t)0 ? first_tomb : idx;
      if (first_tomb == ~(size_t)0)
        ps->used++;
      ps->count++;
      ps->keys[dst] = key;
      return YES;
    }
  }
  return NO;
}

static BOOL
ptrset_remove(D3D11M4PtrSet *ps, void *key) {
  if (!ps->keys || !ps->count || !key || key == D3D11_M4_PTR_TOMB)
    return NO;
  size_t mask = ps->cap - 1;
  size_t idx = reg_hash(key) & mask;
  for (size_t n = 0; n < ps->cap; n++, idx = (idx + 1) & mask) {
    void *k = ps->keys[idx];
    if (k == key) {
      ps->keys[idx] = D3D11_M4_PTR_TOMB;
      ps->count--;
      return YES;
    }
    if (!k)
      return NO;
  }
  return NO;
}

static void
ptrset_clear(D3D11M4PtrSet *ps) {
  if (ps->keys && ps->used)
    memset(ps->keys, 0, ps->cap * sizeof(void *));
  ps->count = 0;
  ps->used = 0;
}

static void
ptrset_free(D3D11M4PtrSet *ps) {
  free(ps->keys);
  ps->keys = NULL;
  ps->cap = ps->count = ps->used = 0;
}

typedef struct D3D11M4ClientResSet {
  void *set_key;
  BOOL on_queue;
  D3D11M4PtrSet staged_add;
  D3D11M4PtrSet committed;
  struct D3D11M4ClientResSet *next;
} D3D11M4ClientResSet;

static D3D11M4ClientResSet *g_client_res_sets;

static D3D11M4ClientResSet *
client_res_set_find_locked(id set, BOOL create) {
  if (!set)
    return NULL;
  for (D3D11M4ClientResSet *cs = g_client_res_sets; cs; cs = cs->next)
    if (cs->set_key == (void *)set)
      return cs;
  if (!create)
    return NULL;
  D3D11M4ClientResSet *cs = calloc(1, sizeof(*cs));
  if (!cs)
    return NULL;
  cs->set_key = (void *)set;
  cs->next = g_client_res_sets;
  g_client_res_sets = cs;
  return cs;
}

static inline void
client_res_bump_locked(void *alloc_key, int delta) {
  D3D11M4RegEntry *e = reg_find_locked((id)alloc_key);
  if (!e)
    return;
  if (e->parent)
    e = reg_find_locked(e->parent);
  if (!e)
    return;
  if (delta > 0)
    e->client_res_refs += (uint32_t)delta;
  else if (e->client_res_refs > 0) {
    e->client_res_refs--;
    if (e->client_res_refs == 0 && e->in_global_res != 3u && e->in_global_res != 4u)
      atomic_fetch_add_explicit(&g_reg_gen, 1, memory_order_release);
  }
}

static void
client_res_clear_set_locked(D3D11M4ClientResSet *cs) {
  if (cs->on_queue && cs->committed.count) {
    for (size_t i = 0; i < cs->committed.cap; i++) {
      void *k = cs->committed.keys[i];
      if (k && k != D3D11_M4_PTR_TOMB)
        client_res_bump_locked(k, -1);
    }
  }
  ptrset_clear(&cs->staged_add);
  ptrset_clear(&cs->committed);
}

void
d3d11_m4_residency_set_add(id set, const id *allocs, NSUInteger count) {
  if (!set || !allocs || !count)
    return;
  os_unfair_lock_lock(&g_lock);
  D3D11M4ClientResSet *cs = client_res_set_find_locked(set, YES);
  if (cs) {
    for (NSUInteger i = 0; i < count; i++)
      if (allocs[i])
        ptrset_insert(&cs->staged_add, (void *)allocs[i]);
  }
  os_unfair_lock_unlock(&g_lock);
}

void
d3d11_m4_residency_set_remove(id set, const id *allocs, NSUInteger count) {
  if (!set || !allocs || !count)
    return;
  os_unfair_lock_lock(&g_lock);
  D3D11M4ClientResSet *cs = client_res_set_find_locked(set, NO);
  if (cs) {
    for (NSUInteger i = 0; i < count; i++) {
      void *k = (void *)allocs[i];
      if (!k)
        continue;
      ptrset_remove(&cs->staged_add, k);
      if (ptrset_remove(&cs->committed, k) && cs->on_queue)
        client_res_bump_locked(k, -1);
    }
  }
  os_unfair_lock_unlock(&g_lock);
}

void
d3d11_m4_residency_set_remove_all(id set) {
  if (!set)
    return;
  os_unfair_lock_lock(&g_lock);
  D3D11M4ClientResSet *cs = client_res_set_find_locked(set, NO);
  if (cs)
    client_res_clear_set_locked(cs);
  os_unfair_lock_unlock(&g_lock);
}

void
d3d11_m4_residency_set_commit(id set) {
  if (!set)
    return;
  os_unfair_lock_lock(&g_lock);
  D3D11M4ClientResSet *cs = client_res_set_find_locked(set, NO);
  if (cs && cs->staged_add.count) {
    for (size_t i = 0; i < cs->staged_add.cap; i++) {
      void *k = cs->staged_add.keys[i];
      if (!k || k == D3D11_M4_PTR_TOMB)
        continue;
      if (ptrset_insert(&cs->committed, k) && cs->on_queue)
        client_res_bump_locked(k, +1);
    }
    ptrset_clear(&cs->staged_add);
  }
  os_unfair_lock_unlock(&g_lock);
}

static const void *
compute_hazard_root_once(id obj) {
  if (!obj)
    return NULL;
  if (![obj conformsToProtocol:@protocol(MTLResource)])
    return NULL;
  id<MTLResource> r = (id<MTLResource>)obj;
  if ([r hazardTrackingMode] == MTLHazardTrackingModeUntracked || [r heap])
    return NULL;
  if ([obj conformsToProtocol:@protocol(MTLTexture)]) {
    id<MTLTexture> t = (id<MTLTexture>)obj;
    while ([t parentTexture])
      t = [t parentTexture];
    if ([t buffer])
      return (const void *)[t buffer];
    return (const void *)t;
  }
  return (const void *)obj;
}

static void
d3d11_m4_idle_flush_cb(void *ctx) {
  d3d11_m4_commit_global_residency((D3D11M4State *)ctx, YES);
}

static dispatch_queue_t
d3d11_m4_archive_queue(void) {
  static dispatch_queue_t q = NULL;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
    q = dispatch_queue_create("tessera.d3d11.archive", attr);
  });
  return q;
}

static uint64_t
d3d11_m4_now_ms(void) {
  return (uint64_t)(CACurrentMediaTime() * 1000.0);
}

static void
d3d11_m4_flush_pso_archive(D3D11M4State *s, BOOL force) {
  if (!s || !s->pso_serializer || !s->pso_archive_path)
    return;
  uint64_t dirty = atomic_load_explicit(&s->pso_dirty, memory_order_acquire);
  if (dirty == 0)
    return;
  if (!force) {
    if (dirty < 16 || atomic_load_explicit(&s->pso_in_flight, memory_order_acquire) != 0)
      return;
    uint64_t now = d3d11_m4_now_ms();
    uint64_t last_c = atomic_load_explicit(&s->pso_last_compile_ms, memory_order_relaxed);
    uint64_t last_f = atomic_load_explicit(&s->pso_last_flush_ms, memory_order_relaxed);
    if (last_c && now > last_c && (now - last_c) < 3000)
      return;
    if (last_f && now > last_f && (now - last_f) < 30000)
      return;
  }
  os_unfair_lock_lock(&s->pso_flush_lock);
  dirty = atomic_load_explicit(&s->pso_dirty, memory_order_acquire);
  if (dirty > 0 && s->pso_serializer && s->pso_archive_path) {
    @autoreleasepool {
      NSString *tmpPath = [NSString stringWithFormat:@"%@.tmp.%ld", s->pso_archive_path, (long)getpid()];
      NSURL *tmpUrl = [NSURL fileURLWithPath:tmpPath];
      NSError *err = nil;
      if ([s->pso_serializer serializeAsArchiveAndFlushToURL:tmpUrl error:&err]) {
        struct stat sb = {};
        uint64_t new_sz = (stat(tmpPath.UTF8String, &sb) == 0 && sb.st_size > 0) ? (uint64_t)sb.st_size : 0;
        BOOL replace_base = (s->pso_base_size == 0 || new_sz >= s->pso_base_size || !s->pso_delta_path);
        NSString *dst = replace_base ? s->pso_archive_path : s->pso_delta_path;
        if (rename(tmpPath.UTF8String, dst.UTF8String) == 0) {
          atomic_store_explicit(&s->pso_dirty, 0, memory_order_release);
          atomic_store_explicit(&s->pso_last_flush_ms, d3d11_m4_now_ms(), memory_order_relaxed);
          if (replace_base) {
            s->pso_base_size = new_sz;
            if (s->pso_delta_path)
              unlink(s->pso_delta_path.UTF8String);
          }
        } else {
          unlink(tmpPath.UTF8String);
        }
      } else {
        unlink(tmpPath.UTF8String);
      }
    }
  }
  os_unfair_lock_unlock(&s->pso_flush_lock);
}

static D3D11M4State *g_atexit_archive_state = nil;
static void
d3d11_m4_atexit_flush_archive(void) {
  if (g_atexit_archive_state)
    d3d11_m4_flush_pso_archive(g_atexit_archive_state, YES);
}

static void
d3d11_m4_init_pso_archive(D3D11M4State *s, id<MTLDevice> device) {
  s->pso_flush_lock = OS_UNFAIR_LOCK_INIT;
  const char *no_arc = getenv("TESSERA_D3D11_PSO_ARCHIVE");
  if (no_arc && no_arc[0] == '0')
    return;
  const char *home = getenv("HOME");
  if (!home || !*home)
    return;
  const char *appid = getenv("SteamAppId");
  if (!appid || !*appid)
    appid = getenv("SteamGameId");
  if (!appid || !*appid)
    appid = getprogname();
  if (!appid || !*appid)
    return;
  unsigned fam = 7;
  for (int n = 12; n >= 1; n--) {
    if ([device supportsFamily:(MTLGPUFamily)(MTLGPUFamilyApple1 + n - 1)]) {
      fam = (unsigned)n;
      break;
    }
  }
  char os_ver[64] = "macos";
  size_t os_len = sizeof(os_ver) - 1;
  if (sysctlbyname("kern.osversion", os_ver, &os_len, NULL, 0) != 0)
    snprintf(os_ver, sizeof(os_ver), "macos");
  os_ver[sizeof(os_ver) - 1] = 0;
  NSString *dir = [NSString stringWithFormat:@"%s/Library/Caches/d3d12mtl/d3d11_archives", home];
  [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
  s->pso_archive_path = [[NSString stringWithFormat:@"%@/pso_%s_a%u_%s.mtlar", dir, appid, fam, os_ver] retain];
  s->pso_delta_path = [[NSString stringWithFormat:@"%@/pso_%s_a%u_%s_delta.mtlar", dir, appid, fam, os_ver] retain];
  struct stat sb = {};
  if (stat(s->pso_archive_path.UTF8String, &sb) == 0 && sb.st_size > 0) {
    s->pso_base_size = (uint64_t)sb.st_size;
    NSError *ignore = nil;
    s->pso_archive = [device newArchiveWithURL:[NSURL fileURLWithPath:s->pso_archive_path] error:&ignore];
  }
  struct stat dsb = {};
  if (stat(s->pso_delta_path.UTF8String, &dsb) == 0 && dsb.st_size > 0) {
    NSError *ignore = nil;
    s->pso_delta_archive = [device newArchiveWithURL:[NSURL fileURLWithPath:s->pso_delta_path] error:&ignore];
  }
  MTL4PipelineDataSetSerializerDescriptor *sd = [[MTL4PipelineDataSetSerializerDescriptor alloc] init];
  sd.configuration = MTL4PipelineDataSetSerializerConfigurationCaptureBinaries;
  s->pso_serializer = [device newPipelineDataSetSerializerWithDescriptor:sd];
  [sd release];
  if (s->pso_serializer) {
    MTL4CompilerDescriptor *acd = [[MTL4CompilerDescriptor alloc] init];
    acd.pipelineDataSetSerializer = s->pso_serializer;
    NSError *aerr = nil;
    s->pso_archive_compiler = [device newCompilerWithDescriptor:acd error:&aerr];
    [acd release];
    if (!s->pso_archive_compiler) {
      [s->pso_serializer release];
      s->pso_serializer = nil;
    } else if (!g_atexit_archive_state) {
      g_atexit_archive_state = s;
      atexit(d3d11_m4_atexit_flush_archive);
    }
  }
}

static D3D11M4State *
d3d11_m4_state(id<MTLDevice> device) {
  os_unfair_lock_lock(&g_lock);
  if (!g_states) {
    g_states = [[NSMapTable alloc] initWithKeyOptions:NSPointerFunctionsOpaquePersonality | NSPointerFunctionsOpaqueMemory
                                         valueOptions:NSPointerFunctionsStrongMemory
                                             capacity:4];
  }
  D3D11M4State *s = [g_states objectForKey:(id)device];
  if (!s) {
    tessera_cleanup_metal_archive_usage_db();
    const char *mc = getenv("TESSERA_D3D11_MAX_COMPILE");
    if (!(mc && mc[0] == '0'))
      device.shouldMaximizeConcurrentCompilation = YES;
    s = [[D3D11M4State alloc] init];
    s->device = [device retain];
    s->lock = OS_UNFAIR_LOCK_INIT;
    d3d11_m4_res_batch_init(&s->res_batch, CACurrentMediaTime());
    MTL4CompilerDescriptor *cd = [[MTL4CompilerDescriptor alloc] init];
    NSError *err = nil;
    s->compiler = [device newCompilerWithDescriptor:cd error:&err];
    [cd release];
    d3d11_m4_init_pso_archive(s, device);
    MTLResidencySetDescriptor *rd = [[MTLResidencySetDescriptor alloc] init];
    rd.initialCapacity = 1024;
    err = nil;
    s->residency = [device newResidencySetWithDescriptor:rd error:&err];
    [rd release];
    if (s->residency)
      [s->residency commit];
    s->idle_hb = d3d11_m4_idle_residency_start(s->residency, &s->lock, d3d11_m4_idle_flush_cb, s);
    [g_states setObject:s forKey:(id)device];
    [s release];
  }
  os_unfair_lock_unlock(&g_lock);
  return s;
}

bool
d3d11_m4_enabled(id<MTLDevice> device) {
  static int env = -1;
  if (env < 0) {
    const char *v = getenv("TESSERA_D3D11_METAL4");
    env = !(v && v[0] == '0');
  }
  if (!env || !device)
    return false;
  if (@available(macOS 26.0, *)) {
    return [device supportsFamily:MTLGPUFamilyMetal4];
  }
  return false;
}

bool
d3d11_m4_post_wanted(void) {
  static int wanted = -1;
  if (wanted < 0) {
    const char *vars[] = {
      "TESSERA_D3D11_POST", "TESSERA_POST_UPSCALE", "D3D12MTL_UPSCALE",
      "TESSERA_POST_FG", "D3D12MTL_FG_FORCE", "TESSERA_POST_AA", "D3D12MTL_AA",
      "TESSERA_POST_HDR", "TESSERA_POST_PROBE",
    };
    wanted = 0;
    for (unsigned i = 0; i < sizeof(vars) / sizeof(vars[0]); i++) {
      const char *v = getenv(vars[i]);
      if (v && atof(v) > 0.0) {
        wanted = 1;
        break;
      }
    }
  }
  return wanted != 0;
}

@interface D3D11M4PostEntry : NSObject {
@public
  TesseraPost *post;
  id<MTLTexture> snap[3];
  unsigned snap_idx;
}
@end

@implementation D3D11M4PostEntry
- (void)dealloc {
  if (post) {
    tessera_post_destroy(post);
    post = NULL;
  }
  for (int i = 0; i < 3; i++)
    [snap[i] release];
  [super dealloc];
}
@end

static os_unfair_lock g_post_lock = OS_UNFAIR_LOCK_INIT;
static NSMapTable *g_post_entries;

static D3D11M4PostEntry *
d3d11_m4_post_entry_for(id<MTLDevice> device, CAMetalLayer *layer) {
  if (!device || !layer)
    return nil;
  os_unfair_lock_lock(&g_post_lock);
  if (!g_post_entries) {
    g_post_entries = [[NSMapTable alloc]
        initWithKeyOptions:NSPointerFunctionsOpaquePersonality | NSPointerFunctionsOpaqueMemory
              valueOptions:NSPointerFunctionsStrongMemory
                  capacity:4];
  }
  D3D11M4PostEntry *e = [g_post_entries objectForKey:layer];
  if (!e) {
    e = [[D3D11M4PostEntry alloc] init];
    TesseraPostConfig cfg;
    tessera_post_config_from_env(&cfg);
    cfg.api_label = "D3D11";
    cfg.shared_compiler = (void *)d3d11_m4_state(device)->compiler;
    e->post = tessera_post_create(device, layer, &cfg);
    if (e->post) {
      [g_post_entries setObject:e forKey:layer];
    }
    [e release];
    e = [g_post_entries objectForKey:layer];
  }
  [e retain];
  os_unfair_lock_unlock(&g_post_lock);
  return [e autorelease];
}

void
d3d11_m4_register(id<MTLDevice> device, id allocation) {
  if (!allocation || !d3d11_m4_enabled(device))
    return;
  D3D11M4State *s = d3d11_m4_state(device);
  const void *hroot = compute_hazard_root_once(allocation);
  uint8_t is_buf = 0, is_tex = 0;
  MTLGPUAddress gaddr = 0;
  NSUInteger blen = 0;
  uint64_t trid = 0;
  if ([allocation conformsToProtocol:@protocol(MTLBuffer)]) {
    id<MTLBuffer> b = (id<MTLBuffer>)allocation;
    is_buf = 1;
    gaddr = [b gpuAddress];
    blen = [b length];
  } else if ([allocation conformsToProtocol:@protocol(MTLTexture)]) {
    is_tex = 1;
    trid = res_id_to_u64([(id<MTLTexture>)allocation gpuResourceID]);
  }
  BOOL is_memoryless = [allocation conformsToProtocol:@protocol(MTLResource)] &&
                       [(id<MTLResource>)allocation storageMode] == MTLStorageModeMemoryless;
  BOOL can_global_res = !is_memoryless && s->residency && [allocation conformsToProtocol:@protocol(MTLAllocation)];
  uint64_t alloc_bytes = can_global_res ? (uint64_t)[(id<MTLAllocation>)allocation allocatedSize] : 0;
  if (alloc_bytes == 0 && is_buf)
    alloc_bytes = (uint64_t)blen;
  uint8_t global_res_mode = can_global_res ? 2u : 0u;
  os_unfair_lock_lock(&g_lock);
  D3D11M4RegEntry *existing = reg_find_locked(allocation);
  BOOL already = (existing != NULL && existing->in_global_res != 4u);
  if (!already) {
    if (existing)
      atomic_fetch_add_explicit(&g_reg_gen, 1, memory_order_release);
    D3D11M4RegEntry *e = existing ? existing : reg_insert_locked(allocation);
    if (e) {
      e->state = s;
      e->parent = nil;
      e->hazard_root = hroot;
      e->gpu_addr = gaddr;
      e->buf_len = blen;
      e->tex_res_id = trid;
      e->alloc_bytes = alloc_bytes;
      e->refs = 1;
      e->client_res_refs = 0;
      e->is_buffer = is_buf;
      e->is_texture = is_tex;
      e->in_global_res = global_res_mode;
      e->use_count = 0;

      for (D3D11M4ClientResSet *cs = g_client_res_sets; cs; cs = cs->next) {
        if (!cs->on_queue || !cs->committed.count)
          continue;
        size_t mask = cs->committed.cap - 1;
        size_t idx = reg_hash((const void *)allocation) & mask;
        for (size_t n = 0; n < cs->committed.cap; n++, idx = (idx + 1) & mask) {
          void *k = cs->committed.keys[idx];
          if (k == (void *)allocation) {
            e->client_res_refs++;
            break;
          }
          if (!k)
            break;
        }
      }
    }
  }
  os_unfair_lock_unlock(&g_lock);
  if (already)
    return;
  if (global_res_mode == 2u) {
    os_unfair_lock_lock(&s->lock);
    d3d11_m4_res_batch_stage_add(&s->res_batch, allocation, alloc_bytes);
    atomic_store_explicit(&s->res_needs_work, 1u, memory_order_release);
    os_unfair_lock_unlock(&s->lock);
  }
  atomic_fetch_add_explicit(&g_stat_live_roots, 1, memory_order_relaxed);
}

void
d3d11_m4_register_child(id parent, id child) {
  if (!parent || !child)
    return;
  BOOL child_untracked = [(id<MTLResource>)child hazardTrackingMode] == MTLHazardTrackingModeUntracked;
  uint8_t is_buf = 0, is_tex = 0;
  MTLGPUAddress gaddr = 0;
  NSUInteger blen = 0;
  uint64_t trid = 0;
  if ([child conformsToProtocol:@protocol(MTLTexture)]) {
    is_tex = 1;
    trid = res_id_to_u64([(id<MTLTexture>)child gpuResourceID]);
  } else if ([child conformsToProtocol:@protocol(MTLBuffer)]) {
    id<MTLBuffer> b = (id<MTLBuffer>)child;
    is_buf = 1;
    gaddr = [b gpuAddress];
    blen = [b length];
  }
  os_unfair_lock_lock(&g_lock);
  D3D11M4RegEntry *pe = reg_find_locked(parent);
  if (pe) {
    if (pe->parent)
      pe = reg_find_locked(pe->parent);
    if (pe && !reg_find_locked(child)) {
      id root_key = pe->key;
      D3D11M4State *root_state = pe->state;
      const void *root_hroot = child_untracked ? NULL : pe->hazard_root;
      pe->refs++;

      D3D11M4RegEntry *ce = reg_insert_locked(child);
      if (ce) {
        ce->state = root_state;
        ce->parent = root_key;
        ce->hazard_root = root_hroot;
        ce->gpu_addr = gaddr;
        ce->buf_len = blen;
        ce->tex_res_id = trid;
        ce->refs = 1;
        ce->is_buffer = is_buf;
        ce->is_texture = is_tex;
      }
    }
  }
  os_unfair_lock_unlock(&g_lock);
}

void
d3d11_m4_note_layer_drawable(id layer_obj, id drawable_obj) {
  if (!layer_obj || !drawable_obj)
    return;
  if (![layer_obj isKindOfClass:[CAMetalLayer class]] ||
      ![drawable_obj conformsToProtocol:@protocol(CAMetalDrawable)])
    return;
  CAMetalLayer *layer = (CAMetalLayer *)layer_obj;
  id<MTLDevice> device = layer.device;
  if (!device || !d3d11_m4_enabled(device))
    return;
  id<MTLResidencySet> lrs = layer.residencySet;
  if (!lrs)
    return;
  D3D11M4State *s = d3d11_m4_state(device);
  if (!s)
    return;
  id<MTL4CommandQueue> qs[64];
  unsigned nq = 0;
  os_unfair_lock_lock(&s->lock);
  BOOL seen = NO;
  for (unsigned i = 0; i < s->layer_res_n; i++) {
    if (s->layer_res[i] == lrs) {
      seen = YES;
      break;
    }
  }
  if (!seen && s->layer_res_n < 16) {
    s->layer_res[s->layer_res_n++] = [lrs retain];
    for (unsigned i = 0; i < s->nqueues && nq < 64; i++) {
      if (s->active_queues[i])
        qs[nq++] = [s->active_queues[i] retain];
    }
  }
  os_unfair_lock_unlock(&s->lock);
  for (unsigned i = 0; i < nq; i++) {
    [qs[i] addResidencySet:lrs];
    [qs[i] release];
  }
  id<MTLTexture> tex = [(id<CAMetalDrawable>)drawable_obj texture];
  if (!tex)
    return;
  uint64_t trid = res_id_to_u64([tex gpuResourceID]);
  os_unfair_lock_lock(&g_lock);
  D3D11M4RegEntry *e = reg_find_locked(tex);
  if (!e) {
    e = reg_insert_locked(tex);
    if (e) {
      e->state = s;
      e->parent = nil;
      e->hazard_root = (const void *)tex;
      e->gpu_addr = 0;
      e->buf_len = 0;
      e->tex_res_id = trid;
      e->alloc_bytes = 0;
      e->refs = 1;
      e->client_res_refs = 0;
      e->is_buffer = 0;
      e->is_texture = 1;
      e->in_global_res = 4u;
      e->use_count = 0;
    }
  } else if (e->in_global_res == 4u) {
    e->tex_res_id = trid;
  }
  os_unfair_lock_unlock(&g_lock);
}

void
d3d11_m4_on_retain(id obj) {
  if (!obj)
    return;
  os_unfair_lock_lock(&g_lock);
  D3D11M4RegEntry *e = reg_find_locked(obj);
  if (e)
    e->refs++;
  os_unfair_lock_unlock(&g_lock);
}

static void
state_defer_release_locked(D3D11M4State *s, id obj_retained) {
  if (!obj_retained)
    return;
  if (s->deferred_releases_n == s->deferred_releases_cap) {
    size_t ncap = s->deferred_releases_cap ? s->deferred_releases_cap * 2 : 64;
    id *na = realloc(s->deferred_releases, ncap * sizeof(*na));
    if (!na) {
      [obj_retained release];
      return;
    }
    s->deferred_releases = na;
    s->deferred_releases_cap = ncap;
  }
  s->deferred_releases[s->deferred_releases_n++] = obj_retained;
}

static void
state_push_pending_evict_locked(D3D11M4State *s, const D3D11M4PendingEvict *pe) {
  if (s->pending_evicts_n == s->pending_evicts_cap) {
    size_t ncap = s->pending_evicts_cap ? s->pending_evicts_cap * 2 : 64;
    D3D11M4PendingEvict *na = realloc(s->pending_evicts, ncap * sizeof(*na));
    if (!na) {
      [s->residency removeAllocation:pe->alloc];
      d3d11_m4_res_batch_note_remove(&s->res_batch, pe->alloc_bytes);
      state_defer_release_locked(s, pe->alloc);
      for (unsigned k = 0; k < pe->nq; k++)
        d3d11_m4_queue_guard_release(pe->guards[k]);
      return;
    }
    s->pending_evicts = na;
    s->pending_evicts_cap = ncap;
  }
  s->pending_evicts[s->pending_evicts_n++] = *pe;
  atomic_fetch_add_explicit(&g_stat_pending_evicts, 1, memory_order_relaxed);
}

static void
d3d11_m4_commit_global_residency(D3D11M4State *s, BOOL force) {
  if (!s || !s->residency)
    return;
  if (!force && __builtin_expect(atomic_load_explicit(&s->res_needs_work, memory_order_acquire) == 0, 1))
    return;
  id *to_release = NULL;
  size_t to_release_n = 0;
  id *adds = NULL;
  size_t adds_n = 0;
  BOOL took_g_lock = atomic_load_explicit(&s->res_batch.has_adds, memory_order_acquire) != 0u;
  if (took_g_lock)
    os_unfair_lock_lock(&g_lock);
  os_unfair_lock_lock(&s->lock);
  size_t i = 0;
  while (i < s->pending_evicts_n) {
    D3D11M4PendingEvict *pe = &s->pending_evicts[i];
    BOOL done = YES;
    for (unsigned k = 0; k < pe->nq; k++) {
      if (pe->guards[k] && d3d11_m4_queue_guard_signaled(pe->guards[k]) < pe->values[k]) {
        done = NO;
        break;
      }
    }
    if (done) {
      [s->residency removeAllocation:pe->alloc];
      d3d11_m4_res_batch_note_remove(&s->res_batch, pe->alloc_bytes);
      state_defer_release_locked(s, pe->alloc);
      for (unsigned k = 0; k < pe->nq; k++)
        d3d11_m4_queue_guard_release(pe->guards[k]);
      s->pending_evicts[i] = s->pending_evicts[--s->pending_evicts_n];
      atomic_fetch_sub_explicit(&g_stat_pending_evicts, 1, memory_order_relaxed);
    } else {
      i++;
    }
  }
  const double now = CACurrentMediaTime();
  if (d3d11_m4_res_batch_should_commit(&s->res_batch, now, force != NO)) {
    atomic_store_explicit(&s->res_committing, 1u, memory_order_release);
    if (took_g_lock) {
      d3d11_m4_res_batch_take_adds(&s->res_batch, &adds, &adds_n);
      if (adds_n > 0) {
        [s->residency addAllocations:(const id<MTLAllocation> *)adds count:adds_n];
        for (size_t k = 0; k < adds_n; k++) {
          D3D11M4RegEntry *e = reg_find_locked(adds[k]);
          if (e && e->in_global_res == 2u)
            e->in_global_res = 3u;
        }
      }
      os_unfair_lock_unlock(&g_lock);
      took_g_lock = NO;
    }
    [s->residency commit];
    atomic_store_explicit(&s->res_committing, 0u, memory_order_release);
    d3d11_m4_res_batch_mark_committed(&s->res_batch, now);
    atomic_fetch_add_explicit(&g_stat_global_res_commits, 1, memory_order_relaxed);
    if (s->deferred_releases_n > 0) {
      to_release = s->deferred_releases;
      to_release_n = s->deferred_releases_n;
      s->deferred_releases = NULL;
      s->deferred_releases_n = 0;
      s->deferred_releases_cap = 0;
    }
  }
  if (took_g_lock)
    os_unfair_lock_unlock(&g_lock);
  uint32_t still_work = (d3d11_m4_res_batch_needs_work(&s->res_batch) || s->pending_evicts_n > 0) ? 1u : 0u;
  atomic_store_explicit(&s->res_needs_work, still_work, memory_order_release);
  os_unfair_lock_unlock(&s->lock);
  for (size_t k = 0; k < adds_n; k++)
    [adds[k] release];
  free(adds);
  for (size_t j = 0; j < to_release_n; j++)
    [to_release[j] release];
  free(to_release);
}

void
d3d11_m4_before_release(id obj) {
  if (!obj)
    return;
  D3D11M4State *s = nil;
  id evict_root = nil;
  uint8_t evict_in_global_res = 0;
  uint64_t evict_bytes = 0;
  os_unfair_lock_lock(&g_lock);

  for (D3D11M4ClientResSet **pp = &g_client_res_sets; *pp; pp = &(*pp)->next) {
    if ((*pp)->set_key == (void *)obj) {
      D3D11M4ClientResSet *dead = *pp;
      *pp = dead->next;
      client_res_clear_set_locked(dead);
      ptrset_free(&dead->staged_add);
      ptrset_free(&dead->committed);
      free(dead);
      break;
    }
  }
  D3D11M4RegEntry *e = reg_find_locked(obj);
  if (e && --e->refs <= 0) {
    s = e->state;
    id parent = e->parent;
    uint8_t self_res = e->in_global_res;
    uint64_t self_bytes = e->alloc_bytes;
    reg_erase_locked(e);
    if (parent) {
      D3D11M4RegEntry *pe = reg_find_locked(parent);
      if (pe && --pe->refs <= 0) {
        evict_in_global_res = pe->in_global_res;
        evict_bytes = pe->alloc_bytes;
        reg_erase_locked(pe);
        evict_root = parent;
      }
    } else {
      evict_in_global_res = self_res;
      evict_bytes = self_bytes;
      evict_root = obj;
    }
    if (evict_root) {
      for (D3D11M4ClientResSet *cs = g_client_res_sets; cs; cs = cs->next) {
        ptrset_remove(&cs->staged_add, (void *)evict_root);
        ptrset_remove(&cs->committed, (void *)evict_root);
      }
      if (evict_in_global_res == 2u && s) {
        os_unfair_lock_lock(&s->lock);
        d3d11_m4_res_batch_unstage_add(&s->res_batch, evict_root);
        uint32_t still_work = (d3d11_m4_res_batch_needs_work(&s->res_batch) || s->pending_evicts_n > 0) ? 1u : 0u;
        atomic_store_explicit(&s->res_needs_work, still_work, memory_order_release);
        os_unfair_lock_unlock(&s->lock);
      }
    }
  }
  os_unfair_lock_unlock(&g_lock);
  if (evict_root && s) {
    os_unfair_lock_lock(&s->lock);
    for (unsigned i = 0; i < s->nqueues; i++)
      d3d11_m4_queue_guard_forget(s->queue_guards[i], (const void *)evict_root);
    if (evict_in_global_res == 3u && s->residency) {
      D3D11M4PendingEvict pe;
      memset(&pe, 0, sizeof(pe));
      pe.alloc_bytes = evict_bytes;
      for (unsigned i = 0; i < s->nqueues && pe.nq < D3D11_M4_EVICT_MAX_QUEUES; i++) {
        uint64_t target = 0;
        if (d3d11_m4_queue_guard_active_target(s->queue_guards[i], &target)) {
          pe.guards[pe.nq] = d3d11_m4_queue_guard_retain(s->queue_guards[i]);
          pe.values[pe.nq] = target;
          pe.nq++;
        }
      }
      if (pe.nq == 0) {
        [s->residency removeAllocation:(id<MTLAllocation>)evict_root];
        d3d11_m4_res_batch_note_remove(&s->res_batch, evict_bytes);
        state_defer_release_locked(s, [evict_root retain]);
      } else {
        pe.alloc = (id<MTLAllocation>)[evict_root retain];
        state_push_pending_evict_locked(s, &pe);
      }
      atomic_store_explicit(&s->res_needs_work, 1u, memory_order_release);
    }
    os_unfair_lock_unlock(&s->lock);
    atomic_fetch_sub_explicit(&g_stat_live_roots, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_stat_evicted_roots, 1, memory_order_relaxed);
  }
}

static inline void
d3d11_m4_lookup_meta(id obj, BOOL need_res_retain, D3D11M4ResMeta *out) {
  os_unfair_lock_lock(&g_lock);
  D3D11M4RegEntry *e = reg_find_locked(obj);
  if (e) {
    out->found = YES;
    out->hazard_root = e->hazard_root;
    out->gpu_addr = e->gpu_addr;
    out->buf_len = e->buf_len;
    out->tex_res_id = e->tex_res_id;
    out->is_buffer = e->is_buffer;
    out->is_texture = e->is_texture;
    D3D11M4RegEntry *re = e->parent ? reg_find_locked(e->parent) : e;
    out->client_resident = (re && (re->in_global_res == 3u || re->in_global_res == 4u || re->client_res_refs > 0)) ? 1 : 0;
    if (need_res_retain && re && re->in_global_res == 1u && re->state) {
      if (re->use_count < 255u)
        re->use_count++;
      if (re->use_count >= 2u) {
        re->in_global_res = 2u;
        D3D11M4State *st = re->state;
        os_unfair_lock_lock(&st->lock);
        d3d11_m4_res_batch_stage_add(&st->res_batch, re->key, re->alloc_bytes);
        atomic_store_explicit(&st->res_needs_work, 1u, memory_order_release);
        os_unfair_lock_unlock(&st->lock);
      }
    }
    if (need_res_retain && !out->client_resident) {
      id root = e->parent ? e->parent : obj;
      out->residency_root = (id<MTLAllocation>)[root retain];
    } else {
      out->residency_root = nil;
    }
    os_unfair_lock_unlock(&g_lock);
    return;
  }
  os_unfair_lock_unlock(&g_lock);
  memset(out, 0, sizeof(*out));
}

static id<MTLAllocation>
d3d11_m4_residency_root_slow(id res) {
  if ([res conformsToProtocol:@protocol(MTLResource)]) {
    id<MTLResource> r = (id<MTLResource>)res;
    id<MTLHeap> h = [r heap];
    if (h)
      return (id<MTLAllocation>)[h retain];
    if ([res conformsToProtocol:@protocol(MTLTexture)]) {
      id<MTLTexture> t = (id<MTLTexture>)res;
      while ([t parentTexture])
        t = [t parentTexture];
      if ([t buffer])
        return (id<MTLAllocation>)[[t buffer] retain];
      return (id<MTLAllocation>)[t retain];
    }
    return (id<MTLAllocation>)[res retain];
  }
  if ([res conformsToProtocol:@protocol(MTLAllocation)])
    return (id<MTLAllocation>)[res retain];
  return nil;
}

static id<MTLAllocation>
d3d11_m4_lookup_residency_root_retained(id res, BOOL *out_client_resident) {
  D3D11M4ResMeta meta;
  d3d11_m4_lookup_meta(res, YES, &meta);
  if (meta.found) {
    if (out_client_resident)
      *out_client_resident = meta.client_resident != 0;
    return meta.residency_root;
  }
  if (out_client_resident)
    *out_client_resident = NO;
  return d3d11_m4_residency_root_slow(res);
}

#define D3D11_M4_SLOT_META_CAP 256

typedef struct {
  id key;
  uint64_t gen;
  D3D11M4ResMeta meta;
} D3D11M4SlotMetaEntry;

@interface D3D11M4Slot : NSObject {
@public
  id<MTL4CommandAllocator> allocator;
  id<MTL4CommandBuffer> cb;
  id<MTLBuffer> bump;
  uint8_t *bump_ptr;
  MTLGPUAddress bump_gpu;
  size_t bump_cap;
  uint64_t done_value;
  double last_used_t;
  NSMutableArray *extra;
  id<MTL4ArgumentTable> vertex_table, fragment_table, object_table, mesh_table, compute_table;
  id<MTLResidencySet> cb_residency;
  id *res_seen;
  size_t res_seen_cap, res_seen_count;
  id<MTLAllocation> *res_pending;
  size_t res_pending_n, res_pending_cap;
  D3D11M4SlotMetaEntry *meta_cache;
  _Atomic int active_refs;
  BOOL res_committed_any;
}
@end

@implementation D3D11M4Slot
- (void)dealloc {
  for (size_t i = 0; i < res_pending_n; i++)
    [res_pending[i] release];
  free(res_pending);
  free(res_seen);
  free(meta_cache);
  [cb_residency release];
  [cb release];
  [allocator release];
  [bump release];
  [extra release];
  [vertex_table release];
  [fragment_table release];
  [object_table release];
  [mesh_table release];
  [compute_table release];
  [super dealloc];
}
@end

static inline BOOL
slot_res_seen_insert(D3D11M4Slot *s, id ptr) {
  if (!ptr)
    return NO;
  if (__builtin_expect(s->res_seen_count * 2 >= s->res_seen_cap, 0)) {
    size_t new_cap = s->res_seen_cap ? s->res_seen_cap * 2 : 2048;
    id *nt = calloc(new_cap, sizeof(id));
    if (!nt)
      return YES;
    size_t mask = new_cap - 1;
    for (size_t i = 0; i < s->res_seen_cap; i++) {
      id k = s->res_seen[i];
      if (!k)
        continue;
      size_t idx = reg_hash((const void *)k) & mask;
      while (nt[idx])
        idx = (idx + 1) & mask;
      nt[idx] = k;
    }
    free(s->res_seen);
    s->res_seen = nt;
    s->res_seen_cap = new_cap;
  }
  size_t mask = s->res_seen_cap - 1;
  size_t idx = reg_hash((const void *)ptr) & mask;
  for (;;) {
    id k = s->res_seen[idx];
    if (k == ptr)
      return NO;
    if (!k) {
      s->res_seen[idx] = ptr;
      s->res_seen_count++;
      return YES;
    }
    idx = (idx + 1) & mask;
  }
}

static inline void
slot_res_pending_push(D3D11M4Slot *s, id<MTLAllocation> alloc_retained) {
  if (s->res_pending_n == s->res_pending_cap) {
    size_t ncap = s->res_pending_cap ? s->res_pending_cap * 2 : 512;
    id<MTLAllocation> *na = realloc(s->res_pending, ncap * sizeof(*na));
    if (!na) {
      [alloc_retained release];
      return;
    }
    s->res_pending = na;
    s->res_pending_cap = ncap;
  }
  s->res_pending[s->res_pending_n++] = alloc_retained;
}

static void
d3d11_m4_slot_release_residency(D3D11M4Slot *s) {
  for (size_t i = 0; i < s->res_pending_n; i++)
    [s->res_pending[i] release];
  s->res_pending_n = 0;
  if (s->res_committed_any && s->cb_residency) {
    [s->cb_residency removeAllAllocations];
    [s->cb_residency commit];
    s->res_committed_any = NO;
  }
  atomic_store_explicit(&s->active_refs, 0, memory_order_release);
}

struct d3d11_m4_hazard {
  const void *key;
  MTLStages ws, rs;
  uint64_t gen;
};

struct d3d11_m4_track {
  struct {
    const void *key;
    MTLStages ws, rs;
  } a[D3D11_M4_PENDING_CAP];
  unsigned n;
  MTLStages ovf_w, ovf_r;
  struct {
    MTLStages before, waited;
  } w[8];
  unsigned nw;

  struct {
    id res;
    MTLStages before;
    BOOL write;
    MTLGPUAddress gpu_addr;
    NSUInteger buf_len;
    uint64_t tex_res_id;
    uint8_t is_buffer;
    uint8_t is_texture;
  } seen[D3D11_M4_SEEN_CAP];
};

@interface D3D11M4Queue : NSObject {
@public
  id<MTLDevice> device;
  id<MTL4CommandQueue> queue;
  D3D11M4State *state;
  D3D11M4QueueGuard *guard;
  id<MTLSharedEvent> recycle;
  id<MTLSharedEvent> order;
  uint64_t order_value;
  _Atomic uint64_t last_signaled;
  os_unfair_lock lock;
  NSMutableArray *pool;

  os_unfair_lock hazard_lock;
  _Atomic uint32_t hz_active;
  struct d3d11_m4_hazard hz[D3D11_M4_HAZARD_CAP];
  unsigned hz_count;
  MTLStages ovf_w, ovf_r;
  uint64_t ovf_gen;
}
- (D3D11M4Slot *)acquireSlot;
- (void)returnSlot:(D3D11M4Slot *)slot value:(uint64_t)value;
- (void)commitPending:(struct d3d11_m4_track *)t;
- (void)clearHazards;
- (void)forgetKey:(const void *)key;
@end

@implementation D3D11M4Queue
- (void)dealloc {
  d3d11_m4_queue_guard_mark_dead(guard);
  os_unfair_lock_lock(&state->lock);
  for (unsigned i = 0; i < state->nqueues; i++)
    if (state->queue_guards[i] == guard) {
      d3d11_m4_queue_guard_release(state->queue_guards[i]);
      unsigned last = --state->nqueues;
      state->queue_guards[i] = state->queue_guards[last];
      state->active_queues[i] = state->active_queues[last];
      state->active_queues[last] = nil;
      break;
    }
  if (state->residency) {
    for (D3D11M4Slot *s in pool) {
      if (s->bump) {
        [state->residency removeAllocation:s->bump];
        d3d11_m4_res_batch_note_remove(&state->res_batch, (uint64_t)[s->bump length]);
        state_defer_release_locked(state, [s->bump retain]);
        atomic_store_explicit(&state->res_needs_work, 1u, memory_order_release);
      }
    }
  }
  os_unfair_lock_unlock(&state->lock);
  [pool release];
  [recycle release];
  [order release];
  [queue release];
  [state release];
  [device release];
  d3d11_m4_queue_guard_release(guard);
  [super dealloc];
}

static struct d3d11_m4_hazard *
hz_find(D3D11M4Queue *q, const void *key, BOOL insert) {
  unsigned i = (unsigned)(((uintptr_t)key >> 4) * 2654435761u) & (D3D11_M4_HAZARD_CAP - 1);
  for (unsigned n = 0; n < D3D11_M4_HAZARD_CAP; n++, i = (i + 1) & (D3D11_M4_HAZARD_CAP - 1)) {
    if (q->hz[i].key == key)
      return &q->hz[i];
    if (!q->hz[i].key) {
      if (!insert)
        return NULL;
      q->hz[i].key = key;
      q->hz_count++;
      return &q->hz[i];
    }
  }
  return NULL;
}

static inline MTLStages
queue_hazard_stages(D3D11M4Queue *q, const void *key, BOOL write) {
  if (__builtin_expect(atomic_load_explicit(&q->hz_active, memory_order_acquire) == 0, 0))
    return 0;
  uint64_t sig = atomic_load_explicit(&q->last_signaled, memory_order_relaxed);
  os_unfair_lock_lock(&q->hazard_lock);
  if ((q->ovf_w | q->ovf_r) && sig >= q->ovf_gen)
    q->ovf_w = q->ovf_r = 0;
  MTLStages s = q->ovf_w | (write ? q->ovf_r : 0);
  struct d3d11_m4_hazard *h = q->hz_count ? hz_find(q, key, NO) : NULL;
  if (h && h->gen > sig)
    s |= h->ws | (write ? h->rs : 0);
  os_unfair_lock_unlock(&q->hazard_lock);
  return s;
}

- (void)commitPending:(struct d3d11_m4_track *)t {
  uint64_t sig = recycle.signaledValue;
  atomic_store_explicit(&last_signaled, sig, memory_order_relaxed);
  uint64_t gen = atomic_load_explicit(&guard->next_value, memory_order_relaxed) +
                 (uint64_t)atomic_load_explicit(&guard->open_cbs, memory_order_relaxed);
  if (gen == 0)
    gen = 1;
  os_unfair_lock_lock(&hazard_lock);
  if ((ovf_w | ovf_r) && sig >= ovf_gen)
    ovf_w = ovf_r = 0;
  if (t->ovf_w | t->ovf_r) {
    ovf_w |= t->ovf_w;
    ovf_r |= t->ovf_r;
    if (gen > ovf_gen)
      ovf_gen = gen;
  }
  for (unsigned i = 0; i < t->n; i++) {
    struct d3d11_m4_hazard *h = hz_find(self, t->a[i].key, YES);
    if (!h) {
      ovf_w |= t->a[i].ws;
      ovf_r |= t->a[i].rs;
      if (gen > ovf_gen)
        ovf_gen = gen;
      continue;
    }
    if (h->gen <= sig || t->a[i].ws) {
      h->ws = t->a[i].ws;
      h->rs = t->a[i].rs;
    } else {
      h->rs |= t->a[i].rs;
    }
    h->gen = gen;
  }
  if (hz_count > D3D11_M4_HAZARD_CAP * 3 / 4) {

    struct d3d11_m4_hazard *live = malloc(hz_count * sizeof(*live));
    unsigned nlive = 0;
    if (live) {
      for (unsigned i = 0; i < D3D11_M4_HAZARD_CAP; i++) {
        if (hz[i].key && (hz[i].ws | hz[i].rs) && hz[i].gen > sig)
          live[nlive++] = hz[i];
      }
      memset(hz, 0, sizeof(hz));
      hz_count = 0;
      if (nlive <= D3D11_M4_HAZARD_CAP * 3 / 4) {
        for (unsigned i = 0; i < nlive; i++) {
          struct d3d11_m4_hazard *dst = hz_find(self, live[i].key, YES);
          if (dst)
            *dst = live[i];
        }
      } else {
        for (unsigned i = 0; i < nlive; i++) {
          ovf_w |= live[i].ws;
          ovf_r |= live[i].rs;
          if (live[i].gen > ovf_gen)
            ovf_gen = live[i].gen;
        }
      }
      free(live);
    } else {
      for (unsigned i = 0; i < D3D11_M4_HAZARD_CAP; i++) {
        if (hz[i].gen > sig) {
          ovf_w |= hz[i].ws;
          ovf_r |= hz[i].rs;
          if (hz[i].gen > ovf_gen)
            ovf_gen = hz[i].gen;
        }
      }
      memset(hz, 0, sizeof(hz));
      hz_count = 0;
    }
  }
  atomic_store_explicit(&hz_active, (hz_count > 0 || (ovf_w | ovf_r) != 0) ? 1u : 0u, memory_order_release);
  os_unfair_lock_unlock(&hazard_lock);
}

- (void)clearHazards {
  os_unfair_lock_lock(&hazard_lock);
  memset(hz, 0, sizeof(hz));
  hz_count = 0;
  ovf_w = ovf_r = 0;
  ovf_gen = 0;
  atomic_store_explicit(&hz_active, 0u, memory_order_release);
  os_unfair_lock_unlock(&hazard_lock);
}

- (void)forgetKey:(const void *)key {
  os_unfair_lock_lock(&hazard_lock);
  struct d3d11_m4_hazard *h = hz_count ? hz_find(self, key, NO) : NULL;
  if (h) {
    h->ws = h->rs = 0;
    h->gen = 0;
  }
  os_unfair_lock_unlock(&hazard_lock);
}

- (D3D11M4Slot *)acquireSlot {
  D3D11M4Slot *slot = nil;
  os_unfair_lock_lock(&lock);
  uint64_t signaled = recycle.signaledValue;
  atomic_store_explicit(&last_signaled, signaled, memory_order_relaxed);

  for (NSUInteger i = pool.count; i-- > 0;) {
    D3D11M4Slot *s = pool[i];
    if (s->done_value <= signaled && atomic_load_explicit(&s->active_refs, memory_order_acquire) == 0) {
      slot = [s retain];
      [pool removeObjectAtIndex:i];
      break;
    }
  }
  os_unfair_lock_unlock(&lock);
  if (slot) {
    if (slot->allocator.allocatedSize > (16u << 20)) {
      [slot->allocator release];
      slot->allocator = [device newCommandAllocator];
    } else {
      [slot->allocator reset];
    }
    [slot->extra removeAllObjects];
    if (slot->res_seen_count) {
      if (slot->res_seen_cap > 8192 && slot->res_seen_count < 1024) {
        free(slot->res_seen);
        slot->res_seen_cap = 2048;
        slot->res_seen = calloc(slot->res_seen_cap, sizeof(id));
      } else {
        memset(slot->res_seen, 0, slot->res_seen_cap * sizeof(id));
      }
      slot->res_seen_count = 0;
    }
    slot->res_pending_n = 0;
    slot->res_committed_any = NO;
    atomic_store_explicit(&slot->active_refs, 1, memory_order_relaxed);
    return [slot autorelease];
  }
  slot = [[D3D11M4Slot alloc] init];
  slot->allocator = [device newCommandAllocator];
  slot->cb = [device newCommandBuffer];
  slot->bump = nil;
  slot->bump_ptr = NULL;
  slot->bump_gpu = 0;
  slot->bump_cap = 0;
  slot->extra = [[NSMutableArray alloc] init];
  slot->cb_residency = nil;
  slot->res_seen_cap = 2048;
  slot->res_seen = calloc(slot->res_seen_cap, sizeof(id));
  slot->res_pending_cap = 512;
  slot->res_pending = malloc(slot->res_pending_cap * sizeof(id<MTLAllocation>));
  atomic_store_explicit(&slot->active_refs, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_prof_slots_new, 1, memory_order_relaxed);
  return [slot autorelease];
}

- (void)returnSlot:(D3D11M4Slot *)slot value:(uint64_t)value {
  const double now = CACurrentMediaTime();
  slot->done_value = value;
  slot->last_used_t = now;
  NSMutableArray *evict = nil;
  os_unfair_lock_lock(&lock);
  [pool addObject:slot];

  if (pool.count > D3D11_M4_WARM_SLOTS) {
    uint64_t signaled = recycle.signaledValue;
    NSUInteger keep = 0;
    for (NSUInteger i = pool.count; i-- > 0;) {
      D3D11M4Slot *s = pool[i];
      if (s->done_value > signaled || atomic_load_explicit(&s->active_refs, memory_order_acquire) != 0)
        continue;
      if (keep < D3D11_M4_WARM_SLOTS || (now - s->last_used_t) < 10.0) {
        keep++;
      } else {
        if (!evict)
          evict = [[NSMutableArray alloc] init];
        [evict addObject:s];
        [pool removeObjectAtIndex:i];
      }
    }
  }
  os_unfair_lock_unlock(&lock);
  if (evict && state && state->residency) {
    BOOL any_bump = NO;
    for (D3D11M4Slot *s in evict)
      if (s->bump) {
        any_bump = YES;
        break;
      }
    if (any_bump) {
      os_unfair_lock_lock(&state->lock);
      for (D3D11M4Slot *s in evict) {
        if (s->bump) {
          [state->residency removeAllocation:s->bump];
          d3d11_m4_res_batch_note_remove(&state->res_batch, (uint64_t)[s->bump length]);
          state_defer_release_locked(state, [s->bump retain]);
        }
      }
      atomic_store_explicit(&state->res_needs_work, 1u, memory_order_release);
      os_unfair_lock_unlock(&state->lock);
    }
  }
  [evict release];
}
@end

static void
d3d11_m4_queue_forget_raw(void *queue_raw, const void *key) {
  D3D11M4Queue *q = (D3D11M4Queue *)queue_raw;
  os_unfair_lock_lock(&q->hazard_lock);
  struct d3d11_m4_hazard *h = q->hz_count ? hz_find(q, key, NO) : NULL;
  if (h) {
    h->ws = h->rs = 0;
    h->gen = 0;
  }
  os_unfair_lock_unlock(&q->hazard_lock);
}

static const void *
tracked_root_slow(id res) {
  if (!res)
    return NULL;
  id<MTLResource> r = (id<MTLResource>)res;
  if ([r hazardTrackingMode] == MTLHazardTrackingModeUntracked || [r heap])
    return NULL;
  if ([res conformsToProtocol:@protocol(MTLTexture)]) {
    id<MTLTexture> t = (id<MTLTexture>)res;
    while ([t parentTexture])
      t = [t parentTexture];
    if ([t buffer])
      return (const void *)[t buffer];
    return (const void *)t;
  }
  return (const void *)res;
}

static MTLStages *
track_waited(struct d3d11_m4_track *t, MTLStages before) {
  for (unsigned i = 0; i < t->nw; i++)
    if (t->w[i].before == before)
      return &t->w[i].waited;
  if (t->nw == 8)
    return &t->w[7].waited;
  t->w[t->nw].before = before;
  t->w[t->nw].waited = 0;
  return &t->w[t->nw++].waited;
}

struct d3d11_event_op {
  id<MTLEvent> event;
  uint64_t value;
};

struct d3d11_present_op {
  id<MTLDrawable> drawable;
  double after;
  bool has_after;
};

@interface D3D11M4CommandBuffer : NSObject {
@public
  D3D11M4Queue *queue;
  D3D11M4Slot *slot;
  id<MTL4CommandBuffer> cb;
  size_t bump_offset;
  BOOL had_segment;
  BOOL idle_checked;
  BOOL segment_has_work;
  BOOL committed;
  BOOL open;
  BOOL slot_released;
  struct d3d11_event_op waits_inline[D3D11_M4_INLINE_OPS];
  struct d3d11_event_op *waits_buf;
  size_t waits_n, waits_cap;
  struct d3d11_event_op signals_inline[D3D11_M4_INLINE_OPS];
  struct d3d11_event_op *signals_buf;
  size_t signals_n, signals_cap;
  struct d3d11_present_op presents_inline[D3D11_M4_INLINE_OPS];
  struct d3d11_present_op *presents_buf;
  size_t presents_n, presents_cap;
  dispatch_group_t group;
  os_unfair_lock lock;
  MTLCommandBufferStatus status;
  double gpu_start, gpu_end;
  NSError *error;
  id<MTLFence> pending_resolve_fence;
  int outstanding;
}
- (instancetype)initWithQueue:(D3D11M4Queue *)q;
- (void)beginSegment;
- (void)closeSegment:(BOOL)final;
- (void)prepareEncoder;
- (MTLGPUAddress)bumpAllocate:(const void *)bytes length:(size_t)length;
@end

static inline void
event_op_push(struct d3d11_event_op **buf, size_t *n, size_t *cap, struct d3d11_event_op *inline_buf,
              id<MTLEvent> event, uint64_t value) {
  if (__builtin_expect(*n == *cap, 0)) {
    size_t ncap = (*cap) * 2;
    struct d3d11_event_op *nb = malloc(ncap * sizeof(*nb));
    if (!nb)
      return;
    memcpy(nb, *buf, (*n) * sizeof(*nb));
    if (*buf != inline_buf)
      free(*buf);
    *buf = nb;
    *cap = ncap;
  }
  (*buf)[*n].event = [event retain];
  (*buf)[*n].value = value;
  (*n)++;
}

static inline void
present_op_push(struct d3d11_present_op **buf, size_t *n, size_t *cap, struct d3d11_present_op *inline_buf,
                id<MTLDrawable> drawable, double after, bool has_after) {
  if (__builtin_expect(*n == *cap, 0)) {
    size_t ncap = (*cap) * 2;
    struct d3d11_present_op *nb = malloc(ncap * sizeof(*nb));
    if (!nb)
      return;
    memcpy(nb, *buf, (*n) * sizeof(*nb));
    if (*buf != inline_buf)
      free(*buf);
    *buf = nb;
    *cap = ncap;
  }
  (*buf)[*n].drawable = [drawable retain];
  (*buf)[*n].after = after;
  (*buf)[*n].has_after = has_after;
  (*n)++;
}

static inline BOOL
slot_meta_lookup(D3D11M4Slot *s, id res, D3D11M4ResMeta *out) {
  if (!s->meta_cache) {
    s->meta_cache = calloc(D3D11_M4_SLOT_META_CAP, sizeof(*s->meta_cache));
    if (!s->meta_cache)
      return NO;
  }
  uint64_t gen = atomic_load_explicit(&g_reg_gen, memory_order_acquire);
  unsigned idx = (unsigned)(((uintptr_t)res >> 4) ^ ((uintptr_t)res >> 12)) & (D3D11_M4_SLOT_META_CAP - 1);
  D3D11M4SlotMetaEntry *ce = &s->meta_cache[idx];
  if (__builtin_expect(ce->key == res && ce->gen == gen, 1)) {
    *out = ce->meta;
    return YES;
  }
  d3d11_m4_lookup_meta(res, NO, out);
  if (out->found && out->client_resident) {
    uint64_t gen2 = atomic_load_explicit(&g_reg_gen, memory_order_acquire);
    if (gen2 == gen) {
      ce->key = res;
      ce->gen = gen;
      ce->meta = *out;
    }
  }
  return YES;
}

static inline void
cb_use_res(D3D11M4CommandBuffer *cb, id res) {
  if (!res)
    return;
  D3D11M4Slot *s = cb->slot;
  D3D11M4ResMeta meta;
  if (!slot_meta_lookup(s, res, &meta))
    d3d11_m4_lookup_meta(res, NO, &meta);
  if (__builtin_expect(meta.found && meta.client_resident, 1)) {
    atomic_fetch_add_explicit(&g_stat_client_res_skips, 1, memory_order_relaxed);
    return;
  }
  if (!slot_res_seen_insert(s, res))
    return;
  id<MTLAllocation> root = meta.found ? d3d11_m4_lookup_residency_root_retained(res, NULL)
                                      : d3d11_m4_residency_root_slow(res);
  if (!root)
    return;
  if (root != res && !slot_res_seen_insert(s, root)) {
    [root release];
    return;
  }
  slot_res_pending_push(s, root);
}

static inline void
consume_resource_meta(D3D11M4CommandBuffer *cb, id<MTL4CommandEncoder> enc, struct d3d11_m4_track *t, id res,
                      MTLStages before, BOOL write, MTLGPUAddress *out_addr, NSUInteger *out_len,
                      uint64_t *out_tex_id) {
  if (!res) {
    if (out_addr) *out_addr = 0;
    if (out_len) *out_len = 0;
    if (out_tex_id) *out_tex_id = 0;
    return;
  }
  unsigned slot_i = (unsigned)(((uintptr_t)res >> 4) ^ ((uintptr_t)res >> 11) ^ before) & (D3D11_M4_SEEN_CAP - 1);
  if (__builtin_expect(t->seen[slot_i].res == res && t->seen[slot_i].before == before && t->seen[slot_i].write >= write, 1)) {
    if (out_addr)
      *out_addr = t->seen[slot_i].is_buffer ? t->seen[slot_i].gpu_addr : [(id<MTLBuffer>)res gpuAddress];
    if (out_len)
      *out_len = t->seen[slot_i].is_buffer ? t->seen[slot_i].buf_len : [(id<MTLBuffer>)res length];
    if (out_tex_id)
      *out_tex_id = t->seen[slot_i].is_texture ? t->seen[slot_i].tex_res_id : res_id_to_u64([(id<MTLTexture>)res gpuResourceID]);
    return;
  }
  D3D11M4ResMeta meta;
  if (!slot_meta_lookup(cb->slot, res, &meta))
    d3d11_m4_lookup_meta(res, NO, &meta);
  if (__builtin_expect(meta.found && meta.client_resident, 1)) {
    atomic_fetch_add_explicit(&g_stat_client_res_skips, 1, memory_order_relaxed);
  } else {
    D3D11M4Slot *s = cb->slot;
    if (slot_res_seen_insert(s, res)) {
      id<MTLAllocation> root = meta.found ? d3d11_m4_lookup_residency_root_retained(res, NULL)
                                          : d3d11_m4_residency_root_slow(res);
      if (root) {
        if (root != res && !slot_res_seen_insert(s, root))
          [root release];
        else
          slot_res_pending_push(s, root);
      }
    }
  }
  if (!meta.found) {
    if (out_addr || out_len) {
      meta.is_buffer = 1;
      meta.gpu_addr = [(id<MTLBuffer>)res gpuAddress];
      meta.buf_len = [(id<MTLBuffer>)res length];
    } else if (out_tex_id) {
      meta.is_texture = 1;
      meta.tex_res_id = res_id_to_u64([(id<MTLTexture>)res gpuResourceID]);
    }
  }
  t->seen[slot_i].res = res;
  t->seen[slot_i].before = before;
  t->seen[slot_i].write = write;
  t->seen[slot_i].gpu_addr = meta.gpu_addr;
  t->seen[slot_i].buf_len = meta.buf_len;
  t->seen[slot_i].tex_res_id = meta.tex_res_id;
  t->seen[slot_i].is_buffer = meta.is_buffer;
  t->seen[slot_i].is_texture = meta.is_texture;
  if (out_addr)
    *out_addr = meta.is_buffer ? meta.gpu_addr : [(id<MTLBuffer>)res gpuAddress];
  if (out_len)
    *out_len = meta.is_buffer ? meta.buf_len : [(id<MTLBuffer>)res length];
  if (out_tex_id)
    *out_tex_id = meta.is_texture ? meta.tex_res_id : res_id_to_u64([(id<MTLTexture>)res gpuResourceID]);
  if (!before)
    return;
  const void *key = meta.found ? meta.hazard_root : tracked_root_slow(res);
  if (!key)
    return;
  MTLStages needed = queue_hazard_stages(cb->queue, key, write);
  MTLStages *waited = track_waited(t, before);
  MTLStages missing = needed & ~*waited;
  if (missing) {
    [enc barrierAfterQueueStages:missing beforeStages:before visibilityOptions:MTL4VisibilityOptionDevice];
    *waited |= missing;
    g_stat_barriers++;
    if (missing == MTLStageAll || before == MTLStageAll)
      g_stat_all_barriers++;
  }
  for (unsigned i = 0; i < t->n; i++)
    if (t->a[i].key == key) {
      if (write)
        t->a[i].ws |= before;
      else
        t->a[i].rs |= before;
      return;
    }
  if (t->n < D3D11_M4_PENDING_CAP) {
    t->a[t->n].key = key;
    t->a[t->n].ws = write ? before : 0;
    t->a[t->n].rs = write ? 0 : before;
    t->n++;
  } else {
    if (write)
      t->ovf_w |= before;
    else
      t->ovf_r |= before;
  }
}

@implementation D3D11M4CommandBuffer
- (instancetype)initWithQueue:(D3D11M4Queue *)q {
  self = [super init];
  queue = [q retain];
  slot = [[q acquireSlot] retain];
  cb = [slot->cb retain];
  waits_buf = waits_inline;
  waits_cap = D3D11_M4_INLINE_OPS;
  waits_n = 0;
  signals_buf = signals_inline;
  signals_cap = D3D11_M4_INLINE_OPS;
  signals_n = 0;
  presents_buf = presents_inline;
  presents_cap = D3D11_M4_INLINE_OPS;
  presents_n = 0;
  group = dispatch_group_create();
  lock = OS_UNFAIR_LOCK_INIT;
  status = MTLCommandBufferStatusNotEnqueued;
  atomic_fetch_add(&queue->guard->open_cbs, 1);
  atomic_fetch_add_explicit(&g_stat_live_cbs, 1, memory_order_relaxed);
  [self beginSegment];
  return self;
}

- (void)dealloc {
  if (open && cb)
    [cb endCommandBuffer];
  if (!committed) {
    if (!slot_released) {
      slot_released = YES;
      d3d11_m4_slot_release_residency(slot);
    }
    [queue returnSlot:slot value:0];
    atomic_fetch_sub(&queue->guard->open_cbs, 1);
  }
  for (size_t i = 0; i < waits_n; i++)
    [waits_buf[i].event release];
  for (size_t i = 0; i < signals_n; i++)
    [signals_buf[i].event release];
  for (size_t i = 0; i < presents_n; i++)
    [presents_buf[i].drawable release];
  if (waits_buf != waits_inline)
    free(waits_buf);
  if (signals_buf != signals_inline)
    free(signals_buf);
  if (presents_buf != presents_inline)
    free(presents_buf);
  [pending_resolve_fence release];
  [error release];
  [cb release];
  [slot release];
  [queue release];
  dispatch_release(group);
  atomic_fetch_sub_explicit(&g_stat_live_cbs, 1, memory_order_release);
  [super dealloc];
}

- (void)beginSegment {
  if (had_segment) {

    [cb release];
    cb = [queue->device newCommandBuffer];
  }
  [cb beginCommandBufferWithAllocator:slot->allocator];
  open = YES;
  segment_has_work = NO;
}

- (MTLGPUAddress)bumpAllocate:(const void *)bytes length:(size_t)length {
  size_t aligned = (bump_offset + 15) & ~(size_t)15;
  if (!slot->bump) {
    size_t init_sz = (length + 65535u) & ~(size_t)65535u;
    if (init_sz < D3D11_M4_BUMP_INIT)
      init_sz = D3D11_M4_BUMP_INIT;
    if (init_sz > D3D11_M4_BUMP_MAX && length <= D3D11_M4_BUMP_MAX)
      init_sz = D3D11_M4_BUMP_MAX;
    slot->bump = [queue->device newBufferWithLength:init_sz options:MTLResourceStorageModeShared];
    slot->bump_ptr = [slot->bump contents];
    slot->bump_gpu = [slot->bump gpuAddress];
    slot->bump_cap = init_sz;
    atomic_fetch_add_explicit(&g_prof_bump_bytes, init_sz, memory_order_relaxed);
    D3D11M4State *st = queue->state;
    if (slot->bump && st && st->residency) {
      os_unfair_lock_lock(&st->lock);
      [st->residency addAllocation:slot->bump];
      d3d11_m4_res_batch_note_bump(&st->res_batch);
      atomic_store_explicit(&st->res_needs_work, 1u, memory_order_release);
      os_unfair_lock_unlock(&st->lock);
    }
  }
  if (aligned + length <= slot->bump_cap) {
    if (bump_offset == 0 && (!queue->state || !queue->state->residency))
      cb_use_res(self, slot->bump);
    memcpy(slot->bump_ptr + aligned, bytes, length);
    bump_offset = aligned + length;
    return slot->bump_gpu + aligned;
  }
  size_t size = (length + 65535u) & ~(size_t)65535u;
  size_t grow = slot->bump_cap ? slot->bump_cap * 2 : D3D11_M4_BUMP_INIT;
  if (grow > D3D11_M4_BUMP_MAX)
    grow = D3D11_M4_BUMP_MAX;
  if (size < grow)
    size = grow;
  id<MTLBuffer> extra = [queue->device newBufferWithLength:size options:MTLResourceStorageModeShared];
  atomic_fetch_add_explicit(&g_prof_bump_bytes, size, memory_order_relaxed);
  memcpy([extra contents], bytes, length);
  [slot->extra addObject:extra];
  cb_use_res(self, extra);
  [extra release];
  return [extra gpuAddress];
}

- (void)prepareEncoder {
  if (!open)
    [self beginSegment];
  if (signals_n)
    [self closeSegment:NO];
  if (!open)
    [self beginSegment];
  segment_has_work = YES;

  if (!idle_checked) {
    idle_checked = YES;
    atomic_store_explicit(&queue->last_signaled, queue->recycle.signaledValue, memory_order_relaxed);
    if (!had_segment && atomic_load(&queue->guard->inflight) == 0 && atomic_load(&queue->guard->open_cbs) == 1)
      [queue clearHazards];
  }
}

static void
d3d11_m4_write_shot_ppm(const char *dir, uint64_t seq, id<MTLBuffer> buf, MTLPixelFormat fmt,
                        uint32_t w, uint32_t h, uint32_t bpr) {
  if (!dir || !buf || !w || !h)
    return;
  char tmp_path[1024], final_path[1024];
  snprintf(tmp_path, sizeof(tmp_path), "%s/frame_%04llu.ppm.tmp", dir, (unsigned long long)seq);
  snprintf(final_path, sizeof(final_path), "%s/frame_%04llu.ppm", dir, (unsigned long long)seq);
  FILE *fp = fopen(tmp_path, "wb");
  if (!fp)
    return;
  fprintf(fp, "P6\n%u %u\n255\n", w, h);
  const uint8_t *src = (const uint8_t *)[buf contents];
  uint8_t *row = malloc((size_t)w * 3);
  if (row) {
    for (uint32_t y = 0; y < h; y++) {
      const uint8_t *p = src + (size_t)y * bpr;
      if (fmt == MTLPixelFormatBGRA8Unorm || fmt == MTLPixelFormatBGRA8Unorm_sRGB) {
        for (uint32_t x = 0; x < w; x++) {
          row[x * 3 + 0] = p[x * 4 + 2];
          row[x * 3 + 1] = p[x * 4 + 1];
          row[x * 3 + 2] = p[x * 4 + 0];
        }
      } else if (fmt == MTLPixelFormatRGB10A2Unorm) {
        const uint32_t *u = (const uint32_t *)p;
        for (uint32_t x = 0; x < w; x++) {
          uint32_t v = u[x];
          row[x * 3 + 0] = (uint8_t)((v & 0x3ffu) >> 2);
          row[x * 3 + 1] = (uint8_t)(((v >> 10) & 0x3ffu) >> 2);
          row[x * 3 + 2] = (uint8_t)(((v >> 20) & 0x3ffu) >> 2);
        }
      } else if (fmt == MTLPixelFormatBGR10A2Unorm) {
        const uint32_t *u = (const uint32_t *)p;
        for (uint32_t x = 0; x < w; x++) {
          uint32_t v = u[x];
          row[x * 3 + 2] = (uint8_t)((v & 0x3ffu) >> 2);
          row[x * 3 + 1] = (uint8_t)(((v >> 10) & 0x3ffu) >> 2);
          row[x * 3 + 0] = (uint8_t)(((v >> 20) & 0x3ffu) >> 2);
        }
      } else if (fmt == MTLPixelFormatRGBA16Float) {
        const _Float16 *hf = (const _Float16 *)p;
        for (uint32_t x = 0; x < w; x++) {
          for (int c = 0; c < 3; c++) {
            float fv = (float)hf[x * 4 + c];
            if (fv < 0.0f) fv = 0.0f;
            if (fv > 1.0f) fv = 1.0f;
            float s = fv <= 0.0031308f ? fv * 12.92f : 1.055f * powf(fv, 1.0f / 2.4f) - 0.055f;
            int iv = (int)(s * 255.0f + 0.5f);
            row[x * 3 + c] = (uint8_t)(iv < 0 ? 0 : (iv > 255 ? 255 : iv));
          }
        }
      } else {
        for (uint32_t x = 0; x < w; x++) {
          row[x * 3 + 0] = p[x * 4 + 0];
          row[x * 3 + 1] = p[x * 4 + 1];
          row[x * 3 + 2] = p[x * 4 + 2];
        }
      }
      fwrite(row, 1, (size_t)w * 3, fp);
    }
    free(row);
  }
  fclose(fp);
  rename(tmp_path, final_path);
}

- (void)closeSegment:(BOOL)final {
  if (!open)
    return;
  tessera_qos_promote_thread("d3d11-submit");

  struct d3d11_post_pending {
    D3D11M4PostEntry *entry;
    id<MTLTexture> snap;
    id<MTLDrawable> drawable;
    CAMetalLayer *layer;
    TesseraColorSpace cs;
    CGSize orig_size;
  };
  struct d3d11_post_pending post_ops[4];
  unsigned post_count = 0;
  BOOL post_handled[4] = {NO, NO, NO, NO};
  if (final && presents_n > 0 && d3d11_m4_post_wanted()) {
    size_t n = presents_n < 4 ? presents_n : 4;
    for (size_t i = 0; i < n; i++) {
      struct d3d11_present_op op = presents_buf[i];
      if (![op.drawable conformsToProtocol:@protocol(CAMetalDrawable)])
        continue;
      id<CAMetalDrawable> cd = (id<CAMetalDrawable>)op.drawable;
      CAMetalLayer *layer = cd.layer;
      id<MTLTexture> dtex = cd.texture;
      if (!layer || !dtex || layer.framebufferOnly)
        continue;
      D3D11M4PostEntry *entry = d3d11_m4_post_entry_for(queue->device, layer);
      if (!entry || !entry->post)
        continue;
      unsigned slot_i = entry->snap_idx++ % 3u;
      if (!entry->snap[slot_i] || entry->snap[slot_i].width != dtex.width ||
          entry->snap[slot_i].height != dtex.height ||
          entry->snap[slot_i].pixelFormat != dtex.pixelFormat) {
        [entry->snap[slot_i] release];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:dtex.pixelFormat
                                                                                      width:dtex.width
                                                                                     height:dtex.height
                                                                                  mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        entry->snap[slot_i] = [queue->device newTextureWithDescriptor:td];
      }
      id<MTLTexture> snap = entry->snap[slot_i];
      if (!snap)
        continue;
      cb_use_res(self, snap);
      cb_use_res(self, dtex);
      id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
      [ce barrierAfterQueueStages:MTLStageFragment | MTLStageDispatch | MTLStageBlit
                      beforeStages:MTLStageBlit
                 visibilityOptions:MTL4VisibilityOptionDevice];
      [ce copyFromTexture:dtex
              sourceSlice:0
              sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(dtex.width, dtex.height, 1)
                toTexture:snap
         destinationSlice:0
         destinationLevel:0
        destinationOrigin:MTLOriginMake(0, 0, 0)];
      [ce endEncoding];

      TesseraColorSpace cs = (dtex.pixelFormat == MTLPixelFormatRGBA16Float) ? TESSERA_CS_SCRGB_LINEAR
                           : ((dtex.pixelFormat == MTLPixelFormatRGB10A2Unorm || dtex.pixelFormat == MTLPixelFormatBGR10A2Unorm) && layer.wantsExtendedDynamicRangeContent)
                                 ? TESSERA_CS_HDR10_PQ
                                 : TESSERA_CS_SDR_SRGB;
      post_ops[post_count].entry = [entry retain];
      post_ops[post_count].snap = [snap retain];
      post_ops[post_count].drawable = op.drawable;
      post_ops[post_count].layer = [layer retain];
      post_ops[post_count].cs = cs;
      post_ops[post_count].orig_size = layer.drawableSize;
      post_count++;
      post_handled[i] = YES;
    }
  }

  if (__builtin_expect(final && presents_n > 0 && m4_taa_enabled(), 0))
    m4_taa_on_frame_present();

  if (__builtin_expect(final && presents_n > 0 && m4_physx_fog_enabled(), 0)) {
    id<MTLDrawable> dr = presents_buf[0].drawable;
    if ([dr conformsToProtocol:@protocol(CAMetalDrawable)]) {
      id<MTLTexture> dtex = ((id<CAMetalDrawable>)dr).texture;
      if (dtex && dtex.width > 0 && dtex.height > 0)
        m4_physx_fog_apply(queue->device, cb, dtex, (M4PhysxFogUseResFn)cb_use_res, self);
    }
  }

  id<MTLBuffer> diag_buf = nil;
  MTLPixelFormat diag_fmt = MTLPixelFormatInvalid;
  uint32_t diag_w = 0, diag_h = 0, diag_bpr = 0;
  char diag_shot_path[1200] = {0};
  if (__builtin_expect(final && presents_n > 0 && m4_diag_enabled(), 0)) {
    id<MTLDrawable> dr = presents_buf[0].drawable;
    if ([dr conformsToProtocol:@protocol(CAMetalDrawable)]) {
      id<MTLTexture> dtex = ((id<CAMetalDrawable>)dr).texture;
      if (dtex && dtex.width > 0 && dtex.height > 0) {
        M4DiagCounters dc = {
          atomic_load_explicit(&g_stat_cb_res_commits, memory_order_relaxed),
          atomic_load_explicit(&g_stat_global_res_commits, memory_order_relaxed),
          atomic_load_explicit(&g_stat_cb_res_allocs, memory_order_relaxed),
          atomic_load_explicit(&g_stat_client_res_skips, memory_order_relaxed),
          atomic_load_explicit(&g_stat_barriers, memory_order_relaxed),
        };
        m4_diag_on_present(queue->device, (uint32_t)dtex.width, (uint32_t)dtex.height, &dc,
                           diag_shot_path, sizeof(diag_shot_path));
        if (diag_shot_path[0]) {
          uint32_t bpp = (dtex.pixelFormat == MTLPixelFormatRGBA16Float) ? 8u : 4u;
          diag_w = (uint32_t)dtex.width;
          diag_h = (uint32_t)dtex.height;
          diag_fmt = dtex.pixelFormat;
          diag_bpr = (diag_w * bpp + 255u) & ~255u;
          diag_buf = [queue->device newBufferWithLength:(NSUInteger)diag_bpr * diag_h options:MTLResourceStorageModeShared];
          if (diag_buf) {
            cb_use_res(self, diag_buf);
            cb_use_res(self, dtex);
            id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce barrierAfterQueueStages:MTLStageFragment | MTLStageDispatch | MTLStageBlit
                            beforeStages:MTLStageBlit
                       visibilityOptions:MTL4VisibilityOptionDevice];
            [ce copyFromTexture:dtex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                     sourceSize:MTLSizeMake(diag_w, diag_h, 1) toBuffer:diag_buf destinationOffset:0
            destinationBytesPerRow:diag_bpr destinationBytesPerImage:(NSUInteger)diag_bpr * diag_h];
            [ce endEncoding];
          }
        }
        m4_diag_draw_osd(queue->device, cb, dtex);
      }
    }
  }

  static const char *shot_dir = NULL;
  static int shot_dir_inited = 0;
  static _Atomic uint64_t shot_seq = 0;
  if (__builtin_expect(!shot_dir_inited, 0)) {
    shot_dir = getenv("TESSERA_D3D11_SHOT_DIR");
    if (shot_dir && !shot_dir[0])
      shot_dir = NULL;
    shot_dir_inited = 1;
  }
  id<MTLBuffer> shot_buf = nil;
  MTLPixelFormat shot_fmt = MTLPixelFormatInvalid;
  uint32_t shot_w = 0, shot_h = 0, shot_bpr = 0;
  if (__builtin_expect(final && presents_n > 0 && shot_dir != NULL, 0)) {
    char trig[1024];
    snprintf(trig, sizeof(trig), "%s/shot", shot_dir);
    if (access(trig, F_OK) == 0) {
      unlink(trig);
      id<MTLDrawable> dr = presents_buf[0].drawable;
      if ([dr conformsToProtocol:@protocol(CAMetalDrawable)]) {
        id<MTLTexture> dtex = ((id<CAMetalDrawable>)dr).texture;
        if (dtex && dtex.width > 0 && dtex.height > 0) {
          uint32_t bpp = (dtex.pixelFormat == MTLPixelFormatRGBA16Float) ? 8u : 4u;
          shot_w = (uint32_t)dtex.width;
          shot_h = (uint32_t)dtex.height;
          shot_fmt = dtex.pixelFormat;
          shot_bpr = (shot_w * bpp + 255u) & ~255u;
          shot_buf = [queue->device newBufferWithLength:(NSUInteger)shot_bpr * shot_h options:MTLResourceStorageModeShared];
          if (shot_buf) {
            cb_use_res(self, shot_buf);
            cb_use_res(self, dtex);
            id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce barrierAfterQueueStages:MTLStageFragment | MTLStageDispatch | MTLStageBlit
                            beforeStages:MTLStageBlit
                       visibilityOptions:MTL4VisibilityOptionDevice];
            [ce copyFromTexture:dtex
                    sourceSlice:0
                    sourceLevel:0
                   sourceOrigin:MTLOriginMake(0, 0, 0)
                     sourceSize:MTLSizeMake(shot_w, shot_h, 1)
                       toBuffer:shot_buf
              destinationOffset:0
         destinationBytesPerRow:shot_bpr
       destinationBytesPerImage:(NSUInteger)shot_bpr * shot_h];
            [ce endEncoding];
          }
        }
      }
    }
  }

  static int prof_on = -1;
  if (__builtin_expect(prof_on < 0, 0)) {
    const char *pv = getenv("TESSERA_D3D11_PROFILE");
    prof_on = (pv && pv[0] == '1') ? 1 : 0;
  }
  const double t_commit0 = prof_on ? CACurrentMediaTime() : 0.0;

  if (final && presents_n > 0) {
    for (size_t i = 0; i < presents_n; i++) {
      id<MTLDrawable> dr = presents_buf[i].drawable;
      if ([dr conformsToProtocol:@protocol(CAMetalDrawable)]) {
        id<CAMetalDrawable> cd = (id<CAMetalDrawable>)dr;
        d3d11_m4_note_layer_drawable(cd.layer, cd);
      }
    }
  }
  if (final || slot->res_pending_n > 0)
    d3d11_m4_commit_global_residency(queue->state, NO);
  if (slot->res_pending_n > 0 && queue->state && queue->state->residency) {
    id *pruned = NULL;
    size_t pruned_n = 0;
    os_unfair_lock_lock(&g_lock);
    size_t keep = 0;
    for (size_t i = 0; i < slot->res_pending_n; i++) {
      id<MTLAllocation> a = slot->res_pending[i];
      D3D11M4RegEntry *e = reg_find_locked(a);
      D3D11M4RegEntry *re = (e && e->parent) ? reg_find_locked(e->parent) : e;
      if (re && (re->in_global_res == 3u || re->in_global_res == 4u || re->client_res_refs > 0)) {
        if (!pruned)
          pruned = malloc(slot->res_pending_n * sizeof(id));
        if (pruned)
          pruned[pruned_n++] = a;
        else
          slot->res_pending[keep++] = a;
      } else {
        slot->res_pending[keep++] = a;
      }
    }
    slot->res_pending_n = keep;
    os_unfair_lock_unlock(&g_lock);
    for (size_t i = 0; i < pruned_n; i++)
      [pruned[i] release];
    free(pruned);
  }
  if (slot->res_pending_n > 0) {
    if (!slot->cb_residency) {
      MTLResidencySetDescriptor *rd = [[MTLResidencySetDescriptor alloc] init];
      rd.initialCapacity = slot->res_pending_n > 64 ? slot->res_pending_n : 64;
      NSError *err = nil;
      slot->cb_residency = [queue->device newResidencySetWithDescriptor:rd error:&err];
      [rd release];
    }
    [slot->cb_residency addAllocations:slot->res_pending count:slot->res_pending_n];
    [slot->cb_residency commit];
    atomic_fetch_add_explicit(&g_stat_cb_res_commits, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_stat_cb_res_allocs, slot->res_pending_n, memory_order_relaxed);
    for (size_t i = 0; i < slot->res_pending_n; i++)
      [slot->res_pending[i] release];
    slot->res_pending_n = 0;
    slot->res_committed_any = YES;
  }
  if (slot->res_committed_any && slot->cb_residency)
    [cb useResidencySet:slot->cb_residency];
  if (pending_resolve_fence) {
    [pending_resolve_fence release];
    pending_resolve_fence = nil;
  }
  [cb endCommandBuffer];
  open = NO;

  for (size_t i = 0; i < waits_n; i++) {
    [queue->queue waitForEvent:waits_buf[i].event value:waits_buf[i].value];
    [waits_buf[i].event release];
  }
  waits_n = 0;
  if (final) {
    for (size_t i = 0; i < presents_n; i++)
      [queue->queue waitForDrawable:presents_buf[i].drawable];
  }

  MTL4CommitOptions *opts = [[MTL4CommitOptions alloc] init];
  dispatch_group_enter(group);
  os_unfair_lock_lock(&lock);
  outstanding++;
  os_unfair_lock_unlock(&lock);
  atomic_fetch_add(&queue->guard->inflight, 1);
  had_segment = YES;
  D3D11M4CommandBuffer *me = [self retain];
  [opts addFeedbackHandler:^(id<MTL4CommitFeedback> fb) {
    atomic_fetch_sub(&me->queue->guard->inflight, 1);
    D3D11M4Slot *done_slot = nil;
    os_unfair_lock_lock(&me->lock);
    if (fb.error) {
      [me->error release];
      me->error = [fb.error retain];
      me->status = MTLCommandBufferStatusError;
    } else if (me->status != MTLCommandBufferStatusError) {
      me->status = MTLCommandBufferStatusCompleted;
    }
    if (me->gpu_start == 0 || fb.GPUStartTime < me->gpu_start)
      me->gpu_start = fb.GPUStartTime;
    if (fb.GPUEndTime > me->gpu_end)
      me->gpu_end = fb.GPUEndTime;
    me->outstanding--;
    if (me->committed && me->outstanding == 0 && !me->slot_released) {
      me->slot_released = YES;
      done_slot = [me->slot retain];
    }
    os_unfair_lock_unlock(&me->lock);
    if (done_slot) {
      d3d11_m4_slot_release_residency(done_slot);
      [done_slot release];
    }
    dispatch_group_t grp = me->group;
    dispatch_retain(grp);
    [me release];
    dispatch_group_leave(grp);
    dispatch_release(grp);
  }];
  if (queue->state && atomic_load_explicit(&queue->state->res_committing, memory_order_acquire) != 0u) {
    os_unfair_lock_lock(&queue->state->lock);
    os_unfair_lock_unlock(&queue->state->lock);
  }
  id<MTL4CommandBuffer> bufs[1] = {cb};
  [queue->queue commit:bufs count:1 options:opts];
  d3d11_m4_idle_residency_note_submit(queue->state->idle_hb);
  [opts release];
  if (final) {
    [cb release];
    cb = nil;
  }

  if (final) {
    for (size_t i = 0; i < presents_n; i++) {
      if (i < 4 && post_handled[i])
        continue;
      struct d3d11_present_op op = presents_buf[i];
      [queue->queue signalDrawable:op.drawable];
      if (op.has_after)
        [op.drawable presentAfterMinimumDuration:op.after];
      else
        [op.drawable present];
      if ([op.drawable conformsToProtocol:@protocol(CAMetalDrawable)]) {
        id<CAMetalDrawable> cd = (id<CAMetalDrawable>)op.drawable;
        id<MTLTexture> dtex = cd.texture;
        CAMetalLayer *layer = cd.layer;
        TesseraColorSpace cs = (dtex && dtex.pixelFormat == MTLPixelFormatRGBA16Float) ? TESSERA_CS_SCRGB_LINEAR
                             : (dtex && (dtex.pixelFormat == MTLPixelFormatRGB10A2Unorm || dtex.pixelFormat == MTLPixelFormatBGR10A2Unorm) && layer && layer.wantsExtendedDynamicRangeContent)
                                   ? TESSERA_CS_HDR10_PQ
                                   : TESSERA_CS_SDR_SRGB;
        tessera_post_hud_tick_simple("D3D11", "Metal 4", cs);
      }
      [op.drawable release];
    }
    presents_n = 0;
  }
  for (size_t i = 0; i < signals_n; i++) {
    [queue->queue signalEvent:signals_buf[i].event value:signals_buf[i].value];
    [signals_buf[i].event release];
  }
  signals_n = 0;

  if (final) {
    uint64_t value = atomic_fetch_add(&queue->guard->next_value, 1) + 1;
    [queue->queue signalEvent:queue->recycle value:value];
    [queue returnSlot:slot value:value];
    D3D11M4Slot *done_slot = nil;
    os_unfair_lock_lock(&lock);
    committed = YES;
    atomic_fetch_sub(&queue->guard->open_cbs, 1);
    if (status == MTLCommandBufferStatusNotEnqueued)
      status = MTLCommandBufferStatusCommitted;
    if (outstanding == 0 && !slot_released) {
      slot_released = YES;
      done_slot = [slot retain];
    }
    os_unfair_lock_unlock(&lock);
    if (done_slot) {
      d3d11_m4_slot_release_residency(done_slot);
      [done_slot release];
    }

    if (diag_buf) {
      id<MTLBuffer> db = diag_buf;
      dispatch_group_t dg = group;
      dispatch_retain(dg);
      NSString *dp = [[NSString stringWithUTF8String:diag_shot_path] retain];
      MTLPixelFormat df = diag_fmt;
      uint32_t dw = diag_w, dh = diag_h, dbpr = diag_bpr;
      const char *ec_env = getenv("D3D12MTL_ECORE_HOUSEKEEPING");
      qos_class_t io_qos = (ec_env && ec_env[0] == '0') ? QOS_CLASS_UTILITY : QOS_CLASS_BACKGROUND;
      dispatch_async(dispatch_get_global_queue(io_qos, 0), ^{
        dispatch_group_wait(dg, DISPATCH_TIME_FOREVER);
        m4_diag_write_png_from_buf([dp UTF8String], db, df, dw, dh, dbpr);
        [dp release];
        [db release];
        dispatch_release(dg);
      });
    }
    if (shot_buf) {
      dispatch_group_wait(group, DISPATCH_TIME_FOREVER);
      uint64_t seq = atomic_fetch_add_explicit(&shot_seq, 1, memory_order_relaxed) + 1;
      d3d11_m4_write_shot_ppm(shot_dir, seq, shot_buf, shot_fmt, shot_w, shot_h, shot_bpr);
      [shot_buf release];
    }

    if (post_count > 0) {

      for (unsigned i = 0; i < post_count; i++) {

        [post_ops[i].drawable release];
        tessera_post_wait_event(post_ops[i].entry->post, queue->recycle, value);
        tessera_post_present(post_ops[i].entry->post, post_ops[i].snap, nil, post_ops[i].cs, NULL);
        CGSize cur = post_ops[i].layer.drawableSize;
        if (cur.width != post_ops[i].orig_size.width || cur.height != post_ops[i].orig_size.height)
          post_ops[i].layer.drawableSize = post_ops[i].orig_size;
        [post_ops[i].snap release];
        [post_ops[i].layer release];
        [post_ops[i].entry release];
      }
    }

    if (__builtin_expect(prof_on, 0)) {
      const double now = CACurrentMediaTime();
      atomic_fetch_add_explicit(&g_prof_cbs, 1, memory_order_relaxed);
      atomic_fetch_add_explicit(&g_prof_commit_ns, (uint64_t)((now - t_commit0) * 1e9), memory_order_relaxed);
      static os_unfair_lock prof_lock = OS_UNFAIR_LOCK_INIT;
      static double prof_last = 0.0;
      static uint64_t prev_bars = 0, prev_res_commits = 0, prev_global_commits = 0, prev_res_allocs = 0, prev_res_skips = 0;
      if (os_unfair_lock_trylock(&prof_lock)) {
        if (prof_last == 0.0) {
          prof_last = now;
        } else if (now - prof_last >= 5.0) {
          uint64_t cbs = atomic_exchange_explicit(&g_prof_cbs, 0, memory_order_relaxed);
          uint64_t snew = atomic_exchange_explicit(&g_prof_slots_new, 0, memory_order_relaxed);
          uint64_t bbytes = atomic_exchange_explicit(&g_prof_bump_bytes, 0, memory_order_relaxed);
          uint64_t cns = atomic_exchange_explicit(&g_prof_commit_ns, 0, memory_order_relaxed);
          uint64_t bars = g_stat_barriers;
          uint64_t rc = atomic_load_explicit(&g_stat_cb_res_commits, memory_order_relaxed);
          uint64_t grc = atomic_load_explicit(&g_stat_global_res_commits, memory_order_relaxed);
          uint64_t ra = atomic_load_explicit(&g_stat_cb_res_allocs, memory_order_relaxed);
          uint64_t rs = atomic_load_explicit(&g_stat_client_res_skips, memory_order_relaxed);
          fprintf(stderr,
                  "d3d11-m4 profile (%.1fs): cbs=%llu slots_new=%llu bump_kb=%llu cb_res_commits=%llu "
                  "global_res_commits=%llu cb_res_allocs=%llu client_res_skips=%llu barriers=%llu commit_us=%.1f/cb\n",
                  now - prof_last, (unsigned long long)cbs, (unsigned long long)snew,
                  (unsigned long long)(bbytes >> 10), (unsigned long long)(rc - prev_res_commits),
                  (unsigned long long)(grc - prev_global_commits), (unsigned long long)(ra - prev_res_allocs),
                  (unsigned long long)(rs - prev_res_skips), (unsigned long long)(bars - prev_bars),
                  cbs ? (double)cns / (1000.0 * (double)cbs) : 0.0);
          prev_bars = bars;
          prev_res_commits = rc;
          prev_global_commits = grc;
          prev_res_allocs = ra;
          prev_res_skips = rs;
          prof_last = now;
        }
        os_unfair_lock_unlock(&prof_lock);
      }
    }
  }
}
@end

bool
d3d11_m4_is_queue(id obj) {
  return [obj isKindOfClass:[D3D11M4Queue class]];
}

bool
d3d11_m4_is_cmdbuf(id obj) {
  return [obj isKindOfClass:[D3D11M4CommandBuffer class]];
}

id
d3d11_m4_new_queue(id<MTLDevice> device) {
  tessera_qos_enable();
  tessera_qos_promote_thread("d3d11-init");
  D3D11M4State *state = d3d11_m4_state(device);
  D3D11M4Queue *q = [[D3D11M4Queue alloc] init];
  q->device = [device retain];
  q->state = [state retain];
  q->queue = [device newMTL4CommandQueue];
  if (state->residency)
    [q->queue addResidencySet:state->residency];
  q->recycle = [device newSharedEvent];
  q->guard = d3d11_m4_queue_guard_create(q, d3d11_m4_queue_forget_raw, q->recycle);
  q->lock = OS_UNFAIR_LOCK_INIT;
  q->hazard_lock = OS_UNFAIR_LOCK_INIT;
  q->pool = [[NSMutableArray alloc] init];
  id<MTLResidencySet> lrs_copy[16];
  unsigned lrs_n = 0;
  os_unfair_lock_lock(&state->lock);
  if (state->nqueues < 64) {
    state->queue_guards[state->nqueues] = d3d11_m4_queue_guard_retain(q->guard);
    state->active_queues[state->nqueues] = q->queue;
    state->nqueues++;
  }
  for (unsigned i = 0; i < state->layer_res_n && lrs_n < 16; i++)
    lrs_copy[lrs_n++] = [state->layer_res[i] retain];
  os_unfair_lock_unlock(&state->lock);
  for (unsigned i = 0; i < lrs_n; i++) {
    [q->queue addResidencySet:lrs_copy[i]];
    [lrs_copy[i] release];
  }
  return q;
}

void
d3d11_m4_queue_add_residency_set(id queue, id set) {
  [((D3D11M4Queue *)queue)->queue addResidencySet:(id<MTLResidencySet>)set];
  if (!set)
    return;
  os_unfair_lock_lock(&g_lock);
  D3D11M4ClientResSet *cs = client_res_set_find_locked(set, YES);
  if (cs && !cs->on_queue) {
    cs->on_queue = YES;
    if (cs->committed.count) {
      for (size_t i = 0; i < cs->committed.cap; i++) {
        void *k = cs->committed.keys[i];
        if (k && k != D3D11_M4_PTR_TOMB)
          client_res_bump_locked(k, +1);
      }
    }
  }
  os_unfair_lock_unlock(&g_lock);
}

id
d3d11_m4_queue_command_buffer(id queue) {

  return [[[D3D11M4CommandBuffer alloc] initWithQueue:(D3D11M4Queue *)queue] autorelease];
}

void
d3d11_m4_cb_commit(id obj) {
  D3D11M4CommandBuffer *c = (D3D11M4CommandBuffer *)obj;
  [c closeSegment:YES];
}

void
d3d11_m4_cb_wait_until_completed(id obj) {
  D3D11M4CommandBuffer *c = (D3D11M4CommandBuffer *)obj;
  dispatch_group_wait(c->group, DISPATCH_TIME_FOREVER);
}

uint64_t
d3d11_m4_cb_status(id obj) {
  D3D11M4CommandBuffer *c = (D3D11M4CommandBuffer *)obj;
  os_unfair_lock_lock(&c->lock);
  uint64_t s = c->status;
  os_unfair_lock_unlock(&c->lock);
  return s;
}

id
d3d11_m4_cb_error(id obj) {
  D3D11M4CommandBuffer *c = (D3D11M4CommandBuffer *)obj;
  os_unfair_lock_lock(&c->lock);
  NSError *e = [c->error retain];
  os_unfair_lock_unlock(&c->lock);
  return [e autorelease];
}

uint64_t
d3d11_m4_cb_property(id obj, uint64_t which) {
  D3D11M4CommandBuffer *c = (D3D11M4CommandBuffer *)obj;
  double ns = 1000000000;
  switch (which) {
  case WMTCommandBufferPropertyGPUStartTime:
  case WMTCommandBufferPropertyKernelStartTime:
    return (uint64_t)(c->gpu_start * ns);
  case WMTCommandBufferPropertyGPUEndTime:
  case WMTCommandBufferPropertyKernelEndTime:
    return (uint64_t)(c->gpu_end * ns);
  }
  return 0;
}

void
d3d11_m4_cb_encode_signal(id obj, id event, uint64_t value) {
  D3D11M4CommandBuffer *c = (D3D11M4CommandBuffer *)obj;
  event_op_push(&c->signals_buf, &c->signals_n, &c->signals_cap, c->signals_inline, (id<MTLEvent>)event, value);
}

void
d3d11_m4_cb_encode_wait(id obj, id event, uint64_t value) {
  D3D11M4CommandBuffer *c = (D3D11M4CommandBuffer *)obj;
  if (c->segment_has_work)
    [c closeSegment:NO];
  if (!c->open)
    [c beginSegment];
  event_op_push(&c->waits_buf, &c->waits_n, &c->waits_cap, c->waits_inline, (id<MTLEvent>)event, value);
}

void
d3d11_m4_cb_present(id obj, id drawable, double after, bool has_after) {
  D3D11M4CommandBuffer *c = (D3D11M4CommandBuffer *)obj;
  present_op_push(&c->presents_buf, &c->presents_n, &c->presents_cap, c->presents_inline, (id<MTLDrawable>)drawable, after,
                  has_after);
}

static inline MTLStages
render_stages_to_mtl(uint32_t s) {
  MTLStages r = 0;
  if (s & WMTRenderStageVertex)
    r |= MTLStageVertex;
  if (s & WMTRenderStageFragment)
    r |= MTLStageFragment;
  if (s & WMTRenderStageTile)
    r |= MTLStageTile;
  if (s & WMTRenderStageObject)
    r |= MTLStageObject;
  if (s & WMTRenderStageMesh)
    r |= MTLStageMesh;
  return r;
}

static id<MTL4ArgumentTable>
make_table(id<MTLDevice> device, NSUInteger buffers, NSUInteger textures) {
  MTL4ArgumentTableDescriptor *d = [[MTL4ArgumentTableDescriptor alloc] init];
  d.maxBufferBindCount = buffers;
  d.maxTextureBindCount = textures;
  d.maxSamplerStateBindCount = 16;
  NSError *err = nil;
  id<MTL4ArgumentTable> t = [device newArgumentTableWithDescriptor:d error:&err];
  [d release];
  return t;
}

static inline MTLResourceID
resource_id(id<MTLTexture> t) {
  if (t)
    return [t gpuResourceID];
  MTLResourceID zero = {0};
  return zero;
}

@interface D3D11M4RenderEncoder : NSObject {
@public
  D3D11M4CommandBuffer *cb;
  id<MTL4RenderCommandEncoder> enc;
  MTLGPUAddress vtx_base[32], frag_base[32], obj_base[32], mesh_base[32];
  MTLGPUAddress vtx_addr[32], frag_addr[32];
  uint32_t vtx_valid, frag_valid;
  uint64_t frag_tex_id[128];
  uint64_t frag_tex_valid[2];
  id cur_pso, cur_dsso;
  uint32_t cur_stencil_ref;
  BOOL has_stencil_ref;
  struct {
    uint8_t valid;
    uint32_t fill, cull, clip, wind;
    float bias, slope, clamp;
  } cur_rast;
  BOOL obj_bound, mesh_bound;
  struct d3d11_m4_track trk;
  M4TaaPassState taa_st;
  M4TaaJob taa_job;
  BOOL taa_pending;
}
@end

@implementation D3D11M4RenderEncoder
- (void)dealloc {
  if (taa_pending) {
    m4_taa_release_job(&taa_job);
    taa_pending = NO;
  }
  [enc release];
  [cb release];
  atomic_fetch_sub_explicit(&g_stat_live_encoders, 1, memory_order_release);
  [super dealloc];
}
- (void)setLabel:(NSString *)label {
  enc.label = label;
}
@end

static void
rp_color(MTL4RenderPassDescriptor *rpd, D3D11M4CommandBuffer *cb, unsigned i, const struct WMTColorAttachmentInfo *c) {
  MTLRenderPassColorAttachmentDescriptor *a = rpd.colorAttachments[i];
  a.clearColor = MTLClearColorMake(c->clear_color.r, c->clear_color.g, c->clear_color.b, c->clear_color.a);
  a.level = c->level;
  a.slice = c->slice;
  a.depthPlane = c->depth_plane;
  a.texture = (id<MTLTexture>)c->texture;
  a.loadAction = (MTLLoadAction)c->load_action;
  a.storeAction = (MTLStoreAction)c->store_action;
  a.resolveTexture = (id<MTLTexture>)c->resolve_texture;
  a.resolveLevel = c->resolve_level;
  a.resolveSlice = c->resolve_slice;
  a.resolveDepthPlane = c->resolve_depth_plane;
  cb_use_res(cb, (id)c->texture);
  cb_use_res(cb, (id)c->resolve_texture);
}

static inline void
render_consume(D3D11M4RenderEncoder *e, id res, MTLStages before, BOOL write) {
  consume_resource_meta(e->cb, (id<MTL4CommandEncoder>)e->enc, &e->trk, res, before, write, NULL, NULL, NULL);
}

static inline void
render_set_vtx_addr(D3D11M4RenderEncoder *e, id<MTL4ArgumentTable> tbl, unsigned idx, MTLGPUAddress addr) {
  if (__builtin_expect(idx < 32, 1)) {
    uint32_t bit = 1u << idx;
    if ((e->vtx_valid & bit) && e->vtx_addr[idx] == addr)
      return;
    e->vtx_valid |= bit;
    e->vtx_addr[idx] = addr;
  }
  [tbl setAddress:addr atIndex:idx];
}

static inline void
render_set_frag_addr(D3D11M4RenderEncoder *e, id<MTL4ArgumentTable> tbl, unsigned idx, MTLGPUAddress addr) {
  if (__builtin_expect(idx < 32, 1)) {
    uint32_t bit = 1u << idx;
    if ((e->frag_valid & bit) && e->frag_addr[idx] == addr)
      return;
    e->frag_valid |= bit;
    e->frag_addr[idx] = addr;
  }
  [tbl setAddress:addr atIndex:idx];
}

static inline void
render_set_frag_tex(D3D11M4RenderEncoder *e, id<MTL4ArgumentTable> tbl, unsigned idx, uint64_t rid_u64) {
  if (__builtin_expect(idx < 128, 1)) {
    uint64_t bit = 1ull << (idx & 63);
    if ((e->frag_tex_valid[idx >> 6] & bit) && e->frag_tex_id[idx] == rid_u64)
      return;
    e->frag_tex_valid[idx >> 6] |= bit;
    e->frag_tex_id[idx] = rid_u64;
  }
  [tbl setTexture:u64_to_res_id(rid_u64) atIndex:idx];
}

static void
render_attachment(D3D11M4RenderEncoder *e, id tex, id resolve, enum WMTLoadAction load, enum WMTStoreAction store) {

  const MTLStages pass = MTLStageFragment;
  if (tex) {
    if (load == WMTLoadActionLoad)
      render_consume(e, tex, pass, NO);
    if (store != WMTStoreActionDontCare || load == WMTLoadActionClear)
      render_consume(e, tex, pass, YES);
  }
  if (resolve)
    render_consume(e, resolve, pass, YES);
}

id
d3d11_m4_cb_render_encoder(id obj, const struct WMTRenderPassInfo *info) {
  D3D11M4CommandBuffer *cb = (D3D11M4CommandBuffer *)obj;
  [cb prepareEncoder];
  MTL4RenderPassDescriptor *rpd = [[MTL4RenderPassDescriptor alloc] init];
  for (unsigned i = 0; i < 8; i++)
    rp_color(rpd, cb, i, &info->colors[i]);
  if (info->depth.texture) {
    MTLRenderPassDepthAttachmentDescriptor *d = rpd.depthAttachment;
    d.clearDepth = info->depth.clear_depth;
    d.depthPlane = info->depth.depth_plane;
    d.level = info->depth.level;
    d.slice = info->depth.slice;
    d.texture = (id<MTLTexture>)info->depth.texture;
    d.loadAction = (MTLLoadAction)info->depth.load_action;
    d.storeAction = (MTLStoreAction)info->depth.store_action;
    cb_use_res(cb, (id)info->depth.texture);
    m4_physx_fog_track_depth((id<MTLTexture>)info->depth.texture, (MTLStoreAction)info->depth.store_action);
    m4_taa_track_depth((id<MTLTexture>)info->depth.texture, (MTLStoreAction)info->depth.store_action);
  }
  if (info->stencil.texture) {
    MTLRenderPassStencilAttachmentDescriptor *s = rpd.stencilAttachment;
    s.clearStencil = info->stencil.clear_stencil;
    s.depthPlane = info->stencil.depth_plane;
    s.level = info->stencil.level;
    s.slice = info->stencil.slice;
    s.texture = (id<MTLTexture>)info->stencil.texture;
    s.loadAction = (MTLLoadAction)info->stencil.load_action;
    s.storeAction = (MTLStoreAction)info->stencil.store_action;
    cb_use_res(cb, (id)info->stencil.texture);
  }
  rpd.defaultRasterSampleCount = info->default_raster_sample_count;
  rpd.renderTargetArrayLength = info->render_target_array_length;
  rpd.renderTargetHeight = info->render_target_height;
  rpd.renderTargetWidth = info->render_target_width;
  rpd.visibilityResultBuffer = (id<MTLBuffer>)info->visibility_buffer;
  if (info->tile_width && info->tile_height) {
    rpd.tileWidth = info->tile_width;
    rpd.tileHeight = info->tile_height;
  }

  D3D11M4RenderEncoder *e = [[D3D11M4RenderEncoder alloc] init];
  atomic_fetch_add_explicit(&g_stat_live_encoders, 1, memory_order_relaxed);
  e->cb = [cb retain];
  e->enc = [[cb->cb renderCommandEncoderWithDescriptor:rpd] retain];
  [rpd release];
  if (cb->pending_resolve_fence) {
    [e->enc waitForFence:cb->pending_resolve_fence
       beforeEncoderStages:MTLStageVertex | MTLStageFragment | MTLStageObject | MTLStageMesh];
    [cb->pending_resolve_fence release];
    cb->pending_resolve_fence = nil;
  }
  for (unsigned i = 0; i < 8; i++)
    render_attachment(e, (id)info->colors[i].texture, (id)info->colors[i].resolve_texture, info->colors[i].load_action,
                      info->colors[i].store_action);
  render_attachment(e, (id)info->depth.texture, nil, info->depth.load_action, info->depth.store_action);
  render_attachment(e, (id)info->stencil.texture, nil, info->stencil.load_action, info->stencil.store_action);

  render_consume(e, (id)info->visibility_buffer, MTLStageFragment, YES);

  D3D11M4Slot *slot = cb->slot;
  id<MTLDevice> dev = cb->queue->device;
  if (!slot->vertex_table)
    slot->vertex_table = make_table(dev, 31, 16);
  if (!slot->fragment_table)
    slot->fragment_table = make_table(dev, 31, 128);
  [e->enc setArgumentTable:slot->vertex_table atStages:MTLRenderStageVertex];
  [e->enc setArgumentTable:slot->fragment_table atStages:MTLRenderStageFragment | MTLRenderStageTile];
  if (__builtin_expect(m4_taa_enabled(), 0))
    m4_taa_pass_begin(&e->taa_st, (id<MTLTexture>)info->colors[0].texture, info->depth.texture != 0);
  return [e autorelease];
}

static id<MTL4ArgumentTable>
render_object_table(D3D11M4RenderEncoder *e) {
  D3D11M4Slot *slot = e->cb->slot;
  if (!slot->object_table)
    slot->object_table = make_table(e->cb->queue->device, 31, 16);
  if (!e->obj_bound) {
    [e->enc setArgumentTable:slot->object_table atStages:MTLRenderStageObject];
    e->obj_bound = YES;
  }
  return slot->object_table;
}

static id<MTL4ArgumentTable>
render_mesh_table(D3D11M4RenderEncoder *e) {
  D3D11M4Slot *slot = e->cb->slot;
  if (!slot->mesh_table)
    slot->mesh_table = make_table(e->cb->queue->device, 31, 16);
  if (!e->mesh_bound) {
    [e->enc setArgumentTable:slot->mesh_table atStages:MTLRenderStageMesh];
    e->mesh_bound = YES;
  }
  return slot->mesh_table;
}

static inline void
set_obj(D3D11M4RenderEncoder *e, id<MTL4ArgumentTable> t, unsigned index, MTLGPUAddress base, uint64_t offset) {
  e->obj_base[index] = base;
  [t setAddress:base ? base + offset : 0 atIndex:index];
}

static inline MTLGPUAddress
addr_of(obj_handle_t buffer, uint64_t offset) {
  return buffer ? [(id<MTLBuffer>)buffer gpuAddress] + offset : 0;
}

static inline NSUInteger
len_after(obj_handle_t buffer, uint64_t offset) {
  return buffer ? [(id<MTLBuffer>)buffer length] - offset : 0;
}

void
d3d11_m4_render_encode(id obj, const struct wmtcmd_base *next) {
  D3D11M4RenderEncoder *e = (D3D11M4RenderEncoder *)obj;
  id<MTL4RenderCommandEncoder> encoder = e->enc;
  D3D11M4Slot *slot = e->cb->slot;
  while (next) {
    switch ((enum WMTRenderCommandType)next->type) {
    default:
      break;
    case WMTRenderCommandNop:
      break;
    case WMTRenderCommandUseResource: {
      const struct wmtcmd_render_useresource *u = (const void *)next;
      render_consume(e, (id)u->resource, render_stages_to_mtl(u->stages), (u->usage & WMTResourceUsageWrite) != 0);
      break;
    }
    case WMTRenderCommandSetVertexBuffer: {
      const struct wmtcmd_render_setbuffer *b = (const void *)next;
      MTLGPUAddress gaddr = 0;
      consume_resource_meta(e->cb, (id<MTL4CommandEncoder>)encoder, &e->trk, (id)b->buffer, MTLStageVertex, NO, &gaddr, NULL,
                            NULL);
      e->vtx_base[b->index] = gaddr;
      render_set_vtx_addr(e, slot->vertex_table, b->index, gaddr ? gaddr + b->offset : 0);
      break;
    }
    case WMTRenderCommandSetVertexBufferOffset: {
      const struct wmtcmd_render_setbufferoffset *b = (const void *)next;
      render_set_vtx_addr(e, slot->vertex_table, b->index, e->vtx_base[b->index] + b->offset);
      break;
    }
    case WMTRenderCommandSetFragmentBuffer: {
      const struct wmtcmd_render_setbuffer *b = (const void *)next;
      MTLGPUAddress gaddr = 0;
      consume_resource_meta(e->cb, (id<MTL4CommandEncoder>)encoder, &e->trk, (id)b->buffer, MTLStageFragment, NO, &gaddr, NULL,
                            NULL);
      e->frag_base[b->index] = gaddr;
      render_set_frag_addr(e, slot->fragment_table, b->index, gaddr ? gaddr + b->offset : 0);
      if (__builtin_expect(m4_taa_enabled(), 0))
        m4_taa_pass_set_frag_buf(&e->taa_st, b->index, (id<MTLBuffer>)b->buffer, b->offset);
      break;
    }
    case WMTRenderCommandSetFragmentBufferOffset: {
      const struct wmtcmd_render_setbufferoffset *b = (const void *)next;
      render_set_frag_addr(e, slot->fragment_table, b->index, e->frag_base[b->index] + b->offset);
      if (__builtin_expect(m4_taa_enabled(), 0))
        m4_taa_pass_set_frag_buf_offset(&e->taa_st, b->index, b->offset);
      break;
    }
    case WMTRenderCommandSetMeshBuffer: {
      const struct wmtcmd_render_setbuffer *b = (const void *)next;
      id<MTL4ArgumentTable> t = render_mesh_table(e);
      MTLGPUAddress gaddr = 0;
      consume_resource_meta(e->cb, (id<MTL4CommandEncoder>)encoder, &e->trk, (id)b->buffer, MTLStageMesh, NO, &gaddr, NULL,
                            NULL);
      e->mesh_base[b->index] = gaddr;
      [t setAddress:gaddr ? gaddr + b->offset : 0 atIndex:b->index];
      break;
    }
    case WMTRenderCommandSetMeshBufferOffset: {
      const struct wmtcmd_render_setbufferoffset *b = (const void *)next;
      [render_mesh_table(e) setAddress:e->mesh_base[b->index] + b->offset atIndex:b->index];
      break;
    }
    case WMTRenderCommandSetObjectBuffer: {
      const struct wmtcmd_render_setbuffer *b = (const void *)next;
      id<MTL4ArgumentTable> t = render_object_table(e);
      MTLGPUAddress gaddr = 0;
      consume_resource_meta(e->cb, (id<MTL4CommandEncoder>)encoder, &e->trk, (id)b->buffer, MTLStageObject, NO, &gaddr, NULL,
                            NULL);
      e->obj_base[b->index] = gaddr;
      [t setAddress:gaddr ? gaddr + b->offset : 0 atIndex:b->index];
      break;
    }
    case WMTRenderCommandSetObjectBufferOffset: {
      const struct wmtcmd_render_setbufferoffset *b = (const void *)next;
      [render_object_table(e) setAddress:e->obj_base[b->index] + b->offset atIndex:b->index];
      break;
    }
    case WMTRenderCommandSetFragmentBytes: {
      const struct wmtcmd_render_setbytes *b = (const void *)next;
      MTLGPUAddress a = [e->cb bumpAllocate:b->bytes.ptr length:b->length];
      render_set_frag_addr(e, slot->fragment_table, b->index, a);
      if (__builtin_expect(m4_taa_enabled(), 0))
        m4_taa_pass_set_frag_bytes(&e->taa_st, b->index, b->bytes.ptr, b->length);
      break;
    }
    case WMTRenderCommandSetFragmentTexture: {
      const struct wmtcmd_render_settexture *t = (const void *)next;
      uint64_t rid = 0;
      consume_resource_meta(e->cb, (id<MTL4CommandEncoder>)encoder, &e->trk, (id)t->texture, MTLStageFragment, NO, NULL, NULL,
                            &rid);
      render_set_frag_tex(e, slot->fragment_table, t->index, rid);
      if (__builtin_expect(m4_taa_enabled(), 0))
        m4_taa_pass_set_frag_tex(&e->taa_st, t->index, (id<MTLTexture>)t->texture);
      break;
    }
    case WMTRenderCommandSetRasterizerState: {
      const struct wmtcmd_render_setrasterizerstate *r = (const void *)next;
      if (!e->cur_rast.valid || e->cur_rast.fill != r->fill_mode) {
        [encoder setTriangleFillMode:(MTLTriangleFillMode)r->fill_mode];
        e->cur_rast.fill = r->fill_mode;
      }
      if (!e->cur_rast.valid || e->cur_rast.cull != r->cull_mode) {
        [encoder setCullMode:(MTLCullMode)r->cull_mode];
        e->cur_rast.cull = r->cull_mode;
      }
      if (!e->cur_rast.valid || e->cur_rast.clip != r->depth_clip_mode) {
        [encoder setDepthClipMode:(MTLDepthClipMode)r->depth_clip_mode];
        e->cur_rast.clip = r->depth_clip_mode;
      }
      if (!e->cur_rast.valid || e->cur_rast.bias != r->depth_bias || e->cur_rast.slope != r->scole_scale ||
          e->cur_rast.clamp != r->depth_bias_clamp) {
        [encoder setDepthBias:r->depth_bias slopeScale:r->scole_scale clamp:r->depth_bias_clamp];
        e->cur_rast.bias = r->depth_bias;
        e->cur_rast.slope = r->scole_scale;
        e->cur_rast.clamp = r->depth_bias_clamp;
      }
      if (!e->cur_rast.valid || e->cur_rast.wind != r->winding) {
        [encoder setFrontFacingWinding:(MTLWinding)r->winding];
        e->cur_rast.wind = r->winding;
      }
      e->cur_rast.valid = 1;
      break;
    }
    case WMTRenderCommandSetViewports: {
      const struct wmtcmd_render_setviewports *v = (const void *)next;
      [encoder setViewports:(const MTLViewport *)v->viewports.ptr count:v->viewport_count];
      break;
    }
    case WMTRenderCommandSetScissorRects: {
      const struct wmtcmd_render_setscissorrects *s = (const void *)next;
      [encoder setScissorRects:(const MTLScissorRect *)s->scissor_rects.ptr count:s->rect_count];
      break;
    }
    case WMTRenderCommandSetPSO: {
      const struct wmtcmd_render_setpso *p = (const void *)next;
      id pso = (id)p->pso;
      if (pso != e->cur_pso) {
        [encoder setRenderPipelineState:(id<MTLRenderPipelineState>)pso];
        e->cur_pso = pso;
      }
      break;
    }
    case WMTRenderCommandSetDSSO: {
      const struct wmtcmd_render_setdsso *d = (const void *)next;
      id dsso = (id)d->dsso;
      if (dsso != e->cur_dsso) {
        [encoder setDepthStencilState:(id<MTLDepthStencilState>)dsso];
        e->cur_dsso = dsso;
      }
      if (!e->has_stencil_ref || e->cur_stencil_ref != d->stencil_ref) {
        [encoder setStencilReferenceValue:d->stencil_ref];
        e->cur_stencil_ref = d->stencil_ref;
        e->has_stencil_ref = YES;
      }
      break;
    }
    case WMTRenderCommandSetDepthStencilState: {
      const struct wmtcmd_render_setdepthstencilstate *d = (const void *)next;
      id dsso = (id)d->depth_stencil_state;
      if (dsso != e->cur_dsso) {
        [encoder setDepthStencilState:(id<MTLDepthStencilState>)dsso];
        e->cur_dsso = dsso;
      }
      break;
    }
    case WMTRenderCommandSetBlendFactorAndStencilRef: {
      const struct wmtcmd_render_setblendcolor *c = (const void *)next;
      [encoder setBlendColorRed:c->red green:c->green blue:c->blue alpha:c->alpha];
      if (!e->has_stencil_ref || e->cur_stencil_ref != c->stencil_ref) {
        [encoder setStencilReferenceValue:c->stencil_ref];
        e->cur_stencil_ref = c->stencil_ref;
        e->has_stencil_ref = YES;
      }
      break;
    }
    case WMTRenderCommandSetBlendFactor: {
      const struct wmtcmd_render_setblendcolor *c = (const void *)next;
      [encoder setBlendColorRed:c->red green:c->green blue:c->blue alpha:c->alpha];
      break;
    }
    case WMTRenderCommandSetStencilRef: {
      const struct wmtcmd_render_setstencilref *s = (const void *)next;
      if (!e->has_stencil_ref || e->cur_stencil_ref != s->stencil_ref) {
        [encoder setStencilReferenceValue:s->stencil_ref];
        e->cur_stencil_ref = s->stencil_ref;
        e->has_stencil_ref = YES;
      }
      break;
    }
    case WMTRenderCommandSetVisibilityMode: {
      const struct wmtcmd_render_setvisibilitymode *v = (const void *)next;
      [encoder setVisibilityResultMode:(MTLVisibilityResultMode)v->mode offset:v->offset];
      break;
    }
    case WMTRenderCommandDraw: {
      const struct wmtcmd_render_draw *d = (const void *)next;
      if (__builtin_expect(m4_taa_enabled(), 0) &&
          m4_taa_try_intercept_draw(&e->taa_st, d->vertex_count, d->instance_count, &e->taa_job)) {
        e->taa_pending = YES;
        break;
      }
      [encoder drawPrimitives:(MTLPrimitiveType)d->primitive_type
                  vertexStart:d->vertex_start
                  vertexCount:d->vertex_count
                instanceCount:d->instance_count
                 baseInstance:d->base_instance];
      break;
    }
    case WMTRenderCommandDrawIndexed: {
      const struct wmtcmd_render_draw_indexed *d = (const void *)next;
      if (__builtin_expect(m4_taa_enabled(), 0) &&
          m4_taa_try_intercept_draw(&e->taa_st, d->index_count, d->instance_count, &e->taa_job)) {
        e->taa_pending = YES;
        break;
      }
      MTLGPUAddress ib_addr = 0;
      NSUInteger ib_len = 0;
      consume_resource_meta(e->cb, (id<MTL4CommandEncoder>)encoder, &e->trk, (id)d->index_buffer, MTLStageVertex, NO, &ib_addr,
                            &ib_len, NULL);
      [encoder drawIndexedPrimitives:(MTLPrimitiveType)d->primitive_type
                          indexCount:d->index_count
                           indexType:(MTLIndexType)d->index_type
                         indexBuffer:ib_addr ? ib_addr + d->index_buffer_offset : 0
                   indexBufferLength:ib_len ? ib_len - d->index_buffer_offset : 0
                       instanceCount:d->instance_count
                          baseVertex:d->base_vertex
                        baseInstance:d->base_instance];
      break;
    }
    case WMTRenderCommandDrawIndirect: {
      const struct wmtcmd_render_draw_indirect *d = (const void *)next;
      MTLGPUAddress arg_addr = 0;
      consume_resource_meta(e->cb, (id<MTL4CommandEncoder>)encoder, &e->trk, (id)d->indirect_args_buffer, MTLStageVertex, NO,
                            &arg_addr, NULL, NULL);
      [encoder drawPrimitives:(MTLPrimitiveType)d->primitive_type
               indirectBuffer:arg_addr ? arg_addr + d->indirect_args_offset : 0];
      break;
    }
    case WMTRenderCommandDrawIndexedIndirect: {
      const struct wmtcmd_render_draw_indexed_indirect *d = (const void *)next;
      MTLGPUAddress ib_addr = 0, arg_addr = 0;
      NSUInteger ib_len = 0;
      consume_resource_meta(e->cb, (id<MTL4CommandEncoder>)encoder, &e->trk, (id)d->index_buffer, MTLStageVertex, NO, &ib_addr,
                            &ib_len, NULL);
      consume_resource_meta(e->cb, (id<MTL4CommandEncoder>)encoder, &e->trk, (id)d->indirect_args_buffer, MTLStageVertex, NO,
                            &arg_addr, NULL, NULL);
      [encoder drawIndexedPrimitives:(MTLPrimitiveType)d->primitive_type
                           indexType:(MTLIndexType)d->index_type
                         indexBuffer:ib_addr ? ib_addr + d->index_buffer_offset : 0
                   indexBufferLength:ib_len ? ib_len - d->index_buffer_offset : 0
                      indirectBuffer:arg_addr ? arg_addr + d->indirect_args_offset : 0];
      break;
    }
    case WMTRenderCommandDrawMeshThreadgroups: {
      const struct wmtcmd_render_draw_meshthreadgroups *d = (const void *)next;
      [encoder drawMeshThreadgroups:MTLSizeMake(d->threadgroup_per_grid.width, d->threadgroup_per_grid.height,
                                                d->threadgroup_per_grid.depth)
          threadsPerObjectThreadgroup:MTLSizeMake(d->object_threadgroup_size.width, d->object_threadgroup_size.height,
                                                  d->object_threadgroup_size.depth)
            threadsPerMeshThreadgroup:MTLSizeMake(d->mesh_threadgroup_size.width, d->mesh_threadgroup_size.height,
                                                  d->mesh_threadgroup_size.depth)];
      break;
    }
    case WMTRenderCommandDrawMeshThreadgroupsIndirect: {
      const struct wmtcmd_render_draw_meshthreadgroups_indirect *d = (const void *)next;
      render_consume(e, (id)d->indirect_args_buffer, MTLStageObject, NO);
      [encoder drawMeshThreadgroupsWithIndirectBuffer:addr_of(d->indirect_args_buffer, d->indirect_args_offset)
                          threadsPerObjectThreadgroup:MTLSizeMake(d->object_threadgroup_size.width,
                                                                  d->object_threadgroup_size.height,
                                                                  d->object_threadgroup_size.depth)
                            threadsPerMeshThreadgroup:MTLSizeMake(d->mesh_threadgroup_size.width,
                                                                  d->mesh_threadgroup_size.height,
                                                                  d->mesh_threadgroup_size.depth)];
      break;
    }
    case WMTRenderCommandMemoryBarrier: {
      const struct wmtcmd_render_memory_barrier *b = (const void *)next;
      [encoder barrierAfterEncoderStages:render_stages_to_mtl(b->stages_after)
                     beforeEncoderStages:render_stages_to_mtl(b->stages_before)
                       visibilityOptions:MTL4VisibilityOptionDevice];
      break;
    }
    case WMTRenderCommandEmuGeometryDraw: {
      const struct wmtcmd_render_emu_geometry_draw *d = (const void *)next;
      id<MTL4ArgumentTable> t = render_object_table(e);
      set_obj(e, t, SM50_BINDING_INDEX_DRAW_ARGUMENTS, e->obj_base[SM50_BINDING_INDEX_DRAW_ARGUMENTS], d->draw_arguments_offset);
      [encoder drawMeshThreadgroups:MTLSizeMake(d->warp_count, d->instance_count, 1)
          threadsPerObjectThreadgroup:MTLSizeMake(d->vertex_per_warp, 1, 1)
            threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
      break;
    }
    case WMTRenderCommandEmuGeometryDrawIndexed: {
      const struct wmtcmd_render_emu_geometry_draw_indexed *d = (const void *)next;
      render_consume(e, (id)d->index_buffer, MTLStageObject, NO);
      id<MTL4ArgumentTable> t = render_object_table(e);
      set_obj(e, t, SM50_BINDING_INDEX_INDEX_BUFFER, addr_of(d->index_buffer, 0), d->index_buffer_offset);
      set_obj(e, t, SM50_BINDING_INDEX_DRAW_ARGUMENTS, e->obj_base[SM50_BINDING_INDEX_DRAW_ARGUMENTS], d->draw_arguments_offset);
      [encoder drawMeshThreadgroups:MTLSizeMake(d->warp_count, d->instance_count, 1)
          threadsPerObjectThreadgroup:MTLSizeMake(d->vertex_per_warp, 1, 1)
            threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
      break;
    }
    case WMTRenderCommandEmuGeometryDrawIndirect: {
      const struct wmtcmd_render_emu_geometry_draw_indirect *d = (const void *)next;
      render_consume(e, (id)d->indirect_args_buffer, MTLStageObject, NO);
      render_consume(e, (id)d->dispatch_args_buffer, MTLStageObject, NO);
      render_consume(e, (id)d->imm_draw_arguments, MTLStageObject, NO);
      id<MTL4ArgumentTable> t = render_object_table(e);
      set_obj(e, t, SM50_BINDING_INDEX_INDIRECT_ARGUMENTS, addr_of(d->indirect_args_buffer, 0), d->indirect_args_offset);
      [encoder drawMeshThreadgroupsWithIndirectBuffer:addr_of(d->dispatch_args_buffer, d->dispatch_args_offset)
                          threadsPerObjectThreadgroup:MTLSizeMake(d->vertex_per_warp, 1, 1)
                            threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
      set_obj(e, t, SM50_BINDING_INDEX_DRAW_ARGUMENTS, addr_of(d->imm_draw_arguments, 0), 0);
      break;
    }
    case WMTRenderCommandEmuGeometryDrawIndexedIndirect: {
      const struct wmtcmd_render_emu_geometry_draw_indexed_indirect *d = (const void *)next;
      render_consume(e, (id)d->index_buffer, MTLStageObject, NO);
      render_consume(e, (id)d->indirect_args_buffer, MTLStageObject, NO);
      render_consume(e, (id)d->dispatch_args_buffer, MTLStageObject, NO);
      render_consume(e, (id)d->imm_draw_arguments, MTLStageObject, NO);
      id<MTL4ArgumentTable> t = render_object_table(e);
      set_obj(e, t, SM50_BINDING_INDEX_INDEX_BUFFER, addr_of(d->index_buffer, 0), d->index_buffer_offset);
      set_obj(e, t, SM50_BINDING_INDEX_INDIRECT_ARGUMENTS, addr_of(d->indirect_args_buffer, 0), d->indirect_args_offset);
      [encoder drawMeshThreadgroupsWithIndirectBuffer:addr_of(d->dispatch_args_buffer, d->dispatch_args_offset)
                          threadsPerObjectThreadgroup:MTLSizeMake(d->vertex_per_warp, 1, 1)
                            threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
      set_obj(e, t, SM50_BINDING_INDEX_DRAW_ARGUMENTS, addr_of(d->imm_draw_arguments, 0), 0);
      break;
    }
    case WMTRenderCommandEmuTessellationMeshDraw: {
      const struct wmtcmd_render_emu_tessellation_mesh_draw *d = (const void *)next;
      id<MTL4ArgumentTable> t = render_object_table(e);
      set_obj(e, t, SM50_BINDING_INDEX_DRAW_ARGUMENTS, e->obj_base[SM50_BINDING_INDEX_DRAW_ARGUMENTS], d->draw_arguments_offset);
      [encoder drawMeshThreadgroups:MTLSizeMake(d->patch_per_mesh_instance, d->instance_count, 1)
          threadsPerObjectThreadgroup:MTLSizeMake(d->threads_per_patch, d->patch_per_group, 1)
            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      break;
    }
    case WMTRenderCommandEmuTessellationMeshDrawIndexed: {
      const struct wmtcmd_render_emu_tessellation_mesh_draw_indexed *d = (const void *)next;
      render_consume(e, (id)d->index_buffer, MTLStageObject, NO);
      id<MTL4ArgumentTable> t = render_object_table(e);
      set_obj(e, t, SM50_BINDING_INDEX_INDEX_BUFFER, addr_of(d->index_buffer, 0), d->index_buffer_offset);
      set_obj(e, t, SM50_BINDING_INDEX_DRAW_ARGUMENTS, e->obj_base[SM50_BINDING_INDEX_DRAW_ARGUMENTS], d->draw_arguments_offset);
      [encoder drawMeshThreadgroups:MTLSizeMake(d->patch_per_mesh_instance, d->instance_count, 1)
          threadsPerObjectThreadgroup:MTLSizeMake(d->threads_per_patch, d->patch_per_group, 1)
            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      break;
    }
    case WMTRenderCommandEmuTessellationMeshDrawIndirect: {
      const struct wmtcmd_render_emu_tessellation_mesh_draw_indirect *d = (const void *)next;
      render_consume(e, (id)d->indirect_args_buffer, MTLStageObject, NO);
      render_consume(e, (id)d->dispatch_args_buffer, MTLStageObject, NO);
      render_consume(e, (id)d->imm_draw_arguments, MTLStageObject, NO);
      id<MTL4ArgumentTable> t = render_object_table(e);
      set_obj(e, t, SM50_BINDING_INDEX_INDIRECT_ARGUMENTS, addr_of(d->indirect_args_buffer, 0), d->indirect_args_offset);
      [encoder drawMeshThreadgroupsWithIndirectBuffer:addr_of(d->dispatch_args_buffer, d->dispatch_args_offset)
                          threadsPerObjectThreadgroup:MTLSizeMake(d->threads_per_patch, d->patch_per_group, 1)
                            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      set_obj(e, t, SM50_BINDING_INDEX_DRAW_ARGUMENTS, addr_of(d->imm_draw_arguments, 0), 0);
      break;
    }
    case WMTRenderCommandEmuTessellationMeshDrawIndexedIndirect: {
      const struct wmtcmd_render_emu_tessellation_mesh_draw_indexed_indirect *d = (const void *)next;
      render_consume(e, (id)d->index_buffer, MTLStageObject, NO);
      render_consume(e, (id)d->indirect_args_buffer, MTLStageObject, NO);
      render_consume(e, (id)d->dispatch_args_buffer, MTLStageObject, NO);
      render_consume(e, (id)d->imm_draw_arguments, MTLStageObject, NO);
      id<MTL4ArgumentTable> t = render_object_table(e);
      set_obj(e, t, SM50_BINDING_INDEX_INDEX_BUFFER, addr_of(d->index_buffer, 0), d->index_buffer_offset);
      set_obj(e, t, SM50_BINDING_INDEX_INDIRECT_ARGUMENTS, addr_of(d->indirect_args_buffer, 0), d->indirect_args_offset);
      [encoder drawMeshThreadgroupsWithIndirectBuffer:addr_of(d->dispatch_args_buffer, d->dispatch_args_offset)
                          threadsPerObjectThreadgroup:MTLSizeMake(d->threads_per_patch, d->patch_per_group, 1)
                            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      set_obj(e, t, SM50_BINDING_INDEX_DRAW_ARGUMENTS, addr_of(d->imm_draw_arguments, 0), 0);
      break;
    }
    case WMTRenderCommandUpdateFence: {
      const struct wmtcmd_render_fence_op *f = (const void *)next;
      [encoder updateFence:(id<MTLFence>)f->fence afterEncoderStages:render_stages_to_mtl(f->stages)];
      break;
    }
    case WMTRenderCommandWaitForFence: {
      const struct wmtcmd_render_fence_op *f = (const void *)next;
      [encoder waitForFence:(id<MTLFence>)f->fence beforeEncoderStages:render_stages_to_mtl(f->stages)];
      break;
    }
    case WMTRenderCommandSetViewport: {
      const struct wmtcmd_render_setviewport *v = (const void *)next;
      union {
        struct WMTViewport src;
        MTLViewport dst;
      } u = {.src = v->viewport};
      [encoder setViewport:u.dst];
      break;
    }
    case WMTRenderCommandSetScissorRect: {
      const struct wmtcmd_render_setscissorrect *s = (const void *)next;
      union {
        struct WMTScissorRect src;
        MTLScissorRect dst;
      } u = {.src = s->scissor_rect};
      [encoder setScissorRect:u.dst];
      break;
    }
    case WMTRenderCommandDispatchThreadsPerTile: {
      const struct wmtcmd_render_dispatch_threads_per_tile *t = (const void *)next;
      [encoder dispatchThreadsPerTile:MTLSizeMake(t->width, t->height, 1)];
      break;
    }
    case WMTRenderCommandExecuteCommandsInBuffer: {
      const struct wmtcmd_render_executecommands *x = (const void *)next;
      render_consume(e, (id)x->indirect_command_buffer, MTLStageVertex, NO);
      [encoder executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)x->indirect_command_buffer
                             withRange:NSMakeRange(x->location, x->length)];
      break;
    }
    }
    next = next->next.ptr;
  }
}

struct d3d11_resolve_op {
  id<MTL4CounterHeap> heap;
  NSRange range;
  id<MTLBuffer> dst;
  uint64_t dst_offset;
};

struct d3d11_end_sample {
  id<MTL4CounterHeap> heap;
  uint64_t index;
};

@interface D3D11M4ComputeEncoder : NSObject {
@public
  D3D11M4CommandBuffer *cb;
  id<MTL4ComputeCommandEncoder> enc;
  MTLGPUAddress base[32];
  MTLGPUAddress comp_addr[32];
  uint32_t comp_valid;
  uint64_t comp_tex_id[128];
  uint64_t comp_tex_valid[2];
  id cur_pso;
  MTLSize tg;
  BOOL table_bound;
  struct d3d11_end_sample *end_samples;
  size_t end_samples_n, end_samples_cap;
  NSMutableArray *resolves;
  BOOL serial;
  BOOL dispatched;
  id written[64];
  unsigned nwritten;
  id read[64];
  unsigned nread;
  struct d3d11_m4_track trk;
}
@end

@implementation D3D11M4ComputeEncoder
- (void)dealloc {
  [enc release];
  [cb release];
  for (size_t i = 0; i < end_samples_n; i++)
    [end_samples[i].heap release];
  free(end_samples);
  [resolves release];
  atomic_fetch_sub_explicit(&g_stat_live_encoders, 1, memory_order_release);
  [super dealloc];
}
- (void)setLabel:(NSString *)label {
  enc.label = label;
}
@end

static D3D11M4ComputeEncoder *
new_compute_encoder(D3D11M4CommandBuffer *cb, BOOL serial) {
  [cb prepareEncoder];
  D3D11M4ComputeEncoder *e = [[D3D11M4ComputeEncoder alloc] init];
  atomic_fetch_add_explicit(&g_stat_live_encoders, 1, memory_order_relaxed);
  e->cb = [cb retain];
  e->serial = serial;
  e->enc = [[cb->cb computeCommandEncoder] retain];
  if (cb->pending_resolve_fence) {
    [e->enc waitForFence:cb->pending_resolve_fence beforeEncoderStages:MTLStageDispatch | MTLStageBlit];
    [cb->pending_resolve_fence release];
    cb->pending_resolve_fence = nil;
  }
  return [e autorelease];
}

static inline void
compute_consume(D3D11M4ComputeEncoder *e, id res, MTLStages before, BOOL write) {
  consume_resource_meta(e->cb, (id<MTL4CommandEncoder>)e->enc, &e->trk, res, before, write, NULL, NULL, NULL);
}

static inline void
compute_set_addr(D3D11M4ComputeEncoder *e, id<MTL4ArgumentTable> tbl, unsigned idx, MTLGPUAddress addr) {
  if (__builtin_expect(idx < 32, 1)) {
    uint32_t bit = 1u << idx;
    if ((e->comp_valid & bit) && e->comp_addr[idx] == addr)
      return;
    e->comp_valid |= bit;
    e->comp_addr[idx] = addr;
  }
  [tbl setAddress:addr atIndex:idx];
}

static inline void
compute_set_tex(D3D11M4ComputeEncoder *e, id<MTL4ArgumentTable> tbl, unsigned idx, uint64_t rid_u64) {
  if (__builtin_expect(idx < 128, 1)) {
    uint64_t bit = 1ull << (idx & 63);
    if ((e->comp_tex_valid[idx >> 6] & bit) && e->comp_tex_id[idx] == rid_u64)
      return;
    e->comp_tex_valid[idx >> 6] |= bit;
    e->comp_tex_id[idx] = rid_u64;
  }
  [tbl setTexture:u64_to_res_id(rid_u64) atIndex:idx];
}

static id<MTL4ArgumentTable>
compute_table(D3D11M4ComputeEncoder *e) {
  D3D11M4Slot *slot = e->cb->slot;
  if (!slot->compute_table)
    slot->compute_table = make_table(e->cb->queue->device, 31, 128);
  if (!e->table_bound) {
    [e->enc setArgumentTable:slot->compute_table];
    e->table_bound = YES;
  }
  return slot->compute_table;
}

id
d3d11_m4_cb_compute_encoder(id obj, bool concurrent) {
  return new_compute_encoder((D3D11M4CommandBuffer *)obj, !concurrent);
}

id
d3d11_m4_cb_blit_encoder_with_samples(id obj, const void *attachments, uint64_t count) {
  D3D11M4ComputeEncoder *e = new_compute_encoder((D3D11M4CommandBuffer *)obj, YES);
  const struct WMTSampleBufferAttachmentInfo *a = attachments;
  for (uint64_t i = 0; i < count; i++) {
    id<MTL4CounterHeap> heap = (id<MTL4CounterHeap>)a[i].sample_buffer;
    if (!heap || ![heap conformsToProtocol:@protocol(MTL4CounterHeap)])
      continue;
    if (a[i].start_of_encoder_sample_index != ~0ull)
      [e->enc writeTimestampWithGranularity:MTL4TimestampGranularityPrecise
                                   intoHeap:heap
                                    atIndex:a[i].start_of_encoder_sample_index];
    if (a[i].end_of_encoder_sample_index != ~0ull) {
      if (e->end_samples_n == e->end_samples_cap) {
        size_t ncap = e->end_samples_cap ? e->end_samples_cap * 2 : 4;
        struct d3d11_end_sample *na = realloc(e->end_samples, ncap * sizeof(*na));
        if (na) {
          e->end_samples = na;
          e->end_samples_cap = ncap;
        }
      }
      if (e->end_samples_n < e->end_samples_cap) {
        e->end_samples[e->end_samples_n].heap = [heap retain];
        e->end_samples[e->end_samples_n].index = a[i].end_of_encoder_sample_index;
        e->end_samples_n++;
      }
    }
  }
  return e;
}

void
d3d11_m4_compute_encode(id obj, const struct wmtcmd_base *next) {
  D3D11M4ComputeEncoder *e = (D3D11M4ComputeEncoder *)obj;
  id<MTL4ComputeCommandEncoder> encoder = e->enc;
  const MTLStages dispatch_stages = MTLStageDispatch;
  while (next) {
    switch ((enum WMTComputeCommandType)next->type) {
    case WMTComputeCommandDispatch:
    case WMTComputeCommandDispatchThreads:
    case WMTComputeCommandDispatchIndirect:
      if (e->serial && e->dispatched)
        [encoder barrierAfterEncoderStages:MTLStageDispatch
                       beforeEncoderStages:MTLStageDispatch
                         visibilityOptions:MTL4VisibilityOptionDevice];
      e->dispatched = YES;

    default:
      break;
    }
    switch ((enum WMTComputeCommandType)next->type) {
    default:
      break;
    case WMTComputeCommandNop:
      break;
    case WMTComputeCommandUseResource: {
      const struct wmtcmd_compute_useresource *u = (const void *)next;
      compute_consume(e, (id)u->resource, MTLStageDispatch, (u->usage & WMTResourceUsageWrite) != 0);
      break;
    }
    case WMTComputeCommandDispatch: {
      const struct wmtcmd_compute_dispatch *d = (const void *)next;
      [encoder dispatchThreadgroups:MTLSizeMake(d->size.width, d->size.height, d->size.depth) threadsPerThreadgroup:e->tg];
      break;
    }
    case WMTComputeCommandDispatchThreads: {
      const struct wmtcmd_compute_dispatch *d = (const void *)next;
      [encoder dispatchThreads:MTLSizeMake(d->size.width, d->size.height, d->size.depth) threadsPerThreadgroup:e->tg];
      break;
    }
    case WMTComputeCommandDispatchIndirect: {
      const struct wmtcmd_compute_dispatch_indirect *d = (const void *)next;
      MTLGPUAddress arg_addr = 0;
      consume_resource_meta(e->cb, (id<MTL4CommandEncoder>)encoder, &e->trk, (id)d->indirect_args_buffer, MTLStageDispatch, NO,
                            &arg_addr, NULL, NULL);
      [encoder dispatchThreadgroupsWithIndirectBuffer:arg_addr ? arg_addr + d->indirect_args_offset : 0
                                threadsPerThreadgroup:e->tg];
      break;
    }
    case WMTComputeCommandSetPSO: {
      const struct wmtcmd_compute_setpso *p = (const void *)next;
      id pso = (id)p->pso;
      if (pso != e->cur_pso) {
        [encoder setComputePipelineState:(id<MTLComputePipelineState>)pso];
        e->cur_pso = pso;
      }
      e->tg = MTLSizeMake(p->threadgroup_size.width, p->threadgroup_size.height, p->threadgroup_size.depth);
      break;
    }
    case WMTComputeCommandSetBuffer: {
      const struct wmtcmd_compute_setbuffer *b = (const void *)next;
      MTLGPUAddress gaddr = 0;
      consume_resource_meta(e->cb, (id<MTL4CommandEncoder>)encoder, &e->trk, (id)b->buffer, MTLStageDispatch, YES, &gaddr, NULL,
                            NULL);
      e->base[b->index] = gaddr;
      compute_set_addr(e, compute_table(e), b->index, gaddr ? gaddr + b->offset : 0);
      break;
    }
    case WMTComputeCommandSetBufferOffset: {
      const struct wmtcmd_compute_setbufferoffset *b = (const void *)next;
      compute_set_addr(e, compute_table(e), b->index, e->base[b->index] + b->offset);
      break;
    }
    case WMTComputeCommandSetBytes: {
      const struct wmtcmd_compute_setbytes *b = (const void *)next;
      MTLGPUAddress a = [e->cb bumpAllocate:b->bytes.ptr length:b->length];
      compute_set_addr(e, compute_table(e), b->index, a);
      break;
    }
    case WMTComputeCommandSetTexture: {
      const struct wmtcmd_compute_settexture *t = (const void *)next;
      uint64_t rid = 0;
      consume_resource_meta(e->cb, (id<MTL4CommandEncoder>)encoder, &e->trk, (id)t->texture, MTLStageDispatch, YES, NULL, NULL,
                            &rid);
      compute_set_tex(e, compute_table(e), t->index, rid);
      break;
    }
    case WMTComputeCommandUpdateFence: {
      const struct wmtcmd_compute_fence_op *f = (const void *)next;
      [encoder updateFence:(id<MTLFence>)f->fence afterEncoderStages:dispatch_stages];
      break;
    }
    case WMTComputeCommandWaitForFence: {
      const struct wmtcmd_compute_fence_op *f = (const void *)next;
      [encoder waitForFence:(id<MTLFence>)f->fence beforeEncoderStages:dispatch_stages];
      break;
    }
    case WMTComputeCommandMemoryBarrier:
      [encoder barrierAfterEncoderStages:dispatch_stages
                     beforeEncoderStages:dispatch_stages
                       visibilityOptions:MTL4VisibilityOptionDevice];
      break;
    case WMTComputeCommandExecuteCommandsInBuffer: {
      const struct wmtcmd_compute_executecommands *x = (const void *)next;
      compute_consume(e, (id)x->indirect_command_buffer, MTLStageDispatch, NO);
      [encoder executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)x->indirect_command_buffer
                             withRange:NSMakeRange(x->location, x->length)];
      break;
    }
    }
    next = next->next.ptr;
  }
}

static void
blit_hazard(D3D11M4ComputeEncoder *e, id src, id dst) {
  compute_consume(e, src, MTLStageBlit, NO);
  compute_consume(e, dst, MTLStageBlit, YES);
  BOOL hazard = NO;
  for (unsigned i = 0; i < e->nwritten && !hazard; i++)
    hazard = (src && e->written[i] == src) || (dst && e->written[i] == dst);
  for (unsigned i = 0; i < e->nread && !hazard; i++)
    hazard = dst && e->read[i] == dst;
  if (hazard || e->nwritten == 64 || e->nread == 64) {
    [e->enc barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
    e->nwritten = 0;
    e->nread = 0;
  }
  if (dst)
    e->written[e->nwritten++] = dst;
  if (src)
    e->read[e->nread++] = src;
}

void
d3d11_m4_blit_encode(id obj, const struct wmtcmd_base *next) {
  D3D11M4ComputeEncoder *e = (D3D11M4ComputeEncoder *)obj;
  id<MTL4ComputeCommandEncoder> encoder = e->enc;
  const MTLStages blit_stages = MTLStageBlit;
  while (next) {
    switch ((enum WMTBlitCommandType)next->type) {
    default:
      break;
    case WMTBlitCommandNop:
      break;
    case WMTBlitCommandCopyFromBufferToBuffer: {
      const struct wmtcmd_blit_copy_from_buffer_to_buffer *b = (const void *)next;
      blit_hazard(e, (id)b->src, (id)b->dst);
      [encoder copyFromBuffer:(id<MTLBuffer>)b->src
                 sourceOffset:b->src_offset
                     toBuffer:(id<MTLBuffer>)b->dst
            destinationOffset:b->dst_offset
                         size:b->copy_length];
      break;
    }
    case WMTBlitCommandCopyFromBufferToTexture: {
      const struct wmtcmd_blit_copy_from_buffer_to_texture *b = (const void *)next;
      blit_hazard(e, (id)b->src, (id)b->dst);
      id<MTLTexture> dst_tex = (id<MTLTexture>)b->dst;
      if (__builtin_expect(m4_rgb32_is_packed(dst_tex.pixelFormat, b->size.width, b->bytes_per_row), 0)) {
        id<MTLDevice> dev = e->cb->queue->device;
        id<MTLComputePipelineState> pso = nil;
        if (m4_rgb32_get_psos(dev, &pso, NULL)) {
          uint32_t w = b->size.width;
          uint32_t h = b->size.height ? b->size.height : 1u;
          uint32_t d = b->size.depth ? b->size.depth : 1u;
          uint64_t out_bpr = (uint64_t)w * 16u;
          uint64_t out_bpi = out_bpr * h;
          id<MTLBuffer> tmp = [dev newBufferWithLength:(NSUInteger)(out_bpi * d)
                                               options:MTLResourceStorageModePrivate];
          id<MTL4ArgumentTable> tbl = m4_rgb32_new_arg_table(dev);
          if (tmp && tbl) {
            [e->cb->slot->extra addObject:tmp];
            [e->cb->slot->extra addObject:tbl];
            cb_use_res(e->cb, tmp);
            M4Rgb32Params pp = {
                w, h, d,
                (uint32_t)b->bytes_per_row,
                (uint32_t)(b->bytes_per_image ? b->bytes_per_image : b->bytes_per_row * h),
                (uint32_t)out_bpr,
                (uint32_t)out_bpi,
                (dst_tex.pixelFormat == MTLPixelFormatRGBA32Float) ? 0x3f800000u : 1u
            };
            MTLGPUAddress paddr = [e->cb bumpAllocate:&pp length:sizeof(pp)];
            [tbl setAddress:addr_of(b->src, b->src_offset) atIndex:0];
            [tbl setAddress:[tmp gpuAddress] atIndex:1];
            [tbl setAddress:paddr atIndex:2];
            [encoder barrierAfterEncoderStages:MTLStageBlit | MTLStageDispatch
                           beforeEncoderStages:MTLStageDispatch
                             visibilityOptions:MTL4VisibilityOptionDevice];
            [encoder setComputePipelineState:pso];
            [encoder setArgumentTable:tbl];
            [encoder dispatchThreadgroups:MTLSizeMake((w + 63u) / 64u, h, d)
                    threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [encoder barrierAfterEncoderStages:MTLStageDispatch
                           beforeEncoderStages:MTLStageBlit
                             visibilityOptions:MTL4VisibilityOptionDevice];
            [encoder copyFromBuffer:tmp
                       sourceOffset:0
                  sourceBytesPerRow:(NSUInteger)out_bpr
                sourceBytesPerImage:(NSUInteger)out_bpi
                         sourceSize:MTLSizeMake(b->size.width, b->size.height, b->size.depth)
                          toTexture:dst_tex
                   destinationSlice:b->slice
                   destinationLevel:b->level
                  destinationOrigin:MTLOriginMake(b->origin.x, b->origin.y, b->origin.z)];
            [tmp release];
            [tbl release];
            break;
          }
          [tmp release];
          [tbl release];
        }
      }
      [encoder copyFromBuffer:(id<MTLBuffer>)b->src
                 sourceOffset:b->src_offset
            sourceBytesPerRow:b->bytes_per_row
          sourceBytesPerImage:b->bytes_per_image
                   sourceSize:MTLSizeMake(b->size.width, b->size.height, b->size.depth)
                    toTexture:dst_tex
             destinationSlice:b->slice
             destinationLevel:b->level
            destinationOrigin:MTLOriginMake(b->origin.x, b->origin.y, b->origin.z)];
      break;
    }
    case WMTBlitCommandCopyFromBufferToTextureWithBlitOption: {
      const struct wmtcmd_blit_copy_from_buffer_to_texture_withblitoption *b = (const void *)next;
      blit_hazard(e, (id)b->src, (id)b->dst);
      [encoder copyFromBuffer:(id<MTLBuffer>)b->src
                 sourceOffset:b->src_offset
            sourceBytesPerRow:b->bytes_per_row
          sourceBytesPerImage:b->bytes_per_image
                   sourceSize:MTLSizeMake(b->size.width, b->size.height, b->size.depth)
                    toTexture:(id<MTLTexture>)b->dst
             destinationSlice:b->slice
             destinationLevel:b->level
            destinationOrigin:MTLOriginMake(b->origin.x, b->origin.y, b->origin.z)
                      options:(MTLBlitOption)b->options];
      break;
    }
    case WMTBlitCommandCopyFromTextureToBuffer: {
      const struct wmtcmd_blit_copy_from_texture_to_buffer *b = (const void *)next;
      blit_hazard(e, (id)b->src, (id)b->dst);
      id<MTLTexture> src_tex = (id<MTLTexture>)b->src;
      if (__builtin_expect(m4_rgb32_is_packed(src_tex.pixelFormat, b->size.width, b->bytes_per_row), 0)) {
        id<MTLDevice> dev = e->cb->queue->device;
        id<MTLComputePipelineState> pso = nil;
        if (m4_rgb32_get_psos(dev, NULL, &pso)) {
          uint32_t w = b->size.width;
          uint32_t h = b->size.height ? b->size.height : 1u;
          uint32_t d = b->size.depth ? b->size.depth : 1u;
          uint64_t in_bpr = (uint64_t)w * 16u;
          uint64_t in_bpi = in_bpr * h;
          id<MTLBuffer> tmp = [dev newBufferWithLength:(NSUInteger)(in_bpi * d)
                                               options:MTLResourceStorageModePrivate];
          id<MTL4ArgumentTable> tbl = m4_rgb32_new_arg_table(dev);
          if (tmp && tbl) {
            [e->cb->slot->extra addObject:tmp];
            [e->cb->slot->extra addObject:tbl];
            cb_use_res(e->cb, tmp);
            [encoder copyFromTexture:src_tex
                         sourceSlice:b->slice
                         sourceLevel:b->level
                        sourceOrigin:MTLOriginMake(b->origin.x, b->origin.y, b->origin.z)
                          sourceSize:MTLSizeMake(b->size.width, b->size.height, b->size.depth)
                            toBuffer:tmp
                   destinationOffset:0
              destinationBytesPerRow:(NSUInteger)in_bpr
            destinationBytesPerImage:(NSUInteger)in_bpi];
            M4Rgb32Params pp = {
                w, h, d,
                (uint32_t)in_bpr,
                (uint32_t)in_bpi,
                (uint32_t)b->bytes_per_row,
                (uint32_t)(b->bytes_per_image ? b->bytes_per_image : b->bytes_per_row * h),
                0u
            };
            MTLGPUAddress paddr = [e->cb bumpAllocate:&pp length:sizeof(pp)];
            [tbl setAddress:[tmp gpuAddress] atIndex:0];
            [tbl setAddress:addr_of(b->dst, b->offset) atIndex:1];
            [tbl setAddress:paddr atIndex:2];
            [encoder barrierAfterEncoderStages:MTLStageBlit
                           beforeEncoderStages:MTLStageDispatch
                             visibilityOptions:MTL4VisibilityOptionDevice];
            [encoder setComputePipelineState:pso];
            [encoder setArgumentTable:tbl];
            [encoder dispatchThreadgroups:MTLSizeMake((w + 63u) / 64u, h, d)
                    threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [encoder barrierAfterEncoderStages:MTLStageDispatch
                           beforeEncoderStages:MTLStageBlit
                             visibilityOptions:MTL4VisibilityOptionDevice];
            [tmp release];
            [tbl release];
            break;
          }
          [tmp release];
          [tbl release];
        }
      }
      [encoder copyFromTexture:src_tex
                   sourceSlice:b->slice
                   sourceLevel:b->level
                  sourceOrigin:MTLOriginMake(b->origin.x, b->origin.y, b->origin.z)
                    sourceSize:MTLSizeMake(b->size.width, b->size.height, b->size.depth)
                      toBuffer:(id<MTLBuffer>)b->dst
             destinationOffset:b->offset
        destinationBytesPerRow:b->bytes_per_row
      destinationBytesPerImage:b->bytes_per_image];
      break;
    }
    case WMTBlitCommandCopyFromTextureToBufferWithBlitOption: {
      const struct wmtcmd_blit_copy_from_texture_to_buffer_withblitoption *b = (const void *)next;
      blit_hazard(e, (id)b->src, (id)b->dst);
      [encoder copyFromTexture:(id<MTLTexture>)b->src
                   sourceSlice:b->slice
                   sourceLevel:b->level
                  sourceOrigin:MTLOriginMake(b->origin.x, b->origin.y, b->origin.z)
                    sourceSize:MTLSizeMake(b->size.width, b->size.height, b->size.depth)
                      toBuffer:(id<MTLBuffer>)b->dst
             destinationOffset:b->offset
        destinationBytesPerRow:b->bytes_per_row
      destinationBytesPerImage:b->bytes_per_image
                       options:(MTLBlitOption)b->options];
      break;
    }
    case WMTBlitCommandCopyFromTextureToTexture: {
      const struct wmtcmd_blit_copy_from_texture_to_texture *b = (const void *)next;
      blit_hazard(e, (id)b->src, (id)b->dst);
      [encoder copyFromTexture:(id<MTLTexture>)b->src
                   sourceSlice:b->src_slice
                   sourceLevel:b->src_level
                  sourceOrigin:MTLOriginMake(b->src_origin.x, b->src_origin.y, b->src_origin.z)
                    sourceSize:MTLSizeMake(b->src_size.width, b->src_size.height, b->src_size.depth)
                     toTexture:(id<MTLTexture>)b->dst
              destinationSlice:b->dst_slice
              destinationLevel:b->dst_level
             destinationOrigin:MTLOriginMake(b->dst_origin.x, b->dst_origin.y, b->dst_origin.z)];
      break;
    }
    case WMTBlitCommandCopyTexture: {
      const struct wmtcmd_blit_copy_texture *b = (const void *)next;
      blit_hazard(e, (id)b->src, (id)b->dst);
      [encoder copyFromTexture:(id<MTLTexture>)b->src toTexture:(id<MTLTexture>)b->dst];
      break;
    }
    case WMTBlitCommandGenerateMipmaps: {
      const struct wmtcmd_blit_generate_mipmaps *b = (const void *)next;
      blit_hazard(e, (id)b->texture, (id)b->texture);
      [encoder generateMipmapsForTexture:(id<MTLTexture>)b->texture];
      break;
    }
    case WMTBlitCommandUpdateFence: {
      const struct wmtcmd_blit_fence_op *f = (const void *)next;
      [encoder updateFence:(id<MTLFence>)f->fence afterEncoderStages:blit_stages];
      break;
    }
    case WMTBlitCommandWaitForFence: {
      const struct wmtcmd_blit_fence_op *f = (const void *)next;
      [encoder waitForFence:(id<MTLFence>)f->fence beforeEncoderStages:blit_stages];
      break;
    }
    case WMTBlitCommandFillBuffer: {
      const struct wmtcmd_blit_fillbuffer *b = (const void *)next;
      blit_hazard(e, 0, (id)b->buffer);
      [encoder fillBuffer:(id<MTLBuffer>)b->buffer range:NSMakeRange(b->offset, b->length) value:b->value];
      break;
    }
    case WMTBlitCommandResolveCounters: {

      const struct wmtcmd_blit_resolvecounters *r = (const void *)next;
      compute_consume(e, (id)r->dst_buffer, MTLStageBlit, YES);
      struct d3d11_resolve_op op = {[(id<MTL4CounterHeap>)r->sample_buffer retain], NSMakeRange(r->start, r->len),
                                   [(id<MTLBuffer>)r->dst_buffer retain], r->dst_offset};
      if (!e->resolves)
        e->resolves = [[NSMutableArray alloc] init];
      [e->resolves addObject:[NSValue valueWithBytes:&op objCType:@encode(struct d3d11_resolve_op)]];
      break;
    }
    case WMTBlitCommandResetCommandsInBuffer: {
      const struct wmtcmd_blit_resetcommands *r = (const void *)next;
      blit_hazard(e, nil, (id)r->indirect_command_buffer);
      [encoder resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)r->indirect_command_buffer
                           withRange:NSMakeRange(r->location, r->length)];
      break;
    }
    }
    next = next->next.ptr;
  }
}

bool
d3d11_m4_is_encoder(id obj) {
  return [obj isKindOfClass:[D3D11M4RenderEncoder class]] || [obj isKindOfClass:[D3D11M4ComputeEncoder class]];
}

void
d3d11_m4_encoder_end(id obj) {
  if ([obj isKindOfClass:[D3D11M4RenderEncoder class]]) {
    D3D11M4RenderEncoder *e = (D3D11M4RenderEncoder *)obj;
    [e->enc endEncoding];
    [e->cb->queue commitPending:&e->trk];
    if (__builtin_expect(e->taa_pending, 0)) {
      D3D11M4State *ms = d3d11_m4_state(e->cb->queue->device);
      m4_taa_execute_job(e->cb->queue->device, ms->compiler, e->cb->cb, &e->taa_job, (M4TaaUseResFn)cb_use_res, e->cb);
      m4_taa_release_job(&e->taa_job);
      e->taa_pending = NO;
    }
    return;
  }
  D3D11M4ComputeEncoder *e = (D3D11M4ComputeEncoder *)obj;
  for (size_t i = 0; i < e->end_samples_n; i++) {
    [e->enc writeTimestampWithGranularity:MTL4TimestampGranularityPrecise
                                 intoHeap:e->end_samples[i].heap
                                  atIndex:e->end_samples[i].index];
    [e->end_samples[i].heap release];
  }
  e->end_samples_n = 0;
  id<MTLFence> resolve_wait = nil;
  if (e->resolves.count > 0) {
    if (e->cb->pending_resolve_fence) {
      [e->enc waitForFence:e->cb->pending_resolve_fence beforeEncoderStages:MTLStageBlit];
      [e->cb->pending_resolve_fence release];
      e->cb->pending_resolve_fence = nil;
    }
    resolve_wait = [e->cb->queue->device newFence];
    if (resolve_wait)
      [e->enc updateFence:resolve_wait afterEncoderStages:MTLStageBlit | MTLStageDispatch];
  }
  [e->enc endEncoding];
  [e->cb->queue commitPending:&e->trk];
  for (NSValue *v in e->resolves) {
    struct d3d11_resolve_op op;
    [v getValue:&op];
    cb_use_res(e->cb, op.heap);
    cb_use_res(e->cb, op.dst);
    id<MTLFence> resolve_done = [e->cb->queue->device newFence];
    MTL4BufferRange range = MTL4BufferRangeMake([op.dst gpuAddress] + op.dst_offset, [op.dst length] - op.dst_offset);
    [e->cb->cb resolveCounterHeap:op.heap
                        withRange:op.range
                       intoBuffer:range
                        waitFence:resolve_wait
                      updateFence:resolve_done];
    [resolve_wait release];
    resolve_wait = resolve_done;
    [op.heap release];
    [op.dst release];
  }
  if (resolve_wait) {
    [e->cb->pending_resolve_fence release];
    e->cb->pending_resolve_fence = resolve_wait;
  }
  [e->resolves removeAllObjects];
}

id
d3d11_m4_new_temporal_scaler(id<MTLDevice> device, id desc) {
  D3D11M4State *s = d3d11_m4_state(device);
  return (id)[(MTLFXTemporalScalerDescriptor *)desc newTemporalScalerWithDevice:device compiler:s->compiler];
}

id
d3d11_m4_new_spatial_scaler(id<MTLDevice> device, id desc) {
  D3D11M4State *s = d3d11_m4_state(device);
  return (id)[(MTLFXSpatialScalerDescriptor *)desc newSpatialScalerWithDevice:device compiler:s->compiler];
}

static void
cb_use_scaler_resources(D3D11M4CommandBuffer *c, id scaler) {
  if ([scaler conformsToProtocol:@protocol(MTLFXTemporalScalerBase)]) {
    id<MTLFXTemporalScalerBase> ts = (id<MTLFXTemporalScalerBase>)scaler;
    cb_use_res(c, ts.colorTexture);
    cb_use_res(c, ts.outputTexture);
    cb_use_res(c, ts.depthTexture);
    cb_use_res(c, ts.motionTexture);
    cb_use_res(c, ts.exposureTexture);
    if ([ts respondsToSelector:@selector(reactiveMaskTexture)])
      cb_use_res(c, ts.reactiveMaskTexture);
  } else if ([scaler conformsToProtocol:@protocol(MTLFXSpatialScalerBase)]) {
    id<MTLFXSpatialScalerBase> ss = (id<MTLFXSpatialScalerBase>)scaler;
    cb_use_res(c, ss.colorTexture);
    cb_use_res(c, ss.outputTexture);
  }
}

void
d3d11_m4_cb_encode_scaler(id obj, id scaler) {
  D3D11M4CommandBuffer *c = (D3D11M4CommandBuffer *)obj;
  D3D11M4Queue *q = c->queue;

  if ([(id<MTLFXSpatialScalerBase>)scaler fence]) {
    [c prepareEncoder];
    if (__builtin_expect(m4_taa_fsr4_for_scaler_enabled(), 0) &&
        m4_taa_try_fsr4_for_scaler(q->device, c->cb, scaler, (M4TaaUseResFn)cb_use_res, c))
      return;
    cb_use_scaler_resources(c, scaler);
    [(id<MTL4FXTemporalScaler>)scaler encodeToCommandBuffer:c->cb];
    return;
  }

  if (!q->order)
    q->order = [q->device newSharedEvent];
  [c prepareEncoder];
  [c closeSegment:NO];
  uint64_t v = ++q->order_value;
  [q->queue signalEvent:q->order value:v];
  [q->queue waitForEvent:q->order value:v];
  [c beginSegment];
  c->segment_has_work = YES;
  if (__builtin_expect(!m4_taa_fsr4_for_scaler_enabled() ||
                       !m4_taa_try_fsr4_for_scaler(q->device, c->cb, scaler, (M4TaaUseResFn)cb_use_res, c), 1)) {
    cb_use_scaler_resources(c, scaler);
    [(id<MTL4FXTemporalScaler>)scaler encodeToCommandBuffer:c->cb];
  }
  [c closeSegment:NO];
  v = ++q->order_value;
  [q->queue signalEvent:q->order value:v];
  [q->queue waitForEvent:q->order value:v];
  [c beginSegment];
  [q clearHazards];
}

id
d3d11_m4_new_timestamp_heap(id<MTLDevice> device, uint64_t count) {
  return d3d11_m4_timestamp_new_heap(device, count);
}

void
d3d11_m4_resolve_counter_range(id sample_buffer, uint64_t start, uint64_t len, void *data_out, uint64_t data_length) {
  d3d11_m4_timestamp_resolve_range(sample_buffer, start, len, data_out, data_length);
}

void
d3d11_m4_tag_function(id fn, id<MTLLibrary> library, NSString *name, MTLFunctionConstantValues *constants) {
  if (!fn || !library || !d3d11_m4_enabled([library device]))
    return;
  d3d11_m4_func_meta_tag(fn, library, name, constants);
}

static MTL4FunctionDescriptor *
m4_func_desc(obj_handle_t handle) {
  return d3d11_m4_func_meta_copy_desc((id)handle);
}

id
d3d11_m4_new_library_with_source(id<MTLDevice> device, NSString *source, MTLCompileOptions *options, NSError **err) {
  MTL4LibraryDescriptor *ld = [[MTL4LibraryDescriptor alloc] init];
  ld.source = source;
  ld.options = options;
  tessera_post_shader_task_add(1);
  id lib = [d3d11_m4_state(device)->compiler newLibraryWithDescriptor:ld error:err];
  tessera_post_shader_task_sub(1);
  [ld release];
  return lib;
}

@interface D3D11M4Archive : NSObject {
@public
  id<MTL4Archive> archive;
  id<MTL4PipelineDataSetSerializer> serializer;
  id<MTL4Compiler> compiler;
}
@end

@implementation D3D11M4Archive
- (void)dealloc {
  [archive release];
  [serializer release];
  [compiler release];
  [super dealloc];
}
@end

id
d3d11_m4_new_binary_archive(id<MTLDevice> device, NSURL *url, NSError **err) {
  D3D11M4Archive *a = [[D3D11M4Archive alloc] init];
  if (url && [[NSFileManager defaultManager] fileExistsAtPath:[url path]]) {
    NSError *ignore = nil;
    a->archive = [device newArchiveWithURL:url error:&ignore];
  }
  MTL4PipelineDataSetSerializerDescriptor *sd = [[MTL4PipelineDataSetSerializerDescriptor alloc] init];
  sd.configuration = MTL4PipelineDataSetSerializerConfigurationCaptureBinaries;
  a->serializer = [device newPipelineDataSetSerializerWithDescriptor:sd];
  [sd release];
  MTL4CompilerDescriptor *cd = [[MTL4CompilerDescriptor alloc] init];
  cd.pipelineDataSetSerializer = a->serializer;
  a->compiler = [device newCompilerWithDescriptor:cd error:err];
  [cd release];
  if (!a->compiler) {
    [a release];
    return nil;
  }
  return a;
}

bool
d3d11_m4_is_archive(id obj) {
  return [obj isKindOfClass:[D3D11M4Archive class]];
}

bool
d3d11_m4_archive_serialize(id archive, NSURL *url, NSError **err) {
  return [((D3D11M4Archive *)archive)->serializer serializeAsArchiveAndFlushToURL:url error:err];
}

static NSError *
miss_error(void) {
  return [NSError errorWithDomain:@"D3D11M4Archive"
                             code:1
                         userInfo:@{NSLocalizedDescriptionKey : @"pipeline not found in the archive"}];
}

static id
m4_compile(id<MTLDevice> device, obj_handle_t serialize_to, const void *lookups, uint8_t nlookups, bool fail_on_miss,
           MTL4PipelineDescriptor *desc, int kind, NSError **err) {
  D3D11M4State *state = d3d11_m4_state(device);
  BOOL use_auto_archive = NO;
  id<MTL4Compiler> compiler = state->compiler;
  if (serialize_to && d3d11_m4_is_archive((id)serialize_to) && ((D3D11M4Archive *)serialize_to)->compiler) {
    compiler = ((D3D11M4Archive *)serialize_to)->compiler;
  } else if (!fail_on_miss && state->pso_archive_compiler) {
    compiler = state->pso_archive_compiler;
    use_auto_archive = YES;
  }
  NSMutableArray *archives = nil;
  const obj_handle_t *handles = lookups;
  for (unsigned i = 0; handles && i < nlookups; i++) {
    if (!d3d11_m4_is_archive((id)handles[i]) || !((D3D11M4Archive *)handles[i])->archive)
      continue;
    if (!archives)
      archives = [NSMutableArray array];
    [archives addObject:((D3D11M4Archive *)handles[i])->archive];
  }
  if ((!archives || !archives.count) && (state->pso_delta_archive || state->pso_archive)) {
    if (!archives)
      archives = [NSMutableArray array];
    if (state->pso_delta_archive)
      [archives addObject:state->pso_delta_archive];
    if (state->pso_archive)
      [archives addObject:state->pso_archive];
  }
  id pso = nil;
  if (fail_on_miss) {
    for (id<MTL4Archive> a in archives) {
      NSError *local = nil;
      pso = kind == 0 ? (id)[a newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)desc error:&local]
                      : (id)[a newRenderPipelineStateWithDescriptor:desc error:&local];
      if (pso)
        break;
    }
    if (!pso && err)
      *err = miss_error();
  } else {
    MTL4CompilerTaskOptions *opts = nil;
    if (archives.count) {
      opts = [[[MTL4CompilerTaskOptions alloc] init] autorelease];
      opts.lookupArchives = archives;
    }
    atomic_fetch_add_explicit(&state->pso_in_flight, 1, memory_order_acq_rel);
    tessera_post_shader_task_add(1);
    pso = kind == 0 ? (id)[compiler newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)desc
                                                  compilerTaskOptions:opts
                                                                error:err]
                    : (id)[compiler newRenderPipelineStateWithDescriptor:desc compilerTaskOptions:opts error:err];
    tessera_post_shader_task_sub(1);
    uint32_t rem = atomic_fetch_sub_explicit(&state->pso_in_flight, 1, memory_order_acq_rel) - 1;
    if (pso && use_auto_archive) {
      uint64_t dirty = atomic_fetch_add_explicit(&state->pso_dirty, 1, memory_order_acq_rel) + 1;
      atomic_store_explicit(&state->pso_last_compile_ms, d3d11_m4_now_ms(), memory_order_relaxed);
      if (dirty >= 16 && rem == 0 &&
          atomic_exchange_explicit(&state->pso_flush_queued, 1, memory_order_acq_rel) == 0) {
        [state retain];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(3500LL * NSEC_PER_MSEC)),
                       d3d11_m4_archive_queue(), ^{
          d3d11_m4_flush_pso_archive(state, NO);
          atomic_store_explicit(&state->pso_flush_queued, 0, memory_order_release);
          [state release];
        });
      }
    }
  }
  if (pso)
    atomic_fetch_add_explicit(&g_stat_psos, 1, memory_order_relaxed);
  return pso;
}

static inline MTL4IndirectCommandBufferSupportState
m4_icb(bool v) {
  return v ? MTL4IndirectCommandBufferSupportStateEnabled : MTL4IndirectCommandBufferSupportStateDisabled;
}

static void
m4_colors(MTL4RenderPipelineColorAttachmentDescriptorArray *arr, const struct WMTColorAttachmentBlendInfo *c) {
  for (unsigned i = 0; i < 8; i++) {
    MTLPixelFormat pf = to_metal_pixel_format(c[i].pixel_format);
    if (pf == MTLPixelFormatInvalid)
      continue;
    MTL4RenderPipelineColorAttachmentDescriptor *a = arr[i];
    a.pixelFormat = pf;
    a.blendingState = c[i].blending_enabled ? MTL4BlendStateEnabled : MTL4BlendStateDisabled;
    a.writeMask = (MTLColorWriteMask)c[i].write_mask;
    a.alphaBlendOperation = (MTLBlendOperation)c[i].alpha_blend_operation;
    a.rgbBlendOperation = (MTLBlendOperation)c[i].rgb_blend_operation;
    a.sourceRGBBlendFactor = (MTLBlendFactor)c[i].src_rgb_blend_factor;
    a.sourceAlphaBlendFactor = (MTLBlendFactor)c[i].src_alpha_blend_factor;
    a.destinationRGBBlendFactor = (MTLBlendFactor)c[i].dst_rgb_blend_factor;
    a.destinationAlphaBlendFactor = (MTLBlendFactor)c[i].dst_alpha_blend_factor;
  }
}

id
d3d11_m4_new_compute_pso(id<MTLDevice> device, const struct WMTComputePipelineInfo *info, NSError **err) {
  id pso = nil;
  NSError *local_err = nil;
  @autoreleasepool {
    MTL4FunctionDescriptor *fd = m4_func_desc(info->compute_function);
    if (!fd)
      return nil;
    MTL4ComputePipelineDescriptor *d = [[MTL4ComputePipelineDescriptor alloc] init];
    d.computeFunctionDescriptor = fd;
    d.threadGroupSizeIsMultipleOfThreadExecutionWidth = info->tgsize_is_multiple_of_sgwidth;
    d.supportIndirectCommandBuffers = m4_icb(info->support_indirect_command_buffers);
    pso = m4_compile(device, info->binary_archive_for_serialization, info->binary_archives_for_lookup.ptr,
                     info->num_binary_archives_for_lookup, info->fail_on_binary_archive_miss, d, 0, &local_err);
    [d release];
    [fd release];
    if (!pso && local_err)
      [local_err retain];
  }
  if (err)
    *err = [local_err autorelease];
  else
    [local_err release];
  return pso;
}

id
d3d11_m4_new_render_pso(id<MTLDevice> device, const struct WMTRenderPipelineInfo *info, NSError **err,
                       bool *fallback_m3) {
  id pso = nil;
  NSError *local_err = nil;
  bool fb = false;
  @autoreleasepool {
    MTL4FunctionDescriptor *vf = m4_func_desc(info->vertex_function);
    MTL4FunctionDescriptor *ff = m4_func_desc(info->fragment_function);
    if (info->logic_operation_enabled || !vf || (info->fragment_function && !ff)) {
      [vf release];
      [ff release];
      fb = true;
    } else {
      MTL4RenderPipelineDescriptor *d = [[MTL4RenderPipelineDescriptor alloc] init];
      d.vertexFunctionDescriptor = vf;
      d.fragmentFunctionDescriptor = ff;
      m4_colors(d.colorAttachments, info->colors);
      d.alphaToCoverageState =
          info->alpha_to_coverage_enabled ? MTL4AlphaToCoverageStateEnabled : MTL4AlphaToCoverageStateDisabled;
      d.rasterizationEnabled = info->rasterization_enabled;
      d.rasterSampleCount = info->raster_sample_count ? info->raster_sample_count : 1;
      d.inputPrimitiveTopology = (MTLPrimitiveTopologyClass)info->input_primitive_topology;
      d.supportIndirectCommandBuffers = m4_icb(info->support_indirect_command_buffers);
      pso = m4_compile(device, info->binary_archive_for_serialization, info->binary_archives_for_lookup.ptr,
                       info->num_binary_archives_for_lookup, info->fail_on_binary_archive_miss, d, 1, &local_err);
      [d release];
      [vf release];
      [ff release];
      if (!pso && local_err)
        [local_err retain];
    }
  }
  if (fb) {
    *fallback_m3 = true;
    return nil;
  }
  if (err)
    *err = [local_err autorelease];
  else
    [local_err release];
  return pso;
}

id
d3d11_m4_new_mesh_pso(id<MTLDevice> device, const struct WMTMeshRenderPipelineInfo *info, NSError **err,
                     bool *fallback_m3) {
  id pso = nil;
  NSError *local_err = nil;
  bool fb = false;
  @autoreleasepool {
    MTL4FunctionDescriptor *of = m4_func_desc(info->object_function);
    MTL4FunctionDescriptor *mf = m4_func_desc(info->mesh_function);
    MTL4FunctionDescriptor *ff = m4_func_desc(info->fragment_function);
    if (info->logic_operation_enabled || !mf || (info->object_function && !of) ||
        (info->fragment_function && !ff)) {
      [of release];
      [mf release];
      [ff release];
      fb = true;
    } else {
      MTL4MeshRenderPipelineDescriptor *d = [[MTL4MeshRenderPipelineDescriptor alloc] init];
      d.objectFunctionDescriptor = of;
      d.meshFunctionDescriptor = mf;
      d.fragmentFunctionDescriptor = ff;
      m4_colors(d.colorAttachments, info->colors);
      d.alphaToCoverageState =
          info->alpha_to_coverage_enabled ? MTL4AlphaToCoverageStateEnabled : MTL4AlphaToCoverageStateDisabled;
      d.rasterizationEnabled = info->rasterization_enabled;
      d.rasterSampleCount = info->raster_sample_count ? info->raster_sample_count : 1;
      d.payloadMemoryLength = info->payload_memory_length;
      d.meshThreadgroupSizeIsMultipleOfThreadExecutionWidth = info->mesh_tgsize_is_multiple_of_sgwidth;
      d.objectThreadgroupSizeIsMultipleOfThreadExecutionWidth = info->object_tgsize_is_multiple_of_sgwidth;
      d.supportIndirectCommandBuffers = m4_icb(info->support_indirect_command_buffers);
      pso = m4_compile(device, info->binary_archive_for_serialization, info->binary_archives_for_lookup.ptr,
                       info->num_binary_archives_for_lookup, info->fail_on_binary_archive_miss, d, 1, &local_err);
      [d release];
      [of release];
      [mf release];
      [ff release];
      if (!pso && local_err)
        [local_err retain];
    }
  }
  if (fb) {
    *fallback_m3 = true;
    return nil;
  }
  if (err)
    *err = [local_err autorelease];
  else
    [local_err release];
  return pso;
}

id
d3d11_m4_new_tile_pso(id<MTLDevice> device, const struct WMTTileRenderPipelineInfo *info, NSError **err) {
  id pso = nil;
  NSError *local_err = nil;
  @autoreleasepool {
    MTL4FunctionDescriptor *tf = m4_func_desc(info->tile_function);
    if (!tf)
      return nil;
    MTL4TileRenderPipelineDescriptor *d = [[MTL4TileRenderPipelineDescriptor alloc] init];
    d.tileFunctionDescriptor = tf;
    for (unsigned i = 0; i < 8; i++) {
      MTLPixelFormat pf = to_metal_pixel_format(info->color_formats[i]);
      if (pf != MTLPixelFormatInvalid)
        d.colorAttachments[i].pixelFormat = pf;
    }
    d.rasterSampleCount = info->raster_sample_count ? info->raster_sample_count : 1;
    d.threadgroupSizeMatchesTileSize = info->tgsize_matches_tile_size;
    pso = m4_compile(device, info->binary_archive_for_serialization, info->binary_archives_for_lookup.ptr,
                     info->num_binary_archives_for_lookup, info->fail_on_binary_archive_miss, d, 1, &local_err);
    [d release];
    [tf release];
    if (!pso && local_err)
      [local_err retain];
  }
  if (err)
    *err = [local_err autorelease];
  else
    [local_err release];
  return pso;
}
