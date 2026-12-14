#pragma once
#include "frontend.hpp"

namespace d3d12mtl {

bool is_valid_dxgi_format_enum(DXGI_FORMAT f);
bool is_typeless_dxgi_format(DXGI_FORMAT f);
bool is_srgb_dxgi_format(DXGI_FORMAT f);
bool is_uint_dxgi_format(DXGI_FORMAT f);
bool is_sint_dxgi_format(DXGI_FORMAT f);
inline bool is_integer_dxgi_format(DXGI_FORMAT f) { return is_uint_dxgi_format(f) || is_sint_dxgi_format(f); }
bool is_depth_stencil_dxgi_format(DXGI_FORMAT f);
bool is_depth_family_dxgi_format(DXGI_FORMAT f);
bool is_planar_depth_dxgi_format(DXGI_FORMAT f);
bool is_depth_plane_view_only_format(DXGI_FORMAT f);
bool is_renderable_rt_format(DXGI_FORMAT f);
bool is_display_dxgi_format(DXGI_FORMAT f);
bool is_typed_uav_dxgi_format(DXGI_FORMAT f);
uint32_t dxgi_format_family(DXGI_FORMAT f);
uint32_t msaa_quality_levels(DXGI_FORMAT f, UINT sample_count);
HRESULT query_dxgi_format_support(DXGI_FORMAT fmt, D3D12_FORMAT_SUPPORT1 &s1, D3D12_FORMAT_SUPPORT2 &s2);
HRESULT query_dxgi_format_plane_count(DXGI_FORMAT fmt, UINT8 &planes);
bool can_resource_have_depth_stencil(DXGI_FORMAT fmt);
bool can_resource_have_render_target(DXGI_FORMAT fmt);

} // namespace d3d12mtl
