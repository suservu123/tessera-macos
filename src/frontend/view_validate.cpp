#include "view_validate.hpp"
#include "format_caps.hpp"
#include "planar_nv12.hpp"

#include <algorithm>

namespace d3d12mtl {

bool can_cast_texture_view_format(DXGI_FORMAT res_fmt, DXGI_FORMAT view_fmt, bool relaxed_castable,
                                  DXGI_FORMAT *resolved_out) {
  DXGI_FORMAT eff = (view_fmt == DXGI_FORMAT_UNKNOWN) ? res_fmt : view_fmt;
  if (resolved_out) *resolved_out = eff;
  if (eff == DXGI_FORMAT_UNKNOWN || !is_valid_dxgi_format_enum(eff)) return false;
  if (is_typeless_dxgi_format(eff) && !is_depth_plane_view_only_format(eff)) return false;

  if (eff == res_fmt) return true;

  const uint32_t fam_res = dxgi_format_family(res_fmt);
  const uint32_t fam_view = dxgi_format_family(eff);
  if (fam_res != 0 && fam_res == fam_view) return true;

  if (!relaxed_castable) return false;

  FormatInfo fi_res = format_info(res_fmt);
  FormatInfo fi_view = format_info(eff);
  if (!fi_res.mtl || !fi_view.mtl) return false;
  return fi_res.bytes == fi_view.bytes;
}

namespace {
bool check_slice_range(uint32_t total_slices, UINT first, UINT count, uint32_t &out_first, uint32_t &out_count) {
  if (first >= total_slices) return false;
  uint32_t n = (count == UINT(-1)) ? (total_slices - first) : count;
  if (n == 0 || first + n > total_slices) return false;
  out_first = first;
  out_count = n;
  return true;
}

bool check_mip_range(uint32_t total_mips, UINT most, UINT count, uint32_t &out_first, uint32_t &out_count) {
  if (most >= total_mips || count == 0) return false;
  uint32_t n = (count == UINT(-1)) ? (total_mips - most) : count;
  if (n == 0 || most + n > total_mips) return false;
  out_first = most;
  out_count = n;
  return true;
}
}

bool validate_texture_srv(const Resource *r, const D3D12_SHADER_RESOURCE_VIEW_DESC *desc,
                          uint32_t &lvl0, uint32_t &nlvl, uint32_t &sl0, uint32_t &nsl, DXGI_FORMAT &resolved_fmt,
                          uint32_t *plane_out) {
  if (plane_out) *plane_out = 0;
  if (!r || r->is_buffer()) return false;
  const auto &rd = r->desc();
  if (rd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) return false;
  uint32_t plane = 0;
  if (desc) {
    if (desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) plane = desc->Texture2D.PlaneSlice;
    else if (desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) plane = desc->Texture2DArray.PlaneSlice;
  }
  if (plane >= r->plane_count()) return false;
  if (plane_out) *plane_out = plane;
  if (r->is_nv12()) {
    if (!desc) return false;
    if (desc->ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D && desc->ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2DARRAY)
      return false;
    if (!nv12_view_format_ok(desc->Format, plane)) return false;
    resolved_fmt = desc->Format;
  } else {
    if (!can_cast_texture_view_format(rd.Format, desc ? desc->Format : DXGI_FORMAT_UNKNOWN, r->force_format_view, &resolved_fmt))
      return false;
    if (is_depth_stencil_dxgi_format(resolved_fmt) && desc && desc->Format != DXGI_FORMAT_UNKNOWN)
      return false;
  }

  const uint32_t total_mips = std::max<uint32_t>(1, rd.MipLevels);
  const uint32_t total_slices = r->array_size();
  lvl0 = 0; nlvl = total_mips; sl0 = 0; nsl = total_slices;
  if (!desc) return true;

  switch (desc->ViewDimension) {
  case D3D12_SRV_DIMENSION_TEXTURE1D:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D) return false;
    nsl = 1;
    return check_mip_range(total_mips, desc->Texture1D.MostDetailedMip, desc->Texture1D.MipLevels, lvl0, nlvl);
  case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D) return false;
    return check_mip_range(total_mips, desc->Texture1DArray.MostDetailedMip, desc->Texture1DArray.MipLevels, lvl0, nlvl) &&
           check_slice_range(total_slices, desc->Texture1DArray.FirstArraySlice, desc->Texture1DArray.ArraySize, sl0, nsl);
  case D3D12_SRV_DIMENSION_TEXTURE2D:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.SampleDesc.Count > 1) return false;
    nsl = 1;
    return check_mip_range(total_mips, desc->Texture2D.MostDetailedMip, desc->Texture2D.MipLevels, lvl0, nlvl);
  case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.SampleDesc.Count > 1) return false;
    return check_mip_range(total_mips, desc->Texture2DArray.MostDetailedMip, desc->Texture2DArray.MipLevels, lvl0, nlvl) &&
           check_slice_range(total_slices, desc->Texture2DArray.FirstArraySlice, desc->Texture2DArray.ArraySize, sl0, nsl);
  case D3D12_SRV_DIMENSION_TEXTURE2DMS:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.SampleDesc.Count < 1) return false;
    nsl = 1;
    return true;
  case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.SampleDesc.Count < 1) return false;
    return check_slice_range(total_slices, desc->Texture2DMSArray.FirstArraySlice, desc->Texture2DMSArray.ArraySize, sl0, nsl);
  case D3D12_SRV_DIMENSION_TEXTURE3D:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) return false;
    return check_mip_range(total_mips, desc->Texture3D.MostDetailedMip, desc->Texture3D.MipLevels, lvl0, nlvl);
  case D3D12_SRV_DIMENSION_TEXTURECUBE:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.SampleDesc.Count > 1 || total_slices < 6) return false;
    nsl = 6;
    return check_mip_range(total_mips, desc->TextureCube.MostDetailedMip, desc->TextureCube.MipLevels, lvl0, nlvl);
  case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.SampleDesc.Count > 1 || desc->TextureCubeArray.NumCubes == 0)
      return false;
    if (!check_mip_range(total_mips, desc->TextureCubeArray.MostDetailedMip, desc->TextureCubeArray.MipLevels, lvl0, nlvl))
      return false;
    return check_slice_range(total_slices, desc->TextureCubeArray.First2DArrayFace, desc->TextureCubeArray.NumCubes * 6, sl0, nsl);
  default:
    return false;
  }
}

