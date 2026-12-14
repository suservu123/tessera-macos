// d3d12mtl — pure x86-64 PE frontend glue (d3d12x64.dll). SPDX-License-Identifier: LGPL-2.1-or-later
//
// Runs all D3D12 & SwapChain COM methods (CommandList recording, descriptor heap writes, resource
// Map/Unmap, GetGPUVirtualAddress) inside x86-64 JIT (Apple CrossArchitecture rosetta_xtajit or
// FEX) with 0 x86-64 <-> ARM64EC boundary crossings per draw/state call (~2.3 ns vs ~29 ns),
// crossing into ARM64X d3d12.dll -> d3d12.so only on backend submissions (~10 calls/frame).
#include <windows.h>

#include <cstdint>
#include <cstdio>

#include "d3d12mtl_abi.h"

namespace {
using PFN_UnixCall = uint32_t(WINAPI *)(uint32_t code, void *params);
PFN_UnixCall g_unix_call_fn = nullptr;
} // namespace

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
} // namespace d3d12mtl

extern "C" void WINAPI d3d12mtl_log_line(const char *text) { d3d12mtl::log_line(text); }

extern "C" BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(instance);
  return TRUE;
}
