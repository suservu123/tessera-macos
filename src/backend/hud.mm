#include "backend.hpp"
#include "present_internal.hpp"
#include "pso_qos.hpp"
#include "../common/hud_common.hpp"
#include <atomic>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace d3d12mtl::backend {

namespace {
std::atomic<uint64_t> g_hud_up{0};
std::atomic<uint32_t> g_hud_up_flags{0};
std::atomic<double> g_hud_up_time{0};
std::atomic<int> g_hud_ll_mode{-1};
std::atomic<float> g_hud_ll_total_ms{0.0f};
std::atomic<float> g_hud_ll_scan_ms{0.0f};

struct FexStats { uint64_t jit_cycles, sigbus, smc, jit_count; bool has_count; };
bool fex_read(FexStats *out) {
  static int fd = -2;
  static const uint8_t *base = nullptr;
  static size_t mapped = 0;
  if (fd == -2) {
    char name[64];
    snprintf(name, sizeof(name), "fex-%d-stats", (int)getpid());
    fd = shm_open(name, O_RDONLY, 0);
  }
  if (fd < 0) return false;
  struct stat st;
  if (fstat(fd, &st) || st.st_size < 64) return false;
  if ((size_t)st.st_size != mapped) {
    if (base) munmap((void *)base, mapped);
    base = (const uint8_t *)mmap(nullptr, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) { base = nullptr; mapped = 0; return false; }
    mapped = (size_t)st.st_size;
  }
  const uint8_t version = base[0];
  uint16_t slot;
  memcpy(&slot, base + 2, 2);
  if (version < 1 || slot < 48) return false;
  *out = {};
  out->has_count = version >= 2 && slot >= 80;
  for (size_t off = 64; off + slot <= mapped; off += slot) {
    const uint8_t *t = base + off;
    uint32_t tid;
    memcpy(&tid, t + 4, 4);
    if (!tid) continue;
    uint64_t v[10] = {};
    memcpy(v, t + 8, std::min<size_t>(sizeof(v), slot - 8));
    out->jit_cycles += v[0];
    out->sigbus += v[2];
    out->smc += v[3];
    if (out->has_count) out->jit_count += v[8];
  }
  return true;
}

uint64_t cycle_frequency() {
  uint64_t f = 0;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
  return f ? f : 24000000;
}

struct D3D12HudState {
  double last = 0;
  uint64_t calls = 0, calls_at_last = 0, gen_at_last = 0;
  FexStats fex_last = {};
  bool fex_have_last = false;
  double cpu_last = 0;
  tessera_hud::Low1Tracker low1;
  bool logged_init = false;
};
D3D12HudState &g_hud = *new D3D12HudState;
}

