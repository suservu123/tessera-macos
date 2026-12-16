#pragma once

#include "frontend.hpp"
#include "../../include/d3d12mtl_sidecar.h"

namespace d3d12mtl {

void sidecar_register_heap(Device *dev, void *cpu_base, uint64_t gpu_base, uint32_t num_descs, uint32_t inc,
                           void *sc_cpu, uint64_t sc_gpu, D3D12_DESCRIPTOR_HEAP_TYPE type);
void sidecar_unregister_heap(Device *dev, void *cpu_base, uint64_t gpu_base);

void sidecar_clear_slot(D3D12_CPU_DESCRIPTOR_HANDLE dest);
void sidecar_copy_slots(SIZE_T dst_ptr, SIZE_T src_ptr, UINT count, UINT inc);

void sidecar_write_srv(D3D12_CPU_DESCRIPTOR_HANDLE dest, Resource *r, const D3D12_SHADER_RESOURCE_VIEW_DESC *desc,
                       DXGI_FORMAT resolved_fmt, uint32_t lvl0, uint32_t nlvl, uint32_t sl0, uint32_t nsl,
                       float min_lod);
void sidecar_write_feedback_uav_raw(D3D12_CPU_DESCRIPTOR_HANDLE dest, uint32_t width, uint32_t height, uint32_t slices,
                                    uint32_t mips, uint32_t rw, uint32_t rh, uint32_t grid_x, uint32_t grid_y,
                                    uint32_t slice_words, uint32_t encoded_offset, bool is_used, bool paired);
void sidecar_write_buffer_srv(D3D12_CPU_DESCRIPTOR_HANDLE dest, Resource *r, uint64_t first_elem,
                              uint32_t num_elems, uint32_t elem_stride);
void sidecar_write_sampler(D3D12_CPU_DESCRIPTOR_HANDLE dest, const D3D12_SAMPLER_DESC *desc);
void sidecar_write_sampler2(D3D12_CPU_DESCRIPTOR_HANDLE dest, const D3D12_SAMPLER_DESC2 *desc);

uint32_t sidecar_ensure_residency(Resource *r);
void sidecar_sync_residency(Resource *r);
void sidecar_free_residency(Resource *r);
void sidecar_cleanup_device(Device *dev);

}
