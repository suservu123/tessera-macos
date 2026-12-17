#import "atomic64_locks.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace d3d12mtl::backend {

namespace {

struct A64ShadowInfo {
  id<MTLBuffer> buf = nil;
  uint32_t row_pitch = 0;
  uint32_t slice_pitch = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t depth = 1;
  bool is_3d = false;
};

struct A64DevState {
  id<MTLBuffer> lock_buf = nil;
  id<MTLComputePipelineState> copy_pso = nil;
  std::unordered_map<uintptr_t, A64ShadowInfo> shadows;
};

std::mutex &a64_dev_lock() {
  static auto *m = new std::mutex();
  return *m;
}

std::unordered_map<Device *, A64DevState> &a64_dev_map() {
  static auto *m = new std::unordered_map<Device *, A64DevState>();
  return *m;
}

struct A64CopyParams {
  uint64_t src_va;
  uint64_t dst_va;
  uint32_t src_row_pitch;
  uint32_t src_slice_pitch;
  uint32_t dst_row_pitch;
  uint32_t dst_slice_pitch;
  uint32_t width;
  uint32_t height;
  uint32_t depth;
  uint32_t pad;
};

NSString *const kA64CopySrc = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct A64CopyParams {\n"
"  ulong src_va, dst_va;\n"
"  uint src_row_pitch, src_slice_pitch, dst_row_pitch, dst_slice_pitch;\n"
"  uint width, height, depth, pad;\n"
"};\n"
"kernel void a64_copy_region(constant A64CopyParams &p [[buffer(0)]],\n"
"                            uint3 tid [[thread_position_in_grid]]) {\n"
"  if (tid.x >= p.width || tid.y >= p.height || tid.z >= p.depth) return;\n"
"  ulong soff = (ulong)tid.z * p.src_slice_pitch + (ulong)tid.y * p.src_row_pitch + (ulong)tid.x * 8ul;\n"
"  ulong doff = (ulong)tid.z * p.dst_slice_pitch + (ulong)tid.y * p.dst_row_pitch + (ulong)tid.x * 8ul;\n"
"  device const uint2 *s = (device const uint2 *)(p.src_va + soff);\n"
"  device uint2 *d = (device uint2 *)(p.dst_va + doff);\n"
"  *d = *s;\n"
"}\n";

id<MTLComputePipelineState> ensure_a64_copy_pso(Device *d, A64DevState &st) {
  if (st.copy_pso) return st.copy_pso;
  NSError *err = nil;
  id<MTLLibrary> lib = [d->mtl newLibraryWithSource:kA64CopySrc options:nil error:&err];
  if (!lib) return nil;
  id<MTLFunction> fn = [lib newFunctionWithName:@"a64_copy_region"];
  if (!fn) return nil;
  st.copy_pso = [d->mtl newComputePipelineStateWithFunction:fn error:&err];
  return st.copy_pso;
}

}

uint64_t atomic64_lock_buffer_va(Device *d) {
  if (!d) return 0;
  bool created = false;
  uint64_t va = 0;
  {
    std::lock_guard<std::mutex> g(a64_dev_lock());
    auto &st = a64_dev_map()[d];
    if (!st.lock_buf) {
      id<MTLBuffer> b = [d->mtl newBufferWithLength:kA64LockBytes
                                            options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
      if (!b) return 0;
      memset(b.contents, 0, kA64LockBytes);
      d->add(b);
      st.lock_buf = b;
      created = true;
    }
    va = st.lock_buf.gpuAddress;
  }
  if (created) d->commit_residency();
  return va;
}

void atomic64_register_shadow(Device *d, id<MTLTexture> tex, id<MTLBuffer> buf, uint32_t row_pitch,
                              uint32_t slice_pitch, uint32_t width, uint32_t height, uint32_t depth, bool is_3d) {
  if (!d || !tex || !buf) return;
  std::lock_guard<std::mutex> g(a64_dev_lock());
  a64_dev_map()[d].shadows[reinterpret_cast<uintptr_t>((__bridge void *)tex)] = {
      buf, row_pitch, slice_pitch, width, height, depth, is_3d};
}

void atomic64_unregister_shadow(Device *d, id<MTLTexture> tex) {
  if (!d || !tex) return;
  std::lock_guard<std::mutex> g(a64_dev_lock());
  auto dit = a64_dev_map().find(d);
  if (dit != a64_dev_map().end())
    dit->second.shadows.erase(reinterpret_cast<uintptr_t>((__bridge void *)tex));
}

bool atomic64_has_shadow(Device *d, id<MTLTexture> tex) {
  if (!d || !tex) return false;
  std::lock_guard<std::mutex> g(a64_dev_lock());
  auto dit = a64_dev_map().find(d);
  if (dit == a64_dev_map().end()) return false;
  return dit->second.shadows.find(reinterpret_cast<uintptr_t>((__bridge void *)tex)) != dit->second.shadows.end();
}

bool atomic64_copy_buf_to_shadow(Device *d, id<MTL4ComputeCommandEncoder> enc, id<MTL4ArgumentTable> aux_args,
                                 id<MTLBuffer> src_buf, uint64_t src_off, uint32_t src_row_pitch,
                                 uint32_t src_slice_pitch, uint32_t width, uint32_t height, uint32_t depth,
                                 id<MTLTexture> dst_tex, uint32_t dst_slice, uint32_t dst_x, uint32_t dst_y,
                                 uint32_t dst_z,
                                 uint64_t (^alloc_fn)(uint64_t, uint64_t, void **, id<MTLBuffer> *, uint64_t *)) {
  if (!d || !enc || !aux_args || !src_buf || !dst_tex || !width || !height || !depth) return false;
  A64ShadowInfo info{};
  id<MTLComputePipelineState> pso = nil;
  {
    std::lock_guard<std::mutex> g(a64_dev_lock());
    auto dit = a64_dev_map().find(d);
    if (dit == a64_dev_map().end()) return false;
    auto it = dit->second.shadows.find(reinterpret_cast<uintptr_t>((__bridge void *)dst_tex));
    if (it == dit->second.shadows.end()) return false;
    info = it->second;
    pso = ensure_a64_copy_pso(d, dit->second);
  }
  if (!pso || !info.buf) return false;
  const uint32_t z0 = info.is_3d ? dst_z : dst_slice;
  const uint64_t dst_base = info.buf.gpuAddress + 256ull + (uint64_t)z0 * info.slice_pitch +
                            (uint64_t)dst_y * info.row_pitch + (uint64_t)dst_x * 8ull;
  void *pcpu = nullptr;
  const uint64_t pva = alloc_fn(sizeof(A64CopyParams), 16, &pcpu, nullptr, nullptr);
  auto *p = static_cast<A64CopyParams *>(pcpu);
  p->src_va = src_buf.gpuAddress + src_off;
  p->dst_va = dst_base;
  p->src_row_pitch = src_row_pitch ? src_row_pitch : width * 8u;
  p->src_slice_pitch = src_slice_pitch ? src_slice_pitch : p->src_row_pitch * height;
  p->dst_row_pitch = info.row_pitch;
  p->dst_slice_pitch = info.slice_pitch;
  p->width = width;
  p->height = height;
  p->depth = depth;
  p->pad = 0;
  [enc barrierAfterQueueStages:MTLStageFragment
                  beforeStages:MTLStageDispatch
             visibilityOptions:MTL4VisibilityOptionDevice];
  [enc barrierAfterEncoderStages:MTLStageBlit | MTLStageDispatch
             beforeEncoderStages:MTLStageDispatch
               visibilityOptions:MTL4VisibilityOptionDevice];
  [enc setComputePipelineState:pso];
  [aux_args setAddress:pva atIndex:0];
  [enc setArgumentTable:aux_args];
  const uint32_t gx = (width + 7u) / 8u;
  const uint32_t gy = (height + 7u) / 8u;
  [enc dispatchThreadgroups:MTLSizeMake(gx, gy, depth) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
  [enc barrierAfterEncoderStages:MTLStageDispatch
             beforeEncoderStages:MTLStageBlit | MTLStageDispatch
               visibilityOptions:MTL4VisibilityOptionDevice];
  return true;
}

bool atomic64_copy_shadow_to_buf(Device *d, id<MTL4ComputeCommandEncoder> enc, id<MTL4ArgumentTable> aux_args,
                                 id<MTLTexture> src_tex, uint32_t src_slice, uint32_t src_x, uint32_t src_y,
                                 uint32_t src_z, uint32_t width, uint32_t height, uint32_t depth,
                                 id<MTLBuffer> dst_buf, uint64_t dst_off, uint32_t dst_row_pitch,
                                 uint32_t dst_slice_pitch,
                                 uint64_t (^alloc_fn)(uint64_t, uint64_t, void **, id<MTLBuffer> *, uint64_t *)) {
  if (!d || !enc || !aux_args || !src_tex || !dst_buf || !width || !height || !depth) return false;
  A64ShadowInfo info{};
  id<MTLComputePipelineState> pso = nil;
  {
    std::lock_guard<std::mutex> g(a64_dev_lock());
    auto dit = a64_dev_map().find(d);
    if (dit == a64_dev_map().end()) return false;
    auto it = dit->second.shadows.find(reinterpret_cast<uintptr_t>((__bridge void *)src_tex));
    if (it == dit->second.shadows.end()) return false;
    info = it->second;
    pso = ensure_a64_copy_pso(d, dit->second);
  }
  if (!pso || !info.buf) return false;
  const uint32_t z0 = info.is_3d ? src_z : src_slice;
  const uint64_t src_base = info.buf.gpuAddress + 256ull + (uint64_t)z0 * info.slice_pitch +
                            (uint64_t)src_y * info.row_pitch + (uint64_t)src_x * 8ull;
  void *pcpu = nullptr;
  const uint64_t pva = alloc_fn(sizeof(A64CopyParams), 16, &pcpu, nullptr, nullptr);
  auto *p = static_cast<A64CopyParams *>(pcpu);
  p->src_va = src_base;
  p->dst_va = dst_buf.gpuAddress + dst_off;
  p->src_row_pitch = info.row_pitch;
  p->src_slice_pitch = info.slice_pitch;
  p->dst_row_pitch = dst_row_pitch ? dst_row_pitch : width * 8u;
  p->dst_slice_pitch = dst_slice_pitch ? dst_slice_pitch : p->dst_row_pitch * height;
  p->width = width;
  p->height = height;
  p->depth = depth;
  p->pad = 0;
  [enc barrierAfterQueueStages:MTLStageFragment
                  beforeStages:MTLStageDispatch
             visibilityOptions:MTL4VisibilityOptionDevice];
  [enc barrierAfterEncoderStages:MTLStageBlit | MTLStageDispatch
             beforeEncoderStages:MTLStageDispatch
               visibilityOptions:MTL4VisibilityOptionDevice];
  [enc setComputePipelineState:pso];
  [aux_args setAddress:pva atIndex:0];
  [enc setArgumentTable:aux_args];
  const uint32_t gx = (width + 7u) / 8u;
  const uint32_t gy = (height + 7u) / 8u;
  [enc dispatchThreadgroups:MTLSizeMake(gx, gy, depth) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
  [enc barrierAfterEncoderStages:MTLStageDispatch
             beforeEncoderStages:MTLStageBlit | MTLStageDispatch
               visibilityOptions:MTL4VisibilityOptionDevice];
  return true;
}

void atomic64_device_cleanup(Device *d) {
  if (!d) return;
  std::lock_guard<std::mutex> g(a64_dev_lock());
  a64_dev_map().erase(d);
}

}
