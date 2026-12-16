#include "query_stats.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace d3d12mtl {

namespace {

struct HeapStatsData {
  UINT count = 0;
  std::unordered_map<UINT, D3D12_QUERY_DATA_PIPELINE_STATISTICS1> pstats;
  std::unordered_map<UINT, D3D12_QUERY_DATA_SO_STATISTICS> so[4];
};

struct ActiveSoSlot {
  uint64_t size = 0;
  uint64_t written = 0;
};

struct PredBucket {
  Resource *pred_buf = nullptr;
  UINT64 pred_off = 0;
  D3D12_PREDICATION_OP pred_op = D3D12_PREDICATION_OP_EQUAL_ZERO;
  D3D12_QUERY_DATA_PIPELINE_STATISTICS1 acc = {};
};

struct ActivePstat {
  QueryHeap *heap = nullptr;
  UINT idx = 0;
  std::vector<PredBucket> buckets;
};

struct StagingBuf {
  d3dmtl_handle dev = 0;
  d3dmtl_handle buf = 0;
  uint8_t *cpu = nullptr;
  uint64_t size = 0;
};

struct ReplayEvent {
  enum Kind { EndPstat, EndSo, Resolve } kind = EndPstat;
  QueryHeap *heap = nullptr;
  UINT idx = 0;
  UINT count = 0;
  D3D12_QUERY_TYPE type = D3D12_QUERY_TYPE_PIPELINE_STATISTICS;
  int stream = 0;
  std::vector<PredBucket> buckets;
  D3D12_QUERY_DATA_SO_STATISTICS so_val = {};
  size_t staging_idx = 0;
  uint64_t staging_off = 0;
};

struct CmdListStatsState {
  std::vector<ActivePstat> active_pstats;
  Resource *pred_buf = nullptr;
  UINT64 pred_off = 0;
  D3D12_PREDICATION_OP pred_op = D3D12_PREDICATION_OP_EQUAL_ZERO;
  QueryHeap *so_heap[4] = {};
  UINT so_idx[4] = {};
  D3D12_QUERY_DATA_SO_STATISTICS so_acc[4] = {};
  ActiveSoSlot so_slots[4] = {};
  std::vector<StagingBuf> stagings;
  std::vector<ReplayEvent> events;
};

std::mutex &qs_lock() {
  static auto *m = new std::mutex;
  return *m;
}

std::unordered_map<QueryHeap *, HeapStatsData> &heap_stats_map() {
  static auto *m = new std::unordered_map<QueryHeap *, HeapStatsData>;
  return *m;
}

std::unordered_map<CommandList *, CmdListStatsState> &cl_stats_map() {
  static auto *m = new std::unordered_map<CommandList *, CmdListStatsState>;
  return *m;
}

void free_stagings(std::vector<StagingBuf> &v) {
  for (auto &s : v) {
    if (s.buf) {
      d3dmtl_resource_destroy a = {s.dev, s.buf};
      backend_call(D3DMTL_CALL_RESOURCE_DESTROY, &a);
    }
  }
  v.clear();
}

uint64_t prims_for_draw(uint32_t prim, UINT count) {
  switch (prim) {
  case 0: return count;
  case 1: return count / 2;
  case 2: return count > 1 ? count - 1 : 0;
  case 3: return count / 3;
  case 4: return count > 2 ? count - 2 : 0;
  default: return count / 3;
  }
}

uint64_t verts_per_prim(uint32_t prim) {
  switch (prim) {
  case 0: return 1;
  case 1:
  case 2: return 2;
  default: return 3;
  }
}

int so_stream_index(D3D12_QUERY_TYPE type) {
  switch (type) {
  case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0: return 0;
  case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM1: return 1;
  case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM2: return 2;
  case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3: return 3;
  default: return -1;
  }
}

void add_pstat_fields(D3D12_QUERY_DATA_PIPELINE_STATISTICS1 &dst, const D3D12_QUERY_DATA_PIPELINE_STATISTICS1 &src) {
  dst.IAVertices += src.IAVertices;
  dst.IAPrimitives += src.IAPrimitives;
  dst.VSInvocations += src.VSInvocations;
  dst.GSInvocations += src.GSInvocations;
  dst.GSPrimitives += src.GSPrimitives;
  dst.CInvocations += src.CInvocations;
  dst.CPrimitives += src.CPrimitives;
  dst.PSInvocations += src.PSInvocations;
  dst.HSInvocations += src.HSInvocations;
  dst.DSInvocations += src.DSInvocations;
  dst.CSInvocations += src.CSInvocations;
  dst.ASInvocations += src.ASInvocations;
  dst.MSInvocations += src.MSInvocations;
  dst.MSPrimitives += src.MSPrimitives;
}

bool pred_allows(const PredBucket &b) {
  if (!b.pred_buf) return true;
  const uint8_t *cpu = b.pred_buf->cpu_data();
  if (!cpu || b.pred_off + 8 > b.pred_buf->desc().Width) return true;
  uint64_t val = 0;
  memcpy(&val, cpu + b.pred_off, 8);
  if (b.pred_op == D3D12_PREDICATION_OP_NOT_EQUAL_ZERO) return val == 0;
  return val != 0;
}

D3D12_QUERY_DATA_PIPELINE_STATISTICS1 eval_buckets(const std::vector<PredBucket> &buckets) {
  D3D12_QUERY_DATA_PIPELINE_STATISTICS1 total = {};
  for (const auto &b : buckets) {
    if (pred_allows(b)) add_pstat_fields(total, b.acc);
  }
  return total;
}

PredBucket &bucket_for(ActivePstat &ap, Resource *pbuf, UINT64 poff, D3D12_PREDICATION_OP pop) {
  if (!ap.buckets.empty()) {
    auto &back = ap.buckets.back();
    if (back.pred_buf == pbuf && back.pred_off == poff && back.pred_op == pop) return back;
  }
  ap.buckets.push_back({pbuf, poff, pop, {}});
  return ap.buckets.back();
}

}

