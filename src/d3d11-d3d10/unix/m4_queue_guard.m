#import "m4_queue_guard.h"
#include <stdlib.h>

D3D11M4QueueGuard *
d3d11_m4_queue_guard_create(void *queue_raw, d3d11_m4_queue_forget_fn forget_fn, id<MTLSharedEvent> recycle) {
  D3D11M4QueueGuard *g = calloc(1, sizeof(*g));
  if (!g)
    return NULL;
  atomic_init(&g->refs, 1u);
  atomic_init(&g->alive, 1u);
  g->lock = OS_UNFAIR_LOCK_INIT;
  g->queue_raw = queue_raw;
  g->forget_fn = forget_fn;
  g->recycle = [recycle retain];
  atomic_init(&g->next_value, 0ull);
  atomic_init(&g->inflight, 0);
  atomic_init(&g->open_cbs, 0);
  return g;
}

D3D11M4QueueGuard *
d3d11_m4_queue_guard_retain(D3D11M4QueueGuard *g) {
  if (!g)
    return NULL;
  atomic_fetch_add_explicit(&g->refs, 1u, memory_order_relaxed);
  return g;
}

void
d3d11_m4_queue_guard_release(D3D11M4QueueGuard *g) {
  if (!g)
    return;
  if (atomic_fetch_sub_explicit(&g->refs, 1u, memory_order_acq_rel) == 1u) {
    [g->recycle release];
    free(g);
  }
}

void
d3d11_m4_queue_guard_mark_dead(D3D11M4QueueGuard *g) {
  if (!g)
    return;
  os_unfair_lock_lock(&g->lock);
  atomic_store_explicit(&g->alive, 0u, memory_order_release);
  g->queue_raw = NULL;
  g->forget_fn = NULL;
  os_unfair_lock_unlock(&g->lock);
}

void
d3d11_m4_queue_guard_forget(D3D11M4QueueGuard *g, const void *key) {
  if (!g || !key)
    return;
  if (atomic_load_explicit(&g->alive, memory_order_acquire) == 0u)
    return;
  os_unfair_lock_lock(&g->lock);
  if (atomic_load_explicit(&g->alive, memory_order_acquire) != 0u && g->queue_raw && g->forget_fn)
    g->forget_fn(g->queue_raw, key);
  os_unfair_lock_unlock(&g->lock);
}

bool
d3d11_m4_queue_guard_active_target(D3D11M4QueueGuard *g, uint64_t *out_target) {
  if (!g || atomic_load_explicit(&g->alive, memory_order_acquire) == 0u)
    return false;
  int inf = atomic_load_explicit(&g->inflight, memory_order_acquire);
  int open = atomic_load_explicit(&g->open_cbs, memory_order_acquire);
  if (inf <= 0 && open <= 0)
    return false;
  uint64_t t = atomic_load_explicit(&g->next_value, memory_order_acquire) + (uint64_t)(open > 0 ? open : 0);
  if (t == 0)
    t = 1;
  *out_target = t;
  return true;
}

uint64_t
d3d11_m4_queue_guard_signaled(D3D11M4QueueGuard *g) {
  if (!g || !g->recycle)
    return ~0ull;
  return g->recycle.signaledValue;
}
