#pragma once

#include "backend.hpp"
#include "dxil_desc_sidecar.hpp"
#include "../../include/d3d12mtl_sidecar.h"

#include <cstdint>
#include <vector>

namespace d3d12mtl::backend {

uint32_t sidecar_register_call(const d3dmtl_sidecar_register *a);
void sidecar_device_cleanup(Device *d);
bool sidecar_lookup_heap(Device *d, uint64_t heap_gpu, uint64_t *out_sc_gpu, uint32_t *out_slots);
uint64_t sidecar_residency_pool_va(Device *d);
bool sidecar_lookup_sparse_buf(Device *d, uint64_t va, uint32_t *out_pool_off, uint32_t *out_byte_off);
uint64_t sidecar_build_static_sampler_buf(Device *d, const d3dmtl_static_sampler *samplers, uint32_t count,
                                          id<MTLBuffer> *out_buf);

}
