#include "dxmt_format.hpp"
#define MTLQueryDXGIFormat MTLQueryDXGIFormat_orig
#include "dxmt_format.cpp"
#undef MTLQueryDXGIFormat

namespace dxmt {

int32_t
MTLQueryDXGIFormat(WMT::Device device, uint32_t format, MTL_DXGI_FORMAT_DESC &description) {
  if (format == DXGI_FORMAT_NV12) {
    description.PixelFormat = WMTPixelFormatR8Unorm;
    description.AttributeFormat = WMTAttributeFormatInvalid;
    description.BytesPerTexel = 1;
    description.PlanarCount = 2;
    description.Flag = 0;
    return S_OK;
  }
  if (format == DXGI_FORMAT_R32G32B32_TYPELESS) {
    description.PixelFormat = WMTPixelFormatRGBA32Uint;
    description.AttributeFormat = WMTAttributeFormatInvalid;
    description.BytesPerTexel = 12;
    description.PlanarCount = 1;
    description.Flag = MTL_DXGI_FORMAT_TYPELESS;
    return S_OK;
  }
  if (format == DXGI_FORMAT_R32G32B32_UINT) {
    description.PixelFormat = WMTPixelFormatRGBA32Uint;
    description.AttributeFormat = WMTAttributeFormatUInt3;
    description.BytesPerTexel = 12;
    description.PlanarCount = 1;
    description.Flag = 0;
    return S_OK;
  }
  if (format == DXGI_FORMAT_R32G32B32_SINT) {
    description.PixelFormat = WMTPixelFormatRGBA32Sint;
    description.AttributeFormat = WMTAttributeFormatInt3;
    description.BytesPerTexel = 12;
    description.PlanarCount = 1;
    description.Flag = 0;
    return S_OK;
  }
  if (format == DXGI_FORMAT_R32G32B32_FLOAT) {
    description.PixelFormat = WMTPixelFormatRGBA32Float;
    description.AttributeFormat = WMTAttributeFormatFloat3;
    description.BytesPerTexel = 12;
    description.PlanarCount = 1;
    description.Flag = 0;
    return S_OK;
  }
  return MTLQueryDXGIFormat_orig(device, format, description);
}

}
