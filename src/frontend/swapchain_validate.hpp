#pragma once

#include <dxgi1_6.h>
#include <mutex>
#include <unordered_set>

namespace d3d12mtl {

static inline bool is_flip_swap_effect(DXGI_SWAP_EFFECT e) {
  return e == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL || e == DXGI_SWAP_EFFECT_FLIP_DISCARD;
}

class SwapChainHwndRegistry {
public:
  static SwapChainHwndRegistry &instance() {
    static SwapChainHwndRegistry *reg = new SwapChainHwndRegistry();
    return *reg;
  }

  bool acquire(HWND hwnd) {
    if (!hwnd) return true;
    std::lock_guard<std::mutex> g(lock_);
    return active_.insert(hwnd).second;
  }

  void release(HWND hwnd) {
    if (!hwnd) return;
    std::lock_guard<std::mutex> g(lock_);
    active_.erase(hwnd);
  }

private:
  std::mutex lock_;
  std::unordered_set<HWND> active_;
};

static inline bool is_d3d12_flip_swapchain_format(DXGI_FORMAT f) {
  return f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM ||
         f == DXGI_FORMAT_R10G10B10A2_UNORM || f == DXGI_FORMAT_R16G16B16A16_FLOAT;
}

static inline HRESULT validate_d3d12_swapchain_desc(const DXGI_SWAP_CHAIN_DESC1 &d) {
  if (d.BufferCount < 2 || d.BufferCount > DXGI_MAX_SWAP_CHAIN_BUFFERS) return DXGI_ERROR_INVALID_CALL;
  if (!is_flip_swap_effect(d.SwapEffect)) return DXGI_ERROR_INVALID_CALL;
  if (!is_d3d12_flip_swapchain_format(d.Format)) return DXGI_ERROR_INVALID_CALL;
  if (d.SampleDesc.Count != 1 || d.SampleDesc.Quality != 0) return DXGI_ERROR_INVALID_CALL;
  if (d.Width > 16384 || d.Height > 16384) return DXGI_ERROR_INVALID_CALL;
  return S_OK;
}

static inline HRESULT validate_d3d12_present(UINT sync_interval, UINT flags, const DXGI_SWAP_CHAIN_DESC1 &desc,
                                             bool fullscreen) {
  if (sync_interval > 4) return DXGI_ERROR_INVALID_CALL;
  constexpr UINT kKnownFlags = DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_SEQUENCE | DXGI_PRESENT_RESTART |
                               DXGI_PRESENT_DO_NOT_WAIT | DXGI_PRESENT_STEREO_PREFER_RIGHT |
                               DXGI_PRESENT_STEREO_TEMPORARY_MONO | DXGI_PRESENT_RESTRICT_TO_OUTPUT |
                               DXGI_PRESENT_USE_DURATION | DXGI_PRESENT_ALLOW_TEARING;
  if (flags & ~kKnownFlags) return DXGI_ERROR_INVALID_CALL;
  if ((flags & DXGI_PRESENT_STEREO_PREFER_RIGHT) && !desc.Stereo) return DXGI_ERROR_INVALID_CALL;
  if (flags & DXGI_PRESENT_STEREO_TEMPORARY_MONO) return DXGI_ERROR_INVALID_CALL;
  if (flags & DXGI_PRESENT_RESTRICT_TO_OUTPUT) return DXGI_ERROR_INVALID_CALL;
  if (flags & DXGI_PRESENT_USE_DURATION) return DXGI_ERROR_INVALID_CALL;
  if (flags & DXGI_PRESENT_ALLOW_TEARING) {
    if (sync_interval != 0 || fullscreen || !(desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING))
      return DXGI_ERROR_INVALID_CALL;
  }
  return S_OK;
}

static inline HRESULT validate_d3d12_present_params(const DXGI_PRESENT_PARAMETERS *p) {
  if (!p) return S_OK;
  if (p->DirtyRectsCount > 0 && !p->pDirtyRects) return DXGI_ERROR_INVALID_CALL;
  if (p->pScrollOffset && !p->pScrollRect) return DXGI_ERROR_INVALID_CALL;
  return S_OK;
}

}
