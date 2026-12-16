#pragma once

#import <Metal/Metal.h>
#include "d3d12mtl_abi.h"
#include <algorithm>
#include <cstdint>
#include <vector>

namespace d3d12mtl::backend {

static inline uint64_t rt_align16(uint64_t v) { return (v + 15ull) & ~15ull; }

static inline uint64_t rt_vertex_format_bytes(uint32_t dxgi) {
  switch (dxgi) {
  case 16: return 8;
  case 10: return 8;
  case 34: return 4;
  case 13: return 8;
  case 37: return 4;
  case 6:  return 12;
  case 2:  return 16;
  default: return 12;
  }
}

struct RtGeomSpan {
  uint64_t v_off = 0, v_sz = 0, v_stride = 0;
  uint64_t i_off = 0, i_sz = 0;
  uint64_t t_off = 0, t_sz = 0;
  uint64_t a_off = 0, a_sz = 0, a_stride = 0;
};

struct RtDecodeLayout {
  uint64_t header_and_descs_bytes = 8;
  uint64_t data_base = 16;
  uint64_t data_bytes = 0;
  uint64_t total_bytes = 16;
  std::vector<RtGeomSpan> spans;
};

static inline RtDecodeLayout rt_compute_decode_layout(bool is_tlas, uint32_t cnt,
                                                      const std::vector<d3dmtl_rt_geom_desc> &geoms) {
  RtDecodeLayout lay;
  if (is_tlas) {
    lay.header_and_descs_bytes = 8ull + (uint64_t)cnt * 64ull;
    lay.data_base = rt_align16(lay.header_and_descs_bytes);
    lay.data_bytes = 0;
    lay.total_bytes = lay.header_and_descs_bytes;
    return lay;
  }
  const uint32_t n = (uint32_t)geoms.size();
  lay.header_and_descs_bytes = 8ull + (uint64_t)n * 56ull;
  lay.data_base = rt_align16(lay.header_and_descs_bytes);
  lay.spans.resize(n);
  uint64_t cur = 0;
  for (uint32_t i = 0; i < n; i++) {
    const auto &g = geoms[i];
    auto &s = lay.spans[i];
    if (g.type == 0) {
      s.v_stride = g.vertex_stride ? g.vertex_stride : rt_vertex_format_bytes(g.vertex_format);
      if (g.vertex_count) {
        cur = rt_align16(cur);
        s.v_off = cur;
        s.v_sz = (uint64_t)g.vertex_count * s.v_stride;
        cur += s.v_sz;
      }
      if (g.index_count && g.index_format) {
        cur = rt_align16(cur);
        s.i_off = cur;
        s.i_sz = (uint64_t)g.index_count * (g.index_format == 57u ? 2ull : 4ull);
        cur += s.i_sz;
      }
      if (g.transform_va) {
        cur = rt_align16(cur);
        s.t_off = cur;
        s.t_sz = 48ull;
        cur += s.t_sz;
      }
    } else {
      s.a_stride = g.aabb_stride ? g.aabb_stride : 24ull;
      if (g.aabb_count) {
        cur = rt_align16(cur);
        s.a_off = cur;
        s.a_sz = (uint64_t)g.aabb_count * s.a_stride;
        cur += s.a_sz;
      }
    }
  }
  lay.data_bytes = rt_align16(cur);
  lay.total_bytes = lay.data_base + lay.data_bytes;
  return lay;
}

static inline uint64_t rt_compute_serialized_size(bool is_tlas, uint32_t cnt,
                                                  const std::vector<d3dmtl_rt_geom_desc> &geoms) {
  if (is_tlas) {
    const uint64_t hdr = 56ull + 8ull * cnt;
    const uint64_t payload = std::max<uint64_t>(64ull, (uint64_t)cnt * 64ull);
    return rt_align16(hdr + payload);
  }
  const RtDecodeLayout lay = rt_compute_decode_layout(false, cnt, geoms);
  const uint64_t payload = std::max<uint64_t>(64ull, lay.data_bytes);
  return rt_align16(56ull + payload);
}

struct RtAsMeta {
  bool is_tlas = false;
  uint32_t desc_count = 0;
  uint32_t tlas_count = 0;
  uint64_t tlas_inst_va = 0;
  std::vector<d3dmtl_rt_geom_desc> blas_geoms;
  id<MTLBuffer> contrib_buf = nil;
  id<MTLBuffer> blas_ptrs_buf = nil;
  id<MTLBuffer> raw_inst_buf = nil;
  id<MTLBuffer> geom_snap_buf = nil;
  uint64_t geom_snap_bytes = 0;
};

struct RtSerRecord {
  id<MTLAccelerationStructure> snap = nil;
  RtAsMeta meta;
};

struct RtPendingDeserTlas {
  uint64_t dst_va = 0;
  id<MTLAccelerationStructure> dst_as = nil;
  id<MTLBuffer> patched_raw = nil;
  id<MTLBuffer> contrib_buf = nil;
  id<MTLBuffer> blas_ptrs_buf = nil;
  uint32_t count = 0;
  std::vector<uint64_t> blas_vas;
};

static inline id<MTLComputePipelineState> ensure_rt_unpack_pso(id<MTLDevice> mtl, std::mutex &lock,
                                                               __strong id<MTLComputePipelineState> &slot) {
  std::lock_guard<std::mutex> g(lock);
  if (slot) return slot;
  static NSString *const src =
      @"#include <metal_stdlib>\n"
      @"using namespace metal;\n"
      @"struct RtUnpack { ulong src, dst; uint count, src_stride, dst_stride, elem_bytes; };\n"
      @"kernel void d3d12mtl_rt_unpack(constant RtUnpack &p [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
      @"  if (i >= p.count) return;\n"
      @"  auto s = reinterpret_cast<const device uchar *>(p.src + ulong(i) * ulong(p.src_stride));\n"
      @"  auto d = reinterpret_cast<device uchar *>(p.dst + ulong(i) * ulong(p.dst_stride));\n"
      @"  for (uint k = 0; k < p.elem_bytes; k++) d[k] = s[k];\n"
      @"}\n";
  NSError *err = nil;
  id<MTLLibrary> lib = [mtl newLibraryWithSource:src options:nil error:&err];
  if (!lib) return nil;
  id<MTLFunction> fn = [lib newFunctionWithName:@"d3d12mtl_rt_unpack"];
  if (!fn) return nil;
  slot = [mtl newComputePipelineStateWithFunction:fn error:&err];
  return slot;
}

}
