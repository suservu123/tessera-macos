#ifndef D3D12MTL_ABI_H
#define D3D12MTL_ABI_H

#include <stdint.h>
#include "d3d12mtl_sidecar.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef uint64_t d3dmtl_handle;

#define D3DMTL_ABI_VERSION 1

enum d3dmtl_call_code {
  D3DMTL_CALL_DEVICE_CREATE,
  D3DMTL_CALL_DEVICE_DESTROY,
  D3DMTL_CALL_QUEUE_CREATE,
  D3DMTL_CALL_QUEUE_DESTROY,
  D3DMTL_CALL_QUEUE_SUBMIT,
  D3DMTL_CALL_QUEUE_SIGNAL,
  D3DMTL_CALL_QUEUE_WAIT,
  D3DMTL_CALL_BUFFER_CREATE,
  D3DMTL_CALL_TEXTURE_CREATE,
  D3DMTL_CALL_RESOURCE_DESTROY,
  D3DMTL_CALL_EVENT_CREATE,
  D3DMTL_CALL_EVENT_DESTROY,
  D3DMTL_CALL_EVENT_VALUE,
  D3DMTL_CALL_EVENT_SIGNAL_CPU,
  D3DMTL_CALL_EVENT_WAIT_CPU,
  D3DMTL_CALL_ROOTSIG_CREATE,
  D3DMTL_CALL_ROOTSIG_DESTROY,
  D3DMTL_CALL_PSO_CREATE_GRAPHICS,
  D3DMTL_CALL_PSO_DESTROY,
  D3DMTL_CALL_ADAPTER_INFO,
  D3DMTL_CALL_SWAPCHAIN_CREATE,
  D3DMTL_CALL_SWAPCHAIN_DESTROY,
  D3DMTL_CALL_SWAPCHAIN_RESIZE,
  D3DMTL_CALL_SWAPCHAIN_PRESENT,
  D3DMTL_CALL_SAMPLER_CREATE,
  D3DMTL_CALL_TEXTURE_VIEW_CREATE,
  D3DMTL_CALL_OBJECT_RELEASE,
  D3DMTL_CALL_PSO_CREATE_COMPUTE,
  D3DMTL_CALL_LOG,
  D3DMTL_CALL_BUFFER_VIEW_CREATE,
  D3DMTL_CALL_HEAP_CREATE,
  D3DMTL_CALL_TEXTURE_SIZE,
  D3DMTL_CALL_UPDATE_TILE_MAPPINGS,
  D3DMTL_CALL_COPY_TILE_MAPPINGS,
  D3DMTL_CALL_RT_PREBUILD_INFO,
  D3DMTL_CALL_TEXTURE_WRITE_SUBRESOURCE,
  D3DMTL_CALL_TEXTURE_READ_SUBRESOURCE,
  D3DMTL_CALL_SIDECAR_REGISTER,
  D3DMTL_CALL_RT_PSO_CREATE,
  D3DMTL_CALL_RT_PSO_DESTROY,
  D3DMTL_CALL_EVENT_EXPORT_SHARED,
  D3DMTL_CALL_EVENT_OPEN_SHARED,
  D3DMTL_CALL_TEXTURE_EXPORT_SHARED,
  D3DMTL_CALL_TEXTURE_OPEN_SHARED,
  D3DMTL_CALL_ON12_EXPORT_RESOURCE,
  D3DMTL_CALL_ON12_EXPORT_FENCE,
  D3DMTL_CALL_WAIT_VBLANK,
  D3DMTL_CALL_COUNT
};

#define D3DMTL_OK 0u
#define D3DMTL_E_FAIL 0xC0000001u
#define D3DMTL_E_OUTOFMEMORY 0xC0000017u
#define D3DMTL_E_INVALIDARG 0xC000000Du
#define D3DMTL_E_TIMEOUT 0x00000102u

struct d3dmtl_handle_arg {
  d3dmtl_handle handle;
};

struct d3dmtl_device_create {
  uint32_t abi_version;
  uint32_t coherent_threads_budget;
  d3dmtl_handle device;

  char name[128];
  uint64_t recommended_working_set;
  uint64_t max_buffer_length;
  uint32_t supports_metal4;
  uint32_t argument_buffers_tier;
  uint32_t gpu_family_apple;
  uint32_t edr_headroom_x100;
  uint64_t current_allocated;
  uint64_t total_memory;
  uint64_t process_footprint;
  uint64_t exe_base;
  uint32_t supports_placement_sparse;
  uint32_t supports_raytracing;
  uint32_t supports_denoiser;
  uint32_t pad_caps;
};

enum d3dmtl_queue_type { D3DMTL_QUEUE_DIRECT, D3DMTL_QUEUE_COMPUTE, D3DMTL_QUEUE_COPY };

struct d3dmtl_queue_create {
  d3dmtl_handle device;
  uint32_t type;
  uint32_t pad;
  d3dmtl_handle queue;
};

