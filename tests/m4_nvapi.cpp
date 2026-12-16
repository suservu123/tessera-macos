#include "test_common.hpp"

#include <dxgi1_6.h>

#include <cstring>

typedef void *(__cdecl *PFN_QueryInterface)(unsigned);
typedef int(__cdecl *PFN_V)();
typedef int(__cdecl *PFN_DriverVersion)(unsigned *, char[64]);
typedef int(__cdecl *PFN_Enum)(void *[64], unsigned *);
typedef int(__cdecl *PFN_LogicalFromPhysical)(void *, void **);
struct LogicalGpuData { unsigned version; void *pOSAdapterId; unsigned physicalGpuCount; void *physicalGpuHandles[64]; unsigned reserved[8]; };
typedef int(__cdecl *PFN_LogicalInfo)(void *, LogicalGpuData *);
struct ArchInfo { unsigned version, architecture, implementation, revision; };
typedef int(__cdecl *PFN_Arch)(void *, ArchInfo *);
typedef int(__cdecl *PFN_AdapterId)(void *, LUID *);
struct SleepMode { unsigned version; unsigned char bLowLatencyMode, bLowLatencyBoost, bUseMarkersToOptimize; unsigned minimumIntervalUs; };
struct SleepStatus { unsigned version; unsigned char bLowLatencyMode, bFsVrr, bCplVsyncOn, rsvd[126]; };
typedef int(__cdecl *PFN_SetSleep)(IUnknown *, SleepMode *);
typedef int(__cdecl *PFN_GetSleep)(IUnknown *, SleepStatus *);
typedef int(__cdecl *PFN_Sleep)(IUnknown *);
struct LatencyMarker { unsigned version; unsigned long long frameID; unsigned markerType; unsigned char rsvd[32]; };
struct LatencyFrameReport { unsigned long long frameID, inputSample, simStart, simEnd, rsubStart, rsubEnd, presStart, presEnd; unsigned char rest[176]; };
struct LatencyResult { unsigned version; unsigned pad; LatencyFrameReport reports[64]; };
typedef int(__cdecl *PFN_SetMarker)(IUnknown *, LatencyMarker *);
typedef int(__cdecl *PFN_GetLatency)(IUnknown *, LatencyResult *);
typedef int(__cdecl *PFN_ExtnOp)(IUnknown *, unsigned, bool *);
typedef int(__cdecl *PFN_SetFlipConfig)(void *, unsigned, void *);
struct FlipMeteringCaps { unsigned version, count, query_id, flags; unsigned char pad[0x110]; };
typedef int(__cdecl *PFN_QueryFlipCaps)(FlipMeteringCaps *);
struct KmtAdapterInfo { UINT hAdapter; LUID AdapterLuid; ULONG NumOfSources; BOOL bPrecise; };
struct KmtEnumAdapters2 { ULONG NumAdapters; KmtAdapterInfo *pAdapters; };
struct KmtQuery { UINT hAdapter; UINT Type; void *pData; UINT size; };

