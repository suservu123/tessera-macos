// nvapi64.dll for dx12-metal: NVIDIA's NVAPI as far as games and NVIDIA Streamline need it, on
// the Mac GPU that d3d12-metal reports as NVIDIA (D3D12MTL_VENDOR_ID=0x10DE, the DLSS setting).
//
// Streamline (sl.interposer / sl.common, used for DLSS frame generation and Reflex) only turns
// its NVIDIA features on after NVAPI names the GPU: driver version, physical/logical GPU handles,
// the adapter LUID (it must match the DXGI adapter's) and the architecture. Reflex calls
// (sleep mode, latency markers) are accepted and do nothing. NVIDIA-specific D3D12 extensions
// (shader extension opcodes, raytracing caps, CUDA interop, ...) are reported as unsupported or
// not implemented, so games keep their standard D3D12 paths.
//
// The one export is nvapi_QueryInterface(id): NVAPI's static library looks every function up by
// a 32-bit id (the public table in NVIDIA's nvapi_interface.h, MIT). Unknown ids return null,
// which the static library turns into NVAPI_NO_IMPLEMENTATION. Each id is logged once to
// <STEAMPLAY_LOG>.nvapi (NVAPI_LOG=<path> to choose).
//
// D3D12MTL_NVAPI_ARCH (default 0x190, Ada) and D3D12MTL_NVAPI_DRIVER (default 57602, 576.02) set
// what is reported.
#include <windows.h>
#include <d3d12.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "../common/reflex_pacer.hpp"

namespace {

typedef int32_t NvAPI_Status;
typedef uint32_t NvU32;
typedef char NvAPI_ShortString[64];
constexpr NvAPI_Status NVAPI_OK = 0, NVAPI_ERROR = -1, NVAPI_INVALID_ARGUMENT = -5, NVAPI_NVIDIA_DEVICE_NOT_FOUND = -6,
                       NVAPI_END_ENUMERATION = -7, NVAPI_INCOMPATIBLE_STRUCT_VERSION = -9, NVAPI_INVALID_POINTER = -14,
                       NVAPI_EXPECTED_LOGICAL_GPU_HANDLE = -100, NVAPI_EXPECTED_PHYSICAL_GPU_HANDLE = -101,
                       NVAPI_INVALID_COMBINATION = -103, NVAPI_NOT_SUPPORTED = -104,
                       NVAPI_SETTING_NOT_FOUND = -160, NVAPI_PROFILE_NOT_FOUND = -163, NVAPI_EXECUTABLE_NOT_FOUND = -166;
constexpr NvU32 kMaxGpus = 64;

// The one GPU: fake handles, as NVAPI's are opaque.
void *const kPhysical = (void *)(uintptr_t)0x10de0001;
void *const kLogical = (void *)(uintptr_t)0x10de0101;

LUID adapter_luid() {
  static const LUID cached = []() -> LUID {
    struct D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME {
      WCHAR DeviceName[CCHDEVICENAME];
      UINT hAdapter;
      LUID AdapterLuid;
      UINT VidPnSourceId;
    };
    struct D3DKMT_CLOSEADAPTER { UINT hAdapter; };
    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    if (!gdi) gdi = LoadLibraryW(L"gdi32.dll");
    if (gdi) {
      using PFN_Open = LONG(WINAPI *)(D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME *);
      using PFN_Close = LONG(WINAPI *)(const D3DKMT_CLOSEADAPTER *);
      auto open_fn = reinterpret_cast<PFN_Open>(reinterpret_cast<void *>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromGdiDisplayName")));
      auto close_fn = reinterpret_cast<PFN_Close>(reinterpret_cast<void *>(GetProcAddress(gdi, "D3DKMTCloseAdapter")));
      if (open_fn) {
        WCHAR dev_name[CCHDEVICENAME] = L"\\\\.\\DISPLAY1";
        DISPLAY_DEVICEW dd = {};
        dd.cb = sizeof(dd);
        for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); i++) {
          if (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) {
            memcpy(dev_name, dd.DeviceName, sizeof(dev_name));
            break;
          }
        }
        D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME open = {};
        memcpy(open.DeviceName, dev_name, sizeof(dev_name));
        if (open_fn(&open) == 0 && (open.AdapterLuid.LowPart || open.AdapterLuid.HighPart)) {
          if (close_fn && open.hAdapter) {
            D3DKMT_CLOSEADAPTER cl = {open.hAdapter};
            close_fn(&cl);
          }
          return open.AdapterLuid;
        }
      }
    }
    return LUID{0x4d544c34, 0};
  }();
  return cached;
}

FILE *g_log;
void log(const char *fmt, ...) {
  static bool tried;
  if (!tried) {
    tried = true;
    char path[MAX_PATH + 8];
    DWORD n = GetEnvironmentVariableA("NVAPI_LOG", path, MAX_PATH);
    if (!n || n >= MAX_PATH) {
      n = GetEnvironmentVariableA("STEAMPLAY_LOG", path, MAX_PATH);
      if (n && n < MAX_PATH) {
        if (path[0] == '/') { // a Unix path: reach it through drive Z:
          memmove(path + 2, path, n + 1);
          path[0] = 'Z';
          path[1] = ':';
          n += 2;
        }
        strcat(path, ".nvapi");
      } else
        n = 0;
    }
    if (n) g_log = fopen(path, "a");
  }
  if (!g_log) return;
  va_list ap;
  va_start(ap, fmt);
  fputs("nvapi: ", g_log);
  vfprintf(g_log, fmt, ap);
  fputc('\n', g_log);
  fflush(g_log);
  va_end(ap);
}

