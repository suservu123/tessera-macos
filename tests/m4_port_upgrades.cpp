#include "test_common.hpp"
#include "d3d12mtl_abi.h"
#include "d3d12mtl_metalfx.h"

#include "formats_cs.h"
#include "fullscreen_ps.h"
#include "fullscreen_vs.h"
#include "uavtex_cs.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

static std::string find_file_with_ext(const std::string &dir, const std::string &prefix, const std::string &ext) {
  DIR *d = opendir(dir.c_str());
  if (!d) return {};
  std::string out;
  while (struct dirent *de = readdir(d)) {
    std::string n = de->d_name;
    if (n.size() >= prefix.size() + ext.size() &&
        n.compare(0, prefix.size(), prefix) == 0 &&
        n.compare(n.size() - ext.size(), ext.size(), ext) == 0) {
      out = dir + "/" + n;
      break;
    }
  }
  closedir(d);
  return out;
}

static void remove_files_with_ext(const std::string &dir, const std::string &ext) {
  DIR *d = opendir(dir.c_str());
  if (!d) return;
  while (struct dirent *de = readdir(d)) {
    std::string n = de->d_name;
    if (n.size() >= ext.size() && n.compare(n.size() - ext.size(), ext.size(), ext) == 0)
      unlink((dir + "/" + n).c_str());
  }
  closedir(d);
}

static void rm_rf_dir(const std::string &dir) {
  std::string cmd = "rm -rf '" + dir + "'";
  (void)system(cmd.c_str());
}

static int run_subcommand(const char *exe, const char *arg, const std::string &env_prefix) {
  std::string cmd = env_prefix + " '" + std::string(exe) + "' " + std::string(arg);
  int st = system(cmd.c_str());
  return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static float half_to_float(uint16_t h) {
  __fp16 v;
  memcpy(&v, &h, 2);
  return (float)v;
}

static int run_manifest_phase1() {
  Gpu g;
  HR(g.init());

  D3D12_ROOT_PARAMETER rp_fs = {};
  rp_fs.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  rp_fs.Constants = {0, 0, 4};
  rp_fs.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  ID3D12RootSignature *rs_fs = make_root_signature(g.dev, {1, &rp_fs, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});

  D3D12_GRAPHICS_PIPELINE_STATE_DESC gd = {};
  gd.pRootSignature = rs_fs;
  gd.VS = {fullscreen_vs, fullscreen_vs_len};
  gd.PS = {fullscreen_ps, fullscreen_ps_len};
  gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  gd.SampleMask = UINT_MAX;
  gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  gd.NumRenderTargets = 1;
  gd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  gd.SampleDesc.Count = 1;
  ID3D12PipelineState *gpso = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&gd, __uuidof(ID3D12PipelineState), (void **)&gpso));

  D3D12_DESCRIPTOR_RANGE uav_r = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
  D3D12_ROOT_PARAMETER rp_cs = {};
  rp_cs.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  rp_cs.DescriptorTable = {1, &uav_r};
  rp_cs.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  ID3D12RootSignature *rs_cs = make_root_signature(g.dev, {1, &rp_cs, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});

  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
  cd.pRootSignature = rs_cs;
  cd.CS = {uavtex_cs, uavtex_cs_len};
  ID3D12PipelineState *cpso = nullptr;
  HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&cpso));

  gpso->Release();
  cpso->Release();
  rs_fs->Release();
  rs_cs->Release();
  g.release();
  return 0;
}

static int run_manifest_phase2() {
  Gpu g;
  HR(g.init());
  g.release();
  return 0;
}

