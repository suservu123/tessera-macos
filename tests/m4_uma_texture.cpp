// M4 UMA texture test: GetCustomHeapProperties, Shared CPU-visible textures (committed & placed),
// WriteToSubresource / ReadFromSubresource (full, sub-box, BC3 small mip), texture Map/Unmap
// (both nullptr for WriteToSubresource and non-null pointer staging on Shared and Private textures),
// and CommandList::ClearState.
#include "test_common.hpp"
#include <algorithm>
#include <vector>

static D3D12_HEAP_PROPERTIES custom_heap(ID3D12Device *dev, UINT node, D3D12_HEAP_TYPE type) {
#if defined(_WIN32) && !defined(_MSC_VER)
  D3D12_HEAP_PROPERTIES r = {};
  dev->GetCustomHeapProperties(&r, node, type);
  return r;
#else
  return dev->GetCustomHeapProperties(node, type);
#endif
}

static D3D12_RESOURCE_ALLOCATION_INFO alloc_info(ID3D12Device *dev, const D3D12_RESOURCE_DESC *d) {
#if defined(_WIN32) && !defined(_MSC_VER)
  D3D12_RESOURCE_ALLOCATION_INFO r = {};
  dev->GetResourceAllocationInfo(&r, 0, 1, d);
  return r;
#else
  return dev->GetResourceAllocationInfo(0, 1, d);
#endif
}