NvU32 env_u32(const char *name, NvU32 def) {
  char v[32];
  DWORD n = GetEnvironmentVariableA(name, v, sizeof(v));
  return n && n < sizeof(v) ? (NvU32)strtoul(v, nullptr, 0) : def;
}
NvU32 arch() { return env_u32("D3D12MTL_NVAPI_ARCH", 0x190); }       // NV_GPU_ARCHITECTURE_AD100
NvU32 driver() {
  char v[32] = {};
  DWORD n = GetEnvironmentVariableA("D3D12MTL_NVAPI_DRIVER", v, sizeof(v));
  if (n && n < sizeof(v)) return (NvU32)strtoul(v, nullptr, 0);
  // Check Windows display class DriverVersion (e.g. "32.0.16.1714" -> 61714, "31.0.15.5222" -> 55222).
  wchar_t reg_ver[64] = {};
  DWORD sz = sizeof(reg_ver);
  static const wchar_t kClassKey[] = L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\0000";
  if (RegGetValueW(HKEY_LOCAL_MACHINE, kClassKey, L"DriverVersion", RRF_RT_REG_SZ, nullptr, reg_ver, &sz) == ERROR_SUCCESS) {
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (swscanf(reg_ver, L"%u.%u.%u.%u", &a, &b, &c, &d) == 4 && c >= 14 && c <= 19 && d < 10000) {
      return (NvU32)((c - 10) * 10000u + d);
    }
  }
  char nvext[8] = {};
  if (GetEnvironmentVariableA("MULLION_ENABLE_NVEXT", nvext, sizeof(nvext)) > 0) return 99999u;
  return 57602u; // 576.02 default for Streamline / DLSS
}
void branch(NvAPI_ShortString s) { snprintf(s, sizeof(NvAPI_ShortString), "r%u_%02u", driver() / 100, driver() % 100); }

bool struct_ok(const void *p, NvU32 min_size) {
  if (!p) return false;
  NvU32 v;
  memcpy(&v, p, 4);
  return (v & 0xffff) >= min_size && (v >> 16) >= 1;
}

// ---- general ----
bool is_blocked_process_or_vendor() {
  char exe[MAX_PATH] = {};
  if (GetModuleFileNameA(nullptr, exe, sizeof(exe)) > 0) {
    const char *base = strrchr(exe, '\\');
    base = base ? base + 1 : exe;
    if (_stricmp(base, "steam.exe") == 0 || _stricmp(base, "steamwebhelper.exe") == 0) return true;
  }
  char v[32] = {};
  DWORD n = GetEnvironmentVariableA("D3D12MTL_VENDOR_ID", v, sizeof(v));
  if (n && n < sizeof(v)) {
    unsigned long vid = strtoul(v, nullptr, 0);
    if (vid != 0 && vid != 0x10DEu) return true;
  }
  return false;
}

NvAPI_Status __cdecl Initialize() {
  static bool logged_init = false;
  if (is_blocked_process_or_vendor()) return NVAPI_NVIDIA_DEVICE_NOT_FOUND;
  if (!logged_init) {
    logged_init = true;
    log("initialized (architecture %#x, driver %u.%02u)", arch(), driver() / 100, driver() % 100);
  }
  return NVAPI_OK;
}
NvAPI_Status __cdecl Unload() { return NVAPI_OK; }
NvAPI_Status __cdecl GetErrorMessage(NvAPI_Status s, NvAPI_ShortString text) {
  if (!text) return NVAPI_INVALID_ARGUMENT;
  snprintf(text, sizeof(NvAPI_ShortString), "NVAPI status %d (dx12-metal)", (int)s);
  return NVAPI_OK;
}
NvAPI_Status __cdecl GetInterfaceVersionString(NvAPI_ShortString text) {
  if (!text) return NVAPI_INVALID_ARGUMENT;
  snprintf(text, sizeof(NvAPI_ShortString), "NVidia Complete Version 1.10 (dx12-metal)");
  return NVAPI_OK;
}
NvAPI_Status __cdecl SYS_GetDriverAndBranchVersion(NvU32 *version, NvAPI_ShortString build_branch) {
  if (!version || !build_branch) return NVAPI_INVALID_ARGUMENT;
  *version = driver();
  branch(build_branch);
  return NVAPI_OK;
}
struct DisplayDriverInfo { NvU32 version, driverVersion; NvAPI_ShortString szBuildBranch; NvU32 flags; NvAPI_ShortString szBuildBaseBranch; NvU32 reservedEx; };
NvAPI_Status __cdecl SYS_GetDisplayDriverInfo(DisplayDriverInfo *i) {
  if (!struct_ok(i, 8 + 64 + 4)) return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  const NvU32 size = i->version & 0xffff;
  memset((char *)i + 4, 0, size - 4);
  i->driverVersion = driver();
  branch(i->szBuildBranch);
  i->flags = 1; // bIsDCHDriver
  if (size >= sizeof(DisplayDriverInfo)) branch(i->szBuildBaseBranch);
  return NVAPI_OK;
}

struct DisplayDriverVersion {
  NvU32 version;
  NvU32 drvVersion;
  NvU32 bldChangeListNum;
  NvAPI_ShortString szBuildBranchString;
  NvAPI_ShortString szAdapterString;
};
NvAPI_Status __cdecl GetDisplayDriverVersion(void *, DisplayDriverVersion *v) {
  if (!v) return NVAPI_INVALID_POINTER;
  if (v->version != ((1u << 16) | (NvU32)sizeof(DisplayDriverVersion))) return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  v->drvVersion = driver();
  v->bldChangeListNum = 0;
  branch(v->szBuildBranchString);
  snprintf(v->szAdapterString, sizeof(NvAPI_ShortString), "Apple GPU (dx12-metal)");
  return NVAPI_OK;
}

