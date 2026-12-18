#include "m4_taa_intercept.h"

#include <dlfcn.h>
#include <math.h>
#include <os/lock.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

typedef struct {
  uint32_t width, height;
  uint32_t offsetX, offsetY;
} M4Fsr4Surface;

typedef struct {
  M4Fsr4Surface color, depth, motion, output;
  uint32_t maxInputWidth, maxInputHeight;
} M4Fsr4Geometry;

typedef struct {
  void *device;
  void *commandBuffer;
  void *owner;
  void *color, *depth, *motion, *output, *exposure;
  uint32_t rw, rh, uw, uh;
  float jitterX, jitterY;
  float mvScaleX, mvScaleY;
  float preExposure;
  int reset;
  int depthReversed;
  int jitteredMV;
  int outputResMV;
  int autoExposure;
  uint32_t mvOffX, mvOffY;
} M4Fsr4LiveFrame;

typedef struct {
  uint32_t structSize;
  uint32_t abiVersion;
  M4Fsr4LiveFrame frame;
  M4Fsr4Geometry geometry;
  int inputContentProperties;
  uint32_t reserved;
} M4Fsr4LiveFrameV2;

typedef int (*M4Fsr4EncodeFenceFn)(const M4Fsr4LiveFrameV2 *, void *);
typedef int (*M4Fsr4EncodeV2Fn)(const M4Fsr4LiveFrameV2 *);
typedef void (*M4Fsr4InvalidateFn)(void *, void *);

enum {
  M4_TAA_MODE_OFF = 0,
  M4_TAA_MODE_PROBE = 1,
  M4_TAA_MODE_METALFX = 2,
  M4_TAA_MODE_FSR4 = 3,
};

#define M4_TAA_SNAP_SLOTS 64
#define M4_TAA_SNAP_MAX_BYTES 4096

typedef struct {
  uintptr_t key;
  uint64_t frame_gen;
  uint32_t len;
  uint8_t data[M4_TAA_SNAP_MAX_BYTES];
} M4CbSnap;

typedef struct {
  int slot;
  uint32_t off;
  float prev_x;
  float prev_y;
  uint32_t osc_hits;
  uint64_t last_frame;
} M4JitterTrack;

static os_unfair_lock g_taa_lock = OS_UNFAIR_LOCK_INIT;
static int g_taa_mode = -1;
static int g_taa_scaler_fsr4 = -1;
static int g_taa_explicit_cb_slot = -1;
static uint32_t g_taa_explicit_cb_off = 0;
static bool g_taa_explicit_cb_ndc = false;
static bool g_taa_cfg_parsed = false;

static M4CbSnap g_snaps[M4_TAA_SNAP_SLOTS];
static uint32_t g_snap_cursor = 0;
static uint64_t g_frame_gen = 1;
static uint64_t g_snap_hits = 0;
static uint64_t g_taa_accepted = 0;
static uint64_t g_taa_rejected = 0;

static id<MTLTexture> g_tracked_depth = nil;
static uint32_t g_tracked_depth_w = 0;
static uint32_t g_tracked_depth_h = 0;
static uint64_t g_tracked_depth_frame = 0;

static M4JitterTrack g_jit_tracks[16];
static int g_jit_locked_slot = -1;
static uint32_t g_jit_locked_off = 0;
static bool g_jit_locked_ndc = false;

static id<MTL4FXTemporalScaler> g_mfx_scaler = nil;
static uint32_t g_mfx_iw = 0, g_mfx_ih = 0, g_mfx_ow = 0, g_mfx_oh = 0;
static MTLPixelFormat g_mfx_cf = MTLPixelFormatInvalid;
static MTLPixelFormat g_mfx_df = MTLPixelFormatInvalid;
static MTLPixelFormat g_mfx_mf = MTLPixelFormatInvalid;
static MTLPixelFormat g_mfx_of = MTLPixelFormatInvalid;

static void *g_fsr4_handle = NULL;
static M4Fsr4EncodeFenceFn g_fsr4_encode_fence = NULL;
static M4Fsr4EncodeV2Fn g_fsr4_encode_v2 = NULL;
static M4Fsr4InvalidateFn g_fsr4_invalidate = NULL;
static bool g_fsr4_tried = false;
static bool g_fsr4_loaded = false;

static bool m4_is_m5_plus(id<MTLDevice> dev) {
  if (!dev) return false;
  if ([dev supportsFamily:(MTLGPUFamily)1011]) return true;
  NSString *name = dev.name;
  if (!name) return false;
  const char *s = name.UTF8String;
  if (!s) return false;
  for (const char *p = s; *p; ++p) {
    if ((p[0] == 'M' || p[0] == 'm') && p[1] >= '5' && p[1] <= '9' &&
        (p == s || p[-1] == ' ' || p[-1] == '-')) {
      return true;
    }
  }
  return false;
}

static bool is_metalfx_tag(const char *s) {
  if (!s || !*s) return false;
  return strcasecmp(s, "metalfx") == 0 || strcasecmp(s, "mfx") == 0;
}

