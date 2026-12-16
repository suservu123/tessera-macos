#include "test_common.hpp"
#include "append_cs.h"

#include <utility>

#include <vector>

int main() {
  Gpu g;
  HR(g.init());
  D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0};
  D3D12_ROOT_PARAMETER rp = {};
  rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  rp.DescriptorTable = {1, &range};
  ID3D12RootSignature *root = make_root_signature(g.dev, {1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
  cd.pRootSignature = root;
  cd.CS = {append_cs, append_cs_len};
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&pso));

  const uint32_t N = 65536, A = (N + 2) / 3, C = (N + 4) / 5;
  ID3D12Resource *outp = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, (UINT64)N * 8, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *cnt = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, (UINT64)N * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *counters = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 8192, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *zero = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 8192, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *rb_out = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, (UINT64)N * 8, D3D12_RESOURCE_STATE_COPY_DEST);
  ID3D12Resource *rb_cnt = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, (UINT64)N * 4, D3D12_RESOURCE_STATE_COPY_DEST);
  ID3D12Resource *rb_c = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 8192, D3D12_RESOURCE_STATE_COPY_DEST);
  void *zp = nullptr;
  HR(zero->Map(0, nullptr, &zp));
  memset(zp, 0, 8192);
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ID3D12DescriptorHeap *heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap));
  const UINT inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
  ud.Format = DXGI_FORMAT_UNKNOWN;
  ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  ud.Buffer.NumElements = N;
  ud.Buffer.StructureByteStride = 8;
  ud.Buffer.CounterOffsetInBytes = 0;
  D3D12_CPU_DESCRIPTOR_HANDLE h0 = cpu_start(heap), h1 = h0;
  h1.ptr += inc;
  g.dev->CreateUnorderedAccessView(outp, counters, &ud, h0);
  ud.Buffer.StructureByteStride = 4;
  ud.Buffer.CounterOffsetInBytes = 4096;
  g.dev->CreateUnorderedAccessView(cnt, counters, &ud, h1);

  uint32_t bad_runs = 0, last_a = 0, last_c = 0, bad_items = 0;
  for (int run = 0; run < 3; run++) {
    g.begin();
    D3D12_RESOURCE_BARRIER b = transition(counters, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
    g.list->ResourceBarrier(1, &b);
    g.list->CopyBufferRegion(counters, 0, zero, 0, 8192);
    b = transition(counters, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g.list->ResourceBarrier(1, &b);
    ID3D12DescriptorHeap *heaps[] = {heap};
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->SetPipelineState(pso);
    g.list->SetComputeRootSignature(root);
    g.list->SetComputeRootDescriptorTable(0, gpu_start(heap));
    g.list->Dispatch(N / 64, 1, 1);
    D3D12_RESOURCE_BARRIER bs[3] = {transition(outp, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                    transition(cnt, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                    transition(counters, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE)};
    g.list->ResourceBarrier(3, bs);
    g.list->CopyBufferRegion(rb_out, 0, outp, 0, (UINT64)N * 8);
    g.list->CopyBufferRegion(rb_cnt, 0, cnt, 0, (UINT64)N * 4);
    g.list->CopyBufferRegion(rb_c, 0, counters, 0, 8192);
    for (auto &x : bs) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    g.list->ResourceBarrier(3, bs);
    g.submit_and_wait();
    const uint32_t *c = nullptr, *o = nullptr, *k = nullptr;
    HR(rb_c->Map(0, nullptr, (void **)&c));
    HR(rb_out->Map(0, nullptr, (void **)&o));
    HR(rb_cnt->Map(0, nullptr, (void **)&k));
    last_a = c[0];
    last_c = c[1024];
    std::vector<uint8_t> seen_a(N, 0), seen_c(N, 0);
    uint32_t bad = 0;
    for (uint32_t i = 0; i < std::min(last_a, N); i++) {
      uint32_t id = o[2 * i];
      if (id >= N || id % 3 || o[2 * i + 1] != id * 7u || seen_a[id]++) bad++;
    }
    for (uint32_t i = 0; i < std::min(last_c, N); i++) {
      uint32_t id = k[i];
      if (id >= N || id % 5 || seen_c[id]++) bad++;
    }
    rb_c->Unmap(0, nullptr);
    rb_out->Unmap(0, nullptr);
    rb_cnt->Unmap(0, nullptr);
    bad_items += bad;
    bad_runs += last_a != A || last_c != C || bad;
  }
  CHECK(bad_runs == 0, "append counter %u (want %u), IncrementCounter counter %u (want %u), %u bad records, in 3 runs", last_a, A,
        last_c, C, bad_items);
  rb_c->Release(); rb_cnt->Release(); rb_out->Release(); zero->Release(); counters->Release(); cnt->Release(); outp->Release();
  heap->Release(); pso->Release(); root->Release();
  g.release();
  return finish("m4_uavcounter");
}
