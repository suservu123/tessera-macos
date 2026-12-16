#include "d3d11_swapchain.hpp"
#include "d3d11_backbuffer.hpp"
#include "com/com_guid.hpp"
#include "config/config.hpp"
#include "d3d11_private.h"
#include "dxgi_interfaces.h"
#include "dxgi_object.hpp"
#include "dxgi_output.hpp"
#include "d3d11_context.hpp"
#include "dxmt_context.hpp"
#include "dxmt_hud_state.hpp"
#include "dxmt_statistics.hpp"
#include "dxmt_presenter.hpp"
#include "log/log.hpp"
#include "d3d11_resource.hpp"
#include "d3d11_device.hpp"
#include "util_cpu_fence.hpp"
#include "util_env.hpp"
#include "util_string.hpp"
#include "util_win32_compat.h"
#include "util_hotpatch.h"
#include "wsi_monitor.hpp"
#include "wsi_platform_win32.hpp"
#include "wsi_window.hpp"
#include "dxmt_info.hpp"
#include "sha1/sha1_util.hpp"
#include <atomic>
#include <cfloat>
#include <format>
#include <vector>

#define CreateSwapChain CreateSwapChain_orig
#define final
#define private protected
#include "d3d11_swapchain.cpp"
#undef private
#undef final
#undef CreateSwapChain

namespace dxmt {

namespace {

static bool wine_emulates_modeset() {
  static const bool on = [] {
    char value[16] = {};
    DWORD size = sizeof(value);
    if (RegGetValueA(HKEY_CURRENT_USER, "Software\\Wine\\X11 Driver", "EmulateModeset", RRF_RT_REG_SZ, nullptr,
                     value, &size) != ERROR_SUCCESS)
      return false;
    char c = value[0];
    return c == 'y' || c == 'Y' || c == 't' || c == 'T' || c == '1';
  }();
  return on;
}

template <bool EnableMetalFX>
class MTLD3D11SwapChainExt : public MTLD3D11SwapChain<EnableMetalFX> {
public:
  MTLD3D11SwapChainExt(IDXGIFactory1 *pFactory, MTLD3D11Device *pDevice, IMTLDXGIDevice *pDXGIDevice, HWND hWnd,
                       const DXGI_SWAP_CHAIN_DESC1 *pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc)
      : MTLD3D11SwapChain<EnableMetalFX>(pFactory, pDevice, pDXGIDevice, hWnd, pDesc, pFullscreenDesc) {
    rebuild_ring_buffers();
  }

  HRESULT STDMETHODCALLTYPE GetBuffer(UINT buffer_idx, REFIID riid, void **surface) override {
    if (!surface) return E_POINTER;
    *surface = nullptr;
    const bool seq = (this->desc_.SwapEffect == DXGI_SWAP_EFFECT_SEQUENTIAL ||
                      this->desc_.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL);
    const UINT accessible = seq ? (UINT)ring_buffers_.size() : 1u;
    if (buffer_idx >= accessible || buffer_idx >= (UINT)ring_buffers_.size()) return DXGI_ERROR_INVALID_CALL;
    return ring_buffers_[buffer_idx]->QueryInterface(riid, surface);
  }

  HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format,
                                          UINT flags) override {
    for (size_t i = 0; i < ring_buffers_.size(); i++) {
      if (ring_buffers_[i] && BackBufferHasOutstandingRefs(ring_buffers_[i].ptr(), i == 0 ? 2u : 1u))
        return DXGI_ERROR_INVALID_CALL;
    }
    if (BufferCount != 0) this->desc_.BufferCount = BufferCount;
    if (Width == 0 || Height == 0) {
      wsi::getWindowSize(this->hWnd, &this->desc_.Width, &this->desc_.Height);
    } else {
      this->desc_.Width = Width;
      this->desc_.Height = Height;
    }
    if (Format != DXGI_FORMAT_UNKNOWN) {
      if (ConvertSwapChainFormat(Format) != WMTPixelFormatInvalid) this->desc_.Format = Format;
    }
    this->desc_.Flags = flags;
    if (this->desc_.Width == 0 || this->desc_.Height == 0) {
      this->backbuffer_desc_.Width = 1;
      this->backbuffer_desc_.Height = 1;
    } else {
      this->backbuffer_desc_.Width = this->desc_.Width;
      this->backbuffer_desc_.Height = this->desc_.Height;
    }
    this->backbuffer_desc_.Format = this->desc_.Format;
    this->ApplyLayerProps();
    return rebuild_ring_buffers();
  }

  HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL Fullscreen, IDXGIOutput *pTarget) override {
    const bool temp_flag = Fullscreen && !(this->desc_.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH) &&
                           wine_emulates_modeset();
    if (temp_flag) this->desc_.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    HRESULT hr = MTLD3D11SwapChain<EnableMetalFX>::SetFullscreenState(Fullscreen, pTarget);
    if (temp_flag) this->desc_.Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    return hr;
  }

  HRESULT STDMETHODCALLTYPE Present(UINT sync_interval, UINT flags) override {
    return Present1(sync_interval, flags, nullptr);
  }

