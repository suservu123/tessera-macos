// SPDX-License-Identifier: LGPL-2.1-or-later
// Exhaustive closed-loop simulation & regression test for FgPacer (src/backend/fg_pacer.hpp).
// Simulates realistic CoreAnimation CAMetalLayer (fixed-VBlank 60/120/144 Hz AND continuous VRR,
// maximumDrawableCount=3) across 5..120 fps, 2x/3x/4x FG, traversal spikes, and jittery game frametimes,
// comparing new FgPacer against the old relative-step + asymmetric-EMA baseline.
#include "fg_pacer.hpp"
#include "reflex_pacer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <vector>

using d3d12mtl::backend::FgPacer;

namespace {

struct SimResult {
  double real_fps = 0.0;
  double shown_fps = 0.0;
  double dt_mean_ms = 0.0;
  double dt_sd_ms = 0.0;
  double dt_p99_ms = 0.0;
  double gen_real_asym_ms = 0.0;
  double avg_backlog_ms = 0.0;
  uint64_t reordered = 0;
};

// Simulates CoreAnimation's 3-drawable swapchain queue + presentAfterMinimumDuration semantics.
static SimResult simulate(double game_fps, int mult, double refresh_hz, bool vrr, bool use_new_pacer,
                          bool inject_jitter, bool inject_spike, int low_latency_mode = 0) {
  const double vblank = 1.0 / refresh_hz;
  const double base_period = 1.0 / game_fps;

  FgPacer pacer;
  pacer.set_refresh_hz(refresh_hz);

  // Old pacer baseline state (exact logic from framegen.mm before v5.0)
  double old_last = 0.0, old_period = 0.0;

  double game_t = 0.0;
  double prev_backlog = 0.0;
  double last_shown_t = 0.0;
  std::deque<double> inflight_scanout_done; // models maximumDrawableCount = 3
  constexpr size_t kMaxDrawables = 3;

  std::vector<double> all_dts, gen_dts, real_dts;
  double backlog_sum = 0.0;
  uint64_t reordered = 0;
  const int warmup = 25;
  const int n_frames = 180;

  for (int f = 0; f < warmup + n_frames; ++f) {
    // Deterministic pseudo-jitter + optional 100 ms traversal spike
    double ft = base_period;
    if (inject_jitter) {
      const double j = ((f % 4 == 0) ? -0.14 : (f % 4 == 1) ? 0.16 : (f % 4 == 2) ? -0.10 : 0.08);
      ft *= (1.0 + j);
    }
    if (inject_spike && f == warmup + 45) {
      ft = 0.105; // 105 ms shader-compile / traversal hitch
    }

    // Advance game clock by render time, then wait if presenter backlogged all drawables
    double arrival_t = game_t + ft;
    double this_backlog = 0.0;

    // Estimate smoothed period
    double eff_period = 0.0;
    if (use_new_pacer) {
      eff_period = pacer.record_real_arrival(arrival_t, prev_backlog, ft * 1000.0);
    } else {
      if (old_last > 0.0) {
        const double dt = std::clamp((arrival_t - old_last) - prev_backlog, 0.003, 0.12);
        const double alpha = (old_period > 0.0 && dt < old_period) ? 0.45 : 0.20;
        old_period = old_period > 0.0 ? old_period * (1.0 - alpha) + dt * alpha : dt;
      }
      old_last = arrival_t;
      eff_period = old_period > 0.0 ? old_period : base_period;
    }

    double steps[4] = {};
    if (use_new_pacer) {
      pacer.plan_frame_steps(eff_period, mult, prev_backlog, 0, steps, low_latency_mode);
    } else {
      const double raw_step = eff_period / (double)mult;
      const double s = raw_step <= (1.0 / 90.0) ? 0.0 : std::clamp(raw_step - 0.0028, 0.0, 0.045);
      for (int k = 0; k < mult; ++k) steps[k] = s;
    }

    // Schedule each of the `mult` drawables (gen0..gen_{m-2}, real)
    double ready_t = arrival_t + 0.0015; // FG GPU finishes ~1.5 ms after real frame
    double worker_t = arrival_t;
    for (int k = 0; k < mult; ++k) {
      // nextDrawable blocks until < 3 drawables are in-flight
      if (inflight_scanout_done.size() >= kMaxDrawables) {
        const double free_t = inflight_scanout_done.front();
        inflight_scanout_done.pop_front();
        if (free_t > worker_t) worker_t = free_t;
      }
      const double earliest = std::max({ready_t, worker_t, last_shown_t + steps[k]});
      double shown_t = earliest;
      if (!vrr) {
        // Fixed refresh grid: snaps to first VBlank >= earliest (strictly > last_shown_t)
        const double min_next = last_shown_t > 0.0 ? (last_shown_t + vblank * 0.5) : 0.0;
        const double target = std::max(earliest, min_next);
        shown_t = std::ceil((target - 1e-9) / vblank) * vblank;
      } else {
        // Continuous VRR: can present at any time >= last_shown_t + vblank (min interval = 1/max_hz)
        if (last_shown_t > 0.0 && shown_t < last_shown_t + vblank) shown_t = last_shown_t + vblank;
      }

      if (last_shown_t > 0.0 && shown_t + 1e-6 < last_shown_t) reordered++;
      if (use_new_pacer) pacer.note_presented_time(shown_t);

      if (f >= warmup && last_shown_t > 0.0) {
        const double dt_ms = (shown_t - last_shown_t) * 1000.0;
        all_dts.push_back(dt_ms);
        if (k == mult - 1) real_dts.push_back(dt_ms);
        else gen_dts.push_back(dt_ms);
      }

      last_shown_t = shown_t;
      inflight_scanout_done.push_back(shown_t + vblank);
    }

    // With double-buffered worker (sem=2 on new, sem=1 on old), game stalls if worker exceeded arrival
    const double stall_margin = use_new_pacer ? base_period : 0.0;
    if (worker_t > arrival_t + stall_margin) {
      this_backlog = worker_t - (arrival_t + stall_margin);
    }
    game_t = arrival_t + this_backlog;
    prev_backlog = this_backlog;
    if (f >= warmup) backlog_sum += this_backlog * 1000.0;
  }

  SimResult r{};
  const double total_s = [&] {
    double s = 0.0;
    for (double d : all_dts) s += d * 0.001;
    return s;
  }();
  r.shown_fps = total_s > 0.0 ? (double)all_dts.size() / total_s : 0.0;
  r.real_fps = r.shown_fps / (double)mult;
  double sum = 0.0, sum2 = 0.0;
  for (double d : all_dts) { sum += d; sum2 += d * d; }
  r.dt_mean_ms = sum / (double)all_dts.size();
  r.dt_sd_ms = std::sqrt(std::max(0.0, sum2 / (double)all_dts.size() - r.dt_mean_ms * r.dt_mean_ms));
  auto sorted = all_dts;
  std::sort(sorted.begin(), sorted.end());
  r.dt_p99_ms = sorted[std::min(sorted.size() - 1, (size_t)(sorted.size() * 0.99))];

  double gm = 0.0, rm = 0.0;
  for (double d : gen_dts) gm += d;
  for (double d : real_dts) rm += d;
  gm /= (double)std::max<size_t>(1, gen_dts.size());
  rm /= (double)std::max<size_t>(1, real_dts.size());
  r.gen_real_asym_ms = std::fabs(gm - rm);
  r.avg_backlog_ms = backlog_sum / (double)n_frames;
  r.reordered = reordered + pacer.reordered_presents;
  return r;
}

} // namespace