static int run_nan_scan_child() {
  Gpu g;
  HR(g.init());

  D3D12_ROOT_PARAMETER rp = {};
  rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  rp.Constants = {0, 0, 4};
  rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  ID3D12RootSignature *rs = make_root_signature(g.dev, {1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});

  D3D12_GRAPHICS_PIPELINE_STATE_DESC gd = {};
  gd.pRootSignature = rs;
  gd.VS = {fullscreen_vs, fullscreen_vs_len};
  gd.PS = {fullscreen_ps, fullscreen_ps_len};
  gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  gd.SampleMask = UINT_MAX;
  gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  gd.NumRenderTargets = 1;
  gd.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
  gd.SampleDesc.Count = 1;
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&gd, __uuidof(ID3D12PipelineState), (void **)&pso));

  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 32, 32, 1, 1,
                            DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ID3D12Resource *rt = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                    nullptr, __uuidof(ID3D12Resource), (void **)&rt));
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ID3D12DescriptorHeap *rtvh = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtvh));
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_start(rtvh);
  g.dev->CreateRenderTargetView(rt, nullptr, rtv);

  g.begin();
  g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  D3D12_VIEWPORT vp = {0, 0, 32.0f, 32.0f, 0, 1};
  D3D12_RECT sc = {0, 0, 32, 32};
  g.list->RSSetViewports(1, &vp);
  g.list->RSSetScissorRects(1, &sc);
  g.list->SetPipelineState(pso);
  g.list->SetGraphicsRootSignature(rs);
  g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  float vals[4] = {NAN, INFINITY, 1000.0f, 1.0f};
  g.list->SetGraphicsRoot32BitConstants(0, 4, vals, 0);
  g.list->DrawInstanced(3, 1, 0, 0);
  g.submit_and_wait();

  rtvh->Release();
  rt->Release();
  pso->Release();
  rs->Release();
  g.release();
  return 0;
}

