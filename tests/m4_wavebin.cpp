#include "test_common.hpp"
#include "wavebin_cs66.h"

#include <initializer_list>

#include <vector>

int main() {
  Gpu g;
  HR(g.init());
  D3D12_ROOT_PARAMETER rp[2] = {};
  rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
  rp[0].Descriptor = {0, 0};
  rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  rp[1].Descriptor = {0, 0};
  ID3D12RootSignature *root = make_root_signature(g.dev, {2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
  cd.pRootSignature = root;
  cd.CS = {wavebin_cs66, wavebin_cs66_len};
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&pso));
  const UINT groups = 256, n = groups * 64 * 4, nbins = 64;
  ID3D12Resource *in = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, n * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *out = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, nbins * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, nbins * 4, D3D12_RESOURCE_STATE_COPY_DEST);
  ID3D12Resource *zero = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, nbins * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
  std::vector<uint32_t> want(nbins, 0);
  uint32_t *p = nullptr, x = 12345;
  HR(in->Map(0, nullptr, (void **)&p));
  for (UINT i = 0; i < n; i++) {
    x = x * 1664525u + 1013904223u;

    uint32_t r = (x >> 8) % 100, b = r < 10 ? 0xffffu : r < 60 ? 3 : r < 80 ? 17 : (x >> 20) % nbins;
    if (i >= 4 && (x >> 4) % 4 == 0) b = p[i - 4];
    p[i] = b;
    if (b != 0xffffu) want[b]++;
  }
  in->Unmap(0, nullptr);
  void *z = nullptr;
  HR(zero->Map(0, nullptr, &z));
  memset(z, 0, nbins * 4);
  zero->Unmap(0, nullptr);
  g.begin();
  D3D12_RESOURCE_BARRIER t0 = transition(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
  g.list->ResourceBarrier(1, &t0);
  g.list->CopyBufferRegion(out, 0, zero, 0, nbins * 4);
  D3D12_RESOURCE_BARRIER t1 = transition(out, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  g.list->ResourceBarrier(1, &t1);
  g.list->SetComputeRootSignature(root);
  g.list->SetPipelineState(pso);
  g.list->SetComputeRootShaderResourceView(0, in->GetGPUVirtualAddress());
  g.list->SetComputeRootUnorderedAccessView(1, out->GetGPUVirtualAddress());
  g.list->Dispatch(groups, 1, 1);
  D3D12_RESOURCE_BARRIER t2 = transition(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g.list->ResourceBarrier(1, &t2);
  g.list->CopyBufferRegion(rb, 0, out, 0, nbins * 4);
  g.submit_and_wait();
  uint32_t *r = nullptr;
  HR(rb->Map(0, nullptr, (void **)&r));
  int wrong = 0, first = -1;
  for (UINT b = 0; b < nbins; b++)
    if (r[b] != want[b]) { wrong++; if (first < 0) first = (int)b; }
  CHECK(wrong == 0, "wave-loop bin counts: %d of %u bins wrong (bin 3: %u want %u, bin 17: %u want %u, first wrong %d)", wrong, nbins,
        r[3], want[3], r[17], want[17], first);
  rb->Unmap(0, nullptr);
  for (auto *o : {(IUnknown *)in, (IUnknown *)out, (IUnknown *)rb, (IUnknown *)zero, (IUnknown *)pso, (IUnknown *)root}) o->Release();
  CHECK(g.release() == 0, "device released");
  return finish("M4 wave bin");
}
