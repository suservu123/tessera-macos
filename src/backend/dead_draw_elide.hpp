#pragma once

#include <cstdint>
#include "d3d12mtl_abi.h"

namespace d3d12mtl::backend {

void dead_draw_elide_streams(const d3dmtl_stream *streams, uint32_t count);

}
