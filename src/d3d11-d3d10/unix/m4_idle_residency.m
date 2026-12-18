#import "m4_idle_residency.h"
#import <QuartzCore/QuartzCore.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <time.h>

struct D3D11M4IdleResidency {
  id<MTLResidencySet> residency;
  os_unfair_lock *state_lock;
  d3d11_m4_idle_flush_fn flush_cb;
  void *flush_ctx;
  _Atomic double last_submit_time;
  _Atomic uint32_t mem_pressure;
  _Atomic bool stop;
  dispatch_source_t mem_pressure_src;
  dispatch_semaphore_t mem_cancel_sem;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  pthread_t thread;
  BOOL thread_started;
};

static qos_class_t
d3d11_housekeeping_qos(void) {
  const char *e = getenv("D3D12MTL_ECORE_HOUSEKEEPING");
  return (e && e[0] == '0') ? QOS_CLASS_UTILITY : QOS_CLASS_BACKGROUND;
}

static void *
idle_residency_thread_main(void *arg) {
  D3D11M4IdleResidency *hb = (D3D11M4IdleResidency *)arg;
  pthread_setname_np("d3d11.residency_hb");
  pthread_set_qos_class_self_np(d3d11_housekeeping_qos(), 0);
  pthread_mutex_lock(&hb->mu);
  while (!atomic_load_explicit(&hb->stop, memory_order_acquire)) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 500000000L;
    if (ts.tv_nsec >= 1000000000L) {
      ts.tv_sec += 1;
      ts.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(&hb->cv, &hb->mu, &ts);
    if (atomic_load_explicit(&hb->stop, memory_order_acquire))
      break;
    pthread_mutex_unlock(&hb->mu);
    const double now = CACurrentMediaTime();
    const double idle = now - atomic_load_explicit(&hb->last_submit_time, memory_order_acquire);
    if (idle >= 0.5 && idle <= 180.0 &&
        atomic_load_explicit(&hb->mem_pressure, memory_order_acquire) < 2u &&
        hb->residency) {
      @autoreleasepool {
        if (hb->flush_cb)
          hb->flush_cb(hb->flush_ctx);
        os_unfair_lock_lock(hb->state_lock);
        [hb->residency requestResidency];
        os_unfair_lock_unlock(hb->state_lock);
      }
    }
    pthread_mutex_lock(&hb->mu);
  }
  pthread_mutex_unlock(&hb->mu);
  return NULL;
}

D3D11M4IdleResidency *
d3d11_m4_idle_residency_start(id<MTLResidencySet> residency, os_unfair_lock *state_lock,
                              d3d11_m4_idle_flush_fn flush_cb, void *flush_ctx) {
  const char *env = getenv("MULLION_RESIDENCY_HEARTBEAT");
  if (env && env[0] == '0')
    return NULL;
  if (!residency || !state_lock)
    return NULL;
  D3D11M4IdleResidency *hb = calloc(1, sizeof(*hb));
  if (!hb)
    return NULL;
  hb->residency = residency;
  hb->state_lock = state_lock;
  hb->flush_cb = flush_cb;
  hb->flush_ctx = flush_ctx;
  atomic_init(&hb->last_submit_time, CACurrentMediaTime());
  atomic_init(&hb->mem_pressure, 0u);
  atomic_init(&hb->stop, false);
  pthread_mutex_init(&hb->mu, NULL);
  pthread_cond_init(&hb->cv, NULL);

  dispatch_source_t src = dispatch_source_create(
      DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
      DISPATCH_MEMORYPRESSURE_NORMAL | DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL,
      dispatch_get_global_queue(d3d11_housekeeping_qos(), 0));
  if (src) {
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    hb->mem_pressure_src = src;
    hb->mem_cancel_sem = sem;
    dispatch_source_set_event_handler(src, ^{
      unsigned long f = dispatch_source_get_data(src);
      uint32_t lvl = (f & DISPATCH_MEMORYPRESSURE_CRITICAL) ? 2u
                   : (f & DISPATCH_MEMORYPRESSURE_WARN) ? 1u
                   : 0u;
      atomic_store_explicit(&hb->mem_pressure, lvl, memory_order_release);
    });
    dispatch_source_set_cancel_handler(src, ^{
      if (sem)
        dispatch_semaphore_signal(sem);
    });
    dispatch_resume(src);
  }

  if (pthread_create(&hb->thread, NULL, idle_residency_thread_main, hb) == 0) {
    hb->thread_started = YES;
  } else {
    d3d11_m4_idle_residency_stop(hb);
    return NULL;
  }
  return hb;
}

void
d3d11_m4_idle_residency_note_submit(D3D11M4IdleResidency *hb) {
  if (!hb)
    return;
  atomic_store_explicit(&hb->last_submit_time, CACurrentMediaTime(), memory_order_release);
}

void
d3d11_m4_idle_residency_stop(D3D11M4IdleResidency *hb) {
  if (!hb)
    return;
  if (hb->mem_pressure_src) {
    dispatch_source_cancel(hb->mem_pressure_src);
    if (hb->mem_cancel_sem) {
      dispatch_semaphore_wait(hb->mem_cancel_sem, DISPATCH_TIME_FOREVER);
      dispatch_release(hb->mem_cancel_sem);
      hb->mem_cancel_sem = nil;
    }
    dispatch_release(hb->mem_pressure_src);
    hb->mem_pressure_src = nil;
  }
  pthread_mutex_lock(&hb->mu);
  atomic_store_explicit(&hb->stop, true, memory_order_release);
  pthread_cond_broadcast(&hb->cv);
  pthread_mutex_unlock(&hb->mu);
  if (hb->thread_started) {
    pthread_join(hb->thread, NULL);
    hb->thread_started = NO;
  }
  pthread_cond_destroy(&hb->cv);
  pthread_mutex_destroy(&hb->mu);
  free(hb);
}

bool
d3d11_m4_idle_residency_is_active(const D3D11M4IdleResidency *hb) {
  return hb != NULL && hb->thread_started && !atomic_load_explicit(&hb->stop, memory_order_acquire);
}

uint32_t
d3d11_m4_idle_residency_pressure(const D3D11M4IdleResidency *hb) {
  if (!hb)
    return 0u;
  return atomic_load_explicit(&hb->mem_pressure, memory_order_acquire);
}
