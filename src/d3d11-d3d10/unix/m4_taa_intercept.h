#pragma once
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#include <stdbool.h>
#include <stdint.h>

typedef void (*M4TaaUseResFn)(id cb_ctx, id res);

typedef struct M4TaaJob {
  id<MTLTexture> color;
  id<MTLTexture> depth;
  id<MTLTexture> motion;
  id<MTLTexture> output;
  float jitter_x;
  float jitter_y;
  float mv_scale_x;
  float mv_scale_y;
  bool depth_reversed;
  bool reset;
  bool use_fsr4;
} M4TaaJob;

typedef struct M4TaaPassState {
  id<MTLTexture> out_tex;
  bool has_depth_attachment;
  id<MTLTexture> frag_tex[16];
  id<MTLBuffer> frag_buf[16];
  uint64_t frag_buf_off[16];
  uint8_t frag_bytes[16][256];
  uint32_t frag_bytes_len[16];
  uint32_t draw_count;
  bool intercepted;
} M4TaaPassState;

bool m4_taa_enabled(void);
bool m4_taa_fsr4_for_scaler_enabled(void);
bool m4_taa_should_augment_texture(const MTLTextureDescriptor *desc);

void m4_taa_record_buffer_upload(id<MTLBuffer> buf, uint64_t offset, const void *data, uint64_t length);
void m4_taa_track_depth(id<MTLTexture> depth_tex, MTLStoreAction store_action);
void m4_taa_on_frame_present(void);

void m4_taa_pass_begin(M4TaaPassState *st, id<MTLTexture> color0, bool has_depth);
void m4_taa_pass_set_frag_tex(M4TaaPassState *st, unsigned index, id<MTLTexture> tex);
void m4_taa_pass_set_frag_buf(M4TaaPassState *st, unsigned index, id<MTLBuffer> buf, uint64_t offset);
void m4_taa_pass_set_frag_buf_offset(M4TaaPassState *st, unsigned index, uint64_t offset);
void m4_taa_pass_set_frag_bytes(M4TaaPassState *st, unsigned index, const void *bytes, uint64_t length);

bool m4_taa_try_intercept_draw(M4TaaPassState *st, uint32_t vertex_count, uint32_t instance_count, M4TaaJob *out_job);
void m4_taa_execute_job(id<MTLDevice> dev, id<MTL4Compiler> compiler, id<MTL4CommandBuffer> cb,
                        const M4TaaJob *job, M4TaaUseResFn use_res, id cb_ctx);
void m4_taa_release_job(M4TaaJob *job);

bool m4_taa_try_fsr4_for_scaler(id<MTLDevice> dev, id<MTL4CommandBuffer> cb, id scaler,
                                M4TaaUseResFn use_res, id cb_ctx);
