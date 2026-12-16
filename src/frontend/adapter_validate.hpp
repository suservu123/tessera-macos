#pragma once

#include "frontend.hpp"

#ifdef _WIN32
#include <dxgi.h>
#include <cstring>

namespace d3d12mtl {

inline LUID query_primary_adapter_luid() {
  struct D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME {
    WCHAR DeviceName[CCHDEVICENAME];
    UINT hAdapter;
    LUID AdapterLuid;
    UINT VidPnSourceId;
  };
  struct D3DKMT_CLOSEADAPTER { UINT hAdapter; };
  LUID luid = {0x4d544c34, 0};
  HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
  if (!gdi) gdi = LoadLibraryW(L"gdi32.dll");
  if (gdi) {
    using PFN_Open = LONG(WINAPI *)(D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME *);
    using PFN_Close = LONG(WINAPI *)(const D3DKMT_CLOSEADAPTER *);
    auto open_fn = reinterpret_cast<PFN_Open>(reinterpret_cast<void *>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromGdiDisplayName")));
    auto close_fn = reinterpret_cast<PFN_Close>(reinterpret_cast<void *>(GetProcAddress(gdi, "D3DKMTCloseAdapter")));
    if (open_fn) {
      WCHAR dev_name[CCHDEVICENAME] = L"\\\\.\\DISPLAY1";
      DISPLAY_DEVICEW dd = {};
      dd.cb = sizeof(dd);
      for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); i++) {
        if (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) {
          memcpy(dev_name, dd.DeviceName, sizeof(dev_name));
          break;
        }
      }
      D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME open = {};
      memcpy(open.DeviceName, dev_name, sizeof(open.DeviceName));
      if (open_fn(&open) == 0 && (open.AdapterLuid.LowPart || open.AdapterLuid.HighPart)) {
        if (close_fn && open.hAdapter) {
          D3DKMT_CLOSEADAPTER cl = {open.hAdapter};
          close_fn(&cl);
        }
        luid = open.AdapterLuid;
      }
    }
  }
  return luid;
}

struct MinimalIDXCoreAdapter : public IUnknown {
  virtual bool STDMETHODCALLTYPE IsValid() = 0;
  virtual bool STDMETHODCALLTYPE IsAttributeSupported(REFGUID) = 0;
  virtual bool STDMETHODCALLTYPE IsPropertySupported(uint32_t) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetProperty(uint32_t property, size_t bufferSize, void *propertyData) = 0;
};

inline HRESULT validate_d3d12_adapter(IUnknown *pAdapter) {
  if (!pAdapter) return S_OK;
  static constexpr GUID kIdxgiAdapter = {0x2411e7e1, 0x12ac, 0x4ccf, {0xbd, 0x14, 0x97, 0x98, 0xe8, 0x53, 0x4d, 0xc0}};
  static constexpr GUID kIdxcoreAdapter = {0xf0db4c7f, 0xfe5a, 0x42a2, {0xbd, 0x62, 0xf2, 0xa6, 0xcf, 0x6f, 0xc8, 0x3e}};
  const LUID want = query_primary_adapter_luid();
  LUID got = {};
  IDXGIAdapter *dxgi = nullptr;
  if (SUCCEEDED(pAdapter->QueryInterface(kIdxgiAdapter, (void **)&dxgi)) && dxgi) {
    DXGI_ADAPTER_DESC desc = {};
    HRESULT hr = dxgi->GetDesc(&desc);
    dxgi->Release();
    if (FAILED(hr)) return hr;
    got = desc.AdapterLuid;
  } else {
    MinimalIDXCoreAdapter *core = nullptr;
    if (SUCCEEDED(pAdapter->QueryInterface(kIdxcoreAdapter, (void **)&core)) && core) {
      HRESULT hr = core->GetProperty(0u, sizeof(got), &got);
      core->Release();
      if (FAILED(hr)) return hr;
    } else {
      return E_INVALIDARG;
    }
  }
  if (got.LowPart != want.LowPart || got.HighPart != want.HighPart) return DXGI_ERROR_UNSUPPORTED;
  return S_OK;
}

}
#endif
