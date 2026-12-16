#include "test_common.hpp"
#include "fullscreen_ps.h"
#include "fullscreen_vs.h"
#include "mrt2_ps.h"
#include "mrt2_vs.h"
#include "texture_ps.h"
#include "texture_vs.h"

namespace {

constexpr UINT W = 64, H = 64, PITCH = 256;

struct RGBA { uint8_t r, g, b, a; };
bool eq(RGBA a, RGBA b) { return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a; }

RGBA sample_rb(const uint8_t *base, UINT slot, UINT x, UINT y) {
  const uint8_t *p = base + (size_t)slot * PITCH * H + (size_t)y * PITCH + (size_t)x * 4;
  return {p[0], p[1], p[2], p[3]};
}

void copy_tex_to_rb(ID3D12GraphicsCommandList *list, ID3D12Resource *tex, ID3D12Resource *rb, UINT slot) {
  D3D12_TEXTURE_COPY_LOCATION src = {};
  src.pResource = tex;
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  src.SubresourceIndex = 0;
  D3D12_TEXTURE_COPY_LOCATION dst = {};
  dst.pResource = rb;
  dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  dst.PlacedFootprint.Offset = (UINT64)slot * PITCH * H;
  dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, PITCH};
  list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
}

}

int main() {
  Gpu g;
  HR(g.init());

  D3D12_ROOT_PARAMETER p4 = {};
  p4.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  p4.Constants.Num32BitValues = 4;
  ID3D12RootSignature *rs1 = make_root_signature(g.dev, {1, &p4, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});

  D3D12_ROOT_PARAMETER p8 = {};
  p8.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  p8.Constants.Num32BitValues = 8;
  ID3D12RootSignature *rs2 = make_root_signature(g.dev, {1, &p8, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});

  D3D12_DESCRIPTOR_RANGE srv_range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
  D3D12_ROOT_PARAMETER pt = {};
  pt.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  pt.DescriptorTable = {1, &srv_range};
  pt.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  D3D12_STATIC_SAMPLER_DESC ss = {};
  ss.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
  ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  ss.MaxLOD = D3D12_FLOAT32_MAX;
  ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  ID3D12RootSignature *rst = make_root_signature(g.dev, {1, &pt, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE});

  auto make_pso = [&](ID3D12RootSignature *rs, D3D12_SHADER_BYTECODE vs, D3D12_SHADER_BYTECODE ps, UINT nrt) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = rs;
    pd.VS = vs;
    pd.PS = ps;
    for (UINT i = 0; i < nrt; i++) {
      pd.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
      pd.RTVFormats[i] = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    pd.NumRenderTargets = nrt;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.SampleDesc.Count = 1;
    ID3D12PipelineState *p = nullptr;
    g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&p);
    return p;
  };
  ID3D12PipelineState *pso1 = make_pso(rs1, {fullscreen_vs, fullscreen_vs_len}, {fullscreen_ps, fullscreen_ps_len}, 1);
  ID3D12PipelineState *pso2 = make_pso(rs2, {mrt2_vs, mrt2_vs_len}, {mrt2_ps, mrt2_ps_len}, 2);
  ID3D12PipelineState *psot = make_pso(rst, {texture_vs, texture_vs_len}, {texture_ps, texture_ps_len}, 1);
  CHECK(rs1 && rs2 && rst && pso1 && pso2 && psot, "pipelines created");

  D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC rd = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ID3D12Resource *rt0 = nullptr, *rt1 = nullptr;
  HR(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&rt0));
  HR(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&rt1));

  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2};
  ID3D12DescriptorHeap *rtv_heap = nullptr, *srv_heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtv_heap));
  hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&srv_heap));
  const UINT rinc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  const UINT sinc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  auto rtv = [&](UINT i) { D3D12_CPU_DESCRIPTOR_HANDLE h = cpu_start(rtv_heap); h.ptr += (SIZE_T)i * rinc; return h; };
  auto srv_cpu = [&](UINT i) { D3D12_CPU_DESCRIPTOR_HANDLE h = cpu_start(srv_heap); h.ptr += (SIZE_T)i * sinc; return h; };
  auto srv_gpu = [&](UINT i) { D3D12_GPU_DESCRIPTOR_HANDLE h = gpu_start(srv_heap); h.ptr += (UINT64)i * sinc; return h; };
  g.dev->CreateRenderTargetView(rt0, nullptr, rtv(0));
  g.dev->CreateRenderTargetView(rt1, nullptr, rtv(1));
  g.dev->CreateShaderResourceView(rt0, nullptr, srv_cpu(0));
  g.dev->CreateShaderResourceView(rt1, nullptr, srv_cpu(1));

  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, (UINT64)PITCH * H * 2, D3D12_RESOURCE_STATE_COPY_DEST);

  ID3D12CommandAllocator *al[3] = {};
  ID3D12GraphicsCommandList *cl[3] = {};
  for (int i = 0; i < 3; i++) {
    HR(g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&al[i]));
    HR(g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al[i], nullptr,
                                __uuidof(ID3D12GraphicsCommandList), (void **)&cl[i]));
    cl[i]->Close();
  }

  const float black[4] = {0, 0, 0, 1};
  const float red[4] = {1, 0, 0, 1}, green[4] = {0, 1, 0, 1}, blue[4] = {0, 0, 1, 1};
  const float yellow[4] = {1, 1, 0, 1};
  const RGBA kRed = {255, 0, 0, 255}, kGreen = {0, 255, 0, 255}, kBlue = {0, 0, 255, 255};
  const RGBA kYellow = {255, 255, 0, 255}, kCyan = {0, 255, 255, 255};
  const D3D12_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
  const D3D12_RECT full = {0, 0, (LONG)W, (LONG)H};
  const D3D12_RECT left = {0, 0, (LONG)W / 2, (LONG)H};
  const D3D12_RECT right = {(LONG)W / 2, 0, (LONG)W, (LONG)H};
  const D3D12_RECT bot_left = {0, (LONG)H / 2, (LONG)W / 2, (LONG)H};

  auto read_both = [&](RGBA &t0_tl, RGBA &t0_tr, RGBA &t0_bl, RGBA &t1_tl, RGBA &t1_tr, RGBA &t1_bl) {
    uint8_t *p = nullptr;
    rb->Map(0, nullptr, (void **)&p);
    t0_tl = sample_rb(p, 0, 8, 8);
    t0_tr = sample_rb(p, 0, W - 8, 8);
    t0_bl = sample_rb(p, 0, 8, H - 8);
    t1_tl = sample_rb(p, 1, 8, 8);
    t1_tr = sample_rb(p, 1, W - 8, 8);
    t1_bl = sample_rb(p, 1, 8, H - 8);
    rb->Unmap(0, nullptr);
  };

  auto copy_out = [&](ID3D12GraphicsCommandList *list) {
    D3D12_RESOURCE_BARRIER bs[2] = {
        transition(rt0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
        transition(rt1, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
    };
    list->ResourceBarrier(2, bs);
    copy_tex_to_rb(list, rt0, rb, 0);
    copy_tex_to_rb(list, rt1, rb, 1);
    bs[0] = transition(rt0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    bs[1] = transition(rt1, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    list->ResourceBarrier(2, bs);
  };

  {
    g.begin();
    g.list->ClearRenderTargetView(rtv(0), black, 0, nullptr);
    g.list->ClearRenderTargetView(rtv(1), black, 0, nullptr);
    D3D12_CPU_DESCRIPTOR_HANDLE both[2] = {rtv(0), rtv(1)};
    D3D12_CPU_DESCRIPTOR_HANDLE only1 = rtv(1);

    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &full);
    g.list->OMSetRenderTargets(2, both, FALSE, nullptr);
    g.list->SetGraphicsRootSignature(rs2);
    g.list->SetPipelineState(pso2);
    float rg[8] = {1, 0, 0, 1, 0, 1, 0, 1};
    g.list->SetGraphicsRoot32BitConstants(0, 8, rg, 0);
    g.list->DrawInstanced(3, 1, 0, 0);

    g.list->OMSetRenderTargets(1, &only1, FALSE, nullptr);
    g.list->RSSetScissorRects(1, &right);
    g.list->SetGraphicsRootSignature(rs1);
    g.list->SetPipelineState(pso1);
    g.list->SetGraphicsRoot32BitConstants(0, 4, blue, 0);
    g.list->DrawInstanced(3, 1, 0, 0);

    g.list->OMSetRenderTargets(2, both, FALSE, nullptr);
    g.list->RSSetScissorRects(1, &bot_left);
    g.list->SetGraphicsRootSignature(rs2);
    g.list->SetPipelineState(pso2);
    float yc[8] = {1, 1, 0, 1, 0, 1, 1, 1};
    g.list->SetGraphicsRoot32BitConstants(0, 8, yc, 0);
    g.list->DrawInstanced(3, 1, 0, 0);

    copy_out(g.list);
    g.submit_and_wait();

    RGBA a0, b0, c0, a1, b1, c1;
    read_both(a0, b0, c0, a1, b1, c1);
    bool ok = eq(a0, kRed) && eq(b0, kRed) && eq(c0, kYellow) && eq(a1, kGreen) && eq(b1, kBlue) && eq(c1, kCyan);
    CHECK(ok, "T1 MRT -> subset [RT1] -> restored [RT0,RT1] (rt0=%u,%u,%u/%u,%u,%u rt1=%u,%u,%u/%u,%u,%u)",
          b0.r, b0.g, b0.b, c0.r, c0.g, c0.b, b1.r, b1.g, b1.b, c1.r, c1.g, c1.b);
  }

  {
    g.begin();
    g.list->ClearRenderTargetView(rtv(0), black, 0, nullptr);
    g.list->ClearRenderTargetView(rtv(1), black, 0, nullptr);
    D3D12_CPU_DESCRIPTOR_HANDLE fwd[2] = {rtv(0), rtv(1)};
    D3D12_CPU_DESCRIPTOR_HANDLE swp[2] = {rtv(1), rtv(0)};
    float rg[8] = {1, 0, 0, 1, 0, 1, 0, 1};

    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->RSSetViewports(1, &vp);
    g.list->SetGraphicsRootSignature(rs2);
    g.list->SetPipelineState(pso2);
    g.list->SetGraphicsRoot32BitConstants(0, 8, rg, 0);

    g.list->OMSetRenderTargets(2, fwd, FALSE, nullptr);
    g.list->RSSetScissorRects(1, &left);
    g.list->DrawInstanced(3, 1, 0, 0);

    g.list->OMSetRenderTargets(2, swp, FALSE, nullptr);
    g.list->RSSetScissorRects(1, &right);
    g.list->DrawInstanced(3, 1, 0, 0);

    copy_out(g.list);
    g.submit_and_wait();

    RGBA a0, b0, c0, a1, b1, c1;
    read_both(a0, b0, c0, a1, b1, c1);
    bool ok = eq(a0, kRed) && eq(b0, kGreen) && eq(a1, kGreen) && eq(b1, kRed);
    CHECK(ok, "T2 permutation [RT0,RT1] -> [RT1,RT0] (rt0 L=%u,%u,%u R=%u,%u,%u; rt1 L=%u,%u,%u R=%u,%u,%u)",
          a0.r, a0.g, a0.b, b0.r, b0.g, b0.b, a1.r, a1.g, a1.b, b1.r, b1.g, b1.b);
  }

  {
    g.begin();
    g.list->ClearRenderTargetView(rtv(0), black, 0, nullptr);
    g.list->ClearRenderTargetView(rtv(1), black, 0, nullptr);
    D3D12_CPU_DESCRIPTOR_HANDLE both[2] = {rtv(0), rtv(1)};
    D3D12_CPU_DESCRIPTOR_HANDLE only0 = rtv(0);
    float rg[8] = {1, 0, 0, 1, 0, 1, 0, 1};

    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &full);
    g.list->OMSetRenderTargets(2, both, FALSE, nullptr);
    g.list->SetGraphicsRootSignature(rs2);
    g.list->SetPipelineState(pso2);
    g.list->SetGraphicsRoot32BitConstants(0, 8, rg, 0);
    g.list->DrawInstanced(3, 1, 0, 0);

    g.list->OMSetRenderTargets(1, &only0, FALSE, nullptr);

    D3D12_RESOURCE_BARRIER b = transition(rt1, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    g.list->ResourceBarrier(1, &b);

    ID3D12DescriptorHeap *heaps[1] = {srv_heap};
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->SetGraphicsRootSignature(rst);
    g.list->SetPipelineState(psot);
    g.list->SetGraphicsRootDescriptorTable(0, srv_gpu(1));
    g.list->RSSetScissorRects(1, &right);
    g.list->DrawInstanced(3, 1, 0, 0);

    b = transition(rt1, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g.list->ResourceBarrier(1, &b);
    copy_out(g.list);
    g.submit_and_wait();

    RGBA a0, b0, c0, a1, b1, c1;
    read_both(a0, b0, c0, a1, b1, c1);
    bool ok = eq(a0, kRed) && eq(b0, kGreen) && eq(a1, kGreen);
    CHECK(ok, "T3 barrier on dropped RT1 flushes tile store before sample (rt0 L=%u,%u,%u R=%u,%u,%u)",
          a0.r, a0.g, a0.b, b0.r, b0.g, b0.b);
  }

  {
    D3D12_CPU_DESCRIPTOR_HANDLE both[2] = {rtv(0), rtv(1)};
    D3D12_CPU_DESCRIPTOR_HANDLE only1 = rtv(1);
    float rg[8] = {1, 0, 0, 1, 0, 1, 0, 1};

    al[0]->Reset(); cl[0]->Reset(al[0], nullptr);
    cl[0]->ClearRenderTargetView(rtv(0), black, 0, nullptr);
    cl[0]->ClearRenderTargetView(rtv(1), black, 0, nullptr);
    cl[0]->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl[0]->RSSetViewports(1, &vp);
    cl[0]->RSSetScissorRects(1, &full);
    cl[0]->OMSetRenderTargets(2, both, FALSE, nullptr);
    cl[0]->SetGraphicsRootSignature(rs2);
    cl[0]->SetPipelineState(pso2);
    cl[0]->SetGraphicsRoot32BitConstants(0, 8, rg, 0);
    cl[0]->DrawInstanced(3, 1, 0, 0);
    cl[0]->Close();

    al[1]->Reset(); cl[1]->Reset(al[1], nullptr);
    cl[1]->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl[1]->RSSetViewports(1, &vp);
    cl[1]->RSSetScissorRects(1, &right);
    cl[1]->OMSetRenderTargets(1, &only1, FALSE, nullptr);
    cl[1]->SetGraphicsRootSignature(rs1);
    cl[1]->SetPipelineState(pso1);
    cl[1]->SetGraphicsRoot32BitConstants(0, 4, blue, 0);
    cl[1]->DrawInstanced(3, 1, 0, 0);
    copy_out(cl[1]);
    cl[1]->Close();

    ID3D12CommandList *pair[2] = {cl[0], cl[1]};
    g.queue->ExecuteCommandLists(2, pair);
    g.flush();

    RGBA a0, b0, c0, a1, b1, c1;
    read_both(a0, b0, c0, a1, b1, c1);
    bool ok = eq(a0, kRed) && eq(b0, kRed) && eq(a1, kGreen) && eq(b1, kBlue);
    CHECK(ok, "T4 cross-list remapped pass continuation (rt0 R=%u,%u,%u rt1 L=%u,%u,%u R=%u,%u,%u)",
          b0.r, b0.g, b0.b, a1.r, a1.g, a1.b, b1.r, b1.g, b1.b);
  }

  {
    D3D12_CPU_DESCRIPTOR_HANDLE r0 = rtv(0), r1 = rtv(1);

    al[0]->Reset(); cl[0]->Reset(al[0], nullptr);
    cl[0]->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl[0]->RSSetViewports(1, &vp);
    cl[0]->RSSetScissorRects(1, &full);
    cl[0]->OMSetRenderTargets(1, &r0, FALSE, nullptr);
    cl[0]->SetGraphicsRootSignature(rs1);
    cl[0]->SetPipelineState(pso1);
    cl[0]->SetGraphicsRoot32BitConstants(0, 4, red, 0);
    cl[0]->DrawInstanced(3, 1, 0, 0);
    cl[0]->DiscardResource(rt0, nullptr);
    cl[0]->Close();

    al[1]->Reset(); cl[1]->Reset(al[1], nullptr);
    cl[1]->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl[1]->RSSetViewports(1, &vp);
    cl[1]->RSSetScissorRects(1, &full);
    cl[1]->OMSetRenderTargets(1, &r0, FALSE, nullptr);
    cl[1]->SetGraphicsRootSignature(rs1);
    cl[1]->SetPipelineState(pso1);
    cl[1]->SetGraphicsRoot32BitConstants(0, 4, blue, 0);
    cl[1]->DrawInstanced(3, 1, 0, 0);

    cl[1]->OMSetRenderTargets(1, &r1, FALSE, nullptr);
    cl[1]->SetGraphicsRoot32BitConstants(0, 4, green, 0);
    cl[1]->DrawInstanced(3, 1, 0, 0);
    cl[1]->Close();

    al[2]->Reset(); cl[2]->Reset(al[2], nullptr);
    cl[2]->ClearRenderTargetView(r1, yellow, 0, nullptr);
    copy_out(cl[2]);
    cl[2]->Close();

    ID3D12CommandList *tri[3] = {cl[0], cl[1], cl[2]};
    g.queue->ExecuteCommandLists(3, tri);
    g.flush();

    RGBA a0, b0, c0, a1, b1, c1;
    read_both(a0, b0, c0, a1, b1, c1);
    bool ok = eq(a0, kBlue) && eq(b0, kBlue) && eq(a1, kYellow) && eq(b1, kYellow);
    CHECK(ok, "T5 cross-list Discard + multi-list TBDR DontCare (rt0=%u,%u,%u rt1=%u,%u,%u)",
          a0.r, a0.g, a0.b, a1.r, a1.g, a1.b);
  }

  for (int i = 0; i < 3; i++) { cl[i]->Release(); al[i]->Release(); }
  rb->Release(); srv_heap->Release(); rtv_heap->Release();
  rt1->Release(); rt0->Release();
  psot->Release(); pso2->Release(); pso1->Release();
  rst->Release(); rs2->Release(); rs1->Release();
  g.release();
  return finish("m4_rt_remap");
}
