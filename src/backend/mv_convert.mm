#include "mv_convert.hpp"
#include "backend.hpp"
#include <mutex>
#include <unordered_map>

namespace d3d12mtl::backend {

namespace {

static const char *kMvConvertSrc = R"MSL(
#include <metal_stdlib>
using namespace metal;

kernel void mv_conv_rg16f(texture2d<float, access::read> src [[texture(0)]],
                          texture2d<half, access::write> dst [[texture(1)]],
                          uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= dst.get_width() || gid.y >= dst.get_height()) return;
  float2 v = src.read(gid).xy;
  dst.write(half4(half(v.x), half(v.y), half(0.0h), half(0.0h)), gid);
}
)MSL";

struct MvConvState {
  std::mutex lock;
  id<MTLComputePipelineState> pso = nil;
  id<MTL4ArgumentTable> args = nil;
  id<MTLTexture> scratch = nil;
  NSUInteger w = 0, h = 0;
  bool failed = false;
};

static std::mutex &mv_states_lock() {
  static auto *m = new std::mutex;
  return *m;
}

static std::unordered_map<Device *, MvConvState *> &mv_states() {
  static auto *m = new std::unordered_map<Device *, MvConvState *>;
  return *m;
}

static MvConvState *state_for(Device *d) {
  MvConvState *st = nullptr;
  {
    std::lock_guard<std::mutex> g(mv_states_lock());
    auto &slot = mv_states()[d];
    if (!slot) slot = new MvConvState;
    st = slot;
  }
  std::lock_guard<std::mutex> g(st->lock);
  if (st->pso || st->failed) return st->pso ? st : nullptr;
  NSError *err = nil;
  id<MTLLibrary> lib = [d->mtl newLibraryWithSource:@(kMvConvertSrc) options:nil error:&err];
  id<MTLFunction> fn = lib ? [lib newFunctionWithName:@"mv_conv_rg16f"] : nil;
  st->pso = fn ? [d->mtl newComputePipelineStateWithFunction:fn error:&err] : nil;
  MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
  atd.maxTextureBindCount = 4;
  st->args = [d->mtl newArgumentTableWithDescriptor:atd error:&err];
  if (!st->pso || !st->args) {
    st->failed = true;
    return nullptr;
  }
  return st;
}

}

bool mv_format_needs_conversion(MTLPixelFormat pf) {
  return pf == MTLPixelFormatRG8Snorm || pf == MTLPixelFormatRG8Unorm ||
         pf == MTLPixelFormatRGBA8Snorm || pf == MTLPixelFormatRGBA8Unorm ||
         pf == MTLPixelFormatBGRA8Unorm;
}

id<MTLTexture> mv_convert_to_rg16f(Device *d, id<MTL4CommandBuffer> cb,
                                   id<MTLTexture> src, id<MTLFence> wait_fence) {
  if (!d || !cb || !src) return src;
  if (!mv_format_needs_conversion(src.pixelFormat)) return src;
  MvConvState *st = state_for(d);
  if (!st) return src;

  id<MTLTexture> dst = nil;
  {
    std::lock_guard<std::mutex> g(st->lock);
    if (!st->scratch || st->w != src.width || st->h != src.height) {
      if (st->scratch) d->remove(st->scratch);
      MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Float
                                                                                    width:src.width
                                                                                   height:src.height
                                                                                mipmapped:NO];
      td.storageMode = MTLStorageModePrivate;
      td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
      td.hazardTrackingMode = MTLHazardTrackingModeUntracked;
      st->scratch = [d->mtl newTextureWithDescriptor:td];
      if (st->scratch) {
        d->add(st->scratch);
        d->commit_residency();
        st->w = src.width;
        st->h = src.height;
      }
    }
    dst = st->scratch;
  }
  if (!dst) return src;

  id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
  [ce barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
  if (wait_fence) [ce waitForFence:wait_fence beforeEncoderStages:MTLStageDispatch];
  [ce setComputePipelineState:st->pso];
  [st->args setTexture:src.gpuResourceID atIndex:0];
  [st->args setTexture:dst.gpuResourceID atIndex:1];
  [ce setArgumentTable:st->args];
  [ce dispatchThreadgroups:MTLSizeMake((src.width + 15) / 16, (src.height + 15) / 16, 1)
     threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
  [ce barrierAfterStages:MTLStageDispatch beforeQueueStages:MTLStageAll visibilityOptions:MTL4VisibilityOptionDevice];
  [ce endEncoding];
  return dst;
}

}
