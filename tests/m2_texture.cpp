#include "test_common.hpp"
#include <initializer_list>
#include "texture_ps.h"
#include "texture_vs.h"

static uint32_t texel(UINT x, UINT y) {
  static const uint32_t colors[4] = {0xff0000ffu, 0xff00ff00u, 0xffff0000u, 0xffffffffu};
  return colors[(x + 2 * y) % 4];
}

int main() {
  const UINT W = 64, H = 64, T = 4;
  Gpu g;
  HR(g.init());

  D3D12_DESCRIPTOR_RANGE srv_range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
  D3D12_DESCRIPTOR_RANGE smp_range = {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 0, 0, 0};
  D3D12_ROOT_PARAMETER pa[2] = {};
  pa[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  pa[0].DescriptorTable = {1, &srv_range};
  pa[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  pa[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  pa[1].DescriptorTable = {1, &smp_range};
  pa[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  ID3D12RootSignature *rootA = make_root_signature(g.dev, {2, pa, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_STATIC_SAMPLER_DESC ss = {};
  ss.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
  ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  ss.MaxLOD = D3D12_FLOAT32_MAX;
  ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  ID3D12RootSignature *rootB = make_root_signature(g.dev, {1, pa, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  CHECK(rootA && rootB, "root signatures: sampler table / static sampler");
  if (!rootA || !rootB) return finish("M2 texture");

  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
  pd.VS = {texture_vs, texture_vs_len};
  pd.PS = {texture_ps, texture_ps_len};
  pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  pd.SampleMask = UINT_MAX;
  pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pd.RasterizerState.DepthClipEnable = TRUE;
  pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pd.NumRenderTargets = 1;
  pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  pd.SampleDesc.Count = 1;
  ID3D12PipelineState *psoA = nullptr, *psoB = nullptr;
  pd.pRootSignature = rootA;
  HR(g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&psoA));
  pd.pRootSignature = rootB;
  HR(g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&psoB));

  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC td = {};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = T;
  td.Height = T;
  td.DepthOrArraySize = 1;
  td.MipLevels = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  ID3D12Resource *tex = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&tex));
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT up_fp;
  UINT64 up_size = 0;
  g.dev->GetCopyableFootprints(&td, 0, 1, 0, &up_fp, nullptr, nullptr, &up_size);
  ID3D12Resource *upload = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, up_size, D3D12_RESOURCE_STATE_GENERIC_READ);
  uint8_t *up = nullptr;
  HR(upload->Map(0, nullptr, (void **)&up));
  for (UINT y = 0; y < T; y++)
    for (UINT x = 0; x < T; x++) {
      uint32_t v = texel(x, y);
      memcpy(up + y * up_fp.Footprint.RowPitch + x * 4, &v, 4);
    }
  upload->Unmap(0, nullptr);

  td.Width = W;
  td.Height = H;
  td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  ID3D12Resource *rt = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&rt));
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT rb_fp;
  UINT64 rb_size = 0;
  g.dev->GetCopyableFootprints(&td, 0, 1, 0, &rb_fp, nullptr, nullptr, &rb_size);
  ID3D12Resource *readback = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, rb_size, D3D12_RESOURCE_STATE_COPY_DEST);

  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ID3D12DescriptorHeap *rtv_heap = nullptr, *srv_heap = nullptr, *smp_heap = nullptr, *staging = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtv_heap));
  g.dev->CreateRenderTargetView(rt, nullptr, cpu_start(rtv_heap));
  hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&srv_heap));

  hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&staging));
  g.dev->CreateShaderResourceView(tex, nullptr, cpu_start(staging));
  g.dev->CopyDescriptorsSimple(1, cpu_start(srv_heap), cpu_start(staging), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  hd = {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&smp_heap));
  D3D12_SAMPLER_DESC sd = {};
  sd.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
  sd.MaxLOD = D3D12_FLOAT32_MAX;
  g.dev->CreateSampler(&sd, cpu_start(smp_heap));

  g.begin();
  D3D12_TEXTURE_COPY_LOCATION dst = {tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  D3D12_TEXTURE_COPY_LOCATION src = {upload, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
  src.PlacedFootprint = up_fp;
  g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  D3D12_RESOURCE_BARRIER b = transition(tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  g.list->ResourceBarrier(1, &b);
  ID3D12DescriptorHeap *heaps[2] = {srv_heap, smp_heap};
  g.list->SetDescriptorHeaps(2, heaps);
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_start(rtv_heap);
  g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  D3D12_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
  g.list->RSSetViewports(1, &vp);
  g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

  D3D12_RECT left = {0, 0, (LONG)W / 2, (LONG)H}, right = {(LONG)W / 2, 0, (LONG)W, (LONG)H};
  g.list->SetPipelineState(psoA);
  g.list->SetGraphicsRootSignature(rootA);
  g.list->SetGraphicsRootDescriptorTable(0, gpu_start(srv_heap));
  g.list->SetGraphicsRootDescriptorTable(1, gpu_start(smp_heap));
  g.list->RSSetScissorRects(1, &left);
  g.list->DrawInstanced(3, 1, 0, 0);
  g.list->SetPipelineState(psoB);
  g.list->SetGraphicsRootSignature(rootB);
  g.list->SetGraphicsRootDescriptorTable(0, gpu_start(srv_heap));
  g.list->RSSetScissorRects(1, &right);
  g.list->DrawInstanced(3, 1, 0, 0);

  b = transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g.list->ResourceBarrier(1, &b);
  D3D12_TEXTURE_COPY_LOCATION rdst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
  rdst.PlacedFootprint = rb_fp;
  D3D12_TEXTURE_COPY_LOCATION rsrc = {rt, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  g.list->CopyTextureRegion(&rdst, 0, 0, 0, &rsrc, nullptr);
  g.submit_and_wait();

  uint8_t *px = nullptr;
  HR(readback->Map(0, nullptr, (void **)&px));
  UINT badA = 0, badB = 0;
  for (UINT y = 0; y < H; y++)
    for (UINT x = 0; x < W; x++) {
      uint32_t got;
      memcpy(&got, px + y * rb_fp.Footprint.RowPitch + x * 4, 4);
      if (got != texel(x * T / W, y * T / H)) (x < W / 2 ? badA : badB)++;
    }
  uint32_t p0, p1;
  memcpy(&p0, px + 20 * rb_fp.Footprint.RowPitch + 4 * 4, 4);
  memcpy(&p1, px + 20 * rb_fp.Footprint.RowPitch + 52 * 4, 4);
  CHECK(badA == 0, "left half, heap sampler: checkerboard exact (pixel %#010x, %u wrong)", p0, badA);
  CHECK(badB == 0, "right half, static sampler: checkerboard exact (pixel %#010x, %u wrong)", p1, badB);
  readback->Unmap(0, nullptr);

  for (auto *o : {(IUnknown *)staging, (IUnknown *)smp_heap, (IUnknown *)srv_heap, (IUnknown *)rtv_heap,
                  (IUnknown *)readback, (IUnknown *)rt, (IUnknown *)upload, (IUnknown *)tex, (IUnknown *)psoA,
                  (IUnknown *)psoB, (IUnknown *)rootA, (IUnknown *)rootB})
    o->Release();
  CHECK(g.release() == 0, "device released");
  return finish("M2 texture");
}