struct d3dmtl_stream {
  uint64_t data;
  uint64_t size;
};

struct d3dmtl_queue_submit {
  d3dmtl_handle queue;
  uint64_t streams;
  uint32_t count;
  uint32_t pad;
};

struct d3dmtl_queue_event {
  d3dmtl_handle queue;
  d3dmtl_handle event;
  uint64_t value;
};

enum d3dmtl_storage { D3DMTL_STORAGE_PRIVATE, D3DMTL_STORAGE_SHARED };

struct d3dmtl_buffer_create {
  d3dmtl_handle device;
  uint64_t size;
  uint32_t storage;
  uint32_t pad;
  d3dmtl_handle buffer;
  uint64_t gpu_address;
  uint64_t cpu_address;
  d3dmtl_handle heap;
  uint64_t heap_offset;
  uint32_t placed;
  uint32_t sparse;
};

struct d3dmtl_heap_create {
  d3dmtl_handle device;
  uint64_t size;
  uint32_t storage;
  uint32_t pad;
  d3dmtl_handle heap;
};

enum d3dmtl_texture_kind { D3DMTL_TEX_1D, D3DMTL_TEX_1D_ARRAY, D3DMTL_TEX_2D, D3DMTL_TEX_2D_ARRAY,
                           D3DMTL_TEX_2D_MS, D3DMTL_TEX_2D_MS_ARRAY, D3DMTL_TEX_3D };

#define D3DMTL_TEX_USAGE_SHADER_READ 0x1u
#define D3DMTL_TEX_USAGE_SHADER_WRITE 0x2u
#define D3DMTL_TEX_USAGE_RENDER_TARGET 0x4u
#define D3DMTL_TEX_USAGE_PIXEL_FORMAT_VIEW 0x8u
#define D3DMTL_TEX_USAGE_SPARSE 0x10u
#define D3DMTL_TEX_USAGE_D24_DEPTH 0x20u
#define D3DMTL_TEX_USAGE_RGB32 0x40u
#define D3DMTL_TEX_USAGE_SHARED 0x80u

struct d3dmtl_texture_create {
  d3dmtl_handle device;
  uint32_t kind;
  uint32_t pixel_format;
  uint32_t width, height, depth_or_array;
  uint32_t mip_levels;
  uint32_t sample_count;
  uint32_t usage;
  uint32_t storage;
  uint32_t pad;
  d3dmtl_handle texture;
  uint64_t resource_id;
  uint64_t buffer_va, buffer_size;
  d3dmtl_handle heap;
  uint64_t heap_offset;
  uint64_t heap_size, heap_align;
  uint32_t placed;
  uint32_t pad2;

  uint32_t sparse_tile_w, sparse_tile_h, sparse_tile_d, first_mip_in_tail, tail_size_bytes, pad3;
};

struct d3dmtl_texture_subresource_io {
  d3dmtl_handle device;
  d3dmtl_handle texture;
  uint32_t level, slice;
  uint32_t x, y, z;
  uint32_t w, h, d;
  uint32_t row_pitch, depth_pitch;
  uint32_t block_size, block_bytes;
  uint64_t data_ptr;
};

struct d3dmtl_tile_op {
  uint32_t map;
  uint32_t level, slice, pad;
  uint32_t x, y, z, w, h, d;
  uint64_t buf_offset, buf_count;
  uint64_t heap_offset;
};
struct d3dmtl_tile_mapping_update {
  d3dmtl_handle queue, resource, heap;
  uint32_t is_buffer, count;
  uint64_t ops;
};
struct d3dmtl_tile_copy_op {
  uint32_t src_x, src_y, src_z, w, h, d;
  uint32_t src_level, src_slice, dst_x, dst_y, dst_z, dst_level, dst_slice, pad;
  uint64_t src_offset, count, dst_offset;
};
struct d3dmtl_tile_mapping_copy {
  d3dmtl_handle queue, src, dst;
  uint32_t is_buffer, count;
  uint64_t ops;
};

struct d3dmtl_rt_geom_desc {
  uint32_t type;
  uint32_t flags;
  uint64_t transform_va;
  uint32_t index_format;
  uint32_t vertex_format;
  uint32_t index_count, vertex_count;
  uint64_t index_va, vertex_va, vertex_stride;
  uint64_t aabb_count, aabb_va, aabb_stride;
};
struct d3dmtl_rt_prebuild_info {
  d3dmtl_handle device;
  uint32_t is_tlas, build_flags;
  uint32_t count;
  uint32_t pad;
  uint64_t geoms;
  uint64_t result_bytes, scratch_bytes, update_scratch_bytes;
};

struct d3dmtl_resource_destroy {
  d3dmtl_handle device;
  d3dmtl_handle resource;
};

struct d3dmtl_event_create {
  d3dmtl_handle device;
  uint64_t initial_value;
  d3dmtl_handle event;
};