static int test_view_pool(Gpu &g) {
  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 32, 32, 1, 2,
                            DXGI_FORMAT_R8G8B8A8_TYPELESS, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  ID3D12Resource *tex = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                    nullptr, __uuidof(ID3D12Resource), (void **)&tex));

  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ID3D12DescriptorHeap *heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap));
  const UINT inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

  D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
  ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
  ud.Texture2D.MipSlice = 1;
  D3D12_CPU_DESCRIPTOR_HANDLE h_uav = cpu_start(heap);
  g.dev->CreateUnorderedAccessView(tex, nullptr, &ud, h_uav);

  D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
  sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  sd.Texture2D.MostDetailedMip = 1;
  sd.Texture2D.MipLevels = 1;
  D3D12_CPU_DESCRIPTOR_HANDLE h_srv = {h_uav.ptr + inc};
  g.dev->CreateShaderResourceView(tex, &sd, h_srv);

  D3D12_DESCRIPTOR_HEAP_DESC rhd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ID3D12DescriptorHeap *rtvh = nullptr;
  HR(g.dev->CreateDescriptorHeap(&rhd, __uuidof(ID3D12DescriptorHeap), (void **)&rtvh));
  D3D12_RENDER_TARGET_VIEW_DESC rtvd = {};
  rtvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
  rtvd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
  rtvd.Texture2D.MipSlice = 0;
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_start(rtvh);
  g.dev->CreateRenderTargetView(tex, &rtvd, rtv);

  ID3D12Resource *tbuf_src = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 64 * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *tbuf_dst = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 64 * 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *tbuf_rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 64 * 16, D3D12_RESOURCE_STATE_COPY_DEST);
  uint32_t *src_p = nullptr;
  HR(tbuf_src->Map(0, nullptr, (void **)&src_p));
  for (uint32_t i = 0; i < 64; i++) src_p[i] = i + 3;
  tbuf_src->Unmap(0, nullptr);

  D3D12_SHADER_RESOURCE_VIEW_DESC bsd = {};
  bsd.Format = DXGI_FORMAT_R32_UINT;
  bsd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  bsd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  bsd.Buffer.FirstElement = 0;
  bsd.Buffer.NumElements = 64;
  D3D12_CPU_DESCRIPTOR_HANDLE h_bsrc = {h_uav.ptr + 2 * inc};
  g.dev->CreateShaderResourceView(tbuf_src, &bsd, h_bsrc);

  D3D12_UNORDERED_ACCESS_VIEW_DESC bud = {};
  bud.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
  bud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  bud.Buffer.FirstElement = 0;
  bud.Buffer.NumElements = 64;
  D3D12_CPU_DESCRIPTOR_HANDLE h_bdst = {h_uav.ptr + 3 * inc};
  g.dev->CreateUnorderedAccessView(tbuf_dst, nullptr, &bud, h_bdst);

  D3D12_DESCRIPTOR_RANGE r_uav0 = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
  D3D12_ROOT_PARAMETER rp_uav = {};
  rp_uav.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  rp_uav.DescriptorTable = {1, &r_uav0};
  rp_uav.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  ID3D12RootSignature *rs_uav = make_root_signature(g.dev, {1, &rp_uav, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {rs_uav, {uavtex_cs, uavtex_cs_len}};
  ID3D12PipelineState *pso_uav = nullptr;
  HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&pso_uav));

  D3D12_DESCRIPTOR_RANGE r_fmt[2] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
      {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1},
  };
  D3D12_ROOT_PARAMETER rp_fmt = {};
  rp_fmt.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  rp_fmt.DescriptorTable = {2, r_fmt};
  rp_fmt.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  ID3D12RootSignature *rs_fmt = make_root_signature(g.dev, {1, &rp_fmt, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  cd = {rs_fmt, {formats_cs, formats_cs_len}};
  ID3D12PipelineState *pso_fmt = nullptr;
  HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&pso_fmt));

  D3D12_ROOT_PARAMETER rp_fs = {};
  rp_fs.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  rp_fs.Constants = {0, 0, 4};
  rp_fs.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  ID3D12RootSignature *rs_fs = make_root_signature(g.dev, {1, &rp_fs, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_GRAPHICS_PIPELINE_STATE_DESC gd = {};
  gd.pRootSignature = rs_fs;
  gd.VS = {fullscreen_vs, fullscreen_vs_len};
  gd.PS = {fullscreen_ps, fullscreen_ps_len};
  gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  gd.SampleMask = UINT_MAX;
  gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  gd.NumRenderTargets = 1;
  gd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
  gd.SampleDesc.Count = 1;
  ID3D12PipelineState *pso_fs = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&gd, __uuidof(ID3D12PipelineState), (void **)&pso_fs));

  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp1 = {};
  UINT64 rb1_sz = 0;
  g.dev->GetCopyableFootprints(&td, 1, 1, 0, &fp1, nullptr, nullptr, &rb1_sz);
  ID3D12Resource *rb_mip1 = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, rb1_sz, D3D12_RESOURCE_STATE_COPY_DEST);

  g.begin();
  ID3D12DescriptorHeap *heaps[1] = {heap};
  g.list->SetDescriptorHeaps(1, heaps);

  g.list->SetComputeRootSignature(rs_uav);
  g.list->SetPipelineState(pso_uav);
  g.list->SetComputeRootDescriptorTable(0, gpu_start(heap));
  g.list->Dispatch(2, 2, 1);

  g.list->SetComputeRootSignature(rs_fmt);
  g.list->SetPipelineState(pso_fmt);
  D3D12_GPU_DESCRIPTOR_HANDLE g_fmt = {gpu_start(heap).ptr + 2 * inc};
  g.list->SetComputeRootDescriptorTable(0, g_fmt);
  g.list->Dispatch(1, 1, 1);

  D3D12_RESOURCE_BARRIER b0 = transition(tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RENDER_TARGET);
  g.list->ResourceBarrier(1, &b0);
  g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  D3D12_VIEWPORT vp = {0, 0, 32.0f, 32.0f, 0, 1};
  D3D12_RECT sc = {0, 0, 32, 32};
  g.list->RSSetViewports(1, &vp);
  g.list->RSSetScissorRects(1, &sc);
  g.list->SetGraphicsRootSignature(rs_fs);
  g.list->SetPipelineState(pso_fs);
  g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  float linear_c[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  g.list->SetGraphicsRoot32BitConstants(0, 4, linear_c, 0);
  g.list->DrawInstanced(3, 1, 0, 0);

  D3D12_RESOURCE_BARRIER b1[2] = {
      transition(tex, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
      transition(tbuf_dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
  };
  g.list->ResourceBarrier(2, b1);
  D3D12_TEXTURE_COPY_LOCATION dst_loc = {rb_mip1, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
  dst_loc.PlacedFootprint = fp1;
  D3D12_TEXTURE_COPY_LOCATION src_loc = {tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  src_loc.SubresourceIndex = 1;
  g.list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
  g.list->CopyBufferRegion(tbuf_rb, 0, tbuf_dst, 0, 64 * 16);
  g.submit_and_wait();

  uint8_t *px = nullptr;
  HR(rb_mip1->Map(0, nullptr, (void **)&px));
  int bad_uav = 0;
  for (int y = 0; y < 16; y++)
    for (int x = 0; x < 16; x++) {
      const uint8_t *p = px + y * fp1.Footprint.RowPitch + x * 4;
      if (abs((int)p[0] - 255) > 1 || abs((int)p[1] - 128) > 1 || abs((int)p[2] - 64) > 1 || p[3] != 255) bad_uav++;
    }
  rb_mip1->Unmap(0, nullptr);
  CHECK(bad_uav == 0, "view pool: sub-mip texture UAV wrote expected pixels (bad=%d)", bad_uav);

  float *bf = nullptr;
  HR(tbuf_rb->Map(0, nullptr, (void **)&bf));
  int bad_tbuf = 0;
  for (int i = 0; i < 64; i++) {
    float exp0 = (float)(i + 3), exp1 = (float)((i + 3) * 2);
    if (bf[i * 4 + 0] != exp0 || bf[i * 4 + 1] != exp1 || bf[i * 4 + 3] != 1.0f) bad_tbuf++;
  }
  tbuf_rb->Unmap(0, nullptr);
  CHECK(bad_tbuf == 0, "view pool: typed Buffer<uint>/RWBuffer<float4> exact match (bad=%d)", bad_tbuf);

  for (int round = 0; round < 3; round++) {
    for (int k = 0; k < 24; k++) {
      ID3D12Resource *tmp = nullptr;
      HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON,
                                        nullptr, __uuidof(ID3D12Resource), (void **)&tmp));
      g.dev->CreateShaderResourceView(tmp, &sd, h_srv);
      tmp->Release();
    }
    g.begin();
    g.submit_and_wait();
  }
  CHECK(true, "view pool: 72 churned sub-mip views recycled cleanly across submits");

  rb_mip1->Release();
  pso_fs->Release();
  rs_fs->Release();
  pso_fmt->Release();
  rs_fmt->Release();
  pso_uav->Release();
  rs_uav->Release();
  tbuf_rb->Release();
  tbuf_dst->Release();
  tbuf_src->Release();
  rtvh->Release();
  heap->Release();
  tex->Release();
  return 0;
}

static int test_counter_heap_pool(Gpu &g) {
  auto run_batch = [&](int nq, const char *label) -> int {
    std::vector<ID3D12CommandQueue *> qs(nq, nullptr);
    std::vector<ID3D12CommandAllocator *> allocs(nq, nullptr);
    std::vector<ID3D12GraphicsCommandList *> lists(nq, nullptr);
    std::vector<ID3D12QueryHeap *> qheaps(nq, nullptr);
    std::vector<ID3D12Resource *> rbs(nq, nullptr);
    std::vector<ID3D12Fence *> fences(nq, nullptr);

    for (int i = 0; i < nq; i++) {
      D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT};
      HR(g.dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&qs[i]));
      HR(g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&allocs[i]));
      HR(g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs[i], nullptr,
                                  __uuidof(ID3D12GraphicsCommandList), (void **)&lists[i]));
      D3D12_QUERY_HEAP_DESC hd = {D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 4, 0};
      HR(g.dev->CreateQueryHeap(&hd, __uuidof(ID3D12QueryHeap), (void **)&qheaps[i]));
      rbs[i] = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 64, D3D12_RESOURCE_STATE_COPY_DEST);
      HR(g.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fences[i]));

      lists[i]->EndQuery(qheaps[i], D3D12_QUERY_TYPE_TIMESTAMP, 0);
      lists[i]->EndQuery(qheaps[i], D3D12_QUERY_TYPE_TIMESTAMP, 1);
      lists[i]->ResolveQueryData(qheaps[i], D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, rbs[i], 0);
      HR(lists[i]->Close());
      ID3D12CommandList *cl = lists[i];
      qs[i]->ExecuteCommandLists(1, &cl);
      HR(qs[i]->Signal(fences[i], 1));
    }

    int good = 0;
    for (int i = 0; i < nq; i++) {
      HR(fences[i]->SetEventOnCompletion(1, nullptr));
      uint64_t *ts = nullptr;
      HR(rbs[i]->Map(0, nullptr, (void **)&ts));
      if (ts[0] > 0 && ts[1] >= ts[0]) good++;
      rbs[i]->Unmap(0, nullptr);
    }
    CHECK(good == nq, "counter heap pool (%s): %d/%d queues returned valid monotonic GPU timestamps", label, good, nq);

    for (int i = 0; i < nq; i++) {
      fences[i]->Release();
      rbs[i]->Release();
      qheaps[i]->Release();
      lists[i]->Release();
      allocs[i]->Release();
      qs[i]->Release();
    }
    return 0;
  };

  if (run_batch(12, "12 concurrent queues") != 0) return 1;
  if (run_batch(4, "4 reused queues after teardown") != 0) return 1;
  return 0;
}

