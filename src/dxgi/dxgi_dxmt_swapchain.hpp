#pragma once
#include "dxgi_common.hpp"

namespace d3d12mtl {

HRESULT dxmt_create_swapchain_hwnd(IDXGIFactory *parent_factory, IDXGIFactory2 *dxmt_factory, IUnknown *device,
                                   HWND hwnd, const DXGI_SWAP_CHAIN_DESC1 *desc,
                                   const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fs_desc, IDXGIOutput *restrict_output,
                                   IDXGISwapChain1 **out);

HRESULT dxmt_create_swapchain_legacy(IDXGIFactory *parent_factory, IDXGIFactory2 *dxmt_factory, IUnknown *device,
                                     DXGI_SWAP_CHAIN_DESC *desc, IDXGISwapChain **out);

HRESULT dxmt_create_swapchain_composition(IDXGIFactory *parent_factory, IDXGIFactory2 *dxmt_factory, IUnknown *device,
                                          const DXGI_SWAP_CHAIN_DESC1 *desc, IDXGIOutput *restrict_output,
                                          IDXGISwapChain1 **out);

}
