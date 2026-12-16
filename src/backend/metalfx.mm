// d3d12mtl Metal 4 backend — MetalFX upscaling, DXM-SR CNN/Next, temporal denoiser, and FXAA.
// SPDX-License-Identifier: LGPL-2.1-or-later
#include "backend.hpp"
#include "dxmfsr.hpp"
#import <MetalFX/MetalFX.h>
#include <simd/simd.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace d3d12mtl::backend;
#include "metalfx_cnn.inc"

namespace d3d12mtl::backend {

bool dxm_sr_encode(Device *d, Queue *q, id<MTL4CommandBuffer> cb, id<MTLTexture> in, id<MTLTexture> out, uint32_t color_enc) {
  if (live_value("D3D12MTL_MFX_SR", 1.0) <= 0.0) return false;
  id<MTL4ArgumentTable> args = nil;
  DxmCnnState *cnn = dxm_cnn_for(d, q, out.pixelFormat, 0, 0, nullptr, &args);
  if (!cnn || !args) return false;
  const float nn = (float)live_value("D3D12MTL_MFX_NN", 1.0);
  const int sr_next = (int)live_value("D3D12MTL_MFX_NEXT", 3.0);
  const bool use_ms2l = nn > 0.0f && sr_next >= 1 && cnn->pso_ms2l && cnn->weights_ms2l;
  const bool v5 = !use_ms2l && nn > 0.0f && cnn->pso_v5 && cnn->weights_v5;
  // parameters: a ring of slots in one shared buffer (presents in flight stay far below its size)
  static std::mutex &lock = *new std::mutex;
  static id<MTLBuffer> buf;
  static uint32_t slot = 0;
  uint64_t va;
  {
    std::lock_guard<std::mutex> g(lock);
    if (!buf) {
      buf = [d->mtl newBufferWithLength:64 * sizeof(DxmCnnParams) options:MTLResourceStorageModeShared];
      if (!buf) return false;
      d->add(buf);
      d->commit_residency();
    }
    DxmCnnParams *pp = (DxmCnnParams *)buf.contents + slot;
    pp->strength = nn;
    pp->crisp = (float)live_value("D3D12MTL_MFX_CRISP", 0.5);
    pp->pad[0] = color_enc;
    pp->pad[1] = 0;
    va = buf.gpuAddress + slot * sizeof(DxmCnnParams);
    slot = (slot + 1) % 64;
  }
  id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
  [ce barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageDispatch | MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
  const bool spatial_enc = color_enc != 0u;
  id<MTLComputePipelineState> pso = use_ms2l ? (spatial_enc && cnn->pso_ms2l_spatial ? cnn->pso_ms2l_spatial : cnn->pso_ms2l)
                                  : v5       ? (spatial_enc && cnn->pso_v5_spatial ? cnn->pso_v5_spatial : cnn->pso_v5)
                                             : (spatial_enc && cnn->pso_v4_spatial ? cnn->pso_v4_spatial : cnn->pso_v4);
  [ce setComputePipelineState:pso];
  [args setTexture:in.gpuResourceID atIndex:0];
  [args setTexture:out.gpuResourceID atIndex:1];
  if (use_ms2l) [args setAddress:cnn->weights_ms2l.gpuAddress atIndex:0];
  else if (v5) [args setAddress:cnn->weights_v5.gpuAddress atIndex:0];
  [args setAddress:va atIndex:1];
  [ce setArgumentTable:args];
  [ce dispatchThreadgroups:MTLSizeMake((out.width + 15) / 16, (out.height + 15) / 16, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
  [ce endEncoding];
  return true;
}

// -dxm-aa (D3D12MTL_AA, live): FXAA on the game's image (in -> out, same size and format), before MetalFX's spatial scaler.
bool dxm_aa_encode(Device *d, Queue *q, id<MTL4CommandBuffer> cb, id<MTLTexture> in, id<MTLTexture> out) {
  const double amount = live_value("D3D12MTL_AA", 0.0);
  if (amount <= 0.0) return false;
  id<MTL4ArgumentTable> args = nil;
  DxmCnnState *cnn = dxm_cnn_for(d, q, in.pixelFormat, 0, 0, nullptr, &args);
  if (!cnn || !args || !cnn->pso_aa) return false;
  static std::mutex &lock = *new std::mutex;
  static id<MTLBuffer> buf;
  static uint32_t slot = 0;
  uint64_t va;
  {
    std::lock_guard<std::mutex> g(lock);
    if (!buf) {
      buf = [d->mtl newBufferWithLength:64 * sizeof(DxmCnnParams) options:MTLResourceStorageModeShared];
      if (!buf) return false;
      d->add(buf);
      d->commit_residency();
    }
    DxmCnnParams *pp = (DxmCnnParams *)buf.contents + slot;
    pp->strength = (float)std::min(amount, 1.0); // sub-pixel amount (1 = FXAA's 0.75 x 1.33 quality default)
    pp->crisp = 0;
    pp->pad[0] = in.pixelFormat == MTLPixelFormatRGBA16Float ? 1u : 0u;
    pp->pad[1] = 0;
    va = buf.gpuAddress + slot * sizeof(DxmCnnParams);
    slot = (slot + 1) % 64;
  }
  id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
  [ce barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageDispatch | MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
  [ce setComputePipelineState:cnn->pso_aa];
  [args setTexture:in.gpuResourceID atIndex:0];
  [args setTexture:out.gpuResourceID atIndex:1];
  [args setAddress:va atIndex:1];
  [ce setArgumentTable:args];
  [ce dispatchThreadgroups:MTLSizeMake((in.width + 15) / 16, (in.height + 15) / 16, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
  [ce endEncoding];
  return true;
}

static bool use_m3_mfx_bridge(Device *d) {
  if (const char *e = getenv("D3D12MTL_MFX_M3_BRIDGE")) return e[0] != '0';
  // On Apple9 (M3, !Apple10), Metal 4's MTL4FXTemporalScaler submits Neural Engine work
  // synchronously inside preCommit; bridging classic MTLFXTemporalScaler via MTLSharedEvent avoids the stall.
  return d && d->apple_family == 9;
}

// MetalFX temporal upscale (used by our NGX/DLSS replacement, src/ngx_metalfx). MetalFX encodes its
// own encoders; a fence orders them after everything before and the queue barrier of the next encoder orders what follows.
MetalfxReplayResult metalfx_encode_upscale(
    Device *d, Queue *q, id<MTL4CommandBuffer> __strong *io_cb, const d3dmtl_cmd_metalfx_upscale *c,
    uint64_t (^alloc_upload)(uint64_t bytes, uint64_t align, void **cpu_out),
    void (^signal_fence)(id<MTLFence> fence),
    void (^mark_ts)(const char *label),
    void (^run_m3_bridge)(void (^encode_m3)(id<MTLCommandBuffer>))) {
  MetalfxReplayResult res = {};
  id<MTL4CommandBuffer> cb = io_cb ? *io_cb : nil;
  if (!cb) return res;
  id<MTLTexture> color = borrow<id<MTLTexture>>(c->color), depth = borrow<id<MTLTexture>>(c->depth),
                 motion = borrow<id<MTLTexture>>(c->motion), output = borrow<id<MTLTexture>>(c->output);
  id<MTLTexture> exposure = c->exposure ? borrow<id<MTLTexture>>(c->exposure) : nil;
  id<MTLTexture> reactive = c->reactive ? borrow<id<MTLTexture>>(c->reactive) : nil;
  if (!color || !depth || !motion || !output) return res;
  if (reactive && (reactive.textureType != MTLTextureType2D || reactive.width != color.width ||
                   reactive.height != color.height || !(reactive.usage & MTLTextureUsageShaderRead)))
    reactive = nil;
  const bool has_off = c->h.size >= sizeof(d3dmtl_cmd_metalfx_upscale);
  const NSUInteger color_off_x = has_off ? std::min<NSUInteger>(c->color_off_x, color.width > 1 ? color.width - 1 : 0) : 0;
  const NSUInteger color_off_y = has_off ? std::min<NSUInteger>(c->color_off_y, color.height > 1 ? color.height - 1 : 0) : 0;
  const NSUInteger depth_off_x = has_off ? std::min<NSUInteger>(c->depth_off_x, depth.width > 1 ? depth.width - 1 : 0) : 0;
  const NSUInteger depth_off_y = has_off ? std::min<NSUInteger>(c->depth_off_y, depth.height > 1 ? depth.height - 1 : 0) : 0;
  const NSUInteger mv_off_x = has_off ? std::min<NSUInteger>(c->mv_off_x, motion.width > 1 ? motion.width - 1 : 0) : 0;
  const NSUInteger mv_off_y = has_off ? std::min<NSUInteger>(c->mv_off_y, motion.height > 1 ? motion.height - 1 : 0) : 0;
  const NSUInteger reactive_off_x = (has_off && reactive) ? std::min<NSUInteger>(c->reactive_off_x, reactive.width > 1 ? reactive.width - 1 : 0) : 0;
  const NSUInteger reactive_off_y = (has_off && reactive) ? std::min<NSUInteger>(c->reactive_off_y, reactive.height > 1 ? reactive.height - 1 : 0) : 0;
  const NSUInteger out_off_x = has_off ? std::min<NSUInteger>(c->out_off_x, output.width > 1 ? output.width - 1 : 0) : 0;
  const NSUInteger out_off_y = has_off ? std::min<NSUInteger>(c->out_off_y, output.height > 1 ? output.height - 1 : 0) : 0;
  const bool exposure_ok = exposure && exposure.pixelFormat == MTLPixelFormatR16Float;
  if (!exposure_ok) exposure = nil;
  // MetalFX auto exposure (D3D12MTL_MFX_AE=1, live) blacks out whole frames now and then: E33's paused parry
  // tutorial, ~1 frame in 3. Off by default: exposure 1 without a texture.
  const bool auto_exposure = live_value("D3D12MTL_MFX_AE", 0.0) > 0.0 &&
                             ((c->flags & D3DMTL_MFX_AUTO_EXPOSURE) || !exposure_ok);
  // Scalers are kept per configuration (formats, sizes).
  struct Key {
    MTLPixelFormat cf, df, mf, rf, of;
    NSUInteger iw, ih, ow, oh;
    bool ae, dmv, jmv;
    bool operator==(const Key &o) const { return !memcmp(this, &o, sizeof(*this)); }
  } key;
  memset(&key, 0, sizeof(key));
  // Clamp scaler dimensions to the active viewport and texture bounds:
  // - Lies of P may pass c->out_h=1120 for a 1728x1117 output texture (output.height wins).
  // - Stellar Blade passes c->out_h=1117 and a 1728x1117 dilated motion texture with a 1728x1120
  //   pooled output texture; sizing the scaler to 1120 violates MetalFX's outputResolutionMotionVectors
  //   contract (motion.height < outputHeight) and stretches Y.
  const bool disp_mv = (c->flags & D3DMTL_MFX_DISPLAY_RES_MV) != 0;
  const NSUInteger out_avail_w = output.width - out_off_x;
  const NSUInteger out_avail_h = output.height - out_off_y;
  NSUInteger out_w = (c->out_w && c->out_w < out_avail_w) ? c->out_w : out_avail_w;
  NSUInteger out_h = (c->out_h && c->out_h < out_avail_h) ? c->out_h : out_avail_h;
  if (disp_mv) {
    out_w = std::min<NSUInteger>(out_w, motion.width - mv_off_x);
    out_h = std::min<NSUInteger>(out_h, motion.height - mv_off_y);
  }
  const NSUInteger max_in_w = std::min<NSUInteger>({color.width - color_off_x, depth.width - depth_off_x, out_w,
                                                    disp_mv ? (color.width - color_off_x) : (motion.width - mv_off_x)});
  const NSUInteger max_in_h = std::min<NSUInteger>({color.height - color_off_y, depth.height - depth_off_y, out_h,
                                                    disp_mv ? (color.height - color_off_y) : (motion.height - mv_off_y)});
  if (!max_in_w || !max_in_h || !out_w || !out_h) return {};
  key = {color.pixelFormat, depth.pixelFormat, motion.pixelFormat,
         reactive ? reactive.pixelFormat : MTLPixelFormatInvalid, output.pixelFormat,
         max_in_w, max_in_h, out_w, out_h, auto_exposure,
         disp_mv, (c->flags & D3DMTL_MFX_JITTERED_MV) != 0};
  const int sr_next = (int)live_value("D3D12MTL_MFX_NEXT", 3.0);
  const NSUInteger in_w = std::min<NSUInteger>(c->render_w ? c->render_w : max_in_w, max_in_w);
  const NSUInteger in_h = std::min<NSUInteger>(c->render_h ? c->render_h : max_in_h, max_in_h);
  const float scale_ratio = (float)out_w / (float)std::max<NSUInteger>(1, in_w);

  // DXM-SR paths. D3D12MTL_MFX_SR (live, default 1; 0 off). D3D12MTL_MFX_NN (live, default 1; 0 = v4).
  // D3D12MTL_MFX_NEXT (live, default 3):
  //   3 = MetalFX + V4.2 TNR + Auto Bayer De-dither (default; every-frame ctx, optional D3D12MTL_SR_V2_DR=1)
  //   2 = MetalFX + V4.2 TNR Exact every-frame
  //   1 = MetalFX + MS2L-C8 single-pass
  //   0 = MetalFX + legacy v5 (or v4 when D3D12MTL_MFX_NN=0)
  // At 1:1 native DLAA (in == out), MetalFX Temporal AA already renders at native resolution; skip the
  // redundant neural super-resolution pass unless D3D12MTL_MFX_DLAA_SR=1.
  const bool is_native_dlaa = (in_w == out_w && in_h == out_h);
  const bool sr_on = live_value("D3D12MTL_MFX_SR", 1.0) > 0.0 &&
                     (!is_native_dlaa || live_value("D3D12MTL_MFX_DLAA_SR", 0.0) > 0.0);
  float sr_crisp = (float)live_value("D3D12MTL_MFX_CRISP", 0.5);
  float sr_nn = (float)live_value("D3D12MTL_MFX_NN", 1.0);
  if (scale_ratio < 1.45f) { // smooth ramp from 0.35 on 1.0x DLAA up to 1.0 at >= 1.45x Quality
    const float gain = 0.35f + 0.65f * std::clamp((scale_ratio - 1.0f) / 0.45f, 0.0f, 1.0f);
    sr_crisp *= gain;
    sr_nn *= gain;
  }
  DxmCnnState::Scratch *cnn_sc = nullptr;
  id<MTL4ArgumentTable> cnn_args = nil;
  DxmCnnState *cnn = sr_on
                         ? dxm_cnn_for(d, q, output.pixelFormat, out_w, out_h, &cnn_sc, &cnn_args)
                         : nullptr;

  // Never destroyed: game threads may still present while the process exits.
  static std::mutex &lock = *new std::mutex;
  static auto &scalers = *new std::vector<std::pair<Key, id<MTL4FXTemporalScaler>>>;
  static auto &m3_scalers = *new std::vector<std::pair<Key, id<MTLFXTemporalScaler>>>;
  // Ring of 4 fences so 3+ in-flight frames never clobber an active MetalFX/SR fence on the GPU.
  static id<MTLFence> fences[4];
  static uint32_t fence_slot = 0;
  static id<MTLFence> pre_fences[4];
  static uint32_t pre_fence_slot = 0;

  const bool want_m3_bridge = run_m3_bridge != nil && use_m3_mfx_bridge(d);
  bool used_m3_bridge = false;
  id<MTLFence> cur_fence = nil;
  bool cur_fence_signaled = false;
  id<MTLTexture> mfx_color = color;
  NSUInteger mfx_color_ox = color_off_x;
  NSUInteger mfx_color_oy = color_off_y;

  const bool want_pre_dedith =
      sr_on && !is_native_dlaa && scale_ratio > 1.15f &&
      live_value("D3D12MTL_SR_DEDITH", 1.0) > 0.0 &&
      cnn && cnn_sc && cnn_args && cnn->pso_v2_dedith &&
      dxm_v2_ensure_lr_clean(d, cnn_sc, key.cf, color.width, color.height);
  if (want_pre_dedith) {
    id<MTLFence> pre_fence = nil;
    {
      std::lock_guard<std::mutex> g(lock);
      for (int fi = 0; fi < 4; fi++) {
        if (!pre_fences[fi]) pre_fences[fi] = [d->mtl newFence];
        if (!fences[fi]) fences[fi] = [d->mtl newFence];
      }
      pre_fence = pre_fences[pre_fence_slot++ & 3u];
      if (!want_m3_bridge) cur_fence = fences[fence_slot++ & 3u];
    }
    signal_fence(pre_fence);
    id<MTL4ComputeCommandEncoder> pre = [cb computeCommandEncoder];
    [pre barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
    [pre waitForFence:pre_fence beforeEncoderStages:MTLStageDispatch];
    DxmSrV2DedithParams *dp = nullptr;
    uint64_t dp_va = alloc_upload(sizeof(DxmSrV2DedithParams), 16, (void **)&dp);
    dp->in_w = (uint32_t)in_w;
    dp->in_h = (uint32_t)in_h;
    dp->off_x = (uint32_t)color_off_x;
    dp->off_y = (uint32_t)color_off_y;
    [pre setComputePipelineState:cnn->pso_v2_dedith];
    [cnn_args setTexture:color.gpuResourceID atIndex:0];
    [cnn_args setTexture:cnn_sc->v2_lr_clean.gpuResourceID atIndex:1];
    [cnn_args setAddress:dp_va atIndex:1];
    [pre setArgumentTable:cnn_args];
    [pre dispatchThreadgroups:MTLSizeMake((in_w + 15) / 16, (in_h + 15) / 16, 1)
          threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
    if (!want_m3_bridge) {
      [pre updateFence:cur_fence afterEncoderStages:MTLStageDispatch];
      cur_fence_signaled = true;
    } else {
      [pre barrierAfterStages:MTLStageDispatch beforeQueueStages:MTLStageAll visibilityOptions:MTL4VisibilityOptionDevice];
    }
    [pre endEncoding];
    res.extra_encoders++;
    mfx_color = cnn_sc->v2_lr_clean;
    mfx_color_ox = 0;
    mfx_color_oy = 0;
  }

  auto configure_scaler_common = [&](id<MTLFXTemporalScalerBase> s, id<MTLTexture> target_out,
                                     NSUInteger target_out_x, NSUInteger target_out_y) {
    s.colorTexture = mfx_color;
    s.depthTexture = depth;
    s.motionTexture = motion;
    s.outputTexture = target_out;
    s.exposureTexture = auto_exposure ? nil : exposure;
    if (key.rf != MTLPixelFormatInvalid) s.reactiveMaskTexture = reactive;
    s.inputContentWidth = in_w;
    s.inputContentHeight = in_h;
    s.jitterOffsetX = c->jitter_x;
    s.jitterOffsetY = c->jitter_y;
    s.motionVectorScaleX = c->mv_scale_x;
    s.motionVectorScaleY = c->mv_scale_y;
    s.preExposure = c->pre_exposure > 0 ? c->pre_exposure : 1.0f;
    s.reset = (c->flags & D3DMTL_MFX_RESET) != 0;
    s.depthReversed = (c->flags & D3DMTL_MFX_DEPTH_REVERSED) != 0;
    if (@available(macOS 27.0, *)) {
      s.colorContentOffsetX = mfx_color_ox;
      s.colorContentOffsetY = mfx_color_oy;
      s.depthContentOffsetX = depth_off_x;
      s.depthContentOffsetY = depth_off_y;
      s.motionContentOffsetX = mv_off_x;
      s.motionContentOffsetY = mv_off_y;
      if (key.rf != MTLPixelFormatInvalid) {
        s.reactiveMaskContentOffsetX = reactive_off_x;
        s.reactiveMaskContentOffsetY = reactive_off_y;
      }
      s.outputOffsetX = target_out_x;
      s.outputOffsetY = target_out_y;
    }
  };

  auto make_scaler_desc = [&]() -> MTLFXTemporalScalerDescriptor * {
    MTLFXTemporalScalerDescriptor *td = [MTLFXTemporalScalerDescriptor new];
    td.colorTextureFormat = key.cf;
    td.depthTextureFormat = key.df;
    td.motionTextureFormat = key.mf;
    td.outputTextureFormat = key.of;
    td.inputWidth = key.iw;
    td.inputHeight = key.ih;
    td.outputWidth = key.ow;
    td.outputHeight = key.oh;
    td.autoExposureEnabled = key.ae;
    td.inputContentPropertiesEnabled = YES;
    td.inputContentMinScale = [MTLFXTemporalScalerDescriptor supportedInputContentMinScaleForDevice:d->mtl];
    td.inputContentMaxScale = [MTLFXTemporalScalerDescriptor supportedInputContentMaxScaleForDevice:d->mtl];
    if (key.rf != MTLPixelFormatInvalid) {
      td.reactiveMaskTextureEnabled = YES;
      td.reactiveMaskTextureFormat = key.rf;
    }
    if (@available(macOS 27.0, *)) {
      td.outputResolutionMotionVectorsEnabled = key.dmv;   // DLSS from Unreal: dilated, output-size vectors
      td.jitteredMotionVectorsEnabled = key.jmv;
    }
    return td;
  };

  id<MTLTexture> cur_mfx = (cnn && cnn_sc) ? cnn_sc->mfx_out[cnn_sc->mfx_slot % 3u] : nil;
  id<MTLTexture> mfx_dst = cur_mfx ? cur_mfx : output;
  const NSUInteger mfx_dst_ox = cur_mfx ? 0 : out_off_x;
  const NSUInteger mfx_dst_oy = cur_mfx ? 0 : out_off_y;

  const uint64_t fsr_owner = [&]() -> uint64_t {
    uint64_t h = 14695981039346656037ull;
    auto mix = [&](uint64_t v) {
      h ^= v;
      h *= 1099511628211ull;
    };
    mix((uint64_t)key.cf);
    mix((uint64_t)key.df);
    mix((uint64_t)key.mf);
    mix((uint64_t)key.of);
    mix((uint64_t)key.ow);
    mix((uint64_t)key.oh);
    mix(((uint64_t)key.dmv << 1) | (uint64_t)key.jmv);
    return h;
  }();

  bool used_dxmfsr = false;
  if (!want_m3_bridge && live_value("D3D12MTL_DXMFSR", 1.0) > 0.0) {
    DxmFsrFrame ff;
    ff.owner = fsr_owner;
    ff.color = mfx_color;
    ff.depth = depth;
    ff.motion = motion;
    ff.dst = mfx_dst;
    ff.exposure = auto_exposure ? nil : exposure;
    ff.in_w = in_w;
    ff.in_h = in_h;
    ff.out_w = out_w;
    ff.out_h = out_h;
    ff.max_in_w = max_in_w;
    ff.max_in_h = max_in_h;
    ff.col_ox = mfx_color_ox;
    ff.col_oy = mfx_color_oy;
    ff.dep_ox = depth_off_x;
    ff.dep_oy = depth_off_y;
    ff.mv_ox = mv_off_x;
    ff.mv_oy = mv_off_y;
    ff.mv_w = disp_mv ? out_w : in_w;
    ff.mv_h = disp_mv ? out_h : in_h;
    ff.out_ox = mfx_dst_ox;
    ff.out_oy = mfx_dst_oy;
    ff.jitter_x = c->jitter_x;
    ff.jitter_y = c->jitter_y;
    ff.mv_scale_x = c->mv_scale_x;
    ff.mv_scale_y = c->mv_scale_y;
    ff.pre_exposure = c->pre_exposure;
    ff.reset = (c->flags & D3DMTL_MFX_RESET) != 0;
    ff.depth_reversed = (c->flags & D3DMTL_MFX_DEPTH_REVERSED) != 0;
    ff.jittered_mv = key.jmv;
    ff.output_res_mv = key.dmv;
    ff.auto_exposure = key.ae;
    ff.sr_follows = (cnn && cnn_sc && cur_mfx != nil);
    id<MTLFence> (^prepare_fsr_cb)(void) = ^id<MTLFence>(void) {
      if (cur_fence_signaled) return nil;
      id<MTLFence> pre_fence = nil;
      {
        std::lock_guard<std::mutex> g(lock);
        for (int fi = 0; fi < 4; fi++)
          if (!pre_fences[fi]) pre_fences[fi] = [d->mtl newFence];
        pre_fence = pre_fences[pre_fence_slot++ & 3u];
      }
      signal_fence(pre_fence);
      return pre_fence;
    };
    used_dxmfsr = dxmfsr_encode(d, cb, cnn_args, alloc_upload, prepare_fsr_cb, ff);
    if (used_dxmfsr) res.extra_encoders++;
  }
  if (!used_dxmfsr) dxmfsr_invalidate_owner(d, fsr_owner);

  if (want_m3_bridge) {
    id<MTLFXTemporalScaler> m3_sc = nil;
    {
      std::lock_guard<std::mutex> g(lock);
      for (auto &e : m3_scalers)
        if (e.first == key) m3_sc = e.second;
      if (!m3_sc) {
        MTLFXTemporalScalerDescriptor *td = make_scaler_desc();
        m3_sc = [td newTemporalScalerWithDevice:d->mtl];
        if (!m3_sc && key.rf != MTLPixelFormatInvalid) {
          td.reactiveMaskTextureEnabled = NO;
          reactive = nil;
          key.rf = MTLPixelFormatInvalid;
          m3_sc = [td newTemporalScalerWithDevice:d->mtl];
        }
        BLOG("MetalFX (Apple9 M3 bridge): temporal scaler %lux%lu -> %lux%lu: %s",
             (unsigned long)key.iw, (unsigned long)key.ih, (unsigned long)key.ow, (unsigned long)key.oh,
             m3_sc ? "ok" : "FAILED");
        if (m3_sc) {
          if (m3_scalers.size() >= 2) m3_scalers.erase(m3_scalers.begin());
          m3_scalers.push_back({key, m3_sc});
        }
      }
    }
    if (m3_sc) {
      configure_scaler_common(m3_sc, mfx_dst, mfx_dst_ox, mfx_dst_oy);
      m3_sc.fence = nil;
      run_m3_bridge(^(id<MTLCommandBuffer> cb3) {
        [m3_sc encodeToCommandBuffer:cb3];
      });
      cb = *io_cb;
      used_m3_bridge = true;
    }
  }

  if (!used_m3_bridge && !used_dxmfsr) {
    id<MTL4FXTemporalScaler> sc = nil;
    {
      std::lock_guard<std::mutex> g(lock);
      for (auto &e : scalers)
        if (e.first == key) sc = e.second;
      if (!sc) {
        MTLFXTemporalScalerDescriptor *td = make_scaler_desc();
        sc = [td newTemporalScalerWithDevice:d->mtl compiler:d->compiler];
        if (!sc && key.rf != MTLPixelFormatInvalid) {
          td.reactiveMaskTextureEnabled = NO;
          reactive = nil;
          key.rf = MTLPixelFormatInvalid;
          sc = [td newTemporalScalerWithDevice:d->mtl compiler:d->compiler];
        }
        BERR("MetalFX: temporal scaler %lux%lu -> %lux%lu, formats colour %lu depth %lu motion %lu reactive %lu output %lu, auto exposure %d, "
             "motion texture %lux%lu, output-size motion %d, jittered motion %d: %s",
             (unsigned long)key.iw, (unsigned long)key.ih, (unsigned long)key.ow, (unsigned long)key.oh, (unsigned long)key.cf,
             (unsigned long)key.df, (unsigned long)key.mf, (unsigned long)key.rf, (unsigned long)key.of, key.ae, (unsigned long)motion.width,
             (unsigned long)motion.height, key.dmv, key.jmv, sc ? "ok" : "FAILED");
        if (!sc) return res;
        auto missing = [](id<MTLTexture> t, MTLTextureUsage want) { return (t.usage & want) != want; };
        if (missing(color, sc.colorTextureUsage) || missing(depth, sc.depthTextureUsage) || missing(motion, sc.motionTextureUsage) ||
            missing(output, sc.outputTextureUsage))
          BERR("MetalFX: texture usage missing (colour %#lx/%#lx depth %#lx/%#lx motion %#lx/%#lx output %#lx/%#lx)",
               (unsigned long)color.usage, (unsigned long)sc.colorTextureUsage, (unsigned long)depth.usage,
               (unsigned long)sc.depthTextureUsage, (unsigned long)motion.usage, (unsigned long)sc.motionTextureUsage,
               (unsigned long)output.usage, (unsigned long)sc.outputTextureUsage);
        // Window size changes (alt-tab, fullscreen, DLSS preset switch) make new scalers; keep only 2.
        if (scalers.size() >= 2) scalers.erase(scalers.begin());
        scalers.push_back({key, sc});
      }
      if (!cur_fence_signaled) {
        for (int fi = 0; fi < 4; fi++)
          if (!fences[fi]) fences[fi] = [d->mtl newFence];
        cur_fence = fences[fence_slot++ & 3u];
      }
    }

    configure_scaler_common(sc, mfx_dst, mfx_dst_ox, mfx_dst_oy);
    sc.fence = cur_fence;
    if (!cur_fence_signaled) signal_fence(cur_fence);
    [sc encodeToCommandBuffer:cb];
  }
  if (fg_capture_enabled())
    fg_capture_record_upscale(d, q, cb, c, depth, motion, in_w, in_h, out_w, out_h);
  if (mark_ts) mark_ts(used_dxmfsr ? "DXM-FSR upscale" : (used_m3_bridge ? "MetalFX upscale (M3 bridge)" : "MetalFX upscale"));
  res.encoded = true;
  if (!used_dxmfsr) res.extra_encoders += 1;
  if (cnn && cnn_sc && cur_mfx) {
    const bool use_v2 = sr_nn > 0.0f && sr_next >= 2 && cnn->pso_v2_ctx && cnn->pso_v2_tnr &&
                        cnn->weights_v2_ctx && cnn->weights_v2_tnr && cnn_sc->v2_ctx &&
                        cnn_sc->v2_hist[0] && cnn_sc->v2_hist[1];
    const bool use_ms2l = !use_v2 && sr_nn > 0.0f && sr_next == 1 && cnn->pso_ms2l && cnn->weights_ms2l;
    const bool use_v5 = !use_v2 && !use_ms2l && sr_nn > 0.0f && cnn->pso_v5 && cnn->weights_v5;

    id<MTL4ComputeCommandEncoder> after = [cb computeCommandEncoder];
    [after barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageDispatch | MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
    if (!used_m3_bridge && cur_fence)
      [after waitForFence:cur_fence beforeEncoderStages:MTLStageDispatch];

    if (use_v2) {
      const bool reset = (c->flags & D3DMTL_MFX_RESET) != 0;
      if (reset) {
        cnn_sc->v2_has_hist = false;
        cnn_sc->v2_has_ctx = false;
      }
      const bool v2_dr = live_value("D3D12MTL_SR_V2_DR", 0.0) > 0.0;
      const bool run_ctx = !v2_dr || (sr_next == 2) || !cnn_sc->v2_has_ctx || ((cnn_sc->v2_frame_idx & 1u) == 0u);
      const float cur_pre_exp = (c->pre_exposure > 1e-4f && std::isfinite(c->pre_exposure)) ? c->pre_exposure : 1.0f;
      if (reset || !cnn_sc->v2_has_hist) {
        cnn_sc->v2_last_pre_exposure = cur_pre_exp;
      }
      const float hist_exp_ratio = std::clamp(cur_pre_exp / std::max(cnn_sc->v2_last_pre_exposure, 1e-4f), 0.125f, 8.0f);
      const uint32_t cur_h = cnn_sc->v2_hist_idx & 1u;
      const uint32_t prv_h = cur_h ^ 1u;
      id<MTLTexture> hist_dst = cnn_sc->v2_hist[cur_h];
      id<MTLTexture> hist_prv = cnn_sc->v2_has_hist ? cnn_sc->v2_hist[prv_h] : cur_mfx;

      const NSUInteger mv_w = disp_mv ? out_w : std::max<NSUInteger>(1, in_w);
      const NSUInteger mv_h = disp_mv ? out_h : std::max<NSUInteger>(1, in_h);

      DxmSrV2Params *vp = nullptr;
      uint64_t vp_va = alloc_upload(sizeof(DxmSrV2Params), 16, (void **)&vp);
      const float temp_gain = scale_ratio < 1.45f
                                  ? (0.45f + 0.55f * std::clamp((scale_ratio - 1.0f) / 0.45f, 0.0f, 1.0f))
                                  : 1.0f;
      vp->strength = sr_nn;
      vp->temporal_weight = (float)live_value("D3D12MTL_MFX_TEMPORAL", 0.65) * temp_gain;
      vp->denoise_weight = 1.0f;
      vp->chroma_weight = 0.85f;
      vp->mv_scale_x = c->mv_scale_x / (float)mv_w;
      vp->mv_scale_y = c->mv_scale_y / (float)mv_h;
      vp->scale_norm = std::clamp((scale_ratio - 1.0f) * 0.5f, 0.0f, 1.0f);
      vp->mv_dim = (motion && (mv_w < motion.width || mv_h < motion.height))
                       ? (uint32_t)((mv_w & 0xFFFFu) | ((mv_h & 0xFFFFu) << 16u))
                       : 0u;
      vp->color_enc = 0u;
      const bool has_reactive = reactive != nil && (reactive.usage & MTLTextureUsageShaderRead) != 0;
      vp->flags = (cnn_sc->v2_has_hist ? kDxmSrV2FlagHistoryValid : 0u) |
                  (motion ? kDxmSrV2FlagHasMotion : 0u) |
                  ((v2_dr && sr_next >= 3) ? kDxmSrV2FlagDeepReuse : 0u) |
                  kDxmSrV2FlagSpecGuard |
                  (has_reactive ? kDxmSrV2FlagHasReactive : 0u) |
                  (!run_ctx ? kDxmSrV2FlagCtxReused : 0u);
      vp->hist_exp_ratio = hist_exp_ratio;
      vp->pad1 = 0u;

      if (run_ctx) {
        [after setComputePipelineState:cnn->pso_v2_ctx];
        [cnn_args setTexture:cur_mfx.gpuResourceID atIndex:0];
        [cnn_args setTexture:cnn_sc->v2_ctx.gpuResourceID atIndex:1];
        [cnn_args setAddress:cnn->weights_v2_ctx.gpuAddress atIndex:0];
        [cnn_args setAddress:vp_va atIndex:1];
        [after setArgumentTable:cnn_args];
        [after dispatchThreadgroups:MTLSizeMake((cnn_sc->v2_ctx.width + 15) / 16, (cnn_sc->v2_ctx.height + 15) / 16, 1)
              threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [after barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
        cnn_sc->v2_has_ctx = true;
      }

      const bool direct_write = (out_off_x == 0 && out_off_y == 0) && (output.usage & MTLTextureUsageShaderWrite) != 0;
      id<MTLTexture> dst_tex = direct_write ? output : cnn_sc->cnn_out;

      [after setComputePipelineState:cnn->pso_v2_tnr];
      [cnn_args setTexture:cur_mfx.gpuResourceID atIndex:0];
      [cnn_args setTexture:hist_prv.gpuResourceID atIndex:1];
      [cnn_args setTexture:(motion ? motion : cur_mfx).gpuResourceID atIndex:2];
      [cnn_args setTexture:cnn_sc->v2_ctx.gpuResourceID atIndex:3];
      [cnn_args setTexture:dst_tex.gpuResourceID atIndex:4];
      [cnn_args setTexture:hist_dst.gpuResourceID atIndex:5];
      [cnn_args setTexture:(has_reactive ? reactive : cur_mfx).gpuResourceID atIndex:6];
      [cnn_args setAddress:cnn->weights_v2_tnr.gpuAddress atIndex:0];
      [cnn_args setAddress:vp_va atIndex:1];
      [after setArgumentTable:cnn_args];
      [after dispatchThreadgroups:MTLSizeMake((out_w + 15) / 16, (out_h + 15) / 16, 1)
            threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
      if (!direct_write) {
        [after barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
        [after copyFromTexture:cnn_sc->cnn_out sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                    sourceSize:MTLSizeMake(out_w, out_h, 1)
                     toTexture:output destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(out_off_x, out_off_y, 0)];
      }
      [after barrierAfterStages:MTLStageDispatch | MTLStageBlit beforeQueueStages:MTLStageAll visibilityOptions:MTL4VisibilityOptionDevice];
      [after endEncoding];

      cnn_sc->v2_hist_idx ^= 1u;
      cnn_sc->v2_has_hist = true;
      cnn_sc->v2_last_pre_exposure = cur_pre_exp;
      cnn_sc->v2_frame_idx++;
      cnn_sc->mfx_slot++;
      if (mark_ts) mark_ts(run_ctx ? "DXM-SR-v2-TNR" : "DXM-SR-v2-DeepReuse");
    } else {
      // Invalidate V2 temporal history if user switches live between modes.
      cnn_sc->v2_has_hist = false;
      cnn_sc->v2_has_ctx = false;

      DxmCnnParams *pp = nullptr;
      uint64_t p_va = alloc_upload(sizeof(DxmCnnParams), 16, (void **)&pp);
      pp->strength = sr_nn;
      pp->crisp = sr_crisp;
      pp->pad[0] = 0u; // linear pre-tonemap HDR scene colour
      pp->pad[1] = scale_ratio >= 1.95f ? 1u : 0u; // extra shadow-stipple suppression at Performance / UltraPerf

      const bool direct_write = (out_off_x == 0 && out_off_y == 0) && (output.usage & MTLTextureUsageShaderWrite) != 0;
      id<MTLTexture> dst_tex = direct_write ? output : cnn_sc->cnn_out;

      id<MTLComputePipelineState> pso = use_ms2l ? cnn->pso_ms2l : (use_v5 ? cnn->pso_v5 : cnn->pso_v4);
      [after setComputePipelineState:pso];
      [cnn_args setTexture:cur_mfx.gpuResourceID atIndex:0];
      [cnn_args setTexture:dst_tex.gpuResourceID atIndex:1];
      if (use_ms2l) [cnn_args setAddress:cnn->weights_ms2l.gpuAddress atIndex:0];
      else if (use_v5) [cnn_args setAddress:cnn->weights_v5.gpuAddress atIndex:0];
      [cnn_args setAddress:p_va atIndex:1];
      [after setArgumentTable:cnn_args];
      [after dispatchThreadgroups:MTLSizeMake((out_w + 15) / 16, (out_h + 15) / 16, 1)
            threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
      if (!direct_write) {
        [after barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
        [after copyFromTexture:cnn_sc->cnn_out sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                    sourceSize:MTLSizeMake(out_w, out_h, 1)
                     toTexture:output destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(out_off_x, out_off_y, 0)];
      }
      [after barrierAfterStages:MTLStageDispatch | MTLStageBlit beforeQueueStages:MTLStageAll visibilityOptions:MTL4VisibilityOptionDevice];
      [after endEncoding];
      cnn_sc->mfx_slot++;
      if (mark_ts) mark_ts(use_ms2l ? "DXM-SR-MS2L-C8" : (use_v5 ? "DXM-SR-v5" : "DXM-SR-v4"));
    }
    res.extra_encoders++;
  }
  hud_note_upscale((uint32_t)in_w, (uint32_t)in_h, (uint32_t)out_w, (uint32_t)out_h,
                   cnn != nullptr && cnn_sc != nullptr);
  return res;
}

// DLSS ray reconstruction: MetalFX's temporal denoised scaler.
bool metalfx_encode_denoise(
    Device *d, Queue *q, id<MTL4CommandBuffer> cb, const d3dmtl_cmd_metalfx_denoise *c,
    void (^signal_fence)(id<MTLFence> fence)) {
  (void)q;
  if (@available(macOS 26.0, *)) {
    if (![MTLFXTemporalDenoisedScalerDescriptor supportsMetal4FX:d->mtl]) return false;
    auto tex = [](d3dmtl_handle h) -> id<MTLTexture> { return h ? borrow<id<MTLTexture>>(h) : nil; };
    id<MTLTexture> color = tex(c->color), depth = tex(c->depth), motion = tex(c->motion), diffuse = tex(c->diffuse_albedo),
                   specular = tex(c->specular_albedo), normal = tex(c->normal), rough = tex(c->roughness),
                   output = tex(c->output), exposure = tex(c->exposure), reactive = tex(c->reactive),
                   spec_hit = tex(c->specular_hit_distance), strength_mask = tex(c->denoise_strength_mask),
                   trans_overlay = tex(c->transparency_overlay);
    if (!color || !depth || !motion || !diffuse || !specular || !normal || !rough || !output) return false;
    // MUL-08: validate depth/motion bounds match color dimensions before creating MetalFX denoiser.
    if (depth.width < color.width || depth.height < color.height ||
        motion.width < color.width || motion.height < color.height ||
        diffuse.width < color.width || diffuse.height < color.height ||
        specular.width < color.width || specular.height < color.height ||
        normal.width < color.width || normal.height < color.height ||
        rough.width < color.width || rough.height < color.height) {
      static std::atomic<int> logged_mismatch{0};
      if (logged_mismatch++ < 5)
        BERR("MetalFX denoiser: input texture size mismatch (color=%lux%lu depth=%lux%lu motion=%lux%lu)",
             (unsigned long)color.width, (unsigned long)color.height,
             (unsigned long)depth.width, (unsigned long)depth.height,
             (unsigned long)motion.width, (unsigned long)motion.height);
      return false;
    }
    if (exposure && exposure.pixelFormat != MTLPixelFormatR16Float) exposure = nil;
    auto valid_opt = [&](id<MTLTexture> t) -> id<MTLTexture> {
      return (t && t.textureType == MTLTextureType2D && t.width == color.width && t.height == color.height &&
              (t.usage & MTLTextureUsageShaderRead))
                 ? t
                 : nil;
    };
    reactive = valid_opt(reactive);
    spec_hit = valid_opt(spec_hit);
    strength_mask = valid_opt(strength_mask);
    trans_overlay = valid_opt(trans_overlay);
    const bool ae = (c->flags & D3DMTL_MFX_AUTO_EXPOSURE) || !exposure;
    std::array<uint64_t, 15> key = {color.pixelFormat, depth.pixelFormat, motion.pixelFormat, diffuse.pixelFormat,
                                    specular.pixelFormat, normal.pixelFormat, rough.pixelFormat,
                                    reactive ? reactive.pixelFormat : 0, output.pixelFormat,
                                    color.width << 32 | color.height, output.width << 32 | output.height, ae ? 1u : 0u,
                                    spec_hit ? spec_hit.pixelFormat : 0, strength_mask ? strength_mask.pixelFormat : 0,
                                    trans_overlay ? trans_overlay.pixelFormat : 0};
    id<MTL4FXTemporalDenoisedScaler> sc = nil;
    {
      std::lock_guard<std::mutex> g(d->denoise_lock);
      for (auto &e : d->denoisers)
        if (e.first == key) sc = e.second;
      if (!sc) {
        MTLFXTemporalDenoisedScalerDescriptor *td = [MTLFXTemporalDenoisedScalerDescriptor new];
        td.colorTextureFormat = color.pixelFormat;
        td.depthTextureFormat = depth.pixelFormat;
        td.motionTextureFormat = motion.pixelFormat;
        td.diffuseAlbedoTextureFormat = diffuse.pixelFormat;
        td.specularAlbedoTextureFormat = specular.pixelFormat;
        td.normalTextureFormat = normal.pixelFormat;
        td.roughnessTextureFormat = rough.pixelFormat;
        td.outputTextureFormat = output.pixelFormat;
        td.inputWidth = color.width;
        td.inputHeight = color.height;
        td.outputWidth = output.width;
        td.outputHeight = output.height;
        td.autoExposureEnabled = ae;
        if (reactive) {
          td.reactiveMaskTextureEnabled = YES;
          td.reactiveMaskTextureFormat = reactive.pixelFormat;
        }
        if (spec_hit) {
          td.specularHitDistanceTextureEnabled = YES;
          td.specularHitDistanceTextureFormat = spec_hit.pixelFormat;
        }
        if (strength_mask) {
          td.denoiseStrengthMaskTextureEnabled = YES;
          td.denoiseStrengthMaskTextureFormat = strength_mask.pixelFormat;
        }
        if (trans_overlay) {
          td.transparencyOverlayTextureEnabled = YES;
          td.transparencyOverlayTextureFormat = trans_overlay.pixelFormat;
        }
        sc = [td newTemporalDenoisedScalerWithDevice:d->mtl compiler:d->compiler];
        if (!sc && (reactive || spec_hit || strength_mask || trans_overlay)) {
          td.reactiveMaskTextureEnabled = NO;
          td.specularHitDistanceTextureEnabled = NO;
          td.denoiseStrengthMaskTextureEnabled = NO;
          td.transparencyOverlayTextureEnabled = NO;
          reactive = spec_hit = strength_mask = trans_overlay = nil;
          key[7] = key[12] = key[13] = key[14] = 0;
          sc = [td newTemporalDenoisedScalerWithDevice:d->mtl compiler:d->compiler];
        }
        BERR("MetalFX: temporal denoised scaler %lux%lu -> %lux%lu: %s", (unsigned long)color.width, (unsigned long)color.height,
             (unsigned long)output.width, (unsigned long)output.height, sc ? "ok" : "FAILED");
        if (!sc) return false;
        if (d->denoisers.size() >= 2) d->denoisers.erase(d->denoisers.begin());
        d->denoisers.push_back({key, sc});
      }
    }
    // GAP-D-05 / G8: 4-fence ring for DLSS Ray Reconstruction so back-to-back in-flight frames never alias one MTLFence.
    id<MTLFence> fence = nil;
    {
      std::lock_guard<std::mutex> g(d->denoise_lock);
      uint32_t fi = d->denoise_fence_idx++ & 3u;
      if (!d->denoise_fences[fi]) d->denoise_fences[fi] = [d->mtl newFence];
      fence = d->denoise_fences[fi];
    }
    sc.colorTexture = color;
    sc.depthTexture = depth;
    sc.motionTexture = motion;
    sc.diffuseAlbedoTexture = diffuse;
    sc.specularAlbedoTexture = specular;
    sc.normalTexture = normal;
    sc.roughnessTexture = rough;
    sc.outputTexture = output;
    sc.exposureTexture = ae ? nil : exposure;
    sc.reactiveMaskTexture = reactive;
    sc.specularHitDistanceTexture = spec_hit;
    sc.denoiseStrengthMaskTexture = strength_mask;
    sc.transparencyOverlayTexture = trans_overlay;
    sc.jitterOffsetX = c->jitter_x;
    sc.jitterOffsetY = c->jitter_y;
    sc.motionVectorScaleX = c->mv_scale_x;
    sc.motionVectorScaleY = c->mv_scale_y;
    sc.preExposure = c->pre_exposure > 0 ? c->pre_exposure : 1.0f;
    sc.shouldResetHistory = (c->flags & D3DMTL_MFX_RESET) != 0;
    sc.depthReversed = (c->flags & D3DMTL_MFX_DEPTH_REVERSED) != 0;
    simd_float4x4 w2v, v2c;
    memcpy(&w2v, c->world_to_view, sizeof(w2v));
    memcpy(&v2c, c->view_to_clip, sizeof(v2c));
    sc.worldToViewMatrix = w2v;
    sc.viewToClipMatrix = v2c;
    sc.fence = fence;
    signal_fence(fence);
    [sc encodeToCommandBuffer:cb];
    return true;
  }
  return false;
}

} // namespace d3d12mtl::backend
