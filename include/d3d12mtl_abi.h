/*
 * d3d12mtl: Direct3D 12 on Metal 4.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * The boundary between the D3D12 front end (PE side under Wine: d3d12.dll) and the Metal 4
 * backend (unix side: d3d12mtl.so, arm64 Mach-O, Objective-C++).
 *
 * Rules (ARCHITECTURE.md §4):
 *  - Every crossing is one call: d3d12mtl_call(code, params). Under Wine that becomes
 *    __wine_unix_call; in the native macOS build it is a direct function call.
 *  - Command list recording never crosses. Command lists are recorded into a flat byte
 *    stream (struct d3dmtl_cmd_* below) in PE memory; ExecuteCommandLists passes all of them
 *    to the backend in ONE call, which replays them into an MTL4CommandBuffer.
 *  - Everything here is plain C with fixed-width fields, so that a 32-bit (WoW64) PE side
 *    shares the layout with the 64-bit unix side. Pointers travel as uint64_t.
 *  - Backend objects are opaque uint64_t handles (a retained Objective-C object or a backend
 *    C++ object pointer). 0 is null.
 */
#ifndef D3D12MTL_ABI_H
#define D3D12MTL_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint64_t d3dmtl_handle;

#define D3DMTL_ABI_VERSION 1

enum d3dmtl_call_code {
  D3DMTL_CALL_DEVICE_CREATE,     /* struct d3dmtl_device_create */
  D3DMTL_CALL_DEVICE_DESTROY,    /* struct d3dmtl_handle_arg */
  D3DMTL_CALL_QUEUE_CREATE,      /* struct d3dmtl_queue_create */
  D3DMTL_CALL_QUEUE_DESTROY,     /* struct d3dmtl_handle_arg */
  D3DMTL_CALL_QUEUE_SUBMIT,      /* struct d3dmtl_queue_submit */
  D3DMTL_CALL_QUEUE_SIGNAL,      /* struct d3dmtl_queue_event */
  D3DMTL_CALL_QUEUE_WAIT,        /* struct d3dmtl_queue_event */
  D3DMTL_CALL_BUFFER_CREATE,     /* struct d3dmtl_buffer_create */
  D3DMTL_CALL_TEXTURE_CREATE,    /* struct d3dmtl_texture_create */
  D3DMTL_CALL_RESOURCE_DESTROY,  /* struct d3dmtl_resource_destroy */
  D3DMTL_CALL_EVENT_CREATE,      /* struct d3dmtl_event_create */
  D3DMTL_CALL_EVENT_DESTROY,     /* struct d3dmtl_handle_arg */
  D3DMTL_CALL_EVENT_VALUE,       /* struct d3dmtl_event_op: read signaled value */
  D3DMTL_CALL_EVENT_SIGNAL_CPU,  /* struct d3dmtl_event_op */
  D3DMTL_CALL_EVENT_WAIT_CPU,    /* struct d3dmtl_event_op */
  D3DMTL_CALL_ROOTSIG_CREATE,    /* struct d3dmtl_rootsig_create */
  D3DMTL_CALL_ROOTSIG_DESTROY,   /* struct d3dmtl_handle_arg */
  D3DMTL_CALL_PSO_CREATE_GRAPHICS, /* struct d3dmtl_graphics_pso_create */
  D3DMTL_CALL_PSO_DESTROY,       /* struct d3dmtl_handle_arg */
  D3DMTL_CALL_ADAPTER_INFO,      /* struct d3dmtl_device_create (only the adapter facts are filled) */
  D3DMTL_CALL_SWAPCHAIN_CREATE,  /* struct d3dmtl_swapchain_create */
  D3DMTL_CALL_SWAPCHAIN_DESTROY, /* struct d3dmtl_handle_arg */
  D3DMTL_CALL_SWAPCHAIN_RESIZE,  /* struct d3dmtl_swapchain_resize */
  D3DMTL_CALL_SWAPCHAIN_PRESENT, /* struct d3dmtl_swapchain_present */
  D3DMTL_CALL_SAMPLER_CREATE,    /* struct d3dmtl_sampler_create */
  D3DMTL_CALL_TEXTURE_VIEW_CREATE, /* struct d3dmtl_texture_view_create */
  D3DMTL_CALL_OBJECT_RELEASE,    /* struct d3dmtl_handle_arg: release a retained Metal object (views) */
  D3DMTL_CALL_PSO_CREATE_COMPUTE, /* struct d3dmtl_compute_pso_create */
  D3DMTL_CALL_LOG,               /* struct d3dmtl_log: a log line from the PE side (GUI games have no console) */
  D3DMTL_CALL_BUFFER_VIEW_CREATE, /* struct d3dmtl_buffer_view_create: typed buffer SRV/UAV */
  D3DMTL_CALL_HEAP_CREATE,       /* struct d3dmtl_heap_create: an MTLHeap for placed resources (destroy: RESOURCE_DESTROY) */
  D3DMTL_CALL_TEXTURE_SIZE,      /* struct d3dmtl_texture_create: in-heap size and alignment (out: heap_size, heap_align) */
  D3DMTL_CALL_UPDATE_TILE_MAPPINGS, /* struct d3dmtl_tile_mapping_update + ops: UpdateTileMappings on a placement-sparse resource */
  D3DMTL_CALL_COPY_TILE_MAPPINGS,   /* struct d3dmtl_tile_mapping_copy + ops: CopyTileMappings */
  D3DMTL_CALL_RT_PREBUILD_INFO,     /* struct d3dmtl_rt_prebuild_info: GetRaytracingAccelerationStructurePrebuildInfo */
  D3DMTL_CALL_TEXTURE_WRITE_SUBRESOURCE, /* struct d3dmtl_texture_subresource_io: WriteToSubresource */
  D3DMTL_CALL_TEXTURE_READ_SUBRESOURCE,  /* struct d3dmtl_texture_subresource_io: ReadFromSubresource */
  D3DMTL_CALL_COUNT
};

/* Status codes (NTSTATUS-compatible: 0 is success). */
#define D3DMTL_OK 0u
#define D3DMTL_E_FAIL 0xC0000001u
#define D3DMTL_E_OUTOFMEMORY 0xC0000017u
#define D3DMTL_E_INVALIDARG 0xC000000Du
#define D3DMTL_E_TIMEOUT 0x00000102u /* STATUS_TIMEOUT */