void query_stats_init_heap(QueryHeap *qh) {
  if (!qh) return;
  const auto &d = qh->desc();
  if (d.Type != D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS &&
      d.Type != D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1 &&
      d.Type != D3D12_QUERY_HEAP_TYPE_SO_STATISTICS)
    return;
  std::lock_guard<std::mutex> g(qs_lock());
  auto &s = heap_stats_map()[qh];
  s.count = d.Count;
  s.pstats.clear();
  for (int k = 0; k < 4; k++) s.so[k].clear();
}

void query_stats_destroy_heap(QueryHeap *qh) {
  if (!qh) return;
  std::lock_guard<std::mutex> g(qs_lock());
  heap_stats_map().erase(qh);
}

void query_stats_reset_cmdlist(CommandList *cl) {
  if (!cl) return;
  std::vector<StagingBuf> to_free;
  {
    std::lock_guard<std::mutex> g(qs_lock());
    auto it = cl_stats_map().find(cl);
    if (it != cl_stats_map().end()) {
      to_free.swap(it->second.stagings);
      cl_stats_map().erase(it);
    }
  }
  free_stagings(to_free);
}

void query_stats_destroy_cmdlist(CommandList *cl) {
  query_stats_reset_cmdlist(cl);
}

void query_stats_set_predication(CommandList *cl, Resource *buf, UINT64 offset, D3D12_PREDICATION_OP op) {
  if (!cl) return;
  std::lock_guard<std::mutex> g(qs_lock());
  auto &st = cl_stats_map()[cl];
  st.pred_buf = buf;
  st.pred_off = offset;
  st.pred_op = op;
}

void query_stats_so_targets(CommandList *cl, UINT start, UINT n, const D3D12_STREAM_OUTPUT_BUFFER_VIEW *views) {
  if (!cl) return;
  std::lock_guard<std::mutex> g(qs_lock());
  auto &st = cl_stats_map()[cl];
  for (UINT i = 0; i < n && start + i < 4; i++) {
    st.so_slots[start + i].size = views ? views[i].SizeInBytes : 0;
    st.so_slots[start + i].written = 0;
  }
}

