#include "int_common.hpp"

using namespace d3d12mtl_int;

namespace {

static const char kPassOrderHlsl[] = R"hlsl(
cbuffer P : register(b0) { uint k; };
StructuredBuffer<uint> src : register(t0);
RWStructuredBuffer<uint> dst : register(u0);
[numthreads(64, 1, 1)]
void cs_add(uint3 tid : SV_DispatchThreadID) {
  dst[tid.x] = dst[tid.x] * 3u + k + tid.x;
}
[numthreads(64, 1, 1)]
void cs_from_src(uint3 tid : SV_DispatchThreadID) {
  dst[tid.x] = src[tid.x] ^ (k * 0x101u);
}
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1);
}
uint ps(float4 pos : SV_Position) : SV_Target {
  uint x = (uint)pos.x;
  uint v = src[x] + k;
  dst[x] = v + 7u;
  return v;
}
)hlsl";

bool test_metal4_passes(ID3D12Device *dev, ID3D12CommandQueue *q, const RuntimeCompiler &cc) {
  section("metal4_pass_ordering_and_uav_hazards (d3d12_metal4_passes)");
  std::string cs_add = cc.compile(kPassOrderHlsl, "cs_add", "cs");
  std::string cs_src = cc.compile(kPassOrderHlsl, "cs_from_src", "cs");
  std::string vs = cc.compile(kPassOrderHlsl, "vs", "vs");
  std::string ps = cc.compile(kPassOrderHlsl, "ps", "ps");
  if (!expect(!cs_add.empty() && !cs_src.empty() && !vs.empty() && !ps.empty(), "pass order shaders compiled"))
    return false;

  D3D12_ROOT_PARAMETER rps[3] = {
      {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS},
      {D3D12_ROOT_PARAMETER_TYPE_SRV},
      {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  rps[0].Constants = {0, 0, 1};
  rps[1].Descriptor = {0, 0};
  rps[2].Descriptor = {0, 0};
  auto rs = make_rs(dev, {3, rps});

  ComPtr<ID3D12PipelineState> p_add, p_src, p_gfx;
  D3D12_COMPUTE_PIPELINE_STATE_DESC cd1{rs.Get(), bc(cs_add)};
  D3D12_COMPUTE_PIPELINE_STATE_DESC cd2{rs.Get(), bc(cs_src)};
  INT_CHECK(dev->CreateComputePipelineState(&cd1, IID_PPV_ARGS(&p_add)));
  INT_CHECK(dev->CreateComputePipelineState(&cd2, IID_PPV_ARGS(&p_src)));

  D3D12_GRAPHICS_PIPELINE_STATE_DESC gd{};
  gd.pRootSignature = rs.Get();
  gd.VS = bc(vs);
  gd.PS = bc(ps);
  gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  gd.SampleMask = ~0u;
  gd.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  gd.NumRenderTargets = 1;
  gd.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
  gd.SampleDesc = {1, 0};
  INT_CHECK(dev->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&p_gfx)));

  const UINT N = 64;
  auto buf_a = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_STATE_COPY_DEST,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto buf_b = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_STATE_COPY_DEST,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto up = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, N * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto rb = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, N * 4, D3D12_RESOURCE_STATE_COPY_DEST);
  auto rt = make_tex2d(dev, N, 1, DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_STATE_RENDER_TARGET,
                       D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
  UINT64 rt_bytes = 0;
  auto rtd = res_desc(rt.Get());
  dev->GetCopyableFootprints(&rtd, 0, 1, 0, &fp, nullptr, nullptr, &rt_bytes);
  auto rb_rt = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, rt_bytes, D3D12_RESOURCE_STATE_COPY_DEST);

  ComPtr<ID3D12DescriptorHeap> rtv_h;
  D3D12_DESCRIPTOR_HEAP_DESC rhd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  INT_CHECK(dev->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&rtv_h)));
  auto rtv = cpu_start(rtv_h.Get());
  dev->CreateRenderTargetView(rt.Get(), nullptr, rtv);

  std::vector<uint32_t> cpu(N);
  for (UINT i = 0; i < N; i++) cpu[i] = i + 5u;
  void *mp = nullptr;
  INT_CHECK(up->Map(0, nullptr, &mp));
  memcpy(mp, cpu.data(), N * 4);
  up->Unmap(0, nullptr);

  ComPtr<ID3D12CommandAllocator> alloc;
  ComPtr<ID3D12GraphicsCommandList> cl;
  INT_CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
  INT_CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl)));

  cl->CopyResource(buf_a.Get(), up.Get());
  transition(cl.Get(), buf_a.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

  std::vector<uint32_t> want_rt(N);
  for (UINT round = 1; round <= 4; round++) {
    cl->SetComputeRootSignature(rs.Get());
    cl->SetPipelineState(p_add.Get());
    cl->SetComputeRoot32BitConstant(0, round * 10u, 0);
    cl->SetComputeRootUnorderedAccessView(2, buf_a->GetGPUVirtualAddress());
    cl->Dispatch(1, 1, 1);
    uav_barrier(cl.Get(), buf_a.Get());
    for (UINT i = 0; i < N; i++) cpu[i] = cpu[i] * 3u + round * 10u + i;

    transition(cl.Get(), buf_a.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (round > 1) transition(cl.Get(), buf_b.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyBufferRegion(buf_b.Get(), 0, buf_a.Get(), 0, N * 4);
    transition(cl.Get(), buf_b.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(cl.Get(), buf_a.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    cl->SetComputeRootSignature(rs.Get());
    cl->SetPipelineState(p_src.Get());
    cl->SetComputeRoot32BitConstant(0, round, 0);
    cl->SetComputeRootShaderResourceView(1, buf_b->GetGPUVirtualAddress());
    cl->SetComputeRootUnorderedAccessView(2, buf_a->GetGPUVirtualAddress());
    cl->Dispatch(1, 1, 1);
    uav_barrier(cl.Get(), buf_a.Get());
    for (UINT i = 0; i < N; i++) cpu[i] = cpu[i] ^ (round * 0x101u);

    transition(cl.Get(), buf_b.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    transition(cl.Get(), buf_a.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cl->CopyBufferRegion(buf_b.Get(), 0, buf_a.Get(), 0, N * 4);
    transition(cl.Get(), buf_b.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(cl.Get(), buf_a.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    D3D12_VIEWPORT vp{0, 0, (float)N, 1.0f, 0, 1};
    D3D12_RECT sc{0, 0, (LONG)N, 1};
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    cl->SetGraphicsRootSignature(rs.Get());
    cl->SetPipelineState(p_gfx.Get());
    cl->SetGraphicsRoot32BitConstant(0, round * 3u, 0);
    cl->SetGraphicsRootShaderResourceView(1, buf_b->GetGPUVirtualAddress());
    cl->SetGraphicsRootUnorderedAccessView(2, buf_a->GetGPUVirtualAddress());
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->DrawInstanced(3, 1, 0, 0);
    uav_barrier(cl.Get(), buf_a.Get());
    transition(cl.Get(), buf_b.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    for (UINT i = 0; i < N; i++) {
      want_rt[i] = cpu[i] + round * 3u;
      cpu[i] = want_rt[i] + 7u;
    }
  }
  transition(cl.Get(), buf_a.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  transition(cl.Get(), rt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  cl->CopyResource(rb.Get(), buf_a.Get());
  D3D12_TEXTURE_COPY_LOCATION sl{rt.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  D3D12_TEXTURE_COPY_LOCATION dl{rb_rt.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  dl.PlacedFootprint = fp;
  cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
  INT_CHECK(submit_sync(dev, q, cl.Get()));

  UINT *got_b = nullptr, *got_r = nullptr;
  INT_CHECK(rb->Map(0, nullptr, reinterpret_cast<void **>(&got_b)));
  INT_CHECK(rb_rt->Map(0, nullptr, reinterpret_cast<void **>(&got_r)));
  unsigned bad_b = 0, bad_r = 0;
  for (UINT i = 0; i < N; i++) {
    if (got_b[i] != cpu[i]) bad_b++;
    if (got_r[i] != want_rt[i]) bad_r++;
  }
  rb->Unmap(0, nullptr);
  rb_rt->Unmap(0, nullptr);
  expect(bad_b == 0 && bad_r == 0, "Metal4 pass order: bad_buf=%u bad_rt=%u", bad_b, bad_r);
  return true;
}

static const char kPassPipeHlsl[] = R"hlsl(
cbuffer P : register(b0) { uint base; float zval; };
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.5, 1);
}
struct Out4 {
  uint t0 : SV_Target0;
  uint t1 : SV_Target1;
  uint t2 : SV_Target2;
  uint t3 : SV_Target3;
  float depth : SV_Depth;
};
Out4 ps_all() {
  Out4 o;
  o.t0 = base + 1;
  o.t1 = base + 2;
  o.t2 = base + 3;
  o.t3 = base + 4;
  o.depth = zval;
  return o;
}
float ps_depth_only() : SV_Depth { return zval; }
)hlsl";

bool test_pass_pipelines(ID3D12Device *dev, ID3D12CommandQueue *q, const RuntimeCompiler &cc) {
  section("pass_pipeline_rt_depth_isolation (d3d12_pass_pipelines)");
  std::string vs = cc.compile(kPassPipeHlsl, "vs", "vs");
  std::string ps_all = cc.compile(kPassPipeHlsl, "ps_all", "ps");
  std::string ps_d = cc.compile(kPassPipeHlsl, "ps_depth_only", "ps");
  if (!expect(!vs.empty() && !ps_all.empty() && !ps_d.empty(), "pass_pipelines shaders compiled")) return false;

  D3D12_ROOT_PARAMETER rp{D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS};
  rp.Constants = {0, 0, 2};
  auto rs = make_rs(dev, {1, &rp});

  auto make_pso = [&](std::array<DXGI_FORMAT, 4> fmts, UINT nrt, DXGI_FORMAT dsv_fmt, bool depth_en,
                      D3D12_COMPARISON_FUNC dfunc, const std::string &ps_code, ComPtr<ID3D12PipelineState> &out) -> HRESULT {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC gd{};
    gd.pRootSignature = rs.Get();
    gd.VS = bc(vs);
    gd.PS = bc(ps_code);
    for (UINT i = 0; i < 4; i++) gd.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    gd.SampleMask = ~0u;
    gd.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    gd.DepthStencilState.DepthEnable = depth_en ? TRUE : FALSE;
    gd.DepthStencilState.DepthWriteMask = depth_en ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    gd.DepthStencilState.DepthFunc = dfunc;
    gd.DSVFormat = dsv_fmt;
    gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    gd.NumRenderTargets = nrt;
    for (UINT i = 0; i < nrt; i++) gd.RTVFormats[i] = fmts[i];
    gd.SampleDesc = {1, 0};
    return dev->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&out));
  };

  ComPtr<ID3D12PipelineState> pso_a, pso_b, pso_c;
  INT_CHECK(make_pso({DXGI_FORMAT_R32_UINT, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_UNKNOWN}, 4,
                     DXGI_FORMAT_UNKNOWN, false, D3D12_COMPARISON_FUNC_ALWAYS, ps_all, pso_a));
  INT_CHECK(make_pso({DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN}, 4,
                     DXGI_FORMAT_D32_FLOAT, true, D3D12_COMPARISON_FUNC_ALWAYS, ps_all, pso_b));
  INT_CHECK(make_pso({DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN}, 0,
                     DXGI_FORMAT_D32_FLOAT, true, D3D12_COMPARISON_FUNC_LESS, ps_d, pso_c));

  const UINT sz = 8;
  ComPtr<ID3D12Resource> rts[4];
  for (UINT i = 0; i < 4; i++)
    rts[i] = make_tex2d(dev, sz, sz, DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  auto dsv_tex = make_tex2d(dev, sz, sz, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                            D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);

  ComPtr<ID3D12DescriptorHeap> rtv_h, dsv_h;
  D3D12_DESCRIPTOR_HEAP_DESC rh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4}, dh{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  INT_CHECK(dev->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&rtv_h)));
  INT_CHECK(dev->CreateDescriptorHeap(&dh, IID_PPV_ARGS(&dsv_h)));
  UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  D3D12_CPU_DESCRIPTOR_HANDLE rtvs[4];
  for (UINT i = 0; i < 4; i++) {
    rtvs[i] = {cpu_start(rtv_h.Get()).ptr + i * inc};
    dev->CreateRenderTargetView(rts[i].Get(), nullptr, rtvs[i]);
  }
  auto dsv = cpu_start(dsv_h.Get());
  dev->CreateDepthStencilView(dsv_tex.Get(), nullptr, dsv);

  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
  UINT64 fb = 0;
  auto rd0 = res_desc(rts[0].Get());
  dev->GetCopyableFootprints(&rd0, 0, 1, 0, &fp, nullptr, nullptr, &fb);
  ComPtr<ID3D12Resource> rb[5];
  for (UINT i = 0; i < 5; i++) rb[i] = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, fb, D3D12_RESOURCE_STATE_COPY_DEST);

  ComPtr<ID3D12CommandAllocator> alloc;
  ComPtr<ID3D12GraphicsCommandList> cl;
  INT_CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
  INT_CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl)));
  for (UINT i = 0; i < 4; i++) {
    float clr[4] = {(float)((i + 1) * 100), 0, 0, 0};
    cl->ClearRenderTargetView(rtvs[i], clr, 0, nullptr);
  }
  cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.75f, 0, 0, nullptr);

  D3D12_VIEWPORT vp{0, 0, (float)sz, (float)sz, 0, 1};
  D3D12_RECT sc{0, 0, (LONG)sz, (LONG)sz};
  cl->RSSetViewports(1, &vp);
  cl->RSSetScissorRects(1, &sc);
  cl->OMSetRenderTargets(4, rtvs, FALSE, &dsv);
  cl->SetGraphicsRootSignature(rs.Get());
  cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

  auto draw_with = [&](ID3D12PipelineState *p, UINT base, float z) {
    UINT c[2] = {base, std::bit_cast<UINT>(z)};
    cl->SetPipelineState(p);
    cl->SetGraphicsRoot32BitConstants(0, 2, c, 0);
    cl->DrawInstanced(3, 1, 0, 0);
  };
  draw_with(pso_a.Get(), 10, 0.125f);
  draw_with(pso_b.Get(), 20, 0.25f);
  draw_with(pso_c.Get(), 30, 0.50f);
  draw_with(pso_c.Get(), 40, 0.125f);

  for (UINT i = 0; i < 4; i++) {
    transition(cl.Get(), rts[i].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION sl{rts[i].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION dl{rb[i].Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dl.PlacedFootprint = fp;
    cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
  }
  transition(cl.Get(), dsv_tex.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION dsl{dsv_tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  D3D12_TEXTURE_COPY_LOCATION ddl{rb[4].Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  ddl.PlacedFootprint = fp;
  cl->CopyTextureRegion(&ddl, 0, 0, 0, &dsl, nullptr);
  INT_CHECK(submit_sync(dev, q, cl.Get()));

  const UINT want_rt[4] = {11u, 22u, 13u, 400u};
  for (UINT i = 0; i < 4; i++) {
    UINT *p = nullptr;
    INT_CHECK(rb[i]->Map(0, nullptr, reinterpret_cast<void **>(&p)));
    expect(p[0] == want_rt[i], "pass_pipelines RT%u got %u want %u", i, p[0], want_rt[i]);
    rb[i]->Unmap(0, nullptr);
  }
  float *dp = nullptr;
  INT_CHECK(rb[4]->Map(0, nullptr, reinterpret_cast<void **>(&dp)));
  expect(std::fabs(dp[0] - 0.125f) < 1e-5f, "pass_pipelines DSV got %g want 0.125", dp[0]);
  rb[4]->Unmap(0, nullptr);
  return true;
}

}

int main(int argc, char **argv) {
  const char *mode = (argc > 1) ? argv[1] : "dxil";
  const bool use_dxil = strcmp(mode, "dxbc") != 0;
  RuntimeCompiler cc;
  if (!cc.init(use_dxil)) {
    printf("skipped: shader compiler for %s unavailable\n", mode);
    return 77;
  }
  ComPtr<ID3D12Device> dev;
  if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) return 1;
  D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> q;
  if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) return 1;

  test_metal4_passes(dev.Get(), q.Get(), cc);
  test_pass_pipelines(dev.Get(), q.Get(), cc);
  return finish_suite(use_dxil ? "int_metal4_passes[dxil]" : "int_metal4_passes[dxbc]");
}
