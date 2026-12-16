#include "test_common.hpp"
#include "listinc_cs.h"

#include <vector>

int main() {
  Gpu g;
  HR(g.init());
  D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0};
  D3D12_ROOT_PARAMETER rp[2] = {};
  rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  rp[0].DescriptorTable = {1, &range};
  rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  rp[1].Constants = {0, 0, 2};
  ID3D12RootSignature *root = make_root_signature(g.dev, {2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
  cd.pRootSignature = root;
  cd.CS = {listinc_cs, listinc_cs_len};
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&pso));

  const uint32_t N = 1u << 20, LISTS = 8;
  const UINT64 bytes = (UINT64)N * 4;
  ID3D12Resource *buf = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COMMON,
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *buf2 = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COMMON,
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *init = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *readback = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  uint32_t *ip = nullptr;
  HR(init->Map(0, nullptr, (void **)&ip));
  for (uint32_t i = 0; i < N; i++) ip[i] = i * 2654435761u;
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ID3D12DescriptorHeap *heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap));
  D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
  ud.Format = DXGI_FORMAT_UNKNOWN;
  ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  ud.Buffer.NumElements = N;
  ud.Buffer.StructureByteStride = 4;

  const UINT inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  ID3D12Resource *order[4] = {buf, buf2, buf2, buf};
  for (UINT d = 0; d < 4; d++) {
    D3D12_CPU_DESCRIPTOR_HANDLE h = cpu_start(heap);
    h.ptr += d * inc;
    g.dev->CreateUnorderedAccessView(order[d], nullptr, &ud, h);
  }

  ID3D12CommandAllocator *allocs[LISTS];
  ID3D12GraphicsCommandList *lists[LISTS];
  for (uint32_t l = 0; l < LISTS; l++) {
    HR(g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&allocs[l]));
    HR(g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs[l], nullptr, __uuidof(ID3D12GraphicsCommandList),
                                (void **)&lists[l]));
    ID3D12GraphicsCommandList *c = lists[l];

    if (l == 0) {
      c->CopyBufferRegion(buf, 0, init, 0, bytes);
      D3D12_RESOURCE_BARRIER b = transition(buf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      c->ResourceBarrier(1, &b);
    }
    ID3D12DescriptorHeap *heaps[] = {heap};
    c->SetDescriptorHeaps(1, heaps);
    c->SetPipelineState(pso);
    c->SetComputeRootSignature(root);
    D3D12_GPU_DESCRIPTOR_HANDLE t = gpu_start(heap);
    t.ptr += (l & 1) * 2 * inc;
    c->SetComputeRootDescriptorTable(0, t);
    c->SetComputeRoot32BitConstant(1, 100 + l, 0);
    c->SetComputeRoot32BitConstant(1, N, 1);
    c->Dispatch(N / 64, 1, 1);
    if (l == LISTS - 1) {
      ID3D12Resource *last = (l & 1) ? buf : buf2;
      D3D12_RESOURCE_BARRIER b = transition(last, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      c->ResourceBarrier(1, &b);
      c->CopyBufferRegion(readback, 0, last, 0, bytes);
    }
    HR(c->Close());
  }
  std::vector<uint32_t> want(N), tmp(N);
  for (uint32_t i = 0; i < N; i++) want[i] = i * 2654435761u;
  for (uint32_t l = 0; l < LISTS; l++) {
    for (uint32_t i = 0; i < N; i++) {
      uint32_t v = want[N - 1 - i];
      for (uint32_t j = 0; j < 16; j++) v = v * 3u + (100 + l) + j;
      tmp[i] = v;
    }
    want.swap(tmp);
  }
  uint32_t bad_runs = 0, first_bad = 0;
  for (int run = 0; run < 10; run++) {
    g.queue->ExecuteCommandLists(LISTS, reinterpret_cast<ID3D12CommandList *const *>(lists));
    g.flush();
    const uint32_t *m = nullptr;
    HR(readback->Map(0, nullptr, (void **)&m));
    uint32_t bad = 0;
    for (uint32_t i = 0; i < N; i++) bad += m[i] != want[i];
    if (bad && !bad_runs) first_bad = bad;
    bad_runs += bad != 0;
    readback->Unmap(0, nullptr);
  }
  CHECK(bad_runs == 0, "8 command lists in one ExecuteCommandLists stay ordered (%u of 10 runs wrong, first: %u of %u elements)",
        bad_runs, first_bad, N);
  for (uint32_t l = 0; l < LISTS; l++) { lists[l]->Release(); allocs[l]->Release(); }
  readback->Release();
  init->Release();
  buf->Release();
  buf2->Release();
  heap->Release();
  pso->Release();
  root->Release();
  g.release();
  return finish("m4_listmerge");
}
