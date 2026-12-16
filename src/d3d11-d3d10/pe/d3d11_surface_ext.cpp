#include "d3d11_surface.hpp"
#include "com/com_object.hpp"
#include "d3d11_resource.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace dxmt {

namespace {

struct GdiSurfaceState {
  HDC dc = nullptr;
  HBITMAP bmp = nullptr;
  HGDIOBJ old_bmp = nullptr;
  void *bits = nullptr;
  UINT width = 0;
  UINT height = 0;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

std::mutex g_gdi_mu;
std::unordered_map<const D3D11DXGISurface *, GdiSurfaceState> g_gdi_states;

}

D3D11DXGISurface::D3D11DXGISurface(ID3D11Resource *pResource)
    : resource_(pResource), subresource_(0), surface_from_subresource_(false) {}

D3D11DXGISurface::D3D11DXGISurface(ID3D11Resource *pParentResource, UINT Subresource)
    : resource_(pParentResource), subresource_(Subresource), surface_from_subresource_(true) {}

ULONG STDMETHODCALLTYPE D3D11DXGISurface::AddRef() { return resource_->AddRef(); }

ULONG STDMETHODCALLTYPE D3D11DXGISurface::Release() { return resource_->Release(); }

HRESULT STDMETHODCALLTYPE D3D11DXGISurface::QueryInterface(REFIID riid, void **ppvObject) {
  InitReturnPtr(ppvObject);
  if (surface_from_subresource_) {
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIDeviceSubObject) ||
        riid == __uuidof(IDXGISurface) || riid == __uuidof(IDXGISurface1) || riid == __uuidof(IDXGISurface2)) {
      *ppvObject = ref(this);
      return S_OK;
    }
    return E_NOINTERFACE;
  }
  return resource_->QueryInterface(riid, ppvObject);
}

HRESULT STDMETHODCALLTYPE D3D11DXGISurface::GetPrivateData(REFGUID Name, UINT *pDataSize, void *pData) {
  return resource_->GetPrivateData(Name, pDataSize, pData);
}

HRESULT STDMETHODCALLTYPE D3D11DXGISurface::SetPrivateData(REFGUID Name, UINT DataSize, const void *pData) {
  return resource_->SetPrivateData(Name, DataSize, pData);
}

HRESULT STDMETHODCALLTYPE D3D11DXGISurface::SetPrivateDataInterface(REFGUID Name, const IUnknown *pUnknown) {
  return resource_->SetPrivateDataInterface(Name, pUnknown);
}

HRESULT STDMETHODCALLTYPE D3D11DXGISurface::GetParent(REFIID riid, void **ppParent) {
  return GetDevice(riid, ppParent);
}

HRESULT STDMETHODCALLTYPE D3D11DXGISurface::GetDevice(REFIID riid, void **ppDevice) {
  Com<ID3D11Device> device;
  resource_->GetDevice(&device);
  return device->QueryInterface(riid, ppDevice);
}

