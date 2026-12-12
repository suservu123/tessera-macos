// M4 Wave 1 optimization regression test (RE Engine / DMC5 patterns):
//   1. Cross-list hoist_ei_prepass (count_va != 0) + ei_prepare_batch_flat + targeted args cache:
//      List 1 draws into RT1 (leaving render pass open); List 2 binds same RT1 with no barrier/clear
//      and executes indirect draws with count_va != 0 (including mixed max_count=4,1,16 to trigger
//      1D flat batch dispatch). Both lists merge into one render pass and respect count_va.
//   2. Smart pending clear retention across unrelated Dispatch:
//      ClearRTV(RT2, green) -> unrelated compute Dispatch -> OMSetRenderTargets(RT2) -> half Draw(red).
//      Verifies clear folds cleanly across Dispatch without corrupting either buffer or RT2.
//   3. Barrier-triggered clear flush ordering safety (D3DMTL_BARRIER_CLEARED_TEX):
//      Pre-fill RT3 red -> ClearRTV(RT3, blue) -> ResourceBarrier(RT3: RT -> NON_PIXEL_SRV) ->
//      Dispatch(uavread_cs sampling RT3 into buffer). Verifies blue clear flushed BEFORE the barrier.
#include "test_common.hpp"
#include "compute_cs.h"
#include "triangle_ps.h"
#include "triangle_vs.h"
#include "uavread_cs.h"

