#include <windows.h>
#include <d3d12.h>
#include <dxgi1_5.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "d3d12mtl_abi.h"

__CRT_UUID_DECL(ID3D12Device, 0x189819f1, 0x1db6, 0x4b57, 0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7)
__CRT_UUID_DECL(ID3D12Resource, 0x696442be, 0xa72e, 0x4059, 0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad)

#include "d3d12mtl_metalfx.h"
#include "ffx_abi.h"

namespace {

static const char kFsrHookSignature[] = "fsr-metalfx";
static HMODULE g_self_module = nullptr;

void log(const char *fmt, ...) {
  static int n;
  if (n++ > 20000) return;
  char b[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(b, sizeof(b), fmt, ap);
  va_end(ap);
  OutputDebugStringA(b);
  static FILE *f = [] {
    char path[1024] = "";
    if (const char *e = getenv("FSR_METALFX_LOG")) snprintf(path, sizeof(path), "%s", e);
    else if (const char *e = getenv("STEAMPLAY_LOG")) snprintf(path, sizeof(path), "%s%s.fsr", e[0] == '/' ? "Z:" : "", e);
    return path[0] ? fopen(path, "a") : nullptr;
  }();
  if (f) {
    fprintf(f, "%s: %s\n", kFsrHookSignature, b);
    fflush(f);
  } else {
    fprintf(stderr, "%s: %s\n", kFsrHookSignature, b);
  }
}

bool env_enabled(const char *name, bool dflt) {
  char buf[32] = {};
  DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
  if (n > 0 && n < sizeof(buf)) return buf[0] != '0';
  const char *e = getenv(name);
  if (!e || !*e) return dflt;
  return e[0] != '0';
}

bool hook_upscaler_enabled() { return env_enabled("D3D12MTL_FSR_HOOK_UPSCALER", true); }
bool hook_fg_enabled() { return env_enabled("D3D12MTL_FSR_HOOK_FG", true); }

struct OrigFfx {
  HMODULE mod = nullptr;
  bool attempted = false;
  PfnFfxCreateContext create = nullptr;
  PfnFfxDestroyContext destroy = nullptr;
  PfnFfxConfigure configure = nullptr;
  PfnFfxQuery query = nullptr;
  PfnFfxDispatch dispatch = nullptr;

  bool ensure() {
    if (attempted) return mod != nullptr;
    attempted = true;
    if (!g_self_module) return false;
    wchar_t path[MAX_PATH] = {};
    DWORD len = GetModuleFileNameW(g_self_module, path, MAX_PATH);
    if (len == 0 || len + 6 >= MAX_PATH) return false;
    std::wstring orig(path);
    orig += L".orig";
    DWORD attr = GetFileAttributesW(orig.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) return false;
    mod = LoadLibraryW(orig.c_str());
    if (!mod) return false;
    create = (PfnFfxCreateContext)(void *)GetProcAddress(mod, "ffxCreateContext");
    destroy = (PfnFfxDestroyContext)(void *)GetProcAddress(mod, "ffxDestroyContext");
    configure = (PfnFfxConfigure)(void *)GetProcAddress(mod, "ffxConfigure");
    query = (PfnFfxQuery)(void *)GetProcAddress(mod, "ffxQuery");
    dispatch = (PfnFfxDispatch)(void *)GetProcAddress(mod, "ffxDispatch");
    log("chained original FidelityFX DLL (%s)", (create && destroy && configure && query && dispatch) ? "ok" : "incomplete");
    return create && destroy && configure && query && dispatch;
  }
};

enum class CtxKind : uint8_t { Upscale, FrameGen, FgSwapChain };

struct FsrContext {
  CtxKind kind = CtxKind::Upscale;
  uint32_t create_flags = 0;
  uint32_t max_render_w = 0, max_render_h = 0;
  uint32_t max_upscale_w = 0, max_upscale_h = 0;
  ID3D12Device *device = nullptr;
  uint64_t dispatches = 0;

  bool fg_enabled = false;
  uint32_t fg_dispatch_flags = 0;
  ID3D12Resource *fg_hudless = nullptr;
  IDXGISwapChain4 *swapchain = nullptr;
  bool owns_swapchain_ref = false;
  ID3D12CommandQueue *queue = nullptr;
  ID3D12Resource *ui_res = nullptr;
  uint32_t ui_flags = 0;
  uint64_t fg_seq = 0;
  uint64_t fg_prepared_frame = ~0ull;
  LARGE_INTEGER fg_last_qpc = {};
  ID3D12Resource *fg_copies[2][3] = {};
};

struct SrCache {
  ID3D12Resource *depth = nullptr;
  ID3D12Resource *motion = nullptr;
  uint32_t render_w = 0, render_h = 0;
  float jitter_x = 0.0f, jitter_y = 0.0f;
  float mv_scale_x = 1.0f, mv_scale_y = 1.0f;
  float near_plane = 0.1f, far_plane = 10000.0f, fov_y = 1.0f;
  bool depth_reversed = false;
  uint64_t seq = 0;
};

std::mutex &g_lock = *new std::mutex;
OrigFfx &g_orig = *new OrigFfx;
std::unordered_map<void *, FsrContext *> &g_own_ctx = *new std::unordered_map<void *, FsrContext *>;
std::unordered_set<void *> &g_orig_ctx = *new std::unordered_set<void *>;
SrCache g_sr_cache = {};

static D3D12_RESOURCE_DESC desc_of(ID3D12Resource *r) {
  D3D12_RESOURCE_DESC d = {};
#if defined(_MSC_VER) || !defined(_WIN32)
  d = r->GetDesc();
#else
  r->GetDesc(&d);
#endif
  return d;
}

bool is_d3d12mtl(ID3D12GraphicsCommandList *list) {
  static const GUID probe = D3DMTL_METALFX_PROBE_INIT;
  uint32_t one = 1;
  return list->SetPrivateData(probe, sizeof(one), &one) == (HRESULT)D3DMTL_METALFX_PROBE_OK;
}

void copy_whole(ID3D12GraphicsCommandList *list, ID3D12Resource *dst, ID3D12Resource *src) {
  if (!list || !dst || !src || dst == src) return;
  const D3D12_RESOURCE_DESC sd = desc_of(src), dd = desc_of(dst);
  if (dd.Width == sd.Width && dd.Height == sd.Height && dd.Format == sd.Format) {
    list->CopyResource(dst, src);
    return;
  }
  D3D12_TEXTURE_COPY_LOCATION d = {dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  D3D12_TEXTURE_COPY_LOCATION s = {src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  D3D12_BOX box = {0, 0, 0, (UINT)std::min<UINT64>(dd.Width, sd.Width), std::min(dd.Height, sd.Height), 1};
  list->CopyTextureRegion(&d, 0, 0, 0, &s, &box);
}

ID3D12Resource *frame_copy(FsrContext *ctx, ID3D12GraphicsCommandList *list, ID3D12Resource *src, int set, int which) {
  ID3D12Resource *&dst = ctx->fg_copies[set][which];
  const D3D12_RESOURCE_DESC sd = desc_of(src);
  if (dst) {
    const D3D12_RESOURCE_DESC dd = desc_of(dst);
    if (dd.Width != sd.Width || dd.Height != sd.Height || dd.Format != sd.Format) {
      dst->Release();
      dst = nullptr;
    }
  }
  if (!dst) {
    ID3D12Device *dev = nullptr;
    if (FAILED(list->GetDevice(__uuidof(ID3D12Device), (void **)&dev))) return src;
    D3D12_RESOURCE_DESC d = sd;
    d.Alignment = 0;
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
    HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                              __uuidof(ID3D12Resource), (void **)&dst);
    dev->Release();
    if (FAILED(hr)) {
      dst = nullptr;
      return src;
    }
  }
  list->CopyResource(dst, src);
  return dst;
}

float quality_ratio(uint32_t mode) {
  switch (mode) {
  case FFX_UPSCALE_QUALITY_MODE_NATIVEAA: return 1.0f;
  case FFX_UPSCALE_QUALITY_MODE_QUALITY: return 1.5f;
  case FFX_UPSCALE_QUALITY_MODE_BALANCED: return 1.7f;
  case FFX_UPSCALE_QUALITY_MODE_PERFORMANCE: return 2.0f;
  case FFX_UPSCALE_QUALITY_MODE_ULTRA_PERFORMANCE: return 3.0f;
  default: return 1.5f;
  }
}

float halton(int32_t index, int32_t base) {
  float f = 1.0f, r = 0.0f;
  int32_t cur = index;
  while (cur > 0) {
    f /= (float)base;
    r += f * (float)(cur % base);
    cur /= base;
  }
  return r;
}

const ffxApiHeader *find_desc(const ffxApiHeader *head, uint64_t type) {
  for (const ffxApiHeader *it = head; it; it = it->pNext)
    if (it->type == type) return it;
  return nullptr;
}

uint32_t primary_effect_id(const ffxApiHeader *head) {
  for (const ffxApiHeader *it = head; it; it = it->pNext) {
    const uint32_t eid = (uint32_t)(it->type & FFX_API_EFFECT_MASK);
    if (eid != FFX_API_EFFECT_ID_GENERAL) return eid;
  }
  return FFX_API_EFFECT_ID_GENERAL;
}

bool should_hook_effect(uint32_t effect_id) {
  if (effect_id == FFX_API_EFFECT_ID_UPSCALE) return hook_upscaler_enabled();
  if (effect_id == FFX_API_EFFECT_ID_FRAMEGENERATION || effect_id == FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN)
    return hook_fg_enabled();
  return false;
}

ffxReturnCode_t handle_upscale_dispatch(FsrContext *ctx, const ffxDispatchDescUpscale *d) {
  auto *list = static_cast<ID3D12GraphicsCommandList *>(d->commandList);
  auto *color = static_cast<ID3D12Resource *>(d->color.resource);
  auto *depth = static_cast<ID3D12Resource *>(d->depth.resource);
  auto *motion = static_cast<ID3D12Resource *>(d->motionVectors.resource);
  auto *output = static_cast<ID3D12Resource *>(d->output.resource);
  if (!list || !color || !depth || !motion || !output) return FFX_API_RETURN_ERROR_PARAMETER;

  static int checked = -1;
  if (checked < 0) {
    checked = is_d3d12mtl(list) ? 1 : 0;
    log("upscale dispatch: %s", checked ? "d3d12mtl found, routing FSR -> MetalFX/DXM-SR" : "d3d12mtl not found");
  }
  if (!checked) return FFX_API_RETURN_ERROR_RUNTIME_ERROR;

  d3dmtl_metalfx_params m = {};
  m.version = D3DMTL_METALFX_VERSION_2;
  m.color = color;
  m.output = output;
  m.depth = depth;
  m.motion = motion;
  m.exposure = static_cast<ID3D12Resource *>(d->exposure.resource);
  m.reactive = static_cast<ID3D12Resource *>(d->reactive.resource);
  if (!m.reactive) m.reactive = static_cast<ID3D12Resource *>(d->transparencyAndComposition.resource);

  m.render_w = d->renderSize.width ? d->renderSize.width : ctx->max_render_w;
  m.render_h = d->renderSize.height ? d->renderSize.height : ctx->max_render_h;
  m.out_w = d->upscaleSize.width ? d->upscaleSize.width : ctx->max_upscale_w;
  m.out_h = d->upscaleSize.height ? d->upscaleSize.height : ctx->max_upscale_h;

  static const float jsign = getenv("D3D12MTL_MFX_JITTER_SIGN") ? (float)atof(getenv("D3D12MTL_MFX_JITTER_SIGN")) : 1.0f;
  static const float msign = getenv("D3D12MTL_MFX_MV_SIGN") ? (float)atof(getenv("D3D12MTL_MFX_MV_SIGN")) : 1.0f;
  m.jitter_x = d->jitterOffset.x * jsign;
  m.jitter_y = d->jitterOffset.y * jsign;
  m.mv_scale_x = (d->motionVectorScale.x == 0.0f ? 1.0f : d->motionVectorScale.x) * msign;
  m.mv_scale_y = (d->motionVectorScale.y == 0.0f ? 1.0f : d->motionVectorScale.y) * msign;
  m.pre_exposure = d->preExposure > 0.0f ? d->preExposure : 1.0f;

  uint32_t preset_flag = D3DMTL_MFX_PRESET_DLSS4;
  if (m.out_w > 0 && m.render_w > 0) {
    const float scale = (float)m.render_w / (float)m.out_w;
    preset_flag = (scale < 0.54f) ? D3DMTL_MFX_PRESET_FSR412 : D3DMTL_MFX_PRESET_DLSS4;
  }

  m.flags = (d->reset ? D3DMTL_MFX_RESET : 0) |
            ((ctx->create_flags & FFX_UPSCALE_ENABLE_DEPTH_INVERTED) ? D3DMTL_MFX_DEPTH_REVERSED : 0) |
            (((ctx->create_flags & FFX_UPSCALE_ENABLE_AUTO_EXPOSURE) || !m.exposure) ? D3DMTL_MFX_AUTO_EXPOSURE : 0) |
            ((ctx->create_flags & FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS) ? D3DMTL_MFX_DISPLAY_RES_MV : 0) |
            ((ctx->create_flags & FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION) ? D3DMTL_MFX_JITTERED_MV : 0) |
            preset_flag;

  if (ctx->dispatches == 0) {
    log("FSR upscale: render %ux%u -> %ux%u (%s), jitter %.3f %.3f, mv scale %.1f %.1f, flags %#x",
        m.render_w, m.render_h, m.out_w, m.out_h,
        (preset_flag == D3DMTL_MFX_PRESET_FSR412) ? "FSR 4.1.2" : "DLSS 4",
        m.jitter_x, m.jitter_y, m.mv_scale_x, m.mv_scale_y, m.flags);
  }
  ctx->dispatches++;

  {
    std::lock_guard<std::mutex> g(g_lock);
    g_sr_cache = {depth, motion, m.render_w, m.render_h, m.jitter_x, m.jitter_y, m.mv_scale_x, m.mv_scale_y,
                  d->cameraNear, d->cameraFar, d->cameraFovAngleVertical,
                  (ctx->create_flags & FFX_UPSCALE_ENABLE_DEPTH_INVERTED) != 0, g_sr_cache.seq + 1};
  }

  static const GUID record = D3DMTL_METALFX_GUID_INIT;
  return SUCCEEDED(list->SetPrivateData(record, sizeof(m), &m)) ? FFX_API_RETURN_OK : FFX_API_RETURN_ERROR_RUNTIME_ERROR;
}

ffxReturnCode_t submit_fg_frame(FsrContext *ctx, ID3D12GraphicsCommandList *list, ID3D12Resource *depth,
                                ID3D12Resource *motion, uint32_t render_w, uint32_t render_h, float jx, float jy,
                                float mv_sx, float mv_sy, float dt_ms, bool reset, float near_p, float far_p,
                                float fov_y, uint64_t frame_id) {
  if (!list || !depth || !motion) return FFX_API_RETURN_OK;
  if (!is_d3d12mtl(list)) return FFX_API_RETURN_OK;

  if (dt_ms <= 0.0f || dt_ms >= 250.0f) {
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    if (ctx->fg_last_qpc.QuadPart)
      dt_ms = (float)((now.QuadPart - ctx->fg_last_qpc.QuadPart) * 1000.0 / (double)freq.QuadPart);
    ctx->fg_last_qpc = now;
  }

  static const GUID kFgGuid = D3DMTL_METALFX_FG_GUID_INIT;
  d3dmtl_metalfx_fg_params fp = {};
  fp.version = D3DMTL_METALFX_VERSION;
  fp.flags = D3DMTL_MFX_FG_ENABLED |
             (reset ? D3DMTL_MFX_RESET : 0) |
             ((ctx->create_flags & FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED) ? D3DMTL_MFX_DEPTH_REVERSED : 0);

  const int set = (int)(ctx->fg_seq++ & 1);
  fp.depth = frame_copy(ctx, list, depth, set, 0);
  fp.motion = frame_copy(ctx, list, motion, set, 1);

  static const bool use_hudless = env_enabled("D3D12MTL_FSR_FG_HUDLESS", true);
  if (ctx->fg_hudless && use_hudless) fp.hudless = frame_copy(ctx, list, ctx->fg_hudless, set, 2);

  fp.render_w = render_w ? render_w : ctx->max_render_w;
  fp.render_h = render_h ? render_h : ctx->max_render_h;
  fp.jitter_x = jx;
  fp.jitter_y = jy;
  fp.mv_scale_x = (mv_sx == 0.0f) ? 1.0f : mv_sx;
  fp.mv_scale_y = (mv_sy == 0.0f) ? 1.0f : mv_sy;
  fp.frame_time_ms = (dt_ms > 0.0f && dt_ms < 250.0f) ? dt_ms : 0.0f;
  fp.near_plane = (near_p > 0.0f && std::isfinite(near_p)) ? near_p : 3.402823466e38f;
  fp.far_plane = (far_p > 0.0f && std::isfinite(far_p)) ? far_p : 1.0f;
  fp.fov_y = (fov_y > 0.0f && std::isfinite(fov_y)) ? fov_y : 1.0f;
  if (fp.fov_y > 6.3f) fp.fov_y *= 3.14159265f / 180.0f;

  const bool ok = SUCCEEDED(list->SetPrivateData(kFgGuid, sizeof(fp), &fp));
  ctx->fg_prepared_frame = frame_id;
  if (ctx->dispatches < 2 || ctx->dispatches % 600 == 0) {
    log("FSR frame generation -> DXM-FG: prepare %s (render %ux%u, mv %.1f %.1f, dt %.1f ms, Option+G 2x/3x enabled)",
        ok ? "ok" : "REFUSED", fp.render_w, fp.render_h, fp.mv_scale_x, fp.mv_scale_y, fp.frame_time_ms);
  }
  ctx->dispatches++;
  return FFX_API_RETURN_OK;
}

ffxReturnCode_t handle_fg_swapchain_create(FsrContext *ctx, const ffxApiHeader *desc) {
  if (const auto *w = (const ffxCreateContextDescFrameGenerationSwapChainWrapDX12 *)find_desc(
          desc, FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WRAP_DX12)) {
    if (!w->swapchain || !*w->swapchain) return FFX_API_RETURN_ERROR_PARAMETER;
    ctx->swapchain = *w->swapchain;
    ctx->swapchain->AddRef();
    ctx->owns_swapchain_ref = true;
    ctx->queue = w->gameQueue;
    log("FSR FG swapchain wrap: passthrough real IDXGISwapChain4 %p (DXM-FG runs at Present)", (void *)ctx->swapchain);
    return FFX_API_RETURN_OK;
  }
  if (const auto *n = (const ffxCreateContextDescFrameGenerationSwapChainNewDX12 *)find_desc(
          desc, FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_NEW_DX12)) {
    if (!n->swapchain || !n->desc || !n->dxgiFactory || !n->gameQueue) return FFX_API_RETURN_ERROR_PARAMETER;
    IDXGISwapChain *sc = nullptr;
    HRESULT hr = n->dxgiFactory->CreateSwapChain(n->gameQueue, n->desc, &sc);
    if (FAILED(hr) || !sc) return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    IDXGISwapChain4 *sc4 = nullptr;
    hr = sc->QueryInterface(__uuidof(IDXGISwapChain4), (void **)&sc4);
    sc->Release();
    if (FAILED(hr) || !sc4) return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    sc4->AddRef();
    *n->swapchain = sc4;
    ctx->swapchain = sc4;
    ctx->owns_swapchain_ref = true;
    ctx->queue = n->gameQueue;
    log("FSR FG swapchain new: created IDXGISwapChain4 %p", (void *)sc4);
    return FFX_API_RETURN_OK;
  }
  if (const auto *fh = (const ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 *)find_desc(
          desc, FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12)) {
    if (!fh->swapchain || !fh->desc || !fh->dxgiFactory || !fh->gameQueue) return FFX_API_RETURN_ERROR_PARAMETER;
    IDXGIFactory2 *fac2 = nullptr;
    if (FAILED(fh->dxgiFactory->QueryInterface(__uuidof(IDXGIFactory2), (void **)&fac2)) || !fac2)
      return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    IDXGISwapChain1 *sc1 = nullptr;
    HRESULT hr = fac2->CreateSwapChainForHwnd(fh->gameQueue, fh->hwnd, fh->desc, fh->fullscreenDesc, nullptr, &sc1);
    fac2->Release();
    if (FAILED(hr) || !sc1) return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    IDXGISwapChain4 *sc4 = nullptr;
    hr = sc1->QueryInterface(__uuidof(IDXGISwapChain4), (void **)&sc4);
    sc1->Release();
    if (FAILED(hr) || !sc4) return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    sc4->AddRef();
    *fh->swapchain = sc4;
    ctx->swapchain = sc4;
    ctx->owns_swapchain_ref = true;
    ctx->queue = fh->gameQueue;
    log("FSR FG swapchain for hwnd: created IDXGISwapChain4 %p", (void *)sc4);
    return FFX_API_RETURN_OK;
  }
  return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
}

FsrContext *lookup_own(ffxContext *context) {
  if (!context || !*context) return nullptr;
  std::lock_guard<std::mutex> g(g_lock);
  auto it = g_own_ctx.find(*context);
  return it != g_own_ctx.end() ? it->second : nullptr;
}

bool is_orig_ctx(ffxContext *context) {
  if (!context || !*context) return false;
  std::lock_guard<std::mutex> g(g_lock);
  return g_orig_ctx.count(*context) != 0;
}

}

extern "C" BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    g_self_module = hinst;
    DisableThreadLibraryCalls(hinst);
  }
  return TRUE;
}

