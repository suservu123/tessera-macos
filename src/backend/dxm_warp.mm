#include "dxm_warp.hpp"
#include "backend.hpp"
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <atomic>
#include <cstring>
#include <unordered_map>

namespace d3d12mtl::backend {
namespace {

struct WarpUniforms {
  float m[16];
  float depth_scale[2];
  float amount;
  uint32_t flags;
};

NSString *const kWarpSource = @R"(
#include <metal_stdlib>
using namespace metal;
struct WarpUniforms { float4x4 m; float2 depth_scale; float amount; uint flags; };
constexpr sampler smp(filter::linear, address::clamp_to_edge);
static float3 gamma(float3 c, bool linear) { return linear ? pow(max(c, 0.0f), 1.0f / 2.2f) : c; }
kernel void dxm_warp(texture2d<float> src [[texture(0)]], texture2d<float> full [[texture(1)]],
                     texture2d<float> hudless [[texture(2)]], texture2d<float> depth [[texture(3)]],
                     texture2d<float, access::write> dst [[texture(4)]],
                     constant WarpUniforms &u [[buffer(0)]], uint2 gid [[thread_position_in_grid]]) {
  const int2 size = int2(dst.get_width(), dst.get_height());
  if (any(int2(gid) >= size)) return;
  const float2 uv = (float2(gid) + 0.5f) / float2(size);
  const float2 dsize = float2(depth.get_width(), depth.get_height());
  const float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2);
  float2 at = uv;
  for (int i = 0; i < 2; i++) {
    const float d = depth.read(uint2(clamp(at, 0.0f, 0.9999f) * u.depth_scale * dsize)).x;
    const float4 p = u.m * float4(ndc, d, 1);
    if (!(p.w > 1e-6f)) { at = uv; break; }
    const float2 move = (p.xy / p.w - ndc) * u.amount;
    at = uv + float2(move.x, -move.y) * 0.5f;
  }
  const float4 here = src.read(gid);
  const int2 base = int2(floor(at * float2(size) - 0.5f));
  float hud = 0;
  for (int i = 0; i < 5; i++) {
    const uint2 q = i == 4 ? gid : uint2(clamp(base + int2(i & 1, i >> 1), int2(0), size - 1));
    const float3 diff = abs(gamma(full.read(q).rgb, u.flags & 1) - gamma(hudless.read(q).rgb, u.flags & 2));
    hud = max(hud, max3(diff.r, diff.g, diff.b));
  }
  const float4 moved = src.sample(smp, at, level(0));
  dst.write(mix(moved, here, smoothstep(0.012f, 0.05f, hud)), gid);
}
)";

bool is_srgb(MTLPixelFormat f) { return f == MTLPixelFormatBGRA8Unorm_sRGB || f == MTLPixelFormatRGBA8Unorm_sRGB; }

MTLPixelFormat base_format(MTLPixelFormat f) {
  return f == MTLPixelFormatBGRA8Unorm_sRGB ? MTLPixelFormatBGRA8Unorm
       : f == MTLPixelFormatRGBA8Unorm_sRGB ? MTLPixelFormatRGBA8Unorm : f;
}

bool warpable(MTLPixelFormat f) {
  f = base_format(f);
  return f == MTLPixelFormatBGRA8Unorm || f == MTLPixelFormatRGBA8Unorm || f == MTLPixelFormatRGB10A2Unorm ||
         f == MTLPixelFormatBGR10A2Unorm || f == MTLPixelFormatRGBA16Float || f == MTLPixelFormatRG11B10Float;
}

struct State {
  std::mutex lock;
  WarpTracker tracker;
  std::unordered_map<Device *, std::array<std::unique_ptr<DxmWarpRuntime>, 2>> runtimes;
  uint64_t frames = 0, applied = 0;
  int reason = -1;
  bool failed = false;
  WarpFrame inputs[4];
  unsigned next_input = 0;
};
State &state() {
  static auto *s = new State;
  return *s;
}

}

