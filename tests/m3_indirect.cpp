#include "test_common.hpp"
#include "compute_cs.h"
#include "tilecount_cs.h"
#include "triangle_ps.h"
#include "triangle_vs.h"

#include <initializer_list>

static int byte_of(float f) { return (int)std::lround(f * 255.0f); }

int main() {
  const UINT W = 64, H = 64, N = 4096;
  Gpu g;
  HR(g.init());

  D3D12_ROOT_PARAMETER rp = {};
  rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  rp.Constants.Num32BitValues = 4;
  ID3D12RootSignature *groot = make_root_signature(g.dev, {1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
  pd.pRootSignature = groot;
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
  ID3D12PipelineState *gpso = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&gpso));

  D3D12_INDIRECT_ARGUMENT_DESC gargs[2] = {};
  gargs[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
  gargs[0].Constant = {0, 0, 4};
  gargs[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
  D3D12_COMMAND_SIGNATURE_DESC gsd = {32, 2, gargs, 0};
  ID3D12CommandSignature *gsig = nullptr;
  HR(g.dev->CreateCommandSignature(&gsd, groot, __uuidof(ID3D12CommandSignature), (void **)&gsig));
  CHECK(gsig != nullptr, "command signature {root constants, DRAW}");

  struct DrawCmd { float tint[4]; UINT vertices, instances, first_vertex, first_instance; };
  const DrawCmd cmds[3] = {{{1, 0, 0, 1}, 3, 1, 0, 0}, {{0, 1, 0, 1}, 3, 1, 0, 0}, {{0, 0, 1, 1}, 3, 1, 0, 0}};
  ID3D12Resource *argbuf = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 4096, D3D12_RESOURCE_STATE_GENERIC_READ);
  uint8_t *a = nullptr;
  HR(argbuf->Map(0, nullptr, (void **)&a));
  memcpy(a, cmds, sizeof(cmds));
  const UINT count2 = 2, count1 = 1;
  memcpy(a + 1024, &count2, 4);
  const UINT dispatch_args[3] = {N / 64, 1, 1};
  memcpy(a + 2048, dispatch_args, sizeof(dispatch_args));
  memcpy(a + 3072, &count1, 4);
  const uint32_t empty_dispatch[3] = {0, 1, 1};
  memcpy(a + 2560, empty_dispatch, sizeof(empty_dispatch));
  argbuf->Unmap(0, nullptr);

  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC td = {};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = W;
  td.Height = H;
  td.DepthOrArraySize = 1;
  td.MipLevels = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  ID3D12Resource *rt = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&rt));
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
  UINT64 total = 0;
  g.dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &total);
  ID3D12Resource *readback = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, total + N * 4, D3D12_RESOURCE_STATE_COPY_DEST);
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ID3D12DescriptorHeap *rtv_heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtv_heap));
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_start(rtv_heap);
  g.dev->CreateRenderTargetView(rt, nullptr, rtv);

  D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
  D3D12_ROOT_PARAMETER cp[3] = {};
  cp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  cp[0].Constants.Num32BitValues = 2;
  cp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  cp[1].DescriptorTable = {2, ranges};
  cp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  cp[2].Descriptor.ShaderRegister = 1;
  ID3D12RootSignature *croot = make_root_signature(g.dev, {3, cp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
  cd.pRootSignature = croot;
  cd.CS = {compute_cs, compute_cs_len};
  ID3D12PipelineState *cpso = nullptr;
  HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&cpso));
  D3D12_INDIRECT_ARGUMENT_DESC carg = {};
  carg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
  D3D12_COMMAND_SIGNATURE_DESC csd = {12, 1, &carg, 0};
  ID3D12CommandSignature *csig = nullptr;
  HR(g.dev->CreateCommandSignature(&csd, nullptr, __uuidof(ID3D12CommandSignature), (void **)&csig));
  ID3D12Resource *input = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, N * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *output = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *direct = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  uint32_t *in = nullptr;
  HR(input->Map(0, nullptr, (void **)&in));
  for (UINT i = 0; i < N; i++) in[i] = i;
  input->Unmap(0, nullptr);
  D3D12_DESCRIPTOR_HEAP_DESC shd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ID3D12DescriptorHeap *heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&shd, __uuidof(ID3D12DescriptorHeap), (void **)&heap));
  D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
  srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  srv.Buffer.NumElements = N;
  srv.Buffer.StructureByteStride = 4;
  D3D12_CPU_DESCRIPTOR_HANDLE h = cpu_start(heap);
  g.dev->CreateShaderResourceView(input, &srv, h);
  D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
  uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  uav.Buffer.NumElements = N;
  uav.Buffer.StructureByteStride = 4;
  h.ptr += g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  g.dev->CreateUnorderedAccessView(output, nullptr, &uav, h);

  g.begin();
  const float black[4] = {0, 0, 0, 1};
  g.list->ClearRenderTargetView(rtv, black, 0, nullptr);
  g.list->SetPipelineState(gpso);
  g.list->SetGraphicsRootSignature(groot);
  g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  D3D12_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
  g.list->RSSetViewports(1, &vp);
  g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  D3D12_RECT left = {0, 0, (LONG)W / 2, (LONG)H}, right = {(LONG)W / 2, 0, (LONG)W, (LONG)H};
  g.list->RSSetScissorRects(1, &left);
  g.list->ExecuteIndirect(gsig, 3, argbuf, 0, argbuf, 1024);
  g.list->RSSetScissorRects(1, &right);
  g.list->ExecuteIndirect(gsig, 3, argbuf, 0, nullptr, 0);

  g.list->SetPipelineState(cpso);
  g.list->SetComputeRootSignature(croot);
  g.list->SetDescriptorHeaps(1, &heap);

  const UINT k0[2] = {9, 9};
  g.list->SetComputeRoot32BitConstants(0, 2, k0, 0);
  g.list->SetComputeRootDescriptorTable(1, gpu_start(heap));
  g.list->SetComputeRootUnorderedAccessView(2, direct->GetGPUVirtualAddress());
  g.list->ExecuteIndirect(csig, 1, argbuf, 2560, nullptr, 0);
  const UINT k[2] = {3, 1};
  g.list->SetComputeRoot32BitConstants(0, 2, k, 0);
  g.list->ExecuteIndirect(csig, 1, argbuf, 2048, argbuf, 3072);

  D3D12_RESOURCE_BARRIER b[2] = {transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                 transition(output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE)};
  g.list->ResourceBarrier(2, b);
  D3D12_TEXTURE_COPY_LOCATION dst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
  dst.PlacedFootprint = fp;
  D3D12_TEXTURE_COPY_LOCATION src = {rt, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  g.list->CopyBufferRegion(readback, total, output, 0, N * 4);
  g.submit_and_wait();

  uint8_t *px = nullptr;
  HR(readback->Map(0, nullptr, (void **)&px));
  UINT badL = 0, badR = 0;
  for (UINT y = 0; y < H; y++)
    for (UINT x = 0; x < W; x++) {
      const float *want = x < W / 2 ? cmds[1].tint : cmds[2].tint;
      const uint8_t *p = px + y * fp.Footprint.RowPitch + x * 4;
      for (int c = 0; c < 4; c++)
        if (std::abs(p[c] - byte_of(want[c])) > 1) { (x < W / 2 ? badL : badR)++; break; }
    }
  const uint8_t *l = px + 20 * fp.Footprint.RowPitch + 4 * 4, *r = px + 20 * fp.Footprint.RowPitch + 60 * 4;
  CHECK(badL == 0, "draws with a count buffer (2 of 3): green %u,%u,%u (%u wrong)", l[0], l[1], l[2], badL);
  CHECK(badR == 0, "draws without a count buffer (3 of 3): blue %u,%u,%u (%u wrong)", r[0], r[1], r[2], badR);
  const uint32_t *out = reinterpret_cast<const uint32_t *>(px + total);
  UINT bad = 0;
  for (UINT i = 0; i < N; i++)
    if (out[i] != i * 3 + 1) bad++;
  CHECK(bad == 0, "indirect dispatch with a count buffer: output[i] = i*3+1 (out[10]=%u, %u wrong)", out[10], bad);
  readback->Unmap(0, nullptr);

  {
    D3D12_DESCRIPTOR_RANGE tr = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0};
    D3D12_ROOT_PARAMETER tp[2] = {};
    tp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    tp[0].Constants.Num32BitValues = 2;
    tp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    tp[1].DescriptorTable = {1, &tr};
    ID3D12RootSignature *troot = make_root_signature(g.dev, {2, tp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    D3D12_COMPUTE_PIPELINE_STATE_DESC tcd = {};
    tcd.pRootSignature = troot;
    tcd.CS = {tilecount_cs, tilecount_cs_len};
    ID3D12PipelineState *tpso = nullptr;
    HR(g.dev->CreateComputePipelineState(&tcd, __uuidof(ID3D12PipelineState), (void **)&tpso));
    ID3D12Resource *targs = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 24, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ID3D12Resource *tout = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 1024, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ID3D12Resource *trb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 2048, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_DESCRIPTOR_HEAP_DESC thd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ID3D12DescriptorHeap *theap = nullptr;
    HR(g.dev->CreateDescriptorHeap(&thd, __uuidof(ID3D12DescriptorHeap), (void **)&theap));
    D3D12_CPU_DESCRIPTOR_HANDLE th = cpu_start(theap);
    D3D12_UNORDERED_ACCESS_VIEW_DESC tu = {};
    tu.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    tu.Format = DXGI_FORMAT_R32_UINT;
    tu.Buffer.NumElements = 6;
    g.dev->CreateUnorderedAccessView(targs, nullptr, &tu, th);
    tu.Format = DXGI_FORMAT_UNKNOWN;
    tu.Buffer.NumElements = 256;
    tu.Buffer.StructureByteStride = 4;
    th.ptr += g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g.dev->CreateUnorderedAccessView(tout, nullptr, &tu, th);
    g.begin();
    g.list->SetDescriptorHeaps(1, &theap);
    g.list->SetPipelineState(tpso);
    g.list->SetComputeRootSignature(troot);
    g.list->SetComputeRootDescriptorTable(1, gpu_start(theap));
    D3D12_RESOURCE_BARRIER ub = {};
    ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    for (UINT mode = 0; mode < 2; mode++) {
      const UINT k2[2] = {mode, 0};
      g.list->SetComputeRoot32BitConstants(0, 2, k2, 0);
      g.list->Dispatch(mode ? 3 : 1, 1, 1);
      g.list->ResourceBarrier(1, &ub);
    }
    D3D12_RESOURCE_BARRIER ab = transition(targs, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    g.list->ResourceBarrier(1, &ab);
    const UINT ka[2] = {2, 0xa};
    g.list->SetComputeRoot32BitConstants(0, 2, ka, 0);
    g.list->ExecuteIndirect(csig, 1, targs, 0, nullptr, 0);
    g.list->ResourceBarrier(1, &ub);
    const UINT kb[2] = {2, 0xb};
    g.list->SetComputeRoot32BitConstants(0, 2, kb, 0);
    g.list->ExecuteIndirect(csig, 1, targs, 12, nullptr, 0);
    D3D12_RESOURCE_BARRIER cb2[2] = {transition(targs, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                     transition(tout, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE)};
    g.list->ResourceBarrier(2, cb2);
    g.list->CopyBufferRegion(trb, 0, targs, 0, 24);
    g.list->CopyBufferRegion(trb, 1024, tout, 0, 1024);
    g.submit_and_wait();
    uint8_t *m = nullptr;
    HR(trb->Map(0, nullptr, (void **)&m));
    const uint32_t *ta = reinterpret_cast<const uint32_t *>(m), *to = reinterpret_cast<const uint32_t *>(m + 1024);
    CHECK(ta[0] == 100 && ta[1] == 1 && ta[2] == 1 && ta[3] == 30 && ta[4] == 1 && ta[5] == 1,
          "tile counts by InterlockedAdd on a typed UAV of the argument buffer: {%u,%u,%u} {%u,%u,%u}, want {100,1,1} {30,1,1}",
          ta[0], ta[1], ta[2], ta[3], ta[4], ta[5]);
    UINT tbad = 0;
    for (UINT i = 0; i < 100; i++) tbad += to[i] != (i < 30 ? 0xbu : 0xau);
    CHECK(tbad == 0, "indirect dispatches over the counted tiles: out[0]=%x out[50]=%x (%u wrong)", to[0], to[50], tbad);
    trb->Unmap(0, nullptr);
    for (auto *o : {(IUnknown *)theap, (IUnknown *)trb, (IUnknown *)tout, (IUnknown *)targs, (IUnknown *)tpso, (IUnknown *)troot})
      o->Release();
  }

  for (auto *o : {(IUnknown *)heap, (IUnknown *)direct, (IUnknown *)output, (IUnknown *)input, (IUnknown *)csig,
                  (IUnknown *)cpso, (IUnknown *)croot, (IUnknown *)rtv_heap, (IUnknown *)readback, (IUnknown *)rt,
                  (IUnknown *)argbuf, (IUnknown *)gsig, (IUnknown *)gpso, (IUnknown *)groot})
    o->Release();
  CHECK(g.release() == 0, "device released");
  return finish("M3 indirect");
}
