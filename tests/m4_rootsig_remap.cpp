// M4 root signature compatibility remapping test: verifies binding a specialized root signature
// (reordered subset tables, combined->split multi-range table, and switching back to the PSO's
// own uber root signature mid-command-list) against a compute PSO compiled with an uber root
// signature (RE Engine / DMC5 pattern), with zero backend calls during command-list recording.
#include "test_common.hpp"
#include "compute_cs.h"

int main() {
  const UINT N = 1024;
  Gpu g;
  HR(g.init());

  // Uber root signature passed to CreateComputePipelineState (matches RE Engine's generic compute RS + b0/u1):
  //   [0] TABLE CBV(b1..b14) (unused)
  //   [1] TABLE SRV(t0..t63)
  //   [2] TABLE UAV(u0..u7)
  //   [3] TABLE SMP(s0..s15) (unused)
  //   [4] CONSTANTS b0 (2 x 32-bit)
  //   [5] ROOT UAV u1
  D3D12_DESCRIPTOR_RANGE r_cbv = {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 14, 1, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND};
  D3D12_DESCRIPTOR_RANGE r_srv = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 64, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND};
  D3D12_DESCRIPTOR_RANGE r_uav = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 8, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND};
  D3D12_DESCRIPTOR_RANGE r_smp = {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 16, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND};
  D3D12_ROOT_PARAMETER uber_p[6] = {};
  uber_p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  uber_p[0].DescriptorTable = {1, &r_cbv};
  uber_p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  uber_p[1].DescriptorTable = {1, &r_srv};
  uber_p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  uber_p[2].DescriptorTable = {1, &r_uav};
  uber_p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  uber_p[3].DescriptorTable = {1, &r_smp};
  uber_p[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  uber_p[4].Constants = {0, 0, 2};
  uber_p[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  uber_p[5].Descriptor = {1, 0};
  D3D12_ROOT_SIGNATURE_DESC uber_d = {6, uber_p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ID3D12RootSignature *rs_uber = make_root_signature(g.dev, uber_d);
  CHECK(rs_uber != nullptr, "uber compute root signature");

  // Specialized RS A (RE Engine fastCopy order):
  //   [0] TABLE UAV(u0)
  //   [1] TABLE SRV(t0)
  //   [2] ROOT UAV u1
  //   [3] CONSTANTS b0 (2 x 32-bit)
  D3D12_DESCRIPTOR_RANGE r_uav1 = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
  D3D12_DESCRIPTOR_RANGE r_srv1 = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
  D3D12_ROOT_PARAMETER spec_p[4] = {};
  spec_p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  spec_p[0].DescriptorTable = {1, &r_uav1};
  spec_p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  spec_p[1].DescriptorTable = {1, &r_srv1};
  spec_p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  spec_p[2].Descriptor = {1, 0};
  spec_p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  spec_p[3].Constants = {0, 0, 2};
  D3D12_ROOT_SIGNATURE_DESC spec_d = {4, spec_p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ID3D12RootSignature *rs_spec = make_root_signature(g.dev, spec_d);
  CHECK(rs_spec != nullptr, "specialized reordered compute root signature");

  // Specialized RS B (combined multi-range table -> split uber tables):
  //   [0] CONSTANTS b0 (2 x 32-bit)
  //   [1] TABLE { SRV(t0) @ off 0, UAV(u0) @ off 1 }
  //   [2] ROOT UAV u1
  D3D12_DESCRIPTOR_RANGE comb_r[2] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
      {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1},
  };
  D3D12_ROOT_PARAMETER comb_p[3] = {};
  comb_p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  comb_p[0].Constants = {0, 0, 2};
  comb_p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  comb_p[1].DescriptorTable = {2, comb_r};
  comb_p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  comb_p[2].Descriptor = {1, 0};
  D3D12_ROOT_SIGNATURE_DESC comb_d = {3, comb_p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ID3D12RootSignature *rs_comb = make_root_signature(g.dev, comb_d);
  CHECK(rs_comb != nullptr, "combined-table compute root signature");

  if (!rs_uber || !rs_spec || !rs_comb) return finish("M4 rootsig remap");

  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
  cd.pRootSignature = rs_uber;
  cd.CS = {compute_cs, compute_cs_len};
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&pso));

  ID3D12Resource *input = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, N * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *out_a = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *dir_a = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *out_b = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *out_c = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *readback = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 4 * N * 4, D3D12_RESOURCE_STATE_COPY_DEST);

  uint32_t *in = nullptr;
  HR(input->Map(0, nullptr, (void **)&in));
  for (UINT i = 0; i < N; i++) in[i] = i * 2 + 5;
  input->Unmap(0, nullptr);

  // Heap layout:
  //   [0] SRV(input), [1] UAV(out_a), [2] SRV(input), [3] UAV(out_b), [4] UAV(out_c)
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 5, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ID3D12DescriptorHeap *heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap));
  const UINT inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

  D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
  srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  srv.Buffer.NumElements = N;
  srv.Buffer.StructureByteStride = 4;
  D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
  uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  uav.Buffer.NumElements = N;
  uav.Buffer.StructureByteStride = 4;

  D3D12_CPU_DESCRIPTOR_HANDLE ch = cpu_start(heap);
  g.dev->CreateShaderResourceView(input, &srv, ch);
  ch.ptr += inc; g.dev->CreateUnorderedAccessView(out_a, nullptr, &uav, ch);
  ch.ptr += inc; g.dev->CreateShaderResourceView(input, &srv, ch);
  ch.ptr += inc; g.dev->CreateUnorderedAccessView(out_b, nullptr, &uav, ch);
  ch.ptr += inc; g.dev->CreateUnorderedAccessView(out_c, nullptr, &uav, ch);

  const D3D12_GPU_DESCRIPTOR_HANDLE gh0 = gpu_start(heap);
  auto gh_at = [&](UINT idx) -> D3D12_GPU_DESCRIPTOR_HANDLE { return {gh0.ptr + (UINT64)idx * inc}; };

  g.begin();
  const uint64_t calls = d3d12mtl_debug_backend_calls();
  g.list->SetPipelineState(pso);
  g.list->SetDescriptorHeaps(1, &heap);

  // Test A: RE Engine reordered subset RS ([0]=UAV, [1]=SRV, [2]=root u1, [3]=constants b0)
  g.list->SetComputeRootSignature(rs_spec);
  g.list->SetComputeRootDescriptorTable(0, gh_at(1)); // u0 -> out_a
  g.list->SetComputeRootDescriptorTable(1, gh_at(0)); // t0 -> input
  g.list->SetComputeRootUnorderedAccessView(2, dir_a->GetGPUVirtualAddress());
  const UINT ka[2] = {3, 17};
  g.list->SetComputeRoot32BitConstants(3, 2, ka, 0);
  g.list->Dispatch(N / 64, 1, 1);

  // Test B: combined multi-range table RS ({t0 @ 0, u0 @ 1} -> split uber tables [1] & [2]) without re-binding PSO
  g.list->SetComputeRootSignature(rs_comb);
  const UINT kb[2] = {7, 29};
  g.list->SetComputeRoot32BitConstants(0, 2, kb, 0);
  g.list->SetComputeRootDescriptorTable(1, gh_at(2)); // [2]=SRV(input), [3]=UAV(out_b)
  g.list->SetComputeRootUnorderedAccessView(2, dir_a->GetGPUVirtualAddress());
  g.list->Dispatch(N / 64, 1, 1);

  // Test C: switch back to uber RS on same command list without re-binding PSO
  g.list->SetComputeRootSignature(rs_uber);
  g.list->SetComputeRootDescriptorTable(1, gh_at(0)); // t0 -> input
  g.list->SetComputeRootDescriptorTable(2, gh_at(4)); // u0 -> out_c
  const UINT kc[2] = {11, 3};
  g.list->SetComputeRoot32BitConstants(4, 2, kc, 0);
  g.list->SetComputeRootUnorderedAccessView(5, dir_a->GetGPUVirtualAddress());
  g.list->Dispatch(N / 64, 1, 1);

  D3D12_RESOURCE_BARRIER b[4] = {
      transition(out_a, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
      transition(dir_a, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
      transition(out_b, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
      transition(out_c, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
  };
  g.list->ResourceBarrier(4, b);
  g.list->CopyBufferRegion(readback, 0, out_a, 0, N * 4);
  g.list->CopyBufferRegion(readback, N * 4, dir_a, 0, N * 4);
  g.list->CopyBufferRegion(readback, 2 * N * 4, out_b, 0, N * 4);
  g.list->CopyBufferRegion(readback, 3 * N * 4, out_c, 0, N * 4);
  CHECK(d3d12mtl_debug_backend_calls() == calls, "remapped recording made no backend calls");
  g.submit_and_wait();

  uint32_t *out = nullptr;
  HR(readback->Map(0, nullptr, (void **)&out));
  UINT bad_a = 0, bad_dir = 0, bad_b = 0, bad_c = 0;
  for (UINT i = 0; i < N; i++) {
    const uint32_t v = i * 2 + 5;
    if (out[i] != v * 3 + 17) bad_a++;
    if (out[N + i] != (i ^ 0x5a5au)) bad_dir++;
    if (out[2 * N + i] != v * 7 + 29) bad_b++;
    if (out[3 * N + i] != v * 11 + 3) bad_c++;
  }
  CHECK(bad_a == 0, "Test A reordered subset RS: out_a[5]=%u (%u wrong)", out[5], bad_a);
  CHECK(bad_dir == 0, "Test A root UAV u1: dir_a[5]=%u (%u wrong)", out[N + 5], bad_dir);
  CHECK(bad_b == 0, "Test B combined->split table RS: out_b[5]=%u (%u wrong)", out[2 * N + 5], bad_b);
  CHECK(bad_c == 0, "Test C switch back to uber RS: out_c[5]=%u (%u wrong)", out[3 * N + 5], bad_c);
  readback->Unmap(0, nullptr);

  heap->Release();
  readback->Release();
  out_c->Release();
  out_b->Release();
  dir_a->Release();
  out_a->Release();
  input->Release();
  pso->Release();
  rs_comb->Release();
  rs_spec->Release();
  rs_uber->Release();
  CHECK(g.release() == 0, "device released");
  return finish("M4 rootsig remap");
}
