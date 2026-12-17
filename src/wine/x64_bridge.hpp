#pragma once

#if defined(__arm64ec__) || defined(_M_ARM64EC)
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <cstdint>
#include "d3d12mtl_abi.h"

namespace d3d12mtl {

struct X64FrontendTable {
  HRESULT(WINAPI *pD3D12CreateDevice)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
  HRESULT(WINAPI *pD3D12GetDebugInterface)(REFIID, void **);
  HRESULT(WINAPI *pD3D12CreateRootSignatureDeserializer)(LPCVOID, SIZE_T, REFIID, void **);
  HRESULT(WINAPI *pD3D12CreateVersionedRootSignatureDeserializer)(LPCVOID, SIZE_T, REFIID, void **);
  HRESULT(WINAPI *pD3D12EnableExperimentalFeatures)(UINT, const IID *, void *, UINT *);
  HRESULT(WINAPI *pD3D12GetInterface)(REFCLSID, REFIID, void **);
  HRESULT(WINAPI *pD3D12SerializeRootSignature)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION,
                                                ID3DBlob **, ID3DBlob **);
  HRESULT(WINAPI *pD3D12SerializeVersionedRootSignature)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *, ID3DBlob **,
                                                         ID3DBlob **);
  uint64_t (*pd3d12mtl_debug_backend_calls)(void);
  HRESULT(WINAPI *pd3d12mtl_create_swapchain)(IUnknown *, IDXGIFactory *, HWND, const DXGI_SWAP_CHAIN_DESC1 *,
                                              IDXGISwapChain1 **);
  HRESULT(WINAPI *pd3d12mtl_create_swapchain_fs)(IUnknown *, IDXGIFactory *, HWND, const DXGI_SWAP_CHAIN_DESC1 *,
                                                 const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *, IDXGISwapChain1 **);
  HRESULT(WINAPI *pd3d12mtl_create_swapchain_composition)(IUnknown *, IDXGIFactory *, const DXGI_SWAP_CHAIN_DESC1 *,
                                                          IDXGISwapChain1 **);
  BOOL(WINAPI *pd3d12mtl_hwnd_flip_acquire)(HWND);
  void(WINAPI *pd3d12mtl_hwnd_flip_release)(HWND);
  HRESULT(WINAPI *pd3d12mtl_adapter_info)(d3dmtl_device_create *);
  HRESULT(WINAPI *pd3d12mtl_wait_vblank)(uint32_t);
  void(WINAPI *pd3d12mtl_set_output_color_space)(int);
  void(WINAPI *pd3d12mtl_set_reflex_latency)(int);
  uint32_t(WINAPI *pd3d12mtl_get_present_hold_us)(uint64_t *);
  void(WINAPI *pd3d12mtl_set_reflex_mode)(int);
  void(WINAPI *pd3d12mtl_note_reflex_sleep)(uint32_t);
  HRESULT(WINAPI *pd3d12mtl_on12_export_resource)(IUnknown *, char[64], uint8_t *, uint64_t *, D3D12_RESOURCE_DESC *,
                                                  D3D12_HEAP_TYPE *);
  HRESULT(WINAPI *pd3d12mtl_on12_export_fence)(IUnknown *, char[64]);
};

const X64FrontendTable *x64_frontend();

}

#define D3D12MTL_X64_FWD(fn, ...)                                                                                      \
  do {                                                                                                                 \
    if (const auto *_xf = ::d3d12mtl::x64_frontend(); _xf && _xf->p##fn) return _xf->p##fn(__VA_ARGS__);               \
  } while (0)
#else
#define D3D12MTL_X64_FWD(fn, ...) ((void)0)
#endif