struct d3dmtl_event_op {
  d3dmtl_handle event;
  uint64_t value;
  uint64_t timeout_ms;
};

struct d3dmtl_shared_event_export {
  d3dmtl_handle device;
  d3dmtl_handle event;
  char name[64];
};

struct d3dmtl_shared_event_open {
  d3dmtl_handle device;
  char name[64];
  d3dmtl_handle event;
  uint64_t signaled_value;
};

struct d3dmtl_shared_texture_export {
  d3dmtl_handle device;
  d3dmtl_handle texture;
  char name[64];
};

struct d3dmtl_shared_texture_open {
  d3dmtl_handle device;
  char name[64];
  d3dmtl_handle texture;
  uint64_t resource_id;
  uint32_t pixel_format;
  uint32_t texture_type;
  uint32_t width, height, depth, array_length;
  uint32_t mip_levels, sample_count;
};

struct d3dmtl_on12_export_resource {
  d3dmtl_handle device;
  d3dmtl_handle resource;
  uint32_t is_buffer;
  uint32_t pad;
  uint64_t length;
  char name[64];
};

struct d3dmtl_on12_export_fence {
  d3dmtl_handle device;
  d3dmtl_handle event;
  char name[64];
};

#define D3DMTL_ROOT_PARAM_TABLE 0
#define D3DMTL_ROOT_PARAM_CONSTANTS 1
#define D3DMTL_ROOT_PARAM_CBV 2
#define D3DMTL_ROOT_PARAM_SRV 3
#define D3DMTL_ROOT_PARAM_UAV 4
#define D3DMTL_RANGE_SRV 0
#define D3DMTL_RANGE_UAV 1
#define D3DMTL_RANGE_CBV 2
#define D3DMTL_RANGE_SAMPLER 3
#define D3DMTL_MAX_ROOT_PARAMS 64

struct d3dmtl_descriptor_range {
  uint32_t type;
  uint32_t num_descriptors;
  uint32_t base_register;
  uint32_t register_space;
  uint32_t offset_from_table_start;
  uint32_t flags;
};

struct d3dmtl_root_param {
  uint32_t type;
  uint32_t visibility;
  uint32_t shader_register;
  uint32_t register_space;
  uint32_t num_32bit_values;
  uint32_t num_ranges;
  uint64_t ranges;
};

struct d3dmtl_static_sampler {
  uint32_t filter, address_u, address_v, address_w;
  float mip_lod_bias;
  uint32_t max_anisotropy, comparison, border_color;
  float min_lod, max_lod;
  uint32_t shader_register, register_space, visibility;
};

struct d3dmtl_rootsig_create {
  d3dmtl_handle device;
  uint64_t params;
  uint32_t num_params;
  uint32_t flags;
  uint32_t num_static_samplers;
  uint32_t pad;
  uint64_t static_samplers;
  d3dmtl_handle rootsig;

  uint32_t param_offset[D3DMTL_MAX_ROOT_PARAMS];
  uint32_t top_level_size;

  uint32_t static_table_offset;
  uint64_t static_table_va;
};

#define D3DMTL_MAX_RTS 8
#define D3DMTL_MAX_INPUT_ELEMENTS 32
#define D3DMTL_MAX_VERTEX_BUFFERS 32

struct d3dmtl_blend_rt {
  uint32_t enable;
  uint32_t src, dst, op;
  uint32_t src_alpha, dst_alpha, op_alpha;
  uint32_t logic_op;
};

struct d3dmtl_input_element {
  char semantic[32];
  uint32_t semantic_index;
  uint32_t vertex_format;
  uint32_t slot;
  uint32_t offset;
  uint32_t per_instance;
  uint32_t step_rate;
  uint32_t dxgi_format;
};

struct d3dmtl_depth_stencil {
  uint32_t depth_enable, depth_write, depth_func;
  uint32_t stencil_enable, stencil_read_mask, stencil_write_mask;
  uint32_t front[4], back[4];
};

#define D3DMTL_MAX_SO_ENTRIES 32
#define D3DMTL_MAX_SO_SLOTS 4
struct d3dmtl_so_entry {
  char semantic[32];
  uint32_t semantic_index;
  uint8_t stream, start_component, component_count, output_slot;
};

#define D3DMTL_PSO_FLAG_DEPTH_BOUNDS 1u
#define D3DMTL_PSO_FLAG_MULTISAMPLE 2u
#define D3DMTL_PSO_FLAG_WIREFRAME 4u
#define D3DMTL_PSO_FLAG_CCW 8u
#define D3DMTL_PSO_FLAG_DEPTH_CLIP 16u
#define D3DMTL_PSO_FLAG_CONSERVATIVE 32u
#define D3DMTL_PSO_FLAG_CENTERED_MSAA 64u
#define D3DMTL_PSO_FLAG_CULL_FRONT 128u
#define D3DMTL_PSO_FLAG_CULL_BACK 256u
#define D3DMTL_PSO_FLAG_DSV_D24 512u
#define D3DMTL_STAGE_HS 1u
#define D3DMTL_STAGE_DS 2u
#define D3DMTL_STAGE_GS 4u

