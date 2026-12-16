#pragma once
#include "backend.hpp"
#include <mutex>
#include <unordered_map>

namespace d3d12mtl::backend {

inline id<MTLComputePipelineState> get_ts_nop_pso(Device *d) {
  static std::mutex lock;
  static std::unordered_map<uintptr_t, id<MTLComputePipelineState>> cache;
  const uintptr_t key = reinterpret_cast<uintptr_t>((__bridge void *)d->mtl);
  std::lock_guard<std::mutex> g(lock);
  auto it = cache.find(key);
  if (it != cache.end()) return it->second;
  NSError *err = nil;
  id<MTLLibrary> lib = [d->mtl newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\nkernel void d3d12mtl_ts_nop() {}\n"
                                            options:nil error:&err];
  if (!lib) return nil;
  MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
  fd.library = lib;
  fd.name = @"d3d12mtl_ts_nop";
  MTL4ComputePipelineDescriptor *cpd = [MTL4ComputePipelineDescriptor new];
  cpd.computeFunctionDescriptor = fd;
  id<MTLComputePipelineState> pso = [d->compiler newComputePipelineStateWithDescriptor:cpd compilerTaskOptions:nil error:&err];
  if (pso) cache[key] = pso;
  return pso;
}

struct TsBcastJob {
  uint64_t src_va;
  uint64_t dst_va;
  uint32_t count;
  uint32_t pad;
};

inline id<MTLComputePipelineState> get_ts_bcast_pso(Device *d) {
  static std::mutex lock;
  static std::unordered_map<uintptr_t, id<MTLComputePipelineState>> cache;
  const uintptr_t key = reinterpret_cast<uintptr_t>((__bridge void *)d->mtl);
  std::lock_guard<std::mutex> g(lock);
  auto it = cache.find(key);
  if (it != cache.end()) return it->second;
  NSError *err = nil;
  static NSString *const src =
      @"#include <metal_stdlib>\n"
      @"using namespace metal;\n"
      @"struct TsBcastJob { ulong src_va; ulong dst_va; uint count; uint pad; };\n"
      @"kernel void d3d12mtl_ts_bcast(constant TsBcastJob *jobs [[buffer(0)]],\n"
      @"                              uint gid [[threadgroup_position_in_grid]],\n"
      @"                              uint lid [[thread_index_in_threadgroup]]) {\n"
      @"  TsBcastJob j = jobs[gid];\n"
      @"  ulong v = *reinterpret_cast<const device ulong *>(j.src_va);\n"
      @"  auto dst = reinterpret_cast<device ulong *>(j.dst_va);\n"
      @"  for (uint i = lid; i < j.count; i += 64u) dst[i] = v;\n"
      @"}\n";
  id<MTLLibrary> lib = [d->mtl newLibraryWithSource:src options:nil error:&err];
  if (!lib) return nil;
  MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
  fd.library = lib;
  fd.name = @"d3d12mtl_ts_bcast";
  MTL4ComputePipelineDescriptor *cpd = [MTL4ComputePipelineDescriptor new];
  cpd.computeFunctionDescriptor = fd;
  id<MTLComputePipelineState> pso = [d->compiler newComputePipelineStateWithDescriptor:cpd compilerTaskOptions:nil error:&err];
  if (pso) cache[key] = pso;
  return pso;
}

}
