// D3D12MTL_CRASH_INFO=1 (debugging): a vectored exception handler that logs access violations and
// other hardware faults (the first 4) with registers, the faulting module and offset, the code bytes,
// return addresses found on the stack, and 64 bytes at each register that points to readable memory.
// Unlike WINEDEBUG=+seh it costs nothing until a fault, so timing-dependent crashes still happen
// (Expedition 33's Nanite streaming quit hid under +seh). Written to <STEAMPLAY_LOG>.crash.
// Included by dxgi.cpp.
#pragma once
#include <windows.h>

#include <cstdio>

namespace crash_info {

// To <STEAMPLAY_LOG>.crash (a Unix path seen through drive Z:; a game's stderr goes nowhere under
// Wine), else stderr.
inline void log(const char *text) {
  static FILE *f = [] {
    char e[1024], path[1100];
    DWORD n = GetEnvironmentVariableA("STEAMPLAY_LOG", e, sizeof(e));
    if (!n || n >= sizeof(e)) return (FILE *)nullptr;
    snprintf(path, sizeof(path), "%s%s.crash", e[0] == '/' ? "Z:" : "", e);
    return fopen(path, "a");
  }();
  FILE *out = f ? f : stderr;
  fprintf(out, "%s\n", text);
  fflush(out);
}

inline bool readable(const void *p, size_t n) {
  MEMORY_BASIC_INFORMATION mbi;
  if (!p || !VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
  if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
  return (const char *)p + n <= (const char *)mbi.BaseAddress + mbi.RegionSize;
}

inline void where(const void *addr, char *out, size_t n) {
  HMODULE m = nullptr;
  char path[MAX_PATH] = "?";
  if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)addr, &m) && m) {
    GetModuleFileNameA(m, path, sizeof(path));
    const char *base = strrchr(path, '\\');
    snprintf(out, n, "%s+%#llx", base ? base + 1 : path, (unsigned long long)((const char *)addr - (const char *)m));
  } else {
    snprintf(out, n, "%p", addr);
  }
}

inline void hex(const char *label, const void *p, size_t len) {
  if (!readable(p, len)) return;
  char line[1200];
  int o = snprintf(line, sizeof(line), "crash: %s %p:", label, p);
  for (size_t i = 0; i < len && o < (int)sizeof(line) - 12; i += 4) o += snprintf(line + o, sizeof(line) - o, " %08x", *(const unsigned *)((const char *)p + i));
  log(line);
}

inline LONG CALLBACK handler(EXCEPTION_POINTERS *ep) {
  const DWORD code = ep->ExceptionRecord->ExceptionCode;
  if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_INT_DIVIDE_BY_ZERO &&
      code != EXCEPTION_STACK_OVERFLOW && code != EXCEPTION_ARRAY_BOUNDS_EXCEEDED)
    return EXCEPTION_CONTINUE_SEARCH;
  static volatile LONG count;
  if (InterlockedIncrement(&count) > 4) return EXCEPTION_CONTINUE_SEARCH;
  char line[600], at[300];
  void *addr = ep->ExceptionRecord->ExceptionAddress;
  where(addr, at, sizeof(at));
  snprintf(line, sizeof(line), "crash: exception %#lx at %s (thread %lu), %s address %#llx", code, at, GetCurrentThreadId(),
           ep->ExceptionRecord->NumberParameters > 1 ? (ep->ExceptionRecord->ExceptionInformation[0] ? "writing" : "reading") : "?",
           ep->ExceptionRecord->NumberParameters > 1 ? (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1] : 0ull);
  log(line);
#if defined(__x86_64__)
  const CONTEXT *c = ep->ContextRecord;
  const DWORD64 r[16] = {c->Rax, c->Rbx, c->Rcx, c->Rdx, c->Rsi, c->Rdi, c->Rbp, c->Rsp,
                         c->R8, c->R9, c->R10, c->R11, c->R12, c->R13, c->R14, c->R15};
  static const char *const names[16] = {"rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "rsp",
                                        "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
  int o = 0;
  for (int i = 0; i < 16; i++) o += snprintf(line + o, sizeof(line) - o, "%s%s=%llx", i ? " " : "crash: ", names[i], (unsigned long long)r[i]);
  log(line);
  hex("code", (const char *)addr - 16, 48);
  for (int i = 0; i < 16; i++)
    if (i != 7) hex(names[i], (const void *)r[i], 192);
  hex("rsp", (const void *)c->Rsp, 192);
  // Return addresses: stack words that point into a loaded module's code.
  const DWORD64 *sp = (const DWORD64 *)c->Rsp;
  o = snprintf(line, sizeof(line), "crash: stack");
  int found = 0;
  for (int i = 0; i < 512 && found < 12 && readable(sp + i, 8); i++) {
    HMODULE m = nullptr;
    if (sp[i] < 0x10000 || !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)sp[i], &m) ||
        !m || sp[i] <= (DWORD64)m)
      continue;
    MEMORY_BASIC_INFORMATION mbi; // code only
    if (!VirtualQuery((const void *)sp[i], &mbi, sizeof(mbi)) ||
        !(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
      continue;
    char w[200];
    where((const void *)sp[i], w, sizeof(w));
    o += snprintf(line + o, sizeof(line) - o, " %s", w);
    found++;
    if (o > 480) { log(line); o = snprintf(line, sizeof(line), "crash: stack"); }
  }
  log(line);
#endif
  return EXCEPTION_CONTINUE_SEARCH;
}

inline void install() {
  char v[8];
  if (!GetEnvironmentVariableA("D3D12MTL_CRASH_INFO", v, sizeof(v)) || v[0] == '0') return;
  HMODULE self = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                     reinterpret_cast<LPCWSTR>(&handler), &self);
  AddVectoredExceptionHandler(1, handler); // no log here: DllMain holds the loader lock, and logging loads d3d12.dll
}

} // namespace crash_info