struct d3dmtl_graphics_pso_create {
  d3dmtl_handle device;
  d3dmtl_handle rootsig;
  uint64_t vs, vs_size;
  uint64_t ps, ps_size;
  uint64_t gs, gs_size;
  uint64_t hs, hs_size, ds, ds_size;
  uint64_t as, as_size, ms, ms_size;
  uint32_t num_rts;
  uint32_t rt_format[D3DMTL_MAX_RTS];
  uint32_t rt_write_mask[D3DMTL_MAX_RTS];
  uint32_t sample_count;
  uint32_t topology_class;
  uint32_t alpha_to_coverage;
  uint32_t sample_mask;
  uint32_t ib_strip_cut_value;
  uint32_t pad_strip_cut;
  struct d3dmtl_blend_rt blend[D3DMTL_MAX_RTS];
  uint32_t num_elements;
  uint32_t skipped_stages;
  uint64_t elements;
  uint32_t num_so_entries;
  uint32_t so_rasterized_stream;
  uint32_t so_strides[D3DMTL_MAX_SO_SLOTS];
  uint64_t so_entries;
  struct d3dmtl_depth_stencil depth_stencil;
  uint8_t view_instance_count;
  uint8_t view_instance_flags;
  uint8_t view_vp[4];
  uint8_t view_rt[4];
  uint8_t view_pad[6];
  d3dmtl_handle pso;
  char error[512];
};

#define D3DMTL_DESCRIPTOR_SIZE 24

struct d3dmtl_descriptor {
  uint64_t gpu_va;
  uint64_t texture_view_id;
  uint64_t metadata;
};

struct d3dmtl_sampler_create {
  d3dmtl_handle device;
  uint32_t filter, address_u, address_v, address_w;
  float mip_lod_bias;
  uint32_t max_anisotropy, comparison;
  float border_color[4];
  float min_lod, max_lod;
  uint32_t pad;
  uint64_t resource_id;
};

#define D3DMTL_TEX_VIEW_NEED_OBJECT 1ull
#define D3DMTL_TEX_VIEW_HAS_SWIZZLE 2ull
#define D3DMTL_TEX_VIEW_HAS_MIN_LOD_ZERO 4ull
struct d3dmtl_texture_view_create {
  d3dmtl_handle device;
  d3dmtl_handle texture;
  uint32_t pixel_format;
  uint32_t texture_type;
  uint32_t level_start, level_count;
  uint32_t slice_start, slice_count;
  d3dmtl_handle view;
  uint64_t resource_id;
};

#define D3DMTL_BUF_VIEW_RGB32 1u
#define D3DMTL_BUF_VIEW_ALPHA_ONE 2u
#define D3DMTL_BUF_VIEW_B4G4R4A4 4u
struct d3dmtl_buffer_view_create {
  d3dmtl_handle device;
  d3dmtl_handle buffer;
  uint64_t offset;
  uint32_t elements;
  uint32_t pixel_format;
  uint32_t element_size;
  uint32_t writable;
  d3dmtl_handle view;
  uint64_t resource_id;
  uint32_t element_offset;
  uint32_t flags;
};

struct d3dmtl_compute_pso_create {
  d3dmtl_handle device;
  d3dmtl_handle rootsig;
  uint64_t cs, cs_size;
  d3dmtl_handle pso;
  uint32_t threads[3];
  uint32_t pad;
  char error[512];
};

struct d3dmtl_log {
  char text[1024];
};

struct d3dmtl_swapchain_create {
  d3dmtl_handle device;
  uint64_t hwnd;
  uint32_t width, height;
  uint32_t layer_format;
  uint32_t wsd_window;
  d3dmtl_handle swapchain;
  char error[256];
};

struct d3dmtl_swapchain_resize {
  d3dmtl_handle swapchain;
  uint32_t width, height;
  uint32_t layer_format;
  uint32_t color_space;
  uint32_t hdr_meta_valid;
  float hdr_max_mastering_nits;
  float hdr_min_mastering_nits;
  float hdr_max_cll;
  float hdr_max_fall;
};

#define D3DMTL_PRESENT_FG_CYCLE 1u
#define D3DMTL_PRESENT_LATENCY_SET (1u << 1)
#define D3DMTL_PRESENT_REFLEX_SET (1u << 2)
#define D3DMTL_PRESENT_REFLEX_ON (1u << 3)
#define D3DMTL_PRESENT_REFLEX_BOOST (1u << 4)
#define D3DMTL_PRESENT_REFLEX_SLEEP (1u << 5)
#define D3DMTL_PRESENT_DIAG_TOGGLE (1u << 6)
#define D3DMTL_PRESENT_LATENCY_SHIFT 8u
#define D3DMTL_PRESENT_LATENCY_MASK 0x7Fu
#define D3DMTL_PRESENT_HOLD_VALID (1u << 15)
#define D3DMTL_PRESENT_HOLD_SHIFT 16u
struct d3dmtl_swapchain_present {
  d3dmtl_handle swapchain;
  d3dmtl_handle queue;
  d3dmtl_handle texture;
  uint32_t sync_interval;
  uint32_t flags;
};