static void apply_fsr4_preset_tag(const char *s, id<MTLDevice> dev) {
  bool want_full = false;
  bool want_fast = false;
  bool want_turbo = false;
  if (s && *s && strcasecmp(s, "auto") != 0 && strcasecmp(s, "fsr4") != 0 && strcasecmp(s, "fsr412") != 0) {
    if (strcasecmp(s, "fsr4-full") == 0 || strcasecmp(s, "fsr4_full") == 0 ||
        strcasecmp(s, "fsr4-lite") == 0 || strcasecmp(s, "fsr4_lite") == 0) {
      want_full = true;
    } else if (strcasecmp(s, "fsr4-fast") == 0 || strcasecmp(s, "fsr4_fast") == 0) {
      want_fast = true;
    } else if (strcasecmp(s, "fsr4-turbo") == 0 || strcasecmp(s, "fsr4_turbo") == 0) {
      want_turbo = true;
    }
  }
  if (!want_full && !want_fast && !want_turbo) {
    if (m4_is_m5_plus(dev)) want_full = true;
    else want_turbo = true;
  }
  if (want_fast) {
    setenv("FSR4_PROFILE", "int8-lite-lossy", 0);
    setenv("FSR4_LOSSY_GRID", "1", 0);
    setenv("FSR4_LOSSY_GRID_DIV", "3.0", 0);
    setenv("FSR4_LOSSY_FRAME_SKIP", "0", 0);
    setenv("FSR4_LOSSY_FAST_HISTORY", "1", 0);
    setenv("FSR4_RG_H5", "1", 0);
    setenv("FSR4_RG_D5", "1", 0);
    setenv("FSR4_RCAS", "0", 0);
  } else if (want_turbo) {
    setenv("FSR4_PROFILE", "int8-lite-lossy", 0);
    setenv("FSR4_LOSSY_GRID", "1", 0);
    setenv("FSR4_LOSSY_GRID_DIV", "3.5", 0);
    setenv("FSR4_LOSSY_FRAME_SKIP", "2", 0);
    setenv("FSR4_LOSSY_FAST_HISTORY", "1", 0);
    setenv("FSR4_LOSSY_SKIP_RULES", "1", 0);
    setenv("FSR4_RG_H5", "1", 0);
    setenv("FSR4_RG_D5", "1", 0);
    setenv("FSR4_RCAS", "0", 0);
  } else {
    setenv("FSR4_PROFILE", "int8-lite", 0);
    setenv("FSR4_LOSSY_GRID", "0", 0);
    setenv("FSR4_MODEL", "auto", 0);
    setenv("FSR4_RCAS", "0", 0);
  }
}

static void parse_taa_config(void) {
  if (g_taa_cfg_parsed) return;
  g_taa_cfg_parsed = true;
  const char *e = getenv("TESSERA_D3D11_TAA");
  if (!e || !*e || strcmp(e, "0") == 0 || strcasecmp(e, "off") == 0) {
    g_taa_mode = M4_TAA_MODE_OFF;
  } else if (strcasecmp(e, "probe") == 0) {
    g_taa_mode = M4_TAA_MODE_PROBE;
  } else if (is_metalfx_tag(e)) {
    g_taa_mode = M4_TAA_MODE_METALFX;
  } else {
    g_taa_mode = M4_TAA_MODE_FSR4;
  }

  const char *u = getenv("TESSERA_D3D11_UPSCALER");
  if (!u || !*u) u = getenv("D3D12MTL_UPSCALER");
  if (u && (is_metalfx_tag(u) || strcasecmp(u, "off") == 0 || strcmp(u, "0") == 0)) {
    g_taa_scaler_fsr4 = 0;
  } else {
    const char *fl = getenv("D3D12MTL_FSR4_LITE");
    g_taa_scaler_fsr4 = (fl && strcmp(fl, "0") == 0) ? 0 : 1;
  }

  const char *jc = getenv("TESSERA_D3D11_TAA_JITTER_CB");
  if (jc && *jc) {
    int slot = -1;
    unsigned off = 0;
    char unit[16] = {0};
    int n = sscanf(jc, "%d:%u:%15s", &slot, &off, unit);
    if (n >= 2 && slot >= 0 && slot < 16 && off + 8 <= M4_TAA_SNAP_MAX_BYTES) {
      g_taa_explicit_cb_slot = slot;
      g_taa_explicit_cb_off = off;
      g_taa_explicit_cb_ndc = (n == 3 && strcasecmp(unit, "ndc") == 0);
    }
  }
}

bool m4_taa_enabled(void) {
  if (__builtin_expect(g_taa_mode < 0, 0)) parse_taa_config();
  return g_taa_mode != M4_TAA_MODE_OFF;
}

bool m4_taa_fsr4_for_scaler_enabled(void) {
  if (__builtin_expect(g_taa_scaler_fsr4 < 0, 0)) parse_taa_config();
  return g_taa_scaler_fsr4 > 0;
}

