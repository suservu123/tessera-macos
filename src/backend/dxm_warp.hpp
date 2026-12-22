#pragma once

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace d3d12mtl::backend {

struct Device;

class WarpTracker {
public:
  static constexpr int kLags = 3;

  void mouse(double t, double dx, double dy) {
    const Total &p = log_[(log_n_ - 1) & kMask];
    log_[log_n_++ & kMask] = {t, p.x + dx, p.y + dy};
  }

  void frame(double t_input, float shift_x, float shift_y, bool cut) {
    for (int i = kLags; i > 0; i--) t_[i] = t_[i - 1];
    t_[0] = t_input;
    if (frames_ <= kLags) frames_++;
    sx_ = cut ? 0 : shift_x;
    sy_ = cut ? 0 : shift_y;
    if (cut) { frames_ = 1; return; }
    if (frames_ <= kLags) return;
    shift2_ = shift2_ * kKeep + sx_ * sx_ + sy_ * sy_;
    for (int k = 0; k < kLags; k++) {
      const Total a = at(t_[k + 1]), b = at(t_[k]);
      const double dx = b.x - a.x, dy = b.y - a.y;
      Fit &f = fit_[k];
      f.xx = f.xx * kKeep + dx * dx;
      f.yy = f.yy * kKeep + dy * dy;
      f.sx = f.sx * kKeep + dx * sx_;
      f.sy = f.sy * kKeep + dy * sy_;
    }
    lag_ = 0;
    for (int k = 1; k < kLags; k++)
      if (score(k) > score(lag_)) lag_ = k;
  }

  bool locked() const { return frames_ > kLags && shift2_ > 1e-5 && score(lag_) > 0.8; }

  float amount(double now) const {
    const double s2 = sx_ * sx_ + sy_ * sy_;
    if (!locked() || s2 < 1e-8 || now - t_[0] > 0.25) return 0;
    const Total a = at(t_[lag_]), b = at(now);
    const Fit &f = fit_[lag_];
    const double wx = f.xx > 0 ? f.sx / f.xx * (b.x - a.x) : 0, wy = f.yy > 0 ? f.sy / f.yy * (b.y - a.y) : 0;
    const double lim = std::min(4.0, 0.12 / std::sqrt(s2));
    return (float)std::clamp((wx * sx_ + wy * sy_) / s2, -lim, lim);
  }

private:
  struct Total { double t = 0, x = 0, y = 0; };
  struct Fit { double xx = 0, yy = 0, sx = 0, sy = 0; };
  static constexpr uint64_t kMask = 1023;
  static constexpr double kKeep = 0.97;

  Total at(double t) const {
    uint64_t i = log_n_ - 1;
    for (uint64_t n = 0; n < kMask && i > 0 && log_[i & kMask].t > t; n++) i--;
    return log_[i & kMask];
  }
  double score(int k) const {
    const Fit &f = fit_[k];
    return shift2_ > 0 ? ((f.xx > 0 ? f.sx * f.sx / f.xx : 0) + (f.yy > 0 ? f.sy * f.sy / f.yy : 0)) / shift2_ : 0;
  }

  std::array<Total, kMask + 1> log_{};
  uint64_t log_n_ = 1;
  double t_[kLags + 1] = {};
  Fit fit_[kLags];
  double shift2_ = 0, sx_ = 0, sy_ = 0;
  int frames_ = 0, lag_ = 0;
};

class DxmWarpRuntime {
public:
  bool initialize(id<MTLDevice> dev, id<MTL4Compiler> compiler, uint32_t w, uint32_t h, MTLPixelFormat fmt,
                  std::string &error);
  bool matches(id<MTLTexture> t) const { return out && out.width == t.width && out.height == t.height && out.pixelFormat == t.pixelFormat; }
  void residency(id<MTLResidencySet> set, bool on) const;
  id<MTLTexture> encode(id<MTL4CommandBuffer> cb, id<MTLTexture> src, id<MTLTexture> full, id<MTLTexture> hudless,
                        id<MTLTexture> depth, uint32_t render_w, uint32_t render_h, const float clip_to_prev[16], float amount);

private:
  static constexpr unsigned kSlots = 8;
  id<MTLComputePipelineState> pso = nil;
  id<MTLTexture> out = nil;
  id<MTLBuffer> uniforms = nil;
  id<MTL4ArgumentTable> args = nil;
  unsigned slot = 0;
};

struct WarpFrame {
  bool on = false;
  id<MTLTexture> depth = nil, hudless = nil;
  id<MTLResidencySet> set = nil;
  uint32_t render_w = 0, render_h = 0;
  float clip_to_prev[16] = {};
};

void warp_watch_mouse(void (*moved)(double dx, double dy));
void warp_center_shift(const float clip_to_prev[16], bool depth_reversed, float *x, float *y);
WarpFrame dxm_warp_begin(const float clip_to_prev[16], bool depth_reversed, bool reset, id<MTLTexture> src,
                         id<MTLTexture> depth, id<MTLTexture> hudless, uint32_t render_w, uint32_t render_h, double t_input);
id<MTLTexture> dxm_warp_apply(Device *d, id<MTL4CommandBuffer> cb, id<MTLTexture> tex, id<MTLTexture> full, const WarpFrame &f);
void dxm_warp_destroy_device(Device *d);

}
