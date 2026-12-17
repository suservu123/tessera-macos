#pragma once
#ifndef _WIN32
#error "DXGI objects exist only in the Wine (PE) build"
#endif

#include "../frontend/frontend.hpp"
#include "../common/formats.hpp"
#include <dxgi1_6.h>
#include "dxgi_stubs.hpp"

namespace d3d12mtl {

inline LUID primary_adapter_luid() {
  static const LUID cached = []() -> LUID {
    struct D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME {
      WCHAR DeviceName[CCHDEVICENAME];
      UINT hAdapter;
      LUID AdapterLuid;
      UINT VidPnSourceId;
    };
    struct D3DKMT_CLOSEADAPTER { UINT hAdapter; };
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
        memcpy(open.DeviceName, dev_name, sizeof(dev_name));
        if (open_fn(&open) == 0 && (open.AdapterLuid.LowPart || open.AdapterLuid.HighPart)) {
          if (close_fn && open.hAdapter) {
            D3DKMT_CLOSEADAPTER cl = {open.hAdapter};
            close_fn(&cl);
          }
          return open.AdapterLuid;
        }
      }
    }
    return LUID{0x4d544c34, 0};
  }();
  return cached;
}

template <class Stub> class DxgiObjectBase : public Stub {
public:
  void set_parent(IUnknown *parent) {
    if (parent) parent->AddRef();
    if (parent_) parent_->Release();
    parent_ = parent;
  }
  ~DxgiObjectBase() {
    for (auto &e : pd_)
      if (e.is_iface && e.iface) e.iface->Release();
    if (parent_) parent_->Release();
  }

  HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void **parent) override {
    if (!parent) return E_POINTER;
    *parent = nullptr;
    return parent_ ? parent_->QueryInterface(riid, parent) : E_NOINTERFACE;
  }
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT size, const void *data) override {
    if (!data && size) return DXGI_ERROR_INVALID_CALL;
    std::lock_guard<std::mutex> g(lock_);
    bool existed = false;
    for (size_t i = 0; i < pd_.size(); i++) {
      if (pd_[i].guid == guid) {
        if (pd_[i].is_iface && pd_[i].iface) pd_[i].iface->Release();
        pd_.erase(pd_.begin() + i);
        existed = true;
        break;
      }
    }
    if (!data) return existed ? S_OK : S_FALSE;
    PdEntry e;
    e.guid = guid;
    e.is_iface = false;
    e.iface = nullptr;
    if (size) e.bytes.assign((const uint8_t *)data, (const uint8_t *)data + size);
    pd_.push_back(std::move(e));
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown *object) override {
    std::lock_guard<std::mutex> g(lock_);
    IUnknown *nc = const_cast<IUnknown *>(object);
    if (nc) nc->AddRef();
    for (size_t i = 0; i < pd_.size(); i++) {
      if (pd_[i].guid == guid) {
        if (pd_[i].is_iface && pd_[i].iface) pd_[i].iface->Release();
        pd_.erase(pd_.begin() + i);
        break;
      }
    }
    PdEntry e;
    e.guid = guid;
    e.is_iface = true;
    e.iface = nc;
    pd_.push_back(std::move(e));
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT *size, void *data) override {
    std::lock_guard<std::mutex> g(lock_);
    if (!size) return E_INVALIDARG;
    for (auto &e : pd_) {
      if (e.guid != guid) continue;
      if (e.is_iface) {
        const UINT need = (UINT)sizeof(IUnknown *);
        if (!data) { *size = need; return S_OK; }
        if (*size < need) { *size = need; return DXGI_ERROR_MORE_DATA; }
        *size = need;
        if (e.iface) e.iface->AddRef();
        memcpy(data, &e.iface, need);
        return S_OK;
      }
      const UINT need = (UINT)e.bytes.size();
      if (!data) { *size = need; return S_OK; }
      if (*size < need) { *size = need; return DXGI_ERROR_MORE_DATA; }
      *size = need;
      if (need) memcpy(data, e.bytes.data(), need);
      return S_OK;
    }
    *size = 0;
    return DXGI_ERROR_NOT_FOUND;
  }

private:
  struct PdEntry {
    GUID guid;
    bool is_iface = false;
    IUnknown *iface = nullptr;
    std::vector<uint8_t> bytes;
  };
  IUnknown *parent_ = nullptr;
  std::mutex lock_;
  std::vector<PdEntry> pd_;
};

inline uint32_t layer_format(DXGI_FORMAT f, DXGI_COLOR_SPACE_TYPE cs = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709) {
  switch (f) {
  case DXGI_FORMAT_R8G8B8A8_UNORM:
  case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
  case DXGI_FORMAT_B8G8R8A8_UNORM:
  case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return mtlfmt::BGRA8Unorm;
  case DXGI_FORMAT_R10G10B10A2_UNORM:
    return cs == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ? mtlfmt::RGBA16Float : mtlfmt::BGR10A2Unorm;
  case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM: return mtlfmt::BGR10A2Unorm;
  case DXGI_FORMAT_R16G16B16A16_FLOAT: return mtlfmt::RGBA16Float;
  default: return 0;
  }
}

typedef HRESULT(WINAPI *PFN_d3d12mtl_create_swapchain)(IUnknown *queue, IDXGIFactory *factory, HWND hwnd,
                                                      const DXGI_SWAP_CHAIN_DESC1 *desc, IDXGISwapChain1 **out);
typedef HRESULT(WINAPI *PFN_d3d12mtl_create_swapchain_fs)(IUnknown *queue, IDXGIFactory *factory, HWND hwnd,
                                                         const DXGI_SWAP_CHAIN_DESC1 *desc,
                                                         const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fs_desc,
                                                         IDXGISwapChain1 **out);
typedef HRESULT(WINAPI *PFN_d3d12mtl_create_swapchain_composition)(IUnknown *queue, IDXGIFactory *factory,
                                                                   const DXGI_SWAP_CHAIN_DESC1 *desc,
                                                                   IDXGISwapChain1 **out);
typedef BOOL(WINAPI *PFN_d3d12mtl_hwnd_flip_acquire)(HWND hwnd);
typedef void(WINAPI *PFN_d3d12mtl_hwnd_flip_release)(HWND hwnd);
typedef HRESULT(WINAPI *PFN_d3d12mtl_adapter_info)(d3dmtl_device_create *out);
typedef HRESULT(WINAPI *PFN_d3d12mtl_wait_vblank)(uint32_t timeout_ms);

}
