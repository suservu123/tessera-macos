#include "dxmfsr.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include "dxmfsr_shader.inc"

namespace d3d12mtl::backend {

namespace {

struct FsrParams {
  uint32_t rw, rh, W, H;
  uint32_t prev_rw, prev_rh;
  float jx, jy;
  float djx, djy;
  float mvx, mvy;
  float pre_exp;
  uint32_t flags;
  float max_n, gamma, depth_thr, ks, eps, ex;
  float pixfix, rcas;
  uint32_t col_ox, col_oy, dep_ox, dep_oy;
  uint32_t mv_ox, mv_oy, mv_w, mv_h;
  uint32_t out_ox, out_oy;
};

static_assert(sizeof(FsrParams) == 128, "FsrParams must match MSL 128-byte layout");

constexpr uint32_t kFlagReset       = 1u << 0;
constexpr uint32_t kFlagReversed    = 1u << 1;
constexpr uint32_t kFlagJitteredMV  = 1u << 2;
constexpr uint32_t kFlagOutputResMV = 1u << 3;
constexpr uint32_t kFlagHasExposure = 1u << 4;
constexpr size_t kMaxOwners = 8;

struct OwnerState {
  id<MTLTexture> dil[2] = {};
  id<MTLTexture> hist[2] = {};
  id<MTLTexture> depth_hist[2] = {};
  NSUInteger alloc_in_w = 0, alloc_in_h = 0;
  NSUInteger alloc_out_w = 0, alloc_out_h = 0;
  NSUInteger prev_in_w = 0, prev_in_h = 0;
  float prev_jx = 0.0f, prev_jy = 0.0f;
  uint64_t last_use = 0;
  uint32_t idx = 0;
  bool has_hist = false;
  bool force_reset = false;
  bool last_fused = true;
};

struct DeviceFsrState {
  std::mutex lock;
  id<MTLComputePipelineState> pso_fused = nil, pso_fused_depth = nil;
  id<MTLComputePipelineState> pso_prep = nil, pso_prep_depth = nil, pso_accum = nil;
  id<MTL4ArgumentTable> fsr_args = nil;
  id<MTLTexture> dummy_expo = nil;
  std::unordered_map<uint64_t, OwnerState> owners;
  uint64_t use_clock = 0;
  bool failed = false;
};

bool is_depth_format(MTLPixelFormat f) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  return f == MTLPixelFormatDepth32Float || f == MTLPixelFormatDepth16Unorm || f == MTLPixelFormatDepth32Float_Stencil8 ||
         f == MTLPixelFormatDepth24Unorm_Stencil8;
#pragma clang diagnostic pop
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

void bury_owner(Device *d, OwnerState &o) {
  auto bury = [&](id<MTLTexture> __strong &t) {
    if (t) {
      device_bury(d, t);
      t = nil;
    }
  };
  for (auto &t : o.dil) bury(t);
  for (auto &t : o.hist) bury(t);
  for (auto &t : o.depth_hist) bury(t);
  o.alloc_in_w = o.alloc_in_h = o.alloc_out_w = o.alloc_out_h = 0;
  o.has_hist = false;
}

std::mutex &dev_map_lock() {
  static std::mutex &lock = *new std::mutex;
  return lock;
}

std::unordered_map<Device *, DeviceFsrState *> &dev_map() {
  static auto &by_dev = *new std::unordered_map<Device *, DeviceFsrState *>;
  return by_dev;
}

DeviceFsrState *find_state_for(Device *d) {
  std::lock_guard<std::mutex> g(dev_map_lock());
  auto it = dev_map().find(d);
  if (it == dev_map().end() || !it->second || it->second->failed) return nullptr;
  return it->second;
}

DeviceFsrState *state_for(Device *d) {
  std::lock_guard<std::mutex> g(dev_map_lock());
  DeviceFsrState *&st = dev_map()[d];
  if (st) return st->failed ? nullptr : st;
  st = new DeviceFsrState{};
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
  st->pso_fused = make_pso(@"fsr_fused_16x16");
  st->pso_fused_depth = make_pso(@"fsr_fused_16x16_depth");
  st->pso_prep = make_pso(@"fsr_prep");
  st->pso_prep_depth = make_pso(@"fsr_prep_depth");
  st->pso_accum = make_pso(@"fsr_accum");

  MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
  atd.maxBufferBindCount = 2;
  atd.maxTextureBindCount = 10;
  st->fsr_args = [d->mtl newArgumentTableWithDescriptor:atd error:&err];

  MTLTextureDescriptor *ed = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Float
                                                                                width:1
                                                                               height:1
                                                                            mipmapped:NO];
  ed.storageMode = MTLStorageModeShared;
  ed.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  ed.usage = MTLTextureUsageShaderRead;
  st->dummy_expo = [d->mtl newTextureWithDescriptor:ed];
  if (st->dummy_expo) {
    __fp16 one = (__fp16)1.0f;
    [st->dummy_expo replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:&one bytesPerRow:2];
    d->add(st->dummy_expo);
    d->commit_residency();
  }

