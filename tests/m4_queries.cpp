#include "test_common.hpp"
#include "occlusion_ps.h"
#include "occlusion_vs.h"

int main() {
  Gpu g;
  HR(g.init());
  const bool fake = getenv("D3D12MTL_OCCLUSION_FAKE") != nullptr;
  D3D12_QUERY_HEAP_DESC qd = {D3D12_QUERY_HEAP_TYPE_OCCLUSION, 8, 0};
  ID3D12QueryHeap *occ = nullptr, *ts = nullptr, *big = nullptr;
  HR(g.dev->CreateQueryHeap(&qd, __uuidof(ID3D12QueryHeap), (void **)&occ));
  qd.Count = 65536;
  HR(g.dev->CreateQueryHeap(&qd, __uuidof(ID3D12QueryHeap), (void **)&big));
  qd.Count = 8;
  qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
  HR(g.dev->CreateQueryHeap(&qd, __uuidof(ID3D12QueryHeap), (void **)&ts));
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 512, D3D12_RESOURCE_STATE_COPY_DEST);
  ID3D12Resource *gpu = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_COPY_DEST);

  D3D12_ROOT_PARAMETER rp = {};
  rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  rp.Constants.Num32BitValues = 1;
  rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  ID3D12RootSignature *root = make_root_signature(g.dev, {1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
  pd.pRootSignature = root;
  pd.VS = {occlusion_vs, occlusion_vs_len};
  pd.PS = {occlusion_ps, occlusion_ps_len};
  pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  pd.SampleMask = UINT_MAX;
  pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pd.RasterizerState.DepthClipEnable = TRUE;
  pd.DepthStencilState.DepthEnable = TRUE;
  pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
  pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
  pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
  pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pd.NumRenderTargets = 1;
  pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  pd.SampleDesc.Count = 1;
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso));

  const UINT W = 64, H = 64;
  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ID3D12Resource *rt = nullptr, *ds = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&rt));
  td.Format = DXGI_FORMAT_D32_FLOAT;
  td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&ds));
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ID3D12DescriptorHeap *rtvs = nullptr, *dsvs = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtvs));
  hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&dsvs));
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_start(rtvs), dsv = cpu_start(dsvs);
  g.dev->CreateRenderTargetView(rt, nullptr, rtv);
  g.dev->CreateDepthStencilView(ds, nullptr, dsv);

  auto setup = [&]() {
    const float black[4] = {0, 0, 0, 0};
    g.list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    g.list->ClearRenderTargetView(rtv, black, 0, nullptr);
    g.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    D3D12_VIEWPORT vpt = {0, 0, (float)W, (float)H, 0, 1};
    D3D12_RECT sc = {0, 0, (LONG)W, (LONG)H};
    g.list->RSSetViewports(1, &vpt);
    g.list->RSSetScissorRects(1, &sc);
    g.list->SetPipelineState(pso);
    g.list->SetGraphicsRootSignature(root);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->SetGraphicsRoot32BitConstant(0, 0, 0);
    g.list->DrawInstanced(6, 1, 0, 0);
  };
  auto query_on = [&](ID3D12QueryHeap *h, D3D12_QUERY_TYPE t, UINT i, UINT quad) {
    g.list->BeginQuery(h, t, i);
    g.list->SetGraphicsRoot32BitConstant(0, quad, 0);
    g.list->DrawInstanced(6, 1, 0, 0);
    g.list->EndQuery(h, t, i);
  };
  auto query = [&](D3D12_QUERY_TYPE t, UINT i, UINT quad) { query_on(occ, t, i, quad); };

  g.begin();
  g.list->EndQuery(ts, D3D12_QUERY_TYPE_TIMESTAMP, 0);
  setup();
  query(D3D12_QUERY_TYPE_OCCLUSION, 0, 1);
  g.list->EndQuery(ts, D3D12_QUERY_TYPE_TIMESTAMP, 1);
  query(D3D12_QUERY_TYPE_OCCLUSION, 1, 2);
  g.list->EndQuery(ts, D3D12_QUERY_TYPE_TIMESTAMP, 2);
  query(D3D12_QUERY_TYPE_BINARY_OCCLUSION, 2, 2);
  query(D3D12_QUERY_TYPE_BINARY_OCCLUSION, 3, 1);
  g.list->EndQuery(ts, D3D12_QUERY_TYPE_TIMESTAMP, 3);
  g.list->ResolveQueryData(occ, D3D12_QUERY_TYPE_OCCLUSION, 0, 2, rb, 0);
  g.list->ResolveQueryData(occ, D3D12_QUERY_TYPE_BINARY_OCCLUSION, 2, 2, rb, 16);
  g.list->ResolveQueryData(ts, D3D12_QUERY_TYPE_TIMESTAMP, 0, 4, rb, 32);
  g.list->ResolveQueryData(ts, D3D12_QUERY_TYPE_TIMESTAMP, 0, 4, gpu, 32);
  D3D12_RESOURCE_BARRIER b = transition(gpu, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g.list->ResourceBarrier(1, &b);
  g.list->CopyBufferRegion(rb, 64, gpu, 0, 64);
  g.submit_and_wait();

  g.begin();
  setup();
  query(D3D12_QUERY_TYPE_OCCLUSION, 1, 2);
  b = transition(gpu, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
  g.list->ResourceBarrier(1, &b);
  g.list->ResolveQueryData(occ, D3D12_QUERY_TYPE_OCCLUSION, 1, 1, gpu, 0);
  b = transition(gpu, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g.list->ResourceBarrier(1, &b);
  g.list->CopyBufferRegion(rb, 128, gpu, 0, 8);
  g.submit_and_wait();

  g.begin();
  setup();
  query(D3D12_QUERY_TYPE_OCCLUSION, 1, 2);
  g.list->ResolveQueryData(occ, D3D12_QUERY_TYPE_OCCLUSION, 1, 1, rb, 160);
  g.list->DrawInstanced(6, 1, 0, 0);
  query(D3D12_QUERY_TYPE_OCCLUSION, 1, 2);
  g.list->ResolveQueryData(occ, D3D12_QUERY_TYPE_OCCLUSION, 1, 1, rb, 168);
  query(D3D12_QUERY_TYPE_OCCLUSION, 0, 1);
  g.list->ResolveQueryData(occ, D3D12_QUERY_TYPE_OCCLUSION, 0, 1, rb, 176);
  g.list->DrawInstanced(6, 1, 0, 0);
  g.submit_and_wait();

  g.begin();
  setup();
  query_on(big, D3D12_QUERY_TYPE_OCCLUSION, 0, 2);
  query_on(big, D3D12_QUERY_TYPE_OCCLUSION, 1, 1);
  query_on(big, D3D12_QUERY_TYPE_OCCLUSION, 16382, 1);
  query_on(big, D3D12_QUERY_TYPE_OCCLUSION, 16383, 2);
  query_on(big, D3D12_QUERY_TYPE_OCCLUSION, 16384, 2);
  query_on(big, D3D12_QUERY_TYPE_OCCLUSION, 16385, 1);
  query_on(big, D3D12_QUERY_TYPE_OCCLUSION, 32767, 2);
  query_on(big, D3D12_QUERY_TYPE_OCCLUSION, 32768, 2);
  query_on(big, D3D12_QUERY_TYPE_OCCLUSION, 57561, 2);
  query_on(big, D3D12_QUERY_TYPE_OCCLUSION, 57562, 1);
  g.list->ResolveQueryData(big, D3D12_QUERY_TYPE_OCCLUSION, 0, 2, rb, 256);
  g.list->ResolveQueryData(big, D3D12_QUERY_TYPE_OCCLUSION, 16382, 4, rb, 272);
  g.list->ResolveQueryData(big, D3D12_QUERY_TYPE_OCCLUSION, 32767, 2, rb, 304);
  g.list->ResolveQueryData(big, D3D12_QUERY_TYPE_OCCLUSION, 57561, 2, rb, 320);
  g.submit_and_wait();

  uint64_t *v = nullptr;
  HR(rb->Map(0, nullptr, (void **)&v));
  const uint64_t full = 1u << 24, pixels = W / 4 * H / 2;
  if (fake)
    CHECK(v[0] == full && v[1] == full && v[2] == 1 && v[3] == 1 && v[16] == full,
          "fake occlusion: all visible (%llu %llu %llu %llu, again %llu)", (unsigned long long)v[0],
          (unsigned long long)v[1], (unsigned long long)v[2], (unsigned long long)v[3], (unsigned long long)v[16]);
  else
    CHECK(v[0] == 0 && v[1] == pixels && v[2] == 1 && v[3] == 0 && v[16] == pixels,
          "occlusion: hidden 0, visible %llu, binary 1/0 (got %llu %llu %llu %llu, again %llu)", (unsigned long long)pixels,
          (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[2], (unsigned long long)v[3],
          (unsigned long long)v[16]);
  if (!fake)
    CHECK(v[20] == pixels && v[21] == pixels && v[22] == 0, "resolves in an open pass: visible %llu, again %llu, hidden %llu",
          (unsigned long long)v[20], (unsigned long long)v[21], (unsigned long long)v[22]);
  const uint64_t exp_vis = fake ? full : pixels, exp_hid = fake ? full : 0;

  CHECK(v[32] == exp_vis && v[33] == exp_hid &&
        v[34] == exp_hid && v[35] == exp_vis && v[36] == exp_vis && v[37] == exp_hid &&
        v[38] == exp_vis && v[39] == exp_vis && v[40] == exp_vis && v[41] == exp_hid,
        "65536-slot chunked occlusion heap (0,1,16382..16385,32767,32768,57561,57562): got [%llu,%llu | %llu,%llu,%llu,%llu | %llu,%llu | %llu,%llu]",
        (unsigned long long)v[32], (unsigned long long)v[33], (unsigned long long)v[34], (unsigned long long)v[35],
        (unsigned long long)v[36], (unsigned long long)v[37], (unsigned long long)v[38], (unsigned long long)v[39],
        (unsigned long long)v[40], (unsigned long long)v[41]);
  for (int part = 0; part < 2; part++) {
    const uint64_t *t = v + part * 8 + 4;
    bool ts_ok = t[0] > 0 && t[3] >= t[0];
    for (int i = 1; i < 4; i++) ts_ok = ts_ok && t[i] >= t[i - 1];
    CHECK(ts_ok, "%s: real GPU timestamps monotonic (%llu .. %llu)", part ? "via a GPU buffer" : "into readback", (unsigned long long)t[0],
          (unsigned long long)t[3]);
  }
  rb->Unmap(0, nullptr);
  rb->Release(); gpu->Release(); occ->Release(); big->Release(); ts->Release();
  rtvs->Release(); dsvs->Release(); rt->Release(); ds->Release(); pso->Release(); root->Release();
  g.release();
  return finish("m4_queries");
}
