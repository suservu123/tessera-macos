#pragma once

#import <Metal/Metal.h>
#include "d3d12mtl_abi.h"

namespace d3d12mtl::backend {

static inline MTLCompareFunction dsv_ro_compare(uint32_t f) {
  return f >= 1 && f <= 8 ? (MTLCompareFunction)(f - 1) : MTLCompareFunctionAlways;
}

static inline MTLStencilOperation dsv_ro_stencil_op(uint32_t o) {
  return o >= 1 && o <= 8 ? (MTLStencilOperation)(o - 1) : MTLStencilOperationKeep;
}

static inline MTLStencilDescriptor *dsv_ro_stencil(const uint32_t face[4], uint32_t read_mask, uint32_t write_mask) {
  MTLStencilDescriptor *s = [MTLStencilDescriptor new];
  s.stencilFailureOperation = dsv_ro_stencil_op(face[0]);
  s.depthFailureOperation = dsv_ro_stencil_op(face[1]);
  s.depthStencilPassOperation = dsv_ro_stencil_op(face[2]);
  s.stencilCompareFunction = dsv_ro_compare(face[3]);
  s.readMask = read_mask;
  s.writeMask = write_mask;
  return s;
}

static inline id<MTLDepthStencilState> default_noop_depth_stencil(id<MTLDevice> mtl) {
  static id<MTLDevice> cached_dev = nil;
  static id<MTLDepthStencilState> cached_ds = nil;
  if (!cached_ds || cached_dev != mtl) {
    MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
    dsd.depthCompareFunction = MTLCompareFunctionAlways;
    dsd.depthWriteEnabled = NO;
    cached_ds = [mtl newDepthStencilStateWithDescriptor:dsd];
    cached_dev = mtl;
  }
  return cached_ds;
}

static inline id<MTLDepthStencilState> build_depth_stencil_state(id<MTLDevice> mtl, const d3dmtl_depth_stencil &ds,
                                                                 uint32_t ro_flags) {
  const bool use_stencil = ds.stencil_enable && ((ro_flags & 4u) == 0);
  const bool use_db_stencil = !use_stencil && ((ro_flags & 8u) != 0);
  if (!ds.depth_enable && !use_stencil && !use_db_stencil) return default_noop_depth_stencil(mtl);
  MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
  if (ds.depth_enable) {
    dsd.depthCompareFunction = dsv_ro_compare(ds.depth_func);
    dsd.depthWriteEnabled = (ds.depth_write != 0) && ((ro_flags & 1u) == 0);
  }
  if (use_stencil) {
    const uint32_t fr = ds.stencil_read_mask & 0xffu;
    const uint32_t fw = (ro_flags & 2u) ? 0u : (ds.stencil_write_mask & 0xffu);
    const uint32_t br = (ds.stencil_read_mask & 0x10000u) ? ((ds.stencil_read_mask >> 8) & 0xffu) : fr;
    const uint32_t bw = (ro_flags & 2u) ? 0u : ((ds.stencil_write_mask & 0x10000u) ? ((ds.stencil_write_mask >> 8) & 0xffu) : fw);
    dsd.frontFaceStencil = dsv_ro_stencil(ds.front, fr, fw);
    dsd.backFaceStencil = dsv_ro_stencil(ds.back, br, bw);
  } else if (use_db_stencil) {
    MTLStencilDescriptor *s = [MTLStencilDescriptor new];
    s.stencilCompareFunction = MTLCompareFunctionEqual;
    s.stencilFailureOperation = MTLStencilOperationKeep;
    s.depthFailureOperation = MTLStencilOperationKeep;
    s.depthStencilPassOperation = MTLStencilOperationKeep;
    s.readMask = 0xff;
    s.writeMask = 0x00;
    dsd.frontFaceStencil = s;
    dsd.backFaceStencil = s;
  }
  return [mtl newDepthStencilStateWithDescriptor:dsd];
}

template <typename PipelineT>
static inline id<MTLDepthStencilState> resolve_depth_stencil_state(id<MTLDevice> mtl, PipelineT *p, uint32_t ro_flags) {
  if (!p) return default_noop_depth_stencil(mtl);
  const uint32_t idx = ro_flags & 15u;
  if (idx == 0u) return p->depth_stencil ? p->depth_stencil : default_noop_depth_stencil(mtl);
  if (p->a64_hsr && !p->depth_stencil_desc.depth_enable && !p->depth_stencil_desc.stencil_enable && !(idx & 8u))
    return p->depth_stencil ? p->depth_stencil : default_noop_depth_stencil(mtl);
  if (!p->depth_stencil_desc.depth_enable && (!p->depth_stencil_desc.stencil_enable || (idx & 4u)) && !(idx & 8u))
    return default_noop_depth_stencil(mtl);
  if (!p->depth_stencil_ro[idx]) {
    p->depth_stencil_ro[idx] = build_depth_stencil_state(mtl, p->depth_stencil_desc, idx);
  }
  return p->depth_stencil_ro[idx];
}

}
