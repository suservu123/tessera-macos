#include "test_common.hpp"
#include "triangle_ps.h"
#include "triangle_vs.h"

#include <chrono>

int main(int argc, char **argv) {
  const UINT N = argc > 1 ? (UINT)atoi(argv[1]) : 20000;
  Gpu g;
  HR(g.init());
  D3D12_ROOT_PARAMETER rp = {};
  rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  rp.Constants.Num32BitValues = 4;
  ID3D12RootSignature *root = make_root_signature(g.dev, {1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
  pd.pRootSignature = root;
  pd.VS = {triangle_vs, triangle_vs_len};
  pd.PS = {triangle_ps, triangle_ps_len};
  pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  pd.SampleMask = UINT_MAX;
  pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pd.RasterizerState.DepthClipEnable = TRUE;
  pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pd.NumRenderTargets = 1;
  pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  pd.SampleDesc.Count = 1;
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso));

  D3D12_INDIRECT_ARGUMENT_DESC args[2] = {};
  args[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
  args[0].Constant = {0, 0, 4};
  args[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
  D3D12_COMMAND_SIGNATURE_DESC sd = {32, 2, args, 0};
  ID3D12CommandSignature *sig = nullptr;
  HR(g.dev->CreateCommandSignature(&sd, root, __uuidof(ID3D12CommandSignature), (void **)&sig));
  ID3D12Resource *argbuf = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, (UINT64)N * 32, D3D12_RESOURCE_STATE_GENERIC_READ);
  uint8_t *a = nullptr;
  HR(argbuf->Map(0, nullptr, (void **)&a));
  for (UINT i = 0; i < N; i++) {
    float tint[4] = {(float)(i & 1), 0.5f, 0, 1};
    UINT draw[4] = {3, 1, 0, 0};
    memcpy(a + (size_t)i * 32, tint, 16);
    memcpy(a + (size_t)i * 32 + 16, draw, 16);
  }
  argbuf->Unmap(0, nullptr);

  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC td = {};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = 64;
  td.Height = 64;
  td.DepthOrArraySize = 1;
  td.MipLevels = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  ID3D12Resource *rt = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&rt));
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ID3D12DescriptorHeap *rtv_heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtv_heap));
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_start(rtv_heap);
  g.dev->CreateRenderTargetView(rt, nullptr, rtv);

  auto setup = [&] {
    g.begin();
    g.list->SetPipelineState(pso);
    g.list->SetGraphicsRootSignature(root);
    g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp = {0, 0, 1, 1, 0, 1};
    D3D12_RECT sc = {0, 0, 64, 64};
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  };
  for (int rep = 0; rep < 3; rep++) {
    setup();
    for (UINT i = 0; i < N; i++) {
      float tint[4] = {(float)(i & 1), 0.5f, 0, 1};
      g.list->SetGraphicsRoot32BitConstants(0, 4, tint, 0);
      g.list->DrawInstanced(3, 1, 0, 0);
    }
    auto t0 = std::chrono::steady_clock::now();
    g.submit_and_wait();
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    printf("direct   %u draws: %.2f ms wall (%.2f us/draw)\n", N, ms, ms * 1000 / N);

    setup();
    for (UINT i = 0; i < N; i++) g.list->ExecuteIndirect(sig, 1, argbuf, (UINT64)i * 32, nullptr, 0);
    t0 = std::chrono::steady_clock::now();
    g.submit_and_wait();
    ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    printf("indirect %u draws: %.2f ms wall (%.2f us/draw)\n", N, ms, ms * 1000 / N);
  }
  return 0;
}
