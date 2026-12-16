#include "test_common.hpp"

#include <cstring>

static D3D12_RESOURCE_DESC tex_desc(UINT w, UINT h) {
  D3D12_RESOURCE_DESC d = {};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = w;
  d.Height = h;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  d.SampleDesc.Count = 1;
  d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  return d;
}

int main() {
  Gpu g;
  HR(g.init());
  const UINT64 MB = 1 << 20;
  D3D12_HEAP_DESC hd = {};
  hd.SizeInBytes = 16 * MB;
  hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
  hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  ID3D12Heap *heap = nullptr;
  HR(g.dev->CreateHeap(&hd, __uuidof(ID3D12Heap), (void **)&heap));

  D3D12_RESOURCE_DESC bd = {};
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bd.Width = MB;
  bd.Height = 1;
  bd.DepthOrArraySize = 1;
  bd.MipLevels = 1;
  bd.SampleDesc.Count = 1;
  bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ID3D12Resource *a = nullptr, *b = nullptr;
  HR(g.dev->CreatePlacedResource(heap, 0, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), (void **)&a));
  HR(g.dev->CreatePlacedResource(heap, 0, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), (void **)&b));
  CHECK(a && b && a->GetGPUVirtualAddress() == b->GetGPUVirtualAddress(), "two buffers at offset 0 have the same GPU address");
  ID3D12Resource *up = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, MB, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, MB, D3D12_RESOURCE_STATE_COPY_DEST);
  uint32_t *u = nullptr;
  HR(up->Map(0, nullptr, (void **)&u));
  for (uint32_t i = 0; i < MB / 4; i++) u[i] = i * 7 + 3;
  g.begin();
  g.list->CopyBufferRegion(a, 0, up, 0, MB);
  D3D12_RESOURCE_BARRIER al = {};
  al.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
  al.Aliasing.pResourceBefore = a;
  al.Aliasing.pResourceAfter = b;
  g.list->ResourceBarrier(1, &al);
  g.list->CopyBufferRegion(rb, 0, b, 0, MB);
  g.submit_and_wait();
  const uint32_t *r = nullptr;
  HR(rb->Map(0, nullptr, (void **)&r));
  uint32_t bad = 0;
  for (uint32_t i = 0; i < MB / 4; i++) bad += r[i] != i * 7 + 3;
  rb->Unmap(0, nullptr);
  CHECK(bad == 0, "a buffer reads what its alias at the same offset was given (%u wrong words)", bad);

  const UINT W = 256, H = 256;
  D3D12_RESOURCE_DESC td = tex_desc(W, H);
  D3D12_RESOURCE_ALLOCATION_INFO ai = {};
#if defined(_MSC_VER) || !defined(_WIN32)
  ai = g.dev->GetResourceAllocationInfo(0, 1, &td);
#else
  g.dev->GetResourceAllocationInfo(&ai, 0, 1, &td);
#endif
  CHECK(ai.SizeInBytes >= (UINT64)W * H * 4 && ai.Alignment >= 4096, "allocation info: %llu bytes, alignment %llu",
        (unsigned long long)ai.SizeInBytes, (unsigned long long)ai.Alignment);
  const UINT64 t0 = 4 * MB, t2 = (t0 + ai.SizeInBytes + ai.Alignment - 1) / ai.Alignment * ai.Alignment;
  ID3D12Resource *ta = nullptr, *tb = nullptr, *tc = nullptr;
  HR(g.dev->CreatePlacedResource(heap, t0, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, __uuidof(ID3D12Resource), (void **)&ta));
  HR(g.dev->CreatePlacedResource(heap, t0, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, __uuidof(ID3D12Resource), (void **)&tb));
  HR(g.dev->CreatePlacedResource(heap, t2, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, __uuidof(ID3D12Resource), (void **)&tc));
  D3D12_DESCRIPTOR_HEAP_DESC rd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
  ID3D12DescriptorHeap *rtvs = nullptr;
  HR(g.dev->CreateDescriptorHeap(&rd, __uuidof(ID3D12DescriptorHeap), (void **)&rtvs));
  D3D12_CPU_DESCRIPTOR_HANDLE ha = cpu_start(rtvs), hc = ha;
  hc.ptr += g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  g.dev->CreateRenderTargetView(ta, nullptr, ha);
  g.dev->CreateRenderTargetView(tc, nullptr, hc);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
  UINT64 total = 0;
  g.dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &total);
  ID3D12Resource *trb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
  g.begin();
  const float red[4] = {1, 0, 0, 1}, blue[4] = {0, 0, 1, 1};
  g.list->ClearRenderTargetView(ha, red, 0, nullptr);
  g.list->ClearRenderTargetView(hc, blue, 0, nullptr);
  D3D12_RESOURCE_BARRIER bs[2] = {};
  bs[0].Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
  bs[0].Aliasing.pResourceBefore = ta;
  bs[0].Aliasing.pResourceAfter = tb;
  bs[1] = transition(tb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g.list->ResourceBarrier(2, bs);
  D3D12_TEXTURE_COPY_LOCATION dst = {trb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
  dst.PlacedFootprint = fp;
  D3D12_TEXTURE_COPY_LOCATION src = {tb, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  g.submit_and_wait();
  const uint8_t *m = nullptr;
  HR(trb->Map(0, nullptr, (void **)&m));
  uint32_t badpx = 0;
  for (UINT y = 0; y < H; y++)
    for (UINT x = 0; x < W; x++) {
      const uint8_t *p = m + fp.Offset + y * fp.Footprint.RowPitch + x * 4;
      badpx += !(p[0] == 255 && p[1] == 0 && p[2] == 0 && p[3] == 255);
    }
  trb->Unmap(0, nullptr);
  CHECK(badpx == 0, "a texture reads the clear of its alias at the same offset, and the next texture did not "
        "overwrite it (%u of %u pixels wrong)", badpx, W * H);

  ID3D12Resource *odd[6];
  uint32_t misaligned = 0;
  for (int i = 0; i < 6; i++) {
    odd[i] = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 4096 * (2 * i + 3), D3D12_RESOURCE_STATE_COMMON);
    D3D12_HEAP_DESC hd2 = hd;
    hd2.SizeInBytes = (UINT64)(i + 1) * MB;
    ID3D12Heap *h2 = nullptr;
    HR(g.dev->CreateHeap(&hd2, __uuidof(ID3D12Heap), (void **)&h2));
    D3D12_RESOURCE_DESC whole = bd;
    whole.Width = hd2.SizeInBytes;
    ID3D12Resource *w = nullptr;
    HR(g.dev->CreatePlacedResource(h2, 0, &whole, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), (void **)&w));
    if (!w || w->GetGPUVirtualAddress() % 65536) misaligned++;
    if (w) w->Release();
    h2->Release();
  }
  for (auto *o : odd) o->Release();
  CHECK(misaligned == 0, "a whole-heap buffer at offset 0 is 64 KB-aligned in 6 heaps (%u not)", misaligned);

  trb->Release();
  rtvs->Release();
  tc->Release();
  tb->Release();
  ta->Release();
  rb->Release();
  up->Release();
  b->Release();
  a->Release();
  heap->Release();
  g.release();
  return finish("m4_heapalias");
}
