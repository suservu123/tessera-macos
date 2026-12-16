#include "depth_bounds.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace d3d12mtl::backend {

namespace {

NSString *const kDepthBoundsSrc = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct DbMaskParams {\n"
"  float lo;\n"
"  float hi;\n"
"  uint level;\n"
"  uint slice;\n"
"};\n"
"struct VOut { float4 pos [[position]]; };\n"
"vertex VOut db_mask_vs(uint id [[vertex_id]]) {\n"
"  float2 uv = float2((id << 1) & 2, id & 2);\n"
"  VOut o;\n"
"  o.pos = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.5f, 1.0f);\n"
"  return o;\n"
"}\n"
"fragment void db_mask_fs_1x(VOut in [[stage_in]],\n"
"                            constant DbMaskParams &p [[buffer(0)]],\n"
"                            depth2d<float> d [[texture(0)]]) {\n"
"  float z = d.read(uint2(in.pos.xy), p.level);\n"
"  if (!(p.lo <= z && z <= p.hi)) discard_fragment();\n"
"}\n"
"fragment void db_mask_fs_1x_arr(VOut in [[stage_in]],\n"
"                                constant DbMaskParams &p [[buffer(0)]],\n"
"                                depth2d_array<float> d [[texture(0)]]) {\n"
"  float z = d.read(uint2(in.pos.xy), p.slice, p.level);\n"
"  if (!(p.lo <= z && z <= p.hi)) discard_fragment();\n"
"}\n"
"fragment void db_mask_fs_ms(VOut in [[stage_in]],\n"
"                            uint sample_idx [[sample_id]],\n"
"                            constant DbMaskParams &p [[buffer(0)]],\n"
"                            depth2d_ms<float> d [[texture(0)]]) {\n"
"  float z = d.read(uint2(in.pos.xy), sample_idx);\n"
"  if (!(p.lo <= z && z <= p.hi)) discard_fragment();\n"
"}\n"
"fragment void db_mask_fs_ms_arr(VOut in [[stage_in]],\n"
"                                uint sample_idx [[sample_id]],\n"
"                                constant DbMaskParams &p [[buffer(0)]],\n"
"                                depth2d_ms_array<float> d [[texture(0)]]) {\n"
"  float z = d.read(uint2(in.pos.xy), p.slice, sample_idx);\n"
"  if (!(p.lo <= z && z <= p.hi)) discard_fragment();\n"
"}\n"
"struct DbPstatParams {\n"
"  ulong targets[16];\n"
"  ulong pred_va;\n"
"  float lo;\n"
"  float hi;\n"
"  uint x0, y0, x1, y1;\n"
"  uint samples;\n"
"  uint num_targets;\n"
"  uint pred_op;\n"
"  uint level;\n"
"  uint slice;\n"
"  uint pad;\n"
"};\n"
"inline void db_add_u64(ulong va, ulong d) {\n"
"  if (!d) return;\n"
"  device uint *q = (device uint *)va;\n"
"  ulong cur = ((ulong)q[1] << 32) | (ulong)q[0];\n"
"  cur += d;\n"
"  q[0] = (uint)(cur & 0xfffffffful);\n"
"  q[1] = (uint)(cur >> 32);\n"
"}\n"
"inline bool db_pred_skip(ulong pred_va, uint pred_op) {\n"
"  if (!pred_va) return false;\n"
"  const device uint *q = (const device uint *)pred_va;\n"
"  ulong pv = ((ulong)q[1] << 32) | (ulong)q[0];\n"
"  return (pred_op == 0u) ? (pv == 0ul) : (pv != 0ul);\n"
"}\n"
"kernel void db_pstat_1x(const device DbPstatParams &p [[buffer(0)]],\n"
"                        depth2d<float> d [[texture(0)]]) {\n"
"  if (db_pred_skip(p.pred_va, p.pred_op)) return;\n"
"  ulong cnt = 0ul;\n"
"  for (uint y = p.y0; y < p.y1; y++) {\n"
"    for (uint x = p.x0; x < p.x1; x++) {\n"
"      float z = d.read(uint2(x, y), p.level);\n"
"      if (p.lo <= z && z <= p.hi) cnt++;\n"
"    }\n"
"  }\n"
"  for (uint t = 0u; t < p.num_targets; t++) {\n"
"    if (p.targets[t]) db_add_u64(p.targets[t] + 56ul, cnt);\n"
"  }\n"
"}\n"
"kernel void db_pstat_1x_arr(const device DbPstatParams &p [[buffer(0)]],\n"
"                            depth2d_array<float> d [[texture(0)]]) {\n"
"  if (db_pred_skip(p.pred_va, p.pred_op)) return;\n"
"  ulong cnt = 0ul;\n"
"  for (uint y = p.y0; y < p.y1; y++) {\n"
"    for (uint x = p.x0; x < p.x1; x++) {\n"
"      float z = d.read(uint2(x, y), p.slice, p.level);\n"
"      if (p.lo <= z && z <= p.hi) cnt++;\n"
"    }\n"
"  }\n"
"  for (uint t = 0u; t < p.num_targets; t++) {\n"
"    if (p.targets[t]) db_add_u64(p.targets[t] + 56ul, cnt);\n"
"  }\n"
"}\n"
"kernel void db_pstat_ms(const device DbPstatParams &p [[buffer(0)]],\n"
"                        depth2d_ms<float> d [[texture(0)]]) {\n"
"  if (db_pred_skip(p.pred_va, p.pred_op)) return;\n"
"  ulong cnt = 0ul;\n"
"  for (uint y = p.y0; y < p.y1; y++) {\n"
"    for (uint x = p.x0; x < p.x1; x++) {\n"
"      bool any = false;\n"
"      for (uint s = 0u; s < p.samples; s++) {\n"
"        float z = d.read(uint2(x, y), s);\n"
"        if (p.lo <= z && z <= p.hi) { any = true; break; }\n"
"      }\n"
"      if (any) cnt++;\n"
"    }\n"
"  }\n"
"  for (uint t = 0u; t < p.num_targets; t++) {\n"
"    if (p.targets[t]) db_add_u64(p.targets[t] + 56ul, cnt);\n"
"  }\n"
"}\n"
"kernel void db_pstat_ms_arr(const device DbPstatParams &p [[buffer(0)]],\n"
"                            depth2d_ms_array<float> d [[texture(0)]]) {\n"
"  if (db_pred_skip(p.pred_va, p.pred_op)) return;\n"
"  ulong cnt = 0ul;\n"
"  for (uint y = p.y0; y < p.y1; y++) {\n"
"    for (uint x = p.x0; x < p.x1; x++) {\n"
"      bool any = false;\n"
"      for (uint s = 0u; s < p.samples; s++) {\n"
"        float z = d.read(uint2(x, y), p.slice, s);\n"
"        if (p.lo <= z && z <= p.hi) { any = true; break; }\n"
"      }\n"
"      if (any) cnt++;\n"
"    }\n"
"  }\n"
"  for (uint t = 0u; t < p.num_targets; t++) {\n"
"    if (p.targets[t]) db_add_u64(p.targets[t] + 56ul, cnt);\n"
"  }\n"
"}\n";

struct DbMaskKey {
  uint32_t w, h, samples;
  bool operator==(const DbMaskKey &o) const { return w == o.w && h == o.h && samples == o.samples; }
};

struct DbMaskKeyHash {
  size_t operator()(const DbMaskKey &k) const {
    return ((size_t)k.w * 73856093u) ^ ((size_t)k.h * 19349663u) ^ ((size_t)k.samples * 83492791u);
  }
};

struct DbDeviceState {
  std::mutex lock;
  id<MTLLibrary> lib = nil;
  id<MTLDepthStencilState> write_dss = nil;
  std::unordered_map<uint32_t, id<MTLRenderPipelineState>> mask_psos;
  id<MTLComputePipelineState> pstat_1x = nil;
  id<MTLComputePipelineState> pstat_1x_arr = nil;
  id<MTLComputePipelineState> pstat_ms = nil;
  id<MTLComputePipelineState> pstat_ms_arr = nil;
  std::unordered_map<DbMaskKey, id<MTLTexture>, DbMaskKeyHash> masks;
  Device *dev = nullptr;
  ~DbDeviceState() {
    if (dev) {
      for (auto &kv : masks) {
        if (kv.second) dev->remove(kv.second);
      }
    }
  }
};

std::mutex g_db_lock;
std::unordered_map<Device *, std::unique_ptr<DbDeviceState>> g_db_devs;

DbDeviceState &db_state(Device *d) {
  std::lock_guard<std::mutex> g(g_db_lock);
  auto &p = g_db_devs[d];
  if (!p) {
    p = std::make_unique<DbDeviceState>();
    p->dev = d;
  }
  return *p;
}

bool ensure_db_lib_locked(Device *d, DbDeviceState &st) {
  if (st.lib) return true;
  NSError *err = nil;
  MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
  ld.source = kDepthBoundsSrc;
  st.lib = [d->compiler newLibraryWithDescriptor:ld error:&err];
  if (!st.lib) {
    BERR("depth bounds library failed: %s", err ? err.localizedDescription.UTF8String : "?");
    return false;
  }
  MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
  dsd.depthCompareFunction = MTLCompareFunctionAlways;
  dsd.depthWriteEnabled = NO;
  MTLStencilDescriptor *sd = [MTLStencilDescriptor new];
  sd.stencilCompareFunction = MTLCompareFunctionAlways;
  sd.stencilFailureOperation = MTLStencilOperationKeep;
  sd.depthFailureOperation = MTLStencilOperationKeep;
  sd.depthStencilPassOperation = MTLStencilOperationReplace;
  sd.readMask = 0xff;
  sd.writeMask = 0xff;
  dsd.frontFaceStencil = sd;
  dsd.backFaceStencil = sd;
  st.write_dss = [d->mtl newDepthStencilStateWithDescriptor:dsd];

  auto mk_cs = [&](NSString *name) -> id<MTLComputePipelineState> {
    MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
    fd.library = st.lib;
    fd.name = name;
    MTL4ComputePipelineDescriptor *cd = [MTL4ComputePipelineDescriptor new];
    cd.computeFunctionDescriptor = fd;
    NSError *ce = nil;
    return [d->compiler newComputePipelineStateWithDescriptor:cd compilerTaskOptions:nil error:&ce];
  };
  st.pstat_1x = mk_cs(@"db_pstat_1x");
  st.pstat_1x_arr = mk_cs(@"db_pstat_1x_arr");
  st.pstat_ms = mk_cs(@"db_pstat_ms");
  st.pstat_ms_arr = mk_cs(@"db_pstat_ms_arr");
  return st.write_dss != nil;
}

id<MTLRenderPipelineState> get_db_mask_pso_locked(Device *d, DbDeviceState &st, NSUInteger samples, bool is_arr) {
  const uint32_t key = ((uint32_t)samples << 1) | (is_arr ? 1u : 0u);
  auto it = st.mask_psos.find(key);
  if (it != st.mask_psos.end()) return it->second;
  if (!ensure_db_lib_locked(d, st)) return nil;
  MTL4LibraryFunctionDescriptor *vf = [MTL4LibraryFunctionDescriptor new];
  vf.library = st.lib;
  vf.name = @"db_mask_vs";
  MTL4LibraryFunctionDescriptor *ff = [MTL4LibraryFunctionDescriptor new];
  ff.library = st.lib;
  ff.name = (samples > 1) ? (is_arr ? @"db_mask_fs_ms_arr" : @"db_mask_fs_ms")
                          : (is_arr ? @"db_mask_fs_1x_arr" : @"db_mask_fs_1x");
  MTL4RenderPipelineDescriptor *rpd = [MTL4RenderPipelineDescriptor new];
  rpd.vertexFunctionDescriptor = vf;
  rpd.fragmentFunctionDescriptor = ff;
  rpd.rasterSampleCount = samples;
  NSError *err = nil;
  id<MTLRenderPipelineState> pso = [d->compiler newRenderPipelineStateWithDescriptor:rpd
                                                                 compilerTaskOptions:nil
                                                                               error:&err];
  if (!pso) BERR("depth bounds mask pso (%lu) failed: %s", (unsigned long)samples, err ? err.localizedDescription.UTF8String : "?");
  st.mask_psos[key] = pso;
  return pso;
}

id<MTLTexture> get_db_mask_tex_locked(Device *d, DbDeviceState &st, uint32_t w, uint32_t h, NSUInteger samples) {
  DbMaskKey k{w, h, (uint32_t)samples};
  auto it = st.masks.find(k);
  if (it != st.masks.end()) return it->second;
  MTLTextureDescriptor *td = [MTLTextureDescriptor new];
  td.textureType = (samples > 1) ? MTLTextureType2DMultisample : MTLTextureType2D;
  td.pixelFormat = MTLPixelFormatStencil8;
  td.width = w;
  td.height = h;
  td.mipmapLevelCount = 1;
  td.arrayLength = 1;
  td.sampleCount = samples;
  td.storageMode = MTLStorageModePrivate;
  td.usage = MTLTextureUsageRenderTarget;
  id<MTLTexture> tex = [d->mtl newTextureWithDescriptor:td];
  if (!tex) return nil;
  d->add(tex);
  st.masks[k] = tex;
  return tex;
}

}

void depth_bounds_device_cleanup(Device *d) {
  std::lock_guard<std::mutex> g(g_db_lock);
  g_db_devs.erase(d);
}

bool depth_bounds_update_mask(Device *d, Queue *q, id<MTL4CommandBuffer> cb, id<MTLTexture> depth_tex,
                              uint32_t level, uint32_t slice, float min_z, float max_z, DbAllocFn alloc_fn,
                              void *alloc_ctx, id<MTLTexture> __strong *out_mask) {
  if (!d || !q || !cb || !depth_tex || !out_mask) return false;
  const uint32_t w = std::max<uint32_t>(1u, (uint32_t)(depth_tex.width >> level));
  const uint32_t h = std::max<uint32_t>(1u, (uint32_t)(depth_tex.height >> level));
  const NSUInteger samples = std::max<NSUInteger>(1u, depth_tex.sampleCount);
  const bool is_arr = depth_tex.textureType == MTLTextureType2DArray ||
                      depth_tex.textureType == MTLTextureType2DMultisampleArray;

  DbDeviceState &st = db_state(d);
  id<MTLRenderPipelineState> pso = nil;
  id<MTLDepthStencilState> dss = nil;
  id<MTLTexture> mask = nil;
  {
    std::lock_guard<std::mutex> g(st.lock);
    pso = get_db_mask_pso_locked(d, st, samples, is_arr);
    dss = st.write_dss;
    mask = get_db_mask_tex_locked(d, st, w, h, samples);
  }
  if (!pso || !dss || !mask) return false;

  d->commit_residency();

  struct DbMaskParams {
    float lo, hi;
    uint32_t level, slice;
  };
  DbMaskParams *pp = nullptr;
  uint64_t p_va = alloc_fn(alloc_ctx, sizeof(DbMaskParams), 16, (void **)&pp);
  pp->lo = std::isnan(min_z) ? 0.0f : min_z;
  pp->hi = std::isnan(max_z) ? 0.0f : max_z;
  pp->level = level;
  pp->slice = slice;

  MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
  pass.stencilAttachment.texture = mask;
  pass.stencilAttachment.level = 0;
  pass.stencilAttachment.slice = 0;
  pass.stencilAttachment.loadAction = MTLLoadActionClear;
  pass.stencilAttachment.clearStencil = 0;
  pass.stencilAttachment.storeAction = MTLStoreActionStore;

  id<MTL4RenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
  if (!enc) return false;
  [enc barrierAfterQueueStages:MTLStageFragment | MTLStageBlit | MTLStageDispatch
                  beforeStages:MTLStageFragment
             visibilityOptions:MTL4VisibilityOptionDevice];
  [enc setRenderPipelineState:pso];
  [enc setDepthStencilState:dss];
  [enc setStencilReferenceValue:1];
  [enc setViewport:(MTLViewport){0, 0, (double)w, (double)h, 0, 1}];
  [enc setScissorRect:(MTLScissorRect){0, 0, w, h}];
  [q->aux_args setAddress:p_va atIndex:0];
  [q->aux_args setTexture:depth_tex.gpuResourceID atIndex:0];
  [enc setArgumentTable:q->aux_args atStages:MTLRenderStageFragment];
  [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  [enc endEncoding];

  *out_mask = mask;
  return true;
}

bool depth_bounds_count_pstat(Device *d, Queue *q, id<MTL4ComputeCommandEncoder> enc, id<MTLTexture> depth_tex,
                              uint32_t level, uint32_t slice, float min_z, float max_z, uint32_t x0, uint32_t y0,
                              uint32_t x1, uint32_t y1, const uint64_t *targets, uint32_t num_targets,
                              uint64_t pred_va, uint32_t pred_op, DbAllocFn alloc_fn, void *alloc_ctx) {
  if (!d || !q || !enc || !depth_tex || !targets || !num_targets || x1 <= x0 || y1 <= y0) return false;
  DbDeviceState &st = db_state(d);
  const NSUInteger samples = std::max<NSUInteger>(1u, depth_tex.sampleCount);
  const bool is_arr = depth_tex.textureType == MTLTextureType2DArray ||
                      depth_tex.textureType == MTLTextureType2DMultisampleArray;
  id<MTLComputePipelineState> cps = nil;
  {
    std::lock_guard<std::mutex> g(st.lock);
    ensure_db_lib_locked(d, st);
    cps = (samples > 1) ? (is_arr ? st.pstat_ms_arr : st.pstat_ms)
                        : (is_arr ? st.pstat_1x_arr : st.pstat_1x);
  }
  if (!cps) return false;

  d->commit_residency();

  struct DbPstatParams {
    uint64_t targets[16];
    uint64_t pred_va;
    float lo, hi;
    uint32_t x0, y0, x1, y1;
    uint32_t samples;
    uint32_t num_targets;
    uint32_t pred_op;
    uint32_t level;
    uint32_t slice;
    uint32_t pad;
  };
  DbPstatParams *pp = nullptr;
  uint64_t p_va = alloc_fn(alloc_ctx, sizeof(DbPstatParams), 16, (void **)&pp);
  memset(pp, 0, sizeof(*pp));
  uint32_t nt = std::min<uint32_t>(num_targets, 16u);
  for (uint32_t i = 0; i < nt; i++) pp->targets[i] = targets[i];
  pp->pred_va = pred_va;
  pp->lo = std::isnan(min_z) ? 0.0f : min_z;
  pp->hi = std::isnan(max_z) ? 0.0f : max_z;
  pp->x0 = x0;
  pp->y0 = y0;
  pp->x1 = x1;
  pp->y1 = y1;
  pp->samples = (uint32_t)samples;
  pp->num_targets = nt;
  pp->pred_op = pred_op;
  pp->level = level;
  pp->slice = slice;

  [enc barrierAfterQueueStages:MTLStageFragment | MTLStageBlit | MTLStageDispatch
                  beforeStages:MTLStageDispatch
             visibilityOptions:MTL4VisibilityOptionDevice];
  [enc setComputePipelineState:cps];
  [q->aux_args setAddress:p_va atIndex:0];
  [q->aux_args setTexture:depth_tex.gpuResourceID atIndex:0];
  [enc setArgumentTable:q->aux_args];
  [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
  return true;
}

}
