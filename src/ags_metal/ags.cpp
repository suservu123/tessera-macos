#include <windows.h>
#include <dxgi1_6.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

enum AGSReturnCode { AGS_SUCCESS, AGS_FAILURE, AGS_INVALID_ARGS, AGS_OUT_OF_MEMORY, AGS_MISSING_D3D_DLL, AGS_LEGACY_DRIVER,
                     AGS_EXTENSION_NOT_SUPPORTED, AGS_ADL_FAILURE, AGS_DX_FAILURE };
enum : unsigned { AGS_DISPLAYFLAG_PRIMARY_DISPLAY = 1u << 0, AGS_DISPLAYFLAG_HDR10 = 1u << 1 };
enum ArchitectureVersion { ArchitectureVersion_Unknown, ArchitectureVersion_PreGCN, ArchitectureVersion_GCN };
enum Mode506 { Mode_506_SDR, Mode_506_scRGB, Mode_506_PQ, Mode_506_DolbyVision };

struct AGSRect { int offsetX, offsetY, width, height; };

struct AGSDisplayInfo {
  char name[256];
  char displayDeviceName[32];
  unsigned int displayFlags;
  int maxResolutionX, maxResolutionY;
  float maxRefreshRate;
  AGSRect currentResolution, visibleResolution;
  float currentRefreshRate;
  int eyefinityGridCoordX, eyefinityGridCoordY;
  double chromaticityRedX, chromaticityRedY, chromaticityGreenX, chromaticityGreenY, chromaticityBlueX, chromaticityBlueY;
  double chromaticityWhitePointX, chromaticityWhitePointY;
  double screenDiffuseReflectance, screenSpecularReflectance;
  double minLuminance, maxLuminance, avgLuminance;
  int logicalDisplayIndex, adlAdapterIndex;
};

struct AGSDeviceInfo {
  ArchitectureVersion architectureVersion;
  const char *adapterString;
  int vendorId, deviceId, revisionId;
  int numCUs, coreClock, memoryClock;
  float teraFlops;
  int isPrimaryDevice;
  long long localMemoryInBytes;
  int numDisplays;
  AGSDisplayInfo *displays;
  int eyefinityEnabled, eyefinityGridWidth, eyefinityGridHeight, eyefinityResolutionX, eyefinityResolutionY;
  int eyefinityBezelCompensated;
  int adlAdapterIndex;
};

struct AGSGPUInfo {
  int agsVersionMajor, agsVersionMinor, agsVersionPatch;
  int isWACKCompliant;
  const char *driverVersion;
  const char *radeonSoftwareVersion;
  int numDevices;
  AGSDeviceInfo *devices;
};

struct AGSDisplaySettings {
  Mode506 mode;
  double chromaticityRedX, chromaticityRedY, chromaticityGreenX, chromaticityGreenY, chromaticityBlueX, chromaticityBlueY;
  double chromaticityWhitePointX, chromaticityWhitePointY;
  double minLuminance, maxLuminance, maxContentLightLevel, maxFrameAverageLightLevel;
};

struct AGSDeviceInfo6 {
  const char *adapterString;
  int asicFamily;
  unsigned int flags;
  int vendorId, deviceId, revisionId;
  int numCUs, numWGPs, numROPs, coreClock, memoryClock, memoryBandwidth;
  float teraFlops;
  unsigned long long localMemoryInBytes, sharedMemoryInBytes;
  int numDisplays;
  AGSDisplayInfo *displays;
  int eyefinityEnabled, eyefinityGridWidth, eyefinityGridHeight, eyefinityResolutionX, eyefinityResolutionY;
  int eyefinityBezelCompensated;
  int adlAdapterIndex;
  int reserved;
};

struct AGSGPUInfo6 {
  const char *driverVersion;
  const char *radeonSoftwareVersion;
  int numDevices;
  AGSDeviceInfo6 *devices;
};

struct AGSDX12DeviceCreationParams {
  IUnknown *pAdapter;
  GUID iid;
  unsigned int FeatureLevel;
};