bool is_d3d_uav_32bit_typeless_cast(DXGI_FORMAT res_fmt, DXGI_FORMAT view_fmt) {
  if (view_fmt != DXGI_FORMAT_R32_UINT && view_fmt != DXGI_FORMAT_R32_SINT && view_fmt != DXGI_FORMAT_R32_FLOAT)
    return false;
  switch (res_fmt) {
  case DXGI_FORMAT_R10G10B10A2_TYPELESS:
  case DXGI_FORMAT_R8G8B8A8_TYPELESS:
  case DXGI_FORMAT_B8G8R8A8_TYPELESS:
  case DXGI_FORMAT_B8G8R8X8_TYPELESS:
  case DXGI_FORMAT_R16G16_TYPELESS:
  case DXGI_FORMAT_R32_TYPELESS:
    return true;
  default:
    return false;
  }
}

bool validate_texture_uav(const Resource *r, const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc,
                          uint32_t &lvl, uint32_t &sl0, uint32_t &nsl, DXGI_FORMAT &resolved_fmt,
                          uint32_t *plane_out) {
  if (plane_out) *plane_out = 0;
  if (!r || r->is_buffer()) return false;
  const auto &rd = r->desc();
  if (!(rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return false;
  uint32_t plane = 0;
  if (desc) {
    if (desc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D) plane = desc->Texture2D.PlaneSlice;
    else if (desc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) plane = desc->Texture2DArray.PlaneSlice;
  }
  if (plane >= r->plane_count()) return false;
  if (plane_out) *plane_out = plane;
  const DXGI_FORMAT req_fmt = desc ? desc->Format : DXGI_FORMAT_UNKNOWN;
  if (r->is_nv12()) {
    if (!desc) return false;
    if (desc->ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D && desc->ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2DARRAY)
      return false;
    if (!nv12_view_format_ok(req_fmt, plane)) return false;
    resolved_fmt = req_fmt;
  } else {
    if (!can_cast_texture_view_format(rd.Format, req_fmt, r->force_format_view, &resolved_fmt)) {
      if (!is_d3d_uav_32bit_typeless_cast(rd.Format, req_fmt)) return false;
      resolved_fmt = req_fmt;
    }
    if (!is_typed_uav_dxgi_format(resolved_fmt)) return false;
  }

  const uint32_t total_mips = std::max<uint32_t>(1, rd.MipLevels);
  const uint32_t total_slices = r->array_size();
  lvl = 0; sl0 = 0;
  nsl = rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? (uint32_t)rd.DepthOrArraySize : total_slices;
  if (!desc) return true;

  switch (desc->ViewDimension) {
  case D3D12_UAV_DIMENSION_TEXTURE1D:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D || desc->Texture1D.MipSlice >= total_mips) return false;
    lvl = desc->Texture1D.MipSlice; nsl = 1;
    return true;
  case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D || desc->Texture1DArray.MipSlice >= total_mips) return false;
    lvl = desc->Texture1DArray.MipSlice;
    return check_slice_range(total_slices, desc->Texture1DArray.FirstArraySlice, desc->Texture1DArray.ArraySize, sl0, nsl);
  case D3D12_UAV_DIMENSION_TEXTURE2D:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.SampleDesc.Count > 1 || desc->Texture2D.MipSlice >= total_mips)
      return false;
    lvl = desc->Texture2D.MipSlice; nsl = 1;
    return true;
  case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.SampleDesc.Count > 1 || desc->Texture2DArray.MipSlice >= total_mips)
      return false;
    lvl = desc->Texture2DArray.MipSlice;
    return check_slice_range(total_slices, desc->Texture2DArray.FirstArraySlice, desc->Texture2DArray.ArraySize, sl0, nsl);
  case D3D12_UAV_DIMENSION_TEXTURE3D: {
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D || desc->Texture3D.MipSlice >= total_mips) return false;
    lvl = desc->Texture3D.MipSlice;
    const uint32_t mip_d = std::max<uint32_t>(1, (uint32_t)rd.DepthOrArraySize >> lvl);
    uint32_t ws = 0, wc = 0;
    if (!check_slice_range(mip_d, desc->Texture3D.FirstWSlice, desc->Texture3D.WSize, ws, wc)) return false;
    sl0 = ws; nsl = wc;
    return true;
  }
  default:
    return false;
  }
}