// ---- GPUs ----
NvAPI_Status __cdecl EnumPhysicalGPUs(void *handles[kMaxGpus], NvU32 *count) {
  if (!handles || !count) return NVAPI_INVALID_ARGUMENT;
  handles[0] = kPhysical;
  *count = 1;
  return NVAPI_OK;
}
NvAPI_Status __cdecl EnumLogicalGPUs(void *handles[kMaxGpus], NvU32 *count) {
  if (!handles || !count) return NVAPI_INVALID_ARGUMENT;
  handles[0] = kLogical;
  *count = 1;
  return NVAPI_OK;
}
NvAPI_Status __cdecl GetLogicalGPUFromPhysicalGPU(void *physical, void **logical) {
  if (physical != kPhysical) return NVAPI_EXPECTED_PHYSICAL_GPU_HANDLE;
  if (!logical) return NVAPI_INVALID_ARGUMENT;
  *logical = kLogical;
  return NVAPI_OK;
}
NvAPI_Status __cdecl GetPhysicalGPUsFromLogicalGPU(void *logical, void *handles[kMaxGpus], NvU32 *count) {
  if (logical != kLogical) return NVAPI_EXPECTED_LOGICAL_GPU_HANDLE;
  if (!handles || !count) return NVAPI_INVALID_ARGUMENT;
  handles[0] = kPhysical;
  *count = 1;
  return NVAPI_OK;
}
struct LogicalGpuData { NvU32 version; void *pOSAdapterId; NvU32 physicalGpuCount; void *physicalGpuHandles[kMaxGpus]; NvU32 reserved[8]; };
NvAPI_Status __cdecl GPU_GetLogicalGpuInfo(void *logical, LogicalGpuData *d) {
  if (logical != kLogical) return NVAPI_EXPECTED_LOGICAL_GPU_HANDLE;
  if (!struct_ok(d, 24)) return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  const LUID luid = adapter_luid();
  if (d->pOSAdapterId) memcpy(d->pOSAdapterId, &luid, sizeof(LUID));
  d->physicalGpuCount = 1;
  d->physicalGpuHandles[0] = kPhysical;
  return NVAPI_OK;
}
NvAPI_Status __cdecl GPU_GetAdapterIdFromPhysicalGpu(void *physical, void *luid) {
  if (physical != kPhysical) return NVAPI_EXPECTED_PHYSICAL_GPU_HANDLE;
  if (!luid) return NVAPI_INVALID_ARGUMENT;
  const LUID cur = adapter_luid();
  memcpy(luid, &cur, sizeof(LUID));
  return NVAPI_OK;
}
struct ArchInfo { NvU32 version, architecture, implementation, revision; };
NvAPI_Status __cdecl GPU_GetArchInfo(void *physical, ArchInfo *a) {
  if (physical != kPhysical) return NVAPI_EXPECTED_PHYSICAL_GPU_HANDLE;
  if (!struct_ok(a, sizeof(ArchInfo))) return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  a->architecture = arch();
  a->implementation = 0x4; // AD104
  a->revision = 0xa1;      // NV_GPU_CHIP_REV_A01
  return NVAPI_OK;
}
NvAPI_Status __cdecl GPU_GetFullName(void *physical, NvAPI_ShortString name) {
  if (physical != kPhysical) return NVAPI_EXPECTED_PHYSICAL_GPU_HANDLE;
  if (!name) return NVAPI_INVALID_ARGUMENT;
  static const char *custom = [] {
    static char buf[sizeof(NvAPI_ShortString)] = {};
    DWORD n = GetEnvironmentVariableA("D3D12MTL_GPU_NAME", buf, sizeof(buf));
    return (n && n < sizeof(buf)) ? buf : "Apple GPU (dx12-metal)";
  }();
  snprintf(name, sizeof(NvAPI_ShortString), "%s", custom);
  return NVAPI_OK;
}
NvAPI_Status __cdecl GPU_GetPCIIdentifiers(void *physical, NvU32 *device, NvU32 *subsystem, NvU32 *revision, NvU32 *ext_device) {
  if (physical != kPhysical) return NVAPI_EXPECTED_PHYSICAL_GPU_HANDLE;
  if (!device || !subsystem || !revision || !ext_device) return NVAPI_INVALID_ARGUMENT;
  static const NvU32 dev_id = [] {
    char v[32] = {};
    DWORD n = GetEnvironmentVariableA("D3D12MTL_DEVICE_ID", v, sizeof(v));
    return (n && n < sizeof(v)) ? (NvU32)strtoul(v, nullptr, 0) : 0u;
  }();
  *device = ((dev_id & 0xffffu) << 16) | 0x10deu; // keeps NVIDIA vendor 0x10de (and 0x10de when dev_id == 0)
  *subsystem = 0;
  *revision = 0xa1;
  *ext_device = 0;
  return NVAPI_OK;
}
NvAPI_Status __cdecl GPU_GetGPUType(void *physical, NvU32 *type) {
  if (physical != kPhysical) return NVAPI_EXPECTED_PHYSICAL_GPU_HANDLE;
  if (!type) return NVAPI_INVALID_ARGUMENT;
  *type = 2; // NV_SYSTEM_TYPE_DGPU
  return NVAPI_OK;
}
NvAPI_Status __cdecl NotSupported() { return NVAPI_NOT_SUPPORTED; }

// ---- D3D: Reflex and extension queries ----
static bool g_low_latency;
static bool g_low_latency_boost;
static NvU32 g_min_interval_us;
static uint64_t g_last_sleep_us;
static SRWLOCK g_reflex_lock = SRWLOCK_INIT;
static d3d12mtl::ReflexPacer g_reflex_pacer;
static uint64_t g_seen_present_seq;
static uint64_t g_reflex_sleep_calls;
static thread_local uint64_t tl_present_start_us;

static bool query_d3d12_present_hold_us(uint32_t *out_hold_us, uint64_t *out_seq) {
  HMODULE mod = GetModuleHandleW(L"d3d12.dll");
  if (!mod) return false;
  auto fn = reinterpret_cast<uint32_t(WINAPI *)(uint64_t *)>(
      reinterpret_cast<void *>(GetProcAddress(mod, "d3d12mtl_get_present_hold_us")));
  if (!fn) return false;
  uint64_t seq = 0;
  const uint32_t hold = fn(&seq);
  if (seq == 0) return false;
  if (out_hold_us) *out_hold_us = hold;
  if (out_seq) *out_seq = seq;
  return true;
}

static bool reflex_auto_pace_enabled() {
  char buf[16] = {};
  DWORD n = GetEnvironmentVariableA("D3D12MTL_REFLEX_PACE", buf, sizeof(buf));
  return !(n > 0 && n < sizeof(buf) && buf[0] == '0');
}

static uint64_t qpc_us() {
  static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  return freq.QuadPart ? (uint64_t)((double)now.QuadPart * 1e6 / (double)freq.QuadPart) : 0;
}

struct LatencyFrameReport {
  uint64_t frameID;
  uint64_t inputSampleTime;
  uint64_t simStartTime;
  uint64_t simEndTime;
  uint64_t renderSubmitStartTime;
  uint64_t renderSubmitEndTime;
  uint64_t presentStartTime;
  uint64_t presentEndTime;
  uint64_t driverStartTime;
  uint64_t driverEndTime;
  uint64_t osRenderQueueStartTime;
  uint64_t osRenderQueueEndTime;
  uint64_t gpuRenderStartTime;
  uint64_t gpuRenderEndTime;
  uint32_t gpuActiveRenderTimeUs;
  uint32_t gpuFrameTimeUs;
  uint8_t rsvd[120];
};
static_assert(sizeof(LatencyFrameReport) == 240, "NV_LATENCY_RESULT_PARAMS frameReport ABI");
struct LatencyMarkerParams { NvU32 version; uint64_t frameID; uint32_t markerType; uint8_t rsvd[32]; };
static LatencyFrameReport g_reports[64];
static uint32_t g_report_head;

