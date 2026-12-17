#pragma once
#include <windows.h>
#include <psapi.h>

#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>

void ngx_log(const char *text);

namespace {
typedef LONG(WINAPI *PFN_WinVerifyTrust)(HWND, GUID *, LPVOID);
PFN_WinVerifyTrust g_real_wvt;

struct WtFileInfo { DWORD cbStruct; LPCWSTR pcwszFilePath; HANDLE hFile; const GUID *pgKnownSubject; };
struct WtData {
  DWORD cbStruct; LPVOID pPolicyCallbackData, pSIPClientData; DWORD dwUIChoice, fdwRevocationChecks, dwUnionChoice;
  WtFileInfo *pFile; DWORD dwStateAction; HANDLE hWVTStateData;
};
const GUID kGenericVerifyV2 = {0xaac56b, 0xcd44, 0x11d0, {0x8c, 0xc2, 0x0, 0xc0, 0x4f, 0xc2, 0x95, 0xee}};

bool is_our_ngx_core(const wchar_t *path) {
  if (!path) return false;
  const wchar_t *name = path;
  for (const wchar_t *c = path; *c; c++) if (*c == L'\\' || *c == L'/') name = c + 1;
  if (_wcsicmp(name, L"nvngx.dll") && _wcsicmp(name, L"_nvngx.dll")) return false;
  HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;
  static const char marker[] = "ngx-metalfx: ";
  const DWORD m = sizeof(marker) - 1;
  char buf[(1 << 16) + 64];
  bool found = false;
  DWORD keep = 0, got = 0;

  while (!found && ReadFile(f, buf + keep, 1 << 16, &got, nullptr) && got) {
    DWORD n = keep + got;
    for (DWORD i = 0; !found && i + m <= n; i++) found = !memcmp(buf + i, marker, m);
    keep = n >= m - 1 ? m - 1 : n;
    memmove(buf, buf + n - keep, keep);
  }
  CloseHandle(f);
  return found;
}

const wchar_t *signed_file() {
  static wchar_t path[MAX_PATH];
  if (!path[0]) GetEnvironmentVariableW(L"D3D12MTL_NGX_SIGNED_FILE", path, MAX_PATH);
  return path[0] ? path : nullptr;
}

LONG WINAPI filtered_wvt(HWND hwnd, GUID *action, LPVOID data) {
  auto *d = static_cast<WtData *>(data);
  if (action && d && !memcmp(action, &kGenericVerifyV2, sizeof(GUID)) && d->dwUnionChoice == 1   &&
      d->pFile && is_our_ngx_core(d->pFile->pcwszFilePath)) {
    LONG r = 0;
    if (const wchar_t *sf = signed_file(); sf && g_real_wvt) {
      WtFileInfo file = *d->pFile;
      file.pcwszFilePath = sf;
      file.hFile = nullptr;
      WtFileInfo *orig = d->pFile;
      d->pFile = &file;
      r = g_real_wvt(hwnd, action, data);
      d->pFile = orig;
    }
    static LONG logged;
    if (!InterlockedExchange(&logged, 1)) {
      char line[160];
      snprintf(line, sizeof(line), "d3d12mtl: DLSS: accepting our NGX core (MetalFX) at the signature check (Wine's own verdict %#lx)",
               (unsigned long)r);
      ngx_log(line);
    }
    return 0;
  }
  return g_real_wvt ? g_real_wvt(hwnd, action, data) : (LONG)0x800B0100;
}

typedef BOOL(WINAPI *PFN_CryptQueryObject)(DWORD, const void *, DWORD, DWORD, DWORD, DWORD *, DWORD *, DWORD *, void **,
                                          void **, const void **);
PFN_CryptQueryObject g_real_cqo;

BOOL WINAPI filtered_cqo(DWORD type, const void *object, DWORD content, DWORD format, DWORD flags, DWORD *encoding,
                         DWORD *content_type, DWORD *format_type, void **store, void **msg, const void **context) {
  const wchar_t *sf = nullptr;
  if (type == 1   && is_our_ngx_core((const wchar_t *)object) && (sf = signed_file())) {
    static LONG logged;
    if (!InterlockedExchange(&logged, 1)) ngx_log("d3d12mtl: DLSS: our NGX core's signer is read from the game's NVIDIA-signed DLSS file");
    object = sf;
  }
  return g_real_cqo ? g_real_cqo(type, object, content, format, flags, encoding, content_type, format_type, store, msg, context)
                    : FALSE;
}

struct KmtAdapterInfo { UINT hAdapter; LUID AdapterLuid; ULONG NumOfSources; BOOL bPrecisePresentRegionsPreferred; };
struct KmtEnumAdapters2 { ULONG NumAdapters; KmtAdapterInfo *pAdapters; };
struct KmtQueryAdapterInfo { UINT hAdapter; UINT Type; void *pPrivateDriverData; UINT PrivateDriverDataSize; };
constexpr UINT kKmtWddm27Caps = 70;
constexpr LUID kOurLuid = {0x4d544c34, 0};
typedef LONG(WINAPI *PFN_KmtEnumAdapters2)(KmtEnumAdapters2 *);
typedef LONG(WINAPI *PFN_KmtQueryAdapterInfo)(KmtQueryAdapterInfo *);
PFN_KmtEnumAdapters2 g_real_kmt_enum2;
PFN_KmtQueryAdapterInfo g_real_kmt_query;
volatile LONG g_kmt_ours = -1;

bool reports_nvidia() {
  char b[32];
  DWORD n = GetEnvironmentVariableA("D3D12MTL_VENDOR_ID", b, sizeof(b));
  return n && n < sizeof(b) && strtoul(b, nullptr, 0) == 0x10de;
}

LONG WINAPI filtered_kmt_enum2(KmtEnumAdapters2 *e) {
  LONG r = g_real_kmt_enum2 ? g_real_kmt_enum2(e) : (LONG)0xC0000002;
  if (r >= 0 && e && e->pAdapters && e->NumAdapters) {
    const LUID our_luid = d3d12mtl::primary_adapter_luid();
    bool have = false;
    for (ULONG i = 0; i < e->NumAdapters; i++)
      have |= e->pAdapters[i].AdapterLuid.LowPart == our_luid.LowPart && e->pAdapters[i].AdapterLuid.HighPart == our_luid.HighPart;
    if (!have) e->pAdapters[0].AdapterLuid = our_luid;
    for (ULONG i = 0; i < e->NumAdapters; i++)
      if (e->pAdapters[i].AdapterLuid.LowPart == our_luid.LowPart && e->pAdapters[i].AdapterLuid.HighPart == our_luid.HighPart)
        InterlockedExchange(&g_kmt_ours, (LONG)e->pAdapters[i].hAdapter);
    static LONG logged;
    if (!InterlockedExchange(&logged, 1)) ngx_log("d3d12mtl: Streamline: D3DKMT adapter given our LUID (hardware scheduling reported on)");
  }
  return r;
}

LONG WINAPI filtered_kmt_query(KmtQueryAdapterInfo *q) {
  if (q && q->Type == kKmtWddm27Caps && q->pPrivateDriverData && q->PrivateDriverDataSize >= 4 && (LONG)q->hAdapter == g_kmt_ours) {
    memset(q->pPrivateDriverData, 0, q->PrivateDriverDataSize);
    *(UINT *)q->pPrivateDriverData = 0x7;
    return 0;
  }
  return g_real_kmt_query ? g_real_kmt_query(q) : (LONG)0xC0000002;
}

typedef FARPROC(WINAPI *PFN_GetProcAddress)(HMODULE, LPCSTR);
PFN_GetProcAddress g_real_gpa;

FARPROC WINAPI filtered_gpa(HMODULE m, LPCSTR name) {
  FARPROC f = g_real_gpa ? g_real_gpa(m, name) : nullptr;
  if (f && (uintptr_t)name > 0xffff && !strcmp(name, "WinVerifyTrust")) {
    if (!g_real_wvt) g_real_wvt = (PFN_WinVerifyTrust)(void *)f;
    return (FARPROC)(void *)filtered_wvt;
  }
  if (f && (uintptr_t)name > 0xffff && !strcmp(name, "CryptQueryObject")) {
    if (!g_real_cqo) g_real_cqo = (PFN_CryptQueryObject)(void *)f;
    return (FARPROC)(void *)filtered_cqo;
  }
  if (f && (uintptr_t)name > 0xffff && !strncmp(name, "D3DKMT", 6) && reports_nvidia()) {
    if (!strcmp(name, "D3DKMTEnumAdapters2")) {
      if (!g_real_kmt_enum2) g_real_kmt_enum2 = (PFN_KmtEnumAdapters2)(void *)f;
      return (FARPROC)(void *)filtered_kmt_enum2;
    }
    if (!strcmp(name, "D3DKMTQueryAdapterInfo")) {
      if (!g_real_kmt_query) g_real_kmt_query = (PFN_KmtQueryAdapterInfo)(void *)f;
      return (FARPROC)(void *)filtered_kmt_query;
    }
  }

  if (f && (uintptr_t)name > 0xffff && !strcmp(name, "wine_get_version") && reports_nvidia()) {
    char ev[4];
    if (!(GetEnvironmentVariableA("D3D12MTL_EXPOSE_WINE", ev, sizeof(ev)) && ev[0] == '1')) {
      static HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
      if (!m || m == ntdll) {
        static LONG logged;
        if (!InterlockedExchange(&logged, 1))
          ngx_log("d3d12mtl: Streamline: hiding ntdll!wine_get_version from game modules");
        return nullptr;
      }
    }
  }
  return f;
}

int patch_import(HMODULE m, const char *dll, const char *func, void *repl, void **real) {
  auto *base = (uint8_t *)m;
  auto *dos = (IMAGE_DOS_HEADER *)base;
  if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
  auto *nt = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
  if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return 0;
  auto &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  if (!dir.VirtualAddress) return 0;
  int patched = 0;
  for (auto *imp = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress); imp->Name; imp++) {
    if (_stricmp((const char *)(base + imp->Name), dll)) continue;
    auto *names = (IMAGE_THUNK_DATA64 *)(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
    auto *iat = (IMAGE_THUNK_DATA64 *)(base + imp->FirstThunk);
    for (; names->u1.AddressOfData; names++, iat++) {
      if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
      auto *ibn = (IMAGE_IMPORT_BY_NAME *)(base + names->u1.AddressOfData);
      if (strcmp((const char *)ibn->Name, func)) continue;
      if (iat->u1.Function == (ULONGLONG)(uintptr_t)repl) continue;
      if (!*real) *real = (void *)(uintptr_t)iat->u1.Function;
      DWORD old;
      if (VirtualProtect(&iat->u1.Function, sizeof(ULONGLONG), PAGE_READWRITE, &old)) {
        iat->u1.Function = (ULONGLONG)(uintptr_t)repl;
        VirtualProtect(&iat->u1.Function, sizeof(ULONGLONG), old, &old);
        patched++;
      }
    }
  }
  return patched;
}

bool is_fixed_base_large_exe(HMODULE m) {
  auto *base = (uint8_t *)m;
  auto *dos = (IMAGE_DOS_HEADER *)base;
  if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
  auto *nt = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
  if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
  const bool no_reloc = (nt->FileHeader.Characteristics & IMAGE_FILE_RELOCS_STRIPPED) != 0 ||
                        nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_BASERELOC ||
                        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC].VirtualAddress == 0 ||
                        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC].Size == 0;
  return no_reloc && nt->OptionalHeader.ImageBase >= 0x100000000ULL &&
         nt->OptionalHeader.SizeOfImage >= 16u * 1024u * 1024u;
}

