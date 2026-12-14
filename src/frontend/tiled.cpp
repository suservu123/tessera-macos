#include "frontend.hpp"

#include <algorithm>
#include <vector>

namespace d3d12mtl {

d3dmtl_handle Heap::ensure_mtl_heap() {
  if (heap_) return heap_;
  d3dmtl_heap_create a = {};
  a.device = device()->handle();
  a.size = std::max<UINT64>(desc_.SizeInBytes, 65536);
  a.storage = D3DMTL_STORAGE_PRIVATE;
  if (backend_call(D3DMTL_CALL_HEAP_CREATE, &a) == D3DMTL_OK) heap_ = a.heap;
  return heap_;
}

HRESULT STDMETHODCALLTYPE Device::CreateReservedResource(const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES,
                                                         const D3D12_CLEAR_VALUE *, REFIID riid, void **ppv) {
  if (!desc) return E_INVALIDARG;
  if (!supports_placement_sparse()) return E_NOTIMPL;
  D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
  return make_resource(this, hp, D3D12_HEAP_FLAG_NONE, *desc, Placement(), false, true, riid, ppv);
}

HRESULT STDMETHODCALLTYPE Device::CreateReservedResource1(const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES s,
                                                          const D3D12_CLEAR_VALUE *c, ID3D12ProtectedResourceSession *,
                                                          REFIID riid, void **ppv) {
  return CreateReservedResource(desc, s, c, riid, ppv);
}

HRESULT STDMETHODCALLTYPE Device::CreateReservedResource2(const D3D12_RESOURCE_DESC *desc, D3D12_BARRIER_LAYOUT,
                                                          const D3D12_CLEAR_VALUE *, ID3D12ProtectedResourceSession *,
                                                          UINT32 castable, const DXGI_FORMAT *, REFIID riid, void **ppv) {
  if (!desc) return E_INVALIDARG;
  if (!supports_placement_sparse()) return E_NOTIMPL;
  D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
  return make_resource(this, hp, D3D12_HEAP_FLAG_NONE, *desc, Placement(), castable > 0, true, riid, ppv);
}

namespace {
constexpr UINT64 kTile = 65536;
constexpr UINT kPackedTile = 0xffffffffu;

struct Tiling {
  uint32_t tw = 1, th = 1, td = 1;
  uint32_t mips = 1, slices = 1, std_mips = 1, tail_tiles = 0;
  struct Mip { uint32_t w, h, d, start; };
  std::vector<Mip> mip;
  uint32_t std_total = 0, per_slice = 0;
  bool buffer = false;
};

Tiling make_tiling(Resource *r) {
  Tiling t;
  const D3D12_RESOURCE_DESC &d = r->desc();
  if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
    t.buffer = true;
    uint32_t n = (uint32_t)((d.Width + kTile - 1) / kTile);
    t.mip.push_back({n, 1, 1, 0});
    t.std_total = t.per_slice = n;
    return t;
  }
  t.tw = r->sparse_tile_w; t.th = r->sparse_tile_h; t.td = r->sparse_tile_d;
  t.mips = d.MipLevels;
  t.slices = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : d.DepthOrArraySize;
  t.std_mips = std::min<uint32_t>(r->first_mip_in_tail, t.mips);
  t.tail_tiles = t.std_mips < t.mips ? (r->tail_size_bytes + kTile - 1) / kTile : 0;
  uint32_t start = 0;
  for (uint32_t m = 0; m < t.std_mips; m++) {
    uint32_t w = std::max<uint64_t>(1, d.Width >> m), h = std::max<uint32_t>(1, d.Height >> m);
    uint32_t dp = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? std::max<uint32_t>(1, d.DepthOrArraySize >> m) : 1;
    Tiling::Mip mp = {(w + t.tw - 1) / t.tw, (h + t.th - 1) / t.th, (dp + t.td - 1) / t.td, start};
    start += mp.w * mp.h * mp.d;
    t.mip.push_back(mp);
  }
  t.std_total = start;
  t.per_slice = start + t.tail_tiles;
  return t;
}

uint64_t tile_index(const Tiling &t, const D3D12_TILED_RESOURCE_COORDINATE &c) {
  if (t.buffer) return c.X;
  uint32_t mip = c.Subresource % t.mips, slice = c.Subresource / t.mips;
  uint64_t base = (uint64_t)slice * t.per_slice;
  if (mip >= t.std_mips) return base + t.std_total + c.X;
  const Tiling::Mip &m = t.mip[mip];
  return base + m.start + ((uint64_t)c.Z * m.h + c.Y) * m.w + c.X;
}

struct TilePos { uint32_t level, slice, x, y, z; bool tail; };
TilePos tile_pos(const Tiling &t, uint64_t idx) {
  if (t.buffer) return {0, 0, (uint32_t)idx, 0, 0, false};
  uint32_t slice = (uint32_t)(idx / t.per_slice), r = (uint32_t)(idx % t.per_slice);
  if (r >= t.std_total) return {t.std_mips, slice, r - t.std_total, 0, 0, true};
  for (uint32_t m = 0; m < t.std_mips; m++) {
    const Tiling::Mip &mp = t.mip[m];
    if (r < mp.start + mp.w * mp.h * mp.d) {
      uint32_t rr = r - mp.start;
      return {m, slice, rr % mp.w, (rr / mp.w) % mp.h, rr / (mp.w * mp.h), false};
    }
  }
  return {0, slice, 0, 0, 0, false};
}

void region_tiles(const Tiling &t, const D3D12_TILED_RESOURCE_COORDINATE &c, const D3D12_TILE_REGION_SIZE &sz,
                  std::vector<uint64_t> &out) {
  if (!sz.UseBox) {
    uint64_t base = tile_index(t, c);
    for (UINT i = 0; i < sz.NumTiles; i++) out.push_back(base + i);
    return;
  }
  uint32_t mip = t.buffer ? 0 : c.Subresource % t.mips, slice = t.buffer ? 0 : c.Subresource / t.mips;
  uint64_t base = (uint64_t)slice * t.per_slice;
  if (!t.buffer && mip >= t.std_mips) {
    for (UINT x = 0; x < sz.Width; x++) out.push_back(base + t.std_total + c.X + x);
    return;
  }
  const Tiling::Mip &m = t.mip[mip];
  for (UINT z = 0; z < sz.Depth; z++)
    for (UINT y = 0; y < sz.Height; y++)
      for (UINT x = 0; x < sz.Width; x++)
        out.push_back(base + m.start + ((uint64_t)(c.Z + z) * m.h + c.Y + y) * m.w + c.X + x);
}

std::vector<d3dmtl_tile_op> tile_ops(const Tiling &t, const std::vector<std::pair<uint64_t, int64_t>> &tiles) {
  std::vector<d3dmtl_tile_op> ops;
  for (size_t i = 0; i < tiles.size();) {
    size_t j = i + 1;
    const TilePos p = tile_pos(t, tiles[i].first);
    while (j < tiles.size() && (tiles[j].second < 0) == (tiles[i].second < 0) &&
           tiles[j].first == tiles[j - 1].first + 1 &&
           (tiles[i].second < 0 || tiles[j].second == tiles[j - 1].second + 1)) {
      const TilePos q = tile_pos(t, tiles[j].first);
      if (!t.buffer && (q.level != p.level || q.slice != p.slice || q.y != p.y || q.z != p.z || q.tail != p.tail)) break;
      j++;
    }
    d3dmtl_tile_op op = {};
    op.map = tiles[i].second >= 0;
    op.heap_offset = op.map ? (uint64_t)tiles[i].second : 0;
    if (t.buffer) {
      op.buf_offset = p.x;
      op.buf_count = j - i;
    } else {
      op.level = p.level; op.slice = p.slice;
      op.x = p.x; op.y = p.y; op.z = p.z; op.w = (uint32_t)(j - i); op.h = 1; op.d = 1;
    }
    ops.push_back(op);
    i = j;
  }
  return ops;
}
} // namespace

