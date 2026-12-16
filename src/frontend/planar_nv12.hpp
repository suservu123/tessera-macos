#pragma once

#include "frontend.hpp"
#include "../common/formats.hpp"
#include <algorithm>
#include <cstdint>

namespace d3d12mtl {

inline bool is_nv12_format(DXGI_FORMAT f) { return f == DXGI_FORMAT_NV12; }

inline bool validate_nv12_desc(const D3D12_RESOURCE_DESC &d) {
  if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return false;
  if (d.Width == 0 || d.Height == 0 || d.Width > 16384 || d.Height > 16384) return false;
  if ((d.Width & 1ull) != 0 || (d.Height & 1u) != 0) return false;
  if (d.DepthOrArraySize == 0 || d.DepthOrArraySize > 2048) return false;
  if (d.MipLevels != 1) return false;
  if (d.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN) return false;
  if (d.SampleDesc.Count != 1 || d.SampleDesc.Quality != 0) return false;
  if (d.Flags & (D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) return false;
  if (d.Alignment != 0) {
    if (d.Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT) {
      if (d.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) return false;
      const uint64_t total_texels = (d.Width * (uint64_t)d.Height * 3ull / 2ull) * d.DepthOrArraySize;
      if (total_texels > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) return false;
    } else if (d.Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) {
      return false;
    }
  }
  return true;
}

inline bool nv12_view_format_ok(DXGI_FORMAT fmt, uint32_t plane) {
  if (plane == 0) return fmt == DXGI_FORMAT_R8_UNORM || fmt == DXGI_FORMAT_R8_UINT;
  if (plane == 1) return fmt == DXGI_FORMAT_R8G8_UNORM || fmt == DXGI_FORMAT_R8G8_UINT;
  return false;
}

inline uint32_t nv12_plane_mtl_format(uint32_t plane) {
  return plane == 1 ? mtlfmt::RG8Unorm : mtlfmt::R8Unorm;
}

inline uint32_t nv12_plane_width(const D3D12_RESOURCE_DESC &d, uint32_t plane) {
  return std::max<uint32_t>(1u, (uint32_t)(d.Width >> (plane ? 1u : 0u)));
}

inline uint32_t nv12_plane_height(const D3D12_RESOURCE_DESC &d, uint32_t plane) {
  return std::max<uint32_t>(1u, d.Height >> (plane ? 1u : 0u));
}

inline uint32_t nv12_plane_bpp(uint32_t plane) { return plane == 1 ? 2u : 1u; }

inline DXGI_FORMAT nv12_footprint_format(uint32_t plane) {
  return plane == 1 ? DXGI_FORMAT_R8G8_TYPELESS : DXGI_FORMAT_R8_TYPELESS;
}

inline uint64_t nv12_plane0_heap_stride(const D3D12_RESOURCE_DESC &d) {
  const uint64_t y_bytes = std::max<uint64_t>(1ull, d.Width * (uint64_t)d.Height * d.DepthOrArraySize);
  return (y_bytes + 65535ull) & ~65535ull;
}

}
