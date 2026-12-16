#include "test_common.hpp"
#include "mesh_ps.h"
#include "mesh_vs.h"

#include <initializer_list>

struct Vertex {
  float x, y, z;
  float r, g, b, a;
};

int main() {
  const UINT W = 64, H = 64;
  Gpu g;
  HR(g.init());

  D3D12_ROOT_PARAMETER p = {};
  p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
  p.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
  ID3D12RootSignature *root =
      make_root_signature(g.dev, {1, &p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
  CHECK(root != nullptr, "root signature with a root CBV");
  if (!root) return finish("M2 mesh");

  D3D12_INPUT_ELEMENT_DESC layout[] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
      {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
      {"TEXCOORD", 3, DXGI_FORMAT_R32G32_FLOAT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1},
  };
  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
  pd.pRootSignature = root;
  pd.VS = {mesh_vs, mesh_vs_len};
  pd.PS = {mesh_ps, mesh_ps_len};
  pd.InputLayout = {layout, 3};
  pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  pd.SampleMask = UINT_MAX;
  pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pd.RasterizerState.DepthClipEnable = TRUE;
  pd.DepthStencilState.DepthEnable = TRUE;
  pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
  pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
  pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
  pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pd.NumRenderTargets = 1;
  pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  pd.SampleDesc.Count = 1;
  ID3D12PipelineState *opaque = nullptr, *blended = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&opaque));
  auto &bt = pd.BlendState.RenderTarget[0];
  bt.BlendEnable = TRUE;
  bt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
  bt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
  bt.BlendOp = D3D12_BLEND_OP_ADD;
  bt.SrcBlendAlpha = D3D12_BLEND_ONE;
  bt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
  bt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
  pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
  HR(g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&blended));

  Vertex verts[12];
  const float zs[3] = {0.5f, 0.7f, 0.3f};
  const float cols[3][4] = {{0, 1, 0, 1}, {1, 0, 0, 1}, {0, 0, 1, 0.5f}};
  for (int q = 0; q < 3; q++)
    for (int v = 0; v < 4; v++)
      verts[q * 4 + v] = {(v & 1) ? 0.5f : -0.5f, (v & 2) ? -1.0f : 1.0f, zs[q], cols[q][0], cols[q][1], cols[q][2], cols[q][3]};
  const float offsets[2][2] = {{-0.5f, 0}, {0.5f, 0}};
  const uint16_t indices[6] = {0, 1, 2, 2, 1, 3};
  struct Frame { float mvp[16]; float tint[4]; } frame = {{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, {1, 1, 1, 1}};

  ID3D12Resource *vb = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(verts), D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *ib = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *cb = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ);
  void *m = nullptr;
  HR(vb->Map(0, nullptr, &m)); memcpy(m, verts, sizeof(verts)); vb->Unmap(0, nullptr);
  HR(ib->Map(0, nullptr, &m)); memcpy(m, indices, sizeof(indices)); memcpy((uint8_t *)m + 128, offsets, sizeof(offsets)); ib->Unmap(0, nullptr);
  HR(cb->Map(0, nullptr, &m)); memcpy(m, &frame, sizeof(frame)); cb->Unmap(0, nullptr);

  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC td = {};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = W;
  td.Height = H;
  td.DepthOrArraySize = 1;
  td.MipLevels = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  ID3D12Resource *rt = nullptr, *depth = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&rt));
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
  UINT64 total = 0;
  g.dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &total);
  td.Format = DXGI_FORMAT_D32_FLOAT;
  td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&depth));
  ID3D12Resource *readback = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);

  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ID3D12DescriptorHeap *rtv_heap = nullptr, *dsv_heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtv_heap));
  hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&dsv_heap));
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_start(rtv_heap), dsv = cpu_start(dsv_heap);
  g.dev->CreateRenderTargetView(rt, nullptr, rtv);
  g.dev->CreateDepthStencilView(depth, nullptr, dsv);

  g.begin();
  const float black[4] = {0, 0, 0, 1};
  g.list->ClearRenderTargetView(rtv, black, 0, nullptr);
  g.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
  g.list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
  D3D12_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
  D3D12_RECT sc = {0, 0, (LONG)W, (LONG)H};
  g.list->RSSetViewports(1, &vp);
  g.list->RSSetScissorRects(1, &sc);
  g.list->SetGraphicsRootSignature(root);
  g.list->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress());
  g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  D3D12_VERTEX_BUFFER_VIEW vbv[2] = {{vb->GetGPUVirtualAddress(), sizeof(verts), sizeof(Vertex)},
                                     {ib->GetGPUVirtualAddress() + 128, sizeof(offsets), 8}};
  g.list->IASetVertexBuffers(0, 2, vbv);
  D3D12_INDEX_BUFFER_VIEW ibv = {ib->GetGPUVirtualAddress(), sizeof(indices), DXGI_FORMAT_R16_UINT};
  g.list->IASetIndexBuffer(&ibv);
  g.list->SetPipelineState(opaque);
  g.list->DrawIndexedInstanced(6, 2, 0, 0, 0);
  g.list->DrawIndexedInstanced(6, 2, 0, 4, 0);
  g.list->SetPipelineState(blended);
  g.list->DrawIndexedInstanced(6, 1, 0, 8, 0);
  D3D12_RESOURCE_BARRIER b = transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g.list->ResourceBarrier(1, &b);
  D3D12_TEXTURE_COPY_LOCATION dst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
  dst.PlacedFootprint = fp;
  D3D12_TEXTURE_COPY_LOCATION src = {rt, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  g.submit_and_wait();

  uint8_t *px = nullptr;
  HR(readback->Map(0, nullptr, (void **)&px));
  const int left[4] = {0, 128, 128, 255}, right[4] = {0, 255, 0, 255};
  UINT badL = 0, badR = 0;
  for (UINT y = 0; y < H; y++)
    for (UINT x = 0; x < W; x++) {
      const uint8_t *p = px + y * fp.Footprint.RowPitch + x * 4;
      const int *want = x < W / 2 ? left : right;
      for (int c = 0; c < 4; c++)
        if (std::abs(p[c] - want[c]) > 1) { (x < W / 2 ? badL : badR)++; break; }
    }
  const uint8_t *l = px + 32 * fp.Footprint.RowPitch + 8 * 4, *r = px + 32 * fp.Footprint.RowPitch + 56 * 4;
  CHECK(badR == 0, "right half: green in front, red hidden by depth (pixel %u,%u,%u,%u; %u wrong)", r[0], r[1], r[2], r[3], badR);
  CHECK(badL == 0, "left half: 50%% blue blended over green (pixel %u,%u,%u,%u; %u wrong)", l[0], l[1], l[2], l[3], badL);
  readback->Unmap(0, nullptr);

  for (auto *o : {(IUnknown *)rtv_heap, (IUnknown *)dsv_heap, (IUnknown *)readback, (IUnknown *)depth, (IUnknown *)rt,
                  (IUnknown *)cb, (IUnknown *)ib, (IUnknown *)vb, (IUnknown *)opaque, (IUnknown *)blended, (IUnknown *)root})
    o->Release();
  CHECK(g.release() == 0, "device released");
  return finish("M2 mesh");
}
