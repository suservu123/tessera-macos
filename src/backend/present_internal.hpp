#pragma once
#include <deque>
// Internal header shared between src/backend/present.mm and src/backend/framegen.mm.
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#import <QuartzCore/CAMetalLayer.h>
#include "backend.hpp"
#include "../common/reflex_pacer.hpp"
#include <atomic>
#include <memory>
#include <utility>
#include <vector>

namespace d3d12mtl::backend {

struct AnrState;
struct FlowState;

struct SwapChain {
  std::deque<uint64_t> latency_marks; // D3D12MTL_MAX_FRAME_LATENCY: queue timeline value after each present
  int reflex_latency = -1;            // GAP-D-01: PE-side NVAPI Reflex / SetMaximumFrameLatency override (-1 = unset)
  int reflex_mode = -1;               // NVAPI Reflex Low-Latency mode (-1 = unset by game, 0 = Off, 1 = On, 2 = On+Boost)
  bool reflex_sleep_active = false;   // true when NvAPI_D3D_Sleep ran for the current Present frame
  double last_present_end_t = 0.0;    // wall clock at end of previous Present (for end-to-end latency telemetry)
  double last_frame_input_t = 0.0;    // estimated input sample timestamp of current frame (prev_end + pre-input sleep)
  std::shared_ptr<std::atomic<float>> ll_scanout_ms = std::make_shared<std::atomic<float>>(0.0f);
  std::shared_ptr<std::atomic<float>> ll_total_ms = std::make_shared<std::atomic<float>>(0.0f);
  double pace_last = 0.0;             // adaptive presentAfterMinimumDuration: last present time
  double pace_ema = 0.0;              // asymmetric EMA of frame period (seconds)
  double pace_work_ema = 0.0;         // EMA of unheld frame work time (dt - present_hold_s)
  double fps_cap_next_t = 0.0;        // GAP-D-08 / P5: unified high-precision FPS cap deadline (works with tearing & FG)
  Device *device;
  void *metal_view = nullptr;
  CAMetalLayer *layer = nil;
  id<MTLRenderPipelineState> pso;
  id<MTLRenderPipelineState> pso_pq_edr;
  id<MTL4ArgumentTable> args;
  uint32_t width = 0, height = 0;
  uint32_t color_space = 0; // DXGI_COLOR_SPACE_TYPE (0 = SDR G22_P709, 1 = scRGB, 12 = HDR10 PQ)
  bool edr_capable = false;
  bool hdr10_active = false;
  float hdr_max_mastering = 1000.0f;
  float hdr_min_mastering = 0.005f;
  float hdr_max_cll = 1000.0f;
  float hdr_max_fall = 400.0f;
  id<MTLBuffer> hdr_params = nil; // PresentParams (64 B): HDR/BT.2390 + grading + colorblind + dither + LUT
  id<MTLTexture> lut_tex = nil;   // optional 33^3 3D .cube LUT (V4)
  bool lut_loaded = false;
  std::shared_ptr<std::atomic<float>> edr_headroom = std::make_shared<std::atomic<float>>(1.0f);
  std::shared_ptr<std::atomic<float>> backing_scale = std::make_shared<std::atomic<float>>(0.0f);
  std::shared_ptr<std::atomic<float>> refresh_hz = std::make_shared<std::atomic<float>>(120.0f);
  std::shared_ptr<std::atomic<bool>> edr_busy = std::make_shared<std::atomic<bool>>(false);
  double edr_poll_t = 0.0;
  bool bg_demoted = false;
  // D3D12MTL_PRESENT_PROBE=1: copy drawable pixel (4,4) of every present into `probe` and print
  // the last one when the swap chain goes away. Proves what reached the window (tests only).
  id<MTLBuffer> probe;
  uint64_t probe_done_at = 0;
  uint64_t presents = 0;
  double fps_t0 = 0, fps_last = 0, fps_worst = 0;
  uint64_t fps_n = 0;
  Queue *probe_queue = nullptr;
  // frame generation (framegen.mm, ANR)
  bool fg_paused = false;      // D3D12MTL_FG_MIN_FPS: the real frame rate is too low for generation
  bool fg_menu_paused = false; // D3D12MTL_FG_MENU_DETECT: 32x32-tile fullscreen UI/menu auto-pause (80%/90% hysteresis)
  double present_hold_s = 0.0; // pure stall seconds accumulated inside the current Present (drawable/backlog/cap/fence)
  uint32_t last_present_hold_us = 0;
  d3d12mtl::ReflexPacer reflex_pacer;
  double fg_last = 0, fg_period = 0;   // unthrottled real-frame period (smoothed), for pacing shown frames
  double fg_prev_backlog = 0;          // presenter wait of the previous frame, subtracted so pacing never self-locks
  uint64_t fg_generated = 0;
  double fg_wait_drawable = 0; // CPU seconds in nextDrawable (profile)
  double fg_wait_backlog = 0;  // game thread seconds waiting for the ANR presenter (profile)
  double fg_wait_gpu = 0;      // game thread seconds waiting for the queue lock / an ANR slot's GPU work (profile)
  double fg_cpu = 0;           // game thread seconds in fg_try_present (profile)
  // D3D12MTL_PRESENT_QUEUE (live, default 1): normal presents on their own queue, so a drawable that macOS
  // never hands back (seen after Cmd+Tab with display capture) cannot stall the game queue: the present
  // watchdog (present.mm) force-signals pq_ev when the present queue makes no progress for 1 s.
  id<MTL4CommandQueue> pq;
  id<MTLSharedEvent> pq_ev;
  std::atomic<uint64_t> pq_val{0};
  uint64_t pq_prev_done = 0;
  std::vector<std::pair<id<MTL4CommandAllocator>, uint64_t>> pq_allocs;
  std::atomic<bool> pq_forced{false};      // set by the watchdog: replace the stuck present queue
  uint64_t pq_seen = 0;                    // watchdog: last signaled value it saw, and when it changed
  double pq_progress_t = 0;
  std::vector<id> pq_graveyard;            // stuck queues and their allocators, kept alive
  std::atomic<bool> fg_shutting_down{false};
  AnrState *anr = nullptr;
  FlowState *flow = nullptr; // D3D12MTL_FG_FORCE: motion estimated from the frames (framegen.mm)
  // D3D12MTL_UPSCALE (live, the Steam tool's -dxm-upscale): a back buffer smaller than the window is upscaled to the
  // window's size with MetalFX's spatial scaler instead of the compositor's bilinear stretch (present.mm).
  bool up_active = false; // the drawable has the window's size (frame generation sets it back to the back buffer's)
  id up_sc;               // id<MTL4FXSpatialScaler>
  id<MTLTexture> up_tex, up_sr; // MetalFX's output, DXM-SR's output (both at the window's size)
  id<MTLTexture> up_aa;         // FXAA's output (the back buffer's size and format), D3D12MTL_AA
  id<MTLFence> up_fence;
};

// present.mm helpers used by framegen.mm
uint32_t bytes_per_pixel(MTLPixelFormat f);
void write_screenshot(const char *dir, uint64_t n, id<MTLBuffer> buf, MTLPixelFormat f, uint32_t w, uint32_t h, uint32_t bpr,
                      uint32_t scale = 4);
void blit_to_drawable(SwapChain *S, id<MTL4CommandBuffer> cb, id<MTLTexture> tex, id<CAMetalDrawable> drawable);
void update_hdr_params(SwapChain *S);
id<MTLTexture> present_lut_texture(SwapChain *S);
MTLViewport present_prepare_pass(SwapChain *S, uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h,
                                 MTLPixelFormat dst_fmt, bool *out_need_clear, id<MTLBuffer> dst_params = nil);
double present_display_refresh_hz(SwapChain *S);
void draw_fg_osd(Device *d, id<MTL4RenderCommandEncoder> enc, MTLPixelFormat dst_fmt, uint32_t dst_w, uint32_t dst_h);
bool present_fg_allowed();
bool present_app_active();
// -dxm-upscale (present.mm), also used by frame generation: prepare sets the drawable to the window's size (true when on);
// encode scales a texture (MetalFX spatial + DXM-SR) into the swap chain's up texture.
bool upscale_prepare(SwapChain *S, id<MTLTexture> src);
id<MTLTexture> upscale_encode(SwapChain *S, Queue *q, id<MTL4CommandBuffer> cb, id<MTLTexture> src);

// pacing.mm — lifecycle, power/thermal/charger guards, sleep assertion, IME ASCII guard
struct PowerThermalSnapshot {
  int thermal_state = 0; // 0=Nominal, 1=Fair, 2=Serious, 3=Critical
  bool on_battery = false;
  int battery_pct = -1;  // -1 = desktop / unknown
  int adapter_watts = 0;
  int current_ma = 0;    // signed InstantAmperage (<0 = discharging)
  bool charger_draining = false;
  double guard_fps_cap = 0.0;
};
void ensure_app_lifecycle_observers();
PowerThermalSnapshot pacing_power_thermal_snapshot();
float pacing_battery_edr_cap(float raw_headroom);
std::string pacing_state_text();
bool pacing_display_sync(uint32_t sync_interval, int ll_mode = 0);
int pacing_effective_low_latency(const SwapChain *S);
void pacing_note_presented_latency(const std::shared_ptr<std::atomic<float>> &scan_ms,
                                   const std::shared_ptr<std::atomic<float>> &tot_ms,
                                   double presented_t, double submit_t, double input_t);
void pacing_present_drawable(SwapChain *S, id<CAMetalDrawable> drawable, uint32_t sync_interval);
void pacing_after_present(SwapChain *S, Queue *q);
void capture_guard(SwapChain *S);
bool swapchain_is_hdr10_pq(const SwapChain *S, id<MTLTexture> src);

// framegen.mm entry points used by present.mm
void fg_queue_idle(SwapChain *S);
void fg_capture_present_bg(SwapChain *S, Queue *q, id<MTLTexture> src);
void fg_invalidate_history(SwapChain *S);
void fg_destroy(SwapChain *S);
bool fg_try_present(SwapChain *S, Queue *q, id<MTLTexture> src);
void fg_cycle_hotkey_mode(const char *source);
bool fg_osd_state(int *mode_out, float *alpha_out);
void fg_game_mode(int mode); // the game's own frame generation setting (2 or 3)

} // namespace d3d12mtl::backend
