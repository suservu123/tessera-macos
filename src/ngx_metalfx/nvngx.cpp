#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "d3d12mtl_abi.h"

__CRT_UUID_DECL(ID3D12Device, 0x189819f1, 0x1db6, 0x4b57, 0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7)
__CRT_UUID_DECL(ID3D12Resource, 0x696442be, 0xa72e, 0x4059, 0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad)
#include "d3d12mtl_metalfx.h"

namespace {

typedef uint32_t Result;
constexpr Result kSuccess = 0x1, kFail = 0xBAD00000u, kFeatureNotSupported = kFail | 1, kFeatureNotFound = kFail | 4,
                 kInvalidParameter = kFail | 5;
enum : int { kFeatureSuperSampling = 1, kFeatureFrameGeneration = 11, kFeatureRayReconstruction = 13 };
enum : int { kPerfMaxPerf = 0, kPerfBalanced, kPerfMaxQuality, kPerfUltraPerformance, kPerfUltraQuality, kPerfDLAA };
enum : int {
  kFlagHDR = 1 << 0,
  kFlagMVLowRes = 1 << 1,
  kFlagMVJittered = 1 << 2,
  kFlagDepthInverted = 1 << 3,
  kFlagAutoExposure = 1 << 6,
};
enum : uint32_t { kSupportAdapterUnsupported = 4, kSupportNotImplemented = 16 };

struct Handle { unsigned int Id; };
struct FeatureRequirement { uint32_t FeatureSupported; unsigned int MinHWArchitecture; char MinOSVersion[255]; };
struct FeatureDiscoveryInfo { int SDKVersion; int FeatureID;   };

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
    if (const char *e = getenv("NGX_METALFX_LOG")) snprintf(path, sizeof(path), "%s", e);
    else if (const char *e = getenv("STEAMPLAY_LOG")) snprintf(path, sizeof(path), "%s%s.ngx", e[0] == '/' ? "Z:" : "", e);
    return path[0] ? fopen(path, "a") : nullptr;
  }();
  if (f) { fprintf(f, "ngx-metalfx: %s\n", b); fflush(f); }
  else fprintf(stderr, "ngx-metalfx: %s\n", b);
}

enum class Kind : uint8_t { ULL, F, D, UI, I, Ptr };
struct Value {
  Kind kind;
  union { unsigned long long ull; double d; long long i; void *p; };
};

const char *canonical(const char *n) {
  if (!n || n[0] != '#' || !n[1] || n[2]) return n;
  switch ((unsigned char)n[1]) {
  case 0x01: return "SuperSampling.Available";
  case 0x03: return "ImageSuperResolution.Available";
  case 0x0f: return "Scale";
  case 0x10: return "Width";
  case 0x11: return "Height";
  case 0x12: return "OutWidth";
  case 0x13: return "OutHeight";
  case 0x14: return "Sharpness";
  case 0x1e: return "Color";
  case 0x22: return "Output";
  case 0x25: return "Reset";
  case 0x27: return "MotionVectors";
  case 0x2c: return "MV.Scale.X";
  case 0x2d: return "MV.Scale.Y";
  case 0x30: return "SizeInBytes";
  case 0x35: return "CreationNodeMask";
  case 0x36: return "VisibilityNodeMask";
  case 0x38: return "MV.Offset.X";
  case 0x39: return "MV.Offset.Y";
  case 0x3d: return "Depth";
  case 0x3e: return "DLSSOptimalSettingsCallback";
  case 0x3f: return "PerfQualityValue";
  case 0x40: return "RTXValue";
  case 0x41: return "DLSSMode";
  case 0x44: return "Snippet.OptLevel";
  case 0x45: return "Snippet.IsDevBranch";
  default: return n;
  }
}

struct Params;
extern void *const kParamVtbl[];
std::atomic<bool> g_mfg_max_queried{false};
bool g_fg_seen_mfg_gt1 = false;

struct Params {
  void *const *vtbl = kParamVtbl;
  std::mutex lock;
  std::map<std::string, Value> values;

  void set(const char *name, Value v) {
    name = canonical(name);
    if (!name) return;
    std::lock_guard<std::mutex> g(lock);
    values[name] = v;
  }
  bool get(const char *name, Value *out) {
    name = canonical(name);
    if (!name) return false;
    if (strcmp(name, "DLSSG.MultiFrameCountMax") == 0) g_mfg_max_queried.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> g(lock);
    auto it = values.find(name);
    if (it == values.end()) return false;
    *out = it->second;
    return true;
  }
  template <typename T> Result get_num(const char *name, T *out) {
    Value v;
    if (!out || !get(name, &v)) return kInvalidParameter;
    switch (v.kind) {
    case Kind::ULL: *out = (T)v.ull; break;
    case Kind::UI: *out = (T)(unsigned int)v.ull; break;
    case Kind::I: *out = (T)v.i; break;
    case Kind::F: case Kind::D: *out = (T)v.d; break;
    case Kind::Ptr: *out = (T)(uintptr_t)v.p; break;
    }
    return kSuccess;
  }
  Result get_ptr(const char *name, void **out) {
    Value v;
    if (!out || !get(name, &v)) return kInvalidParameter;
    *out = v.kind == Kind::Ptr ? v.p : (void *)(uintptr_t)v.ull;
    return kSuccess;
  }
  void set_ull(const char *n, unsigned long long x) { Value v{Kind::ULL, {}}; v.ull = x; set(n, v); }
  void set_ui(const char *n, unsigned int x) { Value v{Kind::UI, {}}; v.ull = x; set(n, v); }
  void set_i(const char *n, int x) { Value v{Kind::I, {}}; v.i = x; set(n, v); }
  void set_f(const char *n, float x) { Value v{Kind::F, {}}; v.d = x; set(n, v); }
  void set_d(const char *n, double x) { Value v{Kind::D, {}}; v.d = x; set(n, v); }
  void set_p(const char *n, void *x) { Value v{Kind::Ptr, {}}; v.p = x; set(n, v); }
  unsigned ui(const char *n, unsigned dflt = 0) { unsigned x = dflt; return get_num(n, &x) == kSuccess ? x : dflt; }
  int i(const char *n, int dflt = 0) { int x = dflt; return get_num(n, &x) == kSuccess ? x : dflt; }
  float f(const char *n, float dflt = 0) { float x = dflt; return get_num(n, &x) == kSuccess ? x : dflt; }
  void *p(const char *n) { void *x = nullptr; get_ptr(n, &x); return x; }
};

