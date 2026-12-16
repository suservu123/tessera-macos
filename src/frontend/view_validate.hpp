#pragma once
#include "frontend.hpp"

namespace d3d12mtl {

bool can_cast_texture_view_format(DXGI_FORMAT res_fmt, DXGI_FORMAT view_fmt, bool relaxed_castable,
                                  DXGI_FORMAT *resolved_out = nullptr);
bool validate_texture_srv(const Resource *r, const D3D12_SHADER_RESOURCE_VIEW_DESC *desc,
                          uint32_t &lvl0, uint32_t &nlvl, uint32_t &sl0, uint32_t &nsl, DXGI_FORMAT &resolved_fmt,
                          uint32_t *plane_out = nullptr);
bool validate_texture_uav(const Resource *r, const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc,
                          uint32_t &lvl, uint32_t &sl0, uint32_t &nsl, DXGI_FORMAT &resolved_fmt,
                          uint32_t *plane_out = nullptr);
bool validate_texture_rtv(const Resource *r, const D3D12_RENDER_TARGET_VIEW_DESC *desc,
                          uint32_t &lvl, uint32_t &sl0, uint32_t &nsl, DXGI_FORMAT &resolved_fmt,
                          uint32_t *plane_out = nullptr);
bool validate_texture_dsv(const Resource *r, const D3D12_DEPTH_STENCIL_VIEW_DESC *desc,
                          uint32_t &lvl, uint32_t &sl0, uint32_t &nsl, DXGI_FORMAT &resolved_fmt);

}
