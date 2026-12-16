#include "int_common.hpp"
#include <limits>

using namespace d3d12mtl_int;

namespace {

static const char kAtomic64Hlsl[] = R"hlsl(
RWStructuredBuffer<uint64_t> u0 : register(u0);
RWStructuredBuffer<uint64_t> u1 : register(u1);
RWStructuredBuffer<int64_t> s0 : register(u2);
[numthreads(64, 1, 1)]
void cs(uint3 tid : SV_DispatchThreadID) {
  uint i = tid.x;
  uint64_t delta = (uint64_t(i + 1) << 32) | uint64_t(i + 1);
  if ((i & 1u) == 0u) InterlockedAdd(u0[0], delta);
  else InterlockedAdd(u1[0], delta);

  uint64_t v = (uint64_t(i ^ 0x155u) << 33) | uint64_t(i * 17u + 3u);
  if ((i & 1u) == 0u) InterlockedMin(u0[1], v);
  else InterlockedMin(u1[1], v);

  if ((i & 1u) == 0u) InterlockedMax(u0[2], v);
  else InterlockedMax(u1[2], v);

  uint64_t bit = uint64_t(1ull) << (i & 63u);
  InterlockedOr(u0[3], bit);
  InterlockedAnd(u0[4], ~bit);
  if (i < 64u) InterlockedXor(u0[5], bit);

  uint64_t prev = 0;
  InterlockedCompareExchange(u0[6], uint64_t(0), uint64_t(0x123456789abcdef0ull), prev);
  if (i == 17u) InterlockedCompareStore(u0[7], uint64_t(0xdeadbeef00000001ull), uint64_t(0xcafebabe00000002ull));

  int64_t sv = (int64_t(i) - 512ll) * 0x100000001ll;
  InterlockedMin(s0[8], sv);
  InterlockedMax(s0[9], sv);
}
)hlsl";

