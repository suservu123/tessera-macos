// d3d12mtl — Wine PE side glue (d3d12.dll). SPDX-License-Identifier: LGPL-2.1-or-later
//
// Connects the front end's backend_call() to the unix library (d3d12.so) through Wine's
// unix-call mechanism: __wine_init_unix_call() (winecrt0) looks up the .so that belongs to
// this builtin DLL, and every call goes through ntdll's dispatcher. Declarations match Wine's
// include/wine/unixlib.h at the Protium-pinned commit (989127a2).
#include <windows.h>
#include <winternl.h>

#include <cstdint>
#include <cstdio>
#include <string>

#include "d3d12mtl_abi.h"
#include "x64_bridge.hpp"

typedef UINT64 unixlib_handle_t;
extern "C" {
extern unixlib_handle_t __wine_unixlib_handle;                                          // winecrt0
extern NTSTATUS(WINAPI *__wine_unix_call_dispatcher)(unixlib_handle_t, unsigned int, void *); // ntdll
NTSTATUS WINAPI __wine_init_unix_call(void);                                            // winecrt0
}

#ifdef __arm64ec__
// ARM64EC code (the DLL half that x86-64 processes load) must not call the native dispatcher
// directly; winecrt0's helper switches to the native calling convention first
// (include/wine/unixlib.h).
extern "C" NTSTATUS __wine_unix_call_arm64ec(unixlib_handle_t handle, unsigned int code, void *args);
#endif

namespace d3d12mtl {
uint32_t wine_unix_call(uint32_t code, void *params) {
#ifdef __arm64ec__
  return (uint32_t)__wine_unix_call_arm64ec(__wine_unixlib_handle, code, params);
#else
  return (uint32_t)__wine_unix_call_dispatcher(__wine_unixlib_handle, code, params);
#endif
}
} // namespace d3d12mtl

namespace d3d12mtl {
void log_line(const char *text) {
  d3dmtl_log a;
  snprintf(a.text, sizeof(a.text), "%s", text);
  wine_unix_call(D3DMTL_CALL_LOG, &a);
}
} // namespace d3d12mtl

// For dxgi.dll, which has no unix library of its own.
extern "C" void WINAPI d3d12mtl_log_line(const char *text) { d3d12mtl::log_line(text); }

#if defined(__arm64ec__) || defined(_M_ARM64EC)
namespace d3d12mtl {
namespace {
uint32_t WINAPI bridge_unix_call(uint32_t code, void *params) { return wine_unix_call(code, params); }

HMODULE load_x64_frontend_dll() {
  char opt[8] = {};
  if (GetEnvironmentVariableA("D3D12MTL_X64_FRONTEND", opt, sizeof(opt)) && opt[0] == '0') return nullptr;

  auto try_root = [](const wchar_t *root, size_t len) -> HMODULE {
    if (len >= 4 && root[0] == L'\\' && root[1] == L'?' && root[2] == L'?' && root[3] == L'\\') {
      root += 4;
      len -= 4;
    }
    std::wstring p;
    if (!(len >= 2 && root[1] == L':')) p = L"Z:";
    for (size_t i = 0; i < len; ++i) p.push_back(root[i] == L'/' ? L'\\' : root[i]);
    p += L"\\lib\\wine\\aarch64-windows\\d3d12x64.dll";
    return LoadLibraryW(p.c_str());
  };

  wchar_t buf[1024] = {};
  DWORD n = GetEnvironmentVariableW(L"WINE_INSTALL", buf, 1024);
  if (n && n < 1024) {
    if (HMODULE h = try_root(buf, n)) return h;
  }
  n = GetEnvironmentVariableW(L"WINELOADER", buf, 1024);
  if (n && n < 1024) {
    std::wstring wl(buf, n);
    for (auto &ch : wl) {
      if (ch == L'/') ch = L'\\';
    }
    auto lib_pos = wl.find(L"\\lib\\wine\\");
    if (lib_pos != std::wstring::npos) {
      if (HMODULE h = try_root(wl.c_str(), lib_pos)) return h;
    }
    for (int k = 0; k < 2; ++k) {
      auto pos = wl.find_last_of(L'\\');
      if (pos == std::wstring::npos) {
        wl.clear();
        break;
      }
      wl.resize(pos);
    }
    if (!wl.empty()) {
      if (HMODULE h = try_root(wl.c_str(), wl.size())) return h;
    }
  }
  return LoadLibraryW(L"d3d12x64.dll");
}
} // namespace

const X64FrontendTable *x64_frontend() {
  static const X64FrontendTable *tbl = []() -> const X64FrontendTable * {
    HMODULE m = load_x64_frontend_dll();
    if (!m) return nullptr;
    using PFN_Bind = void(WINAPI *)(uint32_t(WINAPI *)(uint32_t, void *));
    auto bind_fn = reinterpret_cast<PFN_Bind>(reinterpret_cast<void *>(GetProcAddress(m, "d3d12x64_bind_unix_call")));
    if (!bind_fn) {
      FreeLibrary(m);
      return nullptr;
    }
    bind_fn(&bridge_unix_call);

    static X64FrontendTable t = {};
#define RESOLVE_X64(name)                                                                                              \
  t.p##name = reinterpret_cast<decltype(t.p##name)>(reinterpret_cast<void *>(GetProcAddress(m, #name)));               \
  if (!t.p##name) {                                                                                                    \
    FreeLibrary(m);                                                                                                    \
    return nullptr;                                                                                                    \
  }
    RESOLVE_X64(D3D12CreateDevice);
    RESOLVE_X64(D3D12GetDebugInterface);
    RESOLVE_X64(D3D12CreateRootSignatureDeserializer);
    RESOLVE_X64(D3D12CreateVersionedRootSignatureDeserializer);
    RESOLVE_X64(D3D12EnableExperimentalFeatures);
    RESOLVE_X64(D3D12GetInterface);
    RESOLVE_X64(D3D12SerializeRootSignature);
    RESOLVE_X64(D3D12SerializeVersionedRootSignature);
    RESOLVE_X64(d3d12mtl_debug_backend_calls);
    RESOLVE_X64(d3d12mtl_create_swapchain);
    RESOLVE_X64(d3d12mtl_adapter_info);
    RESOLVE_X64(d3d12mtl_set_output_color_space);
    RESOLVE_X64(d3d12mtl_set_reflex_latency);
    RESOLVE_X64(d3d12mtl_get_present_hold_us);
    RESOLVE_X64(d3d12mtl_set_reflex_mode);
    RESOLVE_X64(d3d12mtl_note_reflex_sleep);
#undef RESOLVE_X64
    return &t;
  }();
  return tbl;
}
} // namespace d3d12mtl
#endif