enum d3dmtl_cmd_op {
  D3DMTL_CMD_BARRIER = 1,
  D3DMTL_CMD_CLEAR_RTV,
  D3DMTL_CMD_COPY_BUFFER,
  D3DMTL_CMD_COPY_TEX_TO_BUF,
  D3DMTL_CMD_COPY_BUF_TO_TEX,
  D3DMTL_CMD_COPY_TEX_TO_TEX,
  D3DMTL_CMD_SET_PSO,
  D3DMTL_CMD_SET_RENDER_TARGETS,
  D3DMTL_CMD_SET_VIEWPORTS,
  D3DMTL_CMD_SET_SCISSORS,
  D3DMTL_CMD_SET_ROOT_ARGS,
  D3DMTL_CMD_DRAW,
  D3DMTL_CMD_SET_DESCRIPTOR_HEAPS,
  D3DMTL_CMD_SET_COMPUTE_PSO,
  D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS,
  D3DMTL_CMD_DISPATCH,
  D3DMTL_CMD_SET_INDEX_BUFFER,
  D3DMTL_CMD_SET_VERTEX_BUFFERS,
  D3DMTL_CMD_DRAW_INDEXED,
  D3DMTL_CMD_SET_BLEND_FACTOR,
  D3DMTL_CMD_SET_STENCIL_REF,
  D3DMTL_CMD_CLEAR_DSV,
  D3DMTL_CMD_EXECUTE_INDIRECT,
  D3DMTL_CMD_FILL_U64,
  D3DMTL_CMD_CLEAR_UAV,
  D3DMTL_CMD_PEEK,
  D3DMTL_CMD_METALFX_UPSCALE,
  D3DMTL_CMD_METALFX_FG_PREPARE,
  D3DMTL_CMD_WRITE_IMMEDIATE,
  D3DMTL_CMD_RESOLVE,
  D3DMTL_CMD_QUERY,
  D3DMTL_CMD_RESOLVE_QUERIES,
  D3DMTL_CMD_DISPATCH_MESH,
  D3DMTL_CMD_BUILD_AS,
  D3DMTL_CMD_COPY_AS,
  D3DMTL_CMD_EMIT_AS_POSTBUILD,
  D3DMTL_CMD_METALFX_DENOISE,
  D3DMTL_CMD_DISCARD,
  D3DMTL_CMD_SET_SHADING_RATE,
  D3DMTL_CMD_SET_PREDICATION,
  D3DMTL_CMD_SET_SO_TARGETS,
  D3DMTL_CMD_SET_RT_PSO,
  D3DMTL_CMD_DISPATCH_RAYS,
  D3DMTL_CMD_SET_DEPTH_BOUNDS,
  D3DMTL_CMD_SET_VIEW_INSTANCE_MASK,
  D3DMTL_CMD_RESOLVE_FEEDBACK,
  D3DMTL_CMD_SET_SHADING_RATE_IMAGE,
  D3DMTL_CMD_NOP,
};

struct d3dmtl_cmd_header {
  uint16_t op;
  uint16_t reserved;
  uint32_t size;
};

#define D3DMTL_AS_UPDATE 1u
#define D3DMTL_AS_POINTERS 2u
struct d3dmtl_cmd_build_as {
  struct d3dmtl_cmd_header h;
  uint64_t dst_va, src_va, scratch_va, scratch_size;
  uint64_t instance_va;
  uint32_t is_tlas, build_flags;
  uint32_t count;
  uint32_t flags;
};
struct d3dmtl_cmd_copy_as {
  struct d3dmtl_cmd_header h;
  uint64_t dst_va, src_va;
  uint32_t mode;
  uint32_t pad;
};
struct d3dmtl_cmd_emit_as_postbuild {
  struct d3dmtl_cmd_header h;
  uint64_t dst_va;
  uint32_t info_type;
  uint32_t count;
};

struct d3dmtl_cmd_metalfx_denoise {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle color, depth, motion, diffuse_albedo, specular_albedo, normal, roughness, exposure, reactive, output;
  d3dmtl_handle specular_hit_distance, denoise_strength_mask, transparency_overlay;
  uint32_t render_w, render_h, out_w, out_h;
  float jitter_x, jitter_y, mv_scale_x, mv_scale_y, pre_exposure;
  uint32_t flags;
  float world_to_view[16], view_to_clip[16];
};

#define D3DMTL_MFX_RESET          1u
#define D3DMTL_MFX_DEPTH_REVERSED 2u
#define D3DMTL_MFX_AUTO_EXPOSURE  4u
#define D3DMTL_MFX_JITTERED_MV    8u
#define D3DMTL_MFX_DISPLAY_RES_MV 32u

