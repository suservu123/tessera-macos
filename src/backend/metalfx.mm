#include "backend.hpp"
#include "fsr4_lite.hpp"
#include "metalfx_async.hpp"
#include "mv_convert.hpp"
#import <MetalFX/MetalFX.h>
#include <simd/simd.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace d3d12mtl::backend {

namespace {

struct DxmAaParams {
  float strength;
  float crisp;
  uint32_t pad[2];
};

static NSString *const kDxmFxaaSource = @R"(
#include <metal_stdlib>
using namespace metal;
struct DxmAaParams { float strength; float crisp; uint2 pad; };
static inline float3 sanitize_hdr3(float3 c) {
  return select(float3(0.0f), max(c, float3(0.0f)), isfinite(c));
}
static inline float aa_luma(float3 c, bool hdr) {
  float y = dot(sanitize_hdr3(c), float3(0.299f, 0.587f, 0.114f));
  return hdr ? y / (1.0f + y) : y;
}
static inline float3 aa_rd(texture2d<float, access::sample> src, uint2 gid, int dx, int dy, int W, int H) {
  return sanitize_hdr3(src.read(uint2(clamp((int)gid.x + dx, 0, W - 1), clamp((int)gid.y + dy, 0, H - 1))).rgb);
}
kernel void dxm_fxaa(texture2d<float, access::sample> src [[texture(0)]],
                     texture2d<float, access::write> dst [[texture(1)]],
                     constant DxmAaParams &P [[buffer(1)]],
                     uint2 gid [[thread_position_in_grid]]) {
  const int W = (int)dst.get_width(), H = (int)dst.get_height();
  if ((int)gid.x >= W || (int)gid.y >= H) return;
  constexpr sampler smp(coord::normalized, address::clamp_to_edge, filter::linear);
  const bool hdr = P.pad[0] != 0u;
  const float2 px = 1.0f / float2(W, H);
  const float2 uv = (float2(gid) + 0.5f) * px;
  const float3 cM = aa_rd(src, gid, 0, 0, W, H);
  const float lM = aa_luma(cM, hdr), lN = aa_luma(aa_rd(src, gid, 0, -1, W, H), hdr), lS = aa_luma(aa_rd(src, gid, 0, 1, W, H), hdr);
  const float lW = aa_luma(aa_rd(src, gid, -1, 0, W, H), hdr), lE = aa_luma(aa_rd(src, gid, 1, 0, W, H), hdr);
  const float rmax = max(lM, max(max(lN, lS), max(lW, lE)));
  const float rmin = min(lM, min(min(lN, lS), min(lW, lE)));
  const float range = rmax - rmin;
  if (range < max(0.0312f, rmax * 0.125f)) { dst.write(float4(cM, 1.0f), gid); return; }
  const float lNW = aa_luma(aa_rd(src, gid, -1, -1, W, H), hdr), lNE = aa_luma(aa_rd(src, gid, 1, -1, W, H), hdr);
  const float lSW = aa_luma(aa_rd(src, gid, -1, 1, W, H), hdr), lSE = aa_luma(aa_rd(src, gid, 1, 1, W, H), hdr);
  const float lNS = lN + lS, lWE = lW + lE;
  const float edgeH1 = -2.0f * lM + lNS, edgeV1 = -2.0f * lM + lWE;
  const float lNESE = lNE + lSE, lNWNE = lNW + lNE, lNWSW = lNW + lSW, lSWSE = lSW + lSE;
  const float edgeH2 = -2.0f * lE + lNESE, edgeV2 = -2.0f * lN + lNWNE;
  const float edgeH3 = -2.0f * lW + lNWSW, edgeV3 = -2.0f * lS + lSWSE;
  const float edgeH = fabs(edgeH3) + fabs(edgeH1) * 2.0f + fabs(edgeH2);
  const float edgeV = fabs(edgeV3) + fabs(edgeV1) * 2.0f + fabs(edgeV2);
  const bool horz = edgeH >= edgeV;
  float lengthSign = horz ? px.y : px.x;
  float lA = horz ? lN : lW, lB = horz ? lS : lE;
  const float subpixA = (lNS + lWE) * 2.0f + (lNWSW + lNESE);
  const float subpixB = subpixA * (1.0f / 12.0f) - lM;
  const float gradA = lA - lM, gradB = lB - lM;
  float lAA = lA + lM, lBB = lB + lM;
  const bool pairA = fabs(gradA) >= fabs(gradB);
  const float gradient = max(fabs(gradA), fabs(gradB));
  if (pairA) lengthSign = -lengthSign;
  const float subpixC = saturate(fabs(subpixB) / range);
  float2 posB = uv;
  const float2 offNP = horz ? float2(px.x, 0.0f) : float2(0.0f, px.y);
  if (horz) posB.y += lengthSign * 0.5f; else posB.x += lengthSign * 0.5f;
  float2 posN = posB - offNP, posP = posB + offNP;
  const float subpixF = (-2.0f * subpixC + 3.0f) * subpixC * subpixC;
  float endN = aa_luma(src.sample(smp, posN, level(0)).rgb, hdr);
  float endP = aa_luma(src.sample(smp, posP, level(0)).rgb, hdr);
  if (!pairA) lAA = lBB;
  const float gradScaled = gradient * 0.25f;
  const float lMM = lM - lAA * 0.5f;
  const bool lMMneg = lMM < 0.0f;
  endN -= lAA * 0.5f; endP -= lAA * 0.5f;
  bool doneN = fabs(endN) >= gradScaled, doneP = fabs(endP) >= gradScaled;
  if (!doneN) posN -= offNP;
  if (!doneP) posP += offNP;
  const float steps[10] = {1.0f, 1.0f, 1.0f, 1.0f, 1.5f, 2.0f, 2.0f, 2.0f, 4.0f, 8.0f};
  for (int i = 0; i < 10 && (!doneN || !doneP); i++) {
    if (!doneN) endN = aa_luma(src.sample(smp, posN, level(0)).rgb, hdr);
    if (!doneP) endP = aa_luma(src.sample(smp, posP, level(0)).rgb, hdr);
    if (!doneN) endN -= lAA * 0.5f;
    if (!doneP) endP -= lAA * 0.5f;
    doneN = fabs(endN) >= gradScaled;
    doneP = fabs(endP) >= gradScaled;
    if (!doneN) posN -= offNP * steps[i];
    if (!doneP) posP += offNP * steps[i];
  }
  float dstN = horz ? uv.x - posN.x : uv.y - posN.y;
  float dstP = horz ? posP.x - uv.x : posP.y - uv.y;
  const bool dirN = dstN < dstP;
  const float endSel = dirN ? endN : endP;
  const float spanLen = dstP + dstN;
  const float dstMin = dirN ? dstN : dstP;
  const bool goodSpan = (endSel < 0.0f) != lMMneg;
  const float pixelOffset = dstMin * (-1.0f / spanLen) + 0.5f;
  const float offGood = goodSpan ? pixelOffset : 0.0f;
  const float offSub = max(offGood, subpixF * subpixF * P.strength);
  float2 posM = uv;
  if (horz) posM.y += offSub * lengthSign; else posM.x += offSub * lengthSign;
  dst.write(float4(sanitize_hdr3(src.sample(smp, posM, level(0)).rgb), 1.0f), gid);
}
)";

