#include "test_common.hpp"

#include <initializer_list>
#include "tess_ds.h"
#include "tess_ds1.h"
#include "tess_hs.h"
#include "tess_hs1.h"
#include "tess_ps.h"
#include "tess_vs.h"

int main() {
  Gpu g;
  HR(g.init());
  D3D12_ROOT_PARAMETER rp = {};
  rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  rp.Constants = {0, 0, 5};
  ID3D12RootSignature *root = make_root_signature(
      g.dev, {1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
  D3D12_INPUT_ELEMENT_DESC el = {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
  pd.pRootSignature = root;
  pd.VS = {tess_vs, tess_vs_len};
  pd.HS = {tess_hs, tess_hs_len};
  pd.DS = {tess_ds, tess_ds_len};
  pd.PS = {tess_ps, tess_ps_len};
  pd.InputLayout = {&el, 1};
  pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  pd.SampleMask = ~0u;
  pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
  pd.NumRenderTargets = 1;
  pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  pd.SampleDesc.Count = 1;
  ID3D12PipelineState *tri = nullptr, *pt = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&tri));
  pd.HS = {tess_hs1, tess_hs1_len};
  pd.DS = {tess_ds1, tess_ds1_len};
  HR(g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pt));

  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ID3D12Resource *rt = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&rt));
  D3D12_DESCRIPTOR_HEAP_DESC rh = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ID3D12DescriptorHeap *rheap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&rh, __uuidof(ID3D12DescriptorHeap), (void **)&rheap));
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_start(rheap);
  g.dev->CreateRenderTargetView(rt, nullptr, rtv);

  float verts[5 + 300][2] = {{-1, 1}, {1, 1}, {-1, -1}, {-0.5f, 0.5f}, {0.5f, -0.5f}};
  for (int i = 0; i < 300; i++) {
    verts[5 + i][0] = i == 299 ? -0.5f : 0.5f;
    verts[5 + i][1] = i == 299 ? 0.5f : -0.5f;
  }
  ID3D12Resource *vb = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(verts), D3D12_RESOURCE_STATE_GENERIC_READ);
  void *m = nullptr;
  HR(vb->Map(0, nullptr, &m));
  memcpy(m, verts, sizeof(verts));
  vb->Unmap(0, nullptr);
  const uint16_t idx[5] = {9, 9, 0, 1, 2};
  ID3D12Resource *ib = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(idx), D3D12_RESOURCE_STATE_GENERIC_READ);
  HR(ib->Map(0, nullptr, &m));
  memcpy(m, idx, sizeof(idx));
  ib->Unmap(0, nullptr);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT lf;
  UINT64 total = 0;
  g.dev->GetCopyableFootprints(&td, 0, 1, 0, &lf, nullptr, nullptr, &total);
  ID3D12Resource *readback = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);

  struct Want { int x, y; uint8_t rgba[4]; };
  auto run = [&](ID3D12PipelineState *pso, D3D_PRIMITIVE_TOPOLOGY topo, bool indexed, UINT count, UINT start,
                 const float consts[5], const char *what, std::initializer_list<Want> wants, UINT instances = 1) {
    g.begin();
    const float black[4] = {0, 0, 0, 0};
    g.list->ClearRenderTargetView(rtv, black, 0, nullptr);
    g.list->SetPipelineState(pso);
    g.list->SetGraphicsRootSignature(root);
    g.list->SetGraphicsRoot32BitConstants(0, 5, consts, 0);
    g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp = {0, 0, 16, 16, 0, 1};
    D3D12_RECT sc = {0, 0, 16, 16};
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    g.list->IASetPrimitiveTopology(topo);
    D3D12_VERTEX_BUFFER_VIEW vbv = {vb->GetGPUVirtualAddress(), sizeof(verts), 8};
    g.list->IASetVertexBuffers(0, 1, &vbv);
    if (indexed) {
      D3D12_INDEX_BUFFER_VIEW ibv = {ib->GetGPUVirtualAddress(), sizeof(idx), DXGI_FORMAT_R16_UINT};
      g.list->IASetIndexBuffer(&ibv);
      g.list->DrawIndexedInstanced(count, instances, start, 0, 0);
    } else {
      g.list->DrawInstanced(count, instances, start, 0);
    }
    D3D12_RESOURCE_BARRIER b = transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION ld = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    ld.PlacedFootprint = lf;
    D3D12_TEXTURE_COPY_LOCATION ls = {rt, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    g.list->CopyTextureRegion(&ld, 0, 0, 0, &ls, nullptr);
    b = transition(rt, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g.list->ResourceBarrier(1, &b);
    g.submit_and_wait();
    uint8_t *lm = nullptr;
    HR(readback->Map(0, nullptr, (void **)&lm));
    for (const Want &w : wants) {
      const uint8_t *p = lm + lf.Offset + w.y * lf.Footprint.RowPitch + w.x * 4;
      CHECK(!memcmp(p, w.rgba, 4), "%s: pixel (%d,%d) = %u,%u,%u,%u, want %u,%u,%u,%u", what, w.x, w.y, p[0], p[1], p[2],
            p[3], w.rgba[0], w.rgba[1], w.rgba[2], w.rgba[3]);
    }
    readback->Unmap(0, nullptr);
  };
  const uint8_t K[4] = {0, 0, 0, 0}, R[4] = {255, 0, 0, 255}, G[4] = {0, 255, 0, 255}, B[4] = {0, 0, 255, 255};
  auto want = [](int x, int y, const uint8_t c[4]) { return Want{x, y, {c[0], c[1], c[2], c[3]}}; };
  const float c1[5] = {1, 0, 0, 1, 3};
  run(tri, D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST, false, 3, 0, c1, "3-point patch, DrawInstanced",
      {want(2, 2, R), want(6, 3, R), want(13, 13, K)});
  const float c2[5] = {0, 1, 0, 1, 2};
  run(tri, D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST, true, 3, 2, c2, "3-point patch, DrawIndexedInstanced",
      {want(2, 2, G), want(13, 13, K)});
  const float c3[5] = {1, 1, 1, 1, 0};
  run(tri, D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST, false, 3, 0, c3, "3-point patch, factor 0 (culled)",
      {want(2, 2, K)});
  const float c4[5] = {0, 0, 1, 1, 4};
  run(pt, D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST, false, 2, 3, c4, "1-point patches expanded to squares",
      {want(3, 3, B), want(12, 12, B), want(12, 3, K), want(3, 12, K)});
  run(pt, D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST, false, 300, 5, c4, "300 1-point patches, 3 instances",
      {want(3, 3, B), want(12, 12, B), want(12, 3, K)}, 3);

  readback->Release();
  ib->Release();
  vb->Release();
  rheap->Release();
  rt->Release();
  pt->Release();
  tri->Release();
  root->Release();
  g.release();
  return finish("m4_tess");
}
