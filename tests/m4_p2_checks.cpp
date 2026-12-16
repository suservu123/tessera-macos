#include "test_common.hpp"
#include "triangle_ps.h"
#include "triangle_vs.h"

#include <cstdint>
#include <cstring>

int main() {
  Gpu g;
  HR(g.init());

  D3D12_ROOT_PARAMETER param = {};
  param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  param.Constants = {0, 0, 4};
  param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  D3D12_ROOT_SIGNATURE_DESC rsd = {1, &param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ID3D12RootSignature *root = make_root_signature(g.dev, rsd);
  CHECK(root != nullptr, "P2: root signature created");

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

  const UINT W = 64, H = 64;
  D3D12_HEAP_PROPERTIES def_hp = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC rt_desc = {};
  rt_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  rt_desc.Width = W;
  rt_desc.Height = H;
  rt_desc.DepthOrArraySize = 1;
  rt_desc.MipLevels = 1;
  rt_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  rt_desc.SampleDesc.Count = 1;
  rt_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  ID3D12Resource *rt = nullptr;
  HR(g.dev->CreateCommittedResource(&def_hp, D3D12_HEAP_FLAG_NONE, &rt_desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                    nullptr, __uuidof(ID3D12Resource), (void **)&rt));
  D3D12_DESCRIPTOR_HEAP_DESC rhd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
  ID3D12DescriptorHeap *rheap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&rhd, __uuidof(ID3D12DescriptorHeap), (void **)&rheap));
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_start(rheap);
  g.dev->CreateRenderTargetView(rt, nullptr, rtv);

  ID3D12Resource *ib = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 64, D3D12_RESOURCE_STATE_GENERIC_READ);
  uint16_t *ip = nullptr;
  HR(ib->Map(0, nullptr, (void **)&ip));
  const uint16_t idx_data[8] = {99, 0, 1, 2, 0, 1, 99, 99};
  memcpy(ip, idx_data, sizeof(idx_data));
  ib->Unmap(0, nullptr);

  D3D12_INDEX_BUFFER_VIEW ibv = {ib->GetGPUVirtualAddress(), 16, DXGI_FORMAT_R16_UINT};

  D3D12_QUERY_HEAP_DESC qhd = {D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 4, 0};
  ID3D12QueryHeap *qheap = nullptr;
  HR(g.dev->CreateQueryHeap(&qhd, __uuidof(ID3D12QueryHeap), (void **)&qheap));
  ID3D12Resource *ts_rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 64, D3D12_RESOURCE_STATE_COPY_DEST);

  const UINT row_pitch = 256;
  ID3D12Resource *px_rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, row_pitch * H, D3D12_RESOURCE_STATE_COPY_DEST);

  g.begin();
  const float clr[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  g.list->ClearRenderTargetView(rtv, clr, 0, nullptr);
  g.list->EndQuery(qheap, D3D12_QUERY_TYPE_TIMESTAMP, 0);

  g.list->SetGraphicsRootSignature(root);
  g.list->SetPipelineState(pso);
  g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  D3D12_VIEWPORT vp = {0, 0, (float)W, (float)H, 0.0f, 1.0f};
  g.list->RSSetViewports(1, &vp);
  g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  g.list->IASetIndexBuffer(&ibv);

  D3D12_RECT sc_l = {0, 0, (LONG)(W / 2), (LONG)H};
  g.list->RSSetScissorRects(1, &sc_l);
  const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
  g.list->SetGraphicsRoot32BitConstants(0, 4, green, 0);
  g.list->DrawIndexedInstanced(3, 1, 1, 0, 0);

  D3D12_RECT sc_r = {(LONG)(W / 2), 0, (LONG)W, (LONG)H};
  g.list->RSSetScissorRects(1, &sc_r);
  const float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
  g.list->SetGraphicsRoot32BitConstants(0, 4, blue, 0);
  g.list->DrawIndexedInstanced(3, 1, 3, 0, 0);

  g.list->EndQuery(qheap, D3D12_QUERY_TYPE_TIMESTAMP, 1);
  g.list->ResolveQueryData(qheap, D3D12_QUERY_TYPE_TIMESTAMP, 0, 3, ts_rb, 0);

  D3D12_RESOURCE_BARRIER b = {};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition = {rt, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
  g.list->ResourceBarrier(1, &b);

  D3D12_TEXTURE_COPY_LOCATION src_loc = {};
  src_loc.pResource = rt;
  src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  D3D12_TEXTURE_COPY_LOCATION dst_loc = {};
  dst_loc.pResource = px_rb;
  dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  dst_loc.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, row_pitch};
  g.list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);

  g.submit_and_wait();

  uint8_t *px = nullptr;
  HR(px_rb->Map(0, nullptr, (void **)&px));
  const uint8_t *pl = px + (H / 2) * row_pitch + (W / 4) * 4;
  const uint8_t *pr = px + (H / 2) * row_pitch + (3 * W / 4) * 4;
  CHECK(pl[0] == 0 && pl[1] == 255 && pl[2] == 0 && pl[3] == 255,
        "MUL-09/07: odd StartIndexLocation=1 left pixel RGBA=(%u,%u,%u,%u) == (0,255,0,255)",
        pl[0], pl[1], pl[2], pl[3]);
  CHECK(pr[0] == 0 && pr[1] == 0 && pr[2] == 255 && pr[3] == 255,
        "MUL-09/07: odd StartIndexLocation=3 right pixel RGBA=(%u,%u,%u,%u) == (0,0,255,255)",
        pr[0], pr[1], pr[2], pr[3]);
  px_rb->Unmap(0, nullptr);

  UINT64 freq = 0;
  HR(g.queue->GetTimestampFrequency(&freq));
  uint64_t *ts = nullptr;
  HR(ts_rb->Map(0, nullptr, (void **)&ts));
  const uint64_t t0 = ts[0], t1 = ts[1], t2 = ts[2];
  ts_rb->Unmap(0, nullptr);
  CHECK(freq == 1000000000ull, "MUL-12: GetTimestampFrequency() == 1e9 (%llu)", (unsigned long long)freq);
  CHECK(t0 > 0 && t1 >= t0 && (t1 - t0) < 1000000000ull,
        "MUL-12: real GPU timestamps monotonic (t0=%llu ns, t1=%llu ns, dt=%llu ns)",
        (unsigned long long)t0, (unsigned long long)t1, (unsigned long long)(t1 - t0));
  CHECK(t2 == 0, "MUL-12: unwritten timestamp slot stays 0 (NOT_WRITTEN=%llu)", (unsigned long long)t2);

  px_rb->Release();
  ts_rb->Release();
  qheap->Release();
  ib->Release();
  rheap->Release();
  rt->Release();
  pso->Release();
  root->Release();
  return failures ? 1 : 0;
}
