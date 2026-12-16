#include "castable_validate.hpp"
#include "format_caps.hpp"
#include "../common/formats.hpp"

namespace d3d12mtl {

bool is_planar_dxgi_format(DXGI_FORMAT f) {
  if (is_planar_depth_dxgi_format(f)) return true;
  switch (f) {
  case DXGI_FORMAT_NV12:
  case DXGI_FORMAT_P010:
  case DXGI_FORMAT_P016:
  case DXGI_FORMAT_420_OPAQUE:
  case DXGI_FORMAT_YUY2:
  case DXGI_FORMAT_Y210:
  case DXGI_FORMAT_Y216:
  case DXGI_FORMAT_NV11:
  case DXGI_FORMAT_AI44:
  case DXGI_FORMAT_IA44:
  case DXGI_FORMAT_P8:
  case DXGI_FORMAT_A8P8:
  case DXGI_FORMAT_P208:
  case DXGI_FORMAT_V208:
  case DXGI_FORMAT_V408:
    return true;
  default:
    return false;
  }
}

bool validate_castable_resource(const D3D12_RESOURCE_DESC &desc, D3D12_BARRIER_LAYOUT initial_layout,
                                bool check_layout, UINT32 num_castable, const DXGI_FORMAT *castable) {
  if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
    if (check_layout && initial_layout != D3D12_BARRIER_LAYOUT_UNDEFINED) return false;
    if (num_castable > 0) {
      if (!castable) return false;
      for (UINT32 i = 0; i < num_castable; i++) {
        if (castable[i] != DXGI_FORMAT_UNKNOWN) return false;
      }
    }
    return true;
  }

  if (num_castable > 0 && !castable) return false;
  if (!is_valid_dxgi_format_enum(desc.Format) || desc.Format == DXGI_FORMAT_UNKNOWN) return false;
  if ((uint32_t)desc.Format == 189u || (uint32_t)desc.Format == 190u) return num_castable == 0;
  const FormatInfo rfi = format_info(desc.Format);
  if (!rfi.mtl) return false;
  const bool res_compressed = rfi.block > 1;

  bool any_rt = can_resource_have_render_target(desc.Format);
  bool any_ds = can_resource_have_depth_stencil(desc.Format);
  bool any_uav = !res_compressed && !is_depth_stencil_dxgi_format(desc.Format) && !is_planar_dxgi_format(desc.Format);

  for (UINT32 i = 0; i < num_castable; i++) {
    const DXGI_FORMAT cf = castable[i];
    if (cf == DXGI_FORMAT_UNKNOWN || !is_valid_dxgi_format_enum(cf)) return false;
    if (is_planar_dxgi_format(cf)) return false;
    const FormatInfo cfi = format_info(cf);
    if (!cfi.mtl) return false;
    if (cfi.bytes != rfi.bytes) return false;
    if (!res_compressed && cfi.block > 1) return false;
    if (can_resource_have_render_target(cf)) any_rt = true;
    if (can_resource_have_depth_stencil(cf)) any_ds = true;
    if (cfi.block == 1 && !is_depth_stencil_dxgi_format(cf)) any_uav = true;
  }

  if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) && !any_rt) return false;
  if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && (!any_ds || res_compressed)) return false;
  if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) && !any_uav) return false;
  return true;
}

}
