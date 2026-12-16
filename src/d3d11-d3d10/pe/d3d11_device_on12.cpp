#include "d3d11_on12.hpp"
#include "sha1/sha1_util.hpp"
#include "com/com_guid.hpp"
#include "d3d11_fence.hpp"
#include "d3d11_input_layout.hpp"
#include "d3d11_interfaces.hpp"
#include "d3d11_multithread.hpp"
#include "d3d11_pipeline.hpp"
#include "d3d11_class_linkage.hpp"
#include "d3d11_inspection.hpp"
#include "d3d11_context.hpp"
#include "d3d11_context_state.hpp"
#include "d3d11_device.hpp"
#include "d3d11_pipeline_cache.hpp"
#include "d3d11_private.h"
#include "d3d11_query.hpp"
#include "d3d11_swapchain.hpp"
#include "d3d11_state_object.hpp"
#include "dxgi_interfaces.h"
#include "../d3d10/d3d10_buffer.hpp"
#include "../d3d10/d3d10_util.hpp"
#include "dxmt_command_queue.hpp"
#include "dxmt_device.hpp"
#include "dxmt_format.hpp"
#include "ftl.hpp"
#include "d3d11_resource.hpp"
#include "dxgi_object.hpp"
#include <memory>
#include "d3d11_4.h"
#include "util_win32_compat.h"

#define CreateD3D11Device CreateD3D11Device_orig
#define final
#include "../d3d10/d3d10_device.hpp"
#define private public
#define D3D11_CREATE_DEVICE_VIDEO_SUPPORT 0u
#include "d3d11_device.cpp"
#undef D3D11_CREATE_DEVICE_VIDEO_SUPPORT
#undef private
#undef final
#undef CreateD3D11Device

namespace dxmt {

namespace {

class MTLD3D10DeviceFixed final : public MTLD3D10Device {
public:
  MTLD3D10DeviceFixed(MTLD3D11Device *d3d11_dev, IMTLD3D11DeviceContext *d3d11_ctx)
      : MTLD3D10Device(d3d11_dev, d3d11_ctx), dev11_(d3d11_dev) {}

  HRESULT STDMETHODCALLTYPE CreateRenderTargetView(ID3D10Resource *pResource,
                                                   const D3D10_RENDER_TARGET_VIEW_DESC *pDesc,
                                                   ID3D10RenderTargetView **ppRTView) override {
    InitReturnPtr(ppRTView);
    if (!pResource) return E_INVALIDARG;
    Com<ID3D11Resource> res11;
    if (FAILED(pResource->QueryInterface(IID_PPV_ARGS(&res11))) || !res11) return E_INVALIDARG;
    Com<ID3D11RenderTargetView> d3d11_view;
    HRESULT hr = dev11_->CreateRenderTargetView(
        res11.ptr(),
        reinterpret_cast<const D3D11_RENDER_TARGET_VIEW_DESC *>(pDesc),
        ppRTView ? &d3d11_view : nullptr);
    if (hr != S_OK) return hr;
    return ppRTView ? d3d11_view->QueryInterface(IID_PPV_ARGS(ppRTView)) : hr;
  }

private:
  MTLD3D11Device *dev11_;
};

}

class MTLD3D11DXGIDeviceOn12 : public MTLD3D11DXGIDevice {
public:
  MTLD3D11DXGIDeviceOn12(std::unique_ptr<Device> &&device, IMTLDXGIAdapter *adapter,
                         D3D_FEATURE_LEVEL feature_level, UINT feature_flags)
      : MTLD3D11DXGIDevice(std::move(device), adapter, feature_level, feature_flags) {
    d3d11_device_.d3d10_ =
        std::make_unique<MTLD3D10DeviceFixed>(&d3d11_device_, d3d11_device_.context_.get());
  }

  ~MTLD3D11DXGIDeviceOn12() override { On12DetachDevice(this); }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override {
    if (ppvObject == nullptr) return E_POINTER;
    HRESULT hr = On12QueryInterface(this, riid, ppvObject);
    if (hr != E_NOINTERFACE) return hr;
    return MTLD3D11DXGIDevice::QueryInterface(riid, ppvObject);
  }
};

Com<IMTLDXGIDevice> CreateD3D11Device(std::unique_ptr<Device> &&device, IMTLDXGIAdapter *adapter,
                                      D3D_FEATURE_LEVEL feature_level, UINT feature_flags) {
  return Com<IMTLDXGIDevice>::transfer(
      new MTLD3D11DXGIDeviceOn12(std::move(device), adapter, feature_level, feature_flags));
}

}
