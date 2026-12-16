#include "test_common.hpp"
#include "listinc_cs.h"
#include "mesh_ps.h"
#include "mesh_vs.h"
#include "triangle_ps.h"
#include "triangle_vs.h"

#include <cstring>

struct MeshVertex {
  float x, y, z;
  float r, g, b, a;
};

int main() {
  Gpu g;
  HR(g.init());
  ID3D12GraphicsCommandList5 *list5 = nullptr;
  HR(g.list->QueryInterface(__uuidof(ID3D12GraphicsCommandList5), (void **)&list5));

  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS6 opt6 = {};
    HR(g.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &opt6, sizeof(opt6)));
    CHECK(opt6.VariableShadingRateTier >= D3D12_VARIABLE_SHADING_RATE_TIER_1 && opt6.AdditionalShadingRatesSupported,
          "Test 1a: D3D12_OPTIONS6 VRS Tier=%d additional=%d", (int)opt6.VariableShadingRateTier,
          (int)opt6.AdditionalShadingRatesSupported);
  }

  const UINT W = 64, H = 64;
  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC rtd = {};
  rtd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  rtd.Width = W;
  rtd.Height = H;
  rtd.DepthOrArraySize = 1;
  rtd.MipLevels = 1;
  rtd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  rtd.SampleDesc.Count = 1;
  rtd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  ID3D12Resource *rt = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rtd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&rt));
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT rtfp = {};
  UINT64 rttotal = 0;
  g.dev->GetCopyableFootprints(&rtd, 0, 1, 0, &rtfp, nullptr, nullptr, &rttotal);
  ID3D12Resource *rt_rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, rttotal, D3D12_RESOURCE_STATE_COPY_DEST);

  D3D12_RESOURCE_DESC dsd = rtd;
  dsd.Format = DXGI_FORMAT_D32_FLOAT;
  dsd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  ID3D12Resource *dsv_tex = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dsd, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&dsv_tex));

  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ID3D12DescriptorHeap *rtv_heap = nullptr, *dsv_heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtv_heap));
  hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&dsv_heap));
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_start(rtv_heap), dsv = cpu_start(dsv_heap);
  g.dev->CreateRenderTargetView(rt, nullptr, rtv);
  g.dev->CreateDepthStencilView(dsv_tex, nullptr, dsv);

  auto read_pixel = [&](UINT px, UINT py, uint8_t out[4]) -> void {
    g.begin();
    auto b1 = transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b1);
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = rt;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = rt_rb;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = rtfp;
    g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    auto b2 = transition(rt, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g.list->ResourceBarrier(1, &b2);
    g.submit_and_wait();
    uint8_t *m = nullptr;
    if (SUCCEEDED(rt_rb->Map(0, nullptr, (void **)&m)) && m) {
      memcpy(out, m + py * rtfp.Footprint.RowPitch + px * 4, 4);
      rt_rb->Unmap(0, nullptr);
    }
  };

  D3D12_ROOT_PARAMETER tri_p = {};
  tri_p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  tri_p.Constants = {0, 0, 4};
  tri_p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  ID3D12RootSignature *tri_root = make_root_signature(g.dev, {1, &tri_p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_GRAPHICS_PIPELINE_STATE_DESC tpd = {};
  tpd.pRootSignature = tri_root;
  tpd.VS = {triangle_vs, triangle_vs_len};
  tpd.PS = {triangle_ps, triangle_ps_len};
  tpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  tpd.SampleMask = UINT_MAX;
  tpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  tpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  tpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  tpd.NumRenderTargets = 1;
  tpd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  tpd.SampleDesc.Count = 1;
  ID3D12PipelineState *tri_pso = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&tpd, __uuidof(ID3D12PipelineState), (void **)&tri_pso));

  D3D12_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
  D3D12_RECT sc = {0, 0, (LONG)W, (LONG)H};
  const float black[4] = {0, 0, 0, 1};
  const float green[4] = {0, 1, 0, 1};
  const float red[4] = {1, 0, 0, 1};
  const float blue[4] = {0, 0, 1, 1};

  {
    g.begin();
    g.list->ClearRenderTargetView(rtv, black, 0, nullptr);
    g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    list5->RSSetShadingRate(D3D12_SHADING_RATE_2X2, nullptr);
    list5->RSSetShadingRateImage(nullptr);
    g.list->SetPipelineState(tri_pso);
    g.list->SetGraphicsRootSignature(tri_root);
    g.list->SetGraphicsRoot32BitConstants(0, 4, green, 0);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->DrawInstanced(3, 1, 0, 0);
    list5->RSSetShadingRate(D3D12_SHADING_RATE_1X1, nullptr);
    g.submit_and_wait();
    uint8_t px[4] = {};
    read_pixel(32, 32, px);
    CHECK(px[0] == 0 && px[1] == 255 && px[2] == 0, "Test 1b: VRS 2x2 draw pixel=(%u,%u,%u)", px[0], px[1], px[2]);
  }

  {
    ID3D12Resource *pred_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_COMMON);
    const D3D12_GPU_VIRTUAL_ADDRESS pva = pred_buf->GetGPUVirtualAddress();

    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER wip[4] = {
        {pva + 0, 0u}, {pva + 4, 0u}, {pva + 8, 1u}, {pva + 12, 0u},
    };
    g.begin();
    list5->WriteBufferImmediate(4, wip, nullptr);
    auto bp = transition(pred_buf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PREDICATION);
    g.list->ResourceBarrier(1, &bp);
    g.list->ClearRenderTargetView(rtv, black, 0, nullptr);
    g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    g.list->SetPipelineState(tri_pso);
    g.list->SetGraphicsRootSignature(tri_root);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    g.list->SetPredication(pred_buf, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    g.list->SetGraphicsRoot32BitConstants(0, 4, red, 0);
    g.list->DrawInstanced(3, 1, 0, 0);
    g.list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    g.submit_and_wait();
    uint8_t px[4] = {};
    read_pixel(32, 32, px);
    CHECK(px[0] == 0 && px[1] == 0 && px[2] == 0, "Test 2a: SetPredication EQUAL_ZERO(0) skipped draw: (%u,%u,%u)",
          px[0], px[1], px[2]);

    g.begin();
    g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    g.list->SetPipelineState(tri_pso);
    g.list->SetGraphicsRootSignature(tri_root);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->SetPredication(pred_buf, 8, D3D12_PREDICATION_OP_EQUAL_ZERO);
    g.list->SetGraphicsRoot32BitConstants(0, 4, green, 0);
    g.list->DrawInstanced(3, 1, 0, 0);
    g.list->SetPredication(pred_buf, 8, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
    g.list->SetGraphicsRoot32BitConstants(0, 4, red, 0);
    g.list->DrawInstanced(3, 1, 0, 0);
    g.list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    g.submit_and_wait();
    read_pixel(32, 32, px);
    CHECK(px[0] == 0 && px[1] == 255 && px[2] == 0,
          "Test 2b: SetPredication EQUAL_ZERO(1) ran & NOT_EQUAL_ZERO(1) skipped: (%u,%u,%u)", px[0], px[1], px[2]);

    g.begin();
    g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    g.list->SetPipelineState(tri_pso);
    g.list->SetGraphicsRootSignature(tri_root);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->SetPredication(pred_buf, 0, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
    g.list->SetGraphicsRoot32BitConstants(0, 4, blue, 0);
    g.list->DrawInstanced(3, 1, 0, 0);
    g.list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    g.submit_and_wait();
    read_pixel(32, 32, px);
    CHECK(px[0] == 0 && px[1] == 0 && px[2] == 255, "Test 2c: SetPredication NOT_EQUAL_ZERO(0) ran: (%u,%u,%u)",
          px[0], px[1], px[2]);

    D3D12_ROOT_PARAMETER cp[3] = {};
    cp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    cp[0].Constants = {0, 0, 2};
    cp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    cp[1].Descriptor = {0, 0};
    cp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    cp[2].Descriptor = {1, 0};
    ID3D12RootSignature *cs_root = make_root_signature(g.dev, {3, cp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    D3D12_COMPUTE_PIPELINE_STATE_DESC cpd = {cs_root, {listinc_cs, listinc_cs_len}};
    ID3D12PipelineState *cs_pso = nullptr;
    HR(g.dev->CreateComputePipelineState(&cpd, __uuidof(ID3D12PipelineState), (void **)&cs_pso));

    ID3D12Resource *csrc = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ID3D12Resource *cdst = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ID3D12Resource *cup = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource *crb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 256, D3D12_RESOURCE_STATE_COPY_DEST);
    uint32_t *um = nullptr;
    HR(cup->Map(0, nullptr, (void **)&um));
    for (int i = 0; i < 64; i++) um[i] = 0xDEADBEEFu;
    cup->Unmap(0, nullptr);

    const uint32_t kn[2] = {7u, 64u};
    g.begin();
    g.list->CopyBufferRegion(csrc, 0, cup, 0, 256);
    g.list->CopyBufferRegion(cdst, 0, cup, 0, 256);
    D3D12_RESOURCE_BARRIER uavb = {};
    uavb.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    g.list->ResourceBarrier(1, &uavb);
    g.list->SetPipelineState(cs_pso);
    g.list->SetComputeRootSignature(cs_root);
    g.list->SetComputeRoot32BitConstants(0, 2, kn, 0);
    g.list->SetComputeRootUnorderedAccessView(1, csrc->GetGPUVirtualAddress());
    g.list->SetComputeRootUnorderedAccessView(2, cdst->GetGPUVirtualAddress());

    g.list->SetPredication(pred_buf, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    g.list->Dispatch(1, 1, 1);
    g.list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    g.list->ResourceBarrier(1, &uavb);
    g.list->CopyBufferRegion(crb, 0, cdst, 0, 256);
    g.submit_and_wait();
    uint32_t *rm = nullptr;
    HR(crb->Map(0, nullptr, (void **)&rm));
    uint32_t v_skip = rm[0];
    crb->Unmap(0, nullptr);

    g.begin();
    g.list->SetPipelineState(cs_pso);
    g.list->SetComputeRootSignature(cs_root);
    g.list->SetComputeRoot32BitConstants(0, 2, kn, 0);
    g.list->SetComputeRootUnorderedAccessView(1, csrc->GetGPUVirtualAddress());
    g.list->SetComputeRootUnorderedAccessView(2, cdst->GetGPUVirtualAddress());

    g.list->SetPredication(pred_buf, 8, D3D12_PREDICATION_OP_EQUAL_ZERO);
    g.list->Dispatch(1, 1, 1);
    g.list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    g.list->ResourceBarrier(1, &uavb);
    g.list->CopyBufferRegion(crb, 0, cdst, 0, 256);
    g.submit_and_wait();
    HR(crb->Map(0, nullptr, (void **)&rm));
    uint32_t v_run = rm[0];
    crb->Unmap(0, nullptr);
    CHECK(v_skip == 0xDEADBEEFu && v_run != 0xDEADBEEFu,
          "Test 2d: Compute SetPredication skip=%#x run=%#x", v_skip, v_run);

    crb->Release(); cup->Release(); cdst->Release(); csrc->Release(); cs_pso->Release(); cs_root->Release(); pred_buf->Release();
  }

  {
    const UINT64 kTile = 65536;
    D3D12_HEAP_DESC hdesc = {};
    hdesc.SizeInBytes = 2 * kTile;
    hdesc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    hdesc.Alignment = kTile;
    ID3D12Heap *theap = nullptr;
    HR(g.dev->CreateHeap(&hdesc, __uuidof(ID3D12Heap), (void **)&theap));

    D3D12_RESOURCE_DESC rbd = {};
    rbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rbd.Width = kTile;
    rbd.Height = rbd.DepthOrArraySize = rbd.MipLevels = rbd.SampleDesc.Count = 1;
    rbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource *tbuf = nullptr;
    HR(g.dev->CreateReservedResource(&rbd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), (void **)&tbuf));

    D3D12_RESOURCE_DESC rtexd = {};
    rtexd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rtexd.Width = 128;
    rtexd.Height = 128;
    rtexd.DepthOrArraySize = rtexd.MipLevels = rtexd.SampleDesc.Count = 1;
    rtexd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rtexd.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
    ID3D12Resource *ttex = nullptr;
    HR(g.dev->CreateReservedResource(&rtexd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), (void **)&ttex));

    D3D12_TILED_RESOURCE_COORDINATE tc0 = {0, 0, 0, 0};
    D3D12_TILE_REGION_SIZE ts1 = {1, FALSE, 0, 0, 0};
    D3D12_TILE_RANGE_FLAGS rf = D3D12_TILE_RANGE_FLAG_NONE;
    UINT ho0 = 0, ho1 = 1, rc1 = 1;
    g.queue->UpdateTileMappings(tbuf, 1, &tc0, &ts1, theap, 1, &rf, &ho0, &rc1, D3D12_TILE_MAPPING_FLAG_NONE);
    g.queue->UpdateTileMappings(ttex, 1, &tc0, &ts1, theap, 1, &rf, &ho1, &rc1, D3D12_TILE_MAPPING_FLAG_NONE);

    ID3D12Resource *tup = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, kTile, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource *trb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, kTile, D3D12_RESOURCE_STATE_COPY_DEST);
    uint32_t *u = nullptr;
    HR(tup->Map(0, nullptr, (void **)&u));
    for (UINT i = 0; i < kTile / 4; i++) u[i] = 0xA5000000u ^ (i * 2654435761u);
    tup->Unmap(0, nullptr);

    g.begin();
    g.list->CopyTiles(tbuf, &tc0, &ts1, tup, 0, D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE);
    auto tb = transition(tbuf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &tb);
    g.list->CopyTiles(tbuf, &tc0, &ts1, trb, 0, D3D12_TILE_COPY_FLAG_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER);
    g.submit_and_wait();
    uint32_t *r = nullptr;
    HR(trb->Map(0, nullptr, (void **)&r));
    bool buf_ok = (r[0] == (0xA5000000u ^ 0u)) && (r[1234] == (0xA5000000u ^ (1234u * 2654435761u))) &&
                  (r[kTile / 4 - 1] == (0xA5000000u ^ ((UINT)(kTile / 4 - 1) * 2654435761u)));
    trb->Unmap(0, nullptr);
    CHECK(buf_ok, "Test 3a: CopyTiles reserved buffer roundtrip");

    D3D12_TILE_REGION_SIZE ts_box = {1, TRUE, 1, 1, 1};
    g.begin();
    g.list->CopyTiles(ttex, &tc0, &ts_box, tup, 0, D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE);
    auto ttb = transition(ttex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &ttb);
    g.list->CopyTiles(ttex, &tc0, &ts_box, trb, 0, D3D12_TILE_COPY_FLAG_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER);
    g.submit_and_wait();
    HR(trb->Map(0, nullptr, (void **)&r));
    bool tex_ok = (r[0] == (0xA5000000u ^ 0u)) && (r[500] == (0xA5000000u ^ (500u * 2654435761u))) &&
                  (r[kTile / 4 - 1] == (0xA5000000u ^ ((UINT)(kTile / 4 - 1) * 2654435761u)));
    trb->Unmap(0, nullptr);
    CHECK(tex_ok, "Test 3b: CopyTiles reserved 2D texture roundtrip");

    trb->Release(); tup->Release(); ttex->Release(); tbuf->Release(); theap->Release();
  }

  {
    D3D12_ROOT_PARAMETER mp = {};
    mp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    mp.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    ID3D12RootSignature *mroot =
        make_root_signature(g.dev, {1, &mp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
    D3D12_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 3, DXGI_FORMAT_R32G32_FLOAT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1},
    };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC mpd = {};
    mpd.pRootSignature = mroot;
    mpd.VS = {mesh_vs, mesh_vs_len};
    mpd.PS = {mesh_ps, mesh_ps_len};
    mpd.InputLayout = {layout, 3};
    mpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    mpd.SampleMask = UINT_MAX;
    mpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    mpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    mpd.RasterizerState.DepthClipEnable = TRUE;
    mpd.DepthStencilState.DepthEnable = TRUE;
    mpd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    mpd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    mpd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    mpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    mpd.NumRenderTargets = 1;
    mpd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    mpd.SampleDesc.Count = 1;
    ID3D12PipelineState *mpso = nullptr;
    HR(g.dev->CreateGraphicsPipelineState(&mpd, __uuidof(ID3D12PipelineState), (void **)&mpso));

    const MeshVertex verts[4] = {
        {-1.f,  1.f, 0.5f, 0.f, 1.f, 0.f, 1.f},
        { 1.f,  1.f, 0.5f, 0.f, 1.f, 0.f, 1.f},
        {-1.f, -1.f, 0.5f, 0.f, 1.f, 0.f, 1.f},
        { 1.f, -1.f, 0.5f, 0.f, 1.f, 0.f, 1.f},
    };
    const float inst_off[2] = {0.f, 0.f};
    const uint16_t indices[6] = {0, 1, 2, 2, 1, 3};
    struct Frame { float mvp[16]; float tint[4]; } frame = {{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1}, {1,1,1,1}};

    ID3D12Resource *vb = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource *ib = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource *cb = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ);
    void *m = nullptr;
    HR(vb->Map(0, nullptr, &m)); memcpy(m, verts, sizeof(verts)); vb->Unmap(0, nullptr);
    HR(ib->Map(0, nullptr, &m)); memcpy(m, indices, sizeof(indices)); memcpy((uint8_t *)m + 128, inst_off, sizeof(inst_off)); ib->Unmap(0, nullptr);
    HR(cb->Map(0, nullptr, &m)); memcpy(m, &frame, sizeof(frame)); cb->Unmap(0, nullptr);

    D3D12_INDIRECT_ARGUMENT_DESC ei_args[4] = {};
    ei_args[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW;
    ei_args[0].VertexBuffer.Slot = 0;
    ei_args[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW;
    ei_args[1].VertexBuffer.Slot = 1;
    ei_args[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW;
    ei_args[3].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
    struct EiCmd {
      D3D12_VERTEX_BUFFER_VIEW vb0;
      D3D12_VERTEX_BUFFER_VIEW vb1;
      D3D12_INDEX_BUFFER_VIEW ibv;
      D3D12_DRAW_INDEXED_ARGUMENTS draw;
    };
    D3D12_COMMAND_SIGNATURE_DESC csd = {sizeof(EiCmd), 4, ei_args, 0};
    ID3D12CommandSignature *csig = nullptr;
    HR(g.dev->CreateCommandSignature(&csd, nullptr, __uuidof(ID3D12CommandSignature), (void **)&csig));

    ID3D12Resource *arg_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, sizeof(EiCmd), D3D12_RESOURCE_STATE_GENERIC_READ);
    EiCmd cmd = {};
    cmd.vb0 = {vb->GetGPUVirtualAddress(), sizeof(verts), sizeof(MeshVertex)};
    cmd.vb1 = {ib->GetGPUVirtualAddress() + 128, sizeof(inst_off), sizeof(inst_off)};
    cmd.ibv = {ib->GetGPUVirtualAddress(), sizeof(indices), DXGI_FORMAT_R16_UINT};
    cmd.draw = {6, 1, 0, 0, 0};
    HR(arg_buf->Map(0, nullptr, &m)); memcpy(m, &cmd, sizeof(cmd)); arg_buf->Unmap(0, nullptr);

    g.begin();
    g.list->ClearRenderTargetView(rtv, black, 0, nullptr);
    g.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    g.list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    g.list->SetPipelineState(mpso);
    g.list->SetGraphicsRootSignature(mroot);
    g.list->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress());
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    g.list->ExecuteIndirect(csig, 1, arg_buf, 0, nullptr, 0);
    g.submit_and_wait();
    uint8_t px[4] = {};
    read_pixel(32, 32, px);
    CHECK(px[0] == 0 && px[1] == 255 && px[2] == 0,
          "Test 4: ExecuteIndirect VBV+IBV draw pixel=(%u,%u,%u)", px[0], px[1], px[2]);

    D3D12_RECT left_half = {0, 0, (LONG)(W / 2), (LONG)H};
    g.begin();
    g.list->ClearRenderTargetView(rtv, black, 0, nullptr);
    g.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    g.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.2f, 0, 1, &left_half);
    g.list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    g.list->SetPipelineState(mpso);
    g.list->SetGraphicsRootSignature(mroot);
    g.list->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress());
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->ExecuteIndirect(csig, 1, arg_buf, 0, nullptr, 0);
    g.submit_and_wait();
    uint8_t pL[4] = {}, pR[4] = {};
    read_pixel(16, 32, pL);
    read_pixel(48, 32, pR);
    CHECK(pL[1] == 0 && pR[1] == 255,
          "Test 5: ClearDepthStencilView sub-rect left=(%u,%u,%u) right=(%u,%u,%u)",
          pL[0], pL[1], pL[2], pR[0], pR[1], pR[2]);

    arg_buf->Release(); csig->Release(); cb->Release(); ib->Release(); vb->Release(); mpso->Release(); mroot->Release();
  }

  {
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = 4096;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource *sbuf = nullptr;
    HR(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&sbuf));
    HANDLE h1 = nullptr, h2 = nullptr;
    HR(g.dev->CreateSharedHandle(sbuf, nullptr, GENERIC_ALL, L"TesseraSharedBufTest", &h1));
    HR(g.dev->OpenSharedHandleByName(L"TesseraSharedBufTest", GENERIC_ALL, &h2));
    ID3D12Resource *opened = nullptr;
    HR(g.dev->OpenSharedHandle(h2, __uuidof(ID3D12Resource), (void **)&opened));
    CHECK(h1 != nullptr && h2 == h1 && opened != nullptr &&
              opened->GetGPUVirtualAddress() == sbuf->GetGPUVirtualAddress(),
          "Test 6: CreateSharedHandle / OpenSharedHandleByName / OpenSharedHandle VA=%#llx",
          (unsigned long long)(opened ? opened->GetGPUVirtualAddress() : 0));
    if (opened) opened->Release();
    sbuf->Release();
  }

  list5->Release(); tri_pso->Release(); tri_root->Release(); dsv_heap->Release(); rtv_heap->Release();
  dsv_tex->Release(); rt_rb->Release(); rt->Release();
  return finish("M4 VRS / Predication / CopyTiles / EI-VBV / DSV-Rects / SharedHandle");
}
