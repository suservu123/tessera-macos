// SPDX-License-Identifier: LGPL-2.1-or-later
// DXM-SR Next (Experimental) — shared C++ / Metal ABI header.
// Completely isolated inside experiment/; not wired into src/backend/ yet.
#pragma once

#if defined(__METAL_VERSION__)
#include <metal_stdlib>
using namespace metal;
#define DXM_SR_ALIGN16
#define DXM_SR_CONST static constexpr constant
typedef uint uint32_t;
typedef half dxm_half_t;
typedef half4 dxm_half4_t;
#else
#include <stdint.h>
#include <stddef.h>
#define DXM_SR_ALIGN16 alignas(16)
#define DXM_SR_CONST static constexpr
typedef uint16_t dxm_half_t;
struct alignas(8) dxm_half4_t {
  uint16_t v[4];
};
#endif

// Magic header for serialized weight binaries ("DXMS" little-endian).
DXM_SR_CONST uint32_t kDxmSrWeightsMagic = 0x534D5844u;
DXM_SR_CONST uint32_t kDxmSrWeightsVersion = 1u;
DXM_SR_CONST uint32_t kDxmSrArchS2DFaster8 = 1u; // 2x2 S2D, C=8, FasterNet partial-channel mixing
DXM_SR_CONST uint32_t kDxmSrArchFR8ColMaj = 2u;  // Full-res 3-layer sep8, column-major vector FMA, 7.2KB SRAM
DXM_SR_CONST uint32_t kDxmSrArchFR2L8     = 3u;  // Full-res 2-layer sep8, 4.1KB SRAM, 1 barrier
DXM_SR_CONST uint32_t kDxmSrArchMS2LC8    = 4u;  // Multi-Scale 2-layer C=8 (4 dil=1 + 4 dil=2), 6.6KB SRAM
DXM_SR_CONST uint32_t kDxmSrArchMS2LC12   = 5u;  // Multi-Scale 2-layer C=12 (4 dil=1 + 8 dil=2), 9.7KB SRAM
DXM_SR_CONST uint32_t kDxmSrArchV2Context = 6u;  // Quarter-res Mini-UNet context guidance (28x28 eff RF)
DXM_SR_CONST uint32_t kDxmSrArchV2TNR     = 7u;  // Full-res Temporal MS2L-C8 + YCoCg chroma refiner

// Feature flags in DxmSrExpParams::flags.
DXM_SR_CONST uint32_t kDxmSrFlagHiScale = 1u << 0;        // >= 1.95x upscale (Performance/UltraPerf)
DXM_SR_CONST uint32_t kDxmSrFlagDarkSpeckGuard = 1u << 1; // suppress isolated 1-px dark outliers
DXM_SR_CONST uint32_t kDxmSrFlagSpecularGuard = 1u << 2;  // protect bright HDR speculars/sparks from denoise

// Temporal reuse modes (inspired by HelixSR DeepReuse / FSR 4.1.2 temporal reuse).
// Phase 0 skeleton runs Exact (0); modes 1 & 2 reserve ABI for Phase 2-3 temporal experiments.
enum DxmSrReuseMode : uint32_t {
  kDxmSrReuseExact = 0u,
  kDxmSrReuseMotion2x = 1u,
  kDxmSrReuseCheckerboard2x = 2u,
};

// Color encoding modes matching backend.mm / metalfx_cnn.inc.
enum DxmSrColorEnc : uint32_t {
  kDxmSrColorLinear = 0u,
  kDxmSrColorSRGB = 1u,
  kDxmSrColorPQ10 = 2u,
};

struct DXM_SR_ALIGN16 DxmSrExpParams {
  float strength;         // neural dv_detail scale (default 1.0)
  float crisp;            // optional analytical landing crisp prior (default 0.5 for lite, 0.0-0.5 for s2d)
  float denoise_strength; // neural alpha_denoise scale (default 1.0)
  uint32_t color_enc;     // DxmSrColorEnc (0 linear, 1 sRGB, 2 ST.2084 PQ)
  uint32_t flags;         // kDxmSrFlag*
  uint32_t reuse_mode;    // DxmSrReuseMode
  uint32_t frame_index;   // monotonic frame counter for temporal reuse/checkerboard
  uint32_t pad0;
};

