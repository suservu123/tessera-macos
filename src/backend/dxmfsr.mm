#include "dxmfsr.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>

#include "dxmfsr_shader.inc"

namespace d3d12mtl::backend {

namespace {

struct FsrParams {
  uint32_t rw, rh, W, H;
  float jx, jy, mvx, mvy;
  float pre_exp;
  uint32_t flags;
  float max_n, gamma, depth_thr, ks, eps, ex;
  uint32_t col_ox, col_oy, dep_ox, dep_oy;
  uint32_t mv_ox, mv_oy, mv_w, mv_h;
  uint32_t out_ox, out_oy, pad0, pad1;
};

struct FsrState {
  id<MTLComputePipelineState> pso_prep = nil, pso_prep_depth = nil, pso_accum = nil;
  id<MTLTexture> dil[2] = {};
  id<MTLTexture> hist[2] = {};
  NSUInteger in_w = 0, in_h = 0, out_w = 0, out_h = 0;
  uint32_t idx = 0;
  bool has_hist = false;
  bool failed = false;
};

bool is_depth_format(MTLPixelFormat f) {
  return f == MTLPixelFormatDepth32Float || f == MTLPixelFormatDepth16Unorm || f == MTLPixelFormatDepth32Float_Stencil8 ||
         f == MTLPixelFormatDepth24Unorm_Stencil8;
}

id<MTLTexture> make_tex(Device *d, MTLPixelFormat fmt, NSUInteger w, NSUInteger h) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
  td.storageMode = MTLStorageModePrivate;
  td.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  id<MTLTexture> t = [d->mtl newTextureWithDescriptor:td];
  if (t) d->add(t);
  return t;
}

FsrState *state_for(Device *d) {
  static std::mutex &lock = *new std::mutex;
  static auto &by_dev = *new std::unordered_map<Device *, FsrState *>;
  std::lock_guard<std::mutex> g(lock);
  FsrState *&st = by_dev[d];
  if (st) return st->failed ? nullptr : st;
  st = new FsrState{};
  NSError *err = nil;
  MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
  ld.source = [NSString stringWithUTF8String:kDxmFsrSource];
  id<MTLLibrary> lib = [d->compiler newLibraryWithDescriptor:ld error:&err];
  if (!lib) {
    BERR("DXM-FSR library compile failed: %s", err.localizedDescription.UTF8String);
    st->failed = true;
    return nullptr;
  }
  auto make_pso = [&](NSString *name) -> id<MTLComputePipelineState> {
    MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
    fd.library = lib;
    fd.name = name;
    MTL4ComputePipelineDescriptor *cpd = [MTL4ComputePipelineDescriptor new];
    cpd.computeFunctionDescriptor = fd;
    cpd.requiredThreadsPerThreadgroup = MTLSizeMake(16, 16, 1);
    return [d->compiler newComputePipelineStateWithDescriptor:cpd compilerTaskOptions:nil error:&err];
  };
  st->pso_prep = make_pso(@"fsr_prep");
  st->pso_prep_depth = make_pso(@"fsr_prep_depth");
  st->pso_accum = make_pso(@"fsr_accum");
  if (!st->pso_prep || !st->pso_prep_depth || !st->pso_accum) {
    BERR("DXM-FSR pipeline compile failed: %s", err.localizedDescription.UTF8String);
    st->failed = true;
    return nullptr;
  }
  BLOG("DXM-FSR pipelines ready");
  return st;
}

}

