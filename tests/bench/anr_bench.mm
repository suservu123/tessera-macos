#include "../../src/backend/anr_runtime.hpp"
#import <Metal/Metal.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

static void pack(uint32_t w, uint32_t h, float jx, float jy, bool valid, uint8_t out[204]) {
  memset(out, 0, 204);
  const float v[] = {0.1f, 1000.f, 0.1f, 1000.f, 1.f, 1.f, jx, jy};
  memcpy(out, v, sizeof(v));
  const uint32_t flags = 128u | (valid ? 256u : 0u);
  memcpy(out + 32, &flags, 4);
  const uint32_t sizes[] = {w, h, w, h, 0, 0, 0, 0, 0, 0};
  memcpy(out + 36, sizes, sizeof(sizes));
  const float cam[] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
  memcpy(out + 76, cam, sizeof(cam));
}

int main(int argc, char **argv) {
  @autoreleasepool {
    const unsigned phases = argc > 1 ? atoi(argv[1]) : 2, frames = argc > 2 ? atoi(argv[2]) : 60;
    const char *dump = argc > 3 && argv[3][0] ? argv[3] : nullptr;
    const unsigned W = argc > 4 ? atoi(argv[4]) : 1728, H = argc > 5 ? atoi(argv[5]) : 1117;
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    id<MTL4CommandQueue> q = [dev newMTL4CommandQueue];
    id<MTL4CommandAllocator> alloc = [dev newCommandAllocator];
    id<MTLSharedEvent> ev = [dev newSharedEvent];
    const char *dir = getenv("FSR4_ANR_RUNTIME");
    std::string rdir = dir ? dir : std::string(getenv("HOME")) + "/projects/protium-release/anr_runtime_v20";
    anr::Runtime rt(dev, rdir);
    std::string err;
    if (!rt.initialize(err, W, H, anr::Encoding::SRGB8, anr::PhaseMode::ThreeX)) { fprintf(stderr, "init: %s\n", err.c_str()); return 1; }
    auto tex = [&](MTLPixelFormat f, MTLTextureUsage u) {
      MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:W height:H mipmapped:NO];
      d.usage = u | MTLTextureUsageShaderRead; d.storageMode = MTLStorageModeShared;
      return [dev newTextureWithDescriptor:d];
    };
    id<MTLTexture> color[2] = {tex(MTLPixelFormatRGBA8Unorm, 0), tex(MTLPixelFormatRGBA8Unorm, 0)};
    id<MTLTexture> depth = tex(MTLPixelFormatR32Float, 0), motion = tex(MTLPixelFormatRG16Float, 0);
    id<MTLTexture> out[2] = {tex(MTLPixelFormatRGBA8Unorm, MTLTextureUsageShaderWrite), tex(MTLPixelFormatRGBA8Unorm, MTLTextureUsageShaderWrite)};
    std::vector<float> dp(W * H, 0.5f);
    [depth replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:dp.data() bytesPerRow:W * 4];
    std::vector<uint16_t> mv(W * H * 2);
    const uint16_t m3 = 0xC200;
    for (size_t i = 0; i < mv.size(); i += 2) { mv[i] = m3; mv[i + 1] = 0; }
    [motion replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:mv.data() bytesPerRow:W * 4];
    std::vector<uint8_t> px(W * H * 4);
    auto fill = [&](id<MTLTexture> t, int shift) {
      for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < W; x++) {
          int u = (int)x - shift;
          uint8_t *p = &px[(y * W + x) * 4];
          p[0] = (uint8_t)(128 + 100 * sin(u * 0.05) * cos(y * 0.03));
          p[1] = (uint8_t)(((u / 24 + y / 24) & 1) ? 200 : 40);
          p[2] = (uint8_t)((u * 3 + y) & 255);
          p[3] = 255;
        }
      [t replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:px.data() bytesPerRow:W * 4];
    };
    uint64_t val = 0;
    auto run = [&](unsigned f, bool timed) -> double {
      fill(color[f & 1], (int)(3 * f));
      [alloc reset];
      id<MTL4CommandBuffer> cb = [dev newCommandBuffer];
      [cb beginCommandBufferWithAllocator:alloc];
      uint8_t frame[204];
      pack(W, H, (f & 1) ? 0.25f : -0.25f, (f & 2) ? 0.25f : -0.25f, f > 0, frame);
      rt.set_frame_slot(f & 3);
      double ph[2] = {phases == 1 ? 0.5 : 1.0 / 3.0, 2.0 / 3.0};
      id<MTLTexture> outs[2] = {out[0], out[1]};
      std::string e;

      static const unsigned rep = getenv("ANR_REPEAT") ? std::max(1, atoi(getenv("ANR_REPEAT"))) : 1;
      const unsigned reps = timed ? rep : 1;
      bool ok = f == 0 ? (rt.reset_history(cb, true, e) && rt.encode_frame(cb, color[f & 1], depth, motion, frame, 204, nullptr, nullptr, 0, e))
                       : rt.encode_frame(cb, color[f & 1], depth, motion, frame, 204, ph, outs, phases, e);
      for (unsigned r = 1; ok && f > 0 && r < reps; r++)
        ok = rt.encode_frame(cb, color[f & 1], depth, motion, frame, 204, ph, outs, phases, e);
      [cb endCommandBuffer];
      if (!ok) { fprintf(stderr, "encode: %s\n", e.c_str()); exit(1); }
      id<MTL4CommandBuffer> cbs[] = {cb};
      MTL4CommitOptions *opt = [MTL4CommitOptions new];
      __block CFTimeInterval gs = 0, ge = 0;
      [opt addFeedbackHandler:^(id<MTL4CommitFeedback> fb) { gs = fb.GPUStartTime; ge = fb.GPUEndTime; }];
      [q commit:cbs count:1 options:opt];
      [q signalEvent:ev value:++val];
      [ev waitUntilSignaledValue:val timeoutMS:5000];
      for (int i = 0; i < 200 && ge == 0; i++) usleep(1000);
      rt.swap_history();
      return (ge - gs) * 1000.0 / reps;
    };
    for (unsigned f = 0; f < 5; f++) run(f, false);

    if (const char *pe = getenv("ANR_PROFILE")) {
      const unsigned n = std::max(1, atoi(pe));
      MTL4CounterHeapDescriptor *hd = [MTL4CounterHeapDescriptor new];
      hd.type = MTL4CounterHeapTypeTimestamp;
      hd.count = 1024;
      NSError *herr = nil;
      id<MTL4CounterHeap> heap = [dev newCounterHeapWithDescriptor:hd error:&herr];
      const double freq = (double)[dev queryTimestampFrequency];
      std::map<std::string, std::pair<double, unsigned>> per;
      double total = 0;
      for (unsigned f = 0; f < n; f++) {
        fill(color[f & 1], (int)(3 * f));
        [alloc reset];
        id<MTL4CommandBuffer> cb = [dev newCommandBuffer];
        [cb beginCommandBufferWithAllocator:alloc];
        uint8_t frame[204];
        pack(W, H, 0, 0, true, frame);
        std::vector<anr::StageProfile> st;
        std::string e;
        bool ok = rt.profile_pair(cb, heap, 0, color[f & 1], depth, motion, frame, 204, st, e);
        const unsigned np = (unsigned)st.size();
        for (unsigned k = 0; ok && k < phases; k++) {
          std::vector<anr::StageProfile> s2;
          ok = rt.profile_interpolation(cb, heap, (unsigned)st.size() * 2, phases == 1 ? 0.5 : (k ? 2.0 / 3.0 : 1.0 / 3.0), out[k], s2, e);
          for (auto &x : s2) { x.label = "phase " + x.label; st.push_back(x); }
        }
        (void)np;
        [cb endCommandBuffer];
        if (!ok) { fprintf(stderr, "profile: %s\n", e.c_str()); return 1; }
        id<MTL4CommandBuffer> cbs[] = {cb};
        [q commit:cbs count:1];
        [q signalEvent:ev value:++val];
        [ev waitUntilSignaledValue:val timeoutMS:5000];
        rt.swap_history();
        NSData *d = [heap resolveCounterRange:NSMakeRange(0, st.size() * 2)];
        const uint64_t *ts = (const uint64_t *)d.bytes;
        for (size_t i = 0; i < st.size(); i++) {
          if (!ts[2 * i] || ts[2 * i + 1] < ts[2 * i]) continue;
          const double ms = (ts[2 * i + 1] - ts[2 * i]) / freq * 1000.0;
          auto &a = per[st[i].kernel + " (" + st[i].label + ")"];
          a.first += ms; a.second++;
          total += ms;
        }
      }
      std::vector<std::pair<double, std::string>> v;
      for (auto &kv : per) v.push_back({kv.second.first / n, kv.first});
      std::sort(v.rbegin(), v.rend());
      printf("ANR %ux %ux%u per real frame: %.2f ms in %zu stages\n", phases + 1, W, H, total / n, v.size());
      for (auto &x : v) printf("  %6.3f ms  %s\n", x.first, x.second.c_str());
      return 0;
    }
    std::vector<double> t;
    for (unsigned f = 5; f < 5 + frames; f++) t.push_back(run(f, true));
    std::sort(t.begin(), t.end());
    printf("ANR %ux, %ux%u: GPU per real frame median %.2f ms, p10 %.2f, p90 %.2f (%u frames)\n", phases + 1, W, H,
           t[t.size() / 2], t[t.size() / 10], t[t.size() * 9 / 10], frames);

    if (const char *ab = getenv("ANR_AB_DUMP")) {
      for (unsigned i = 0; id<MTLBuffer> b = rt.diagnostic_buffer(i); i++) {
        char fn[512]; snprintf(fn, sizeof fn, "%s/buf%03u.bin", ab, i);
        if (FILE *fp = fopen(fn, "wb")) { fwrite(b.contents, 1, b.length, fp); fclose(fp); }
      }
      std::vector<uint8_t> o(W * H * 4);
      [out[0] getBytes:o.data() bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
      char fn[512]; snprintf(fn, sizeof fn, "%s/out0.bin", ab);
      if (FILE *fp = fopen(fn, "wb")) { fwrite(o.data(), 1, o.size(), fp); fclose(fp); }
    }
    if (dump) {
      std::vector<uint8_t> o(W * H * 4);
      [out[0] getBytes:o.data() bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
      FILE *fp = fopen(dump, "wb");
      fprintf(fp, "P6\n%u %u\n255\n", W, H);
      for (size_t i = 0; i < (size_t)W * H; i++) fwrite(&o[i * 4], 1, 3, fp);
      fclose(fp);
    }
  }
  return 0;
}