bool trace() { static const bool t = getenv("NGX_METALFX_TRACE") != nullptr; return t; }
void trace_get(const char *how, const char *n, Result r) {
  static int count;
  if (trace() && count++ < 400) log("trace: %s(%s) -> %#x", how, n ? canonical(n) : "?", r);
}
void trace_set(const char *how, const char *n, double v) {
  static int count;
  if (trace() && count++ < 400) log("trace: %s(%s, %g)", how, n ? canonical(n) : "?", v);
}

void p_set_ull(Params *t, const char *n, unsigned long long v) { trace_set("v.SetULL", n, (double)v); t->set_ull(n, v); }
void p_set_f(Params *t, const char *n, float v) { trace_set("v.SetF", n, v); t->set_f(n, v); }
void p_set_d(Params *t, const char *n, double v) { trace_set("v.SetD", n, v); t->set_d(n, v); }
void p_set_ui(Params *t, const char *n, unsigned int v) { trace_set("v.SetUI", n, v); t->set_ui(n, v); }
void p_set_i(Params *t, const char *n, int v) { trace_set("v.SetI", n, v); t->set_i(n, v); }
void p_set_ptr(Params *t, const char *n, void *v) { trace_set("v.SetPtr", n, (double)(uintptr_t)v); t->set_p(n, v); }
Result p_get_ull(Params *t, const char *n, unsigned long long *v) { Result r = t->get_num(n, v); trace_get("v.GetULL", n, r); return r; }
Result p_get_f(Params *t, const char *n, float *v) { Result r = t->get_num(n, v); trace_get("v.GetF", n, r); return r; }
Result p_get_d(Params *t, const char *n, double *v) { Result r = t->get_num(n, v); trace_get("v.GetD", n, r); return r; }
Result p_get_ui(Params *t, const char *n, unsigned int *v) { Result r = t->get_num(n, v); trace_get("v.GetUI", n, r); return r; }
Result p_get_i(Params *t, const char *n, int *v) { Result r = t->get_num(n, v); trace_get("v.GetI", n, r); return r; }
Result p_get_ptr(Params *t, const char *n, void **v) { Result r = t->get_ptr(n, v); trace_get("v.GetPTR", n, r); return r; }
void p_reset(Params *t) { std::lock_guard<std::mutex> g(t->lock); t->values.clear(); }

void *const kParamVtbl[] = {
    (void *)p_set_ptr, (void *)p_set_ptr, (void *)p_set_ptr, (void *)p_set_i, (void *)p_set_ui, (void *)p_set_d,
    (void *)p_set_f,   (void *)p_set_ull,
    (void *)p_get_ptr, (void *)p_get_ptr, (void *)p_get_ptr, (void *)p_get_i, (void *)p_get_ui, (void *)p_get_d,
    (void *)p_get_f,   (void *)p_get_ull,
    (void *)p_reset,
};

float scale_for(int quality) {
  switch (quality) {
  case kPerfMaxPerf: return 0.5f;
  case kPerfBalanced: return 0.58f;
  case kPerfMaxQuality: return 0.6667f;
  case kPerfUltraPerformance: return 0.3333f;
  case kPerfUltraQuality: return 0.77f;
  case kPerfDLAA: return 1.0f;
  default: return 0.6667f;
  }
}

Result __cdecl optimal_settings(Params *p) {
  if (!p) return kInvalidParameter;
  unsigned w = p->ui("Width"), h = p->ui("Height");
  int q = p->i("PerfQualityValue", kPerfMaxQuality);
  if (!w || !h) return kInvalidParameter;
  float s = scale_for(q);

  if (const char *e = getenv("D3D12MTL_DLSS_SCALE")) { float o = (float)atof(e); if (o > 0.2f && o <= 1.0f) s = o; }
  unsigned ow = (unsigned)lroundf(w * s), oh = (unsigned)lroundf(h * s);
  p->set_ui("OutWidth", ow);
  p->set_ui("OutHeight", oh);
  p->set_ui("DLSS.Get.Dynamic.Max.Render.Width", w);
  p->set_ui("DLSS.Get.Dynamic.Max.Render.Height", h);
  p->set_ui("DLSS.Get.Dynamic.Min.Render.Width", (unsigned)lroundf(w * 0.3333f));
  p->set_ui("DLSS.Get.Dynamic.Min.Render.Height", (unsigned)lroundf(h * 0.3333f));
  p->set_f("Sharpness", 0.0f);
  p->set_f("Scale", s);
  p->set_f("SuperSampling.ScaleFactor", s);
  p->set_ui("SizeInBytes", 0);
  static int logged;
  if (logged++ < 12) log("optimal settings: %ux%u quality %d -> render %ux%u", w, h, q, ow, oh);
  return kSuccess;
}

struct PathListInfo { const wchar_t *const *Path; unsigned int Length; };
struct FeatureCommonInfo { PathListInfo PathListInfo; };

std::mutex &g_paths_lock = *new std::mutex;
std::vector<std::wstring> &g_feature_dirs = *new std::vector<std::wstring>;
bool g_paths_recorded = false;

void record_feature_paths(const void *feature_info) {
  std::lock_guard<std::mutex> g(g_paths_lock);
  if (!g_paths_recorded) {
    g_paths_recorded = true;
    wchar_t exe[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) > 0) {
      if (wchar_t *sep = wcsrchr(exe, L'\\')) {
        *sep = 0;
        g_feature_dirs.emplace_back(exe);
      }
    }
  }
  if (!feature_info) return;
  const auto *ci = static_cast<const FeatureCommonInfo *>(feature_info);
  if (!ci->PathListInfo.Path || ci->PathListInfo.Length == 0) return;
  const unsigned int n = ci->PathListInfo.Length > 64u ? 64u : ci->PathListInfo.Length;
  for (unsigned int i = 0; i < n; i++) {
    const wchar_t *p = ci->PathListInfo.Path[i];
    if (!p || !*p) continue;
    std::wstring dir(p);
    while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
    if (dir.empty()) continue;
    bool dup = false;
    for (const auto &e : g_feature_dirs)
      if (_wcsicmp(e.c_str(), dir.c_str()) == 0) { dup = true; break; }
    if (!dup) g_feature_dirs.push_back(std::move(dir));
  }
}

bool has_feature_library(const wchar_t *dll_name) {
  if (GetModuleHandleW(dll_name) != nullptr) return true;
  std::lock_guard<std::mutex> g(g_paths_lock);
  for (const auto &dir : g_feature_dirs) {
    std::wstring full = dir + L"\\" + dll_name;
    DWORD attr = GetFileAttributesW(full.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) return true;
  }
  return false;
}

