#import <Metal/Metal.h>
#include <cstdio>
#include <mach/mach_time.h>
static const char *src = R"(
#include <metal_stdlib>
using namespace metal;
kernel void k(device float *b [[buffer(0)]], uint i [[thread_position_in_grid]]) {
  float v = b[i];
  for (int j = 0; j < 64; j++) v = v * 1.0001f + 0.5f;
  b[i] = v;
})";
int main() {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice();
  NSError *e = nil;
  id<MTLLibrary> lib = [d newLibraryWithSource:@(src) options:nil error:&e];
  id<MTLComputePipelineState> ps = [d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k"] error:&e];
  id<MTL4CommandQueue> q = [d newMTL4CommandQueue];
  id<MTL4CommandAllocator> al = [d newCommandAllocator];
  const int N = 200;
  NSUInteger threads[] = {4096, 65536, 524288};
  id<MTLBuffer> bufs[N];
  for (int i = 0; i < N; i++) bufs[i] = [d newBufferWithLength:524288 * 4 options:MTLResourceStorageModePrivate];
  id<MTLResidencySet> rs = [d newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&e];
  for (int i = 0; i < N; i++) [rs addAllocation:bufs[i]];
  [rs commit];
  [q addResidencySet:rs];
  MTL4ArgumentTableDescriptor *ad = [MTL4ArgumentTableDescriptor new];
  ad.maxBufferBindCount = 1;
  id<MTL4ArgumentTable> at = [d newArgumentTableWithDescriptor:ad error:&e];
  id<MTLSharedEvent> ev = [d newSharedEvent];
  uint64_t val = 0;
  for (NSUInteger tc : threads) {
    for (int mode = 0; mode < 4; mode++) {
      double best = 1e9;
      for (int rep = 0; rep < 6; rep++) {
        [al reset];
        id<MTL4CommandBuffer> cb = [d newCommandBuffer];
        [cb beginCommandBufferWithAllocator:al];
        id<MTL4ComputeCommandEncoder> one = mode == 3 ? [cb computeCommandEncoder] : nil;
        for (int i = 0; i < N; i++) {
          id<MTL4ComputeCommandEncoder> enc = one ? one : [cb computeCommandEncoder];
          if (one && i) [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
          if (mode == 1 && i) [enc barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageAll visibilityOptions:MTL4VisibilityOptionDevice];
          if (mode == 2 && i) [enc barrierAfterQueueStages:MTLStageDispatch beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
          [enc setComputePipelineState:ps];
          [at setAddress:bufs[i].gpuAddress atIndex:0];
          [enc setArgumentTable:at];
          [enc dispatchThreads:MTLSizeMake(tc, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
          if (!one) [enc endEncoding];
        }
        if (one) [one endEncoding];
        [cb endCommandBuffer];
        uint64_t t0 = mach_absolute_time();
        id<MTL4CommandBuffer> cbs[] = {cb};
        [q commit:cbs count:1];
        [q signalEvent:ev value:++val];
        [ev waitUntilSignaledValue:val timeoutMS:10000];
        uint64_t t1 = mach_absolute_time();
        mach_timebase_info_data_t tb; mach_timebase_info(&tb);
        double ms = (t1 - t0) * tb.numer / tb.denom / 1e6;
        if (ms < best) best = ms;
      }
      printf("%7lu threads x %d encoders, %-28s %.2f ms (%.1f us per encoder)\n", (unsigned long)tc, N,
             mode == 0 ? "no barrier:" : mode == 1 ? "full queue barrier:" : mode == 2 ? "dispatch->dispatch barrier:" : "ONE encoder, in-encoder barriers:", best, best * 1000 / N);
    }
  }
}