static bool is_depth_format(MTLPixelFormat fmt) {
  switch (fmt) {
    case MTLPixelFormatDepth32Float:
    case MTLPixelFormatDepth32Float_Stencil8:
    case MTLPixelFormatDepth16Unorm:
    case MTLPixelFormatDepth24Unorm_Stencil8:
      return true;
    default:
      return false;
  }
}

static bool is_mv_format(MTLPixelFormat fmt) {
  switch (fmt) {
    case MTLPixelFormatRG16Float:
    case MTLPixelFormatRG16Snorm:
    case MTLPixelFormatRG32Float:
      return true;
    default:
      return false;
  }
}

static bool is_color_format(MTLPixelFormat fmt) {
  switch (fmt) {
    case MTLPixelFormatRGBA16Float:
    case MTLPixelFormatRG11B10Float:
    case MTLPixelFormatRGB10A2Unorm:
    case MTLPixelFormatBGR10A2Unorm:
    case MTLPixelFormatRGBA8Unorm:
    case MTLPixelFormatRGBA8Unorm_sRGB:
    case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatBGRA8Unorm_sRGB:
      return true;
    default:
      return false;
  }
}

bool m4_taa_should_augment_texture(const MTLTextureDescriptor *desc) {
  if (!m4_taa_enabled() || !desc) return false;
  if (desc.textureType != MTLTextureType2D || desc.sampleCount != 1) return false;
  if (desc.width < 640 || desc.height < 360) return false;
  return is_depth_format(desc.pixelFormat) || is_color_format(desc.pixelFormat) || is_mv_format(desc.pixelFormat);
}

static bool ensure_fsr4_loaded(id<MTLDevice> dev) {
  if (g_fsr4_tried) return g_fsr4_loaded;
  g_fsr4_tried = true;
  const char *root = getenv("D3D12MTL_FSR4_RUNTIME");
  if (!root || !*root) root = getenv("FSR4_ROOT");
  char path[1024] = {0};
  char libpath[1200] = {0};
  if (root && *root) {
    snprintf(path, sizeof(path), "%s", root);
  } else {
    const char *home = getenv("HOME");
    if (!home || !*home) return false;
    snprintf(path, sizeof(path), "%s/projects/protium-release/fsr4_runtime", home);
  }
  snprintf(libpath, sizeof(libpath), "%s/libfsr4_live.dylib", path);
  if (access(libpath, R_OK) != 0) return false;
  const char *tag = getenv("TESSERA_D3D11_TAA");
  if (!tag || !*tag || strcmp(tag, "0") == 0 || strcasecmp(tag, "off") == 0 || strcasecmp(tag, "probe") == 0 || strcasecmp(tag, "1") == 0) {
    tag = getenv("TESSERA_D3D11_UPSCALER");
    if (!tag || !*tag) tag = getenv("D3D12MTL_UPSCALER");
  }
  apply_fsr4_preset_tag(tag, dev);
  setenv("FSR4_ROOT", path, 0);
  setenv("FSR4_VERSION", "4.1.2", 0);
  setenv("FSR4_PROFILE", "int8-lite", 0);
  setenv("FSR4_COMPILE", "1", 0);
  setenv("FSR4_SETTINGS", "none", 0);
  setenv("FSR4_RCAS", "0", 0);
  g_fsr4_handle = dlopen(libpath, RTLD_LOCAL | RTLD_NOW);
  if (!g_fsr4_handle) return false;
  g_fsr4_encode_fence = (M4Fsr4EncodeFenceFn)dlsym(g_fsr4_handle, "fsr4_encode_live_frame_with_fence_v2");
  g_fsr4_encode_v2 = (M4Fsr4EncodeV2Fn)dlsym(g_fsr4_handle, "fsr4_encode_live_frame_v2");
  g_fsr4_invalidate = (M4Fsr4InvalidateFn)dlsym(g_fsr4_handle, "fsr4_invalidate_live_owner");
  g_fsr4_loaded = (g_fsr4_encode_fence != NULL || g_fsr4_encode_v2 != NULL);
  if (g_fsr4_loaded) {
    fprintf(stderr, "d3d11-m4: FSR 4.1.2 INT8 Lite loaded from %s (m5+=%d rg=%s div=%s skip=%s)\n",
            path, (int)m4_is_m5_plus(dev),
            getenv("FSR4_LOSSY_GRID") ? getenv("FSR4_LOSSY_GRID") : "0",
            getenv("FSR4_LOSSY_GRID_DIV") ? getenv("FSR4_LOSSY_GRID_DIV") : "auto",
            getenv("FSR4_LOSSY_FRAME_SKIP") ? getenv("FSR4_LOSSY_FRAME_SKIP") : "0");
  }
  return g_fsr4_loaded;
}

