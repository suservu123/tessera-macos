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

  const uint32_t N = 1u << 16, P = 8;
  const UINT64 bytes = (UINT64)N * 4;
  ID3D12Resource *a = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *b = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *init = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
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
  ID3D12Resource *order[4] = {a, b, b, a};
  for (UINT d = 0; d < 4; d++) {
    D3D12_CPU_DESCRIPTOR_HANDLE h = cpu_start(heap);
    h.ptr += d * inc;
    g.dev->CreateUnorderedAccessView(order[d], nullptr, &ud, h);
  }

  for (int i = 0; i < 4; i++) {
    ID3D12PipelineState *dropped = nullptr;
    HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&dropped));
    dropped->Release();
  }
  CHECK(true, "pipelines released while compiling");

  std::vector<ID3D12PipelineState *> psos(P);
  for (uint32_t p = 0; p < P; p++) HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&psos[p]));
  g.begin();
  g.list->CopyBufferRegion(a, 0, init, 0, bytes);
  D3D12_RESOURCE_BARRIER t = transition(a, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  g.list->ResourceBarrier(1, &t);
  ID3D12DescriptorHeap *heaps[] = {heap};
  g.list->SetDescriptorHeaps(1, heaps);
  g.list->SetComputeRootSignature(root);
  for (uint32_t p = 0; p < P; p++) {
    g.list->SetPipelineState(psos[p]);
    D3D12_GPU_DESCRIPTOR_HANDLE tb = gpu_start(heap);
    tb.ptr += (p & 1) * 2 * inc;
    g.list->SetComputeRootDescriptorTable(0, tb);
    g.list->SetComputeRoot32BitConstant(1, 100 + p, 0);
    g.list->SetComputeRoot32BitConstant(1, N, 1);
    g.list->Dispatch(N / 64, 1, 1);
    D3D12_RESOURCE_BARRIER u = {};
    u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    g.list->ResourceBarrier(1, &u);
  }
  ID3D12Resource *last = (P & 1) ? b : a;
  D3D12_RESOURCE_BARRIER t2 = transition(last, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g.list->ResourceBarrier(1, &t2);
  g.list->CopyBufferRegion(rb, 0, last, 0, bytes);
  // AMD's FSR upscaler DLL does this: the recorded list has to keep the objects alive.
  ULONG left = 0;
  for (auto *p : psos) left += p->Release();
  left += init->Release();
  CHECK(left == 0, "the list's hold does not show in the app's reference count (%u)", (unsigned)left);
  g.submit_and_wait();
  std::vector<uint32_t> want(N), tmp(N);
  for (uint32_t i = 0; i < N; i++) want[i] = i * 2654435761u;
  for (uint32_t p = 0; p < P; p++) {
    for (uint32_t i = 0; i < N; i++) {
      uint32_t v = want[N - 1 - i];
      for (uint32_t j = 0; j < 16; j++) v = v * 3u + (100 + p) + j;
      tmp[i] = v;
    }
    want.swap(tmp);
  }
  const uint32_t *m = nullptr;
  HR(rb->Map(0, nullptr, (void **)&m));
  uint32_t bad = 0;
  for (uint32_t i = 0; i < N; i++) bad += m[i] != want[i];
  rb->Unmap(0, nullptr);
  CHECK(bad == 0, "%u pipelines and the copy source released between recording and submit give the right result (%u of %u wrong)", P, bad, N);

  rb->Release();
  b->Release();
  a->Release();
  heap->Release();
  root->Release();
  g.release();
  return finish("m4_asyncpso");
}
