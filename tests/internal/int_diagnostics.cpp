#include "int_common.hpp"

using namespace d3d12mtl_int;

namespace {

static const char kDiagHlsl[] = R"hlsl(
cbuffer C : register(b0) { float4 color; uint tag; };
StructuredBuffer<uint> src : register(t0);
RWStructuredBuffer<uint> dst : register(u0);
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.5, 1);
}
float4 ps() : SV_Target { return color; }
[numthreads(16, 1, 1)]
void cs(uint3 tid : SV_DispatchThreadID) {
  dst[tid.x] = src[tid.x] + tag + tid.x;
}
)hlsl";

int run_startup_child() {
  ComPtr<ID3D12Device> bad_dev;
  HRESULT hr_bad = D3D12CreateDevice(nullptr, static_cast<D3D_FEATURE_LEVEL>(0xffff), IID_PPV_ARGS(&bad_dev));
  if (SUCCEEDED(hr_bad) || bad_dev) return 2;

  ComPtr<ID3D12Device> dev;
  if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) return 3;

  D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC bad_rd{};
  bad_rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  bad_rd.Width = 0;
  bad_rd.Height = 0;
  bad_rd.DepthOrArraySize = 1;
  bad_rd.MipLevels = 1;
  bad_rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  bad_rd.SampleDesc = {1, 0};
  ComPtr<ID3D12Resource> bad_res;
  if (SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bad_rd, D3D12_RESOURCE_STATE_COMMON,
                                             nullptr, IID_PPV_ARGS(&bad_res))) || bad_res)
    return 4;

  const uint8_t junk[32] = {'D', 'X', 'B', 'C', 1, 2, 3, 4};
  D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{nullptr, {junk, sizeof(junk)}};
  ComPtr<ID3D12PipelineState> bad_pso;
  if (SUCCEEDED(dev->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&bad_pso))) || bad_pso) return 5;
  return 0;
}

