#pragma once

#include "d3d11_device.hpp"
#include "d3d11_resource.hpp"
#include <vector>

namespace dxmt {

HRESULT CreateSwapChainBackBufferRing(
    MTLD3D11Device *pDevice, const D3D11_TEXTURE2D_DESC1 *pDesc, UINT count, DXGI_USAGE base_usage, bool sequential,
    std::vector<Com<D3D11ResourceCommon, false>> &out_buffers,
    std::vector<std::vector<Rc<TextureAllocation>>> &out_rings);

bool BackBufferHasOutstandingRefs(D3D11ResourceCommon *buf, uint32_t expected_private);

}