HRESULT STDMETHODCALLTYPE D3D11DXGISurface::GetDesc(DXGI_SURFACE_DESC *pDesc) {
  auto d3d11_resource = GetResourceCommon(resource_);
  if (!pDesc) return DXGI_ERROR_INVALID_CALL;
  union {
    D3D11_BUFFER_DESC Buffer;
    D3D11_TEXTURE1D_DESC Texture1D;
    D3D11_TEXTURE2D_DESC Texture2D;
    D3D11_TEXTURE3D_DESC Texture3D;
  } desc;
  D3D11_RESOURCE_DIMENSION dimension;
  d3d11_resource->GetDesc(&desc);
  d3d11_resource->GetType(&dimension);

  if (surface_from_subresource_) {
    if (d3d11_resource->texture()) {
      switch (dimension) {
      case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
        pDesc->Width = std::max(1u, desc.Texture1D.Width >> (subresource_ % desc.Texture1D.MipLevels));
        pDesc->Height = 1u;
        pDesc->Format = desc.Texture1D.Format;
        pDesc->SampleDesc = {1, 0};
        return S_OK;
      case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
        pDesc->Width = std::max(1u, desc.Texture2D.Width >> (subresource_ % desc.Texture2D.MipLevels));
        pDesc->Height = std::max(1u, desc.Texture2D.Height >> (subresource_ % desc.Texture2D.MipLevels));
        pDesc->Format = desc.Texture2D.Format;
        pDesc->SampleDesc = desc.Texture2D.SampleDesc;
        return S_OK;
      case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
        pDesc->Width = std::max(1u, desc.Texture3D.Width >> (subresource_ % desc.Texture3D.MipLevels));
        pDesc->Height = std::max(1u, desc.Texture3D.Height >> (subresource_ % desc.Texture3D.MipLevels));
        pDesc->Format = desc.Texture3D.Format;
        pDesc->SampleDesc = {1, 0};
        return S_OK;
      default:
        return DXGI_ERROR_INVALID_CALL;
      }
    }
    if (d3d11_resource->buffer()) {
      pDesc->Width = desc.Buffer.ByteWidth;
      pDesc->Height = 1u;
      pDesc->Format = DXGI_FORMAT_UNKNOWN;
      pDesc->SampleDesc = {1, 0};
      return S_OK;
    }
    return DXGI_ERROR_INVALID_CALL;
  }

  if (d3d11_resource->texture()) {
    switch (dimension) {
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
      pDesc->Width = desc.Texture1D.Width;
      pDesc->Height = 1u;
      pDesc->Format = desc.Texture1D.Format;
      pDesc->SampleDesc = {1, 0};
      return S_OK;
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
      pDesc->Width = desc.Texture2D.Width;
      pDesc->Height = desc.Texture2D.Height;
      pDesc->Format = desc.Texture2D.Format;
      pDesc->SampleDesc = desc.Texture2D.SampleDesc;
      return S_OK;
    case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
      pDesc->Width = desc.Texture3D.Width;
      pDesc->Height = desc.Texture3D.Height;
      pDesc->Format = desc.Texture3D.Format;
      pDesc->SampleDesc = {1, 0};
      return S_OK;
    default:
      return DXGI_ERROR_INVALID_CALL;
    }
  }
  return DXGI_ERROR_INVALID_CALL;
}

HRESULT STDMETHODCALLTYPE D3D11DXGISurface::Map(DXGI_MAPPED_RECT *pLockedRect, UINT MapFlags) {
  Com<ID3D11Device> device;
  Com<ID3D11DeviceContext> context;
  resource_->GetDevice(&device);
  device->GetImmediateContext(&context);
  if (pLockedRect) {
    pLockedRect->Pitch = 0;
    pLockedRect->pBits = nullptr;
  }
  D3D11_MAP map_type;
  if ((MapFlags & DXGI_MAP_READ) && (MapFlags & DXGI_MAP_WRITE)) map_type = D3D11_MAP_READ_WRITE;
  else if (MapFlags & DXGI_MAP_READ) map_type = D3D11_MAP_READ;
  else if ((MapFlags & DXGI_MAP_WRITE) && (MapFlags & DXGI_MAP_DISCARD)) map_type = D3D11_MAP_WRITE_DISCARD;
  else if (MapFlags & DXGI_MAP_WRITE) map_type = D3D11_MAP_WRITE;
  else return DXGI_ERROR_INVALID_CALL;
  D3D11_MAPPED_SUBRESOURCE sr;
  HRESULT hr = context->Map(resource_, subresource_, map_type, 0, pLockedRect ? &sr : nullptr);
  if (hr != S_OK) return hr;
  pLockedRect->Pitch = sr.RowPitch;
  pLockedRect->pBits = reinterpret_cast<unsigned char *>(sr.pData);
  return hr;
}

