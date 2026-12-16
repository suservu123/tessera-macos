#pragma once

#include <cstdint>
#ifdef __OBJC__
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#endif

namespace d3d12mtl::backend {

struct Device;

struct MfxAsyncKey {
  uint64_t cf = 0, df = 0, mf = 0, rf = 0, of = 0;
  uint64_t iw = 0, ih = 0, ow = 0, oh = 0;
  bool ae = false, dmv = false, jmv = false;
  bool operator==(const MfxAsyncKey &o) const {
    return cf == o.cf && df == o.df && mf == o.mf && rf == o.rf && of == o.of &&
           iw == o.iw && ih == o.ih && ow == o.ow && oh == o.oh &&
           ae == o.ae && dmv == o.dmv && jmv == o.jmv;
  }
};

#ifdef __OBJC__
struct MfxAcquireResult {
  id<MTL4FXTemporalScaler> temporal = nil;
  id<MTL4FXSpatialScaler> spatial_fallback = nil;
  bool first_temporal_frame = false;
  bool reactive_dropped = false;
};

MfxAcquireResult metalfx_acquire_async_or_spatial(Device *d, const MfxAsyncKey &key,
                                                  MTLFXTemporalScalerDescriptor *(^make_desc)(bool allow_reactive));
#endif

}