bool dlss_rr_enabled() {
  if (const char *e = getenv("D3D12MTL_DLSS_RR")) return e[0] != '0';
  if (has_feature_library(L"nvngx_dlss.dll")) return has_feature_library(L"nvngx_dlssd.dll");
  return true;
}

bool dlssg_explore() {
  if (const char *e = getenv("D3D12MTL_DLSSG")) return e[0] != '0';
  if (has_feature_library(L"nvngx_dlss.dll"))
    return has_feature_library(L"nvngx_dlssg.dll") || has_feature_library(L"sl.dlss_g.dll");
  return true;
}
void dump_params(const char *what, Params *p) {
  std::lock_guard<std::mutex> g(p->lock);
  log("%s: %zu parameters", what, p->values.size());
  for (auto &kv : p->values) {
    const Value &v = kv.second;
    switch (v.kind) {
    case Kind::Ptr: log("  %s = ptr %p", kv.first.c_str(), v.p); break;
    case Kind::F: case Kind::D: log("  %s = %g", kv.first.c_str(), v.d); break;
    default: log("  %s = %lld (%#llx)", kv.first.c_str(), v.i, v.ull); break;
    }
  }
}

Result __cdecl get_stats(Params *p) {
  if (p) p->set_ull("SizeInBytes", 0);
  return kSuccess;
}

void populate(Params *p) {
  p->set_i("SuperSampling.Available", 1);
  p->set_i("SuperSampling.NeedsUpdatedDriver", 0);
  p->set_ui("SuperSampling.MinDriverVersionMajor", 0);
  p->set_ui("SuperSampling.MinDriverVersionMinor", 0);
  p->set_i("SuperSampling.FeatureInitResult", (int)kSuccess);

  p->set_i("SuperSamplingDenoising.Available", dlss_rr_enabled() ? 1 : 0);
  p->set_i("SuperSamplingDenoising.FeatureInitResult", dlss_rr_enabled() ? (int)kSuccess : (int)kFeatureNotSupported);
  if (dlss_rr_enabled()) {
    p->set_i("SuperSamplingDenoising.NeedsUpdatedDriver", 0);
    p->set_ui("SuperSamplingDenoising.MinDriverVersionMajor", 0);
    p->set_ui("SuperSamplingDenoising.MinDriverVersionMinor", 0);
    p->set_p("DLSSDOptimalSettingsCallback", (void *)optimal_settings);
  }
  p->set_i("FrameGeneration.Available", dlssg_explore() ? 1 : 0);
  if (dlssg_explore()) p->set_ui("DLSSG.MultiFrameCountMax", getenv("D3D12MTL_DLSSG_MAXFRAMES") ? (unsigned)atoi(getenv("D3D12MTL_DLSSG_MAXFRAMES")) : 2u);
  if (dlssg_explore()) {
    p->set_i("FrameGeneration.NeedsUpdatedDriver", 0);
    p->set_i("FrameGeneration.FeatureInitResult", (int)kSuccess);
    p->set_ui("FrameGeneration.MinDriverVersionMajor", 0);
    p->set_ui("FrameGeneration.MinDriverVersionMinor", 0);
  }
  p->set_i("FrameInterpolation.Available", 0);
  p->set_i("ImageSuperResolution.Available", 0);
  p->set_i("DeepDVC.Available", 0);
  p->set_i("Snippet.OptLevel", 0);
  p->set_i("Snippet.IsDevBranch", 0);
  p->set_p("DLSSOptimalSettingsCallback", (void *)optimal_settings);
  p->set_p("DLSSGetStatsCallback", (void *)get_stats);
}

struct Feature {
  unsigned w = 0, h = 0, out_w = 0, out_h = 0;
  int flags = 0, quality = 0;
  bool has_quality = false;
  int kind = kFeatureSuperSampling;
  uint64_t evaluations = 0;
};
std::mutex &g_lock = *new std::mutex;
std::map<unsigned, Feature> &g_features = *new std::map<unsigned, Feature>;
unsigned g_next_id = 1;
Params *g_global_params;

bool is_d3d12mtl(ID3D12GraphicsCommandList *list) {
  static const GUID probe = D3DMTL_METALFX_PROBE_INIT;
  uint32_t one = 1;
  return list->SetPrivateData(probe, sizeof(one), &one) == (HRESULT)D3DMTL_METALFX_PROBE_OK;
}

Result init(const char *how, ID3D12Device *device) {
  log("init (%s): device %p; DLSS Super Resolution is MetalFX", how, (void *)device);
  return kSuccess;
}

static D3D12_RESOURCE_DESC desc_of(ID3D12Resource *r) {
  D3D12_RESOURCE_DESC d;
#if defined(_MSC_VER) || !defined(_WIN32)
  d = r->GetDesc();
#else
  r->GetDesc(&d);
#endif
  return d;
}

struct SrInputs {
  ID3D12Resource *depth, *motion;
  float mv_scale_x, mv_scale_y;
  unsigned render_w, render_h, out_w, out_h;
  bool display_res_mv;
  uint64_t serial;
};
SrInputs g_sr = {};

const GUID kFgGuid = D3DMTL_METALFX_FG_GUID_INIT;
float mv_sx() { static const float v = getenv("D3D12MTL_DLSSG_MV_SX") ? (float)atof(getenv("D3D12MTL_DLSSG_MV_SX")) : 1.0f; return v; }
float mv_sy() { static const float v = getenv("D3D12MTL_DLSSG_MV_SY") ? (float)atof(getenv("D3D12MTL_DLSSG_MV_SY")) : 1.0f; return v; }
LARGE_INTEGER g_fg_last;
int g_fg_prev_index = 1 << 20;
uint64_t g_fg_real_seq = 0;
ID3D12Resource *g_fg_copies[2][3];