// Packed fp16 weights for dxm_sr_next_s2d (Space-to-Depth 2x2, C=8, FasterNet partial mixing).
// Layout:
//   Layer 1 (Half-Res 18x18):
//     d1[9] (half4) + d1b (half4)          : depthwise 3x3 on 4 sub-pixel luma channels (TL, TR, BL, BR)
//     p1[8] (half4) + p1b[2] (half4)       : pointwise 4 -> 8 + LeakyReLU(0.125)
//   Layer 2 (Half-Res 16x16 in registers — FasterNet Partial-Channel Mixing + Residual Skip):
//     d2_part[9] (half4) + d2b (half4)     : depthwise 3x3 ONLY on first 4 channels (channels 4..7 pass through)
//     p2[8][2] (half4) + p2b[2] (half4)    : pointwise 8 -> 8 + residual skip + LeakyReLU(0.125)
//   Dual Head (Half-Res 16x16 in registers):
//     head[8][2] (half4) + hb[2] (half4)   : 1x1 8 -> 8 ([0..3] = dv_detail, [4..7] = alpha_denoise logit)
//
// Total size: (9 + 1 + 8 + 2 + 9 + 1 + 16 + 2 + 16 + 2) = 66 half4 = 264 half = 528 bytes!
// Fits comfortably inside Apple7 L1 constant cache.
struct DXM_SR_ALIGN16 DxmSrS2DWeights {
  dxm_half4_t d1[9];
  dxm_half4_t d1b;
  dxm_half4_t p1[8];
  dxm_half4_t p1b[2];
  dxm_half4_t d2_part[9];
  dxm_half4_t d2b;
  dxm_half4_t p2[8][2];
  dxm_half4_t p2b[2];
  dxm_half4_t head[8][2];
  dxm_half4_t hb[2];
};

// Packed fp16 weights for dxm_sr_next_fr8 (Full-Res 3-layer sep8, column-major pointwise).
// Pointwise p2_col[in_ch][out_lo/hi] & p3_col[in_ch][out_lo/hi] enable zero-reduction vector
// fma(half4(x_i), w[i][0/1], acc) on Apple7 FP16 ALUs.
// Total: 9*2 + 2 + 9*2 + 2 + 8*2 + 2 + 9*2 + 2 + 8*2 + 2 + 2 + 1 = 99 half4 = 396 half = 792 bytes.
struct DXM_SR_ALIGN16 DxmSrFR8Weights {
  dxm_half4_t c1[9][2];
  dxm_half4_t c1b[2];
  dxm_half4_t d2[9][2];
  dxm_half4_t d2b[2];
  dxm_half4_t p2_col[8][2]; // [input_channel][output_lo/hi]
  dxm_half4_t p2b[2];
  dxm_half4_t d3[9][2];
  dxm_half4_t d3b[2];
  dxm_half4_t p3_col[8][2]; // [input_channel][output_lo/hi]
  dxm_half4_t p3b[2];
  dxm_half4_t hw[2];        // head 8 -> 1 (dv_detail)
  dxm_half4_t hb;           // .x = dv bias, .y..w = pad
  dxm_half4_t pad;          // explicit 16-byte struct size alignment (100 * 8 = 800 B)
};

// Packed fp16 weights for dxm_sr_next_fr2l (Full-Res 2-layer sep8, 5x5 RF, 1 TG barrier, 4.1 KB SRAM).
// Total: 9*2 + 2 + 9*2 + 2 + 8*2 + 2 + 2 + 1 + 1 = 62 half4 = 248 half = 496 bytes.
struct DXM_SR_ALIGN16 DxmSrFR2LWeights {
  dxm_half4_t c1[9][2];
  dxm_half4_t c1b[2];
  dxm_half4_t d2[9][2];
  dxm_half4_t d2b[2];
  dxm_half4_t p2_col[8][2];
  dxm_half4_t p2b[2];
  dxm_half4_t hw[2];
  dxm_half4_t hb;
  dxm_half4_t pad;
};