#define D3DMTL_MFX_FG_ENABLED 16u

#define D3DMTL_MFX_FG_SKIP_ONE 64u
#define D3DMTL_MFX_FG_SKIP_TWO 512u

#define D3DMTL_MFX_FG_WANT_3X 1024u
#define D3DMTL_MFX_FG_GAME_HAS_MFG 2048u

#define D3DMTL_MFX_PRESET_DLSS4  4096u
#define D3DMTL_MFX_PRESET_FSR412 8192u
struct d3dmtl_cmd_metalfx_fg_prepare {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle depth, motion, hudless;
  uint32_t render_w, render_h;
  float jitter_x, jitter_y, mv_scale_x, mv_scale_y;
  float frame_time_ms, near_plane, far_plane, fov_y;
  uint32_t flags;
  uint32_t pad;
  float clip_to_prev[16];
};

struct d3dmtl_cmd_metalfx_upscale {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle color, depth, motion, exposure, reactive, output;
  uint32_t render_w, render_h, out_w, out_h;
  float jitter_x, jitter_y, mv_scale_x, mv_scale_y, pre_exposure;
  uint32_t flags;
  uint32_t color_off_x, color_off_y;
  uint32_t depth_off_x, depth_off_y;
  uint32_t mv_off_x, mv_off_y;
  uint32_t reactive_off_x, reactive_off_y;
  uint32_t out_off_x, out_off_y;
};

struct d3dmtl_cmd_barrier {
  struct d3dmtl_cmd_header h;
  uint64_t after_stages;
  uint64_t before_stages;
  uint32_t visibility;
  uint32_t flags;
  uint64_t rt_hash;
};

#define D3DMTL_BARRIER_PASS 1u

#define D3DMTL_BARRIER_VS_TRANS 2u

#define D3DMTL_BARRIER_END_RT_ONLY 4u

#define D3DMTL_BARRIER_BEGIN_RT_ONLY 8u

#define D3DMTL_BARRIER_BUFFER 16u

#define D3DMTL_BARRIER_CLEARED_TEX 32u
#define D3DMTL_BARRIER_UNNAMED_ALIAS 64u
#define D3DMTL_BARRIER_BC_UAV 128u

struct d3dmtl_cmd_discard {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle texture;
  uint32_t pad;
};

struct d3dmtl_cmd_set_shading_rate {
  struct d3dmtl_cmd_header h;
  uint8_t rate_x, rate_y;
  uint8_t combiner0, combiner1;
  uint32_t base_rate;
};

struct d3dmtl_cmd_set_shading_rate_image {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle texture;
  uint32_t width, height;
};

struct d3dmtl_cmd_resolve_feedback {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle fb_buffer;
  d3dmtl_handle other_res;
  uint32_t width, height, slices, mips;
  uint32_t rw, rh, grid_x, grid_y;
  uint32_t slice_words, encoded_offset;
  uint32_t flags;
  uint32_t pad;
};

struct d3dmtl_cmd_set_predication {
  struct d3dmtl_cmd_header h;
  uint64_t va;
  uint32_t op;
  uint32_t enabled;
};

struct d3dmtl_so_target {
  uint64_t va;
  uint64_t size;
  uint64_t filled_size_va;
};
struct d3dmtl_cmd_set_so_targets {
  struct d3dmtl_cmd_header h;
  uint32_t start, count;
  struct d3dmtl_so_target targets[D3DMTL_MAX_SO_SLOTS];
};

struct d3dmtl_cmd_clear_rtv {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle texture;
  uint32_t level, slice;
  float color[4];

  uint32_t num_rects;
  uint32_t layers;
};

struct d3dmtl_cmd_copy_buffer {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle src, dst;
  uint64_t src_offset, dst_offset, size;
};

struct d3dmtl_cmd_copy_tex_buf {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle texture;
  d3dmtl_handle buffer;
  uint32_t level, slice;
  uint32_t x, y, z;
  uint32_t width, height, depth;
  uint64_t buffer_offset;
  uint32_t bytes_per_row;
  uint32_t bytes_per_image;
};

struct d3dmtl_cmd_copy_tex_tex {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle src, dst;
  uint32_t src_level, src_slice, dst_level, dst_slice;
  uint32_t src_x, src_y, src_z;
  uint32_t dst_x, dst_y, dst_z;
  uint32_t width, height, depth;
  uint32_t pad;
};

enum d3dmtl_resolve_mode { D3DMTL_RESOLVE_AVERAGE, D3DMTL_RESOLVE_MIN, D3DMTL_RESOLVE_MAX, D3DMTL_RESOLVE_DECOMPRESS };
struct d3dmtl_cmd_resolve {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle src, dst;
  uint32_t src_level, src_slice, dst_level, dst_slice;
  uint32_t src_x, src_y, width, height;
  uint32_t dst_x, dst_y;
  uint32_t mode;
  uint32_t pad;
};

