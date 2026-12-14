// dxmfsr_eval <native.ppm> [scale=0.5] [frames=16] [panx=0] [pany=0]
// Offline A/B of DXM-FSR (dxmfsr.metal) against MetalFX's temporal scaler on a synthetic sequence made from one native
// frame: every frame is point-sampled at the low resolution with a Halton jitter, the scene panning by (panx, pany)
// OUTPUT pixels per frame (integers keep the ground truth exact). Motion (prev - cur) and a flat depth are given to both.
// Prints PSNR (sRGB 8-bit, central area) per frame for: single-frame Lanczos, MetalFX, DXM-FSR. OUT=<dir> dumps the last frames.
// build: clang++ -std=c++17 -O2 -fobjc-arc -framework Metal -framework MetalFX -framework Foundation dxmfsr_eval.mm -o dxmfsr_eval
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <algorithm>

static std::vector<uint8_t> ppm(const char *p, int &w, int &h) {
  FILE *f = fopen(p, "rb"); if (!f) { fprintf(stderr, "cannot open %s\n", p); exit(1); }
  fscanf(f, "P6 %d %d 255", &w, &h); fgetc(f);
  std::vector<uint8_t> d((size_t)w * h * 3); fread(d.data(), 1, d.size(), f); fclose(f); return d;
}
static float halton(int i, int b) { float f = 1, r = 0; while (i > 0) { f /= b; r += f * (i % b); i /= b; } return r; }
static float dec(float v) { return v <= .04045f ? v / 12.92f : powf((v + .055f) / 1.055f, 2.4f); }
static float enc(float v) { v = fminf(fmaxf(v, 0.f), 1.f); return v <= .0031308f ? v * 12.92f : 1.055f * powf(v, 1 / 2.4f) - .055f; }

struct Params { uint32_t rw, rh, W, H; float jx, jy, mvx, mvy, pre_exp; uint32_t flags; float max_n, gamma, depth_thr, pad0, pad1, pad2; };