HRESULT STDMETHODCALLTYPE D3D11DXGISurface::Unmap() {
  Com<ID3D11Device> device;
  Com<ID3D11DeviceContext> context;
  resource_->GetDevice(&device);
  device->GetImmediateContext(&context);
  context->Unmap(resource_, subresource_);
  return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11DXGISurface::GetDC(BOOL Discard, HDC *phdc) {
  if (!phdc) return DXGI_ERROR_INVALID_CALL;
  *phdc = nullptr;

  auto *res = GetResourceCommon(resource_);
  if (!res) return DXGI_ERROR_INVALID_CALL;
  D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
  res->GetType(&dim);
  if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return DXGI_ERROR_INVALID_CALL;

  D3D11_TEXTURE2D_DESC desc = {};
  res->GetDesc(&desc);
  if (!(desc.MiscFlags & D3D11_RESOURCE_MISC_GDI_COMPATIBLE)) return DXGI_ERROR_INVALID_CALL;
  if (desc.SampleDesc.Count != 1) return DXGI_ERROR_INVALID_CALL;
  if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM && desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
    return DXGI_ERROR_INVALID_CALL;

  {
    std::lock_guard<std::mutex> lk(g_gdi_mu);
    if (g_gdi_states.find(this) != g_gdi_states.end()) return DXGI_ERROR_INVALID_CALL;
  }

  HDC dc = CreateCompatibleDC(nullptr);
  if (!dc) return E_OUTOFMEMORY;

  BITMAPINFO bmi = {};
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = (LONG)desc.Width;
  bmi.bmiHeader.biHeight = -(LONG)desc.Height;
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;

  void *bits = nullptr;
  HBITMAP bmp = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!bmp || !bits) {
    if (bmp) DeleteObject(bmp);
    DeleteDC(dc);
    return E_OUTOFMEMORY;
  }
  HGDIOBJ old_bmp = SelectObject(dc, bmp);

  if (!Discard) {
    Com<ID3D11Device> dev;
    Com<ID3D11DeviceContext> ctx;
    resource_->GetDevice(&dev);
    if (dev) dev->GetImmediateContext(&ctx);
    if (dev && ctx) {
      D3D11_TEXTURE2D_DESC sdesc = desc;
      sdesc.MipLevels = 1;
      sdesc.ArraySize = 1;
      sdesc.Usage = D3D11_USAGE_STAGING;
      sdesc.BindFlags = 0;
      sdesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      sdesc.MiscFlags = 0;
      Com<ID3D11Texture2D> staging;
      if (SUCCEEDED(dev->CreateTexture2D(&sdesc, nullptr, &staging)) && staging) {
        ctx->CopySubresourceRegion(staging.ptr(), 0, 0, 0, 0, resource_, subresource_, nullptr);
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        if (SUCCEEDED(ctx->Map(staging.ptr(), 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData) {
          const UINT row_bytes = desc.Width * 4u;
          for (UINT y = 0; y < desc.Height; y++) {
            std::memcpy(reinterpret_cast<uint8_t *>(bits) + (size_t)y * row_bytes,
                        reinterpret_cast<const uint8_t *>(mapped.pData) + (size_t)y * mapped.RowPitch, row_bytes);
          }
          ctx->Unmap(staging.ptr(), 0);
        }
      }
    }
  }

  {
    std::lock_guard<std::mutex> lk(g_gdi_mu);
    g_gdi_states[this] = {dc, bmp, old_bmp, bits, desc.Width, desc.Height, desc.Format};
  }
  *phdc = dc;
  return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11DXGISurface::ReleaseDC(RECT *pDirtyRect) {
  GdiSurfaceState st = {};
  {
    std::lock_guard<std::mutex> lk(g_gdi_mu);
    auto it = g_gdi_states.find(this);
    if (it == g_gdi_states.end()) return DXGI_ERROR_INVALID_CALL;
    st = it->second;
    g_gdi_states.erase(it);
  }

  GdiFlush();
  if (st.bits && st.width && st.height) {
    Com<ID3D11Device> dev;
    Com<ID3D11DeviceContext> ctx;
    resource_->GetDevice(&dev);
    if (dev) dev->GetImmediateContext(&ctx);
    if (ctx) {
      const UINT row_bytes = st.width * 4u;
      if (pDirtyRect) {
        LONG x0 = pDirtyRect->left < 0 ? 0 : pDirtyRect->left;
        LONG y0 = pDirtyRect->top < 0 ? 0 : pDirtyRect->top;
        LONG x1 = pDirtyRect->right > (LONG)st.width ? (LONG)st.width : pDirtyRect->right;
        LONG y1 = pDirtyRect->bottom > (LONG)st.height ? (LONG)st.height : pDirtyRect->bottom;
        if (x1 > x0 && y1 > y0) {
          D3D11_BOX box = {(UINT)x0, (UINT)y0, 0u, (UINT)x1, (UINT)y1, 1u};
          const uint8_t *src = reinterpret_cast<const uint8_t *>(st.bits) + (size_t)y0 * row_bytes + (size_t)x0 * 4u;
          ctx->UpdateSubresource(resource_, subresource_, &box, src, row_bytes, row_bytes * st.height);
        }
      } else {
        ctx->UpdateSubresource(resource_, subresource_, nullptr, st.bits, row_bytes, row_bytes * st.height);
      }
    }
  }

  if (st.dc) {
    if (st.old_bmp) SelectObject(st.dc, st.old_bmp);
    DeleteDC(st.dc);
  }
  if (st.bmp) DeleteObject(st.bmp);
  return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11DXGISurface::GetResource(REFIID riid, void **ppParentResource,
                                                        UINT *pSubresourceIndex) {
  if (!ppParentResource) return E_POINTER;
  InitReturnPtr(ppParentResource);
  HRESULT hr = resource_->QueryInterface(riid, ppParentResource);
  if (SUCCEEDED(hr)) *pSubresourceIndex = subresource_;
  return hr;
}

}
