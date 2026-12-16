#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "dxm_fg_next.hpp"
#include "../common/reflex_pacer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using d3d12mtl::backend::DxmFgRuntime;

namespace {

static uint16_t f32_to_f16(float f) {
  __fp16 h = (__fp16)f;
  uint16_t bits = 0;
  memcpy(&bits, &h, sizeof(bits));
  return bits;
}

static float f16_to_f32(uint16_t bits) {
  __fp16 h = 0;
  memcpy(&h, &bits, sizeof(bits));
  return (float)h;
}

struct SceneSample {
  float r, g, b;
  float depth;
  float mvx, mvy;
};

static SceneSample eval_scene(float x, float y, float t, bool with_hud, uint32_t w, uint32_t h,
                              bool ue5_fast_orbit = false) {
  const float bg_vx = ue5_fast_orbit ? -220.0f : 4.0f;
  const float bg_vy = ue5_fast_orbit ? 0.0f : 1.0f;
  const float fg_vx = ue5_fast_orbit ? 0.0f : -5.0f;
  const float fg_vy = ue5_fast_orbit ? 0.0f : 2.0f;
  const float bg_z  = ue5_fast_orbit ? (0.1f / 30.0f) : 0.10f;
  const float fg_z  = ue5_fast_orbit ? (0.1f / 2.0f)  : 0.80f;

  if (with_hud && x >= 14.0f && x < 42.0f && y >= 14.0f && y < 30.0f) {
    bool border = (x < 16.0f || x >= 40.0f || y < 16.0f || y >= 28.0f);
    float r = border ? 0.95f : 0.18f;
    float g = border ? 0.82f : 0.65f;
    float b = border ? 0.15f : 0.92f;

    return {r, g, b, bg_z, -bg_vx, -bg_vy};
  }

  const float cx = (float)w * (ue5_fast_orbit ? 0.50f : 0.52f) + fg_vx * t;
  const float cy = (float)h * 0.48f + fg_vy * t;
  const float rx = ue5_fast_orbit ? 44.0f : (float)w * 0.16f;
  const float ry = ue5_fast_orbit ? 52.0f : (float)h * 0.22f;
  if (std::fabs(x - cx) <= rx && std::fabs(y - cy) <= ry) {
    float lx = (x - (cx - rx)) / std::max(1.0f, 2.0f * rx);
    float ly = (y - (cy - ry)) / std::max(1.0f, 2.0f * ry);
    float stripe = 0.5f + 0.5f * std::sin((lx * 6.0f + ly * 3.0f) * 3.14159265f);
    float r = std::clamp(0.15f + 0.65f * lx + 0.12f * stripe, 0.0f, 1.0f);
    float g = std::clamp(0.20f + 0.55f * (1.0f - ly) + 0.10f * stripe, 0.0f, 1.0f);
    float b = std::clamp(0.35f + 0.45f * stripe, 0.0f, 1.0f);
    return {r, g, b, fg_z, -fg_vx, -fg_vy};
  }

  float bx = (x - bg_vx * t) / (float)w;
  float by = (y - bg_vy * t) / (float)h;
  float w1 = 0.5f + 0.5f * std::sin((bx * 4.0f + by * 2.0f) * 3.14159265f);
  float w2 = 0.5f + 0.5f * std::cos((bx * 3.0f - by * 5.0f) * 3.14159265f);
  float r = std::clamp(0.12f + 0.45f * w1 + 0.20f * w2, 0.0f, 1.0f);
  float g = std::clamp(0.18f + 0.35f * w2 + 0.22f * (1.0f - w1), 0.0f, 1.0f);
  float b = std::clamp(0.25f + 0.40f * w1 * w2 + 0.15f * w2, 0.0f, 1.0f);
  return {r, g, b, bg_z, -bg_vx, -bg_vy};
}

static void upload_frame(id<MTLTexture> colorTex, id<MTLTexture> depthTex, id<MTLTexture> motionTex,
                         MTLPixelFormat colorFmt, uint32_t w, uint32_t h, float t, bool with_hud,
                         bool ue5_fast_orbit = false) {
  std::vector<float> depthBuf((size_t)w * h);
  std::vector<uint16_t> mvBuf((size_t)w * h * 2);

  if (colorFmt == MTLPixelFormatBGRA8Unorm) {
    std::vector<uint8_t> cbuf((size_t)w * h * 4);
    for (uint32_t y = 0; y < h; ++y) {
      for (uint32_t x = 0; x < w; ++x) {
        SceneSample s = eval_scene((float)x, (float)y, t, with_hud, w, h, ue5_fast_orbit);
        size_t i = (size_t)y * w + x;
        cbuf[i * 4 + 0] = (uint8_t)std::lround(std::clamp(s.b, 0.0f, 1.0f) * 255.0f);
        cbuf[i * 4 + 1] = (uint8_t)std::lround(std::clamp(s.g, 0.0f, 1.0f) * 255.0f);
        cbuf[i * 4 + 2] = (uint8_t)std::lround(std::clamp(s.r, 0.0f, 1.0f) * 255.0f);
        cbuf[i * 4 + 3] = 255;
        depthBuf[i] = s.depth;
        mvBuf[i * 2 + 0] = f32_to_f16(s.mvx);
        mvBuf[i * 2 + 1] = f32_to_f16(s.mvy);
      }
    }
    [colorTex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:cbuf.data() bytesPerRow:w * 4];
  } else if (colorFmt == MTLPixelFormatRGB10A2Unorm) {
    std::vector<uint32_t> cbuf((size_t)w * h);
    for (uint32_t y = 0; y < h; ++y) {
      for (uint32_t x = 0; x < w; ++x) {
        SceneSample s = eval_scene((float)x, (float)y, t, with_hud, w, h, ue5_fast_orbit);
        size_t i = (size_t)y * w + x;
        uint32_t r = (uint32_t)std::lround(std::clamp(s.r, 0.0f, 1.0f) * 1023.0f) & 1023u;
        uint32_t g = (uint32_t)std::lround(std::clamp(s.g, 0.0f, 1.0f) * 1023.0f) & 1023u;
        uint32_t b = (uint32_t)std::lround(std::clamp(s.b, 0.0f, 1.0f) * 1023.0f) & 1023u;
        cbuf[i] = r | (g << 10) | (b << 20) | (3u << 30);
        depthBuf[i] = s.depth;
        mvBuf[i * 2 + 0] = f32_to_f16(s.mvx);
        mvBuf[i * 2 + 1] = f32_to_f16(s.mvy);
      }
    }
    [colorTex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:cbuf.data() bytesPerRow:w * 4];
  } else {

    std::vector<uint16_t> cbuf((size_t)w * h * 4);
    for (uint32_t y = 0; y < h; ++y) {
      for (uint32_t x = 0; x < w; ++x) {
        SceneSample s = eval_scene((float)x, (float)y, t, with_hud, w, h, ue5_fast_orbit);
        size_t i = (size_t)y * w + x;
        cbuf[i * 4 + 0] = f32_to_f16(s.r);
        cbuf[i * 4 + 1] = f32_to_f16(s.g);
        cbuf[i * 4 + 2] = f32_to_f16(s.b);
        cbuf[i * 4 + 3] = f32_to_f16(1.0f);
        depthBuf[i] = s.depth;
        mvBuf[i * 2 + 0] = f32_to_f16(s.mvx);
        mvBuf[i * 2 + 1] = f32_to_f16(s.mvy);
      }
    }
    [colorTex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:cbuf.data() bytesPerRow:w * 8];
  }

  [depthTex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:depthBuf.data() bytesPerRow:w * 4];
  [motionTex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:mvBuf.data() bytesPerRow:w * 4];
}

struct Metrics {
  double psnr = 0.0;
  double hud_mae = 0.0;
  uint32_t nonfinite = 0;
};

static Metrics read_and_eval(id<MTLTexture> tex, MTLPixelFormat fmt, uint32_t w, uint32_t h, float t_gt, bool with_hud,
                             bool ue5_fast_orbit = false) {
  std::vector<float> rgb((size_t)w * h * 3, 0.0f);
  if (fmt == MTLPixelFormatBGRA8Unorm) {
    std::vector<uint8_t> raw((size_t)w * h * 4);
    [tex getBytes:raw.data() bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    for (size_t i = 0; i < (size_t)w * h; ++i) {
      rgb[i * 3 + 0] = raw[i * 4 + 2] / 255.0f;
      rgb[i * 3 + 1] = raw[i * 4 + 1] / 255.0f;
      rgb[i * 3 + 2] = raw[i * 4 + 0] / 255.0f;
    }
  } else if (fmt == MTLPixelFormatRGB10A2Unorm) {
    std::vector<uint32_t> raw((size_t)w * h);
    [tex getBytes:raw.data() bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    for (size_t i = 0; i < (size_t)w * h; ++i) {
      uint32_t v = raw[i];
      rgb[i * 3 + 0] = (float)(v & 1023u) / 1023.0f;
      rgb[i * 3 + 1] = (float)((v >> 10) & 1023u) / 1023.0f;
      rgb[i * 3 + 2] = (float)((v >> 20) & 1023u) / 1023.0f;
    }
  } else {
    std::vector<uint16_t> raw((size_t)w * h * 4);
    [tex getBytes:raw.data() bytesPerRow:w * 8 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    for (size_t i = 0; i < (size_t)w * h; ++i) {
      rgb[i * 3 + 0] = f16_to_f32(raw[i * 4 + 0]);
      rgb[i * 3 + 1] = f16_to_f32(raw[i * 4 + 1]);
      rgb[i * 3 + 2] = f16_to_f32(raw[i * 4 + 2]);
    }
  }

  Metrics m{};
  double mse_sum = 0.0;
  uint64_t mse_cnt = 0;
  double hud_sum = 0.0;
  uint64_t hud_cnt = 0;

  for (uint32_t y = 0; y < h; ++y) {
    for (uint32_t x = 0; x < w; ++x) {
      size_t i = (size_t)y * w + x;
      float r = rgb[i * 3 + 0], g = rgb[i * 3 + 1], b = rgb[i * 3 + 2];
      if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) {
        m.nonfinite++;
        continue;
      }
      SceneSample gt = eval_scene((float)x, (float)y, t_gt, with_hud, w, h, ue5_fast_orbit);
      double dr = (double)r - gt.r;
      double dg = (double)g - gt.g;
      double db = (double)b - gt.b;
      if (with_hud && x >= 15 && x < 41 && y >= 15 && y < 29) {
        hud_sum += (std::fabs(dr) + std::fabs(dg) + std::fabs(db)) / 3.0;
        hud_cnt++;
      }
      uint32_t xpad = ue5_fast_orbit ? 16u : 8u;
      if (x >= xpad && x + xpad < w && y >= 8 && y + 8 < h) {
        mse_sum += (dr * dr + dg * dg + db * db) / 3.0;
        mse_cnt++;
      }
    }
  }
  double mse = mse_cnt ? (mse_sum / (double)mse_cnt) : 1.0;
  m.psnr = mse <= 1e-12 ? 99.0 : 10.0 * std::log10(1.0 / mse);
  m.hud_mae = hud_cnt ? (hud_sum / (double)hud_cnt) : 0.0;
  return m;
}

static bool run_suite(id<MTLDevice> dev, id<MTL4Compiler> compiler, id<MTL4CommandQueue> queue,
                      id<MTLResidencySet> res, id<MTLSharedEvent> ev, uint64_t &evVal,
                      const char *label, MTLPixelFormat fmt, uint32_t w, uint32_t h,
                      unsigned mult, bool with_hud, unsigned frames_to_run,
                      bool ue5_fast_orbit = false) {
  int addCount = 0, removeCount = 0;
  DxmFgRuntime rt;
  std::string err;
  bool ok = rt.initialize(
      dev, compiler, w, h, fmt,
      [&](id<MTLAllocation> a) { [res addAllocation:a]; addCount++; },
      [&](id<MTLAllocation> a) { [res removeAllocation:a]; removeCount++; },
      err);
  if (!ok) {
    fprintf(stderr, "FAIL [%s]: initialize failed: %s\n", label, err.c_str());
    return false;
  }

  auto mkShared = [&](MTLPixelFormat pf, MTLTextureUsage usage) -> id<MTLTexture> {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:w height:h mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = usage;
    id<MTLTexture> t = [dev newTextureWithDescriptor:td];
    [res addAllocation:t];
    return t;
  };
  auto mkPrivOut = [&](MTLPixelFormat pf) -> id<MTLTexture> {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:w height:h mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> t = [dev newTextureWithDescriptor:td];
    [res addAllocation:t];
    return t;
  };

  id<MTLTexture> inColor = mkShared(fmt, MTLTextureUsageShaderRead);
  id<MTLTexture> inDepth = mkShared(MTLPixelFormatR32Float, MTLTextureUsageShaderRead);
  id<MTLTexture> inMotion = mkShared(MTLPixelFormatRG16Float, MTLTextureUsageShaderRead);
  id<MTLTexture> privOut[2] = {mkPrivOut(fmt), mkPrivOut(fmt)};
  id<MTLTexture> readOut[2] = {mkShared(fmt, MTLTextureUsageShaderRead), mkShared(fmt, MTLTextureUsageShaderRead)};
  [res commit];

  id<MTL4CommandAllocator> alloc = [dev newCommandAllocator];
  auto submit_and_wait = [&](id<MTL4CommandBuffer> cb) -> bool {
    [cb endCommandBuffer];
    id<MTL4CommandBuffer> cbs[1] = {cb};
    [queue commit:cbs count:1];
    const uint64_t sig = ++evVal;
    [queue signalEvent:ev value:sig];
    bool done = [ev waitUntilSignaledValue:sig timeoutMS:5000];
    [alloc reset];
    return done;
  };

  const unsigned phaseCount = mult - 1u;
  const double phases2[1] = {0.5};
  const double phases3[2] = {1.0 / 3.0, 2.0 / 3.0};
  const double *phases = (mult == 3) ? phases3 : phases2;

  bool passed = true;
  double worstPsnr = 1e9;
  double worstHudMae = 0.0;

  for (unsigned step = 0; step < frames_to_run; ++step) {
    const bool isPrime = (step == 0 || step == 3);
    const float t = (float)step;
    upload_frame(inColor, inDepth, inMotion, fmt, w, h, t, with_hud, ue5_fast_orbit);

    if (isPrime) {
      rt.reset_history();
    } else {
      rt.swap_history();
    }
    rt.set_frame_slot(step & 3u);

    anr::FrameExtras extras;
    DxmFgRuntime *rtPtr = &rt;
    extras.import = ^(id encoder) {
      auto ce = (id<MTL4ComputeCommandEncoder>)encoder;
      [ce copyFromTexture:inColor toTexture:rtPtr->current_color()];
      [ce copyFromTexture:inDepth toTexture:rtPtr->current_depth()];
    };
    if (!isPrime) {
      id<MTLTexture> p0 = privOut[0], p1 = privOut[1];
      id<MTLTexture> r0 = readOut[0], r1 = readOut[1];
      extras.retire = ^(id encoder) {
        auto ce = (id<MTL4ComputeCommandEncoder>)encoder;
        [ce copyFromTexture:p0 toTexture:r0];
        if (phaseCount > 1u) [ce copyFromTexture:p1 toTexture:r1];
      };
    }

    id<MTL4CommandBuffer> cb = [dev newCommandBuffer];
    [cb beginCommandBufferWithAllocator:alloc];
    ok = rt.encode_frame(cb, inMotion, 1.0f, 1.0f,  true,
                          with_hud,  0.004f,
                         isPrime ? nullptr : phases,
                         isPrime ? nullptr : privOut,
                         isPrime ? 0u : phaseCount,
                         err, extras);
    if (!ok) {
      fprintf(stderr, "FAIL [%s] step %u: encode_frame failed: %s\n", label, step, err.c_str());
      passed = false;
      break;
    }
    if (!submit_and_wait(cb)) {
      fprintf(stderr, "FAIL [%s] step %u: GPU timeout\n", label, step);
      passed = false;
      break;
    }

    if (!isPrime) {
      for (unsigned k = 0; k < phaseCount; ++k) {
        float t_gt = (float)(step - 1) + (float)phases[k];
        Metrics m = read_and_eval(readOut[k], fmt, w, h, t_gt, with_hud, ue5_fast_orbit);
        worstPsnr = std::min(worstPsnr, m.psnr);
        worstHudMae = std::max(worstHudMae, m.hud_mae);
        if (m.nonfinite != 0) {
          fprintf(stderr, "FAIL [%s] step %u phase %u: %u non-finite pixels\n", label, step, k, m.nonfinite);
          passed = false;
        }
        if (m.psnr < 30.0) {
          fprintf(stderr, "FAIL [%s] step %u phase %u: PSNR %.2f dB < 30.0 dB\n", label, step, k, m.psnr);
          passed = false;
        }
        if (with_hud && m.hud_mae > 0.01) {
          fprintf(stderr, "FAIL [%s] step %u phase %u: HUD MAE %.5f > 0.01\n", label, step, k, m.hud_mae);
          passed = false;
        }
      }
    }
  }

  [res removeAllocation:inColor];
  [res removeAllocation:inDepth];
  [res removeAllocation:inMotion];
  for (int k = 0; k < 2; ++k) {
    [res removeAllocation:privOut[k]];
    [res removeAllocation:readOut[k]];
  }
  rt.release();
  [res commit];

  if (addCount <= 0 || addCount != removeCount) {
    fprintf(stderr, "FAIL [%s]: residency mismatch add=%d remove=%d\n", label, addCount, removeCount);
    passed = false;
  }

  printf("%s [%s] %ux%u %ux: min_PSNR=%.2f dB%s (allocs=%d)\n",
         passed ? "PASS" : "FAIL", label, w, h, mult, worstPsnr,
         with_hud ? ([NSString stringWithFormat:@" max_HudMAE=%.5f", worstHudMae].UTF8String) : "",
         addCount);
  return passed;
}

static bool run_drs_and_scenecut_tests(id<MTLDevice> dev, id<MTL4Compiler> compiler, id<MTL4CommandQueue> queue,
                                       id<MTLResidencySet> res, id<MTLSharedEvent> ev, uint64_t &evVal) {
  const uint32_t W = 256, H = 160, MVW = 160, MVH = 100;
  int addCount = 0, removeCount = 0;
  DxmFgRuntime rt;
  std::string err;
  if (!rt.initialize(dev, compiler, W, H, MTLPixelFormatBGRA8Unorm,
                     [&](id<MTLAllocation> a) { [res addAllocation:a]; addCount++; },
                     [&](id<MTLAllocation> a) { [res removeAllocation:a]; removeCount++; }, err)) {
    fprintf(stderr, "FAIL [DRS_SceneCut]: initialize failed: %s\n", err.c_str());
    return false;
  }

  auto mkTex = [&](MTLPixelFormat pf, uint32_t tw, uint32_t th, MTLStorageMode sm, MTLTextureUsage u) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:tw height:th mipmapped:NO];
    td.storageMode = sm;
    td.usage = u;
    id<MTLTexture> t = [dev newTextureWithDescriptor:td];
    [res addAllocation:t];
    return t;
  };
  id<MTLTexture> inColor = mkTex(MTLPixelFormatBGRA8Unorm, W, H, MTLStorageModeShared, MTLTextureUsageShaderRead);
  id<MTLTexture> inDepth = mkTex(MTLPixelFormatR32Float, W, H, MTLStorageModeShared, MTLTextureUsageShaderRead);
  id<MTLTexture> inMotionDrs = mkTex(MTLPixelFormatRG16Float, MVW, MVH, MTLStorageModeShared, MTLTextureUsageShaderRead);
  id<MTLTexture> privOut = mkTex(MTLPixelFormatBGRA8Unorm, W, H, MTLStorageModePrivate, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
  id<MTLTexture> readOut = mkTex(MTLPixelFormatBGRA8Unorm, W, H, MTLStorageModeShared, MTLTextureUsageShaderRead);
  [res commit];

  id<MTL4CommandAllocator> alloc = [dev newCommandAllocator];
  auto submit = [&](id<MTL4CommandBuffer> cb) {
    [cb endCommandBuffer];
    id<MTL4CommandBuffer> cbs[1] = {cb};
    [queue commit:cbs count:1];
    const uint64_t sig = ++evVal;
    [queue signalEvent:ev value:sig];
    bool ok = [ev waitUntilSignaledValue:sig timeoutMS:5000];
    [alloc reset];
    return ok;
  };

  auto uploadDrs = [&](float t) {
    std::vector<uint8_t> cbuf((size_t)W * H * 4);
    std::vector<float> dbuf((size_t)W * H);
    for (uint32_t y = 0; y < H; ++y) {
      for (uint32_t x = 0; x < W; ++x) {
        SceneSample s = eval_scene((float)x, (float)y, t, false, W, H, false);
        size_t i = (size_t)y * W + x;
        cbuf[i * 4 + 0] = (uint8_t)std::lround(std::clamp(s.b, 0.0f, 1.0f) * 255.0f);
        cbuf[i * 4 + 1] = (uint8_t)std::lround(std::clamp(s.g, 0.0f, 1.0f) * 255.0f);
        cbuf[i * 4 + 2] = (uint8_t)std::lround(std::clamp(s.r, 0.0f, 1.0f) * 255.0f);
        cbuf[i * 4 + 3] = 255;
        dbuf[i] = s.depth;
      }
    }
    std::vector<uint16_t> mvbuf((size_t)MVW * MVH * 2);
    for (uint32_t y = 0; y < MVH; ++y) {
      for (uint32_t x = 0; x < MVW; ++x) {
        float fx = ((float)x + 0.5f) * (float)W / (float)MVW - 0.5f;
        float fy = ((float)y + 0.5f) * (float)H / (float)MVH - 0.5f;
        SceneSample s = eval_scene(fx, fy, t, false, W, H, false);
        size_t i = (size_t)y * MVW + x;
        mvbuf[i * 2 + 0] = f32_to_f16(s.mvx);
        mvbuf[i * 2 + 1] = f32_to_f16(s.mvy);
      }
    }
    [inColor replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:cbuf.data() bytesPerRow:W * 4];
    [inDepth replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:dbuf.data() bytesPerRow:W * 4];
    [inMotionDrs replaceRegion:MTLRegionMake2D(0, 0, MVW, MVH) mipmapLevel:0 withBytes:mvbuf.data() bytesPerRow:MVW * 4];
  };

  bool okAll = true;
  DxmFgRuntime *rtPtr = &rt;
  const double ph[1] = {0.5};
  id<MTLTexture> outs[1] = {privOut};

  for (int step = 0; step < 2; ++step) {
    uploadDrs((float)step);
    if (step == 0) rt.reset_history();
    else rt.swap_history();
    rt.set_frame_slot((unsigned)step);
    anr::FrameExtras ex;
    ex.import = ^(id encoder) {
      auto ce = (id<MTL4ComputeCommandEncoder>)encoder;
      [ce copyFromTexture:inColor toTexture:rtPtr->current_color()];
      [ce copyFromTexture:inDepth toTexture:rtPtr->current_depth()];
    };
    if (step == 1) {
      ex.retire = ^(id encoder) {
        [(id<MTL4ComputeCommandEncoder>)encoder copyFromTexture:privOut toTexture:readOut];
      };
    }
    id<MTL4CommandBuffer> cb = [dev newCommandBuffer];
    [cb beginCommandBufferWithAllocator:alloc];
    bool ok = rt.encode_frame(cb, inMotionDrs, 1.0f, 1.0f, true, false, 0.004f,
                              step == 0 ? nullptr : ph, step == 0 ? nullptr : outs, step == 0 ? 0u : 1u,
                              err, ex, MVW, MVH, true);
    if (!ok || !submit(cb)) { fprintf(stderr, "FAIL [DRS_DirectMotion]: step %d failed: %s\n", step, err.c_str()); okAll = false; }
  }
  Metrics mDrs = read_and_eval(readOut, MTLPixelFormatBGRA8Unorm, W, H, 0.5f, false, false);
  if (mDrs.nonfinite || mDrs.psnr < 30.0) {
    fprintf(stderr, "FAIL [DRS_DirectMotion]: PSNR=%.2f nonfinite=%u\n", mDrs.psnr, mDrs.nonfinite);
    okAll = false;
  } else {
    printf("PASS [DRS_DirectMotion_HalfMV] %ux%u (mv %ux%u) 2x: PSNR=%.2f dB\n", W, H, MVW, MVH, mDrs.psnr);
  }

  std::vector<uint8_t> dark((size_t)W * H * 4, 0), bright((size_t)W * H * 4, 240);
  for (size_t i = 0; i < (size_t)W * H; ++i) { dark[i * 4 + 3] = 255; bright[i * 4 + 3] = 255; }
  std::vector<float> flatD((size_t)W * H, 0.5f);
  std::vector<uint16_t> zeroMv((size_t)MVW * MVH * 2, 0);
  [inDepth replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:flatD.data() bytesPerRow:W * 4];
  [inMotionDrs replaceRegion:MTLRegionMake2D(0, 0, MVW, MVH) mipmapLevel:0 withBytes:zeroMv.data() bytesPerRow:MVW * 4];
  for (int step = 0; step < 2; ++step) {
    [inColor replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0
                 withBytes:(step == 0 ? dark.data() : bright.data()) bytesPerRow:W * 4];
    if (step == 0) rt.reset_history();
    else rt.swap_history();
    rt.set_frame_slot((unsigned)(step + 2));
    anr::FrameExtras ex;
    ex.import = ^(id encoder) {
      auto ce = (id<MTL4ComputeCommandEncoder>)encoder;
      [ce copyFromTexture:inColor toTexture:rtPtr->current_color()];
      [ce copyFromTexture:inDepth toTexture:rtPtr->current_depth()];
    };
    if (step == 1) {
      ex.retire = ^(id encoder) {
        [(id<MTL4ComputeCommandEncoder>)encoder copyFromTexture:privOut toTexture:readOut];
      };
    }
    id<MTL4CommandBuffer> cb = [dev newCommandBuffer];
    [cb beginCommandBufferWithAllocator:alloc];
    bool ok = rt.encode_frame(cb, inMotionDrs, 1.0f, 1.0f, true, false, 0.004f,
                              step == 0 ? nullptr : ph, step == 0 ? nullptr : outs, step == 0 ? 0u : 1u,
                              err, ex, MVW, MVH, true);
    if (!ok || !submit(cb)) { fprintf(stderr, "FAIL [GPU_SceneCut]: step %d failed: %s\n", step, err.c_str()); okAll = false; }
  }
  std::vector<uint8_t> cutOut((size_t)W * H * 4);
  [readOut getBytes:cutOut.data() bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
  int maxDiff = 0;
  for (size_t i = 0; i < (size_t)W * H; ++i) {
    maxDiff = std::max(maxDiff, std::abs((int)cutOut[i * 4 + 0] - 240));
    maxDiff = std::max(maxDiff, std::abs((int)cutOut[i * 4 + 1] - 240));
    maxDiff = std::max(maxDiff, std::abs((int)cutOut[i * 4 + 2] - 240));
  }
  if (maxDiff > 2) {
    fprintf(stderr, "FAIL [GPU_SceneCut_Guard]: expected clean snap to 240, maxDiff=%d\n", maxDiff);
    okAll = false;
  } else {
    printf("PASS [GPU_SceneCut_Guard] %ux%u: snapped cleanly (maxDiff=%d LSB)\n", W, H, maxDiff);
  }

  {

    double psnrBase = 0.0, psnrDetail = 0.0;
    for (int mode = 0; mode < 2; ++mode) {
      for (int step = 0; step < 2; ++step) {
        uploadDrs((float)step);
        if (step == 0) rt.reset_history();
        else rt.swap_history();
        rt.set_frame_slot((unsigned)step);
        anr::FrameExtras ex;
        ex.import = ^(id encoder) {
          auto ce = (id<MTL4ComputeCommandEncoder>)encoder;
          [ce copyFromTexture:inColor toTexture:rtPtr->current_color()];
          [ce copyFromTexture:inDepth toTexture:rtPtr->current_depth()];
        };
        if (step == 1) {
          ex.retire = ^(id encoder) {
            [(id<MTL4ComputeCommandEncoder>)encoder copyFromTexture:privOut toTexture:readOut];
          };
        }
        id<MTL4CommandBuffer> cb = [dev newCommandBuffer];
        [cb beginCommandBufferWithAllocator:alloc];
        bool ok = rt.encode_frame(cb, inMotionDrs, 1.0f, 1.0f, true, false, 0.004f,
                                  step == 0 ? nullptr : ph, step == 0 ? nullptr : outs, step == 0 ? 0u : 1u,
                                  err, ex, MVW, MVH, true, mode == 1);
        if (!ok || !submit(cb)) {
          fprintf(stderr, "FAIL [LaplacianDetailRestore]: mode %d step %d failed: %s\n", mode, step, err.c_str());
          okAll = false;
        }
      }
      Metrics mm = read_and_eval(readOut, MTLPixelFormatBGRA8Unorm, W, H, 0.5f, false, false);
      if (mm.nonfinite) okAll = false;
      if (mode == 0) psnrBase = mm.psnr;
      else psnrDetail = mm.psnr;
    }
    if (psnrDetail + 0.05 < psnrBase) {
      fprintf(stderr, "FAIL [LaplacianDetailRestore]: PSNR regressed %.2f -> %.2f dB\n", psnrBase, psnrDetail);
      okAll = false;
    } else {
      printf("PASS [LaplacianDetail_RealBlend] %ux%u 2x: PSNR %.2f -> %.2f dB (%+.2f dB)\n",
             W, H, psnrBase, psnrDetail, psnrDetail - psnrBase);
    }

    id<MTLTexture> uiBack = mkTex(MTLPixelFormatBGRA8Unorm, W, H, MTLStorageModeShared, MTLTextureUsageShaderRead);
    id<MTLTexture> hudLess = mkTex(MTLPixelFormatBGRA8Unorm, W, H, MTLStorageModeShared, MTLTextureUsageShaderRead);
    id<MTLBuffer> menuOut = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    [res addAllocation:menuOut];
    [res commit];

    auto fillUi = [&](float fracX, float fracY) {
      std::vector<uint8_t> clean((size_t)W * H * 4, 64);
      std::vector<uint8_t> back = clean;
      for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
          size_t i = (size_t)y * W + x;
          clean[i * 4 + 3] = back[i * 4 + 3] = 255;
          if ((float)x < (float)W * fracX && (float)y < (float)H * fracY) {
            back[i * 4 + 0] = 220;
            back[i * 4 + 1] = 190;
            back[i * 4 + 2] = 40;
          }
        }
      }
      [hudLess replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:clean.data() bytesPerRow:W * 4];
      [uiBack replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:back.data() bytesPerRow:W * 4];
    };

    auto runMenu = [&](unsigned slot) -> uint32_t {
      rt.set_frame_slot(slot);
      id<MTL4CommandBuffer> cb = [dev newCommandBuffer];
      [cb beginCommandBufferWithAllocator:alloc];
      std::string merr;
      if (!rt.encode_menu_detect(cb, uiBack, hudLess, 3.0f / 255.0f, menuOut, slot, merr) || !submit(cb)) {
        fprintf(stderr, "FAIL [GPU_MenuDetect]: %s\n", merr.c_str());
        okAll = false;
        return 0;
      }
      return ((const uint32_t *)menuOut.contents)[slot];
    };

    d3d12mtl::FgMenuHysteresis hyst;

    fillUi(0.40f, 0.40f);
    uint32_t tHud = runMenu(0);
    hyst.update(tHud);
    if (hyst.paused || tHud > 300u) {
      fprintf(stderr, "FAIL [GPU_MenuDetect_HUD]: tiles=%u paused=%d\n", tHud, (int)hyst.paused);
      okAll = false;
    }

    fillUi(1.0f, 1.0f);
    uint32_t tFull = runMenu(1);
    hyst.update(tFull);
    if (!hyst.paused || tFull <= 921u) {
      fprintf(stderr, "FAIL [GPU_MenuDetect_FullMenu]: tiles=%u paused=%d\n", tFull, (int)hyst.paused);
      okAll = false;
    }

    fillUi(1.0f, 0.85f);
    uint32_t tMid = runMenu(2);
    hyst.update(tMid);
    if (!hyst.paused || tMid <= 819u) {
      fprintf(stderr, "FAIL [GPU_MenuDetect_HysteresisHold]: tiles=%u paused=%d\n", tMid, (int)hyst.paused);
      okAll = false;
    }

    fillUi(0.40f, 0.40f);
    uint32_t tClose = runMenu(3);
    hyst.update(tClose);
    if (hyst.paused || tClose > 300u) {
      fprintf(stderr, "FAIL [GPU_MenuDetect_Resume]: tiles=%u paused=%d\n", tClose, (int)hyst.paused);
      okAll = false;
    } else {
      printf("PASS [GPU_MenuDetect_80_90_Hysteresis] %ux%u: HUD=%u/1024 -> Menu=%u/1024 (PAUSED) -> Hold=%u/1024 -> Close=%u/1024 (RESUMED)\n",
             W, H, tHud, tFull, tMid, tClose);
    }

    [res removeAllocation:uiBack];
    [res removeAllocation:hudLess];
    [res removeAllocation:menuOut];
  }

  for (id<MTLAllocation> a : std::vector<id<MTLAllocation>>{inColor, inDepth, inMotionDrs, privOut, readOut})
    [res removeAllocation:a];
  rt.release();
  [res commit];
  if (addCount <= 0 || addCount != removeCount) {
    fprintf(stderr, "FAIL [DRS_SceneCut]: residency mismatch add=%d remove=%d\n", addCount, removeCount);
    okAll = false;
  }
  return okAll;
}

}

