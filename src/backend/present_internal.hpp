#pragma once
#include <deque>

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
  std::deque<uint64_t> latency_marks;
  int reflex_latency = -1;
  int reflex_mode = -1;
  bool reflex_sleep_active = false;
  double last_present_end_t = 0.0;
  double last_frame_input_t = 0.0;
  std::shared_ptr<std::atomic<float>> ll_scanout_ms = std::make_shared<std::atomic<float>>(0.0f);
  std::shared_ptr<std::atomic<float>> ll_total_ms = std::make_shared<std::atomic<float>>(0.0f);
  double pace_last = 0.0;
  double pace_ema = 0.0;
  double pace_work_ema = 0.0;
  double fps_cap_next_t = 0.0;
  Device *device;
  void *metal_view = nullptr;
  CAMetalLayer *layer = nil;
  id<MTLRenderPipelineState> pso;
  id<MTLRenderPipelineState> pso_pq_edr;
  id<MTL4ArgumentTable> args;
  uint32_t width = 0, height = 0;
  uint32_t color_space = 0;
  bool edr_capable = false;
  bool hdr10_active = false;
  float hdr_max_mastering = 1000.0f;
  float hdr_min_mastering = 0.005f;
  float hdr_max_cll = 1000.0f;
  float hdr_max_fall = 400.0f;
  id<MTLBuffer> hdr_params = nil;
  id<MTLTexture> lut_tex = nil;
  bool lut_loaded = false;
  std::shared_ptr<std::atomic<float>> edr_headroom = std::make_shared<std::atomic<float>>(1.0f);
  std::shared_ptr<std::atomic<float>> backing_scale = std::make_shared<std::atomic<float>>(0.0f);
  std::shared_ptr<std::atomic<float>> refresh_hz = std::make_shared<std::atomic<float>>(120.0f);
  std::shared_ptr<std::atomic<bool>> edr_busy = std::make_shared<std::atomic<bool>>(false);
  double edr_poll_t = 0.0;
  bool bg_demoted = false;

  id<MTLBuffer> probe;
  uint64_t probe_done_at = 0;
  uint64_t presents = 0;
  double fps_t0 = 0, fps_last = 0, fps_worst = 0;
  uint64_t fps_n = 0;
  Queue *probe_queue = nullptr;

  bool fg_paused = false;
  bool fg_menu_paused = false;
  double present_hold_s = 0.0;
  uint32_t last_present_hold_us = 0;
  d3d12mtl::ReflexPacer reflex_pacer;
  double fg_last = 0, fg_period = 0;
  double fg_prev_backlog = 0;
  uint64_t fg_generated = 0;
  double fg_wait_drawable = 0;
  double fg_wait_backlog = 0;
  double fg_wait_gpu = 0;
  double fg_cpu = 0;

  id<MTL4CommandQueue> pq;
  id<MTLSharedEvent> pq_ev;
  std::atomic<uint64_t> pq_val{0};
  uint64_t pq_prev_done = 0;
  std::vector<std::pair<id<MTL4CommandAllocator>, uint64_t>> pq_allocs;
  std::atomic<bool> pq_forced{false};
  uint64_t pq_seen = 0;
  double pq_progress_t = 0;
  std::vector<id> pq_graveyard;
  std::atomic<bool> fg_shutting_down{false};
  AnrState *anr = nullptr;
  FlowState *flow = nullptr;

  bool up_active = false;
  id up_sc;
  id<MTLTexture> up_tex, up_sr;
  id<MTLTexture> up_aa;
  id<MTLFence> up_fence;
};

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
bool pacing_window_hidden();

bool upscale_prepare(SwapChain *S, id<MTLTexture> src);
id<MTLTexture> upscale_encode(SwapChain *S, Queue *q, id<MTL4CommandBuffer> cb, id<MTLTexture> src);

struct PowerThermalSnapshot {
  int thermal_state = 0;
  bool on_battery = false;
  int battery_pct = -1;
  int adapter_watts = 0;
  int current_ma = 0;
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

void fg_queue_idle(SwapChain *S);
void fg_capture_present_bg(SwapChain *S, Queue *q, id<MTLTexture> src);
void fg_invalidate_history(SwapChain *S);
void fg_destroy(SwapChain *S);
bool fg_try_present(SwapChain *S, Queue *q, id<MTLTexture> src);
void fg_cycle_hotkey_mode(const char *source);
bool fg_hotkey_enabled();
bool fg_osd_state(int *mode_out, float *alpha_out);
void fg_game_mode(int mode, bool game_has_mfg);

}
