#import "m4_timestamp.h"
#import <objc/runtime.h>
#include <os/lock.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  void *device;
  uint32_t live;
} D3D11M4TimestampDevBudget;

static os_unfair_lock g_ts_budget_lock = OS_UNFAIR_LOCK_INIT;
static D3D11M4TimestampDevBudget *g_ts_budgets;
static size_t g_ts_budgets_n, g_ts_budgets_cap;
static char g_ts_lease_key;

static D3D11M4TimestampDevBudget *
ts_budget_for_locked(id<MTLDevice> device, BOOL create) {
  void *key = (void *)device;
  for (size_t i = 0; i < g_ts_budgets_n; i++) {
    if (g_ts_budgets[i].device == key)
      return &g_ts_budgets[i];
  }
  if (!create)
    return NULL;
  if (g_ts_budgets_n == g_ts_budgets_cap) {
    size_t ncap = g_ts_budgets_cap ? g_ts_budgets_cap * 2 : 8;
    D3D11M4TimestampDevBudget *nb = realloc(g_ts_budgets, ncap * sizeof(*nb));
    if (!nb)
      return NULL;
    g_ts_budgets = nb;
    g_ts_budgets_cap = ncap;
  }
  D3D11M4TimestampDevBudget *b = &g_ts_budgets[g_ts_budgets_n++];
  b->device = key;
  b->live = 0;
  return b;
}

static void
ts_budget_release(id<MTLDevice> device) {
  if (!device)
    return;
  os_unfair_lock_lock(&g_ts_budget_lock);
  D3D11M4TimestampDevBudget *b = ts_budget_for_locked(device, NO);
  if (b && b->live > 0)
    b->live--;
  os_unfair_lock_unlock(&g_ts_budget_lock);
}

@interface D3D11M4TimestampLease : NSObject {
@public
  id<MTLDevice> device;
}
@end

@implementation D3D11M4TimestampLease
- (void)dealloc {
  ts_budget_release(device);
  [device release];
  [super dealloc];
}
@end

id
d3d11_m4_timestamp_new_heap(id<MTLDevice> device, uint64_t count) {
  if (!device || count == 0 || count > D3D11_M4_MAX_TIMESTAMP_COUNT)
    return nil;
  os_unfair_lock_lock(&g_ts_budget_lock);
  D3D11M4TimestampDevBudget *b = ts_budget_for_locked(device, YES);
  if (!b || b->live >= D3D11_M4_MAX_LIVE_TIMESTAMP_HEAPS) {
    os_unfair_lock_unlock(&g_ts_budget_lock);
    return nil;
  }
  b->live++;
  os_unfair_lock_unlock(&g_ts_budget_lock);

  MTL4CounterHeapDescriptor *d = [[MTL4CounterHeapDescriptor alloc] init];
  d.type = MTL4CounterHeapTypeTimestamp;
  d.count = (NSUInteger)count;
  NSError *err = nil;
  id h = [device newCounterHeapWithDescriptor:d error:&err];
  [d release];
  if (!h) {
    ts_budget_release(device);
    return nil;
  }
  D3D11M4TimestampLease *lease = [[D3D11M4TimestampLease alloc] init];
  lease->device = [device retain];
  objc_setAssociatedObject(h, &g_ts_lease_key, lease, OBJC_ASSOCIATION_RETAIN);
  [lease release];
  return h;
}