bool test_atomic64_fallback(ID3D12Device *dev, ID3D12CommandQueue *q, const RuntimeCompiler &cc) {
  if (!cc.use_dxil) return true;
  section("atomic64_full_and_alias (d3d12_atomic64_fallback)");
  std::string cs = cc.compile(kAtomic64Hlsl, "cs", "cs_6_6");
  if (!expect(!cs.empty(), "SM 6.6 atomic64 shader compiled")) return false;

  D3D12_ROOT_PARAMETER rps[3] = {
      {D3D12_ROOT_PARAMETER_TYPE_UAV}, {D3D12_ROOT_PARAMETER_TYPE_UAV}, {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  rps[0].Descriptor = {0, 0};
  rps[1].Descriptor = {1, 0};
  rps[2].Descriptor = {2, 0};
  auto rs = make_rs(dev, {3, rps});
  D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{rs.Get(), bc(cs)};
  ComPtr<ID3D12PipelineState> pso;
  INT_CHECK(dev->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&pso)));

  const UINT slots = 16;
  auto uav = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, slots * 8, D3D12_RESOURCE_STATE_COPY_DEST,
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto up = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, slots * 8, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto rb = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, slots * 8, D3D12_RESOURCE_STATE_COPY_DEST);

  uint64_t init[slots] = {};
  init[0] = 0ull;
  init[1] = ~0ull;
  init[2] = 0ull;
  init[3] = 0ull;
  init[4] = ~0ull;
  init[5] = 0x5555555555555555ull;
  init[6] = 0ull;
  init[7] = 0xdeadbeef00000001ull;
  init[8] = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
  init[9] = static_cast<uint64_t>(std::numeric_limits<int64_t>::min());
  void *mp = nullptr;
  INT_CHECK(up->Map(0, nullptr, &mp));
  memcpy(mp, init, sizeof(init));
  up->Unmap(0, nullptr);

  ComPtr<ID3D12CommandAllocator> alloc;
  ComPtr<ID3D12GraphicsCommandList> cl;
  INT_CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
  INT_CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), pso.Get(), IID_PPV_ARGS(&cl)));
  cl->CopyResource(uav.Get(), up.Get());
  transition(cl.Get(), uav.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  cl->SetComputeRootSignature(rs.Get());
  const D3D12_GPU_VIRTUAL_ADDRESS va = uav->GetGPUVirtualAddress();
  cl->SetComputeRootUnorderedAccessView(0, va);
  cl->SetComputeRootUnorderedAccessView(1, va);
  cl->SetComputeRootUnorderedAccessView(2, va);
  cl->Dispatch(16, 1, 1);
  transition(cl.Get(), uav.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  cl->CopyResource(rb.Get(), uav.Get());
  INT_CHECK(submit_sync(dev, q, cl.Get()));

  uint64_t got[slots] = {};
  INT_CHECK(rb->Map(0, nullptr, &mp));
  memcpy(got, mp, sizeof(got));
  rb->Unmap(0, nullptr);

  uint64_t w_add = 0, w_umin = ~0ull, w_umax = 0;
  int64_t w_smin = std::numeric_limits<int64_t>::max(), w_smax = std::numeric_limits<int64_t>::min();
  for (uint32_t i = 0; i < 1024; i++) {
    w_add += (uint64_t(i + 1) << 32) | uint64_t(i + 1);
    uint64_t v = (uint64_t(i ^ 0x155u) << 33) | uint64_t(i * 17u + 3u);
    w_umin = std::min(w_umin, v);
    w_umax = std::max(w_umax, v);
    int64_t sv = (int64_t(i) - 512ll) * 0x100000001ll;
    w_smin = std::min(w_smin, sv);
    w_smax = std::max(w_smax, sv);
  }
  expect(got[0] == w_add, "atomic64 Add got 0x%llx want 0x%llx", (unsigned long long)got[0], (unsigned long long)w_add);
  expect(got[1] == w_umin, "atomic64 UMin got 0x%llx want 0x%llx", (unsigned long long)got[1], (unsigned long long)w_umin);
  expect(got[2] == w_umax, "atomic64 UMax got 0x%llx want 0x%llx", (unsigned long long)got[2], (unsigned long long)w_umax);
  expect(got[3] == ~0ull, "atomic64 Or got 0x%llx want ~0", (unsigned long long)got[3]);
  expect(got[4] == 0ull, "atomic64 And got 0x%llx want 0", (unsigned long long)got[4]);
  expect(got[5] == 0xaaaaaaaaaaaaaaaaull, "atomic64 Xor got 0x%llx want 0xaaaa...", (unsigned long long)got[5]);
  expect(got[6] == 0x123456789abcdef0ull, "atomic64 CAS got 0x%llx", (unsigned long long)got[6]);
  expect(got[7] == 0xcafebabe00000002ull, "atomic64 CStore got 0x%llx", (unsigned long long)got[7]);
  expect(static_cast<int64_t>(got[8]) == w_smin, "atomic64 SMin got %lld want %lld", (long long)got[8], (long long)w_smin);
  expect(static_cast<int64_t>(got[9]) == w_smax, "atomic64 SMax got %lld want %lld", (long long)got[9], (long long)w_smax);
  return true;
}

static const char kAtomic64PartsHlsl[] = R"hlsl(
RWStructuredBuffer<uint64_t> dst : register(u0);
[numthreads(8, 2, 1)]
void cs(uint3 gid : SV_GroupID, uint3 dtid : SV_DispatchThreadID) {
  uint slot = (gid.z * 4u + gid.y) * 32u + gid.x;
  uint64_t inc = (uint64_t(dtid.x + 1u) << 32) | uint64_t(dtid.y * 16u + dtid.z + 1u);
  InterlockedAdd(dst[slot], inc);
}
)hlsl";