int run_profile_frames_child(bool use_dxil) {
  RuntimeCompiler cc;
  if (!cc.init(use_dxil)) return 77;
  std::string vs = cc.compile(kDiagHlsl, "vs", "vs");
  std::string ps = cc.compile(kDiagHlsl, "ps", "ps");
  std::string cs = cc.compile(kDiagHlsl, "cs", "cs");
  if (vs.empty() || ps.empty() || cs.empty()) return 2;

  ComPtr<ID3D12Device> dev;
  if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) return 3;
  D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> q;
  if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) return 4;

  ComPtr<IDXGIFactory4> fac;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) return 5;
  WNDCLASSA wc{};
  wc.lpfnWndProc = DefWindowProcA;
  wc.hInstance = GetModuleHandleA(nullptr);
  wc.lpszClassName = "d3d12mtl_int_diag_win";
  RegisterClassA(&wc);
  HWND hwnd = CreateWindowA(wc.lpszClassName, wc.lpszClassName, WS_OVERLAPPEDWINDOW, 0, 0, 64, 64,
                            nullptr, nullptr, wc.hInstance, nullptr);
  if (!hwnd) return 6;

  const UINT W = 32, H = 32, B = 3;
  DXGI_SWAP_CHAIN_DESC1 scd{};
  scd.Width = W;
  scd.Height = H;
  scd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  scd.SampleDesc = {1, 0};
  scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  scd.BufferCount = B;
  scd.Scaling = DXGI_SCALING_STRETCH;
  scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  ComPtr<IDXGISwapChain1> sc1;
  if (FAILED(fac->CreateSwapChainForHwnd(q.Get(), hwnd, &scd, nullptr, nullptr, &sc1))) {
    DestroyWindow(hwnd);
    return 7;
  }
  ComPtr<IDXGISwapChain3> sc3;
  sc1.As(&sc3);

  D3D12_ROOT_PARAMETER rps[3] = {
      {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS},
      {D3D12_ROOT_PARAMETER_TYPE_SRV},
      {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  rps[0].Constants = {0, 0, 5};
  rps[1].Descriptor = {0, 0};
  rps[2].Descriptor = {0, 0};
  auto rs = make_rs(dev.Get(), {3, rps});

  D3D12_GRAPHICS_PIPELINE_STATE_DESC gd{};
  gd.pRootSignature = rs.Get();
  gd.VS = bc(vs);
  gd.PS = bc(ps);
  gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  gd.SampleMask = ~0u;
  gd.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  gd.NumRenderTargets = 1;
  gd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  gd.SampleDesc = {1, 0};
  ComPtr<ID3D12PipelineState> gp;
  if (FAILED(dev->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&gp)))) return 8;

  ComPtr<ID3D12DescriptorHeap> rtv_h;
  D3D12_DESCRIPTOR_HEAP_DESC rh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, B};
  dev->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&rtv_h));
  UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  ComPtr<ID3D12Resource> bufs[B];
  D3D12_CPU_DESCRIPTOR_HANDLE rtvs[B];
  for (UINT i = 0; i < B; i++) {
    sc3->GetBuffer(i, IID_PPV_ARGS(&bufs[i]));
    rtvs[i] = {cpu_start(rtv_h.Get()).ptr + i * inc};
    dev->CreateRenderTargetView(bufs[i].Get(), nullptr, rtvs[i]);
  }
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
  UINT64 fb = 0;
  auto bdesc = res_desc(bufs[0].Get());
  dev->GetCopyableFootprints(&bdesc, 0, 1, 0, &fp, nullptr, nullptr, &fb);
  auto rb_rt = make_buffer(dev.Get(), D3D12_HEAP_TYPE_READBACK, fb, D3D12_RESOURCE_STATE_COPY_DEST);

  ComPtr<ID3D12CommandAllocator> alloc;
  ComPtr<ID3D12GraphicsCommandList> cl;
  dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
  dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl));
  cl->Close();

  ComPtr<ID3D12PipelineState> late_cp;
  for (UINT frame = 0; frame < 5; frame++) {
    UINT idx = sc3->GetCurrentBackBufferIndex();
    if (idx != (frame % B)) { DestroyWindow(hwnd); return 9; }

    float rgba[4] = {(frame * 50 + 20) / 255.0f, (200 - frame * 30) / 255.0f, (40 + frame * 40) / 255.0f, 1.0f};
    UINT rc_data[5];
    memcpy(rc_data, rgba, 16);
    rc_data[4] = frame;

    alloc->Reset();
    cl->Reset(alloc.Get(), gp.Get());
    transition(cl.Get(), bufs[idx].Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_VIEWPORT vp{0, 0, (float)W, (float)H, 0, 1};
    D3D12_RECT sc{0, 0, (LONG)W, (LONG)H};
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    cl->OMSetRenderTargets(1, &rtvs[idx], FALSE, nullptr);
    cl->SetGraphicsRootSignature(rs.Get());
    cl->SetGraphicsRoot32BitConstants(0, 5, rc_data, 0);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->DrawInstanced(3, 1, 0, 0);

    transition(cl.Get(), bufs[idx].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION sl{bufs[idx].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION dl{rb_rt.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dl.PlacedFootprint = fp;
    cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
    transition(cl.Get(), bufs[idx].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    if (FAILED(submit_sync(dev.Get(), q.Get(), cl.Get()))) { DestroyWindow(hwnd); return 10; }

    uint8_t *px = nullptr;
    rb_rt->Map(0, nullptr, reinterpret_cast<void **>(&px));
    uint8_t wr = (uint8_t)(frame * 50 + 20), wg = (uint8_t)(200 - frame * 30), wb = (uint8_t)(40 + frame * 40);
    bool match = std::abs((int)px[0] - (int)wr) <= 1 && std::abs((int)px[1] - (int)wg) <= 1 &&
                 std::abs((int)px[2] - (int)wb) <= 1 && px[3] == 255;
    rb_rt->Unmap(0, nullptr);
    if (!match) { DestroyWindow(hwnd); return 11; }

    if (FAILED(sc3->Present(0, 0))) { DestroyWindow(hwnd); return 12; }

    if (frame == 0) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{rs.Get(), bc(cs)};
      if (FAILED(dev->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&late_cp)))) { DestroyWindow(hwnd); return 13; }
    }
  }

  auto src = make_buffer(dev.Get(), D3D12_HEAP_TYPE_UPLOAD, 64, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto dst = make_buffer(dev.Get(), D3D12_HEAP_TYPE_DEFAULT, 64, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto rb_c = make_buffer(dev.Get(), D3D12_HEAP_TYPE_READBACK, 64, D3D12_RESOURCE_STATE_COPY_DEST);
  UINT *sp = nullptr;
  src->Map(0, nullptr, reinterpret_cast<void **>(&sp));
  for (UINT i = 0; i < 16; i++) sp[i] = 100u + i * 3u;
  src->Unmap(0, nullptr);

  alloc->Reset();
  cl->Reset(alloc.Get(), late_cp.Get());
  cl->SetComputeRootSignature(rs.Get());
  UINT c5[5] = {0, 0, 0, 0, 777u};
  cl->SetComputeRoot32BitConstants(0, 5, c5, 0);
  cl->SetComputeRootShaderResourceView(1, src->GetGPUVirtualAddress());
  cl->SetComputeRootUnorderedAccessView(2, dst->GetGPUVirtualAddress());
  cl->Dispatch(1, 1, 1);
  transition(cl.Get(), dst.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  cl->CopyResource(rb_c.Get(), dst.Get());
  if (FAILED(submit_sync(dev.Get(), q.Get(), cl.Get()))) { DestroyWindow(hwnd); return 14; }

  UINT *dp = nullptr;
  rb_c->Map(0, nullptr, reinterpret_cast<void **>(&dp));
  bool cs_ok = true;
  for (UINT i = 0; i < 16; i++) if (dp[i] != 100u + i * 3u + 777u + i) cs_ok = false;
  rb_c->Unmap(0, nullptr);

  for (UINT i = 0; i < B; i++) bufs[i].Reset();
  sc3.Reset();
  sc1.Reset();
  DestroyWindow(hwnd);
  return cs_ok ? 0 : 15;
}

bool test_recorded_replay(ID3D12Device *dev, ID3D12CommandQueue *q, const RuntimeCompiler &cc) {
  section("recorded_replay_integrity (d3d12_recorded)");
  std::string cs = cc.compile(kDiagHlsl, "cs", "cs");
  if (!expect(!cs.empty(), "recorded CS compiled")) return false;

  D3D12_ROOT_PARAMETER rps[3] = {
      {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS},
      {D3D12_ROOT_PARAMETER_TYPE_SRV},
      {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  rps[0].Constants = {0, 0, 5};
  rps[1].Descriptor = {0, 0};
  rps[2].Descriptor = {0, 0};
  auto rs = make_rs(dev, {3, rps});
  D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{rs.Get(), bc(cs)};
  ComPtr<ID3D12PipelineState> pso;
  INT_CHECK(dev->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&pso)));

  auto src = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, 64, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto dst = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, 64, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto rb = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, 64, D3D12_RESOURCE_STATE_COPY_DEST);

  ComPtr<ID3D12CommandAllocator> alloc;
  ComPtr<ID3D12GraphicsCommandList> cl;
  INT_CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
  INT_CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), pso.Get(), IID_PPV_ARGS(&cl)));
  cl->SetComputeRootSignature(rs.Get());
  UINT c5[5] = {0, 0, 0, 0, 50u};
  cl->SetComputeRoot32BitConstants(0, 5, c5, 0);
  cl->SetComputeRootShaderResourceView(1, src->GetGPUVirtualAddress());
  cl->SetComputeRootUnorderedAccessView(2, dst->GetGPUVirtualAddress());
  cl->Dispatch(1, 1, 1);
  transition(cl.Get(), dst.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  cl->CopyResource(rb.Get(), dst.Get());
  transition(cl.Get(), dst.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  INT_CHECK(cl->Close());

  ComPtr<ID3D12Fence> fence;
  INT_CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
  HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);

  for (UINT replay = 1; replay <= 3; replay++) {
    UINT *sp = nullptr;
    INT_CHECK(src->Map(0, nullptr, reinterpret_cast<void **>(&sp)));
    for (UINT i = 0; i < 16; i++) sp[i] = replay * 1000u + i;
    src->Unmap(0, nullptr);

    ID3D12CommandList *lists[] = {cl.Get()};
    q->ExecuteCommandLists(1, lists);
    INT_CHECK(q->Signal(fence.Get(), replay));
    INT_CHECK(fence->SetEventOnCompletion(replay, ev));
    expect(WaitForSingleObject(ev, 15000) == WAIT_OBJECT_0, "replay %u completed", replay);

    UINT *dp = nullptr;
    INT_CHECK(rb->Map(0, nullptr, reinterpret_cast<void **>(&dp)));
    unsigned bad = 0;
    for (UINT i = 0; i < 16; i++) {
      if (dp[i] != replay * 1000u + i + 50u + i) bad++;
    }
    rb->Unmap(0, nullptr);
    expect(bad == 0, "replay %u mismatches=%u", replay, bad);
  }
  CloseHandle(ev);
  return true;
}

}