struct d3dmtl_handle_arg {
  d3dmtl_handle handle;
};

struct d3dmtl_device_create {
  uint32_t abi_version;           /* in: D3DMTL_ABI_VERSION */
  uint32_t pad;
  d3dmtl_handle device;           /* out */
  /* out: adapter facts the front end reports through D3D12/DXGI */
  char name[128];
  uint64_t recommended_working_set;
  uint64_t max_buffer_length;
  uint32_t supports_metal4;
  uint32_t argument_buffers_tier; /* MTLArgumentBuffersTier raw value */
  uint32_t gpu_family_apple;      /* highest N with MTLGPUFamilyAppleN supported */
  uint32_t edr_headroom_x100;     /* out: main screen's potential EDR headroom x 100 (100 = SDR only) */
  uint64_t current_allocated;     /* out: MTLDevice.currentAllocatedSize (process-wide) */
  uint64_t total_memory;          /* out: physical RAM of the Mac */
  uint64_t process_footprint;     /* out: this process's physical footprint (all memory, GPU included) */
  uint64_t exe_base;              /* in: where the game's executable is mapped (game-specific fixes use RVAs) */
  uint32_t supports_placement_sparse; /* out: Metal placement sparse resources (macOS 26.4+): tiled resources tier 4 */
  uint32_t supports_raytracing;       /* out: hardware ray tracing: DXR 1.1 */
  uint32_t supports_denoiser;         /* out: MetalFX temporal denoised scaler (DLSS ray reconstruction) */
  uint32_t pad_caps;
};

enum d3dmtl_queue_type { D3DMTL_QUEUE_DIRECT, D3DMTL_QUEUE_COMPUTE, D3DMTL_QUEUE_COPY };

struct d3dmtl_queue_create {
  d3dmtl_handle device;
  uint32_t type;                  /* enum d3dmtl_queue_type */
  uint32_t pad;
  d3dmtl_handle queue;            /* out */
};

/* One recorded command list. */
struct d3dmtl_stream {
  uint64_t data;                  /* pointer to the first struct d3dmtl_cmd_header */
  uint64_t size;                  /* bytes */
};

struct d3dmtl_queue_submit {
  d3dmtl_handle queue;
  uint64_t streams;               /* pointer to struct d3dmtl_stream[count] */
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
  uint32_t storage;               /* enum d3dmtl_storage */
  uint32_t pad;
  d3dmtl_handle buffer;           /* out */
  uint64_t gpu_address;           /* out: MTLBuffer.gpuAddress, used as D3D12_GPU_VIRTUAL_ADDRESS */
  uint64_t cpu_address;           /* out: contents, shared storage only */
  d3dmtl_handle heap;             /* placed resource: its MTLHeap (0 = own memory) */
  uint64_t heap_offset;
  uint32_t placed;                /* out: 1 when it lives in the heap (0: own memory, the fallback) */
  uint32_t sparse;                /* in: 1 = a placement-sparse buffer (64 KiB tiles, mapped by D3DMTL_CALL_UPDATE_TILE_MAPPINGS) */
};

struct d3dmtl_heap_create {
  d3dmtl_handle device;
  uint64_t size;
  uint32_t storage;               /* enum d3dmtl_storage */
  uint32_t pad;
  d3dmtl_handle heap;             /* out */
};

enum d3dmtl_texture_kind { D3DMTL_TEX_1D, D3DMTL_TEX_1D_ARRAY, D3DMTL_TEX_2D, D3DMTL_TEX_2D_ARRAY,
                           D3DMTL_TEX_2D_MS, D3DMTL_TEX_2D_MS_ARRAY, D3DMTL_TEX_3D };

#define D3DMTL_TEX_USAGE_SHADER_READ 0x1u
#define D3DMTL_TEX_USAGE_SHADER_WRITE 0x2u
#define D3DMTL_TEX_USAGE_RENDER_TARGET 0x4u
#define D3DMTL_TEX_USAGE_PIXEL_FORMAT_VIEW 0x8u /* views with another format (typeless, sRGB pairs) */
#define D3DMTL_TEX_USAGE_SPARSE 0x10u           /* placement sparse (reserved resource), 64 KiB tiles */

struct d3dmtl_texture_create {
  d3dmtl_handle device;
  uint32_t kind;                  /* enum d3dmtl_texture_kind */
  uint32_t pixel_format;          /* MTLPixelFormat raw value */
  uint32_t width, height, depth_or_array;
  uint32_t mip_levels;
  uint32_t sample_count;
  uint32_t usage;                 /* D3DMTL_TEX_USAGE_* */
  uint32_t storage;               /* enum d3dmtl_storage */
  uint32_t pad;
  d3dmtl_handle texture;          /* out */
  uint64_t resource_id;           /* out: MTLResourceID._impl, for descriptor heaps */
  uint64_t buffer_va, buffer_size; /* out: a texture kept in a buffer (64-bit atomic emulation), else 0 */
  d3dmtl_handle heap;             /* placed resource: its MTLHeap (0 = own memory) */
  uint64_t heap_offset;
  uint64_t heap_size, heap_align; /* out of D3DMTL_CALL_TEXTURE_SIZE */
  uint32_t placed;                /* out: 1 when it lives in the heap */
  uint32_t pad2;
  /* out, sparse textures: tile size in texels for 64 KiB pages, first mip of the tail, tail size in bytes */
  uint32_t sparse_tile_w, sparse_tile_h, sparse_tile_d, first_mip_in_tail, tail_size_bytes, pad3;
};

/* CPU texture subresource transfer (ID3D12Resource::WriteToSubresource / ReadFromSubresource / Map). */
struct d3dmtl_texture_subresource_io {
  d3dmtl_handle device;
  d3dmtl_handle texture;
  uint32_t level, slice;
  uint32_t x, y, z;
  uint32_t w, h, d;
  uint32_t row_pitch, depth_pitch;
  uint32_t block_size, block_bytes; /* 1 or 4 (BCn); bytes per texel or per 4x4 block */
  uint64_t data_ptr;
};