// Packed fp16 weights for dxm_sr_next_ms2l_c12 (Multi-Scale 2-layer C=12: 4 dil=1 + 8 dil=2, 7x7 RF).
// Uses 3 x half4 native vector groups (g0 = dil=1 sharp, g1/g2 = dil=2 context/denoise).
// Column-major pointwise p2_col[12][3] runs zero-reduction half4 FMA on Apple7.
// Total: 9*3 + 3 + 9*3 + 3 + 12*3 + 3 + 3 + 1 + 1 = 104 half4 = 416 half = 832 bytes!
struct DXM_SR_ALIGN16 DxmSrMS2LC12Weights {
  dxm_half4_t c1[9][3];
  dxm_half4_t c1b[3];
  dxm_half4_t d2[9][3];     // [tap][0] = dil=1 (ch 0..3), [tap][1..2] = dil=2 (ch 4..11)
  dxm_half4_t d2b[3];
  dxm_half4_t p2_col[12][3]; // [in_ch 0..11][out_group 0..2]
  dxm_half4_t p2b[3];
  dxm_half4_t hw[3];        // head 12 -> 1
  dxm_half4_t hb;           // .x = dv bias
  dxm_half4_t pad;          // explicit 16-byte multiple (104 * 8 = 832 B)
};

// Parameters for DXM-SR Next V4 (Two-Pass: 8-ch Quarter-Res Context + Full-Res Temporal TNR + Catmull-Rom + YCoCg).
struct DXM_SR_ALIGN16 DxmSrV2Params {
  float strength;          // neural dv_detail scale (default 1.0)
  float temporal_weight;   // max temporal accumulation blend (0.0 = single-frame, 0.65 = FSR4/DLSS-like)
  float denoise_weight;    // max spatial context denoise blend (default 1.0)
  float chroma_weight;     // YCoCg temporal+spatial chroma stabilization strength (default 0.85)
  float mv_scale_x;        // motion vector -> output UV delta X
  float mv_scale_y;        // motion vector -> output UV delta Y
  float scale_norm;        // clamp((scale_ratio - 1.0) / 2.0, 0, 1): 0=DLAA, 0.25=Q, 0.5=P, 1.0=UP
  uint32_t mv_dim;         // DRS active motion/reactive dims: (mv_w & 0xFFFF) | (mv_h << 16), 0 = full texture
  uint32_t color_enc;      // DxmSrColorEnc
  uint32_t flags;          // bit0:Hist, bit1:Motion, bit2:DeepReuse, bit3:SpecGuard, bit4:Reactive, bit5:CtxReused, bit6:Depth
  uint32_t pad0;
  uint32_t pad1;
};

DXM_SR_CONST uint32_t kDxmSrV2FlagHistoryValid = 1u << 0;
DXM_SR_CONST uint32_t kDxmSrV2FlagHasMotion    = 1u << 1;
DXM_SR_CONST uint32_t kDxmSrV2FlagDeepReuse    = 1u << 2;
DXM_SR_CONST uint32_t kDxmSrV2FlagSpecGuard    = 1u << 3;
DXM_SR_CONST uint32_t kDxmSrV2FlagHasReactive  = 1u << 4;
DXM_SR_CONST uint32_t kDxmSrV2FlagCtxReused    = 1u << 5;
DXM_SR_CONST uint32_t kDxmSrV2FlagHasDepth     = 1u << 6;

