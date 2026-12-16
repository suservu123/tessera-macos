#include "test_common.hpp"

int main() {
  Gpu g;
  HR(g.init());

  ID3D12Device10 *dev10 = nullptr;
  HR(g.dev->QueryInterface(__uuidof(ID3D12Device10), (void **)&dev10));
  CHECK(dev10 != nullptr, "QueryInterface(ID3D12Device10)");

  ID3D12GraphicsCommandList7 *list7 = nullptr;
  HR(g.list->QueryInterface(__uuidof(ID3D12GraphicsCommandList7), (void **)&list7));
  CHECK(list7 != nullptr, "QueryInterface(ID3D12GraphicsCommandList7)");

  D3D12_FEATURE_DATA_D3D12_OPTIONS12 opt12 = {};
  HR(g.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &opt12, sizeof(opt12)));
  CHECK(opt12.EnhancedBarriersSupported == TRUE, "D3D12_OPTIONS12.EnhancedBarriersSupported = %d", opt12.EnhancedBarriersSupported);
  CHECK(opt12.RelaxedFormatCastingSupported == TRUE, "D3D12_OPTIONS12.RelaxedFormatCastingSupported = %d",
        opt12.RelaxedFormatCastingSupported);

  const UINT W = 64, H = 64;
  D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC1 rd1 = {};
  rd1.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  rd1.Width = W;
  rd1.Height = H;
  rd1.DepthOrArraySize = 1;
  rd1.MipLevels = 1;
  rd1.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  rd1.SampleDesc.Count = 1;
  rd1.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  rd1.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  const DXGI_FORMAT castable[2] = {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UINT};
  ID3D12Resource *tex = nullptr;
  HR(dev10->CreateCommittedResource3(&hp, D3D12_HEAP_FLAG_NONE, &rd1, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, nullptr,
                                     nullptr, 2, castable, __uuidof(ID3D12Resource), (void **)&tex));
  CHECK(tex != nullptr, "CreateCommittedResource3 with castable formats");

  D3D12_DESCRIPTOR_HEAP_DESC cpu_hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
  D3D12_DESCRIPTOR_HEAP_DESC gpu_hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ID3D12DescriptorHeap *cpu_heap = nullptr, *gpu_heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&cpu_hd, __uuidof(ID3D12DescriptorHeap), (void **)&cpu_heap));
  HR(g.dev->CreateDescriptorHeap(&gpu_hd, __uuidof(ID3D12DescriptorHeap), (void **)&gpu_heap));
  const UINT inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

  D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
  uav.Format = DXGI_FORMAT_R8G8B8A8_UINT;
  uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
  g.dev->CreateUnorderedAccessView(tex, nullptr, &uav, cpu_start(cpu_heap));
  g.dev->CreateUnorderedAccessView(tex, nullptr, &uav, cpu_start(gpu_heap));

  D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
  srv.Format = DXGI_FORMAT_R8G8B8A8_UINT;
  srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  srv.Texture2D.MipLevels = 1;
  D3D12_CPU_DESCRIPTOR_HANDLE srv_h = cpu_start(gpu_heap);
  srv_h.ptr += inc;
  g.dev->CreateShaderResourceView(tex, &srv, srv_h);
  CHECK(true, "Relaxed format cast UAV & SRV (R8G8B8A8_UINT on R8G8B8A8_UNORM) created");

  D3D12_RESOURCE_DESC rd = {};
  rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  rd.Width = W;
  rd.Height = H;
  rd.DepthOrArraySize = 1;
  rd.MipLevels = 1;
  rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  rd.SampleDesc.Count = 1;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
  UINT64 total = 0;
  g.dev->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total);
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);

  g.begin();
  g.list->SetDescriptorHeaps(1, &gpu_heap);
  const UINT clear_val[4] = {0x12, 0x34, 0x56, 0x78};
  g.list->ClearUnorderedAccessViewUint(gpu_start(gpu_heap), cpu_start(cpu_heap), tex, clear_val, 0, nullptr);

  D3D12_TEXTURE_BARRIER tb = {};
  tb.SyncBefore = D3D12_BARRIER_SYNC_COMPUTE_SHADING;
  tb.SyncAfter = D3D12_BARRIER_SYNC_COPY;
  tb.AccessBefore = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
  tb.AccessAfter = D3D12_BARRIER_ACCESS_COPY_SOURCE;
  tb.LayoutBefore = D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS;
  tb.LayoutAfter = D3D12_BARRIER_LAYOUT_COPY_SOURCE;
  tb.pResource = tex;
  tb.Subresources.IndexOrFirstMipLevel = 0xffffffffu;

  D3D12_GLOBAL_BARRIER gb = {};
  gb.SyncBefore = D3D12_BARRIER_SYNC_COMPUTE_SHADING;
  gb.SyncAfter = D3D12_BARRIER_SYNC_COPY;
  gb.AccessBefore = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
  gb.AccessAfter = D3D12_BARRIER_ACCESS_COPY_SOURCE;

  D3D12_BARRIER_GROUP groups[2] = {};
  groups[0].Type = D3D12_BARRIER_TYPE_TEXTURE;
  groups[0].NumBarriers = 1;
  groups[0].pTextureBarriers = &tb;
  groups[1].Type = D3D12_BARRIER_TYPE_GLOBAL;
  groups[1].NumBarriers = 1;
  groups[1].pGlobalBarriers = &gb;
  list7->Barrier(2, groups);

  D3D12_TEXTURE_COPY_LOCATION dst = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {fp}};
  D3D12_TEXTURE_COPY_LOCATION src = {tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  g.submit_and_wait();

  uint8_t *p = nullptr;
  HR(rb->Map(0, nullptr, (void **)&p));
  UINT bad = 0;
  for (UINT y = 0; y < H; y++) {
    const uint8_t *row = p + y * fp.Footprint.RowPitch;
    for (UINT x = 0; x < W; x++) {
      const uint8_t *px = row + x * 4;
      if (px[0] != 0x12 || px[1] != 0x34 || px[2] != 0x56 || px[3] != 0x78) bad++;
    }
  }
  CHECK(bad == 0, "Enhanced Barrier UAV clear -> readback: px0=(%#x,%#x,%#x,%#x), %u bad of %u",
        p[0], p[1], p[2], p[3], bad, W * H);
  rb->Unmap(0, nullptr);

  rb->Release();
  gpu_heap->Release();
  cpu_heap->Release();
  tex->Release();
  list7->Release();
  dev10->Release();
  CHECK(g.release() == 0, "device released");
  return finish("M4 enhanced barriers");
}
