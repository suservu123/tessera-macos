#pragma once
#include "frontend.hpp"

namespace d3d12mtl {

bool is_planar_dxgi_format(DXGI_FORMAT f);

bool validate_castable_resource(const D3D12_RESOURCE_DESC &desc, D3D12_BARRIER_LAYOUT initial_layout,
                                bool check_layout, UINT32 num_castable, const DXGI_FORMAT *castable);

}