void copy_whole(ID3D12GraphicsCommandList *list, ID3D12Resource *dst, ID3D12Resource *src) {
  const D3D12_RESOURCE_DESC sd = desc_of(src), dd = desc_of(dst);
  if (dd.Width == sd.Width && dd.Height == sd.Height && dd.Format == sd.Format) {
    list->CopyResource(dst, src);
    return;
  }
  D3D12_TEXTURE_COPY_LOCATION d = {dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, s = {src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  D3D12_BOX box = {0, 0, 0, (UINT)std::min<UINT64>(dd.Width, sd.Width), std::min(dd.Height, sd.Height), 1};
  list->CopyTextureRegion(&d, 0, 0, 0, &s, &box);
}

ID3D12Resource *frame_copy(ID3D12GraphicsCommandList *list, ID3D12Resource *src, int set, int which) {
  ID3D12Resource *&dst = g_fg_copies[set][which];
  const D3D12_RESOURCE_DESC sd = desc_of(src);
  if (dst) {
    const D3D12_RESOURCE_DESC dd = desc_of(dst);
    if (dd.Width != sd.Width || dd.Height != sd.Height || dd.Format != sd.Format) { dst->Release(); dst = nullptr; }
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
    log("frame generation: copy %d/%d: %llux%u format %u (hr %#x)", set, which, (unsigned long long)sd.Width, sd.Height, (unsigned)sd.Format, (unsigned)hr);
    if (FAILED(hr)) { dst = nullptr; return src; }
  }
  list->CopyResource(dst, src);
  return dst;
}

Result evaluate_fg(ID3D12GraphicsCommandList *list, Params *p, uint64_t n) {
  auto *bb = (ID3D12Resource *)p->p("DLSSG.Backbuffer");
  auto *real = (ID3D12Resource *)p->p("DLSSG.OutputReal");
  auto *interp = (ID3D12Resource *)p->p("DLSSG.OutputInterpolated");
  auto *hudless = (ID3D12Resource *)p->p("DLSSG.HUDLess");
  auto *depth = (ID3D12Resource *)p->p("DLSSG.Depth");
  auto *mvec = (ID3D12Resource *)p->p("DLSSG.MVecs");
  Value mv_tmp;
  const bool has_mfg_param = p->get("DLSSG.MultiFrameCount", &mv_tmp);
  const int count = std::max(1, p->i("DLSSG.MultiFrameCount", 1)), index = p->i("DLSSG.MultiFrameIndex", 0);
  if (count >= 2) g_fg_seen_mfg_gt1 = true;
  bool game_has_mfg = g_fg_seen_mfg_gt1 || (has_mfg_param && g_mfg_max_queried.load(std::memory_order_acquire));
  if (const char *e = getenv("D3D12MTL_GAME_HAS_MFG"); e && *e) game_has_mfg = (e[0] != '0');
  const bool first = index <= g_fg_prev_index;
  g_fg_prev_index = index;

  if (!bb || (!first && !interp) || (first && !real && !interp)) {
    static int logged;
    if (logged++ < 5) log("frame generation: no back buffer or outputs (%p, %p, %p)", (void *)bb, (void *)real, (void *)interp);
    return kInvalidParameter;
  }
  { static int dumped; if (dumped++ < 3) dump_params("evaluate: DLSS frame generation", p); }
  if (!first) { copy_whole(list, interp, bb); return kSuccess; }
  if (real) copy_whole(list, real, bb);
  else copy_whole(list, interp, bb);
  if (!depth || !mvec) return kSuccess;

  LARGE_INTEGER now, freq;
  QueryPerformanceCounter(&now);
  QueryPerformanceFrequency(&freq);
  const float dt_ms = g_fg_last.QuadPart ? (float)((now.QuadPart - g_fg_last.QuadPart) * 1000.0 / (double)freq.QuadPart) : 0.0f;
  g_fg_last = now;

  d3dmtl_metalfx_fg_params fp = {};
  fp.version = D3DMTL_METALFX_VERSION;
  fp.flags = D3DMTL_MFX_FG_ENABLED | (count >= 2 ? D3DMTL_MFX_FG_SKIP_TWO | D3DMTL_MFX_FG_WANT_3X : D3DMTL_MFX_FG_SKIP_ONE) |
             (game_has_mfg ? D3DMTL_MFX_FG_GAME_HAS_MFG : 0u) |
             (p->i("DLSSG.Reset") ? D3DMTL_MFX_RESET : 0) | (p->i("DLSSG.DepthInverted") ? D3DMTL_MFX_DEPTH_REVERSED : 0);
  const int set = (int)(g_fg_real_seq++ & 1);
  fp.depth = frame_copy(list, depth, set, 0);
  fp.motion = frame_copy(list, mvec, set, 1);

  static const bool use_hudless = !(getenv("D3D12MTL_DLSSG_HUDLESS") && getenv("D3D12MTL_DLSSG_HUDLESS")[0] == '0');
  if (hudless && use_hudless) fp.hudless = frame_copy(list, hudless, set, 2);
  fp.render_w = p->ui("DLSSG.DepthSubrectWidth");
  fp.render_h = p->ui("DLSSG.DepthSubrectHeight");
  fp.jitter_x = p->f("DLSSG.JitterOffsetX", 0.0f);
  fp.jitter_y = p->f("DLSSG.JitterOffsetY", 0.0f);

  const float ksx = p->f("DLSSG.MvecScaleX", 1.0f), ksy = p->f("DLSSG.MvecScaleY", 1.0f);
  fp.mv_scale_x = (ksx == 0.0f ? 1.0f : ksx) * mv_sx();
  fp.mv_scale_y = (ksy == 0.0f ? 1.0f : ksy) * mv_sy();
  fp.frame_time_ms = dt_ms > 0 && dt_ms < 250 ? dt_ms : 0;

  fp.near_plane = 3.402823466e38f;
  fp.far_plane = 1.0f;
  fp.fov_y = p->f("DLSSG.CameraFOV", 1.0f);
  if (fp.fov_y > 6.3f) fp.fov_y *= 3.14159265f / 180.0f;
  if (const void *m = p->p("DLSSG.ClipToPrevClip")) memcpy(fp.clip_to_prev, m, sizeof(fp.clip_to_prev));
  const bool ok = list->SetPrivateData(kFgGuid, sizeof(fp), &fp) == S_OK;
  if (!ok) copy_whole(list, interp, bb);
  if (n < 2 || n % 600 == 0)
    log("frame generation (ANR at present): prepare %s: %d generated by the game, render %ux%u, mv scale %.1f %.1f, dt %.1f ms, fov %.3f",
        ok ? "ok" : "REFUSED", count, fp.render_w, fp.render_h, fp.mv_scale_x, fp.mv_scale_y, fp.frame_time_ms, fp.fov_y);
  return kSuccess;
}

Result evaluate(ID3D12GraphicsCommandList *list, const Handle *h, Params *p) {
  if (!list || !h || !p) return kInvalidParameter;
  Feature f;
  {
    std::lock_guard<std::mutex> g(g_lock);
    auto it = g_features.find(h->Id);
    if (it == g_features.end()) return kFeatureNotFound;
    f = it->second;
    it->second.evaluations++;
  }
  static int checked = -1;
  if (checked < 0) {
    checked = is_d3d12mtl(list) ? 1 : 0;
    log("evaluate: %s", checked ? "d3d12mtl found, upscaling with MetalFX" : "not running on d3d12mtl: no upscale");
  }
  if (!checked) return kFail;
  if (f.flags == -11) return evaluate_fg(list, p, f.evaluations);
  if (f.kind == kFeatureRayReconstruction) {
    auto res = [&](const char *a, const char *b = nullptr) {
      void *r = p->p(a);
      return static_cast<ID3D12Resource *>(!r && b ? p->p(b) : r);
    };
    d3dmtl_metalfx_denoise_params dp = {};
    dp.version = D3DMTL_METALFX_VERSION;
    dp.color = res("Color");
    dp.output = res("Output");
    dp.depth = res("Depth");
    dp.motion = res("MotionVectors");
    dp.diffuse_albedo = res("DiffuseAlbedo", "GBuffer.DiffuseAlbedo");
    dp.specular_albedo = res("SpecularAlbedo", "GBuffer.SpecularAlbedo");
    dp.normal = res("Normals", "GBuffer.Normals");
    dp.roughness = res("Roughness", "GBuffer.Roughness");
    dp.exposure = res("ExposureTexture");
    dp.reactive = res("DLSS.Input.Bias.Current.Color.Mask", "TransparencyMask");
    dp.specular_hit_distance = res("SpecularHitDistance", "GBuffer.SpecularHitDistance");
    dp.denoise_strength_mask = res("DenoiseStrengthMask", "DLSS.Denoise.Strength.Mask");
    dp.transparency_overlay = res("TransparencyLayer", "TransparencyOverlay");
    if (!dp.color || !dp.output || !dp.depth || !dp.motion || !dp.diffuse_albedo || !dp.specular_albedo || !dp.normal || !dp.roughness) {
      static int logged;
      if (logged++ < 5) log("ray reconstruction: missing input (color %p depth %p motion %p diffuse %p specular %p normal %p roughness %p output %p)",
                            (void *)dp.color, (void *)dp.depth, (void *)dp.motion, (void *)dp.diffuse_albedo, (void *)dp.specular_albedo,
                            (void *)dp.normal, (void *)dp.roughness, (void *)dp.output);
      return kInvalidParameter;
    }
    dp.render_w = p->ui("DLSS.Render.Subrect.Dimensions.Width", 0);
    dp.render_h = p->ui("DLSS.Render.Subrect.Dimensions.Height", 0);
    if (!dp.render_w || !dp.render_h) { dp.render_w = f.w; dp.render_h = f.h; }
    dp.out_w = f.out_w;
    dp.out_h = f.out_h;
    dp.jitter_x = p->f("Jitter.Offset.X");
    dp.jitter_y = p->f("Jitter.Offset.Y");
    dp.mv_scale_x = p->f("MV.Scale.X", 1.0f);
    dp.mv_scale_y = p->f("MV.Scale.Y", 1.0f);
    if (dp.mv_scale_x == 0.0f) dp.mv_scale_x = 1.0f;
    if (dp.mv_scale_y == 0.0f) dp.mv_scale_y = 1.0f;
    dp.pre_exposure = p->f("DLSS.Pre.Exposure", 1.0f);
    if (dp.pre_exposure == 0.0f) dp.pre_exposure = 1.0f;
    dp.flags = (p->i("Reset") ? D3DMTL_MFX_RESET : 0) | ((f.flags & kFlagDepthInverted) ? D3DMTL_MFX_DEPTH_REVERSED : 0) |
               ((f.flags & kFlagAutoExposure) || !dp.exposure ? D3DMTL_MFX_AUTO_EXPOSURE : 0);

    auto matrix = [&](const char *name, float *out) {
      const float *m = static_cast<const float *>(p->p(name));
      for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) out[c * 4 + r] = m ? m[r * 4 + c] : (r == c ? 1.0f : 0.0f);
    };
    matrix("WorldToViewMatrix", dp.world_to_view);
    matrix("ViewToClipMatrix", dp.view_to_clip);
    if (f.evaluations == 0) log("ray reconstruction: render %ux%u -> %ux%u", dp.render_w, dp.render_h, dp.out_w, dp.out_h);
    static const GUID record = D3DMTL_METALFX_DENOISE_GUID_INIT;
    return SUCCEEDED(list->SetPrivateData(record, sizeof(dp), &dp)) ? kSuccess : kFail;
  }

  d3dmtl_metalfx_params m = {};
  m.version = D3DMTL_METALFX_VERSION_2;
  m.color = static_cast<ID3D12Resource *>(p->p("Color"));
  m.output = static_cast<ID3D12Resource *>(p->p("Output"));
  m.depth = static_cast<ID3D12Resource *>(p->p("Depth"));
  m.motion = static_cast<ID3D12Resource *>(p->p("MotionVectors"));
  m.exposure = static_cast<ID3D12Resource *>(p->p("ExposureTexture"));
  m.reactive = static_cast<ID3D12Resource *>(p->p("DLSS.Input.Bias.Current.Color.Mask"));
  bool reactive_from_bias = m.reactive != nullptr;
  if (!m.reactive) m.reactive = static_cast<ID3D12Resource *>(p->p("TransparencyMask"));
  m.color_off_x = p->ui("DLSS.Input.Color.Subrect.Base.X", 0);
  m.color_off_y = p->ui("DLSS.Input.Color.Subrect.Base.Y", 0);
  m.depth_off_x = p->ui("DLSS.Input.Depth.Subrect.Base.X", 0);
  m.depth_off_y = p->ui("DLSS.Input.Depth.Subrect.Base.Y", 0);
  m.mv_off_x = p->ui("DLSS.Input.MV.Subrect.Base.X", 0);
  m.mv_off_y = p->ui("DLSS.Input.MV.Subrect.Base.Y", 0);
  if (reactive_from_bias) {
    m.reactive_off_x = p->ui("DLSS.Input.Bias.Current.Color.Subrect.Base.X", 0);
    m.reactive_off_y = p->ui("DLSS.Input.Bias.Current.Color.Subrect.Base.Y", 0);
  } else {
    m.reactive_off_x = p->ui("DLSS.Input.TransparencyMask.Subrect.Base.X", 0);
    m.reactive_off_y = p->ui("DLSS.Input.TransparencyMask.Subrect.Base.Y", 0);
  }
  m.out_off_x = p->ui("DLSS.Output.Subrect.Base.X", 0);
  m.out_off_y = p->ui("DLSS.Output.Subrect.Base.Y", 0);
  if (!m.color || !m.output || !m.depth || !m.motion) {
    log("evaluate: missing input (color %p output %p depth %p motion %p)", (void *)m.color, (void *)m.output,
        (void *)m.depth, (void *)m.motion);
    return kInvalidParameter;
  }
  m.render_w = p->ui("DLSS.Render.Subrect.Dimensions.Width", 0);
  m.render_h = p->ui("DLSS.Render.Subrect.Dimensions.Height", 0);
  if (!m.render_w || !m.render_h) { m.render_w = f.w; m.render_h = f.h; }
  m.out_w = f.out_w;
  m.out_h = f.out_h;
  m.jitter_x = p->f("Jitter.Offset.X");
  m.jitter_y = p->f("Jitter.Offset.Y");
  m.mv_scale_x = p->f("MV.Scale.X", 1.0f);
  m.mv_scale_y = p->f("MV.Scale.Y", 1.0f);
  if (m.mv_scale_x == 0.0f) m.mv_scale_x = 1.0f;
  if (m.mv_scale_y == 0.0f) m.mv_scale_y = 1.0f;

  static const float jsign = getenv("D3D12MTL_MFX_JITTER_SIGN") ? (float)atof(getenv("D3D12MTL_MFX_JITTER_SIGN")) : 1.0f;
  static const float msign = getenv("D3D12MTL_MFX_MV_SIGN") ? (float)atof(getenv("D3D12MTL_MFX_MV_SIGN")) : 1.0f;
  m.jitter_x *= jsign;
  m.jitter_y *= jsign;
  m.mv_scale_x *= msign;
  m.mv_scale_y *= msign;
  m.pre_exposure = p->f("DLSS.Pre.Exposure", 1.0f);
  if (m.pre_exposure == 0.0f) m.pre_exposure = 1.0f;
  uint32_t preset_flag = 0;
  if (f.has_quality) {
    preset_flag = (f.quality == kPerfMaxPerf || f.quality == kPerfUltraPerformance)
                      ? D3DMTL_MFX_PRESET_FSR412
                      : D3DMTL_MFX_PRESET_DLSS4;
  } else if (m.out_w > 0 && m.render_w > 0) {
    const float scale = (float)m.render_w / (float)m.out_w;
    preset_flag = (scale < 0.54f) ? D3DMTL_MFX_PRESET_FSR412 : D3DMTL_MFX_PRESET_DLSS4;
  }
  m.flags = (p->i("Reset") ? D3DMTL_MFX_RESET : 0) | ((f.flags & kFlagDepthInverted) ? D3DMTL_MFX_DEPTH_REVERSED : 0) |
            ((f.flags & kFlagAutoExposure) || !m.exposure ? D3DMTL_MFX_AUTO_EXPOSURE : 0) |
            ((f.flags & kFlagMVLowRes) ? 0 : D3DMTL_MFX_DISPLAY_RES_MV) |
            ((f.flags & kFlagMVJittered) ? D3DMTL_MFX_JITTERED_MV : 0) | preset_flag;
  if (f.evaluations == 0) {
    log("evaluate: render %ux%u -> %ux%u (%s), jitter %.3f %.3f, mv scale %.1f %.1f, pre-exposure %.3f, flags %#x, "
        "color base %u,%u, exposure %p, reset %d",
        m.render_w, m.render_h, m.out_w, m.out_h,
        (preset_flag == D3DMTL_MFX_PRESET_FSR412) ? "FSR 4.1.2" : "DLSS 4",
        m.jitter_x, m.jitter_y, m.mv_scale_x, m.mv_scale_y, m.pre_exposure,
        f.flags, p->ui("DLSS.Input.Color.Subrect.Base.X"), p->ui("DLSS.Input.Color.Subrect.Base.Y"),
        (void *)m.exposure, p->i("Reset"));
  }
  {
    std::lock_guard<std::mutex> g(g_lock);
    g_sr = {m.depth, m.motion, m.mv_scale_x, m.mv_scale_y, m.render_w, m.render_h, m.out_w, m.out_h,
            (m.flags & D3DMTL_MFX_DISPLAY_RES_MV) != 0, g_sr.serial + 1};
  }
  static const GUID record = D3DMTL_METALFX_GUID_INIT;
  return SUCCEEDED(list->SetPrivateData(record, sizeof(m), &m)) ? kSuccess : kFail;
}

}