/* ---- tiled resources: Metal placement sparse mappings ---- */
struct d3dmtl_tile_op {           /* one Metal mapping operation; regions are in tiles */
  uint32_t map;                   /* 1 = map, 0 = unmap */
  uint32_t level, slice, pad;
  uint32_t x, y, z, w, h, d;      /* textures: the region */
  uint64_t buf_offset, buf_count; /* buffers: the tile range */
  uint64_t heap_offset;           /* first heap tile (map only) */
};
struct d3dmtl_tile_mapping_update {
  d3dmtl_handle queue, resource, heap;
  uint32_t is_buffer, count;
  uint64_t ops;                   /* pointer to struct d3dmtl_tile_op[count] */
};
struct d3dmtl_tile_copy_op {
  uint32_t src_x, src_y, src_z, w, h, d;
  uint32_t src_level, src_slice, dst_x, dst_y, dst_z, dst_level, dst_slice, pad;
  uint64_t src_offset, count, dst_offset; /* buffers: tiles */
};
struct d3dmtl_tile_mapping_copy {
  d3dmtl_handle queue, src, dst;
  uint32_t is_buffer, count;
  uint64_t ops;                   /* pointer to struct d3dmtl_tile_copy_op[count] */
};

/* ---- ray tracing: D3D12_RAYTRACING_GEOMETRY_DESC reduced ---- */
struct d3dmtl_rt_geom_desc {
  uint32_t type;                  /* 0 triangles, 1 AABBs */
  uint32_t flags;                 /* D3D12_RAYTRACING_GEOMETRY_FLAGS */
  uint64_t transform_va;          /* triangles: 3x4 row-major float transform or 0 */
  uint32_t index_format;          /* DXGI_FORMAT_R16_UINT / R32_UINT / 0 (no index buffer) */
  uint32_t vertex_format;         /* DXGI_FORMAT (R32G32B32_FLOAT, R16G16B16A16_FLOAT, R32G32_FLOAT ...) */
  uint32_t index_count, vertex_count;
  uint64_t index_va, vertex_va, vertex_stride;
  uint64_t aabb_count, aabb_va, aabb_stride;
};
struct d3dmtl_rt_prebuild_info {
  d3dmtl_handle device;
  uint32_t is_tlas, build_flags;  /* D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS */
  uint32_t count;                 /* BLAS: geometries; TLAS: instances */
  uint32_t pad;
  uint64_t geoms;                 /* pointer to struct d3dmtl_rt_geom_desc[count] (BLAS) */
  uint64_t result_bytes, scratch_bytes, update_scratch_bytes; /* out */
};

struct d3dmtl_resource_destroy {
  d3dmtl_handle device;
  d3dmtl_handle resource;
};

struct d3dmtl_event_create {
  d3dmtl_handle device;
  uint64_t initial_value;
  d3dmtl_handle event;            /* out: MTLSharedEvent */
};

struct d3dmtl_event_op {
  d3dmtl_handle event;
  uint64_t value;                 /* in for SIGNAL/WAIT, out for VALUE */
  uint64_t timeout_ms;            /* WAIT: UINT64_MAX = infinite */
};

/* ---- root signatures ----
 * Values are D3D12's, which are also Metal Shader Converter's (IRRootParameterType,
 * IRDescriptorRangeType, IRShaderVisibility, IRRootSignatureFlags); both sides static_assert. */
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
  uint32_t type;                  /* D3DMTL_RANGE_* */
  uint32_t num_descriptors;       /* UINT32_MAX = unbounded */
  uint32_t base_register;
  uint32_t register_space;
  uint32_t offset_from_table_start; /* UINT32_MAX = append */
  uint32_t flags;                 /* D3D12_DESCRIPTOR_RANGE_FLAGS */
};

struct d3dmtl_root_param {
  uint32_t type;                  /* D3DMTL_ROOT_PARAM_* */
  uint32_t visibility;            /* D3D12_SHADER_VISIBILITY */
  uint32_t shader_register;       /* constants / root descriptors */
  uint32_t register_space;
  uint32_t num_32bit_values;      /* constants */
  uint32_t num_ranges;            /* tables */
  uint64_t ranges;                /* pointer to struct d3dmtl_descriptor_range[num_ranges] */
};

/* Static sampler: D3D12_STATIC_SAMPLER_DESC's layout, which is also IRStaticSamplerDescriptor's. */
struct d3dmtl_static_sampler {
  uint32_t filter, address_u, address_v, address_w;
  float mip_lod_bias;
  uint32_t max_anisotropy, comparison, border_color;
  float min_lod, max_lod;
  uint32_t shader_register, register_space, visibility;
};

struct d3dmtl_rootsig_create {
  d3dmtl_handle device;
  uint64_t params;                /* pointer to struct d3dmtl_root_param[num_params] */
  uint32_t num_params;
  uint32_t flags;                 /* D3D12_ROOT_SIGNATURE_FLAGS */
  uint32_t num_static_samplers;
  uint32_t pad;
  uint64_t static_samplers;       /* pointer to struct d3dmtl_static_sampler[num_static_samplers] */
  d3dmtl_handle rootsig;          /* out */
  /* out: byte offset of each root parameter in the top-level argument buffer, and its size */
  uint32_t param_offset[D3DMTL_MAX_ROOT_PARAMS];
  uint32_t top_level_size;
  /* out: MSC puts all static samplers in one extra descriptor table after the parameters; the
   * backend builds that table, and its GPU address must be stored at this offset in every
   * top-level argument buffer (UINT32_MAX = no static samplers). */
  uint32_t static_table_offset;
  uint64_t static_table_va;
};

/* ---- pipelines ---- */
#define D3DMTL_MAX_RTS 8
#define D3DMTL_MAX_INPUT_ELEMENTS 32
#define D3DMTL_MAX_VERTEX_BUFFERS 32

/* Blend state of one render target, D3D12_BLEND / D3D12_BLEND_OP values. */
struct d3dmtl_blend_rt {
  uint32_t enable;
  uint32_t src, dst, op;
  uint32_t src_alpha, dst_alpha, op_alpha;
  uint32_t logic_op;              /* 0x100 | D3D12_LOGIC_OP when enabled (not supported by Metal) */
};

/* One D3D12_INPUT_ELEMENT_DESC, resolved: absolute offset, Metal vertex format. */
struct d3dmtl_input_element {
  char semantic[32];              /* lower case, as MSC's reflection names inputs ("position") */
  uint32_t semantic_index;
  uint32_t vertex_format;         /* MTLVertexFormat */
  uint32_t slot;                  /* input slot = vertex buffer index */
  uint32_t offset;
  uint32_t per_instance;
  uint32_t step_rate;
  uint32_t dxgi_format;           /* DXGI_FORMAT (MSC's stage-in function for geometry shaders) */
};

