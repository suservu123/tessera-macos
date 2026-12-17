#ifndef M4_DIAG_H
#define M4_DIAG_H

#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct M4DiagCounters {
  uint64_t cb_res_commits;
  uint64_t global_res_commits;
  uint64_t cb_res_allocs;
  uint64_t client_res_skips;
  uint64_t barriers;
} M4DiagCounters;

bool m4_diag_enabled(void);
bool m4_diag_is_recording(void);
void m4_diag_on_present(id<MTLDevice> dev, uint32_t w, uint32_t h, const M4DiagCounters *counters,
                        char *out_shot_path, size_t out_shot_cap);
void m4_diag_draw_osd(id<MTLDevice> dev, id<MTL4CommandBuffer> cb, id<MTLTexture> dst);
void m4_diag_write_png_from_buf(const char *path, id<MTLBuffer> buf, MTLPixelFormat fmt,
                                uint32_t w, uint32_t h, uint32_t bpr);

#endif