#if defined(__x86_64__) || defined(__arm64ec__) || defined(_M_ARM64EC)
namespace {
bool readable(const void *p, size_t n) {
  MEMORY_BASIC_INFORMATION mbi;
  if (!p || !VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
  if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
  return (const char *)p + n <= (const char *)mbi.BaseAddress + mbi.RegionSize;
}

// D3D12MTL_CRASHDUMP=1: on an access violation, log the x64 registers and the memory they point
// at (first 0x100 bytes, plus a UTF-16 string at [reg+8] when there is one: Unreal's RDG
// resources keep their name there). For finding what a game read as null.
LONG CALLBACK crash_dump(EXCEPTION_POINTERS *e) {
  static LONG count;
  if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || InterlockedIncrement(&count) > 3)
    return EXCEPTION_CONTINUE_SEARCH;
  const CONTEXT *c = e->ContextRecord;
  char line[1000];
  snprintf(line, sizeof(line), "d3d12mtl crash: AV at %p reading %p; rax %llx rbx %llx rcx %llx rdx %llx rsi %llx rdi %llx "
           "rbp %llx rsp %llx r8 %llx r9 %llx r12 %llx r13 %llx r14 %llx r15 %llx",
           e->ExceptionRecord->ExceptionAddress, (void *)e->ExceptionRecord->ExceptionInformation[1],
           (unsigned long long)c->Rax, (unsigned long long)c->Rbx, (unsigned long long)c->Rcx, (unsigned long long)c->Rdx,
           (unsigned long long)c->Rsi, (unsigned long long)c->Rdi, (unsigned long long)c->Rbp, (unsigned long long)c->Rsp,
           (unsigned long long)c->R8, (unsigned long long)c->R9, (unsigned long long)c->R12, (unsigned long long)c->R13,
           (unsigned long long)c->R14, (unsigned long long)c->R15);
  d3d12mtl::log_line(line);
  struct { const char *name; DWORD64 v; } regs[] = {{"rbx", c->Rbx}, {"rsi", c->Rsi}, {"rdi", c->Rdi}, {"rbp", c->Rbp}};
  for (auto &r : regs) {
    auto *p = (const uint8_t *)r.v;
    for (int row = 0; row < 0x100 && readable(p + row, 32); row += 32) {
      int n = snprintf(line, sizeof(line), "d3d12mtl crash: [%s+%02x]", r.name, row);
      for (int i = 0; i < 32; i += 8) n += snprintf(line + n, sizeof(line) - n, " %016llx", *(const unsigned long long *)(p + row + i));
      d3d12mtl::log_line(line);
    }
    if (readable(p + 8, 8)) {
      auto *w = *(const wchar_t *const *)(p + 8);
      if (readable(w, 128)) {
        int n = snprintf(line, sizeof(line), "d3d12mtl crash: [%s+8] string: ", r.name);
        for (int i = 0; i < 64 && w[i] >= 32 && w[i] < 127; i++) line[n++] = (char)w[i];
        line[n] = 0;
        d3d12mtl::log_line(line);
      }
    }
  }
  return EXCEPTION_CONTINUE_SEARCH;
}
} // namespace
#endif

extern "C" BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
  if (reason != DLL_PROCESS_ATTACH) return TRUE;
  DisableThreadLibraryCalls(instance);
#if defined(__x86_64__) || defined(__arm64ec__) || defined(_M_ARM64EC)
  char v[4];
  if (GetEnvironmentVariableA("D3D12MTL_CRASHDUMP", v, sizeof(v)) && v[0] == '1') AddVectoredExceptionHandler(1, crash_dump);
#endif
  LoadLibraryW(L"winemetal.dll");
  // Fails when the DLL is not loaded as a Wine builtin or d3d12.so is missing next to Wine's
  // other unix libraries.
  return __wine_init_unix_call() == 0;
}