void query_stats_begin(CommandList *cl, QueryHeap *qh, D3D12_QUERY_TYPE type, UINT index) {
  if (!cl || !qh || index >= qh->desc().Count) return;
  std::lock_guard<std::mutex> g(qs_lock());
  auto &st = cl_stats_map()[cl];
  if (type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS || type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1) {
    for (auto &ap : st.active_pstats) {
      if (ap.heap == qh && ap.idx == index) {
        ap.buckets.clear();
        return;
      }
    }
    ActivePstat ap;
    ap.heap = qh;
    ap.idx = index;
    st.active_pstats.push_back(std::move(ap));
    return;
  }
  const int stream = so_stream_index(type);
  if (stream >= 0) {
    st.so_heap[stream] = qh;
    st.so_idx[stream] = index;
    st.so_acc[stream] = {};
  }
}

void query_stats_end(CommandList *cl, QueryHeap *qh, D3D12_QUERY_TYPE type, UINT index) {
  if (!cl || !qh || index >= qh->desc().Count) return;
  std::lock_guard<std::mutex> g(qs_lock());
  auto it = cl_stats_map().find(cl);
  if (it == cl_stats_map().end()) return;
  auto &st = it->second;
  auto hit = heap_stats_map().find(qh);
  if (type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS || type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1) {
    for (auto ait = st.active_pstats.begin(); ait != st.active_pstats.end(); ++ait) {
      if (ait->heap == qh && ait->idx == index) {
        const auto val = eval_buckets(ait->buckets);
        if (hit != heap_stats_map().end() && index < hit->second.count)
          hit->second.pstats[index] = val;
        ReplayEvent ev;
        ev.kind = ReplayEvent::EndPstat;
        ev.heap = qh;
        ev.idx = index;
        ev.buckets = std::move(ait->buckets);
        st.events.push_back(std::move(ev));
        st.active_pstats.erase(ait);
        break;
      }
    }
    return;
  }
  const int stream = so_stream_index(type);
  if (stream >= 0 && st.so_heap[stream] == qh && st.so_idx[stream] == index) {
    if (hit != heap_stats_map().end() && index < hit->second.count)
      hit->second.so[stream][index] = st.so_acc[stream];
    ReplayEvent ev;
    ev.kind = ReplayEvent::EndSo;
    ev.heap = qh;
    ev.idx = index;
    ev.stream = stream;
    ev.so_val = st.so_acc[stream];
    st.events.push_back(std::move(ev));
    st.so_heap[stream] = nullptr;
  }
}

void query_stats_note_draw(CommandList *cl, const PipelineState *pso, uint32_t primitive, UINT count, UINT instances) {
  if (!cl || count == 0 || instances == 0) return;
  std::lock_guard<std::mutex> g(qs_lock());
  auto it = cl_stats_map().find(cl);
  if (it == cl_stats_map().end()) return;
  auto &st = it->second;
  const bool any_so = st.so_heap[0] || st.so_heap[1] || st.so_heap[2] || st.so_heap[3];
  if (st.active_pstats.empty() && !any_so) return;

  const uint64_t verts = (uint64_t)count * instances;
  const uint64_t prims = prims_for_draw(primitive, count) * instances;
  if (!st.active_pstats.empty()) {
    for (auto &ap : st.active_pstats) {
      auto &b = bucket_for(ap, st.pred_buf, st.pred_off, st.pred_op);
      b.acc.IAVertices += verts;
      b.acc.IAPrimitives += prims;
      b.acc.VSInvocations += verts;
      if (pso && pso->has_gs()) {
        b.acc.GSInvocations += prims;
        b.acc.GSPrimitives += prims;
      }
      if (pso && pso->has_hs()) b.acc.HSInvocations += prims;
      if (pso && pso->has_ds()) b.acc.DSInvocations += verts;
      if (!pso || pso->rasterized()) {
        b.acc.CInvocations += prims;
        b.acc.CPrimitives += prims;
        if (pso && pso->has_ps() && prims > 0) {
          const uint64_t px = cl->est_ps_pixels();
          if (px) b.acc.PSInvocations += px * instances;
        }
      }
    }
  }
  if (any_so && pso && pso->so_num_entries() > 0) {
    const uint64_t vpp = verts_per_prim(primitive);
    for (int s = 0; s < 4; s++) {
      if (!st.so_heap[s]) continue;
      uint64_t can_write = prims;
      bool any_slot = false;
      for (UINT slot = 0; slot < 4; slot++) {
        const uint32_t stride = pso->so_stride(slot);
        if (!stride || pso->so_slot_stream(slot) != (uint32_t)s) continue;
        any_slot = true;
        const uint64_t bpp = (uint64_t)stride * vpp;
        if (st.so_slots[slot].size <= st.so_slots[slot].written || bpp == 0) {
          can_write = 0;
        } else {
          const uint64_t fit = (st.so_slots[slot].size - st.so_slots[slot].written) / bpp;
          can_write = std::min(can_write, fit);
        }
      }
      if (!any_slot) continue;
      for (UINT slot = 0; slot < 4; slot++) {
        const uint32_t stride = pso->so_stride(slot);
        if (!stride || pso->so_slot_stream(slot) != (uint32_t)s) continue;
        st.so_slots[slot].written += can_write * (uint64_t)stride * vpp;
      }
      st.so_acc[s].NumPrimitivesWritten += can_write;
      st.so_acc[s].PrimitivesStorageNeeded += prims;
    }
  }
}

