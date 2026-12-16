#include <algorithm>
#include "Metal.hpp"
#include "dxmt_format.hpp"
#include "dxmt_presenter.hpp"
#include "util_likely.hpp"

namespace dxmt {
static inline WMTPixelFormat Forget_sRGB_Direct10(WMTPixelFormat format) {
  WMTPixelFormat out = Forget_sRGB(format);
  return out == WMTPixelFormatRGB10A2Unorm ? WMTPixelFormatBGR10A2Unorm : out;
}
}

#define Forget_sRGB Forget_sRGB_Direct10
#include "dxmt_presenter.cpp"
#undef Forget_sRGB
