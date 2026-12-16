#include "test_common.hpp"
#include "gs_gs.h"
#include "gs_ps.h"
#include "gs_vs.h"
#include "gs_rtidx_gs.h"
#include "gs_rtidx_ps.h"
#include "gs_rtidx_vs.h"
#include "gs_cube_gs.h"
#include "gs_cube_ps.h"
#include "gs_cube_vs.h"
#include "gspt_gs.h"
#include "gspt_ps.h"
#include "gspt_vs.h"

int main() {
  Gpu g;
  HR(g.init());
  D3D12_ROOT_PARAMETER rp = {};
  rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  rp.Constants = {0, 0, 8};
  ID3D12RootSignature *root = make_root_signature(
      g.dev, {1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
  D3D12_INPUT_ELEMENT_DESC els[2] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
      {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
  pd.pRootSignature = root;
  pd.VS = {gs_vs, gs_vs_len};
  pd.GS = {gs_gs, gs_gs_len};
  pd.PS = {gs_ps, gs_ps_len};
  pd.InputLayout = {els, 2};
  pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  pd.SampleMask = ~0u;
  pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pd.NumRenderTargets = 1;
  pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  pd.SampleDesc.Count = 1;
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso));

  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC ad = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 16, 16, 2, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ID3D12Resource *arr = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ad, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&arr));
  D3D12_DESCRIPTOR_HEAP_DESC rh = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ID3D12DescriptorHeap *rheap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&rh, __uuidof(ID3D12DescriptorHeap), (void **)&rheap));
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_start(rheap);
  D3D12_RENDER_TARGET_VIEW_DESC rv = {};
  rv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
  rv.Texture2DArray.ArraySize = 2;
  g.dev->CreateRenderTargetView(arr, &rv, rtv);

  const float verts[7][4] = {{9, 9, -1, -1}, {9, 9, -1, -1}, {9, 9, -1, -1}, {9, 9, -1, -1},
                             {-1, 1, 0, 0},  {3, 1, 2, 0},   {-1, -3, 0, 2}};
  ID3D12Resource *vb = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(verts), D3D12_RESOURCE_STATE_GENERIC_READ);
  void *m = nullptr;
  HR(vb->Map(0, nullptr, &m));
  memcpy(m, verts, sizeof(verts));
  vb->Unmap(0, nullptr);
  const uint16_t idx[5] = {7, 7, 2, 0, 1};
  ID3D12Resource *ib = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(idx), D3D12_RESOURCE_STATE_GENERIC_READ);
  HR(ib->Map(0, nullptr, &m));
  memcpy(m, idx, sizeof(idx));
  ib->Unmap(0, nullptr);

  D3D12_INDIRECT_ARGUMENT_DESC ad_draw = {D3D12_INDIRECT_ARGUMENT_TYPE_DRAW}, ad_idx = {D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED};
  D3D12_COMMAND_SIGNATURE_DESC sd_draw = {16, 1, &ad_draw, 0}, sd_idx = {20, 1, &ad_idx, 0};
  ID3D12CommandSignature *sig_draw = nullptr, *sig_idx = nullptr;
  HR(g.dev->CreateCommandSignature(&sd_draw, nullptr, __uuidof(ID3D12CommandSignature), (void **)&sig_draw));
  HR(g.dev->CreateCommandSignature(&sd_idx, nullptr, __uuidof(ID3D12CommandSignature), (void **)&sig_idx));
  const uint32_t ei[13] = {0, 1, 4, 0, 3, 1, 4, 0,   0, 1, 2, 4, 0};
  const uint32_t ei_idx[10] = {0, 1, 2, 4, 0, 3, 1, 2, 4, 0};
  ID3D12Resource *args = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 128, D3D12_RESOURCE_STATE_GENERIC_READ);
  HR(args->Map(0, nullptr, &m));
  memcpy(m, ei, 32);
  memcpy((uint8_t *)m + 64, ei_idx, sizeof(ei_idx));
  args->Unmap(0, nullptr);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT lf[2];
  UINT64 total = 0;
  g.dev->GetCopyableFootprints(&ad, 0, 2, 0, lf, nullptr, nullptr, &total);
  ID3D12Resource *readback = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);

  auto run = [&](bool indexed, bool indirect, const float colors[8], const char *what, const uint8_t want0[4], const uint8_t want1[4]) {
    g.begin();
    const float black[4] = {0, 0, 0, 0};
    g.list->ClearRenderTargetView(rtv, black, 0, nullptr);
    g.list->SetPipelineState(pso);
    g.list->SetGraphicsRootSignature(root);
    g.list->SetGraphicsRoot32BitConstants(0, 8, colors, 0);
    g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp = {0, 0, 16, 16, 0, 1};
    D3D12_RECT sc = {0, 0, 16, 16};
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    D3D12_VERTEX_BUFFER_VIEW vbv = {vb->GetGPUVirtualAddress(), sizeof(verts), 16};
    g.list->IASetVertexBuffers(0, 1, &vbv);
    if (indexed) {
      D3D12_INDEX_BUFFER_VIEW ibv = {ib->GetGPUVirtualAddress(), sizeof(idx), DXGI_FORMAT_R16_UINT};
      g.list->IASetIndexBuffer(&ibv);
      if (indirect) g.list->ExecuteIndirect(sig_idx, 2, args, 64, nullptr, 0);
      else g.list->DrawIndexedInstanced(3, 1, 2, 4, 0);
    } else if (indirect) {
      g.list->ExecuteIndirect(sig_draw, 2, args, 0, nullptr, 0);
    } else {
      g.list->DrawInstanced(3, 1, 4, 0);
    }
    D3D12_RESOURCE_BARRIER b = transition(arr, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b);
    for (UINT sl = 0; sl < 2; sl++) {
      D3D12_TEXTURE_COPY_LOCATION ld = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
      ld.PlacedFootprint = lf[sl];
      D3D12_TEXTURE_COPY_LOCATION ls = {arr, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
      ls.SubresourceIndex = sl;
      g.list->CopyTextureRegion(&ld, 0, 0, 0, &ls, nullptr);
    }
    b = transition(arr, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g.list->ResourceBarrier(1, &b);
    g.submit_and_wait();
    uint8_t *lm = nullptr;
    HR(readback->Map(0, nullptr, (void **)&lm));
    const uint8_t *p0 = lm + lf[0].Offset + 5 * lf[0].Footprint.RowPitch + 20;
    const uint8_t *p1 = lm + lf[1].Offset + 11 * lf[1].Footprint.RowPitch + 40;
    CHECK(!memcmp(p0, want0, 4) && !memcmp(p1, want1, 4),
          "%s through a geometry shader: slice 0 = %u,%u,%u,%u, slice 1 = %u,%u,%u,%u (want %u,%u,%u,%u and %u,%u,%u,%u)",
          what, p0[0], p0[1], p0[2], p0[3], p1[0], p1[1], p1[2], p1[3], want0[0], want0[1], want0[2], want0[3], want1[0],
          want1[1], want1[2], want1[3]);
    readback->Unmap(0, nullptr);
  };
  const float c1[8] = {1, 0, 0, 1, 0, 1, 0, 1};
  const uint8_t red[4] = {255, 0, 0, 255}, green[4] = {0, 255, 0, 255};
  run(false, false, c1, "DrawInstanced", red, green);
  const float c2[8] = {0, 0, 1, 1, 1, 1, 1, 1};
  const uint8_t blue[4] = {0, 0, 255, 255}, white[4] = {255, 255, 255, 255};
  run(true, false, c2, "DrawIndexedInstanced", blue, white);
  run(false, true, c2, "ExecuteIndirect draw", blue, white);
  run(true, true, c1, "ExecuteIndirect indexed draw", red, green);

  {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC rpd = pd;
    rpd.VS = {gs_rtidx_vs, gs_rtidx_vs_len};
    rpd.GS = {gs_rtidx_gs, gs_rtidx_gs_len};
    rpd.PS = {gs_rtidx_ps, gs_rtidx_ps_len};
    ID3D12PipelineState *rpso = nullptr;
    HR(g.dev->CreateGraphicsPipelineState(&rpd, __uuidof(ID3D12PipelineState), (void **)&rpso));
    const float quad[4][4] = {{-1, 1, 0, 0}, {1, 1, 1, 0}, {-1, -1, 0, 1}, {1, -1, 1, 1}};
    ID3D12Resource *qvb = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(quad), D3D12_RESOURCE_STATE_GENERIC_READ);
    HR(qvb->Map(0, nullptr, &m));
    memcpy(m, quad, sizeof(quad));
    qvb->Unmap(0, nullptr);
    const uint32_t qargs[4] = {4, 2, 0, 0};
    ID3D12Resource *qei = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 64, D3D12_RESOURCE_STATE_GENERIC_READ);
    HR(qei->Map(0, nullptr, &m));
    memcpy(m, qargs, sizeof(qargs));
    qei->Unmap(0, nullptr);
    for (int indirect = 0; indirect < 2; indirect++) {
      const float *cols = indirect ? c2 : c1;
      const uint8_t *w0 = indirect ? blue : red, *w1 = indirect ? white : green;
      g.begin();
      const float black[4] = {0, 0, 0, 0};
      g.list->ClearRenderTargetView(rtv, black, 0, nullptr);
      g.list->SetPipelineState(rpso);
      g.list->SetGraphicsRootSignature(root);
      g.list->SetGraphicsRoot32BitConstants(0, 8, cols, 0);
      g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
      D3D12_VIEWPORT vp = {0, 0, 16, 16, 0, 1};
      D3D12_RECT sc = {0, 0, 16, 16};
      g.list->RSSetViewports(1, &vp);
      g.list->RSSetScissorRects(1, &sc);
      g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
      D3D12_VERTEX_BUFFER_VIEW vbv = {qvb->GetGPUVirtualAddress(), sizeof(quad), 16};
      g.list->IASetVertexBuffers(0, 1, &vbv);
      if (indirect) g.list->ExecuteIndirect(sig_draw, 1, qei, 0, nullptr, 0);
      else g.list->DrawInstanced(4, 2, 0, 0);
      D3D12_RESOURCE_BARRIER b = transition(arr, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
      g.list->ResourceBarrier(1, &b);
      for (UINT sl = 0; sl < 2; sl++) {
        D3D12_TEXTURE_COPY_LOCATION ld = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        ld.PlacedFootprint = lf[sl];
        D3D12_TEXTURE_COPY_LOCATION ls = {arr, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        ls.SubresourceIndex = sl;
        g.list->CopyTextureRegion(&ld, 0, 0, 0, &ls, nullptr);
      }
      b = transition(arr, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      g.list->ResourceBarrier(1, &b);
      g.submit_and_wait();
      uint8_t *lm = nullptr;
      HR(readback->Map(0, nullptr, (void **)&lm));
      const uint8_t *p0 = lm + lf[0].Offset + 5 * lf[0].Footprint.RowPitch + 20;
      const uint8_t *p1 = lm + lf[1].Offset + 11 * lf[1].Footprint.RowPitch + 40;
      CHECK(!memcmp(p0, w0, 4) && !memcmp(p1, w1, 4),
            "pass-through GS (%s): slice 0 = %u,%u,%u,%u, slice 1 = %u,%u,%u,%u (want %u,%u,%u,%u and %u,%u,%u,%u)",
            indirect ? "ExecuteIndirect" : "DrawInstanced", p0[0], p0[1], p0[2], p0[3], p1[0], p1[1], p1[2], p1[3],
            w0[0], w0[1], w0[2], w0[3], w1[0], w1[1], w1[2], w1[3]);
      readback->Unmap(0, nullptr);
    }

    {
      D3D12_RESOURCE_DESC td3 = {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 0, 16, 16, 2, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
      ID3D12Resource *vol = nullptr;
      HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td3, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                        __uuidof(ID3D12Resource), (void **)&vol));
      D3D12_DESCRIPTOR_HEAP_DESC rh3 = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
      ID3D12DescriptorHeap *rheap3 = nullptr;
      HR(g.dev->CreateDescriptorHeap(&rh3, __uuidof(ID3D12DescriptorHeap), (void **)&rheap3));
      D3D12_CPU_DESCRIPTOR_HANDLE rtv3 = cpu_start(rheap3);
      D3D12_RENDER_TARGET_VIEW_DESC rv3 = {};
      rv3.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      rv3.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
      rv3.Texture3D.MipSlice = 0;
      rv3.Texture3D.FirstWSlice = 0;
      rv3.Texture3D.WSize = 2;
      g.dev->CreateRenderTargetView(vol, &rv3, rtv3);
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT lf3 = {};
      UINT64 total3 = 0;
      g.dev->GetCopyableFootprints(&td3, 0, 1, 0, &lf3, nullptr, nullptr, &total3);
      ID3D12Resource *rb3 = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, total3, D3D12_RESOURCE_STATE_COPY_DEST);
      for (int indirect = 0; indirect < 2; indirect++) {
        const float *cols = indirect ? c2 : c1;
        const uint8_t *w0 = indirect ? blue : red, *w1 = indirect ? white : green;
        g.begin();
        const float black[4] = {0, 0, 0, 0};
        g.list->ClearRenderTargetView(rtv3, black, 0, nullptr);
        g.list->SetPipelineState(rpso);
        g.list->SetGraphicsRootSignature(root);
        g.list->SetGraphicsRoot32BitConstants(0, 8, cols, 0);
        g.list->OMSetRenderTargets(1, &rtv3, FALSE, nullptr);
        D3D12_VIEWPORT vp = {0, 0, 16, 16, 0, 1};
        D3D12_RECT sc = {0, 0, 16, 16};
        g.list->RSSetViewports(1, &vp);
        g.list->RSSetScissorRects(1, &sc);
        g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        D3D12_VERTEX_BUFFER_VIEW vbv = {qvb->GetGPUVirtualAddress(), sizeof(quad), 16};
        g.list->IASetVertexBuffers(0, 1, &vbv);
        if (indirect) g.list->ExecuteIndirect(sig_draw, 1, qei, 0, nullptr, 0);
        else g.list->DrawInstanced(4, 2, 0, 0);
        D3D12_RESOURCE_BARRIER b = transition(vol, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        g.list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION ld = {rb3, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        ld.PlacedFootprint = lf3;
        D3D12_TEXTURE_COPY_LOCATION ls = {vol, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        ls.SubresourceIndex = 0;
        g.list->CopyTextureRegion(&ld, 0, 0, 0, &ls, nullptr);
        b = transition(vol, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        g.list->ResourceBarrier(1, &b);
        g.submit_and_wait();
        uint8_t *lm = nullptr;
        HR(rb3->Map(0, nullptr, (void **)&lm));
        const size_t slice_stride = (size_t)lf3.Footprint.RowPitch * lf3.Footprint.Height;
        const uint8_t *p0 = lm + lf3.Offset + 5 * lf3.Footprint.RowPitch + 20;
        const uint8_t *p1 = lm + lf3.Offset + slice_stride + 11 * lf3.Footprint.RowPitch + 40;
        CHECK(!memcmp(p0, w0, 4) && !memcmp(p1, w1, 4),
              "pass-through GS Texture3D (%s): slice 0 = %u,%u,%u,%u, slice 1 = %u,%u,%u,%u (want %u,%u,%u,%u and %u,%u,%u,%u)",
              indirect ? "ExecuteIndirect" : "DrawInstanced", p0[0], p0[1], p0[2], p0[3], p1[0], p1[1], p1[2], p1[3],
              w0[0], w0[1], w0[2], w0[3], w1[0], w1[1], w1[2], w1[3]);
        rb3->Unmap(0, nullptr);
      }

      {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC apd = rpd;
        auto &rt0 = apd.BlendState.RenderTarget[0];
        rt0.BlendEnable = TRUE;
        rt0.SrcBlend = D3D12_BLEND_ONE;
        rt0.DestBlend = D3D12_BLEND_ONE;
        rt0.BlendOp = D3D12_BLEND_OP_ADD;
        rt0.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt0.DestBlendAlpha = D3D12_BLEND_ONE;
        rt0.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        ID3D12PipelineState *apso = nullptr;
        HR(g.dev->CreateGraphicsPipelineState(&apd, __uuidof(ID3D12PipelineState), (void **)&apso));
        const float qcol[8] = {0.25f, 0.0f, 0.0f, 0.25f, 0.0f, 0.25f, 0.0f, 0.25f};
        for (int indirect = 0; indirect < 2; indirect++) {
          g.begin();
          const float black[4] = {0, 0, 0, 0};
          g.list->ClearRenderTargetView(rtv3, black, 0, nullptr);
          g.list->SetPipelineState(apso);
          g.list->SetGraphicsRootSignature(root);
          g.list->SetGraphicsRoot32BitConstants(0, 8, qcol, 0);
          g.list->OMSetRenderTargets(1, &rtv3, FALSE, nullptr);
          D3D12_VIEWPORT vp = {0, 0, 16, 16, 0, 1};
          D3D12_RECT sc = {0, 0, 16, 16};
          g.list->RSSetViewports(1, &vp);
          g.list->RSSetScissorRects(1, &sc);
          g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
          D3D12_VERTEX_BUFFER_VIEW vbv = {qvb->GetGPUVirtualAddress(), sizeof(quad), 16};
          g.list->IASetVertexBuffers(0, 1, &vbv);
          if (indirect) g.list->ExecuteIndirect(sig_draw, 1, qei, 0, nullptr, 0);
          else g.list->DrawInstanced(4, 2, 0, 0);
          D3D12_RESOURCE_BARRIER b = transition(vol, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
          g.list->ResourceBarrier(1, &b);
          D3D12_TEXTURE_COPY_LOCATION ld = {rb3, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
          ld.PlacedFootprint = lf3;
          D3D12_TEXTURE_COPY_LOCATION ls = {vol, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
          ls.SubresourceIndex = 0;
          g.list->CopyTextureRegion(&ld, 0, 0, 0, &ls, nullptr);
          b = transition(vol, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
          g.list->ResourceBarrier(1, &b);
          g.submit_and_wait();
          uint8_t *lm = nullptr;
          HR(rb3->Map(0, nullptr, (void **)&lm));
          const size_t slice_stride = (size_t)lf3.Footprint.RowPitch * lf3.Footprint.Height;
          const uint8_t *p0 = lm + lf3.Offset + 5 * lf3.Footprint.RowPitch + 20;
          const uint8_t *p1 = lm + lf3.Offset + slice_stride + 11 * lf3.Footprint.RowPitch + 40;
          const bool ok0 = p0[0] >= 62 && p0[0] <= 66 && p0[1] == 0 && p0[2] == 0 && p0[3] >= 62 && p0[3] <= 66;
          const bool ok1 = p1[0] == 0 && p1[1] >= 62 && p1[1] <= 66 && p1[2] == 0 && p1[3] >= 62 && p1[3] <= 66;
          CHECK(ok0 && ok1,
                "instanced GS additive blend (%s): slice 0 = %u,%u,%u,%u, slice 1 = %u,%u,%u,%u (want ~64,0,0,64 and 0,64,0,64)",
                indirect ? "ExecuteIndirect" : "DrawInstanced", p0[0], p0[1], p0[2], p0[3], p1[0], p1[1], p1[2], p1[3]);
          rb3->Unmap(0, nullptr);
        }
        apso->Release();
      }
      rb3->Release();
      rheap3->Release();
      vol->Release();
    }
    qei->Release();
    qvb->Release();
    rpso->Release();
  }

  {
    D3D12_ROOT_PARAMETER crp[2] = {};
    crp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    crp[0].Descriptor = {0, 0};
    crp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    crp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    crp[1].Descriptor = {0, 0};
    crp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_GEOMETRY;
    ID3D12RootSignature *croot = make_root_signature(
        g.dev, {2, crp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
    D3D12_INPUT_ELEMENT_DESC cels[3] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1},
    };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC cpd = pd;
    cpd.pRootSignature = croot;
    cpd.VS = {gs_cube_vs, gs_cube_vs_len};
    cpd.GS = {gs_cube_gs, gs_cube_gs_len};
    cpd.PS = {gs_cube_ps, gs_cube_ps_len};
    cpd.InputLayout = {cels, 3};
    cpd.RasterizerState.DepthClipEnable = TRUE;
    ID3D12PipelineState *cpso = nullptr;
    HR(g.dev->CreateGraphicsPipelineState(&cpd, __uuidof(ID3D12PipelineState), (void **)&cpso));

    D3D12_RESOURCE_DESC cd = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 16, 16, 6, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                              D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ID3D12Resource *cube = nullptr;
    HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &cd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&cube));
    D3D12_DESCRIPTOR_HEAP_DESC crh = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    ID3D12DescriptorHeap *crheap = nullptr;
    HR(g.dev->CreateDescriptorHeap(&crh, __uuidof(ID3D12DescriptorHeap), (void **)&crheap));
    D3D12_CPU_DESCRIPTOR_HANDLE crtv = cpu_start(crheap);
    D3D12_RENDER_TARGET_VIEW_DESC crv = {};
    crv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    crv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
    crv.Texture2DArray.ArraySize = 6;
    g.dev->CreateRenderTargetView(cube, &crv, crtv);

    struct CVert { float x, y, z, r, g, b, a; };
    const CVert cverts[3] = {
        {-1.f,  1.f, 0.f, 0.5f, 1.0f, 0.25f, 1.0f},
        { 3.f,  1.f, 0.f, 0.5f, 1.0f, 0.25f, 1.0f},
        {-1.f, -3.f, 0.f, 0.5f, 1.0f, 0.25f, 1.0f},
    };
    const uint16_t cidx[3] = {0, 1, 2};

    const float ioffs[3][4] = {{0, 0, 999.f, 0}, {0, 0, 10.f, 0}, {0, 0, 30.f, 0}};
    ID3D12Resource *cvb = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(cverts), D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource *civb = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(ioffs), D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource *cib = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(cidx), D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource *vcb = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource *gcb = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 1024, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource *cei = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 64, D3D12_RESOURCE_STATE_GENERIC_READ);
    HR(cvb->Map(0, nullptr, &m)); memcpy(m, cverts, sizeof(cverts)); cvb->Unmap(0, nullptr);
    HR(civb->Map(0, nullptr, &m)); memcpy(m, ioffs, sizeof(ioffs)); civb->Unmap(0, nullptr);
    HR(cib->Map(0, nullptr, &m)); memcpy(m, cidx, sizeof(cidx)); cib->Unmap(0, nullptr);
    const float tint[4] = {2.0f, 0.5f, 2.0f, 1.0f};
    HR(vcb->Map(0, nullptr, &m)); memset(m, 0, 256); memcpy(m, tint, sizeof(tint)); vcb->Unmap(0, nullptr);
    const float centers[6] = {10.f, 30.f, 10.f, 99.f, 10.f, 99.f};
    const bool expect_hit[6] = {true, true, true, false, true, false};
    float gbuf[53 * 4] = {};
    for (int f = 0; f < 6; f++) {

      float *r = &gbuf[(29 + f * 4) * 4];
      r[0] = 1.f; r[1] = 0.f; r[2] = 0.f; r[3] = 0.f;
      r[4] = 0.f; r[5] = 1.f; r[6] = 0.f; r[7] = 0.f;
      r[8] = 0.f; r[9] = 0.f; r[10] = 1.f; r[11] = 0.f;
      r[12] = 0.f; r[13] = 0.f; r[14] = 0.5f - centers[f]; r[15] = 1.f;
    }
    HR(gcb->Map(0, nullptr, &m)); memset(m, 0, 1024); memcpy(m, gbuf, sizeof(gbuf)); gcb->Unmap(0, nullptr);
    const uint32_t cei_args[5] = {3, 2, 0, 0, 1};
    HR(cei->Map(0, nullptr, &m)); memcpy(m, cei_args, sizeof(cei_args)); cei->Unmap(0, nullptr);

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT clf[6];
    UINT64 ctotal = 0;
    g.dev->GetCopyableFootprints(&cd, 0, 6, 0, clf, nullptr, nullptr, &ctotal);
    ID3D12Resource *crb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, ctotal, D3D12_RESOURCE_STATE_COPY_DEST);
    for (int indirect = 0; indirect < 2; indirect++) {
      g.begin();
      const float black[4] = {0, 0, 0, 0};
      g.list->ClearRenderTargetView(crtv, black, 0, nullptr);
      g.list->SetPipelineState(cpso);
      g.list->SetGraphicsRootSignature(croot);
      g.list->SetGraphicsRootConstantBufferView(0, vcb->GetGPUVirtualAddress());
      g.list->SetGraphicsRootConstantBufferView(1, gcb->GetGPUVirtualAddress());
      g.list->OMSetRenderTargets(1, &crtv, FALSE, nullptr);
      D3D12_VIEWPORT vp = {0, 0, 16, 16, 0, 1};
      D3D12_RECT sc = {0, 0, 16, 16};
      g.list->RSSetViewports(1, &vp);
      g.list->RSSetScissorRects(1, &sc);
      g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      D3D12_VERTEX_BUFFER_VIEW vbvs[2] = {
          {cvb->GetGPUVirtualAddress(), sizeof(cverts), sizeof(CVert)},
          {civb->GetGPUVirtualAddress(), sizeof(ioffs), 16},
      };
      g.list->IASetVertexBuffers(0, 2, vbvs);
      D3D12_INDEX_BUFFER_VIEW ibv = {cib->GetGPUVirtualAddress(), sizeof(cidx), DXGI_FORMAT_R16_UINT};
      g.list->IASetIndexBuffer(&ibv);
      if (indirect) g.list->ExecuteIndirect(sig_idx, 1, cei, 0, nullptr, 0);
      else g.list->DrawIndexedInstanced(3, 2, 0, 0, 1);
      D3D12_RESOURCE_BARRIER b = transition(cube, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
      g.list->ResourceBarrier(1, &b);
      for (UINT sl = 0; sl < 6; sl++) {
        D3D12_TEXTURE_COPY_LOCATION ld = {crb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        ld.PlacedFootprint = clf[sl];
        D3D12_TEXTURE_COPY_LOCATION ls = {cube, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        ls.SubresourceIndex = sl;
        g.list->CopyTextureRegion(&ld, 0, 0, 0, &ls, nullptr);
      }
      b = transition(cube, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      g.list->ResourceBarrier(1, &b);
      g.submit_and_wait();
      uint8_t *lm = nullptr;
      HR(crb->Map(0, nullptr, (void **)&lm));
      for (int sl = 0; sl < 6; sl++) {
        const uint8_t *px = lm + clf[sl].Offset + 8 * clf[sl].Footprint.RowPitch + 8 * 4;
        if (expect_hit[sl]) {

          const uint8_t want_b = (sl == 1) ? 191 : 128;
          CHECK(px[0] == 255 && px[1] >= 127 && px[1] <= 128 && px[2] >= want_b - 1 && px[2] <= want_b + 1 && px[3] == 255,
                "cubemap GS (%s) slice %d = %u,%u,%u,%u (want 255,128,%u,255)",
                indirect ? "ExecuteIndirect" : "DrawIndexedInstanced", sl, px[0], px[1], px[2], px[3], want_b);
        } else {
          CHECK(px[0] == 0 && px[1] == 0 && px[2] == 0 && px[3] == 0,
                "cubemap GS (%s) culled slice %d = %u,%u,%u,%u (want 0,0,0,0)",
                indirect ? "ExecuteIndirect" : "DrawIndexedInstanced", sl, px[0], px[1], px[2], px[3]);
        }
      }
      crb->Unmap(0, nullptr);
    }
    crb->Release();
    cei->Release();
    gcb->Release();
    vcb->Release();
    cib->Release();
    civb->Release();
    cvb->Release();
    crheap->Release();
    cube->Release();
    cpso->Release();
    croot->Release();
  }

  pd.VS = {gspt_vs, gspt_vs_len};
  pd.GS = {gspt_gs, gspt_gs_len};
  pd.PS = {gspt_ps, gspt_ps_len};
  pd.InputLayout = {};
  pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  pd.pRootSignature = root;
  ID3D12PipelineState *ppso = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&ppso));
  D3D12_RESOURCE_DESC pt = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 64, 64, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ID3D12Resource *ptex = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &pt, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&ptex));
  g.dev->CreateRenderTargetView(ptex, nullptr, rtv);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT pf;
  UINT64 ptotal = 0;
  g.dev->GetCopyableFootprints(&pt, 0, 1, 0, &pf, nullptr, nullptr, &ptotal);
  ID3D12Resource *prb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, ptotal, D3D12_RESOURCE_STATE_COPY_DEST);
  const uint32_t pargs[4] = {4096, 1, 0, 0};
  HR(args->Map(0, nullptr, &m));
  memcpy((uint8_t *)m + 96, pargs, sizeof(pargs));
  args->Unmap(0, nullptr);
  for (int indirect = 0; indirect < 2; indirect++) {
    g.begin();
    const float black[4] = {0, 0, 0, 0};
    g.list->ClearRenderTargetView(rtv, black, 0, nullptr);
    g.list->SetPipelineState(ppso);
    g.list->SetGraphicsRootSignature(root);
    g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp = {0, 0, 64, 64, 0, 1};
    D3D12_RECT sc = {0, 0, 64, 64};
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
    if (indirect) g.list->ExecuteIndirect(sig_draw, 1, args, 96, nullptr, 0);
    else g.list->DrawInstanced(4096, 1, 0, 0);
    D3D12_RESOURCE_BARRIER b = transition(ptex, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION ld = {prb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    ld.PlacedFootprint = pf;
    D3D12_TEXTURE_COPY_LOCATION ls = {ptex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    g.list->CopyTextureRegion(&ld, 0, 0, 0, &ls, nullptr);
    b = transition(ptex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g.list->ResourceBarrier(1, &b);
    g.submit_and_wait();
    uint8_t *lm = nullptr;
    HR(prb->Map(0, nullptr, (void **)&lm));
    int lit = 0;
    for (int y = 0; y < 64; y++)
      for (int x = 0; x < 64; x++) lit += lm[pf.Offset + y * pf.Footprint.RowPitch + x * 4] == 255;
    CHECK(lit == 4096, "%s of 4096 points through a geometry shader: %d of 4096 pixels drawn",
          indirect ? "ExecuteIndirect" : "DrawInstanced", lit);
    prb->Unmap(0, nullptr);
  }
  prb->Release();
  ptex->Release();
  ppso->Release();

  readback->Release();
  args->Release();
  sig_idx->Release();
  sig_draw->Release();
  ib->Release();
  vb->Release();
  rheap->Release();
  arr->Release();
  pso->Release();
  root->Release();
  g.release();
  return finish("m4_gs");
}