bool validate_texture_rtv(const Resource *r, const D3D12_RENDER_TARGET_VIEW_DESC *desc,
                          uint32_t &lvl, uint32_t &sl0, uint32_t &nsl, DXGI_FORMAT &resolved_fmt,
                          uint32_t *plane_out) {
  if (plane_out) *plane_out = 0;
  if (!r || r->is_buffer()) return false;
  const auto &rd = r->desc();
  if (!(rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) return false;
  uint32_t plane = 0;
  if (desc) {
    if (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D) plane = desc->Texture2D.PlaneSlice;
    else if (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY) plane = desc->Texture2DArray.PlaneSlice;
  }
  if (plane >= r->plane_count()) return false;
  if (plane_out) *plane_out = plane;
  if (r->is_nv12()) {
    if (!desc) return false;
    if (desc->ViewDimension != D3D12_RTV_DIMENSION_TEXTURE2D && desc->ViewDimension != D3D12_RTV_DIMENSION_TEXTURE2DARRAY)
      return false;
    if (!nv12_view_format_ok(desc->Format, plane)) return false;
    resolved_fmt = desc->Format;
  } else {
    if (!can_cast_texture_view_format(rd.Format, desc ? desc->Format : DXGI_FORMAT_UNKNOWN, r->force_format_view, &resolved_fmt))
      return false;
    if (!is_renderable_rt_format(resolved_fmt)) return false;
  }

  const uint32_t total_mips = std::max<uint32_t>(1, rd.MipLevels);
  const uint32_t total_slices = r->array_size();
  lvl = 0; sl0 = 0;
  nsl = rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? (uint32_t)rd.DepthOrArraySize : total_slices;
  if (!desc) return true;

  switch (desc->ViewDimension) {
  case D3D12_RTV_DIMENSION_TEXTURE1D:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D || desc->Texture1D.MipSlice >= total_mips) return false;
    lvl = desc->Texture1D.MipSlice; nsl = 1;
    return true;
  case D3D12_RTV_DIMENSION_TEXTURE1DARRAY:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D || desc->Texture1DArray.MipSlice >= total_mips) return false;
    lvl = desc->Texture1DArray.MipSlice;
    return check_slice_range(total_slices, desc->Texture1DArray.FirstArraySlice, desc->Texture1DArray.ArraySize, sl0, nsl);
  case D3D12_RTV_DIMENSION_TEXTURE2D:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.SampleDesc.Count > 1 || desc->Texture2D.MipSlice >= total_mips)
      return false;
    lvl = desc->Texture2D.MipSlice; nsl = 1;
    return true;
  case D3D12_RTV_DIMENSION_TEXTURE2DARRAY:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.SampleDesc.Count > 1 || desc->Texture2DArray.MipSlice >= total_mips)
      return false;
    lvl = desc->Texture2DArray.MipSlice;
    return check_slice_range(total_slices, desc->Texture2DArray.FirstArraySlice, desc->Texture2DArray.ArraySize, sl0, nsl);
  case D3D12_RTV_DIMENSION_TEXTURE2DMS:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.SampleDesc.Count <= 1) return false;
    nsl = 1;
    return true;
  case D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.SampleDesc.Count <= 1) return false;
    return check_slice_range(total_slices, desc->Texture2DMSArray.FirstArraySlice, desc->Texture2DMSArray.ArraySize, sl0, nsl);
  case D3D12_RTV_DIMENSION_TEXTURE3D: {
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D || desc->Texture3D.MipSlice >= total_mips) return false;
    lvl = desc->Texture3D.MipSlice;
    const uint32_t mip_d = std::max<uint32_t>(1, (uint32_t)rd.DepthOrArraySize >> lvl);
    return check_slice_range(mip_d, desc->Texture3D.FirstWSlice, desc->Texture3D.WSize, sl0, nsl);
  }
  default:
    return false;
  }
}