int main(int argc, char **argv) { @autoreleasepool {
  if (argc < 2) { fprintf(stderr, "usage: dxmfsr_eval native.ppm [scale] [frames] [panx] [pany]\n"); return 1; }
  int W, H; auto src = ppm(argv[1], W, H);
  const float scale = argc > 2 ? atof(argv[2]) : 0.5f; const int frames = argc > 3 ? atoi(argv[3]) : 16;
  const int panx = argc > 4 ? atoi(argv[4]) : 0, pany = argc > 5 ? atoi(argv[5]) : 0;
  const int w = (int)lround(W * scale), h = (int)lround(H * scale);
  std::vector<float> lin((size_t)W * H * 3);                       // native frame in linear light
  for (size_t i = 0; i < lin.size(); i++) lin[i] = dec(src[i] / 255.f);
  auto native = [&](int x, int y, int c) { x = std::max(0, std::min(W - 1, x)); y = std::max(0, std::min(H - 1, y)); return lin[((size_t)y * W + x) * 3 + c]; };

  // Optional foreground layer: FG=vx,vy (output px/frame). A 520x340 patch of another part of the frame, nearer (depth 0.3),
  // moving over the panning background: tests per-layer motion, disocclusion and the pixels the patch uncovers.
  int fgx = 0, fgy = 0; const bool use_fg = getenv("FG") && sscanf(getenv("FG"), "%d,%d", &fgx, &fgy) == 2;
  const int FW = 520, FH = 340;
  auto fg_rect = [&](int k, int &x0, int &y0) { x0 = 300 + k * fgx; y0 = 200 + k * fgy; };
  auto in_fg = [&](int x, int y, int k) { if (!use_fg) return false; int x0, y0; fg_rect(k, x0, y0); return x >= x0 && x < x0 + FW && y >= y0 && y < y0 + FH; };
  // FADE=k: from frame k on the whole scene is 40 % darker (a lighting change with unchanged motion): tests ghosting / recovery of the history
  const int fade_k = getenv("FADE") ? atoi(getenv("FADE")) : -1;
  auto scene = [&](int x, int y, int k, int c) {
    const float lf = (fade_k >= 0 && k >= fade_k) ? 0.6f : 1.f;
    if (in_fg(x, y, k)) { int x0, y0; fg_rect(k, x0, y0); return lf * native(x - x0 + 900, y - y0 + 500, c); }
    return lf * native(x + k * panx, y + k * pany, c); };

  id<MTLDevice> dev = MTLCreateSystemDefaultDevice(); id<MTLCommandQueue> q = [dev newCommandQueue];
  NSString *srcPath = [NSString stringWithFormat:@"%s/dxmfsr.metal", [[[NSString stringWithUTF8String:__FILE__] stringByDeletingLastPathComponent] UTF8String]];
  NSError *err = nil; NSString *code = [NSString stringWithContentsOfFile:srcPath encoding:NSUTF8StringEncoding error:&err];
  if (!code) { fprintf(stderr, "cannot read %s\n", srcPath.UTF8String); return 1; }
  MTLCompileOptions *co = [MTLCompileOptions new];
  if (getenv("DEFS")) { NSMutableDictionary *m = [NSMutableDictionary new];
    for (NSString *t in [[NSString stringWithUTF8String:getenv("DEFS")] componentsSeparatedByString:@","]) m[t] = @"1"; co.preprocessorMacros = m; }
  id<MTLLibrary> lib = [dev newLibraryWithSource:code options:co error:&err];
  if (!lib) { fprintf(stderr, "compile: %s\n", err.localizedDescription.UTF8String); return 1; }
  auto pso = [&](NSString *n) { id<MTLComputePipelineState> p = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:n] error:&err];
    if (!p) { fprintf(stderr, "pso %s: %s\n", n.UTF8String, err.localizedDescription.UTF8String); exit(1); } return p; };
  id<MTLComputePipelineState> pso_prep = pso(@"dxmfsr_prep"), pso_acc = pso(@"dxmfsr_accum");

  auto tex = [&](MTLPixelFormat f, int tw, int th, MTLTextureUsage u) {
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:tw height:th mipmapped:NO];
    t.usage = u; t.storageMode = MTLStorageModeShared; return [dev newTextureWithDescriptor:t]; };
  const MTLTextureUsage RW = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  id<MTLTexture> color = tex(MTLPixelFormatRGBA16Float, w, h, RW), depth = tex(MTLPixelFormatR32Float, w, h, RW);
  id<MTLTexture> motion = tex(MTLPixelFormatRG16Float, w, h, RW);
  id<MTLTexture> dil[2] = {tex(MTLPixelFormatRGBA32Float, w, h, RW), tex(MTLPixelFormatRGBA32Float, w, h, RW)};
  id<MTLTexture> hist[2] = {tex(MTLPixelFormatRGBA16Float, W, H, RW), tex(MTLPixelFormatRGBA16Float, W, H, RW)};
  id<MTLTexture> out = tex(MTLPixelFormatRGBA16Float, W, H, RW), out1 = tex(MTLPixelFormatRGBA16Float, W, H, RW);
  id<MTLTexture> hist1[2] = {tex(MTLPixelFormatRGBA16Float, W, H, RW), tex(MTLPixelFormatRGBA16Float, W, H, RW)};

  // MetalFX reference
  MTLFXTemporalScalerDescriptor *d = [MTLFXTemporalScalerDescriptor new];
  d.colorTextureFormat = MTLPixelFormatRGBA16Float; d.depthTextureFormat = MTLPixelFormatR32Float;
  d.motionTextureFormat = MTLPixelFormatRG16Float; d.outputTextureFormat = MTLPixelFormatRGBA16Float;
  d.inputWidth = w; d.inputHeight = h; d.outputWidth = W; d.outputHeight = H; d.autoExposureEnabled = NO;
  id<MTLFXTemporalScaler> sc = [d newTemporalScalerWithDevice:dev];
  id<MTLTexture> mfx_out = tex(MTLPixelFormatRGBA16Float, W, H, sc.outputTextureUsage);
  id<MTLTexture> mfx_color = tex(MTLPixelFormatRGBA16Float, w, h, sc.colorTextureUsage | RW), mfx_depth = tex(MTLPixelFormatR32Float, w, h, sc.depthTextureUsage | RW);
  id<MTLTexture> mfx_motion = tex(MTLPixelFormatRG16Float, w, h, sc.motionTextureUsage | RW);
  id<MTLTexture> expo = tex(MTLPixelFormatR16Float, 1, 1, MTLTextureUsageShaderRead);
  { __fp16 one = 1; [expo replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:&one bytesPerRow:2]; }

  std::vector<float> dz((size_t)w * h, 0.5f);
  [depth replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:dz.data() bytesPerRow:w * 4];
  [mfx_depth replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:dz.data() bytesPerRow:w * 4];
  // motion (prev - cur) in render pixels: content at output pixel P in frame k sat at P + pan in frame k-1
  const float mvr_x = panx * (float)w / W, mvr_y = pany * (float)h / H;
  std::vector<__fp16> mv((size_t)w * h * 2); for (size_t i = 0; i < (size_t)w * h; i++) { mv[2 * i] = (__fp16)mvr_x; mv[2 * i + 1] = (__fp16)mvr_y; }
  [motion replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:mv.data() bytesPerRow:w * 4];
  [mfx_motion replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:mv.data() bytesPerRow:w * 4];

  const char *od = getenv("OUT");
  auto dump = [&](id<MTLTexture> t, const std::string &name) {
    if (!od) return; std::vector<__fp16> o((size_t)W * H * 4); [t getBytes:o.data() bytesPerRow:W * 8 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
    FILE *f = fopen((std::string(od) + "/" + name + ".ppm").c_str(), "wb"); fprintf(f, "P6\n%d %d\n255\n", W, H);
    for (size_t i = 0; i < (size_t)W * H; i++) for (int c = 0; c < 3; c++) fputc((int)lroundf(enc(o[i * 4 + c]) * 255), f); fclose(f); };
  const int margin = 24 + std::max(abs(panx), abs(pany)) * 2;
  auto psnr = [&](id<MTLTexture> t, int k, bool edge_only = false) {
    std::vector<__fp16> o((size_t)W * H * 4); [t getBytes:o.data() bytesPerRow:W * 8 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
    double se = 0; size_t n = 0; int x0, y0; fg_rect(k, x0, y0);
    for (int y = margin; y < H - margin; y++) for (int x = margin; x < W - margin; x++) {
      if (edge_only) { if (!use_fg) return 0.0; int dx = std::min(abs(x - x0), abs(x - (x0 + FW))), dy = std::min(abs(y - y0), abs(y - (y0 + FH)));
        bool nearx = (y >= y0 - 48 && y < y0 + FH + 48) && dx < 48, neary = (x >= x0 - 48 && x < x0 + FW + 48) && dy < 48; if (!(nearx || neary)) continue; }
      for (int c = 0; c < 3; c++) {
        float g = enc(scene(x, y, k, c)) * 255.f, v = roundf(enc(o[((size_t)y * W + x) * 4 + c]) * 255.f);
        se += (v - g) * (v - g); n++; } }
    return n ? 10 * log10(255.0 * 255.0 / (se / n)) : 0.0; };
  // frame-to-frame change of an output (mean |a - b| in 8-bit sRGB), the flicker of a static scene
  std::vector<uint8_t> prev_a, prev_b;
  auto flicker = [&](id<MTLTexture> t, std::vector<uint8_t> &prev) {
    std::vector<__fp16> o((size_t)W * H * 4); [t getBytes:o.data() bytesPerRow:W * 8 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
    std::vector<uint8_t> cur((size_t)W * H); for (size_t i = 0; i < cur.size(); i++) cur[i] = (uint8_t)lroundf(enc(0.25f * o[i * 4] + 0.5f * o[i * 4 + 1] + 0.25f * o[i * 4 + 2]) * 255.f);
    double s = 0; if (!prev.empty()) for (size_t i = 0; i < cur.size(); i++) s += abs((int)cur[i] - (int)prev[i]); prev = cur; return prev.empty() ? 0.0 : s / cur.size(); };

  const float noise = getenv("NOISE") ? atof(getenv("NOISE")) : 0.f; uint32_t seed = 1234567u;
  const float max_n = getenv("MAXN") ? atof(getenv("MAXN")) : 16.f, gamma = getenv("GAMMA") ? atof(getenv("GAMMA")) : 2.5f;
  const float dthr = getenv("DTHR") ? atof(getenv("DTHR")) : 0.1f;
  const float eps = getenv("EPS") ? atof(getenv("EPS")) : 0.01f;
  const float ks = getenv("KS") ? atof(getenv("KS")) : 4.f;
  printf("%dx%d -> %dx%d, %d frames, pan (%d,%d) px/frame, noise %.2f, max_n %.0f gamma %.2f\n", w, h, W, H, frames, panx, pany, noise, max_n, gamma);
  printf("frame | Lanczos 1-frame | MetalFX | DXM-FSR | edge band MFX / DXM | flicker MFX / DXM\n");
  const float expand = getenv("EXPAND") ? atof(getenv("EXPAND")) : 0.5f;
  const char *vd = getenv("VIDEO"); const int vx = getenv("VX") ? atoi(getenv("VX")) : 400, vy = getenv("VY") ? atoi(getenv("VY")) : 30,
      vw = getenv("VW") ? atoi(getenv("VW")) : 640, vh = getenv("VH") ? atoi(getenv("VH")) : 1000;
  FILE *vstats = vd ? fopen((std::string(vd) + "/stats.txt").c_str(), "w") : nullptr;
  std::vector<__fp16> lo((size_t)w * h * 4);
  int cur = 0; std::vector<double> gd, gm;
  for (int k = 0; k < frames; k++) {
    const float jx = halton(k % 16 + 1, 2) - .5f, jy = halton(k % 16 + 1, 3) - .5f;
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
      int sx = (int)floorf((x + .5f + jx) * W / w), sy = (int)floorf((y + .5f + jy) * H / h);
      bool f = in_fg(sx, sy, k);
      float nz = 1.f; if (noise > 0) { seed = seed * 1664525u + 1013904223u; nz = 1.f + noise * ((seed >> 8) * (2.f / 16777216.f) - 1.f); }
      for (int c = 0; c < 3; c++) lo[((size_t)y * w + x) * 4 + c] = (__fp16)(scene(sx, sy, k, c) * nz);
      lo[((size_t)y * w + x) * 4 + 3] = (__fp16)1.f;
      dz[(size_t)y * w + x] = f ? 0.3f : 0.5f;
      mv[((size_t)y * w + x) * 2] = (__fp16)(f ? -fgx * (float)w / W : mvr_x); mv[((size_t)y * w + x) * 2 + 1] = (__fp16)(f ? -fgy * (float)h / H : mvr_y); }
    for (id<MTLTexture> t : {depth, mfx_depth}) [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:dz.data() bytesPerRow:w * 4];
    for (id<MTLTexture> t : {motion, mfx_motion}) [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:mv.data() bytesPerRow:w * 4];
    [color replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:lo.data() bytesPerRow:w * 8];
    [mfx_color replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:lo.data() bytesPerRow:w * 8];

    Params p = {(uint32_t)w, (uint32_t)h, (uint32_t)W, (uint32_t)H, jx, jy, 1.f, 1.f, 1.f, (uint32_t)(k == 0 ? 1 : 0), max_n, gamma, dthr, ks, eps, expand};
    double last_gpu = 0;
    auto run = [&](id<MTLTexture> o, id<MTLTexture> hin, id<MTLTexture> hout, Params pp) {
      id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
      [ce setComputePipelineState:pso_prep]; [ce setTexture:depth atIndex:0]; [ce setTexture:motion atIndex:1]; [ce setTexture:dil[cur] atIndex:2];
      [ce setBytes:&pp length:sizeof(pp) atIndex:0];
      [ce dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
      if (getenv("SKIPACC")) { [ce endEncoding]; [cb commit]; [cb waitUntilCompleted]; last_gpu = (cb.GPUEndTime - cb.GPUStartTime) * 1000; return; }
      [ce setComputePipelineState:pso_acc]; [ce setTexture:color atIndex:0]; [ce setTexture:dil[cur] atIndex:1]; [ce setTexture:dil[cur ^ 1] atIndex:2];
      [ce setTexture:hin atIndex:3]; [ce setTexture:hout atIndex:4]; [ce setTexture:o atIndex:5]; [ce setBytes:&pp length:sizeof(pp) atIndex:0];
      [ce dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
      [ce endEncoding]; [cb commit]; [cb waitUntilCompleted]; last_gpu = (cb.GPUEndTime - cb.GPUStartTime) * 1000;
      if (cb.error) { fprintf(stderr, "GPU error: %s\n", cb.error.localizedDescription.UTF8String); exit(1); } };
    Params p1 = p; p1.flags |= 4;                                  // single frame: no history
    run(out1, hist1[cur], hist1[cur ^ 1], p1);
    run(out, hist[cur], hist[cur ^ 1], p); if (k > 3) gd.push_back(last_gpu);
    cur ^= 1;

    sc.colorTexture = mfx_color; sc.depthTexture = mfx_depth; sc.motionTexture = mfx_motion; sc.outputTexture = mfx_out; sc.exposureTexture = expo;
    sc.jitterOffsetX = -jx; sc.jitterOffsetY = -jy; sc.motionVectorScaleX = 1; sc.motionVectorScaleY = 1;
    sc.inputContentWidth = w; sc.inputContentHeight = h; sc.reset = k == 0; sc.preExposure = 1;
    { id<MTLCommandBuffer> cb = [q commandBuffer]; [sc encodeToCommandBuffer:cb]; [cb commit]; [cb waitUntilCompleted]; if (k > 3) gm.push_back((cb.GPUEndTime - cb.GPUStartTime) * 1000); }
    const double ps_l = psnr(out1, k), ps_m = psnr(mfx_out, k), ps_d = psnr(out, k);
    printf("%5d | %15.2f | %7.2f | %7.2f | %6.2f / %6.2f | %5.2f / %5.2f\n", k, ps_l, ps_m, ps_d,
           psnr(mfx_out, k, true), psnr(out, k, true), flicker(mfx_out, prev_a), flicker(out, prev_b));
    if (vd) {   // VIDEO=<dir> VX=<crop x> VY=<crop y> VW VH: per-frame crops of the three results + the raw low-res frame
      auto crop = [&](id<MTLTexture> t, const char *name) {
        std::vector<__fp16> o((size_t)W * H * 4); [t getBytes:o.data() bytesPerRow:W * 8 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        char fn[512]; snprintf(fn, sizeof fn, "%s/%s_%04d.ppm", vd, name, k); FILE *f = fopen(fn, "wb"); fprintf(f, "P6\n%d %d\n255\n", vw, vh);
        for (int y = vy; y < vy + vh; y++) for (int x = vx; x < vx + vw; x++) for (int c = 0; c < 3; c++) fputc((int)lroundf(enc(o[((size_t)y * W + x) * 4 + c]) * 255), f); fclose(f); };
      crop(mfx_out, "mfx"); crop(out, "dxm");
      char fn[512]; snprintf(fn, sizeof fn, "%s/low_%04d.ppm", vd, k); FILE *f = fopen(fn, "wb"); fprintf(f, "P6\n%d %d\n255\n", w, h);
      for (size_t i = 0; i < (size_t)w * h; i++) for (int c = 0; c < 3; c++) fputc((int)lroundf(enc(lo[i * 4 + c]) * 255), f); fclose(f);
      fprintf(vstats, "%d %.2f %.2f %.2f %.4f %.4f\n", k, ps_l, ps_m, ps_d, jx, jy); fflush(vstats); }
    if (k == frames - 1) { std::sort(gd.begin(), gd.end()); std::sort(gm.begin(), gm.end()); printf("GPU ms/frame median (prep + accumulate): DXM-FSR %.3f   MetalFX %.3f\n", gd.empty() ? 0 : gd[gd.size() / 2], gm.empty() ? 0 : gm[gm.size() / 2]); dump(out1, "lanczos1"); dump(mfx_out, "metalfx"); dump(out, "dxmfsr"); }
  }
  if (getenv("BENCH")) {   // back-to-back GPU timing on the last frame's inputs, one command buffer each (warm clocks)
    const int N = atoi(getenv("BENCH")); Params pp = {(uint32_t)w, (uint32_t)h, (uint32_t)W, (uint32_t)H, 0.1f, -0.2f, 1.f, 1.f, 1.f, 0u, max_n, gamma, dthr, ks, eps, expand};
    for (int rep = 0; rep < 3; rep++) {
      id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
      for (int i = 0; i < N; i++) {
        [ce setComputePipelineState:pso_prep]; [ce setTexture:depth atIndex:0]; [ce setTexture:motion atIndex:1]; [ce setTexture:dil[0] atIndex:2]; [ce setBytes:&pp length:sizeof(pp) atIndex:0];
        [ce dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [ce setComputePipelineState:pso_acc]; [ce setTexture:color atIndex:0]; [ce setTexture:dil[0] atIndex:1]; [ce setTexture:dil[1] atIndex:2];
        [ce setTexture:hist[i & 1] atIndex:3]; [ce setTexture:hist[(i & 1) ^ 1] atIndex:4]; [ce setTexture:out atIndex:5]; [ce setBytes:&pp length:sizeof(pp) atIndex:0];
        [ce dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
      }
      [ce endEncoding]; [cb commit]; [cb waitUntilCompleted]; double t_d = (cb.GPUEndTime - cb.GPUStartTime) * 1000 / N;
      id<MTLCommandBuffer> cb2 = [q commandBuffer];
      for (int i = 0; i < N; i++) [sc encodeToCommandBuffer:cb2];
      [cb2 commit]; [cb2 waitUntilCompleted]; double t_m = (cb2.GPUEndTime - cb2.GPUStartTime) * 1000 / N;
      printf("BENCH x%d: DXM-FSR %.3f ms   MetalFX %.3f ms\n", N, t_d, t_m);
    }
  }
} return 0; }
