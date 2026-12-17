#pragma once

#include <cstddef>
#include <cstdint>
#include "d3d12mtl_abi.h"

namespace d3d12mtl::backend {

struct Pipeline;

void pso_promote_if_pending(Pipeline *p);
void pso_promote_stream_batch(const d3dmtl_stream *streams, uint32_t count);

}