/* D3D12_DEPTH_STENCIL_DESC, D3D12 values. face = {fail, depth_fail, pass, func}. */
struct d3dmtl_depth_stencil {
  uint32_t depth_enable, depth_write, depth_func;
  uint32_t stencil_enable, stencil_read_mask, stencil_write_mask;
  uint32_t front[4], back[4];
};

/* Stream output declaration entry (D3D12_SO_DECLARATION_ENTRY). */
#define D3DMTL_MAX_SO_ENTRIES 32
#define D3DMTL_MAX_SO_SLOTS 4
struct d3dmtl_so_entry {
  char semantic[32];              /* lower case, or "" for NULL SemanticName padding gaps */
  uint32_t semantic_index;
  uint8_t stream, start_component, component_count, output_slot;
};

/* Graphics stages d3d12mtl does not translate (d3dmtl_graphics_pso_create.skipped_stages): the PSO is a
 * placeholder (its draws are skipped). Geometry and hull/domain shaders (and their combination) run
 * through MSC's emulation (a Metal mesh pipeline); these bits are set only when that is turned off. */
#define D3DMTL_STAGE_HS 1u
#define D3DMTL_STAGE_DS 2u
#define D3DMTL_STAGE_GS 4u

struct d3dmtl_graphics_pso_create {
  d3dmtl_handle device;
  d3dmtl_handle rootsig;
  uint64_t vs, vs_size;           /* DXIL container */
  uint64_t ps, ps_size;           /* DXIL container, 0 = no pixel shader */
  uint64_t gs, gs_size;           /* DXIL container, 0 = no geometry shader */
  uint64_t hs, hs_size, ds, ds_size; /* DXIL containers, 0 = no tessellation */
  uint64_t as, as_size, ms, ms_size; /* DXIL containers: a mesh shader pipeline (ms != 0; as = 0: none); vs is 0 */
  uint32_t num_rts;
  uint32_t rt_format[D3DMTL_MAX_RTS];     /* MTLPixelFormat */
  uint32_t rt_write_mask[D3DMTL_MAX_RTS]; /* D3D12 mask: R=1 G=2 B=4 A=8 */
  uint32_t sample_count;
  uint32_t topology_class;        /* MTLPrimitiveTopologyClass */
  uint32_t alpha_to_coverage;
  struct d3dmtl_blend_rt blend[D3DMTL_MAX_RTS];
  uint32_t num_elements;
  uint32_t skipped_stages;        /* D3DMTL_STAGE_HS/DS/GS: shaders given but not translated */
  uint64_t elements;              /* pointer to struct d3dmtl_input_element[num_elements] */
  uint32_t num_so_entries;
  uint32_t so_rasterized_stream;  /* D3D12_SO_NO_RASTERIZED_STREAM (0xffffffff) or stream index */
  uint32_t so_strides[D3DMTL_MAX_SO_SLOTS];
  uint64_t so_entries;            /* pointer to struct d3dmtl_so_entry[num_so_entries] */
  struct d3dmtl_depth_stencil depth_stencil;
  d3dmtl_handle pso;              /* out */
  char error[512];                /* out: message when the call fails */
};

/* ---- descriptors ----
 * CBV/SRV/UAV and sampler heaps hold Metal Shader Converter's IRDescriptorTableEntry
 * ({gpuVA, textureViewID, metadata}, 24 bytes), written by the PE side directly: buffers need no
 * backend call. Samplers and texture views are Metal objects, so creating them crosses once. */
#define D3DMTL_DESCRIPTOR_SIZE 24

struct d3dmtl_descriptor {
  uint64_t gpu_va;
  uint64_t texture_view_id;       /* MTLResourceID */
  uint64_t metadata;
};

/* D3D12_SAMPLER_DESC values */
struct d3dmtl_sampler_create {
  d3dmtl_handle device;
  uint32_t filter, address_u, address_v, address_w;
  float mip_lod_bias;
  uint32_t max_anisotropy, comparison;
  float border_color[4];
  float min_lod, max_lod;
  uint32_t pad;
  uint64_t resource_id;           /* out: MTLSamplerState.gpuResourceID */
};

#define D3DMTL_TEX_VIEW_NEED_OBJECT 1ull /* in view: require a real MTLTexture object (e.g. RTV/DSV/peek) */
struct d3dmtl_texture_view_create {
  d3dmtl_handle device;
  d3dmtl_handle texture;
  uint32_t pixel_format;          /* MTLPixelFormat */
  uint32_t texture_type;          /* MTLTextureType */
  uint32_t level_start, level_count;
  uint32_t slice_start, slice_count;
  d3dmtl_handle view;             /* in: D3DMTL_TEX_VIEW_NEED_OBJECT or 0; out: release with D3DMTL_CALL_OBJECT_RELEASE */
  uint64_t resource_id;           /* out */
};

/* Typed buffer view (Buffer<T>, RWBuffer<T>): a texture-buffer view of an MTLBuffer. Metal wants
 * the view's start aligned; the rest is an element offset MSC applies in the shader
 * (descriptor metadata bits 32..39, typed flag bit 63). */
#define D3DMTL_BUF_VIEW_RGB32 1u  /* emulated DXGI_FORMAT_R32G32B32_{FLOAT,UINT,SINT} as 3x R32 */
struct d3dmtl_buffer_view_create {
  d3dmtl_handle device;
  d3dmtl_handle buffer;
  uint64_t offset;                /* bytes from the buffer start to the first element */
  uint32_t elements;
  uint32_t pixel_format;          /* MTLPixelFormat of one element */
  uint32_t element_size;
  uint32_t writable;
  d3dmtl_handle view;             /* out: release with D3DMTL_CALL_OBJECT_RELEASE */
  uint64_t resource_id;           /* out */
  uint32_t element_offset;        /* out: elements between the view's start and the first element */
  uint32_t flags;                 /* D3DMTL_BUF_VIEW_* */
};