void query_stats_note_dispatch(CommandList *cl, const PipelineState *pso, UINT x, UINT y, UINT z) {
  if (!cl) return;
  std::lock_guard<std::mutex> g(qs_lock());
  auto it = cl_stats_map().find(cl);
  if (it == cl_stats_map().end() || it->second.active_pstats.empty()) return;
  auto &st = it->second;
  const uint64_t tg = pso ? (uint64_t)pso->cs_threads() : 1ull;
  const uint64_t invocs = (uint64_t)x * y * z * tg;
  for (auto &ap : st.active_pstats) {
    bucket_for(ap, st.pred_buf, st.pred_off, st.pred_op).acc.CSInvocations += invocs;
  }
}

void query_stats_note_dispatch_mesh(CommandList *cl, const PipelineState *pso, UINT x, UINT y, UINT z) {
  if (!cl) return;
  std::lock_guard<std::mutex> g(qs_lock());
  auto it = cl_stats_map().find(cl);
  if (it == cl_stats_map().end() || it->second.active_pstats.empty()) return;
  auto &st = it->second;
  const uint64_t groups = (uint64_t)x * y * z;
  for (auto &ap : st.active_pstats) {
    auto &b = bucket_for(ap, st.pred_buf, st.pred_off, st.pred_op);
    if (pso && pso->has_as()) b.acc.ASInvocations += groups;
    b.acc.MSInvocations += groups;
  }
}

bool query_stats_resolve(CommandList *cl, QueryHeap *qh, D3D12_QUERY_TYPE type, UINT start, UINT count,
                         d3dmtl_handle *out_buf, uint64_t *out_off, uint64_t *out_bytes) {
  if (!cl || !qh || !count || start >= qh->desc().Count) return false;
  const UINT clamped = std::min<UINT>(count, qh->desc().Count - start);
  const size_t stride = type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS ? sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS)
                      : type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1 ? sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1)
                      : sizeof(D3D12_QUERY_DATA_SO_STATISTICS);
  const uint64_t bytes = (uint64_t)clamped * stride;
  d3dmtl_buffer_create a = {};
  a.device = cl->device()->handle();
  a.size = std::max<uint64_t>(bytes, 16u);
  a.storage = D3DMTL_STORAGE_SHARED;
  if (backend_call(D3DMTL_CALL_BUFFER_CREATE, &a) != D3DMTL_OK || !a.buffer || !a.cpu_address) return false;

  StagingBuf sb;
  sb.dev = a.device;
  sb.buf = a.buffer;
  sb.cpu = reinterpret_cast<uint8_t *>((uintptr_t)a.cpu_address);
  sb.size = bytes;
  memset(sb.cpu, 0, bytes);

  std::lock_guard<std::mutex> g(qs_lock());
  auto &st = cl_stats_map()[cl];
  auto hit = heap_stats_map().find(qh);
  if (hit != heap_stats_map().end()) {
    for (UINT i = 0; i < clamped; i++) {
      if (type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS || type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1) {
        auto pit = hit->second.pstats.find(start + i);
        if (pit != hit->second.pstats.end())
          memcpy(sb.cpu + (size_t)i * stride, &pit->second, stride);
      } else {
        const int stream = so_stream_index(type);
        if (stream >= 0) {
          auto sit = hit->second.so[stream].find(start + i);
          if (sit != hit->second.so[stream].end())
            memcpy(sb.cpu + (size_t)i * stride, &sit->second, stride);
        }
      }
    }
  }
  const size_t sidx = st.stagings.size();
  st.stagings.push_back(sb);
  ReplayEvent ev;
  ev.kind = ReplayEvent::Resolve;
  ev.heap = qh;
  ev.idx = start;
  ev.count = clamped;
  ev.type = type;
  ev.staging_idx = sidx;
  ev.staging_off = 0;
  st.events.push_back(std::move(ev));

  *out_buf = sb.buf;
  *out_off = 0;
  *out_bytes = bytes;
  return true;
}

