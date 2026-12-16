#include "test_common.hpp"

#include <cmath>
#include <utility>
#include "hairworks_rgb32_cs.h"
#include "hairworks_so_gs.h"
#include "hairworks_so_gs_gs.h"
#include "hairworks_so_vs.h"
#include "hairworks_tessgs0_ds.h"
#include "hairworks_tessgs0_gs.h"
#include "hairworks_tessgs0_hs.h"
#include "hairworks_tessgs0_ps.h"
#include "hairworks_tessgs0_vs.h"
#include "hairworks_tessgs_ds.h"
#include "hairworks_tessgs_gs.h"
#include "hairworks_tessgs_hs.h"
#include "hairworks_tessgs_ps.h"
#include "hairworks_tessgs_vs.h"

static bool near_f(float a, float b) { return fabsf(a - b) < 1e-4f; }

static int test_rgb32(Gpu &g) {
  D3D12_DESCRIPTOR_RANGE ranges[2] = {};
  ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0};
  ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 4};
  D3D12_ROOT_PARAMETER rp = {};
  rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  rp.DescriptorTable = {2, ranges};
  ID3D12RootSignature *root = make_root_signature(g.dev, {1, &rp});

  D3D12_COMPUTE_PIPELINE_STATE_DESC cpd = {};
  cpd.pRootSignature = root;
  cpd.CS = {hairworks_rgb32_cs, hairworks_rgb32_cs_len};
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateComputePipelineState(&cpd, __uuidof(ID3D12PipelineState), (void **)&pso));

  constexpr UINT N = 8;

  ID3D12Resource *src_f3_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 32 * 12, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *src_f4_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 32 * 16, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *src_u3_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 32 * 12, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *src_f1_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 32 * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *dst_f3_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 32 * 12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *out_f4_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 32 * 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *out_u4_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 8 * 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *rb_f3 = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 32 * 12, D3D12_RESOURCE_STATE_COPY_DEST);
  ID3D12Resource *rb_f4 = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 32 * 16, D3D12_RESOURCE_STATE_COPY_DEST);
  ID3D12Resource *rb_u4 = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 8 * 16, D3D12_RESOURCE_STATE_COPY_DEST);

  void *p = nullptr;
  HR(src_f3_buf->Map(0, nullptr, &p));
  auto *f3 = static_cast<float *>(p);
  for (UINT i = 0; i < 32; i++) { f3[i * 3 + 0] = i * 10.0f + 1.0f; f3[i * 3 + 1] = i * 10.0f + 2.0f; f3[i * 3 + 2] = i * 10.0f + 3.0f; }
  src_f3_buf->Unmap(0, nullptr);

  HR(src_f4_buf->Map(0, nullptr, &p));
  auto *f4 = static_cast<float *>(p);
  for (UINT i = 0; i < 32; i++) { f4[i * 4 + 0] = i * 100.0f + 1.0f; f4[i * 4 + 1] = i * 100.0f + 2.0f; f4[i * 4 + 2] = i * 100.0f + 3.0f; f4[i * 4 + 3] = i * 100.0f + 4.0f; }
  src_f4_buf->Unmap(0, nullptr);

  HR(src_u3_buf->Map(0, nullptr, &p));
  auto *u3 = static_cast<uint32_t *>(p);
  for (UINT i = 0; i < 32; i++) { u3[i * 3 + 0] = i * 10 + 1; u3[i * 3 + 1] = i * 10 + 2; u3[i * 3 + 2] = i * 10 + 3; }
  src_u3_buf->Unmap(0, nullptr);

  HR(src_f1_buf->Map(0, nullptr, &p));
  auto *f1 = static_cast<float *>(p);
  for (UINT i = 0; i < 32; i++) f1[i] = i * 5.0f + 0.25f;
  src_f1_buf->Unmap(0, nullptr);

  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 12, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ID3D12DescriptorHeap *heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap));
  UINT inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

  auto run_case = [&](UINT f3_first, bool f4_as_rgb32, UINT f4_first, UINT u3_first, UINT f1_first, UINT dst_first, const char *label) -> int {
    D3D12_CPU_DESCRIPTOR_HANDLE h0 = cpu_start(heap);
    auto at = [&](UINT slot) { return D3D12_CPU_DESCRIPTOR_HANDLE{h0.ptr + slot * inc}; };
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Format = DXGI_FORMAT_R32G32B32_FLOAT;
    sd.Buffer = {f3_first, N + 1, 0, D3D12_BUFFER_SRV_FLAG_NONE};
    g.dev->CreateShaderResourceView(src_f3_buf, &sd, at(0));

    sd.Format = f4_as_rgb32 ? DXGI_FORMAT_R32G32B32_FLOAT : DXGI_FORMAT_R32G32B32A32_FLOAT;
    sd.Buffer = {f4_first, N + 1, 0, D3D12_BUFFER_SRV_FLAG_NONE};
    g.dev->CreateShaderResourceView(f4_as_rgb32 ? src_f3_buf : src_f4_buf, &sd, at(1));

    sd.Format = DXGI_FORMAT_R32G32B32_UINT;
    sd.Buffer = {u3_first, N, 0, D3D12_BUFFER_SRV_FLAG_NONE};
    g.dev->CreateShaderResourceView(src_u3_buf, &sd, at(2));

    sd.Format = DXGI_FORMAT_R32_FLOAT;
    sd.Buffer = {f1_first, N, 0, D3D12_BUFFER_SRV_FLAG_NONE};
    g.dev->CreateShaderResourceView(src_f1_buf, &sd, at(3));

    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    ud.Format = DXGI_FORMAT_R32G32B32_FLOAT;
    ud.Buffer = {dst_first, N, 0, 0, D3D12_BUFFER_UAV_FLAG_NONE};
    g.dev->CreateUnorderedAccessView(dst_f3_buf, nullptr, &ud, at(4));

    ud.Format = DXGI_FORMAT_UNKNOWN;
    ud.Buffer = {0, 32, 16, 0, D3D12_BUFFER_UAV_FLAG_NONE};
    g.dev->CreateUnorderedAccessView(out_f4_buf, nullptr, &ud, at(5));

    ud.Buffer = {0, 8, 16, 0, D3D12_BUFFER_UAV_FLAG_NONE};
    g.dev->CreateUnorderedAccessView(out_u4_buf, nullptr, &ud, at(6));

    g.begin();
    g.list->SetDescriptorHeaps(1, &heap);
    g.list->SetComputeRootSignature(root);
    g.list->SetPipelineState(pso);
    g.list->SetComputeRootDescriptorTable(0, gpu_start(heap));
    g.list->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER bars[3] = {
        transition(dst_f3_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
        transition(out_f4_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
        transition(out_u4_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
    };
    g.list->ResourceBarrier(3, bars);
    g.list->CopyResource(rb_f3, dst_f3_buf);
    g.list->CopyResource(rb_f4, out_f4_buf);
    g.list->CopyResource(rb_u4, out_u4_buf);
    for (int i = 0; i < 3; i++) std::swap(bars[i].Transition.StateBefore, bars[i].Transition.StateAfter);
    g.list->ResourceBarrier(3, bars);
    g.submit_and_wait();

    float *got_f4 = nullptr, *got_f3 = nullptr;
    uint32_t *got_u4 = nullptr;
    HR(rb_f4->Map(0, nullptr, (void **)&got_f4));
    HR(rb_f3->Map(0, nullptr, (void **)&got_f3));
    HR(rb_u4->Map(0, nullptr, (void **)&got_u4));
    UINT bad = 0;
    for (UINT i = 0; i < N; i++) {
      UINT fi = f3_first + i;
      float ex = fi * 10.0f + 1.0f, ey = fi * 10.0f + 2.0f, ez = fi * 10.0f + 3.0f;
      if (!near_f(got_f4[i * 4 + 0], ex) || !near_f(got_f4[i * 4 + 1], ey) || !near_f(got_f4[i * 4 + 2], ez)) bad++;

      UINT b4i = f4_first + i;
      float bx = f4_as_rgb32 ? (b4i * 10.0f + 1.0f) : (b4i * 100.0f + 1.0f);
      float by = f4_as_rgb32 ? (b4i * 10.0f + 2.0f) : (b4i * 100.0f + 2.0f);
      float bz = f4_as_rgb32 ? (b4i * 10.0f + 3.0f) : (b4i * 100.0f + 3.0f);
      float bw = f4_as_rgb32 ? 1.0f : (b4i * 100.0f + 4.0f);
      const float *b = got_f4 + (8 + i) * 4;
      if (!near_f(b[0], bx) || !near_f(b[1], by) || !near_f(b[2], bz) || !near_f(b[3], bw)) bad++;

      UINT fi2 = f3_first + i + 1;
      const float *a2 = got_f4 + (16 + i) * 4;
      float es1 = (f1_first + i) * 5.0f + 0.25f;
      if (!near_f(a2[0], fi2 * 10.0f + 1.0f) || !near_f(a2[1], fi2 * 10.0f + 2.0f) ||
          !near_f(a2[2], fi2 * 10.0f + 3.0f) || !near_f(a2[3], es1)) bad++;

      UINT b4i2 = f4_first + i + 1;
      float b2x = f4_as_rgb32 ? (b4i2 * 10.0f + 1.0f) : (b4i2 * 100.0f + 1.0f);
      float b2y = f4_as_rgb32 ? (b4i2 * 10.0f + 2.0f) : (b4i2 * 100.0f + 2.0f);
      float b2z = f4_as_rgb32 ? (b4i2 * 10.0f + 3.0f) : (b4i2 * 100.0f + 3.0f);
      float b2w = f4_as_rgb32 ? 1.0f : (b4i2 * 100.0f + 4.0f);
      const float *b2 = got_f4 + (24 + i) * 4;
      if (!near_f(b2[0], b2x) || !near_f(b2[1], b2y) || !near_f(b2[2], b2z) || !near_f(b2[3], b2w)) bad++;

      UINT ui = u3_first + i;
      uint32_t ux = ui * 10 + 1, uy = ui * 10 + 2, uz = ui * 10 + 3;
      if (got_u4[i * 4 + 0] != ux || got_u4[i * 4 + 1] != uy || got_u4[i * 4 + 2] != uz || got_u4[i * 4 + 3] != ux + uy + uz) bad++;

      const float *df = got_f3 + (dst_first + i) * 3;
      if (!near_f(df[0], ex * 2.0f + 0.5f) || !near_f(df[1], ey * 2.0f + 1.5f) || !near_f(df[2], ez * 2.0f + 2.5f)) bad++;
    }
    CHECK(bad == 0, "RGB32 typed buffers (%s): %u mismatches (f4[0]=%.1f,%.1f,%.1f,%.1f dst[0]=%.1f,%.1f,%.1f)",
          label, bad, got_f4[0], got_f4[1], got_f4[2], got_f4[3],
          got_f3[dst_first * 3 + 0], got_f3[dst_first * 3 + 1], got_f3[dst_first * 3 + 2]);
    rb_u4->Unmap(0, nullptr);
    rb_f3->Unmap(0, nullptr);
    rb_f4->Unmap(0, nullptr);
    return 0;
  };

  if (run_case(0, true, 0, 0, 0, 0, "aligned first=0, Buffer<float4> bound to RGB32")) return 1;
  if (run_case(1, false, 1, 2, 1, 1, "unaligned first=1/2, Buffer<float4> bound to RGBA32F")) return 1;
  if (run_case(3, true, 2, 3, 3, 3, "unaligned first=3, Buffer<float4> bound to RGB32")) return 1;

  heap->Release();
  rb_u4->Release(); rb_f4->Release(); rb_f3->Release();
  out_u4_buf->Release(); out_f4_buf->Release(); dst_f3_buf->Release();
  src_f1_buf->Release(); src_u3_buf->Release(); src_f4_buf->Release(); src_f3_buf->Release();
  pso->Release(); root->Release();
  return 0;
}

static int test_tess_gs(Gpu &g) {
  D3D12_DESCRIPTOR_RANGE srv_r = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
  D3D12_ROOT_PARAMETER rps[2] = {};
  rps[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  rps[0].Constants = {0, 0, 8};
  rps[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  rps[1].DescriptorTable = {1, &srv_r};
  ID3D12RootSignature *root = make_root_signature(
      g.dev, {2, rps, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});

  D3D12_INPUT_ELEMENT_DESC el = {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
  pd.pRootSignature = root;
  pd.VS = {hairworks_tessgs_vs, hairworks_tessgs_vs_len};
  pd.HS = {hairworks_tessgs_hs, hairworks_tessgs_hs_len};
  pd.DS = {hairworks_tessgs_ds, hairworks_tessgs_ds_len};
  pd.GS = {hairworks_tessgs_gs, hairworks_tessgs_gs_len};
  pd.PS = {hairworks_tessgs_ps, hairworks_tessgs_ps_len};
  pd.InputLayout = {&el, 1};
  pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  pd.SampleMask = ~0u;
  pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
  pd.NumRenderTargets = 1;
  pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  pd.SampleDesc.Count = 1;
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso));

  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ID3D12Resource *rt = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&rt));
  D3D12_DESCRIPTOR_HEAP_DESC rh = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ID3D12DescriptorHeap *rheap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&rh, __uuidof(ID3D12DescriptorHeap), (void **)&rheap));
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_start(rheap);
  g.dev->CreateRenderTargetView(rt, nullptr, rtv);

  D3D12_DESCRIPTOR_HEAP_DESC sh = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ID3D12DescriptorHeap *sheap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&sh, __uuidof(ID3D12DescriptorHeap), (void **)&sheap));

  float off_data[6] = {99.0f, 99.0f, 99.0f, 0.0f, 0.25f, 0.0f};
  ID3D12Resource *off_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(off_data), D3D12_RESOURCE_STATE_GENERIC_READ);
  void *m = nullptr;
  HR(off_buf->Map(0, nullptr, &m));
  memcpy(m, off_data, sizeof(off_data));
  off_buf->Unmap(0, nullptr);
  D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
  sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  sd.Format = DXGI_FORMAT_R32G32B32_FLOAT;
  sd.Buffer = {1, 1, 0, D3D12_BUFFER_SRV_FLAG_NONE};
  g.dev->CreateShaderResourceView(off_buf, &sd, cpu_start(sheap));

  float verts[2][2] = {{-0.8f, -0.25f}, {0.8f, -0.25f}};
  ID3D12Resource *vb = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(verts), D3D12_RESOURCE_STATE_GENERIC_READ);
  HR(vb->Map(0, nullptr, &m));
  memcpy(m, verts, sizeof(verts));
  vb->Unmap(0, nullptr);

  D3D12_PLACED_SUBRESOURCE_FOOTPRINT lf;
  UINT64 total = 0;
  g.dev->GetCopyableFootprints(&td, 0, 1, 0, &lf, nullptr, nullptr, &total);
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);

  const float consts[8] = {0.0f, 1.0f, 0.0f, 1.0f, 4.0f, 0.25f, 0.0f, 0.0f};
  g.begin();
  const float black[4] = {0, 0, 0, 0};
  g.list->ClearRenderTargetView(rtv, black, 0, nullptr);
  g.list->SetDescriptorHeaps(1, &sheap);
  g.list->SetPipelineState(pso);
  g.list->SetGraphicsRootSignature(root);
  g.list->SetGraphicsRoot32BitConstants(0, 8, consts, 0);
  g.list->SetGraphicsRootDescriptorTable(1, gpu_start(sheap));
  g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  D3D12_VIEWPORT vp = {0, 0, 16, 16, 0, 1};
  D3D12_RECT sc = {0, 0, 16, 16};
  g.list->RSSetViewports(1, &vp);
  g.list->RSSetScissorRects(1, &sc);
  g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_2_CONTROL_POINT_PATCHLIST);
  D3D12_VERTEX_BUFFER_VIEW vbv = {vb->GetGPUVirtualAddress(), sizeof(verts), 8};
  g.list->IASetVertexBuffers(0, 1, &vbv);
  g.list->DrawInstanced(2, 1, 0, 0);
  D3D12_RESOURCE_BARRIER b = transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g.list->ResourceBarrier(1, &b);
  D3D12_TEXTURE_COPY_LOCATION ld = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
  ld.PlacedFootprint = lf;
  D3D12_TEXTURE_COPY_LOCATION ls = {rt, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  g.list->CopyTextureRegion(&ld, 0, 0, 0, &ls, nullptr);
  g.submit_and_wait();

  uint8_t *lm = nullptr;
  HR(rb->Map(0, nullptr, (void **)&lm));
  auto px = [&](int x, int y) { return lm + lf.Offset + y * lf.Footprint.RowPitch + x * 4; };
  const uint8_t *mid = px(8, 8);
  const uint8_t *left = px(3, 8);
  const uint8_t *right = px(12, 8);
  const uint8_t *top = px(8, 1);
  const uint8_t *bot = px(8, 14);
  CHECK(mid[0] == 0 && mid[1] == 255 && mid[2] == 0 && mid[3] == 255 &&
        left[1] == 255 && right[1] == 255 && top[1] == 0 && bot[1] == 0,
        "VS+HS+DS+GS+PS isoline ribbon: mid=%u,%u,%u,%u leftG=%u rightG=%u topG=%u botG=%u",
        mid[0], mid[1], mid[2], mid[3], left[1], right[1], top[1], bot[1]);
  rb->Unmap(0, nullptr);

  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd0 = pd;
  pd0.VS = {hairworks_tessgs0_vs, hairworks_tessgs0_vs_len};
  pd0.HS = {hairworks_tessgs0_hs, hairworks_tessgs0_hs_len};
  pd0.DS = {hairworks_tessgs0_ds, hairworks_tessgs0_ds_len};
  pd0.GS = {hairworks_tessgs0_gs, hairworks_tessgs0_gs_len};
  pd0.PS = {hairworks_tessgs0_ps, hairworks_tessgs0_ps_len};
  pd0.InputLayout = {nullptr, 0};
  ID3D12PipelineState *pso0 = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&pd0, __uuidof(ID3D12PipelineState), (void **)&pso0));

  float guide_pts[6] = {-0.8f, 0.0f, 0.0f, 0.8f, 0.0f, 0.0f};
  ID3D12Resource *guide_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(guide_pts), D3D12_RESOURCE_STATE_GENERIC_READ);
  HR(guide_buf->Map(0, nullptr, &m));
  memcpy(m, guide_pts, sizeof(guide_pts));
  guide_buf->Unmap(0, nullptr);
  sd.Format = DXGI_FORMAT_R32G32B32_FLOAT;
  sd.Buffer = {0, 2, 0, D3D12_BUFFER_SRV_FLAG_NONE};
  g.dev->CreateShaderResourceView(guide_buf, &sd, cpu_start(sheap));

  const float consts0[8] = {0.0f, 0.0f, 1.0f, 1.0f, 4.0f, 0.25f, 0.0f, 0.0f};
  g.begin();
  D3D12_RESOURCE_BARRIER b0 = transition(rt, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
  g.list->ResourceBarrier(1, &b0);
  g.list->ClearRenderTargetView(rtv, black, 0, nullptr);
  g.list->SetDescriptorHeaps(1, &sheap);
  g.list->SetPipelineState(pso0);
  g.list->SetGraphicsRootSignature(root);
  g.list->SetGraphicsRoot32BitConstants(0, 8, consts0, 0);
  g.list->SetGraphicsRootDescriptorTable(1, gpu_start(sheap));
  g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  g.list->RSSetViewports(1, &vp);
  g.list->RSSetScissorRects(1, &sc);
  g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST);
  g.list->DrawInstanced(1, 1, 0, 0);
  b0 = transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g.list->ResourceBarrier(1, &b0);
  g.list->CopyTextureRegion(&ld, 0, 0, 0, &ls, nullptr);
  g.submit_and_wait();

  HR(rb->Map(0, nullptr, (void **)&lm));
  const uint8_t *mid0 = px(8, 8);
  const uint8_t *top0 = px(8, 1);
  CHECK(mid0[0] == 0 && mid0[1] == 0 && mid0[2] == 255 && mid0[3] == 255 && top0[2] == 0,
        "Empty-VS (0-byte) + HS+DS+GS+PS isoline ribbon: mid=%u,%u,%u,%u topB=%u",
        mid0[0], mid0[1], mid0[2], mid0[3], top0[2]);
  rb->Unmap(0, nullptr);
  guide_buf->Release();
  pso0->Release();

  rb->Release(); vb->Release(); off_buf->Release();
  sheap->Release(); rheap->Release(); rt->Release();
  pso->Release(); root->Release();
  return 0;
}