bool skip_main_exe_iat_patch(HMODULE m) {
  static int decision = -1;
  if (decision >= 0) return decision != 0;
  char ev[4];
  if (GetEnvironmentVariableA("D3D12MTL_NGX_PATCH_EXE", ev, sizeof(ev))) {
    decision = (ev[0] == '0') ? 1 : 0;
    return decision != 0;
  }
  bool skip = is_fixed_base_large_exe(m);
  if (!skip) {
    wchar_t path[MAX_PATH];
    DWORD len = GetModuleFileNameW(m, path, MAX_PATH);
    if (len && len < MAX_PATH) {
      wchar_t *slash = wcsrchr(path, L'\\');
      if (!slash) slash = wcsrchr(path, L'/');
      if (slash && (size_t)(slash - path) + 20 < MAX_PATH) {
        wcscpy(slash + 1, L"sl.interposer.dll");
        if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) skip = true;
      }
    }
  }
  decision = skip ? 1 : 0;
  if (skip) ngx_log("d3d12mtl: DLSS: skipping main executable IAT patch (Streamline/protected exe)");
  return skip;
}

bool is_streamline_or_ngx_dll(const wchar_t *lower_path) {
  const wchar_t *base = wcsrchr(lower_path, L'\\');
  if (!base) base = wcsrchr(lower_path, L'/');
  base = base ? base + 1 : lower_path;
  return !wcsncmp(base, L"sl.", 3) || !wcsncmp(base, L"nvngx", 5) || !wcsncmp(base, L"_nvngx", 6);
}