#define NGX_EXPORT extern "C" __declspec(dllexport)

NGX_EXPORT Result NVSDK_NGX_D3D12_Init(unsigned long long app_id, const wchar_t *path, ID3D12Device *device,
                                       const void *feature_info, int sdk_version) {
  record_feature_paths(feature_info);
  return init("app id", device);
}
NGX_EXPORT Result NVSDK_NGX_D3D12_Init_Ext(unsigned long long app_id, const wchar_t *path, ID3D12Device *device,
                                           int sdk_version, const void *feature_info) {
  record_feature_paths(feature_info);
  return init("app id, ext", device);
}
NGX_EXPORT Result NVSDK_NGX_D3D12_Init_ProjectID(const char *project_id, int engine_type, const char *engine_version,
                                                 const wchar_t *path, ID3D12Device *device, int sdk_version,
                                                 const void *feature_info) {
  record_feature_paths(feature_info);
  log("init: project %s, engine type %d version %s", project_id ? project_id : "?", engine_type,
      engine_version ? engine_version : "?");
  return init("project id", device);
}
NGX_EXPORT Result NVSDK_NGX_D3D12_Init_with_ProjectID(const char *project_id, int engine_type, const char *engine_version,
                                                      const wchar_t *path, ID3D12Device *device, const void *params,
                                                      int sdk_version) {
  record_feature_paths(params);
  return init("with project id", device);
}
NGX_EXPORT Result NVSDK_NGX_D3D12_Shutdown(void) { log("shutdown"); return kSuccess; }
NGX_EXPORT Result NVSDK_NGX_D3D12_Shutdown1(ID3D12Device *device) { log("shutdown"); return kSuccess; }

