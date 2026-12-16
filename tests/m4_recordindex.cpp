#include "test_common.hpp"
#include "recordindex_cs66.h"

#include <initializer_list>

int main() {
  Gpu g;
  HR(g.init());
  D3D12_ROOT_PARAMETER rp[2] = {};
  rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  rp[0].Descriptor = {0, 0};
  rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  rp[1].Constants = {0, 3, 4};
  ID3D12RootSignature *root = make_root_signature(g.dev, {2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
  cd.pRootSignature = root;
  cd.CS = {recordindex_cs66, recordindex_cs66_len};
  ID3D12PipelineState *pso[2] = {};
  for (auto &p : pso) HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&p));
  D3D12_INDIRECT_ARGUMENT_DESC ad = {};
  ad.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
  D3D12_COMMAND_SIGNATURE_DESC sd = {16, 1, &ad, 0};
  ID3D12CommandSignature *sig = nullptr;
  HR(g.dev->CreateCommandSignature(&sd, nullptr, __uuidof(ID3D12CommandSignature), (void **)&sig));
  const UINT R = 40;
  ID3D12Resource *args = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, R * 16, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *out = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, R * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *zero = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, R * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, R * 4, D3D12_RESOURCE_STATE_COPY_DEST);
  uint32_t *a = nullptr;
  HR(args->Map(0, nullptr, (void **)&a));
  for (UINT r = 0; r < R; r++) { a[r * 4] = r % 7 == 3 ? 0 : r % 5 + 1; a[r * 4 + 1] = 1; a[r * 4 + 2] = 1; a[r * 4 + 3] = 0; }
  args->Unmap(0, nullptr);
  void *z = nullptr;
  HR(zero->Map(0, nullptr, &z));
  memset(z, 0, R * 4);
  zero->Unmap(0, nullptr);
  g.begin();
  D3D12_RESOURCE_BARRIER t0 = transition(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
  g.list->ResourceBarrier(1, &t0);
  g.list->CopyBufferRegion(out, 0, zero, 0, R * 4);
  D3D12_RESOURCE_BARRIER t1 = transition(out, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  g.list->ResourceBarrier(1, &t1);
  g.list->SetComputeRootSignature(root);
  g.list->SetComputeRootUnorderedAccessView(0, out->GetGPUVirtualAddress());
  for (UINT r = 0; r < R; r++) {
    g.list->SetPipelineState(pso[(r / 3) % 2]);
    const UINT k[4] = {r, 0, r % 2, 0};
    g.list->SetComputeRoot32BitConstants(1, 4, k, 0);
    g.list->ExecuteIndirect(sig, 1, args, r * 16, nullptr, 0);
  }
  D3D12_RESOURCE_BARRIER t2 = transition(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g.list->ResourceBarrier(1, &t2);
  g.list->CopyBufferRegion(rb, 0, out, 0, R * 4);
  g.submit_and_wait();
  uint32_t *o = nullptr;
  HR(rb->Map(0, nullptr, (void **)&o));
  int wrong = 0, first = -1;
  for (UINT r = 0; r < R; r++) {
    const uint32_t want = (r % 7 == 3 ? 0 : r % 5 + 1) * 64 * (1 + r % 2);
    if (o[r] != want && wrong++ == 0) first = (int)r;
  }
  CHECK(wrong == 0, "per-record root constants (space 3) over %u indirect dispatches: %d wrong (first %d: %u)", R, wrong, first,
        first >= 0 ? o[first] : 0);
  rb->Unmap(0, nullptr);
  for (auto *x : {(IUnknown *)args, (IUnknown *)out, (IUnknown *)zero, (IUnknown *)rb, (IUnknown *)sig, (IUnknown *)pso[0],
                  (IUnknown *)pso[1], (IUnknown *)root})
    x->Release();
  CHECK(g.release() == 0, "device released");
  return finish("M4 record index");
}
