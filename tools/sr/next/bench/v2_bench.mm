// SPDX-License-Identifier: LGPL-2.1-or-later
// DXM-SR Next v2 (TNR) — Two-Pass & Multi-Frame Temporal A/B Benchmark.
//
// Profiles on MTLStorageModePrivate textures:
//   - Shipped DXM-SR v5 baseline (read-only from ../src/backend/metalfx_cnn.inc)
//   - V2 Pass 1 (Quarter-Res Context Mini-UNet, 28x28 eff RF)
//   - V2 Pass 2 (Full-Res Temporal MS2L-C8 + YCoCg)
//   - V2 Combined Exact (Pass 1 + Pass 2 in 1 CB)
//   - V2 Combined DeepReuse 1:2 (Pass 1 every 2nd frame + Pass 2 every frame)
// Evaluates single-frame AND 4-frame temporal accumulation (PSNR, SSIM, Halo, Grain, Sharpness, Temporal Flicker).

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "../include/dxm_sr_exp.h"
#include "../../../../src/backend/metalfx_v5_weights.inc"

namespace {

struct LegacyCnnParams {
  float strength;
  float crisp;
  uint32_t pad[2];
};

struct QualityMetrics {
  double psnr_db = 0.0;
  double ssim = 0.0;
  double halo_avg = 0.0;
  double halo_pct_gt8 = 0.0;
  double grain = 0.0;
  double sharpness = 0.0;
  double flicker = 0.0; // mean |luma_t - luma_{t-1}| across consecutive frames
};

static inline float srgb_to_lin(float v) {
  return v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f);
}

static inline float lin_to_srgb(float v) {
  v = fminf(fmaxf(v, 0.0f), 1.0f);
  return v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1.0f / 2.4f) - 0.055f;
}

static std::vector<uint8_t> load_ppm(const std::string &path, int &w, int &h) {
  FILE *f = fopen(path.c_str(), "rb");
  if (!f) { fprintf(stderr, "Cannot open PPM: %s\n", path.c_str()); exit(1); }
  if (fscanf(f, "P6 %d %d 255", &w, &h) != 2) { fclose(f); exit(1); }
  fgetc(f);
  std::vector<uint8_t> d((size_t)w * (size_t)h * 3);
  if (fread(d.data(), 1, d.size(), f) != d.size()) { fclose(f); exit(1); }
  fclose(f);
  return d;
}

static void save_ppm(const std::string &path, const std::vector<__fp16> &rgba_lin, int w, int h) {
  FILE *f = fopen(path.c_str(), "wb");
  if (!f) return;
  fprintf(f, "P6\n%d %d\n255\n", w, h);
  std::vector<uint8_t> out((size_t)w * (size_t)h * 3);
  for (size_t i = 0; i < (size_t)w * (size_t)h; i++)
    for (int c = 0; c < 3; c++)
      out[i * 3 + c] = (uint8_t)std::clamp<int>((int)lroundf(lin_to_srgb((float)rgba_lin[i * 4 + c]) * 255.0f), 0, 255);
  fwrite(out.data(), 1, out.size(), f);
  fclose(f);
}

static inline float median9(float v[9]) {
  std::nth_element(v, v + 4, v + 9);
  return v[4];
}

static QualityMetrics eval_quality(const std::vector<float> &out_srgb,
                                   const std::vector<uint8_t> &gt_srgb,
                                   int w, int h,
                                   const std::vector<float> *prev_srgb = nullptr) {
  QualityMetrics m;
  const size_t npix = (size_t)w * (size_t)h;
  double se = 0.0, flk = 0.0;
  std::vector<float> l_out(npix), l_gt(npix);
  for (size_t i = 0; i < npix; i++) {
    for (int c = 0; c < 3; c++) {
      double d = (double)out_srgb[i * 3 + c] - (double)gt_srgb[i * 3 + c];
      se += d * d;
    }
    l_out[i] = 0.25f * (out_srgb[i * 3 + 0] + 2.0f * out_srgb[i * 3 + 1] + out_srgb[i * 3 + 2]);
    l_gt[i]  = 0.25f * ((float)gt_srgb[i * 3 + 0] + 2.0f * (float)gt_srgb[i * 3 + 1] + (float)gt_srgb[i * 3 + 2]);
    if (prev_srgb) {
      float lp = 0.25f * ((*prev_srgb)[i * 3 + 0] + 2.0f * (*prev_srgb)[i * 3 + 1] + (*prev_srgb)[i * 3 + 2]);
      flk += fabsf(l_out[i] - lp);
    }
  }
  double mse = se / (double)(npix * 3);
  m.psnr_db = (mse > 1e-12) ? (10.0 * log10(65025.0 / mse)) : 99.999;
  m.flicker = prev_srgb ? (flk / (double)npix) : 0.0;

  const double c1 = (0.01 * 255.0) * (0.01 * 255.0);
  const double c2 = (0.03 * 255.0) * (0.03 * 255.0);
  double ssim_sum = 0.0;
  int blocks = 0;
  for (int by = 0; by + 8 <= h; by += 8) {
    for (int bx = 0; bx + 8 <= w; bx += 8) {
      double mx = 0.0, my = 0.0;
      for (int dy = 0; dy < 8; dy++) {
        size_t row = (size_t)(by + dy) * (size_t)w + (size_t)bx;
        for (int dx = 0; dx < 8; dx++) { mx += l_out[row + dx]; my += l_gt[row + dx]; }
      }
      mx /= 64.0; my /= 64.0;
      double vx = 0.0, vy = 0.0, cov = 0.0;
      for (int dy = 0; dy < 8; dy++) {
        size_t row = (size_t)(by + dy) * (size_t)w + (size_t)bx;
        for (int dx = 0; dx < 8; dx++) {
          double a = l_out[row + dx] - mx, b = l_gt[row + dx] - my;
          vx += a * a; vy += b * b; cov += a * b;
        }
      }
      vx /= 63.0; vy /= 63.0; cov /= 63.0;
      ssim_sum += ((2.0 * mx * my + c1) * (2.0 * cov + c2)) / ((mx * mx + my * my + c1) * (vx + vy + c2));
      blocks++;
    }
  }
  m.ssim = blocks > 0 ? ssim_sum / blocks : 1.0;

  double ov_sum = 0.0, gt8 = 0.0, gr_sum = 0.0, lap_s = 0.0, lap_sq = 0.0, n = 0.0;
  for (int y = 1; y < h - 1; y++) {
    for (int x = 1; x < w - 1; x++) {
      float lo = 1e9f, hi = -1e9f, nb[9];
      int k = 0;
      for (int dy = -1; dy <= 1; dy++) {
        size_t row = (size_t)(y + dy) * (size_t)w;
        for (int dx = -1; dx <= 1; dx++) {
          float g = l_gt[row + (size_t)(x + dx)];
          lo = std::min(lo, g); hi = std::max(hi, g);
          nb[k++] = l_out[row + (size_t)(x + dx)];
        }
      }
      float c = l_out[(size_t)y * (size_t)w + (size_t)x];
      float ov = std::max(0.0f, c - hi) + std::max(0.0f, lo - c);
      ov_sum += ov; if (ov > 8.0f) gt8 += 1.0;
      gr_sum += fabsf(c - median9(nb));
      float lap = -4.0f * c + l_out[(size_t)(y - 1) * (size_t)w + (size_t)x] +
                  l_out[(size_t)(y + 1) * (size_t)w + (size_t)x] +
                  l_out[(size_t)y * (size_t)w + (size_t)(x - 1)] +
                  l_out[(size_t)y * (size_t)w + (size_t)(x + 1)];
      lap_s += lap; lap_sq += (double)lap * (double)lap; n += 1.0;
    }
  }
  m.halo_avg = ov_sum / n;
  m.halo_pct_gt8 = 100.0 * gt8 / n;
  m.grain = gr_sum / n;
  double ml = lap_s / n;
  m.sharpness = (lap_sq / n) - ml * ml;
  return m;
}

