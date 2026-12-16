#include "test_common.hpp"
#include "compute_cs.h"

int main() {
  const UINT N = 4096;
  Gpu g;
  HR(g.init());

  D3D12_DESCRIPTOR_RANGE ranges[2] = {};
  ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
  ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1};
  D3D12_ROOT_PARAMETER params[3] = {};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[0].Constants.Num32BitValues = 2;
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[1].DescriptorTable = {2, ranges};
  params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  params[2].Descriptor.ShaderRegister = 1;
  D3D12_ROOT_SIGNATURE_DESC rsd = {3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ID3D12RootSignature *root = make_root_signature(g.dev, rsd);
  CHECK(root != nullptr, "compute root signature (constants, table, root UAV)");
  if (!root) return finish("M2 compute");

  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
  cd.pRootSignature = root;
  cd.CS = {compute_cs, compute_cs_len};
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&pso));

  ID3D12Resource *input = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, N * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *output = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *direct = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *readback = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 2 * N * 4, D3D12_RESOURCE_STATE_COPY_DEST);
  uint32_t *in = nullptr;
  HR(input->Map(0, nullptr, (void **)&in));
  for (UINT i = 0; i < N; i++) in[i] = i * 3 + 7;
  input->Unmap(0, nullptr);

  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ID3D12DescriptorHeap *heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap));
  UINT inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
  srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  srv.Buffer.NumElements = N;
  srv.Buffer.StructureByteStride = 4;
  D3D12_CPU_DESCRIPTOR_HANDLE h = cpu_start(heap);
  uint64_t calls = d3d12mtl_debug_backend_calls();
  g.dev->CreateShaderResourceView(input, &srv, h);
  D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
  uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  uav.Buffer.NumElements = N;
  uav.Buffer.StructureByteStride = 4;
  h.ptr += inc;
  g.dev->CreateUnorderedAccessView(output, nullptr, &uav, h);
  CHECK(d3d12mtl_debug_backend_calls() == calls, "buffer SRV/UAV descriptors written without backend calls (increment %u)", inc);

  g.begin();
  calls = d3d12mtl_debug_backend_calls();
  g.list->SetPipelineState(pso);
  g.list->SetComputeRootSignature(root);
  g.list->SetDescriptorHeaps(1, &heap);
  const UINT k[2] = {5, 11};
  g.list->SetComputeRoot32BitConstants(0, 2, k, 0);
  g.list->SetComputeRootDescriptorTable(1, gpu_start(heap));
  g.list->SetComputeRootUnorderedAccessView(2, direct->GetGPUVirtualAddress());
  g.list->Dispatch(N / 64, 1, 1);
  D3D12_RESOURCE_BARRIER b[2] = {transition(output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                 transition(direct, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE)};
  g.list->ResourceBarrier(2, b);
  g.list->CopyBufferRegion(readback, 0, output, 0, N * 4);
  g.list->CopyBufferRegion(readback, N * 4, direct, 0, N * 4);
  CHECK(d3d12mtl_debug_backend_calls() == calls, "recording made no backend calls");
  g.submit_and_wait();

  uint32_t *out = nullptr;
  HR(readback->Map(0, nullptr, (void **)&out));
  UINT bad_table = 0, bad_root = 0;
  for (UINT i = 0; i < N; i++) {
    if (out[i] != (i * 3 + 7) * 5 + 11) bad_table++;
    if (out[N + i] != (i ^ 0x5a5au)) bad_root++;
  }
  CHECK(bad_table == 0, "table SRV -> UAV: output[i] = input[i]*5+11 (out[10]=%u, %u wrong of %u)", out[10], bad_table, N);
  CHECK(bad_root == 0, "root UAV: direct[i] = i^0x5a5a (direct[10]=%u, %u wrong)", out[N + 10], bad_root);
  readback->Unmap(0, nullptr);

  heap->Release();
  readback->Release();
  direct->Release();
  output->Release();
  input->Release();
  pso->Release();
  root->Release();
  CHECK(g.release() == 0, "device released");
  return finish("M2 compute");
}