struct SleepModeParams { NvU32 version; uint8_t bLowLatencyMode, bLowLatencyBoost, bUseMarkersToOptimize; NvU32 minimumIntervalUs; };
static void notify_d3d12_reflex_latency(int max_frames) {
  HMODULE mod = GetModuleHandleW(L"d3d12.dll");
  if (!mod) return;
  auto fn = reinterpret_cast<void(WINAPI *)(int)>(reinterpret_cast<void *>(GetProcAddress(mod, "d3d12mtl_set_reflex_latency")));
  if (fn) fn(max_frames);
}
static void notify_d3d12_reflex_mode(int mode) {
  HMODULE mod = GetModuleHandleW(L"d3d12.dll");
  if (!mod) return;
  auto fn = reinterpret_cast<void(WINAPI *)(int)>(reinterpret_cast<void *>(GetProcAddress(mod, "d3d12mtl_set_reflex_mode")));
  if (fn) fn(mode);
}
static void notify_d3d12_reflex_sleep(uint32_t slept_us) {
  HMODULE mod = GetModuleHandleW(L"d3d12.dll");
  if (!mod) return;
  auto fn = reinterpret_cast<void(WINAPI *)(uint32_t)>(reinterpret_cast<void *>(GetProcAddress(mod, "d3d12mtl_note_reflex_sleep")));
  if (fn) fn(slept_us);
}
NvAPI_Status __cdecl D3D_SetSleepMode(void *dev, SleepModeParams *p) {
  if (!dev || !p) return NVAPI_INVALID_ARGUMENT;
  const bool on = !!p->bLowLatencyMode;
  const bool boost = on && !!p->bLowLatencyBoost;
  const int mode = on ? (boost ? 2 : 1) : 0;
  if (g_low_latency != on || g_low_latency_boost != boost || g_min_interval_us != p->minimumIntervalUs) {
    log("Reflex low latency %s (boost=%u minIntervalUs=%u)", on ? (boost ? "on+boost" : "on") : "off",
        (unsigned)boost, (unsigned)p->minimumIntervalUs);
  }
  g_low_latency = on;
  g_low_latency_boost = boost;
  g_min_interval_us = p->minimumIntervalUs;
  AcquireSRWLockExclusive(&g_reflex_lock);
  g_reflex_pacer.set_boost(boost);
  if (!on) g_reflex_pacer.reset(false);
  ReleaseSRWLockExclusive(&g_reflex_lock);
  // GAP-D-01: cross the PE -> Unix boundary via d3d12.dll export (SetEnvironmentVariableA alone stays in PEB).
  notify_d3d12_reflex_mode(mode);
  notify_d3d12_reflex_latency(on ? 1 : 0);
  SetEnvironmentVariableA("D3D12MTL_MAX_FRAME_LATENCY", on ? "1" : "0");
  return NVAPI_OK;
}
struct SleepStatusParams { NvU32 version; uint8_t bLowLatencyMode, bFsVrr, bCplVsyncOn, rsvd[126]; };
NvAPI_Status __cdecl D3D_GetSleepStatus(void *dev, SleepStatusParams *p) {
  if (!dev || !p) return NVAPI_INVALID_ARGUMENT;
  p->bLowLatencyMode = g_low_latency ? 1 : 0;
  p->bFsVrr = 0;
  p->bCplVsyncOn = 0;
  return NVAPI_OK;
}
NvAPI_Status __cdecl D3D_Sleep(void *dev) {
  if (!dev) return NVAPI_INVALID_ARGUMENT;
  const uint64_t now = qpc_us();
  uint64_t sleep_us = 0;
  uint64_t log_hold = 0, log_next = 0, log_resets = 0, log_backoffs = 0;
  bool should_log = false;

  if (g_low_latency) {
    // Pull authoritative pure Metal Present stall time from d3d12.dll even when the game omits PCL markers.
    uint32_t backend_hold = 0;
    uint64_t backend_seq = 0;
    const bool got_backend = query_d3d12_present_hold_us(&backend_hold, &backend_seq);

    uint64_t explicit_rem = 0;
    if (g_min_interval_us > 0 && g_last_sleep_us > 0) {
      const uint64_t target = g_last_sleep_us + (uint64_t)g_min_interval_us;
      if (now < target) explicit_rem = target - now;
    }

    AcquireSRWLockExclusive(&g_reflex_lock);
    if (got_backend && backend_seq > g_seen_present_seq) {
      g_seen_present_seq = backend_seq;
      g_reflex_pacer.on_present_complete(now, backend_hold);
    }
    sleep_us = reflex_auto_pace_enabled() ? g_reflex_pacer.plan_pre_input_sleep_us(explicit_rem) : explicit_rem;
    ReleaseSRWLockExclusive(&g_reflex_lock);

    uint64_t actual_slept = 0;
    if (sleep_us > 0) {
      const uint64_t target = now + sleep_us;
      // GAP-D-01: high-resolution waitable timer + <=200 us final trim (zero 1.5 ms busy-spin).
      static thread_local HANDLE tl_timer =
          CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
      if (tl_timer && sleep_us > 300) {
        LARGE_INTEGER due;
        due.QuadPart = -((LONGLONG)(sleep_us - 200) * 10LL);
        if (SetWaitableTimer(tl_timer, &due, 0, nullptr, nullptr, FALSE)) {
          WaitForSingleObject(tl_timer, 50);
        }
      } else if (sleep_us > 1500) {
        Sleep((DWORD)((sleep_us - 1000) / 1000));
      }
      while (qpc_us() < target) YieldProcessor();
      const uint64_t done = qpc_us();
      actual_slept = (done > now) ? (done - now) : sleep_us;
    }

    AcquireSRWLockExclusive(&g_reflex_lock);
    g_reflex_pacer.note_slept_before_input(actual_slept);
    if (++g_reflex_sleep_calls % 600 == 0 && (actual_slept > 0 || g_reflex_pacer.last_hold_us > 500)) {
      should_log = true;
      log_hold = g_reflex_pacer.last_hold_us;
      log_next = g_reflex_pacer.next_sleep_us;
      log_resets = g_reflex_pacer.resets;
      log_backoffs = g_reflex_pacer.backoffs;
      sleep_us = actual_slept;
    }
    ReleaseSRWLockExclusive(&g_reflex_lock);
    notify_d3d12_reflex_sleep((uint32_t)std::min<uint64_t>(actual_slept, 50000ull));
  }
  if (should_log) {
    log("Reflex latency pacing: %.2f ms slept before input, %.2f ms held in Present, %.2f ms next sleep (%llu resets, %llu backoffs)",
        sleep_us / 1000.0, log_hold / 1000.0, log_next / 1000.0,
        (unsigned long long)log_resets, (unsigned long long)log_backoffs);
  }
  g_last_sleep_us = qpc_us();
  return NVAPI_OK;
}
NvAPI_Status __cdecl D3D_SetLatencyMarker(void *dev, void *p) {
  if (!dev || !p) return NVAPI_INVALID_ARGUMENT;
  const auto *m = static_cast<const LatencyMarkerParams *>(p);
  const uint64_t t = qpc_us();
  LatencyFrameReport *rep = nullptr;
  for (int i = 0; i < 64; i++) {
    uint32_t idx = (g_report_head + 63u - (uint32_t)i) & 63u;
    if (g_reports[idx].frameID == m->frameID && m->frameID != 0) { rep = &g_reports[idx]; break; }
  }
  if (!rep) {
    rep = &g_reports[g_report_head & 63u];
    g_report_head = (g_report_head + 1u) & 63u;
    memset(rep, 0, sizeof(*rep));
    rep->frameID = m->frameID;
  }
  switch (m->markerType) {
  case 0: rep->simStartTime = t; break;          // SIMULATION_START
  case 1: rep->simEndTime = t; break;            // SIMULATION_END
  case 2: rep->renderSubmitStartTime = t; break; // RENDERSUBMIT_START
  case 3: rep->renderSubmitEndTime = t; break;   // RENDERSUBMIT_END
  case 4: // PRESENT_START
    rep->presentStartTime = t;
    tl_present_start_us = t;
    break;
  case 5: { // PRESENT_END
    rep->presentEndTime = t;
    uint32_t backend_hold = 0;
    uint64_t backend_seq = 0;
    const bool got_backend = query_d3d12_present_hold_us(&backend_hold, &backend_seq);
    if (got_backend) {
      rep->gpuRenderEndTime = t;
      rep->gpuActiveRenderTimeUs = backend_hold;
    }
    if (rep->simStartTime > 0 && t >= rep->simStartTime) {
      rep->gpuFrameTimeUs = (uint32_t)std::min<uint64_t>(t - rep->simStartTime, 1000000ull);
    }
    AcquireSRWLockExclusive(&g_reflex_lock);
    if (got_backend && backend_seq > g_seen_present_seq) {
      g_seen_present_seq = backend_seq;
      g_reflex_pacer.on_present_complete(t, backend_hold);
    } else if (!got_backend && tl_present_start_us > 0 && t >= tl_present_start_us) {
      const uint64_t raw = t - tl_present_start_us;
      const uint64_t hold = (raw > 200) ? (raw - 200) : 0;
      g_reflex_pacer.on_present_complete(t, hold);
    }
    ReleaseSRWLockExclusive(&g_reflex_lock);
    tl_present_start_us = 0;
    break;
  }
  case 6: rep->inputSampleTime = t; break;       // INPUT_SAMPLE
  default: break;
  }
  return NVAPI_OK;
}
NvAPI_Status __cdecl D3D_SetReflexSync(void *dev, void *p) { return dev && p ? NVAPI_OK : NVAPI_INVALID_ARGUMENT; }
NvAPI_Status __cdecl D3D_GetLatency(void *dev, void *p) {
  if (!dev || !p) return NVAPI_INVALID_ARGUMENT;
  NvU32 v = 0;
  memcpy(&v, p, 4);
  const size_t sz = v & 0xffffu;
  if (sz > 4) memset((char *)p + 4, 0, sz - 4);
  const size_t need = 8 + sizeof(g_reports);
  if (sz >= need) {
    // NV_LATENCY_RESULT_PARAMS: { NvU32 version; NvU32 pad; LatencyFrameReport frameReport[64]; }
    auto *dst = reinterpret_cast<LatencyFrameReport *>((char *)p + 8);
    for (uint32_t i = 0; i < 64; i++) {
      dst[i] = g_reports[(g_report_head + i) & 63u];
    }
  }
  return NVAPI_OK;
}
NvAPI_Status __cdecl D3D12_SetAsyncFrameMarker(void *queue, void *p) { return queue && p ? NVAPI_OK : NVAPI_INVALID_ARGUMENT; }
NvAPI_Status __cdecl D3D12_NotifyOutOfBandCommandQueue(void *queue, NvU32) { return queue ? NVAPI_OK : NVAPI_INVALID_ARGUMENT; }
// Streamline sl.dlss_g flipMetering.cpp (v2 = 0x20018): required for sl::DLSSGState::bDynamicFrameGenerationSupported.
// Without it, Cyberpunk 2077 omits "Dynamic" (index 0) from its MFG dropdown while still indexing the menu by
// numFramesToGenerate (1 = 2x), causing Graphics Settings to open on 3X and switch to 3x upon exiting the menu.
NvAPI_Status __cdecl D3D12_SetFlipConfig(void *queue, NvU32, void *params) {
  return queue && params ? NVAPI_OK : NVAPI_INVALID_ARGUMENT;
}
struct FlipMeteringCaps { NvU32 version, count, query_id, flags; };
NvAPI_Status __cdecl D3D12_QueryFlipMeteringCaps(FlipMeteringCaps *p) {
  if (!struct_ok(p, sizeof(FlipMeteringCaps))) return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  p->flags |= 1u;
  return NVAPI_OK;
}
NvAPI_Status __cdecl D3D12_IsNvShaderExtnOpCodeSupported(void *dev, NvU32 opcode, bool *supported) {
  if (!dev || !supported) return NVAPI_INVALID_ARGUMENT;
  *supported = false;
  static int n;
  if (n++ < 16) log("shader extension opcode %u: not supported", opcode);
  return NVAPI_OK;
}