static void
ts_resolve_heap_gpu_fallback(id<MTLDevice> device, id<MTL4CounterHeap> heap, NSRange range, void *data_out,
                             uint64_t data_length) {
  if (!device || !heap || !range.length || !data_out || !data_length)
    return;
  NSUInteger entry_sz = [device sizeOfCounterHeapEntry:MTL4CounterHeapTypeTimestamp];
  if (!entry_sz)
    entry_sz = sizeof(uint64_t);
  NSUInteger total_bytes = range.length * entry_sz;
  id<MTLBuffer> dst = [device newBufferWithLength:total_bytes options:MTLResourceStorageModeShared];
  if (!dst)
    return;
  id<MTL4CommandQueue> q = [device newMTL4CommandQueue];
  id<MTL4CommandAllocator> al = [device newCommandAllocator];
  id<MTL4CommandBuffer> cb = [device newCommandBuffer];
  id<MTLSharedEvent> ev = [device newSharedEvent];
  MTLResidencySetDescriptor *rd = [[MTLResidencySetDescriptor alloc] init];
  rd.initialCapacity = 4;
  NSError *err = nil;
  id<MTLResidencySet> rset = [device newResidencySetWithDescriptor:rd error:&err];
  [rd release];
  if (q && al && cb && ev && rset) {
    [rset addAllocation:dst];
    [rset commit];
    [q addResidencySet:rset];
    [cb beginCommandBufferWithAllocator:al];
    [cb useResidencySet:rset];
    [cb resolveCounterHeap:heap
                 withRange:range
                intoBuffer:MTL4BufferRangeMake([dst gpuAddress], [dst length])
                 waitFence:nil
               updateFence:nil];
    [cb endCommandBuffer];
    [q commit:&cb count:1];
    [q signalEvent:ev value:1];
    [ev waitUntilSignaledValue:1 timeoutMS:5000];
    NSUInteger copy_len = total_bytes < data_length ? total_bytes : (NSUInteger)data_length;
    memcpy(data_out, [dst contents], copy_len);
  }
  [rset release];
  [ev release];
  [cb release];
  [al release];
  [q release];
  [dst release];
}

void
d3d11_m4_timestamp_resolve_range(id sample_buffer, uint64_t start, uint64_t len, void *data_out, uint64_t data_length) {
  if (!sample_buffer || !len || !data_out || !data_length)
    return;
  @autoreleasepool {
    if ([sample_buffer conformsToProtocol:@protocol(MTL4CounterHeap)]) {
      id<MTL4CounterHeap> heap = (id<MTL4CounterHeap>)sample_buffer;
      NSUInteger cnt = [heap count];
      if (cnt == 0 || start >= cnt)
        return;
      NSUInteger rlen = (len > cnt - start) ? (cnt - (NSUInteger)start) : (NSUInteger)len;
      if ([heap respondsToSelector:@selector(resolveCounterRange:)]) {
        NSData *data = [heap resolveCounterRange:NSMakeRange((NSUInteger)start, rlen)];
        if (data) {
          NSUInteger copy_len = data.length < data_length ? data.length : (NSUInteger)data_length;
          [data getBytes:data_out length:copy_len];
        }
        return;
      }
      D3D11M4TimestampLease *lease = objc_getAssociatedObject(heap, &g_ts_lease_key);
      if (lease && lease->device)
        ts_resolve_heap_gpu_fallback(lease->device, heap, NSMakeRange((NSUInteger)start, rlen), data_out, data_length);
      return;
    }
    if ([sample_buffer respondsToSelector:@selector(resolveCounterRange:)]) {
      NSUInteger cnt = [sample_buffer respondsToSelector:@selector(sampleCount)]
                           ? [(id<MTLCounterSampleBuffer>)sample_buffer sampleCount]
                           : 0;
      if (cnt == 0 || start >= cnt)
        return;
      NSUInteger rlen = (len > cnt - start) ? (cnt - (NSUInteger)start) : (NSUInteger)len;
      NSData *data = [(id<MTLCounterSampleBuffer>)sample_buffer resolveCounterRange:NSMakeRange((NSUInteger)start, rlen)];
      if (data) {
        NSUInteger copy_len = data.length < data_length ? data.length : (NSUInteger)data_length;
        [data getBytes:data_out length:copy_len];
      }
    }
  }
}

uint32_t
d3d11_m4_timestamp_live_count(id<MTLDevice> device) {
  if (!device)
    return 0;
  os_unfair_lock_lock(&g_ts_budget_lock);
  D3D11M4TimestampDevBudget *b = ts_budget_for_locked(device, NO);
  uint32_t c = b ? b->live : 0;
  os_unfair_lock_unlock(&g_ts_budget_lock);
  return c;
}
