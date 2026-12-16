#pragma once

#include "frontend.hpp"
#include <cstddef>
#include <cstdint>

namespace d3d12mtl {

bool validate_rootsig_cover(const RootSignature *rs, const D3D12_SHADER_BYTECODE &bc, uint32_t stage_visibility);

}
