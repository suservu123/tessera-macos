#include "test_common.hpp"
#include "vsmraster_ps66.h"
#include "vsmraster_vs.h"

#include <cmath>
#include <cstring>

int main() {
  const UINT W = 64, H = 64, SLICES = 2, N = 16;
  Gpu g;
  HR(g.init());
  D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0},
                                      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 1}};
  D3D12_ROOT_PARAMETER rp = {};
  rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  rp.DescriptorTable = {2, ranges};
  D3D12_STATIC_SAMPLER_DESC ss = {};
  ss.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
  ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  ss.MaxLOD = D3D12_FLOAT32_MAX;
  ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  ID3D12RootSignature *root = make_root_signature(g.dev, {1, &rp, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
  pd.pRootSignature = root;
  pd.VS = {vsmraster_vs, vsmraster_vs_len};
  pd.PS = {vsmraster_ps66, vsmraster_ps66_len};
  pd.SampleMask = UINT_MAX;
  pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pd.RasterizerState.DepthClipEnable = TRUE;
  pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pd.NumRenderTargets = 0;
  pd.SampleDesc.Count = 1;
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso));

  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, SLICES, 1, DXGI_FORMAT_R32_UINT, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  ID3D12Resource *tex = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&tex));
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  D3D12_DESCRIPTOR_HEAP_DESC chd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
  ID3D12DescriptorHeap *heap = nullptr, *cheap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap));
  HR(g.dev->CreateDescriptorHeap(&chd, __uuidof(ID3D12DescriptorHeap), (void **)&cheap));
  D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
  ud.Format = DXGI_FORMAT_R32_UINT;
  ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
  ud.Texture2DArray.ArraySize = SLICES;
  g.dev->CreateUnorderedAccessView(tex, nullptr, &ud, cpu_start(heap));
  g.dev->CreateUnorderedAccessView(tex, nullptr, &ud, cpu_start(cheap));

  const UINT MIPS = 7;
  D3D12_RESOURCE_DESC md = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 64, 64, 1, MIPS, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
  ID3D12Resource *mask = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&mask));
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT mfp[MIPS] = {};
  UINT64 mtotal = 0;
  g.dev->GetCopyableFootprints(&md, 0, MIPS, 0, mfp, nullptr, nullptr, &mtotal);
  ID3D12Resource *mup = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, mtotal, D3D12_RESOURCE_STATE_GENERIC_READ);
  uint8_t *mm = nullptr;
  HR(mup->Map(0, nullptr, (void **)&mm));
  for (UINT l = 0; l < MIPS; l++)
    for (UINT y = 0; y < mfp[l].Footprint.Height; y++)
      for (UINT x = 0; x < mfp[l].Footprint.Width; x++)
        *(uint32_t *)(mm + mfp[l].Offset + y * mfp[l].Footprint.RowPitch + x * 4) =
            (l == 0 ? ((x + y) & 1) * 255u : 128u) << 24;
  mup->Unmap(0, nullptr);
  D3D12_CPU_DESCRIPTOR_HANDLE srvh = cpu_start(heap);
  srvh.ptr += g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  g.dev->CreateShaderResourceView(mask, nullptr, srvh);

  ID3D12Resource *views = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 4096, D3D12_RESOURCE_STATE_GENERIC_READ);
  float *vf = nullptr;
  HR(views->Map(0, nullptr, (void **)&vf));
  for (UINT k = 0; k < 1024; k++) vf[k] = 1.0f;
  views->Unmap(0, nullptr);
  D3D12_SHADER_RESOURCE_VIEW_DESC vd = {};
  vd.Format = DXGI_FORMAT_UNKNOWN;
  vd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  vd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  vd.Buffer = {0, 2, 16, D3D12_BUFFER_SRV_FLAG_NONE};
  srvh.ptr += g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  g.dev->CreateShaderResourceView(views, &vd, srvh);
  g.begin();
  for (UINT l = 0; l < MIPS; l++) {
    D3D12_TEXTURE_COPY_LOCATION dst = {mask, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    dst.SubresourceIndex = l;
    D3D12_TEXTURE_COPY_LOCATION src = {mup, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    src.PlacedFootprint = mfp[l];
    g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  }
  D3D12_RESOURCE_BARRIER mb = transition(mask, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  g.list->ResourceBarrier(1, &mb);
  g.submit_and_wait();

  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[SLICES] = {};
  UINT64 total = 0;
  g.dev->GetCopyableFootprints(&td, 0, SLICES, 0, fp, nullptr, nullptr, &total);
  ID3D12Resource *readback = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);

  D3D12_INDIRECT_ARGUMENT_DESC arg = {D3D12_INDIRECT_ARGUMENT_TYPE_DRAW};
  D3D12_COMMAND_SIGNATURE_DESC sd = {sizeof(D3D12_DRAW_ARGUMENTS), 1, &arg, 0};
  ID3D12CommandSignature *sig = nullptr;
  HR(g.dev->CreateCommandSignature(&sd, nullptr, __uuidof(ID3D12CommandSignature), (void **)&sig));
  ID3D12Resource *args = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ);
  D3D12_DRAW_ARGUMENTS *a = nullptr;
  HR(args->Map(0, nullptr, (void **)&a));
  a[0] = {6, N, 0, 5};
  args->Unmap(0, nullptr);

  uint32_t want[SLICES][H][W] = {};
  for (UINT i = 0; i < N; i++) {
    if (i == 6) continue;
    for (UINT y = 0; y < 8; y++)
      for (UINT x = (i == 5 ? 4 : 0); x < 8; x++) {

        float d = (float)(0.05 + 0.03 * i + 2e-5 * (x + 0.5 - 4) + 1e-5 * (y + 0.5 - 4));
        uint32_t u;
        memcpy(&u, &d, 4);
        if ((x + y) & 1) want[1][(i / 8) * 8 + y][(i % 8) * 8 + x] = u;
      }
  }

  for (int mode = 0; mode < 2; mode++) {
    g.begin();
    ID3D12DescriptorHeap *heaps[] = {heap};
    g.list->SetDescriptorHeaps(1, heaps);
    const UINT zero[4] = {};
    g.list->ClearUnorderedAccessViewUint(gpu_start(heap), cpu_start(cheap), tex, zero, 0, nullptr);
    D3D12_RESOURCE_BARRIER ub = {};
    ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    ub.UAV.pResource = tex;
    g.list->ResourceBarrier(1, &ub);
    g.list->SetPipelineState(pso);
    g.list->SetGraphicsRootSignature(root);
    g.list->SetGraphicsRootDescriptorTable(0, gpu_start(heap));
    g.list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
    D3D12_VIEWPORT vp = {0, 0, 512, 512, 0, 1};
    g.list->RSSetViewports(1, &vp);
    D3D12_RECT sc = {0, 0, 512, 512};
    g.list->RSSetScissorRects(1, &sc);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    if (mode == 0) g.list->DrawInstanced(6, N, 0, 5);
    else g.list->ExecuteIndirect(sig, 1, args, 0, nullptr, 0);
    D3D12_RESOURCE_BARRIER b = transition(tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b);
    for (UINT s = 0; s < SLICES; s++) {
      D3D12_TEXTURE_COPY_LOCATION dst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
      dst.PlacedFootprint = fp[s];
      D3D12_TEXTURE_COPY_LOCATION src = {tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
      src.SubresourceIndex = s;
      g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    b = transition(tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g.list->ResourceBarrier(1, &b);
    g.submit_and_wait();
    uint8_t *m = nullptr;
    HR(readback->Map(0, nullptr, (void **)&m));
    UINT bad = 0;
    uint32_t max_ulps = 0;
    for (UINT s = 0; s < SLICES; s++)
      for (UINT y = 0; y < H; y++)
        for (UINT x = 0; x < W; x++) {
          uint32_t got;
          memcpy(&got, m + fp[s].Offset + y * fp[s].Footprint.RowPitch + x * 4, 4);
          float gf, wf;
          memcpy(&gf, &got, 4);
          memcpy(&wf, &want[s][y][x], 4);

          const uint32_t ulps = got > want[s][y][x] ? got - want[s][y][x] : want[s][y][x] - got;
          if (want[s][y][x]) max_ulps = ulps > max_ulps ? ulps : max_ulps;
          bool ok = want[s][y][x] ? ulps <= 64 : got == 0;
          if (!ok && bad++ < 6)
            printf("  %s: slice %u texel %u,%u (page %u) got %08x (%g) want %08x\n", mode ? "indirect" : "direct", s, x, y,
                   (y / 8) * 8 + x / 8, got, gf, want[s][y][x]);
        }
    readback->Unmap(0, nullptr);
    CHECK(bad == 0, "%s draw, 512x512 window, huge triangles, alpha-tested InterlockedMax into array slice 1, a vertex shader read past a view: %u texels wrong, depth off by up to %u ulps",
          mode ? "ExecuteIndirect" : "direct", bad, max_ulps);
  }
  mask->Release(); mup->Release(); views->Release();
  sig->Release(); args->Release(); readback->Release(); heap->Release(); cheap->Release(); tex->Release();
  pso->Release(); root->Release();
  g.release();
  return finish("m4_vsmraster");
}