// ---- Display / HDR (GAP-A-13) ----
void *const kDisplay = (void *)(uintptr_t)0x10de0201;
constexpr NvU32 kPrimaryDisplayId = 0x80000001u;

bool hdr_allowed() {
  char v[8] = {};
  DWORD n = GetEnvironmentVariableA("D3D12MTL_HDR", v, sizeof(v));
  return !(n && v[0] == '0');
}
NvAPI_Status __cdecl EnumNvidiaDisplayHandle(NvU32 thisEnum, void **pNvDispHandle) {
  if (!pNvDispHandle) return NVAPI_INVALID_ARGUMENT;
  if (thisEnum > 0) return NVAPI_END_ENUMERATION;
  *pNvDispHandle = kDisplay;
  return NVAPI_OK;
}
NvAPI_Status __cdecl GetAssociatedNvidiaDisplayName(void *hDisp, NvAPI_ShortString name) {
  if (!hDisp || !name) return NVAPI_INVALID_ARGUMENT;
  snprintf(name, sizeof(NvAPI_ShortString), "\\\\.\\DISPLAY1");
  return NVAPI_OK;
}
NvAPI_Status __cdecl DISP_GetGDIPrimaryDisplayId(NvU32 *displayId) {
  if (!displayId) return NVAPI_INVALID_ARGUMENT;
  *displayId = kPrimaryDisplayId;
  return NVAPI_OK;
}
NvAPI_Status __cdecl DISP_GetDisplayIdByDisplayName(const char *displayName, NvU32 *displayId) {
  if (!displayName || !displayId) return NVAPI_INVALID_ARGUMENT;
  *displayId = kPrimaryDisplayId;
  return NVAPI_OK;
}
// NV_HDR_CAPABILITIES_V2 (version + bitflags + static metadata mastering display + nits).
struct HdrCapabilities {
  NvU32 version;
  NvU32 flags; // bit 0: isST2084EotfSupported, bit 1: isTraditionalHdrGammaSupported, bit 2: isEdrSupported, ...
  uint16_t maxSwitchNits;
  uint16_t minSwitchNits;
  uint16_t displayPrimaryX[3];
  uint16_t displayPrimaryY[3];
  uint16_t whitePointX;
  uint16_t whitePointY;
  uint16_t maxMasteringLuminance;
  uint16_t minMasteringLuminance;
  uint16_t maxContentLightLevel;
  uint16_t maxFrameAverageLightLevel;
};
NvAPI_Status __cdecl Disp_GetHdrCapabilities(NvU32 displayId, void *pHdrCaps) {
  if (!pHdrCaps) return NVAPI_INVALID_ARGUMENT;
  NvU32 v = 0;
  memcpy(&v, pHdrCaps, 4);
  const NvU32 sz = v & 0xffffu;
  if (sz < 8 || (v >> 16) < 1) return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  memset((char *)pHdrCaps + 4, 0, sz - 4);
  if (hdr_allowed() && sz >= 8) {
    NvU32 flags = (1u << 0) | (1u << 2) | (1u << 4); // ST.2084 + EDR + driver-expand-default-gamut
    memcpy((char *)pHdrCaps + 4, &flags, 4);
    if (sz >= sizeof(HdrCapabilities)) {
      auto *hc = static_cast<HdrCapabilities *>(pHdrCaps);
      // DCI-P3 / Rec.709 primaries in 0.00002 units, 1000 nit peak / 0.005 nit min (50 * 0.0001).
      hc->displayPrimaryX[0] = 34000; hc->displayPrimaryY[0] = 16000;
      hc->displayPrimaryX[1] = 13250; hc->displayPrimaryY[1] = 34500;
      hc->displayPrimaryX[2] = 7500;  hc->displayPrimaryY[2] = 3000;
      hc->whitePointX = 15635;        hc->whitePointY = 16450;
      hc->maxMasteringLuminance = 1000;
      hc->minMasteringLuminance = 50;
      hc->maxContentLightLevel = 1000;
      hc->maxFrameAverageLightLevel = 400;
    }
  }
  return NVAPI_OK;
}
NvAPI_Status __cdecl Disp_HdrColorControl(NvU32 displayId, void *pHdrColorData) {
  if (!pHdrColorData) return NVAPI_INVALID_ARGUMENT;
  return NVAPI_OK;
}