NGX_EXPORT Result NVSDK_NGX_D3D12_GetParameters(Params **out) {
  if (!out) return kInvalidParameter;
  std::lock_guard<std::mutex> g(g_lock);
  if (!g_global_params) { g_global_params = new Params; populate(g_global_params); }
  *out = g_global_params;
  return kSuccess;
}
NGX_EXPORT Result NVSDK_NGX_D3D12_AllocateParameters(Params **out) {
  if (!out) return kInvalidParameter;
  *out = new Params;
  populate(*out);
  return kSuccess;
}
NGX_EXPORT Result NVSDK_NGX_D3D12_GetCapabilityParameters(Params **out) {
  if (!out) return kInvalidParameter;
  *out = new Params;
  populate(*out);
  static bool once;
  if (!once) { once = true; log("capability parameters: DLSS Super Resolution available"); }
  return kSuccess;
}
NGX_EXPORT Result NVSDK_NGX_D3D12_PopulateParameters_Impl(Params *p) {
  if (!p) return kInvalidParameter;
  populate(p);
  return kSuccess;
}
NGX_EXPORT Result NVSDK_NGX_D3D12_DestroyParameters(Params *p) {
  if (p && p != g_global_params) delete p;
  return kSuccess;
}

NGX_EXPORT Result NVSDK_NGX_D3D12_GetScratchBufferSize(int feature, const Params *p, size_t *out) {
  if (!out) return kInvalidParameter;
  *out = 0;
  return kSuccess;
}

