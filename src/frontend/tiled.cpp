#include "frontend.hpp"
#include "desc_sidecar.hpp"
#include "castable_validate.hpp"
#include "format_caps.hpp"

#include <algorithm>
#include <vector>

namespace d3d12mtl {

d3dmtl_handle Heap::ensure_mtl_heap() {
  if (!storage_) {
    storage_ = std::make_shared<HeapStorage>();
    storage_->device_handle = device()->handle();
  }
  if (storage_->heap) return storage_->heap;
  d3dmtl_heap_create a = {};
  a.device = device()->handle();
  a.size = std::max<UINT64>(desc_.SizeInBytes, 65536);
  a.storage = D3DMTL_STORAGE_PRIVATE;
  if (backend_call(D3DMTL_CALL_HEAP_CREATE, &a) == D3DMTL_OK) storage_->heap = a.heap;
  return storage_->heap;
}

HRESULT STDMETHODCALLTYPE Device::CreateReservedResource(const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES,
                                                         const D3D12_CLEAR_VALUE *clear, REFIID riid, void **ppv) {
  if (ppv) *ppv = nullptr;
  if (!desc) return E_INVALIDARG;
  if (!supports_placement_sparse()) return E_NOTIMPL;
  if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
    if (desc->Layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR || clear != nullptr) return E_INVALIDARG;
    if (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) return E_INVALIDARG;
  } else {
    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) return E_INVALIDARG;
    if (desc->Layout != D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE) return E_INVALIDARG;
    D3D12_FORMAT_SUPPORT1 s1 = D3D12_FORMAT_SUPPORT1_NONE;
    D3D12_FORMAT_SUPPORT2 s2 = D3D12_FORMAT_SUPPORT2_NONE;
    if (FAILED(query_dxgi_format_support(desc->Format, s1, s2)) || !(s2 & D3D12_FORMAT_SUPPORT2_TILED))
      return E_INVALIDARG;
    if (desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && !(s1 & D3D12_FORMAT_SUPPORT1_TEXTURE3D))
      return E_INVALIDARG;
    if ((desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
        !is_typeless_dxgi_format(desc->Format) && !is_typed_uav_dxgi_format(desc->Format))
      return E_INVALIDARG;
  }
  D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
  HRESULT hr = make_resource(this, hp, D3D12_HEAP_FLAG_NONE, *desc, Placement(), false, true, riid, ppv);
  if (SUCCEEDED(hr) && ppv && *ppv) sidecar_ensure_residency(static_cast<Resource *>(*ppv));
  return hr;
}

HRESULT STDMETHODCALLTYPE Device::CreateReservedResource1(const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES s,
                                                          const D3D12_CLEAR_VALUE *c, ID3D12ProtectedResourceSession *,
                                                          REFIID riid, void **ppv) {
  return CreateReservedResource(desc, s, c, riid, ppv);
}

HRESULT STDMETHODCALLTYPE Device::CreateReservedResource2(const D3D12_RESOURCE_DESC *desc, D3D12_BARRIER_LAYOUT layout,
                                                          const D3D12_CLEAR_VALUE *, ID3D12ProtectedResourceSession *,
                                                          UINT32 castable, const DXGI_FORMAT *castable_formats, REFIID riid, void **ppv) {
  if (ppv) *ppv = nullptr;
  if (!desc) return E_INVALIDARG;
  if (!validate_castable_resource(*desc, layout, true, castable, castable_formats)) return E_INVALIDARG;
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
  bool is_3d = false;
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
  t.is_3d = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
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
  if (mip >= t.std_mips) return (uint64_t)t.slices * t.std_total + (uint64_t)slice * t.tail_tiles + c.X;
  const Tiling::Mip &m = t.mip[mip];
  return (uint64_t)slice * t.std_total + m.start + ((uint64_t)c.Z * m.h + c.Y) * m.w + c.X;
}