// Packed fp16 weights for Pass 1: Quarter-Res 4-ch -> 16-ch Context Mini-UNet + ScalarFiLM scale head (V4).
// Input: 4 ch per quarter-res site [mean_Y, contrast_Y, dark_w, chroma_energy] (13.25 KB SRAM -> maxTG=1024!).
// Post-Layer-2 Uniform Scale FiLM (2 FMAs, 0 extra textures):
//   logits = base_logits * (1 + clamp(scale_norm * scale_film, -0.5, 0.5)) + scale_norm * scale_bias
// Total: 9 + 1 + 16 + 4 + 36 + 4 + 16 + 1 + 1 + 1 + 1 = 90 half4 = 360 half = 720 bytes!
struct DXM_SR_ALIGN16 DxmSrV2ContextWeights {
  dxm_half4_t d1[9];      // dw3x3 on 4 ch
  dxm_half4_t d1b;
  dxm_half4_t p1[16];     // 4 -> 16
  dxm_half4_t p1b[4];
  dxm_half4_t d2[9][4];   // dw3x3 on 16 ch
  dxm_half4_t d2b[4];
  dxm_half4_t head[4][4]; // 16 -> 4 base logits
  dxm_half4_t hb;
  dxm_half4_t scale_bias; // additive scale_norm bias on 4 logits
  dxm_half4_t scale_film; // multiplicative scale_norm FiLM on 4 base logits
  dxm_half4_t pad;        // 90 * 8 = 720 B (multiple of 16)
};

// Packed fp16 weights for Pass 2: Full-Res V4 MS2L-C8-InvB12 + Dual Head + Motion-Adaptive hb.zw (dxm_sr_v2_tnr).
// ONLY 2 barriers (6.60 KB SRAM = 4 TGs/core on Apple7!), full 7x7 multi-scale RF (4 dil=1 + 4 dil=2),
// column-major Inverted-Bottleneck Register MLP (8 -> 12 -> 8) + residual skip from f1 + Dual Head + mv_mag modulation.
// Total: (18+2) + (18+2) + (24+3) + (24+2) + (2+2+1+2) = 100 half4 = 400 half = 800 bytes!
struct DXM_SR_ALIGN16 DxmSrV2TNRWeights {
  dxm_half4_t c1[9][2];      // 1 -> 8 (lo = dil=1 ch 0..3, hi = dil=2 ch 4..7)
  dxm_half4_t c1b[2];
  dxm_half4_t d2[9][2];      // [tap][0] = dil=1, [tap][1] = dil=2 (7x7 RF)
  dxm_half4_t d2b[2];
  dxm_half4_t p2_col[8][3];  // column-major InvB expansion 8 -> 12
  dxm_half4_t p2b[3];
  dxm_half4_t p3_col[12][2]; // column-major InvB projection 12 -> 8
  dxm_half4_t p3b[2];
  dxm_half4_t hw_dv[2];      // head 8 -> dv_detail
  dxm_half4_t hw_den[2];     // head 8 -> local denoise logit
  dxm_half4_t hb;            // .x = dv bias, .y = denoise bias, .z = mv_temp_w, .w = mv_dv_w
  dxm_half4_t pad[2];        // 100 * 8 = 800 B (multiple of 16)
};

#if !defined(__METAL_VERSION__)
struct DxmSrWeightsFileHeader {
  uint32_t magic;
  uint32_t version;
  uint32_t arch_id;
  uint32_t payload_bytes;
};

static_assert(sizeof(DxmSrExpParams) == 32, "DxmSrExpParams ABI must be 32 bytes");
static_assert(sizeof(DxmSrV2Params) == 48, "DxmSrV2Params ABI must be 48 bytes");
static_assert(sizeof(DxmSrS2DWeights) == 66 * 8, "DxmSrS2DWeights ABI must be 528 bytes");
static_assert(sizeof(DxmSrFR8Weights) == 100 * 8, "DxmSrFR8Weights ABI must be 800 bytes");
static_assert(sizeof(DxmSrFR2LWeights) == 62 * 8, "DxmSrFR2LWeights ABI must be 496 bytes");
static_assert(sizeof(DxmSrMS2LC12Weights) == 104 * 8, "DxmSrMS2LC12Weights ABI must be 832 bytes");
static_assert(sizeof(DxmSrV2ContextWeights) == 90 * 8, "DxmSrV2ContextWeights ABI must be 720 bytes");
static_assert(sizeof(DxmSrV2TNRWeights) == 100 * 8, "DxmSrV2TNRWeights ABI must be 800 bytes");
static_assert(sizeof(DxmSrWeightsFileHeader) == 16, "DxmSrWeightsFileHeader ABI must be 16 bytes");
#endif