int main() {
  struct Case {
    const char *name;
    double game_fps;
    int mult;
    double hz;
    bool vrr;
    bool jitter;
    bool spike;
    double min_real_fps_ratio; // new real_fps must stay >= ratio * min(game_fps, hz/mult)
    double max_sd_ms;
  };

  const Case cases[] = {
      {"120Hz_30fps_2x_flat",        30.0, 2, 120.0, false, false, false, 0.98, 0.10},
      {"120Hz_20fps_3x_flat",        20.0, 3, 120.0, false, false, false, 0.98, 0.10},
      {"120Hz_29.5fps_3x_cliff",     29.5, 3, 120.0, false, false, false, 0.96, 4.50},
      {"120Hz_40fps_2x_cliff",       40.0, 2, 120.0, false, false, false, 0.96, 4.50},
      {"120Hz_45fps_2x_jitter",      45.0, 2, 120.0, false, true,  false, 0.95, 5.20},
      {"120Hz_30fps_3x_jitter_spike",30.0, 3, 120.0, false, true,  true,  0.94, 6.80},
      {"120Hz_15fps_3x_lowfps",      15.0, 3, 120.0, false, false, false, 0.96, 4.50},
      {"120Hz_5fps_3x_ultralow",      5.0, 3, 120.0, false, false, false, 0.96, 1.50},
      {"60Hz_25fps_2x_cliff",        25.0, 2,  60.0, false, false, false, 0.96, 8.50},
      {"144Hz_48fps_3x_flat",        48.0, 3, 144.0, false, false, false, 0.98, 0.10},
      {"VRR120_40fps_2x_flat",       40.0, 2, 120.0, true,  false, false, 0.98, 0.50},
      {"VRR120_33fps_3x_flat",       33.0, 3, 120.0, true,  false, false, 0.98, 0.80},
      {"120Hz_25fps_4x_quad",        25.0, 4, 120.0, false, false, false, 0.96, 4.50},
  };

  printf("====================================================================================================\n");
  printf("  DXM-FG PACER VERIFICATION (Old Relative+AsymEMA vs New Closed-Loop Bresenham/VRR FgPacer)\n");
  printf("====================================================================================================\n");

  bool all_ok = true;
  for (const auto &c : cases) {
    SimResult old_r = simulate(c.game_fps, c.mult, c.hz, c.vrr, false, c.jitter, c.spike);
    SimResult new_r = simulate(c.game_fps, c.mult, c.hz, c.vrr, true,  c.jitter, c.spike);

    const double cap_real = std::min(c.game_fps, c.hz / (double)c.mult);
    bool pass = (new_r.reordered == 0) &&
                (new_r.real_fps >= cap_real * c.min_real_fps_ratio) &&
                (new_r.dt_sd_ms <= c.max_sd_ms);
    if (!pass) all_ok = false;

    printf("%-28s | OLD: %5.1f->%5.1f fps sd=%5.2f p99=%5.1f asym=%4.1f bklg=%4.1f | "
           "NEW: %5.1f->%5.1f fps sd=%5.2f p99=%5.1f asym=%4.1f bklg=%4.1f ord=%llu [%s]\n",
           c.name,
           old_r.real_fps, old_r.shown_fps, old_r.dt_sd_ms, old_r.dt_p99_ms, old_r.gen_real_asym_ms, old_r.avg_backlog_ms,
           new_r.real_fps, new_r.shown_fps, new_r.dt_sd_ms, new_r.dt_p99_ms, new_r.gen_real_asym_ms, new_r.avg_backlog_ms,
           (unsigned long long)new_r.reordered, pass ? "PASS" : "FAIL");
  }

  if (!all_ok) {
    fprintf(stderr, "m4_fg_pacer: ONE OR MORE SUITES FAILED\n");
    return 1;
  }

  // ---- Suite B: ReflexPacer 32-frame sliding-minimum closed-loop & FgMenuHysteresis 80%/90% ----
  {
    d3d12mtl::ReflexPacer rp;
    uint64_t t_us = 1000000ull;

    // 1. GPU-bound (uncapped 38 fps, ~100 us Present hold) -> must sleep 0 us (0 FPS penalty).
    for (int i = 0; i < 12; ++i) {
      uint64_t s = rp.plan_pre_input_sleep_us(0);
      rp.note_slept_before_input(s);
      t_us += 26300ull;
      rp.on_present_complete(t_us, 100ull);
      if (s != 0) {
        fprintf(stderr, "FAIL [ReflexPacer GPU-bound]: slept %llu us instead of 0\n", (unsigned long long)s);
        return 1;
      }
    }

    // 2. Display-capped 60 real FPS (120 Hz 2x FG: 16,667 us period, 11,000 us render -> 5,667 us total slack).
    rp.reset(false);
    uint64_t final_sleep = 0, final_hold = 0;
    for (int i = 0; i < 20; ++i) {
      uint64_t s = rp.plan_pre_input_sleep_us(0);
      rp.note_slept_before_input(s);
      uint64_t hold = (5667ull > s) ? (5667ull - s) : 0ull;
      t_us += 16667ull;
      rp.on_present_complete(t_us, hold);
      final_sleep = s;
      final_hold = hold;
    }
    if (final_sleep < 4850ull || final_sleep > 5250ull || final_hold < 450ull || final_hold > 800ull) {
      fprintf(stderr, "FAIL [ReflexPacer ClosedLoop]: sleep=%llu us hold=%llu us (expected ~5067 / ~600)\n",
              (unsigned long long)final_sleep, (unsigned long long)final_hold);
      return 1;
    }

    // 2b. Isolated 1-frame Wine/FEX CPU spike (slack drops to 500 us on 1 frame) must NOT nuke sleep to 0!
    rp.note_slept_before_input(0);
    t_us += 16667ull;
    rp.on_present_complete(t_us, 500ull);
    const uint64_t after_fex_spike = rp.plan_pre_input_sleep_us(0);
    if (after_fex_spike < 4500ull) {
      fprintf(stderr, "FAIL [ReflexPacer FEX 1-Frame Spike Immunity]: sleep collapsed to %llu us (expected >= 4500)\n",
              (unsigned long long)after_fex_spike);
      return 1;
    }

    // 3. Sudden GPU workload spike (Present hold drops to 80 us while sleeping ~5067 us) -> immediate backoff!
    uint64_t pre_spike_sleep = rp.plan_pre_input_sleep_us(0);
    rp.note_slept_before_input(pre_spike_sleep);
    t_us += 16667ull;
    rp.on_present_complete(t_us, 80ull);
    uint64_t post_spike_sleep = rp.plan_pre_input_sleep_us(0);
    if (rp.backoffs < 1 || post_spike_sleep >= pre_spike_sleep - 350ull) {
      fprintf(stderr, "FAIL [ReflexPacer Backoff]: backoffs=%llu pre=%llu post=%llu\n",
              (unsigned long long)rp.backoffs, (unsigned long long)pre_spike_sleep, (unsigned long long)post_spike_sleep);
      return 1;
    }

    // 4. Pause / loading gap (>125 ms) -> immediate reset to 0 sleep.
    t_us += 250000ull;
    rp.on_present_complete(t_us, 5000ull);
    if (rp.resets < 1 || rp.plan_pre_input_sleep_us(0) != 0) {
      fprintf(stderr, "FAIL [ReflexPacer Reset]: resets=%llu next=%llu\n",
              (unsigned long long)rp.resets, (unsigned long long)rp.plan_pre_input_sleep_us(0));
      return 1;
    }

    // 5. ReflexPacer On + Boost (300 us cushion vs 600 us On, plus immediate backoff on hold < 100 us).
    rp.reset(false);
    rp.set_boost(true);
    uint64_t boost_sleep = 0, boost_hold = 0;
    for (int i = 0; i < 20; ++i) {
      uint64_t s = rp.plan_pre_input_sleep_us(0);
      rp.note_slept_before_input(s);
      uint64_t hold = (5667ull > s) ? (5667ull - s) : 0ull;
      t_us += 16667ull;
      rp.on_present_complete(t_us, hold);
      boost_sleep = s;
      boost_hold = hold;
    }
    if (boost_sleep <= final_sleep || boost_sleep < 5200ull || boost_sleep > 5500ull ||
        boost_hold < 180ull || boost_hold > 480ull) {
      fprintf(stderr, "FAIL [ReflexPacer Boost]: sleep=%llu us hold=%llu us (expected > %llu, ~5367 / ~300)\n",
              (unsigned long long)boost_sleep, (unsigned long long)boost_hold, (unsigned long long)final_sleep);
      return 1;
    }
    const uint64_t b_before = rp.backoffs;
    uint64_t b_pre = rp.plan_pre_input_sleep_us(0);
    rp.note_slept_before_input(b_pre);
    t_us += 16667ull;
    rp.on_present_complete(t_us, 50ull);
    if (rp.backoffs <= b_before || rp.plan_pre_input_sleep_us(0) >= b_pre - 180ull) {
      fprintf(stderr, "FAIL [ReflexPacer Boost Backoff]: backoffs=%llu pre=%llu post=%llu\n",
              (unsigned long long)rp.backoffs, (unsigned long long)b_pre, (unsigned long long)rp.plan_pre_input_sleep_us(0));
      return 1;
    }

    // 5b. Timer oversleep anti-runaway: if OS timer coalescing oversleeps by +1200 us while Present
    // hold drops to 0 (uncapped / GPU-bound), sleep must decay cleanly to 0 (never ratchet toward 50 ms!).
    rp.reset(false);
    rp.set_boost(false);
    for (int i = 0; i < 10; ++i) {
      uint64_t s = rp.plan_pre_input_sleep_us(0);
      rp.note_slept_before_input(s);
      uint64_t hold = (5667ull > s) ? (5667ull - s) : 0ull;
      t_us += 16667ull;
      rp.on_present_complete(t_us, hold);
    }
    const uint64_t os_start = rp.plan_pre_input_sleep_us(0);
    for (int i = 0; i < 30; ++i) {
      uint64_t s = rp.plan_pre_input_sleep_us(0);
      rp.note_slept_before_input(s > 0 ? s + 1200ull : 0ull);
      t_us += 16667ull;
      rp.on_present_complete(t_us, 0ull);
    }
    const uint64_t os_end = rp.plan_pre_input_sleep_us(0);
    if (os_start < 4000ull || os_end != 0ull) {
      fprintf(stderr, "FAIL [ReflexPacer Oversleep Anti-Runaway]: start=%llu us end=%llu us (expected >=4000 -> 0)\n",
              (unsigned long long)os_start, (unsigned long long)os_end);
      return 1;
    }

    // 6. FgPacer low_latency_mode=1 (On) & 2 (Boost): 0 reorder, full base FPS, and real-frame trim at 35 fps & 45 fps!
    {
      SimResult ll1_40 = simulate(40.0, 2, 120.0, false, true, false, false, 1);
      SimResult ll2_40 = simulate(40.0, 2, 120.0, false, true, false, false, 2);
      SimResult ll2_35 = simulate(35.0, 2, 120.0, false, true, false, false, 2);
      SimResult ll2_vrr = simulate(40.0, 2, 120.0, true,  true, false, false, 2);
      if (ll1_40.reordered != 0 || ll2_40.reordered != 0 || ll2_35.reordered != 0 || ll2_vrr.reordered != 0 ||
          ll1_40.real_fps < 38.5 || ll2_40.real_fps < 38.5 || ll2_35.real_fps < 33.5 || ll2_vrr.real_fps < 38.5) {
        fprintf(stderr, "FAIL [FgPacer LowLatency]: ll1=%.1f ll2=%.1f ll2_35=%.1f vrr2=%.1f\n",
                ll1_40.real_fps, ll2_40.real_fps, ll2_35.real_fps, ll2_vrr.real_fps);
        return 1;
      }
      FgPacer fp_on, fp_boost;
      fp_on.set_refresh_hz(120.0);
      fp_boost.set_refresh_hz(120.0);
      double sum_on_real = 0.0, sum_boost_real = 0.0;
      for (int f = 0; f < 10; ++f) {
        double st_on[4] = {}, st_boost[4] = {};
        fp_on.plan_frame_steps(1.0 / 35.0, 2, 0.0, 0, st_on, 1);
        fp_boost.plan_frame_steps(1.0 / 35.0, 2, 0.0, 0, st_boost, 2);
        sum_on_real += st_on[1];
        sum_boost_real += st_boost[1];
      }
      if (sum_boost_real >= sum_on_real) {
        fprintf(stderr, "FAIL [FgPacer Boost RealTrim 35fps]: on=%.4f boost=%.4f (expected boost < on)\n",
                sum_on_real / 10.0, sum_boost_real / 10.0);
        return 1;
      }
      printf("PASS [AppleLowLatency_DXM_LL_v2]: On sleep=%llu us, FEX-spike=%llu us, Boost sleep=%llu us, FgBoost35 avg_real_step=%.2f ms (vs On %.2f ms)\n",
             (unsigned long long)final_sleep, (unsigned long long)after_fex_spike,
             (unsigned long long)boost_sleep, (sum_boost_real / 10.0) * 1000.0, (sum_on_real / 10.0) * 1000.0);
    }

    // 7. FgMenuHysteresis 80% / 90% Schmitt-trigger check.
    d3d12mtl::FgMenuHysteresis mh;
    if (mh.update(180) || mh.paused) { fprintf(stderr, "FAIL [MenuHyst 17%%]\n"); return 1; }
    if (mh.update(880) || mh.paused) { fprintf(stderr, "FAIL [MenuHyst 85%% rising]\n"); return 1; }
    if (!mh.update(950) || !mh.paused) { fprintf(stderr, "FAIL [MenuHyst 92%% pause]\n"); return 1; }
    if (mh.update(860) || !mh.paused) { fprintf(stderr, "FAIL [MenuHyst 84%% hold]\n"); return 1; }
    if (!mh.update(200) || mh.paused) { fprintf(stderr, "FAIL [MenuHyst 19%% resume]\n"); return 1; }

    printf("PASS [ReflexPacer_32Min_ClosedLoop & FgMenuHysteresis_80_90]: sleep=%llu us, hold=%llu us, backoffs=%llu, resets=%llu\n",
           (unsigned long long)final_sleep, (unsigned long long)final_hold,
           (unsigned long long)rp.backoffs, (unsigned long long)rp.resets);
  }

  printf("m4_fg_pacer: ALL %zu PACING + REFLEX + MENU HYSTERESIS SUITES PASSED\n", sizeof(cases) / sizeof(cases[0]));
  return 0;
}