// ---- DRS (Driver Settings) profile stubs (GAP-A-13) ----
void *const kDrsSession = (void *)(uintptr_t)0x10de0301;
void *const kDrsProfile = (void *)(uintptr_t)0x10de0302;
NvAPI_Status __cdecl DRS_CreateSession(void **hSession) {
  if (!hSession) return NVAPI_INVALID_ARGUMENT;
  *hSession = kDrsSession;
  return NVAPI_OK;
}
NvAPI_Status __cdecl DRS_DestroySession(void *hSession) { return hSession ? NVAPI_OK : NVAPI_INVALID_ARGUMENT; }
NvAPI_Status __cdecl DRS_LoadSettings(void *hSession) { return hSession ? NVAPI_OK : NVAPI_INVALID_ARGUMENT; }
NvAPI_Status __cdecl DRS_GetBaseProfile(void *hSession, void **hProfile) {
  if (!hSession || !hProfile) return NVAPI_INVALID_ARGUMENT;
  *hProfile = kDrsProfile;
  return NVAPI_OK;
}
NvAPI_Status __cdecl DRS_GetNumProfiles(void *hSession, NvU32 *numProfiles) {
  if (!hSession || !numProfiles) return NVAPI_INVALID_ARGUMENT;
  *numProfiles = 1;
  return NVAPI_OK;
}
NvAPI_Status __cdecl DRS_FindProfileByName(void *hSession, void *profileName, void **hProfile) {
  if (!hSession || !profileName || !hProfile) return NVAPI_INVALID_ARGUMENT;
  *hProfile = nullptr;
  return NVAPI_PROFILE_NOT_FOUND;
}
NvAPI_Status __cdecl DRS_FindApplicationByName(void *hSession, void *appName, void **hProfile, void *pApp) {
  if (!hSession || !appName || !hProfile) return NVAPI_INVALID_ARGUMENT;
  *hProfile = nullptr;
  return NVAPI_EXECUTABLE_NOT_FOUND;
}
NvAPI_Status __cdecl DRS_GetSetting(void *hSession, void *hProfile, NvU32 settingId, void *pSetting) {
  if (!hSession || !hProfile || !pSetting) return NVAPI_INVALID_ARGUMENT;
  return NVAPI_SETTING_NOT_FOUND;
}

