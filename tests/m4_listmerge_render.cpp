#include "test_common.hpp"
#include "triangle_ps.h"
#include "triangle_vs.h"

#include <utility>

int main() {
  Gpu g;
  HR(g.init());
  D3D12_ROOT_PARAMETER param = {};
  param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  param.Constants = {0, 0, 4};
  ID3D12RootSignature *root = make_root_signature(g.dev, {1, &param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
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
  ID3D12PipelineState *opaque = nullptr, *add = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&opaque));
  auto &bt = pd.BlendState.RenderTarget[0];
  bt.BlendEnable = TRUE;
  bt.SrcBlend = bt.DestBlend = bt.SrcBlendAlpha = bt.DestBlendAlpha = D3D12_BLEND_ONE;
  bt.BlendOp = bt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
  HR(g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&add));

  const UINT W = 192, H = 64;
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

  D3D12_HEAP_PROPERTIES rbp = {D3D12_HEAP_TYPE_READBACK};
  D3D12_RESOURCE_DESC md = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                            D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
  ID3D12Resource *marks = nullptr;
  HR(g.dev->CreateCommittedResource(&rbp, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&marks));

  const int LISTS = 5;
  ID3D12CommandAllocator *allocs[LISTS];
  ID3D12GraphicsCommandList *lists[LISTS];
  struct Draw { ID3D12PipelineState *pso; int third; float tint[4]; };
  const Draw draws[4] = {{opaque, 0, {1, 0, 0, 1}}, {opaque, 1, {0, 1, 0, 1}}, {add, 2, {0, 0, 1, 1}}, {opaque, 1, {1, 1, 1, 1}}};
  for (int l = 0; l < LISTS; l++) {
    HR(g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&allocs[l]));
    HR(g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs[l], nullptr, __uuidof(ID3D12GraphicsCommandList),
                                (void **)&lists[l]));
    ID3D12GraphicsCommandList *c = lists[l];
    if (l < 4) {
      const Draw &d = draws[l];
      if (l > 0) {
        ID3D12GraphicsCommandList2 *c2 = nullptr;
        HR(c->QueryInterface(__uuidof(ID3D12GraphicsCommandList2), (void **)&c2));
        D3D12_WRITEBUFFERIMMEDIATE_PARAMETER wp = {marks->GetGPUVirtualAddress() + 4 * l, 0xc0de0000u + l};
        c2->WriteBufferImmediate(1, &wp, nullptr);
        c2->Release();
      }
      c->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
      if (l == 0) {
        const float black[4] = {0, 0, 0, 1};
        c->ClearRenderTargetView(rtv, black, 0, nullptr);
      }
      D3D12_VIEWPORT vp = {(float)(d.third * W / 3), 0, (float)(W / 3), (float)H, 0, 1};
      D3D12_RECT sc = {(LONG)(d.third * W / 3), 0, (LONG)((d.third + 1) * W / 3), (LONG)H};
      c->RSSetViewports(1, &vp);
      c->RSSetScissorRects(1, &sc);
      c->SetPipelineState(d.pso);
      c->SetGraphicsRootSignature(root);
      c->SetGraphicsRoot32BitConstants(0, 4, d.tint, 0);
      c->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      c->DrawInstanced(3, 1, 0, 0);
    } else {
      D3D12_RESOURCE_BARRIER b = transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
      c->ResourceBarrier(1, &b);
      D3D12_TEXTURE_COPY_LOCATION dst = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
      dst.PlacedFootprint = fp;
      D3D12_TEXTURE_COPY_LOCATION src = {rt, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
      c->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
      std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
      c->ResourceBarrier(1, &b);
    }
    HR(c->Close());
  }
  const uint8_t want[3][4] = {{255, 0, 0, 255}, {255, 255, 255, 255}, {0, 0, 255, 255}};
  uint32_t bad = 0;
  for (int run = 0; run < 5; run++) {
    g.queue->ExecuteCommandLists(LISTS, reinterpret_cast<ID3D12CommandList *const *>(lists));
    g.flush();
    const uint8_t *m = nullptr;
    HR(rb->Map(0, nullptr, (void **)&m));
    for (UINT y = 0; y < H; y++)
      for (UINT x = 0; x < W; x++) {
        const uint8_t *p = m + fp.Offset + y * fp.Footprint.RowPitch + x * 4;
        bad += memcmp(p, want[x * 3 / W], 4) != 0;
      }
    rb->Unmap(0, nullptr);
  }
  CHECK(bad == 0, "4 lists drawing into one target without barriers: red | white (list 3 over list 1's green) | blue "
        "(%u of %u pixels wrong in 5 runs)", bad, 5 * W * H);
  uint32_t *mk = nullptr;
  HR(marks->Map(0, nullptr, (void **)&mk));
  CHECK(mk[1] == 0xc0de0001u && mk[2] == 0xc0de0002u && mk[3] == 0xc0de0003u, "markers of lists 1-3: %08x %08x %08x", mk[1],
        mk[2], mk[3]);
  marks->Unmap(0, nullptr);
  marks->Release();
  for (int l = 0; l < LISTS; l++) { lists[l]->Release(); allocs[l]->Release(); }
  rb->Release(); rtvs->Release(); rt->Release(); add->Release(); opaque->Release();

  {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd2 = {};
    pd2.pRootSignature = root;
    pd2.VS = {triangle_vs, triangle_vs_len};
    pd2.PS = {triangle_ps, triangle_ps_len};
    pd2.BlendState.IndependentBlendEnable = TRUE;
    pd2.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd2.BlendState.RenderTarget[1].RenderTargetWriteMask = 0;
    pd2.SampleMask = UINT_MAX;
    pd2.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd2.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd2.RasterizerState.DepthClipEnable = TRUE;
    pd2.DepthStencilState.DepthEnable = TRUE;
    pd2.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pd2.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    pd2.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd2.NumRenderTargets = 2;
    pd2.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd2.RTVFormats[1] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd2.DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    pd2.SampleDesc.Count = 1;
    ID3D12PipelineState *pso2 = nullptr;
    HR(g.dev->CreateGraphicsPipelineState(&pd2, __uuidof(ID3D12PipelineState), (void **)&pso2));

    ID3D12Resource *rt0 = nullptr, *rt1 = nullptr, *dsv_tex = nullptr;
    HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&rt0));
    HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&rt1));
    D3D12_RESOURCE_DESC dd = td;
    dd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&dsv_tex));
    D3D12_DESCRIPTOR_HEAP_DESC rh2 = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2};
    D3D12_DESCRIPTOR_HEAP_DESC dh2 = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
    ID3D12DescriptorHeap *rtv_heap2 = nullptr, *dsv_heap2 = nullptr;
    HR(g.dev->CreateDescriptorHeap(&rh2, __uuidof(ID3D12DescriptorHeap), (void **)&rtv_heap2));
    HR(g.dev->CreateDescriptorHeap(&dh2, __uuidof(ID3D12DescriptorHeap), (void **)&dsv_heap2));
    const UINT rtv_inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv2[2] = {cpu_start(rtv_heap2), {cpu_start(rtv_heap2).ptr + rtv_inc}};
    D3D12_CPU_DESCRIPTOR_HANDLE dsv2 = cpu_start(dsv_heap2);
    g.dev->CreateRenderTargetView(rt0, nullptr, rtv2[0]);
    g.dev->CreateRenderTargetView(rt1, nullptr, rtv2[1]);
    g.dev->CreateDepthStencilView(dsv_tex, nullptr, dsv2);
    ID3D12Resource *rb2 = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);

    auto make_sub_bar = [](ID3D12Resource *r, UINT sub, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
      D3D12_RESOURCE_BARRIER x = {};
      x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      x.Transition = {r, sub, a, b};
      return x;
    };
    const float tints[3][4] = {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}};
    ID3D12CommandAllocator *a2[4];
    ID3D12GraphicsCommandList *l2[4];
    for (int i = 0; i < 4; i++) {
      HR(g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&a2[i]));
      HR(g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a2[i], nullptr, __uuidof(ID3D12GraphicsCommandList),
                                  (void **)&l2[i]));
      ID3D12GraphicsCommandList *c = l2[i];
      if (i < 3) {
        D3D12_RESOURCE_BARRIER in_b[4] = {
            make_sub_bar(rt0, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET),
            make_sub_bar(rt1, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET),
            make_sub_bar(dsv_tex, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_DEPTH_WRITE),
            make_sub_bar(dsv_tex, 1, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_DEPTH_WRITE),
        };
        c->ResourceBarrier(4, in_b);
        c->OMSetRenderTargets(2, rtv2, FALSE, &dsv2);
        if (i == 0) {
          const float blk[4] = {0, 0, 0, 1};
          c->ClearRenderTargetView(rtv2[0], blk, 0, nullptr);
          c->ClearDepthStencilView(dsv2, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, nullptr);
        }
        D3D12_VIEWPORT vp = {(float)(i * W / 3), 0, (float)(W / 3), (float)H, 0, 1};
        D3D12_RECT sc = {(LONG)(i * W / 3), 0, (LONG)((i + 1) * W / 3), (LONG)H};
        c->RSSetViewports(1, &vp);
        c->RSSetScissorRects(1, &sc);
        c->SetPipelineState(pso2);
        c->SetGraphicsRootSignature(root);
        c->SetGraphicsRoot32BitConstants(0, 4, tints[i], 0);
        c->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->DrawInstanced(3, 1, 0, 0);
        D3D12_RESOURCE_BARRIER out_b[4] = {
            make_sub_bar(rt0, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON),
            make_sub_bar(rt1, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON),
            make_sub_bar(dsv_tex, 0, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON),
            make_sub_bar(dsv_tex, 1, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON),
        };
        c->ResourceBarrier(4, out_b);
      } else {
        D3D12_RESOURCE_BARRIER b = transition(rt0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        c->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst = {rb2, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dst.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION src = {rt0, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        c->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        c->ResourceBarrier(1, &b);
      }
      HR(c->Close());
    }
    const uint8_t want2[3][4] = {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}};
    uint32_t bad2 = 0;
    for (int run = 0; run < 3; run++) {
      for (int i = 0; i < 4; i++) {
        ID3D12CommandList *one = l2[i];
        g.queue->ExecuteCommandLists(1, &one);
      }
      g.flush();
      const uint8_t *m = nullptr;
      HR(rb2->Map(0, nullptr, (void **)&m));
      for (UINT y = 0; y < H; y++)
        for (UINT x = 0; x < W; x++) {
          const uint8_t *p = m + fp.Offset + y * fp.Footprint.RowPitch + x * 4;
          bad2 += memcmp(p, want2[x * 3 / W], 4) != 0;
        }
      rb2->Unmap(0, nullptr);
    }
    CHECK(bad2 == 0, "multi-RT + D32S8 plane-0/1 symmetric barrier merge across submits (%u of %u pixels wrong)", bad2,
          3 * W * H);
    for (int i = 0; i < 4; i++) { l2[i]->Release(); a2[i]->Release(); }
    rb2->Release(); dsv_heap2->Release(); rtv_heap2->Release(); dsv_tex->Release(); rt1->Release(); rt0->Release();
    pso2->Release();
  }
  root->Release();
  g.release();
  return finish("m4_listmerge_render");
}