static id<MTLLibrary> compile_source(id<MTLDevice> dev, const std::string &shader_path, const std::string &header_path) {
  NSError *err = nil;
  NSString *hdr = [NSString stringWithContentsOfFile:@(header_path.c_str()) encoding:NSUTF8StringEncoding error:&err];
  NSString *raw = [NSString stringWithContentsOfFile:@(shader_path.c_str()) encoding:NSUTF8StringEncoding error:&err];
  if (!hdr || !raw) { fprintf(stderr, "Cannot read shader/header\n"); return nil; }
  NSString *src = [raw stringByReplacingOccurrencesOfString:@"#include \"../include/dxm_sr_exp.h\"" withString:hdr];
  MTLCompileOptions *opts = [MTLCompileOptions new];
  if (@available(macOS 15.0, *)) { opts.mathMode = MTLMathModeFast; }
  opts.languageVersion = MTLLanguageVersion3_1;
  id<MTLLibrary> lib = [dev newLibraryWithSource:src options:opts error:&err];
  if (!lib) fprintf(stderr, "Shader compile error: %s\n", err.localizedDescription.UTF8String);
  return lib;
}

static id<MTLLibrary> compile_legacy_inc(id<MTLDevice> dev, const std::string &inc_path) {
  NSError *err = nil;
  NSString *all = [NSString stringWithContentsOfFile:@(inc_path.c_str()) encoding:NSUTF8StringEncoding error:&err];
  if (!all) return nil;
  NSRange a = [all rangeOfString:@"@R\"("], b = [all rangeOfString:@")\";" options:NSBackwardsSearch];
  if (a.location == NSNotFound || b.location == NSNotFound) return nil;
  NSString *src = [all substringWithRange:NSMakeRange(a.location + a.length, b.location - a.location - a.length)];
  return [dev newLibraryWithSource:src options:nil error:&err];
}

static id<MTLComputePipelineState> make_pso(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
  NSError *err = nil;
  id<MTLFunction> fn = [lib newFunctionWithName:name];
  if (!fn) { fprintf(stderr, "Missing fn %s\n", name.UTF8String); return nil; }
  MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
  d.computeFunction = fn;
  d.threadGroupSizeIsMultipleOfThreadExecutionWidth = YES;
  id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithDescriptor:d options:MTLPipelineOptionNone reflection:nil error:&err];
  if (!pso) fprintf(stderr, "PSO %s failed: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
  return pso;
}

template <typename W>
static bool load_weights(const std::string &path, uint32_t arch, W &out) {
  FILE *f = fopen(path.c_str(), "rb");
  if (!f) return false;
  DxmSrWeightsFileHeader hdr{};
  if (fread(&hdr, sizeof(hdr), 1, f) != 1 || hdr.magic != kDxmSrWeightsMagic ||
      hdr.arch_id != arch || hdr.payload_bytes != sizeof(W)) {
    fclose(f);
    fprintf(stderr, "Bad weights header for arch %u: %s\n", arch, path.c_str());
    return false;
  }
  bool ok = fread(&out, sizeof(out), 1, f) == 1;
  fclose(f);
  return ok;
}

static void make_default_ctx_weights(DxmSrV2ContextWeights &w) {
  memset(&w, 0, sizeof(w));
  // Neutral priors: detail_gain ~= 0.75 (sig(0)=0.5*1.5), denoise ~= 0.12 (sig(-2)), temporal ~= 0.73 (sig(1)), chroma ~= 0.73 (sig(1))
  auto f16 = [](float v) { __fp16 h = (__fp16)v; uint16_t b; memcpy(&b, &h, 2); return b; };
  w.hb.v[0] = f16(0.0f);
  w.hb.v[1] = f16(-2.0f);
  w.hb.v[2] = f16(1.0f);
  w.hb.v[3] = f16(1.0f);
}

