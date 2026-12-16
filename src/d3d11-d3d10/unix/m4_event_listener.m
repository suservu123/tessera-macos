#import "m4_event_listener.h"
#import <CoreFoundation/CFRunLoop.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#ifndef D3D11_M4_NATIVE
extern int NtSetEvent(void *handle, void *prev_state);
#endif

@interface D3D11M4EventListener : NSObject {
@public
  pthread_mutex_t mu;
  pthread_cond_t cv;
  CFRunLoopRef runloop_ref;
  MTLSharedEventListener *shared_listener;
  BOOL destroyed;
  BOOL running;
}
@end

@implementation D3D11M4EventListener
- (instancetype)init {
  self = [super init];
  if (self) {
    pthread_mutex_init(&mu, NULL);
    pthread_cond_init(&cv, NULL);
    shared_listener = [[MTLSharedEventListener alloc] init];
  }
  return self;
}

- (void)dealloc {
  if (runloop_ref) {
    CFRelease(runloop_ref);
    runloop_ref = NULL;
  }
  [shared_listener release];
  shared_listener = nil;
  pthread_cond_destroy(&cv);
  pthread_mutex_destroy(&mu);
  [super dealloc];
}
@end

typedef struct {
  uint64_t handle;
  D3D11M4EventListener *obj;
} D3D11M4EventSlot;

static pthread_mutex_t g_ev_tab_lock = PTHREAD_MUTEX_INITIALIZER;
static D3D11M4EventSlot *g_ev_tab;
static size_t g_ev_tab_n, g_ev_tab_cap;
static uint64_t g_ev_next_handle = 1;

static D3D11M4EventListener *
ev_lookup_retained(uint64_t handle) {
  if (!handle)
    return nil;
  D3D11M4EventListener *res = nil;
  pthread_mutex_lock(&g_ev_tab_lock);
  for (size_t i = 0; i < g_ev_tab_n; i++) {
    if (g_ev_tab[i].handle == handle) {
      res = [g_ev_tab[i].obj retain];
      break;
    }
  }
  pthread_mutex_unlock(&g_ev_tab_lock);
  return res;
}

uint64_t
d3d11_m4_event_listener_create(void) {
  D3D11M4EventListener *q = [[D3D11M4EventListener alloc] init];
  if (!q)
    return 0;
  pthread_mutex_lock(&g_ev_tab_lock);
  if (g_ev_tab_n == g_ev_tab_cap) {
    size_t ncap = g_ev_tab_cap ? g_ev_tab_cap * 2 : 16;
    D3D11M4EventSlot *nt = realloc(g_ev_tab, ncap * sizeof(*nt));
    if (!nt) {
      pthread_mutex_unlock(&g_ev_tab_lock);
      [q release];
      return 0;
    }
    g_ev_tab = nt;
    g_ev_tab_cap = ncap;
  }
  uint64_t h = g_ev_next_handle++;
  if (h == 0)
    h = g_ev_next_handle++;
  g_ev_tab[g_ev_tab_n].handle = h;
  g_ev_tab[g_ev_tab_n].obj = q;
  g_ev_tab_n++;
  pthread_mutex_unlock(&g_ev_tab_lock);
  return h;
}

void
d3d11_m4_event_listener_start(uint64_t handle) {
  D3D11M4EventListener *q = nil;
  pthread_mutex_lock(&g_ev_tab_lock);
  for (size_t i = 0; i < g_ev_tab_n; i++) {
    if (g_ev_tab[i].handle == handle) {
      q = [g_ev_tab[i].obj retain];
      break;
    }
  }
  if (q) {
    pthread_mutex_lock(&q->mu);
    if (q->destroyed || q->running) {
      pthread_mutex_unlock(&q->mu);
      pthread_mutex_unlock(&g_ev_tab_lock);
      [q release];
      return;
    }
    CFRunLoopRef rl = CFRunLoopGetCurrent();
    CFRetain(rl);
    q->runloop_ref = rl;
    q->running = YES;
    pthread_cond_broadcast(&q->cv);
    pthread_mutex_unlock(&q->mu);
  }
  pthread_mutex_unlock(&g_ev_tab_lock);
  if (!q)
    return;

  CFRunLoopRef rl = q->runloop_ref;
  CFRunLoopSourceContext source_context = {0};
  CFRunLoopSourceRef source = CFRunLoopSourceCreate(NULL, 0, &source_context);
  CFRunLoopAddSource(rl, source, kCFRunLoopCommonModes);
  CFRunLoopPerformBlock(rl, kCFRunLoopCommonModes, ^{
    pthread_mutex_lock(&q->mu);
    BOOL d = q->destroyed;
    pthread_mutex_unlock(&q->mu);
    if (d)
      CFRunLoopStop(rl);
  });
  CFRunLoopRun();
  CFRunLoopRemoveSource(rl, source, kCFRunLoopCommonModes);
  CFRelease(source);

  pthread_mutex_lock(&q->mu);
  q->running = NO;
  CFRunLoopRef old_rl = q->runloop_ref;
  q->runloop_ref = NULL;
  pthread_cond_broadcast(&q->cv);
  pthread_mutex_unlock(&q->mu);
  if (old_rl)
    CFRelease(old_rl);
  [q release];
}

void
d3d11_m4_event_listener_destroy(uint64_t handle) {
  if (!handle)
    return;
  D3D11M4EventListener *q = nil;
  pthread_mutex_lock(&g_ev_tab_lock);
  for (size_t i = 0; i < g_ev_tab_n; i++) {
    if (g_ev_tab[i].handle == handle) {
      q = g_ev_tab[i].obj;
      g_ev_tab[i] = g_ev_tab[--g_ev_tab_n];
      break;
    }
  }
  pthread_mutex_unlock(&g_ev_tab_lock);
  if (!q)
    return;

  pthread_mutex_lock(&q->mu);
  q->destroyed = YES;
  if (q->runloop_ref) {
    CFRunLoopRef rl = (CFRunLoopRef)CFRetain(q->runloop_ref);
    CFRunLoopPerformBlock(rl, kCFRunLoopCommonModes, ^{
      CFRunLoopStop(rl);
    });
    CFRunLoopStop(rl);
    CFRunLoopWakeUp(rl);
    CFRelease(rl);
  }
  pthread_cond_broadcast(&q->cv);
  while (q->running)
    pthread_cond_wait(&q->cv, &q->mu);
  pthread_mutex_unlock(&q->mu);
  [q release];
}

void
d3d11_m4_event_listener_notify(id<MTLSharedEvent> event, uint64_t handle, void *nt_event_handle, uint64_t value) {
  D3D11M4EventListener *q = ev_lookup_retained(handle);
  if (!event || !q) {
    [q release];
    return;
  }
  [event notifyListener:q->shared_listener
                atValue:value
                  block:^(id<MTLSharedEvent> _e, uint64_t _v) {
                    (void)_e;
                    (void)_v;
                    pthread_mutex_lock(&q->mu);
                    while (!q->runloop_ref && !q->destroyed)
                      pthread_cond_wait(&q->cv, &q->mu);
                    CFRunLoopRef rl = q->runloop_ref;
                    if (rl && !q->destroyed) {
                      CFRetain(rl);
                      CFRunLoopPerformBlock(rl, kCFRunLoopCommonModes, ^{
#ifndef D3D11_M4_NATIVE
                        NtSetEvent(nt_event_handle, NULL);
#else
                        (void)nt_event_handle;
#endif
                      });
                      CFRunLoopWakeUp(rl);
                      CFRelease(rl);
                    }
                    pthread_mutex_unlock(&q->mu);
                  }];
  [q release];
}
