#include "wineunixlib.h"
#include "../winemetal_thunks.h"
#include <cstdint>
#include <cstring>

struct WMTDiagCall {
  uint64_t count;
  uint64_t ticks;
  const char *name;
};

static constexpr unsigned kWMTUnixCallCount = 224;

extern "C" __declspec(dllexport) void WMTDiagTimeCalls(void) {}

extern "C" __declspec(dllexport) void WMTDiagCallTotals(WMTDiagCall *calls) {
  if (!calls) return;
  memset(calls, 0, sizeof(WMTDiagCall) * kWMTUnixCallCount);
}

extern "C" __declspec(dllexport) obj_handle_t WMTInteropLookupTexture(obj_handle_t device, const char *name,
                                                                      struct WMTTextureInfo *info) {
  struct unixcall_interop_lookup_texture p;
  p.device = device;
  WMT_MEMPTR_SET(p.name, name);
  WMT_MEMPTR_SET(p.info, info);
  p.ret = 0;
  WINE_UNIX_CALL(146, &p);
  return p.ret;
}

extern "C" __declspec(dllexport) obj_handle_t WMTInteropLookupBuffer(obj_handle_t device, const char *name,
                                                                     struct WMTBufferInfo *info) {
  struct unixcall_interop_lookup_buffer p;
  p.device = device;
  WMT_MEMPTR_SET(p.name, name);
  WMT_MEMPTR_SET(p.info, info);
  p.ret = 0;
  WINE_UNIX_CALL(147, &p);
  return p.ret;
}

extern "C" __declspec(dllexport) obj_handle_t WMTInteropLookupEvent(const char *name) {
  struct unixcall_interop_lookup_event p;
  WMT_MEMPTR_SET(p.name, name);
  p.ret = 0;
  WINE_UNIX_CALL(148, &p);
  return p.ret;
}