bool dxmfsr_encode(Device *d, id<MTL4CommandBuffer> cb, id<MTL4ArgumentTable> args,
                   uint64_t (^alloc_upload)(uint64_t bytes, uint64_t align, void **cpu_out), const DxmFsrFrame &f) {
  if (!d || !cb || !args || !f.color || !f.depth || !f.motion || !f.dst) return false;
  if (f.in_w == 0 || f.in_h == 0 || f.in_w > f.out_w || f.in_h > f.out_h) return false;
  if (!(f.dst.usage & MTLTextureUsageShaderWrite)) return false;
  FsrState *st = state_for(d);
  if (!st) return false;

  if (!st->hist[0] || st->in_w != f.in_w || st->in_h != f.in_h || st->out_w != f.out_w || st->out_h != f.out_h) {
    for (auto &t : st->dil) if (t) device_bury(d, t);
    for (auto &t : st->hist) if (t) device_bury(d, t);
    st->dil[0] = make_tex(d, MTLPixelFormatRGBA32Float, f.in_w, f.in_h);
    st->dil[1] = make_tex(d, MTLPixelFormatRGBA32Float, f.in_w, f.in_h);
    st->hist[0] = make_tex(d, MTLPixelFormatRGBA16Float, f.out_w, f.out_h);
    st->hist[1] = make_tex(d, MTLPixelFormatRGBA16Float, f.out_w, f.out_h);
    st->in_w = f.in_w;
    st->in_h = f.in_h;
    st->out_w = f.out_w;
    st->out_h = f.out_h;
    st->has_hist = false;
    if (!st->dil[0] || !st->dil[1] || !st->hist[0] || !st->hist[1]) {
      st->hist[0] = nil;
      return false;
    }
    d->commit_residency();
  }

  FsrParams *p = nullptr;
  uint64_t va = alloc_upload(sizeof(FsrParams), 16, (void **)&p);
  if (!va || !p) return false;
  memset(p, 0, sizeof(*p));
  p->rw = (uint32_t)f.in_w;
  p->rh = (uint32_t)f.in_h;
  p->W = (uint32_t)f.out_w;
  p->H = (uint32_t)f.out_h;
  p->jx = -f.jitter_x;
  p->jy = -f.jitter_y;
  const NSUInteger mv_w = std::max<NSUInteger>(1, f.mv_w);
  const NSUInteger mv_h = std::max<NSUInteger>(1, f.mv_h);
  p->mvx = f.mv_scale_x * (float)f.in_w / (float)mv_w;
  p->mvy = f.mv_scale_y * (float)f.in_h / (float)mv_h;
  p->pre_exp = 1.0f;
  p->flags = ((f.reset || !st->has_hist) ? 1u : 0u) | (f.depth_reversed ? 2u : 0u);
  p->max_n = (float)live_value("D3D12MTL_DXMFSR_MAXN", 16.0);
  p->gamma = (float)live_value("D3D12MTL_DXMFSR_GAMMA", 2.5);
  p->depth_thr = (float)live_value("D3D12MTL_DXMFSR_DEPTH", 0.1);
  p->ks = (float)live_value("D3D12MTL_DXMFSR_KS", 4.0);
  p->eps = (float)live_value("D3D12MTL_DXMFSR_EPS", 0.01);
  p->ex = 0.0f;
  p->col_ox = (uint32_t)f.col_ox;
  p->col_oy = (uint32_t)f.col_oy;
  p->dep_ox = (uint32_t)f.dep_ox;
  p->dep_oy = (uint32_t)f.dep_oy;
  p->mv_ox = (uint32_t)f.mv_ox;
  p->mv_oy = (uint32_t)f.mv_oy;
  p->mv_w = (uint32_t)mv_w;
  p->mv_h = (uint32_t)mv_h;

  const uint32_t cur = st->idx & 1u;
  id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
  [ce barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
  [ce setComputePipelineState:is_depth_format(f.depth.pixelFormat) ? st->pso_prep_depth : st->pso_prep];
  [args setTexture:f.depth.gpuResourceID atIndex:0];
  [args setTexture:f.motion.gpuResourceID atIndex:1];
  [args setTexture:st->dil[cur].gpuResourceID atIndex:2];
  [args setAddress:va atIndex:0];
  [ce setArgumentTable:args];
  [ce dispatchThreadgroups:MTLSizeMake((f.in_w + 15) / 16, (f.in_h + 15) / 16, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
  [ce barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
  [ce setComputePipelineState:st->pso_accum];
  [args setTexture:f.color.gpuResourceID atIndex:0];
  [args setTexture:st->dil[cur].gpuResourceID atIndex:1];
  [args setTexture:st->dil[cur ^ 1u].gpuResourceID atIndex:2];
  [args setTexture:st->hist[cur ^ 1u].gpuResourceID atIndex:3];
  [args setTexture:st->hist[cur].gpuResourceID atIndex:4];
  [args setTexture:f.dst.gpuResourceID atIndex:5];
  [args setAddress:va atIndex:0];
  [ce setArgumentTable:args];
  [ce dispatchThreadgroups:MTLSizeMake((f.out_w + 15) / 16, (f.out_h + 15) / 16, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
  [ce barrierAfterStages:MTLStageDispatch beforeQueueStages:MTLStageAll visibilityOptions:MTL4VisibilityOptionDevice];
  [ce endEncoding];

  st->idx++;
  st->has_hist = true;
  return true;
}

}