void warp_watch_mouse(void (*moved)(double dx, double dy)) {
  id app = ((id(*)(id, SEL))objc_msgSend)((id)objc_getClass("NSApplication"), sel_registerName("sharedApplication"));
  const SEL sel = sel_registerName("sendEvent:");
  Method m = app ? class_getInstanceMethod(object_getClass(app), sel) : nullptr;
  if (!m) return;
  using Send = void (*)(id, SEL, id);
  static Send next;
  next = (Send)method_getImplementation(m);
  IMP hook = imp_implementationWithBlock(^(id self, id event) {
    const NSUInteger type = ((NSUInteger(*)(id, SEL))objc_msgSend)(event, sel_registerName("type"));
    if ((type >= 5 && type <= 7) || type == 27) {
      const auto delta = (CGFloat(*)(id, SEL))objc_msgSend;
      const double dx = delta(event, sel_registerName("deltaX")), dy = delta(event, sel_registerName("deltaY"));
      moved(dx, dy);
    }
    next(self, sel, event);
  });
  class_replaceMethod(object_getClass(app), sel, hook, method_getTypeEncoding(m));
}

void warp_center_shift(const float m[16], bool depth_reversed, float *x, float *y) {
  const float d = depth_reversed ? 0.f : 1.f;
  const float w = m[11] * d + m[15];
  *x = w > 1e-6f ? (m[8] * d + m[12]) / w : 0;
  *y = w > 1e-6f ? (m[9] * d + m[13]) / w : 0;
}

bool DxmWarpRuntime::initialize(id<MTLDevice> dev, id<MTL4Compiler> compiler, uint32_t w, uint32_t h, MTLPixelFormat fmt,
                                std::string &error) {
  NSError *err = nil;
  id<MTLLibrary> lib = [dev newLibraryWithSource:kWarpSource options:nil error:&err];
  if (lib) {
    MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
    fd.library = lib;
    fd.name = @"dxm_warp";
    MTL4ComputePipelineDescriptor *pd = [MTL4ComputePipelineDescriptor new];
    pd.computeFunctionDescriptor = fd;
    pso = [compiler newComputePipelineStateWithDescriptor:pd compilerTaskOptions:nil error:&err];
  }
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
  td.storageMode = MTLStorageModePrivate;
  td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  out = [dev newTextureWithDescriptor:td];
  uniforms = [dev newBufferWithLength:kSlots * 256 options:MTLResourceStorageModeShared];
  MTL4ArgumentTableDescriptor *ad = [MTL4ArgumentTableDescriptor new];
  ad.maxTextureBindCount = 5;
  ad.maxBufferBindCount = 1;
  args = [dev newArgumentTableWithDescriptor:ad error:&err];
  if (pso && out && uniforms && args) return true;
  error = err ? err.localizedDescription.UTF8String : "allocation failed";
  return false;
}

void DxmWarpRuntime::residency(id<MTLResidencySet> set, bool on) const {
  for (id<MTLAllocation> a : {(id<MTLAllocation>)out, (id<MTLAllocation>)uniforms})
    on ? [set addAllocation:a] : [set removeAllocation:a];
}