int patch_module(HMODULE m) {

  HMODULE main_exe = GetModuleHandleW(nullptr);
  const bool sl_only = skip_main_exe_iat_patch(main_exe);
  if (m == main_exe && sl_only) return 0;
  wchar_t path[MAX_PATH];
  if (!GetModuleFileNameW(m, path, MAX_PATH)) return 0;
  for (wchar_t *c = path; *c; c++) *c = towlower(*c);
  if (wcsstr(path, L"\\windows\\")) return 0;
  if (sl_only && !is_streamline_or_ngx_dll(path)) return 0;
  return patch_import(m, "wintrust.dll", "WinVerifyTrust", (void *)filtered_wvt, (void **)&g_real_wvt) +
         patch_import(m, "crypt32.dll", "CryptQueryObject", (void *)filtered_cqo, (void **)&g_real_cqo) +
         patch_import(m, "kernel32.dll", "GetProcAddress", (void *)filtered_gpa, (void **)&g_real_gpa);
}
}

struct DllNotificationData { ULONG Flags; const void *FullDllName, *BaseDllName; void *DllBase; ULONG SizeOfImage; };
typedef void(CALLBACK *PDllNotify)(ULONG reason, const DllNotificationData *data, void *context);
typedef LONG(NTAPI *PFN_LdrRegisterDllNotification)(ULONG, PDllNotify, void *, void **);
void CALLBACK on_dll_loaded(ULONG reason, const DllNotificationData *data, void *) {
  if (reason == 1 && data && data->DllBase) patch_module((HMODULE)data->DllBase);
}
inline void watch_dll_loads() {
  static void *cookie;
  if (cookie) return;
  auto reg = (PFN_LdrRegisterDllNotification)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification");
  if (reg) reg(0, on_dll_loaded, nullptr, &cookie);
}

inline void ngx_trust_patch(bool all_modules) {
  char v[4];
  if (GetEnvironmentVariableA("D3D12MTL_DLSS", v, sizeof(v)) && v[0] == '0') return;
  if (!GetEnvironmentVariableA("D3D12MTL_NGX_SIGNED_FILE", v, sizeof(v))) return;

  static bool pinned = false;
  if (!pinned) {
    HMODULE self = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&ngx_trust_patch), &self))
      pinned = true;
  }
  static int n;
  if (!all_modules) {
    n += patch_module(GetModuleHandleW(nullptr));
    watch_dll_loads();
    return;
  }
  HMODULE mods[1024];
  DWORD need = 0;
  if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &need)) return;
  for (DWORD i = 0; i < need / sizeof(HMODULE) && i < 1024; i++) n += patch_module(mods[i]);
  static int logged;
  if (n && !logged++) {
    char line[160];
    snprintf(line, sizeof(line), "d3d12mtl: DLSS: filtering signature checks in %d import(s) so our NGX core can load", n);
    ngx_log(line);
  }
}

