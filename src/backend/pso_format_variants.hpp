#pragma once
#include "backend.hpp"
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace d3d12mtl::backend {

struct PsoFormatVariants {
  MTL4RenderPipelineDescriptor *rpd_template = nil;
  uint32_t vb_used_mask = 0;
  std::mutex lock;
  std::unordered_map<uint64_t, id<MTLRenderPipelineState>> cache;
};

inline MTLVertexFormat pso_zero_vertex_fmt(MTLVertexFormat f) {
  switch (f) {
  case MTLVertexFormatUChar: case MTLVertexFormatUChar2: case MTLVertexFormatUChar3: case MTLVertexFormatUChar4:
  case MTLVertexFormatUShort: case MTLVertexFormatUShort2: case MTLVertexFormatUShort3: case MTLVertexFormatUShort4:
  case MTLVertexFormatUInt: case MTLVertexFormatUInt2: case MTLVertexFormatUInt3: case MTLVertexFormatUInt4:
    return MTLVertexFormatUInt4;
  case MTLVertexFormatChar: case MTLVertexFormatChar2: case MTLVertexFormatChar3: case MTLVertexFormatChar4:
  case MTLVertexFormatShort: case MTLVertexFormatShort2: case MTLVertexFormatShort3: case MTLVertexFormatShort4:
  case MTLVertexFormatInt: case MTLVertexFormatInt2: case MTLVertexFormatInt3: case MTLVertexFormatInt4:
    return MTLVertexFormatInt4;
  default:
    return MTLVertexFormatFloat4;
  }
}

inline bool pso_is_integer_mtl_fmt(uint32_t f) {
  switch ((MTLPixelFormat)f) {
  case MTLPixelFormatR8Uint: case MTLPixelFormatR8Sint:
  case MTLPixelFormatR16Uint: case MTLPixelFormatR16Sint:
  case MTLPixelFormatRG8Uint: case MTLPixelFormatRG8Sint:
  case MTLPixelFormatR32Uint: case MTLPixelFormatR32Sint:
  case MTLPixelFormatRG16Uint: case MTLPixelFormatRG16Sint:
  case MTLPixelFormatRGBA8Uint: case MTLPixelFormatRGBA8Sint:
  case MTLPixelFormatRGB10A2Uint:
  case MTLPixelFormatRG32Uint: case MTLPixelFormatRG32Sint:
  case MTLPixelFormatRGBA16Uint: case MTLPixelFormatRGBA16Sint:
  case MTLPixelFormatRGBA32Uint: case MTLPixelFormatRGBA32Sint:
    return true;
  default: return false;
  }
}

inline id<MTLRenderPipelineState> resolve_pso_for_pass(Device *d, Pipeline *p, const uint32_t bound_fmts[D3DMTL_MAX_RTS],
                                                       uint32_t unbound_vb_mask = 0) {
  if (!p || !p->fmt_variants || !p->fmt_variants->rpd_template) return p ? p->pso : nil;
  auto &fv = *p->fmt_variants;
  const uint32_t eff_unbound = unbound_vb_mask & fv.vb_used_mask;
  bool mismatch = eff_unbound != 0;
  uint64_t h = 1469598103934665603ull;
  uint32_t eff[D3DMTL_MAX_RTS];
  for (uint32_t i = 0; i < D3DMTL_MAX_RTS; i++) {
    eff[i] = bound_fmts[i] ? bound_fmts[i] : p->rt_format[i];
    if (eff[i] != p->rt_format[i]) mismatch = true;
    h = (h ^ eff[i]) * 1099511628211ull;
  }
  h = (h ^ eff_unbound) * 1099511628211ull;
  if (!mismatch) return p->pso;
  {
    std::lock_guard<std::mutex> g(fv.lock);
    auto it = fv.cache.find(h);
    if (it != fv.cache.end()) return it->second ? it->second : p->pso;
  }
  MTL4RenderPipelineDescriptor *rpd = [fv.rpd_template copy];
  for (uint32_t i = 0; i < D3DMTL_MAX_RTS; i++) {
    if (eff[i] == p->rt_format[i]) continue;
    MTL4RenderPipelineColorAttachmentDescriptor *ca = rpd.colorAttachments[i];
    ca.pixelFormat = (MTLPixelFormat)eff[i];
    if (pso_is_integer_mtl_fmt(eff[i])) ca.blendingState = MTL4BlendStateDisabled;
  }
  if (eff_unbound && rpd.vertexDescriptor) {
    MTLVertexDescriptor *vd = [rpd.vertexDescriptor copy];
    const NSUInteger zero_buf = 6u + kMetalVertexBufferSlots;
    for (NSUInteger attr = 0; attr < 31; attr++) {
      MTLVertexFormat fmt = vd.attributes[attr].format;
      if (fmt == MTLVertexFormatInvalid) continue;
      NSUInteger buf = vd.attributes[attr].bufferIndex;
      if (buf >= 6u && buf < zero_buf && (eff_unbound & (1u << (buf - 6u)))) {
        vd.attributes[attr].format = pso_zero_vertex_fmt(fmt);
        vd.attributes[attr].offset = 0;
        vd.attributes[attr].bufferIndex = zero_buf;
        vd.layouts[zero_buf].stride = MTLBufferLayoutStrideDynamic;
        vd.layouts[zero_buf].stepFunction = MTLVertexStepFunctionConstant;
        vd.layouts[zero_buf].stepRate = 0;
      }
    }
    for (uint32_t phys = 0; phys < kMetalVertexBufferSlots; phys++) {
      if (eff_unbound & (1u << phys)) {
        vd.layouts[6u + phys].stride = 0;
        vd.layouts[6u + phys].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[6u + phys].stepRate = 1;
      }
    }
    rpd.vertexDescriptor = vd;
  }
  NSError *err = nil;
  id<MTLRenderPipelineState> vpso = [d->compiler newRenderPipelineStateWithDescriptor:rpd compilerTaskOptions:nil error:&err];
  {
    std::lock_guard<std::mutex> g(fv.lock);
    fv.cache[h] = vpso;
  }
  return vpso ? vpso : p->pso;
}

}
