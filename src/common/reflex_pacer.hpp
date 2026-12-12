// SPDX-License-Identifier: LGPL-2.1-or-later
// Clean-room Reflex Latency Pacer (32-frame sliding-minimum present-hold -> pre-input sleep)
// and Schmitt-trigger UI/Fullscreen-Menu Frame Generation auto-pause hysteresis (80% / 90%).
#pragma once

#include <algorithm>
#include <cstdint>

namespace d3d12mtl {

// Schmitt-trigger hysteresis over a 32x32 = 1,024-tile screen UI coverage detector:
//   - Pauses Frame Generation (showing crisp real frames) when UI covers > 90% (> 921 / 1024 tiles)
//   - Resumes Frame Generation only when UI coverage drops to <= 80% (<= 819 / 1024 tiles)
// Eliminates scrolling text / map / inventory ghosting with zero boundary flicker.
struct FgMenuHysteresis {
  static constexpr uint32_t kTotalTiles = 1024u;
  static constexpr uint32_t kPauseThresholdTiles  = 921u; // 0x399: > 90.0% pauses FG
  static constexpr uint32_t kResumeThresholdTiles = 819u; // 0x333: <= 80.0% resumes FG

  bool paused = false;
  uint32_t last_tiles = 0;

  void reset() {
    paused = false;
    last_tiles = 0;
  }

  // Returns true whenever `paused` transitioned on this update.
  bool update(uint32_t covered_tiles) {
    covered_tiles = std::min(covered_tiles, kTotalTiles);
    last_tiles = covered_tiles;
    if (!paused && covered_tiles > kPauseThresholdTiles) {
      paused = true;
      return true;
    }
    if (paused && covered_tiles <= kResumeThresholdTiles) {
      paused = false;
      return true;
    }
    return false;
  }

  uint32_t coverage_percent() const {
    return (last_tiles * 100u) >> 10u;
  }
};

// Closed-loop 16-frame outlier-resistant Reflex latency pacer:
// Shifts display/VSync/FG-drawable stall time from Present (after rendering, stale input)
// to pre-input sleep (before game input sampling, fresh mouse/controller input) while ignoring
// isolated 1-frame Wine/FEX CPU spikes and backing off immediately if sustained load grows.
struct ReflexPacer {
  static constexpr int kWin = 16;
  static constexpr uint64_t kSafetyMarginUs        = 600;   // keep ~0.60 ms cushion in Present (Reflex On)
  static constexpr uint64_t kLowHoldBackoffUs      = 200;   // backoff immediately if Present held < 0.20 ms while sleeping
  static constexpr uint64_t kBoostSafetyMarginUs   = 300;   // tighter ~0.30 ms cushion in Present (Reflex On + Boost)
  static constexpr uint64_t kBoostLowHoldBackoffUs = 100;   // backoff immediately if Present held < 0.10 ms in Boost
  static constexpr uint64_t kMaxSleepUs            = 50000; // 50 ms hard cap
  static constexpr int kMinSamples                 = 4;     // warmup samples after init/reset

  uint64_t slack_ring[kWin] = {};
  int count = 0;
  int head = 0;
  bool boost = false;

  void set_boost(bool b) { boost = b; }
  uint64_t safety_margin_us() const { return boost ? kBoostSafetyMarginUs : kSafetyMarginUs; }
  uint64_t low_hold_backoff_us() const { return boost ? kBoostLowHoldBackoffUs : kLowHoldBackoffUs; }

  uint64_t next_sleep_us = 0;
  uint64_t pending_slept_us = 0;
  uint64_t last_slept_us = 0;
  uint64_t last_hold_us = 0;
  uint64_t last_present_t_us = 0;
  uint64_t smooth_dt_us = 0;

  uint64_t resets = 0;
  uint64_t backoffs = 0;

  void reset(bool count_event = false) {
    count = 0;
    head = 0;
    next_sleep_us = 0;
    pending_slept_us = 0;
    smooth_dt_us = 0;
    if (count_event) resets++;
  }