  if (!st->pso_fused || !st->pso_fused_depth || !st->pso_prep || !st->pso_prep_depth ||
      !st->pso_accum || !st->fsr_args || !st->dummy_expo) {
    BERR("DXM-FSR pipeline/table setup failed: %s", err ? err.localizedDescription.UTF8String : "unknown");
    st->failed = true;
    return nullptr;
  }
  BLOG("DXM-FSR pipelines ready (1-Pass Fused 16x16 default + 2-Pass fallback)");
  return st;
}

bool validate_frame(const DxmFsrFrame &f, NSUInteger &eff_mv_w, NSUInteger &eff_mv_h) {
  if (!f.color || !f.depth || !f.motion || !f.dst) return false;
  if (!(f.dst.usage & MTLTextureUsageShaderWrite)) return false;
  if (!(f.color.usage & MTLTextureUsageShaderRead) ||
      !(f.depth.usage & MTLTextureUsageShaderRead) ||
      !(f.motion.usage & MTLTextureUsageShaderRead))
    return false;
  if (!std::isfinite(f.jitter_x) || !std::isfinite(f.jitter_y)) return false;
  if (!std::isfinite(f.mv_scale_x) || !std::isfinite(f.mv_scale_y)) return false;
  if (f.in_w == 0 || f.in_h == 0 || f.out_w == 0 || f.out_h == 0) return false;
  if (f.in_w > f.out_w || f.in_h > f.out_h) return false;

  eff_mv_w = f.mv_w ? f.mv_w : (f.output_res_mv ? f.out_w : f.in_w);
  eff_mv_h = f.mv_h ? f.mv_h : (f.output_res_mv ? f.out_h : f.in_h);
  if (eff_mv_w == 0 || eff_mv_h == 0) return false;

  if ((uint64_t)f.col_ox + f.in_w > (uint64_t)f.color.width) return false;
  if ((uint64_t)f.col_oy + f.in_h > (uint64_t)f.color.height) return false;
  if ((uint64_t)f.dep_ox + f.in_w > (uint64_t)f.depth.width) return false;
  if ((uint64_t)f.dep_oy + f.in_h > (uint64_t)f.depth.height) return false;
  if ((uint64_t)f.mv_ox + eff_mv_w > (uint64_t)f.motion.width) return false;
  if ((uint64_t)f.mv_oy + eff_mv_h > (uint64_t)f.motion.height) return false;
  if ((uint64_t)f.out_ox + f.out_w > (uint64_t)f.dst.width) return false;
  if ((uint64_t)f.out_oy + f.out_h > (uint64_t)f.dst.height) return false;
  return true;
}

} // namespace

void dxmfsr_invalidate_owner(Device *d, uint64_t owner) {
  if (!d) return;
  DeviceFsrState *st = find_state_for(d);
  if (!st) return;
  std::lock_guard<std::mutex> g(st->lock);
  auto it = st->owners.find(owner);
  if (it != st->owners.end()) it->second.force_reset = true;
}