void m4_taa_record_buffer_upload(id<MTLBuffer> buf, uint64_t offset, const void *data, uint64_t length) {
  if (__builtin_expect(!m4_taa_enabled() || !buf || !data || !length, 1)) return;
  if (offset >= M4_TAA_SNAP_MAX_BYTES) return;
  uint64_t copy_len = length;
  if (offset + copy_len > M4_TAA_SNAP_MAX_BYTES) copy_len = M4_TAA_SNAP_MAX_BYTES - offset;

  uintptr_t key = (uintptr_t)buf;
  os_unfair_lock_lock(&g_taa_lock);
  int idx = -1;
  for (int i = 0; i < M4_TAA_SNAP_SLOTS; i++) {
    if (g_snaps[i].key == key) {
      idx = i;
      break;
    }
  }
  if (idx < 0) {
    idx = (int)(g_snap_cursor++ % M4_TAA_SNAP_SLOTS);
    g_snaps[idx].key = key;
    g_snaps[idx].len = 0;
  }
  memcpy(g_snaps[idx].data + offset, data, (size_t)copy_len);
  uint32_t end_off = (uint32_t)(offset + copy_len);
  if (end_off > g_snaps[idx].len) g_snaps[idx].len = end_off;
  g_snaps[idx].frame_gen = g_frame_gen;
  os_unfair_lock_unlock(&g_taa_lock);
}

void m4_taa_track_depth(id<MTLTexture> depth_tex, MTLStoreAction store_action) {
  if (__builtin_expect(!m4_taa_enabled() || !depth_tex, 1)) return;
  if (store_action == MTLStoreActionDontCare) return;
  if (depth_tex.textureType != MTLTextureType2D || depth_tex.sampleCount != 1) return;
  if (depth_tex.width < 640 || depth_tex.height < 360) return;

  os_unfair_lock_lock(&g_taa_lock);
  if (g_tracked_depth != depth_tex) {
    [g_tracked_depth release];
    g_tracked_depth = [depth_tex retain];
  }
  g_tracked_depth_w = (uint32_t)depth_tex.width;
  g_tracked_depth_h = (uint32_t)depth_tex.height;
  g_tracked_depth_frame = g_frame_gen;
  os_unfair_lock_unlock(&g_taa_lock);
}

void m4_taa_on_frame_present(void) {
  if (__builtin_expect(!m4_taa_enabled(), 1)) return;
  os_unfair_lock_lock(&g_taa_lock);
  g_frame_gen++;
  os_unfair_lock_unlock(&g_taa_lock);
}

void m4_taa_pass_begin(M4TaaPassState *st, id<MTLTexture> color0, bool has_depth) {
  memset(st, 0, sizeof(*st));
  st->out_tex = color0;
  st->has_depth_attachment = has_depth;
}

void m4_taa_pass_set_frag_tex(M4TaaPassState *st, unsigned index, id<MTLTexture> tex) {
  if (index < 16) st->frag_tex[index] = tex;
}

void m4_taa_pass_set_frag_buf(M4TaaPassState *st, unsigned index, id<MTLBuffer> buf, uint64_t offset) {
  if (index < 16) {
    st->frag_buf[index] = buf;
    st->frag_buf_off[index] = offset;
    st->frag_bytes_len[index] = 0;
  }
}

void m4_taa_pass_set_frag_buf_offset(M4TaaPassState *st, unsigned index, uint64_t offset) {
  if (index < 16) st->frag_buf_off[index] = offset;
}

void m4_taa_pass_set_frag_bytes(M4TaaPassState *st, unsigned index, const void *bytes, uint64_t length) {
  if (index < 16 && bytes && length > 0) {
    uint32_t n = (length > sizeof(st->frag_bytes[0])) ? (uint32_t)sizeof(st->frag_bytes[0]) : (uint32_t)length;
    memcpy(st->frag_bytes[index], bytes, n);
    st->frag_bytes_len[index] = n;
    st->frag_buf[index] = nil;
    st->frag_buf_off[index] = 0;
  }
}

static bool read_cb_snapshot_locked(const M4TaaPassState *st, int slot, const uint8_t **out_ptr, uint32_t *out_len) {
  if (slot < 0 || slot >= 16) return false;
  if (st->frag_bytes_len[slot] >= 8) {
    *out_ptr = st->frag_bytes[slot];
    *out_len = st->frag_bytes_len[slot];
    return true;
  }
  id<MTLBuffer> buf = st->frag_buf[slot];
  if (!buf) return false;
  uint64_t off = st->frag_buf_off[slot];
  uintptr_t key = (uintptr_t)buf;
  for (int i = 0; i < M4_TAA_SNAP_SLOTS; i++) {
    if (g_snaps[i].key == key && g_snaps[i].frame_gen + 2 >= g_frame_gen && off < g_snaps[i].len) {
      *out_ptr = g_snaps[i].data + off;
      *out_len = g_snaps[i].len - (uint32_t)off;
      g_snap_hits++;
      return true;
    }
  }
  if (buf.storageMode == MTLStorageModeShared && buf.contents && off < buf.length) {
    uint64_t avail = buf.length - off;
    *out_ptr = (const uint8_t *)buf.contents + off;
    *out_len = (avail > M4_TAA_SNAP_MAX_BYTES) ? M4_TAA_SNAP_MAX_BYTES : (uint32_t)avail;
    g_snap_hits++;
    return true;
  }
  return false;
}