  // Called once per real Present completion with current timestamp and pure stall time inside Present.
  void on_present_complete(uint64_t now_us, uint64_t held_in_present_us) {
    const uint64_t slept_us = pending_slept_us;
    pending_slept_us = 0;
    last_slept_us = slept_us;
    last_hold_us = held_in_present_us;

    if (last_present_t_us > 0 && now_us > last_present_t_us) {
      const uint64_t dt_us = now_us - last_present_t_us;
      // Pause, loading screen, or major frame-time regime jump -> flush stale slack window.
      if (dt_us > 125000ull ||
          (smooth_dt_us > 0 && dt_us > smooth_dt_us * 2ull && (dt_us - smooth_dt_us) > 12000ull)) {
        reset(true);
        last_present_t_us = now_us;
        return;
      }
      smooth_dt_us = (smooth_dt_us == 0) ? dt_us : ((smooth_dt_us * 7ull + dt_us) / 8ull);
    }
    last_present_t_us = now_us;

    // Immediate backoff if pre-input sleep consumed almost all Present cushion (workload grew heavier).
    // Cap counted sleep to the planned budget (next_sleep_us) so macOS timer-coalescing oversleep
    // (+0.5..2.0 ms) can never inflate total_slack and ratchet sleep upward into a runaway latch.
    const uint64_t margin_us = safety_margin_us();
    const uint64_t low_backoff_us = low_hold_backoff_us();
    bool backed_off = false;
    const uint64_t counted_slept = (next_sleep_us > 0) ? std::min(slept_us, next_sleep_us) : slept_us;
    uint64_t total_slack = std::min<uint64_t>(kMaxSleepUs + margin_us, counted_slept + held_in_present_us);
    if (slept_us > 0 && held_in_present_us < low_backoff_us) {
      const uint64_t deficit = margin_us - held_in_present_us;
      const uint64_t cut = (held_in_present_us == 0)
                               ? std::max<uint64_t>(deficit, counted_slept / 4ull)
                               : deficit;
      const uint64_t trimmed = (counted_slept > cut) ? (counted_slept - cut) : 0ull;
      next_sleep_us = std::min(next_sleep_us, trimmed);
      const uint64_t cap_slack = trimmed + margin_us;
      for (int i = 0; i < count; ++i) {
        if (slack_ring[i] > cap_slack) slack_ring[i] = cap_slack;
      }
      total_slack = std::min(total_slack, cap_slack);
      backoffs++;
      backed_off = true;
    }

    slack_ring[head] = total_slack;
    head = (head + 1) & (kWin - 1);
    if (count < kWin) count++;

    if (count < kMinSamples) {
      next_sleep_us = 0;
      return;
    }

    uint64_t tmp[kWin];
    for (int i = 0; i < count; ++i) tmp[i] = slack_ring[i];
    std::sort(tmp, tmp + count);
    // Reject isolated 1-frame Wine/FEX CPU spikes (2nd-smallest in On, 3rd-smallest in Boost)
    // while sustained workload growth still triggers immediate low_hold_backoff above.
    const int rank = (boost && count >= 10) ? 2 : (count >= 8 ? 1 : 0);
    const uint64_t min_slack = tmp[rank];

    const uint64_t target = (min_slack > margin_us)
                                ? std::min<uint64_t>(min_slack - margin_us, kMaxSleepUs)
                                : 0ull;
    if (target <= next_sleep_us || backed_off) {
      next_sleep_us = target;
    } else {
      const uint64_t step = std::max<uint64_t>(600ull, ((target - next_sleep_us) * 3ull) / 4ull);
      next_sleep_us = std::min(target, next_sleep_us + step);
    }
  }

  // Called inside NvAPI_D3D_Sleep / slReflexSleep right before game input sampling.
  // Combines automatic Present-slack shifting with any explicit Reflex FPS-cap remainder.
  uint64_t plan_pre_input_sleep_us(uint64_t explicit_cap_rem_us = 0) const {
    return std::min<uint64_t>(kMaxSleepUs, std::max(next_sleep_us, explicit_cap_rem_us));
  }

  void note_slept_before_input(uint64_t actual_slept_us) {
    pending_slept_us = std::min<uint64_t>(kMaxSleepUs, actual_slept_us);
    last_slept_us = pending_slept_us;
  }
};

} // namespace d3d12mtl