struct FxaaState {
  id<MTLComputePipelineState> pso = nil;
  id<MTL4ArgumentTable> args = nil;
  id<MTLBuffer> buf = nil;
  uint32_t slot = 0;
  bool tried = false;
};

FxaaState *fxaa_for(Device *d) {
  static std::mutex &lock = *new std::mutex;
  static auto &states = *new std::unordered_map<void *, FxaaState *>;
  std::lock_guard<std::mutex> g(lock);
  auto &st = states[(__bridge void *)d->mtl];
  if (!st) st = new FxaaState();
  if (!st->tried) {
    st->tried = true;
    NSError *err = nil;
    MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
    ld.source = kDxmFxaaSource;
    id<MTLLibrary> lib = [d->compiler newLibraryWithDescriptor:ld error:&err];
    if (lib) {
      MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
      fd.library = lib;
      fd.name = @"dxm_fxaa";
      MTL4ComputePipelineDescriptor *cpd = [MTL4ComputePipelineDescriptor new];
      cpd.computeFunctionDescriptor = fd;
      st->pso = [d->compiler newComputePipelineStateWithDescriptor:cpd compilerTaskOptions:nil error:&err];
    }
    MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
    atd.maxTextureBindCount = 2;
    atd.maxBufferBindCount = 2;
    st->args = [d->mtl newArgumentTableWithDescriptor:atd error:&err];
    st->buf = [d->mtl newBufferWithLength:64 * sizeof(DxmAaParams) options:MTLResourceStorageModeShared];
    if (st->buf) {
      d->add(st->buf);
      d->commit_residency();
    }
  }
  return (st->pso && st->args && st->buf) ? st : nullptr;
}

}

