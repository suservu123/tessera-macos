/*
 * d3d11-d3d10: Metal 4 backend for winemetal.so (Direct3D 11 / 10 -> Metal 4, LGPL-2.1+).
 *
 * winemetal_unix.c keeps its Metal 3 code. When Metal 4 is enabled (macOS 26+, a GPU that supports it, and
 * TESSERA_D3D11_METAL4 not "0") the command queue, command buffer and encoder entry points of winemetal_unix.c hand over to the
 * functions below, which return wrapper objects (D3D11M4Queue, D3D11M4CommandBuffer, D3D11M4RenderEncoder,
 * D3D11M4ComputeEncoder). The wrappers are ordinary Objective-C objects, so the unixcalls that retain, release and set
 * labels on handles keep working on them unchanged.
 *
 * Design points (see README.md):
 *  - each command-buffer slot owns a reusable per-CB MTLResidencySet populated with only the root allocations
 *    touched by that command buffer, cleared immediately when the GPU finishes (keeping wired VRAM minimal and
 *    returning swapchain drawables without delay);
 *  - Metal 4 has no implicit hazard tracking: a barrier opens every encoder, and fences/barriers encoded by D3D11 are
 *    translated to encoder barriers and fences;
 *  - buffer/texture binds go through MTL4ArgumentTables, setBytes through a bump buffer owned by the command allocator.
 */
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

/* classification of handles */
bool d3d11_m4_is_queue(id obj);
bool d3d11_m4_is_cmdbuf(id obj);
bool d3d11_m4_is_encoder(id obj);

/* residency */
void d3d11_m4_register(id<MTLDevice> device, id allocation);
/* register a view or heap-backed sub-resource whose residency is backed by parent */
void d3d11_m4_register_child(id parent, id child);
/* call when the client retains a handle so residency tracks exact client lifetime */
void d3d11_m4_on_retain(id obj);
/* call before releasing a handle: when the last client ref (+ child views) dies, evicts safely from residency */
void d3d11_m4_before_release(id obj);
void d3d11_m4_queue_add_residency_set(id queue, id set);
void d3d11_m4_residency_set_add(id set, const id *allocs, NSUInteger count);
void d3d11_m4_residency_set_remove(id set, const id *allocs, NSUInteger count);
void d3d11_m4_residency_set_remove_all(id set);
void d3d11_m4_residency_set_commit(id set);

/* queue + command buffer */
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

/* encoders */
id d3d11_m4_cb_render_encoder(id cb, const struct WMTRenderPassInfo *info);
id d3d11_m4_cb_compute_encoder(id cb, bool concurrent);
id d3d11_m4_cb_blit_encoder_with_samples(id cb, const void *attachments, uint64_t count);
void d3d11_m4_encoder_end(id enc);
void d3d11_m4_render_encode(id enc, const struct wmtcmd_base *head);
void d3d11_m4_compute_encode(id enc, const struct wmtcmd_base *head);
void d3d11_m4_blit_encode(id enc, const struct wmtcmd_base *head);

/* MetalFX 4 */
id d3d11_m4_new_temporal_scaler(id<MTLDevice> device, id desc);
id d3d11_m4_new_spatial_scaler(id<MTLDevice> device, id desc);
void d3d11_m4_cb_encode_scaler(id cb, id scaler);

/* timestamps */
id d3d11_m4_new_timestamp_heap(id<MTLDevice> device, uint64_t count);

/* libraries, pipelines, archives: compiled by an MTL4Compiler; MTLFunctions remember where they came from */
void d3d11_m4_tag_function(id fn, id<MTLLibrary> library, NSString *name, MTLFunctionConstantValues *constants);
id d3d11_m4_new_library_with_source(id<MTLDevice> device, NSString *source, MTLCompileOptions *options, NSError **err);
id d3d11_m4_new_binary_archive(id<MTLDevice> device, NSURL *url, NSError **err);
bool d3d11_m4_is_archive(id obj);
bool d3d11_m4_archive_serialize(id archive, NSURL *url, NSError **err);
id d3d11_m4_new_compute_pso(id<MTLDevice> device, const struct WMTComputePipelineInfo *info, NSError **err);
/* *fallback_m3 is set when the pipeline needs something Metal 4 pipelines cannot express (caller then uses Metal 3) */
id d3d11_m4_new_render_pso(id<MTLDevice> device, const struct WMTRenderPipelineInfo *info, NSError **err, bool *fallback_m3);
id d3d11_m4_new_mesh_pso(id<MTLDevice> device, const struct WMTMeshRenderPipelineInfo *info, NSError **err, bool *fallback_m3);
id d3d11_m4_new_tile_pso(id<MTLDevice> device, const struct WMTTileRenderPipelineInfo *info, NSError **err);

/* diagnostics for the tests */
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