int main() {
  @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) {
      fprintf(stderr, "FAIL: no Metal device\n");
      return 1;
    }
    NSError *err = nil;
    id<MTL4CommandQueue> queue = [dev newMTL4CommandQueue];
    MTL4CompilerDescriptor *cd = [MTL4CompilerDescriptor new];
    id<MTL4Compiler> compiler = [dev newCompilerWithDescriptor:cd error:&err];
    MTLResidencySetDescriptor *rsd = [MTLResidencySetDescriptor new];
    rsd.initialCapacity = 64;
    id<MTLResidencySet> res = [dev newResidencySetWithDescriptor:rsd error:&err];
    id<MTLSharedEvent> ev = [dev newSharedEvent];
    if (!queue || !compiler || !res || !ev) {
      fprintf(stderr, "FAIL: Metal 4 setup failed: %s\n", err ? err.localizedDescription.UTF8String : "unknown");
      return 1;
    }
    [queue addResidencySet:res];

    uint64_t evVal = 0;
    bool allOk = true;
    allOk &= run_suite(dev, compiler, queue, res, ev, evVal, "BGRA8_2x_HUD_4slot", MTLPixelFormatBGRA8Unorm, 256, 160, 2, true, 6);
    allOk &= run_suite(dev, compiler, queue, res, ev, evVal, "BGRA8_3x_HUD_4slot", MTLPixelFormatBGRA8Unorm, 256, 160, 3, true, 5);
    allOk &= run_suite(dev, compiler, queue, res, ev, evVal, "RGB10A2_2x_OddDim",  MTLPixelFormatRGB10A2Unorm, 131, 97, 2, false, 3);
    allOk &= run_suite(dev, compiler, queue, res, ev, evVal, "RGBA16F_3x_PQ",      MTLPixelFormatRGBA16Float, 192, 128, 3, true, 4);
    allOk &= run_suite(dev, compiler, queue, res, ev, evVal, "UE5_RevZ_FastPan220px_Orbit", MTLPixelFormatRGB10A2Unorm, 768, 160, 3, false, 3, true);
    allOk &= run_drs_and_scenecut_tests(dev, compiler, queue, res, ev, evVal);

    if (!allOk) return 1;
    printf("m4_dxm_fg: ALL SUITES PASSED\n");
    return 0;
  }
}
