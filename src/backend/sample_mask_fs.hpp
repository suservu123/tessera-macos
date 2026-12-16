#pragma once
#include "backend.hpp"
#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace d3d12mtl::backend {

inline id<MTLLibrary> get_sample_mask_ps_library(Device *d, uint32_t eff_mask) {
  static std::mutex lock;
  static std::unordered_map<uint64_t, id<MTLLibrary>> cache;
  const uint64_t key = (static_cast<uint64_t>(reinterpret_cast<uintptr_t>((__bridge void *)d->mtl)) << 16) ^
                       static_cast<uint64_t>(eff_mask & 0xffffu);
  std::lock_guard<std::mutex> g(lock);
  auto it = cache.find(key);
  if (it != cache.end()) return it->second;
  NSString *src = [NSString stringWithFormat:
      @"#include <metal_stdlib>\nusing namespace metal;\n"
       "struct d3d12mtl_sm_out { uint m [[sample_mask]]; };\n"
       "fragment d3d12mtl_sm_out d3d12mtl_sm_ps() { d3d12mtl_sm_out o; o.m = %uu; return o; }\n",
      eff_mask];
  NSError *err = nil;
  id<MTLLibrary> lib = [d->mtl newLibraryWithSource:src options:nil error:&err];
  if (lib) cache[key] = lib;
  return lib;
}

}
