#ifndef TESSERA_WINEMETAL_METAL4_H
#define TESSERA_WINEMETAL_METAL4_H

#import <Metal/Metal.h>
#include <stdbool.h>
#include <stdint.h>

struct wmtcmd_base;
struct WMTRenderPassInfo;
struct WMTComputePipelineInfo;
struct WMTRenderPipelineInfo;
struct WMTMeshRenderPipelineInfo;
struct WMTTileRenderPipelineInfo;

#ifdef __cplusplus
extern "C" {
#endif

bool d3d11_m4_enabled(id<MTLDevice> device);
bool d3d11_m4_post_wanted(void);

bool d3d11_m4_is_queue(id obj);
bool d3d11_m4_is_cmdbuf(id obj);
bool d3d11_m4_is_encoder(id obj);

void d3d11_m4_register(id<MTLDevice> device, id allocation);

void d3d11_m4_register_child(id parent, id child);

void d3d11_m4_note_layer_drawable(id layer, id drawable);

void d3d11_m4_on_retain(id obj);

void d3d11_m4_before_release(id obj);
void d3d11_m4_queue_add_residency_set(id queue, id set);
void d3d11_m4_residency_set_add(id set, const id *allocs, NSUInteger count);
void d3d11_m4_residency_set_remove(id set, const id *allocs, NSUInteger count);
void d3d11_m4_residency_set_remove_all(id set);
void d3d11_m4_residency_set_commit(id set);

id d3d11_m4_new_queue(id<MTLDevice> device);
id d3d11_m4_queue_command_buffer(id queue);
void d3d11_m4_cb_commit(id cb);
void d3d11_m4_cb_wait_until_completed(id cb);
uint64_t d3d11_m4_cb_status(id cb);
id d3d11_m4_cb_error(id cb);
uint64_t d3d11_m4_cb_property(id cb, uint64_t which);
void d3d11_m4_cb_encode_signal(id cb, id event, uint64_t value);
void d3d11_m4_cb_encode_wait(id cb, id event, uint64_t value);
void d3d11_m4_cb_present(id cb, id drawable, double after, bool has_after);

id d3d11_m4_cb_render_encoder(id cb, const struct WMTRenderPassInfo *info);
id d3d11_m4_cb_compute_encoder(id cb, bool concurrent);
id d3d11_m4_cb_blit_encoder_with_samples(id cb, const void *attachments, uint64_t count);
void d3d11_m4_encoder_end(id enc);
void d3d11_m4_render_encode(id enc, const struct wmtcmd_base *head);
void d3d11_m4_compute_encode(id enc, const struct wmtcmd_base *head);
void d3d11_m4_blit_encode(id enc, const struct wmtcmd_base *head);

id d3d11_m4_new_temporal_scaler(id<MTLDevice> device, id desc);
id d3d11_m4_new_spatial_scaler(id<MTLDevice> device, id desc);
void d3d11_m4_cb_encode_scaler(id cb, id scaler);

id d3d11_m4_new_timestamp_heap(id<MTLDevice> device, uint64_t count);
void d3d11_m4_resolve_counter_range(id sample_buffer, uint64_t start, uint64_t len, void *data_out, uint64_t data_length);

void d3d11_m4_tag_function(id fn, id<MTLLibrary> library, NSString *name, MTLFunctionConstantValues *constants);
id d3d11_m4_new_library_with_source(id<MTLDevice> device, NSString *source, MTLCompileOptions *options, NSError **err);
id d3d11_m4_new_binary_archive(id<MTLDevice> device, NSURL *url, NSError **err);
bool d3d11_m4_is_archive(id obj);
bool d3d11_m4_archive_serialize(id archive, NSURL *url, NSError **err);
id d3d11_m4_new_compute_pso(id<MTLDevice> device, const struct WMTComputePipelineInfo *info, NSError **err);

id d3d11_m4_new_render_pso(id<MTLDevice> device, const struct WMTRenderPipelineInfo *info, NSError **err, bool *fallback_m3);
id d3d11_m4_new_mesh_pso(id<MTLDevice> device, const struct WMTMeshRenderPipelineInfo *info, NSError **err, bool *fallback_m3);
id d3d11_m4_new_tile_pso(id<MTLDevice> device, const struct WMTTileRenderPipelineInfo *info, NSError **err);

void d3d11_m4_get_stats(uint64_t *queue_barriers, uint64_t *stage_all_barriers, uint64_t *m4_psos_compiled);
void d3d11_m4_get_residency_stats(uint64_t *live_roots, uint64_t *evicted_roots, uint64_t *pending_evicts,
                                  uint64_t *transient_sets);
void d3d11_m4_get_client_residency_stats(uint64_t *cb_res_commits, uint64_t *client_res_skips);
void d3d11_m4_get_live_objects(uint64_t *live_cbs, uint64_t *live_encoders);
void d3d11_m4_reset_stats(void);

#ifdef __cplusplus
}
#endif

#endif