int main() {
  SetEnvironmentVariableA("D3D12MTL_VENDOR_ID", "0x10DE");
  SetEnvironmentVariableA("D3D12MTL_NGX_SIGNED_FILE", "test");

  IDXGIFactory1 *factory = nullptr;
  HR(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory));
  IDXGIAdapter1 *adapter = nullptr;
  HR(factory->EnumAdapters1(0, &adapter));
  DXGI_ADAPTER_DESC1 ad = {};
  HR(adapter->GetDesc1(&ad));
  CHECK(ad.VendorId == 0x10de, "DXGI adapter reported as NVIDIA (vendor %#x)", ad.VendorId);

  wchar_t path[MAX_PATH];
  GetModuleFileNameW(nullptr, path, MAX_PATH);
  wcscpy(wcsrchr(path, L'\\') + 1, L"nvapi64.dll");
  HMODULE nv = LoadLibraryW(path);
  CHECK(nv != nullptr, "nvapi64.dll loads");
  if (!nv) return finish("m4_nvapi");
  auto qi = (PFN_QueryInterface)(void *)GetProcAddress(nv, "nvapi_QueryInterface");
  CHECK(qi != nullptr, "nvapi_QueryInterface exported");
  if (!qi) return finish("m4_nvapi");

  CHECK(((PFN_V)qi(0x0150e828))() == 0, "NvAPI_Initialize");
  unsigned ver = 0;
  char branch[64] = {};
  CHECK(((PFN_DriverVersion)qi(0x2926aaad))(&ver, branch) == 0 && ver >= 53000, "driver %u.%02u (%s)", ver / 100, ver % 100, branch);
  void *phys[64] = {}, *logical = nullptr;
  unsigned n = 0;
  CHECK(((PFN_Enum)qi(0xe5ac921f))(phys, &n) == 0 && n == 1 && phys[0], "one physical GPU");
  CHECK(((PFN_LogicalFromPhysical)qi(0xadd604d1))(phys[0], &logical) == 0 && logical, "its logical GPU");
  LUID luid = {}, luid2 = {};
  LogicalGpuData ld = {};
  ld.version = sizeof(ld) | (1 << 16);
  ld.pOSAdapterId = &luid;
  CHECK(((PFN_LogicalInfo)qi(0x842b066e))(logical, &ld) == 0 && ld.physicalGpuCount == 1, "logical GPU info");
  CHECK(luid.LowPart == ad.AdapterLuid.LowPart && luid.HighPart == ad.AdapterLuid.HighPart,
        "NVAPI LUID %08lx:%08lx is the DXGI adapter's %08lx:%08lx", luid.HighPart, luid.LowPart, ad.AdapterLuid.HighPart, ad.AdapterLuid.LowPart);
  CHECK(((PFN_AdapterId)qi(0x0ff07fde))(phys[0], &luid2) == 0 && !memcmp(&luid, &luid2, sizeof(LUID)), "adapter id from the physical GPU");
  ArchInfo ai = {};
  ai.version = sizeof(ai) | (2 << 16);
  CHECK(((PFN_Arch)qi(0xd8265d24))(phys[0], &ai) == 0 && ai.architecture >= 0x190, "architecture %#x (Ada or later)", ai.architecture);

  ID3D12Device *dev = nullptr;
  HR(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), (void **)&dev));
  SleepMode sm = {};
  sm.version = sizeof(sm) | (1 << 16);
  sm.bLowLatencyMode = 1;
  sm.minimumIntervalUs = 2000;
  SleepStatus ss = {};
  ss.version = sizeof(ss) | (1 << 16);
  auto set_marker = (PFN_SetMarker)qi(0xd9984c05);
  auto get_latency = (PFN_GetLatency)qi(0x1a587f9c);
  CHECK(((PFN_SetSleep)qi(0xac1ca9e0))(dev, &sm) == 0 && ((PFN_GetSleep)qi(0xaef96ca1))(dev, &ss) == 0 && ss.bLowLatencyMode == 1 &&
            ((PFN_Sleep)qi(0x852cd1d2))(dev) == 0 && ((PFN_Sleep)qi(0x852cd1d2))(dev) == 0,
        "Reflex: sleep mode set, read back, paced sleep");
  if (set_marker && get_latency) {
    LatencyMarker m0 = {sizeof(m0) | (1 << 16), 42, 0, {}};
    LatencyMarker m1 = {sizeof(m1) | (1 << 16), 42, 1, {}};
    LatencyResult lr = {};
    lr.version = (unsigned)(sizeof(lr) | (1u << 16));
    CHECK(set_marker(dev, &m0) == 0 && set_marker(dev, &m1) == 0 && get_latency(dev, &lr) == 0 &&
          lr.reports[63].frameID == 42 && lr.reports[63].simStart > 0 && lr.reports[63].simEnd >= lr.reports[63].simStart,
          "Reflex latency markers recorded & returned (frameID=%llu simStart=%llu)",
          lr.reports[63].frameID, lr.reports[63].simStart);

    SleepMode sm_auto = {};
    sm_auto.version = sizeof(sm_auto) | (1 << 16);
    sm_auto.bLowLatencyMode = 1;
    sm_auto.bUseMarkersToOptimize = 1;
    sm_auto.minimumIntervalUs = 0;
    auto fn_set_sleep = (PFN_SetSleep)qi(0xac1ca9e0);
    auto fn_sleep = (PFN_Sleep)qi(0x852cd1d2);
    CHECK(fn_set_sleep(dev, &sm_auto) == 0, "Reflex auto low-latency mode (minIntervalUs=0)");
    LARGE_INTEGER qf, qt0, qt1;
    QueryPerformanceFrequency(&qf);
    double last_slept_ms = 0.0;
    for (unsigned fid = 100; fid < 108; ++fid) {
      QueryPerformanceCounter(&qt0);
      fn_sleep(dev);
      QueryPerformanceCounter(&qt1);
      last_slept_ms = (double)(qt1.QuadPart - qt0.QuadPart) * 1000.0 / (double)qf.QuadPart;

      LatencyMarker mp0 = {sizeof(mp0) | (1 << 16), fid, 4  , {}};
      LatencyMarker mp1 = {sizeof(mp1) | (1 << 16), fid, 5  , {}};
      set_marker(dev, &mp0);
      const double rem_hold_ms = (3.2 > last_slept_ms) ? (3.2 - last_slept_ms) : 0.2;
      if (rem_hold_ms >= 1.0) Sleep((DWORD)rem_hold_ms);
      set_marker(dev, &mp1);
    }
    CHECK(last_slept_ms >= 0.8 && last_slept_ms <= 4.5,
          "Reflex 32-min Present-hold pacer shifted stall before input (slept %.2f ms with minIntervalUs=0)",
          last_slept_ms);
  }
  bool sup = true;
  CHECK(((PFN_ExtnOp)qi(0x3dfacec8))(dev, 20, &sup) == 0 && !sup, "NVIDIA shader extension opcodes: not supported");
  auto set_flip = (PFN_SetFlipConfig)qi(0xf3148c42);
  auto query_flip = (PFN_QueryFlipCaps)qi(0x6194b19d);
  unsigned flip_cfg[6] = {0x20018, 0, 0, 0, 0, 0};
  FlipMeteringCaps fc = {};
  fc.version = 0x10120;
  fc.count = 1;
  fc.query_id = 0x343dcf;
  CHECK(set_flip && set_flip(dev, 0, flip_cfg) == 0 && query_flip && query_flip(&fc) == 0 && (fc.flags & 1) == 1,
        "Flip Metering V2 caps supported (flags %#x)", fc.flags);
  CHECK(qi(0x12345678) == nullptr, "unknown function: null");

  {
    typedef int(__cdecl *PFN_GetDispId)(unsigned *);
    typedef int(__cdecl *PFN_GetHdr)(unsigned, void *);
    typedef int(__cdecl *PFN_DrsCreate)(void **);
    typedef int(__cdecl *PFN_DrsSess)(void *);
    typedef int(__cdecl *PFN_DrsBase)(void *, void **);
    auto get_disp = (PFN_GetDispId)qi(0x1e9d8a31);
    auto get_hdr = (PFN_GetHdr)qi(0x84f2a8df);
    auto drs_new = (PFN_DrsCreate)qi(0x0694d52e);
    auto drs_load = (PFN_DrsSess)qi(0x375dbd6b);
    auto drs_base = (PFN_DrsBase)qi(0xda8466a0);
    auto drs_del = (PFN_DrsSess)qi(0xdad9cff8);
    unsigned did = 0;
    struct { unsigned version; unsigned flags; unsigned char rest[48]; } hdr = {};
    hdr.version = (unsigned)(sizeof(hdr) | (2u << 16));
    CHECK(get_disp && get_disp(&did) == 0 && did != 0 && get_hdr && get_hdr(did, &hdr) == 0 && (hdr.flags & 1u) == 1u,
          "NVAPI HDR capabilities reported (disp=%#x flags=%#x)", did, hdr.flags);
    void *sess = nullptr, *prof = nullptr;
    CHECK(drs_new && drs_new(&sess) == 0 && sess && drs_load && drs_load(sess) == 0 && drs_base && drs_base(sess, &prof) == 0 && prof && drs_del && drs_del(sess) == 0,
          "NVAPI DRS session + base profile ok");
  }

  HMODULE gdi = LoadLibraryW(L"gdi32.dll");
  auto enum2 = (LONG(WINAPI *)(KmtEnumAdapters2 *))(void *)GetProcAddress(gdi, "D3DKMTEnumAdapters2");
  auto query = (LONG(WINAPI *)(KmtQuery *))(void *)GetProcAddress(gdi, "D3DKMTQueryAdapterInfo");
  KmtAdapterInfo infos[8] = {};
  KmtEnumAdapters2 e = {8, infos};
  LONG r = enum2 ? enum2(&e) : -1;
  int ours = -1;
  for (ULONG i = 0; r >= 0 && i < e.NumAdapters; i++)
    if (infos[i].AdapterLuid.LowPart == ad.AdapterLuid.LowPart && infos[i].AdapterLuid.HighPart == ad.AdapterLuid.HighPart) ours = (int)i;
  CHECK(ours >= 0, "D3DKMTEnumAdapters2 (%ld, %lu adapters) lists the DXGI LUID", r, e.NumAdapters);
  if (ours >= 0) {
    UINT caps = 0;
    KmtQuery q = {infos[ours].hAdapter, 70, &caps, sizeof(caps)};
    CHECK(query && query(&q) == 0 && (caps & 3) == 3, "WDDM 2.7 caps: hardware scheduling supported and enabled (%#x)", caps);
  }

  dev->Release();
  adapter->Release();
  factory->Release();
  return finish("m4_nvapi");
}
