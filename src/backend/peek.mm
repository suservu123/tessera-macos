#import <Metal/Metal.h>
#include "backend.hpp"
#include "diag_capture.hpp"
#include "pso_qos.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unistd.h>
#include <thread>
#include <vector>

namespace d3d12mtl::backend {

std::atomic<bool> peek_active{false};
std::atomic<bool> nan_scan_active{false};

namespace {

struct PeekEntry {
  Queue *q; uint64_t done_at; uint32_t seq;
  id<MTLBuffer> buf; MTLPixelFormat fmt; uint32_t w, h, bpr, full_w, full_h;
  std::string names;
};

std::mutex &peek_lock = *new std::mutex;
std::vector<PeekEntry> &peek_entries = *new std::vector<PeekEntry>;
uint64_t peek_bytes = 0;
uint32_t peek_seq = 0;
std::string &peek_filter = *new std::string;
std::string &peek_override_dir = *new std::string;
std::string &peek_override_tag = *new std::string;
bool peek_override_png = false;
std::string &nan_override_dir = *new std::string;

uint64_t peek_budget() {
  static const uint64_t mb = getenv("D3D12MTL_PEEK_MB") ? strtoull(getenv("D3D12MTL_PEEK_MB"), nullptr, 10) : 1536;
  return mb << 20;
}

const char *peek_dir() {
  static const char *d = getenv("D3D12MTL_PEEK_DIR");
  return d;
}

float h2f(uint16_t h) { __fp16 v; memcpy(&v, &h, 2); return (float)v; }
float f11(uint32_t v, int mbits) {
  uint32_t m = v & ((1u << mbits) - 1), e = v >> mbits;
  if (e == 31) return m ? NAN : INFINITY;
  if (e == 0) return ldexpf((float)m, -14 - mbits);
  return ldexpf(1.0f + (float)m / (1 << mbits), (int)e - 15);
}

int peek_texel(MTLPixelFormat f, const uint8_t *p, float *o) {
  switch (f) {
  case MTLPixelFormatRGBA16Float: for (int i = 0; i < 4; i++) o[i] = h2f(((const uint16_t *)p)[i]); return 4;
  case MTLPixelFormatRG16Float: for (int i = 0; i < 2; i++) o[i] = h2f(((const uint16_t *)p)[i]); return 2;
  case MTLPixelFormatR16Float: o[0] = h2f(*(const uint16_t *)p); return 1;
  case MTLPixelFormatRGBA32Float: memcpy(o, p, 16); return 4;
  case MTLPixelFormatRG32Float: memcpy(o, p, 8); return 2;
  case MTLPixelFormatR32Float: case MTLPixelFormatDepth32Float: memcpy(o, p, 4); return 1;
  case MTLPixelFormatRG11B10Float: {
    uint32_t v; memcpy(&v, p, 4);
    o[0] = f11(v & 0x7ff, 6); o[1] = f11((v >> 11) & 0x7ff, 6); o[2] = f11(v >> 22, 5); return 3;
  }
  case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatRGBA8Unorm_sRGB:
    for (int i = 0; i < 4; i++) o[i] = p[i] / 255.0f; return 4;
  case MTLPixelFormatBGRA8Unorm: case MTLPixelFormatBGRA8Unorm_sRGB:
    o[0] = p[2] / 255.0f; o[1] = p[1] / 255.0f; o[2] = p[0] / 255.0f; o[3] = p[3] / 255.0f; return 4;
  case MTLPixelFormatRGB10A2Unorm: {
    uint32_t v; memcpy(&v, p, 4);
    o[0] = (v & 1023) / 1023.0f; o[1] = ((v >> 10) & 1023) / 1023.0f; o[2] = ((v >> 20) & 1023) / 1023.0f; return 3;
  }
  case MTLPixelFormatR8Unorm: case MTLPixelFormatA8Unorm: o[0] = p[0] / 255.0f; return 1;
  case MTLPixelFormatR16Unorm: case MTLPixelFormatDepth16Unorm: o[0] = *(const uint16_t *)p / 65535.0f; return 1;
  case MTLPixelFormatR8Uint: o[0] = (float)p[0]; return 1;
  case MTLPixelFormatRG8Unorm: o[0] = p[0] / 255.0f; o[1] = p[1] / 255.0f; return 2;
  case MTLPixelFormatR32Uint: { uint32_t v; memcpy(&v, p, 4); o[0] = (float)v; return 1; }
  default: return 0;
  }
}

}

bool peek_wanted(const std::string &names, uint32_t width) {
  static const char *env = getenv("D3D12MTL_PEEK_ONLY");
  const char *only = !peek_filter.empty() ? peek_filter.c_str() : env;
  if (!only) return true;
  for (const char *p = only; *p;) {
    const char *e = strchr(p, '|');
    std::string tok(p, e ? (size_t)(e - p) : strlen(p));
    unsigned lo = 0, hi = 0;
    if (sscanf(tok.c_str(), "@w=%u-%u", &lo, &hi) == 2) {
      if (!width || (width >= lo && width <= hi)) return true;
    } else if (tok == "@full" ? width >= 1400 : (!tok.empty() && names.find(tok) != std::string::npos))
      return true;
    if (!e) break;
    p = e + 1;
  }
  return false;
}

uint32_t peek_bpp(MTLPixelFormat f) {
  switch (f) {
  case MTLPixelFormatRGBA32Float: return 16;
  case MTLPixelFormatRGBA16Float: case MTLPixelFormatRG32Float: return 8;
  case MTLPixelFormatR8Unorm: case MTLPixelFormatA8Unorm: case MTLPixelFormatR8Uint: return 1;
  case MTLPixelFormatRG8Unorm: case MTLPixelFormatR16Float: case MTLPixelFormatR16Unorm: case MTLPixelFormatDepth16Unorm: return 2;
  case MTLPixelFormatRG16Float: case MTLPixelFormatR32Float: case MTLPixelFormatDepth32Float: case MTLPixelFormatRG11B10Float:
  case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatRGBA8Unorm_sRGB: case MTLPixelFormatBGRA8Unorm:
  case MTLPixelFormatBGRA8Unorm_sRGB: case MTLPixelFormatRGB10A2Unorm: case MTLPixelFormatR32Uint: return 4;
  default: return 0;
  }
}

bool peek_reserve_bytes(uint64_t bytes) {
  std::lock_guard<std::mutex> g(peek_lock);
  if (peek_bytes + bytes > peek_budget()) return false;
  peek_bytes += bytes;
  return true;
}

void peek_push(Queue *q, uint64_t done_at, id<MTLBuffer> buf, MTLPixelFormat fmt,
               uint32_t w, uint32_t h, uint32_t bpr, uint32_t full_w, uint32_t full_h, std::string names) {
  std::lock_guard<std::mutex> g(peek_lock);
  peek_entries.push_back({q, done_at, peek_seq++, buf, fmt, w, h, bpr, full_w, full_h, std::move(names)});
}

void peek_arm_dir(const std::string &dir, const std::string &tag, bool write_png) {
  std::lock_guard<std::mutex> g(peek_lock);
  peek_override_dir = dir;
  peek_override_tag = tag;
  peek_override_png = write_png;
  peek_filter.clear();
  peek_seq = 0;
  peek_active = true;
}

void peek_present() {
  nan_scan_present(false);
  const char *env_dir = peek_dir();
  std::string cur_dir;
  std::string cur_tag;
  bool cur_png = false;
  {
    std::lock_guard<std::mutex> g(peek_lock);
    if (!peek_override_dir.empty()) {
      cur_dir = peek_override_dir;
      cur_tag = peek_override_tag;
      cur_png = peek_override_png;
    } else if (env_dir && *env_dir) {
      cur_dir = env_dir;
    }
  }
  if (cur_dir.empty()) return;

  static bool finishing = false;
  static int tries = 0;
  if (peek_active.exchange(false)) { finishing = true; tries = 0; }
  if (finishing) {
    bool ready = true;
    {
      std::lock_guard<std::mutex> g(peek_lock);
      for (const PeekEntry &e : peek_entries)
        if (e.done_at > __atomic_load_n(&e.q->submits, __ATOMIC_RELAXED)) { ready = false; break; }
    }
    if (!ready && ++tries < 120) return;
    finishing = false;
    std::vector<PeekEntry> list;
    {
      std::lock_guard<std::mutex> g(peek_lock);
      list.swap(peek_entries);
      peek_bytes = 0;
      if (!peek_override_dir.empty()) {
        cur_dir = peek_override_dir;
        cur_tag = peek_override_tag;
        cur_png = peek_override_png;
        peek_override_dir.clear();
        peek_override_tag.clear();
        peek_override_png = false;
      }
    }

    static int frames = 0;
    const int frame = ++frames;
    std::thread([list = std::move(list), dir = cur_dir, tag = cur_tag, use_png = cur_png, frame]() mutable {
      pso_qos_pin_ecore("tessera.peek_io");
      @autoreleasepool {
        std::string logpath = tag.empty() ? (dir + "/peek" + std::to_string(frame) + ".txt")
                                          : (dir + "/passes_" + tag + ".txt");
        FILE *log = fopen(logpath.c_str(), "w");
        for (PeekEntry &e : list) {
          if (e.done_at > __atomic_load_n(&e.q->submits, __ATOMIC_RELAXED) ||
              ![e.q->timeline waitUntilSignaledValue:e.done_at timeoutMS:2000]) {
            e.q->device->remove(e.buf);
            continue;
          }
          const uint8_t *base = (const uint8_t *)e.buf.contents;
          if (e.fmt == MTLPixelFormatInvalid) {
            const uint64_t *u = (const uint64_t *)base;
            const float *f = (const float *)base;
            if (log)
              fprintf(log, "%4u %s: tables %#llx %#llx ids %#llx %#llx | t0 %gx%g centre %g %g %g quarter %g %g %g | u0 %gx%g centre %g %g %g\n",
                      e.seq, e.names.c_str(), (unsigned long long)u[0], (unsigned long long)u[1], (unsigned long long)u[2],
                      (unsigned long long)u[3], f[8], f[9], f[10], f[11], f[12], f[13], f[14], f[15], f[16], f[17], f[18], f[19], f[20]);
            e.q->device->remove(e.buf);
            continue;
          }
          uint32_t bpp = peek_bpp(e.fmt);
          double sum[4] = {0, 0, 0, 0}; float mx = -INFINITY; uint64_t nan = 0, inf = 0, n = 0; int ch = 0;
          for (uint32_t y = 0; y < e.h; y++)
            for (uint32_t x = 0; x < e.w; x++) {
              float o[4] = {0, 0, 0, 0};
              ch = peek_texel(e.fmt, base + (size_t)y * e.bpr + (size_t)x * bpp, o);
              for (int i = 0; i < ch; i++) {
                if (std::isnan(o[i])) { nan++; continue; }
                if (std::isinf(o[i])) { inf++; continue; }
                sum[i] += o[i]; mx = std::max(mx, o[i]);
              }
              n++;
            }
          if (log)
            fprintf(log, "%4u fmt %3lu %ux%u (crop %ux%u): nan %llu inf %llu mean %.4g %.4g %.4g %.4g max %.4g | %s\n", e.seq,
                    (unsigned long)e.fmt, e.full_w, e.full_h, e.w, e.h, (unsigned long long)nan, (unsigned long long)inf,
                    n ? sum[0] / n : 0, n ? sum[1] / n : 0, n ? sum[2] / n : 0, n ? sum[3] / n : 0, mx, e.names.c_str());
          static const uint32_t min_w = getenv("D3D12MTL_PEEK_MINW") ? (uint32_t)atoi(getenv("D3D12MTL_PEEK_MINW")) : 640;
          const uint32_t eff_min_w = use_png ? 256u : min_w;
          if (e.full_w >= eff_min_w && ch >= 1) {
            const uint32_t k = e.full_w < 640 ? 1 : 4, tw = std::max<uint32_t>(1, e.w / k), th = std::max<uint32_t>(1, e.h / k);
            if (use_png) {
              char fn[64];
              snprintf(fn, sizeof(fn), "/pass_%03u.png", e.seq);
              std::vector<uint8_t> rgba((size_t)tw * th * 4u);
              for (uint32_t y = 0; y < th; y++)
                for (uint32_t x = 0; x < tw; x++) {
                  float o[4] = {0, 0, 0, 0};
                  peek_texel(e.fmt, base + (size_t)(y * k) * e.bpr + (size_t)(x * k) * bpp, o);
                  uint8_t *px = rgba.data() + ((size_t)y * tw + x) * 4u;
                  px[3] = 255;
                  for (int i = 0; i < 3; i++) {
                    float v = ch == 1 ? o[0] : o[i];
                    if (std::isnan(v)) { px[0] = 255; px[1] = 0; px[2] = 255; break; }
                    v = v < 0 ? 0 : v / (1 + v) * 2;
                    px[i] = (uint8_t)std::min(255.0f, v * 255);
                  }
                }
              diag_write_png_rgba8(dir + fn, rgba.data(), tw, th, tw * 4u);
            } else {
              std::string path = dir + "/f" + std::to_string(frame) + "_" + std::to_string(e.seq) + ".ppm";
              if (FILE *f = fopen(path.c_str(), "wb")) {
                fprintf(f, "P6\n%u %u\n255\n", tw, th);
                for (uint32_t y = 0; y < th; y++)
                  for (uint32_t x = 0; x < tw; x++) {
                    float o[4] = {0, 0, 0, 0};
                    peek_texel(e.fmt, base + (size_t)(y * k) * e.bpr + (size_t)(x * k) * bpp, o);
                    uint8_t px[3];
                    for (int i = 0; i < 3; i++) {
                      float v = ch == 1 ? o[0] : o[i];
                      if (std::isnan(v)) { px[0] = 255; px[1] = 0; px[2] = 255; break; }
                      v = v < 0 ? 0 : v / (1 + v) * 2;
                      px[i] = (uint8_t)std::min(255.0f, v * 255);
                    }
                    fwrite(px, 1, 3, f);
                  }
                fclose(f);
              }
            }

            if (!use_png && e.fmt == MTLPixelFormatR32Float)
              if (FILE *f = fopen((dir + "/f" + std::to_string(frame) + "_" + std::to_string(e.seq) + "_" +
                                   std::to_string(e.w) + "x" + std::to_string(e.h) + "_" + std::to_string(e.bpr) + ".f32").c_str(), "wb")) {
                fwrite(base, 1, (size_t)e.bpr * e.h, f);
                fclose(f);
              }
          }
          e.q->device->remove(e.buf);
        }
        if (log) fclose(log);
        BLOG("peek: frame %d logged %zu render passes to %s", frame, list.size(), logpath.c_str());
      }
    }).detach();
  }
  if (env_dir && *env_dir) {
    std::string trig = std::string(env_dir) + "/trigger";
    if (access(trig.c_str(), F_OK) == 0) {
      peek_filter.clear();
      if (FILE *f = fopen(trig.c_str(), "r")) {
        char buf[512] = {0};
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        while (n && (buf[n - 1] == '\n' || buf[n - 1] == ' ')) buf[--n] = 0;
        peek_filter = buf;
      }
      unlink(trig.c_str());
      peek_seq = 0;
      peek_active = true;
    }
  }
}

namespace {

constexpr uint32_t kNanMaxSlots = 4096;

struct NanSlot {
  uint32_t nan_cnt;
  uint32_t inf_cnt;
  uint32_t spike_cnt;
  uint32_t max_bits;
  uint32_t first_xy;
  uint32_t pad[3];
};
static_assert(sizeof(NanSlot) == 32);

struct NanParams {
  uint32_t width;
  uint32_t height;
  uint32_t level;
  uint32_t channels;
  float spike_thresh;
  uint32_t slot_idx;
  uint32_t pad[2];
};

struct NanEntry {
  id<MTLSharedEvent> timeline = nil;
  uint64_t done_at = 0;
  uint32_t seq = 0;
  uint32_t slot = 0;
  MTLPixelFormat fmt = MTLPixelFormatInvalid;
  uint32_t w = 0, h = 0;
  id<MTLBuffer> buf = nil;
  std::string names;
};

struct NanDeviceRes {
  id<MTLDevice> mtl = nil;
  id<MTLComputePipelineState> pso = nil;
  id<MTL4ArgumentTable> args = nil;
  id<MTLBuffer> buf = nil;
  bool failed = false;
};

std::mutex &nan_lock = *new std::mutex;
std::vector<NanEntry> &nan_entries = *new std::vector<NanEntry>;
std::unordered_map<const void *, NanDeviceRes> &nan_dev_res = *new std::unordered_map<const void *, NanDeviceRes>;
uint32_t nan_seq = 0;
uint32_t nan_slot_cursor = 0;
uint64_t nan_present_count = 0;
bool nan_auto_armed = false;
bool nan_finishing = false;
int nan_finish_tries = 0;
int nan_report_frame = 0;

NSString *const kNanScanSource = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct NanSlot {\n"
"  atomic_uint nan_cnt;\n"
"  atomic_uint inf_cnt;\n"
"  atomic_uint spike_cnt;\n"
"  atomic_uint max_bits;\n"
"  atomic_uint first_xy;\n"
"  uint pad[3];\n"
"};\n"
"struct NanParams {\n"
"  uint width, height, level, channels;\n"
"  float spike_thresh;\n"
"  uint slot_idx, pad0, pad1;\n"
"};\n"
"kernel void nan_scan_2d(texture2d<float, access::read> tex [[texture(0)]],\n"
"                        device NanSlot *slots [[buffer(0)]],\n"
"                        constant NanParams &p [[buffer(1)]],\n"
"                        uint2 gid [[thread_position_in_grid]],\n"
"                        uint tid [[thread_index_in_threadgroup]]) {\n"
"  threadgroup atomic_uint tg_nan, tg_inf, tg_spike, tg_max, tg_xy;\n"
"  if (tid == 0) {\n"
"    atomic_store_explicit(&tg_nan, 0u, memory_order_relaxed);\n"
"    atomic_store_explicit(&tg_inf, 0u, memory_order_relaxed);\n"
"    atomic_store_explicit(&tg_spike, 0u, memory_order_relaxed);\n"
"    atomic_store_explicit(&tg_max, 0u, memory_order_relaxed);\n"
"    atomic_store_explicit(&tg_xy, 0xffffffffu, memory_order_relaxed);\n"
"  }\n"
"  threadgroup_barrier(mem_flags::mem_threadgroup);\n"
"  if (gid.x < p.width && gid.y < p.height) {\n"
"    float4 c = tex.read(gid, p.level);\n"
"    uint ln = 0, li = 0, ls = 0;\n"
"    float lm = 0.0f;\n"
"    for (uint ch = 0; ch < p.channels; ch++) {\n"
"      float v = c[ch];\n"
"      uint bits = as_type<uint>(v);\n"
"      uint abits = bits & 0x7fffffffu;\n"
"      if ((abits & 0x7f800000u) == 0x7f800000u) {\n"
"        if (abits & 0x007fffffu) ln++; else li++;\n"
"      } else {\n"
"        float av = as_type<float>(abits);\n"
"        if (av > lm) lm = av;\n"
"        if (av > p.spike_thresh) ls++;\n"
"      }\n"
"    }\n"
"    if (ln) atomic_fetch_add_explicit(&tg_nan, ln, memory_order_relaxed);\n"
"    if (li) atomic_fetch_add_explicit(&tg_inf, li, memory_order_relaxed);\n"
"    if (ls) atomic_fetch_add_explicit(&tg_spike, ls, memory_order_relaxed);\n"
"    if (lm > 0.0f) atomic_fetch_max_explicit(&tg_max, as_type<uint>(lm), memory_order_relaxed);\n"
"    if (ln || li || ls) {\n"
"      uint xy = ((gid.y & 0xffffu) << 16) | (gid.x & 0xffffu);\n"
"      atomic_fetch_min_explicit(&tg_xy, xy, memory_order_relaxed);\n"
"    }\n"
"  }\n"
"  threadgroup_barrier(mem_flags::mem_threadgroup);\n"
"  if (tid == 0) {\n"
"    device NanSlot &dst = slots[p.slot_idx];\n"
"    uint n = atomic_load_explicit(&tg_nan, memory_order_relaxed);\n"
"    uint i = atomic_load_explicit(&tg_inf, memory_order_relaxed);\n"
"    uint s = atomic_load_explicit(&tg_spike, memory_order_relaxed);\n"
"    uint m = atomic_load_explicit(&tg_max, memory_order_relaxed);\n"
"    uint xy = atomic_load_explicit(&tg_xy, memory_order_relaxed);\n"
"    if (n) atomic_fetch_add_explicit(&dst.nan_cnt, n, memory_order_relaxed);\n"
"    if (i) atomic_fetch_add_explicit(&dst.inf_cnt, i, memory_order_relaxed);\n"
"    if (s) atomic_fetch_add_explicit(&dst.spike_cnt, s, memory_order_relaxed);\n"
"    if (m) atomic_fetch_max_explicit(&dst.max_bits, m, memory_order_relaxed);\n"
"    if (xy != 0xffffffffu) atomic_fetch_min_explicit(&dst.first_xy, xy, memory_order_relaxed);\n"
"  }\n"
"}\n";

uint32_t nan_format_channels(MTLPixelFormat f) {
  switch (f) {
  case MTLPixelFormatRGBA16Float:
  case MTLPixelFormatRGBA32Float: return 4;
  case MTLPixelFormatRG11B10Float: return 3;
  case MTLPixelFormatRG16Float:
  case MTLPixelFormatRG32Float: return 2;
  case MTLPixelFormatR16Float:
  case MTLPixelFormatR32Float: return 1;
  default: return 0;
  }
}

bool nan_scan_env_on() {
  const char *e = getenv("D3D12MTL_NAN_SCAN");
  return e && e[0] != '0';
}

uint64_t nan_scan_target_frame() {
  const char *e = getenv("D3D12MTL_NAN_SCAN_FRAME");
  return (e && *e) ? strtoull(e, nullptr, 10) : 10ull;
}

float nan_spike_threshold() {
  const char *e = getenv("D3D12MTL_NAN_SPIKE");
  return (e && *e) ? std::max(1.0f, (float)atof(e)) : 500.0f;
}

NanDeviceRes *nan_ensure_device(Device *d) {
  const void *key = (__bridge const void *)d->mtl;
  auto &r = nan_dev_res[key];
  if (r.pso || r.failed) return r.pso ? &r : nullptr;
  r.mtl = d->mtl;
  NSError *err = nil;
  MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
  ld.source = kNanScanSource;
  ld.name = @"nan_scan_2d";
  MTLCompileOptions *opts = [MTLCompileOptions new];
  opts.mathMode = MTLMathModeSafe;
  ld.options = opts;
  id<MTLLibrary> lib = [d->compiler newLibraryWithDescriptor:ld error:&err];
  if (!lib) {
    BERR("nan_scan: library compile failed: %s", err ? err.localizedDescription.UTF8String : "unknown");
    r.failed = true;
    return nullptr;
  }
  MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
  fd.library = lib;
  fd.name = @"nan_scan_2d";
  MTL4ComputePipelineDescriptor *cpd = [MTL4ComputePipelineDescriptor new];
  cpd.computeFunctionDescriptor = fd;
  r.pso = [d->compiler newComputePipelineStateWithDescriptor:cpd compilerTaskOptions:nil error:&err];
  if (!r.pso) {
    BERR("nan_scan: pipeline compile failed: %s", err ? err.localizedDescription.UTF8String : "unknown");
    r.failed = true;
    return nullptr;
  }
  MTL4ArgumentTableDescriptor *ad = [MTL4ArgumentTableDescriptor new];
  ad.maxBufferBindCount = 2;
  ad.maxTextureBindCount = 1;
  r.args = [d->mtl newArgumentTableWithDescriptor:ad error:&err];
  if (!r.args) {
    BERR("nan_scan: argument table failed: %s", err ? err.localizedDescription.UTF8String : "unknown");
    r.pso = nil;
    r.failed = true;
    return nullptr;
  }
  r.buf = [d->mtl newBufferWithLength:(NSUInteger)kNanMaxSlots * sizeof(NanSlot)
                              options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
  if (!r.buf) {
    r.pso = nil;
    r.args = nil;
    r.failed = true;
    return nullptr;
  }
  d->add(r.buf);
  return &r;
}

void nan_report_entries(std::vector<NanEntry> list, const char *dir, int frame) {
  @autoreleasepool {
    std::string logpath;
    FILE *log = nullptr;
    if (dir && *dir) {
      logpath = std::string(dir) + "/nan_scan" + std::to_string(frame) + ".txt";
      log = fopen(logpath.c_str(), "w");
    }
    bool found_first = false;
    uint32_t bad_passes = 0;
    for (NanEntry &e : list) {
      if (!e.timeline || ![e.timeline waitUntilSignaledValue:e.done_at timeoutMS:2000])
        continue;
      const auto *slots = static_cast<const NanSlot *>(e.buf.contents);
      const NanSlot s = slots[e.slot];
      float mx = 0.0f;
      memcpy(&mx, &s.max_bits, 4);
      const uint32_t fx = s.first_xy & 0xffffu;
      const uint32_t fy = s.first_xy >> 16;
      const bool bad = (s.nan_cnt > 0 || s.inf_cnt > 0 || s.spike_cnt > 0);
      if (bad) {
        bad_passes++;
        if (!found_first) {
          found_first = true;
          BERR("nan_scan FIRST anomaly pass #%u fmt %lu %ux%u: nan=%u inf=%u spike=%u max=%.4g first=(%u,%u) | %s",
               e.seq, (unsigned long)e.fmt, e.w, e.h, s.nan_cnt, s.inf_cnt, s.spike_cnt, mx,
               s.first_xy == 0xffffffffu ? 0u : fx, s.first_xy == 0xffffffffu ? 0u : fy, e.names.c_str());
        }
      }
      if (log) {
        fprintf(log, "%4u fmt %3lu %ux%u: nan %u inf %u spike %u max %.4g first (%d,%d) | %s\n",
                e.seq, (unsigned long)e.fmt, e.w, e.h, s.nan_cnt, s.inf_cnt, s.spike_cnt, mx,
                s.first_xy == 0xffffffffu ? -1 : (int)fx, s.first_xy == 0xffffffffu ? -1 : (int)fy,
                e.names.c_str());
      }
    }
    if (log) fclose(log);
    BLOG("nan_scan: frame %d scanned %zu float passes (%u anomalies)%s%s", frame, list.size(), bad_passes,
         logpath.empty() ? "" : " -> ", logpath.c_str());
  }
}

}

bool nan_scan_is_float_format(MTLPixelFormat fmt) {
  return nan_format_channels(fmt) != 0;
}

void nan_scan_init_device(Device *d) {
  if (!d) return;
  if (nan_scan_env_on() && nan_scan_target_frame() == 0) {
    std::lock_guard<std::mutex> g(nan_lock);
    if (!nan_auto_armed) {
      nan_auto_armed = true;
      nan_seq = 0;
      nan_slot_cursor = 0;
      nan_scan_active.store(true, std::memory_order_release);
    }
  }
}

bool nan_scan_encode(Queue *q, id<MTL4CommandBuffer> cb, id<MTLTexture> tex,
                     uint32_t level, uint32_t slice, const std::string &names, uint64_t done_at) {
  if (!q || !cb || !tex || slice != 0) return false;
  if (tex.textureType != MTLTextureType2D || tex.sampleCount > 1) return false;
  if ((tex.usage & MTLTextureUsageShaderRead) == 0) return false;
  const uint32_t ch = nan_format_channels(tex.pixelFormat);
  if (!ch) return false;
  const uint32_t w = std::max<uint32_t>(1, (uint32_t)(tex.width >> level));
  const uint32_t h = std::max<uint32_t>(1, (uint32_t)(tex.height >> level));
  if (!peek_wanted(names, w)) return false;

  std::lock_guard<std::mutex> g(nan_lock);
  if (nan_slot_cursor >= kNanMaxSlots) return false;
  NanDeviceRes *dr = nan_ensure_device(q->device);
  if (!dr) return false;
  q->device->commit_residency();

  const uint32_t slot = nan_slot_cursor++;
  auto *slots = static_cast<NanSlot *>(dr->buf.contents);
  slots[slot] = {0, 0, 0, 0, 0xffffffffu, {0, 0, 0}};

  NanParams p = {w, h, level, ch, nan_spike_threshold(), slot, {0, 0}};
  id<MTLBuffer> pbuf = [q->device->mtl newBufferWithBytes:&p length:sizeof(p)
                                                  options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
  q->device->add(pbuf);
  q->device->commit_residency();
  device_bury(q->device, pbuf);

  id<MTL4ComputeCommandEncoder> enc = [cb computeCommandEncoder];
  [enc barrierAfterQueueStages:MTLStageFragment beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
  [enc setComputePipelineState:dr->pso];
  [dr->args setTexture:tex.gpuResourceID atIndex:0];
  [dr->args setAddress:dr->buf.gpuAddress atIndex:0];
  [dr->args setAddress:pbuf.gpuAddress atIndex:1];
  [enc setArgumentTable:dr->args];
  [enc dispatchThreadgroups:MTLSizeMake((w + 15) / 16, (h + 15) / 16, 1)
      threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
  [enc endEncoding];

  nan_entries.push_back({q->timeline, done_at, nan_seq++, slot, tex.pixelFormat, w, h, dr->buf, names});
  return true;
}

void nan_scan_arm_dir(const std::string &dir) {
  std::lock_guard<std::mutex> g(nan_lock);
  nan_override_dir = dir;
  nan_seq = 0;
  nan_slot_cursor = 0;
  nan_scan_active.store(true, std::memory_order_release);
}

void nan_scan_present(bool sync_flush) {
  const char *env_dir = peek_dir();
  std::string cur_dir;
  std::vector<NanEntry> list;
  int frame = 0;
  {
    std::lock_guard<std::mutex> g(nan_lock);
    cur_dir = !nan_override_dir.empty() ? nan_override_dir : (env_dir && *env_dir ? std::string(env_dir) : std::string());
    if (sync_flush) {
      if (nan_entries.empty()) return;
      nan_scan_active.store(false, std::memory_order_release);
      nan_finishing = false;
      list.swap(nan_entries);
      nan_slot_cursor = 0;
      frame = ++nan_report_frame;
      nan_override_dir.clear();
    } else {
      if (nan_scan_active.exchange(false, std::memory_order_acq_rel)) {
        nan_finishing = true;
        nan_finish_tries = 0;
      }
      if (nan_finishing) {
        bool ready = true;
        for (const NanEntry &e : nan_entries)
          if (e.timeline && e.timeline.signaledValue < e.done_at) { ready = false; break; }
        if (ready || ++nan_finish_tries >= 120) {
          nan_finishing = false;
          list.swap(nan_entries);
          nan_slot_cursor = 0;
          frame = ++nan_report_frame;
          nan_override_dir.clear();
        }
      }

      const uint64_t pf = ++nan_present_count;
      if (!nan_finishing && !nan_scan_active.load(std::memory_order_relaxed)) {
        if (nan_scan_env_on() && !nan_auto_armed && pf >= nan_scan_target_frame()) {
          nan_auto_armed = true;
          nan_seq = 0;
          nan_slot_cursor = 0;
          nan_scan_active.store(true, std::memory_order_release);
        } else if (env_dir && *env_dir) {
          std::string trig = std::string(env_dir) + "/nan_trigger";
          if (access(trig.c_str(), F_OK) == 0) {
            unlink(trig.c_str());
            nan_seq = 0;
            nan_slot_cursor = 0;
            nan_scan_active.store(true, std::memory_order_release);
          }
        }
      }
    }
  }
  if (!list.empty()) {
    if (sync_flush) {
      nan_report_entries(std::move(list), cur_dir.empty() ? nullptr : cur_dir.c_str(), frame);
    } else {
      std::thread([list = std::move(list), dir = cur_dir, frame]() mutable {
        pso_qos_pin_ecore("tessera.peek_io");
        nan_report_entries(std::move(list), dir.empty() ? nullptr : dir.c_str(), frame);
      }).detach();
    }
  }
}

void probe_f16_overflow_once(Device *d) {
  if (!d || !d->mtl) return;
  const char *e = getenv("D3D12MTL_DIAG_PROBE");
  if (!e || e[0] == '0') return;
  @autoreleasepool {
    NSString *src = @
      "#include <metal_stdlib>\n"
      "using namespace metal;\n"
      "kernel void probe_fp16(texture2d<float, access::write> t16 [[texture(0)]],\n"
      "                       texture2d<float, access::write> t11 [[texture(1)]],\n"
      "                       uint2 gid [[thread_position_in_grid]]) {\n"
      "  if (gid.x == 0 && gid.y == 0) {\n"
      "    t16.write(float4(100000.0f, 100000.0f, 100000.0f, 1.0f), uint2(0, 0));\n"
      "    t11.write(float4(100000.0f, 100000.0f, 100000.0f, 1.0f), uint2(0, 0));\n"
      "  }\n"
      "}\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [d->mtl newLibraryWithSource:src options:nil error:&err];
    id<MTLFunction> fn = lib ? [lib newFunctionWithName:@"probe_fp16"] : nil;
    id<MTLComputePipelineState> pso = fn ? [d->mtl newComputePipelineStateWithFunction:fn error:&err] : nil;
    if (!pso) return;
    auto make_tex = [&](MTLPixelFormat fmt) {
      MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:1 height:1 mipmapped:NO];
      td.usage = MTLTextureUsageShaderWrite;
      td.storageMode = MTLStorageModeShared;
      return [d->mtl newTextureWithDescriptor:td];
    };
    id<MTLTexture> t16 = make_tex(MTLPixelFormatRGBA16Float);
    id<MTLTexture> t11 = make_tex(MTLPixelFormatRG11B10Float);
    id<MTLCommandQueue> cq = [d->mtl newCommandQueue];
    id<MTLCommandBuffer> cb = [cq commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:pso];
    [ce setTexture:t16 atIndex:0];
    [ce setTexture:t11 atIndex:1];
    [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [ce endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    uint16_t px16[4] = {};
    uint32_t px11 = 0;
    [t16 getBytes:px16 bytesPerRow:8 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    [t11 getBytes:&px11 bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    float v16 = h2f(px16[0]);
    float v11 = f11(px11 & 0x7ffu, 6);
    uint32_t mask = (std::isinf(v16) ? 1u : 0u) | (std::isinf(v11) ? 2u : 0u);
    d->f16_overflow_mask = mask;
    BLOG("diag probe: narrow-float overflow mask=%#x (RGBA16F=%.1f [%s], RG11B10F=%.1f [%s])",
         mask, v16, (mask & 1u) ? "+Inf" : "sat", v11, (mask & 2u) ? "+Inf" : "sat");
  }
}

}