void STDMETHODCALLTYPE Device::GetResourceTiling(ID3D12Resource *res, UINT *num_tiles, D3D12_PACKED_MIP_INFO *packed,
                                                 D3D12_TILE_SHAPE *shape, UINT *num_sub, UINT first_sub,
                                                 D3D12_SUBRESOURCE_TILING *subs) {
  auto *r = static_cast<Resource *>(res);
  if (!r || !r->sparse) {
    if (num_tiles) *num_tiles = 0;
    if (packed) *packed = {};
    if (shape) *shape = {};
    if (num_sub) *num_sub = 0;
    return;
  }
  const Tiling t = make_tiling(r);
  if (num_tiles) *num_tiles = (UINT)((uint64_t)t.per_slice * t.slices);
  if (packed) {
    packed->NumStandardMips = (UINT8)t.std_mips;
    packed->NumPackedMips = (UINT8)(t.buffer ? 0 : t.mips - t.std_mips);
    packed->NumTilesForPackedMips = t.tail_tiles;
    packed->StartTileIndexInOverallResource = t.tail_tiles ? t.std_total : 0;
  }
  if (shape) *shape = t.buffer ? D3D12_TILE_SHAPE{(UINT)kTile, 1, 1} : D3D12_TILE_SHAPE{t.tw, t.th, t.td};
  if (num_sub && subs) {
    const UINT total = t.buffer ? 1 : t.mips * t.slices;
    UINT n = std::min(*num_sub, first_sub < total ? total - first_sub : 0);
    for (UINT i = 0; i < n; i++) {
      UINT sub = first_sub + i;
      uint32_t mip = t.buffer ? 0 : sub % t.mips, slice = t.buffer ? 0 : sub / t.mips;
      if (!t.buffer && mip >= t.std_mips) {
        subs[i] = {0, 0, 0, kPackedTile};
      } else {
        const Tiling::Mip &m = t.mip[mip];
        subs[i] = {m.w, (UINT16)m.h, (UINT16)m.d, slice * t.per_slice + m.start};
      }
    }
    *num_sub = n;
  } else if (num_sub) {
    *num_sub = t.buffer ? 1 : t.mips * t.slices;
  }
}