bool dxmfsr_encode(Device *d, id<MTL4CommandBuffer> cb, id<MTL4ArgumentTable> /*args*/,
                   uint64_t (^alloc_upload)(uint64_t bytes, uint64_t align, void **cpu_out),
                   id<MTLFence> (^prepare_cb)(void), const DxmFsrFrame &f) {
  if (!d || !cb || !alloc_upload) return false;
  DeviceFsrState *st = state_for(d);
  if (!st) return false;

  std::lock_guard<std::mutex> g(st->lock);

  NSUInteger eff_mv_w = 0, eff_mv_h = 0;
  if (!validate_frame(f, eff_mv_w, eff_mv_h)) {
    auto it = st->owners.find(f.owner);
    if (it != st->owners.end()) it->second.force_reset = true;
    return false;
  }

  if (st->owners.size() >= kMaxOwners && st->owners.find(f.owner) == st->owners.end()) {
    auto oldest = st->owners.begin();
    for (auto it = st->owners.begin(); it != st->owners.end(); ++it)
      if (it->second.last_use < oldest->second.last_use) oldest = it;
    bury_owner(d, oldest->second);
    st->owners.erase(oldest);
  }
  OwnerState &o = st->owners[f.owner];
  o.last_use = ++st->use_clock;

  const bool use_fused = live_value("D3D12MTL_DXMFSR_FUSED", 1.0) > 0.0;
  const NSUInteger req_in_w = std::max(f.in_w, f.max_in_w);
  const NSUInteger req_in_h = std::max(f.in_h, f.max_in_h);
  bool need_commit = false;

  if (!o.hist[0] || !o.depth_hist[0] || o.alloc_out_w != f.out_w || o.alloc_out_h != f.out_h) {
    bury_owner(d, o);
    o.hist[0] = make_tex(d, MTLPixelFormatRGBA16Float, f.out_w, f.out_h);
    o.hist[1] = make_tex(d, MTLPixelFormatRGBA16Float, f.out_w, f.out_h);
    o.depth_hist[0] = make_tex(d, MTLPixelFormatR16Float, f.out_w, f.out_h);
    o.depth_hist[1] = make_tex(d, MTLPixelFormatR16Float, f.out_w, f.out_h);
    if (!o.hist[0] || !o.hist[1] || !o.depth_hist[0] || !o.depth_hist[1]) {
      bury_owner(d, o);
      o.force_reset = true;
      return false;
    }
    o.alloc_out_w = f.out_w;
    o.alloc_out_h = f.out_h;
    o.has_hist = false;
    need_commit = true;
  }

  if (!use_fused && (!o.dil[0] || req_in_w > o.alloc_in_w || req_in_h > o.alloc_in_h)) {
    auto bury_tex = [&](id<MTLTexture> __strong &t) {
      if (t) {
        device_bury(d, t);
        t = nil;
      }
    };
    for (auto &t : o.dil) bury_tex(t);
    o.dil[0] = make_tex(d, MTLPixelFormatRGBA32Float, req_in_w, req_in_h);
    o.dil[1] = make_tex(d, MTLPixelFormatRGBA32Float, req_in_w, req_in_h);
    if (!o.dil[0] || !o.dil[1]) {
      for (auto &t : o.dil) bury_tex(t);
      o.alloc_in_w = o.alloc_in_h = 0;
      o.force_reset = true;
      return false;
    }
    o.alloc_in_w = req_in_w;
    o.alloc_in_h = req_in_h;
    o.force_reset = true;
    need_commit = true;
  }

  if (need_commit) d->commit_residency();

  const bool mode_switched = o.has_hist && (o.last_fused != use_fused);
  const bool do_reset = f.reset || o.force_reset || !o.has_hist || mode_switched;
  const float cur_jx = -f.jitter_x;
  const float cur_jy = -f.jitter_y;
  const float djx = do_reset ? 0.0f : (o.prev_jx - cur_jx);
  const float djy = do_reset ? 0.0f : (o.prev_jy - cur_jy);
  const float eff_pre_exp = (std::isfinite(f.pre_exposure) && f.pre_exposure > 1e-4f) ? f.pre_exposure : 1.0f;

  const bool use_expo_tex = !f.auto_exposure && f.exposure != nil &&
                            (f.exposure.usage & MTLTextureUsageShaderRead) != 0 &&
                            f.exposure.width >= 1 && f.exposure.height >= 1;

  const double rcas_env = live_value("D3D12MTL_DXMFSR_RCAS", -1.0);
  const float rcas_eff = (rcas_env < 0.0)
                             ? (f.sr_follows ? 0.0f : 0.35f)
                             : std::clamp((float)rcas_env, 0.0f, 1.0f);

  FsrParams *p = nullptr;
  const uint64_t va = alloc_upload(sizeof(FsrParams), 16, (void **)&p);
  if (!va || !p) {
    o.force_reset = true;
    return false;
  }
  std::memset(p, 0, sizeof(*p));
  p->rw = (uint32_t)f.in_w;
  p->rh = (uint32_t)f.in_h;
  p->W = (uint32_t)f.out_w;
  p->H = (uint32_t)f.out_h;
  p->prev_rw = (uint32_t)(do_reset ? f.in_w : o.prev_in_w);
  p->prev_rh = (uint32_t)(do_reset ? f.in_h : o.prev_in_h);
  p->jx = cur_jx;
  p->jy = cur_jy;
  p->djx = djx;
  p->djy = djy;
  p->mvx = f.mv_scale_x * (float)f.in_w / (float)eff_mv_w;
  p->mvy = f.mv_scale_y * (float)f.in_h / (float)eff_mv_h;
  p->pre_exp = eff_pre_exp;

  uint32_t flags = 0;
  if (do_reset) flags |= kFlagReset;
  if (f.depth_reversed) flags |= kFlagReversed;
  if (f.jittered_mv) flags |= kFlagJitteredMV;
  if (f.output_res_mv) flags |= kFlagOutputResMV;
  if (use_expo_tex) flags |= kFlagHasExposure;
  p->flags = flags;

  p->max_n = (float)live_value("D3D12MTL_DXMFSR_MAXN", 16.0);
  p->gamma = (float)live_value("D3D12MTL_DXMFSR_GAMMA", 2.5);
  p->depth_thr = (float)live_value("D3D12MTL_DXMFSR_DEPTH", 0.1);
  p->ks = (float)live_value("D3D12MTL_DXMFSR_KS", 4.0);
  p->eps = (float)live_value("D3D12MTL_DXMFSR_EPS", 0.01);
  p->ex = 0.0f;
  p->pixfix = std::clamp((float)live_value("D3D12MTL_DXMFSR_PIXFIX", 0.5), 0.0f, 1.0f);
  p->rcas = rcas_eff;
  p->col_ox = (uint32_t)f.col_ox;
  p->col_oy = (uint32_t)f.col_oy;
  p->dep_ox = (uint32_t)f.dep_ox;
  p->dep_oy = (uint32_t)f.dep_oy;
  p->mv_ox = (uint32_t)f.mv_ox;
  p->mv_oy = (uint32_t)f.mv_oy;
  p->mv_w = (uint32_t)eff_mv_w;
  p->mv_h = (uint32_t)eff_mv_h;
  p->out_ox = (uint32_t)f.out_ox;
  p->out_oy = (uint32_t)f.out_oy;

  const uint32_t cur = o.idx & 1u;
  id<MTLTexture> expo_bind = use_expo_tex ? f.exposure : st->dummy_expo;
  id<MTL4ArgumentTable> tbl = st->fsr_args;
  id<MTLFence> wait_fence = prepare_cb ? prepare_cb() : nil;

  id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
  [ce barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
  if (wait_fence) [ce waitForFence:wait_fence beforeEncoderStages:MTLStageDispatch];

  if (use_fused) {
    [ce setComputePipelineState:is_depth_format(f.depth.pixelFormat) ? st->pso_fused_depth : st->pso_fused];
    [tbl setTexture:f.color.gpuResourceID atIndex:0];
    [tbl setTexture:f.depth.gpuResourceID atIndex:1];
    [tbl setTexture:f.motion.gpuResourceID atIndex:2];
    [tbl setTexture:o.hist[cur ^ 1u].gpuResourceID atIndex:3];
    [tbl setTexture:o.hist[cur].gpuResourceID atIndex:4];
    [tbl setTexture:f.dst.gpuResourceID atIndex:5];
    [tbl setTexture:o.depth_hist[cur ^ 1u].gpuResourceID atIndex:6];
    [tbl setTexture:o.depth_hist[cur].gpuResourceID atIndex:7];
    [tbl setTexture:expo_bind.gpuResourceID atIndex:8];
    [tbl setAddress:va atIndex:0];
    [ce setArgumentTable:tbl];
    [ce dispatchThreadgroups:MTLSizeMake((f.out_w + 15) / 16, (f.out_h + 15) / 16, 1)
       threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
  } else {
    [ce setComputePipelineState:is_depth_format(f.depth.pixelFormat) ? st->pso_prep_depth : st->pso_prep];
    [tbl setTexture:f.depth.gpuResourceID atIndex:0];
    [tbl setTexture:f.motion.gpuResourceID atIndex:1];
    [tbl setTexture:o.dil[cur].gpuResourceID atIndex:2];
    [tbl setAddress:va atIndex:0];
    [ce setArgumentTable:tbl];
    [ce dispatchThreadgroups:MTLSizeMake((f.in_w + 15) / 16, (f.in_h + 15) / 16, 1)
       threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];

    [ce barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];

    [ce setComputePipelineState:st->pso_accum];
    [tbl setTexture:f.color.gpuResourceID atIndex:0];
    [tbl setTexture:o.dil[cur].gpuResourceID atIndex:1];
    [tbl setTexture:o.dil[cur ^ 1u].gpuResourceID atIndex:2];
    [tbl setTexture:o.hist[cur ^ 1u].gpuResourceID atIndex:3];
    [tbl setTexture:o.hist[cur].gpuResourceID atIndex:4];
    [tbl setTexture:f.dst.gpuResourceID atIndex:5];
    [tbl setTexture:expo_bind.gpuResourceID atIndex:6];
    [tbl setAddress:va atIndex:0];
    [ce setArgumentTable:tbl];
    [ce dispatchThreadgroups:MTLSizeMake((f.out_w + 15) / 16, (f.out_h + 15) / 16, 1)
       threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
  }

  [ce barrierAfterStages:MTLStageDispatch beforeQueueStages:MTLStageAll visibilityOptions:MTL4VisibilityOptionDevice];
  [ce endEncoding];

  o.idx++;
  o.has_hist = true;
  o.force_reset = false;
  o.last_fused = use_fused;
  o.prev_in_w = f.in_w;
  o.prev_in_h = f.in_h;
  o.prev_jx = cur_jx;
  o.prev_jy = cur_jy;
  return true;
}

} // namespace d3d12mtl::backend