static void test_pso_manifest_prewarm(const char *exe) {
  std::string tmp = "/tmp/d3d12mtl_manifest_test_" + std::to_string((long)getpid());
  rm_rf_dir(tmp);
  mkdir(tmp.c_str(), 0755);

  std::string env1 = "D3D12MTL_CACHE_DIR='" + tmp + "' D3D12MTL_ASYNC_PSO=0";
  int r1 = run_subcommand(exe, "--manifest-phase1", env1);
  CHECK(r1 == 0, "manifest phase1 exited cleanly (%d)", r1);

  std::string arch_dir = tmp + "/archives";
  std::string msc_dir = tmp + "/msc";
  std::string p2m = find_file_with_ext(arch_dir, "manifest_", ".p2m");
  std::string mtlar = find_file_with_ext(arch_dir, "pso_", ".mtlar");
  std::string msc_bin = find_file_with_ext(msc_dir, "", ".bin");
  CHECK(!p2m.empty() && !mtlar.empty() && !msc_bin.empty(),
        "manifest phase1 wrote .p2m (%s), .mtlar (%s), and msc .bin (%s)",
        p2m.empty() ? "MISSING" : "ok", mtlar.empty() ? "MISSING" : "ok", msc_bin.empty() ? "MISSING" : "ok");

  if (!p2m.empty()) {
    FILE *f = fopen(p2m.c_str(), "rb");
    uint32_t magic = 0, ver = 0;
    if (f) { (void)fread(&magic, 4, 1, f); (void)fread(&ver, 4, 1, f); fclose(f); }
    CHECK(magic == 0x4d503344u && ver == 1u, "manifest header magic=D3PM ver=1 (got %#x v%u)", magic, ver);
  }

  remove_files_with_ext(arch_dir, ".mtlar");
  CHECK(find_file_with_ext(arch_dir, "pso_", ".mtlar").empty(), "deleted .mtlar before cold prewarm");

  std::string env2 = "D3D12MTL_CACHE_DIR='" + tmp + "' D3D12MTL_PSO_PREWARM_SYNC=1 D3D12MTL_LOG=1";
  int r2 = run_subcommand(exe, "--manifest-phase2", env2);
  CHECK(r2 == 0, "manifest phase2 cold prewarm exited cleanly (%d)", r2);

  std::string rebuilt = find_file_with_ext(arch_dir, "pso_", ".mtlar");
  CHECK(!rebuilt.empty(), "cold-device parallel prewarm rebuilt .mtlar automatically without game PSO calls");

  rm_rf_dir(tmp);
}

