#include "backend.hpp"

#include <algorithm>
#include <cstddef>
#include <mutex>

namespace d3d12mtl::backend {

static_assert(kRtInstanceStride == sizeof(MTLIndirectAccelerationStructureInstanceDescriptor),
              "instance descriptor layout (rt_convert_instances)");
static_assert(sizeof(MTLIndirectAccelerationStructureInstanceDescriptor) == 72,
              "instance descriptor layout (rt_convert_instances)");
static_assert(offsetof(MTLIndirectAccelerationStructureInstanceDescriptor, accelerationStructureID) == 64,
              "instance descriptor layout");

namespace {

MTLAccelerationStructureUsage as_usage(uint32_t f) {
  MTLAccelerationStructureUsage u = MTLAccelerationStructureUsageNone;
  if (f & 1u) u |= MTLAccelerationStructureUsageRefit;
  if (f & 4u) u |= MTLAccelerationStructureUsagePreferFastIntersection;
  if (f & 8u) u |= MTLAccelerationStructureUsagePreferFastBuild;
  if (f & 16u) u |= MTLAccelerationStructureUsageMinimizeMemory;
  return u;
}

MTLAttributeFormat rt_vertex_format(uint32_t dxgi) {
  switch (dxgi) {
  case 16: return MTLAttributeFormatFloat2;
  case 10: return MTLAttributeFormatHalf4;
  case 34: return MTLAttributeFormatHalf2;
  case 13: return MTLAttributeFormatShort4Normalized;
  case 37: return MTLAttributeFormatShort2Normalized;
  default: return MTLAttributeFormatFloat3;
  }
}

}

id<MTLAccelerationStructure> as_find(Device *d, uint64_t va) {
  std::lock_guard<std::mutex> g(d->as_lock);
  auto it = d->as_by_va.find(va);
  return it == d->as_by_va.end() ? nil : it->second;
}

void as_bury(Device *d, id<MTLAccelerationStructure> as) {
  std::lock_guard<std::mutex> g(d->grave_lock);
  Device::Grave gr{retain(as), {}};
  for (Queue *q : d->queues) gr.wait.push_back({q, q->submits + 1});
  d->graves.push_back(std::move(gr));
}

MTL4AccelerationStructureDescriptor *make_as_descriptor(bool tlas, uint32_t build_flags, uint32_t count,
                                                        const d3dmtl_rt_geom_desc *geoms, uint64_t inst_va, bool for_prebuild) {
  const uint64_t dummy = for_prebuild ? 4096ull : 0ull;
  if (tlas) {
    MTL4InstanceAccelerationStructureDescriptor *d = [MTL4InstanceAccelerationStructureDescriptor new];
    d.usage = as_usage(build_flags);
    d.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeIndirect;
    d.instanceCount = count;
    d.instanceDescriptorStride = kRtInstanceStride;
    if (count) d.instanceDescriptorBuffer = MTL4BufferRangeMake(inst_va ? inst_va : dummy, count * kRtInstanceStride);
    return d;
  }
  MTL4PrimitiveAccelerationStructureDescriptor *d = [MTL4PrimitiveAccelerationStructureDescriptor new];
  d.usage = as_usage(build_flags);
  NSMutableArray<MTL4AccelerationStructureGeometryDescriptor *> *arr = [NSMutableArray arrayWithCapacity:count];
  for (uint32_t i = 0; i < count; i++) {
    const d3dmtl_rt_geom_desc &g = geoms[i];
    if (g.type == 0) {
      MTL4AccelerationStructureTriangleGeometryDescriptor *td = [MTL4AccelerationStructureTriangleGeometryDescriptor new];
      td.opaque = (g.flags & 1u) != 0;
      td.allowDuplicateIntersectionFunctionInvocation = (g.flags & 2u) == 0;
      td.vertexFormat = rt_vertex_format(g.vertex_format);
      const uint64_t vstride = g.vertex_stride ? g.vertex_stride : 12;
      td.vertexStride = vstride;
      if (g.vertex_count) td.vertexBuffer = MTL4BufferRangeMake(g.vertex_va ? g.vertex_va : dummy, g.vertex_count * vstride);
      if (g.index_count && g.index_format) {
        const bool u16 = g.index_format == 57;
        td.indexType = u16 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32;
        td.indexBuffer = MTL4BufferRangeMake(g.index_va ? g.index_va : dummy, (uint64_t)g.index_count * (u16 ? 2 : 4));
        td.triangleCount = g.index_count / 3;
      } else {
        td.triangleCount = g.vertex_count / 3;
      }
      if (g.transform_va) {
        td.transformationMatrixBuffer = MTL4BufferRangeMake(g.transform_va, 48);
        td.transformationMatrixLayout = MTLMatrixLayoutRowMajor;
      }
      [arr addObject:td];
    } else {
      MTL4AccelerationStructureBoundingBoxGeometryDescriptor *bd = [MTL4AccelerationStructureBoundingBoxGeometryDescriptor new];
      bd.opaque = (g.flags & 1u) != 0;
      bd.allowDuplicateIntersectionFunctionInvocation = (g.flags & 2u) == 0;
      bd.intersectionFunctionTableOffset = 1;
      const uint64_t stride = g.aabb_stride ? g.aabb_stride : 24;
      bd.boundingBoxStride = stride;
      bd.boundingBoxCount = g.aabb_count;
      if (g.aabb_count) bd.boundingBoxBuffer = MTL4BufferRangeMake(g.aabb_va ? g.aabb_va : dummy, g.aabb_count * stride);
      [arr addObject:bd];
    }
  }
  d.geometryDescriptors = arr;
  return d;
}

MTLAccelerationStructureDescriptor *make_m3_as_descriptor(Device *d, bool tlas, uint32_t build_flags, uint32_t count,
                                                          const d3dmtl_rt_geom_desc *geoms, uint64_t inst_va,
                                                          id<MTLBuffer> count_buf, uint64_t count_off, bool for_prebuild) {
  if (tlas) {
    MTLIndirectInstanceAccelerationStructureDescriptor *desc = [MTLIndirectInstanceAccelerationStructureDescriptor descriptor];
    desc.usage = as_usage(build_flags);
    desc.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeIndirect;
    desc.instanceDescriptorStride = kRtInstanceStride;
    desc.maxInstanceCount = count;
    if (!for_prebuild && count) {
      id<MTLBuffer> ib = nil;
      uint64_t ioff = 0;
      if (d->find_buffer(inst_va, &ib, &ioff)) {
        desc.instanceDescriptorBuffer = ib;
        desc.instanceDescriptorBufferOffset = ioff;
      }
      desc.instanceCountBuffer = count_buf;
      desc.instanceCountBufferOffset = count_off;
    }
    return desc;
  }
  MTLPrimitiveAccelerationStructureDescriptor *desc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
  desc.usage = as_usage(build_flags);
  NSMutableArray<MTLAccelerationStructureGeometryDescriptor *> *arr = [NSMutableArray arrayWithCapacity:count];
  for (uint32_t i = 0; i < count; i++) {
    const d3dmtl_rt_geom_desc &g = geoms[i];
    if (g.type == 0) {
      MTLAccelerationStructureTriangleGeometryDescriptor *td = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
      td.opaque = (g.flags & 1u) != 0;
      td.allowDuplicateIntersectionFunctionInvocation = (g.flags & 2u) == 0;
      td.vertexFormat = rt_vertex_format(g.vertex_format);
      td.vertexStride = g.vertex_stride ? g.vertex_stride : 12;
      td.triangleCount = (g.index_count && g.index_format) ? g.index_count / 3 : g.vertex_count / 3;
      if (!for_prebuild) {
        id<MTLBuffer> buf = nil;
        uint64_t off = 0;
        if (g.vertex_count && d->find_buffer(g.vertex_va, &buf, &off)) {
          td.vertexBuffer = buf;
          td.vertexBufferOffset = off;
        }
        if (g.index_count && g.index_format && d->find_buffer(g.index_va, &buf, &off)) {
          td.indexType = g.index_format == 57 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32;
          td.indexBuffer = buf;
          td.indexBufferOffset = off;
        }
        if (g.transform_va && d->find_buffer(g.transform_va, &buf, &off)) {
          td.transformationMatrixBuffer = buf;
          td.transformationMatrixBufferOffset = off;
          td.transformationMatrixLayout = MTLMatrixLayoutRowMajor;
        }
      }
      [arr addObject:td];
    } else {
      MTLAccelerationStructureBoundingBoxGeometryDescriptor *bd = [MTLAccelerationStructureBoundingBoxGeometryDescriptor descriptor];
      bd.opaque = (g.flags & 1u) != 0;
      bd.allowDuplicateIntersectionFunctionInvocation = (g.flags & 2u) == 0;
      bd.intersectionFunctionTableOffset = 1;
      bd.boundingBoxStride = g.aabb_stride ? g.aabb_stride : 24;
      bd.boundingBoxCount = g.aabb_count;
      if (!for_prebuild && g.aabb_count) {
        id<MTLBuffer> buf = nil;
        uint64_t off = 0;
        if (d->find_buffer(g.aabb_va, &buf, &off)) {
          bd.boundingBoxBuffer = buf;
          bd.boundingBoxBufferOffset = off;
        }
      }
      [arr addObject:bd];
    }
  }
  desc.geometryDescriptors = arr;
  return desc;
}

uint32_t rt_prebuild_info(d3dmtl_rt_prebuild_info *a) {
  Device *d = dev(a->device);
  a->result_bytes = a->scratch_bytes = a->update_scratch_bytes = 0;
  if (!d->mtl.supportsRaytracing) return D3DMTL_E_FAIL;
  const auto *geoms = a->geoms ? reinterpret_cast<const d3dmtl_rt_geom_desc *>((uintptr_t)a->geoms) : nullptr;
  if (!a->count) { a->result_bytes = 256; a->scratch_bytes = 256; a->update_scratch_bytes = 256; return D3DMTL_OK; }
  MTLAccelerationStructureDescriptor *desc = d->has_mtl4_rt
      ? (MTLAccelerationStructureDescriptor *)make_as_descriptor(a->is_tlas, a->build_flags, a->count, geoms, 0, true)
      : make_m3_as_descriptor(d, a->is_tlas, a->build_flags, a->count, geoms, 0, nil, 0, true);
  const MTLAccelerationStructureSizes sz = [d->mtl accelerationStructureSizesWithDescriptor:desc];
  auto align = [](uint64_t v) { return (v + 255) & ~255ull; };
  a->result_bytes = std::max<uint64_t>(256, align(sz.accelerationStructureSize));
  a->scratch_bytes = align(sz.buildScratchBufferSize);
  a->update_scratch_bytes = align(sz.refitScratchBufferSize);
  return D3DMTL_OK;
}

}