  HRESULT STDMETHODCALLTYPE Present1(UINT SyncInterval, UINT PresentFlags,
                                     const DXGI_PRESENT_PARAMETERS *pPresentParameters) override {
    HRESULT hr = MTLD3D11SwapChain<EnableMetalFX>::Present1(SyncInterval, PresentFlags, pPresentParameters);
    if (SUCCEEDED(hr) && !(PresentFlags & DXGI_PRESENT_TEST) && alloc_rings_.size() > 1u) {
      const UINT n = (UINT)alloc_rings_.size();
      ring_head_ = (ring_head_ + 1u) % n;
      std::vector<Rc<Texture>> texs;
      std::vector<Rc<TextureAllocation>> next_allocs;
      texs.reserve(n);
      next_allocs.reserve(n);
      for (UINT i = 0; i < n; i++) {
        texs.push_back(ring_buffers_[i]->texture());
        next_allocs.push_back(alloc_rings_[i][(ring_head_ + i) % n]);
      }
      std::unique_lock<d3d11_device_mutex> lock(this->device_->mutex);
      auto &cmd_queue = this->device_->GetDXMTDevice().queue();
      auto chunk = cmd_queue.CurrentChunk();
      chunk->emitcc([texs = std::move(texs), next_allocs = std::move(next_allocs)](ArgumentEncodingContext &) mutable {
        for (size_t i = 0; i < texs.size(); i++) {
          texs[i]->rename(std::move(next_allocs[i]));
        }
      });
    }
    return hr;
  }

private:
  HRESULT rebuild_ring_buffers() {
    this->backbuffer_ = nullptr;
    ring_buffers_.clear();
    alloc_rings_.clear();
    ring_head_ = 0u;
    this->backbuffer_desc_.MiscFlags =
        (this->desc_.Flags & DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE) ? D3D11_RESOURCE_MISC_GDI_COMPATIBLE : 0u;
    const bool seq = (this->desc_.SwapEffect == DXGI_SWAP_EFFECT_SEQUENTIAL ||
                      this->desc_.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL);
    HRESULT hr = CreateSwapChainBackBufferRing(this->device_, &this->backbuffer_desc_, this->desc_.BufferCount,
                                               this->desc_.BufferUsage, seq, ring_buffers_, alloc_rings_);
    if (FAILED(hr) || ring_buffers_.empty()) return FAILED(hr) ? hr : E_FAIL;
    this->backbuffer_ = ring_buffers_[0];
    if constexpr (EnableMetalFX) {
      D3D11_TEXTURE2D_DESC1 upscaled_desc_ = this->backbuffer_desc_;
      upscaled_desc_.Height *= this->scale_factor;
      upscaled_desc_.Width *= this->scale_factor;
      this->upscaled_backbuffer_ = nullptr;
      if (FAILED(dxmt::CreateDeviceTexture2D(
              this->device_, &upscaled_desc_, nullptr,
              reinterpret_cast<ID3D11Texture2D1 **>(&this->upscaled_backbuffer_)))) {
        return E_FAIL;
      }
      WMTFXSpatialScalerInfo info;
      info.input_height = this->desc_.Height;
      info.input_width = this->desc_.Width;
      info.output_height = this->desc_.Height * this->scale_factor;
      info.output_width = this->desc_.Width * this->scale_factor;
      info.color_format = this->backbuffer_->texture()->pixelFormat();
      info.output_format = this->upscaled_backbuffer_->texture()->pixelFormat();
      this->metalfx_scaler = new SpatialScaler(this->device_->GetMTLDevice(), info);
    }
    return S_OK;
  }

  std::vector<Com<D3D11ResourceCommon, false>> ring_buffers_;
  std::vector<std::vector<Rc<TextureAllocation>>> alloc_rings_;
  UINT ring_head_ = 0u;
};

}

HRESULT CreateSwapChain(IDXGIFactory1 *pFactory, MTLD3D11Device *pDevice, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
                        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc, IDXGISwapChain1 **ppSwapChain) {
  if (pDesc == NULL) return DXGI_ERROR_INVALID_CALL;
  if (ppSwapChain == NULL) return DXGI_ERROR_INVALID_CALL;
  InitReturnPtr(ppSwapChain);

  DWORD window_process_id;
  GetWindowThreadProcessId(hWnd, &window_process_id);
  if (GetProcessId(GetCurrentProcess()) != window_process_id) return E_FAIL;

  Com<IMTLDXGIDevice> layer_factory;
  if (FAILED(pDevice->QueryInterface(IID_PPV_ARGS(&layer_factory)))) return E_FAIL;
  if (ConvertSwapChainFormat(pDesc->Format) == WMTPixelFormatInvalid) return E_INVALIDARG;
  if (env::getEnvVar("DXMT_METALFX_SPATIAL_SWAPCHAIN") == "1") {
    if (pDevice->GetMTLDevice().supportsFXSpatialScaler()) {
      *ppSwapChain = new MTLD3D11SwapChainExt<true>(pFactory, pDevice, layer_factory.ptr(), hWnd, pDesc, pFullscreenDesc);
      return S_OK;
    }
  }
  *ppSwapChain = new MTLD3D11SwapChainExt<false>(pFactory, pDevice, layer_factory.ptr(), hWnd, pDesc, pFullscreenDesc);
  return S_OK;
}

}