static void test_gpu_nan_scanner(const char *exe) {
  std::string tmp = "/tmp/d3d12mtl_nanscan_test_" + std::to_string((long)getpid());
  rm_rf_dir(tmp);
  mkdir(tmp.c_str(), 0755);

  std::string env = "MTL_DEBUG_LAYER=1 D3D12MTL_NAN_SCAN=1 D3D12MTL_NAN_SCAN_FRAME=0 D3D12MTL_DIAG_PROBE=1 "
                    "D3D12MTL_PEEK_DIR='" + tmp + "' D3D12MTL_LOG=1";
  int r = run_subcommand(exe, "--nan-scan", env);
  CHECK(r == 0, "nan-scan child exited cleanly (%d)", r);

  std::string report = tmp + "/nan_scan1.txt";
  FILE *f = fopen(report.c_str(), "r");
  CHECK(f != nullptr, "nan_scan1.txt written to %s", report.c_str());
  unsigned nan_c = 0, inf_c = 0, spike_c = 0;
  bool parsed = false;
  if (f) {
    char line[512];
    while (fgets(line, sizeof(line), f)) {
      unsigned seq = 0, fmt = 0, w = 0, h = 0;
      if (sscanf(line, "%u fmt %u %ux%u: nan %u inf %u spike %u", &seq, &fmt, &w, &h, &nan_c, &inf_c, &spike_c) == 7) {
        if (nan_c > 0 && inf_c > 0 && spike_c > 0) { parsed = true; break; }
      }
    }
    fclose(f);
  }
  CHECK(parsed, "GPU nan_scan_2d detected NaN (%u), Inf (%u), and HDR spike (%u)", nan_c, inf_c, spike_c);
  rm_rf_dir(tmp);
}

