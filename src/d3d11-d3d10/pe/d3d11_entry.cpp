#include "d3d11_on12.hpp"
#define D3D11On12CreateDevice D3D11On12CreateDevice_stub
#include "d3d11.cpp"
#undef D3D11On12CreateDevice

namespace dxmt {

extern "C" HRESULT __stdcall D3D11On12CreateDevice(
    IUnknown *pDevice, UINT Flags, const D3D_FEATURE_LEVEL *pFeatureLevels,
    UINT FeatureLevels, IUnknown *const *ppCommandQueues, UINT NumQueues,
    UINT NodeMask, ID3D11Device **ppDevice,
    ID3D11DeviceContext **ppImmediateContext,
    D3D_FEATURE_LEVEL *pChosenFeatureLevel) {
  return D3D11On12CreateDeviceImpl(pDevice, Flags, pFeatureLevels, FeatureLevels,
                                   ppCommandQueues, NumQueues, NodeMask, ppDevice,
                                   ppImmediateContext, pChosenFeatureLevel);
}

}
