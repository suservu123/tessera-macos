#pragma once

#include <d3d12.h>
#include <d3d11_4.h>
#include <d3d11on12.h>
#include "d3d11_device.hpp"
#include "winemetal.h"

namespace dxmt {

HRESULT CreateFenceFromSharedEvent(MTLD3D11Device *pDevice, WMT::Reference<WMT::SharedEvent> ev,
                                   ID3D11Fence **ppFence);

HRESULT CreateOn12WrappedTexture2D(MTLD3D11Device *pDevice, const D3D11_TEXTURE2D_DESC1 *pDesc,
                                   obj_handle_t mtl_tex, const WMTTextureInfo &mtl_info,
                                   REFIID riid, void **ppTexture);

HRESULT CreateOn12WrappedBuffer(MTLD3D11Device *pDevice, const D3D11_BUFFER_DESC *pDesc,
                                obj_handle_t mtl_buf, const WMTBufferInfo &mtl_info,
                                REFIID riid, void **ppBuffer);

HRESULT On12QueryInterface(IMTLDXGIDevice *container, REFIID riid, void **ppvObject);
void On12DetachDevice(IMTLDXGIDevice *container);

HRESULT D3D11On12CreateDeviceImpl(IUnknown *pDevice, UINT Flags, const D3D_FEATURE_LEVEL *pFeatureLevels,
                                  UINT FeatureLevels, IUnknown *const *ppCommandQueues, UINT NumQueues,
                                  UINT NodeMask, ID3D11Device **ppDevice,
                                  ID3D11DeviceContext **ppImmediateContext,
                                  D3D_FEATURE_LEVEL *pChosenFeatureLevel);

}
