#include "test_common.hpp"
#include "bindless_cs66.h"

#include <utility>

int main() {
  Gpu g;
  HR(g.init());
  const uint32_t COUNT = 300000, T = 64 * 1024;
  D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0},
                                      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 1, 1}};
  D3D12_ROOT_PARAMETER rp[2] = {};
  rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  rp[0].DescriptorTable = {2, ranges};
  rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  rp[1].Constants = {0, 0, 2};
  ID3D12RootSignature *root = make_root_signature(g.dev, {2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED});
  CHECK(root != nullptr, "root signature with an unbounded range");
  if (!root) return finish("m4_bindless");
  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
  cd.pRootSignature = root;
  cd.CS = {bindless_cs66, bindless_cs66_len};
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&pso));

  ID3D12Resource *data = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, (UINT64)COUNT * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
  uint32_t *dp = nullptr;
  HR(data->Map(0, nullptr, (void **)&dp));
  for (uint32_t e = 0; e < COUNT; e++) dp[e] = e * 3 + 1;
  ID3D12Resource *outp = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, (UINT64)T * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, (UINT64)T * 4, D3D12_RESOURCE_STATE_COPY_DEST);
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, COUNT + 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ID3D12DescriptorHeap *heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap));
  const UINT inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
  ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  ud.Buffer.NumElements = T;
  ud.Buffer.StructureByteStride = 4;
  g.dev->CreateUnorderedAccessView(outp, nullptr, &ud, cpu_start(heap));
  D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
  sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  sd.Buffer.NumElements = 1;
  sd.Buffer.StructureByteStride = 4;
  for (uint32_t e = 0; e < COUNT; e++) {
    sd.Buffer.FirstElement = e;
    D3D12_CPU_DESCRIPTOR_HANDLE h = cpu_start(heap);
    h.ptr += (SIZE_T)(e + 1) * inc;
    g.dev->CreateShaderResourceView(data, &sd, h);
  }
  for (uint32_t mode = 0; mode < 2; mode++) {
    g.begin();
    ID3D12DescriptorHeap *heaps[] = {heap};
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->SetPipelineState(pso);
    g.list->SetComputeRootSignature(root);
    g.list->SetComputeRootDescriptorTable(0, gpu_start(heap));
    const uint32_t consts[2] = {COUNT, mode};
    g.list->SetComputeRoot32BitConstants(1, 2, consts, 0);
    g.list->Dispatch(T / 64, 1, 1);
    D3D12_RESOURCE_BARRIER b = transition(outp, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b);
    g.list->CopyBufferRegion(rb, 0, outp, 0, (UINT64)T * 4);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    g.list->ResourceBarrier(1, &b);
    g.submit_and_wait();
    const uint32_t *m = nullptr;
    HR(rb->Map(0, nullptr, (void **)&m));
    uint32_t bad = 0, first = UINT32_MAX;
    for (uint32_t i = 0; i < T; i++) {
      uint32_t idx = (uint32_t)(((uint64_t)i * 7919u) % COUNT);
      if (m[i] != idx * 3 + 1) { bad++; if (first == UINT32_MAX) first = i; }
    }
    CHECK(bad == 0, "%s: %u threads read descriptors spread over %u (%u wrong, first at %d)",
          mode ? "ResourceDescriptorHeap[]" : "unbounded range", T, COUNT, bad, first == UINT32_MAX ? -1 : (int)first);
    rb->Unmap(0, nullptr);
  }
  rb->Release(); outp->Release(); data->Release(); heap->Release(); pso->Release(); root->Release();
  g.release();
  return finish("m4_bindless");
}
