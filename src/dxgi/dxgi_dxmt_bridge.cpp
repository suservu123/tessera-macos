#include "dxgi_dxmt_bridge.hpp"
#include <string>

namespace d3d12mtl {

HMODULE d3d12_module() {
  static HMODULE m = LoadLibraryW(L"d3d12.dll");
  return m;
}

HMODULE dxmt_dxgi_module() {
  static HMODULE m = []() -> HMODULE {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&dxmt_dxgi_module), &self);
    auto try_load = [self](const wchar_t *path) -> HMODULE {
      HMODULE h = LoadLibraryW(path);
      if (!h) return nullptr;
      if (h == self) {
        FreeLibrary(h);
        return nullptr;
      }
      return h;
    };
    if (HMODULE h = try_load(L"dxgm.dll")) return h;
    auto try_root = [&](const wchar_t *root, DWORD len) -> HMODULE {
      if (len >= 4 && root[0] == L'\\' && root[1] == L'?' && root[2] == L'?' && root[3] == L'\\') {
        root += 4;
        len -= 4;
      }
      std::wstring p;
      if (!(len >= 2 && root[1] == L':')) p = L"Z:";
      for (DWORD i = 0; i < len; i++) p.push_back(root[i] == L'/' ? L'\\' : root[i]);
      p += L"\\lib\\wine\\aarch64-windows\\dxgm.dll";
      return try_load(p.c_str());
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
        auto pos = wl.find_last_of(L"/\\");
        if (pos == std::wstring::npos) { wl.clear(); break; }
        wl.resize(pos);
      }
      if (!wl.empty()) {
        if (HMODULE h = try_root(wl.c_str(), (DWORD)wl.size())) return h;
      }
    }
    return try_root(L"/Users/huuvu/projects/protium-release/runtime-d3d12mtl", 54);
  }();
  return m;
}

HRESULT dxmt_create_factory(UINT flags, REFIID riid, void **out) {
  HMODULE m = dxmt_dxgi_module();
  if (!m) return DXGI_ERROR_UNSUPPORTED;
  using PFN_C2 = HRESULT(WINAPI *)(UINT, REFIID, void **);
  using PFN_C1 = HRESULT(WINAPI *)(REFIID, void **);
  if (auto c2 = reinterpret_cast<PFN_C2>(reinterpret_cast<void *>(GetProcAddress(m, "CreateDXGIFactory2"))))
    return c2(flags, riid, out);
  if (auto c1 = reinterpret_cast<PFN_C1>(reinterpret_cast<void *>(GetProcAddress(m, "CreateDXGIFactory1"))))
    return c1(riid, out);
  return DXGI_ERROR_UNSUPPORTED;
}

}