// ---- D3D12 Raytracing Ex (forwards standard DXR 1.1 geometries to ID3D12Device5 / ID3D12GraphicsCommandList4) ----
struct NvRtGeometryDescExPrefix {
  uint32_t type;
  D3D12_RAYTRACING_GEOMETRY_FLAGS flags;
  union {
    D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC triangles;
    D3D12_RAYTRACING_GEOMETRY_AABBS_DESC aabbs;
    uint8_t pad[144];
  };
};
struct NvRtBuildInputsEx {
  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE type;
  uint32_t flags;
  NvU32 numDescs;
  D3D12_ELEMENTS_LAYOUT descsLayout;
  NvU32 geometryDescStrideInBytes;
  union {
    D3D12_GPU_VIRTUAL_ADDRESS instanceDescs;
    const void *pGeometryDescs;
    const NvRtGeometryDescExPrefix *const *ppGeometryDescs;
  };
};
struct NvRtBuildDescEx {
  D3D12_GPU_VIRTUAL_ADDRESS destAccelerationStructureData;
  NvRtBuildInputsEx inputs;
  D3D12_GPU_VIRTUAL_ADDRESS sourceAccelerationStructureData;
  D3D12_GPU_VIRTUAL_ADDRESS scratchAccelerationStructureData;
};
struct NvRtPrebuildParams {
  NvU32 version;
  const NvRtBuildInputsEx *pDesc;
  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO *pInfo;
};
struct NvRtBuildParams {
  NvU32 version;
  const NvRtBuildDescEx *pDesc;
  NvU32 numPostbuildInfoDescs;
  const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *pPostbuildInfoDescs;
};

constexpr uint32_t kNvRtExtendedBuildFlagsMask = (1u << 6) | (1u << 7) | (1u << 8) | (1u << 9);

static NvAPI_Status convert_rt_inputs(const NvRtBuildInputsEx &ex,
                                      D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS *out,
                                      std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> *geoms) {
  if (ex.flags & kNvRtExtendedBuildFlagsMask) return NVAPI_NOT_SUPPORTED;
  memset(out, 0, sizeof(*out));
  out->Type = ex.type;
  out->Flags = (D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS)ex.flags;
  out->NumDescs = ex.numDescs;
  if (ex.type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL) {
    out->DescsLayout = ex.descsLayout;
    out->InstanceDescs = ex.instanceDescs;
    return NVAPI_OK;
  }
  if (ex.type != D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL) return NVAPI_INVALID_ARGUMENT;
  geoms->resize(ex.numDescs);
  const size_t stride = ex.geometryDescStrideInBytes ? ex.geometryDescStrideInBytes : sizeof(NvRtGeometryDescExPrefix);
  for (NvU32 i = 0; i < ex.numDescs; i++) {
    const NvRtGeometryDescExPrefix *g = nullptr;
    if (ex.descsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY_OF_POINTERS) {
      if (!ex.ppGeometryDescs || !ex.ppGeometryDescs[i]) return NVAPI_INVALID_POINTER;
      g = ex.ppGeometryDescs[i];
    } else {
      if (!ex.pGeometryDescs) return NVAPI_INVALID_POINTER;
      g = reinterpret_cast<const NvRtGeometryDescExPrefix *>(static_cast<const char *>(ex.pGeometryDescs) + i * stride);
    }
    if (g->type >= 2u) return NVAPI_NOT_SUPPORTED; // OMM, DMM, Spheres, LSS
    D3D12_RAYTRACING_GEOMETRY_DESC &dst = (*geoms)[i];
    memset(&dst, 0, sizeof(dst));
    dst.Type = (D3D12_RAYTRACING_GEOMETRY_TYPE)g->type;
    dst.Flags = g->flags;
    if (g->type == D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES) dst.Triangles = g->triangles;
    else dst.AABBs = g->aabbs;
  }
  out->DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
  out->pGeometryDescs = geoms->empty() ? nullptr : geoms->data();
  return NVAPI_OK;
}

NvAPI_Status __cdecl D3D12_GetRaytracingCaps(void *dev, int type, void *data, size_t data_size) {
  if (!dev || !data) return NVAPI_INVALID_POINTER;
  if (type < 0 || type > 6 || data_size != sizeof(NvU32)) return NVAPI_INVALID_ARGUMENT;
  *static_cast<NvU32 *>(data) = 0; // CAP_NONE for all NVIDIA proprietary RT extensions
  return NVAPI_OK;
}

NvAPI_Status __cdecl D3D12_GetRaytracingAccelerationStructurePrebuildInfoEx(ID3D12Device5 *dev, NvRtPrebuildParams *params) {
  if (!dev || !params) return NVAPI_INVALID_ARGUMENT;
  if (params->version != ((1u << 16) | (NvU32)sizeof(NvRtPrebuildParams))) return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  if (!params->pDesc || !params->pInfo) return NVAPI_INVALID_POINTER;
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS std_in = {};
  std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geoms;
  NvAPI_Status st = convert_rt_inputs(*params->pDesc, &std_in, &geoms);
  if (st != NVAPI_OK) return st;
  dev->GetRaytracingAccelerationStructurePrebuildInfo(&std_in, params->pInfo);
  return NVAPI_OK;
}

NvAPI_Status __cdecl D3D12_BuildRaytracingAccelerationStructureEx(ID3D12GraphicsCommandList4 *list, const NvRtBuildParams *params) {
  if (!list || !params) return NVAPI_INVALID_ARGUMENT;
  if (params->version != ((1u << 16) | (NvU32)sizeof(NvRtBuildParams))) return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
  if (!params->pDesc) return NVAPI_INVALID_POINTER;
  if (params->numPostbuildInfoDescs > 0 && !params->pPostbuildInfoDescs) return NVAPI_INVALID_COMBINATION;
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS std_in = {};
  std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geoms;
  NvAPI_Status st = convert_rt_inputs(params->pDesc->inputs, &std_in, &geoms);
  if (st != NVAPI_OK) return st;
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC std_desc = {};
  std_desc.DestAccelerationStructureData = params->pDesc->destAccelerationStructureData;
  std_desc.Inputs = std_in;
  std_desc.SourceAccelerationStructureData = params->pDesc->sourceAccelerationStructureData;
  std_desc.ScratchAccelerationStructureData = params->pDesc->scratchAccelerationStructureData;
  list->BuildRaytracingAccelerationStructure(&std_desc, params->numPostbuildInfoDescs, params->pPostbuildInfoDescs);
  return NVAPI_OK;
}