int main(int argc, char **argv) {
  const char *mode = (argc > 1) ? argv[1] : "dxil";
  const bool use_dxil = strcmp(mode, "dxbc") != 0;
  if (argc > 2 && strcmp(argv[2], "--startup-child") == 0) return run_startup_child();
  if (argc > 2 && strcmp(argv[2], "--profile-child") == 0) return run_profile_frames_child(use_dxil);

  section("startup_error_diagnostics (d3d12_startup)");
  std::string slog;
  int rc_s = run_self_child(std::string(mode) + " --startup-child", {{"D3D12MTL_LOG", "1"}}, &slog);
  expect(rc_s == 0, "startup diagnostic child exited %d", rc_s);

  section("profile_pipeline_times_and_frames (d3d12_profile + d3d12_pipeline_times + d3d12_frames)");
  std::string plog;
  int rc_p = run_self_child(std::string(mode) + " --profile-child",
                            {{"D3D12MTL_PROFILE", "1"}, {"D3D12MTL_LOG", "1"},
                             {"MULLION_CONFIG", "dxgi.presentThroughGDI=True"}}, &plog);
  expect(rc_p == 0, "profile+frames child exited %d", rc_p);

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
  test_recorded_replay(dev.Get(), q.Get(), cc);
  return finish_suite(use_dxil ? "int_diagnostics[dxil]" : "int_diagnostics[dxbc]");
}
