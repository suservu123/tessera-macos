#include <windows.h>
#include <cstdint>
#include <cstring>
#include <string>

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

static HMODULE load_wmorig() {
  if (HMODULE h = GetModuleHandleW(L"wmorig.dll")) return h;
  auto try_root = [](const wchar_t *root, DWORD len) -> HMODULE {
    if (len >= 4 && root[0] == L'\\' && root[1] == L'?' && root[2] == L'?' && root[3] == L'\\') {
      root += 4;
      len -= 4;
    }
    std::wstring p;
    if (!(len >= 2 && root[1] == L':')) p = L"Z:";
    for (DWORD i = 0; i < len; i++) p.push_back(root[i] == L'/' ? L'\\' : root[i]);
    p += L"\\lib\\wine\\aarch64-windows\\wmorig.dll";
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
    for (auto &ch : wl) if (ch == L'/') ch = L'\\';
    auto lib_pos = wl.find(L"\\lib\\wine\\");
    if (lib_pos != std::wstring::npos) {
      if (HMODULE h = try_root(wl.c_str(), (DWORD)lib_pos)) return h;
    }
    for (int k = 0; k < 2; k++) {
      auto pos = wl.find_last_of(L'\\');
      if (pos == std::wstring::npos) { wl.clear(); break; }
      wl.resize(pos);
    }
    if (!wl.empty()) {
      if (HMODULE h = try_root(wl.c_str(), (DWORD)wl.size())) return h;
    }
  }
  if (HMODULE h = LoadLibraryW(L"wmorig.dll")) return h;
  return try_root(L"/Users/huuvu/projects/protium-release/runtime-d3d12mtl", 54);
}

extern "C" BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(instance);
    load_wmorig();
  }
  return TRUE;
}