extern "C" __declspec(dllexport) ffxReturnCode_t ffxCreateContext(ffxContext *context,
                                                                  ffxCreateContextDescHeader *desc,
                                                                  const ffxAllocationCallbacks *memCb) {
  if (!context || !desc) return FFX_API_RETURN_ERROR_PARAMETER;
  const uint32_t eid = primary_effect_id(desc);

  if (!should_hook_effect(eid)) {
    std::lock_guard<std::mutex> g(g_lock);
    if (g_orig.ensure()) {
      ffxReturnCode_t rc = g_orig.create(context, desc, memCb);
      if (rc == FFX_API_RETURN_OK && *context) g_orig_ctx.insert(*context);
      return rc;
    }
    return FFX_API_RETURN_NO_PROVIDER;
  }

  auto *ctx = new FsrContext();
  if (const auto *bd = (const ffxCreateBackendDX12Desc *)find_desc(desc, FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12))
    ctx->device = bd->device;

  if (eid == FFX_API_EFFECT_ID_UPSCALE) {
    const auto *ud = (const ffxCreateContextDescUpscale *)find_desc(desc, FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE);
    if (!ud) {
      delete ctx;
      return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    }
    ctx->kind = CtxKind::Upscale;
    ctx->create_flags = ud->flags;
    ctx->max_render_w = ud->maxRenderSize.width;
    ctx->max_render_h = ud->maxRenderSize.height;
    ctx->max_upscale_w = ud->maxUpscaleSize.width;
    ctx->max_upscale_h = ud->maxUpscaleSize.height;
    log("create Upscale context: maxRender %ux%u -> maxUpscale %ux%u flags %#x",
        ctx->max_render_w, ctx->max_render_h, ctx->max_upscale_w, ctx->max_upscale_h, ctx->create_flags);
  } else if (eid == FFX_API_EFFECT_ID_FRAMEGENERATION) {
    const auto *fd =
        (const ffxCreateContextDescFrameGeneration *)find_desc(desc, FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION);
    if (!fd) {
      delete ctx;
      return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    }
    ctx->kind = CtxKind::FrameGen;
    ctx->create_flags = fd->flags;
    ctx->max_render_w = fd->maxRenderSize.width;
    ctx->max_render_h = fd->maxRenderSize.height;
    ctx->max_upscale_w = fd->displaySize.width;
    ctx->max_upscale_h = fd->displaySize.height;
    log("create FrameGeneration context: display %ux%u maxRender %ux%u flags %#x",
        ctx->max_upscale_w, ctx->max_upscale_h, ctx->max_render_w, ctx->max_render_h, ctx->create_flags);
  } else if (eid == FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN) {
    ctx->kind = CtxKind::FgSwapChain;
    ffxReturnCode_t rc = handle_fg_swapchain_create(ctx, desc);
    if (rc != FFX_API_RETURN_OK) {
      delete ctx;
      return rc;
    }
  } else {
    delete ctx;
    return FFX_API_RETURN_NO_PROVIDER;
  }

  *context = (ffxContext)ctx;
  {
    std::lock_guard<std::mutex> g(g_lock);
    g_own_ctx[*context] = ctx;
  }
  return FFX_API_RETURN_OK;
}

