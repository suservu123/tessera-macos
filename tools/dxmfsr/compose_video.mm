// compose_video <frames dir> <n frames>: 3 panels (game render x2 nearest | MetalFX | DXM-FSR) + HUD text, PPM frames on stdout.
// Frames come from dxmfsr_eval with VIDEO=<dir> (crop VX,VY 640x1000 of the 1728x1117 output; low-res frames full size).
#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>
#include <vector>
#include <string>
static std::vector<uint8_t> ppm(const std::string &f, int &w, int &h) {
  FILE *fp = fopen(f.c_str(), "rb"); if (!fp) { fprintf(stderr, "missing %s\n", f.c_str()); exit(1); }
  int mx; fscanf(fp, "P6 %d %d %d", &w, &h, &mx); fgetc(fp); std::vector<uint8_t> d((size_t)w * h * 3); fread(d.data(), 1, d.size(), fp); fclose(fp); return d; }
static void text(CGContextRef c, const char *s, float x, float y, float sz, CGFloat r, CGFloat g, CGFloat b) {
  CTFontRef font = CTFontCreateWithName(CFSTR("Menlo-Bold"), sz, NULL);
  CGColorRef col = CGColorCreateGenericRGB(r, g, b, 1);
  CFStringRef str = CFStringCreateWithCString(NULL, s, kCFStringEncodingUTF8);
  CFStringRef keys[] = {kCTFontAttributeName, kCTForegroundColorAttributeName}; CFTypeRef vals[] = {font, col};
  CFDictionaryRef at = CFDictionaryCreate(NULL, (const void **)keys, (const void **)vals, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFAttributedStringRef as = CFAttributedStringCreate(NULL, str, at); CTLineRef line = CTLineCreateWithAttributedString(as);
  CGContextSetTextPosition(c, x, y); CTLineDraw(line, c); CFRelease(line); CFRelease(as); CFRelease(at); CFRelease(str); CGColorRelease(col); CFRelease(font); }
int main(int argc, char **argv) {
  std::string dir = argv[1]; int N = atoi(argv[2]); const int CW = 1920, CH = 1080, PW = 640, PH = 1000, PY = 40, LX = 200, LY = 15;
  std::vector<double> sl(N), sm(N), sd(N); { FILE *f = fopen((dir + "/stats.txt").c_str(), "r"); for (int i = 0; i < N; i++) { int k; float jx, jy; fscanf(f, "%d %lf %lf %lf %f %f", &k, &sl[i], &sm[i], &sd[i], &jx, &jy); } fclose(f); }
  CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB(); std::vector<uint8_t> px((size_t)CW * CH * 4); std::vector<uint8_t> rgb((size_t)CW * CH * 3);
  for (int k = 0; k < N; k++) {
    CGContextRef c = CGBitmapContextCreate(px.data(), CW, CH, 8, CW * 4, cs, kCGImageAlphaPremultipliedLast);
    CGContextSetRGBFillColor(c, 0.05, 0.05, 0.07, 1); CGContextFillRect(c, CGRectMake(0, 0, CW, CH));
    char nm[600]; int w, h;
    std::vector<uint8_t> low = ppm(dir + "/low_" + [[NSString stringWithFormat:@"%04d", k] UTF8String] + ".ppm", w, h);
    std::vector<uint8_t> mfx = ppm(dir + "/mfx_" + [[NSString stringWithFormat:@"%04d", k] UTF8String] + ".ppm", w, h);
    std::vector<uint8_t> dxm = ppm(dir + "/dxm_" + [[NSString stringWithFormat:@"%04d", k] UTF8String] + ".ppm", w, h);
    for (int y = 0; y < PH; y++) for (int p = 0; p < 3; p++) for (int x = 0; x < PW; x++) {
      const uint8_t *src; int sx = x, sy = y; 
      size_t o = ((size_t)(CH - 1 - (PY + y)) * CW + p * (PW + 0) + x) * 4; (void)o;
      uint8_t *d = &px[((size_t)(PY + y) * CW + p * PW + x) * 4]; // y flipped below by drawing text in flipped coords
      int v[3];
      if (p == 0) { int lw = 864; const uint8_t *l = &low[((size_t)(LY + y / 2) * lw + LX + x / 2) * 3]; v[0] = l[0]; v[1] = l[1]; v[2] = l[2]; }
      else { const uint8_t *s = (p == 1 ? mfx.data() : dxm.data()) + ((size_t)y * PW + x) * 3; v[0] = s[0]; v[1] = s[1]; v[2] = s[2]; }
      d[0] = v[0]; d[1] = v[1]; d[2] = v[2]; d[3] = 255; (void)src; (void)sx; (void)sy; }
    // flip context so text coordinates are top-left based
    CGContextTranslateCTM(c, 0, CH); CGContextScaleCTM(c, 1, -1);
    // text drawn flipped needs a text matrix flip
    CGContextSetTextMatrix(c, CGAffineTransformMakeScale(1, -1));
    const char *title[3] = {"GAME RENDER  864x559", "MetalFX temporal  -> 1728x1117", "DXM-FSR (own FP16) -> 1728x1117"};
    const double ps[3] = {sl[k], sm[k], sd[k]}; const char *ms[3] = {"-", "2.40 ms", "1.93 ms"};
    for (int p = 0; p < 3; p++) {
      CGContextSetRGBFillColor(c, 0, 0, 0, 0.62); CGContextFillRect(c, CGRectMake(p * PW + 8, PY + 8, 420, 92));
      text(c, title[p], p * PW + 16, PY + 30, 15, 1, 1, 1);
      snprintf(nm, sizeof nm, "PSNR vs native  %.2f dB", ps[p]); text(c, nm, p * PW + 16, PY + 54, 15, 0.45, 1, 0.55);
      snprintf(nm, sizeof nm, p == 0 ? "single frame, nearest x2" : "upscaler GPU %s (M1 Pro bench)", ms[p]); text(c, nm, p * PW + 16, PY + 78, 13, 0.8, 0.85, 1);
    }
    snprintf(nm, sizeof nm, "Offline demo: E33 frame, synthetic camera pan 2 px/frame, scale 0.5 (864x559 -> 1728x1117), Halton jitter.   frame %d/%d", k + 1, N);
    text(c, nm, 16, CH - 14, 14, 0.8, 0.8, 0.8); text(c, "DXM-FSR", 16, 28, 18, 1, 0.8, 0.3);
    text(c, "Game | MetalFX | DXM-FSR   (HUD values: PSNR live per frame; GPU ms measured back-to-back, not per frame)", 130, 28, 14, 0.8, 0.8, 0.8);
    for (size_t i = 0; i < (size_t)CW * CH; i++) { rgb[i * 3] = px[i * 4]; rgb[i * 3 + 1] = px[i * 4 + 1]; rgb[i * 3 + 2] = px[i * 4 + 2]; }
    CGContextRelease(c); printf("P6\n%d %d\n255\n", CW, CH); fwrite(rgb.data(), 1, rgb.size(), stdout);
  }
}