id<MTLTexture> DxmWarpRuntime::encode(id<MTL4CommandBuffer> cb, id<MTLTexture> src, id<MTLTexture> full,
                                      id<MTLTexture> hudless, id<MTLTexture> depth, uint32_t render_w, uint32_t render_h,
                                      const float clip_to_prev[16], float amount) {
  WarpUniforms u{};
  memcpy(u.m, clip_to_prev, sizeof(u.m));
  u.depth_scale[0] = (float)render_w / (float)depth.width;
  u.depth_scale[1] = (float)render_h / (float)depth.height;
  u.amount = amount;
  u.flags = (is_srgb(full.pixelFormat) ? 1u : 0u) | (is_srgb(hudless.pixelFormat) ? 2u : 0u);
  const NSUInteger off = (slot++ % kSlots) * 256;
  memcpy((uint8_t *)uniforms.contents + off, &u, sizeof(u));
  id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
  [ce barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
  [ce setComputePipelineState:pso];
  id<MTLTexture> tex[] = {src, full, hudless, depth, out};
  for (NSUInteger i = 0; i < 5; i++) [args setTexture:tex[i].gpuResourceID atIndex:i];
  [args setAddress:uniforms.gpuAddress + off atIndex:0];
  [ce setArgumentTable:args];
  [ce dispatchThreads:MTLSizeMake(out.width, out.height, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
  [ce endEncoding];
  return out;
}

WarpFrame dxm_warp_begin(const float clip_to_prev[16], bool depth_reversed, bool reset, id<MTLTexture> src,
                         id<MTLTexture> depth, id<MTLTexture> hudless, uint32_t render_w, uint32_t render_h, double t_input) {
  WarpFrame f;
  if (live_value("D3D12MTL_WARP", 0.0) <= 0.0) return f;
  static std::once_flag once;
  std::call_once(once, [] {
    warp_watch_mouse([](double dx, double dy) {
      std::lock_guard<std::mutex> g(state().lock);
      state().tracker.mouse(CACurrentMediaTime(), dx, dy);
    });
  });
  const int reason = !(std::fabs(clip_to_prev[0]) > 0) ? 1
                   : !hudless || hudless.width != src.width || hudless.height != src.height ||
                     base_format(hudless.pixelFormat) != base_format(src.pixelFormat) ? 2
                   : !warpable(src.pixelFormat) || !depth ? 3 : 0;
  float x = 0, y = 0;
  if (!reason) warp_center_shift(clip_to_prev, depth_reversed, &x, &y);
  State &s = state();
  std::lock_guard<std::mutex> g(s.lock);
  if (reason != s.reason) {
    s.reason = reason;
    fprintf(stderr, "d3d12mtl: DXM-Warp: %s\n",
            reason == 1 ? "off, the game gives no camera matrix (needs DLSS Frame Generation)"
          : reason == 2 ? "off, no HUD-less picture in the back buffer's format"
          : reason == 3 ? "off, unsupported format" : "on");
  }
  if (reason) return f;
  s.tracker.frame(t_input, x, y, reset || !std::isfinite(x + y) || std::hypot(x, y) > 0.5f);
  if (++s.frames % 600 == 0)
    fprintf(stderr, "d3d12mtl: DXM-Warp: %s, %llu pictures moved in %llu frames\n",
            s.tracker.locked() ? "camera follows the mouse" : "waiting for mouse movement",
            (unsigned long long)s.applied, (unsigned long long)s.frames);
  for (const WarpFrame &i : s.inputs)
    if (i.depth == depth && i.hudless == hudless) f = i;
  if (!f.set) {
    f.set = [src.device newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:nil];
    if (!f.set) return f;
    [f.set addAllocation:depth];
    [f.set addAllocation:hudless];
    [f.set commit];
    f.depth = depth;
    f.hudless = hudless;
    s.inputs[s.next_input++ & 3] = f;
  }
  f.on = true;
  f.render_w = render_w;
  f.render_h = render_h;
  memcpy(f.clip_to_prev, clip_to_prev, sizeof(f.clip_to_prev));
  return f;
}

id<MTLTexture> dxm_warp_apply(Device *d, id<MTL4CommandBuffer> cb, id<MTLTexture> tex, id<MTLTexture> full, const WarpFrame &f) {
  if (!f.on || !warpable(tex.pixelFormat) || tex.width != full.width || tex.height != full.height) return tex;
  State &s = state();
  std::lock_guard<std::mutex> g(s.lock);
  const float amount = s.tracker.amount(CACurrentMediaTime());
  if (amount == 0 || s.failed) return tex;
  auto &rt = s.runtimes[d][tex.pixelFormat == full.pixelFormat ? 0 : 1];
  if (!rt || !rt->matches(tex)) {
    auto fresh = std::make_unique<DxmWarpRuntime>();
    std::string err;
    if (!fresh->initialize(d->mtl, d->compiler, (uint32_t)tex.width, (uint32_t)tex.height, tex.pixelFormat, err)) {
      fprintf(stderr, "d3d12mtl: DXM-Warp: %s\n", err.c_str());
      s.failed = true;
      return tex;
    }
    std::lock_guard<std::mutex> rg(d->residency_commit_lock);
    if (rt) rt->residency(d->residency, false);
    fresh->residency(d->residency, true);
    [d->residency commit];
    rt = std::move(fresh);
  }
  s.applied++;
  [cb useResidencySet:d->residency];
  [cb useResidencySet:f.set];
  return rt->encode(cb, tex, full, f.hudless, f.depth, f.render_w, f.render_h, f.clip_to_prev, amount);
}

void dxm_warp_destroy_device(Device *d) {
  std::lock_guard<std::mutex> g(state().lock);
  state().runtimes.erase(d);
  for (WarpFrame &i : state().inputs) i = {};
}

}