static bool extract_jitter_locked(const M4TaaPassState *st, uint32_t in_w, uint32_t in_h,
                                  float *out_jx, float *out_jy, int *out_slot, uint32_t *out_off) {
  *out_jx = 0.0f;
  *out_jy = 0.0f;
  *out_slot = -1;
  *out_off = 0;

  if (g_taa_explicit_cb_slot >= 0) {
    const uint8_t *p = NULL;
    uint32_t len = 0;
    if (read_cb_snapshot_locked(st, g_taa_explicit_cb_slot, &p, &len) && g_taa_explicit_cb_off + 8 <= len) {
      float jx = 0.0f, jy = 0.0f;
      memcpy(&jx, p + g_taa_explicit_cb_off, 4);
      memcpy(&jy, p + g_taa_explicit_cb_off + 4, 4);
      if (isfinite(jx) && isfinite(jy)) {
        if (g_taa_explicit_cb_ndc) {
          jx *= 0.5f * (float)in_w;
          jy *= 0.5f * (float)in_h;
        }
        *out_jx = jx;
        *out_jy = jy;
        *out_slot = g_taa_explicit_cb_slot;
        *out_off = g_taa_explicit_cb_off;
        return true;
      }
    }
    return false;
  }

  if (g_jit_locked_slot >= 0) {
    const uint8_t *p = NULL;
    uint32_t len = 0;
    if (read_cb_snapshot_locked(st, g_jit_locked_slot, &p, &len) && g_jit_locked_off + 8 <= len) {
      float jx = 0.0f, jy = 0.0f;
      memcpy(&jx, p + g_jit_locked_off, 4);
      memcpy(&jy, p + g_jit_locked_off + 4, 4);
      if (isfinite(jx) && isfinite(jy) && fabsf(jx) <= 0.6f && fabsf(jy) <= 0.6f) {
        if (g_jit_locked_ndc) {
          jx *= 0.5f * (float)in_w;
          jy *= 0.5f * (float)in_h;
        }
        *out_jx = jx;
        *out_jy = jy;
        *out_slot = g_jit_locked_slot;
        *out_off = g_jit_locked_off;
        return true;
      }
    }
  }

  for (int slot = 0; slot < 16; slot++) {
    const uint8_t *p = NULL;
    uint32_t len = 0;
    if (!read_cb_snapshot_locked(st, slot, &p, &len)) continue;
    uint32_t scan_len = (len > 512) ? 512 : len;
    for (uint32_t off = 0; off + 8 <= scan_len; off += 4) {
      float x = 0.0f, y = 0.0f;
      memcpy(&x, p + off, 4);
      memcpy(&y, p + off + 4, 4);
      if (!isfinite(x) || !isfinite(y)) continue;
      float ax = fabsf(x), ay = fabsf(y);
      bool px_range = (ax > 1e-4f && ax <= 0.52f && ay > 1e-4f && ay <= 0.52f);
      bool ndc_range = (ax > 1e-5f && ax <= (1.2f / (float)in_w) && ay > 1e-5f && ay <= (1.2f / (float)in_h));
      if (!px_range && !ndc_range) continue;

      for (int k = 0; k < 16; k++) {
        M4JitterTrack *tr = &g_jit_tracks[k];
        if (tr->osc_hits == 0 || (tr->slot == slot && tr->off == off)) {
          if (tr->osc_hits == 0) {
            tr->slot = slot;
            tr->off = off;
            tr->prev_x = x;
            tr->prev_y = y;
            tr->osc_hits = 1;
            tr->last_frame = g_frame_gen;
          } else if (tr->last_frame != g_frame_gen) {
            bool changed = fabsf(x - tr->prev_x) > 1e-5f && fabsf(y - tr->prev_y) > 1e-5f;
            if (changed) {
              tr->osc_hits++;
              tr->prev_x = x;
              tr->prev_y = y;
              tr->last_frame = g_frame_gen;
              if (tr->osc_hits >= 4) {
                g_jit_locked_slot = slot;
                g_jit_locked_off = off;
                g_jit_locked_ndc = ndc_range && !px_range;
                *out_jx = g_jit_locked_ndc ? (x * 0.5f * (float)in_w) : x;
                *out_jy = g_jit_locked_ndc ? (y * 0.5f * (float)in_h) : y;
                *out_slot = slot;
                *out_off = off;
                return true;
              }
            } else {
              tr->osc_hits = 0;
            }
          }
          break;
        }
      }
    }
  }
  return false;
}

