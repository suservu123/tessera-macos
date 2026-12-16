#define CreateBuffer CreateBuffer_orig
#include "d3d11_buffer.cpp"
#undef CreateBuffer
#include "dxmt_interop_adopt.hpp"
#include "d3d11_on12.hpp"

namespace dxmt {

class D3D11MappableDefaultBuffer : public D3D11Buffer {
public:
  D3D11MappableDefaultBuffer(const D3D11_BUFFER_DESC *pDesc, const D3D11_BUFFER_DESC *pCtorDesc,
                             MTLD3D11Device *device)
      : D3D11Buffer(pCtorDesc, nullptr, device) {
    this->desc.BindFlags = pDesc->BindFlags;
  }
};

HRESULT CreateBuffer(MTLD3D11Device *pDevice, const D3D11_BUFFER_DESC *pDesc,
                     const D3D11_SUBRESOURCE_DATA *pInitialData, ID3D11Buffer **ppBuffer) {
  if (pDesc && pDesc->Usage == D3D11_USAGE_DEFAULT && pDesc->CPUAccessFlags != 0 &&
      (pDesc->BindFlags & kD3D11OutputBindFlags) && !pInitialData) {
    D3D11_BUFFER_DESC ctor_desc = *pDesc;
    ctor_desc.BindFlags &= ~kD3D11OutputBindFlags;
    *ppBuffer = reinterpret_cast<ID3D11Buffer *>(ref(new D3D11MappableDefaultBuffer(pDesc, &ctor_desc, pDevice)));
    return S_OK;
  }
  return CreateBuffer_orig(pDevice, pDesc, pInitialData, ppBuffer);
}

class D3D11On12Buffer : public D3D11Buffer {
public:
  D3D11On12Buffer(const D3D11_BUFFER_DESC *pDesc, const D3D11_BUFFER_DESC *pCtorDesc, MTLD3D11Device *device)
      : D3D11Buffer(pCtorDesc, nullptr, device) {
    this->desc.BindFlags = pDesc->BindFlags;
  }

  Rc<DynamicBuffer> dynamicBuffer(UINT *pBufferLength, UINT *pBindFlags) final {
    if (pBufferLength) *pBufferLength = desc.ByteWidth;
    if (pBindFlags) *pBindFlags = desc.BindFlags;
    return {};
  }
};

HRESULT CreateOn12WrappedBuffer(MTLD3D11Device *pDevice, const D3D11_BUFFER_DESC *pDesc,
                                obj_handle_t mtl_buf, const WMTBufferInfo &mtl_info,
                                REFIID riid, void **ppBuffer) {
  InitReturnPtr(ppBuffer);
  if (!pDevice || !pDesc || !mtl_buf) return E_INVALIDARG;
  D3D11_BUFFER_DESC ctor_desc = *pDesc;
  ctor_desc.Usage = D3D11_USAGE_DEFAULT;
  ctor_desc.BindFlags = 0;
  Com<D3D11On12Buffer> buf;
  {
    ScopedAdoptBuffer adopt(mtl_buf, mtl_info);
    buf = ref(new D3D11On12Buffer(pDesc, &ctor_desc, pDevice));
  }
  return buf->QueryInterface(riid, ppBuffer);
}

}
