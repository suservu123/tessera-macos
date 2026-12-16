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

typedef enum TesseraColorSpace {
  TESSERA_CS_SDR_SRGB = 0,
  TESSERA_CS_SCRGB_LINEAR = 1,
  TESSERA_CS_HDR10_PQ = 2,
} TesseraColorSpace;

typedef struct TesseraPostConfig {
  bool upscale;
  bool dxm_sr;
  float sr_nn_strength;
  float sr_crisp;
  float aa_amount;
  int fg_mode;
  bool fg_use_next;
  bool force_hdr10;
  bool hud;
  bool allow_tearing;
  bool probe_pixel;
  uint32_t test_stall_ms;
  const char *anr_dir;
  const char *api_label;
  void *shared_compiler;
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
  uint32_t last_probe_rgba;
  float last_probe_linear[4];
} TesseraPostStats;

typedef struct TesseraPost TesseraPost;

void tessera_qos_enable(void);
void tessera_qos_promote_thread(const char *role);
void tessera_qos_sweep_threads(void);
bool tessera_qos_is_enabled(void);

void tessera_post_config_from_env(TesseraPostConfig *cfg);

void tessera_post_hud_tick_simple(const char *api_label, const char *backend_label, TesseraColorSpace cs);

void tessera_bg_helper_pace(void *ca_metal_layer);

void tessera_post_shader_task_add(uint32_t count);
void tessera_post_shader_task_sub(uint32_t count);
uint32_t tessera_post_shader_tasks_in_flight(void);

#ifdef __OBJC__
TesseraPost *tessera_post_create(id<MTLDevice> device, CAMetalLayer *layer, const TesseraPostConfig *cfg);

void tessera_post_wait_event(TesseraPost *post, id<MTLSharedEvent> event, uint64_t value);

bool tessera_post_present(TesseraPost *post, id<MTLTexture> src_tex, id<MTLAllocation> backing_alloc,
                          TesseraColorSpace color_space, uint32_t *out_probe_rgba);
void tessera_post_resize(TesseraPost *post, uint32_t w, uint32_t h);
void tessera_post_get_stats(const TesseraPost *post, TesseraPostStats *out_stats);
void tessera_post_destroy(TesseraPost *post);
#endif

#ifdef __cplusplus
}
#endif