struct AGSDX12ReturnedParams {
  IUnknown *pDevice;
  unsigned int extensionsSupported;
};

struct AGSContext {
  int is_v6;
  AGSDeviceInfo device;
  AGSDeviceInfo6 device6;
  AGSDisplayInfo display;
};

const char kTag[] = "ags-metal";

void log(const char *fmt, ...) {
  static int n;
  if (n++ > 100) return;
  char b[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(b, sizeof(b), fmt, ap);
  va_end(ap);
  static FILE *f = [] {
    char path[1024] = "";
    if (const char *e = getenv("STEAMPLAY_LOG")) snprintf(path, sizeof(path), "%s%s.ags", e[0] == '/' ? "Z:" : "", e);
    return path[0] ? fopen(path, "a") : nullptr;
  }();
  if (f) { fprintf(f, "%s: %s\n", kTag, b); fflush(f); }
}

bool output_desc(DXGI_OUTPUT_DESC1 *out) {
  HMODULE m = LoadLibraryA("dxgi.dll");
  auto create = m ? reinterpret_cast<HRESULT(WINAPI *)(REFIID, void **)>(GetProcAddress(m, "CreateDXGIFactory1")) : nullptr;
  IDXGIFactory1 *f = nullptr;
  if (!create || FAILED(create(__uuidof(IDXGIFactory1), (void **)&f)) || !f) return false;
  bool ok = false;
  IDXGIAdapter1 *a = nullptr;
  if (SUCCEEDED(f->EnumAdapters1(0, &a)) && a) {
    IDXGIOutput *o = nullptr;
    if (SUCCEEDED(a->EnumOutputs(0, &o)) && o) {
      IDXGIOutput6 *o6 = nullptr;
      if (SUCCEEDED(o->QueryInterface(__uuidof(IDXGIOutput6), (void **)&o6)) && o6) {
        ok = SUCCEEDED(o6->GetDesc1(out));
        o6->Release();
      }
      o->Release();
    }
    a->Release();
  }
  f->Release();
  return ok;
}

void fill_display(AGSDisplayInfo *d) {
  memset(d, 0, sizeof(*d));
  HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFOEXA mi = {};
  mi.cbSize = sizeof(mi);
  GetMonitorInfoA(mon, &mi);
  snprintf(d->name, sizeof(d->name), "Built-in Display");
  snprintf(d->displayDeviceName, sizeof(d->displayDeviceName), "%s", mi.szDevice);
  DEVMODEA dm = {};
  dm.dmSize = sizeof(dm);
  float hz = EnumDisplaySettingsA(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1 ? (float)dm.dmDisplayFrequency : 60.0f;
  const RECT &r = mi.rcMonitor;
  d->currentResolution = d->visibleResolution = AGSRect{r.left, r.top, (int)(r.right - r.left), (int)(r.bottom - r.top)};
  d->maxResolutionX = d->currentResolution.width;
  d->maxResolutionY = d->currentResolution.height;
  d->maxRefreshRate = d->currentRefreshRate = hz;
  d->eyefinityGridCoordX = d->eyefinityGridCoordY = -1;
  d->displayFlags = AGS_DISPLAYFLAG_PRIMARY_DISPLAY;
  DXGI_OUTPUT_DESC1 od = {};
  if (output_desc(&od)) {
    if (od.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) d->displayFlags |= AGS_DISPLAYFLAG_HDR10;
    d->chromaticityRedX = od.RedPrimary[0]; d->chromaticityRedY = od.RedPrimary[1];
    d->chromaticityGreenX = od.GreenPrimary[0]; d->chromaticityGreenY = od.GreenPrimary[1];
    d->chromaticityBlueX = od.BluePrimary[0]; d->chromaticityBlueY = od.BluePrimary[1];
    d->chromaticityWhitePointX = od.WhitePoint[0]; d->chromaticityWhitePointY = od.WhitePoint[1];
    d->minLuminance = od.MinLuminance;
    d->maxLuminance = od.MaxLuminance;
    d->avgLuminance = od.MaxFullFrameLuminance;
  }
  log("display %s %dx%d @%.0f Hz, HDR10 %d, %.4f-%.0f nits", d->displayDeviceName, d->currentResolution.width,
      d->currentResolution.height, hz, !!(d->displayFlags & AGS_DISPLAYFLAG_HDR10), d->minLuminance, d->maxLuminance);
}

void set_color_space(DXGI_COLOR_SPACE_TYPE cs) {
  HMODULE m = GetModuleHandleA("d3d12.dll");
  auto fn = m ? reinterpret_cast<void(WINAPI *)(int)>(GetProcAddress(m, "d3d12mtl_set_output_color_space")) : nullptr;
  if (fn) fn((int)cs);
  else log("d3d12.dll has no d3d12mtl_set_output_color_space: colour space %u not applied", (unsigned)cs);
}

}

extern "C" {

__declspec(dllexport) AGSReturnCode __cdecl agsInit(AGSContext **context, const void *config, AGSGPUInfo *info) {
  (void)config;
  if (!context) return AGS_INVALID_ARGS;
  auto *c = static_cast<AGSContext *>(calloc(1, sizeof(AGSContext)));
  if (!c) return AGS_OUT_OF_MEMORY;
  fill_display(&c->display);
  AGSDeviceInfo &d = c->device;

  DXGI_ADAPTER_DESC1 ad = {};
  {
    HMODULE m = LoadLibraryA("dxgi.dll");
    auto create = m ? reinterpret_cast<HRESULT(WINAPI *)(REFIID, void **)>(GetProcAddress(m, "CreateDXGIFactory1")) : nullptr;
    IDXGIFactory1 *f = nullptr;
    IDXGIAdapter1 *a = nullptr;
    if (create && SUCCEEDED(create(__uuidof(IDXGIFactory1), (void **)&f)) && f) {
      if (SUCCEEDED(f->EnumAdapters1(0, &a)) && a) { a->GetDesc1(&ad); a->Release(); }
      f->Release();
    }
  }
  d.architectureVersion = ad.VendorId == 0x1002 ? ArchitectureVersion_GCN : ArchitectureVersion_Unknown;
  d.adapterString = "Apple GPU (Tessera)";
  d.vendorId = (int)ad.VendorId;
  d.deviceId = (int)ad.DeviceId;
  d.isPrimaryDevice = 1;
  d.localMemoryInBytes = (long long)ad.DedicatedVideoMemory;
  d.numDisplays = 1;
  d.displays = &c->display;
  *context = c;
  if (info) {
    memset(info, 0, sizeof(*info));
    info->agsVersionMajor = 5; info->agsVersionMinor = 0; info->agsVersionPatch = 5;
    info->driverVersion = "99.19.02-tessera";
    info->radeonSoftwareVersion = "99.10.2";
    info->numDevices = 1;
    info->devices = &c->device;
  }
  log("agsInit: 1 device (vendor %04x device %04x), 1 display", d.vendorId, d.deviceId);
  return AGS_SUCCESS;
}

__declspec(dllexport) AGSReturnCode __cdecl agsDeInit(AGSContext *context) {
  free(context);
  return AGS_SUCCESS;
}

__declspec(dllexport) AGSReturnCode __cdecl agsSetDisplayMode(AGSContext *context, int device, int display, const AGSDisplaySettings *s) {
  if (!context || !s || device != 0 || display != 0) return AGS_INVALID_ARGS;
  log("agsSetDisplayMode: v%d mode %d, max %.0f nits, MaxCLL %.0f, MaxFALL %.0f", context->is_v6 ? 6 : 5, (int)s->mode, s->maxLuminance, s->maxContentLightLevel,
      s->maxFrameAverageLightLevel);
  if (context->is_v6) {
    switch ((int)s->mode) {
    case 1: set_color_space(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020); return AGS_SUCCESS;
    case 2:
    case 3: set_color_space(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709); return AGS_SUCCESS;
    case 0: set_color_space(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709); return AGS_SUCCESS;
    default: return AGS_FAILURE;
    }
  }
  switch (s->mode) {
  case Mode_506_PQ: set_color_space(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020); return AGS_SUCCESS;
  case Mode_506_scRGB: set_color_space(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709); return AGS_SUCCESS;
  case Mode_506_SDR: set_color_space(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709); return AGS_SUCCESS;
  default: return AGS_FAILURE;
  }
}

__declspec(dllexport) int __cdecl agsGetVersionNumber() {
  return (6 << 22) | (1 << 12) | 0;
}

__declspec(dllexport) AGSReturnCode __cdecl agsInitialize(int agsVersion, const void *config, AGSContext **context, AGSGPUInfo6 *info) {
  (void)config;
  if (!context) return AGS_INVALID_ARGS;
  if (((agsVersion >> 22) & 0x3ff) != 6) return AGS_INVALID_ARGS;
  DXGI_ADAPTER_DESC1 ad = {};
  {
    HMODULE m = LoadLibraryA("dxgi.dll");
    auto create = m ? reinterpret_cast<HRESULT(WINAPI *)(REFIID, void **)>(GetProcAddress(m, "CreateDXGIFactory1")) : nullptr;
    IDXGIFactory1 *f = nullptr;
    IDXGIAdapter1 *a = nullptr;
    if (create && SUCCEEDED(create(__uuidof(IDXGIFactory1), (void **)&f)) && f) {
      if (SUCCEEDED(f->EnumAdapters1(0, &a)) && a) { a->GetDesc1(&ad); a->Release(); }
      f->Release();
    }
  }
  if (ad.VendorId != 0x1002) {
    *context = nullptr;
    return AGS_ADL_FAILURE;
  }
  auto *c = static_cast<AGSContext *>(calloc(1, sizeof(AGSContext)));
  if (!c) return AGS_OUT_OF_MEMORY;
  c->is_v6 = 1;
  fill_display(&c->display);
  AGSDeviceInfo6 &d = c->device6;
  d.adapterString = "Apple GPU (Tessera)";
  d.asicFamily = 8;
  d.flags = 0x2;
  d.vendorId = (int)ad.VendorId;
  d.deviceId = (int)ad.DeviceId;
  d.numCUs = 32;
  d.numWGPs = 16;
  d.numROPs = 64;
  d.coreClock = 1296;
  d.memoryClock = 3200;
  d.memoryBandwidth = 200;
  d.teraFlops = 5.2f;
  d.localMemoryInBytes = (unsigned long long)ad.DedicatedVideoMemory;
  d.sharedMemoryInBytes = (unsigned long long)ad.SharedSystemMemory;
  d.numDisplays = 1;
  d.displays = &c->display;
  *context = c;
  if (info) {
    memset(info, 0, sizeof(*info));
    info->driverVersion = "99.19.02-tessera";
    info->radeonSoftwareVersion = "99.10.2";
    info->numDevices = 1;
    info->devices = &c->device6;
  }
  log("agsInitialize v6: 1 device (vendor %04x device %04x), 1 display", d.vendorId, d.deviceId);
  return AGS_SUCCESS;
}

__declspec(dllexport) AGSReturnCode __cdecl agsDeInitialize(AGSContext *context) {
  free(context);
  return AGS_SUCCESS;
}

__declspec(dllexport) int __cdecl agsCheckDriverVersion(const char *reported, unsigned int required) {
  if (!reported) return 2;
  int maj = 0, min = 0, pat = 0;
  int n = sscanf(reported, "%d.%d.%d", &maj, &min, &pat);
  if (n < 2 || maj <= 0 || min < 0 || pat < 0) return 2;
  if (n == 2) {
    unsigned int packed = ((unsigned int)((maj << 10) | min)) << 12;
    return packed > (required & 0xfffff000u) ? 0 : 2;
  }
  unsigned int packed = (((unsigned int)((maj << 10) | min)) << 12) | (unsigned int)pat;
  return packed < required ? 1 : 0;
}

__declspec(dllexport) AGSReturnCode __cdecl agsDriverExtensionsDX12_CreateDevice(
    AGSContext *context, const AGSDX12DeviceCreationParams *creationParams, const void *extensionParams, AGSDX12ReturnedParams *returnedParams) {
  (void)extensionParams;
  if (!context || !creationParams || !returnedParams) return AGS_INVALID_ARGS;
  memset(returnedParams, 0, sizeof(*returnedParams));
  HMODULE m = LoadLibraryA("d3d12.dll");
  using CreateFn = HRESULT(WINAPI *)(IUnknown *, unsigned int, REFIID, void **);
  auto fn = m ? reinterpret_cast<CreateFn>(GetProcAddress(m, "D3D12CreateDevice")) : nullptr;
  if (!fn) return AGS_MISSING_D3D_DLL;
  IUnknown *dev = nullptr;
  HRESULT hr = fn(creationParams->pAdapter, creationParams->FeatureLevel, creationParams->iid, (void **)&dev);
  if (FAILED(hr) || !dev) return AGS_DX_FAILURE;
  returnedParams->pDevice = dev;
  returnedParams->extensionsSupported = 0;
  log("agsDriverExtensionsDX12_CreateDevice: ok");
  return AGS_SUCCESS;
}

__declspec(dllexport) AGSReturnCode __cdecl agsDriverExtensionsDX12_CreateFromDevice(
    AGSContext *context, IUnknown *device, const void *extensionParams, unsigned int *extensionsSupported) {
  (void)extensionParams;
  if (!context || !device) return AGS_INVALID_ARGS;
  if (extensionsSupported) *extensionsSupported = 0;
  return AGS_SUCCESS;
}

__declspec(dllexport) AGSReturnCode __cdecl agsDriverExtensionsDX12_DestroyDevice(
    AGSContext *context, IUnknown *device, unsigned int *deviceReferences) {
  if (!context || !device) return AGS_INVALID_ARGS;
  ULONG refs = device->Release();
  if (deviceReferences) *deviceReferences = (unsigned int)refs;
  return AGS_SUCCESS;
}

__declspec(dllexport) AGSReturnCode __cdecl agsDriverExtensionsDX12_Destroy(AGSContext *context, IUnknown *device) {
  (void)context;
  (void)device;
  return AGS_SUCCESS;
}

__declspec(dllexport) AGSReturnCode __cdecl agsDriverExtensionsDX12_PushMarker(AGSContext *, void *, const char *) {
  return AGS_SUCCESS;
}

__declspec(dllexport) AGSReturnCode __cdecl agsDriverExtensionsDX12_PopMarker(AGSContext *, void *) {
  return AGS_SUCCESS;
}

__declspec(dllexport) AGSReturnCode __cdecl agsDriverExtensionsDX12_SetMarker(AGSContext *, void *, const char *) {
  return AGS_SUCCESS;
}

__declspec(dllexport) AGSReturnCode __cdecl agsGetCrossfireGPUCount(AGSContext *, int *n) {
  if (n) *n = 1;
  return AGS_SUCCESS;
}

__declspec(dllexport) AGSReturnCode __cdecl agsDriverExtensionsDX12_Init(AGSContext *, void *, unsigned int *supported) {
  if (supported) *supported = 0;
  return AGS_EXTENSION_NOT_SUPPORTED;
}
__declspec(dllexport) AGSReturnCode __cdecl agsDriverExtensionsDX12_DeInit(AGSContext *) { return AGS_SUCCESS; }
__declspec(dllexport) AGSReturnCode __cdecl agsDriverExtensionsDX11_Init(AGSContext *, void *, unsigned int, unsigned int *supported) {
  if (supported) *supported = 0;
  return AGS_EXTENSION_NOT_SUPPORTED;
}
__declspec(dllexport) AGSReturnCode __cdecl agsDriverExtensionsDX11_DeInit(AGSContext *) { return AGS_SUCCESS; }

}

extern "C" __declspec(dllexport) const char *ags_metal_tag() { return kTag; }