bool dxm_aa_encode(Device *d, Queue *q, id<MTL4CommandBuffer> cb, id<MTLTexture> in, id<MTLTexture> out) {
  (void)q;
  const double amount = live_value("D3D12MTL_AA", 0.0);
  if (amount <= 0.0 || !d || !cb || !in || !out) return false;
  FxaaState *st = fxaa_for(d);
  if (!st) return false;
  static std::mutex &lock = *new std::mutex;
  uint64_t va = 0;
  {
    std::lock_guard<std::mutex> g(lock);
    DxmAaParams *pp = (DxmAaParams *)st->buf.contents + st->slot;
    pp->strength = (float)std::min(amount, 1.0);
    pp->crisp = 0.0f;
    pp->pad[0] = in.pixelFormat == MTLPixelFormatRGBA16Float ? 1u : 0u;
    pp->pad[1] = 0u;
    va = st->buf.gpuAddress + st->slot * sizeof(DxmAaParams);
    st->slot = (st->slot + 1u) % 64u;
  }
  id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
  [ce barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageDispatch | MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
  [ce setComputePipelineState:st->pso];
  [st->args setTexture:in.gpuResourceID atIndex:0];
  [st->args setTexture:out.gpuResourceID atIndex:1];
  [st->args setAddress:va atIndex:1];
  [ce setArgumentTable:st->args];
  [ce dispatchThreadgroups:MTLSizeMake((in.width + 15) / 16, (in.height + 15) / 16, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
  [ce endEncoding];
  return true;
}

static bool use_m3_mfx_bridge(Device *d) {
  if (const char *e = getenv("D3D12MTL_MFX_M3_BRIDGE")) return e[0] != '0';
  return d && d->apple_family == 9;
}

MetalfxReplayResult metalfx_encode_upscale(
    Device *d, Queue *q, id<MTL4CommandBuffer> __strong *io_cb, const d3dmtl_cmd_metalfx_upscale *c,
    uint64_t (^alloc_upload)(uint64_t bytes, uint64_t align, void **cpu_out),
    void (^signal_fence)(id<MTLFence> fence),
    void (^mark_ts)(const char *label),
    void (^run_m3_bridge)(void (^encode_m3)(id<MTLCommandBuffer>))) {
  (void)alloc_upload;
  MetalfxReplayResult res = {};
  id<MTL4CommandBuffer> cb = io_cb ? *io_cb : nil;
  if (!cb) return res;
  id<MTLTexture> color = borrow<id<MTLTexture>>(c->color), depth = borrow<id<MTLTexture>>(c->depth),
                 motion = borrow<id<MTLTexture>>(c->motion), output = borrow<id<MTLTexture>>(c->output);
  id<MTLTexture> exposure = c->exposure ? borrow<id<MTLTexture>>(c->exposure) : nil;
  id<MTLTexture> reactive = c->reactive ? borrow<id<MTLTexture>>(c->reactive) : nil;
  if (!color || !depth || !motion || !output) return res;
  if (mv_format_needs_conversion(motion.pixelFormat)) {
    motion = mv_convert_to_rg16f(d, cb, motion, nil);
    res.extra_encoders++;
  }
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

  const bool auto_exposure = live_value("D3D12MTL_MFX_AE", 0.0) > 0.0 &&
                             ((c->flags & D3DMTL_MFX_AUTO_EXPOSURE) || !exposure_ok);

  struct Key {
    MTLPixelFormat cf, df, mf, rf, of;
    NSUInteger iw, ih, ow, oh;
    bool ae, dmv, jmv;
    bool operator==(const Key &o) const { return !memcmp(this, &o, sizeof(*this)); }
  } key;
  memset(&key, 0, sizeof(key));

  const NSUInteger color_avail_w = color.width - color_off_x;
  const NSUInteger color_avail_h = color.height - color_off_y;
  const NSUInteger depth_avail_w = depth.width - depth_off_x;
  const NSUInteger depth_avail_h = depth.height - depth_off_y;
  const NSUInteger mv_avail_w = motion.width - mv_off_x;
  const NSUInteger mv_avail_h = motion.height - mv_off_y;
  const NSUInteger out_avail_w = output.width - out_off_x;
  const NSUInteger out_avail_h = output.height - out_off_y;
  NSUInteger out_w = (c->out_w && c->out_w < out_avail_w) ? c->out_w : out_avail_w;
  NSUInteger out_h = (c->out_h && c->out_h < out_avail_h) ? c->out_h : out_avail_h;
  const NSUInteger req_in_w = c->render_w ? std::min<NSUInteger>(c->render_w, color_avail_w) : color_avail_w;
  const NSUInteger req_in_h = c->render_h ? std::min<NSUInteger>(c->render_h, color_avail_h) : color_avail_h;
  bool disp_mv = (c->flags & D3DMTL_MFX_DISPLAY_RES_MV) != 0;
  if (!disp_mv && mv_avail_w >= out_w && mv_avail_h >= out_h &&
      (mv_avail_w > req_in_w || mv_avail_h > req_in_h) && (out_w > req_in_w || out_h > req_in_h)) {
    disp_mv = true;
  } else if (disp_mv && (mv_avail_w < out_w || mv_avail_h < out_h) &&
             mv_avail_w >= req_in_w && mv_avail_h >= req_in_h) {
    disp_mv = false;
  }
  if (disp_mv) {
    out_w = std::min<NSUInteger>(out_w, mv_avail_w);
    out_h = std::min<NSUInteger>(out_h, mv_avail_h);
  }
  const NSUInteger max_in_w = std::min<NSUInteger>({color_avail_w, depth_avail_w, out_w,
                                                    disp_mv ? color_avail_w : mv_avail_w});
  const NSUInteger max_in_h = std::min<NSUInteger>({color_avail_h, depth_avail_h, out_h,
                                                    disp_mv ? color_avail_h : mv_avail_h});
  if (!max_in_w || !max_in_h || !out_w || !out_h) return {};
  key = {color.pixelFormat, depth.pixelFormat, motion.pixelFormat,
         reactive ? reactive.pixelFormat : MTLPixelFormatInvalid, output.pixelFormat,
         max_in_w, max_in_h, out_w, out_h, auto_exposure,
         disp_mv, (c->flags & D3DMTL_MFX_JITTERED_MV) != 0};
  const NSUInteger in_w = std::min<NSUInteger>(c->render_w ? c->render_w : max_in_w, max_in_w);
  const NSUInteger in_h = std::min<NSUInteger>(c->render_h ? c->render_h : max_in_h, max_in_h);

  static std::mutex &lock = *new std::mutex;
  static auto &m3_scalers = *new std::vector<std::pair<Key, id<MTLFXTemporalScaler>>>;
  static id<MTLFence> fences[4];
  static uint32_t fence_slot = 0;
  static id<MTLFence> pre_fences[4];
  static uint32_t pre_fence_slot = 0;

  auto configure_scaler_common = [&](id<MTLFXTemporalScalerBase> s) {
    s.colorTexture = color;
    s.depthTexture = depth;
    s.motionTexture = motion;
    s.outputTexture = output;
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
      s.colorContentOffsetX = color_off_x;
      s.colorContentOffsetY = color_off_y;
      s.depthContentOffsetX = depth_off_x;
      s.depthContentOffsetY = depth_off_y;
      s.motionContentOffsetX = mv_off_x;
      s.motionContentOffsetY = mv_off_y;
      if (key.rf != MTLPixelFormatInvalid) {
        s.reactiveMaskContentOffsetX = reactive_off_x;
        s.reactiveMaskContentOffsetY = reactive_off_y;
      }
      s.outputOffsetX = out_off_x;
      s.outputOffsetY = out_off_y;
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
      td.outputResolutionMotionVectorsEnabled = key.dmv;
      td.jitteredMotionVectorsEnabled = key.jmv;
    }
    return td;
  };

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

  bool used_fsr4_lite = false;
  if (fsr4_lite_requested()) {
    Fsr4LiteFrame f4;
    f4.owner = fsr_owner;
    f4.color = color;
    f4.depth = depth;
    f4.motion = motion;
    f4.output = output;
    f4.exposure = auto_exposure ? nil : exposure;
    f4.in_w = (uint32_t)in_w;
    f4.in_h = (uint32_t)in_h;
    f4.out_w = (uint32_t)out_w;
    f4.out_h = (uint32_t)out_h;
    f4.max_in_w = (uint32_t)max_in_w;
    f4.max_in_h = (uint32_t)max_in_h;
    f4.col_ox = (uint32_t)color_off_x;
    f4.col_oy = (uint32_t)color_off_y;
    f4.dep_ox = (uint32_t)depth_off_x;
    f4.dep_oy = (uint32_t)depth_off_y;
    f4.mv_ox = (uint32_t)mv_off_x;
    f4.mv_oy = (uint32_t)mv_off_y;
    f4.out_ox = (uint32_t)out_off_x;
    f4.out_oy = (uint32_t)out_off_y;
    f4.jitter_x = c->jitter_x;
    f4.jitter_y = c->jitter_y;
    f4.mv_scale_x = c->mv_scale_x;
    f4.mv_scale_y = c->mv_scale_y;
    f4.pre_exposure = c->pre_exposure;
    f4.reset = (c->flags & D3DMTL_MFX_RESET) != 0;
    f4.depth_reversed = (c->flags & D3DMTL_MFX_DEPTH_REVERSED) != 0;
    f4.jittered_mv = key.jmv;
    f4.output_res_mv = key.dmv;
    f4.auto_exposure = key.ae;
    id<MTLFence> pre_f = nil;
    {
      std::lock_guard<std::mutex> g(lock);
      for (int fi = 0; fi < 4; fi++)
        if (!pre_fences[fi]) pre_fences[fi] = [d->mtl newFence];
      pre_f = pre_fences[pre_fence_slot++ & 3u];
    }
    if (pre_f) signal_fence(pre_f);
    used_fsr4_lite = fsr4_lite_encode(d, cb, pre_f, f4);
    if (used_fsr4_lite) res.extra_encoders++;
  }
  if (!used_fsr4_lite) fsr4_lite_invalidate_owner(d, fsr_owner);

  bool used_m3_bridge = false;
  const bool want_m3_bridge = !used_fsr4_lite && run_m3_bridge != nil && use_m3_mfx_bridge(d);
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
      configure_scaler_common(m3_sc);
      m3_sc.fence = nil;
      run_m3_bridge(^(id<MTLCommandBuffer> cb3) {
        [m3_sc encodeToCommandBuffer:cb3];
      });
      cb = *io_cb;
      used_m3_bridge = true;
    }
  }

  if (!used_fsr4_lite && !used_m3_bridge) {
    MfxAsyncKey akey{(uint64_t)key.cf, (uint64_t)key.df, (uint64_t)key.mf, (uint64_t)key.rf, (uint64_t)key.of,
                     (uint64_t)key.iw, (uint64_t)key.ih, (uint64_t)key.ow, (uint64_t)key.oh,
                     key.ae, key.dmv, key.jmv};
    MfxAcquireResult acq = metalfx_acquire_async_or_spatial(d, akey, ^MTLFXTemporalScalerDescriptor *(bool allow_reactive) {
      MTLFXTemporalScalerDescriptor *td = make_scaler_desc();
      if (!allow_reactive) td.reactiveMaskTextureEnabled = NO;
      return td;
    });
    id<MTLFence> cur_fence = nil;
    {
      std::lock_guard<std::mutex> g(lock);
      for (int fi = 0; fi < 4; fi++)
        if (!fences[fi]) fences[fi] = [d->mtl newFence];
      cur_fence = fences[fence_slot++ & 3u];
    }
    if (acq.temporal) {
      if (acq.reactive_dropped) {
        reactive = nil;
        key.rf = MTLPixelFormatInvalid;
      }
      configure_scaler_common(acq.temporal);
      if (acq.first_temporal_frame) acq.temporal.reset = YES;
      acq.temporal.fence = cur_fence;
      signal_fence(cur_fence);
      [acq.temporal encodeToCommandBuffer:cb];
    } else if (acq.spatial_fallback) {
      acq.spatial_fallback.colorTexture = color;
      acq.spatial_fallback.outputTexture = output;
      acq.spatial_fallback.inputContentWidth = in_w;
      acq.spatial_fallback.inputContentHeight = in_h;
      acq.spatial_fallback.fence = cur_fence;
      signal_fence(cur_fence);
      [acq.spatial_fallback encodeToCommandBuffer:cb];
    } else {
      return res;
    }
  }
  if (fg_capture_enabled())
    fg_capture_record_upscale(d, q, cb, c, depth, motion, in_w, in_h, out_w, out_h);
  if (mark_ts) mark_ts(used_fsr4_lite ? "FSR 4.1.2 Lite upscale" : (used_m3_bridge ? "MetalFX upscale (M3 bridge)" : "MetalFX upscale"));
  res.encoded = true;
  if (!used_fsr4_lite) res.extra_encoders += 1;
  hud_note_upscale((uint32_t)in_w, (uint32_t)in_h, (uint32_t)out_w, (uint32_t)out_h,
                   false, used_fsr4_lite ? fsr4_lite_hud_tier() : 0u);
  return res;
}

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

}