static int test_stream_out(Gpu &g) {
  D3D12_ROOT_PARAMETER rp = {};
  rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  rp.Constants = {0, 0, 4};
  ID3D12RootSignature *root = make_root_signature(
      g.dev, {1, &rp, 0, nullptr,
              D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
                  D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT});

  D3D12_INPUT_ELEMENT_DESC els[2] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
      {"TANGENT", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
  };
  D3D12_SO_DECLARATION_ENTRY so_decl[2] = {
      {0, "POSITION", 0, 0, 3, 0},
      {0, "TANGENT", 0, 0, 3, 0},
  };
  UINT stride = 24;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
  pd.pRootSignature = root;
  pd.VS = {hairworks_so_vs, hairworks_so_vs_len};
  pd.InputLayout = {els, 2};
  pd.StreamOutput = {so_decl, 2, &stride, 1, D3D12_SO_NO_RASTERIZED_STREAM};
  pd.SampleMask = ~0u;
  pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  pd.NumRenderTargets = 0;
  pd.SampleDesc.Count = 1;
  ID3D12PipelineState *pso = nullptr, *pso_ptgs = nullptr, *pso_xformgs = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso));
  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd_pt = pd;
  pd_pt.GS = {hairworks_so_gs, hairworks_so_gs_len};
  HR(g.dev->CreateGraphicsPipelineState(&pd_pt, __uuidof(ID3D12PipelineState), (void **)&pso_ptgs));
  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd_xf = pd;
  pd_xf.GS = {hairworks_so_gs_gs, hairworks_so_gs_gs_len};
  HR(g.dev->CreateGraphicsPipelineState(&pd_xf, __uuidof(ID3D12PipelineState), (void **)&pso_xformgs));

  struct Vtx { float px, py, pz, tx, ty, tz; };
  Vtx src[6];
  for (int i = 0; i < 6; i++)
    src[i] = {float(i * 10 + 1), float(i * 10 + 2), float(i * 10 + 3),
              float(i + 0.25f), float(i + 0.5f), float(i + 0.75f)};
  ID3D12Resource *vb = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(src), D3D12_RESOURCE_STATE_GENERIC_READ);
  void *m = nullptr;
  HR(vb->Map(0, nullptr, &m));
  memcpy(m, src, sizeof(src));
  vb->Unmap(0, nullptr);

  ID3D12Resource *so_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_STREAM_OUT);
  ID3D12Resource *filled_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 64, D3D12_RESOURCE_STATE_STREAM_OUT);
  ID3D12Resource *rb_so = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 256, D3D12_RESOURCE_STATE_COPY_DEST);
  ID3D12Resource *rb_filled = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 64, D3D12_RESOURCE_STATE_COPY_DEST);

  auto run_so = [&](ID3D12PipelineState *use_pso, UINT count, UINT start_v, bool xform_gs, const char *label) -> int {
    const float consts[4] = {2.0f, 3.0f, 4.0f, 10.0f};
    g.begin();

    g.list->SetPipelineState(use_pso);
    g.list->SetGraphicsRootSignature(root);
    g.list->SetGraphicsRoot32BitConstants(0, 4, consts, 0);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
    D3D12_VERTEX_BUFFER_VIEW vbv = {vb->GetGPUVirtualAddress(), sizeof(src), sizeof(Vtx)};
    g.list->IASetVertexBuffers(0, 1, &vbv);
    D3D12_STREAM_OUTPUT_BUFFER_VIEW sov = {so_buf->GetGPUVirtualAddress(), 256, filled_buf->GetGPUVirtualAddress()};
    g.list->SOSetTargets(0, 1, &sov);
    g.list->DrawInstanced(count, 1, start_v, 0);
    D3D12_RESOURCE_BARRIER b[2] = {
        transition(so_buf, D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_RESOURCE_STATE_COPY_SOURCE),
        transition(filled_buf, D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_RESOURCE_STATE_COPY_SOURCE),
    };
    g.list->ResourceBarrier(2, b);
    g.list->CopyResource(rb_so, so_buf);
    g.list->CopyResource(rb_filled, filled_buf);
    std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
    std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
    g.list->ResourceBarrier(2, b);
    g.submit_and_wait();

    const Vtx *got = nullptr;
    const uint64_t *got_filled = nullptr;
    HR(rb_so->Map(0, nullptr, (void **)&got));
    HR(rb_filled->Map(0, nullptr, (void **)&got_filled));
    UINT bad = 0;
    for (UINT i = 0; i < count; i++) {
      const Vtx &in = src[start_v + i];
      const Vtx &o = got[i];
      const float ex_px = in.px * 2.0f + 10.0f + (xform_gs ? float(i) * 100.0f : 0.0f);
      const float ex_tz = in.tz * 2.0f + (xform_gs ? 1.0f : 0.0f);
      if (!near_f(o.px, ex_px) || !near_f(o.py, in.py * 3.0f + 10.0f) ||
          !near_f(o.pz, in.pz * 4.0f + 10.0f) || !near_f(o.tx, in.tx * 2.0f) ||
          !near_f(o.ty, in.ty * 2.0f) || !near_f(o.tz, ex_tz))
        bad++;
    }
    const uint64_t want_filled = (uint64_t)count * sizeof(Vtx);
    CHECK(bad == 0 && *got_filled == want_filled,
          "Stream Output (%s): bad=%u filled=%llu (want %llu), v0=(%.1f,%.1f,%.1f | %.2f,%.2f,%.2f)",
          label, bad, (unsigned long long)*got_filled, (unsigned long long)want_filled,
          got[0].px, got[0].py, got[0].pz, got[0].tx, got[0].ty, got[0].tz);
    rb_filled->Unmap(0, nullptr);
    rb_so->Unmap(0, nullptr);
    return 0;
  };

  if (run_so(pso, 4, 0, false, "VS-only startVertex=0, count=4")) return 1;
  if (run_so(pso, 3, 2, false, "VS-only startVertex=2, count=3")) return 1;
  if (run_so(pso_ptgs, 4, 0, false, "VS+passthrough-point-GS SO, count=4")) return 1;
  if (run_so(pso_xformgs, 4, 0, true, "VS+transform-GS SO, count=4")) return 1;

  rb_filled->Release(); rb_so->Release();
  filled_buf->Release(); so_buf->Release(); vb->Release();
  pso_xformgs->Release(); pso_ptgs->Release(); pso->Release(); root->Release();
  return 0;
}

int main() {
  Gpu g;
  HR(g.init());
  if (test_rgb32(g)) return 1;
  if (test_tess_gs(g)) return 1;
  if (test_stream_out(g)) return 1;
  g.release();
  return finish("m4_hairworks");
}
