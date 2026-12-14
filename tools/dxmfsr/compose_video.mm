// compose_video <frames dir from dxmfsr_eval VIDEO=...> <frames> <dxm ms> <mfx ms> | ffmpeg -f image2pipe -vcodec ppm -r 30 -i - out.mp4
// Three panels (game render x2 nearest | MetalFX | DXM-FSR) with a HUD per panel; writes 1920x1080 P6 frames to stdout.
// Numbers on screen: render/output size, jitter and PSNR vs the native frame are read from the run (stats.txt), the GPU
// times are the back-to-back bench figures given on the command line. Nothing here is a game measurement.
#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

static const int CW = 1920, CH = 1080, PW = 640, PH = 1000, TOP = 40;

static CGImageRef load_ppm(const std::string &path, int &w, int &h) {
  FILE *f = fopen(path.c_str(), "rb"); if (!f) return nullptr;
  int mx; if (fscanf(f, "P6 %d %d %d", &w, &h, &mx) != 3) { fclose(f); return nullptr; } fgetc(f);
  std::vector<uint8_t> rgb((size_t)w * h * 3); if (fread(rgb.data(), 1, rgb.size(), f) != rgb.size()) { fclose(f); return nullptr; } fclose(f);
  NSMutableData *d = [NSMutableData dataWithLength:(size_t)w * h * 4]; uint8_t *p = (uint8_t *)d.mutableBytes;
  for (size_t i = 0; i < (size_t)w * h; i++) { p[4 * i] = rgb[3 * i]; p[4 * i + 1] = rgb[3 * i + 1]; p[4 * i + 2] = rgb[3 * i + 2]; p[4 * i + 3] = 255; }
  CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGDataProviderRef dp = CGDataProviderCreateWithCFData((__bridge CFDataRef)d);
  CGImageRef img = CGImageCreate(w, h, 8, 32, (size_t)w * 4, cs, kCGImageAlphaNoneSkipLast | kCGBitmapByteOrderDefault, dp, nullptr, false, kCGRenderingIntentDefault);
  CGDataProviderRelease(dp); CGColorSpaceRelease(cs); return img;
}

static void text(CGContextRef c, const std::string &s, float x, float ytop, float size, CGFloat r, CGFloat g, CGFloat b, bool bold = false) {
  CTFontRef font = CTFontCreateWithName(bold ? CFSTR("Menlo-Bold") : CFSTR("Menlo"), size, nullptr);
  CGColorRef col = CGColorCreateGenericRGB(r, g, b, 1);
  NSDictionary *at = @{(__bridge id)kCTFontAttributeName: (__bridge id)font, (__bridge id)kCTForegroundColorAttributeName: (__bridge id)col};
  NSAttributedString *as = [[NSAttributedString alloc] initWithString:[NSString stringWithUTF8String:s.c_str()] attributes:at];
  CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)as);
  CGContextSetTextPosition(c, x, CH - ytop - size); CTLineDraw(line, c);
  CFRelease(line); CGColorRelease(col); CFRelease(font);
}

