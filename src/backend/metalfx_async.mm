#include "metalfx_async.hpp"
#include "backend.hpp"

#include <dispatch/dispatch.h>
#include <mutex>
#include <vector>

namespace d3d12mtl::backend {

namespace {

struct TemporalSlot {
  Device *dev = nullptr;
  MfxAsyncKey key;
  id<MTL4FXTemporalScaler> scaler = nil;
  bool compiling = false;
  bool failed = false;
  bool first_used = false;
  bool reactive_dropped = false;
};

struct SpatialKey {
  Device *dev = nullptr;
  MTLPixelFormat cf = MTLPixelFormatInvalid;
  MTLPixelFormat of = MTLPixelFormatInvalid;
  NSUInteger iw = 0, ih = 0, ow = 0, oh = 0;
  bool operator==(const SpatialKey &o) const {
    return dev == o.dev && cf == o.cf && of == o.of && iw == o.iw && ih == o.ih && ow == o.ow && oh == o.oh;
  }
};

std::mutex &mfx_async_lock() {
  static auto *m = new std::mutex;
  return *m;
}

std::vector<TemporalSlot> &temporal_slots() {
  static auto *v = new std::vector<TemporalSlot>;
  return *v;
}

std::vector<std::pair<SpatialKey, id<MTL4FXSpatialScaler>>> &spatial_slots() {
  static auto *v = new std::vector<std::pair<SpatialKey, id<MTL4FXSpatialScaler>>>;
  return *v;
}

id<MTL4FXSpatialScaler> get_spatial_fallback(Device *d, const MfxAsyncKey &key) {
  if (!d || !d->mtl || !d->compiler) return nil;
  const MTLPixelFormat cf = (MTLPixelFormat)key.cf;
  const MTLPixelFormat of = (MTLPixelFormat)key.of;
  if (cf != of) return nil;
  SpatialKey sk{d, cf, of, (NSUInteger)key.iw, (NSUInteger)key.ih, (NSUInteger)key.ow, (NSUInteger)key.oh};
  {
    std::lock_guard<std::mutex> g(mfx_async_lock());
    for (const auto &e : spatial_slots())
      if (e.first == sk) return e.second;
  }
  MTLFXSpatialScalerDescriptor *sd = [MTLFXSpatialScalerDescriptor new];
  sd.colorTextureFormat = cf;
  sd.outputTextureFormat = of;
  sd.inputWidth = sk.iw;
  sd.inputHeight = sk.ih;
  sd.outputWidth = sk.ow;
  sd.outputHeight = sk.oh;
  sd.colorProcessingMode =
      (cf == MTLPixelFormatRGBA16Float || cf == MTLPixelFormatRG11B10Float)
          ? MTLFXSpatialScalerColorProcessingModeHDR
          : MTLFXSpatialScalerColorProcessingModePerceptual;
  id<MTL4FXSpatialScaler> sp = [sd newSpatialScalerWithDevice:d->mtl compiler:d->compiler];
  if (!sp) return nil;
  {
    std::lock_guard<std::mutex> g(mfx_async_lock());
    auto &sv = spatial_slots();
    if (sv.size() >= 4) sv.erase(sv.begin());
    sv.push_back({sk, sp});
  }
  return sp;
}

}

MfxAcquireResult metalfx_acquire_async_or_spatial(Device *d, const MfxAsyncKey &key,
                                                  MTLFXTemporalScalerDescriptor *(^make_desc)(bool allow_reactive)) {
  MfxAcquireResult out{};
  if (!d || !d->mtl || !d->compiler) return out;
  const bool async_on = live_value("D3D12MTL_MFX_ASYNC", 1.0) > 0.0 && !(key.ow <= 256 && key.oh <= 256);

  bool need_spawn = false;
  bool use_spatial = false;
  {
    std::lock_guard<std::mutex> g(mfx_async_lock());
    auto &slots = temporal_slots();
    for (auto &s : slots) {
      if (s.dev == d && s.key == key) {
        if (s.scaler) {
          out.temporal = s.scaler;
          out.reactive_dropped = s.reactive_dropped;
          if (!s.first_used) {
            s.first_used = true;
            out.first_temporal_frame = true;
          }
          return out;
        }
        if (s.compiling) {
          use_spatial = true;
          break;
        }
        if (s.failed) return out;
      }
    }
    if (!use_spatial && async_on) {
      if (slots.size() >= 4) {
        for (auto it = slots.begin(); it != slots.end(); ++it) {
          if (!it->compiling) {
            slots.erase(it);
            break;
          }
        }
      }
      slots.push_back({d, key, nil, true, false, false, false});
      need_spawn = true;
    }
  }
  if (use_spatial) {
    out.spatial_fallback = get_spatial_fallback(d, key);
    if (out.spatial_fallback) return out;
    for (int wait_i = 0; wait_i < 2000; wait_i++) {
      {
        std::lock_guard<std::mutex> g(mfx_async_lock());
        for (auto &s : temporal_slots()) {
          if (s.dev == d && s.key == key && !s.compiling) {
            out.temporal = s.scaler;
            out.reactive_dropped = s.reactive_dropped;
            if (s.scaler && !s.first_used) {
              s.first_used = true;
              out.first_temporal_frame = true;
            }
            return out;
          }
        }
      }
      usleep(500);
    }
    return out;
  }

  if (need_spawn) {
    id<MTLDevice> mtl = d->mtl;
    id<MTL4Compiler> compiler = d->compiler;
    MTLFXTemporalScalerDescriptor *td_with_r = make_desc(true);
    MTLFXTemporalScalerDescriptor *td_no_r = (key.rf != (uint64_t)MTLPixelFormatInvalid) ? make_desc(false) : nil;
    MfxAsyncKey kcopy = key;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      @autoreleasepool {
        bool dropped_r = false;
        id<MTL4FXTemporalScaler> sc = [td_with_r newTemporalScalerWithDevice:mtl compiler:compiler];
        if (!sc && td_no_r) {
          sc = [td_no_r newTemporalScalerWithDevice:mtl compiler:compiler];
          dropped_r = (sc != nil);
        }
        std::lock_guard<std::mutex> g(mfx_async_lock());
        for (auto &s : temporal_slots()) {
          if (s.dev == d && s.key == kcopy && s.compiling) {
            s.scaler = sc;
            s.compiling = false;
            s.failed = (sc == nil);
            s.reactive_dropped = dropped_r;
            break;
          }
        }
      }
    });
    out.spatial_fallback = get_spatial_fallback(d, key);
    if (out.spatial_fallback) return out;
    for (int wait_i = 0; wait_i < 2000; wait_i++) {
      {
        std::lock_guard<std::mutex> g(mfx_async_lock());
        for (auto &s : temporal_slots()) {
          if (s.dev == d && s.key == key && !s.compiling) {
            out.temporal = s.scaler;
            out.reactive_dropped = s.reactive_dropped;
            if (s.scaler && !s.first_used) {
              s.first_used = true;
              out.first_temporal_frame = true;
            }
            return out;
          }
        }
      }
      usleep(500);
    }
    return out;
  }

  bool dropped_r = false;
  MTLFXTemporalScalerDescriptor *td = make_desc(true);
  id<MTL4FXTemporalScaler> sc = [td newTemporalScalerWithDevice:d->mtl compiler:d->compiler];
  if (!sc && key.rf != (uint64_t)MTLPixelFormatInvalid) {
    MTLFXTemporalScalerDescriptor *td2 = make_desc(false);
    sc = [td2 newTemporalScalerWithDevice:d->mtl compiler:d->compiler];
    dropped_r = (sc != nil);
  }
  {
    std::lock_guard<std::mutex> g(mfx_async_lock());
    auto &slots = temporal_slots();
    if (slots.size() >= 4) slots.erase(slots.begin());
    slots.push_back({d, key, sc, false, sc == nil, true, dropped_r});
  }
  out.temporal = sc;
  out.reactive_dropped = dropped_r;
  out.first_temporal_frame = (sc != nil);
  return out;
}

}
