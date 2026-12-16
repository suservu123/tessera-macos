#include "test_common.hpp"

int main() {
  Gpu g;
  HR(g.init());

  D3D12_FEATURE_DATA_D3D12_OPTIONS opt = {};
  HR(g.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opt, sizeof(opt)));
  CHECK(opt.TiledResourcesTier >= D3D12_TILED_RESOURCES_TIER_4, "TiledResourcesTier = %d (want >= 4)",
        (int)opt.TiledResourcesTier);

  const UINT64 kTile = 65536;
  D3D12_HEAP_DESC hd = {};
  hd.SizeInBytes = 4 * kTile;
  hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
  hd.Alignment = kTile;
  hd.Flags = D3D12_HEAP_FLAG_NONE;
  ID3D12Heap *heap = nullptr;
  HR(g.dev->CreateHeap(&hd, __uuidof(ID3D12Heap), (void **)&heap));

  D3D12_RESOURCE_DESC bd = {};
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bd.Width = 2 * kTile;
  bd.Height = 1;
  bd.DepthOrArraySize = 1;
  bd.MipLevels = 1;
  bd.SampleDesc.Count = 1;
  bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ID3D12Resource *bufA = nullptr, *bufB = nullptr;
  HR(g.dev->CreateReservedResource(&bd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), (void **)&bufA));
  HR(g.dev->CreateReservedResource(&bd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), (void **)&bufB));

  D3D12_TILED_RESOURCE_COORDINATE coord0 = {0, 0, 0, 0};
  D3D12_TILE_REGION_SIZE reg2 = {2, FALSE, 0, 0, 0};
  D3D12_TILE_RANGE_FLAGS rflags = D3D12_TILE_RANGE_FLAG_NONE;
  UINT heap_off0 = 0, range_cnt2 = 2;
  g.queue->UpdateTileMappings(bufA, 1, &coord0, &reg2, heap, 1, &rflags, &heap_off0, &range_cnt2, D3D12_TILE_MAPPING_FLAG_NONE);

  ID3D12Resource *up = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 2 * kTile, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 2 * kTile, D3D12_RESOURCE_STATE_COPY_DEST);
  uint32_t *u = nullptr;
  HR(up->Map(0, nullptr, (void **)&u));
  for (UINT i = 0; i < kTile / 4; i++) u[i] = 0x11110000u + i;
  for (UINT i = 0; i < kTile / 4; i++) u[kTile / 4 + i] = 0x22220000u + i;
  up->Unmap(0, nullptr);

  g.begin();
  g.list->CopyBufferRegion(bufA, 0, up, 0, 2 * kTile);
  D3D12_RESOURCE_BARRIER bar = transition(bufA, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g.list->ResourceBarrier(1, &bar);
  g.list->CopyBufferRegion(rb, 0, bufA, 0, 2 * kTile);
  g.submit_and_wait();

  uint32_t *r = nullptr;
  HR(rb->Map(0, nullptr, (void **)&r));
  CHECK(r[0] == 0x11110000u && r[100] == 0x11110064u && r[kTile / 4] == 0x22220000u && r[kTile / 4 + 100] == 0x22220064u,
        "Reserved buffer mapped tiles readback: t0=%#x t1=%#x", r[0], r[kTile / 4]);
  rb->Unmap(0, nullptr);

  D3D12_TILE_REGION_SIZE reg1 = {1, FALSE, 0, 0, 0};
  D3D12_TILE_RANGE_FLAGS null_flag = D3D12_TILE_RANGE_FLAG_NULL;
  UINT range_cnt1 = 1, heap_off1 = 1;
  g.queue->UpdateTileMappings(bufA, 1, &coord0, &reg1, nullptr, 1, &null_flag, nullptr, &range_cnt1, D3D12_TILE_MAPPING_FLAG_NONE);
  g.queue->UpdateTileMappings(bufA, 1, &coord0, &reg1, heap, 1, &rflags, &heap_off1, &range_cnt1, D3D12_TILE_MAPPING_FLAG_NONE);

  g.begin();
  g.list->CopyBufferRegion(rb, 0, bufA, 0, kTile);
  g.submit_and_wait();
  HR(rb->Map(0, nullptr, (void **)&r));
  CHECK(r[0] == 0x22220000u && r[100] == 0x22220064u, "Remapped tile 0 aliases heap tile 1: got %#x", r[0]);
  rb->Unmap(0, nullptr);

  g.queue->CopyTileMappings(bufB, &coord0, bufA, &coord0, &reg2, D3D12_TILE_MAPPING_FLAG_NONE);
  g.begin();
  g.list->CopyBufferRegion(rb, 0, bufB, 0, 2 * kTile);
  g.submit_and_wait();
  HR(rb->Map(0, nullptr, (void **)&r));
  CHECK(r[0] == 0x22220000u && r[kTile / 4] == 0x22220000u, "CopyTileMappings buffer readback: t0=%#x t1=%#x", r[0],
        r[kTile / 4]);
  rb->Unmap(0, nullptr);

  const UINT W = 256, H = 256;
  D3D12_RESOURCE_DESC td = {};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = W;
  td.Height = H;
  td.DepthOrArraySize = 1;
  td.MipLevels = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
  ID3D12Resource *tex = nullptr;
  HR(g.dev->CreateReservedResource(&td, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), (void **)&tex));

  UINT num_tiles = 0, num_sub = 1;
  D3D12_PACKED_MIP_INFO packed = {};
  D3D12_TILE_SHAPE shape = {};
  D3D12_SUBRESOURCE_TILING sub = {};
  g.dev->GetResourceTiling(tex, &num_tiles, &packed, &shape, &num_sub, 0, &sub);
  CHECK(num_tiles == 4 && shape.WidthInTexels == 128 && shape.HeightInTexels == 128 && sub.WidthInTiles == 2 &&
            sub.HeightInTiles == 2,
        "GetResourceTiling 256x256 RGBA8: tiles=%u shape=%ux%ux%u sub=%ux%u", num_tiles, shape.WidthInTexels,
        shape.HeightInTexels, shape.DepthInTexels, sub.WidthInTiles, sub.HeightInTiles);

  D3D12_TILED_RESOURCE_COORDINATE tcoord = {0, 0, 0, 0};
  D3D12_TILE_REGION_SIZE treg = {4, TRUE, 2, 2, 1};
  UINT hstart = 0, hcnt = 4;
  g.queue->UpdateTileMappings(tex, 1, &tcoord, &treg, heap, 1, &rflags, &hstart, &hcnt, D3D12_TILE_MAPPING_FLAG_NONE);

  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
  UINT64 total = 0;
  g.dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &total);
  ID3D12Resource *tup = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *trb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);

  uint8_t *tu = nullptr;
  HR(tup->Map(0, nullptr, (void **)&tu));
  for (UINT y = 0; y < H; y++) {
    uint8_t *row = tu + y * fp.Footprint.RowPitch;
    for (UINT x = 0; x < W; x++) {
      row[x * 4 + 0] = (uint8_t)(x & 0xff);
      row[x * 4 + 1] = (uint8_t)(y & 0xff);
      row[x * 4 + 2] = 0xAB;
      row[x * 4 + 3] = 0xFF;
    }
  }
  tup->Unmap(0, nullptr);

  g.begin();
  D3D12_TEXTURE_COPY_LOCATION tsrc = {tup, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {fp}};
  D3D12_TEXTURE_COPY_LOCATION tdst = {tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  g.list->CopyTextureRegion(&tdst, 0, 0, 0, &tsrc, nullptr);
  D3D12_RESOURCE_BARRIER tbar = transition(tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g.list->ResourceBarrier(1, &tbar);
  D3D12_TEXTURE_COPY_LOCATION rdst = {trb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {fp}};
  g.list->CopyTextureRegion(&rdst, 0, 0, 0, &tdst, nullptr);
  g.submit_and_wait();

  uint8_t *tr = nullptr;
  HR(trb->Map(0, nullptr, (void **)&tr));
  UINT tbad = 0;
  for (UINT y = 0; y < H; y++) {
    const uint8_t *row = tr + y * fp.Footprint.RowPitch;
    for (UINT x = 0; x < W; x++) {
      if (row[x * 4 + 0] != (uint8_t)(x & 0xff) || row[x * 4 + 1] != (uint8_t)(y & 0xff) || row[x * 4 + 2] != 0xAB ||
          row[x * 4 + 3] != 0xFF)
        tbad++;
    }
  }
  CHECK(tbad == 0, "Reserved 2D texture upload -> readback: %u bad pixels of %u", tbad, W * H);
  trb->Unmap(0, nullptr);

  trb->Release();
  tup->Release();
  tex->Release();
  rb->Release();
  up->Release();
  bufB->Release();
  bufA->Release();
  heap->Release();
  CHECK(g.release() == 0, "device released");
  return finish("M4 tiled resources");
}
