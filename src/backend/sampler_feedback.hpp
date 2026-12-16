#pragma once

#include "backend.hpp"
#include "../../include/d3d12mtl_abi.h"

namespace d3d12mtl::backend {

void feedback_device_cleanup(Device *d);
bool feedback_resolve(Device *d, id<MTL4ComputeCommandEncoder> enc, id<MTL4ArgumentTable> aux_args,
                      const d3dmtl_cmd_resolve_feedback *cmd,
                      uint64_t (^alloc_fn)(uint64_t, uint64_t, void **, id<MTLBuffer> *, uint64_t *));

}
