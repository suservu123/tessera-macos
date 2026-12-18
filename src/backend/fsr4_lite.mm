#include "fsr4_lite.hpp"
#include "backend.hpp"

#include <atomic>
#include <dlfcn.h>
#include <mutex>
#include <string>
#include <strings.h>
#include <unistd.h>

namespace d3d12mtl::backend {

namespace {

struct Fsr4InputSurfaceABI {
  uint32_t width, height;
  uint32_t offsetX, offsetY;
};

struct Fsr4InputGeometryABI {
  Fsr4InputSurfaceABI color, depth, motion, output;
  uint32_t maxInputWidth, maxInputHeight;
};

struct Fsr4LiveFrameABI {
  void *device;
  void *commandBuffer;
  void *owner;
  void *color, *depth, *motion, *output, *exposure;
  uint32_t rw, rh, uw, uh;
  float jitterX, jitterY;
  float mvScaleX, mvScaleY;
  float preExposure;
  int reset;
  int depthReversed;
  int jitteredMV;
  int outputResMV;
  int autoExposure;
  uint32_t mvOffX, mvOffY;
};

struct Fsr4LiveFrameV2ABI {
  uint32_t structSize;
  uint32_t abiVersion;
  Fsr4LiveFrameABI frame;
  Fsr4InputGeometryABI geometry;
  int inputContentProperties;
  uint32_t reserved;
};

constexpr uint32_t kFsr4LiveAbiV2 = 2u;

using EncodeWithFenceFn = int (*)(const Fsr4LiveFrameV2ABI *, void *);
using EncodeV2Fn = int (*)(const Fsr4LiveFrameV2ABI *);
using InvalidateOwnerFn = void (*)(void *, void *);

struct Fsr4RuntimeApi {
  void *handle = nullptr;
  EncodeWithFenceFn encode_fence = nullptr;
  EncodeV2Fn encode_v2 = nullptr;
  InvalidateOwnerFn invalidate = nullptr;
  bool loaded = false;
  bool tried = false;
  uint32_t hud_tier = 3u;
  std::string root;
};

Fsr4RuntimeApi &api_state() {
  static Fsr4RuntimeApi s;
  return s;
}

std::mutex &api_mutex() {
  static std::mutex m;
  return m;
}

std::string resolve_fsr4_root() {
  if (const char *e = getenv("D3D12MTL_FSR4_RUNTIME"); e && *e) return e;
  if (const char *e = getenv("FSR4_ROOT"); e && *e) return e;
  if (const char *home = getenv("HOME"); home && *home) {
    std::string p = std::string(home) + "/projects/protium-release/fsr4_runtime";
    if (access((p + "/libfsr4_live.dylib").c_str(), R_OK) == 0) return p;
  }
  return {};
}

bool detect_m5_plus(id<MTLDevice> dev) {
  if (!dev) return false;
  if ([dev supportsFamily:(MTLGPUFamily)1011]) return true;
  NSString *name = dev.name;
  if (!name) return false;
  const char *s = name.UTF8String;
  if (!s) return false;
  for (const char *p = s; *p; ++p) {
    if ((p[0] == 'M' || p[0] == 'm') && p[1] >= '5' && p[1] <= '9' &&
        (p == s || p[-1] == ' ' || p[-1] == '-')) {
      return true;
    }
  }
  return false;
}

uint32_t apply_upscaler_preset_env(id<MTLDevice> dev) {
  const char *u = getenv("D3D12MTL_UPSCALER");
  bool want_full = false;
  bool want_fast = false;
  bool want_turbo = false;
  if (u && *u && strcasecmp(u, "auto") != 0 && strcasecmp(u, "fsr4") != 0 && strcasecmp(u, "fsr412") != 0) {
    if (strcasecmp(u, "fsr4-full") == 0 || strcasecmp(u, "fsr4_full") == 0 ||
        strcasecmp(u, "fsr4-lite") == 0 || strcasecmp(u, "fsr4_lite") == 0) {
      want_full = true;
    } else if (strcasecmp(u, "fsr4-fast") == 0 || strcasecmp(u, "fsr4_fast") == 0) {
      want_fast = true;
    } else if (strcasecmp(u, "fsr4-turbo") == 0 || strcasecmp(u, "fsr4_turbo") == 0) {
      want_turbo = true;
    }
  }
  if (!want_full && !want_fast && !want_turbo) {
    if (detect_m5_plus(dev)) want_full = true;
    else want_turbo = true;
  }

  if (want_fast) {
    setenv("FSR4_PROFILE", "int8-lite-lossy", 0);
    setenv("FSR4_LOSSY_GRID", "1", 0);
    setenv("FSR4_LOSSY_GRID_DIV", "3.0", 0);
    setenv("FSR4_LOSSY_FRAME_SKIP", "0", 0);
    setenv("FSR4_LOSSY_FAST_HISTORY", "1", 0);
    setenv("FSR4_RG_H5", "1", 0);
    setenv("FSR4_RG_D5", "1", 0);
    setenv("FSR4_RCAS", "0", 0);
    return 1u;
  }
  if (want_turbo) {
    setenv("FSR4_PROFILE", "int8-lite-lossy", 0);
    setenv("FSR4_LOSSY_GRID", "1", 0);
    setenv("FSR4_LOSSY_GRID_DIV", "3.5", 0);
    setenv("FSR4_LOSSY_FRAME_SKIP", "2", 0);
    setenv("FSR4_LOSSY_FAST_HISTORY", "1", 0);
    setenv("FSR4_LOSSY_SKIP_RULES", "1", 0);
    setenv("FSR4_RG_H5", "1", 0);
    setenv("FSR4_RG_D5", "1", 0);
    setenv("FSR4_RCAS", "0", 0);
    return 3u;
  }
  setenv("FSR4_PROFILE", "int8-lite", 0);
  setenv("FSR4_LOSSY_GRID", "0", 0);
  setenv("FSR4_MODEL", "auto", 0);
  setenv("FSR4_RCAS", "0", 0);
  return 2u;
}

bool ensure_loaded(id<MTLDevice> dev) {
  std::lock_guard<std::mutex> g(api_mutex());
  auto &s = api_state();
  if (s.tried) return s.loaded;
  s.tried = true;
  s.root = resolve_fsr4_root();
  if (s.root.empty()) {
    BERR("FSR 4.1.2 Lite: runtime not found (run tools/install_fsr4_lite.sh)");
    return false;
  }
  s.hud_tier = apply_upscaler_preset_env(dev);
  setenv("FSR4_ROOT", s.root.c_str(), 0);
  setenv("FSR4_VERSION", "4.1.2", 0);
  setenv("FSR4_PROFILE", "int8-lite", 0);
  setenv("FSR4_COMPILE", "1", 0);
  setenv("FSR4_SETTINGS", "none", 0);
  setenv("FSR4_RCAS", "0", 0);
  const std::string lib_path = s.root + "/libfsr4_live.dylib";
  s.handle = dlopen(lib_path.c_str(), RTLD_LOCAL | RTLD_NOW);
  if (!s.handle) {
    BERR("FSR 4.1.2 Lite: dlopen %s failed: %s", lib_path.c_str(), dlerror());
    return false;
  }
  s.encode_fence = (EncodeWithFenceFn)dlsym(s.handle, "fsr4_encode_live_frame_with_fence_v2");
  s.encode_v2 = (EncodeV2Fn)dlsym(s.handle, "fsr4_encode_live_frame_v2");
  s.invalidate = (InvalidateOwnerFn)dlsym(s.handle, "fsr4_invalidate_live_owner");
  s.loaded = (s.encode_fence != nullptr || s.encode_v2 != nullptr);
  if (s.loaded) {
    const char *mode_name = (s.hud_tier == 3u) ? "turbo" : (s.hud_tier == 1u) ? "fast" : "full";
    BLOG("FSR 4.1.2 INT8 Lite (%s, m5+=%d) loaded from %s (profile=%s rg=%s div=%s skip=%s)",
         mode_name, (int)detect_m5_plus(dev), s.root.c_str(),
         getenv("FSR4_PROFILE") ? getenv("FSR4_PROFILE") : "int8-lite",
         getenv("FSR4_LOSSY_GRID") ? getenv("FSR4_LOSSY_GRID") : "0",
         getenv("FSR4_LOSSY_GRID_DIV") ? getenv("FSR4_LOSSY_GRID_DIV") : "auto",
         getenv("FSR4_LOSSY_FRAME_SKIP") ? getenv("FSR4_LOSSY_FRAME_SKIP") : "0");
  } else {
    BERR("FSR 4.1.2 Lite: missing entry points in %s", lib_path.c_str());
  }
  return s.loaded;
}

}

bool fsr4_lite_is_m5_plus(id<MTLDevice> dev) {
  return detect_m5_plus(dev);
}

bool fsr4_lite_requested() {
  if (const char *u = getenv("D3D12MTL_UPSCALER"); u && *u) {
    if (strcasecmp(u, "metalfx") == 0 || strcasecmp(u, "mfx") == 0 ||
        strcasecmp(u, "off") == 0 || strcmp(u, "0") == 0) {
      return false;
    }
    return true;
  }
  return live_value("D3D12MTL_FSR4_LITE", 1.0) > 0.0;
}

bool fsr4_lite_available(id<MTLDevice> dev) {
  return ensure_loaded(dev);
}

uint32_t fsr4_lite_hud_tier() {
  return api_state().hud_tier;
}

bool fsr4_lite_encode(Device *d, id<MTL4CommandBuffer> cb, id<MTLFence> fence, const Fsr4LiteFrame &f) {
  if (!d || !d->mtl || !cb || !f.color || !f.depth || !f.motion || !f.output) return false;
  if (!ensure_loaded(d->mtl)) return false;
  auto &s = api_state();

  Fsr4LiveFrameV2ABI v2 = {};
  v2.structSize = sizeof(Fsr4LiveFrameV2ABI);
  v2.abiVersion = kFsr4LiveAbiV2;
  v2.frame.device = (__bridge void *)d->mtl;
  v2.frame.commandBuffer = (__bridge void *)cb;
  v2.frame.owner = (void *)(uintptr_t)(f.owner ? f.owner : 1ull);
  v2.frame.color = (__bridge void *)f.color;
  v2.frame.depth = (__bridge void *)f.depth;
  v2.frame.motion = (__bridge void *)f.motion;
  v2.frame.output = (__bridge void *)f.output;
  v2.frame.exposure = (__bridge void *)f.exposure;
  v2.frame.rw = f.in_w;
  v2.frame.rh = f.in_h;
  v2.frame.uw = f.out_w;
  v2.frame.uh = f.out_h;
  v2.frame.jitterX = f.jitter_x;
  v2.frame.jitterY = f.jitter_y;
  v2.frame.mvScaleX = f.mv_scale_x;
  v2.frame.mvScaleY = f.mv_scale_y;
  v2.frame.preExposure = f.pre_exposure > 0.0f ? f.pre_exposure : 1.0f;
  v2.frame.reset = f.reset ? 1 : 0;
  v2.frame.depthReversed = f.depth_reversed ? 1 : 0;
  v2.frame.jitteredMV = f.jittered_mv ? 1 : 0;
  v2.frame.outputResMV = f.output_res_mv ? 1 : 0;
  v2.frame.autoExposure = f.auto_exposure ? 1 : 0;
  v2.frame.mvOffX = f.mv_ox;
  v2.frame.mvOffY = f.mv_oy;

  v2.geometry.color = {(uint32_t)f.color.width, (uint32_t)f.color.height, f.col_ox, f.col_oy};
  v2.geometry.depth = {(uint32_t)f.depth.width, (uint32_t)f.depth.height, f.dep_ox, f.dep_oy};
  v2.geometry.motion = {(uint32_t)f.motion.width, (uint32_t)f.motion.height, f.mv_ox, f.mv_oy};
  v2.geometry.output = {(uint32_t)f.output.width, (uint32_t)f.output.height, f.out_ox, f.out_oy};
  v2.geometry.maxInputWidth = f.max_in_w ? f.max_in_w : f.in_w;
  v2.geometry.maxInputHeight = f.max_in_h ? f.max_in_h : f.in_h;
  v2.inputContentProperties = 1;

  const int ok = s.encode_fence ? s.encode_fence(&v2, (__bridge void *)fence) : s.encode_v2(&v2);
  if (ok) {
    static std::atomic<uint64_t> logged{0};
    if (!logged.fetch_add(1, std::memory_order_relaxed)) {
      BLOG("FSR 4.1.2 INT8 Lite active: %ux%u -> %ux%u (rev=%d, lowResMV=%d, jitMV=%d)",
           f.in_w, f.in_h, f.out_w, f.out_h, (int)f.depth_reversed, (int)!f.output_res_mv, (int)f.jittered_mv);
    }
    return true;
  }
  return false;
}

void fsr4_lite_invalidate_owner(Device *d, uint64_t owner) {
  if (!d || !d->mtl) return;
  auto &s = api_state();
  if (s.loaded && s.invalidate) s.invalidate((__bridge void *)d->mtl, (void *)(uintptr_t)(owner ? owner : 1ull));
}

}
