#include "int_common.hpp"
#include <limits>

using namespace d3d12mtl_int;

namespace {

static const char kEmbeddedHlsl[] = R"hlsl(
#define JOIN_(a, b) a##b
#define JOIN(a, b) JOIN_(a, b)
RWStructuredBuffer<uint> first : register(u0, JOIN(space, SPACE));
RWStructuredBuffer<uint> second : register(u1, JOIN(space, SPACE));
struct V { float4 pos : SV_Position; };
#if EMBED
[RootSignature(ROOT)]
#endif
V vs(uint id : SV_VertexID) {
  first[0] = 11;
  second[0] = 22;
  V v;
  float2 uv = float2((id << 1) & 2, id & 2);
  v.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
  return v;
}
#if EMBED
[RootSignature(ROOT)]
#endif
uint ps() : SV_Target {
  first[1] = 33;
  second[1] = 44;
  return 0x55aa;
}
#if EMBED
[RootSignature(ROOT)]
#endif
[numthreads(1, 1, 1)]
void cs() {
  first[2] = 77;
  second[2] = 88;
}
)hlsl";

bool test_embedded(ID3D12Device *dev, ID3D12CommandQueue *q, const RuntimeCompiler &cc) {
  section("embedded_root_signatures (d3d12_embedded)");
  auto comp = [&](const char *entry, const char *stage, int embed, int space, const char *rs_str) {
    return cc.compile(kEmbeddedHlsl, entry, stage,
                      {"EMBED=" + std::to_string(embed), "SPACE=" + std::to_string(space),
                       std::string("ROOT=\"") + rs_str + "\""});
  };
  const char *rs0_str = "UAV(u0, space=0), UAV(u1, space=0)";
  const char *rs1_str = "UAV(u0, space=1), UAV(u1, space=1)";
  std::string vs_emb0 = comp("vs", "vs", 1, 0, rs0_str);
  std::string ps_nak0 = comp("ps", "ps", 0, 0, rs0_str);
  std::string ps_emb0 = comp("ps", "ps", 1, 0, rs0_str);
  std::string ps_emb1 = comp("ps", "ps", 1, 1, rs1_str);
  std::string cs_emb0 = comp("cs", "cs", 1, 0, rs0_str);
  std::string cs_nak0 = comp("cs", "cs", 0, 0, rs0_str);
  if (!expect(!vs_emb0.empty() && !ps_nak0.empty() && !ps_emb0.empty() && !ps_emb1.empty() &&
              !cs_emb0.empty() && !cs_nak0.empty(), "embedded HLSL compiled"))
    return false;

  D3D12_ROOT_PARAMETER rp0[2] = {{D3D12_ROOT_PARAMETER_TYPE_UAV}, {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  rp0[0].Descriptor = {0, 0};
  rp0[1].Descriptor = {1, 0};
  auto rs0 = make_rs(dev, {2, rp0});
  D3D12_ROOT_PARAMETER rp1[2] = {{D3D12_ROOT_PARAMETER_TYPE_UAV}, {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  rp1[0].Descriptor = {0, 1};
  rp1[1].Descriptor = {1, 1};
  auto rs1 = make_rs(dev, {2, rp1});
  if (!expect(rs0 && rs1, "root signatures created")) return false;

  for (size_t bad_len : {size_t(0), size_t(16), size_t(32)}) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{rs0.Get(), {nullptr, bad_len}};
    ComPtr<ID3D12PipelineState> p;
    HRESULT hr = dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&p));
    expect(hr == E_INVALIDARG && !p, "null CS bytecode len=%zu rejected (hr=0x%08lx)", bad_len, (unsigned long)hr);
  }
  {
    std::string padded = cs_emb0 + '\0';
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd1{nullptr, {padded.data(), cs_emb0.size() - 1}};
    ComPtr<ID3D12PipelineState> p1;
    expect(dev->CreateComputePipelineState(&cd1, IID_PPV_ARGS(&p1)) == E_INVALIDARG && !p1, "truncated CS rejected");
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd2{nullptr, {padded.data(), padded.size()}};
    ComPtr<ID3D12PipelineState> p2;
    expect(dev->CreateComputePipelineState(&cd2, IID_PPV_ARGS(&p2)) == E_INVALIDARG && !p2, "padded CS rejected");
  }

  ComPtr<ID3D12PipelineState> cs_pso, gfx_pso;
  {
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{nullptr, bc(cs_emb0)};
    expect(SUCCEEDED(dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&cs_pso))) && cs_pso,
           "embedded CS PSO created with null pRootSignature");
  }
  {
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{nullptr, bc(cs_nak0)};
    ComPtr<ID3D12PipelineState> p;
    expect(dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&p)) == E_INVALIDARG && !p,
           "naked CS without RS rejected");
  }
  {
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{rs1.Get(), bc(cs_emb0)};
    ComPtr<ID3D12PipelineState> p;
    expect(dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&p)) == E_INVALIDARG && !p,
           "explicit mismatched RS overriding embedded CS rejected");
  }

  auto make_gfx_desc = [&](ID3D12RootSignature *rs, const std::string &vs, const std::string &ps) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC gd{};
    gd.pRootSignature = rs;
    gd.VS = bc(vs);
    gd.PS = bc(ps);
    gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    gd.SampleMask = ~0u;
    gd.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    gd.NumRenderTargets = 1;
    gd.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
    gd.SampleDesc = {1, 0};
    return gd;
  };
  {
    auto gd = make_gfx_desc(nullptr, vs_emb0, ps_nak0);
    expect(SUCCEEDED(dev->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&gfx_pso))) && gfx_pso,
           "VS embedded RS covers naked PS");
  }
  {
    auto gd = make_gfx_desc(nullptr, vs_emb0, ps_emb0);
    ComPtr<ID3D12PipelineState> p;
    expect(SUCCEEDED(dev->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&p))) && p,
           "matching VS+PS embedded RS accepted");
  }
  {
    auto gd = make_gfx_desc(nullptr, vs_emb0, ps_emb1);
    ComPtr<ID3D12PipelineState> p;
    expect(dev->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&p)) == E_INVALIDARG && !p,
           "conflicting VS(space0)+PS(space1) embedded RS rejected");
  }

  auto u0 = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, 64, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto u1 = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, 64, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto rb0 = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, 64, D3D12_RESOURCE_STATE_COPY_DEST);
  auto rb1 = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, 64, D3D12_RESOURCE_STATE_COPY_DEST);
  auto rt = make_tex2d(dev, 4, 4, DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_STATE_RENDER_TARGET,
                       D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  ComPtr<ID3D12DescriptorHeap> rtv_h;
  D3D12_DESCRIPTOR_HEAP_DESC rhd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  INT_CHECK(dev->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&rtv_h)));
  auto rtv = cpu_start(rtv_h.Get());
  dev->CreateRenderTargetView(rt.Get(), nullptr, rtv);

  ComPtr<ID3D12CommandAllocator> alloc;
  ComPtr<ID3D12GraphicsCommandList> cl;
  INT_CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
  INT_CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl)));
  D3D12_VIEWPORT vp{0, 0, 4, 4, 0, 1};
  D3D12_RECT sc{0, 0, 4, 4};
  cl->RSSetViewports(1, &vp);
  cl->RSSetScissorRects(1, &sc);
  cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  cl->SetGraphicsRootSignature(rs0.Get());
  cl->SetPipelineState(gfx_pso.Get());
  cl->SetGraphicsRootUnorderedAccessView(0, u0->GetGPUVirtualAddress());
  cl->SetGraphicsRootUnorderedAccessView(1, u1->GetGPUVirtualAddress());
  cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  cl->DrawInstanced(3, 1, 0, 0);
  uav_barrier(cl.Get());
  cl->SetComputeRootSignature(rs0.Get());
  cl->SetPipelineState(cs_pso.Get());
  cl->SetComputeRootUnorderedAccessView(0, u0->GetGPUVirtualAddress());
  cl->SetComputeRootUnorderedAccessView(1, u1->GetGPUVirtualAddress());
  cl->Dispatch(1, 1, 1);
  transition(cl.Get(), u0.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  transition(cl.Get(), u1.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  cl->CopyResource(rb0.Get(), u0.Get());
  cl->CopyResource(rb1.Get(), u1.Get());
  INT_CHECK(submit_sync(dev, q, cl.Get()));

  UINT *p0 = nullptr, *p1 = nullptr;
  INT_CHECK(rb0->Map(0, nullptr, reinterpret_cast<void **>(&p0)));
  INT_CHECK(rb1->Map(0, nullptr, reinterpret_cast<void **>(&p1)));
  expect(p0[0] == 11 && p0[1] == 33 && p0[2] == 77, "u0 got (%u,%u,%u) want (11,33,77)", p0[0], p0[1], p0[2]);
  expect(p1[0] == 22 && p1[1] == 44 && p1[2] == 88, "u1 got (%u,%u,%u) want (22,44,88)", p1[0], p1[1], p1[2]);
  rb0->Unmap(0, nullptr);
  rb1->Unmap(0, nullptr);
  return true;
}

static const char kLibraryHlsl[] = R"hlsl(
cbuffer C : register(b0) { uint val; };
RWStructuredBuffer<uint> outbuf : register(u0);
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1);
}
uint4 ps() : SV_Target {
  return uint4(val + 1, val + 2, val + 3, val + 4);
}
[numthreads(1, 1, 1)]
void cs() { outbuf[0] = val + 100; }
)hlsl";

