#include "test_common.hpp"
#include "formats_cs.h"
#include "layered_ps.h"
#include "layered_vs.h"
#include "texture_ps.h"
#include "texture_vs.h"
#include "uavtex_cs.h"
#include "wave_cs66.h"
#include "uavread_cs.h"
#include "uav3d_cs.h"
#include "stencilread_cs.h"
#include "vsread_vs.h"
#include "vsread_ps.h"

#include <chrono>
#include <initializer_list>

int main() {
  const UINT N = 256, FIRST = getenv("FORMATS_FIRST") ? (UINT)atoi(getenv("FORMATS_FIRST")) : 4;
  Gpu g;
  HR(g.init());

  D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
  D3D12_ROOT_PARAMETER p = {};
  p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  p.DescriptorTable = {2, ranges};
  ID3D12RootSignature *croot = make_root_signature(g.dev, {1, &p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
  cd.pRootSignature = croot;
  cd.CS = {formats_cs, formats_cs_len};
  ID3D12PipelineState *cpso = nullptr;
  HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&cpso));
  ID3D12Resource *src = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, (N + FIRST) * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *dst = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, N * 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *readback = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, N * 16 + 65536, D3D12_RESOURCE_STATE_COPY_DEST);
  uint32_t *s = nullptr;
  HR(src->Map(0, nullptr, (void **)&s));
  for (UINT i = 0; i < N + FIRST; i++) s[i] = i < FIRST ? 0xdeadu : (i - FIRST) + 100;
  src->Unmap(0, nullptr);
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ID3D12DescriptorHeap *heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap));
  UINT inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
  srv.Format = DXGI_FORMAT_R32_UINT;
  srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  srv.Buffer.FirstElement = FIRST;
  srv.Buffer.NumElements = N;
  D3D12_CPU_DESCRIPTOR_HANDLE h = cpu_start(heap);
  g.dev->CreateShaderResourceView(src, &srv, h);
  D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
  uav.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
  uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  uav.Buffer.NumElements = N;
  h.ptr += inc;
  g.dev->CreateUnorderedAccessView(dst, nullptr, &uav, h);

  D3D12_DESCRIPTOR_RANGE srange = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
  D3D12_ROOT_PARAMETER gp = {};
  gp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  gp.DescriptorTable = {1, &srange};
  D3D12_STATIC_SAMPLER_DESC ss = {};
  ss.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
  ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  ss.MaxLOD = D3D12_FLOAT32_MAX;
  ID3D12RootSignature *groot = make_root_signature(g.dev, {1, &gp, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
  pd.pRootSignature = groot;
  pd.VS = {texture_vs, texture_vs_len};
  pd.PS = {texture_ps, texture_ps_len};
  pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  pd.SampleMask = UINT_MAX;
  pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pd.NumRenderTargets = 1;
  pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  pd.SampleDesc.Count = 1;
  ID3D12PipelineState *gpso = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&gpso));

  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC td = {};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = 8;
  td.Height = 8;
  td.DepthOrArraySize = 1;
  td.MipLevels = 1;
  td.Format = DXGI_FORMAT_BC1_UNORM;
  td.SampleDesc.Count = 1;
  ID3D12Resource *bc = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&bc));
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT bfp;
  UINT rows = 0;
  UINT64 row_bytes = 0, btotal = 0;
  g.dev->GetCopyableFootprints(&td, 0, 1, 0, &bfp, &rows, &row_bytes, &btotal);
  CHECK(rows == 2 && row_bytes == 16, "BC1 8x8 footprint: %u block rows of %llu bytes (pitch %u)", rows,
        (unsigned long long)row_bytes, bfp.Footprint.RowPitch);
  ID3D12Resource *upload = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, btotal, D3D12_RESOURCE_STATE_GENERIC_READ);
  uint8_t *u = nullptr;
  HR(upload->Map(0, nullptr, (void **)&u));
  const uint8_t red_block[8] = {0x00, 0xF8, 0x00, 0xF8, 0, 0, 0, 0};
  for (UINT r = 0; r < 2; r++)
    for (UINT b = 0; b < 2; b++) memcpy(u + r * bfp.Footprint.RowPitch + b * 8, red_block, 8);
  upload->Unmap(0, nullptr);
  h.ptr += inc;
  g.dev->CreateShaderResourceView(bc, nullptr, h);
  D3D12_GPU_DESCRIPTOR_HANDLE bc_gpu = gpu_start(heap);
  bc_gpu.ptr += 2 * inc;

  td.Width = td.Height = 16;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  ID3D12Resource *rt = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&rt));
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT rfp;
  g.dev->GetCopyableFootprints(&td, 0, 1, 65536, &rfp, nullptr, nullptr, nullptr);
  D3D12_DESCRIPTOR_HEAP_DESC rhd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ID3D12DescriptorHeap *rtv_heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&rhd, __uuidof(ID3D12DescriptorHeap), (void **)&rtv_heap));
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_start(rtv_heap);
  g.dev->CreateRenderTargetView(rt, nullptr, rtv);

  g.begin();
  g.list->SetDescriptorHeaps(1, &heap);
  g.list->SetPipelineState(cpso);
  g.list->SetComputeRootSignature(croot);
  g.list->SetComputeRootDescriptorTable(0, gpu_start(heap));
  g.list->Dispatch(N / 64, 1, 1);
  D3D12_TEXTURE_COPY_LOCATION tdst = {bc, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  D3D12_TEXTURE_COPY_LOCATION tsrc = {upload, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
  tsrc.PlacedFootprint = bfp;
  g.list->CopyTextureRegion(&tdst, 0, 0, 0, &tsrc, nullptr);
  D3D12_RESOURCE_BARRIER b[2] = {transition(dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                 transition(bc, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)};
  g.list->ResourceBarrier(2, b);
  g.list->SetPipelineState(gpso);
  g.list->SetGraphicsRootSignature(groot);
  g.list->SetGraphicsRootDescriptorTable(0, bc_gpu);
  g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  D3D12_VIEWPORT vp = {0, 0, 16, 16, 0, 1};
  D3D12_RECT sc = {0, 0, 16, 16};
  g.list->RSSetViewports(1, &vp);
  g.list->RSSetScissorRects(1, &sc);
  g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  g.list->DrawInstanced(3, 1, 0, 0);
  D3D12_RESOURCE_BARRIER rb = transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g.list->ResourceBarrier(1, &rb);
  g.list->CopyBufferRegion(readback, 0, dst, 0, N * 16);
  D3D12_TEXTURE_COPY_LOCATION rdst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
  rdst.PlacedFootprint = rfp;
  D3D12_TEXTURE_COPY_LOCATION rsrc = {rt, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  g.list->CopyTextureRegion(&rdst, 0, 0, 0, &rsrc, nullptr);
  g.submit_and_wait();

  uint8_t *m = nullptr;
  HR(readback->Map(0, nullptr, (void **)&m));
  const float *f = reinterpret_cast<const float *>(m);
  UINT bad = 0;
  for (UINT i = 0; i < N; i++)
    if (f[i * 4] != (float)(i + 100) || f[i * 4 + 1] != (float)((i + 100) * 2) || f[i * 4 + 3] != 1.0f) bad++;
  CHECK(bad == 0, "typed Buffer<uint> (starting at element 4) -> RWBuffer<float4>: dst[5] = %.0f,%.0f (%u wrong of %u)", f[20], f[21], bad, N);
  UINT badpx = 0;
  for (UINT y = 0; y < 16; y++)
    for (UINT x = 0; x < 16; x++) {
      const uint8_t *q = m + rfp.Offset + y * rfp.Footprint.RowPitch + x * 4;
      if (q[0] != 255 || q[1] != 0 || q[2] != 0 || q[3] != 255) badpx++;
    }
  const uint8_t *q = m + rfp.Offset;
  CHECK(badpx == 0, "BC1 texture sampled: pixel %u,%u,%u,%u (%u wrong of 256)", q[0], q[1], q[2], q[3], badpx);
  readback->Unmap(0, nullptr);

  {
    ID3D12Resource *buf = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 1024, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 4, 4, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0},
                              D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
    ID3D12Resource *tex = nullptr;
    HR(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&tex));
    D3D12_DESCRIPTOR_HEAP_DESC chd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
    ID3D12DescriptorHeap *cpu_heap = nullptr;
    HR(g.dev->CreateDescriptorHeap(&chd, __uuidof(ID3D12DescriptorHeap), (void **)&cpu_heap));
    D3D12_CPU_DESCRIPTOR_HANDLE h0 = cpu_start(cpu_heap), h1 = {h0.ptr + inc}, h2 = {h0.ptr + 2 * inc};
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    ud.Format = DXGI_FORMAT_R32_UINT;
    ud.Buffer.FirstElement = 16;
    ud.Buffer.NumElements = 16;
    g.dev->CreateUnorderedAccessView(buf, nullptr, &ud, h0);
    ud.Format = DXGI_FORMAT_R32_TYPELESS;
    ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    ud.Buffer.FirstElement = 64;
    g.dev->CreateUnorderedAccessView(buf, nullptr, &ud, h1);
    g.dev->CreateUnorderedAccessView(tex, nullptr, nullptr, h2);
    g.begin();
    const UINT zero[4] = {}, u1[4] = {0x12345678u}, u2[4] = {0xabcdu};
    const FLOAT fv[4] = {1.0f, 0.5f, -2.0f, 0.0f};
    D3D12_GPU_DESCRIPTOR_HANDLE none = {};
    g.list->ClearUnorderedAccessViewUint(none, h0, buf, zero, 0, nullptr);
    ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
    g.list->ClearUnorderedAccessViewUint(none, h0, buf, u1, 0, nullptr);
    g.list->ClearUnorderedAccessViewUint(none, h1, buf, u2, 0, nullptr);
    g.list->ClearUnorderedAccessViewFloat(none, h2, tex, fv, 0, nullptr);
    D3D12_RESOURCE_BARRIER tb[2] = {};
    for (int i = 0; i < 2; i++) {
      tb[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      tb[i].Transition = {i ? tex : buf, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                          D3D12_RESOURCE_STATE_COPY_SOURCE};
    }
    g.list->ResourceBarrier(2, tb);
    g.list->CopyBufferRegion(readback, 0, buf, 0, 1024);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT tfp = {};
    g.dev->GetCopyableFootprints(&td, 0, 1, 2048, &tfp, nullptr, nullptr, nullptr);
    D3D12_TEXTURE_COPY_LOCATION tdst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    tdst.PlacedFootprint = tfp;
    D3D12_TEXTURE_COPY_LOCATION tsrc = {tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    g.list->CopyTextureRegion(&tdst, 0, 0, 0, &tsrc, nullptr);
    g.submit_and_wait();
    uint8_t *mm = nullptr;
    HR(readback->Map(0, nullptr, (void **)&mm));
    const uint32_t *w = reinterpret_cast<const uint32_t *>(mm);
    UINT badw = 0;
    for (UINT i = 16; i < 32; i++) badw += w[i] != 0x12345678u;
    for (UINT i = 64; i < 80; i++) badw += w[i] != 0xabcdu;
    CHECK(badw == 0, "UAV clears of typed and raw buffer views: %08x %08x (%u wrong of 32)", w[16], w[64], badw);
    const uint16_t *t = reinterpret_cast<const uint16_t *>(mm + tfp.Offset);

    UINT badt = 0;
    for (UINT y = 0; y < 4; y++)
      for (UINT x = 0; x < 4; x++) {
        const uint16_t *px = reinterpret_cast<const uint16_t *>(mm + tfp.Offset + y * tfp.Footprint.RowPitch) + x * 4;
        badt += px[0] != 0x3c00 || px[1] != 0x3800 || px[2] != 0xc000 || px[3] != 0;
      }
    CHECK(badt == 0, "UAV float clear of an RGBA16F texture: %04x %04x %04x %04x (%u wrong of 16)", t[0], t[1], t[2], t[3], badt);
    readback->Unmap(0, nullptr);
    cpu_heap->Release();
    tex->Release();
    buf->Release();
  }

  {
    D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 64, 32, 2, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0},
                              D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
    ID3D12Resource *tex = nullptr;
    HR(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&tex));
    D3D12_DESCRIPTOR_HEAP_DESC chd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
    ID3D12DescriptorHeap *cpu_heap = nullptr;
    HR(g.dev->CreateDescriptorHeap(&chd, __uuidof(ID3D12DescriptorHeap), (void **)&cpu_heap));
    g.dev->CreateUnorderedAccessView(tex, nullptr, nullptr, cpu_start(cpu_heap));
    g.begin();
    const FLOAT one[4] = {1, 2, 3, 4}, zero[4] = {};
    D3D12_GPU_DESCRIPTOR_HANDLE none = {};
    g.list->ClearUnorderedAccessViewFloat(none, cpu_start(cpu_heap), tex, one, 0, nullptr);
    g.list->ClearUnorderedAccessViewFloat(none, cpu_start(cpu_heap), tex, zero, 0, nullptr);
    D3D12_RESOURCE_BARRIER tb = transition(tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &tb);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[2] = {};
    g.dev->GetCopyableFootprints(&td, 0, 2, 0, fp, nullptr, nullptr, nullptr);
    for (UINT sl = 0; sl < 2; sl++) {
      D3D12_TEXTURE_COPY_LOCATION tdst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
      tdst.PlacedFootprint = fp[sl];
      D3D12_TEXTURE_COPY_LOCATION tsrc = {tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
      tsrc.SubresourceIndex = sl;
      g.list->CopyTextureRegion(&tdst, 0, 0, 0, &tsrc, nullptr);
    }
    g.submit_and_wait();
    uint8_t *mm = nullptr;
    HR(readback->Map(0, nullptr, (void **)&mm));
    UINT bad = 0;
    for (UINT sl = 0; sl < 2; sl++)
      for (UINT y = 0; y < 32; y++) {
        const float *row = reinterpret_cast<const float *>(mm + fp[sl].Offset + y * fp[sl].Footprint.RowPitch);
        for (UINT x = 0; x < 64 * 4; x++) bad += row[x] != 0.0f;
      }
    CHECK(bad == 0, "zero UAV clear of a 2-slice RGBA32F texture after a non-zero clear: %u non-zero values", bad);
    readback->Unmap(0, nullptr);
    cpu_heap->Release();
    tex->Release();
  }

  {
    const UINT W = 960, H = 16;
    D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, DXGI_FORMAT_B8G8R8A8_TYPELESS, {1, 0},
                              D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
    ID3D12Resource *tex = nullptr;
    HR(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&tex));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
    UINT64 total = 0;
    g.dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &total);
    ID3D12Resource *up = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint8_t *u8 = nullptr;
    HR(up->Map(0, nullptr, (void **)&u8));
    for (UINT y = 0; y < H; y++)
      for (UINT x = 0; x < W; x++) {
        uint8_t *px = u8 + fp.Offset + y * fp.Footprint.RowPitch + x * 4;
        px[0] = 0x10; px[1] = 0x80; px[2] = 0x20; px[3] = 0x90;
      }
    up->Unmap(0, nullptr);
    g.begin();
    D3D12_TEXTURE_COPY_LOCATION dst = {tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION src = {up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    src.PlacedFootprint = fp;
    g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {tex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
    g.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION rd = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    rd.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION ts = {tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    g.list->CopyTextureRegion(&rd, 0, 0, 0, &ts, nullptr);
    g.submit_and_wait();
    uint8_t *mm = nullptr;
    HR(readback->Map(0, nullptr, (void **)&mm));
    const uint8_t *q4 = mm + fp.Offset + 5 * fp.Footprint.RowPitch + 100 * 4;
    UINT badb = 0;
    for (UINT y = 0; y < H; y++)
      for (UINT x = 0; x < W; x++) {
        const uint8_t *px = mm + fp.Offset + y * fp.Footprint.RowPitch + x * 4;
        badb += px[0] != 0x10 || px[1] != 0x80 || px[2] != 0x20 || px[3] != 0x90;
      }
    CHECK(badb == 0, "B8G8R8A8_TYPELESS upload round trip (pitch %u): %02x %02x %02x %02x (%u wrong of %u)",
          fp.Footprint.RowPitch, q4[0], q4[1], q4[2], q4[3], badb, W * H);
    readback->Unmap(0, nullptr);

    D3D12_DESCRIPTOR_HEAP_DESC vhd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ID3D12DescriptorHeap *vheap = nullptr;
    HR(g.dev->CreateDescriptorHeap(&vhd, __uuidof(ID3D12DescriptorHeap), (void **)&vheap));
    D3D12_SHADER_RESOURCE_VIEW_DESC sv = {};
    sv.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    g.dev->CreateShaderResourceView(tex, &sv, cpu_start(vheap));
    g.begin();
    D3D12_RESOURCE_BARRIER b2[2] = {transition(tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                                    transition(rt, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET)};
    g.list->ResourceBarrier(2, b2);
    g.list->SetDescriptorHeaps(1, &vheap);
    g.list->SetPipelineState(gpso);
    g.list->SetGraphicsRootSignature(groot);
    g.list->SetGraphicsRootDescriptorTable(0, gpu_start(vheap));
    g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp2 = {0, 0, 16, 16, 0, 1};
    D3D12_RECT sc2 = {0, 0, 16, 16};
    g.list->RSSetViewports(1, &vp2);
    g.list->RSSetScissorRects(1, &sc2);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->DrawInstanced(3, 1, 0, 0);
    D3D12_RESOURCE_BARRIER b3 = transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b3);
    D3D12_TEXTURE_COPY_LOCATION rdst2 = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    rdst2.PlacedFootprint = rfp;
    D3D12_TEXTURE_COPY_LOCATION rsrc2 = {rt, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    g.list->CopyTextureRegion(&rdst2, 0, 0, 0, &rsrc2, nullptr);
    g.submit_and_wait();
    HR(readback->Map(0, nullptr, (void **)&mm));
    const uint8_t *s5 = mm + rfp.Offset + 5 * rfp.Footprint.RowPitch + 5 * 4;
    CHECK(s5[0] == 0x20 && s5[1] == 0x80 && s5[2] == 0x10 && s5[3] == 0x90,
          "BGRA8 SRV of a typeless texture sampled: RGBA %02x %02x %02x %02x (want 20 80 10 90)", s5[0], s5[1], s5[2], s5[3]);
    readback->Unmap(0, nullptr);
    vheap->Release();
    up->Release();
    tex->Release();
  }

  {
    ID3D12RootSignature *lroot = make_root_signature(g.dev, {0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    D3D12_GRAPHICS_PIPELINE_STATE_DESC lp = pd;
    lp.pRootSignature = lroot;
    lp.VS = {layered_vs, layered_vs_len};
    lp.PS = {layered_ps, layered_ps_len};
    ID3D12PipelineState *lpso = nullptr;
    HR(g.dev->CreateGraphicsPipelineState(&lp, __uuidof(ID3D12PipelineState), (void **)&lpso));
    D3D12_RESOURCE_DESC ad = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 16, 16, 2, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                              D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ID3D12Resource *arr = nullptr;
    HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ad, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&arr));
    D3D12_RENDER_TARGET_VIEW_DESC rv = {};
    rv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
    rv.Texture2DArray.ArraySize = 2;
    g.dev->CreateRenderTargetView(arr, &rv, rtv);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT lf[2];
    g.dev->GetCopyableFootprints(&ad, 0, 2, 0, lf, nullptr, nullptr, nullptr);
    g.begin();
    const float black[4] = {0, 0, 0, 1};
    g.list->ClearRenderTargetView(rtv, black, 0, nullptr);
    g.list->SetPipelineState(lpso);
    g.list->SetGraphicsRootSignature(lroot);
    g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp3 = {0, 0, 16, 16, 0, 1};
    D3D12_RECT sc3 = {0, 0, 16, 16};
    g.list->RSSetViewports(1, &vp3);
    g.list->RSSetScissorRects(1, &sc3);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->DrawInstanced(3, 2, 0, 0);
    D3D12_RESOURCE_BARRIER b4 = transition(arr, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b4);
    for (UINT sl = 0; sl < 2; sl++) {
      D3D12_TEXTURE_COPY_LOCATION ld = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
      ld.PlacedFootprint = lf[sl];
      D3D12_TEXTURE_COPY_LOCATION ls = {arr, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
      ls.SubresourceIndex = sl;
      g.list->CopyTextureRegion(&ld, 0, 0, 0, &ls, nullptr);
    }
    g.submit_and_wait();
    uint8_t *lm = nullptr;
    HR(readback->Map(0, nullptr, (void **)&lm));
    const uint8_t *p0 = lm + lf[0].Offset + 5 * lf[0].Footprint.RowPitch + 20;
    const uint8_t *p1 = lm + lf[1].Offset + 5 * lf[1].Footprint.RowPitch + 20;
    CHECK(p0[0] == 255 && p0[1] == 0 && p1[0] == 0 && p1[1] == 255,
          "layered rendering from the vertex shader: slice 0 = %u,%u,%u, slice 1 = %u,%u,%u (want red, green)", p0[0], p0[1],
          p0[2], p1[0], p1[1], p1[2]);
    readback->Unmap(0, nullptr);
    arr->Release();
    lpso->Release();
    lroot->Release();
  }

  {
    ID3D12RootSignature *lroot = make_root_signature(g.dev, {0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    D3D12_GRAPHICS_PIPELINE_STATE_DESC lp = pd;
    lp.pRootSignature = lroot;
    lp.VS = {layered_vs, layered_vs_len};
    lp.PS = {layered_ps, layered_ps_len};
    ID3D12PipelineState *lpso = nullptr;
    HR(g.dev->CreateGraphicsPipelineState(&lp, __uuidof(ID3D12PipelineState), (void **)&lpso));
    D3D12_RESOURCE_DESC vd = {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 0, 16, 16, 2, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                              D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ID3D12Resource *vol = nullptr;
    HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &vd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&vol));
    D3D12_RENDER_TARGET_VIEW_DESC rv = {};
    rv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
    rv.Texture3D.MipSlice = 0;
    rv.Texture3D.FirstWSlice = 0;
    rv.Texture3D.WSize = UINT(-1);
    g.dev->CreateRenderTargetView(vol, &rv, rtv);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT vf;
    g.dev->GetCopyableFootprints(&vd, 0, 1, 0, &vf, nullptr, nullptr, nullptr);
    g.begin();
    g.list->SetPipelineState(lpso);
    g.list->SetGraphicsRootSignature(lroot);
    g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp3 = {0, 0, 16, 16, 0, 1};
    D3D12_RECT sc3 = {0, 0, 16, 16};
    g.list->RSSetViewports(1, &vp3);
    g.list->RSSetScissorRects(1, &sc3);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->DrawInstanced(3, 2, 0, 0);
    D3D12_RESOURCE_BARRIER b5 = transition(vol, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b5);
    D3D12_TEXTURE_COPY_LOCATION vdst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    vdst.PlacedFootprint = vf;
    D3D12_TEXTURE_COPY_LOCATION vsrc = {vol, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    vsrc.SubresourceIndex = 0;
    g.list->CopyTextureRegion(&vdst, 0, 0, 0, &vsrc, nullptr);
    g.submit_and_wait();
    uint8_t *vm = nullptr;
    HR(readback->Map(0, nullptr, (void **)&vm));
    size_t slice = (size_t)vf.Footprint.RowPitch * vf.Footprint.Height;
    const uint8_t *q0 = vm + vf.Offset + 5 * vf.Footprint.RowPitch + 20;
    const uint8_t *q1 = q0 + slice;
    CHECK(q0[0] == 255 && q0[1] == 0 && q1[0] == 0 && q1[1] == 255,
          "layered rendering into a 3D texture: depth 0 = %u,%u,%u, depth 1 = %u,%u,%u (want red, green)", q0[0], q0[1],
          q0[2], q1[0], q1[1], q1[2]);
    readback->Unmap(0, nullptr);
    vol->Release();
    lpso->Release();
    lroot->Release();
  }

  {
    D3D12_DESCRIPTOR_RANGE ur = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER up7 = {};
    up7.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    up7.DescriptorTable = {1, &ur};
    ID3D12RootSignature *uroot = make_root_signature(g.dev, {1, &up7, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    D3D12_COMPUTE_PIPELINE_STATE_DESC ud = {};
    ud.pRootSignature = uroot;
    ud.CS = {uavtex_cs, uavtex_cs_len};
    ID3D12PipelineState *upso = nullptr;
    HR(g.dev->CreateComputePipelineState(&ud, __uuidof(ID3D12PipelineState), (void **)&upso));
    D3D12_DESCRIPTOR_HEAP_DESC hd7 = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ID3D12DescriptorHeap *h7 = nullptr;
    HR(g.dev->CreateDescriptorHeap(&hd7, __uuidof(ID3D12DescriptorHeap), (void **)&h7));
    struct { DXGI_FORMAT f; const char *name; UINT bpp; } fmts[] = {
        {DXGI_FORMAT_R16G16B16A16_FLOAT, "RGBA16F", 8}, {DXGI_FORMAT_R11G11B10_FLOAT, "R11G11B10F", 4},
        {DXGI_FORMAT_R8G8B8A8_UNORM, "RGBA8", 4},       {DXGI_FORMAT_R10G10B10A2_UNORM, "RGB10A2", 4},
        {DXGI_FORMAT_R16_FLOAT, "R16F", 2},             {DXGI_FORMAT_R32_FLOAT, "R32F", 4},
        {DXGI_FORMAT_R16G16_FLOAT, "RG16F", 4},         {DXGI_FORMAT_R32G32B32A32_FLOAT, "RGBA32F", 16},
        {DXGI_FORMAT_B8G8R8A8_UNORM, "BGRA8", 4},       {DXGI_FORMAT_R8_UNORM, "R8", 1}};
    for (auto &fm : fmts) {
      D3D12_RESOURCE_DESC ttd = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 8, 8, 1, 1, fm.f, {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
      ID3D12Resource *t = nullptr;
      HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ttd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                        __uuidof(ID3D12Resource), (void **)&t));
      D3D12_UNORDERED_ACCESS_VIEW_DESC uv = {};
      uv.Format = fm.f;
      uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
      g.dev->CreateUnorderedAccessView(t, nullptr, &uv, cpu_start(h7));
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT tf;
      g.dev->GetCopyableFootprints(&ttd, 0, 1, 0, &tf, nullptr, nullptr, nullptr);
      g.begin();
      g.list->SetDescriptorHeaps(1, &h7);
      g.list->SetPipelineState(upso);
      g.list->SetComputeRootSignature(uroot);
      g.list->SetComputeRootDescriptorTable(0, gpu_start(h7));
      g.list->Dispatch(1, 1, 1);
      D3D12_RESOURCE_BARRIER tb = transition(t, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      g.list->ResourceBarrier(1, &tb);
      D3D12_TEXTURE_COPY_LOCATION cd7 = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
      cd7.PlacedFootprint = tf;
      D3D12_TEXTURE_COPY_LOCATION cs7 = {t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
      g.list->CopyTextureRegion(&cd7, 0, 0, 0, &cs7, nullptr);
      g.submit_and_wait();
      uint8_t *tm = nullptr;
      HR(readback->Map(0, nullptr, (void **)&tm));
      const uint8_t *q = tm + tf.Offset + 3 * tf.Footprint.RowPitch + 3 * fm.bpp;
      bool zero = true;
      char hex[64] = {0};
      for (UINT i = 0; i < fm.bpp && i < 16; i++) { if (q[i]) zero = false; snprintf(hex + 3 * i, 4, "%02x ", q[i]); }
      CHECK(!zero, "compute store to a %s texture UAV: texel (3,3) = %s", fm.name, hex);
      readback->Unmap(0, nullptr);
      t->Release();
    }
    h7->Release();
    upso->Release();
    uroot->Release();
  }

  {
    D3D12_ROOT_PARAMETER wp = {};
    wp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    ID3D12RootSignature *wroot = make_root_signature(g.dev, {1, &wp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    D3D12_COMPUTE_PIPELINE_STATE_DESC wd = {};
    wd.pRootSignature = wroot;
    wd.CS = {wave_cs66, wave_cs66_len};
    ID3D12PipelineState *wpso = nullptr;
    HR(g.dev->CreateComputePipelineState(&wd, __uuidof(ID3D12PipelineState), (void **)&wpso));
    ID3D12Resource *wb = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 32 * 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    g.begin();
    g.list->SetPipelineState(wpso);
    g.list->SetComputeRootSignature(wroot);
    g.list->SetComputeRootUnorderedAccessView(0, wb->GetGPUVirtualAddress());
    g.list->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER wbb = transition(wb, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &wbb);
    g.list->CopyBufferRegion(readback, 0, wb, 0, 32 * 16);
    g.submit_and_wait();
    uint32_t *wm = nullptr;
    HR(readback->Map(0, nullptr, (void **)&wm));
    UINT wbad = 0;
    for (UINT i = 0; i < 32; i++) {
      const uint32_t *e = wm + i * 4;
      float half = (float)(i ^ 5) * 0.5f;
      uint32_t hb;
      memcpy(&hb, &half, 4);
      if (e[0] != i || e[1] != ((i + 1) & 31) * 10 + 7 || e[2] != hb || e[3] != 32) wbad++;
    }
    CHECK(wbad == 0, "wave ops: thread 3 = lane %u, ReadLaneAt %u, xor %#x, count %u (%u wrong of 32)", wm[12], wm[13], wm[14],
          wm[15], wbad);
    readback->Unmap(0, nullptr);
    wb->Release();
    wpso->Release();
    wroot->Release();
  }

  {
    D3D12_DESCRIPTOR_RANGE ur = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
    D3D12_DESCRIPTOR_RANGE sr = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER wp[2] = {};
    wp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    wp[0].DescriptorTable = {1, &ur};
    ID3D12RootSignature *wroot = make_root_signature(g.dev, {1, wp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    wp[0].DescriptorTable = {1, &sr};
    wp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    ID3D12RootSignature *rroot = make_root_signature(g.dev, {2, wp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    D3D12_COMPUTE_PIPELINE_STATE_DESC d9 = {};
    d9.pRootSignature = wroot;
    d9.CS = {uavtex_cs, uavtex_cs_len};
    ID3D12PipelineState *wpso = nullptr, *rpso = nullptr;
    HR(g.dev->CreateComputePipelineState(&d9, __uuidof(ID3D12PipelineState), (void **)&wpso));
    d9.pRootSignature = rroot;
    d9.CS = {uavread_cs, uavread_cs_len};
    HR(g.dev->CreateComputePipelineState(&d9, __uuidof(ID3D12PipelineState), (void **)&rpso));
    D3D12_DESCRIPTOR_HEAP_DESC hd9 = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ID3D12DescriptorHeap *h9 = nullptr;
    HR(g.dev->CreateDescriptorHeap(&hd9, __uuidof(ID3D12DescriptorHeap), (void **)&h9));
    UINT inc9 = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    ID3D12Resource *ob = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 64 * 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    for (DXGI_FORMAT f : {DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT}) {
      D3D12_RESOURCE_DESC td9 = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 8, 8, 1, 1, f, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
      ID3D12Resource *t9 = nullptr;
      HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td9, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                        __uuidof(ID3D12Resource), (void **)&t9));
      D3D12_CPU_DESCRIPTOR_HANDLE c0 = cpu_start(h9), c1 = c0;
      c1.ptr += inc9;
      D3D12_UNORDERED_ACCESS_VIEW_DESC uv = {};
      uv.Format = f;
      uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
      g.dev->CreateUnorderedAccessView(t9, nullptr, &uv, c0);
      g.dev->CreateShaderResourceView(t9, nullptr, c1);
      D3D12_GPU_DESCRIPTOR_HANDLE g0 = gpu_start(h9), g1 = g0;
      g1.ptr += inc9;
      g.begin();
      g.list->SetDescriptorHeaps(1, &h9);
      g.list->SetPipelineState(wpso);
      g.list->SetComputeRootSignature(wroot);
      g.list->SetComputeRootDescriptorTable(0, g0);
      g.list->Dispatch(1, 1, 1);
      D3D12_RESOURCE_BARRIER tb = transition(t9, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      g.list->ResourceBarrier(1, &tb);
      g.list->SetPipelineState(rpso);
      g.list->SetComputeRootSignature(rroot);
      g.list->SetComputeRootDescriptorTable(0, g1);
      g.list->SetComputeRootUnorderedAccessView(1, ob->GetGPUVirtualAddress());
      g.list->Dispatch(1, 1, 1);
      D3D12_RESOURCE_BARRIER ob9 = transition(ob, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      g.list->ResourceBarrier(1, &ob9);
      g.list->CopyBufferRegion(readback, 0, ob, 0, 64 * 16);
      D3D12_RESOURCE_BARRIER ob10 = transition(ob, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      g.list->ResourceBarrier(1, &ob10);
      g.submit_and_wait();
      float *rm = nullptr;
      HR(readback->Map(0, nullptr, (void **)&rm));
      const float *q = rm + 27 * 4;
      CHECK(fabsf(q[0] - 1) < 0.01f && fabsf(q[1] - 0.5f) < 0.01f && fabsf(q[2] - 0.25f) < 0.01f,
            "%s texture: compute store then compute Load: %g %g %g (want 1 0.5 0.25)",
            f == DXGI_FORMAT_R11G11B10_FLOAT ? "R11G11B10" : "RGBA16F", q[0], q[1], q[2]);
      readback->Unmap(0, nullptr);
      t9->Release();
    }
    ob->Release();
    h9->Release();
    wpso->Release();
    rpso->Release();
    wroot->Release();
    rroot->Release();
  }

  {
    D3D12_DESCRIPTOR_RANGE sr = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].DescriptorTable = {1, &sr};
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    ID3D12RootSignature *rroot = make_root_signature(g.dev, {2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    D3D12_COMPUTE_PIPELINE_STATE_DESC d10 = {};
    d10.pRootSignature = rroot;
    d10.CS = {uavread_cs, uavread_cs_len};
    ID3D12PipelineState *rpso = nullptr;
    HR(g.dev->CreateComputePipelineState(&d10, __uuidof(ID3D12PipelineState), (void **)&rpso));
    D3D12_RESOURCE_DESC ad = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 8, 8, 3, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                              D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    ID3D12Resource *arr = nullptr;
    HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ad, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&arr));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT af[3];
    UINT64 atotal = 0;
    g.dev->GetCopyableFootprints(&ad, 0, 3, 0, af, nullptr, nullptr, &atotal);
    ID3D12Resource *aup = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, atotal, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint8_t *am = nullptr;
    HR(aup->Map(0, nullptr, (void **)&am));
    for (UINT sl = 0; sl < 3; sl++)
      for (UINT y = 0; y < 8; y++)
        for (UINT x = 0; x < 8; x++) {
          uint8_t *px = am + af[sl].Offset + y * af[sl].Footprint.RowPitch + x * 4;
          px[0] = sl == 1 ? 255 : 0; px[1] = sl == 1 ? 128 : 0; px[2] = sl == 1 ? 64 : 255; px[3] = 255;
        }
    aup->Unmap(0, nullptr);
    D3D12_DESCRIPTOR_HEAP_DESC hd10 = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ID3D12DescriptorHeap *h10 = nullptr;
    HR(g.dev->CreateDescriptorHeap(&hd10, __uuidof(ID3D12DescriptorHeap), (void **)&h10));
    D3D12_SHADER_RESOURCE_VIEW_DESC sv = {};
    sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2DArray.MipLevels = 1;
    sv.Texture2DArray.FirstArraySlice = 1;
    sv.Texture2DArray.ArraySize = 1;
    g.dev->CreateShaderResourceView(arr, &sv, cpu_start(h10));
    ID3D12Resource *ob = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 64 * 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    g.begin();
    for (UINT sl = 0; sl < 3; sl++) {
      D3D12_TEXTURE_COPY_LOCATION dst = {arr, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
      dst.SubresourceIndex = sl;
      D3D12_TEXTURE_COPY_LOCATION src = {aup, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
      src.PlacedFootprint = af[sl];
      g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    D3D12_RESOURCE_BARRIER ab = transition(arr, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g.list->ResourceBarrier(1, &ab);
    g.list->SetDescriptorHeaps(1, &h10);
    g.list->SetPipelineState(rpso);
    g.list->SetComputeRootSignature(rroot);
    g.list->SetComputeRootDescriptorTable(0, gpu_start(h10));
    g.list->SetComputeRootUnorderedAccessView(1, ob->GetGPUVirtualAddress());
    g.list->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER obb = transition(ob, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &obb);
    g.list->CopyBufferRegion(readback, 0, ob, 0, 64 * 16);
    g.submit_and_wait();
    float *rm = nullptr;
    HR(readback->Map(0, nullptr, (void **)&rm));
    const float *q = rm + 27 * 4;
    CHECK(fabsf(q[0] - 1) < 0.01f && fabsf(q[1] - 0.502f) < 0.01f && fabsf(q[2] - 0.251f) < 0.01f,
          "Texture2D read of a one-slice Texture2DArray SRV (slice 1 of 3): %g %g %g (want 1 0.5 0.25)", q[0], q[1], q[2]);
    readback->Unmap(0, nullptr);
    ob->Release();
    h10->Release();
    aup->Release();
    arr->Release();
    rpso->Release();
    rroot->Release();
  }

  {
    D3D12_DESCRIPTOR_RANGE ur = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER rp = {};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp.DescriptorTable = {1, &ur};
    ID3D12RootSignature *r11 = make_root_signature(g.dev, {1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    D3D12_COMPUTE_PIPELINE_STATE_DESC d11 = {};
    d11.pRootSignature = r11;
    d11.CS = {uav3d_cs, uav3d_cs_len};
    ID3D12PipelineState *p11 = nullptr;
    HR(g.dev->CreateComputePipelineState(&d11, __uuidof(ID3D12PipelineState), (void **)&p11));
    D3D12_DESCRIPTOR_HEAP_DESC hd11 = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ID3D12DescriptorHeap *h11 = nullptr;
    HR(g.dev->CreateDescriptorHeap(&hd11, __uuidof(ID3D12DescriptorHeap), (void **)&h11));
    for (DXGI_FORMAT f : {DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT}) {
      D3D12_RESOURCE_DESC vd = {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 0, 8, 8, 8, 1, f, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
      ID3D12Resource *vol = nullptr;
      HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &vd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                        __uuidof(ID3D12Resource), (void **)&vol));
      D3D12_UNORDERED_ACCESS_VIEW_DESC uv = {};
      uv.Format = f;
      uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
      uv.Texture3D.WSize = UINT(-1);
      g.dev->CreateUnorderedAccessView(vol, nullptr, &uv, cpu_start(h11));
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT vf;
      g.dev->GetCopyableFootprints(&vd, 0, 1, 0, &vf, nullptr, nullptr, nullptr);
      g.begin();
      g.list->SetDescriptorHeaps(1, &h11);
      g.list->SetPipelineState(p11);
      g.list->SetComputeRootSignature(r11);
      g.list->SetComputeRootDescriptorTable(0, gpu_start(h11));
      g.list->Dispatch(2, 2, 2);
      D3D12_RESOURCE_BARRIER vb = transition(vol, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      g.list->ResourceBarrier(1, &vb);
      D3D12_TEXTURE_COPY_LOCATION vdst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
      vdst.PlacedFootprint = vf;
      D3D12_TEXTURE_COPY_LOCATION vsrc = {vol, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
      g.list->CopyTextureRegion(&vdst, 0, 0, 0, &vsrc, nullptr);
      g.submit_and_wait();
      uint8_t *vm = nullptr;
      HR(readback->Map(0, nullptr, (void **)&vm));

      const uint8_t *q = vm + vf.Offset + 7 * (size_t)vf.Footprint.RowPitch * vf.Footprint.Height + 7 * (f == DXGI_FORMAT_R10G10B10A2_UNORM ? 4 : 8);
      bool ok;
      if (f == DXGI_FORMAT_R10G10B10A2_UNORM) {
        uint32_t v; memcpy(&v, q, 4);
        ok = (v & 1023) == 1023 && ((v >> 20) & 1023) == 1023;
      } else {
        uint16_t h[4]; memcpy(h, q, 8);
        ok = h[0] == 0x3c00 && h[2] == 0x3c00;
      }
      CHECK(ok, "compute store into a 3D %s texture: texel (7,0,7) = %02x %02x %02x %02x", f == DXGI_FORMAT_R10G10B10A2_UNORM ? "RGB10A2" : "RGBA16F",
            q[0], q[1], q[2], q[3]);
      readback->Unmap(0, nullptr);
      vol->Release();
    }
    h11->Release();
    p11->Release();
    r11->Release();
  }

  for (DXGI_FORMAT res_fmt : {DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R32G8X24_TYPELESS}) {
    bool d24 = res_fmt == DXGI_FORMAT_R24G8_TYPELESS;
    D3D12_DESCRIPTOR_RANGE sr = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].DescriptorTable = {1, &sr};
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    ID3D12RootSignature *r12 = make_root_signature(g.dev, {2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    D3D12_COMPUTE_PIPELINE_STATE_DESC d12 = {};
    d12.pRootSignature = r12;
    d12.CS = {stencilread_cs, stencilread_cs_len};
    ID3D12PipelineState *p12 = nullptr;
    HR(g.dev->CreateComputePipelineState(&d12, __uuidof(ID3D12PipelineState), (void **)&p12));
    D3D12_RESOURCE_DESC dd = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 8, 8, 1, 1, res_fmt, {1, 0},
                              D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
    ID3D12Resource *ds = nullptr;
    HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&ds));
    D3D12_DESCRIPTOR_HEAP_DESC dhd = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
    ID3D12DescriptorHeap *dh = nullptr;
    HR(g.dev->CreateDescriptorHeap(&dhd, __uuidof(ID3D12DescriptorHeap), (void **)&dh));
    D3D12_DEPTH_STENCIL_VIEW_DESC dv = {};
    dv.Format = d24 ? DXGI_FORMAT_D24_UNORM_S8_UINT : DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    g.dev->CreateDepthStencilView(ds, &dv, cpu_start(dh));
    D3D12_DESCRIPTOR_HEAP_DESC shd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ID3D12DescriptorHeap *sh = nullptr;
    HR(g.dev->CreateDescriptorHeap(&shd, __uuidof(ID3D12DescriptorHeap), (void **)&sh));
    D3D12_SHADER_RESOURCE_VIEW_DESC sv = {};
    sv.Format = d24 ? DXGI_FORMAT_X24_TYPELESS_G8_UINT : DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    g.dev->CreateShaderResourceView(ds, &sv, cpu_start(sh));
    ID3D12Resource *ob = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    g.begin();
    g.list->ClearDepthStencilView(cpu_start(dh), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.5f, 0x5a, 0, nullptr);
    D3D12_RESOURCE_BARRIER db = transition(ds, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g.list->ResourceBarrier(1, &db);
    g.list->SetDescriptorHeaps(1, &sh);
    g.list->SetPipelineState(p12);
    g.list->SetComputeRootSignature(r12);
    g.list->SetComputeRootDescriptorTable(0, gpu_start(sh));
    g.list->SetComputeRootUnorderedAccessView(1, ob->GetGPUVirtualAddress());
    g.list->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER obb = transition(ob, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &obb);
    g.list->CopyBufferRegion(readback, 0, ob, 0, 8);
    g.submit_and_wait();
    uint32_t *sm = nullptr;
    HR(readback->Map(0, nullptr, (void **)&sm));
    CHECK(sm[0] == 0x5a, "stencil SRV (%s) read in a shader: .g = %#x .r = %#x (want .g = 0x5a)", d24 ? "X24_G8" : "X32_G8X24",
          sm[0], sm[1]);
    readback->Unmap(0, nullptr);
    ob->Release(); sh->Release(); dh->Release(); ds->Release(); p12->Release(); r12->Release();
  }

  {
    ID3D12RootSignature *lroot = make_root_signature(g.dev, {0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    D3D12_GRAPHICS_PIPELINE_STATE_DESC lp = pd;
    lp.pRootSignature = lroot;
    lp.VS = {layered_vs, layered_vs_len};
    lp.PS = {layered_ps, layered_ps_len};

    lp.BlendState.RenderTarget[0].BlendEnable = TRUE;
    lp.BlendState.RenderTarget[0].SrcBlend = lp.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ONE;
    lp.BlendState.RenderTarget[0].SrcBlendAlpha = lp.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ONE;
    lp.BlendState.RenderTarget[0].BlendOp = lp.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
    ID3D12PipelineState *apso = nullptr;
    HR(g.dev->CreateGraphicsPipelineState(&lp, __uuidof(ID3D12PipelineState), (void **)&apso));
    D3D12_DESCRIPTOR_RANGE r13 = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER rp13 = {};
    rp13.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp13.DescriptorTable = {1, &r13};
    rp13.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    ID3D12RootSignature *broot = make_root_signature(g.dev, {1, &rp13, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    D3D12_GRAPHICS_PIPELINE_STATE_DESC bp = pd;
    bp.pRootSignature = broot;
    bp.VS = {vsread_vs, vsread_vs_len};
    bp.PS = {vsread_ps, vsread_ps_len};
    ID3D12PipelineState *bpso = nullptr;
    HR(g.dev->CreateGraphicsPipelineState(&bp, __uuidof(ID3D12PipelineState), (void **)&bpso));
    D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 1024, 1024, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                              D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ID3D12Resource *ta = nullptr, *tb = nullptr;
    HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&ta));
    td.Width = td.Height = 16;
    HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&tb));
    D3D12_DESCRIPTOR_HEAP_DESC rh13 = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2};
    ID3D12DescriptorHeap *rheap = nullptr;
    HR(g.dev->CreateDescriptorHeap(&rh13, __uuidof(ID3D12DescriptorHeap), (void **)&rheap));
    D3D12_CPU_DESCRIPTOR_HANDLE ra = cpu_start(rheap), rb = ra;
    rb.ptr += g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    g.dev->CreateRenderTargetView(ta, nullptr, ra);
    g.dev->CreateRenderTargetView(tb, nullptr, rb);
    D3D12_DESCRIPTOR_HEAP_DESC sh13 = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ID3D12DescriptorHeap *sheap = nullptr;
    HR(g.dev->CreateDescriptorHeap(&sh13, __uuidof(ID3D12DescriptorHeap), (void **)&sheap));
    g.dev->CreateShaderResourceView(ta, nullptr, cpu_start(sheap));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT bf;
    g.dev->GetCopyableFootprints(&td, 0, 1, 0, &bf, nullptr, nullptr, nullptr);
    int bad = 0;
    for (int round = 0; round < 5; round++) {
      g.begin();
      const float black[4] = {0, 0, 0, 1}, blue[4] = {0, 0, 1, 1};
      g.list->ClearRenderTargetView(ra, black, 0, nullptr);
      g.list->SetPipelineState(apso);
      g.list->SetGraphicsRootSignature(lroot);
      g.list->OMSetRenderTargets(1, &ra, FALSE, nullptr);
      D3D12_VIEWPORT va = {0, 0, 1024, 1024, 0, 1};
      D3D12_RECT sa = {0, 0, 1024, 1024};
      g.list->RSSetViewports(1, &va);
      g.list->RSSetScissorRects(1, &sa);
      g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      for (int k = 0; k < (getenv("A13") ? atoi(getenv("A13")) : 1500); k++) g.list->DrawInstanced(3, 1, 0, 0);
      D3D12_RESOURCE_BARRIER b13 = transition(ta, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      if (!getenv("NO_B13")) g.list->ResourceBarrier(1, &b13);
      if (!getenv("NO_CLEARB")) g.list->ClearRenderTargetView(rb, blue, 0, nullptr);
      g.list->SetPipelineState(bpso);
      g.list->SetGraphicsRootSignature(broot);
      g.list->SetDescriptorHeaps(1, &sheap);
      g.list->SetGraphicsRootDescriptorTable(0, gpu_start(sheap));
      g.list->OMSetRenderTargets(1, &rb, FALSE, nullptr);
      D3D12_VIEWPORT vb = {0, 0, 16, 16, 0, 1};
      D3D12_RECT sb = {0, 0, 16, 16};
      g.list->RSSetViewports(1, &vb);
      g.list->RSSetScissorRects(1, &sb);
      g.list->DrawInstanced(3, getenv("B13") ? atoi(getenv("B13")) : 1, 0, 0);
      D3D12_RESOURCE_BARRIER back[2] = {
          transition(ta, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
          transition(tb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE)};
      g.list->ResourceBarrier(2, back);
      D3D12_TEXTURE_COPY_LOCATION ld = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
      ld.PlacedFootprint = bf;
      D3D12_TEXTURE_COPY_LOCATION ls = {tb, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
      g.list->CopyTextureRegion(&ld, 0, 0, 0, &ls, nullptr);
      D3D12_RESOURCE_BARRIER rt13 = transition(tb, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      g.list->ResourceBarrier(1, &rt13);
      static int timing = getenv("TIME13") ? atoi(getenv("TIME13")) : 0;
      auto t0 = std::chrono::steady_clock::now();
      g.submit_and_wait();
      if (timing) printf("round %d: %.2f ms\n", round, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
      uint8_t *m13 = nullptr;
      HR(readback->Map(0, nullptr, (void **)&m13));
      const uint8_t *px = m13 + bf.Offset + 8 * bf.Footprint.RowPitch + 8 * 4;
      if (!(px[0] == 255 && px[1] == 0 && px[2] == 0)) bad++;
      if (round == 4 || bad)
        CHECK(bad == 0, "vertex shader reads the previous pass's target: pixel = %u,%u,%u (want red), %d of %d rounds wrong",
              px[0], px[1], px[2], bad, round + 1);
      readback->Unmap(0, nullptr);
      if (bad) break;
    }
    for (auto *o : {(IUnknown *)ta, (IUnknown *)tb, (IUnknown *)rheap, (IUnknown *)sheap, (IUnknown *)apso, (IUnknown *)bpso,
                    (IUnknown *)lroot, (IUnknown *)broot})
      o->Release();
  }

  {
    auto tex = [&](DXGI_FORMAT f, UINT w, UINT h) {
      D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
      D3D12_RESOURCE_DESC d = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, f, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
      ID3D12Resource *t = nullptr;
      g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void **)&t);
      return t;
    };
    ID3D12Resource *u = tex(DXGI_FORMAT_R32G32B32A32_UINT, 4, 4), *b = tex(DXGI_FORMAT_BC3_UNORM, 16, 16),
                   *u2 = tex(DXGI_FORMAT_R32G32B32A32_UINT, 4, 4);
    ID3D12Resource *up = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 65536, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 65536, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_RESOURCE_DESC ud = {};
    ud.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; ud.Width = 4; ud.Height = 4; ud.DepthOrArraySize = 1; ud.MipLevels = 1;
    ud.Format = DXGI_FORMAT_R32G32B32A32_UINT; ud.SampleDesc.Count = 1;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    g.dev->GetCopyableFootprints(&ud, 0, 1, 0, &fp, nullptr, nullptr, nullptr);
    uint32_t *m = nullptr;
    HR(up->Map(0, nullptr, (void **)&m));
    for (UINT y = 0; y < 4; y++)
      for (UINT x = 0; x < 16; x++) m[y * fp.Footprint.RowPitch / 4 + x] = 0x1000u * y + x * 7 + 1;
    up->Unmap(0, nullptr);
    D3D12_TEXTURE_COPY_LOCATION lu = {u, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, lb = {b, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                                lu2 = {u2, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, lup = {up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
                                lrb = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    lup.PlacedFootprint = fp;
    lrb.PlacedFootprint = fp;
    g.begin();
    g.list->CopyTextureRegion(&lu, 0, 0, 0, &lup, nullptr);
    D3D12_RESOURCE_BARRIER b1[2] = {transition(u, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                    transition(b, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_DEST)};
    g.list->ResourceBarrier(1, b1);
    g.list->CopyTextureRegion(&lb, 0, 0, 0, &lu, nullptr);
    D3D12_RESOURCE_BARRIER b2 = transition(b, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b2);
    g.list->CopyTextureRegion(&lu2, 0, 0, 0, &lb, nullptr);
    D3D12_RESOURCE_BARRIER b3 = transition(u2, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b3);
    g.list->CopyTextureRegion(&lrb, 0, 0, 0, &lu2, nullptr);
    g.submit_and_wait();
    uint32_t *r = nullptr;
    HR(rb->Map(0, nullptr, (void **)&r));
    int wrong = 0;
    for (UINT y = 0; y < 4; y++)
      for (UINT x = 0; x < 16; x++) wrong += r[y * fp.Footprint.RowPitch / 4 + x] != 0x1000u * y + x * 7 + 1;
    rb->Unmap(0, nullptr);
    CHECK(wrong == 0, "R32G32B32A32_UINT -> BC3 -> R32G32B32A32_UINT copies keep the blocks: %d of 64 words wrong", wrong);
    for (auto *o : {(IUnknown *)u, (IUnknown *)b, (IUnknown *)u2, (IUnknown *)up, (IUnknown *)rb}) o->Release();
  }

  for (auto *o : {(IUnknown *)rtv_heap, (IUnknown *)rt, (IUnknown *)upload, (IUnknown *)bc, (IUnknown *)gpso, (IUnknown *)groot,
                  (IUnknown *)heap, (IUnknown *)readback, (IUnknown *)dst, (IUnknown *)src, (IUnknown *)cpso, (IUnknown *)croot})
    o->Release();
  CHECK(g.release() == 0, "device released");
  return finish("M3 formats");
}
