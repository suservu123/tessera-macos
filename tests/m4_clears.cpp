// M4 deferred clears (a clear becomes the next render pass's load action).
//  1. ClearRenderTargetView red, then a draw into the left half only (viewport): left = tint,
//     right = red (the clear must survive where nothing is drawn).
//  2. ClearRenderTargetView blue, then CopyTextureRegion (no draw): blue (pending clear flushed).
//  3. ClearDepthStencilView 0 then a draw at z = 0 with LESS: nothing passes, colour stays the
//     red clear; ClearDepthStencilView 1: the draw passes.
//  4. Two clears of the same target before a draw: the second wins.
//  5. A clear with a rect changes only the rect.
//  6. A clear whose rect covers the whole target (deferred like a rect-less clear), then a draw.
//  7. Clears of three targets (two of one size, one smaller) flushed by a copy: each keeps its own
//     colour (the two of one size share one pass).
//  8. Whole clear, then a rect clear, then a draw into the left half with depth bound: the rect clear
//     is drawn at the start of the draw's pass (left green, rect blue, rest red).
//  9. The same with the cleared target bound as the second render target of a pass whose draw writes
//     only the first: the rect clear writes attachment 1 only.
// 10. ClearRTV + ClearDSV followed by a disjoint CopyBufferRegion before Draw (and before
//     CopyTextureRegion with no draw): deferred clears survive the buffer copy, fold cleanly into
//     the draw pass, and still flush properly when followed only by CopyTextureRegion.
#include "test_common.hpp"
#include "triangle_ps.h"
#include "triangle_vs.h"