void hud_tick(uint32_t width, uint32_t height, uint64_t fg_generated, bool fg_paused,
              uint32_t hdr_mode, float edr_headroom, float hdr_max_cll) {
  std::lock_guard<std::mutex> g(tessera_hud::shared_hud_lock());
  auto &svc = tessera_hud::shared_hud_service();
  if (!svc.init("D3D12MTL_HUD_LINES")) return;
  if (!g_hud.logged_init) {
    g_hud.logged_init = true;
    BLOG("HUD lines: on (%s, mode=%s)", svc.modern ? "MTLHUDService" : "_CADeveloperHUDProperties",
         tessera_hud::hud_detail_env_default() ? "opt" : "minimal");
  }

  g_hud.calls++;
  const double now = CACurrentMediaTime();
  g_hud.low1.note_frame(now);
  if (g_hud.last == 0.0) {
    g_hud.last = now;
    g_hud.calls_at_last = g_hud.calls;
    g_hud.gen_at_last = fg_generated;
    tessera_hud::sample_process_cpu_pct(0.0, g_hud.cpu_last);
    tessera_hud::shared_power_telemetry().prime();
    return;
  }
  if (now - g_hud.last < 0.5) return;

  const double dt = now - g_hud.last;
  const uint64_t gen = fg_generated;
  const double real_fps = (double)(g_hud.calls - g_hud.calls_at_last) / dt;
  const double gen_fps = gen >= g_hud.gen_at_last ? (double)(gen - g_hud.gen_at_last) / dt : 0.0;
  g_hud.calls_at_last = g_hud.calls;
  g_hud.gen_at_last = gen;
  g_hud.last = now;

  const bool detail = live_value("D3D12MTL_HUD_DETAIL", tessera_hud::hud_detail_env_default() ? 1.0 : 0.0) != 0.0;
  const bool fg_active = gen_fps > 0.5 && !fg_paused;

  double cpu_mhz = 0.0, cpu_w = 0.0, gpu_mhz = 0.0, gpu_w = 0.0, ior_gpu_busy = -1.0;
  tessera_hud::shared_power_telemetry().sample(dt, &cpu_mhz, &cpu_w, &gpu_mhz, &gpu_w, &ior_gpu_busy);
  const double cpu_pct = tessera_hud::sample_process_cpu_pct(dt, g_hud.cpu_last);

  HudOptStats st{};
  hud_opt_stats(&st);
  const double frames = std::max(1.0, real_fps * dt);
  double gpu_busy_pct = st.gpu_us > 0 ? std::min(100.0, ((double)st.gpu_us / 1e6 / dt) * 100.0) : ior_gpu_busy;
  if (gpu_busy_pct < 0.0) gpu_busy_pct = 0.0;
  pso_qos_note_gpu_busy(gpu_busy_pct);

  const uint64_t up = g_hud_up.load(std::memory_order_relaxed);
  const uint32_t up_flags = g_hud_up_flags.load(std::memory_order_relaxed);
  const bool upscaling = up && (now - g_hud_up_time.load(std::memory_order_relaxed) < 1.0);
  const bool cnn_on = (up_flags & 1u) != 0;
  const uint32_t tier_id = (up_flags >> 1) & 3u;
  const char *tier_label = (tier_id == 1u) ? "DLSS 4"
                         : (tier_id == 2u) ? "FSR 4.1.2"
                                           : (cnn_on ? "DXM-SR" : "MetalFX");
  const unsigned in_w = upscaling ? (unsigned)(up & 0xffff) : width;
  const unsigned in_h = upscaling ? (unsigned)((up >> 16) & 0xffff) : height;
  const unsigned out_w = upscaling ? (unsigned)((up >> 32) & 0xffff) : width;
  const unsigned out_h = upscaling ? (unsigned)((up >> 48) & 0xffff) : height;

  const int fg_mode = fg_effective_mode() >= 3 ? 3 : 2;
  const uint32_t compiling = pso_in_flight();
  char shader_buf[48];
  snprintf(shader_buf, sizeof(shader_buf), "%u shader task%s", compiling, compiling == 1 ? "" : "s");
  char b[96];
  std::vector<tessera_hud::HudLine> lines;

  if (!detail) {

    lines.push_back({"io.github.tessera-macos.api", "D3D12", shader_buf,
                     compiling ? tessera_hud::kHudOrange : UINT32_MAX});

    tessera_hud::format_pct_power(b, sizeof(b), cpu_pct, 0.0, cpu_w, false);
    lines.push_back({"io.github.tessera-macos.cpu", "CPU usage", b, cpu_pct > 90.0 ? tessera_hud::kHudOrange : UINT32_MAX});

    tessera_hud::format_pct_power(b, sizeof(b), gpu_busy_pct, 0.0, gpu_w, false);
    lines.push_back({"io.github.tessera-macos.gpu", "GPU usage", b, gpu_busy_pct > 95.0 ? tessera_hud::kHudOrange : UINT32_MAX});

    if (upscaling) {
      snprintf(b, sizeof(b), "%ux%u", in_w, in_h);
      lines.push_back({"io.github.tessera-macos.sr", tier_label, b, tessera_hud::kHudGreen});
    }

    if (fg_active) {
      snprintf(b, sizeof(b), "%dx", fg_mode);
      lines.push_back({"io.github.tessera-macos.fg", fg_engine_label(), b, tessera_hud::kHudGreen});
    }

    const int ll_mode = g_hud_ll_mode.load(std::memory_order_relaxed);
    const float ll_tot = g_hud_ll_total_ms.load(std::memory_order_relaxed);
    if (ll_mode >= 1) {
      if (ll_tot >= 0.5f) snprintf(b, sizeof(b), "%s  %.0f ms", ll_mode >= 2 ? "Boost" : "On", ll_tot);
      else snprintf(b, sizeof(b), "%s", ll_mode >= 2 ? "Boost" : "On");
      lines.push_back({"io.github.tessera-macos.ll", "DXM-LL", b, tessera_hud::kHudGreen});
    }

    if (hdr_mode != 0) {
      lines.push_back({"io.github.tessera-macos.hdr", "HDR", hdr_mode == 2 ? "HDR10" : "scRGB", tessera_hud::kHudGreen});
    }
  } else {

    lines.push_back({"io.github.tessera-macos.api", "D3D12", shader_buf,
                     compiling ? tessera_hud::kHudOrange : UINT32_MAX});

    FexStats fx;
    if (fex_read(&fx)) {
      if (g_hud.fex_have_last) {
        const double jit_ms = fx.jit_cycles >= g_hud.fex_last.jit_cycles
                                  ? (double)(fx.jit_cycles - g_hud.fex_last.jit_cycles) * 1000.0 / (double)cycle_frequency() / dt
                                  : 0.0;
        snprintf(b, sizeof(b), "%.0f ms/s", jit_ms);
        lines.push_back({"io.github.tessera-macos.fex", "FEX", b, jit_ms > 50.0 ? tessera_hud::kHudOrange : UINT32_MAX});
      } else {
        lines.push_back({"io.github.tessera-macos.fex", "FEX", "-"});
      }
      g_hud.fex_last = fx;
      g_hud.fex_have_last = true;
    }

    tessera_hud::format_pct_power(b, sizeof(b), cpu_pct, cpu_mhz, cpu_w, true);
    lines.push_back({"io.github.tessera-macos.cpu", "CPU usage", b, cpu_pct > 90.0 ? tessera_hud::kHudOrange : UINT32_MAX});

    tessera_hud::format_pct_power(b, sizeof(b), gpu_busy_pct, gpu_mhz, gpu_w, true);
    lines.push_back({"io.github.tessera-macos.gpu", "GPU usage", b, gpu_busy_pct > 95.0 ? tessera_hud::kHudOrange : UINT32_MAX});

    snprintf(b, sizeof(b), "%.0f (%.0f rend)  %.0f bar",
             (double)st.encoders / frames, (double)st.render_encoders / frames, (double)st.barriers / frames);
    lines.push_back({"io.github.tessera-macos.passes", "Passes", b});

    snprintf(b, sizeof(b), "%.0f draws  %.0f disp", (double)st.draws / frames, (double)st.dispatches / frames);
    lines.push_back({"io.github.tessera-macos.work", "Draws / Disp", b});

    const double sub_ms_f = (double)st.submit_us / 1000.0 / frames;
    snprintf(b, sizeof(b), "%.1f ms/f  (%.0f sub)", sub_ms_f, (double)st.submits / frames);
    lines.push_back({"io.github.tessera-macos.submit", "Submit CPU", b,
                     sub_ms_f > 8.0 ? tessera_hud::kHudOrange : UINT32_MAX});

    double low1_fps = 0.0, p99_ms = 0.0;
    if (g_hud.low1.compute(&low1_fps, &p99_ms)) {
      snprintf(b, sizeof(b), "%.0f fps (%.1f ms)", low1_fps, p99_ms);
      lines.push_back({"io.github.tessera-macos.low1", "1% Low", b,
                       low1_fps < 30.0 ? tessera_hud::kHudOrange : UINT32_MAX});
    }

    snprintf(b, sizeof(b), "VRAM %.2f GB  Lib %.0f MB",
             (double)st.vram_bytes / (1024.0 * 1024.0 * 1024.0),
             (double)st.lib_bytes / (1024.0 * 1024.0));
    lines.push_back({"io.github.tessera-macos.mem", "Memory", b});

    const char *sr_name = upscaling ? tier_label : "DXM-SR";
    if (upscaling) {
      snprintf(b, sizeof(b), "%s  %ux%u -> %ux%u",
               tessera_hud::upscale_preset_name(in_w, out_w), in_w, in_h, out_w, out_h);
    } else {
      snprintf(b, sizeof(b), "Native  %ux%u", width, height);
    }
    lines.push_back({"io.github.tessera-macos.sr", sr_name, b, upscaling ? tessera_hud::kHudGreen : UINT32_MAX});

    char fg_label_buf[48];
    snprintf(fg_label_buf, sizeof(fg_label_buf), "%s %dx", fg_engine_label(), fg_mode);
    if (fg_active) {
      snprintf(b, sizeof(b), "Active  %.0f -> %.0f fps", real_fps, real_fps + gen_fps);
      lines.push_back({"io.github.tessera-macos.fg", fg_label_buf, b, tessera_hud::kHudGreen});
    } else {
      lines.push_back({"io.github.tessera-macos.fg", fg_label_buf, fg_paused ? "Paused" : "Inactive",
                       fg_paused ? tessera_hud::kHudOrange : tessera_hud::kHudRed});
    }

    {
      const int ll_mode = g_hud_ll_mode.load(std::memory_order_relaxed);
      const float ll_tot = g_hud_ll_total_ms.load(std::memory_order_relaxed);
      const float ll_scan = g_hud_ll_scan_ms.load(std::memory_order_relaxed);
      if (ll_mode >= 0) {
        const char *ms = ll_mode >= 2 ? "Boost" : (ll_mode == 1 ? "On" : "Off");
        if (ll_tot >= 0.5f && ll_scan >= 0.5f)
          snprintf(b, sizeof(b), "%s  %.1f ms (GPU %.1f)", ms, ll_tot, ll_scan);
        else if (ll_tot >= 0.5f)
          snprintf(b, sizeof(b), "%s  %.1f ms", ms, ll_tot);
        else
          snprintf(b, sizeof(b), "%s", ms);
        lines.push_back({"io.github.tessera-macos.ll", "DXM-LL", b,
                         ll_mode >= 1 ? tessera_hud::kHudGreen : UINT32_MAX});
      }
    }

    if (hdr_mode == 2) {
      if (hdr_max_cll > 0.0f) snprintf(b, sizeof(b), "HDR10  EDR %.1fx  %.0fn", edr_headroom, hdr_max_cll);
      else snprintf(b, sizeof(b), "HDR10  EDR %.1fx", edr_headroom);
      lines.push_back({"io.github.tessera-macos.hdr", "HDR", b, tessera_hud::kHudGreen});
    } else if (hdr_mode == 1) {
      snprintf(b, sizeof(b), "scRGB  EDR %.1fx", edr_headroom);
      lines.push_back({"io.github.tessera-macos.hdr", "HDR", b, tessera_hud::kHudGreen});
    } else {
      lines.push_back({"io.github.tessera-macos.hdr", "HDR", "SDR"});
    }

    {
      const PowerThermalSnapshot pt = pacing_power_thermal_snapshot();
      static const char *const kTherm[] = {"Nominal", "Fair", "Serious", "Critical"};
      const char *tn = kTherm[std::clamp(pt.thermal_state, 0, 3)];
      uint32_t tcol = pt.thermal_state >= 3 || pt.charger_draining ? tessera_hud::kHudRed
                    : pt.thermal_state == 2 ? tessera_hud::kHudOrange : UINT32_MAX;
      if (pt.charger_draining)
        snprintf(b, sizeof(b), "%s  Drain %dW (%d%%)", tn, pt.adapter_watts, pt.battery_pct);
      else if (pt.battery_pct >= 0)
        snprintf(b, sizeof(b), "%s  %s %d%%", tn, pt.on_battery ? "Bat" : "AC", pt.battery_pct);
      else
        snprintf(b, sizeof(b), "%s  AC", tn);
      lines.push_back({"io.github.tessera-macos.thermal", "Thermal / Power", b, tcol});
    }
  }

  svc.set_lines(lines);
  static int n;
  if (n++ % 20 == 0) {
    std::string all;
    for (auto &l : lines) all += l.name + " = " + l.value + "; ";
    BLOG("HUD: %s", all.c_str());
  }
}

void hud_note_upscale(uint32_t in_w, uint32_t in_h, uint32_t out_w, uint32_t out_h,
                      bool cnn_active, uint32_t tier_id) {
  const double now = CACurrentMediaTime();
  g_hud_up.store((uint64_t)(in_w & 0xffff) | (uint64_t)(in_h & 0xffff) << 16 |
                 (uint64_t)(out_w & 0xffff) << 32 | (uint64_t)(out_h & 0xffff) << 48,
                 std::memory_order_relaxed);
  g_hud_up_flags.store((cnn_active ? 1u : 0u) | ((tier_id & 3u) << 1), std::memory_order_relaxed);
  g_hud_up_time.store(now, std::memory_order_relaxed);
}

void hud_note_low_latency(int mode, float total_ms, float scanout_ms) {
  g_hud_ll_mode.store(mode, std::memory_order_relaxed);
  g_hud_ll_total_ms.store(total_ms, std::memory_order_relaxed);
  g_hud_ll_scan_ms.store(scanout_ms, std::memory_order_relaxed);
}

}