struct Entry { NvU32 id; const char *name; void *fn; };
#define F(name, id, fn) {id, #name, (void *)(fn)}
const Entry kTable[] = {
    F(NvAPI_Initialize, 0x0150e828, Initialize),
    F(NvAPI_Unload, 0xd22bdd7e, Unload),
    F(NvAPI_GetErrorMessage, 0x6c2d048c, GetErrorMessage),
    F(NvAPI_GetInterfaceVersionString, 0x01053fa5, GetInterfaceVersionString),
    F(NvAPI_GetDisplayDriverVersion, 0xf951a4d1, GetDisplayDriverVersion),
    F(NvAPI_SYS_GetDriverAndBranchVersion, 0x2926aaad, SYS_GetDriverAndBranchVersion),
    F(NvAPI_SYS_GetDisplayDriverInfo, 0x721faceb, SYS_GetDisplayDriverInfo),
    F(NvAPI_EnumPhysicalGPUs, 0xe5ac921f, EnumPhysicalGPUs),
    F(NvAPI_EnumLogicalGPUs, 0x48b3ea59, EnumLogicalGPUs),
    F(NvAPI_GetLogicalGPUFromPhysicalGPU, 0xadd604d1, GetLogicalGPUFromPhysicalGPU),
    F(NvAPI_GetPhysicalGPUsFromLogicalGPU, 0xaea3fa32, GetPhysicalGPUsFromLogicalGPU),
    F(NvAPI_GPU_GetLogicalGpuInfo, 0x842b066e, GPU_GetLogicalGpuInfo),
    F(NvAPI_GPU_GetAdapterIdFromPhysicalGpu, 0x0ff07fde, GPU_GetAdapterIdFromPhysicalGpu),
    F(NvAPI_GPU_GetArchInfo, 0xd8265d24, GPU_GetArchInfo),
    F(NvAPI_GPU_GetFullName, 0xceee8e9f, GPU_GetFullName),
    F(NvAPI_GPU_GetPCIIdentifiers, 0x2ddfb66e, GPU_GetPCIIdentifiers),
    F(NvAPI_GPU_GetGPUType, 0xc33baeb1, GPU_GetGPUType),
    F(NvAPI_GPU_GetDynamicPstatesInfoEx, 0x60ded2ed, NotSupported),
    F(NvAPI_D3D_SetSleepMode, 0xac1ca9e0, D3D_SetSleepMode),
    F(NvAPI_D3D_GetSleepStatus, 0xaef96ca1, D3D_GetSleepStatus),
    F(NvAPI_D3D_Sleep, 0x852cd1d2, D3D_Sleep),
    F(NvAPI_D3D_SetLatencyMarker, 0xd9984c05, D3D_SetLatencyMarker),
    F(NvAPI_D3D_SetReflexSync, 0xb9f6faff, D3D_SetReflexSync),
    F(NvAPI_D3D_GetLatency, 0x1a587f9c, D3D_GetLatency),
    F(NvAPI_D3D12_SetAsyncFrameMarker, 0x13c98f73, D3D12_SetAsyncFrameMarker),
    F(NvAPI_D3D12_NotifyOutOfBandCommandQueue, 0x03d6e8cb, D3D12_NotifyOutOfBandCommandQueue),
    F(NvAPI_D3D12_SetFlipConfig, 0xf3148c42, D3D12_SetFlipConfig),
    F(NvAPI_D3D12_QueryFlipMeteringCaps, 0x6194b19d, D3D12_QueryFlipMeteringCaps),
    F(NvAPI_D3D12_IsNvShaderExtnOpCodeSupported, 0x3dfacec8, D3D12_IsNvShaderExtnOpCodeSupported),
    F(NvAPI_D3D12_SetNvShaderExtnSlotSpace, 0xac2dfeb5, NotSupported),
    F(NvAPI_D3D12_GetRaytracingCaps, 0x85a6c2a0, D3D12_GetRaytracingCaps),
    F(NvAPI_D3D12_GetRaytracingAccelerationStructurePrebuildInfoEx, 0x8d025b77, D3D12_GetRaytracingAccelerationStructurePrebuildInfoEx),
    F(NvAPI_D3D12_BuildRaytracingAccelerationStructureEx, 0xe24ead45, D3D12_BuildRaytracingAccelerationStructureEx),
    F(NvAPI_D3D12_GetGraphicsCapabilities, 0x01e87354, NotSupported),
    F(NvAPI_D3D_GetCurrentSLIState, 0x4b708b54, NotSupported),
    F(NvAPI_D3D_ImplicitSLIControl, 0x2aede111, NotSupported),
    F(NvAPI_EnumNvidiaDisplayHandle, 0x9abdd40d, EnumNvidiaDisplayHandle),
    F(NvAPI_GetAssociatedNvidiaDisplayName, 0x22a78b05, GetAssociatedNvidiaDisplayName),
    F(NvAPI_DISP_GetGDIPrimaryDisplayId, 0x1e9d8a31, DISP_GetGDIPrimaryDisplayId),
    F(NvAPI_DISP_GetDisplayIdByDisplayName, 0xae457190, DISP_GetDisplayIdByDisplayName),
    F(NvAPI_Disp_GetHdrCapabilities, 0x84f2a8df, Disp_GetHdrCapabilities),
    F(NvAPI_Disp_HdrColorControl, 0x351da224, Disp_HdrColorControl),
    F(NvAPI_DRS_CreateSession, 0x0694d52e, DRS_CreateSession),
    F(NvAPI_DRS_DestroySession, 0xdad9cff8, DRS_DestroySession),
    F(NvAPI_DRS_LoadSettings, 0x375dbd6b, DRS_LoadSettings),
    F(NvAPI_DRS_GetBaseProfile, 0xda8466a0, DRS_GetBaseProfile),
    F(NvAPI_DRS_GetNumProfiles, 0x1dae4fbc, DRS_GetNumProfiles),
    F(NvAPI_DRS_FindProfileByName, 0x7e4a9a0b, DRS_FindProfileByName),
    F(NvAPI_DRS_FindApplicationByName, 0xeee566b2, DRS_FindApplicationByName),
    F(NvAPI_DRS_GetSetting, 0x73bf8338, DRS_GetSetting),
};
#undef F

} // namespace

extern "C" __declspec(dllexport) void *__cdecl nvapi_QueryInterface(NvU32 id) {
  const Entry *e = nullptr;
  for (const Entry &x : kTable)
    if (x.id == id) { e = &x; break; }
  // Log each id once
  static NvU32 seen[256];
  static int nseen;
  bool first = true;
  for (int i = 0; i < nseen; i++)
    if (seen[i] == id) { first = false; break; }
  if (first && nseen < 256) {
    seen[nseen++] = id;
    if (e) log("%s", e->name);
    else log("%#010x: not implemented", id);
  }
  return e ? e->fn : nullptr;
}

extern "C" BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    char nvext[8] = {};
    DWORD n = GetEnvironmentVariableA("MULLION_ENABLE_NVEXT", nvext, sizeof(nvext));
    if (n > 0 && n < sizeof(nvext) && nvext[0] == '0') return FALSE;
    // MUL-02: never call fopen()/log() under the Win32 Loader Lock in DllMain.
    DisableThreadLibraryCalls(instance);
  }
  return TRUE;
}