int main(int argc, char **argv) { @autoreleasepool {
  if (argc < 5) { fprintf(stderr, "usage: compose_video <dir> <frames> <dxm ms> <mfx ms>\n"); return 1; }
  const std::string dir = argv[1]; const int N = atoi(argv[2]); const double dxm_ms = atof(argv[3]), mfx_ms = atof(argv[4]);
  struct St { double pl, pm, pd, jx, jy; }; std::vector<St> st(N);
  { FILE *f = fopen((dir + "/stats.txt").c_str(), "r"); int k; double a, b, c, jx, jy; while (f && fscanf(f, "%d %lf %lf %lf %lf %lf", &k, &a, &b, &c, &jx, &jy) == 6) if (k < N) st[k] = {a, b, c, jx, jy}; if (f) fclose(f); }
  CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  std::vector<uint8_t> buf((size_t)CW * CH * 4), rgb((size_t)CW * CH * 3);
  for (int k = 0; k < N; k++) {
    char fn[64];
    snprintf(fn, sizeof fn, "/low_%04d.ppm", k); int lw, lh; CGImageRef low = load_ppm(dir + fn, lw, lh);
    snprintf(fn, sizeof fn, "/mfx_%04d.ppm", k); int mw, mh; CGImageRef mfx = load_ppm(dir + fn, mw, mh);
    snprintf(fn, sizeof fn, "/dxm_%04d.ppm", k); int dw, dh; CGImageRef dxm = load_ppm(dir + fn, dw, dh);
    if (!low || !mfx || !dxm) { fprintf(stderr, "missing frame %d\n", k); return 1; }
    CGContextRef c = CGBitmapContextCreate(buf.data(), CW, CH, 8, (size_t)CW * 4, cs, kCGImageAlphaNoneSkipLast | kCGBitmapByteOrderDefault);
    CGContextSetRGBFillColor(c, 0.04, 0.04, 0.05, 1); CGContextFillRect(c, CGRectMake(0, 0, CW, CH));
    CGContextSetInterpolationQuality(c, kCGInterpolationNone);
    // panel 0: low-res frame, the same window (crop of the 2x nearest image) at VX/VY = 400/30 output px = 200/15 render px
    { CGImageRef crop = CGImageCreateWithImageInRect(low, CGRectMake(200, 15, PW / 2, PH / 2)); CGContextDrawImage(c, CGRectMake(0, CH - TOP - PH, PW, PH), crop); CGImageRelease(crop); }
    CGContextDrawImage(c, CGRectMake(PW, CH - TOP - PH, PW, PH), mfx);
    CGContextDrawImage(c, CGRectMake(2 * PW, CH - TOP - PH, PW, PH), dxm);
    text(c, "DXM-FSR demo  |  Expedition 33 frame, synthetic camera pan 2 px/frame, 864x559 -> 1728x1117  |  Apple M1 Pro (offline, not a game run)", 10, 12, 13, 0.85, 0.85, 0.9);
    const char *titles[3] = {"GAME RENDER (what the engine draws)", "MetalFX temporal (Apple)", "DXM-FSR (own FP16 shader)"};
    for (int p = 0; p < 3; p++) {
      CGContextSetRGBFillColor(c, 0, 0, 0, 0.62); CGContextFillRect(c, CGRectMake(p * PW + 8, CH - TOP - 8 - 118, 372, 118));
      char l[4][96]; double ps = p == 0 ? st[k].pl : p == 1 ? st[k].pm : st[k].pd;
      if (p == 0) { snprintf(l[0], 96, "Render  864x559 (50%%)"); snprintf(l[1], 96, "Jitter  %+.2f %+.2f px", st[k].jx, st[k].jy); snprintf(l[2], 96, "Frame   %d/%d, 1 sample/px", k + 1, N); }
      else { snprintf(l[0], 96, "Output  1728x1117"); snprintf(l[1], 96, "Upscale %.2f ms GPU (bench)", p == 1 ? mfx_ms : dxm_ms); snprintf(l[2], 96, "Frame   %d/%d, history %s", k + 1, N, k < 16 ? "filling" : "full"); }
      snprintf(l[3], 96, "PSNR vs native  %.2f dB", ps);
      text(c, titles[p], p * PW + 16, TOP + 14, 14, 1, 0.85, 0.2, true);
      for (int i = 0; i < 4; i++) text(c, l[i], p * PW + 16, TOP + 34 + i * 18, 13, i == 3 ? 0.4 : 0.92, i == 3 ? 1.0 : 0.92, i == 3 ? 0.5 : 0.92, i == 3);
    }
    for (size_t i = 0; i < (size_t)CW * CH; i++) { rgb[3 * i] = buf[4 * i]; rgb[3 * i + 1] = buf[4 * i + 1]; rgb[3 * i + 2] = buf[4 * i + 2]; }
    printf("P6\n%d %d\n255\n", CW, CH); fwrite(rgb.data(), 1, rgb.size(), stdout);
    CGContextRelease(c); CGImageRelease(low); CGImageRelease(mfx); CGImageRelease(dxm);
  }
  return 0; } }
