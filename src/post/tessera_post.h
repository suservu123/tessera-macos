// Tessera shared Metal 4 Post-Processing, P-Core QoS & Presentation Engine.
// Shared across Vulkan (VK_LAYER_TESSERA_metal4) and D3D10/11 (d3d11-d3d10 winemetal.so).
// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __OBJC__
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Color space constants matching DXGI / Vulkan swapchain spaces.
typedef enum TesseraColorSpace {
  TESSERA_CS_SDR_SRGB = 0,        // sRGB / Rec.709 G2.2
  TESSERA_CS_SCRGB_LINEAR = 1,    // Extended Linear sRGB (RGBA16F)
  TESSERA_CS_HDR10_PQ = 2,        // ST.2084 PQ + BT.2020
} TesseraColorSpace;

typedef struct TesseraPostConfig {
  bool upscale;             // MetalFX 4 Spatial + DXM-SR when src < target window size
  bool dxm_sr;              // DXM-SR post-MetalFX sharpener/CNN (default true when upscale)
  float sr_nn_strength;     // DXM-SR v5 / MS2L neural residual strength (default 1.0)
  float sr_crisp;           // DXM-SR detail crispness (default 0.5)
  float aa_amount;          // FXAA 3.11 strength 0..1 (0 = off)
  int fg_mode;              // 0 = off, 2 = 2x FG, 3 = 3x FG
  bool fg_use_next;         // true = built-in DXM-FG Next v3.2 (default), false = legacy ANR FG-V.B20
  bool force_hdr10;         // Force HDR10 PQ -> Extended Linear EDR decode
  bool hud;                 // Register custom Tessera telemetry lines on Metal Performance HUD
  bool allow_tearing;       // Allow displaySyncEnabled = NO
  bool probe_pixel;         // Read back pixel (4, 4) of the presented drawable for automated tests
  uint32_t test_stall_ms;   // Simulated present queue stall in ms (for watchdog verification)
  const char *anr_dir;      // Optional path to legacy ANR FG-V.B20 runtime directory
  const char *api_label;    // HUD header label, e.g. "Vulkan -> Metal 4" or "D3D11 -> Metal 4"
  void *shared_compiler;    // Optional id<MTL4Compiler> owned by caller to share 1 compiler per MTLDevice (MUL-04)
} TesseraPostConfig;

typedef struct TesseraPostStats {
  uint64_t presented_frames;
  uint64_t upscaled_frames;
  uint64_t aa_frames;
  uint64_t hdr_frames;
  uint64_t fg_generated_frames;
  uint64_t watchdog_recoveries;
  uint32_t last_input_w;
  uint32_t last_input_h;
  uint32_t last_output_w;
  uint32_t last_output_h;
  uint32_t last_probe_rgba; // R | G<<8 | B<<16 | A<<24 (8-bit quantized for HDR)
  float last_probe_linear[4];
} TesseraPostStats;

typedef struct TesseraPost TesseraPost;

// Apple Silicon P-core QoS steering (TESSERA_POST_QOS=0 / TESSERA_VK_QOS=0 / D3D12MTL_QOS=0 disables).
void tessera_qos_enable(void);
void tessera_qos_promote_thread(const char *role);
void tessera_qos_sweep_threads(void);
bool tessera_qos_is_enabled(void);

// Populate config from TESSERA_POST_* / TESSERA_VK_* / D3D12MTL_* environment variables.
void tessera_post_config_from_env(TesseraPostConfig *cfg);

// Lightweight Metal HUD tick for direct-present paths (e.g. D3D11 / Vulkan without post copy pass).
void tessera_post_hud_tick_simple(const char *api_label, const char *backend_label, TesseraColorSpace cs);

// Pace background / occluded launcher helper processes (e.g. SocialClubHelper.exe, Launcher.exe,
// EpicWebHelper.exe, EADesktop.exe) to TESSERA_BG_HELPER_FPS (default 4; 0 disables) so invisible
// Chromium/launcher splash loops don't burn CPU, GPU, and wineserver RPCs while a game is running.
// Safe to call from any thread; never blocks on the main queue and no-ops immediately for games.
void tessera_bg_helper_pace(void *ca_metal_layer);

// Live in-flight shader / pipeline compilation task counter displayed on Line 1 of the Metal HUD.
void tessera_post_shader_task_add(uint32_t count);
void tessera_post_shader_task_sub(uint32_t count);
uint32_t tessera_post_shader_tasks_in_flight(void);

#ifdef __OBJC__
TesseraPost *tessera_post_create(id<MTLDevice> device, CAMetalLayer *layer, const TesseraPostConfig *cfg);
// GPU-side wait on caller's shared event before the next tessera_post_present (avoids CPU stall).
void tessera_post_wait_event(TesseraPost *post, id<MTLSharedEvent> event, uint64_t value);
// Present `src_tex` through FXAA -> MetalFX Spatial + DXM-SR -> DXM-FG Next / ANR FG -> HDR10 PQ/EDR -> CAMetalLayer.
// `backing_alloc` (optional) is the backing MTLBuffer/MTLHeap if `src_tex` is a linear buffer-backed view.
bool tessera_post_present(TesseraPost *post, id<MTLTexture> src_tex, id<MTLAllocation> backing_alloc,
                          TesseraColorSpace color_space, uint32_t *out_probe_rgba);
void tessera_post_resize(TesseraPost *post, uint32_t w, uint32_t h);
void tessera_post_get_stats(const TesseraPost *post, TesseraPostStats *out_stats);
void tessera_post_destroy(TesseraPost *post);
#endif

#ifdef __cplusplus
}
#endif