int main() {
  Gpu g;
  HR(g.init());

  // 1. GetCustomHeapProperties on UMA adapter
  D3D12_HEAP_PROPERTIES hp_def = custom_heap(g.dev, 0, D3D12_HEAP_TYPE_DEFAULT);
  D3D12_HEAP_PROPERTIES hp_up = custom_heap(g.dev, 0, D3D12_HEAP_TYPE_UPLOAD);
  D3D12_HEAP_PROPERTIES hp_rb = custom_heap(g.dev, 1, D3D12_HEAP_TYPE_READBACK);
  CHECK(hp_def.Type == D3D12_HEAP_TYPE_CUSTOM && hp_def.MemoryPoolPreference == D3D12_MEMORY_POOL_L0 &&
            hp_def.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE && hp_def.CreationNodeMask == 1 &&
            hp_def.VisibleNodeMask == 1,
        "GetCustomHeapProperties(DEFAULT) -> CUSTOM/L0/NOT_AVAILABLE");
  CHECK(hp_up.Type == D3D12_HEAP_TYPE_CUSTOM && hp_up.MemoryPoolPreference == D3D12_MEMORY_POOL_L0 &&
            hp_up.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK && hp_up.CreationNodeMask == 1,
        "GetCustomHeapProperties(UPLOAD) -> CUSTOM/L0/WRITE_BACK (CacheCoherentUMA)");
  CHECK(hp_rb.Type == D3D12_HEAP_TYPE_CUSTOM && hp_rb.MemoryPoolPreference == D3D12_MEMORY_POOL_L0 &&
            hp_rb.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK && hp_rb.VisibleNodeMask == 1,
        "GetCustomHeapProperties(READBACK) -> CUSTOM/L0/WRITE_BACK");

  // 2. Shared custom-heap texture: Map(nullptr) + WriteToSubresource (full + sub-box) + ReadFromSubresource + GPU copy
  const UINT W = 16, H = 16;
  D3D12_RESOURCE_DESC td = {};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = W;
  td.Height = H;
  td.DepthOrArraySize = 1;
  td.MipLevels = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  ID3D12Resource *shared_tex = nullptr;
  HR(g.dev->CreateCommittedResource(&hp_up, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&shared_tex));
  HR(shared_tex->Map(0, nullptr, nullptr));
  std::vector<uint32_t> src(W * H);
  for (UINT y = 0; y < H; y++)
    for (UINT x = 0; x < W; x++) src[y * W + x] = 0xff000000u | (y << 8) | x;
  HR(shared_tex->WriteToSubresource(0, nullptr, src.data(), W * 4, W * H * 4));
  // Patch a 4x4 sub-box at (4, 4)
  uint32_t patch[16];
  for (int i = 0; i < 16; i++) patch[i] = 0xff112233u + (uint32_t)i;
  D3D12_BOX box = {4, 4, 0, 8, 8, 1};
  HR(shared_tex->WriteToSubresource(0, &box, patch, 4 * 4, 16 * 4));
  shared_tex->Unmap(0, nullptr);

  // Verify via ReadFromSubresource
  std::vector<uint32_t> got(W * H, 0);
  HR(shared_tex->ReadFromSubresource(got.data(), W * 4, W * H * 4, 0, nullptr));
  UINT bad_cpu = 0;
  for (UINT y = 0; y < H; y++) {
    for (UINT x = 0; x < W; x++) {
      uint32_t expect = (x >= 4 && x < 8 && y >= 4 && y < 8) ? patch[(y - 4) * 4 + (x - 4)] : src[y * W + x];
      if (got[y * W + x] != expect) bad_cpu++;
    }
  }
  CHECK(bad_cpu == 0, "Shared texture WriteToSubresource + sub-box + ReadFromSubresource exact (%u wrong)", bad_cpu);

  // Verify GPU sees the exact CPU-uploaded shared texture via CopyTextureRegion -> readback buffer
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
  UINT64 rb_bytes = 0;
  g.dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &rb_bytes);
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, rb_bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  g.begin();
  // Also test ClearState mid-command-list before recording the copy
  g.list->ClearState(nullptr);
  D3D12_TEXTURE_COPY_LOCATION rdst = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
  rdst.PlacedFootprint = fp;
  D3D12_TEXTURE_COPY_LOCATION rsrc = {shared_tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  g.list->CopyTextureRegion(&rdst, 0, 0, 0, &rsrc, nullptr);
  g.submit_and_wait();
  uint8_t *rb_ptr = nullptr;
  HR(rb->Map(0, nullptr, (void **)&rb_ptr));
  UINT bad_gpu = 0;
  for (UINT y = 0; y < H; y++) {
    for (UINT x = 0; x < W; x++) {
      uint32_t px = 0;
      memcpy(&px, rb_ptr + y * fp.Footprint.RowPitch + x * 4, 4);
      uint32_t expect = (x >= 4 && x < 8 && y >= 4 && y < 8) ? patch[(y - 4) * 4 + (x - 4)] : src[y * W + x];
      if (px != expect) bad_gpu++;
    }
  }
  rb->Unmap(0, nullptr);
  CHECK(bad_gpu == 0, "GPU CopyTextureRegion after WriteToSubresource + ClearState exact (%u wrong)", bad_gpu);

  // 3. Texture Map(&ptr) + write + Unmap + Map(&ptr2) readback on ROW_MAJOR CUSTOM heap, and opaque/DEFAULT rejection
  {
    void *opaque_ptr = nullptr;
    CHECK(shared_tex->Map(0, nullptr, &opaque_ptr) == E_INVALIDARG && opaque_ptr == nullptr,
          "Opaque UNKNOWN-layout texture rejects non-null Map(&ptr) per D3D12 spec");
    D3D12_RESOURCE_DESC rm_td = td;
    rm_td.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource *t = nullptr;
    HR(g.dev->CreateCommittedResource(&hp_rb, D3D12_HEAP_FLAG_NONE, &rm_td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&t));
    D3D12_RANGE empty = {0, 0};
    uint8_t *p = nullptr;
    HR(t->Map(0, &empty, (void **)&p));
    CHECK(p != nullptr, "ROW_MAJOR CUSTOM texture Map(&ptr) returns non-null");
    for (UINT y = 0; y < H; y++)
      for (UINT x = 0; x < W; x++) {
        uint32_t v = 0xa5000000u | ((y * 7) << 8) | (x * 11);
        memcpy(p + y * fp.Footprint.RowPitch + x * 4, &v, 4);
      }
    t->Unmap(0, nullptr);

    uint8_t *p2 = nullptr;
    HR(t->Map(0, nullptr, (void **)&p2));
    UINT bad = 0;
    for (UINT y = 0; y < H; y++)
      for (UINT x = 0; x < W; x++) {
        uint32_t got_v = 0, exp_v = 0xa5000000u | ((y * 7) << 8) | (x * 11);
        memcpy(&got_v, p2 + y * fp.Footprint.RowPitch + x * 4, 4);
        if (got_v != exp_v) bad++;
      }
    t->Unmap(0, &empty);
    CHECK(bad == 0, "ROW_MAJOR CUSTOM texture Map/Unmap round-trip exact (%u wrong)", bad);
    t->Release();
  }

  // 4. Placed texture inside a CPU-visible CUSTOM heap
  D3D12_RESOURCE_ALLOCATION_INFO ai = alloc_info(g.dev, &td);
  D3D12_HEAP_DESC hd = {};
  hd.SizeInBytes = ai.SizeInBytes < 65536 ? 65536 : ai.SizeInBytes;
  hd.Properties = hp_up;
  hd.Alignment = ai.Alignment;
  hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
  ID3D12Heap *heap = nullptr;
  HR(g.dev->CreateHeap(&hd, __uuidof(ID3D12Heap), (void **)&heap));
  ID3D12Resource *placed_tex = nullptr;
  HR(g.dev->CreatePlacedResource(heap, 0, &td, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource),
                                 (void **)&placed_tex));
  HR(placed_tex->WriteToSubresource(0, nullptr, src.data(), W * 4, W * H * 4));
  std::fill(got.begin(), got.end(), 0);
  HR(placed_tex->ReadFromSubresource(got.data(), W * 4, W * H * 4, 0, nullptr));
  CHECK(got == src, "Placed texture in Shared CUSTOM heap WriteToSubresource/ReadFromSubresource exact");
  placed_tex->Release();
  heap->Release();

  // 5. BC3_UNORM 8x8 mip chain (including 2x2 mip level 2)
  D3D12_RESOURCE_DESC bc = td;
  bc.Width = 8;
  bc.Height = 8;
  bc.MipLevels = 4;
  bc.Format = DXGI_FORMAT_BC3_UNORM;
  ID3D12Resource *bc_tex = nullptr;
  HR(g.dev->CreateCommittedResource(&hp_up, D3D12_HEAP_FLAG_NONE, &bc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&bc_tex));
  uint8_t bc0[4 * 16], bc0_out[4 * 16] = {};
  for (size_t i = 0; i < sizeof(bc0); i++) bc0[i] = (uint8_t)(0x30 + i);
  HR(bc_tex->WriteToSubresource(0, nullptr, bc0, 2 * 16, sizeof(bc0)));
  HR(bc_tex->ReadFromSubresource(bc0_out, 2 * 16, sizeof(bc0_out), 0, nullptr));
  uint8_t bc2[16], bc2_out[16] = {};
  for (size_t i = 0; i < 16; i++) bc2[i] = (uint8_t)(0x90 + i);
  HR(bc_tex->WriteToSubresource(2, nullptr, bc2, 16, 16));
  HR(bc_tex->ReadFromSubresource(bc2_out, 16, 16, 2, nullptr));
  CHECK(memcmp(bc0, bc0_out, sizeof(bc0)) == 0 && memcmp(bc2, bc2_out, sizeof(bc2)) == 0,
        "BC3_UNORM mip0 (8x8) and mip2 (2x2) WriteToSubresource/ReadFromSubresource exact");
  bc_tex->Release();

  rb->Release();
  shared_tex->Release();
  CHECK(g.release() == 0, "device released");
  return finish("M4 UMA texture");
}
