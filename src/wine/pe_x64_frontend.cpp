#include <windows.h>

#include <cstdint>
#include <cstdio>

#include "d3d12mtl_abi.h"

namespace {
using PFN_UnixCall = uint32_t(WINAPI *)(uint32_t code, void *params);
PFN_UnixCall g_unix_call_fn = nullptr;
}

extern "C" void WINAPI d3d12x64_bind_unix_call(PFN_UnixCall fn) { g_unix_call_fn = fn; }

namespace d3d12mtl {
uint32_t wine_unix_call(uint32_t code, void *params) {
  return g_unix_call_fn ? g_unix_call_fn(code, params) : D3DMTL_E_FAIL;
}

void log_line(const char *text) {
  d3dmtl_log a;
  snprintf(a.text, sizeof(a.text), "%s", text);
  wine_unix_call(D3DMTL_CALL_LOG, &a);
}
}

extern "C" void WINAPI d3d12mtl_log_line(const char *text) { d3d12mtl::log_line(text); }

extern "C" BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(instance);
  return TRUE;
}
