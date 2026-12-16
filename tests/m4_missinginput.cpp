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
  pd.SampleDesc.Count = 1;
  ID3D12PipelineState *pso = nullptr;
  HRESULT hr = g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso);
  CHECK(SUCCEEDED(hr) && pso, "pipeline with inputs missing from the layout is created (hr %08x)", (unsigned)hr);
  if (!pso) return finish("m4_missinginput");

  const float verts[6] = {-1, 1, 3, 1, -1, -3};
  ID3D12Resource *vb = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(verts), D3D12_RESOURCE_STATE_GENERIC_READ);
  void *vp = nullptr;
  HR(vb->Map(0, nullptr, &vp));
  memcpy(vp, verts, sizeof(verts));
  D3D12_VERTEX_BUFFER_VIEW vbv = {vb->GetGPUVirtualAddress(), sizeof(verts), 8};

  const UINT W = 64, H = 64;
  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ID3D12Resource *rt = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&rt));
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ID3D12DescriptorHeap *rtvs = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtvs));
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_start(rtvs);
  g.dev->CreateRenderTargetView(rt, nullptr, rtv);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
  UINT64 total = 0;
  g.dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &total);
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);

  g.begin();
  const float black[4] = {0, 0, 0, 0};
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
  D3D12_RESOURCE_BARRIER b = transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g.list->ResourceBarrier(1, &b);
  D3D12_TEXTURE_COPY_LOCATION dst = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
  dst.PlacedFootprint = fp;
  D3D12_TEXTURE_COPY_LOCATION src = {rt, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  g.submit_and_wait();
  const uint8_t *m = nullptr;
  HR(rb->Map(0, nullptr, (void **)&m));
  uint32_t bad = 0;
  uint8_t first[4] = {};
  memcpy(first, m + fp.Offset, 4);
  for (UINT y = 0; y < H; y++)
    for (UINT x = 0; x < W; x++) {
      const uint8_t *p = m + fp.Offset + y * fp.Footprint.RowPitch + x * 4;
      bad += !(p[0] >= 127 && p[0] <= 128 && p[1] >= 127 && p[1] <= 128 && p[2] >= 127 && p[2] <= 128 && p[3] == 255);
    }
  rb->Unmap(0, nullptr);
  CHECK(bad == 0, "missing float and uint inputs read 0: 0.5 grey (%u of %u pixels wrong, first %u %u %u %u)", bad, W * H,
        first[0], first[1], first[2], first[3]);
  rb->Release(); rtvs->Release(); rt->Release(); vb->Release(); pso->Release(); root->Release();
  g.release();
  return finish("m4_missinginput");
}
