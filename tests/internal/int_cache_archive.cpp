#include "int_common.hpp"

using namespace d3d12mtl_int;

namespace {

static const char kCacheHlsl[] = R"hlsl(
cbuffer C : register(b0) { uint seed; };
RWStructuredBuffer<uint> outbuf : register(u0);
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.5, 1);
}
uint ps(float4 pos : SV_Position) : SV_Target {
  return seed ^ (((uint)pos.x << 8) | (uint)pos.y) ^ 0x5a3c0000u;
}
[numthreads(16, 1, 1)]
void cs(uint3 tid : SV_DispatchThreadID) {
  outbuf[tid.x] = (seed + tid.x * 17u) ^ 0x13572468u;
}
)hlsl";

std::string to_unix_path(const std::string &win_path) {
  auto fn = reinterpret_cast<char *(__cdecl *)(const WCHAR *)>(
      GetProcAddress(GetModuleHandleA("kernel32.dll"), "wine_get_unix_file_name"));
  if (!fn) return {};
  std::wstring wp(win_path.begin(), win_path.end());
  char *up = fn(wp.c_str());
  if (!up) return {};
  std::string out(up);
  HeapFree(GetProcessHeap(), 0, up);
  return out;
}

bool run_cache_worker(bool use_dxil, UINT seed) {
  RuntimeCompiler cc;
  if (!cc.init(use_dxil)) return false;
  std::string vs = cc.compile(kCacheHlsl, "vs", "vs");
  std::string ps = cc.compile(kCacheHlsl, "ps", "ps");
  std::string cs = cc.compile(kCacheHlsl, "cs", "cs");
  if (vs.empty() || ps.empty() || cs.empty()) return false;

  ComPtr<ID3D12Device> dev;
  INT_CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));
  D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> q;
  INT_CHECK(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)));

  D3D12_ROOT_PARAMETER rps[2] = {{D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}, {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  rps[0].Constants = {0, 0, 1};
  rps[1].Descriptor = {0, 0};
  auto rs = make_rs(dev.Get(), {2, rps});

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
  D3D12_COMPUTE_PIPELINE_STATE_DESC cd{rs.Get(), bc(cs)};

  ComPtr<ID3D12PipelineState> gp, cp;
  INT_CHECK(dev->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&gp)));
  INT_CHECK(dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&cp)));

  auto rt = make_tex2d(dev.Get(), 8, 8, DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_STATE_RENDER_TARGET,
                       D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  auto uav = make_buffer(dev.Get(), D3D12_HEAP_TYPE_DEFAULT, 64, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto rb_uav = make_buffer(dev.Get(), D3D12_HEAP_TYPE_READBACK, 64, D3D12_RESOURCE_STATE_COPY_DEST);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
  UINT64 fb = 0;
  auto rtd = res_desc(rt.Get());
  dev->GetCopyableFootprints(&rtd, 0, 1, 0, &fp, nullptr, nullptr, &fb);
  auto rb_rt = make_buffer(dev.Get(), D3D12_HEAP_TYPE_READBACK, fb, D3D12_RESOURCE_STATE_COPY_DEST);

  ComPtr<ID3D12DescriptorHeap> rtv_h;
  D3D12_DESCRIPTOR_HEAP_DESC rh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  INT_CHECK(dev->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&rtv_h)));
  auto rtv = cpu_start(rtv_h.Get());
  dev->CreateRenderTargetView(rt.Get(), nullptr, rtv);

  ComPtr<ID3D12CommandAllocator> alloc;
  ComPtr<ID3D12GraphicsCommandList> cl;
  INT_CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
  INT_CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), gp.Get(), IID_PPV_ARGS(&cl)));
  D3D12_VIEWPORT vp{0, 0, 8, 8, 0, 1};
  D3D12_RECT sc{0, 0, 8, 8};
  cl->RSSetViewports(1, &vp);
  cl->RSSetScissorRects(1, &sc);
  cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  cl->SetGraphicsRootSignature(rs.Get());
  cl->SetGraphicsRoot32BitConstant(0, seed, 0);
  cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  cl->DrawInstanced(3, 1, 0, 0);

  cl->SetComputeRootSignature(rs.Get());
  cl->SetPipelineState(cp.Get());
  cl->SetComputeRoot32BitConstant(0, seed, 0);
  cl->SetComputeRootUnorderedAccessView(1, uav->GetGPUVirtualAddress());
  cl->Dispatch(1, 1, 1);

  transition(cl.Get(), rt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  transition(cl.Get(), uav.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION sl{rt.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  D3D12_TEXTURE_COPY_LOCATION dl{rb_rt.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  dl.PlacedFootprint = fp;
  cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
  cl->CopyResource(rb_uav.Get(), uav.Get());
  INT_CHECK(submit_sync(dev.Get(), q.Get(), cl.Get()));

  uint8_t *rp = nullptr;
  UINT *up = nullptr;
  INT_CHECK(rb_rt->Map(0, nullptr, reinterpret_cast<void **>(&rp)));
  INT_CHECK(rb_uav->Map(0, nullptr, reinterpret_cast<void **>(&up)));
  bool ok = true;
  for (UINT y = 0; y < 8 && ok; y++)
    for (UINT x = 0; x < 8 && ok; x++) {
      UINT got = reinterpret_cast<const UINT *>(rp + y * fp.Footprint.RowPitch)[x];
      UINT want = seed ^ ((x << 8) | y) ^ 0x5a3c0000u;
      if (got != want) ok = false;
    }
  for (UINT i = 0; i < 16 && ok; i++) {
    UINT want = (seed + i * 17u) ^ 0x13572468u;
    if (up[i] != want) ok = false;
  }
  rb_rt->Unmap(0, nullptr);
  rb_uav->Unmap(0, nullptr);
  return ok;
}

bool test_shadercache_and_archive(const char *mode) {
  section("disk_shader_cache_and_archive (d3d12_shadercache + d3d12_archive_*)");
  char env_cache[MAX_PATH] = {};
  DWORD env_n = GetEnvironmentVariableA("D3D12MTL_CACHE_DIR", env_cache, sizeof(env_cache));
  std::string tmp_win, tmp_unix;
  bool owned_dir = false;
  if (env_n > 0 && env_n < sizeof(env_cache)) {
    tmp_unix = env_cache;
    tmp_win = "Z:" + tmp_unix;
    for (char &ch : tmp_win) if (ch == '/') ch = '\\';
  } else {
    tmp_win = make_temp_dir("d3d12mtl_sc");
    if (!expect(!tmp_win.empty(), "created temp cache dir")) return false;
    tmp_unix = to_unix_path(tmp_win);
    if (!expect(!tmp_unix.empty(), "converted cache dir to unix path")) return false;
    owned_dir = true;
  }

  std::string out1, out2, out3;
  std::vector<std::pair<std::string, std::string>> child_env;
  if (owned_dir) child_env.push_back({"D3D12MTL_CACHE_DIR", tmp_unix});
  child_env.push_back({"D3D12MTL_LOG", "1"});

  int rc1 = run_self_child(std::string(mode) + " --cache-worker 1234", child_env, &out1);
  expect(rc1 == 0, "cold cache child exited %d", rc1);

  std::filesystem::path msc_dir = std::filesystem::path(tmp_win) / "msc";
  size_t bin_count = 0;
  if (std::filesystem::exists(msc_dir)) {
    for (const auto &ent : std::filesystem::directory_iterator(msc_dir)) {
      if (ent.is_regular_file() && ent.path().extension() == ".bin") bin_count++;
    }
  }
  expect(bin_count >= 3, "disk shader cache created %zu .bin entries (want >= 3)", bin_count);

  int rc2 = run_self_child(std::string(mode) + " --cache-worker 5678", child_env, &out2);
  expect(rc2 == 0, "warm cache child exited %d", rc2);

  if (std::filesystem::exists(msc_dir)) {
    for (const auto &ent : std::filesystem::directory_iterator(msc_dir)) {
      if (ent.is_regular_file() && ent.path().extension() == ".bin") {
        std::ofstream f(ent.path(), std::ios::binary | std::ios::trunc);
        const char junk[] = "CORRUPT_CACHE_PAYLOAD_1234567890";
        f.write(junk, sizeof(junk));
      }
    }
  }
  int rc3 = run_self_child(std::string(mode) + " --cache-worker 9999", child_env, &out3);
  expect(rc3 == 0, "corrupted cache recovery child exited %d", rc3);

  if (owned_dir) {
    std::error_code ec;
    std::filesystem::remove_all(tmp_win, ec);
  }
  return true;
}

bool test_pipeline_sharing_and_memory(ID3D12Device *dev, ID3D12CommandQueue *q, const RuntimeCompiler &cc) {
  section("pipeline_sharing_and_archive_memory (d3d12_pipeline_sharing + d3d12_archive_memory)");
  std::string vs = cc.compile(kCacheHlsl, "vs", "vs");
  std::string ps = cc.compile(kCacheHlsl, "ps", "ps");
  if (!expect(!vs.empty() && !ps.empty(), "sharing shaders compiled")) return false;

  D3D12_ROOT_PARAMETER rp{D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS};
  rp.Constants = {0, 0, 1};
  auto rs = make_rs(dev, {1, &rp});

  auto make_gd = [&](D3D12_COMPARISON_FUNC dfunc, INT bias) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC gd{};
    gd.pRootSignature = rs.Get();
    gd.VS = bc(vs);
    gd.PS = bc(ps);
    gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    gd.SampleMask = ~0u;
    gd.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    gd.RasterizerState.DepthBias = bias;
    gd.DepthStencilState.DepthEnable = TRUE;
    gd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    gd.DepthStencilState.DepthFunc = dfunc;
    gd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    gd.NumRenderTargets = 1;
    gd.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
    gd.SampleDesc = {1, 0};
    return gd;
  };

  ComPtr<ID3D12PipelineState> p_less, p_greater;
  auto gd_less = make_gd(D3D12_COMPARISON_FUNC_LESS, 0);
  auto gd_greater = make_gd(D3D12_COMPARISON_FUNC_GREATER, 0);
  INT_CHECK(dev->CreateGraphicsPipelineState(&gd_less, IID_PPV_ARGS(&p_less)));
  INT_CHECK(dev->CreateGraphicsPipelineState(&gd_greater, IID_PPV_ARGS(&p_greater)));

  int64_t ws_before = working_set_bytes();
  for (int batch = 0; batch < 2; batch++) {
    std::vector<ComPtr<ID3D12PipelineState>> shared_psos(24);
    for (int i = 0; i < 24; i++) {
      auto gd = make_gd(D3D12_COMPARISON_FUNC_LESS, batch * 100 + i + 1);
      INT_CHECK(dev->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&shared_psos[i])));
    }
    shared_psos.clear();
  }
  int64_t ws_grown = working_set_bytes() - ws_before;
  expect(ws_grown < 64ll * 1024ll * 1024ll, "48 created/released shared PSOs grew RSS by %lld KB (< 64 MB)",
         (long long)(ws_grown >> 10));

  auto rt = make_tex2d(dev, 4, 4, DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_STATE_RENDER_TARGET,
                       D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  auto ds = make_tex2d(dev, 4, 4, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                       D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
  UINT64 fb = 0;
  auto rtd = res_desc(rt.Get());
  dev->GetCopyableFootprints(&rtd, 0, 1, 0, &fp, nullptr, nullptr, &fb);
  auto rb = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, fb, D3D12_RESOURCE_STATE_COPY_DEST);

  ComPtr<ID3D12DescriptorHeap> rtv_h, dsv_h;
  D3D12_DESCRIPTOR_HEAP_DESC rh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1}, dh{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  INT_CHECK(dev->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&rtv_h)));
  INT_CHECK(dev->CreateDescriptorHeap(&dh, IID_PPV_ARGS(&dsv_h)));
  auto rtv = cpu_start(rtv_h.Get());
  auto dsv = cpu_start(dsv_h.Get());
  dev->CreateRenderTargetView(rt.Get(), nullptr, rtv);
  dev->CreateDepthStencilView(ds.Get(), nullptr, dsv);

  ComPtr<ID3D12CommandAllocator> alloc;
  ComPtr<ID3D12GraphicsCommandList> cl;
  INT_CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
  INT_CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl)));
  const float zero[4] = {};
  cl->ClearRenderTargetView(rtv, zero, 0, nullptr);
  cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.25f, 0, 0, nullptr);
  D3D12_VIEWPORT vp{0, 0, 4, 4, 0, 1};
  D3D12_RECT sc{0, 0, 4, 4};
  cl->RSSetViewports(1, &vp);
  cl->RSSetScissorRects(1, &sc);
  cl->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
  cl->SetGraphicsRootSignature(rs.Get());
  cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

  cl->SetPipelineState(p_less.Get());
  cl->SetGraphicsRoot32BitConstant(0, 111u, 0);
  cl->DrawInstanced(3, 1, 0, 0);

  cl->SetPipelineState(p_greater.Get());
  cl->SetGraphicsRoot32BitConstant(0, 222u, 0);
  cl->DrawInstanced(3, 1, 0, 0);

  transition(cl.Get(), rt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION sl{rt.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  D3D12_TEXTURE_COPY_LOCATION dl{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  dl.PlacedFootprint = fp;
  cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
  INT_CHECK(submit_sync(dev, q, cl.Get()));

  UINT *p = nullptr;
  INT_CHECK(rb->Map(0, nullptr, reinterpret_cast<void **>(&p)));
  UINT want = 222u ^ 0x5a3c0000u;
  expect(p[0] == want, "distinct depth PSO pixel got 0x%x want 0x%x", p[0], want);
  rb->Unmap(0, nullptr);
  return true;
}

}

int main(int argc, char **argv) {
  const char *mode = (argc > 1) ? argv[1] : "dxil";
  const bool use_dxil = strcmp(mode, "dxbc") != 0;
  if (argc > 3 && strcmp(argv[2], "--cache-worker") == 0) {
    return run_cache_worker(use_dxil, (UINT)strtoul(argv[3], nullptr, 10)) ? 0 : 1;
  }
  RuntimeCompiler cc;
  if (!cc.init(use_dxil)) {
    printf("skipped: shader compiler for %s unavailable\n", mode);
    return 77;
  }
  test_shadercache_and_archive(mode);

  ComPtr<ID3D12Device> dev;
  if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) return 1;
  D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> q;
  if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) return 1;
  test_pipeline_sharing_and_memory(dev.Get(), q.Get(), cc);
  return finish_suite(use_dxil ? "int_cache_archive[dxil]" : "int_cache_archive[dxbc]");
}