bool m4_taa_try_intercept_draw(M4TaaPassState *st, uint32_t vertex_count, uint32_t instance_count, M4TaaJob *out_job) {
  if (__builtin_expect(!m4_taa_enabled() || !st || !out_job, 1)) return false;
  st->draw_count++;
  if (st->intercepted || st->draw_count > 1 || st->has_depth_attachment) return false;
  if (instance_count > 1 || !(vertex_count == 3 || vertex_count == 4 || vertex_count == 6)) return false;

  id<MTLTexture> out_tex = st->out_tex;
  if (!out_tex || out_tex.textureType != MTLTextureType2D || out_tex.sampleCount != 1) return false;
  if (out_tex.width < 640 || out_tex.height < 360 || !is_color_format(out_tex.pixelFormat)) return false;

  id<MTLTexture> color_tex = nil;
  id<MTLTexture> motion_tex = nil;
  id<MTLTexture> depth_tex = nil;

  for (int i = 0; i < 16; i++) {
    id<MTLTexture> t = st->frag_tex[i];
    if (!t || t == out_tex || t.textureType != MTLTextureType2D || t.sampleCount != 1) continue;
    if (t.width < 320 || t.height < 180) continue;
    if (t.width > out_tex.width || t.height > out_tex.height) continue;
    if (!motion_tex && is_mv_format(t.pixelFormat)) {
      motion_tex = t;
    } else if (!depth_tex && (is_depth_format(t.pixelFormat) || t.pixelFormat == MTLPixelFormatR32Float)) {
      depth_tex = t;
    } else if (!color_tex && is_color_format(t.pixelFormat)) {
      color_tex = t;
    }
  }

  if (!color_tex || !motion_tex) return false;

  os_unfair_lock_lock(&g_taa_lock);
  if (!depth_tex && g_tracked_depth && g_tracked_depth_frame + 1 >= g_frame_gen &&
      g_tracked_depth_w == (uint32_t)color_tex.width && g_tracked_depth_h == (uint32_t)color_tex.height) {
    depth_tex = g_tracked_depth;
  }

  if (!depth_tex) {
    os_unfair_lock_unlock(&g_taa_lock);
    return false;
  }

  float jx = 0.0f, jy = 0.0f;
  int jslot = -1;
  uint32_t joff = 0;
  bool got_jitter = extract_jitter_locked(st, (uint32_t)color_tex.width, (uint32_t)color_tex.height, &jx, &jy, &jslot, &joff);

  if (g_taa_mode == M4_TAA_MODE_PROBE) {
    static uint64_t last_log_frame = 0;
    if (g_frame_gen != last_log_frame && (g_frame_gen <= 10 || (g_frame_gen % 120) == 0)) {
      last_log_frame = g_frame_gen;
      fprintf(stderr,
              "d3d11-taa probe [f=%llu]: color=%lux%lu(fmt=%lu) depth=%lux%lu(fmt=%lu) mv=%lux%lu(fmt=%lu) -> out=%lux%lu(fmt=%lu) jitter=(%.4f,%.4f) cb=%d:+%u snaps=%llu\n",
              (unsigned long long)g_frame_gen,
              (unsigned long)color_tex.width, (unsigned long)color_tex.height, (unsigned long)color_tex.pixelFormat,
              (unsigned long)depth_tex.width, (unsigned long)depth_tex.height, (unsigned long)depth_tex.pixelFormat,
              (unsigned long)motion_tex.width, (unsigned long)motion_tex.height, (unsigned long)motion_tex.pixelFormat,
              (unsigned long)out_tex.width, (unsigned long)out_tex.height, (unsigned long)out_tex.pixelFormat,
              jx, jy, jslot, joff, (unsigned long long)g_snap_hits);
    }
    os_unfair_lock_unlock(&g_taa_lock);
    return false;
  }

  if (!(out_tex.usage & MTLTextureUsageShaderWrite) || !(color_tex.usage & MTLTextureUsageShaderRead) ||
      !(depth_tex.usage & MTLTextureUsageShaderRead) || !(motion_tex.usage & MTLTextureUsageShaderRead) ||
      (g_taa_mode == M4_TAA_MODE_METALFX && out_tex.storageMode != MTLStorageModePrivate)) {
    g_taa_rejected++;
    os_unfair_lock_unlock(&g_taa_lock);
    return false;
  }

  bool reset = (g_taa_accepted == 0);
  if (!got_jitter && g_taa_explicit_cb_slot >= 0) {
    g_taa_rejected++;
    os_unfair_lock_unlock(&g_taa_lock);
    return false;
  }

  out_job->color = [color_tex retain];
  out_job->depth = [depth_tex retain];
  out_job->motion = [motion_tex retain];
  out_job->output = [out_tex retain];
  out_job->jitter_x = jx;
  out_job->jitter_y = jy;
  out_job->mv_scale_x = -(float)color_tex.width;
  out_job->mv_scale_y = -(float)color_tex.height;
  out_job->depth_reversed = true;
  out_job->reset = reset;
  out_job->use_fsr4 = (g_taa_mode == M4_TAA_MODE_FSR4);
  st->intercepted = true;
  g_taa_accepted++;
  os_unfair_lock_unlock(&g_taa_lock);
  return true;
}

