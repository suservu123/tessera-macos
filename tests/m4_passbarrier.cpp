#include "test_common.hpp"
#include "fullscreen_ps.h"
#include "fullscreen_vs.h"
#include "texture_ps.h"
#include "texture_vs.h"

int main() {
  const UINT W = 64, H = 64, K = 8;
  Gpu g;
  HR(g.init());
  D3D12_ROOT_PARAMETER cp = {};
  cp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  cp.Constants.Num32BitValues = 4;
  ID3D12RootSignature *croot = make_root_signature(g.dev, {1, &cp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_DESCRIPTOR_RANGE srv_range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
  D3D12_ROOT_PARAMETER tp = {};
  tp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  tp.DescriptorTable = {1, &srv_range};
  tp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  D3D12_STATIC_SAMPLER_DESC ss = {};
  ss.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
  ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  ss.MaxLOD = D3D12_FLOAT32_MAX;
  ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  ID3D12RootSignature *troot = make_root_signature(g.dev, {1, &tp, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  auto gpso = [&](ID3D12RootSignature *root, D3D12_SHADER_BYTECODE vs, D3D12_SHADER_BYTECODE ps) {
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
  ID3D12PipelineState *solid = gpso(croot, {fullscreen_vs, fullscreen_vs_len}, {fullscreen_ps, fullscreen_ps_len});
  ID3D12PipelineState *sample = gpso(troot, {texture_vs, texture_vs_len}, {texture_ps, texture_ps_len});
  CHECK(croot && troot && solid && sample, "pipelines created");

  D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC rd = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  auto tex = [&]() -> ID3D12Resource * {
    ID3D12Resource *r = nullptr;
    g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                   __uuidof(ID3D12Resource), (void **)&r);
    return r;
  };
  ID3D12Resource *x[K], *y[K], *z[K], *u = tex();
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3 * K};
  ID3D12DescriptorHeap *rtv_heap = nullptr, *srv_heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtv_heap));
  hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2 * K, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&srv_heap));
  const UINT rinc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  const UINT sinc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  auto rtv = [&](UINT i) { D3D12_CPU_DESCRIPTOR_HANDLE h = cpu_start(rtv_heap); h.ptr += (SIZE_T)i * rinc; return h; };
  auto srv_cpu = [&](UINT i) { D3D12_CPU_DESCRIPTOR_HANDLE h = cpu_start(srv_heap); h.ptr += (SIZE_T)i * sinc; return h; };
  auto srv_gpu = [&](UINT i) { D3D12_GPU_DESCRIPTOR_HANDLE h = gpu_start(srv_heap); h.ptr += (UINT64)i * sinc; return h; };
  for (UINT k = 0; k < K; k++) {
    x[k] = tex(); y[k] = tex(); z[k] = tex();
    g.dev->CreateRenderTargetView(x[k], nullptr, rtv(3 * k));
    g.dev->CreateRenderTargetView(y[k], nullptr, rtv(3 * k + 1));
    g.dev->CreateRenderTargetView(z[k], nullptr, rtv(3 * k + 2));
    g.dev->CreateShaderResourceView(z[k], nullptr, srv_cpu(2 * k));
    g.dev->CreateShaderResourceView(x[k], nullptr, srv_cpu(2 * k + 1));
  }
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, (UINT64)256 * H * 2 * K, D3D12_RESOURCE_STATE_COPY_DEST);
  const float green[4] = {0, 1, 0, 1}, red[4] = {1, 0, 0, 1}, black[4] = {0, 0, 0, 1};
  D3D12_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
  D3D12_RECT full = {0, 0, (LONG)W, (LONG)H}, left = {0, 0, (LONG)W / 2, (LONG)H}, right = {(LONG)W / 2, 0, (LONG)W, (LONG)H};
  bool ok_all = true;

  const int runs = getenv("PASSBARRIER_RUNS") ? atoi(getenv("PASSBARRIER_RUNS")) : 3;
  for (int run = 0; run < runs; run++) {
    g.begin();
    for (UINT k = 0; k < K; k++)
      for (UINT j = 0; j < 3; j++) g.list->ClearRenderTargetView(rtv(3 * k + j), black, 0, nullptr);
    g.submit_and_wait();

    g.begin();
    ID3D12DescriptorHeap *heaps[1] = {srv_heap};
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    for (UINT k = 0; k < K; k++) {
      D3D12_CPU_DESCRIPTOR_HANDLE xr = rtv(3 * k), yr = rtv(3 * k + 1), zr = rtv(3 * k + 2);

      g.list->OMSetRenderTargets(1, &zr, FALSE, nullptr);
      g.list->RSSetViewports(1, &vp);
      g.list->RSSetScissorRects(1, &full);
      g.list->SetGraphicsRootSignature(croot);
      g.list->SetPipelineState(solid);
      g.list->SetGraphicsRoot32BitConstants(0, 4, green, 0);
      g.list->DrawInstanced(3, 1, 0, 0);

      D3D12_RESOURCE_BARRIER b = transition(z[k], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      g.list->ResourceBarrier(1, &b);

      g.list->OMSetRenderTargets(1, &xr, FALSE, nullptr);
      g.list->RSSetScissorRects(1, &left);
      g.list->SetGraphicsRoot32BitConstants(0, 4, red, 0);
      g.list->DrawInstanced(3, 1, 0, 0);

      b = transition(u, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      g.list->ResourceBarrier(1, &b);

      g.list->SetGraphicsRootSignature(troot);
      g.list->SetPipelineState(sample);
      g.list->SetGraphicsRootDescriptorTable(0, srv_gpu(2 * k));
      g.list->RSSetScissorRects(1, &right);
      g.list->DrawInstanced(3, 1, 0, 0);
      b = transition(u, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      g.list->ResourceBarrier(1, &b);

      b = transition(x[k], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      g.list->ResourceBarrier(1, &b);
      g.list->OMSetRenderTargets(1, &yr, FALSE, nullptr);
      g.list->SetGraphicsRootDescriptorTable(0, srv_gpu(2 * k + 1));
      g.list->RSSetScissorRects(1, &left);
      g.list->DrawInstanced(3, 1, 0, 0);
      b = transition(z[k], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      g.list->ResourceBarrier(1, &b);
    }
    g.submit_and_wait();

    g.begin();
    for (UINT k = 0; k < K; k++) {
      ID3D12Resource *src_res[2] = {x[k], y[k]};
      D3D12_RESOURCE_STATES before[2] = {D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET};
      for (int j = 0; j < 2; j++) {
        D3D12_RESOURCE_BARRIER t = transition(src_res[j], before[j], D3D12_RESOURCE_STATE_COPY_SOURCE);
        g.list->ResourceBarrier(1, &t);
        D3D12_TEXTURE_COPY_LOCATION dst = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dst.PlacedFootprint.Offset = (UINT64)256 * H * (2 * k + j);
        dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, 256};
        D3D12_TEXTURE_COPY_LOCATION src = {src_res[j], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        t = transition(src_res[j], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        g.list->ResourceBarrier(1, &t);
      }
    }
    g.submit_and_wait();
    uint8_t *px = nullptr;
    HR(rb->Map(0, nullptr, (void **)&px));
    UINT bad_x = 0, bad_y = 0;
    for (UINT k = 0; k < K; k++) {
      UINT bx = 0, by = 0;
      for (UINT yy = 0; yy < H; yy++)
        for (UINT xx = 0; xx < W; xx++) {
          const uint8_t *p = px + (size_t)256 * H * (2 * k) + (size_t)yy * 256 + xx * 4;
          const bool l = xx < W / 2;
          if (p[0] != (l ? 255 : 0) || p[1] != (l ? 0 : 255) || p[2] != 0) bx++;
          if (l) {
            p = px + (size_t)256 * H * (2 * k + 1) + (size_t)yy * 256 + xx * 4;
            if (p[0] != 255 || p[1] != 0 || p[2] != 0) by++;
          }
        }
      if (bx) bad_x++;
      if (by) bad_y++;
    }
    rb->Unmap(0, nullptr);
    printf("  run %d: %u of %u X with wrong pixels, %u of %u Y\n", run, bad_x, K, bad_y, K);
    ok_all = ok_all && !bad_x && !bad_y;
  }
  CHECK(ok_all, "a render pass went on through a barrier on another resource and saw the right data");
  rb->Release(); u->Release();
  for (UINT k = 0; k < K; k++) { x[k]->Release(); y[k]->Release(); z[k]->Release(); }
  rtv_heap->Release(); srv_heap->Release(); solid->Release(); sample->Release(); croot->Release(); troot->Release();
  g.release();
  return finish("m4_passbarrier");
}
