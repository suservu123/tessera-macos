#pragma once
#include "backend.hpp"
#include <cstdint>

struct IRRootSignature;

namespace d3d12mtl::backend {

struct RtStateObject;

IRRootSignature *rootsig_get_ir(RootSignature *rs);
uint64_t rootsig_get_static_va(RootSignature *rs);
uint64_t rootsig_get_content_key(RootSignature *rs);

uint32_t rt_pso_create(d3dmtl_rt_pso_create *a);
uint32_t rt_pso_destroy(const d3dmtl_rt_pso_destroy *a);
void dxr_device_cleanup(Device *d);

typedef uint64_t (*DxrAllocFn)(void *ctx, size_t size, size_t align, void **cpu);

void dxr_dispatch_rays(Device *d, Queue *q, id<MTL4ComputeCommandEncoder> enc, RtStateObject *rt_pso,
                       const d3dmtl_cmd_dispatch_rays *c, uint64_t grs_va, uint64_t res_heap, uint64_t smp_heap,
                       uint64_t pred_va, uint32_t pred_op, DxrAllocFn alloc_fn, void *alloc_ctx);

void dxr_execute_indirect_rays(Device *d, Queue *q, id<MTL4ComputeCommandEncoder> enc, RtStateObject *rt_pso,
                               const d3dmtl_cmd_execute_indirect *c, uint64_t grs_va, uint32_t grs_size,
                               uint64_t res_heap, uint64_t smp_heap, uint64_t pred_va, uint32_t pred_op,
                               DxrAllocFn alloc_fn, void *alloc_ctx);

}
