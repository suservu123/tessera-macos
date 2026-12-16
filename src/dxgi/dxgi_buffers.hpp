#pragma once
#include "dxgi_common.hpp"
#include <vector>

namespace d3d12mtl {

bool is_valid_swap_effect(DXGI_SWAP_EFFECT e);
bool is_flip_effect(DXGI_SWAP_EFFECT e);
bool is_sequential_effect(DXGI_SWAP_EFFECT e);
bool is_flip_format(DXGI_FORMAT f);
bool is_gdi_format(DXGI_FORMAT f);

UINT query_device_max_dim(IUnknown *device);
bool device_supports_display_format(IUnknown *device, DXGI_FORMAT fmt);

HRESULT validate_swapchain_create_desc(IUnknown *device, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1 *desc,
                                       bool composition);
HRESULT validate_swapchain_resize_args(IUnknown *device, const DXGI_SWAP_CHAIN_DESC1 &desc, bool composition,
                                       UINT max_dim, UINT count, UINT width, UINT height, DXGI_FORMAT format,
                                       UINT flags);
HRESULT validate_resize_buffers1_arrays(IUnknown *device, const DXGI_SWAP_CHAIN_DESC1 &desc, UINT count,
                                        const UINT *node_masks, IUnknown *const *present_queues);
HRESULT validate_present_args(UINT sync_interval, UINT flags, const DXGI_SWAP_CHAIN_DESC1 &desc, bool fullscreen,
                              bool has_restrict_output);

bool validate_get_buffer_index(const DXGI_SWAP_CHAIN_DESC1 &desc, UINT idx);
bool gdi_present_enabled_fast();
bool flip_hwnd_acquire(HWND hwnd);
void flip_hwnd_release(HWND hwnd);

class SwapChainBufferTracker final {
public:
  void snapshot(IDXGISwapChain *inner, const DXGI_SWAP_CHAIN_DESC1 &desc);
  bool has_outstanding_refs(IDXGISwapChain *inner, IUnknown *stereo_tex = nullptr) const;
  void clear();

private:
  std::vector<int64_t> base_refs_;
};

}