bool test_atomic64_parts(ID3D12Device *dev, ID3D12CommandQueue *q, const RuntimeCompiler &cc) {
  if (!cc.use_dxil) return true;
  section("atomic64_parts_predication_indirect (d3d12_atomic64_parts)");
  std::string cs = cc.compile(kAtomic64PartsHlsl, "cs", "cs_6_6");
  if (!expect(!cs.empty(), "atomic64 parts shader compiled")) return false;
  D3D12_ROOT_PARAMETER rp{D3D12_ROOT_PARAMETER_TYPE_UAV};
  rp.Descriptor = {0, 0};
  auto rs = make_rs(dev, {1, &rp});
  D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{rs.Get(), bc(cs)};
  ComPtr<ID3D12PipelineState> pso;
  INT_CHECK(dev->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&pso)));

  const UINT gx = 32, gy = 4, gz = 2, nslots = gx * gy * gz;
  auto uav = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, nslots * 8, D3D12_RESOURCE_STATE_COPY_DEST,
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto up = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, nslots * 8, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto rb = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, nslots * 8, D3D12_RESOURCE_STATE_COPY_DEST);
  auto pred_buf = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, 16, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto ind_buf = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(D3D12_DISPATCH_ARGUMENTS), D3D12_RESOURCE_STATE_GENERIC_READ);
  void *mp = nullptr;
  INT_CHECK(up->Map(0, nullptr, &mp));
  memset(mp, 0, nslots * 8);
  up->Unmap(0, nullptr);
  INT_CHECK(pred_buf->Map(0, nullptr, &mp));
  uint64_t pvals[2] = {0ull, 1ull};
  memcpy(mp, pvals, sizeof(pvals));
  pred_buf->Unmap(0, nullptr);
  INT_CHECK(ind_buf->Map(0, nullptr, &mp));
  D3D12_DISPATCH_ARGUMENTS da{gx, gy, gz};
  memcpy(mp, &da, sizeof(da));
  ind_buf->Unmap(0, nullptr);

  D3D12_INDIRECT_ARGUMENT_DESC iad{D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
  D3D12_COMMAND_SIGNATURE_DESC csd{sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &iad};
  ComPtr<ID3D12CommandSignature> sig;
  INT_CHECK(dev->CreateCommandSignature(&csd, nullptr, IID_PPV_ARGS(&sig)));

  ComPtr<ID3D12CommandAllocator> alloc;
  ComPtr<ID3D12GraphicsCommandList> cl;
  INT_CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
  INT_CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), pso.Get(), IID_PPV_ARGS(&cl)));
  cl->CopyResource(uav.Get(), up.Get());
  transition(cl.Get(), uav.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  cl->SetComputeRootSignature(rs.Get());
  cl->SetComputeRootUnorderedAccessView(0, uav->GetGPUVirtualAddress());
  cl->SetPredication(pred_buf.Get(), 0, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
  cl->Dispatch(gx, gy, gz);
  uav_barrier(cl.Get(), uav.Get());
  cl->SetPredication(pred_buf.Get(), 8, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
  cl->Dispatch(gx, gy, gz);
  uav_barrier(cl.Get(), uav.Get());
  cl->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  cl->ExecuteIndirect(sig.Get(), 1, ind_buf.Get(), 0, nullptr, 0);
  transition(cl.Get(), uav.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  cl->CopyResource(rb.Get(), uav.Get());
  INT_CHECK(submit_sync(dev, q, cl.Get()));

  uint64_t *got = nullptr;
  INT_CHECK(rb->Map(0, nullptr, reinterpret_cast<void **>(&got)));
  unsigned bad = 0;
  for (UINT z = 0; z < gz; z++) {
    for (UINT y = 0; y < gy; y++) {
      for (UINT x = 0; x < gx; x++) {
        uint64_t want = 0;
        for (UINT ly = 0; ly < 2; ly++)
          for (UINT lx = 0; lx < 8; lx++) {
            UINT dx = x * 8 + lx, dy = y * 2 + ly;
            want += ((uint64_t(dx + 1u) << 32) | uint64_t(dy * 16u + z + 1u)) * 2ull;
          }
        UINT slot = (z * gy + y) * gx + x;
        if (got[slot] != want && bad++ < 4)
          expect(false, "parts slot %u got 0x%llx want 0x%llx", slot, (unsigned long long)got[slot], (unsigned long long)want);
      }
    }
  }
  rb->Unmap(0, nullptr);
  expect(bad == 0, "atomic64 parts/predication/indirect total bad=%u", bad);
  return true;
}

static const char kGeomOversizeHlsl[] = R"hlsl(
cbuffer Draw : register(b0) { uint base; };
struct V { uint id : ID; };
V vs(uint id : SV_VertexID, uint instance : SV_InstanceID) {
  V v;
  v.id = base + id + instance * WIDTH * ROWS;
  return v;
}
struct P { float4 pos : SV_Position; nointerpolation uint value : VALUE; };
[maxvertexcount(1)] [instance(32)]
void gs(point V v[1], uint primitive : SV_PrimitiveID, uint i : SV_GSInstanceID, inout PointStream<P> s) {
  if (i != v[0].id % 32) return;
  P o;
  o.pos = float4((v[0].id % WIDTH + 0.5) / WIDTH * 2 - 1,
                 1 - (v[0].id / WIDTH + 0.5) / HEIGHT * 2, 0.5, 1);
  o.value = primitive + 1;
  s.Append(o);
}
[maxvertexcount(1)] [instance(32)]
void gs_strip(line V v[2], uint primitive : SV_PrimitiveID, uint i : SV_GSInstanceID, inout PointStream<P> s) {
  if (i != v[0].id % 32) return;
  P o;
  o.pos = float4((v[0].id % WIDTH + 0.5) / WIDTH * 2 - 1,
                 1 - (v[0].id / WIDTH + 0.5) / HEIGHT * 2, 0.5, 1);
  o.value = primitive + 1;
  s.Append(o);
}
uint ps(P p) : SV_Target { return p.value; }
)hlsl";

bool test_geometry_oversize(ID3D12Device *dev, ID3D12CommandQueue *q, const RuntimeCompiler &cc) {
  section("geometry_oversize_draws (d3d12_geometry_oversize)");
  const UINT width = 512, big = 96000, marker = 32, instances = 2;
  const UINT rows = (big + 2 * marker + width - 1) / width;
  const UINT height = rows * instances;
  std::vector<std::string> defs = {
      "WIDTH=" + std::to_string(width), "ROWS=" + std::to_string(rows), "HEIGHT=" + std::to_string(height)};
  std::string vs = cc.compile(kGeomOversizeHlsl, "vs", "vs", defs);
  std::string gs = cc.compile(kGeomOversizeHlsl, "gs", "gs", defs);
  std::string gs_strip = cc.compile(kGeomOversizeHlsl, "gs_strip", "gs", defs);
  std::string ps = cc.compile(kGeomOversizeHlsl, "ps", "ps", defs);
  if (!expect(!vs.empty() && !gs.empty() && !gs_strip.empty() && !ps.empty(), "oversize GS shaders compiled"))
    return false;

  D3D12_ROOT_PARAMETER rp{D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS};
  rp.Constants = {0, 0, 1};
  rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
  auto rs = make_rs(dev, {1, &rp});

  D3D12_GRAPHICS_PIPELINE_STATE_DESC gd{};
  gd.pRootSignature = rs.Get();
  gd.VS = bc(vs);
  gd.GS = bc(gs);
  gd.PS = bc(ps);
  gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  gd.SampleMask = ~0u;
  gd.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  gd.RasterizerState.DepthClipEnable = TRUE;
  gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  gd.NumRenderTargets = 1;
  gd.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
  gd.SampleDesc = {1, 0};
  ComPtr<ID3D12PipelineState> pso, strip_pso;
  INT_CHECK(dev->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&pso)));
  gd.GS = bc(gs_strip);
  gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
  gd.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF;
  INT_CHECK(dev->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&strip_pso)));

  auto rt = make_tex2d(dev, width, height, DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_STATE_RENDER_TARGET,
                       D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
  UINT64 bytes = 0;
  auto rtd = res_desc(rt.Get());
  dev->GetCopyableFootprints(&rtd, 0, 1, 0, &fp, nullptr, nullptr, &bytes);
  auto rb = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);

  ComPtr<ID3D12DescriptorHeap> rtv_h;
  D3D12_DESCRIPTOR_HEAP_DESC rhd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  INT_CHECK(dev->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&rtv_h)));
  auto rtv = cpu_start(rtv_h.Get());
  dev->CreateRenderTargetView(rt.Get(), nullptr, rtv);

  ComPtr<ID3D12CommandAllocator> alloc;
  ComPtr<ID3D12GraphicsCommandList> cl;
  INT_CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
  INT_CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), pso.Get(), IID_PPV_ARGS(&cl)));
  const float zero[4] = {};
  cl->ClearRenderTargetView(rtv, zero, 0, nullptr);
  D3D12_VIEWPORT vp{0, 0, (float)width, (float)height, 0, 1};
  D3D12_RECT sc{0, 0, (LONG)width, (LONG)height};
  cl->RSSetViewports(1, &vp);
  cl->RSSetScissorRects(1, &sc);
  cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  cl->SetGraphicsRootSignature(rs.Get());
  cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
  cl->SetGraphicsRoot32BitConstant(0, 0, 0);
  cl->DrawInstanced(marker, instances, 0, 0);
  cl->SetGraphicsRoot32BitConstant(0, marker, 0);
  cl->DrawInstanced(big, instances, 0, 0);
  cl->SetGraphicsRoot32BitConstant(0, marker + big, 0);
  cl->DrawInstanced(marker, instances, 0, 0);
  transition(cl.Get(), rt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION sl{rt.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  D3D12_TEXTURE_COPY_LOCATION dl{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  dl.PlacedFootprint = fp;
  cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
  INT_CHECK(submit_sync(dev, q, cl.Get()));

  uint8_t *raw = nullptr;
  INT_CHECK(rb->Map(0, nullptr, reinterpret_cast<void **>(&raw)));
  unsigned bad_pts = 0;
  for (UINT inst = 0; inst < instances; inst++) {
    for (UINT idx = 0; idx < big + 2 * marker; idx++) {
      UINT id = idx + inst * width * rows;
      UINT x = id % width, y = id / width;
      UINT got = reinterpret_cast<const UINT *>(raw + y * fp.Footprint.RowPitch)[x];
      UINT want = (idx < marker) ? (idx + 1) : (idx < marker + big) ? (idx - marker + 1) : (idx - marker - big + 1);
      if (got != want && bad_pts++ < 6)
        expect(false, "oversize point inst=%u idx=%u (%u,%u): got %u want %u", inst, idx, x, y, got, want);
    }
  }
  rb->Unmap(0, nullptr);
  expect(bad_pts == 0, "oversize point draw total mismatches=%u", bad_pts);

  const UINT cut_pos = 70000;
  const UINT strip_verts = big + 2;
  auto ib = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, strip_verts * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
  UINT *ibp = nullptr;
  INT_CHECK(ib->Map(0, nullptr, reinterpret_cast<void **>(&ibp)));
  UINT vcur = 0;
  for (UINT i = 0; i < strip_verts; i++) {
    ibp[i] = (i == cut_pos) ? 0xFFFFFFFFu : vcur++;
  }
  ib->Unmap(0, nullptr);

  INT_CHECK(alloc->Reset());
  INT_CHECK(cl->Reset(alloc.Get(), strip_pso.Get()));
  transition(cl.Get(), rt.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
  cl->ClearRenderTargetView(rtv, zero, 0, nullptr);
  cl->RSSetViewports(1, &vp);
  cl->RSSetScissorRects(1, &sc);
  cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  cl->SetGraphicsRootSignature(rs.Get());
  cl->SetGraphicsRoot32BitConstant(0, 0, 0);
  cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_LINESTRIP);
  D3D12_INDEX_BUFFER_VIEW ibv{ib->GetGPUVirtualAddress(), strip_verts * 4, DXGI_FORMAT_R32_UINT};
  cl->IASetIndexBuffer(&ibv);
  cl->DrawIndexedInstanced(strip_verts, 1, 0, 0, 0);
  transition(cl.Get(), rt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
  INT_CHECK(submit_sync(dev, q, cl.Get()));

  INT_CHECK(rb->Map(0, nullptr, reinterpret_cast<void **>(&raw)));
  unsigned bad_strip = 0;
  UINT prim = 0;
  for (UINT i = 0; i + 1 < strip_verts; i++) {
    if (i == cut_pos || i + 1 == cut_pos) continue;
    UINT v0 = (i < cut_pos) ? i : (i - 1);
    UINT x = v0 % width, y = v0 / width;
    UINT got = reinterpret_cast<const UINT *>(raw + y * fp.Footprint.RowPitch)[x];
    UINT want = ++prim;
    if (got != want && bad_strip++ < 6)
      expect(false, "oversize linestrip i=%u v0=%u (%u,%u): got %u want %u", i, v0, x, y, got, want);
  }
  rb->Unmap(0, nullptr);
  expect(bad_strip == 0, "oversize linestrip total mismatches=%u", bad_strip);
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

  test_atomic64_fallback(dev.Get(), q.Get(), cc);
  test_atomic64_parts(dev.Get(), q.Get(), cc);
  test_geometry_oversize(dev.Get(), q.Get(), cc);
  return finish_suite(use_dxil ? "int_atomic64_geom[dxil]" : "int_atomic64_geom[dxbc]");
}