bool validate_texture_dsv(const Resource *r, const D3D12_DEPTH_STENCIL_VIEW_DESC *desc,
                          uint32_t &lvl, uint32_t &sl0, uint32_t &nsl, DXGI_FORMAT &resolved_fmt) {
  if (!r || r->is_buffer()) return false;
  const auto &rd = r->desc();
  if (!(rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) return false;
  if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) return false;

  DXGI_FORMAT want = (desc && desc->Format != DXGI_FORMAT_UNKNOWN) ? desc->Format : rd.Format;
  if (want == DXGI_FORMAT_R32_TYPELESS) want = DXGI_FORMAT_D32_FLOAT;
  else if (want == DXGI_FORMAT_R16_TYPELESS) want = DXGI_FORMAT_D16_UNORM;
  else if (want == DXGI_FORMAT_R32G8X24_TYPELESS) want = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
  else if (want == DXGI_FORMAT_R24G8_TYPELESS) want = DXGI_FORMAT_D24_UNORM_S8_UINT;

  if (!is_depth_stencil_dxgi_format(want)) return false;
  if (!can_cast_texture_view_format(rd.Format, want, r->force_format_view, &resolved_fmt)) return false;
  if (!is_depth_stencil_dxgi_format(resolved_fmt)) return false;

  const uint32_t total_mips = std::max<uint32_t>(1, rd.MipLevels);
  const uint32_t total_slices = r->array_size();
  lvl = 0; sl0 = 0; nsl = total_slices;
  if (!desc) return true;

  switch (desc->ViewDimension) {
  case D3D12_DSV_DIMENSION_TEXTURE1D:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D || desc->Texture1D.MipSlice >= total_mips) return false;
    lvl = desc->Texture1D.MipSlice; nsl = 1;
    return true;
  case D3D12_DSV_DIMENSION_TEXTURE1DARRAY:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D || desc->Texture1DArray.MipSlice >= total_mips) return false;
    lvl = desc->Texture1DArray.MipSlice;
    return check_slice_range(total_slices, desc->Texture1DArray.FirstArraySlice, desc->Texture1DArray.ArraySize, sl0, nsl);
  case D3D12_DSV_DIMENSION_TEXTURE2D:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.SampleDesc.Count > 1 || desc->Texture2D.MipSlice >= total_mips)
      return false;
    lvl = desc->Texture2D.MipSlice; nsl = 1;
    return true;
  case D3D12_DSV_DIMENSION_TEXTURE2DARRAY:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.SampleDesc.Count > 1 || desc->Texture2DArray.MipSlice >= total_mips)
      return false;
    lvl = desc->Texture2DArray.MipSlice;
    return check_slice_range(total_slices, desc->Texture2DArray.FirstArraySlice, desc->Texture2DArray.ArraySize, sl0, nsl);
  case D3D12_DSV_DIMENSION_TEXTURE2DMS:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.SampleDesc.Count <= 1) return false;
    nsl = 1;
    return true;
  case D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY:
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.SampleDesc.Count <= 1) return false;
    return check_slice_range(total_slices, desc->Texture2DMSArray.FirstArraySlice, desc->Texture2DMSArray.ArraySize, sl0, nsl);
  default:
    return false;
  }
}

}