NGX_EXPORT Result NVSDK_NGX_D3D12_GetFeatureRequirements(IUnknown *adapter, const FeatureDiscoveryInfo *info,
                                                         FeatureRequirement *out) {
  if (!info || !out) return kInvalidParameter;
  memset(out, 0, sizeof(*out));
  out->FeatureSupported = info->FeatureID == kFeatureSuperSampling || (info->FeatureID == kFeatureRayReconstruction && dlss_rr_enabled()) ||
                          (info->FeatureID == kFeatureFrameGeneration && dlssg_explore())
                              ? 0 : kSupportAdapterUnsupported;
  out->MinHWArchitecture = 0;
  snprintf(out->MinOSVersion, sizeof(out->MinOSVersion), "10.0.0");
  log("feature requirements: feature %d -> %s", info->FeatureID, out->FeatureSupported ? "unsupported" : "supported");
  return kSuccess;
}

NGX_EXPORT Result NVSDK_NGX_D3D12_CreateFeature(ID3D12GraphicsCommandList *list, int feature, Params *p, Handle **out) {
  if (!p || !out) return kInvalidParameter;
  if (feature == kFeatureFrameGeneration && dlssg_explore()) {
    dump_params("create: DLSS frame generation", p);
    Feature f;
    f.flags = -11;
    unsigned id;
    {
      std::lock_guard<std::mutex> g(g_lock);
      g_fg_prev_index = 1 << 20;
      id = g_next_id++;
      g_features[id] = f;
    }
    *out = new Handle{id};
    return kSuccess;
  }
  if (feature != kFeatureSuperSampling && !(feature == kFeatureRayReconstruction && dlss_rr_enabled())) {
    log("create: feature %d not provided", feature);
    return kFeatureNotSupported;
  }
  Feature f;
  f.kind = feature;
  f.w = p->ui("Width");
  f.h = p->ui("Height");
  f.out_w = p->ui("OutWidth");
  f.out_h = p->ui("OutHeight");
  f.flags = p->i("DLSS.Feature.Create.Flags");
  f.has_quality = (p->get_num("PerfQualityValue", &f.quality) == kSuccess);
  if (!f.w || !f.h || !f.out_w || !f.out_h) {
    log("create: bad sizes %ux%u -> %ux%u", f.w, f.h, f.out_w, f.out_h);
    return kInvalidParameter;
  }
  unsigned id;
  {
    std::lock_guard<std::mutex> g(g_lock);
    id = g_next_id++;
    g_features[id] = f;
  }
  *out = new Handle{id};
  log("create: DLSS #%u, render %ux%u -> %ux%u, quality %d, flags %#x (hdr %d, low-res mv %d, jittered mv %d, "
      "inverted depth %d, auto exposure %d)",
      id, f.w, f.h, f.out_w, f.out_h, f.quality, f.flags, !!(f.flags & kFlagHDR), !!(f.flags & kFlagMVLowRes),
      !!(f.flags & kFlagMVJittered), !!(f.flags & kFlagDepthInverted), !!(f.flags & kFlagAutoExposure));
  return kSuccess;
}

NGX_EXPORT Result NVSDK_NGX_D3D12_ReleaseFeature(Handle *h) {
  if (!h) return kInvalidParameter;
  {
    std::lock_guard<std::mutex> g(g_lock);
    auto it = g_features.find(h->Id);
    if (it != g_features.end() && it->second.flags == -11) g_fg_prev_index = 1 << 20;
    g_features.erase(h->Id);
  }
  log("release: DLSS #%u", h->Id);
  delete h;
  return kSuccess;
}

NGX_EXPORT Result NVSDK_NGX_D3D12_EvaluateFeature(ID3D12GraphicsCommandList *list, const Handle *h, Params *p,
                                                  void *progress) {
  return evaluate(list, h, p);
}
NGX_EXPORT Result NVSDK_NGX_D3D12_EvaluateFeature_C(ID3D12GraphicsCommandList *list, const Handle *h, Params *p,
                                                    void *progress) {
  return evaluate(list, h, p);
}

