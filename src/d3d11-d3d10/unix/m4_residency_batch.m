#import "m4_residency_batch.h"
#include <stdlib.h>
#include <string.h>

void
d3d11_m4_res_batch_init(D3D11M4ResBatch *b, double now) {
  memset(b, 0, sizeof(*b));
  b->last_commit_t = now;
  b->last_refill_t = now;
  b->burst_tokens = 24.0;
  atomic_init(&b->has_adds, 0u);
}

void
d3d11_m4_res_batch_destroy(D3D11M4ResBatch *b) {
  if (!b)
    return;
  for (size_t i = 0; i < b->pending_adds_n; i++)
    [b->pending_adds[i] release];
  free(b->pending_adds);
  b->pending_adds = NULL;
  b->pending_adds_n = 0;
  b->pending_adds_cap = 0;
  b->pending_add_bytes = 0;
  b->pending_removes_n = 0;
  b->pending_remove_bytes = 0;
  b->bump_dirty = NO;
  atomic_store_explicit(&b->has_adds, 0u, memory_order_relaxed);
}

bool
d3d11_m4_res_batch_stage_add(D3D11M4ResBatch *b, id alloc, uint64_t bytes) {
  if (!b || !alloc)
    return false;
  if (b->pending_adds_n == b->pending_adds_cap) {
    size_t ncap = b->pending_adds_cap ? b->pending_adds_cap * 2 : 32;
    id *na = realloc(b->pending_adds, ncap * sizeof(*na));
    if (!na)
      return false;
    b->pending_adds = na;
    b->pending_adds_cap = ncap;
  }
  b->pending_adds[b->pending_adds_n++] = [alloc retain];
  b->pending_add_bytes += bytes;
  atomic_store_explicit(&b->has_adds, 1u, memory_order_release);
  return true;
}

bool
d3d11_m4_res_batch_unstage_add(D3D11M4ResBatch *b, id alloc) {
  if (!b || !alloc)
    return false;
  for (size_t i = 0; i < b->pending_adds_n; i++) {
    if (b->pending_adds[i] == alloc) {
      [b->pending_adds[i] release];
      b->pending_adds[i] = b->pending_adds[--b->pending_adds_n];
      if (b->pending_adds_n == 0)
        b->pending_add_bytes = 0;
      atomic_store_explicit(&b->has_adds, b->pending_adds_n > 0 ? 1u : 0u, memory_order_release);
      return true;
    }
  }
  return false;
}

void
d3d11_m4_res_batch_note_remove(D3D11M4ResBatch *b, uint64_t bytes) {
  if (!b)
    return;
  b->pending_removes_n++;
  b->pending_remove_bytes += bytes;
}

void
d3d11_m4_res_batch_note_bump(D3D11M4ResBatch *b) {
  if (!b)
    return;
  b->bump_dirty = YES;
}

bool
d3d11_m4_res_batch_needs_work(const D3D11M4ResBatch *b) {
  if (!b)
    return false;
  return b->bump_dirty || b->pending_adds_n > 0 || b->pending_removes_n > 0;
}

bool
d3d11_m4_res_batch_should_commit(const D3D11M4ResBatch *b, double now, bool force) {
  if (!b)
    return false;
  if (b->bump_dirty)
    return true;
  if (force && (b->pending_adds_n > 0 || b->pending_removes_n > 0))
    return true;
  if (b->pending_adds_n >= 64 || b->pending_add_bytes >= (64ull << 20))
    return true;
  if (b->pending_adds_n > 0) {
    double dt = now > b->last_refill_t ? (now - b->last_refill_t) : 0.0;
    double tokens = b->burst_tokens + dt * 20.0;
    if (tokens >= 1.0 || (now - b->last_commit_t) >= 0.05)
      return true;
  }
  if (b->pending_removes_n >= 64 || b->pending_remove_bytes >= (16ull << 20))
    return true;
  if (b->pending_removes_n > 0 && (now - b->last_commit_t) >= 0.10)
    return true;
  return false;
}

void
d3d11_m4_res_batch_take_adds(D3D11M4ResBatch *b, id **out_adds, size_t *out_n) {
  *out_adds = b->pending_adds;
  *out_n = b->pending_adds_n;
  b->pending_adds = NULL;
  b->pending_adds_n = 0;
  b->pending_adds_cap = 0;
  b->pending_add_bytes = 0;
  atomic_store_explicit(&b->has_adds, 0u, memory_order_release);
}

void
d3d11_m4_res_batch_mark_committed(D3D11M4ResBatch *b, double now) {
  double dt = now > b->last_refill_t ? (now - b->last_refill_t) : 0.0;
  double tokens = b->burst_tokens + dt * 20.0;
  if (tokens > 24.0)
    tokens = 24.0;
  if (tokens >= 1.0)
    tokens -= 1.0;
  else
    tokens = 0.0;
  b->burst_tokens = tokens;
  b->last_refill_t = now;
  b->bump_dirty = NO;
  b->pending_removes_n = 0;
  b->pending_remove_bytes = 0;
  b->last_commit_t = now;
}