static bool encode_fsr4_internal(id<MTLDevice> dev, id<MTL4CommandBuffer> cb, void *owner,
                                 id<MTLTexture> color, id<MTLTexture> depth, id<MTLTexture> motion,
                                 id<MTLTexture> output, id<MTLTexture> exposure,
                                 uint32_t rw, uint32_t rh, uint32_t uw, uint32_t uh,
                                 float jx, float jy, float mvsx, float mvsy,
                                 float pre_exp, bool reset, bool depth_rev, bool jit_mv, bool out_mv, bool auto_exp,
                                 id<MTLFence> fence) {
  if (!ensure_fsr4_loaded(dev)) return false;
  M4Fsr4LiveFrameV2 v2;
  memset(&v2, 0, sizeof(v2));
  v2.structSize = sizeof(v2);
  v2.abiVersion = 2u;
  v2.frame.device = (void *)dev;
  v2.frame.commandBuffer = (void *)cb;
  v2.frame.owner = owner ? owner : (void *)(uintptr_t)0xD3D11ULL;
  v2.frame.color = (void *)color;
  v2.frame.depth = (void *)depth;
  v2.frame.motion = (void *)motion;
  v2.frame.output = (void *)output;
  v2.frame.exposure = (void *)exposure;
  v2.frame.rw = rw;
  v2.frame.rh = rh;
  v2.frame.uw = uw;
  v2.frame.uh = uh;
  v2.frame.jitterX = jx;
  v2.frame.jitterY = jy;
  v2.frame.mvScaleX = mvsx;
  v2.frame.mvScaleY = mvsy;
  v2.frame.preExposure = pre_exp > 0.0f ? pre_exp : 1.0f;
  v2.frame.reset = reset ? 1 : 0;
  v2.frame.depthReversed = depth_rev ? 1 : 0;
  v2.frame.jitteredMV = jit_mv ? 1 : 0;
  v2.frame.outputResMV = out_mv ? 1 : 0;
  v2.frame.autoExposure = auto_exp ? 1 : 0;
  v2.geometry.color = (M4Fsr4Surface){(uint32_t)color.width, (uint32_t)color.height, 0, 0};
  v2.geometry.depth = (M4Fsr4Surface){(uint32_t)depth.width, (uint32_t)depth.height, 0, 0};
  v2.geometry.motion = (M4Fsr4Surface){(uint32_t)motion.width, (uint32_t)motion.height, 0, 0};
  v2.geometry.output = (M4Fsr4Surface){(uint32_t)output.width, (uint32_t)output.height, 0, 0};
  v2.geometry.maxInputWidth = (uint32_t)color.width;
  v2.geometry.maxInputHeight = (uint32_t)color.height;
  v2.inputContentProperties = 1;
  int ok = g_fsr4_encode_fence ? g_fsr4_encode_fence(&v2, (void *)fence) : g_fsr4_encode_v2(&v2);
  return ok != 0;
}

