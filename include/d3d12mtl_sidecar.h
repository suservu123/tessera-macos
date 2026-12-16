#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define D3DMTL_SIDECAR_STRIDE 64u
#define D3DMTL_SIDECAR_SPACE 0x7FFF0004u
#define D3DMTL_RESIDENCY_HDR_BYTES 320u
#define D3DMTL_RESIDENCY_NONE 0xFFFFFFFFu

#define D3DMTL_SC_VIEW_SPARSE   (1u << 24)
#define D3DMTL_SC_VIEW_SRGB     (1u << 25)
#define D3DMTL_SC_VIEW_SWIZZLE  (1u << 26)
#define D3DMTL_SC_VIEW_INTEGER  (1u << 27)
#define D3DMTL_SC_VIEW_FEEDBACK (1u << 28)
#define D3DMTL_SC_VIEW_CENTERED (1u << 29)

#define D3DMTL_SC_SMP_UINT_BORDER   (1u << 24)
#define D3DMTL_SC_SMP_CUSTOM_BORDER (1u << 25)
#define D3DMTL_SC_SMP_NON_NORM      (1u << 26)
#define D3DMTL_SC_SMP_MINMAX        (1u << 27)
#define D3DMTL_SC_SMP_ANISO_BIAS    (1u << 28)
#define D3DMTL_SC_SMP_CMP           (1u << 29)

struct d3dmtl_sidecar_view {
  uint32_t fmt_flags;
  uint32_t swizzle;
  uint32_t min_lod_bits;
  uint32_t subres_info;
  uint32_t res_pool_offset;
  uint32_t tile_wh;
  uint32_t tile_meta;
  uint32_t width;
  uint32_t height;
  uint32_t depth_or_slices;
  uint32_t std_total_per_slice;
  uint32_t tail_tiles;
  uint32_t reserved[4];
};

struct d3dmtl_sidecar_sampler {
  uint32_t border[4];
  uint32_t filter;
  uint32_t packed;
  uint32_t mip_lod_bias_bits;
  uint32_t min_lod_bits;
  uint32_t max_lod_bits;
  uint32_t reserved[7];
};

struct d3dmtl_residency_hdr {
  uint32_t tile_w;
  uint32_t tile_h;
  uint32_t tile_d;
  uint32_t std_mips;
  uint32_t total_mips;
  uint32_t slices;
  uint32_t std_total;
  uint32_t tail_tiles;
  uint32_t mip_start[16];
  uint32_t mip_wt[16];
  uint32_t mip_ht[16];
  uint32_t mip_dt[16];
  uint32_t pad[8];
};

struct d3dmtl_sidecar_register {
  uint64_t device;
  uint32_t kind;
  uint32_t num_slots;
  uint64_t key_gpu;
  uint64_t sidecar_gpu;
};

#ifdef __cplusplus
}
#endif