struct d3dmtl_compute_pso_create {
  d3dmtl_handle device;
  d3dmtl_handle rootsig;
  uint64_t cs, cs_size;           /* DXIL container */
  d3dmtl_handle pso;              /* out */
  uint32_t threads[3];            /* out: numthreads */
  uint32_t pad;
  char error[512];                /* out */
};

struct d3dmtl_log {
  char text[1024];
};

/* ---- swap chains (window output) ----
 * The window's CAMetalLayer comes from Wine's winemac.drv (its exported `macdrv_functions`
 * table, as winemetal uses it). Back buffers are ordinary textures of the device; Present copies one
 * into the layer's next drawable on the presenting queue. */
struct d3dmtl_swapchain_create {
  d3dmtl_handle device;
  uint64_t hwnd;                  /* HWND of the window */
  uint32_t width, height;         /* back buffer size = drawable size */
  uint32_t layer_format;          /* MTLPixelFormat of the CAMetalLayer */
  uint32_t wsd_window;            /* Linux engine: the top-level window's wsd window (0 elsewhere) */
  d3dmtl_handle swapchain;        /* out */
  char error[256];                /* out */
};

struct d3dmtl_swapchain_resize {
  d3dmtl_handle swapchain;
  uint32_t width, height;
  uint32_t layer_format;          /* 0 = keep */
  uint32_t color_space;           /* DXGI_COLOR_SPACE_TYPE + 1; 0 = keep */
  uint32_t hdr_meta_valid;        /* V1: 1 = update HDR10 mastering/CLL metadata */
  float hdr_max_mastering_nits;
  float hdr_min_mastering_nits;
  float hdr_max_cll;
  float hdr_max_fall;
};

#define D3DMTL_PRESENT_FG_CYCLE 1u
#define D3DMTL_PRESENT_LATENCY_SET (1u << 1)
#define D3DMTL_PRESENT_REFLEX_SET (1u << 2)   /* game called NvAPI_D3D_SetSleepMode */
#define D3DMTL_PRESENT_REFLEX_ON (1u << 3)    /* Reflex Low Latency On */
#define D3DMTL_PRESENT_REFLEX_BOOST (1u << 4) /* Reflex Low Latency On + Boost */
#define D3DMTL_PRESENT_REFLEX_SLEEP (1u << 5) /* NvAPI_D3D_Sleep ran before this Present */
#define D3DMTL_PRESENT_LATENCY_SHIFT 8u
#define D3DMTL_PRESENT_LATENCY_MASK 0x7Fu
#define D3DMTL_PRESENT_HOLD_VALID (1u << 15) /* out: upper 16 bits of flags carry pure Metal Present hold in us */
#define D3DMTL_PRESENT_HOLD_SHIFT 16u
struct d3dmtl_swapchain_present {
  d3dmtl_handle swapchain;
  d3dmtl_handle queue;
  d3dmtl_handle texture;          /* the back buffer to show */
  uint32_t sync_interval;         /* 0 = no vsync */
  uint32_t flags;                 /* D3DMTL_PRESENT_* */
};

/* ---------------------------------------------------------------------------------------
 * Command stream. Records are packed back to back, each 8-byte aligned, starting with a
 * header whose size covers the whole record (header included).
 * ------------------------------------------------------------------------------------- */

enum d3dmtl_cmd_op {
  D3DMTL_CMD_BARRIER = 1,          /* struct d3dmtl_cmd_barrier */
  D3DMTL_CMD_CLEAR_RTV,            /* struct d3dmtl_cmd_clear_rtv */
  D3DMTL_CMD_COPY_BUFFER,          /* struct d3dmtl_cmd_copy_buffer */
  D3DMTL_CMD_COPY_TEX_TO_BUF,      /* struct d3dmtl_cmd_copy_tex_buf */
  D3DMTL_CMD_COPY_BUF_TO_TEX,      /* struct d3dmtl_cmd_copy_tex_buf */
  D3DMTL_CMD_COPY_TEX_TO_TEX,      /* struct d3dmtl_cmd_copy_tex_tex */
  D3DMTL_CMD_SET_PSO,              /* struct d3dmtl_cmd_set_pso */
  D3DMTL_CMD_SET_RENDER_TARGETS,   /* struct d3dmtl_cmd_set_render_targets */
  D3DMTL_CMD_SET_VIEWPORTS,        /* struct d3dmtl_cmd_set_viewports */
  D3DMTL_CMD_SET_SCISSORS,         /* struct d3dmtl_cmd_set_scissors */
  D3DMTL_CMD_SET_ROOT_ARGS,        /* struct d3dmtl_cmd_set_root_args + bytes */
  D3DMTL_CMD_DRAW,                 /* struct d3dmtl_cmd_draw */
  D3DMTL_CMD_SET_DESCRIPTOR_HEAPS, /* struct d3dmtl_cmd_set_descriptor_heaps */
  D3DMTL_CMD_SET_COMPUTE_PSO,      /* struct d3dmtl_cmd_set_compute_pso */
  D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS, /* struct d3dmtl_cmd_set_root_args + bytes */
  D3DMTL_CMD_DISPATCH,             /* struct d3dmtl_cmd_dispatch */
  D3DMTL_CMD_SET_INDEX_BUFFER,     /* struct d3dmtl_cmd_set_index_buffer */
  D3DMTL_CMD_SET_VERTEX_BUFFERS,   /* struct d3dmtl_cmd_set_vertex_buffers */
  D3DMTL_CMD_DRAW_INDEXED,         /* struct d3dmtl_cmd_draw_indexed */
  D3DMTL_CMD_SET_BLEND_FACTOR,     /* struct d3dmtl_cmd_set_blend_factor */
  D3DMTL_CMD_SET_STENCIL_REF,      /* struct d3dmtl_cmd_set_stencil_ref */
  D3DMTL_CMD_CLEAR_DSV,            /* struct d3dmtl_cmd_clear_dsv */
  D3DMTL_CMD_EXECUTE_INDIRECT,     /* struct d3dmtl_cmd_execute_indirect */
  D3DMTL_CMD_FILL_U64,             /* struct d3dmtl_cmd_fill_u64 */
  D3DMTL_CMD_CLEAR_UAV,            /* struct d3dmtl_cmd_clear_uav */
  D3DMTL_CMD_PEEK,                 /* struct d3dmtl_cmd_peek (debugging: D3D12MTL_PEEK_DIR) */
  D3DMTL_CMD_METALFX_UPSCALE,      /* struct d3dmtl_cmd_metalfx_upscale */
  D3DMTL_CMD_METALFX_FG_PREPARE,   /* struct d3dmtl_cmd_metalfx_fg_prepare */
  D3DMTL_CMD_WRITE_IMMEDIATE,      /* struct d3dmtl_cmd_write_immediate + count d3dmtl_write_immediate */
  D3DMTL_CMD_RESOLVE,              /* struct d3dmtl_cmd_resolve */
  D3DMTL_CMD_QUERY,                /* struct d3dmtl_cmd_query: BeginQuery/EndQuery (occlusion) */
  D3DMTL_CMD_RESOLVE_QUERIES,      /* struct d3dmtl_cmd_resolve_queries */
  D3DMTL_CMD_DISPATCH_MESH,        /* struct d3dmtl_cmd_dispatch: DispatchMesh's threadgroup counts */
  D3DMTL_CMD_BUILD_AS,             /* struct d3dmtl_cmd_build_as + geoms */
  D3DMTL_CMD_COPY_AS,              /* struct d3dmtl_cmd_copy_as */
  D3DMTL_CMD_EMIT_AS_POSTBUILD,    /* struct d3dmtl_cmd_emit_as_postbuild + source VAs */
  D3DMTL_CMD_METALFX_DENOISE,      /* struct d3dmtl_cmd_metalfx_denoise */
  D3DMTL_CMD_DISCARD,              /* struct d3dmtl_cmd_discard */
  D3DMTL_CMD_SET_SHADING_RATE,     /* struct d3dmtl_cmd_set_shading_rate */
  D3DMTL_CMD_SET_PREDICATION,      /* struct d3dmtl_cmd_set_predication */
  D3DMTL_CMD_SET_SO_TARGETS,       /* struct d3dmtl_cmd_set_so_targets */
};