struct d3dmtl_cmd_set_pso {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle pso;
  uint32_t cull_mode;
  uint32_t winding;
  uint32_t fill_mode;
  uint32_t depth_clip_mode;
  float depth_bias, depth_bias_slope, depth_bias_clamp;
  uint32_t pad;
};

struct d3dmtl_rt_binding {
  d3dmtl_handle texture;
  uint32_t level, slice;
  uint32_t layers;
  uint32_t pad;
};

struct d3dmtl_cmd_set_render_targets {
  struct d3dmtl_cmd_header h;
  uint32_t num_rts;
  uint32_t dsv_has_stencil;
  struct d3dmtl_rt_binding rt[D3DMTL_MAX_RTS];
  struct d3dmtl_rt_binding dsv;
};

#define D3DMTL_MAX_VIEWPORTS 16

struct d3dmtl_cmd_set_viewports {
  struct d3dmtl_cmd_header h;
  uint32_t count;
  uint32_t pad;
  float vp[D3DMTL_MAX_VIEWPORTS][6];
};

struct d3dmtl_cmd_set_scissors {
  struct d3dmtl_cmd_header h;
  uint32_t count;
  uint32_t pad;
  int32_t rect[D3DMTL_MAX_VIEWPORTS][4];
};

struct d3dmtl_cmd_set_root_args {
  struct d3dmtl_cmd_header h;
  uint32_t size;
  uint32_t pad;
};

struct d3dmtl_cmd_draw {
  struct d3dmtl_cmd_header h;
  uint32_t primitive;
  uint32_t vertex_count, instance_count, start_vertex, start_instance;
  uint32_t pad;
};

struct d3dmtl_cmd_set_descriptor_heaps {
  struct d3dmtl_cmd_header h;
  uint64_t resource_heap;
  uint64_t sampler_heap;
};

struct d3dmtl_cmd_set_compute_pso {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle pso;
};

struct d3dmtl_cmd_dispatch {
  struct d3dmtl_cmd_header h;
  uint32_t x, y, z;
  uint32_t pad;
};

struct d3dmtl_cmd_set_index_buffer {
  struct d3dmtl_cmd_header h;
  uint64_t va;
  uint32_t size;
  uint32_t index_type;
};

struct d3dmtl_vertex_buffer {
  uint64_t va;
  uint32_t size, stride;
};

struct d3dmtl_cmd_set_vertex_buffers {
  struct d3dmtl_cmd_header h;
  uint32_t start, count;
  struct d3dmtl_vertex_buffer vb[D3DMTL_MAX_VERTEX_BUFFERS];
};

struct d3dmtl_cmd_draw_indexed {
  struct d3dmtl_cmd_header h;
  uint32_t primitive;
  uint32_t index_count, instance_count, start_index;
  int32_t base_vertex;
  uint32_t start_instance;
};

struct d3dmtl_cmd_set_blend_factor {
  struct d3dmtl_cmd_header h;
  float rgba[4];
};

struct d3dmtl_cmd_set_stencil_ref {
  struct d3dmtl_cmd_header h;
  uint32_t ref;
  uint32_t pad;
};

struct d3dmtl_cmd_set_depth_bounds {
  struct d3dmtl_cmd_header h;
  float min_depth;
  float max_depth;
};

struct d3dmtl_cmd_set_view_instance_mask {
  struct d3dmtl_cmd_header h;
  uint32_t mask;
  uint32_t pad;
};

#define D3DMTL_CLEAR_DEPTH 1u
#define D3DMTL_CLEAR_STENCIL 2u
struct d3dmtl_cmd_clear_dsv {
  struct d3dmtl_cmd_header h;
  struct d3dmtl_rt_binding dsv;
  uint32_t flags;
  float depth;
  uint32_t stencil;
  uint32_t has_stencil;
  uint32_t num_rects;
  uint32_t pad;
};

#define D3DMTL_EI_DRAW 0
#define D3DMTL_EI_DRAW_INDEXED 1
#define D3DMTL_EI_DISPATCH 2
#define D3DMTL_EI_DISPATCH_MESH 3
#define D3DMTL_EI_DISPATCH_RAYS 4
#define D3DMTL_MAX_EI_PATCHES 16
#define D3DMTL_MAX_EI_VBS 8

struct d3dmtl_ei_patch {
  uint32_t src_offset;
  uint32_t dst_offset;
  uint32_t size;
  uint32_t pad;
};

struct d3dmtl_cmd_execute_indirect {
  struct d3dmtl_cmd_header h;
  uint32_t kind;
  uint32_t primitive;
  uint32_t stride;
  uint32_t max_count;
  uint32_t action_offset;
  uint32_t num_patches;
  uint64_t args_va;
  uint64_t count_va;
  struct d3dmtl_ei_patch patches[D3DMTL_MAX_EI_PATCHES];
  uint32_t num_vb_args;
  uint32_t has_ib_arg;
  uint32_t ib_offset;
  uint32_t ei_pad;
  uint32_t vb_slots[D3DMTL_MAX_EI_VBS];
  uint32_t vb_offsets[D3DMTL_MAX_EI_VBS];
};