void STDMETHODCALLTYPE CommandQueue::UpdateTileMappings(ID3D12Resource *res, UINT num_regions,
                                                        const D3D12_TILED_RESOURCE_COORDINATE *coords,
                                                        const D3D12_TILE_REGION_SIZE *sizes, ID3D12Heap *heap, UINT num_ranges,
                                                        const D3D12_TILE_RANGE_FLAGS *flags, const UINT *heap_offsets,
                                                        const UINT *counts, D3D12_TILE_MAPPING_FLAGS) {
  auto *r = static_cast<Resource *>(res);
  if (!r || !r->sparse) return;
  const Tiling t = make_tiling(r);
  std::vector<uint64_t> idx;
  if (!num_regions || !coords) {
    for (uint64_t i = 0; i < (uint64_t)t.per_slice * t.slices; i++) idx.push_back(i);
  } else {
    for (UINT i = 0; i < num_regions; i++) {
      D3D12_TILE_REGION_SIZE sz = sizes ? sizes[i] : D3D12_TILE_REGION_SIZE{1, FALSE, 1, 1, 1};
      region_tiles(t, coords[i], sz, idx);
    }
  }
  std::vector<std::pair<uint64_t, int64_t>> tiles;
  size_t at = 0;
  const UINT nr = num_ranges ? num_ranges : 1;
  for (UINT i = 0; i < nr && at < idx.size(); i++) {
    const D3D12_TILE_RANGE_FLAGS f = flags ? flags[i] : D3D12_TILE_RANGE_FLAG_NONE;
    const UINT n = counts ? counts[i] : (UINT)(idx.size() - at);
    const UINT first = heap_offsets ? heap_offsets[i] : 0;
    for (UINT k = 0; k < n && at < idx.size(); k++, at++) {
      if (f & D3D12_TILE_RANGE_FLAG_SKIP) continue;
      if (f & D3D12_TILE_RANGE_FLAG_NULL) tiles.push_back({idx[at], -1});
      else if (f & D3D12_TILE_RANGE_FLAG_REUSE_SINGLE_TILE) tiles.push_back({idx[at], (int64_t)first});
      else tiles.push_back({idx[at], (int64_t)first + k});
    }
  }
  std::vector<d3dmtl_tile_op> ops = tile_ops(t, tiles);
  if (ops.empty()) return;
  bool any_map = false;
  for (auto &o : ops) any_map |= o.map != 0;
  d3dmtl_tile_mapping_update a = {};
  a.queue = queue_;
  a.resource = r->handle();
  a.heap = any_map && heap ? static_cast<Heap *>(heap)->ensure_mtl_heap() : 0;
  a.is_buffer = t.buffer;
  a.count = (uint32_t)ops.size();
  a.ops = (uint64_t)(uintptr_t)ops.data();
  backend_call(D3DMTL_CALL_UPDATE_TILE_MAPPINGS, &a);
}

