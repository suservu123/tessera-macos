#include "test_common.hpp"
#include "native16_cs16.h"

int main() {
  Gpu g;
  HR(g.init());
  D3D12_FEATURE_DATA_D3D12_OPTIONS4 o4 = {};
  HR(g.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS4, &o4, sizeof(o4)));
  CHECK(o4.Native16BitShaderOpsSupported, "OPTIONS4: native 16-bit shader ops reported");
  D3D12_ROOT_PARAMETER rp = {};
  rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  ID3D12RootSignature *root = make_root_signature(g.dev, {1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
  cd.pRootSignature = root;
  cd.CS = {native16_cs16, native16_cs16_len};
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&pso));
  const UINT N = 65536;
  ID3D12Resource *out = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, N * 8, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, N * 8, D3D12_RESOURCE_STATE_COPY_DEST);
  g.begin();
  g.list->SetPipelineState(pso);
  g.list->SetComputeRootSignature(root);
  g.list->SetComputeRootUnorderedAccessView(0, out->GetGPUVirtualAddress());
  g.list->Dispatch(N / 64, 1, 1);
  D3D12_RESOURCE_BARRIER b = transition(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g.list->ResourceBarrier(1, &b);
  g.list->CopyBufferRegion(rb, 0, out, 0, N * 8);
  g.submit_and_wait();
  uint32_t *v = nullptr;
  HR(rb->Map(0, nullptr, (void **)&v));
  UINT bad_half = 0, bad_u16 = 0;
  for (UINT id = 0; id < N; id++) {
    const double a = (id & 15) * 0.5;
    if (v[id * 2] != (uint32_t)(6 * a + 8)) bad_half++;
    if (v[id * 2 + 1] != (uint32_t)(uint16_t)(id * 3 + 7)) bad_u16++;
  }
  rb->Unmap(0, nullptr);
  CHECK(bad_half == 0, "half arithmetic and dot: %u of %u wrong", bad_half, N);
  CHECK(bad_u16 == 0, "uint16_t arithmetic with wrap-around: %u of %u wrong", bad_u16, N);
  rb->Release(); out->Release(); pso->Release(); root->Release();
  g.release();
  return finish("m4_native16");
}
