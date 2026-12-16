#ifndef D3D11_M4_QUEUE_GUARD_H
#define D3D11_M4_QUEUE_GUARD_H

#import <Metal/Metal.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*d3d11_m4_queue_forget_fn)(void *queue_raw, const void *key);

typedef struct D3D11M4QueueGuard {
  _Atomic uint32_t refs;
  _Atomic uint8_t alive;
  os_unfair_lock lock;
  void *queue_raw;
  d3d11_m4_queue_forget_fn forget_fn;
  id<MTLSharedEvent> recycle;
  _Atomic uint64_t next_value;
  _Atomic int inflight;
  _Atomic int open_cbs;
} D3D11M4QueueGuard;

D3D11M4QueueGuard *d3d11_m4_queue_guard_create(void *queue_raw, d3d11_m4_queue_forget_fn forget_fn,
                                                id<MTLSharedEvent> recycle);
D3D11M4QueueGuard *d3d11_m4_queue_guard_retain(D3D11M4QueueGuard *g);
void d3d11_m4_queue_guard_release(D3D11M4QueueGuard *g);
void d3d11_m4_queue_guard_mark_dead(D3D11M4QueueGuard *g);
void d3d11_m4_queue_guard_forget(D3D11M4QueueGuard *g, const void *key);
bool d3d11_m4_queue_guard_active_target(D3D11M4QueueGuard *g, uint64_t *out_target);
uint64_t d3d11_m4_queue_guard_signaled(D3D11M4QueueGuard *g);

#ifdef __cplusplus
}
#endif

#endif