NGX_EXPORT Result NVSDK_NGX_D3D11_Init(unsigned long long app_id, const wchar_t *path, void *device,
                                       const void *feature_info, int sdk_version) {
  record_feature_paths(feature_info);
  log("d3d11 init: app id");
  return kSuccess;
}
NGX_EXPORT Result NVSDK_NGX_D3D11_Init_Ext(unsigned long long app_id, const wchar_t *path, void *device,
                                           int sdk_version, const void *feature_info) {
  record_feature_paths(feature_info);
  log("d3d11 init: ext");
  return kSuccess;
}
NGX_EXPORT Result NVSDK_NGX_D3D11_Init_ProjectID(const char *project_id, int engine_type, const char *engine_version,
                                                 const wchar_t *path, void *device, int sdk_version,
                                                 const void *feature_info) {
  record_feature_paths(feature_info);
  log("d3d11 init: project %s", project_id ? project_id : "?");
  return kSuccess;
}
NGX_EXPORT Result NVSDK_NGX_D3D11_Init_with_ProjectID(const char *project_id, int engine_type, const char *engine_version,
                                                      const wchar_t *path, void *device, const void *params,
                                                      int sdk_version) {
  record_feature_paths(params);
  log("d3d11 init: with project id");
  return kSuccess;
}
NGX_EXPORT Result NVSDK_NGX_D3D11_Shutdown(void) { log("d3d11 shutdown"); return kSuccess; }
NGX_EXPORT Result NVSDK_NGX_D3D11_Shutdown1(void *device) { log("d3d11 shutdown"); return kSuccess; }
NGX_EXPORT Result NVSDK_NGX_D3D11_GetParameters(Params **out) { return NVSDK_NGX_D3D12_GetParameters(out); }
NGX_EXPORT Result NVSDK_NGX_D3D11_AllocateParameters(Params **out) { return NVSDK_NGX_D3D12_AllocateParameters(out); }
NGX_EXPORT Result NVSDK_NGX_D3D11_GetCapabilityParameters(Params **out) { return NVSDK_NGX_D3D12_GetCapabilityParameters(out); }
NGX_EXPORT Result NVSDK_NGX_D3D11_PopulateParameters_Impl(Params *p) { return NVSDK_NGX_D3D12_PopulateParameters_Impl(p); }
NGX_EXPORT Result NVSDK_NGX_D3D11_DestroyParameters(Params *p) { return NVSDK_NGX_D3D12_DestroyParameters(p); }
NGX_EXPORT Result NVSDK_NGX_D3D11_GetScratchBufferSize(int feature, const Params *p, size_t *out) {
  return NVSDK_NGX_D3D12_GetScratchBufferSize(feature, p, out);
}
NGX_EXPORT Result NVSDK_NGX_D3D11_GetFeatureRequirements(IUnknown *adapter, const FeatureDiscoveryInfo *info,
                                                         FeatureRequirement *out) {
  if (!info || !out) return kInvalidParameter;
  memset(out, 0, sizeof(*out));
  out->FeatureSupported = kSupportNotImplemented;
  out->MinHWArchitecture = 0;
  snprintf(out->MinOSVersion, sizeof(out->MinOSVersion), "10.0.0");
  return kSuccess;
}
NGX_EXPORT Result NVSDK_NGX_D3D11_CreateFeature(void *context, int feature, Params *p, Handle **out) {
  (void)context; (void)feature; (void)p; (void)out;
  return kFeatureNotSupported;
}
NGX_EXPORT Result NVSDK_NGX_D3D11_ReleaseFeature(Handle *h) {
  return NVSDK_NGX_D3D12_ReleaseFeature(h);
}
NGX_EXPORT Result NVSDK_NGX_D3D11_EvaluateFeature(void *context, const Handle *h, Params *p, void *progress) {
  (void)context; (void)h; (void)p; (void)progress;
  return kFeatureNotSupported;
}
NGX_EXPORT Result NVSDK_NGX_D3D11_EvaluateFeature_C(void *context, const Handle *h, Params *p, void *progress) {
  (void)context; (void)h; (void)p; (void)progress;
  return kFeatureNotSupported;
}

NGX_EXPORT Result NVSDK_NGX_UpdateFeature(const void *app_id, int feature) { return kSuccess; }

NGX_EXPORT void NVSDK_NGX_Parameter_SetULL(Params *p, const char *n, unsigned long long v) { if (p) p->set_ull(n, v); }
NGX_EXPORT void NVSDK_NGX_Parameter_SetF(Params *p, const char *n, float v) { if (p) p->set_f(n, v); }
NGX_EXPORT void NVSDK_NGX_Parameter_SetD(Params *p, const char *n, double v) { if (p) p->set_d(n, v); }
NGX_EXPORT void NVSDK_NGX_Parameter_SetUI(Params *p, const char *n, unsigned int v) { if (p) p->set_ui(n, v); }
NGX_EXPORT void NVSDK_NGX_Parameter_SetI(Params *p, const char *n, int v) { if (p) p->set_i(n, v); }
NGX_EXPORT void NVSDK_NGX_Parameter_SetD3d11Resource(Params *p, const char *n, void *v) { if (p) p->set_p(n, v); }
NGX_EXPORT void NVSDK_NGX_Parameter_SetD3d12Resource(Params *p, const char *n, void *v) { if (p) p->set_p(n, v); }
NGX_EXPORT void NVSDK_NGX_Parameter_SetVoidPointer(Params *p, const char *n, void *v) { if (p) p->set_p(n, v); }
NGX_EXPORT Result NVSDK_NGX_Parameter_GetULL(Params *p, const char *n, unsigned long long *v) { Result r = p ? p->get_num(n, v) : kInvalidParameter; trace_get("c.GetULL", n, r); return r; }
NGX_EXPORT Result NVSDK_NGX_Parameter_GetF(Params *p, const char *n, float *v) { Result r = p ? p->get_num(n, v) : kInvalidParameter; trace_get("c.GetF", n, r); return r; }
NGX_EXPORT Result NVSDK_NGX_Parameter_GetD(Params *p, const char *n, double *v) { Result r = p ? p->get_num(n, v) : kInvalidParameter; trace_get("c.GetD", n, r); return r; }
NGX_EXPORT Result NVSDK_NGX_Parameter_GetUI(Params *p, const char *n, unsigned int *v) { Result r = p ? p->get_num(n, v) : kInvalidParameter; trace_get("c.GetUI", n, r); return r; }
NGX_EXPORT Result NVSDK_NGX_Parameter_GetI(Params *p, const char *n, int *v) { Result r = p ? p->get_num(n, v) : kInvalidParameter; trace_get("c.GetI", n, r); return r; }
NGX_EXPORT Result NVSDK_NGX_Parameter_GetD3d11Resource(Params *p, const char *n, void **v) { Result r = p ? p->get_ptr(n, v) : kInvalidParameter; trace_get("c.GetD3d11Resource", n, r); return r; }
NGX_EXPORT Result NVSDK_NGX_Parameter_GetD3d12Resource(Params *p, const char *n, void **v) { Result r = p ? p->get_ptr(n, v) : kInvalidParameter; trace_get("c.GetD3d12Resource", n, r); return r; }
NGX_EXPORT Result NVSDK_NGX_Parameter_GetVoidPointer(Params *p, const char *n, void **v) { Result r = p ? p->get_ptr(n, v) : kInvalidParameter; trace_get("c.GetVoidPointer", n, r); return r; }

NGX_EXPORT uint32_t NVSDK_NGX_GetAPIVersion(void) { return 0x15; }
NGX_EXPORT uint32_t NVSDK_NGX_GetSnippetVersion(void) { return 0x03070000; }
NGX_EXPORT uint32_t NVSDK_NGX_GetGPUArchitecture(void) { return 0x190; }

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) log("loaded");
  return TRUE;
}