struct d3dmtl_cmd_header {
  uint16_t op;                     /* enum d3dmtl_cmd_op */
  uint16_t reserved;
  uint32_t size;                   /* bytes, multiple of 8 */
};

/* BuildRaytracingAccelerationStructure. For a TLAS the instance descriptors are read from instance_va (D3D12 layout,
 * or pointers to it when instances_are_pointers). The AS lives in an MTLAccelerationStructure keyed by dst_va; the
 * 64-bit resource id that shaders need is written at dst_va (IRRaytracingAccelerationStructureGPUHeader). */
#define D3DMTL_AS_UPDATE 1u
#define D3DMTL_AS_POINTERS 2u
struct d3dmtl_cmd_build_as {
  struct d3dmtl_cmd_header h;
  uint64_t dst_va, src_va, scratch_va, scratch_size;
  uint64_t instance_va;            /* TLAS */
  uint32_t is_tlas, build_flags;
  uint32_t count;                  /* TLAS: instances; BLAS: geometries (struct d3dmtl_rt_geom_desc follow) */
  uint32_t flags;                  /* D3DMTL_AS_* */
};
struct d3dmtl_cmd_copy_as {
  struct d3dmtl_cmd_header h;
  uint64_t dst_va, src_va;
  uint32_t mode;                   /* D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE */
  uint32_t pad;
};
struct d3dmtl_cmd_emit_as_postbuild {
  struct d3dmtl_cmd_header h;
  uint64_t dst_va;
  uint32_t info_type;              /* D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_TYPE */
  uint32_t count;                  /* source VAs follow */
};
/* DLSS ray reconstruction: MetalFX temporal denoised scaler. 0 handle = none. */
struct d3dmtl_cmd_metalfx_denoise {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle color, depth, motion, diffuse_albedo, specular_albedo, normal, roughness, exposure, reactive, output;
  d3dmtl_handle specular_hit_distance, denoise_strength_mask, transparency_overlay;
  uint32_t render_w, render_h, out_w, out_h;
  float jitter_x, jitter_y, mv_scale_x, mv_scale_y, pre_exposure;
  uint32_t flags;                  /* D3DMTL_MFX_* */
  float world_to_view[16], view_to_clip[16]; /* column-major */
};



/* MetalFX temporal upscale (include/d3d12mtl_metalfx.h: the NGX/DLSS replacement DLL asks for
   it through SetPrivateData on the command list). Texture handles of the resources; 0 = none. */
#define D3DMTL_MFX_RESET          1u
#define D3DMTL_MFX_DEPTH_REVERSED 2u
#define D3DMTL_MFX_AUTO_EXPOSURE  4u
#define D3DMTL_MFX_JITTERED_MV    8u   /* motion vectors include the jitter (MetalFX: jitteredMotionVectorsEnabled) */
#define D3DMTL_MFX_DISPLAY_RES_MV 32u  /* motion vectors at output resolution (FFX: ENABLE_DISPLAY_RES_MV) */
/* MetalFX frame generation: this frame's depth and motion vectors (render resolution) and camera.
   The next present of the swap chain interpolates a frame between the previous and this one. */
#define D3DMTL_MFX_FG_ENABLED 16u
/* With a frame generation prepare (CPU side, when recorded): the swap chain drops the next Present
   (SKIP_ONE) or the next two (SKIP_TWO). DLSS frame generation (Streamline) presents its own generated
   frame(s) first, 1 for 2x, 2 for multi-frame 3x, then the real one; ours are made at the real one's
   present (ANR), so theirs are dropped. */
#define D3DMTL_MFX_FG_SKIP_ONE 64u
#define D3DMTL_MFX_FG_SKIP_TWO 512u
/* With a frame generation prepare: the game asks for 3x (DLSS multi-frame); a change of this bit sets ANR's mode (the hotkey can override until it changes). */
#define D3DMTL_MFX_FG_WANT_3X 1024u
/* Explicit NGX DLSS quality preset routing for the Metal 4 neural SR backend:
   - PRESET_DLSS4  : Native/DLAA (1.00), Ultra Quality (0.77), Quality (0.67), Balanced (0.58) -> DLSS 4 ViT + 512KB LUT
   - PRESET_FSR412 : Performance (0.50), Ultra Performance (0.33) -> FSR 4.1.2 Recurrent + Clamped Lanczos-2 */