int main() {
  Gpu g;
  HR(g.init());
  D3D12_ROOT_PARAMETER rp = {};
  rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  rp.Constants = {0, 0, 4};
  ID3D12RootSignature *root = make_root_signature(g.dev, {1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
  pd.pRootSignature = root;
  pd.VS = {triangle_vs, triangle_vs_len};
  pd.PS = {triangle_ps, triangle_ps_len};
  pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  pd.SampleMask = ~0u;
  pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pd.NumRenderTargets = 1;
  pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  pd.SampleDesc.Count = 1;
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso));
  D3D12_GRAPHICS_PIPELINE_STATE_DESC dpd = pd;
  dpd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
  dpd.DepthStencilState.DepthEnable = TRUE;
  dpd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
  dpd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
  ID3D12PipelineState *dpso = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&dpd, __uuidof(ID3D12PipelineState), (void **)&dpso));

  const UINT W = 32, H = 16;
  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ID3D12Resource *rt = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&rt));
  D3D12_RESOURCE_DESC dd = td;
  dd.Format = DXGI_FORMAT_D32_FLOAT;
  dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  ID3D12Resource *ds = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&ds));
  D3D12_DESCRIPTOR_HEAP_DESC rh = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ID3D12DescriptorHeap *rheap = nullptr, *dheap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&rh, __uuidof(ID3D12DescriptorHeap), (void **)&rheap));
  D3D12_DESCRIPTOR_HEAP_DESC dh = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  HR(g.dev->CreateDescriptorHeap(&dh, __uuidof(ID3D12DescriptorHeap), (void **)&dheap));
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_start(rheap), dsv = cpu_start(dheap);
  g.dev->CreateRenderTargetView(rt, nullptr, rtv);
  g.dev->CreateDepthStencilView(ds, nullptr, dsv);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
  UINT64 total = 0;
  g.dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &total);
  ID3D12Resource *readback = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);

  auto read = [&](UINT x, UINT y, uint8_t out[4]) {
    uint8_t *m = nullptr;
    HR(readback->Map(0, nullptr, (void **)&m));
    memcpy(out, m + fp.Offset + y * fp.Footprint.RowPitch + x * 4, 4);
    readback->Unmap(0, nullptr);
  };
  auto copy_out = [&]() {
    D3D12_RESOURCE_BARRIER b = transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src = {rt, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    b = transition(rt, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g.list->ResourceBarrier(1, &b);
  };
  const float red[4] = {1, 0, 0, 1}, blue[4] = {0, 0, 1, 1}, green_tint[4] = {0, 1, 0, 1};
  auto draw_left = [&](ID3D12PipelineState *p, bool depth) {
    g.list->SetPipelineState(p);
    g.list->SetGraphicsRootSignature(root);
    g.list->SetGraphicsRoot32BitConstants(0, 4, green_tint, 0);
    g.list->OMSetRenderTargets(1, &rtv, FALSE, depth ? &dsv : nullptr);
    D3D12_VIEWPORT vp = {0, 0, W / 2.0f, (float)H, 0, 1};
    D3D12_RECT sc = {0, 0, (LONG)W, (LONG)H};
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->DrawInstanced(3, 1, 0, 0);
  };
  uint8_t l[4], r[4];

  // 1.
  g.begin();
  g.list->ClearRenderTargetView(rtv, red, 0, nullptr);
  draw_left(pso, false);
  copy_out();
  g.submit_and_wait();
  read(4, 8, l);
  read(28, 8, r);
  CHECK(l[0] == 0 && l[1] == 255 && r[0] == 255 && r[1] == 0,
        "clear then a draw into the left half: left %u,%u,%u right %u,%u,%u (want green, red)", l[0], l[1], l[2], r[0], r[1],
        r[2]);

  // 2.
  g.begin();
  g.list->ClearRenderTargetView(rtv, blue, 0, nullptr);
  copy_out();
  g.submit_and_wait();
  read(28, 8, r);
  CHECK(r[2] == 255 && r[0] == 0, "clear then a copy, no draw: %u,%u,%u (want blue)", r[0], r[1], r[2]);

  // 3.
  g.begin();
  g.list->ClearRenderTargetView(rtv, red, 0, nullptr);
  g.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);
  draw_left(dpso, true);
  copy_out();
  g.submit_and_wait();
  read(4, 8, l);
  CHECK(l[0] == 255 && l[1] == 0, "depth cleared to 0, draw at z 0 with LESS: %u,%u,%u (want red: nothing drawn)", l[0], l[1],
        l[2]);
  g.begin();
  g.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
  draw_left(dpso, true);
  copy_out();
  g.submit_and_wait();
  read(4, 8, l);
  CHECK(l[1] == 255 && l[0] == 0, "depth cleared to 1, draw at z 0 with LESS: %u,%u,%u (want green)", l[0], l[1], l[2]);

  // 10. A pass draws into the target, then a whole clear and another draw into the left half: the first pass's store is
  // dropped (D3D12MTL_STORE_DONTCARE), the clear must still win everywhere the second draw leaves alone.
  g.begin();
  draw_left(pso, false);
  g.list->ClearRenderTargetView(rtv, blue, 0, nullptr);
  draw_left(pso, false);
  copy_out();
  g.submit_and_wait();
  read(4, 8, l);
  read(28, 8, r);
  CHECK(l[1] == 255 && l[2] == 0 && r[2] == 255 && r[0] == 0,
        "draw, whole clear, draw: left %u,%u,%u right %u,%u,%u (want green, blue)", l[0], l[1], l[2], r[0], r[1], r[2]);

  // 11. The same with a copy instead of the second draw: all blue.
  g.begin();
  draw_left(pso, false);
  g.list->ClearRenderTargetView(rtv, blue, 0, nullptr);
  copy_out();
  g.submit_and_wait();
  read(4, 8, l);
  read(28, 8, r);
  CHECK(l[2] == 255 && l[1] == 0 && r[2] == 255 && r[0] == 0, "draw, whole clear, copy: left %u,%u,%u right %u,%u,%u (want blue)", l[0],
        l[1], l[2], r[0], r[1], r[2]);

  // 4.
  g.begin();
  g.list->ClearRenderTargetView(rtv, red, 0, nullptr);
  g.list->ClearRenderTargetView(rtv, blue, 0, nullptr);
  draw_left(pso, false);
  copy_out();
  g.submit_and_wait();
  read(28, 8, r);
  CHECK(r[2] == 255 && r[0] == 0, "two clears before a draw: right half %u,%u,%u (want blue)", r[0], r[1], r[2]);

  // 5. Clear with rects: red everywhere, then blue in a rect at (20,4)-(30,12) only
  g.begin();
  g.list->ClearRenderTargetView(rtv, red, 0, nullptr);
  D3D12_RECT rc = {20, 4, 30, 12};
  g.list->ClearRenderTargetView(rtv, blue, 1, &rc);
  copy_out();
  g.submit_and_wait();
  uint8_t in[4], out[4];
  read(24, 8, in);
  read(4, 8, out);
  CHECK(in[2] == 255 && in[0] == 0 && out[0] == 255 && out[2] == 0,
        "clear with a rect: inside %u,%u,%u (want blue), outside %u,%u,%u (want red)", in[0], in[1], in[2], out[0], out[1], out[2]);

  // 6.
  g.begin();
  D3D12_RECT whole = {0, 0, (LONG)W + 8, (LONG)H + 8};
  g.list->ClearRenderTargetView(rtv, blue, 1, &whole);
  draw_left(pso, false);
  copy_out();
  g.submit_and_wait();
  read(4, 8, l);
  read(28, 8, r);
  CHECK(l[1] == 255 && l[2] == 0 && r[2] == 255 && r[0] == 0,
        "whole-rect clear then a draw: left %u,%u,%u right %u,%u,%u (want green, blue)", l[0], l[1], l[2], r[0], r[1], r[2]);

  // 7.
  {
    D3D12_RESOURCE_DESC sd = td;
    sd.Width = W / 2;
    ID3D12Resource *rt2 = nullptr, *rt3 = nullptr;
    HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&rt2));
    HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &sd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&rt3));
    D3D12_DESCRIPTOR_HEAP_DESC rh3 = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3};
    ID3D12DescriptorHeap *h3 = nullptr;
    HR(g.dev->CreateDescriptorHeap(&rh3, __uuidof(ID3D12DescriptorHeap), (void **)&h3));
    const UINT inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE v[3] = {cpu_start(h3), cpu_start(h3), cpu_start(h3)};
    v[1].ptr += inc;
    v[2].ptr += 2 * inc;
    ID3D12Resource *res[3] = {rt, rt2, rt3};
    const float *col[3] = {red, blue, green_tint};
    ID3D12Resource *rb[3];
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT f[3];
    for (int i = 0; i < 3; i++) {
      g.dev->CreateRenderTargetView(res[i], nullptr, v[i]);
      D3D12_RESOURCE_DESC d = res[i]->GetDesc();
      UINT64 sz = 0;
      g.dev->GetCopyableFootprints(&d, 0, 1, 0, &f[i], nullptr, nullptr, &sz);
      rb[i] = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, sz, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    g.begin();
    for (int i = 0; i < 3; i++) g.list->ClearRenderTargetView(v[i], col[i], 0, nullptr);
    for (int i = 0; i < 3; i++) {
      D3D12_RESOURCE_BARRIER b = transition(res[i], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
      g.list->ResourceBarrier(1, &b);
      D3D12_TEXTURE_COPY_LOCATION dst = {rb[i], D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
      dst.PlacedFootprint = f[i];
      D3D12_TEXTURE_COPY_LOCATION src = {res[i], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
      g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
      b = transition(res[i], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      g.list->ResourceBarrier(1, &b);
    }
    g.submit_and_wait();
    for (int i = 0; i < 3; i++) {
      uint8_t *m = nullptr, px[4];
      HR(rb[i]->Map(0, nullptr, (void **)&m));
      const UINT x = (UINT)res[i]->GetDesc().Width - 1;
      memcpy(px, m + f[i].Offset + (H - 1) * f[i].Footprint.RowPitch + x * 4, 4);
      rb[i]->Unmap(0, nullptr);
      CHECK(px[0] == (uint8_t)(col[i][0] * 255) && px[1] == (uint8_t)(col[i][1] * 255) && px[2] == (uint8_t)(col[i][2] * 255),
            "three clears flushed by copies: target %d corner %u,%u,%u (want %g,%g,%g)", i, px[0], px[1], px[2], col[i][0] * 255,
            col[i][1] * 255, col[i][2] * 255);
      rb[i]->Release();
    }
    h3->Release();
    rt3->Release();
    rt2->Release();
  }

  // 8.
  g.begin();
  g.list->ClearRenderTargetView(rtv, red, 0, nullptr);
  g.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
  g.list->ClearRenderTargetView(rtv, blue, 1, &rc);
  draw_left(dpso, true);
  copy_out();
  g.submit_and_wait();
  read(4, 8, l);
  read(24, 8, in);
  read(28, 1, out);
  CHECK(l[1] == 255 && l[0] == 0 && in[2] == 255 && in[0] == 0 && out[0] == 255 && out[2] == 0,
        "rect clear before a draw: left %u,%u,%u rect %u,%u,%u outside %u,%u,%u (want green, blue, red)", l[0], l[1], l[2], in[0],
        in[1], in[2], out[0], out[1], out[2]);

  // 9.
  {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC md = pd;
    md.NumRenderTargets = 2;
    md.RTVFormats[1] = DXGI_FORMAT_R8G8B8A8_UNORM;
    ID3D12PipelineState *mpso = nullptr;
    HR(g.dev->CreateGraphicsPipelineState(&md, __uuidof(ID3D12PipelineState), (void **)&mpso));
    ID3D12Resource *other = nullptr;
    HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&other));
    D3D12_DESCRIPTOR_HEAP_DESC h2d = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2};
    ID3D12DescriptorHeap *h2 = nullptr;
    HR(g.dev->CreateDescriptorHeap(&h2d, __uuidof(ID3D12DescriptorHeap), (void **)&h2));
    D3D12_CPU_DESCRIPTOR_HANDLE two[2] = {cpu_start(h2), cpu_start(h2)};
    two[1].ptr += g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    g.dev->CreateRenderTargetView(other, nullptr, two[0]);
    g.dev->CreateRenderTargetView(rt, nullptr, two[1]);
    g.begin();
    g.list->ClearRenderTargetView(two[0], blue, 0, nullptr);
    g.list->ClearRenderTargetView(two[1], red, 0, nullptr);
    g.list->ClearRenderTargetView(two[1], blue, 1, &rc);
    g.list->SetPipelineState(mpso);
    g.list->SetGraphicsRootSignature(root);
    g.list->SetGraphicsRoot32BitConstants(0, 4, green_tint, 0);
    g.list->OMSetRenderTargets(2, two, FALSE, nullptr);
    D3D12_VIEWPORT vp = {0, 0, W / 2.0f, (float)H, 0, 1};
    D3D12_RECT sc = {0, 0, (LONG)W, (LONG)H};
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->DrawInstanced(3, 1, 0, 0);
    copy_out();
    g.submit_and_wait();
    read(24, 8, in);
    read(28, 1, out);
    read(4, 8, l);
    CHECK(in[2] == 255 && in[0] == 0 && out[0] == 255 && out[2] == 0,
          "rect clear of the second target: rect %u,%u,%u outside %u,%u,%u left %u,%u,%u (want blue, red; left green or red)",
          in[0], in[1], in[2], out[0], out[1], out[2], l[0], l[1], l[2]);
    h2->Release();
    other->Release();
    mpso->Release();
  }

  // 10. Deferred RTV/DSV clears kept across a disjoint CopyBufferRegion before Draw (and flushed before CopyTextureRegion).
  {
    ID3D12Resource *up = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 64, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource *gpu_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 64, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource *buf_rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 64, D3D12_RESOURCE_STATE_COPY_DEST);
    uint32_t *um = nullptr;
    HR(up->Map(0, nullptr, (void **)&um));
    for (uint32_t i = 0; i < 16; i++) um[i] = 0xC0010000u + i;
    up->Unmap(0, nullptr);

    g.begin();
    g.list->ClearRenderTargetView(rtv, red, 0, nullptr);
    g.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    g.list->CopyBufferRegion(gpu_buf, 0, up, 0, 64);
    D3D12_RESOURCE_BARRIER bb = transition(gpu_buf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &bb);
    g.list->CopyBufferRegion(buf_rb, 0, gpu_buf, 0, 64);
    draw_left(dpso, true);
    copy_out();
    g.submit_and_wait();
    read(4, 8, l);
    read(28, 8, r);
    CHECK(l[1] == 255 && l[0] == 0 && r[0] == 255 && r[2] == 0,
          "clear + CopyBufferRegion + draw: left %u,%u,%u right %u,%u,%u (want green, red)", l[0], l[1], l[2], r[0], r[1], r[2]);
    uint32_t *rm = nullptr;
    HR(buf_rb->Map(0, nullptr, (void **)&rm));
    for (uint32_t i = 0; i < 16; i++)
      CHECK(rm[i] == 0xC0010000u + i, "clear + CopyBufferRegion payload[%u] = 0x%x (want 0x%x)", i, rm[i], 0xC0010000u + i);
    buf_rb->Unmap(0, nullptr);

    // No-draw path: ClearRTV -> disjoint CopyBufferRegion -> CopyTextureRegion must still flush the clear.
    g.begin();
    g.list->ClearRenderTargetView(rtv, blue, 0, nullptr);
    bb = transition(gpu_buf, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    g.list->ResourceBarrier(1, &bb);
    g.list->CopyBufferRegion(gpu_buf, 0, up, 0, 64);
    copy_out();
    g.submit_and_wait();
    read(4, 8, l);
    read(28, 8, r);
    CHECK(l[2] == 255 && l[0] == 0 && r[2] == 255 && r[0] == 0,
          "clear + CopyBufferRegion + CopyTextureRegion: left %u,%u,%u right %u,%u,%u (want blue, blue)", l[0], l[1], l[2], r[0], r[1], r[2]);

    buf_rb->Release();
    gpu_buf->Release();
    up->Release();
  }

  readback->Release();
  rheap->Release();
  dheap->Release();
  ds->Release();
  rt->Release();
  dpso->Release();
  pso->Release();
  root->Release();
  g.release();
  return finish("m4_clears");
}
