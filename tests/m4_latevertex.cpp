#include "test_common.hpp"
#include "fullscreen_ps.h"
#include "fullscreen_vs.h"
#include "latevertex_cs.h"
#include "latevertex_ps.h"
#include "latevertex_vs.h"

int main() {
  const UINT W = 64, H = 64, K = 16;
  Gpu g;
  HR(g.init());
  D3D12_ROOT_PARAMETER rp[3] = {};
  rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  rp[0].Constants.Num32BitValues = 4;
  rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
  ID3D12RootSignature *root = make_root_signature(g.dev, {3, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  auto gpso = [&](D3D12_SHADER_BYTECODE vs, D3D12_SHADER_BYTECODE ps) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = root;
    pd.VS = vs;
    pd.PS = ps;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.SampleDesc.Count = 1;
    ID3D12PipelineState *p = nullptr;
    g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&p);
    return p;
  };
  ID3D12PipelineState *red = gpso({fullscreen_vs, fullscreen_vs_len}, {fullscreen_ps, fullscreen_ps_len});
  ID3D12PipelineState *green = gpso({latevertex_vs, latevertex_vs_len}, {latevertex_ps, latevertex_ps_len});
  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
  cd.pRootSignature = root;
  cd.CS = {latevertex_cs, latevertex_cs_len};
  ID3D12PipelineState *slow = nullptr;
  HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&slow));
  CHECK(red && green && slow, "pipelines created");

  D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC rd = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ID3D12Resource *x = nullptr, *y[K] = {}, *v[K] = {};
  HR(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&x));
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, K + 1};
  ID3D12DescriptorHeap *rtv_heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtv_heap));
  const UINT inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  auto rtv = [&](UINT i) { D3D12_CPU_DESCRIPTOR_HANDLE h = cpu_start(rtv_heap); h.ptr += (SIZE_T)i * inc; return h; };
  g.dev->CreateRenderTargetView(x, nullptr, rtv(K));
  ID3D12Resource *zeros = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ);
  void *zp = nullptr;
  HR(zeros->Map(0, nullptr, &zp));
  memset(zp, 0, 256);
  zeros->Unmap(0, nullptr);
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, (UINT64)256 * H * K, D3D12_RESOURCE_STATE_COPY_DEST);
  const float black[4] = {0, 0, 0, 1}, red_col[4] = {1, 0, 0, 1};
  bool ok_all = true;

  for (int run = 0; run < 3; run++) {

    g.begin();
    for (UINT k = 0; k < K; k++) {
      if (!y[k]) {
        HR(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                          __uuidof(ID3D12Resource), (void **)&y[k]));
        g.dev->CreateRenderTargetView(y[k], nullptr, rtv(k));
        v[k] = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_COPY_DEST,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
      } else {
        D3D12_RESOURCE_BARRIER b = transition(v[k], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        g.list->ResourceBarrier(1, &b);
      }
      g.list->CopyBufferRegion(v[k], 0, zeros, 0, 256);
      D3D12_RESOURCE_BARRIER b = transition(v[k], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      g.list->ResourceBarrier(1, &b);
      g.list->ClearRenderTargetView(rtv(k), black, 0, nullptr);
    }
    g.submit_and_wait();

    g.begin();
    D3D12_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
    D3D12_RECT sc = {0, 0, (LONG)W, (LONG)H};
    for (UINT k = 0; k < K; k++) {
      g.list->SetComputeRootSignature(root);
      g.list->SetPipelineState(slow);
      const UINT groups = getenv("LATE_GROUPS") ? atoi(getenv("LATE_GROUPS")) : 1024;
      const UINT cs[2] = {getenv("LATE_ITERS") ? (UINT)atoi(getenv("LATE_ITERS")) : 4000u, groups * 64 - 1};
      g.list->SetComputeRoot32BitConstants(0, 2, cs, 0);
      g.list->SetComputeRootUnorderedAccessView(1, v[k]->GetGPUVirtualAddress());
      g.list->Dispatch(groups, 1, 1);
      D3D12_RESOURCE_BARRIER b = transition(v[k], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      g.list->ResourceBarrier(1, &b);
      if (k) {
        b = transition(x, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        g.list->ResourceBarrier(1, &b);
      }
      D3D12_CPU_DESCRIPTOR_HANDLE xr = rtv(K), yr = rtv(k);
      g.list->SetGraphicsRootSignature(root);
      g.list->SetPipelineState(red);
      g.list->OMSetRenderTargets(1, &xr, FALSE, nullptr);
      g.list->RSSetViewports(1, &vp);
      g.list->RSSetScissorRects(1, &sc);
      g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      g.list->SetGraphicsRoot32BitConstants(0, 4, red_col, 0);
      g.list->DrawInstanced(3, 1, 0, 0);
      b = transition(x, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      g.list->ResourceBarrier(1, &b);
      g.list->SetPipelineState(green);
      g.list->OMSetRenderTargets(1, &yr, FALSE, nullptr);
      g.list->RSSetViewports(1, &vp);
      g.list->RSSetScissorRects(1, &sc);
      g.list->SetGraphicsRootShaderResourceView(2, v[k]->GetGPUVirtualAddress());
      g.list->DrawInstanced(3, 1, 0, 0);
    }
    D3D12_RESOURCE_BARRIER b = transition(x, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g.list->ResourceBarrier(1, &b);
    g.submit_and_wait();

    g.begin();
    for (UINT k = 0; k < K; k++) {
      D3D12_RESOURCE_BARRIER t = transition(y[k], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
      g.list->ResourceBarrier(1, &t);
      D3D12_TEXTURE_COPY_LOCATION dst = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
      dst.PlacedFootprint.Offset = (UINT64)256 * H * k;
      dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, 256};
      D3D12_TEXTURE_COPY_LOCATION src = {y[k], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
      g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
      t = transition(y[k], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      g.list->ResourceBarrier(1, &t);
    }
    g.submit_and_wait();
    uint8_t *px = nullptr;
    HR(rb->Map(0, nullptr, (void **)&px));
    UINT bad_passes = 0;
    for (UINT k = 0; k < K; k++) {
      UINT bad = 0;
      for (UINT yy = 0; yy < H; yy++)
        for (UINT xx = 0; xx < W; xx++) {
          const uint8_t *p = px + (size_t)256 * H * k + (size_t)yy * 256 + xx * 4;
          if (p[0] != 0 || p[1] != 255 || p[2] != 0) bad++;
        }
      if (bad) bad_passes++;
    }
    rb->Unmap(0, nullptr);
    printf("  run %d: %u of %u passes with wrong pixels\n", run, bad_passes, K);
    ok_all = ok_all && !bad_passes;
  }
  CHECK(ok_all, "late vertex stages saw what the compute shader before the pass before them wrote");
  rb->Release(); zeros->Release(); x->Release();
  for (UINT k = 0; k < K; k++) { y[k]->Release(); v[k]->Release(); }
  rtv_heap->Release(); red->Release(); green->Release(); slow->Release(); root->Release();
  g.release();
  return finish("m4_latevertex");
}