bool test_pipeline_library(ID3D12Device *dev, ID3D12CommandQueue *q, const RuntimeCompiler &cc) {
  section("pipeline_library (d3d12_library)");
  ComPtr<ID3D12Device1> dev1;
  INT_CHECK(dev->QueryInterface(IID_PPV_ARGS(&dev1)));
  std::string vs = cc.compile(kLibraryHlsl, "vs", "vs");
  std::string ps = cc.compile(kLibraryHlsl, "ps", "ps");
  std::string cs = cc.compile(kLibraryHlsl, "cs", "cs");
  if (!expect(!vs.empty() && !ps.empty() && !cs.empty(), "library shaders compiled")) return false;

  D3D12_ROOT_PARAMETER rps[2] = {{D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}, {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  rps[0].Constants = {0, 0, 1};
  rps[1].Descriptor = {0, 0};
  auto rs = make_rs(dev, {2, rps});

  D3D12_GRAPHICS_PIPELINE_STATE_DESC gd{};
  gd.pRootSignature = rs.Get();
  gd.VS = bc(vs);
  gd.PS = bc(ps);
  gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_BLUE;
  gd.SampleMask = ~0u;
  gd.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  gd.NumRenderTargets = 1;
  gd.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_UINT;
  gd.SampleDesc = {1, 0};

  D3D12_COMPUTE_PIPELINE_STATE_DESC cd{rs.Get(), bc(cs)};

  ComPtr<ID3D12PipelineLibrary1> lib1;
  INT_CHECK(dev1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&lib1)));
  {
    ComPtr<ID3D12PipelineState> gp, cp;
    INT_CHECK(dev->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&gp)));
    INT_CHECK(dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&cp)));
    INT_CHECK(lib1->StorePipeline(L"gfx_main", gp.Get()));
    INT_CHECK(lib1->StorePipeline(L"cs_main", cp.Get()));
    expect(lib1->StorePipeline(L"gfx_main", gp.Get()) == E_INVALIDARG, "duplicate StorePipeline rejected");
  }

  SIZE_T sz = lib1->GetSerializedSize();
  expect(sz > 0, "serialized library size=%zu > 0", (size_t)sz);
  std::vector<uint8_t> blob(sz);
  if (sz > 1)
    expect(lib1->Serialize(blob.data(), sz - 1) == E_INVALIDARG, "undersized Serialize rejected");
  INT_CHECK(lib1->Serialize(blob.data(), sz));
  lib1.Reset();

  {
    std::vector<uint8_t> bad = blob;
    for (size_t i = 0; i < std::min<size_t>(bad.size(), 32); i++) bad[i] ^= 0x5Au;
    ComPtr<ID3D12PipelineLibrary1> bad_lib;
    HRESULT hr = dev1->CreatePipelineLibrary(bad.data(), bad.size(), IID_PPV_ARGS(&bad_lib));
    expect(FAILED(hr) && !bad_lib, "corrupted library blob rejected (hr=0x%08lx)", (unsigned long)hr);
  }

  ComPtr<ID3D12PipelineLibrary1> lib2;
  INT_CHECK(dev1->CreatePipelineLibrary(blob.data(), blob.size(), IID_PPV_ARGS(&lib2)));
  {
    auto bad_gd = gd;
    bad_gd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    ComPtr<ID3D12PipelineState> p;
    expect(lib2->LoadGraphicsPipeline(L"gfx_main", &bad_gd, IID_PPV_ARGS(&p)) == E_INVALIDARG && !p,
           "mismatched RTVFormat LoadGraphicsPipeline rejected");
  }
  {
    auto bad_gd = gd;
    bad_gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    ComPtr<ID3D12PipelineState> p;
    expect(lib2->LoadGraphicsPipeline(L"gfx_main", &bad_gd, IID_PPV_ARGS(&p)) == E_INVALIDARG && !p,
           "mismatched write mask LoadGraphicsPipeline rejected");
  }

  ComPtr<ID3D12PipelineState> lgp, lcp;
  INT_CHECK(lib2->LoadGraphicsPipeline(L"gfx_main", &gd, IID_PPV_ARGS(&lgp)));
  INT_CHECK(lib2->LoadComputePipeline(L"cs_main", &cd, IID_PPV_ARGS(&lcp)));

  auto rt = make_tex2d(dev, 4, 4, DXGI_FORMAT_R32G32B32A32_UINT, D3D12_RESOURCE_STATE_RENDER_TARGET,
                       D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  auto uav = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, 64, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto rb_uav = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, 64, D3D12_RESOURCE_STATE_COPY_DEST);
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

  ComPtr<ID3D12CommandAllocator> alloc;
  ComPtr<ID3D12GraphicsCommandList> cl;
  INT_CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
  INT_CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl)));
  const float clr[4] = {9, 10, 11, 12};
  cl->ClearRenderTargetView(rtv, clr, 0, nullptr);
  D3D12_VIEWPORT vp{0, 0, 4, 4, 0, 1};
  D3D12_RECT sc{0, 0, 4, 4};
  cl->RSSetViewports(1, &vp);
  cl->RSSetScissorRects(1, &sc);
  cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  cl->SetGraphicsRootSignature(rs.Get());
  cl->SetPipelineState(lgp.Get());
  cl->SetGraphicsRoot32BitConstant(0, 40, 0);
  cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  cl->DrawInstanced(3, 1, 0, 0);
  cl->SetComputeRootSignature(rs.Get());
  cl->SetPipelineState(lcp.Get());
  cl->SetComputeRoot32BitConstant(0, 40, 0);
  cl->SetComputeRootUnorderedAccessView(1, uav->GetGPUVirtualAddress());
  cl->Dispatch(1, 1, 1);
  transition(cl.Get(), rt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  transition(cl.Get(), uav.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION src_loc{rt.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  D3D12_TEXTURE_COPY_LOCATION dst_loc{rb_rt.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  dst_loc.PlacedFootprint = fp;
  cl->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
  cl->CopyResource(rb_uav.Get(), uav.Get());
  INT_CHECK(submit_sync(dev, q, cl.Get()));

  UINT *px = nullptr, *ub = nullptr;
  INT_CHECK(rb_rt->Map(0, nullptr, reinterpret_cast<void **>(&px)));
  INT_CHECK(rb_uav->Map(0, nullptr, reinterpret_cast<void **>(&ub)));
  expect(px[0] == 41 && px[1] == 10 && px[2] == 43 && px[3] == 12,
         "library GFX pixel got (%u,%u,%u,%u) want (41,10,43,12)", px[0], px[1], px[2], px[3]);
  expect(ub[0] == 140, "library CS got %u want 140", ub[0]);
  rb_rt->Unmap(0, nullptr);
  rb_uav->Unmap(0, nullptr);
  return true;
}

static const char kMinMaxHlsl[] = R"hlsl(
ByteAddressBuffer src : register(t0);
RWStructuredBuffer<uint4> dst : register(u0);
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(float2((id << 1) & 2, id & 2) * float2(2, -2) + float2(-1, 1), 0, 1);
}
uint4 eval_op(uint idx, uint op) {
  uint4 ax = src.Load4(idx * 32), bx = src.Load4(idx * 32 + 16);
  PRECISE TYPE a = (TYPE)asfloat(ax), b = (TYPE)asfloat(bx);
  PRECISE TYPE v;
  if (op == 0) v = min(a, b);
  else if (op == 1) v = max(a, b);
  else if (op == 2) v = saturate(a);
  else v = saturate(b);
  uint4 r = 0;
  r.COMP = asuint(v);
  return r;
}
uint4 ps(float4 pos : SV_Position) : SV_Target { return eval_op((uint)pos.x, (uint)pos.y); }
[numthreads(64, 1, 1)]
void cs(uint3 id : SV_DispatchThreadID) {
  if (id.x >= COUNT) return;
  for (uint op = 0; op < 4; op++) dst[id.x * 4 + op] = eval_op(id.x, op);
}
)hlsl";

bool check_f32_op(uint32_t op, float a, float b, uint32_t got_bits) {
  float got = std::bit_cast<float>(got_bits);
  if (op == 0 || op == 1) {
    bool an = std::isnan(a), bn = std::isnan(b);
    if (an && bn) return std::isnan(got);
    if (an) return std::bit_cast<uint32_t>(b) == got_bits || (b == 0.0f && got == 0.0f);
    if (bn) return std::bit_cast<uint32_t>(a) == got_bits || (a == 0.0f && got == 0.0f);
    float w = (op == 0) ? (a < b ? a : b) : (a > b ? a : b);
    if (a == 0.0f && b == 0.0f) return got == 0.0f;
    return std::bit_cast<uint32_t>(w) == got_bits;
  }
  float x = (op == 2) ? a : b;
  float w = std::isnan(x) ? 0.0f : (x <= 0.0f ? 0.0f : (x >= 1.0f ? 1.0f : x));
  if (w == 0.0f) return got == 0.0f && !std::isnan(got);
  return std::bit_cast<uint32_t>(w) == got_bits;
}

bool test_minmax(ID3D12Device *dev, ID3D12CommandQueue *q, const RuntimeCompiler &cc) {
  section("minmax_saturate_edges (d3d12_minmax)");
  const float inf = std::numeric_limits<float>::infinity();
  const float edges[] = {
      0.0f, -0.0f, -2.0f, -0.5f, 0.5f, 1.0f, 2.0f, -inf, inf,
      std::numeric_limits<float>::max(), -std::numeric_limits<float>::max(),
      std::numeric_limits<float>::quiet_NaN(), -std::numeric_limits<float>::quiet_NaN(),
      std::numeric_limits<float>::signaling_NaN(), std::nextafter(0.5f, 1.0f), std::nextafter(1.0f, 2.0f)};
  const UINT n_edges = (UINT)std::size(edges);
  const UINT count = n_edges * n_edges;
  std::vector<std::array<uint32_t, 4>> inp(count * 2);
  for (UINT i = 0; i < count; i++) {
    for (UINT c = 0; c < 4; c++) {
      UINT pair = (i + c) % count;
      inp[2 * i][c] = std::bit_cast<uint32_t>(edges[pair / n_edges]);
      inp[2 * i + 1][c] = std::bit_cast<uint32_t>(edges[pair % n_edges]);
    }
  }
  D3D12_ROOT_PARAMETER rps[2] = {{D3D12_ROOT_PARAMETER_TYPE_SRV}, {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  auto rs = make_rs(dev, {2, rps});
  auto src_buf = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, inp.size() * 16, D3D12_RESOURCE_STATE_GENERIC_READ);
  void *m = nullptr;
  INT_CHECK(src_buf->Map(0, nullptr, &m));
  memcpy(m, inp.data(), inp.size() * 16);
  src_buf->Unmap(0, nullptr);
  auto out_buf = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, count * 4 * 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto rb_buf = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, count * 4 * 16, D3D12_RESOURCE_STATE_COPY_DEST);
  auto rt = make_tex2d(dev, count, 4, DXGI_FORMAT_R32G32B32A32_UINT, D3D12_RESOURCE_STATE_RENDER_TARGET,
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
  ComPtr<ID3D12CommandAllocator> alloc;
  ComPtr<ID3D12GraphicsCommandList> cl;
  INT_CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
  INT_CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl)));
  INT_CHECK(cl->Close());

  std::string vs = cc.compile(kMinMaxHlsl, "vs", "vs", {"TYPE=float", "COMP=x", "PRECISE=", "COUNT=256"});
  for (UINT width : {1u, 4u}) {
    for (bool prec : {false, true}) {
      std::vector<std::string> defs = {
          "TYPE=" + std::string(width == 1 ? "float" : "float4"),
          "COMP=" + std::string(width == 1 ? "x" : "xyzw"),
          "PRECISE=" + std::string(prec ? "precise" : ""),
          "COUNT=" + std::to_string(count)};
      std::string cs = cc.compile(kMinMaxHlsl, "cs", "cs", defs);
      std::string ps = cc.compile(kMinMaxHlsl, "ps", "ps", defs);
      if (!expect(!cs.empty() && !ps.empty(), "minmax width=%u prec=%d compiled", width, prec)) return false;

      D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{rs.Get(), bc(cs)};
      ComPtr<ID3D12PipelineState> cpso, gpso;
      INT_CHECK(dev->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&cpso)));

      D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd{};
      gpd.pRootSignature = rs.Get();
      gpd.VS = bc(vs);
      gpd.PS = bc(ps);
      gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
      gpd.SampleMask = ~0u;
      gpd.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
      gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
      gpd.NumRenderTargets = 1;
      gpd.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_UINT;
      gpd.SampleDesc = {1, 0};
      INT_CHECK(dev->CreateGraphicsPipelineState(&gpd, IID_PPV_ARGS(&gpso)));

      INT_CHECK(alloc->Reset());
      INT_CHECK(cl->Reset(alloc.Get(), cpso.Get()));
      cl->SetComputeRootSignature(rs.Get());
      cl->SetComputeRootShaderResourceView(0, src_buf->GetGPUVirtualAddress());
      cl->SetComputeRootUnorderedAccessView(1, out_buf->GetGPUVirtualAddress());
      cl->Dispatch((count + 63) / 64, 1, 1);
      transition(cl.Get(), out_buf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      cl->CopyResource(rb_buf.Get(), out_buf.Get());
      transition(cl.Get(), out_buf.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

      D3D12_VIEWPORT vp{0, 0, (float)count, 4.0f, 0, 1};
      D3D12_RECT sc{0, 0, (LONG)count, 4};
      cl->RSSetViewports(1, &vp);
      cl->RSSetScissorRects(1, &sc);
      cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
      cl->SetGraphicsRootSignature(rs.Get());
      cl->SetPipelineState(gpso.Get());
      cl->SetGraphicsRootShaderResourceView(0, src_buf->GetGPUVirtualAddress());
      cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      cl->DrawInstanced(3, 1, 0, 0);
      transition(cl.Get(), rt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
      D3D12_TEXTURE_COPY_LOCATION sl{rt.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      D3D12_TEXTURE_COPY_LOCATION dl{rb_rt.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      dl.PlacedFootprint = fp;
      cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
      transition(cl.Get(), rt.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      INT_CHECK(submit_sync(dev, q, cl.Get()));

      uint32_t *cs_out = nullptr;
      uint8_t *ps_out = nullptr;
      INT_CHECK(rb_buf->Map(0, nullptr, reinterpret_cast<void **>(&cs_out)));
      INT_CHECK(rb_rt->Map(0, nullptr, reinterpret_cast<void **>(&ps_out)));
      unsigned bad_cs = 0, bad_ps = 0;
      for (UINT i = 0; i < count; i++) {
        for (UINT op = 0; op < 4; op++) {
          const uint32_t *cr = cs_out + (i * 4 + op) * 4;
          const uint32_t *pr = reinterpret_cast<const uint32_t *>(ps_out + op * fp.Footprint.RowPitch) + i * 4;
          for (UINT c = 0; c < width; c++) {
            float a = std::bit_cast<float>(inp[2 * i][c]);
            float b = std::bit_cast<float>(inp[2 * i + 1][c]);
            if (!check_f32_op(op, a, b, cr[c])) bad_cs++;
            if (!check_f32_op(op, a, b, pr[c])) bad_ps++;
          }
        }
      }
      rb_buf->Unmap(0, nullptr);
      rb_rt->Unmap(0, nullptr);
      expect(bad_cs == 0 && bad_ps == 0, "minmax w=%u prec=%d: bad_cs=%u bad_ps=%u", width, prec, bad_cs, bad_ps);
    }
  }
  return true;
}

static const char kGroupSyncHlsl[] = R"hlsl(
#if COHERENT
globallycoherent
#endif
RWStructuredBuffer<uint> mem : register(u0);
RWStructuredBuffer<uint> res : register(u1);
[numthreads(32, 1, 1)]
void cs(uint3 dtid : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
  uint idx = dtid.x;
  uint acc = 0;
  [loop] for (uint turn = 0; turn < 16; turn++) {
    uint prev = 0;
    InterlockedAdd(mem[idx], 1u, prev);
    acc += prev + turn;
#if SYNC_MODE == 1
    GroupMemoryBarrierWithGroupSync();
#elif SYNC_MODE == 2
    DeviceMemoryBarrierWithGroupSync();
#elif SYNC_MODE == 3
    AllMemoryBarrierWithGroupSync();
#endif
  }
  res[idx] = acc;
}
)hlsl";

bool test_groupsync(ID3D12Device *dev, ID3D12CommandQueue *q, const RuntimeCompiler &cc) {
  section("globallycoherent_groupsync (d3d12_groupsync)");
  D3D12_ROOT_PARAMETER rps[2] = {{D3D12_ROOT_PARAMETER_TYPE_UAV}, {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  rps[0].Descriptor = {0, 0};
  rps[1].Descriptor = {1, 0};
  auto rs = make_rs(dev, {2, rps});
  const UINT N = 128;
  auto mem = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto res = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto zero_up = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, N * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
  void *zp = nullptr;
  INT_CHECK(zero_up->Map(0, nullptr, &zp));
  memset(zp, 0, N * 4);
  zero_up->Unmap(0, nullptr);
  auto rb = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, N * 4, D3D12_RESOURCE_STATE_COPY_DEST);
  ComPtr<ID3D12CommandAllocator> alloc;
  ComPtr<ID3D12GraphicsCommandList> cl;
  INT_CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
  INT_CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl)));
  INT_CHECK(cl->Close());

  const UINT want_acc = 240;
  for (int coh : {0, 1}) {
    for (int sm : {0, 1, 2, 3}) {
      std::string cs = cc.compile(kGroupSyncHlsl, "cs", "cs",
                                  {"COHERENT=" + std::to_string(coh), "SYNC_MODE=" + std::to_string(sm)});
      if (!expect(!cs.empty(), "groupsync coh=%d sync=%d compiled", coh, sm)) return false;
      D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{rs.Get(), bc(cs)};
      ComPtr<ID3D12PipelineState> pso;
      INT_CHECK(dev->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&pso)));
      INT_CHECK(alloc->Reset());
      INT_CHECK(cl->Reset(alloc.Get(), pso.Get()));
      transition(cl.Get(), mem.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
      cl->CopyResource(mem.Get(), zero_up.Get());
      transition(cl.Get(), mem.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      cl->SetComputeRootSignature(rs.Get());
      cl->SetComputeRootUnorderedAccessView(0, mem->GetGPUVirtualAddress());
      cl->SetComputeRootUnorderedAccessView(1, res->GetGPUVirtualAddress());
      cl->Dispatch(N / 32, 1, 1);
      transition(cl.Get(), res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      cl->CopyResource(rb.Get(), res.Get());
      transition(cl.Get(), res.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      INT_CHECK(submit_sync(dev, q, cl.Get()));
      UINT *p = nullptr;
      INT_CHECK(rb->Map(0, nullptr, reinterpret_cast<void **>(&p)));
      unsigned bad = 0;
      for (UINT i = 0; i < N; i++) if (p[i] != want_acc) bad++;
      rb->Unmap(0, nullptr);
      expect(bad == 0, "groupsync coh=%d sync=%d: %u/%u wrong", coh, sm, bad, N);
    }
  }
  return true;
}

static const char kRawStoreHlsl[] = R"hlsl(
RWByteAddressBuffer dst : register(u0);
[numthreads(1, 1, 1)]
void cs() {
  dst.Store(0, 0x11223344u);
  dst.Store2(16, uint2(0x55667788u, 0x99aabbccu));
  dst.Store3(32, uint3(1u, 2u, 3u));
  dst.Store4(48, uint4(10u, 20u, 30u, 40u));
}
)hlsl";

bool run_raw_store_child(bool use_dxil) {
  RuntimeCompiler cc;
  if (!cc.init(use_dxil)) return false;
  std::string cs = cc.compile(kRawStoreHlsl, "cs", "cs");
  if (cs.empty()) return false;
  ComPtr<ID3D12Device> dev;
  INT_CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));
  D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> q;
  INT_CHECK(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)));
  D3D12_ROOT_PARAMETER rp{D3D12_ROOT_PARAMETER_TYPE_UAV};
  rp.Descriptor = {0, 0};
  auto rs = make_rs(dev.Get(), {1, &rp});
  D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{rs.Get(), bc(cs)};
  ComPtr<ID3D12PipelineState> pso;
  INT_CHECK(dev->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&pso)));
  auto uav = make_buffer(dev.Get(), D3D12_HEAP_TYPE_DEFAULT, 64, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto rb = make_buffer(dev.Get(), D3D12_HEAP_TYPE_READBACK, 64, D3D12_RESOURCE_STATE_COPY_DEST);
  ComPtr<ID3D12CommandAllocator> alloc;
  ComPtr<ID3D12GraphicsCommandList> cl;
  INT_CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
  INT_CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), pso.Get(), IID_PPV_ARGS(&cl)));
  cl->SetComputeRootSignature(rs.Get());
  cl->SetComputeRootUnorderedAccessView(0, uav->GetGPUVirtualAddress());
  cl->Dispatch(1, 1, 1);
  transition(cl.Get(), uav.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  cl->CopyResource(rb.Get(), uav.Get());
  INT_CHECK(submit_sync(dev.Get(), q.Get(), cl.Get()));
  UINT *p = nullptr;
  INT_CHECK(rb->Map(0, nullptr, reinterpret_cast<void **>(&p)));
  bool ok = p[0] == 0x11223344u && p[4] == 0x55667788u && p[5] == 0x99aabbccu &&
            p[8] == 1u && p[9] == 2u && p[10] == 3u &&
            p[12] == 10u && p[13] == 20u && p[14] == 30u && p[15] == 40u;
  rb->Unmap(0, nullptr);
  return ok;
}