struct d3dmtl_cmd_peek {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle texture;
  uint32_t level, slice;
};

struct d3dmtl_write_immediate {
  uint64_t va;
  uint32_t value, mode;
};
struct d3dmtl_cmd_write_immediate {
  struct d3dmtl_cmd_header h;
  uint32_t count, pad;

};

struct d3dmtl_cmd_fill_u64 {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle dst;
  uint64_t dst_offset;
  uint64_t value, step;
  uint32_t count, stride;
};

#define D3DMTL_QUERY_KIND_OCCLUSION 0u
#define D3DMTL_QUERY_KIND_TIMESTAMP 1u
#define D3DMTL_QUERY_KIND_BINARY_OCCLUSION 2u
#define D3DMTL_QUERY_KIND_SO_STAT0 4u
#define D3DMTL_QUERY_KIND_SO_STAT1 5u
#define D3DMTL_QUERY_KIND_SO_STAT2 6u
#define D3DMTL_QUERY_KIND_SO_STAT3 7u
#define D3DMTL_QUERY_KIND_PSTAT 8u
#define D3DMTL_QUERY_KIND_PSTAT1 9u
struct d3dmtl_cmd_query {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle buffer;
  uint64_t offset;
  uint32_t begin, pad;
};

#define D3DMTL_RESOLVE_TIMESTAMP 4u
#define D3DMTL_RESOLVE_PSTAT_GS 8u
#define D3DMTL_RESOLVE_PSTAT1_GS 9u
struct d3dmtl_cmd_resolve_queries {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle src, dst;
  uint64_t src_offset, dst_offset;
  uint32_t count, binary;
};

struct d3dmtl_cmd_clear_uav {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle dst;
  uint64_t offset, size;
  uint32_t is_texture, level;
  uint32_t first_slice, num_slices;
  uint32_t width, height, depth;
  uint32_t pattern_size;
  uint8_t pattern[16];
};

struct d3dmtl_rt_lib_in {
  uint64_t dxil_ptr;
  uint64_t dxil_size;
};

#define D3DMTL_RT_EXPORT_RAYGEN 0u
#define D3DMTL_RT_EXPORT_MISS 1u
#define D3DMTL_RT_EXPORT_CALLABLE 2u
#define D3DMTL_RT_EXPORT_TRI_HITGROUP 3u
#define D3DMTL_RT_EXPORT_PROC_HITGROUP 4u

struct d3dmtl_rt_export_in {
  uint32_t kind;
  uint32_t lib_idx;
  uint32_t ah_lib_idx;
  uint32_t is_lib_idx;
  uint64_t ep_name;
  uint64_t ah_name;
  uint64_t is_name;
  d3dmtl_handle global_rs;
  d3dmtl_handle local_rs;
  uint32_t helper_lib_offset;
  uint32_t helper_lib_count;
  uint32_t reused;
  uint32_t pad0;
  d3dmtl_handle reused_export;
};

struct d3dmtl_rt_export_out {
  uint8_t identifier[32];
  d3dmtl_handle compiled_export;
};

struct d3dmtl_rt_pso_create {
  d3dmtl_handle device;
  uint32_t is_collection;
  uint32_t max_payload_bytes;
  uint32_t max_attr_bytes;
  uint32_t max_recursion_depth;
  uint32_t pipeline_flags;
  uint32_t num_libs;
  uint32_t num_exports;
  uint32_t num_helper_indices;
  uint64_t libs;
  uint64_t helper_indices;
  uint64_t exports;
  uint64_t out_exports;
  d3dmtl_handle rt_pso;
};

struct d3dmtl_rt_pso_destroy {
  d3dmtl_handle device;
  d3dmtl_handle rt_pso;
};

struct d3dmtl_cmd_set_rt_pso {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle rt_pso;
};

struct d3dmtl_cmd_dispatch_rays {
  struct d3dmtl_cmd_header h;
  uint64_t rg_addr, rg_size;
  uint64_t ms_addr, ms_size, ms_stride;
  uint64_t hg_addr, hg_size, hg_stride;
  uint64_t cb_addr, cb_size, cb_stride;
  uint32_t width, height, depth, pad;
};

uint32_t d3d12mtl_backend_call(uint32_t code, void *params);

struct d3d12mtl_host_hooks {
  uint32_t version;
  uint32_t page_size;
  void *(*alloc_shared)(uint64_t size);
  void (*free_shared)(void *host, uint64_t size);
  uint64_t (*pe_address)(const void *host);
};
void d3d12mtl_set_host_hooks(const struct d3d12mtl_host_hooks *hooks);

#ifdef __cplusplus
}
#endif

#endif