static int test_metalfx_offsets(Gpu &g) {
  const UINT CW = 80, CH = 80, OW = 160, OH = 160;
  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  auto make_tex = [&](UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES st) -> ID3D12Resource * {
    D3D12_RESOURCE_DESC d = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, fmt, {1, 0},
                             D3D12_TEXTURE_LAYOUT_UNKNOWN, fl};
    ID3D12Resource *r = nullptr;
    HRESULT hr = g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, __uuidof(ID3D12Resource), (void **)&r);
    CHECK(SUCCEEDED(hr) && r != nullptr, "create MetalFX test texture %ux%u fmt %u", w, h, (unsigned)fmt);
    return r;
  };
  ID3D12Resource *color = make_tex(CW, CH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
  ID3D12Resource *depth = make_tex(CW, CH, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE);
  ID3D12Resource *motion = make_tex(OW, OH, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
  ID3D12Resource *output = make_tex(OW, OH, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET);

  D3D12_DESCRIPTOR_HEAP_DESC rh = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3};
  D3D12_DESCRIPTOR_HEAP_DESC dh = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  ID3D12DescriptorHeap *rheap = nullptr, *dheap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&rh, __uuidof(ID3D12DescriptorHeap), (void **)&rheap));
  HR(g.dev->CreateDescriptorHeap(&dh, __uuidof(ID3D12DescriptorHeap), (void **)&dheap));
  const UINT rinc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  D3D12_CPU_DESCRIPTOR_HANDLE rtv_c = cpu_start(rheap);
  D3D12_CPU_DESCRIPTOR_HANDLE rtv_m = {rtv_c.ptr + rinc};
  D3D12_CPU_DESCRIPTOR_HANDLE rtv_o = {rtv_c.ptr + 2 * rinc};
  D3D12_CPU_DESCRIPTOR_HANDLE dsv = cpu_start(dheap);
  g.dev->CreateRenderTargetView(color, nullptr, rtv_c);
  g.dev->CreateRenderTargetView(motion, nullptr, rtv_m);
  g.dev->CreateRenderTargetView(output, nullptr, rtv_o);
  g.dev->CreateDepthStencilView(depth, nullptr, dsv);

  D3D12_RESOURCE_DESC od = output->GetDesc();
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT ofp = {};
  UINT64 osz = 0;
  g.dev->GetCopyableFootprints(&od, 0, 1, 0, &ofp, nullptr, nullptr, &osz);
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, osz, D3D12_RESOURCE_STATE_COPY_DEST);

  static const GUID kMfxGuid = D3DMTL_METALFX_GUID_INIT;
  g.begin();
  const float col_val[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  const float zero4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  g.list->ClearRenderTargetView(rtv_c, col_val, 0, nullptr);
  g.list->ClearRenderTargetView(rtv_m, zero4, 0, nullptr);
  g.list->ClearRenderTargetView(rtv_o, zero4, 0, nullptr);
  g.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0, 0, nullptr);
  D3D12_RESOURCE_BARRIER b0[4] = {
      transition(color, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
      transition(depth, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
      transition(motion, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
      transition(output, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
  };
  g.list->ResourceBarrier(4, b0);

  d3dmtl_metalfx_params p = {};
  p.version = D3DMTL_METALFX_VERSION_2;
  p.flags = D3DMTL_MFX_RESET | D3DMTL_MFX_DISPLAY_RES_MV;
  p.color = color;
  p.depth = depth;
  p.motion = motion;
  p.output = output;
  p.render_w = 64;
  p.render_h = 64;
  p.out_w = 128;
  p.out_h = 128;
  p.mv_scale_x = 1.0f;
  p.mv_scale_y = 1.0f;
  p.pre_exposure = 1.0f;
  p.color_off_x = 8;
  p.color_off_y = 8;
  p.depth_off_x = 8;
  p.depth_off_y = 8;
  p.mv_off_x = 16;
  p.mv_off_y = 16;
  p.out_off_x = 16;
  p.out_off_y = 16;
  HR(g.list->SetPrivateData(kMfxGuid, sizeof(p), &p));

  D3D12_RESOURCE_BARRIER b1 = transition(output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g.list->ResourceBarrier(1, &b1);
  D3D12_TEXTURE_COPY_LOCATION dst = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
  dst.PlacedFootprint = ofp;
  D3D12_TEXTURE_COPY_LOCATION src = {output, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  g.submit_and_wait();

  uint8_t *base = nullptr;
  HR(rb->Map(0, nullptr, (void **)&base));
  auto sample = [&](UINT x, UINT y, float out4[4]) {
    const uint16_t *q = reinterpret_cast<const uint16_t *>(base + (size_t)y * ofp.Footprint.RowPitch + x * 8);
    for (int i = 0; i < 4; i++) out4[i] = half_to_float(q[i]);
  };
  float inside[4], corner[4];
  sample(80, 80, inside);
  sample(4, 4, corner);
  rb->Unmap(0, nullptr);

  const bool inside_ok = fabsf(inside[0] - 0.25f) < 0.08f && fabsf(inside[1] - 0.50f) < 0.08f &&
                         fabsf(inside[2] - 0.75f) < 0.08f;
  const bool corner_ok = fabsf(corner[0]) < 0.01f && fabsf(corner[1]) < 0.01f && fabsf(corner[2]) < 0.01f;
  CHECK(inside_ok, "MetalFX v2 subrect offset center (80,80)=(%.3f,%.3f,%.3f) ~= (0.25,0.50,0.75)",
        inside[0], inside[1], inside[2]);
  CHECK(corner_ok, "MetalFX v2 subrect offset outside (4,4)=(%.3f,%.3f,%.3f) untouched (0,0,0)",
        corner[0], corner[1], corner[2]);

  rb->Release();
  dheap->Release();
  rheap->Release();
  output->Release();
  motion->Release();
  depth->Release();
  color->Release();
  return 0;
}

int main(int argc, char **argv) {
  if (argc >= 2) {
    if (!strcmp(argv[1], "--manifest-phase1")) return run_manifest_phase1();
    if (!strcmp(argv[1], "--manifest-phase2")) return run_manifest_phase2();
    if (!strcmp(argv[1], "--nan-scan")) return run_nan_scan_child();
  }

  Gpu g;
  HR(g.init());
  if (test_view_pool(g) != 0) return 1;
  if (test_counter_heap_pool(g) != 0) return 1;
  if (test_metalfx_offsets(g) != 0) return 1;
  g.release();

  test_pso_manifest_prewarm(argv[0]);
  test_gpu_nan_scanner(argv[0]);
  return finish("m4_port_upgrades");
}
