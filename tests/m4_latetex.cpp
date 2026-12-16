#include "test_common.hpp"
#include <utility>
#include "fullscreen_ps.h"
#include "fullscreen_vs.h"
#include "latetex_ps.h"
#include "latetex_vs.h"

int main() {
  const UINT W = 64, H = 64, K = 16;
  Gpu g;
  HR(g.init());
  D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
  D3D12_ROOT_PARAMETER rp[2] = {};
  rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  rp[0].Constants.Num32BitValues = 4;
  rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  rp[1].DescriptorTable = {1, &range};
  ID3D12RootSignature *root = make_root_signature(g.dev, {2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  auto gpso = [&](D3D12_SHADER_BYTECODE vs, D3D12_SHADER_BYTECODE ps, DXGI_FORMAT f) {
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
    pd.RTVFormats[0] = f;
    pd.SampleDesc.Count = 1;
    ID3D12PipelineState *p = nullptr;
    g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&p);
    return p;
  };
  ID3D12PipelineState *slow = gpso({fullscreen_vs, fullscreen_vs_len}, {latetex_ps, latetex_ps_len}, DXGI_FORMAT_R32G32B32A32_FLOAT);
  ID3D12PipelineState *green = gpso({latetex_vs, latetex_vs_len}, {fullscreen_ps, fullscreen_ps_len}, DXGI_FORMAT_R8G8B8A8_UNORM);
  CHECK(slow && green, "pipelines created");

  D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC rd = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  D3D12_RESOURCE_DESC xd = rd;
  xd.Width = 4;
  xd.Height = 1;
  xd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
  ID3D12Resource *x[K] = {}, *y[K] = {}, *z = nullptr;
  const bool mid = getenv("LATETEX_MID") && atoi(getenv("LATETEX_MID"));
  ID3D12PipelineState *red = gpso({fullscreen_vs, fullscreen_vs_len}, {fullscreen_ps, fullscreen_ps_len}, DXGI_FORMAT_R8G8B8A8_UNORM);
  HR(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&z));
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2 * K + 1};
  ID3D12DescriptorHeap *rtv_heap = nullptr, *srv_heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtv_heap));
  D3D12_DESCRIPTOR_HEAP_DESC sd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, K, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  HR(g.dev->CreateDescriptorHeap(&sd, __uuidof(ID3D12DescriptorHeap), (void **)&srv_heap));
  const UINT inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  const UINT sinc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  auto rtv = [&](UINT i) { D3D12_CPU_DESCRIPTOR_HANDLE h = cpu_start(rtv_heap); h.ptr += (SIZE_T)i * inc; return h; };
  for (UINT k = 0; k < K; k++) {
    HR(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &xd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&x[k]));
    HR(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&y[k]));
    g.dev->CreateRenderTargetView(x[k], nullptr, rtv(K + k));
    g.dev->CreateRenderTargetView(y[k], nullptr, rtv(k));
    D3D12_CPU_DESCRIPTOR_HANDLE s = cpu_start(srv_heap);
    s.ptr += (SIZE_T)k * sinc;
    g.dev->CreateShaderResourceView(x[k], nullptr, s);
  }
  g.dev->CreateRenderTargetView(z, nullptr, rtv(2 * K));
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, (UINT64)256 * H * K, D3D12_RESOURCE_STATE_COPY_DEST);
  const float zero[4] = {0, 0, 0, 0}, black[4] = {0, 0, 0, 1}, green_col[4] = {0, 1, 0, 1};
  bool ok_all = true;
  for (int run = 0; run < 3; run++) {
    g.begin();
    for (UINT k = 0; k < K; k++) {
      g.list->ClearRenderTargetView(rtv(K + k), zero, 0, nullptr);
      g.list->ClearRenderTargetView(rtv(k), black, 0, nullptr);
    }
    g.submit_and_wait();

    g.begin();
    ID3D12DescriptorHeap *heaps[] = {srv_heap};
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->SetGraphicsRootSignature(root);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const UINT iters[4] = {getenv("LATE_ITERS") ? (UINT)atoi(getenv("LATE_ITERS")) : 200000u, 0, 0, 0};
    for (UINT k = 0; k < K; k++) {
      D3D12_CPU_DESCRIPTOR_HANDLE xr = rtv(K + k), yr = rtv(k);
      D3D12_VIEWPORT xv = {0, 0, 4, 1, 0, 1}, yv = {0, 0, (float)W, (float)H, 0, 1};
      D3D12_RECT xs = {0, 0, 4, 1}, ys = {0, 0, (LONG)W, (LONG)H};
      g.list->SetPipelineState(slow);
      g.list->OMSetRenderTargets(1, &xr, FALSE, nullptr);
      g.list->RSSetViewports(1, &xv);
      g.list->RSSetScissorRects(1, &xs);
      g.list->SetGraphicsRoot32BitConstants(0, 4, iters, 0);
      g.list->DrawInstanced(3, 1, 0, 0);
      D3D12_RESOURCE_BARRIER b = transition(x[k], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
      g.list->ResourceBarrier(1, &b);
      if (mid) {
        const float red_col[4] = {1, 0, 0, 1};
        D3D12_CPU_DESCRIPTOR_HANDLE zr = rtv(2 * K);
        D3D12_RESOURCE_BARRIER zb = transition(z, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        g.list->ResourceBarrier(1, &zb);
        g.list->SetPipelineState(red);
        g.list->OMSetRenderTargets(1, &zr, FALSE, nullptr);
        g.list->RSSetViewports(1, &yv);
        g.list->RSSetScissorRects(1, &ys);
        g.list->SetGraphicsRoot32BitConstants(0, 4, red_col, 0);
        g.list->DrawInstanced(3, 1, 0, 0);
        std::swap(zb.Transition.StateBefore, zb.Transition.StateAfter);
        g.list->ResourceBarrier(1, &zb);
      }
      g.list->SetPipelineState(green);
      g.list->OMSetRenderTargets(1, &yr, FALSE, nullptr);
      g.list->RSSetViewports(1, &yv);
      g.list->RSSetScissorRects(1, &ys);
      g.list->SetGraphicsRoot32BitConstants(0, 4, green_col, 0);
      D3D12_GPU_DESCRIPTOR_HANDLE t = gpu_start(srv_heap);
      t.ptr += (UINT64)k * sinc;
      g.list->SetGraphicsRootDescriptorTable(1, t);
      g.list->DrawInstanced(3, 1, 0, 0);
    }
    for (UINT k = 0; k < K; k++) {
      D3D12_RESOURCE_BARRIER b = transition(x[k], D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      g.list->ResourceBarrier(1, &b);
    }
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
  CHECK(ok_all, "vertex shaders of late passes saw the render target the pass before them wrote");
  rb->Release();
  for (UINT k = 0; k < K; k++) { x[k]->Release(); y[k]->Release(); }
  z->Release(); red->Release(); rtv_heap->Release(); srv_heap->Release(); slow->Release(); green->Release(); root->Release();
  g.release();
  return finish("m4_latetex");
}
