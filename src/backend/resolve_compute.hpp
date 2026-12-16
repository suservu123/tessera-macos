#pragma once

#include "backend.hpp"
#include <functional>

namespace d3d12mtl::backend {

bool encode_compute_resolve(
    Device *dev, Queue *queue, id<MTL4ComputeCommandEncoder> enc,
    const d3dmtl_cmd_resolve *c,
    bool pred_enabled, uint64_t pred_va, uint32_t pred_op,
    const std::function<uint64_t(size_t, size_t, void **)> &alloc_up,
    bool *used_dispatch, bool *used_blit);

}