void query_stats_on_execute(CommandList *cl) {
  if (!cl) return;
  std::lock_guard<std::mutex> g(qs_lock());
  auto it = cl_stats_map().find(cl);
  if (it == cl_stats_map().end() || it->second.events.empty()) return;
  auto &st = it->second;
  for (const auto &ev : st.events) {
    auto hit = heap_stats_map().find(ev.heap);
    if (hit == heap_stats_map().end()) continue;
    if (ev.kind == ReplayEvent::EndPstat) {
      if (ev.idx < hit->second.count) hit->second.pstats[ev.idx] = eval_buckets(ev.buckets);
    } else if (ev.kind == ReplayEvent::EndSo) {
      if (ev.stream >= 0 && ev.stream < 4 && ev.idx < hit->second.count)
        hit->second.so[ev.stream][ev.idx] = ev.so_val;
    } else if (ev.kind == ReplayEvent::Resolve) {
      if (ev.staging_idx >= st.stagings.size()) continue;
      auto &sb = st.stagings[ev.staging_idx];
      const size_t stride = ev.type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS ? sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS)
                          : ev.type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1 ? sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1)
                          : sizeof(D3D12_QUERY_DATA_SO_STATISTICS);
      for (UINT i = 0; i < ev.count; i++) {
        if (ev.type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS || ev.type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1) {
          auto pit = hit->second.pstats.find(ev.idx + i);
          if (pit != hit->second.pstats.end())
            memcpy(sb.cpu + ev.staging_off + (size_t)i * stride, &pit->second, stride);
        } else {
          const int stream = so_stream_index(ev.type);
          if (stream >= 0) {
            auto sit = hit->second.so[stream].find(ev.idx + i);
            if (sit != hit->second.so[stream].end())
              memcpy(sb.cpu + ev.staging_off + (size_t)i * stride, &sit->second, stride);
          }
        }
      }
    }
  }
}

bool query_stats_read_pipeline(QueryHeap *qh, UINT index, D3D12_QUERY_DATA_PIPELINE_STATISTICS1 *out) {
  if (!qh || !out) return false;
  std::lock_guard<std::mutex> g(qs_lock());
  auto it = heap_stats_map().find(qh);
  if (it == heap_stats_map().end() || index >= it->second.count) return false;
  auto pit = it->second.pstats.find(index);
  *out = pit != it->second.pstats.end() ? pit->second : D3D12_QUERY_DATA_PIPELINE_STATISTICS1{};
  return true;
}

bool query_stats_read_so(QueryHeap *qh, UINT index, UINT stream, D3D12_QUERY_DATA_SO_STATISTICS *out) {
  if (!qh || !out || stream >= 4) return false;
  std::lock_guard<std::mutex> g(qs_lock());
  auto it = heap_stats_map().find(qh);
  if (it == heap_stats_map().end() || index >= it->second.count) return false;
  auto sit = it->second.so[stream].find(index);
  *out = sit != it->second.so[stream].end() ? sit->second : D3D12_QUERY_DATA_SO_STATISTICS{};
  return true;
}

}