void m4_taa_execute_job(id<MTLDevice> dev, id<MTL4Compiler> compiler, id<MTL4CommandBuffer> cb,
                        const M4TaaJob *job, M4TaaUseResFn use_res, id cb_ctx) {
  if (!dev || !cb || !job || !job->color || !job->depth || !job->motion || !job->output) return;
  if (use_res) {
    use_res(cb_ctx, job->color);
    use_res(cb_ctx, job->depth);
    use_res(cb_ctx, job->motion);
    use_res(cb_ctx, job->output);
  }

  uint32_t iw = (uint32_t)job->color.width;
  uint32_t ih = (uint32_t)job->color.height;
  uint32_t ow = (uint32_t)job->output.width;
  uint32_t oh = (uint32_t)job->output.height;

  id<MTLFence> fence = [dev newFence];
  id<MTL4ComputeCommandEncoder> pre = [cb computeCommandEncoder];
  [pre barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageDispatch | MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
  if (fence) [pre updateFence:fence afterEncoderStages:MTLStageDispatch | MTLStageBlit];
  [pre endEncoding];

  if (job->use_fsr4) {
    bool ok = encode_fsr4_internal(dev, cb, (void *)(uintptr_t)job->output,
                                   job->color, job->depth, job->motion, job->output, nil,
                                   iw, ih, ow, oh,
                                   job->jitter_x, job->jitter_y, job->mv_scale_x, job->mv_scale_y,
                                   1.0f, job->reset, job->depth_reversed, false,
                                   (job->motion.width == ow && job->motion.height == oh), false, fence);
    if (ok) {
      if (fence) {
        id<MTL4ComputeCommandEncoder> post = [cb computeCommandEncoder];
        [post waitForFence:fence beforeEncoderStages:MTLStageDispatch];
        [post endEncoding];
      }
      [fence release];
      return;
    }
  }

  os_unfair_lock_lock(&g_taa_lock);
  if (!g_mfx_scaler || g_mfx_iw != iw || g_mfx_ih != ih || g_mfx_ow != ow || g_mfx_oh != oh ||
      g_mfx_cf != job->color.pixelFormat || g_mfx_df != job->depth.pixelFormat ||
      g_mfx_mf != job->motion.pixelFormat || g_mfx_of != job->output.pixelFormat) {
    [g_mfx_scaler release];
    g_mfx_scaler = nil;
    MTLFXTemporalScalerDescriptor *td = [[MTLFXTemporalScalerDescriptor alloc] init];
    td.colorTextureFormat = job->color.pixelFormat;
    td.depthTextureFormat = job->depth.pixelFormat;
    td.motionTextureFormat = job->motion.pixelFormat;
    td.outputTextureFormat = job->output.pixelFormat;
    td.inputWidth = iw;
    td.inputHeight = ih;
    td.outputWidth = ow;
    td.outputHeight = oh;
    td.autoExposureEnabled = NO;
    td.inputContentPropertiesEnabled = YES;
    td.inputContentMinScale = [MTLFXTemporalScalerDescriptor supportedInputContentMinScaleForDevice:dev];
    td.inputContentMaxScale = [MTLFXTemporalScalerDescriptor supportedInputContentMaxScaleForDevice:dev];
    g_mfx_scaler = [td newTemporalScalerWithDevice:dev compiler:compiler];
    [td release];
    g_mfx_iw = iw;
    g_mfx_ih = ih;
    g_mfx_ow = ow;
    g_mfx_oh = oh;
    g_mfx_cf = job->color.pixelFormat;
    g_mfx_df = job->depth.pixelFormat;
    g_mfx_mf = job->motion.pixelFormat;
    g_mfx_of = job->output.pixelFormat;
  }
  id<MTL4FXTemporalScaler> sc = [g_mfx_scaler retain];
  os_unfair_lock_unlock(&g_taa_lock);

  if (sc) {
    sc.colorTexture = job->color;
    sc.depthTexture = job->depth;
    sc.motionTexture = job->motion;
    sc.outputTexture = job->output;
    sc.inputContentWidth = iw;
    sc.inputContentHeight = ih;
    sc.jitterOffsetX = job->jitter_x;
    sc.jitterOffsetY = job->jitter_y;
    sc.motionVectorScaleX = job->mv_scale_x;
    sc.motionVectorScaleY = job->mv_scale_y;
    sc.preExposure = 1.0f;
    sc.reset = job->reset;
    sc.depthReversed = job->depth_reversed;
    sc.fence = fence;
    [sc encodeToCommandBuffer:cb];
    [sc release];
    if (fence) {
      id<MTL4ComputeCommandEncoder> post = [cb computeCommandEncoder];
      [post waitForFence:fence beforeEncoderStages:MTLStageDispatch];
      [post endEncoding];
    }
  }
  [fence release];
}

void m4_taa_release_job(M4TaaJob *job) {
  if (!job) return;
  [job->color release];
  [job->depth release];
  [job->motion release];
  [job->output release];
  memset(job, 0, sizeof(*job));
}

bool m4_taa_try_fsr4_for_scaler(id<MTLDevice> dev, id<MTL4CommandBuffer> cb, id scaler,
                                M4TaaUseResFn use_res, id cb_ctx) {
  if (!m4_taa_fsr4_for_scaler_enabled() || !dev || !cb || !scaler) return false;
  if (![scaler conformsToProtocol:@protocol(MTLFXTemporalScalerBase)]) return false;
  id<MTLFXTemporalScalerBase> ts = (id<MTLFXTemporalScalerBase>)scaler;
  if (!ts.colorTexture || !ts.depthTexture || !ts.motionTexture || !ts.outputTexture) return false;
  if (use_res) {
    use_res(cb_ctx, ts.colorTexture);
    use_res(cb_ctx, ts.depthTexture);
    use_res(cb_ctx, ts.motionTexture);
    use_res(cb_ctx, ts.outputTexture);
    if (ts.exposureTexture) use_res(cb_ctx, ts.exposureTexture);
  }
  uint32_t rw = (uint32_t)(ts.inputContentWidth ? ts.inputContentWidth : ts.colorTexture.width);
  uint32_t rh = (uint32_t)(ts.inputContentHeight ? ts.inputContentHeight : ts.colorTexture.height);
  uint32_t uw = (uint32_t)ts.outputTexture.width;
  uint32_t uh = (uint32_t)ts.outputTexture.height;
  bool ok = encode_fsr4_internal(dev, cb, (void *)scaler,
                                 ts.colorTexture, ts.depthTexture, ts.motionTexture,
                                 ts.outputTexture, ts.exposureTexture,
                                 rw, rh, uw, uh,
                                 ts.jitterOffsetX, ts.jitterOffsetY,
                                 ts.motionVectorScaleX, ts.motionVectorScaleY,
                                 ts.preExposure, ts.reset, ts.depthReversed,
                                 false, (ts.motionTexture.width == uw && ts.motionTexture.height == uh),
                                 ts.exposureTexture == nil, ts.fence);
  if (!ok && g_fsr4_loaded && g_fsr4_invalidate) {
    g_fsr4_invalidate((void *)dev, (void *)scaler);
  }
  return ok;
}