extern "C" __declspec(dllexport) ffxReturnCode_t ffxDestroyContext(ffxContext *context,
                                                                   const ffxAllocationCallbacks *memCb) {
  if (!context || !*context) return FFX_API_RETURN_ERROR_PARAMETER;
  FsrContext *ctx = nullptr;
  {
    std::lock_guard<std::mutex> g(g_lock);
    auto it = g_own_ctx.find(*context);
    if (it != g_own_ctx.end()) {
      ctx = it->second;
      g_own_ctx.erase(it);
    } else if (g_orig_ctx.erase(*context) && g_orig.ensure()) {
      return g_orig.destroy(context, memCb);
    }
  }
  if (!ctx) return FFX_API_RETURN_OK;
  for (int s = 0; s < 2; s++)
    for (int w = 0; w < 3; w++)
      if (ctx->fg_copies[s][w]) {
        ctx->fg_copies[s][w]->Release();
        ctx->fg_copies[s][w] = nullptr;
      }
  if (ctx->owns_swapchain_ref && ctx->swapchain) {
    ctx->swapchain->Release();
    ctx->swapchain = nullptr;
  }
  delete ctx;
  *context = nullptr;
  return FFX_API_RETURN_OK;
}

extern "C" __declspec(dllexport) ffxReturnCode_t ffxConfigure(ffxContext *context,
                                                              const ffxConfigureDescHeader *desc) {
  if (!desc) return FFX_API_RETURN_ERROR_PARAMETER;
  if (is_orig_ctx(context)) {
    std::lock_guard<std::mutex> g(g_lock);
    return g_orig.ensure() ? g_orig.configure(context, desc) : FFX_API_RETURN_NO_PROVIDER;
  }

  FsrContext *ctx = lookup_own(context);
  for (const ffxApiHeader *it = desc; it; it = it->pNext) {
    switch (it->type) {
    case FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG:
    case FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1:
    case FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE:
    case FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION_KEYVALUE:
    case FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_KEYVALUE_DX12:
      break;
    case FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION: {
      if (!ctx) break;
      const auto *cfg = (const ffxConfigureDescFrameGeneration *)it;
      ctx->fg_enabled = cfg->frameGenerationEnabled;
      ctx->fg_dispatch_flags = cfg->flags;
      ctx->fg_hudless = static_cast<ID3D12Resource *>(cfg->HUDLessColor.resource);
      if (cfg->swapChain) ctx->swapchain = static_cast<IDXGISwapChain4 *>(cfg->swapChain);
      break;
    }
    case FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_REGISTERUIRESOURCE_DX12: {
      if (!ctx) break;
      const auto *ui = (const ffxConfigureDescFrameGenerationSwapChainRegisterUiResourceDX12 *)it;
      ctx->ui_res = static_cast<ID3D12Resource *>(ui->uiResource.resource);
      ctx->ui_flags = ui->flags;
      break;
    }
    default:
      if (!ctx) {
        std::lock_guard<std::mutex> g(g_lock);
        if (g_orig.ensure()) return g_orig.configure(context, desc);
      }
      break;
    }
  }
  return FFX_API_RETURN_OK;
}