int main() {
  const UINT W = 64, H = 64, N = 256;
  Gpu g;
  HR(g.init());

  // ---- graphics pipeline (4 root constants b0 = tint) ----
  D3D12_ROOT_PARAMETER grp = {};
  grp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  grp.Constants.Num32BitValues = 4;
  ID3D12RootSignature *groot = make_root_signature(g.dev, {1, &grp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd = {};
  gpd.pRootSignature = groot;
  gpd.VS = {triangle_vs, triangle_vs_len};
  gpd.PS = {triangle_ps, triangle_ps_len};
  gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  gpd.SampleMask = UINT_MAX;
  gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  gpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  gpd.RasterizerState.DepthClipEnable = TRUE;
  gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  gpd.NumRenderTargets = 1;
  gpd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  gpd.SampleDesc.Count = 1;
  ID3D12PipelineState *gpso = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&gpd, __uuidof(ID3D12PipelineState), (void **)&gpso));

  // Command signature {4 root constants, DRAW} + pure {DRAW} (tests both root-patch and zero-patch fast path)
  D3D12_INDIRECT_ARGUMENT_DESC gargs[2] = {};
  gargs[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
  gargs[0].Constant = {0, 0, 4};
  gargs[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
  D3D12_COMMAND_SIGNATURE_DESC gsd = {32, 2, gargs, 0};
  ID3D12CommandSignature *gsig = nullptr;
  HR(g.dev->CreateCommandSignature(&gsd, groot, __uuidof(ID3D12CommandSignature), (void **)&gsig));

  D3D12_INDIRECT_ARGUMENT_DESC pure_arg = {};
  pure_arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
  D3D12_COMMAND_SIGNATURE_DESC pure_sd = {16, 1, &pure_arg, 0};
  ID3D12CommandSignature *pure_sig = nullptr;
  HR(g.dev->CreateCommandSignature(&pure_sd, nullptr, __uuidof(ID3D12CommandSignature), (void **)&pure_sig));

  // ---- compute pipeline 1: compute_cs (unrelated dispatch) ----
  D3D12_DESCRIPTOR_RANGE cranges[2] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
      {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1},
  };
  D3D12_ROOT_PARAMETER cp[3] = {};
  cp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  cp[0].Constants.Num32BitValues = 2;
  cp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  cp[1].DescriptorTable = {2, cranges};
  cp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  cp[2].Descriptor.ShaderRegister = 1;
  ID3D12RootSignature *croot = make_root_signature(g.dev, {3, cp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_COMPUTE_PIPELINE_STATE_DESC cpd = {};
  cpd.pRootSignature = croot;
  cpd.CS = {compute_cs, compute_cs_len};
  ID3D12PipelineState *cpso = nullptr;
  HR(g.dev->CreateComputePipelineState(&cpd, __uuidof(ID3D12PipelineState), (void **)&cpso));

  // ---- compute pipeline 2: uavread_cs (reads RT3 Texture2D t0 -> RWStructuredBuffer<float4> u0) ----
  D3D12_ROOT_PARAMETER urp = {};
  urp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  urp.DescriptorTable = {2, cranges};
  ID3D12RootSignature *uroot = make_root_signature(g.dev, {1, &urp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_COMPUTE_PIPELINE_STATE_DESC upd = {};
  upd.pRootSignature = uroot;
  upd.CS = {uavread_cs, uavread_cs_len};
  ID3D12PipelineState *upso = nullptr;
  HR(g.dev->CreateComputePipelineState(&upd, __uuidof(ID3D12PipelineState), (void **)&upso));

  // ---- resources ----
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
  ID3D12Resource *rt1 = nullptr, *rt2 = nullptr, *rt3 = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&rt1));
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&rt2));
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&rt3));

  D3D12_DESCRIPTOR_HEAP_DESC rtv_hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3};
  ID3D12DescriptorHeap *rtv_heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&rtv_hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtv_heap));
  const UINT rtv_inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  D3D12_CPU_DESCRIPTOR_HANDLE rtv1 = cpu_start(rtv_heap);
  D3D12_CPU_DESCRIPTOR_HANDLE rtv2 = {rtv1.ptr + rtv_inc};
  D3D12_CPU_DESCRIPTOR_HANDLE rtv3 = {rtv2.ptr + rtv_inc};
  g.dev->CreateRenderTargetView(rt1, nullptr, rtv1);
  g.dev->CreateRenderTargetView(rt2, nullptr, rtv2);
  g.dev->CreateRenderTargetView(rt3, nullptr, rtv3);

  // Indirect args + count buffer (upload heap)
  struct DrawCmd { float tint[4]; UINT verts, inst, fv, fi; };
  struct PureDraw { UINT verts, inst, fv, fi; };
  ID3D12Resource *argbuf = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 4096, D3D12_RESOURCE_STATE_GENERIC_READ);
  uint8_t *ab = nullptr;
  HR(argbuf->Map(0, nullptr, (void **)&ab));
  const DrawCmd cmds_a[4] = {
      {{1, 0, 0, 1}, 3, 1, 0, 0},
      {{0, 1, 0, 1}, 3, 1, 0, 0},
      {{0, 0, 1, 1}, 3, 1, 0, 0},
      {{1, 1, 0, 1}, 3, 1, 0, 0},
  };
  memcpy(ab + 0, cmds_a, sizeof(cmds_a)); // offset 0: 4 commands, count=2 -> green
  DrawCmd cmds_b[16] = {};
  cmds_b[0] = {{0, 1, 1, 1}, 3, 1, 0, 0}; // cyan
  for (int i = 1; i < 16; i++) cmds_b[i] = {{1, 0, 1, 1}, 3, 1, 0, 0}; // magenta (must NOT run)
  memcpy(ab + 512, cmds_b, sizeof(cmds_b)); // offset 512: 16 commands, count=1 -> cyan
  const PureDraw pure_draw = {3, 1, 0, 0};
  memcpy(ab + 1536, &pure_draw, sizeof(pure_draw)); // offset 1536: 1 command, count=1 -> fast zero-patch path
  const UINT cnt2 = 2, cnt1 = 1;
  memcpy(ab + 2048, &cnt2, 4);
  memcpy(ab + 2052, &cnt1, 4);
  argbuf->Unmap(0, nullptr);

  ID3D12Resource *in_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, N * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
  uint32_t *ip = nullptr;
  HR(in_buf->Map(0, nullptr, (void **)&ip));
  for (UINT i = 0; i < N; i++) ip[i] = i + 1;
  in_buf->Unmap(0, nullptr);
  ID3D12Resource *out_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *dir_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *rt3_read_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 64 * 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

  D3D12_DESCRIPTOR_HEAP_DESC shd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ID3D12DescriptorHeap *sheap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&shd, __uuidof(ID3D12DescriptorHeap), (void **)&sheap));
  const UINT sinc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_CPU_DESCRIPTOR_HANDLE sch = cpu_start(sheap);

  D3D12_SHADER_RESOURCE_VIEW_DESC bsrv = {};
  bsrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  bsrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  bsrv.Buffer = {0, N, 4, D3D12_BUFFER_SRV_FLAG_NONE};
  g.dev->CreateShaderResourceView(in_buf, &bsrv, sch);

  D3D12_UNORDERED_ACCESS_VIEW_DESC buav = {};
  buav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  buav.Buffer = {0, N, 4, 0, D3D12_BUFFER_UAV_FLAG_NONE};
  sch.ptr += sinc;
  g.dev->CreateUnorderedAccessView(out_buf, nullptr, &buav, sch);

  D3D12_SHADER_RESOURCE_VIEW_DESC tsrv = {};
  tsrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  tsrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  tsrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  tsrv.Texture2D = {0, 1, 0, 0.0f};
  sch.ptr += sinc;
  g.dev->CreateShaderResourceView(rt3, &tsrv, sch);

  D3D12_UNORDERED_ACCESS_VIEW_DESC fuav = {};
  fuav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  fuav.Buffer = {0, 64, 16, 0, D3D12_BUFFER_UAV_FLAG_NONE};
  sch.ptr += sinc;
  g.dev->CreateUnorderedAccessView(rt3_read_buf, nullptr, &fuav, sch);

  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
  UINT64 tex_bytes = 0;
  g.dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &tex_bytes);
  const UINT64 off_rt1 = 0;
  const UINT64 off_rt2 = (tex_bytes + 511) & ~511ull;
  const UINT64 off_out = off_rt2 + ((tex_bytes + 511) & ~511ull);
  const UINT64 off_rt3 = off_out + N * 4;
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, off_rt3 + 64 * 16, D3D12_RESOURCE_STATE_COPY_DEST);

  // Second command allocator + list for cross-list render pass continuation
  ID3D12CommandAllocator *alloc2 = nullptr;
  ID3D12GraphicsCommandList *list2 = nullptr;
  HR(g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&alloc2));
  HR(g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc2, nullptr, __uuidof(ID3D12GraphicsCommandList),
                              (void **)&list2));
  HR(list2->Close());

  // Pre-fill RT3 red so Test 3 proves blue ClearRTV ran BEFORE the barrier + Dispatch.
  g.begin();
  const float red[4] = {1, 0, 0, 1};
  g.list->ClearRenderTargetView(rtv3, red, 0, nullptr);
  g.submit_and_wait();

  // ---- Test 1: Cross-list hoist_ei_prepass (count_va != 0) + flat 1D batch ----
  HR(g.alloc->Reset());
  HR(g.list->Reset(g.alloc, nullptr));
  HR(alloc2->Reset());
  HR(list2->Reset(alloc2, nullptr));

  const float black[4] = {0, 0, 0, 1};
  const D3D12_RECT sc = {0, 0, (LONG)W, (LONG)H};
  const D3D12_VIEWPORT vp_left = {0, 0, 16, (float)H, 0, 1};
  g.list->ClearRenderTargetView(rtv1, black, 0, nullptr);
  g.list->OMSetRenderTargets(1, &rtv1, FALSE, nullptr);
  g.list->SetGraphicsRootSignature(groot);
  g.list->SetPipelineState(gpso);
  g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  g.list->RSSetScissorRects(1, &sc);
  g.list->RSSetViewports(1, &vp_left);
  g.list->SetGraphicsRoot32BitConstants(0, 4, red, 0);
  g.list->DrawInstanced(3, 1, 0, 0); // [0..16) = red; leaves RT1 render pass OPEN
  HR(g.list->Close());

  // List 2 continues RT1 with NO barrier, NO clear, starting with ExecuteIndirect (count_va != 0)
  list2->OMSetRenderTargets(1, &rtv1, FALSE, nullptr);
  list2->SetGraphicsRootSignature(groot);
  list2->SetPipelineState(gpso);
  list2->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  list2->RSSetScissorRects(1, &sc);

  const D3D12_VIEWPORT vp_q2 = {16, 0, 16, (float)H, 0, 1};
  list2->RSSetViewports(1, &vp_q2);
  list2->ExecuteIndirect(gsig, 4, argbuf, 0, argbuf, 2048); // count=2 -> [16..32) = green

  const D3D12_VIEWPORT vp_q3 = {32, 0, 16, (float)H, 0, 1};
  const float yellow[4] = {1, 1, 0, 1};
  list2->RSSetViewports(1, &vp_q3);
  list2->SetGraphicsRoot32BitConstants(0, 4, yellow, 0);
  list2->ExecuteIndirect(pure_sig, 1, argbuf, 1536, argbuf, 2052); // count=1 zero-patch -> [32..48) = yellow

  const D3D12_VIEWPORT vp_q4 = {48, 0, 16, (float)H, 0, 1};
  list2->RSSetViewports(1, &vp_q4);
  list2->ExecuteIndirect(gsig, 16, argbuf, 512, argbuf, 2052); // count=1 (widest=16 -> flat 1D) -> [48..64) = cyan

  // ---- Test 2: Smart clear retention across unrelated Dispatch ----
  const float green[4] = {0, 1, 0, 1};
  list2->ClearRenderTargetView(rtv2, green, 0, nullptr);
  list2->SetDescriptorHeaps(1, &sheap);
  list2->SetComputeRootSignature(croot);
  list2->SetPipelineState(cpso);
  const UINT ck[2] = {5, 11};
  list2->SetComputeRoot32BitConstants(0, 2, ck, 0);
  list2->SetComputeRootDescriptorTable(1, gpu_start(sheap));
  list2->SetComputeRootUnorderedAccessView(2, dir_buf->GetGPUVirtualAddress());
  list2->Dispatch(N / 64, 1, 1);

  const D3D12_VIEWPORT vp_half = {0, 0, 32, (float)H, 0, 1};
  list2->OMSetRenderTargets(1, &rtv2, FALSE, nullptr);
  list2->SetGraphicsRootSignature(groot);
  list2->SetPipelineState(gpso);
  list2->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  list2->RSSetScissorRects(1, &sc);
  list2->RSSetViewports(1, &vp_half);
  list2->SetGraphicsRoot32BitConstants(0, 4, red, 0);
  list2->DrawInstanced(3, 1, 0, 0); // [0..32) = red, [32..64) = green (cleared before Dispatch!)

  // ---- Test 3: Barrier-triggered clear flush ordering safety ----
  const float blue[4] = {0, 0, 1, 1};
  list2->ClearRenderTargetView(rtv3, blue, 0, nullptr);
  D3D12_RESOURCE_BARRIER b_rt3 =
      transition(rt3, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  list2->ResourceBarrier(1, &b_rt3);
  list2->SetDescriptorHeaps(1, &sheap);
  list2->SetComputeRootSignature(uroot);
  list2->SetPipelineState(upso);
  D3D12_GPU_DESCRIPTOR_HANDLE ugh = {gpu_start(sheap).ptr + 2ull * sinc};
  list2->SetComputeRootDescriptorTable(0, ugh);
  list2->Dispatch(1, 1, 1);

  // ---- copy everything to readback ----
  D3D12_RESOURCE_BARRIER b_end[4] = {
      transition(rt1, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
      transition(rt2, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
      transition(out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
      transition(rt3_read_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
  };
  list2->ResourceBarrier(4, b_end);
  D3D12_TEXTURE_COPY_LOCATION src1 = {};
  src1.pResource = rt1;
  src1.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  D3D12_TEXTURE_COPY_LOCATION dst1 = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
  dst1.PlacedFootprint = fp;
  dst1.PlacedFootprint.Offset = off_rt1;
  list2->CopyTextureRegion(&dst1, 0, 0, 0, &src1, nullptr);

  D3D12_TEXTURE_COPY_LOCATION src2 = {};
  src2.pResource = rt2;
  src2.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  D3D12_TEXTURE_COPY_LOCATION dst2 = dst1;
  dst2.PlacedFootprint.Offset = off_rt2;
  list2->CopyTextureRegion(&dst2, 0, 0, 0, &src2, nullptr);

  list2->CopyBufferRegion(rb, off_out, out_buf, 0, N * 4);
  list2->CopyBufferRegion(rb, off_rt3, rt3_read_buf, 0, 64 * 16);
  HR(list2->Close());

  ID3D12CommandList *both[2] = {g.list, list2};
  g.queue->ExecuteCommandLists(2, both);
  g.flush();

  const uint8_t *p = nullptr;
  HR(rb->Map(0, nullptr, (void **)&p));
  auto px = [&](UINT64 base, UINT x, UINT y) { return p + base + (UINT64)y * fp.Footprint.RowPitch + (UINT64)x * 4; };

  const uint8_t *p1a = px(off_rt1, 8, 32);
  const uint8_t *p1b = px(off_rt1, 24, 32);
  const uint8_t *p1c = px(off_rt1, 40, 32);
  const uint8_t *p1d = px(off_rt1, 56, 32);
  CHECK(p1a[0] == 255 && p1a[1] == 0 && p1a[2] == 0, "Test1 L1 draw red: (%u,%u,%u)", p1a[0], p1a[1], p1a[2]);
  CHECK(p1b[0] == 0 && p1b[1] == 255 && p1b[2] == 0, "Test1 L2 EI count=2 green: (%u,%u,%u)", p1b[0], p1b[1], p1b[2]);
  CHECK(p1c[0] == 255 && p1c[1] == 255 && p1c[2] == 0, "Test1 L2 EI zero-patch yellow: (%u,%u,%u)", p1c[0], p1c[1], p1c[2]);
  CHECK(p1d[0] == 0 && p1d[1] == 255 && p1d[2] == 255, "Test1 L2 EI flat1D count=1 cyan: (%u,%u,%u)", p1d[0], p1d[1], p1d[2]);

  const uint8_t *p2l = px(off_rt2, 16, 32);
  const uint8_t *p2r = px(off_rt2, 48, 32);
  CHECK(p2l[0] == 255 && p2l[1] == 0 && p2l[2] == 0, "Test2 smart-clear left draw red: (%u,%u,%u)", p2l[0], p2l[1], p2l[2]);
  CHECK(p2r[0] == 0 && p2r[1] == 255 && p2r[2] == 0, "Test2 smart-clear right kept green across Dispatch: (%u,%u,%u)", p2r[0], p2r[1], p2r[2]);

  const uint32_t *ob = reinterpret_cast<const uint32_t *>(p + off_out);
  UINT bad_cs = 0;
  for (UINT i = 0; i < N; i++)
    if (ob[i] != (i + 1) * 5 + 11) bad_cs++;
  CHECK(bad_cs == 0, "Test2 unrelated Dispatch output exact (%u wrong)", bad_cs);

  const float *r3 = reinterpret_cast<const float *>(p + off_rt3);
  CHECK(r3[0] < 0.05f && r3[1] < 0.05f && r3[2] > 0.95f,
        "Test3 ClearRTV->Barrier->Dispatch saw blue clear: (%.2f,%.2f,%.2f)", r3[0], r3[1], r3[2]);
  rb->Unmap(0, nullptr);

  list2->Release();
  alloc2->Release();
  rb->Release();
  sheap->Release();
  rt3_read_buf->Release();
  dir_buf->Release();
  out_buf->Release();
  in_buf->Release();
  argbuf->Release();
  rtv_heap->Release();
  rt3->Release();
  rt2->Release();
  rt1->Release();
  upso->Release();
  uroot->Release();
  cpso->Release();
  croot->Release();
  pure_sig->Release();
  gsig->Release();
  gpso->Release();
  groot->Release();
  CHECK(g.release() == 0, "device released");
  return finish("M4 DMC5 Wave1 opts");
}