void STDMETHODCALLTYPE CommandQueue::CopyTileMappings(ID3D12Resource *dst, const D3D12_TILED_RESOURCE_COORDINATE *dc,
                                                      ID3D12Resource *src, const D3D12_TILED_RESOURCE_COORDINATE *sc,
                                                      const D3D12_TILE_REGION_SIZE *size, D3D12_TILE_MAPPING_FLAGS) {
  auto *d = static_cast<Resource *>(dst);
  auto *s = static_cast<Resource *>(src);
  if (!d || !s || !d->sparse || !s->sparse || !dc || !sc || !size) return;
  const Tiling dt = make_tiling(d), st = make_tiling(s);
  std::vector<uint64_t> di, si;
  D3D12_TILE_REGION_SIZE sz = *size;
  region_tiles(st, *sc, sz, si);
  region_tiles(dt, *dc, sz, di);
  const size_t n = std::min(di.size(), si.size());
  std::vector<d3dmtl_tile_copy_op> ops;
  for (size_t i = 0; i < n;) {
    size_t j = i + 1;
    const TilePos p = tile_pos(st, si[i]), q = tile_pos(dt, di[i]);
    while (j < n && si[j] == si[j - 1] + 1 && di[j] == di[j - 1] + 1) {
      if (!st.buffer) {
        const TilePos a = tile_pos(st, si[j]), b = tile_pos(dt, di[j]);
        if (a.level != p.level || a.slice != p.slice || a.y != p.y || a.z != p.z || a.tail != p.tail ||
            b.level != q.level || b.slice != q.slice || b.y != q.y || b.z != q.z || b.tail != q.tail)
          break;
      }
      j++;
    }
    d3dmtl_tile_copy_op op = {};
    if (st.buffer) {
      op.src_offset = p.x; op.dst_offset = q.x; op.count = j - i;
    } else {
      op.src_x = p.x; op.src_y = p.y; op.src_z = p.z; op.w = (uint32_t)(j - i); op.h = 1; op.d = 1;
      op.src_level = p.level; op.src_slice = p.slice;
      op.dst_x = q.x; op.dst_y = q.y; op.dst_z = q.z; op.dst_level = q.level; op.dst_slice = q.slice;
    }
    ops.push_back(op);
    i = j;
  }
  if (ops.empty()) return;
  d3dmtl_tile_mapping_copy a = {};
  a.queue = queue_;
  a.src = s->handle();
  a.dst = d->handle();
  a.is_buffer = st.buffer;
  a.count = (uint32_t)ops.size();
  a.ops = (uint64_t)(uintptr_t)ops.data();
  backend_call(D3DMTL_CALL_COPY_TILE_MAPPINGS, &a);
}