#define D3DMTL_MFX_PRESET_DLSS4  4096u
#define D3DMTL_MFX_PRESET_FSR412 8192u
struct d3dmtl_cmd_metalfx_fg_prepare {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle depth, motion, hudless;
  uint32_t render_w, render_h;
  float jitter_x, jitter_y, mv_scale_x, mv_scale_y;
  float frame_time_ms, near_plane, far_plane, fov_y;
  uint32_t flags;                  /* D3DMTL_MFX_RESET, D3DMTL_MFX_DEPTH_REVERSED, D3DMTL_MFX_FG_ENABLED */
  uint32_t pad;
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

/* A D3D12 ResourceBarrier batch, reduced to Metal 4 stage masks. */
struct d3dmtl_cmd_barrier {
  struct d3dmtl_cmd_header h;
  uint64_t after_stages;           /* MTLStages: producers to wait for */
  uint64_t before_stages;          /* MTLStages: consumers that wait */
  uint32_t visibility;             /* MTL4VisibilityOptions */
  uint32_t flags;                  /* D3DMTL_BARRIER_* */
  uint64_t rt_hash;                /* XOR-mix of bound RT/DSV keys for END_RT_ONLY / BEGIN_RT_ONLY */
};
/* The barrier may concern the open render pass: it names a resource bound as a render target or
   depth target when it was recorded (or the bound targets were not known: start of a list), or it
   is an aliasing barrier. Without it a barrier cannot affect what the pass's own draws see. */
#define D3DMTL_BARRIER_PASS 1u
/* A non-UAV transition/aliasing/enhanced barrier includes Vertex/Object/Mesh in before_stages. */
#define D3DMTL_BARRIER_VS_TRANS 2u
/* Every transition in this barrier moves a currently-bound RT/DSV out of RENDER_TARGET / DEPTH_WRITE. */
#define D3DMTL_BARRIER_END_RT_ONLY 4u
/* Every transition in this barrier moves a resource into RENDER_TARGET / DEPTH_WRITE only. */
#define D3DMTL_BARRIER_BEGIN_RT_ONLY 8u
/* The barrier involves a buffer, global, or aliasing synchronization (may consume resolved query buffers). */
#define D3DMTL_BARRIER_BUFFER 16u
/* The barrier transitions/aliases a texture that had ClearRTV/ClearDSV recorded in this command list. */
#define D3DMTL_BARRIER_CLEARED_TEX 32u

struct d3dmtl_cmd_discard {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle texture;
  uint32_t pad;
};

struct d3dmtl_cmd_set_shading_rate {
  struct d3dmtl_cmd_header h;
  uint8_t rate_x, rate_y;
  uint16_t pad;
  uint32_t pad2;
};

struct d3dmtl_cmd_set_predication {
  struct d3dmtl_cmd_header h;
  uint64_t va;                     /* 0 when disabled */
  uint32_t op;                     /* 0 = EQUAL_ZERO (skip if == 0), 1 = NOT_EQUAL_ZERO (skip if != 0) */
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
  uint32_t level, slice;           /* slice: array layer or depth plane */
  float color[4];
  /* 0 rects = whole view; otherwise num_rects int32 {left, top, right, bottom} follow */
  uint32_t num_rects;
  uint32_t layers;                 /* slices of the view to clear (>= 1) */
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

/* ResolveSubresource(Region): multisampled src -> single-sampled dst. */
enum d3dmtl_resolve_mode { D3DMTL_RESOLVE_AVERAGE, D3DMTL_RESOLVE_MIN, D3DMTL_RESOLVE_MAX };
struct d3dmtl_cmd_resolve {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle src, dst;
  uint32_t src_level, src_slice, dst_level, dst_slice;
  uint32_t src_x, src_y, width, height; /* the source rectangle */
  uint32_t dst_x, dst_y;
  uint32_t mode;                   /* enum d3dmtl_resolve_mode */
  uint32_t pad;
};

/* Pipeline plus the fixed-function state D3D12 keeps in the PSO but Metal sets on the encoder. */
struct d3dmtl_cmd_set_pso {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle pso;
  uint32_t cull_mode;              /* MTLCullMode */
  uint32_t winding;                /* MTLWinding */
  uint32_t fill_mode;              /* MTLTriangleFillMode */
  uint32_t depth_clip_mode;        /* MTLDepthClipMode */
  float depth_bias, depth_bias_slope, depth_bias_clamp;
  uint32_t pad;
};

struct d3dmtl_rt_binding {
  d3dmtl_handle texture;           /* 0 = unbound */
  uint32_t level, slice;
  uint32_t layers;                 /* >1: layered (slice from SV_RenderTargetArrayIndex), from slice 0 */
  uint32_t pad;
};

struct d3dmtl_cmd_set_render_targets {
  struct d3dmtl_cmd_header h;
  uint32_t num_rts;
  uint32_t dsv_has_stencil;        /* the depth texture's format has a stencil plane */
  struct d3dmtl_rt_binding rt[D3DMTL_MAX_RTS];
  struct d3dmtl_rt_binding dsv;    /* texture 0 = no depth/stencil */
};

#define D3DMTL_MAX_VIEWPORTS 16

struct d3dmtl_cmd_set_viewports {
  struct d3dmtl_cmd_header h;
  uint32_t count;
  uint32_t pad;
  float vp[D3DMTL_MAX_VIEWPORTS][6]; /* x, y, width, height, min depth, max depth */
};

struct d3dmtl_cmd_set_scissors {
  struct d3dmtl_cmd_header h;
  uint32_t count;
  uint32_t pad;
  int32_t rect[D3DMTL_MAX_VIEWPORTS][4]; /* left, top, right, bottom */
};

/* The graphics top-level argument buffer contents (root parameters, MSC layout), followed by
 * `size` bytes, padded to 8. The backend copies them to GPU memory and binds the copy. */
struct d3dmtl_cmd_set_root_args {
  struct d3dmtl_cmd_header h;
  uint32_t size;
  uint32_t pad;
};

struct d3dmtl_cmd_draw {
  struct d3dmtl_cmd_header h;
  uint32_t primitive;              /* MTLPrimitiveType */
  uint32_t vertex_count, instance_count, start_vertex, start_instance;
  uint32_t pad;
};

/* GPU addresses of the shader-visible heaps (MSC bind points 0 and 1, for SM 6.6 direct heap
 * indexing; descriptor tables point into the heaps by address on their own). */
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
  uint64_t va;                     /* D3D12_INDEX_BUFFER_VIEW.BufferLocation = MTLGPUAddress */
  uint32_t size;
  uint32_t index_type;             /* MTLIndexType */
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
  uint32_t primitive;              /* MTLPrimitiveType */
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

#define D3DMTL_CLEAR_DEPTH 1u
#define D3DMTL_CLEAR_STENCIL 2u
struct d3dmtl_cmd_clear_dsv {
  struct d3dmtl_cmd_header h;
  struct d3dmtl_rt_binding dsv;
  uint32_t flags;                  /* D3DMTL_CLEAR_* */
  float depth;
  uint32_t stencil;
  uint32_t has_stencil;
  uint32_t num_rects;              /* 0 = whole view; otherwise num_rects int32 {l,t,r,b} follow */
  uint32_t pad;
};

/* ExecuteIndirect. D3D12's indirect argument layouts equal Metal's (MTLDrawPrimitivesIndirect-
 * Arguments, MTLDrawIndexedPrimitivesIndirectArguments, MTLDispatchThreadgroupsIndirectArguments)
 * and MSC's draw-parameter structs. With a count buffer or per-command root arguments, a GPU
 * pre-pass zeroes commands beyond the count and builds one top-level argument buffer per
 * command; then max_count indirect draws/dispatches are encoded. */
#define D3DMTL_EI_DRAW 0
#define D3DMTL_EI_DRAW_INDEXED 1
#define D3DMTL_EI_DISPATCH 2
#define D3DMTL_EI_DISPATCH_MESH 3
#define D3DMTL_EI_DISPATCH_RAYS 4
#define D3DMTL_MAX_EI_PATCHES 16
#define D3DMTL_MAX_EI_VBS 8

struct d3dmtl_ei_patch {
  uint32_t src_offset;             /* in the command's argument bytes */
  uint32_t dst_offset;             /* in the top-level argument buffer */
  uint32_t size;
  uint32_t pad;
};

struct d3dmtl_cmd_execute_indirect {
  struct d3dmtl_cmd_header h;
  uint32_t kind;                   /* D3DMTL_EI_* */
  uint32_t primitive;              /* MTLPrimitiveType (draws) */
  uint32_t stride;                 /* bytes per command */
  uint32_t max_count;
  uint32_t action_offset;          /* offset of the draw/dispatch arguments in a command */
  uint32_t num_patches;
  uint64_t args_va;                /* first command */
  uint64_t count_va;               /* 0 = always max_count */
  struct d3dmtl_ei_patch patches[D3DMTL_MAX_EI_PATCHES];
  uint32_t num_vb_args;
  uint32_t has_ib_arg;
  uint32_t ib_offset;
  uint32_t ei_pad;
  uint32_t vb_slots[D3DMTL_MAX_EI_VBS];
  uint32_t vb_offsets[D3DMTL_MAX_EI_VBS];
};

/* Write `count` records of `stride` bytes into a buffer, in GPU order: the first 8 bytes of
 * record i are value + i * step, the rest zero (query results: see ResolveQueryData). */
/* Debugging (D3D12MTL_PEEK_DIR): after the last dispatch, copy a crop of this texture UAV. */
struct d3dmtl_cmd_peek {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle texture;
  uint32_t level, slice;
};

/* WriteBufferImmediate: 32-bit values written to GPU virtual addresses, in order. */
struct d3dmtl_write_immediate {
  uint64_t va;
  uint32_t value, mode;            /* D3D12_WRITEBUFFERIMMEDIATE_MODE: 0 default, 1 marker in, 2 marker out */
};
struct d3dmtl_cmd_write_immediate {
  struct d3dmtl_cmd_header h;
  uint32_t count, pad;
  /* followed by count struct d3dmtl_write_immediate */
};

struct d3dmtl_cmd_fill_u64 {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle dst;
  uint64_t dst_offset;
  uint64_t value, step;
  uint32_t count, stride;
};

/* Occlusion / timestamp query (pad = 0: occlusion begin/end; pad = 1: GPU timestamp EndQuery). */
#define D3DMTL_QUERY_KIND_OCCLUSION 0u
#define D3DMTL_QUERY_KIND_TIMESTAMP 1u
struct d3dmtl_cmd_query {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle buffer;
  uint64_t offset;
  uint32_t begin, pad;
};

/* ResolveQueryData: occlusion (binary 0/1) or GPU timestamp (binary = D3DMTL_RESOLVE_TIMESTAMP). */
#define D3DMTL_RESOLVE_TIMESTAMP 4u
struct d3dmtl_cmd_resolve_queries {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle src, dst;
  uint64_t src_offset, dst_offset;
  uint32_t count, binary;
};

/* ClearUnorderedAccessView*: fill a buffer range, or one mip level (slices first_slice..+num_slices,
 * all depth planes) of a texture, with a repeated element of pattern_size bytes (1..16). */
struct d3dmtl_cmd_clear_uav {
  struct d3dmtl_cmd_header h;
  d3dmtl_handle dst;
  uint64_t offset, size;           /* buffer: byte range */
  uint32_t is_texture, level;
  uint32_t first_slice, num_slices;
  uint32_t width, height, depth;   /* texture: size of the level */
  uint32_t pattern_size;
  uint8_t pattern[16];
};

/* The one entry point of the backend. */
uint32_t d3d12mtl_backend_call(uint32_t code, void *params);

/* Host hooks, for a front end whose memory is not the backend's address space as it is (the Linux engine: the
 * PE side runs in a guest under FEX, and guest address g is host address base + g). Set once, before the first
 * call. CPU-visible (shared) buffers then live in memory from alloc_shared, which the PE side can reach, and every
 * cpu_address handed back is pe_address() of the host pointer. Shared heaps are not used for placed buffers then
 * (their memory is the backend's): those buffers get memory of their own. */
struct d3d12mtl_host_hooks {
  uint32_t version;               /* 1 */
  uint32_t page_size;             /* alloc_shared's granularity */
  void *(*alloc_shared)(uint64_t size);           /* zeroed, page-aligned; NULL: out of memory */
  void (*free_shared)(void *host, uint64_t size);
  uint64_t (*pe_address)(const void *host);
};
void d3d12mtl_set_host_hooks(const struct d3d12mtl_host_hooks *hooks);

#ifdef __cplusplus
}
#endif

#endif
