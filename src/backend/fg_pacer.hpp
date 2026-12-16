#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace d3d12mtl::backend {

struct FgPacer {
  static constexpr int kWin = 12;

  double dt_ring[kWin] = {};
  int dt_count = 0;
  int dt_head = 0;
  double last_real_t = 0.0;
  double smooth_period = 0.0;

  double refresh_hz = 120.0;
  double vblank_s = 1.0 / 120.0;
  double last_presented_t = 0.0;
  int vrr_hits = 0;
  int fixed_hits = 0;
  bool is_vrr = false;
  uint64_t reordered_presents = 0;

  double vblank_acc = 0.0;
  double prev_period = 0.0;
  int prev_mult = 0;

  void reset() {
    dt_count = 0;
    dt_head = 0;
    last_real_t = 0.0;
    smooth_period = 0.0;
    vblank_acc = 0.0;
    prev_period = 0.0;
    prev_mult = 0;
  }

  void set_refresh_hz(double hz) {
    if (hz >= 24.0 && hz <= 360.0 && std::isfinite(hz)) {
      if (std::fabs(hz - refresh_hz) > 0.5) {
        refresh_hz = hz;
        vblank_s = 1.0 / hz;
        vrr_hits = 0;
        fixed_hits = 0;
        is_vrr = false;
        vblank_acc = 0.0;
      }
    }
  }

  double record_real_arrival(double now_s, double prev_backlog_s, double engine_ft_ms = 0.0) {
    if (last_real_t > 0.0) {
      const double raw_dt = now_s - last_real_t;
      if (raw_dt > 0.25) {

        dt_count = 0;
        dt_head = 0;
        smooth_period = 0.0;
      } else if (raw_dt > 0.0005) {
        const double unthrottled = std::clamp(raw_dt - std::max(0.0, prev_backlog_s), 0.003, 0.200);
        dt_ring[dt_head] = unthrottled;
        dt_head = (dt_head + 1) % kWin;
        if (dt_count < kWin) dt_count++;

        double tmp[kWin];
        for (int i = 0; i < dt_count; ++i) tmp[i] = dt_ring[i];
        std::sort(tmp, tmp + dt_count);

        int lo = 0, hi = dt_count;
        if (dt_count >= 8) { lo = 2; hi = dt_count - 2; }
        else if (dt_count >= 4) { lo = 1; hi = dt_count - 1; }
        double sum = 0.0;
        for (int i = lo; i < hi; ++i) sum += tmp[i];
        const double trimmed = sum / (double)std::max(1, hi - lo);

        if (smooth_period <= 0.0) {
          smooth_period = trimmed;
        } else {
          const double rel = std::fabs(trimmed - smooth_period) / std::max(smooth_period, 1e-4);
          const double beta = rel > 0.15 ? 0.35 : 0.25;
          smooth_period += beta * (trimmed - smooth_period);
        }
      }
    }
    last_real_t = now_s;
    if (smooth_period > 0.0) return smooth_period;
    if (engine_ft_ms > 0.5 && engine_ft_ms < 250.0) return engine_ft_ms * 0.001;
    return 1.0 / 60.0;
  }

  void note_presented_time(double presented_t) {
    if (presented_t <= 0.0 || !std::isfinite(presented_t)) return;
    if (last_presented_t > 0.0) {
      if (presented_t + 0.0002 < last_presented_t) {
        reordered_presents++;
      }
      const double dt = presented_t - last_presented_t;
      if (dt > vblank_s * 1.15 && dt < 0.100) {
        const double nearest = std::round(dt / vblank_s) * vblank_s;
        const double err = std::fabs(dt - nearest);
        if (err > 0.0014) {
          vrr_hits = std::min(vrr_hits + 2, 20);
          fixed_hits = std::max(fixed_hits - 2, 0);
        } else if (err < 0.0007) {
          fixed_hits = std::min(fixed_hits + 1, 20);
          vrr_hits = std::max(vrr_hits - 1, 0);
        }
        if (vrr_hits >= 6) is_vrr = true;
        else if (fixed_hits >= 16) is_vrr = false;
      }
    }
    last_presented_t = presented_t;
  }

  void plan_frame_steps(double period_s, int mult, double backlog_s, int pending_jobs, double out_steps[4],
                        int low_latency_mode = 0) {
    mult = std::clamp(mult, 2, 4);
    for (int k = 0; k < 4; ++k) out_steps[k] = 0.0;

    double eff_period = std::clamp(period_s, 0.003, 0.250);
    const double backlog_thresh = low_latency_mode >= 1 ? 0.0010 : 0.0015;
    if (backlog_s > backlog_thresh) {
      const double drain_frac = low_latency_mode >= 2 ? 0.65 : (low_latency_mode >= 1 ? 0.58 : 0.50);
      eff_period = std::max(0.003, eff_period - std::min(backlog_s * drain_frac, vblank_s * 0.60));
    }

    double raw_step = eff_period / (double)mult;
    if (pending_jobs >= 1) {

      const double trim_frac = low_latency_mode >= 1 ? 0.14 : 0.08;
      const double trim_cap = low_latency_mode >= 1 ? 0.45 : 0.30;
      raw_step = std::max(0.0, raw_step - std::min(raw_step * trim_frac, vblank_s * trim_cap));
    }

    if (mult != prev_mult || (prev_period > 0.0 && std::fabs(eff_period - prev_period) > 0.025)) {
      vblank_acc = 0.0;
    }
    prev_mult = mult;
    prev_period = eff_period;

    const double free_run_ratio = low_latency_mode >= 2 ? 1.08 : 1.03;
    if (raw_step <= vblank_s * free_run_ratio) {
      vblank_acc = 0.0;
      return;
    }

    if (is_vrr) {
      const double dur = std::clamp(raw_step - 0.00015, 0.0, 0.085);
      for (int k = 0; k < mult; ++k) out_steps[k] = dur;
      if (low_latency_mode >= 2 && mult >= 2) {

        out_steps[mult - 1] = std::max(0.0, out_steps[mult - 1] * 0.58);
      }
      vblank_acc = 0.0;
      return;
    }

    double desired_ticks = raw_step / vblank_s;
    const double nearest_i = std::round(desired_ticks);
    if (nearest_i >= 2.0 && std::fabs(desired_ticks - nearest_i) < 0.025) {
      desired_ticks = nearest_i;
      vblank_acc *= 0.5;
    }

    const double wake_margin = low_latency_mode >= 1 ? 0.45 : 0.38;
    for (int k = 0; k < mult; ++k) {
      vblank_acc += desired_ticks;
      const int ticks = std::max(1, (int)std::floor(vblank_acc + 0.4999));
      vblank_acc = std::clamp(vblank_acc - (double)ticks, -0.75, 0.75);
      out_steps[k] = (ticks <= 1) ? 0.0 : std::clamp(((double)ticks - wake_margin) * vblank_s, 0.0, 0.085);
    }

    if (low_latency_mode >= 2 && mult >= 2 && out_steps[mult - 1] > 0.0 &&
        (raw_step <= vblank_s * 2.5 || pending_jobs >= 1)) {
      out_steps[mult - 1] = std::max(0.0, out_steps[mult - 1] - vblank_s);
    }
  }
};

}