void STDMETHODCALLTYPE CommandList::CopyTiles(ID3D12Resource *pTiledResource,
                                              const D3D12_TILED_RESOURCE_COORDINATE *pStart,
                                              const D3D12_TILE_REGION_SIZE *pSize, ID3D12Resource *pBuffer,
                                              UINT64 buf_off, D3D12_TILE_COPY_FLAGS flags) {
  if (!pTiledResource || !pBuffer) return;
  auto *tiled = static_cast<Resource *>(pTiledResource);
  auto *buf = static_cast<Resource *>(pBuffer);
  const bool to_tiled = (flags & D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE) != 0;
  const bool to_buf = (flags & D3D12_TILE_COPY_FLAG_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER) != 0;
  if (!to_tiled && !to_buf) return;
  constexpr uint64_t kTileBytes = 65536;

  if (tiled->is_buffer()) {
    const uint64_t start_tile = pStart ? (uint64_t)pStart->X : 0;
    const uint64_t ntiles = pSize ? (uint64_t)std::max<UINT>(1, pSize->NumTiles) : 1;
    const uint64_t res_size = tiled->desc().Width;
    const uint64_t t_off = start_tile * kTileBytes;
    if (t_off >= res_size) return;
    const uint64_t copy_bytes = std::min<uint64_t>(ntiles * kTileBytes, res_size - t_off);
    auto *c = emit<d3dmtl_cmd_copy_buffer>(D3DMTL_CMD_COPY_BUFFER);
    if (to_tiled) {
      c->src = buf->handle(); c->src_offset = buf_off;
      c->dst = tiled->handle(); c->dst_offset = t_off;
    } else {
      c->src = tiled->handle(); c->src_offset = t_off;
      c->dst = buf->handle(); c->dst_offset = buf_off;
    }
    c->size = copy_bytes;
    return;
  }

  const UINT sub = pStart ? pStart->Subresource : 0;
  D3D12_TILE_SHAPE shape = {};
  D3D12_SUBRESOURCE_TILING sub_tiling = {};
  UINT num_sub = 1;
  device()->GetResourceTiling(pTiledResource, nullptr, nullptr, &shape, &num_sub, sub, &sub_tiling);
  if (!shape.WidthInTexels || !shape.HeightInTexels || !shape.DepthInTexels) return;

  uint32_t level = 0, slice = 0;
  tiled->subresource(sub, &level, &slice);
  const auto &rd = tiled->desc();
  const uint32_t mip_w = std::max<uint32_t>(1, (uint32_t)(rd.Width >> level));
  const uint32_t mip_h = std::max<uint32_t>(1, rd.Height >> level);
  const uint32_t mip_d = rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
                             ? std::max<uint32_t>(1, (uint32_t)rd.DepthOrArraySize >> level) : 1;
  const FormatInfo fi = format_info(rd.Format);
  if (!fi.bytes) return;
  const uint32_t blk = std::max<uint32_t>(1, fi.block);

  uint32_t sx = pStart ? pStart->X : 0;
  uint32_t sy = pStart ? pStart->Y : 0;
  uint32_t sz = pStart ? pStart->Z : 0;
  const bool use_box = pSize && pSize->UseBox;
  const uint32_t bw = use_box ? std::max<uint32_t>(1, pSize->Width) : 1;
  const uint32_t bh = use_box ? std::max<uint32_t>(1, pSize->Height) : 1;
  const uint32_t bd = use_box ? std::max<uint32_t>(1, pSize->Depth) : 1;
  const uint32_t total = use_box ? (bw * bh * bd) : (pSize ? std::max<uint32_t>(1, pSize->NumTiles) : 1);
  const uint32_t row_tiles = std::max<uint32_t>(1, sub_tiling.WidthInTiles);
  const uint32_t col_tiles = std::max<uint32_t>(1, sub_tiling.HeightInTiles);

  uint32_t cx = sx, cy = sy, cz = sz;
  for (uint32_t i = 0; i < total; i++) {
    uint32_t tx, ty, tz;
    if (use_box) {
      tx = sx + (i % bw);
      ty = sy + ((i / bw) % bh);
      tz = sz + (i / (bw * bh));
    } else {
      tx = cx; ty = cy; tz = cz;
      if (++cx >= row_tiles) { cx = 0; if (++cy >= col_tiles) { cy = 0; cz++; } }
    }
    const uint32_t ox = tx * shape.WidthInTexels;
    const uint32_t oy = ty * shape.HeightInTexels;
    const uint32_t oz = tz * shape.DepthInTexels;
    if (ox < mip_w && oy < mip_h && oz < mip_d) {
      const uint32_t w = std::min<uint32_t>(shape.WidthInTexels, mip_w - ox);
      const uint32_t h = std::min<uint32_t>(shape.HeightInTexels, mip_h - oy);
      const uint32_t d = std::min<uint32_t>(shape.DepthInTexels, mip_d - oz);
      const uint32_t bpr = ((w + blk - 1) / blk) * fi.bytes;
      const uint32_t bpi = bpr * ((h + blk - 1) / blk);
      auto *c = emit<d3dmtl_cmd_copy_tex_buf>(to_tiled ? D3DMTL_CMD_COPY_BUF_TO_TEX : D3DMTL_CMD_COPY_TEX_TO_BUF);
      c->texture = tiled->handle();
      c->buffer = buf->handle();
      c->level = level;
      c->slice = slice;
      c->x = ox; c->y = oy; c->z = oz;
      c->width = w; c->height = h; c->depth = d;
      c->buffer_offset = buf_off;
      c->bytes_per_row = bpr;
      c->bytes_per_image = bpi;
    }
    buf_off += kTileBytes;
  }
}

} // namespace d3d12mtl