extern "C" __declspec(dllexport) ffxReturnCode_t ffxQuery(ffxContext *context, ffxQueryDescHeader *desc) {
  if (!desc) return FFX_API_RETURN_ERROR_PARAMETER;
  if (is_orig_ctx(context)) {
    std::lock_guard<std::mutex> g(g_lock);
    return g_orig.ensure() ? g_orig.query(context, desc) : FFX_API_RETURN_NO_PROVIDER;
  }

  FsrContext *ctx = lookup_own(context);
  for (ffxApiHeader *it = desc; it; it = it->pNext) {
    switch (it->type) {
    case FFX_API_QUERY_DESC_TYPE_GET_VERSIONS: {
      auto *gv = (ffxQueryDescGetVersions *)it;
      const uint32_t eid = (uint32_t)(gv->createDescType & FFX_API_EFFECT_MASK);
      if (!should_hook_effect(eid)) {
        std::lock_guard<std::mutex> g(g_lock);
        if (g_orig.ensure()) return g_orig.query(context, desc);
        if (gv->outputCount) *gv->outputCount = 0;
        return FFX_API_RETURN_OK;
      }
      if (!gv->outputCount) return FFX_API_RETURN_ERROR_PARAMETER;
      const uint64_t cap = *gv->outputCount;
      *gv->outputCount = 1;
      if (cap >= 1) {
        if (gv->versionIds) gv->versionIds[0] = 0x00030104ull;
        if (gv->versionNames) gv->versionNames[0] = "3.1.4";
      }
      break;
    }
    case FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION: {
      auto *pv = (ffxQueryGetProviderVersion *)it;
      pv->versionId = 0x00030104ull;
      pv->versionName = "3.1.4";
      break;
    }
    case FFX_API_QUERY_DESC_TYPE_UPSCALE_GETUPSCALERATIOFROMQUALITYMODE: {
      auto *q = (ffxQueryDescUpscaleGetUpscaleRatioFromQualityMode *)it;
      if (!q->pOutUpscaleRatio) return FFX_API_RETURN_ERROR_PARAMETER;
      *q->pOutUpscaleRatio = quality_ratio(q->qualityMode);
      break;
    }
    case FFX_API_QUERY_DESC_TYPE_UPSCALE_GETRENDERRESOLUTIONFROMQUALITYMODE: {
      auto *q = (ffxQueryDescUpscaleGetRenderResolutionFromQualityMode *)it;
      const float r = quality_ratio(q->qualityMode);
      if (q->pOutRenderWidth) *q->pOutRenderWidth = std::max(1u, (uint32_t)floorf((float)q->displayWidth / r));
      if (q->pOutRenderHeight) *q->pOutRenderHeight = std::max(1u, (uint32_t)floorf((float)q->displayHeight / r));
      break;
    }
    case FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT: {
      auto *q = (ffxQueryDescUpscaleGetJitterPhaseCount *)it;
      if (!q->pOutPhaseCount) return FFX_API_RETURN_ERROR_PARAMETER;
      const float ratio = q->renderWidth ? ((float)q->displayWidth / (float)q->renderWidth) : 1.0f;
      *q->pOutPhaseCount = std::max(1, (int32_t)ceilf(8.0f * ratio * ratio));
      break;
    }
    case FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET: {
      auto *q = (ffxQueryDescUpscaleGetJitterOffset *)it;
      const int32_t pc = q->phaseCount > 0 ? q->phaseCount : 8;
      const int32_t idx = ((q->index % pc) + pc) % pc + 1;
      if (q->pOutX) *q->pOutX = halton(idx, 2) - 0.5f;
      if (q->pOutY) *q->pOutY = halton(idx, 3) - 0.5f;
      break;
    }
    case FFX_API_QUERY_DESC_TYPE_UPSCALE_GPU_MEMORY_USAGE: {
      auto *q = (ffxQueryDescUpscaleGetGPUMemoryUsage *)it;
      if (q->gpuMemoryUsageUpscaler) *q->gpuMemoryUsageUpscaler = {64ull * 1024ull * 1024ull, 0};
      break;
    }
    case FFX_API_QUERY_DESC_TYPE_UPSCALE_GPU_MEMORY_USAGE_V2: {
      auto *q = (ffxQueryDescUpscaleGetGPUMemoryUsageV2 *)it;
      if (q->gpuMemoryUsageUpscaler) *q->gpuMemoryUsageUpscaler = {64ull * 1024ull * 1024ull, 0};
      break;
    }
    case FFX_API_QUERY_DESC_TYPE_UPSCALE_GET_RESOURCE_REQUIREMENTS: {
      auto *q = (ffxQueryDescUpscaleGetResourceRequirements *)it;
      q->required_resources = FFX_API_QUERY_RESOURCE_INPUT_COLOR | FFX_API_QUERY_RESOURCE_INPUT_DEPTH |
                              FFX_API_QUERY_RESOURCE_INPUT_MV;
      q->optional_resources = FFX_API_QUERY_RESOURCE_INPUT_EXPOSURE | FFX_API_QUERY_RESOURCE_INPUT_REACTIVEMASK |
                              FFX_API_QUERY_RESOURCE_INPUT_TRANSPARENCYCOMPOSITION;
      break;
    }
    case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE: {
      auto *q = (ffxQueryDescFrameGenerationGetGPUMemoryUsage *)it;
      if (q->gpuMemoryUsageFrameGeneration) *q->gpuMemoryUsageFrameGeneration = {64ull * 1024ull * 1024ull, 0};
      break;
    }
    case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE_V2: {
      auto *q = (ffxQueryDescFrameGenerationGetGPUMemoryUsageV2 *)it;
      if (q->gpuMemoryUsageFrameGeneration) *q->gpuMemoryUsageFrameGeneration = {64ull * 1024ull * 1024ull, 0};
      break;
    }
    case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_GPU_MEMORY_USAGE_DX12: {
      auto *q = (ffxQueryFrameGenerationSwapChainGetGPUMemoryUsageDX12 *)it;
      if (q->gpuMemoryUsageFrameGenerationSwapchain)
        *q->gpuMemoryUsageFrameGenerationSwapchain = {32ull * 1024ull * 1024ull, 0};
      break;
    }
    case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_GPU_MEMORY_USAGE_DX12_V2: {
      auto *q = (ffxQueryFrameGenerationSwapChainGetGPUMemoryUsageDX12V2 *)it;
      if (q->gpuMemoryUsageFrameGenerationSwapchain)
        *q->gpuMemoryUsageFrameGenerationSwapchain = {32ull * 1024ull * 1024ull, 0};
      break;
    }
    case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_INTERPOLATIONCOMMANDLIST_DX12: {
      auto *q = (ffxQueryDescFrameGenerationSwapChainInterpolationCommandListDX12 *)it;
      if (q->pOutCommandList) *q->pOutCommandList = nullptr;
      break;
    }
    case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_INTERPOLATIONTEXTURE_DX12: {
      auto *q = (ffxQueryDescFrameGenerationSwapChainInterpolationTextureDX12 *)it;
      if (q->pOutTexture) memset(q->pOutTexture, 0, sizeof(*q->pOutTexture));
      break;
    }
    default:
      if (!ctx) {
        std::lock_guard<std::mutex> g(g_lock);
        if (g_orig.ensure()) return g_orig.query(context, desc);
      }
      return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    }
  }
  return FFX_API_RETURN_OK;
}

