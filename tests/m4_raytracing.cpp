#include "test_common.hpp"
#include "rayquery_cs65.h"
#include <algorithm>

int main() {
  Gpu g;
  HR(g.init());

  ID3D12Device5 *dev5 = nullptr;
  ID3D12GraphicsCommandList4 *list4 = nullptr;
  HR(g.dev->QueryInterface(__uuidof(ID3D12Device5), (void **)&dev5));
  HR(g.list->QueryInterface(__uuidof(ID3D12GraphicsCommandList4), (void **)&list4));

  D3D12_FEATURE_DATA_D3D12_OPTIONS5 opt5 = {};
  HR(g.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opt5, sizeof(opt5)));
  CHECK(opt5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1, "RaytracingTier = %d (want >= %d)",
        (int)opt5.RaytracingTier, (int)D3D12_RAYTRACING_TIER_1_1);

  D3D12_DESCRIPTOR_RANGE ranges[2] = {};
  ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
  ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1};
  D3D12_ROOT_PARAMETER param = {};
  param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  param.DescriptorTable = {2, ranges};
  D3D12_ROOT_SIGNATURE_DESC rsd = {1, &param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ID3D12RootSignature *root = make_root_signature(g.dev, rsd);
  CHECK(root != nullptr, "raytracing root signature");
  if (!root) return finish("M4 raytracing");

  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
  cd.pRootSignature = root;
  cd.CS = {rayquery_cs65, rayquery_cs65_len};
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&pso));

  const float verts[9] = {-1.0f, -1.0f, 0.0f, 1.0f, -1.0f, 0.0f, 0.0f, 1.0f, 0.0f};
  ID3D12Resource *vb = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(verts), D3D12_RESOURCE_STATE_GENERIC_READ);
  void *vp = nullptr;
  HR(vb->Map(0, nullptr, &vp));
  memcpy(vp, verts, sizeof(verts));
  vb->Unmap(0, nullptr);

  D3D12_RAYTRACING_GEOMETRY_DESC geom = {};
  geom.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
  geom.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
  geom.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
  geom.Triangles.VertexCount = 3;
  geom.Triangles.VertexBuffer.StartAddress = vb->GetGPUVirtualAddress();
  geom.Triangles.VertexBuffer.StrideInBytes = 12;

  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS blas_in = {};
  blas_in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
  blas_in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION |
                  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
  blas_in.NumDescs = 1;
  blas_in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
  blas_in.pGeometryDescs = &geom;

  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO blas_info = {};
  dev5->GetRaytracingAccelerationStructurePrebuildInfo(&blas_in, &blas_info);
  CHECK(blas_info.ResultDataMaxSizeInBytes >= 256, "BLAS prebuild: result=%llu scratch=%llu",
        (unsigned long long)blas_info.ResultDataMaxSizeInBytes, (unsigned long long)blas_info.ScratchDataSizeInBytes);

  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlas_in = {};
  tlas_in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
  tlas_in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION |
                  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
  tlas_in.NumDescs = 1;
  tlas_in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;

  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tlas_info = {};
  dev5->GetRaytracingAccelerationStructurePrebuildInfo(&tlas_in, &tlas_info);
  CHECK(tlas_info.ResultDataMaxSizeInBytes >= 256, "TLAS prebuild: result=%llu scratch=%llu",
        (unsigned long long)tlas_info.ResultDataMaxSizeInBytes, (unsigned long long)tlas_info.ScratchDataSizeInBytes);

  const UINT64 scratch_sz = std::max<UINT64>(256, std::max(blas_info.ScratchDataSizeInBytes, tlas_info.ScratchDataSizeInBytes));
  ID3D12Resource *scratch = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, scratch_sz, D3D12_RESOURCE_STATE_COMMON,
                                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *blas = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, blas_info.ResultDataMaxSizeInBytes,
                                     D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *blas_compact = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, blas_info.ResultDataMaxSizeInBytes,
                                             D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *tlas = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, tlas_info.ResultDataMaxSizeInBytes,
                                     D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *tlas_clone = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, tlas_info.ResultDataMaxSizeInBytes,
                                           D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *post_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *post_rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 256, D3D12_RESOURCE_STATE_COPY_DEST);

  ID3D12Resource *inst_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(D3D12_RAYTRACING_INSTANCE_DESC),
                                         D3D12_RESOURCE_STATE_GENERIC_READ);
  D3D12_RAYTRACING_INSTANCE_DESC *id = nullptr;
  HR(inst_buf->Map(0, nullptr, (void **)&id));
  memset(id, 0, sizeof(*id));
  id->Transform[0][0] = 1.0f;
  id->Transform[1][1] = 1.0f;
  id->Transform[2][2] = 1.0f;
  id->Transform[2][3] = 1.0f;
  id->InstanceID = 7;
  id->InstanceMask = 0xFF;
  id->AccelerationStructure = blas->GetGPUVirtualAddress();
  inst_buf->Unmap(0, nullptr);
  tlas_in.InstanceDescs = inst_buf->GetGPUVirtualAddress();

  ID3D12Resource *out_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *out_rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 32, D3D12_RESOURCE_STATE_COPY_DEST);

  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ID3D12DescriptorHeap *heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap));
  const UINT inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

  D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
  srv.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
  srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  srv.RaytracingAccelerationStructure.Location = tlas->GetGPUVirtualAddress();
  D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
  uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  uav.Buffer.NumElements = 2;
  uav.Buffer.StructureByteStride = 4;

  D3D12_CPU_DESCRIPTOR_HANDLE ch = cpu_start(heap);
  g.dev->CreateShaderResourceView(nullptr, &srv, ch);
  ch.ptr += inc;
  g.dev->CreateUnorderedAccessView(out_buf, nullptr, &uav, ch);
  ch.ptr += inc;
  srv.RaytracingAccelerationStructure.Location = tlas_clone->GetGPUVirtualAddress();
  g.dev->CreateShaderResourceView(nullptr, &srv, ch);
  ch.ptr += inc;
  g.dev->CreateUnorderedAccessView(out_buf, nullptr, &uav, ch);

  g.begin();
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC blas_desc = {};
  blas_desc.DestAccelerationStructureData = blas->GetGPUVirtualAddress();
  blas_desc.Inputs = blas_in;
  blas_desc.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();

  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC post[2] = {};
  post[0].DestBuffer = post_buf->GetGPUVirtualAddress();
  post[0].InfoType = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE;
  post[1].DestBuffer = post_buf->GetGPUVirtualAddress() + 16;
  post[1].InfoType = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_CURRENT_SIZE;
  list4->BuildRaytracingAccelerationStructure(&blas_desc, 2, post);

  D3D12_RESOURCE_BARRIER uav_b = {};
  uav_b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  g.list->ResourceBarrier(1, &uav_b);

  list4->CopyRaytracingAccelerationStructure(blas_compact->GetGPUVirtualAddress(), blas->GetGPUVirtualAddress(),
                                             D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);

  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tlas_desc = {};
  tlas_desc.DestAccelerationStructureData = tlas->GetGPUVirtualAddress();
  tlas_desc.Inputs = tlas_in;
  tlas_desc.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
  list4->BuildRaytracingAccelerationStructure(&tlas_desc, 0, nullptr);
  g.list->ResourceBarrier(1, &uav_b);

  list4->CopyRaytracingAccelerationStructure(tlas_clone->GetGPUVirtualAddress(), tlas->GetGPUVirtualAddress(),
                                             D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_CLONE);
  g.list->ResourceBarrier(1, &uav_b);

  g.list->SetPipelineState(pso);
  g.list->SetComputeRootSignature(root);
  g.list->SetDescriptorHeaps(1, &heap);
  g.list->SetComputeRootDescriptorTable(0, gpu_start(heap));
  g.list->Dispatch(1, 1, 1);
  g.list->ResourceBarrier(1, &uav_b);
  g.list->CopyBufferRegion(out_rb, 0, out_buf, 0, 8);

  D3D12_GPU_DESCRIPTOR_HANDLE gh2 = gpu_start(heap);
  gh2.ptr += 2 * inc;
  g.list->SetComputeRootDescriptorTable(0, gh2);
  g.list->Dispatch(1, 1, 1);
  g.list->ResourceBarrier(1, &uav_b);
  g.list->CopyBufferRegion(out_rb, 8, out_buf, 0, 8);
  g.list->CopyBufferRegion(post_rb, 0, post_buf, 0, 32);
  g.submit_and_wait();

  uint64_t *pr = nullptr;
  HR(post_rb->Map(0, nullptr, (void **)&pr));
  CHECK(pr[0] > 0 && pr[2] > 0, "Postbuild info: compacted=%llu current=%llu", (unsigned long long)pr[0],
        (unsigned long long)pr[2]);
  post_rb->Unmap(0, nullptr);

  float *res = nullptr;
  HR(out_rb->Map(0, nullptr, (void **)&res));
  CHECK(fabsf(res[0] - 3.0f) < 0.01f && res[1] == -1.0f, "RayQuery (original TLAS): hit_t=%.4f (want 3.0) miss=%.1f",
        res[0], res[1]);
  CHECK(fabsf(res[2] - 3.0f) < 0.01f && res[3] == -1.0f, "RayQuery (cloned TLAS): hit_t=%.4f (want 3.0) miss=%.1f",
        res[2], res[3]);
  out_rb->Unmap(0, nullptr);

  heap->Release();
  out_rb->Release();
  out_buf->Release();
  inst_buf->Release();
  post_rb->Release();
  post_buf->Release();
  tlas_clone->Release();
  tlas->Release();
  blas_compact->Release();
  blas->Release();
  scratch->Release();
  vb->Release();
  pso->Release();
  root->Release();
  list4->Release();
  dev5->Release();
  CHECK(g.release() == 0, "device released");
  return finish("M4 raytracing");
}