bool test_shader_flags(const char *mode) {
  section("shader_env_flags (d3d12_shader_flags)");
  int rc1 = run_self_child(std::string(mode) + " --flags-child",
                           {{"D3D12MTL_NO_BOUNDS", "0"}, {"D3D12MTL_NO_SHADER_CACHE", "1"}});
  expect(rc1 == 0, "valid shader env flags child exited %d", rc1);
  int rc2 = run_self_child(std::string(mode) + " --flags-child",
                           {{"D3D12MTL_SHADER_MODEL", "garbage"}, {"D3D12MTL_COMPAT", "garbage"}});
  expect(rc2 == 0, "invalid/garbage shader env flags child survived and exited %d", rc2);
  return true;
}

}

int main(int argc, char **argv) {
  const char *mode = (argc > 1) ? argv[1] : "dxil";
  const bool use_dxil = strcmp(mode, "dxbc") != 0;
  if (argc > 2 && strcmp(argv[2], "--flags-child") == 0) {
    return run_raw_store_child(use_dxil) ? 0 : 1;
  }
  RuntimeCompiler cc;
  if (!cc.init(use_dxil)) {
    printf("skipped: shader compiler for %s unavailable\n", mode);
    return 77;
  }
  ComPtr<ID3D12Device> dev;
  if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
    printf("failed: D3D12CreateDevice\n");
    return 1;
  }
  D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> q;
  if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) return 1;

  test_embedded(dev.Get(), q.Get(), cc);
  test_pipeline_library(dev.Get(), q.Get(), cc);
  test_minmax(dev.Get(), q.Get(), cc);
  test_groupsync(dev.Get(), q.Get(), cc);
  test_shader_flags(mode);
  return finish_suite(use_dxil ? "int_shaders[dxil]" : "int_shaders[dxbc]");
}
