#include "test_common.hpp"
#include "missinginput_ps.h"
#include "missinginput_vs.h"

int main() {
  Gpu g;
  HR(g.init());
  ID3D12RootSignature *root =
      make_root_signature(g.dev, {0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
  D3D12_INPUT_ELEMENT_DESC el = {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
  pd.pRootSignature = root;
  pd.VS = {missinginput_vs, missinginput_vs_len};
  pd.PS = {missinginput_ps, missinginput_ps_len};
  pd.InputLayout = {&el, 1};
  pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  pd.SampleMask = UINT_MAX;
  pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pd.RasterizerState.DepthClipEnable = TRUE;
  pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pd.NumRenderTargets = 1;
  pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  pd.SampleDesc.Count = 4;
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso));

  const float verts[6] = {-1, 1, 1, 1, -1, -1};
  ID3D12Resource *vb = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(verts), D3D12_RESOURCE_STATE_GENERIC_READ);
  void *vp = nullptr;
  HR(vb->Map(0, nullptr, &vp));
  memcpy(vp, verts, sizeof(verts));
  D3D12_VERTEX_BUFFER_VIEW vbv = {vb->GetGPUVirtualAddress(), sizeof(verts), 8};

  const UINT W = 64, H = 64;
  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC md = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {4, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ID3D12Resource *ms = nullptr, *dst[3] = {};
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&ms));
  D3D12_RESOURCE_DESC sd = md;
  sd.SampleDesc.Count = 1;
  for (int i = 0; i < 3; i++) {
    sd.Flags = i == 1 ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &sd, i == 2 ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_RESOLVE_DEST,
                                      nullptr, __uuidof(ID3D12Resource), (void **)&dst[i]));
  }
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2};
  ID3D12DescriptorHeap *rtvs = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtvs));
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_start(rtvs), rtv2 = rtv;
  rtv2.ptr += g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  g.dev->CreateRenderTargetView(ms, nullptr, rtv);
  g.dev->CreateRenderTargetView(dst[2], nullptr, rtv2);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
  UINT64 total = 0;
  g.dev->GetCopyableFootprints(&sd, 0, 1, 0, &fp, nullptr, nullptr, &total);
  ID3D12Resource *rb[3];
  for (auto &r : rb) r = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);

  g.begin();
  const float black[4] = {0, 0, 0, 1}, white[4] = {1, 1, 1, 1};
  g.list->ClearRenderTargetView(rtv2, white, 0, nullptr);
  g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  g.list->ClearRenderTargetView(rtv, black, 0, nullptr);
  D3D12_VIEWPORT vpt = {0, 0, (float)W, (float)H, 0, 1};
  D3D12_RECT sc = {0, 0, (LONG)W, (LONG)H};
  g.list->RSSetViewports(1, &vpt);
  g.list->RSSetScissorRects(1, &sc);
  g.list->SetPipelineState(pso);
  g.list->SetGraphicsRootSignature(root);
  g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  g.list->IASetVertexBuffers(0, 1, &vbv);
  g.list->DrawInstanced(3, 1, 0, 0);
  D3D12_RESOURCE_BARRIER b[2] = {transition(ms, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE),
                                 transition(dst[2], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_DEST)};
  g.list->ResourceBarrier(2, b);
  g.list->ResolveSubresource(dst[0], 0, ms, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
  g.list->ResolveSubresource(dst[1], 0, ms, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
  D3D12_RECT region = {0, 0, 16, 16};
  ((ID3D12GraphicsCommandList1 *)g.list)->ResolveSubresourceRegion(dst[2], 0, 8, 8, ms, 0, &region, DXGI_FORMAT_R8G8B8A8_UNORM,
                                                                  D3D12_RESOLVE_MODE_AVERAGE);
  for (int i = 0; i < 3; i++) {
    D3D12_RESOURCE_BARRIER t = transition(dst[i], D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &t);
    D3D12_TEXTURE_COPY_LOCATION d = {rb[i], D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    d.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION s = {dst[i], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    g.list->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
  }
  g.submit_and_wait();

  auto expect = [&](int x, int y) {
    const int s = x + y;
    return s < W - 2 ? 128 : s > W ? 0 : -1;
  };
  const char *what[3] = {"into a render target", "into a texture without render-target use", "a region into (8, 8)"};
  for (int i = 0; i < 3; i++) {
    const uint8_t *m = nullptr;
    HR(rb[i]->Map(0, nullptr, (void **)&m));
    uint32_t bad = 0, between = 0;
    for (UINT y = 0; y < H; y++)
      for (UINT x = 0; x < W; x++) {
        const uint8_t *p = m + fp.Offset + y * fp.Footprint.RowPitch + x * 4;
        int want;
        if (i == 2) {
          if (x < 8 || y < 8 || x >= 24 || y >= 24) want = 255;
          else want = expect(x - 8, y - 8);
        } else
          want = expect(x, y);
        if (want == -1) {
          between += p[0] > 8 && p[0] < 120;
          bad += p[0] > 129;
        } else
          bad += abs((int)p[0] - want) > 1 || p[3] != 255;
      }
    rb[i]->Unmap(0, nullptr);
    if (i < 2)
      CHECK(bad == 0 && between > 10, "resolve %s: %u wrong pixels, %u averaged edge pixels", what[i], bad, between);
    else
      CHECK(bad == 0, "resolve %s: %u wrong pixels", what[i], bad);
  }
  for (auto *r : rb) r->Release();
  for (auto *d : dst) d->Release();
  rtvs->Release(); ms->Release(); vb->Release(); pso->Release(); root->Release();
  g.release();
  return finish("m4_resolve");
}