static void make_default_tnr_weights(DxmSrV2TNRWeights &w) {
  memset(&w, 0, sizeof(w));
  auto f16 = [](float v) { __fp16 h = (__fp16)v; uint16_t b; memcpy(&b, &h, 2); return b; };
  w.hb.v[0] = f16(0.0f);
  w.hb.v[1] = f16(-2.0f);
}

static void upload(id<MTLCommandQueue> q, id<MTLTexture> s, id<MTLTexture> p) {
  id<MTLCommandBuffer> cb = [q commandBuffer];
  id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
  [be copyFromTexture:s sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
           sourceSize:MTLSizeMake(s.width, s.height, 1) toTexture:p destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
  [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
}

static void download(id<MTLCommandQueue> q, id<MTLTexture> p, id<MTLTexture> s, std::vector<__fp16> &out) {
  id<MTLCommandBuffer> cb = [q commandBuffer];
  id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
  [be copyFromTexture:p sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
           sourceSize:MTLSizeMake(p.width, p.height, 1) toTexture:s destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
  [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
  out.resize((size_t)p.width * (size_t)p.height * 4);
  [s getBytes:out.data() bytesPerRow:p.width * 8 fromRegion:MTLRegionMake2D(0, 0, p.width, p.height) mipmapLevel:0];
}

template <typename Fn>
static double time_batch_ms(id<MTLCommandQueue> q, int warmup, int iters, Fn &&fn) {
  for (int i = 0; i < warmup; i++) {
    id<MTLCommandBuffer> cb = [q commandBuffer];
    fn(cb);
    [cb commit]; [cb waitUntilCompleted];
  }
  id<MTLCommandBuffer> cb = [q commandBuffer];
  for (int i = 0; i < iters; i++) fn(cb);
  [cb commit]; [cb waitUntilCompleted];
  return ((cb.GPUEndTime - cb.GPUStartTime) * 1000.0) / (double)iters;
}

template <typename Fn>
static double time_median_ms(id<MTLCommandQueue> q, int iters, Fn &&fn) {
  std::vector<double> s; s.reserve((size_t)iters);
  for (int i = 0; i < iters; i++) {
    id<MTLCommandBuffer> cb = [q commandBuffer];
    fn(cb);
    [cb commit]; [cb waitUntilCompleted];
    s.push_back((cb.GPUEndTime - cb.GPUStartTime) * 1000.0);
  }
  std::sort(s.begin(), s.end());
  return s[s.size() / 2];
}

} // namespace

int main(int argc, char **argv) {
  @autoreleasepool {
    // Default paths are resolved from this source file (tools/sr/next/bench/), so any working directory works.
    const std::filesystem::path here = std::filesystem::path(__FILE__).parent_path();
    std::string shader_path = (here / "../shaders/dxm_sr_v2.metal").string();
    std::string header_path = (here / "../include/dxm_sr_exp.h").string();
    std::string legacy_inc = (here / "../../../../src/backend/metalfx_cnn.inc").string();
    std::string ctx_w_path, tnr_w_path, dir, dump_dir;
    std::string parity_curr, parity_prev, parity_ctx_out, parity_out;
    bool check_only = false;
    bool subpixel_pan = false;
    int W = 1728, H = 1117, iters = 40, warmup = 8, max_frames = 20, temporal_frames = 4;
    float temporal_w = 0.65f, denoise_w = 1.0f, chroma_w = 0.85f, sim_noise = 0.12f, scale_norm = 0.35f;


    for (int i = 1; i < argc; i++) {
      std::string a = argv[i];
      if (a == "--check-shaders") check_only = true;
      else if (a == "--shader" && i + 1 < argc) shader_path = argv[++i];
      else if (a == "--header" && i + 1 < argc) header_path = argv[++i];
      else if (a == "--legacy-inc" && i + 1 < argc) legacy_inc = argv[++i];
      else if (a == "--ctx-weights" && i + 1 < argc) ctx_w_path = argv[++i];
      else if (a == "--tnr-weights" && i + 1 < argc) tnr_w_path = argv[++i];
      else if (a == "--dir" && i + 1 < argc) dir = argv[++i];
      else if (a == "--dump" && i + 1 < argc) dump_dir = argv[++i];
      else if (a == "--iters" && i + 1 < argc) iters = atoi(argv[++i]);
      else if (a == "--max-frames" && i + 1 < argc) max_frames = atoi(argv[++i]);
      else if (a == "--temporal-w" && i + 1 < argc) temporal_w = (float)atof(argv[++i]);
      else if (a == "--sim-noise" && i + 1 < argc) sim_noise = (float)atof(argv[++i]);
      else if (a == "--scale-norm" && i + 1 < argc) scale_norm = (float)atof(argv[++i]);
      else if (a == "--subpixel-pan") subpixel_pan = true;
      else if (a == "--size" && i + 1 < argc) sscanf(argv[++i], "%dx%d", &W, &H);
      else if (a == "--parity-v2" && i + 6 < argc) {
        parity_curr = argv[++i];
        parity_prev = argv[++i];
        W = atoi(argv[++i]);
        H = atoi(argv[++i]);
        parity_ctx_out = argv[++i];
        parity_out = argv[++i];
      }
    }

    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> q = [dev newCommandQueue];
    printf("GPU: %s\n", dev.name.UTF8String);

    id<MTLLibrary> v2_lib = compile_source(dev, shader_path, header_path);
    if (!v2_lib) return 1;
    id<MTLComputePipelineState> pso_ctx = make_pso(dev, v2_lib, @"dxm_sr_v2_context");
    id<MTLComputePipelineState> pso_tnr = make_pso(dev, v2_lib, @"dxm_sr_v2_tnr");
    if (!pso_ctx || !pso_tnr) return 1;

    if (check_only) {
      printf("V2 Shader check PASSED: dxm_sr_v2_context(maxTG=%lu), dxm_sr_v2_tnr(maxTG=%lu)\n",
             (unsigned long)pso_ctx.maxTotalThreadsPerThreadgroup,
             (unsigned long)pso_tnr.maxTotalThreadsPerThreadgroup);
      return 0;
    }

    DxmSrV2ContextWeights ctx_w; make_default_ctx_weights(ctx_w);
    if (!ctx_w_path.empty() && !load_weights(ctx_w_path, kDxmSrArchV2Context, ctx_w)) return 1;
    DxmSrV2TNRWeights tnr_w; make_default_tnr_weights(tnr_w);
    if (!tnr_w_path.empty() && !load_weights(tnr_w_path, kDxmSrArchV2TNR, tnr_w)) return 1;

    id<MTLBuffer> buf_ctx_w = [dev newBufferWithBytes:&ctx_w length:sizeof(ctx_w) options:MTLResourceStorageModeShared];
    id<MTLBuffer> buf_tnr_w = [dev newBufferWithBytes:&tnr_w length:sizeof(tnr_w) options:MTLResourceStorageModeShared];

    auto make_tex = [&](MTLPixelFormat fmt, int tw, int th, MTLStorageMode sm) {
      MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:(NSUInteger)tw height:(NSUInteger)th mipmapped:NO];
      td.storageMode = sm;
      td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
      return [dev newTextureWithDescriptor:td];
    };

    // Exact 2-pass MLX parity mode
    if (!parity_curr.empty()) {
      const int QW = (W + 3) / 4, QH = (H + 3) / 4;
      std::vector<__fp16> c_in((size_t)W * (size_t)H * 4), p_in((size_t)W * (size_t)H * 4);
      FILE *fc = fopen(parity_curr.c_str(), "rb"); fread(c_in.data(), 2, c_in.size(), fc); fclose(fc);
      FILE *fp = fopen(parity_prev.c_str(), "rb"); fread(p_in.data(), 2, p_in.size(), fp); fclose(fp);

      id<MTLTexture> tc = make_tex(MTLPixelFormatRGBA16Float, W, H, MTLStorageModeShared);
      id<MTLTexture> tp = make_tex(MTLPixelFormatRGBA16Float, W, H, MTLStorageModeShared);
      id<MTLTexture> tm = make_tex(MTLPixelFormatRG16Float, W, H, MTLStorageModeShared);
      id<MTLTexture> tctx = make_tex(MTLPixelFormatRGBA16Float, QW, QH, MTLStorageModeShared);
      id<MTLTexture> tout = make_tex(MTLPixelFormatRGBA16Float, W, H, MTLStorageModeShared);
      id<MTLTexture> thist = make_tex(MTLPixelFormatRGBA16Float, W, H, MTLStorageModeShared);
      [tc replaceRegion:MTLRegionMake2D(0,0,(NSUInteger)W,(NSUInteger)H) mipmapLevel:0 withBytes:c_in.data() bytesPerRow:(NSUInteger)W*8];
      [tp replaceRegion:MTLRegionMake2D(0,0,(NSUInteger)W,(NSUInteger)H) mipmapLevel:0 withBytes:p_in.data() bytesPerRow:(NSUInteger)W*8];

      uint32_t pflags = kDxmSrV2FlagHistoryValid | kDxmSrV2FlagSpecGuard;
      float mv_sx = 0.0f, mv_sy = 0.0f;
      if (subpixel_pan) {
        std::vector<__fp16> mv_in((size_t)W * (size_t)H * 2);
        for (size_t i = 0; i < (size_t)W * (size_t)H; i++) { mv_in[i * 2 + 0] = (__fp16)0.40f; mv_in[i * 2 + 1] = (__fp16)-0.35f; }
        [tm replaceRegion:MTLRegionMake2D(0,0,(NSUInteger)W,(NSUInteger)H) mipmapLevel:0 withBytes:mv_in.data() bytesPerRow:(NSUInteger)W*4];
        pflags |= kDxmSrV2FlagHasMotion;
        mv_sx = 1.0f / (float)W;
        mv_sy = 1.0f / (float)H;
      }
      DxmSrV2Params vp{1.0f, temporal_w, denoise_w, chroma_w, mv_sx, mv_sy, scale_norm, 0u, 0u, pflags, 0u, 0u};
      id<MTLCommandBuffer> cb = [q commandBuffer];
      id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
      [ce setComputePipelineState:pso_ctx];
      [ce setTexture:tc atIndex:0]; [ce setTexture:tctx atIndex:1];
      [ce setBuffer:buf_ctx_w offset:0 atIndex:0]; [ce setBytes:&vp length:sizeof(vp) atIndex:1];
      [ce dispatchThreadgroups:MTLSizeMake(((NSUInteger)QW+15)/16, ((NSUInteger)QH+15)/16, 1) threadsPerThreadgroup:MTLSizeMake(16,16,1)];
      [ce memoryBarrierWithScope:MTLBarrierScopeTextures];
      [ce setComputePipelineState:pso_tnr];
      [ce setTexture:tc atIndex:0]; [ce setTexture:tp atIndex:1]; [ce setTexture:tm atIndex:2]; [ce setTexture:tctx atIndex:3]; [ce setTexture:tout atIndex:4]; [ce setTexture:thist atIndex:5];
      [ce setBuffer:buf_tnr_w offset:0 atIndex:0]; [ce setBytes:&vp length:sizeof(vp) atIndex:1];
      [ce dispatchThreadgroups:MTLSizeMake(((NSUInteger)W+15)/16, ((NSUInteger)H+15)/16, 1) threadsPerThreadgroup:MTLSizeMake(16,16,1)];
      [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];

      std::vector<__fp16> ctx_buf((size_t)QW * (size_t)QH * 4), out_buf((size_t)W * (size_t)H * 4);
      [tctx getBytes:ctx_buf.data() bytesPerRow:(NSUInteger)QW*8 fromRegion:MTLRegionMake2D(0,0,(NSUInteger)QW,(NSUInteger)QH) mipmapLevel:0];
      [tout getBytes:out_buf.data() bytesPerRow:(NSUInteger)W*8 fromRegion:MTLRegionMake2D(0,0,(NSUInteger)W,(NSUInteger)H) mipmapLevel:0];
      FILE *fo1 = fopen(parity_ctx_out.c_str(), "wb"); fwrite(ctx_buf.data(), 2, ctx_buf.size(), fo1); fclose(fo1);
      FILE *fo2 = fopen(parity_out.c_str(), "wb"); fwrite(out_buf.data(), 2, out_buf.size(), fo2); fclose(fo2);
      printf("V2 Parity dumps written (%dx%d, ctx %dx%d)\n", W, H, QW, QH);
      return 0;
    }

    // Legacy v5 for apples-to-apples GPU timing & quality comparison
    id<MTLLibrary> leg_lib = compile_legacy_inc(dev, legacy_inc);
    id<MTLComputePipelineState> pso_v5 = leg_lib ? make_pso(dev, leg_lib, @"dxm_clean_sr_v5") : nil;
    id<MTLBuffer> buf_v5_w = [dev newBufferWithBytes:kDxmV5WeightsBits length:sizeof(kDxmV5WeightsBits) options:MTLResourceStorageModeShared];

    // 1) Pure GPU Speed Profile on Private VRAM (1728x1117)
    const int QW = (W + 3) / 4, QH = (H + 3) / 4;
    id<MTLTexture> t_curr = make_tex(MTLPixelFormatRGBA16Float, W, H, MTLStorageModePrivate);
    id<MTLTexture> t_prev = make_tex(MTLPixelFormatRG11B10Float, W, H, MTLStorageModePrivate);
    id<MTLTexture> t_mot  = make_tex(MTLPixelFormatRG16Float, W, H, MTLStorageModePrivate);
    id<MTLTexture> t_ctx  = make_tex(MTLPixelFormatRGBA16Float, QW, QH, MTLStorageModePrivate);
    id<MTLTexture> t_out  = make_tex(MTLPixelFormatRGBA16Float, W, H, MTLStorageModePrivate);
    id<MTLTexture> t_hist = make_tex(MTLPixelFormatRG11B10Float, W, H, MTLStorageModePrivate);

    DxmSrV2Params vp{1.0f, temporal_w, denoise_w, chroma_w, 0.0f, 0.0f, scale_norm, 0u, 0u,
                     kDxmSrV2FlagHistoryValid | kDxmSrV2FlagSpecGuard, 0u, 0u};
    const MTLSize tg16 = MTLSizeMake(16, 16, 1);
    const MTLSize g_full = MTLSizeMake(((NSUInteger)W + 15) / 16, ((NSUInteger)H + 15) / 16, 1);
    const MTLSize g_qtr  = MTLSizeMake(((NSUInteger)QW + 15) / 16, ((NSUInteger)QH + 15) / 16, 1);

    auto enc_v5 = [&](id<MTLCommandBuffer> cb) {
      LegacyCnnParams lp{1.0f, 0.5f, {0u, 0u}};
      id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
      [ce setComputePipelineState:pso_v5];
      [ce setTexture:t_curr atIndex:0]; [ce setTexture:t_out atIndex:1];
      [ce setBuffer:buf_v5_w offset:0 atIndex:0]; [ce setBytes:&lp length:sizeof(lp) atIndex:1];
      [ce dispatchThreadgroups:g_full threadsPerThreadgroup:tg16];
      [ce endEncoding];
    };
    auto enc_p1 = [&](id<MTLCommandBuffer> cb) {
      id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
      [ce setComputePipelineState:pso_ctx];
      [ce setTexture:t_curr atIndex:0]; [ce setTexture:t_ctx atIndex:1];
      [ce setBuffer:buf_ctx_w offset:0 atIndex:0]; [ce setBytes:&vp length:sizeof(vp) atIndex:1];
      [ce dispatchThreadgroups:g_qtr threadsPerThreadgroup:tg16];
      [ce endEncoding];
    };
    auto enc_p2 = [&](id<MTLCommandBuffer> cb) {
      id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
      [ce setComputePipelineState:pso_tnr];
      [ce setTexture:t_curr atIndex:0]; [ce setTexture:t_prev atIndex:1]; [ce setTexture:t_mot atIndex:2]; [ce setTexture:t_ctx atIndex:3]; [ce setTexture:t_out atIndex:4]; [ce setTexture:t_hist atIndex:5];
      [ce setBuffer:buf_tnr_w offset:0 atIndex:0]; [ce setBytes:&vp length:sizeof(vp) atIndex:1];
      [ce dispatchThreadgroups:g_full threadsPerThreadgroup:tg16];
      [ce endEncoding];
    };
    auto enc_v2_exact = [&](id<MTLCommandBuffer> cb) {
      id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
      [ce setComputePipelineState:pso_ctx];
      [ce setTexture:t_curr atIndex:0]; [ce setTexture:t_ctx atIndex:1];
      [ce setBuffer:buf_ctx_w offset:0 atIndex:0]; [ce setBytes:&vp length:sizeof(vp) atIndex:1];
      [ce dispatchThreadgroups:g_qtr threadsPerThreadgroup:tg16];
      [ce memoryBarrierWithScope:MTLBarrierScopeTextures];
      [ce setComputePipelineState:pso_tnr];
      [ce setTexture:t_curr atIndex:0]; [ce setTexture:t_prev atIndex:1]; [ce setTexture:t_mot atIndex:2]; [ce setTexture:t_ctx atIndex:3]; [ce setTexture:t_out atIndex:4]; [ce setTexture:t_hist atIndex:5];
      [ce setBuffer:buf_tnr_w offset:0 atIndex:0]; [ce setBytes:&vp length:sizeof(vp) atIndex:1];
      [ce dispatchThreadgroups:g_full threadsPerThreadgroup:tg16];
      [ce endEncoding];
    };

    double v5_b = pso_v5 ? time_batch_ms(q, warmup, iters, enc_v5) : 0.0;
    double v5_m = pso_v5 ? time_median_ms(q, iters, enc_v5) : 0.0;
    double p1_b = time_batch_ms(q, warmup, iters, enc_p1);
    double p1_m = time_median_ms(q, iters, enc_p1);
    double p2_b = time_batch_ms(q, warmup, iters, enc_p2);
    double p2_m = time_median_ms(q, iters, enc_p2);
    double ex_b = time_batch_ms(q, warmup, iters, enc_v2_exact);
    double ex_m = time_median_ms(q, iters, enc_v2_exact);
    double dr_b = p2_b + 0.5 * p1_b;
    double dr_m = p2_m + 0.5 * p1_m;

    printf("\n=== GPU Latency Breakdown (%dx%d, ctx %dx%d, MTLStorageModePrivate, iters=%d) ===\n", W, H, QW, QH, iters);
    printf("%-34s | %8s | %8s | %7s\n", "Pass / Pipeline", "Pure ms", "Med ms", "vs v5");
    printf("-----------------------------------+----------+----------+--------\n");
    if (pso_v5) printf("%-34s | %8.3f | %8.3f | %6.2fx\n", "DXM-SR v5 (shipped)", v5_b, v5_m, 1.0);
    printf("%-34s | %8.3f | %8.3f | %6.2fx\n", "V2 Pass 1: Context (1/4 res)", p1_b, p1_m, v5_b / std::max(p1_b, 1e-6));
    printf("%-34s | %8.3f | %8.3f | %6.2fx\n", "V2 Pass 2: Temporal TNR + YCoCg", p2_b, p2_m, v5_b / std::max(p2_b, 1e-6));
    printf("%-34s | %8.3f | %8.3f | %6.2fx\n", "DXM-SR Next v2 (Exact: P1 + P2)", ex_b, ex_m, v5_b / std::max(ex_b, 1e-6));
    printf("%-34s | %8.3f | %8.3f | %6.2fx\n", "DXM-SR Next v2 (DeepReuse 1:2)", dr_b, dr_m, v5_b / std::max(dr_b, 1e-6));

    // 2) Optional Dataset Quality + Multi-Frame Temporal Stability Evaluation
    if (!dir.empty()) {
      std::vector<std::string> files;
      for (const auto &e : std::filesystem::directory_iterator(dir)) {
        std::string p = e.path().string();
        if (p.size() > 8 && p.substr(p.size() - 8) == ".mfx.ppm") files.push_back(p);
      }
      std::sort(files.begin(), files.end());
      if (max_frames > 0 && (int)files.size() > max_frames) files.resize((size_t)max_frames);
      if (!dump_dir.empty()) std::filesystem::create_directories(dump_dir);

      struct Agg { double psnr=0, ssim=0, halo=0, gt8=0, grain=0, sharp=0, flk=0; int n=0;
        void add(const QualityMetrics &m) { psnr+=m.psnr_db; ssim+=m.ssim; halo+=m.halo_avg; gt8+=m.halo_pct_gt8; grain+=m.grain; sharp+=m.sharpness; flk+=m.flicker; n++; } };
      Agg a_raw, a_v5, a_v2_1f, a_v2_4f;

      for (size_t fi = 0; fi < files.size(); fi++) {
        int fw, fh, gw, gh;
        auto in_srgb = load_ppm(files[fi], fw, fh);
        auto gt_srgb = load_ppm(files[fi].substr(0, files[fi].size() - 8) + ".gt.ppm", gw, gh);
        const int fqw = (fw + 3) / 4, fqh = (fh + 3) / 4;

        id<MTLTexture> stg_i = make_tex(MTLPixelFormatRGBA16Float, fw, fh, MTLStorageModeShared);
        id<MTLTexture> stg_o = make_tex(MTLPixelFormatRGBA16Float, fw, fh, MTLStorageModeShared);
        id<MTLTexture> pc = make_tex(MTLPixelFormatRGBA16Float, fw, fh, MTLStorageModePrivate);
        id<MTLTexture> pp = make_tex(MTLPixelFormatRG11B10Float, fw, fh, MTLStorageModePrivate);
        id<MTLTexture> pm = make_tex(MTLPixelFormatRG16Float, fw, fh, MTLStorageModePrivate);
        id<MTLTexture> pctx = make_tex(MTLPixelFormatRGBA16Float, fqw, fqh, MTLStorageModePrivate);
        id<MTLTexture> po = make_tex(MTLPixelFormatRGBA16Float, fw, fh, MTLStorageModePrivate);
        id<MTLTexture> phist = make_tex(MTLPixelFormatRG11B10Float, fw, fh, MTLStorageModePrivate);

        std::vector<__fp16> base_lin((size_t)fw * (size_t)fh * 4);
        std::vector<float> raw_f((size_t)fw * (size_t)fh * 3);
        for (size_t i = 0; i < (size_t)fw * (size_t)fh; i++) {
          for (int c = 0; c < 3; c++) {
            raw_f[i * 3 + c] = (float)in_srgb[i * 3 + c];
            base_lin[i * 4 + c] = (__fp16)srgb_to_lin((float)in_srgb[i * 3 + c] / 255.0f);
          }
          base_lin[i * 4 + 3] = (__fp16)1.0f;
        }
        a_raw.add(eval_quality(raw_f, gt_srgb, fw, fh));

        auto to_srgb_vec = [&](const std::vector<__fp16> &lin) {
          std::vector<float> v((size_t)fw * (size_t)fh * 3);
          for (size_t i = 0; i < (size_t)fw * (size_t)fh; i++)
            for (int c = 0; c < 3; c++) v[i * 3 + c] = lin_to_srgb((float)lin[i * 4 + c]) * 255.0f;
          return v;
        };

        // Run v5 on frame 0 and simulated noisy frames (for flicker comparison)
        [stg_i replaceRegion:MTLRegionMake2D(0,0,(NSUInteger)fw,(NSUInteger)fh) mipmapLevel:0 withBytes:base_lin.data() bytesPerRow:(NSUInteger)fw*8];
        upload(q, stg_i, pc);

        std::vector<float> v5_prev_srgb;
        if (pso_v5) {
          LegacyCnnParams lp{1.0f, 0.5f, {0u, 0u}};
          id<MTLCommandBuffer> cb = [q commandBuffer];
          id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
          [ce setComputePipelineState:pso_v5];
          [ce setTexture:pc atIndex:0]; [ce setTexture:po atIndex:1];
          [ce setBuffer:buf_v5_w offset:0 atIndex:0]; [ce setBytes:&lp length:sizeof(lp) atIndex:1];
          [ce dispatchThreadgroups:MTLSizeMake(((NSUInteger)fw+15)/16, ((NSUInteger)fh+15)/16, 1) threadsPerThreadgroup:tg16];
          [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
          std::vector<__fp16> o; download(q, po, stg_o, o);
          if (!dump_dir.empty() && fi == 0) save_ppm(dump_dir + "/v5.ppm", o, fw, fh);
          v5_prev_srgb = to_srgb_vec(o);
          // Also evaluate v5 flicker under 1 fresh render-noise frame if sim_noise > 0
          std::vector<float> v5_f2 = v5_prev_srgb;
          if (sim_noise > 0.0f) {
            uint32_t sd = 0x9E3779B9u ^ (uint32_t)fi;
            std::vector<__fp16> nlin = base_lin;
            for (size_t i = 0; i < (size_t)fw * (size_t)fh; i++) {
              sd = sd * 1664525u + 1013904223u;
              float nz = 1.0f + sim_noise * (((sd >> 8) * (2.0f / 16777216.0f)) - 1.0f);
              for (int c = 0; c < 3; c++) nlin[i * 4 + c] = (__fp16)fmaxf(0.0f, (float)base_lin[i * 4 + c] * nz);
            }
            [stg_i replaceRegion:MTLRegionMake2D(0,0,(NSUInteger)fw,(NSUInteger)fh) mipmapLevel:0 withBytes:nlin.data() bytesPerRow:(NSUInteger)fw*8];
            upload(q, stg_i, pc);
            id<MTLCommandBuffer> cb2 = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce2 = [cb2 computeCommandEncoder];
            [ce2 setComputePipelineState:pso_v5];
            [ce2 setTexture:pc atIndex:0]; [ce2 setTexture:po atIndex:1];
            [ce2 setBuffer:buf_v5_w offset:0 atIndex:0]; [ce2 setBytes:&lp length:sizeof(lp) atIndex:1];
            [ce2 dispatchThreadgroups:MTLSizeMake(((NSUInteger)fw+15)/16, ((NSUInteger)fh+15)/16, 1) threadsPerThreadgroup:tg16];
            [ce2 endEncoding]; [cb2 commit]; [cb2 waitUntilCompleted];
            std::vector<__fp16> o2; download(q, po, stg_o, o2);
            v5_f2 = to_srgb_vec(o2);
          }
          a_v5.add(eval_quality(v5_prev_srgb, gt_srgb, fw, fh, &v5_f2));
        }

        // Run V4 temporal sequence (optional --subpixel-pan evaluates sub-pixel (0.5, 0.25) px/frame camera pan!)
        id<MTLTexture> stg_m = subpixel_pan ? make_tex(MTLPixelFormatRG16Float, fw, fh, MTLStorageModeShared) : nil;
        if (subpixel_pan) {
          std::vector<__fp16> mv_pan((size_t)fw * (size_t)fh * 2);
          for (size_t i = 0; i < (size_t)fw * (size_t)fh; i++) { mv_pan[i * 2 + 0] = (__fp16)0.5f; mv_pan[i * 2 + 1] = (__fp16)0.25f; }
          [stg_m replaceRegion:MTLRegionMake2D(0,0,(NSUInteger)fw,(NSUInteger)fh) mipmapLevel:0 withBytes:mv_pan.data() bytesPerRow:(NSUInteger)fw*4];
          upload(q, stg_m, pm);
        }
        auto shift_frame = [&](const std::vector<__fp16> &src, float ox, float oy) {
          std::vector<__fp16> dst(src.size());
          for (int y = 0; y < fh; y++) {
            float sy = std::clamp((float)y + oy, 0.0f, (float)(fh - 1));
            int y0 = (int)floorf(sy), y1 = std::min(y0 + 1, fh - 1);
            float fy = sy - (float)y0;
            for (int x = 0; x < fw; x++) {
              float sx = std::clamp((float)x + ox, 0.0f, (float)(fw - 1));
              int x0 = (int)floorf(sx), x1 = std::min(x0 + 1, fw - 1);
              float fx = sx - (float)x0;
              size_t o = ((size_t)y * (size_t)fw + (size_t)x) * 4;
              for (int c = 0; c < 3; c++) {
                float v00 = (float)src[((size_t)y0 * fw + x0) * 4 + c], v10 = (float)src[((size_t)y0 * fw + x1) * 4 + c];
                float v01 = (float)src[((size_t)y1 * fw + x0) * 4 + c], v11 = (float)src[((size_t)y1 * fw + x1) * 4 + c];
                dst[o + c] = (__fp16)((v00 * (1.0f - fx) + v10 * fx) * (1.0f - fy) + (v01 * (1.0f - fx) + v11 * fx) * fy);
              }
              dst[o + 3] = (__fp16)1.0f;
            }
          }
          return dst;
        };
        [stg_i replaceRegion:MTLRegionMake2D(0,0,(NSUInteger)fw,(NSUInteger)fh) mipmapLevel:0 withBytes:base_lin.data() bytesPerRow:(NSUInteger)fw*8];
        upload(q, stg_i, pc);
        std::vector<float> v2_prev_srgb;
        for (int t = 0; t < temporal_frames; t++) {
          if (subpixel_pan) {
            float ox = -0.5f * (float)(temporal_frames - 1 - t);
            float oy = -0.25f * (float)(temporal_frames - 1 - t);
            auto slin = (t == temporal_frames - 1) ? base_lin : shift_frame(base_lin, ox, oy);
            [stg_i replaceRegion:MTLRegionMake2D(0,0,(NSUInteger)fw,(NSUInteger)fh) mipmapLevel:0 withBytes:slin.data() bytesPerRow:(NSUInteger)fw*8];
            upload(q, stg_i, pc);
          } else if (t > 0 && sim_noise > 0.0f) {
            uint32_t sd = (0x517CC1B7u * (uint32_t)(t + 1)) ^ (uint32_t)fi;
            std::vector<__fp16> nlin = base_lin;
            for (size_t i = 0; i < (size_t)fw * (size_t)fh; i++) {
              sd = sd * 1664525u + 1013904223u;
              float nz = 1.0f + sim_noise * (((sd >> 8) * (2.0f / 16777216.0f)) - 1.0f);
              for (int c = 0; c < 3; c++) nlin[i * 4 + c] = (__fp16)fmaxf(0.0f, (float)base_lin[i * 4 + c] * nz);
            }
            [stg_i replaceRegion:MTLRegionMake2D(0,0,(NSUInteger)fw,(NSUInteger)fh) mipmapLevel:0 withBytes:nlin.data() bytesPerRow:(NSUInteger)fw*8];
            upload(q, stg_i, pc);
          }
          uint32_t f_flags = (t > 0 ? kDxmSrV2FlagHistoryValid : 0u) | kDxmSrV2FlagSpecGuard |
                             (subpixel_pan ? kDxmSrV2FlagHasMotion : 0u);
          DxmSrV2Params fp_p{1.0f, temporal_w, denoise_w, chroma_w,
                             subpixel_pan ? (1.0f / (float)fw) : 0.0f,
                             subpixel_pan ? (1.0f / (float)fh) : 0.0f,
                             scale_norm, 0u, 0u, f_flags, 0u, 0u};
          id<MTLCommandBuffer> cb = [q commandBuffer];
          id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
          [ce setComputePipelineState:pso_ctx];
          [ce setTexture:pc atIndex:0]; [ce setTexture:pctx atIndex:1];
          [ce setBuffer:buf_ctx_w offset:0 atIndex:0]; [ce setBytes:&fp_p length:sizeof(fp_p) atIndex:1];
          [ce dispatchThreadgroups:MTLSizeMake(((NSUInteger)fqw+15)/16, ((NSUInteger)fqh+15)/16, 1) threadsPerThreadgroup:tg16];
          [ce memoryBarrierWithScope:MTLBarrierScopeTextures];
          [ce setComputePipelineState:pso_tnr];
          [ce setTexture:pc atIndex:0]; [ce setTexture:pp atIndex:1]; [ce setTexture:pm atIndex:2]; [ce setTexture:pctx atIndex:3]; [ce setTexture:po atIndex:4]; [ce setTexture:phist atIndex:5];
          [ce setBuffer:buf_tnr_w offset:0 atIndex:0]; [ce setBytes:&fp_p length:sizeof(fp_p) atIndex:1];
          [ce dispatchThreadgroups:MTLSizeMake(((NSUInteger)fw+15)/16, ((NSUInteger)fh+15)/16, 1) threadsPerThreadgroup:tg16];
          [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];

          // Copy decoupled unsharpened phist -> pp for next temporal step!
          upload(q, phist, pp);
          std::vector<__fp16> o; download(q, po, stg_o, o);
          auto svec = to_srgb_vec(o);
          if (t == 0) {
            a_v2_1f.add(eval_quality(svec, gt_srgb, fw, fh));
            if (!dump_dir.empty() && fi == 0) save_ppm(dump_dir + "/v2_1f.ppm", o, fw, fh);
          } else if (t == temporal_frames - 1) {
            a_v2_4f.add(eval_quality(svec, gt_srgb, fw, fh, &v2_prev_srgb));
            if (!dump_dir.empty() && fi == 0) save_ppm(dump_dir + "/v2_4f.ppm", o, fw, fh);
          }
          v2_prev_srgb = std::move(svec);
        }
      }

      printf("\n=== Quality & Temporal Stability (%s, %zu frames, sim_noise=%.2f) ===\n", dir.c_str(), files.size(), sim_noise);
      printf("%-24s | %8s | %6s | %9s | %6s | %8s | %7s\n", "Variant", "PSNR dB", "SSIM", "Halo/pct", "Grain", "Sharp", "Flicker");
      printf("-------------------------+----------+--------+-----------+--------+----------+--------\n");
      auto pr = [](const char *nm, const Agg &a) {
        if (!a.n) return;
        double f = (double)a.n;
        printf("%-24s | %8.3f | %6.4f | %4.2f/%4.2f%% | %6.2f | %8.1f | %7.3f\n",
               nm, a.psnr/f, a.ssim/f, a.halo/f, a.gt8/f, a.grain/f, a.sharp/f, a.flk/f);
      };
      pr("MetalFX (raw)", a_raw);
      pr("DXM-SR v5 (shipped)", a_v5);
      pr("DXM-SR Next v2 (1-frame)", a_v2_1f);
      pr("DXM-SR Next v2 (4-frame)", a_v2_4f);
    }
    printf("\n");
  }
  return 0;
}