extern "C" __declspec(dllexport) ffxReturnCode_t ffxDispatch(ffxContext *context,
                                                             const ffxDispatchDescHeader *desc) {
  if (!desc) return FFX_API_RETURN_ERROR_PARAMETER;
  if (is_orig_ctx(context)) {
    std::lock_guard<std::mutex> g(g_lock);
    return g_orig.ensure() ? g_orig.dispatch(context, desc) : FFX_API_RETURN_NO_PROVIDER;
  }

  FsrContext *ctx = lookup_own(context);
  if (!ctx) return FFX_API_RETURN_ERROR_PARAMETER;

  switch (desc->type) {
  case FFX_API_DISPATCH_DESC_TYPE_UPSCALE:
    return handle_upscale_dispatch(ctx, (const ffxDispatchDescUpscale *)desc);

  case FFX_API_DISPATCH_DESC_TYPE_UPSCALE_GENERATEREACTIVEMASK:
    return FFX_API_RETURN_OK;

  case FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE: {
    if (!ctx->fg_enabled) return FFX_API_RETURN_OK;
    const auto *p = (const ffxDispatchDescFrameGenerationPrepare *)desc;
    return submit_fg_frame(ctx, static_cast<ID3D12GraphicsCommandList *>(p->commandList),
                           static_cast<ID3D12Resource *>(p->depth.resource),
                           static_cast<ID3D12Resource *>(p->motionVectors.resource),
                           p->renderSize.width, p->renderSize.height,
                           p->jitterOffset.x, p->jitterOffset.y,
                           p->motionVectorScale.x, p->motionVectorScale.y,
                           p->frameTimeDelta, p->unused_reset,
                           p->cameraNear, p->cameraFar, p->cameraFovAngleVertical, p->frameID);
  }

  case FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2: {
    if (!ctx->fg_enabled) return FFX_API_RETURN_OK;
    const auto *p = (const ffxDispatchDescFrameGenerationPrepareV2 *)desc;
    return submit_fg_frame(ctx, static_cast<ID3D12GraphicsCommandList *>(p->commandList),
                           static_cast<ID3D12Resource *>(p->depth.resource),
                           static_cast<ID3D12Resource *>(p->motionVectors.resource),
                           p->renderSize.width, p->renderSize.height,
                           p->jitterOffset.x, p->jitterOffset.y,
                           p->motionVectorScale.x, p->motionVectorScale.y,
                           p->frameTimeDelta, p->reset,
                           p->cameraNear, p->cameraFar, p->cameraFovAngleVertical, p->frameID);
  }

  case FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION: {
    const auto *p = (const ffxDispatchDescFrameGeneration *)desc;
    auto *list = static_cast<ID3D12GraphicsCommandList *>(p->commandList);
    auto *src = static_cast<ID3D12Resource *>(p->presentColor.resource);
    if (list && src) {
      const uint32_t n = std::min(p->numGeneratedFrames, 4u);
      for (uint32_t i = 0; i < n; i++) {
        auto *dst = static_cast<ID3D12Resource *>(p->outputs[i].resource);
        if (dst) copy_whole(list, dst, src);
      }
      if (ctx->fg_enabled && ctx->fg_prepared_frame != p->frameID) {
        SrCache sr;
        {
          std::lock_guard<std::mutex> g(g_lock);
          sr = g_sr_cache;
        }
        if (sr.depth && sr.motion) {
          submit_fg_frame(ctx, list, sr.depth, sr.motion, sr.render_w, sr.render_h, sr.jitter_x, sr.jitter_y,
                          sr.mv_scale_x, sr.mv_scale_y, 0.0f, p->reset, sr.near_plane, sr.far_plane, sr.fov_y,
                          p->frameID);
        }
      }
    }
    return FFX_API_RETURN_OK;
  }

  case FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12:
    return FFX_API_RETURN_OK;

  default:
    return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
  }
}
