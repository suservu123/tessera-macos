// M4 Phase 2 global DX12 core upgrades verification test:
//  1. Bindless-safe cross-list TBDR LoadActionDontCare / StoreActionDontCare + BeginRenderPass DISCARD.
//  2. Fine-grained stage-scoped queue barriers (D3D12MTL_FINE_BARRIERS=1) across Render <-> Compute.
//  3. Single-pass DXIL IR optimizer (D3D12MTL_DXIL_OPT=1) + MUL-03 constant dividend guard.
//  4. Multi-dispatch direct ExecuteIndirect (max_count = 8, count_va = 0) & multi-draw ExecuteIndirect (max_count = 16).
#include "test_common.hpp"
#include "phase2_opt_cs.h"
#include "triangle_vs.h"
#include "triangle_ps.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

static ID3D12Resource *make_rt2d(ID3D12Device *dev, UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_STATES state) {
  D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC d = {};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = w;
  d.Height = h;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.Format = fmt;
  d.SampleDesc.Count = 1;
  d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  ID3D12Resource *r = nullptr;
  dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, __uuidof(ID3D12Resource), (void **)&r);
  return r;
}

int main() {
  Gpu g;
  HR(g.init());

  ID3D12GraphicsCommandList4 *cl4 = nullptr;
  HR(g.list->QueryInterface(__uuidof(ID3D12GraphicsCommandList4), (void **)&cl4));

  // ---- Test 1 & 2: BeginRenderPass DISCARD + cross-list TBDR DontCare + Render->Compute fine barrier ----
  const UINT W = 64, H = 64;
  ID3D12Resource *rt_keep = make_rt2d(g.dev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_RENDER_TARGET);
  ID3D12Resource *rt_disc = make_rt2d(g.dev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_RENDER_TARGET);
  D3D12_DESCRIPTOR_HEAP_DESC rhd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
  ID3D12DescriptorHeap *rtv_heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&rhd, __uuidof(ID3D12DescriptorHeap), (void **)&rtv_heap));
  UINT rtv_inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  D3D12_CPU_DESCRIPTOR_HANDLE rtv_keep = cpu_start(rtv_heap);
  D3D12_CPU_DESCRIPTOR_HANDLE rtv_disc = {rtv_keep.ptr + rtv_inc};
  g.dev->CreateRenderTargetView(rt_keep, nullptr, rtv_keep);
  g.dev->CreateRenderTargetView(rt_disc, nullptr, rtv_disc);

  // Simple triangle PSO (triangle_ps reads cbuffer Tint : register(b0) -> 4 root constants)
  D3D12_ROOT_PARAMETER grp = {};
  grp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  grp.Constants = {0, 0, 4};
  grp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  D3D12_ROOT_SIGNATURE_DESC empty_rsd = {1, &grp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ID3D12RootSignature *empty_rs = make_root_signature(g.dev, empty_rsd);
  const float tint_col[4] = {1.0f, 0.25f, 0.0f, 1.0f};
  D3D12_GRAPHICS_PIPELINE_STATE_DESC gpso_d = {};
  gpso_d.pRootSignature = empty_rs;
  gpso_d.VS = {triangle_vs, triangle_vs_len};
  gpso_d.PS = {triangle_ps, triangle_ps_len};
  gpso_d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  gpso_d.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  gpso_d.SampleMask = UINT_MAX;
  gpso_d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  gpso_d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  gpso_d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  gpso_d.NumRenderTargets = 2;
  gpso_d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  gpso_d.RTVFormats[1] = DXGI_FORMAT_R8G8B8A8_UNORM;
  gpso_d.SampleDesc.Count = 1;
  ID3D12PipelineState *gfx_pso = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&gpso_d, __uuidof(ID3D12PipelineState), (void **)&gfx_pso));

  // Second command list in the same submit for cross-list TBDR DontCare + Render->Compute copy
  ID3D12CommandAllocator *alloc2 = nullptr;
  ID3D12GraphicsCommandList *list2 = nullptr;
  HR(g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&alloc2));
  HR(g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc2, nullptr, __uuidof(ID3D12GraphicsCommandList),
                              (void **)&list2));
  ID3D12Resource *rt_rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, W * H * 4, D3D12_RESOURCE_STATE_COPY_DEST);

  D3D12_VIEWPORT vp = {0, 0, (float)W, (float)H, 0.0f, 1.0f};
  D3D12_RECT sc = {16, 16, 48, 48};

  D3D12_RENDER_PASS_RENDER_TARGET_DESC rp_rts[2] = {};
  rp_rts[0].cpuDescriptor = rtv_keep;
  rp_rts[0].BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
  rp_rts[0].BeginningAccess.Clear.ClearValue.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  rp_rts[0].BeginningAccess.Clear.ClearValue.Color[0] = 0.25f;
  rp_rts[0].BeginningAccess.Clear.ClearValue.Color[1] = 0.50f;
  rp_rts[0].BeginningAccess.Clear.ClearValue.Color[2] = 0.75f;
  rp_rts[0].BeginningAccess.Clear.ClearValue.Color[3] = 1.0f;
  rp_rts[0].EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;

  rp_rts[1].cpuDescriptor = rtv_disc;
  rp_rts[1].BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD;
  rp_rts[1].EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_DISCARD;

  g.begin();
  cl4->BeginRenderPass(2, rp_rts, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
  g.list->SetGraphicsRootSignature(empty_rs);
  g.list->SetGraphicsRoot32BitConstants(0, 4, tint_col, 0);
  g.list->SetPipelineState(gfx_pso);
  g.list->RSSetViewports(1, &vp);
  g.list->RSSetScissorRects(1, &sc);
  g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  g.list->DrawInstanced(3, 1, 0, 0);
  cl4->EndRenderPass();
  HR(g.list->Close());

  // List 2: explicitly discard rt_disc and copy rt_keep -> readback across Render -> Compute boundary
  list2->DiscardResource(rt_disc, nullptr);
  D3D12_RESOURCE_BARRIER b_rt_copy = transition(rt_keep, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list2->ResourceBarrier(1, &b_rt_copy);
  D3D12_TEXTURE_COPY_LOCATION src_loc = {};
  src_loc.pResource = rt_keep;
  src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  src_loc.SubresourceIndex = 0;
  D3D12_TEXTURE_COPY_LOCATION dst_loc = {};
  dst_loc.pResource = rt_rb;
  dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  dst_loc.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, W * 4};
  list2->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
  HR(list2->Close());

  ID3D12CommandList *submit2[2] = {g.list, list2};
  g.queue->ExecuteCommandLists(2, submit2);
  g.flush();

  uint8_t *px = nullptr;
  HR(rt_rb->Map(0, nullptr, (void **)&px));
  // Corner (0,0) is untouched clear colour ~(64,128,191,255); centre (32,32) is drawn by triangle_ps
  const bool corner_ok = abs((int)px[0] - 64) <= 2 && abs((int)px[1] - 128) <= 2 && abs((int)px[2] - 191) <= 2;
  const uint8_t *mid = px + (32 * W + 32) * 4;
  const bool mid_drawn = !(abs((int)mid[0] - 64) <= 2 && abs((int)mid[1] - 128) <= 2 && abs((int)mid[2] - 191) <= 2);
  rt_rb->Unmap(0, nullptr);
  CHECK(corner_ok && mid_drawn,
        "Test 1+2: BeginRenderPass DISCARD + cross-list TBDR DontCare + fine Render->Compute barrier ok");

  // ---- Test 3 & 4: DXIL IR optimizer + MUL-03 const-div + Multi-Dispatch Direct ExecuteIndirect (max_count = 8) ----
  const UINT N = 256;
  D3D12_DESCRIPTOR_RANGE cranges[3] = {};
  cranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
  cranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1};
  cranges[2] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 2};
  D3D12_ROOT_PARAMETER cparam = {};
  cparam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  cparam.DescriptorTable = {3, cranges};
  D3D12_ROOT_SIGNATURE_DESC crsd = {1, &cparam, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ID3D12RootSignature *cmp_rs = make_root_signature(g.dev, crsd);

  D3D12_COMPUTE_PIPELINE_STATE_DESC cpso_d = {};
  cpso_d.pRootSignature = cmp_rs;
  cpso_d.CS = {phase2_opt_cs, phase2_opt_cs_len};
  ID3D12PipelineState *cmp_pso = nullptr;
  HR(g.dev->CreateComputePipelineState(&cpso_d, __uuidof(ID3D12PipelineState), (void **)&cmp_pso));

  ID3D12Resource *in_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, N * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *out_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, N * 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *cnt_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_COPY_DEST,
                                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *zero_up = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *out_rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, N * 16, D3D12_RESOURCE_STATE_COPY_DEST);
  ID3D12Resource *cnt_rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 256, D3D12_RESOURCE_STATE_COPY_DEST);

  uint32_t *inp = nullptr;
  HR(in_buf->Map(0, nullptr, (void **)&inp));
  for (UINT i = 0; i < N; i++) inp[i] = i;
  in_buf->Unmap(0, nullptr);
  void *zp = nullptr;
  HR(zero_up->Map(0, nullptr, &zp));
  memset(zp, 0, 256);
  zero_up->Unmap(0, nullptr);

  D3D12_DESCRIPTOR_HEAP_DESC shd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  ID3D12DescriptorHeap *srv_heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&shd, __uuidof(ID3D12DescriptorHeap), (void **)&srv_heap));
  UINT inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_CPU_DESCRIPTOR_HANDLE hc = cpu_start(srv_heap);
  D3D12_SHADER_RESOURCE_VIEW_DESC srvd = {};
  srvd.Format = DXGI_FORMAT_UNKNOWN;
  srvd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  srvd.Buffer = {0, N, 4, D3D12_BUFFER_SRV_FLAG_NONE};
  g.dev->CreateShaderResourceView(in_buf, &srvd, hc);
  D3D12_UNORDERED_ACCESS_VIEW_DESC uavd = {};
  uavd.Format = DXGI_FORMAT_UNKNOWN;
  uavd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  uavd.Buffer = {0, N, 16, 0, D3D12_BUFFER_UAV_FLAG_NONE};
  g.dev->CreateUnorderedAccessView(out_buf, nullptr, &uavd, {hc.ptr + inc});
  D3D12_UNORDERED_ACCESS_VIEW_DESC uav_raw = {};
  uav_raw.Format = DXGI_FORMAT_R32_TYPELESS;
  uav_raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  uav_raw.Buffer = {0, 64, 0, 0, D3D12_BUFFER_UAV_FLAG_RAW};
  g.dev->CreateUnorderedAccessView(cnt_buf, nullptr, &uav_raw, {hc.ptr + 2 * inc});

  // Command signature for multi-dispatch ExecuteIndirect (max_count = 8, count_va = 0)
  D3D12_INDIRECT_ARGUMENT_DESC disp_arg = {};
  disp_arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
  D3D12_COMMAND_SIGNATURE_DESC disp_csd = {sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &disp_arg, 0};
  ID3D12CommandSignature *disp_sig = nullptr;
  HR(g.dev->CreateCommandSignature(&disp_csd, nullptr, __uuidof(ID3D12CommandSignature), (void **)&disp_sig));

  const UINT kMultiDisp = 8;
  ID3D12Resource *disp_args = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, kMultiDisp * sizeof(D3D12_DISPATCH_ARGUMENTS),
                                          D3D12_RESOURCE_STATE_GENERIC_READ);
  D3D12_DISPATCH_ARGUMENTS *da = nullptr;
  HR(disp_args->Map(0, nullptr, (void **)&da));
  for (UINT k = 0; k < kMultiDisp; k++) da[k] = {N / 64, 1, 1}; // 4 groups * 64 threads = 256 threads per dispatch
  disp_args->Unmap(0, nullptr);

  // Command signature for multi-draw ExecuteIndirect (max_count = 16, exercises hoisted-IMP draw loop)
  D3D12_INDIRECT_ARGUMENT_DESC draw_arg = {};
  draw_arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
  D3D12_COMMAND_SIGNATURE_DESC draw_csd = {sizeof(D3D12_DRAW_ARGUMENTS), 1, &draw_arg, 0};
  ID3D12CommandSignature *draw_sig = nullptr;
  HR(g.dev->CreateCommandSignature(&draw_csd, nullptr, __uuidof(ID3D12CommandSignature), (void **)&draw_sig));
  const UINT kMultiDraw = 16;
  ID3D12Resource *draw_args = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, kMultiDraw * sizeof(D3D12_DRAW_ARGUMENTS),
                                          D3D12_RESOURCE_STATE_GENERIC_READ);
  D3D12_DRAW_ARGUMENTS *dra = nullptr;
  HR(draw_args->Map(0, nullptr, (void **)&dra));
  for (UINT k = 0; k < kMultiDraw; k++) dra[k] = {3, 1, 0, 0};
  draw_args->Unmap(0, nullptr);

  g.begin();
  g.list->CopyBufferRegion(cnt_buf, 0, zero_up, 0, 256);
  D3D12_RESOURCE_BARRIER b_cnt_uav = transition(cnt_buf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  g.list->ResourceBarrier(1, &b_cnt_uav);
  g.list->SetDescriptorHeaps(1, &srv_heap);
  g.list->SetComputeRootSignature(cmp_rs);
  g.list->SetComputeRootDescriptorTable(0, gpu_start(srv_heap));
  g.list->SetPipelineState(cmp_pso);
  g.list->ExecuteIndirect(disp_sig, kMultiDisp, disp_args, 0, nullptr, 0);
  D3D12_RESOURCE_BARRIER b_out[2] = {
      transition(out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
      transition(cnt_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
  };
  g.list->ResourceBarrier(2, b_out);
  g.list->CopyBufferRegion(out_rb, 0, out_buf, 0, N * 16);
  g.list->CopyBufferRegion(cnt_rb, 0, cnt_buf, 0, 256);

  // Compute -> Render fine-grained barrier + multi-draw indirect (max_count = 16)
  D3D12_RESOURCE_BARRIER b_rt_back = transition(rt_keep, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
  g.list->ResourceBarrier(1, &b_rt_back);
  const float zero_col[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  g.list->ClearRenderTargetView(rtv_keep, zero_col, 0, nullptr);
  D3D12_CPU_DESCRIPTOR_HANDLE rts2[2] = {rtv_keep, rtv_disc};
  g.list->OMSetRenderTargets(2, rts2, FALSE, nullptr);
  g.list->SetGraphicsRootSignature(empty_rs);
  g.list->SetGraphicsRoot32BitConstants(0, 4, tint_col, 0);
  g.list->SetPipelineState(gfx_pso);
  g.list->RSSetViewports(1, &vp);
  g.list->RSSetScissorRects(1, &sc);
  g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  g.list->ExecuteIndirect(draw_sig, kMultiDraw, draw_args, 0, nullptr, 0);
  D3D12_RESOURCE_BARRIER b_rt_read = transition(rt_keep, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g.list->ResourceBarrier(1, &b_rt_read);
  g.list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
  g.submit_and_wait();

  uint32_t *res = nullptr;
  HR(out_rb->Map(0, nullptr, (void **)&res));
  UINT bad_pow2 = 0, bad_c3 = 0, bad_udiv = 0, bad_mul03 = 0;
  for (UINT i = 0; i < N; i++) {
    float fv = (float)(i + 1u);
    float got_pow2, got_c3;
    memcpy(&got_pow2, &res[i * 4 + 0], 4);
    memcpy(&got_c3, &res[i * 4 + 1], 4);
    float exp_pow2 = fv / 8.0f;
    float exp_c3 = fv / 3.0f;
    if (got_pow2 != exp_pow2) bad_pow2++;
    if (fabsf(got_c3 - exp_c3) > 1e-5f * fabsf(exp_c3) + 1e-6f) bad_c3++;
    uint32_t exp_ud = ((i / 16u) << 16) | ((i % 16u) & 0xffffu);
    if (res[i * 4 + 2] != exp_ud) bad_udiv++;
    uint32_t exp_m03 = 0xfffffffeu / (i ? i : 1u);
    if (res[i * 4 + 3] != exp_m03) bad_mul03++;
  }
  out_rb->Unmap(0, nullptr);
  CHECK(bad_pow2 == 0 && bad_c3 == 0 && bad_udiv == 0 && bad_mul03 == 0,
        "Test 3: DXIL IR optimizer (pow2 fdiv=%u, const fdiv=%u, pow2 udiv/urem=%u, MUL-03=%u wrong)",
        bad_pow2, bad_c3, bad_udiv, bad_mul03);

  uint32_t *cp = nullptr;
  HR(cnt_rb->Map(0, nullptr, (void **)&cp));
  const uint32_t got_cnt = cp[0];
  cnt_rb->Unmap(0, nullptr);
  CHECK(got_cnt == kMultiDisp * N,
        "Test 4a: Multi-dispatch direct ExecuteIndirect (max_count=%u) counter=%u (want %u)",
        kMultiDisp, got_cnt, kMultiDisp * N);

  HR(rt_rb->Map(0, nullptr, (void **)&px));
  const uint8_t *mid2 = px + (32 * W + 32) * 4;
  const bool draw16_ok = (mid2[0] != 0 || mid2[1] != 0 || mid2[2] != 0);
  rt_rb->Unmap(0, nullptr);
  CHECK(draw16_ok, "Test 4b: Multi-draw direct ExecuteIndirect (max_count=%u) rendered triangle cleanly", kMultiDraw);

  draw_args->Release();
  draw_sig->Release();
  disp_args->Release();
  disp_sig->Release();
  srv_heap->Release();
  cnt_rb->Release();
  out_rb->Release();
  zero_up->Release();
  cnt_buf->Release();
  out_buf->Release();
  in_buf->Release();
  cmp_pso->Release();
  cmp_rs->Release();
  rt_rb->Release();
  list2->Release();
  alloc2->Release();
  gfx_pso->Release();
  empty_rs->Release();
  rtv_heap->Release();
  rt_disc->Release();
  rt_keep->Release();
  cl4->Release();
  g.release();
  CHECK(true, "device released");
  return finish("M4 phase2 core");
}
