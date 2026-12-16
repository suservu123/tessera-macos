#include "d3d11_texture_device.cpp"
#include "dxmt_interop_adopt.hpp"
#include "d3d11_on12.hpp"
#include "d3d11_backbuffer.hpp"

namespace dxmt {

namespace {

class SwapChainBackBuffer final : public DeviceTexture<tag_texture_2d> {
public:
  SwapChainBackBuffer(const D3D11_TEXTURE2D_DESC1 *pDesc, Rc<Texture> &&u_texture, MTLD3D11Device *pDevice,
                      DXGI_USAGE dxgi_usage, bool read_only)
      : DeviceTexture<tag_texture_2d>(pDesc, std::move(u_texture), pDevice),
        dxgi_usage_(dxgi_usage),
        read_only_(read_only) {}

  HRESULT GetDXGIUsage(DXGI_USAGE *pUsage) override {
    if (!pUsage) return E_INVALIDARG;
    *pUsage = dxgi_usage_;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE CreateRenderTargetView(const D3D11_RENDER_TARGET_VIEW_DESC1 *pDesc,
                                                   ID3D11RenderTargetView1 **ppView) override {
    if (read_only_) return E_INVALIDARG;
    return DeviceTexture<tag_texture_2d>::CreateRenderTargetView(pDesc, ppView);
  }

  bool hasOutstandingRefs(uint32_t expected_private) const {
    return this->m_refCount.load(std::memory_order_acquire) > 0u ||
           this->m_refPrivate.load(std::memory_order_acquire) > expected_private;
  }

private:
  DXGI_USAGE dxgi_usage_;
  bool read_only_;
};

}

HRESULT CreateSwapChainBackBufferRing(
    MTLD3D11Device *pDevice, const D3D11_TEXTURE2D_DESC1 *pDesc, UINT count, DXGI_USAGE base_usage, bool sequential,
    std::vector<Com<D3D11ResourceCommon, false>> &out_buffers,
    std::vector<std::vector<Rc<TextureAllocation>>> &out_rings) {
  out_buffers.clear();
  out_rings.clear();
  if (!pDevice || !pDesc) return E_INVALIDARG;
  const UINT accessible = (sequential && count > 1u) ? count : 1u;

  WMTTextureInfo info;
  D3D11_TEXTURE2D_DESC1 finalDesc;
  if (FAILED(CreateMTLTextureDescriptor(pDevice, pDesc, &finalDesc, &info))) return E_INVALIDARG;

  Flags<TextureAllocationFlag> flags;
  flags.set(TextureAllocationFlag::GpuPrivate);

  if (accessible == 1u) {
    auto tex = Rc<Texture>(new Texture(info, pDevice->GetMTLDevice()));
    auto alloc = tex->allocate(flags);
    if (!alloc) return E_FAIL;
    tex->rename(std::move(alloc));
    const DXGI_USAGE u = base_usage | DXGI_USAGE_BACK_BUFFER | (sequential ? 0u : DXGI_USAGE_DISCARD_ON_PRESENT);
    auto *bb = new SwapChainBackBuffer(&finalDesc, std::move(tex), pDevice, u, false);
    bb->AddRefPrivate();
    Com<D3D11ResourceCommon, false> hold;
    hold = bb;
    bb->ReleasePrivate();
    out_buffers.push_back(std::move(hold));
    return S_OK;
  }

  std::vector<WMT::Reference<WMT::Texture>> raw_tex(accessible);
  std::vector<WMTTextureInfo> raw_info(accessible);
  for (UINT k = 0; k < accessible; k++) {
    raw_info[k] = info;
    raw_info[k].options = (WMTResourceOptions)(WMTResourceStorageModePrivate | WMTResourceHazardTrackingModeUntracked);
    raw_info[k].mach_port = 0;
    raw_tex[k] = pDevice->GetMTLDevice().newTexture(raw_info[k]);
    if (!raw_tex[k]) return E_FAIL;
  }

  out_buffers.reserve(accessible);
  out_rings.resize(accessible);
  for (UINT i = 0; i < accessible; i++) {
    auto tex = Rc<Texture>(new Texture(info, pDevice->GetMTLDevice()));
    out_rings[i].reserve(accessible);
    for (UINT k = 0; k < accessible; k++) {
      NSObject_retain(raw_tex[k].handle);
      ScopedAdoptTexture adopt(raw_tex[k].handle, raw_info[k]);
      auto alloc = tex->allocate(flags);
      if (!alloc) return E_FAIL;
      out_rings[i].push_back(std::move(alloc));
    }
    tex->rename(Rc(out_rings[i][i]));
    const DXGI_USAGE u = base_usage | DXGI_USAGE_BACK_BUFFER | (i ? DXGI_USAGE_READ_ONLY : 0u);
    auto *bb = new SwapChainBackBuffer(&finalDesc, std::move(tex), pDevice, u, i != 0u);
    bb->AddRefPrivate();
    Com<D3D11ResourceCommon, false> hold;
    hold = bb;
    bb->ReleasePrivate();
    out_buffers.push_back(std::move(hold));
  }
  return S_OK;
}

bool BackBufferHasOutstandingRefs(D3D11ResourceCommon *buf, uint32_t expected_private) {
  if (!buf) return false;
  auto *bb = dynamic_cast<SwapChainBackBuffer *>(buf);
  return bb ? bb->hasOutstandingRefs(expected_private) : false;
}

HRESULT CreateOn12WrappedTexture2D(MTLD3D11Device *pDevice, const D3D11_TEXTURE2D_DESC1 *pDesc,
                                   obj_handle_t mtl_tex, const WMTTextureInfo &mtl_info,
                                   REFIID riid, void **ppTexture) {
  InitReturnPtr(ppTexture);
  if (!pDevice || !pDesc || !mtl_tex) return E_INVALIDARG;
  WMTTextureInfo info;
  D3D11_TEXTURE2D_DESC1 finalDesc;
  if (FAILED(CreateMTLTextureDescriptor(pDevice, pDesc, &finalDesc, &info))) {
    NSObject_release(mtl_tex);
    return E_INVALIDARG;
  }
  info.gpu_resource_id = mtl_info.gpu_resource_id;
  auto texture = Rc<Texture>(new Texture(info, pDevice->GetMTLDevice()));
  Flags<TextureAllocationFlag> flags;
  flags.set(TextureAllocationFlag::GpuPrivate);
  if (!(finalDesc.BindFlags & (D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL)))
    flags.set(TextureAllocationFlag::ShaderReadonly);
  Rc<TextureAllocation> allocation;
  {
    ScopedAdoptTexture adopt(mtl_tex, mtl_info);
    allocation = texture->allocate(flags);
  }
  if (!allocation) return E_FAIL;
  texture->rename(std::move(allocation));
  Com<DeviceTexture<tag_texture_2d>> dev_tex = ref(new DeviceTexture<tag_texture_2d>(&finalDesc, std::move(texture), pDevice));
  return dev_tex->QueryInterface(riid, ppTexture);
}

}