struct TilePos { uint32_t level, slice, x, y, z; bool tail; };
TilePos tile_pos(const Tiling &t, uint64_t idx) {
  if (t.buffer) return {0, 0, (uint32_t)idx, 0, 0, false};
  const uint64_t all_std = (uint64_t)t.slices * t.std_total;
  if (idx >= all_std) {
    const uint64_t tr = idx - all_std;
    const uint32_t tt = std::max<uint32_t>(1, t.tail_tiles);
    return {t.std_mips, (uint32_t)(tr / tt), (uint32_t)(tr % tt), 0, 0, true};
  }
  uint32_t slice = (uint32_t)(idx / t.std_total), r = (uint32_t)(idx % t.std_total);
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
  if (!t.buffer && mip >= t.std_mips) {
    for (UINT z = 0; z < sz.Depth; z++) {
      const uint64_t tb = (uint64_t)t.slices * t.std_total + (uint64_t)(slice + z) * t.tail_tiles;
      for (UINT x = 0; x < sz.Width; x++) out.push_back(tb + c.X + x);
    }
    return;
  }
  const Tiling::Mip &m = t.mip[mip];
  for (UINT z = 0; z < sz.Depth; z++) {
    const uint64_t sb = (!t.buffer && !t.is_3d) ? (uint64_t)(slice + z) * t.std_total : (uint64_t)slice * t.std_total;
    const uint64_t zz = (!t.buffer && !t.is_3d) ? (uint64_t)c.Z : (uint64_t)(c.Z + z);
    for (UINT y = 0; y < sz.Height; y++)
      for (UINT x = 0; x < sz.Width; x++)
        out.push_back(sb + m.start + (zz * m.h + c.Y + y) * m.w + c.X + x);
  }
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
}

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
    packed->NumTilesForPackedMips = t.tail_tiles * t.slices;
    packed->StartTileIndexInOverallResource = t.tail_tiles ? t.slices * t.std_total : 0;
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
        subs[i] = {m.w, (UINT16)m.h, (UINT16)m.d, slice * t.std_total + m.start};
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
  std::vector<UINT> reg_counts;
  if (!num_regions || !coords) {
    for (uint64_t i = 0; i < (uint64_t)t.per_slice * t.slices; i++) idx.push_back(i);
    reg_counts.push_back((UINT)idx.size());
  } else {
    reg_counts.reserve(num_regions);
    for (UINT i = 0; i < num_regions; i++) {
      const size_t before = idx.size();
      D3D12_TILE_REGION_SIZE sz = sizes ? sizes[i] : D3D12_TILE_REGION_SIZE{1, FALSE, 1, 1, 1};
      region_tiles(t, coords[i], sz, idx);
      reg_counts.push_back((UINT)(idx.size() - before));
    }
  }
  std::vector<std::pair<uint64_t, int64_t>> tiles;
  size_t at = 0;
  const UINT nr = num_ranges ? num_ranges : 1;
  for (UINT i = 0; i < nr && at < idx.size(); i++) {
    const D3D12_TILE_RANGE_FLAGS f = flags ? flags[i] : D3D12_TILE_RANGE_FLAG_NONE;
    UINT n = 0;
    if (counts) n = counts[i];
    else if (nr == 1) n = (UINT)(idx.size() - at);
    else if (i < reg_counts.size() && nr == reg_counts.size()) n = reg_counts[i];
    else n = 1;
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
  d3dmtl_handle mtl_heap = any_map && heap ? static_cast<Heap *>(heap)->ensure_mtl_heap() : 0;
  const size_t total_tiles = (size_t)t.per_slice * (size_t)t.slices;
  if (r->tile_map.size() < total_tiles) r->tile_map.resize(total_tiles, {0, -1});
  for (const auto &p : tiles) {
    if (p.first < r->tile_map.size())
      r->tile_map[(size_t)p.first] = p.second >= 0 ? std::make_pair(mtl_heap, p.second) : std::make_pair((d3dmtl_handle)0, (int64_t)-1);
  }
  sidecar_sync_residency(r);
  d3dmtl_tile_mapping_update a = {};
  a.queue = queue_;
  a.resource = r->handle();
  a.heap = mtl_heap;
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
  if (!n) return;
  const size_t dst_total = (size_t)dt.per_slice * (size_t)dt.slices;
  const size_t src_total = (size_t)st.per_slice * (size_t)st.slices;
  if (d->tile_map.size() < dst_total) d->tile_map.resize(dst_total, {0, -1});
  if (s->tile_map.size() < src_total) s->tile_map.resize(src_total, {0, -1});
  std::vector<std::pair<d3dmtl_handle, int64_t>> snap(n, {0, -1});
  for (size_t i = 0; i < n; i++) {
    if (si[i] < s->tile_map.size()) snap[i] = s->tile_map[(size_t)si[i]];
  }
  for (size_t i = 0; i < n; i++) {
    if (di[i] < d->tile_map.size()) d->tile_map[(size_t)di[i]] = snap[i];
  }
  sidecar_sync_residency(d);
  for (size_t i = 0; i < n;) {
    const d3dmtl_handle h = snap[i].second >= 0 ? snap[i].first : 0;
    size_t j = i + 1;
    while (j < n && (snap[j].second >= 0 ? snap[j].first : (d3dmtl_handle)0) == h) j++;
    std::vector<std::pair<uint64_t, int64_t>> batch;
    batch.reserve(j - i);
    for (size_t k = i; k < j; k++) batch.push_back({di[k], snap[k].second});
    std::vector<d3dmtl_tile_op> ops = tile_ops(dt, batch);
    if (!ops.empty()) {
      d3dmtl_tile_mapping_update a = {};
      a.queue = queue_;
      a.resource = d->handle();
      a.heap = h;
      a.is_buffer = dt.buffer;
      a.count = (uint32_t)ops.size();
      a.ops = (uint64_t)(uintptr_t)ops.data();
      backend_call(D3DMTL_CALL_UPDATE_TILE_MAPPINGS, &a);
    }
    i = j;
  }
}

void STDMETHODCALLTYPE CommandList::CopyTiles(ID3D12Resource *pTiledResource,
                                              const D3D12_TILED_RESOURCE_COORDINATE *pStart,
                                              const D3D12_TILE_REGION_SIZE *pSize, ID3D12Resource *pBuffer,
                                              UINT64 buf_off, D3D12_TILE_COPY_FLAGS flags) {
  if (in_render_pass_) { list_error_ = true; return; }
  if (!pTiledResource || !pBuffer) return;
  auto *tiled = static_cast<Resource *>(pTiledResource);
  auto *buf = static_cast<Resource *>(pBuffer);
  const bool to_tiled = (flags & D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE) != 0;
  const bool to_buf = (flags & D3D12_TILE_COPY_FLAG_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER) != 0;
  if (!to_tiled && !to_buf) return;
  hold(tiled);
  hold(buf);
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
      const uint32_t bpr = ((shape.WidthInTexels + blk - 1) / blk) * fi.bytes;
      const uint32_t bpi = bpr * ((shape.HeightInTexels + blk - 1) / blk);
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

}
