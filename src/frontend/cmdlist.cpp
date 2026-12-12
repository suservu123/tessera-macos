// d3d12mtl — SPDX-License-Identifier: LGPL-2.1-or-later
// ID3D12GraphicsCommandList: records into a flat command stream. Nothing here may call the
// backend (checked by tests via d3d12mtl_debug_backend_calls).
#include "frontend.hpp"
#include "../common/stages.hpp"
#include "d3d12mtl_metalfx.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <set>
#include <string>
#include <cstring>

namespace d3d12mtl {

namespace {
// MTLStages bit values come from common/stages.hpp, checked against the SDK in backend.mm.
constexpr uint64_t kStageVertex = mtlstage::Vertex;
constexpr uint64_t kStageFragment = mtlstage::Fragment;
constexpr uint64_t kStageObject = mtlstage::Object;
constexpr uint64_t kStageMesh = mtlstage::Mesh;
constexpr uint64_t kStageDispatch = mtlstage::Dispatch;
constexpr uint64_t kStageBlit = mtlstage::Blit;
constexpr uint64_t kStageAll = mtlstage::All;
constexpr uint32_t kVisibilityDevice = mtlstage::VisibilityDevice;
constexpr uint32_t kVisibilityResourceAlias = mtlstage::VisibilityResourceAlias;

constexpr uint64_t kShaderStages = kStageVertex | kStageFragment | kStageObject | kStageMesh | kStageDispatch;

// Which GPU stages touch a resource in a given D3D12 state.
uint64_t stages_for(D3D12_RESOURCE_STATES s) {
  if (s == D3D12_RESOURCE_STATE_COMMON) return kStageAll; // also PRESENT
  uint64_t m = 0;
  if (s & (D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER))
    m |= kStageVertex | kStageObject | kStageMesh | kStageFragment | kStageDispatch;
  if (s & (D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_DEPTH_READ))
    m |= kStageFragment;
  if (s & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) m |= kShaderStages;
  if (s & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) m |= kStageVertex | kStageObject | kStageMesh | kStageDispatch;
  if (s & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) m |= kStageFragment;
  if (s & D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT) m |= kShaderStages | kStageBlit;
  if (s & (D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_RESOLVE_DEST |
           D3D12_RESOURCE_STATE_RESOLVE_SOURCE))
    m |= kStageBlit;
  if (s & D3D12_RESOURCE_STATE_STREAM_OUT) m |= kStageVertex;
  return m ? m : kStageAll;
}

// ---- enhanced barriers (ID3D12GraphicsCommandList7::Barrier) ----
uint64_t sync_stages(D3D12_BARRIER_SYNC s) {
  if (s == D3D12_BARRIER_SYNC_NONE) return 0;
  uint64_t m = 0;
  if (s & (D3D12_BARRIER_SYNC_ALL | D3D12_BARRIER_SYNC_EXECUTE_INDIRECT)) return kStageAll;
  if (s & D3D12_BARRIER_SYNC_ALL_SHADING) m |= kShaderStages;
  if (s & (D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_INDEX_INPUT)) m |= kStageVertex | kStageObject | kStageMesh;
  if (s & D3D12_BARRIER_SYNC_PIXEL_SHADING) m |= kStageFragment;
  if (s & D3D12_BARRIER_SYNC_COMPUTE_SHADING) m |= kStageDispatch;
  if (s & (D3D12_BARRIER_SYNC_RENDER_TARGET | D3D12_BARRIER_SYNC_DEPTH_STENCIL | D3D12_BARRIER_SYNC_RESOLVE)) m |= kStageFragment;
  if (s & D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW) m |= kStageFragment | kStageDispatch;
  if (s & (D3D12_BARRIER_SYNC_COPY | D3D12_BARRIER_SYNC_RESOLVE)) m |= kStageBlit;
  if (s & D3D12_BARRIER_SYNC_RAYTRACING) m |= kShaderStages;
  if (s & (D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE |
           D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO))
    m |= mtlstage::AccelerationStructure | kStageDispatch | kStageBlit;
  return m ? m : kStageAll;
}
bool access_writes(D3D12_BARRIER_ACCESS a) {
  if (a == D3D12_BARRIER_ACCESS_COMMON) return true;
  constexpr D3D12_BARRIER_ACCESS kWrite = D3D12_BARRIER_ACCESS_RENDER_TARGET | D3D12_BARRIER_ACCESS_UNORDERED_ACCESS |
                                          D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE | D3D12_BARRIER_ACCESS_STREAM_OUTPUT |
                                          D3D12_BARRIER_ACCESS_COPY_DEST | D3D12_BARRIER_ACCESS_RESOLVE_DEST |
                                          D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE;
  return (a & kWrite) != 0;
}
} // namespace

HRESULT STDMETHODCALLTYPE CommandList::Reset(ID3D12CommandAllocator *pAllocator, ID3D12PipelineState *pInitialState) {
  if (!pAllocator) return E_INVALIDARG;
  if (words_.capacity() > (256u * 1024u)) { // > 2 MB peak command stream (e.g. level load): release excess heap
    std::vector<uint64_t>().swap(words_);
    words_.reserve(4096);
  } else {
    words_.clear();
  }
  last_ = SIZE_MAX;
  targets_known_ = false;
  num_bound_targets_ = 0;
  num_cleared_tex_ = 0;
  cleared_tex_overflow_ = false;
  closed_ = false;
  gfx_.sig = nullptr;
  gfx_.flushed_target = nullptr;
  gfx_.bytes.clear();
  gfx_.dirty = false;
  cmp_.sig = nullptr;
  cmp_.flushed_target = nullptr;
  cmp_.bytes.clear();
  cmp_.dirty = false;
  cur_pso_ = nullptr;
  cur_cs_ = nullptr;
  traced_pso_ = nullptr;
  traced_cs_ = nullptr;
  primitive_ = 3;
  if (pInitialState) SetPipelineState(pInitialState);
  return S_OK;
}

// ---- graphics state ----

void STDMETHODCALLTYPE CommandList::SetPipelineState(ID3D12PipelineState *pPipelineState) {
  if (!pPipelineState) return;
  auto *p = static_cast<PipelineState *>(pPipelineState);
  if (p->is_compute()) {
    emit<d3dmtl_cmd_set_compute_pso>(D3DMTL_CMD_SET_COMPUTE_PSO)->pso = p->handle();
    traced_cs_ = p->traced() ? p : nullptr;
    cur_cs_ = p;
    peek_inputs_ = false;
    if (const char *only = peek_enabled() ? getenv_any("D3D12MTL_PEEK_ONLY") : nullptr) {
      for (const char *q = only; *q;) {
        const char *e = strchr(q, '|');
        std::string tok(q, e ? (size_t)(e - q) : strlen(q));
        if (!tok.empty() && tok[0] != '@' && p->ps_name().find(tok) != std::string::npos) peek_inputs_ = true;
        if (!e) break;
        q = e + 1;
      }
    }
    return;
  }
  p->fill(emit<d3dmtl_cmd_set_pso>(D3DMTL_CMD_SET_PSO));
  traced_pso_ = p->traced() ? p : nullptr;
  cur_pso_ = p;
  skip_draws_ = p->skipped();
}

// D3D12MTL_TRACE_PS: log what a matching draw binds (first few draws).
void CommandList::trace_draw() { trace_args(gfx_, "draw", traced_pso_); }

void CommandList::trace_args(RootState &st, const char *what, PipelineState *pso) {
  static const int max_traces = getenv_any("D3D12MTL_TRACE_MAX") ? atoi(getenv_any("D3D12MTL_TRACE_MAX")) : 40;
  if (!pso || !st.sig || pso->trace_count++ >= max_traces) return;
  D3D12MTL_ERR("trace: %s with %s", what, pso->ps_name().c_str());
  RootSignature *rs = st.sig;
  for (UINT i = 0; i < rs->num_params(); i++) {
    uint32_t off = rs->param_offset(i), type = rs->param_type(i);
    uint64_t v = 0;
    if (off + 8 <= st.bytes.size()) memcpy(&v, st.bytes.data() + off, 8);
    if (type == D3D12_ROOT_PARAMETER_TYPE_CBV) {
      const uint8_t *p = dbg_cpu(v, 160);
      D3D12MTL_ERR("trace: param %u root CBV %#llx%s", i, (unsigned long long)v, p ? "" : " (not CPU-visible)");
      // D3D12MTL_TRACE_ROWS=135,238: extra 16-byte rows to print
      if (const char *rows = getenv_any("D3D12MTL_TRACE_ROWS")) {
        for (const char *q = rows; *q;) {
          int r = atoi(q);
          if (const uint8_t *pr = dbg_cpu(v + r * 16, 16)) {
            const float *f = (const float *)pr;
            const uint32_t *u = (const uint32_t *)pr;
            D3D12MTL_ERR("trace:   c%d = %g %g %g %g | %u %u %u %u", r, f[0], f[1], f[2], f[3], u[0], u[1], u[2], u[3]);
          } else {
            D3D12MTL_ERR("trace:   c%d not CPU-visible", r);
          }
          while (*q && *q != ',') q++;
          if (*q) q++;
        }
      }
      for (int r = 0; p && r < 10; r++) {
        const float *f = (const float *)(p + r * 16);
        const uint32_t *u = (const uint32_t *)(p + r * 16);
        D3D12MTL_ERR("trace:   c%d = %g %g %g %g | %u %u %u %u", r, f[0], f[1], f[2], f[3], u[0], u[1], u[2], u[3]);
      }
    } else if (type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
      const uint8_t *p = dbg_cpu(v, 16 * 24);
      D3D12MTL_ERR("trace: param %u table %#llx", i, (unsigned long long)v);
      for (int k = 0; p && k < 16; k++) {
        const uint64_t *e = (const uint64_t *)(p + k * 24);
        const D3D12_SAMPLER_DESC *sd = dbg_sampler(e[0]);
        if (sd)
          D3D12MTL_ERR("trace:   [%d] sampler filter %#x cmp %u address %u/%u/%u border %g %g %g %g lod %g..%g", k, sd->Filter, sd->ComparisonFunc, sd->AddressU,
                       sd->AddressV, sd->AddressW, sd->BorderColor[0], sd->BorderColor[1], sd->BorderColor[2],
                       sd->BorderColor[3], sd->MinLOD, sd->MaxLOD);
        else if (!dbg_texture(e[1]).empty())
          D3D12MTL_ERR("trace:   [%d] %#llx %#llx %#llx %s", k, (unsigned long long)e[0], (unsigned long long)e[1],
                       (unsigned long long)e[2], dbg_texture(e[1]).c_str());
        else {
          D3D12MTL_ERR("trace:   [%d] %#llx %#llx %#llx", k, (unsigned long long)e[0], (unsigned long long)e[1],
                       (unsigned long long)e[2]);
          if (const float *bf = e[0] ? (const float *)dbg_cpu(e[0], 64) : nullptr)
            D3D12MTL_ERR("trace:       buffer: %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g", bf[0], bf[1], bf[2],
                         bf[3], bf[4], bf[5], bf[6], bf[7], bf[8], bf[9], bf[10], bf[11], bf[12], bf[13], bf[14], bf[15]);
          if (const char *rows = getenv_any("D3D12MTL_TRACE_ROWS"); rows && e[0])
            for (const char *q = rows; *q;) {
              int r = atoi(q);
              if (const uint32_t *pr = (const uint32_t *)dbg_cpu(e[0] + r * 16, 16))
                D3D12MTL_ERR("trace:       c%d = %g %g %g %g | %u %u %u %u", r, ((const float *)pr)[0], ((const float *)pr)[1],
                             ((const float *)pr)[2], ((const float *)pr)[3], pr[0], pr[1], pr[2], pr[3]);
              while (*q && *q != ',') q++;
              if (*q) q++;
            }
        }
      }
    } else {
      D3D12MTL_ERR("trace: param %u type %u value %#llx", i, type, (unsigned long long)v);
    }
  }
}

// ---- root arguments (graphics and compute) ----

void CommandList::set_root_signature(RootState &st, ID3D12RootSignature *sig) {
  auto *rs = static_cast<RootSignature *>(sig);
  if (rs == st.sig) return; // same signature: bindings stay
  st.sig = rs;
  st.flushed_target = nullptr;
  if (rs) st.bytes = rs->root_template();
  else st.bytes.clear();
  st.dirty = true;
}

void CommandList::write_root(RootState &st, UINT index, const void *data, size_t bytes, size_t offset) {
  if (!st.sig || index >= st.sig->num_params()) {
    D3D12MTL_ERR("root parameter %u set without a matching root signature", index);
    return;
  }
  size_t at = st.sig->param_offset(index) + offset;
  if (at + bytes > st.bytes.size()) {
    D3D12MTL_ERR("root parameter %u write past the top-level argument buffer", index);
    return;
  }
  memcpy(st.bytes.data() + at, data, bytes);
  st.dirty = true;
}

void CommandList::flush_root_args(RootState &st, PipelineState *pso, uint16_t op) {
  RootSignature *target = (pso && pso->root()) ? pso->root() : st.sig;
  if (!st.sig || !target) return;
  if (!st.dirty && st.flushed_target == target) return;
  if (target == st.sig) {
    auto *c = emit<d3dmtl_cmd_set_root_args>(op, st.bytes.size());
    c->size = (uint32_t)st.bytes.size();
    if (c->size) memcpy(c + 1, st.bytes.data(), c->size);
  } else {
    const RootRemapPlan *plan = st.sig->remap_to(target);
    st.scratch = target->root_template();
    for (const auto &rop : plan->ops) {
      if (rop.size > 0) {
        if (rop.src_off + rop.size <= st.bytes.size() && rop.dst_off + rop.size <= st.scratch.size())
          memcpy(st.scratch.data() + rop.dst_off, st.bytes.data() + rop.src_off, rop.size);
      } else {
        if (rop.src_off + 8 <= st.bytes.size() && rop.dst_off + 8 <= st.scratch.size()) {
          uint64_t va = 0;
          memcpy(&va, st.bytes.data() + rop.src_off, 8);
          if (va != 0) va = (uint64_t)((int64_t)va + rop.table_delta);
          memcpy(st.scratch.data() + rop.dst_off, &va, 8);
        }
      }
    }
    auto *c = emit<d3dmtl_cmd_set_root_args>(op, st.scratch.size());
    c->size = (uint32_t)st.scratch.size();
    if (c->size) memcpy(c + 1, st.scratch.data(), c->size);
  }
  st.dirty = false;
  st.flushed_target = target;
}

void STDMETHODCALLTYPE CommandList::SetGraphicsRootSignature(ID3D12RootSignature *s) { set_root_signature(gfx_, s); }
void STDMETHODCALLTYPE CommandList::SetComputeRootSignature(ID3D12RootSignature *s) { set_root_signature(cmp_, s); }

void STDMETHODCALLTYPE CommandList::SetGraphicsRoot32BitConstant(UINT index, UINT data, UINT offset) {
  write_root(gfx_, index, &data, 4, offset * 4);
}
void STDMETHODCALLTYPE CommandList::SetGraphicsRoot32BitConstants(UINT index, UINT num, const void *data, UINT offset) {
  write_root(gfx_, index, data, num * 4, offset * 4);
}
void STDMETHODCALLTYPE CommandList::SetComputeRoot32BitConstant(UINT index, UINT data, UINT offset) {
  write_root(cmp_, index, &data, 4, offset * 4);
}
void STDMETHODCALLTYPE CommandList::SetComputeRoot32BitConstants(UINT index, UINT num, const void *data, UINT offset) {
  write_root(cmp_, index, data, num * 4, offset * 4);
}

// Root descriptors are GPU addresses in MSC's layout (8 bytes); a table is the GPU address of
// its first descriptor in a shader-visible heap (D3D12_GPU_DESCRIPTOR_HANDLE = heap address +
// index * 24, the size of MSC's IRDescriptorTableEntry).
void STDMETHODCALLTYPE CommandList::SetGraphicsRootConstantBufferView(UINT i, D3D12_GPU_VIRTUAL_ADDRESS va) { write_root(gfx_, i, &va, 8); }
void STDMETHODCALLTYPE CommandList::SetGraphicsRootShaderResourceView(UINT i, D3D12_GPU_VIRTUAL_ADDRESS va) { write_root(gfx_, i, &va, 8); }
void STDMETHODCALLTYPE CommandList::SetGraphicsRootUnorderedAccessView(UINT i, D3D12_GPU_VIRTUAL_ADDRESS va) { write_root(gfx_, i, &va, 8); }
void STDMETHODCALLTYPE CommandList::SetGraphicsRootDescriptorTable(UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) { write_root(gfx_, i, &h.ptr, 8); }
void STDMETHODCALLTYPE CommandList::SetComputeRootConstantBufferView(UINT i, D3D12_GPU_VIRTUAL_ADDRESS va) { write_root(cmp_, i, &va, 8); }
void STDMETHODCALLTYPE CommandList::SetComputeRootShaderResourceView(UINT i, D3D12_GPU_VIRTUAL_ADDRESS va) { write_root(cmp_, i, &va, 8); }
void STDMETHODCALLTYPE CommandList::SetComputeRootUnorderedAccessView(UINT i, D3D12_GPU_VIRTUAL_ADDRESS va) { write_root(cmp_, i, &va, 8); }
void STDMETHODCALLTYPE CommandList::SetComputeRootDescriptorTable(UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) { write_root(cmp_, i, &h.ptr, 8); }

void STDMETHODCALLTYPE CommandList::SetDescriptorHeaps(UINT n, ID3D12DescriptorHeap *const *heaps) {
  auto *c = emit<d3dmtl_cmd_set_descriptor_heaps>(D3DMTL_CMD_SET_DESCRIPTOR_HEAPS);
  for (UINT i = 0; i < n; i++) {
    if (!heaps[i]) continue;
#if defined(_MSC_VER) || !defined(_WIN32)
    D3D12_DESCRIPTOR_HEAP_DESC d = heaps[i]->GetDesc();
    D3D12_GPU_DESCRIPTOR_HANDLE g = heaps[i]->GetGPUDescriptorHandleForHeapStart();
#else
    D3D12_DESCRIPTOR_HEAP_DESC d;
    heaps[i]->GetDesc(&d);
    D3D12_GPU_DESCRIPTOR_HANDLE g;
    heaps[i]->GetGPUDescriptorHandleForHeapStart(&g);
#endif
    if (d.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) c->sampler_heap = g.ptr;
    else c->resource_heap = g.ptr;
  }
}

void STDMETHODCALLTYPE CommandList::Dispatch(UINT x, UINT y, UINT z) {
  flush_root_args(cmp_, cur_cs_, D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS);
  auto *c = emit<d3dmtl_cmd_dispatch>(D3DMTL_CMD_DISPATCH);
  c->x = x;
  c->y = y;
  c->z = z;
  if (peek_enabled()) peek_outputs();
  if (traced_cs_) trace_args(cmp_, "dispatch", traced_cs_);
  trace_uses(cmp_, "dispatch", cur_cs_);
}

void STDMETHODCALLTYPE CommandList::DispatchMesh(UINT x, UINT y, UINT z) {
  if (skip_draws_) return;
  trace_uses(gfx_, "dispatch mesh", cur_pso_);
  flush_root_args(gfx_, cur_pso_, D3DMTL_CMD_SET_ROOT_ARGS);
  auto *c = emit<d3dmtl_cmd_dispatch>(D3DMTL_CMD_DISPATCH_MESH);
  c->x = x;
  c->y = y;
  c->z = z;
}

// D3D12MTL_TRACE_TEX_ARM=<file> (a Windows path under Wine): D3D12MTL_TRACE_TEX only scans while that file exists (checked every 0.5 s;
// deep scans make the game crawl, so arm them at the scene of interest).
static bool trace_tex_armed() {
  static const char *file = getenv_any("D3D12MTL_TRACE_TEX_ARM");
  if (!file) return true;
  static std::atomic<int64_t> next{0};
  static std::atomic<bool> armed{false};
  int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  if (now >= next.load(std::memory_order_relaxed)) {
    next = now + 500;
    FILE *f = fopen(file, "rb"); // under Wine a Windows path, e.g. Z:/Users/.../arm
    armed = f != nullptr;
    if (f) fclose(f);
  }
  return armed.load(std::memory_order_relaxed);
}

// D3D12MTL_TRACE_TEX=<substring> (with D3D12MTL_TRACE_PS set so descriptors are noted; D3D12MTL_TRACE_TEX_N =
// descriptors scanned per table, default 64): logs, once
// per pipeline and texture, every draw/dispatch whose descriptor tables hold a texture whose
// description contains the substring (e.g. "1728x1117 res fmt 27"); render targets are logged by
// D3D12MTL_LOG_TEXTURES.
void CommandList::trace_uses(RootState &st, const char *what, PipelineState *pso) {
  static const char *want = getenv_any("D3D12MTL_TRACE_TEX");
  if (!want || !st.sig || !trace_tex_armed()) return;
  static std::mutex m;
  static std::set<std::string> &seen = *new std::set<std::string>;
  RootSignature *rs = st.sig;
  for (UINT i = 0; i < rs->num_params(); i++) {
    if (rs->param_type(i) != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
    uint64_t v = 0;
    uint32_t off = rs->param_offset(i);
    if (off + 8 > st.bytes.size()) continue;
    memcpy(&v, st.bytes.data() + off, 8);
    const uint8_t *p = nullptr;
    static const int max_n = getenv_any("D3D12MTL_TRACE_TEX_N") ? atoi(getenv_any("D3D12MTL_TRACE_TEX_N")) : 64;
    int n = max_n;
    for (; n > 0 && !(p = dbg_cpu(v, (uint64_t)n * 24)); n /= 2) {}
    for (int k = 0; p && k < n; k++) {
      const uint64_t *e = (const uint64_t *)(p + k * 24);
      if (!e[1]) continue;
      std::string info = dbg_texture(e[1]);
      if (info.empty() || info.find(want) == std::string::npos) continue;
      char key[400];
      snprintf(key, sizeof(key), "%s %s %p param %u [%d] %s", what, pso ? pso->trace_hash() : "-", (void *)pso, i, k, info.c_str());
      std::lock_guard<std::mutex> g(m);
      if (seen.insert(key).second) D3D12MTL_ERR("uses: %s (%s, list %p)", key, pso ? pso->ps_name().c_str() : "-", (void *)this);
    }
  }
}

// D3D12MTL_PEEK_DIR: after a dispatch, ask the backend to copy every texture UAV in the bound
// descriptor tables (the first 32 descriptors of each table).
bool CommandList::peek_draws() {
  static const bool on = peek_enabled() && getenv_any("D3D12MTL_PEEK_DRAWS");
  return on;
}

void CommandList::peek_outputs() { peek_tables(cmp_, true); }

// Every texture in the bound tables (all of them for draws; for dispatches the UAVs, and the SRVs
// of pipelines D3D12MTL_TRACE_PS or D3D12MTL_PEEK_ONLY name).
void CommandList::peek_tables(RootState &st, bool compute) {
  RootSignature *rs = st.sig;
  if (!rs) return;
  uint64_t seen[16];
  int nseen = 0;
  for (UINT i = 0; i < rs->num_params(); i++) {
    if (rs->param_type(i) != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
    uint64_t v = 0;
    uint32_t off = rs->param_offset(i);
    if (off + 8 > st.bytes.size()) continue;
    memcpy(&v, st.bytes.data() + off, 8);
    const uint8_t *p = nullptr;
    int n = 32;
    for (; n > 0 && !(p = dbg_cpu(v, (uint64_t)n * 24)); n /= 2) {}
    for (int k = 0; p && k < n; k++) {
      const uint64_t *e = (const uint64_t *)(p + k * 24);
      DbgUav u;
      // inputs too for the pipeline named by D3D12MTL_TRACE_PS
      if (!e[1] || !(dbg_uav(e[1], &u) || ((!compute || traced_cs_ || peek_inputs_) && dbg_srv(e[1], &u)))) continue;
      // D3D12MTL_PEEK_TEX=<substring>: only textures whose description (D3D12MTL_TRACE_PS notes) contains it
      // ('_' stands for a space).
      static const std::string only_tex = [] {
        std::string v = getenv_any("D3D12MTL_PEEK_TEX") ? getenv_any("D3D12MTL_PEEK_TEX") : "";
        std::replace(v.begin(), v.end(), '_', ' ');
        return v;
      }();
      if (!only_tex.empty() && dbg_texture(e[1]).find(only_tex) == std::string::npos) continue;
      if (!only_tex.empty() && compute && cur_cs_ && cur_cs_->trace_count++ < 2)
        D3D12MTL_ERR("peek: dispatch %s (%s) binds %s", cur_cs_->trace_hash(), cur_cs_->ps_name().c_str(), dbg_texture(e[1]).c_str());
      bool dup = false;
      for (int j = 0; j < nseen; j++) dup |= seen[j] == e[1];
      if (dup || nseen >= 16) continue;
      seen[nseen++] = e[1];
      auto *pk = emit<d3dmtl_cmd_peek>(D3DMTL_CMD_PEEK);
      pk->texture = u.texture;
      pk->level = u.level;
      pk->slice = u.slice;
    }
    if (!compute) {
      static int logged;
      if (logged++ < 30)
        D3D12MTL_ERR("peek: draw table param %u at %#llx: %d entries readable, %d textures so far", i, (unsigned long long)v, p ? n : 0, nseen);
    }
  }
}

void STDMETHODCALLTYPE CommandList::IASetPrimitiveTopology(D3D12_PRIMITIVE_TOPOLOGY t) {
  switch (t) { // -> MTLPrimitiveType (values asserted in backend.mm)
  case D3D_PRIMITIVE_TOPOLOGY_POINTLIST: primitive_ = 0; break;
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST: primitive_ = 1; break;
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP: primitive_ = 2; break;
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST: primitive_ = 3; break;
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP: primitive_ = 4; break;
  default:
    // N-control-point patch lists: MSC's IRRuntimePrimitiveType for all of them is Triangle (the hull shader's
    // reflection gives the control point count).
    if (t >= D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST && t <= D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST) {
      primitive_ = 3;
      break;
    } D3D12MTL_ERR("primitive topology %u not supported", t); break;
  }
}

void STDMETHODCALLTYPE CommandList::RSSetViewports(UINT n, const D3D12_VIEWPORT *v) {
  auto *c = emit<d3dmtl_cmd_set_viewports>(D3DMTL_CMD_SET_VIEWPORTS);
  c->count = std::min<UINT>(n, D3DMTL_MAX_VIEWPORTS);
  for (UINT i = 0; i < c->count; i++) {
    c->vp[i][0] = v[i].TopLeftX; c->vp[i][1] = v[i].TopLeftY;
    c->vp[i][2] = v[i].Width; c->vp[i][3] = v[i].Height;
    c->vp[i][4] = v[i].MinDepth; c->vp[i][5] = v[i].MaxDepth;
  }
}

void STDMETHODCALLTYPE CommandList::RSSetScissorRects(UINT n, const D3D12_RECT *r) {
  auto *c = emit<d3dmtl_cmd_set_scissors>(D3DMTL_CMD_SET_SCISSORS);
  c->count = std::min<UINT>(n, D3DMTL_MAX_VIEWPORTS);
  for (UINT i = 0; i < c->count; i++) {
    c->rect[i][0] = r[i].left; c->rect[i][1] = r[i].top;
    c->rect[i][2] = r[i].right; c->rect[i][3] = r[i].bottom;
  }
}

void STDMETHODCALLTYPE CommandList::OMSetRenderTargets(UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE *rtvs, BOOL single_range,
                                                       const D3D12_CPU_DESCRIPTOR_HANDLE *dsv) {
  // D3D12 reads CPU descriptors at this call, so their contents are copied into the record.
  auto *c = emit<d3dmtl_cmd_set_render_targets>(D3DMTL_CMD_SET_RENDER_TARGETS);
  c->num_rts = std::min<UINT>(n, D3DMTL_MAX_RTS);
  targets_known_ = true;
  num_bound_targets_ = 0;
  for (UINT i = 0; i < c->num_rts; i++) {
    SIZE_T ptr = single_range ? rtvs[0].ptr + i * sizeof(RtvDescriptor) : rtvs[i].ptr;
    auto *d = reinterpret_cast<const RtvDescriptor *>(ptr);
    c->rt[i] = {d->texture, d->level, d->slice, d->layers, 0};
    if (d->resource)
      bound_targets_[num_bound_targets_++] = {d->resource, (uint16_t)d->level, (uint16_t)d->slice,
                                              (uint16_t)std::max<uint32_t>(1, d->layers)};
    static const bool log_rt = getenv_any("D3D12MTL_LOG_TEXTURES") != nullptr;
    if (log_rt && d->resource) {
      static std::mutex m;
      static std::set<uint64_t> &seen = *new std::set<uint64_t>;
      std::lock_guard<std::mutex> g(m);
      if (seen.insert(d->resource).second)
        D3D12MTL_ERR("render target %u: handle %#llx view fmt %u (list %p)", i, (unsigned long long)d->resource, d->mtl_format,
                     (void *)this);
    }
  }
  if (dsv) {
    auto *d = reinterpret_cast<const RtvDescriptor *>(dsv->ptr);
    c->dsv = {d->texture, d->level, d->slice, d->layers, 0};
    c->dsv_has_stencil = has_stencil(d->mtl_format);
    if (d->resource)
      bound_targets_[num_bound_targets_++] = {d->resource, (uint16_t)d->level, (uint16_t)d->slice,
                                              (uint16_t)std::max<uint32_t>(1, d->layers)};
  }
}

void STDMETHODCALLTYPE CommandList::IASetIndexBuffer(const D3D12_INDEX_BUFFER_VIEW *v) {
  auto *c = emit<d3dmtl_cmd_set_index_buffer>(D3DMTL_CMD_SET_INDEX_BUFFER);
  if (!v) return; // unbinds
  c->va = v->BufferLocation;
  c->size = v->SizeInBytes;
  c->index_type = v->Format == DXGI_FORMAT_R32_UINT ? 1 : 0; // MTLIndexTypeUInt32 / UInt16
}

void STDMETHODCALLTYPE CommandList::IASetVertexBuffers(UINT start, UINT n, const D3D12_VERTEX_BUFFER_VIEW *views) {
  auto *c = emit<d3dmtl_cmd_set_vertex_buffers>(D3DMTL_CMD_SET_VERTEX_BUFFERS);
  c->start = start;
  c->count = std::min<UINT>(n, D3DMTL_MAX_VERTEX_BUFFERS);
  for (UINT i = 0; i < c->count; i++)
    if (views) c->vb[i] = {views[i].BufferLocation, views[i].SizeInBytes, views[i].StrideInBytes};
}

void STDMETHODCALLTYPE CommandList::SOSetTargets(UINT start, UINT n, const D3D12_STREAM_OUTPUT_BUFFER_VIEW *views) {
  auto *c = emit<d3dmtl_cmd_set_so_targets>(D3DMTL_CMD_SET_SO_TARGETS);
  c->start = start;
  c->count = std::min<UINT>(n, D3DMTL_MAX_SO_SLOTS);
  for (UINT i = 0; i < c->count; i++)
    if (views) c->targets[i] = {views[i].BufferLocation, views[i].SizeInBytes, views[i].BufferFilledSizeLocation};
}

void STDMETHODCALLTYPE CommandList::DrawIndexedInstanced(UINT indices, UINT instances, UINT start_index, INT base_vertex,
                                                         UINT start_instance) {
  if (skip_draws_) return;
  if (traced_pso_) trace_draw();
  trace_uses(gfx_, "draw", cur_pso_);
  flush_root_args(gfx_, cur_pso_, D3DMTL_CMD_SET_ROOT_ARGS);
  auto *c = emit<d3dmtl_cmd_draw_indexed>(D3DMTL_CMD_DRAW_INDEXED);
  c->primitive = primitive_;
  c->index_count = indices;
  c->instance_count = instances;
  c->start_index = start_index;
  c->base_vertex = base_vertex;
  c->start_instance = start_instance;
  if (peek_draws()) peek_tables(gfx_); // after the draw: the backend copies once it ran
}

void STDMETHODCALLTYPE CommandList::OMSetBlendFactor(const FLOAT f[4]) {
  auto *c = emit<d3dmtl_cmd_set_blend_factor>(D3DMTL_CMD_SET_BLEND_FACTOR);
  for (int i = 0; i < 4; i++) c->rgba[i] = f ? f[i] : 1.0f;
}

void STDMETHODCALLTYPE CommandList::OMSetStencilRef(UINT ref) {
  emit<d3dmtl_cmd_set_stencil_ref>(D3DMTL_CMD_SET_STENCIL_REF)->ref = ref;
}

void STDMETHODCALLTYPE CommandList::ClearDepthStencilView(D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS flags,
                                                          FLOAT depth, UINT8 stencil, UINT nrects, const D3D12_RECT *rects) {
  auto *d = reinterpret_cast<const RtvDescriptor *>(dsv.ptr);
  if (!d->texture) return;
  if (!rects) nrects = 0;
  auto *c = emit<d3dmtl_cmd_clear_dsv>(D3DMTL_CMD_CLEAR_DSV, sizeof(D3D12_RECT) * nrects);
  if (nrects) memcpy(c + 1, rects, sizeof(D3D12_RECT) * nrects);
  c->dsv = {d->texture, d->level, d->slice, d->layers, 0};
  c->flags = ((flags & D3D12_CLEAR_FLAG_DEPTH) ? D3DMTL_CLEAR_DEPTH : 0) | ((flags & D3D12_CLEAR_FLAG_STENCIL) ? D3DMTL_CLEAR_STENCIL : 0);
  c->depth = depth;
  c->stencil = stencil;
  c->has_stencil = has_stencil(d->mtl_format);
  c->num_rects = nrects;
  c->pad = 0;
  note_cleared_tex(d->texture);
}

void STDMETHODCALLTYPE CommandList::SetPredication(ID3D12Resource *pBuffer, UINT64 offset, D3D12_PREDICATION_OP op) {
  auto *c = emit<d3dmtl_cmd_set_predication>(D3DMTL_CMD_SET_PREDICATION);
  c->va = pBuffer ? pBuffer->GetGPUVirtualAddress() + offset : 0;
  c->op = (op == D3D12_PREDICATION_OP_NOT_EQUAL_ZERO) ? 1u : 0u;
  c->enabled = pBuffer ? 1u : 0u;
}

void STDMETHODCALLTYPE CommandList::RSSetShadingRate(D3D12_SHADING_RATE base, const D3D12_SHADING_RATE_COMBINER *) {
  uint8_t rx = 1, ry = 1;
  switch (base) {
  case D3D12_SHADING_RATE_1X2: rx = 1; ry = 2; break;
  case D3D12_SHADING_RATE_2X1: rx = 2; ry = 1; break;
  case D3D12_SHADING_RATE_2X2: rx = 2; ry = 2; break;
  case D3D12_SHADING_RATE_2X4: rx = 2; ry = 4; break;
  case D3D12_SHADING_RATE_4X2: rx = 4; ry = 2; break;
  case D3D12_SHADING_RATE_4X4: rx = 4; ry = 4; break;
  default: rx = 1; ry = 1; break;
  }
  auto *c = emit<d3dmtl_cmd_set_shading_rate>(D3DMTL_CMD_SET_SHADING_RATE);
  c->rate_x = rx;
  c->rate_y = ry;
}

void STDMETHODCALLTYPE CommandList::RSSetShadingRateImage(ID3D12Resource *) {
  // Tier 1 VRS ignores per-tile shading rate image.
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

// Usage counters (D3D12MTL_LOG): which hints the game gives that a TBDR GPU could use.
static void count_hint(const char *what, std::atomic<uint64_t> &n) {
  uint64_t v = ++n;
  if (v == 1 || v == 100 || v == 10000 || v == 1000000) D3D12MTL_ERR("hint: %s called %llu times", what, (unsigned long long)v);
}

void STDMETHODCALLTYPE CommandList::DiscardResource(ID3D12Resource *r, const D3D12_DISCARD_REGION *reg) {
  static std::atomic<uint64_t> n{0};
  count_hint("DiscardResource", n);
  if (!r || (reg && reg->NumRects > 0)) return;
  auto *res = static_cast<Resource *>(r);
  if (res->is_buffer()) return;
  auto *c = emit<d3dmtl_cmd_discard>(D3DMTL_CMD_DISCARD);
  c->texture = res->handle();
  c->pad = 0;
}

// Render passes (ID3D12GraphicsCommandList4) map onto what the list already does: clears for
// CLEAR beginning accesses, then the targets are bound. Resolve ending accesses are not done yet.
void STDMETHODCALLTYPE CommandList::BeginRenderPass(UINT n, const D3D12_RENDER_PASS_RENDER_TARGET_DESC *rts,
                                                    const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC *ds, D3D12_RENDER_PASS_FLAGS) {
  static std::atomic<uint64_t> calls{0}, discards{0};
  count_hint("BeginRenderPass", calls);
  for (UINT i = 0; i < n && rts; i++)
    if (rts[i].EndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_DISCARD) count_hint("render pass DISCARD ending access", discards);
  if (ds && ds->DepthEndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_DISCARD) count_hint("render pass DISCARD ending access", discards);
  D3D12_CPU_DESCRIPTOR_HANDLE handles[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT];
  n = std::min<UINT>(n, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT);
  for (UINT i = 0; i < n; i++) {
    handles[i] = rts[i].cpuDescriptor;
    if (rts[i].BeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR)
      ClearRenderTargetView(rts[i].cpuDescriptor, rts[i].BeginningAccess.Clear.ClearValue.Color, 0, nullptr);
    if (rts[i].EndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE)
      D3D12MTL_ERR("render pass resolves are not implemented yet");
  }
  if (ds) {
    UINT flags = 0;
    if (ds->DepthBeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR) flags |= D3D12_CLEAR_FLAG_DEPTH;
    if (ds->StencilBeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR) flags |= D3D12_CLEAR_FLAG_STENCIL;
    if (flags)
      ClearDepthStencilView(ds->cpuDescriptor, (D3D12_CLEAR_FLAGS)flags,
                            ds->DepthBeginningAccess.Clear.ClearValue.DepthStencil.Depth,
                            ds->StencilBeginningAccess.Clear.ClearValue.DepthStencil.Stencil, 0, nullptr);
  }
  OMSetRenderTargets(n, handles, FALSE, ds ? &ds->cpuDescriptor : nullptr);
}

// Markers (Cyberpunk 2077 writes them for its crash reports). The modes (before/after other work)
// do not matter: the write runs in its own encoder, ordered after all earlier work.
void STDMETHODCALLTYPE CommandList::WriteBufferImmediate(UINT n, const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *params,
                                                         const D3D12_WRITEBUFFERIMMEDIATE_MODE *modes) {
  if (!n || !params) return;
  static const bool log_ei = getenv_any("D3D12MTL_LOG_EI") != nullptr;
  static std::atomic<int> wi_logged{0};
  if (log_ei && wi_logged < 2000)
    for (UINT i = 0; i < n; i++, wi_logged++)
      D3D12MTL_ERR("write immediate %#llx = %u (list %p)", (unsigned long long)params[i].Dest, params[i].Value, (void *)this);
  auto *c = emit<d3dmtl_cmd_write_immediate>(D3DMTL_CMD_WRITE_IMMEDIATE, sizeof(d3dmtl_write_immediate) * n);
  c->count = n;
  auto *w = reinterpret_cast<d3dmtl_write_immediate *>(c + 1);
  for (UINT i = 0; i < n; i++) w[i] = {params[i].Dest, params[i].Value, modes ? (uint32_t)modes[i] : 0u};
}

void STDMETHODCALLTYPE CommandList::BeginQuery(ID3D12QueryHeap *heap, D3D12_QUERY_TYPE type, UINT index) {
  auto *q = static_cast<QueryHeap *>(heap);
  if (!q || !q->has_visibility() || index >= q->desc().Count) return;
  if (type != D3D12_QUERY_TYPE_OCCLUSION && type != D3D12_QUERY_TYPE_BINARY_OCCLUSION) return;
  Resource *chunk = q->visibility_chunk(index);
  if (!chunk) return;
  auto *c = emit<d3dmtl_cmd_query>(D3DMTL_CMD_QUERY);
  c->buffer = chunk->handle();
  c->offset = (uint64_t)(index % QueryHeap::kVisChunkQueries) * 8;
  c->begin = 1;
}

void STDMETHODCALLTYPE CommandList::EndQuery(ID3D12QueryHeap *heap, D3D12_QUERY_TYPE type, UINT index) {
  auto *q = static_cast<QueryHeap *>(heap);
  if (!q || !q->has_visibility() || index >= q->desc().Count) return;
  if (type == D3D12_QUERY_TYPE_TIMESTAMP && q->is_timestamp()) {
    Resource *chunk = q->visibility_chunk(index);
    if (!chunk) return;
    auto *c = emit<d3dmtl_cmd_query>(D3DMTL_CMD_QUERY);
    c->buffer = chunk->handle();
    c->offset = (uint64_t)(index % QueryHeap::kVisChunkQueries) * 8;
    c->begin = 0;
    c->pad = D3DMTL_QUERY_KIND_TIMESTAMP;
    return;
  }
  if (type != D3D12_QUERY_TYPE_OCCLUSION && type != D3D12_QUERY_TYPE_BINARY_OCCLUSION) return;
  Resource *chunk = q->visibility_chunk(index);
  if (!chunk) return;
  auto *c = emit<d3dmtl_cmd_query>(D3DMTL_CMD_QUERY);
  c->buffer = chunk->handle();
  c->offset = (uint64_t)(index % QueryHeap::kVisChunkQueries) * 8;
  c->begin = 0;
  c->pad = D3DMTL_QUERY_KIND_OCCLUSION;
}

void STDMETHODCALLTYPE CommandList::ResolveQueryData(ID3D12QueryHeap *heap, D3D12_QUERY_TYPE type, UINT start, UINT n,
                                                     ID3D12Resource *dst, UINT64 offset) {
  if (!heap || !dst || !n) return;
  auto *qh = static_cast<QueryHeap *>(heap);
  const bool occ = !qh->is_timestamp() &&
                   (type == D3D12_QUERY_TYPE_OCCLUSION || type == D3D12_QUERY_TYPE_BINARY_OCCLUSION);
  const bool ts = qh->is_timestamp() && (type == D3D12_QUERY_TYPE_TIMESTAMP);
  if (qh->has_visibility() && (occ || ts) && start < qh->desc().Count) {
    UINT rem = std::min<UINT>(n, qh->desc().Count - start);
    UINT cur = start;
    UINT64 cur_dst = offset;
    while (rem > 0) {
      Resource *chunk = qh->visibility_chunk(cur);
      if (!chunk) break;
      const UINT lo = cur % QueryHeap::kVisChunkQueries;
      const UINT take = std::min<UINT>(rem, QueryHeap::kVisChunkQueries - lo);
      auto *r = emit<d3dmtl_cmd_resolve_queries>(D3DMTL_CMD_RESOLVE_QUERIES);
      r->src = chunk->handle();
      r->src_offset = (uint64_t)lo * 8;
      r->dst = static_cast<Resource *>(dst)->handle();
      r->dst_offset = cur_dst;
      r->count = take;
      r->binary = ts ? D3DMTL_RESOLVE_TIMESTAMP : (type == D3D12_QUERY_TYPE_BINARY_OCCLUSION ? 1u : 0u);
      cur += take;
      cur_dst += (uint64_t)take * 8;
      rem -= take;
    }
    return;
  }
  auto *c = emit<d3dmtl_cmd_fill_u64>(D3DMTL_CMD_FILL_U64);
  c->dst = static_cast<Resource *>(dst)->handle();
  c->dst_offset = offset;
  c->count = n;
  switch (type) {
  // D3D12MTL_OCCLUSION_FAKE=1 (no visibility buffer): every query reads as fully visible. A sample count
  // of 1 made Elden Ring treat queried objects as hidden and fade them out (the Stormhill tower).
  case D3D12_QUERY_TYPE_OCCLUSION: c->stride = 8; c->value = 1u << 24; break;
  case D3D12_QUERY_TYPE_BINARY_OCCLUSION: c->stride = 8; c->value = 1; break;
  case D3D12_QUERY_TYPE_TIMESTAMP: c->stride = 8; c->value = now_ns(); c->step = 1000; break;
  case D3D12_QUERY_TYPE_PIPELINE_STATISTICS: c->stride = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS); break;
  case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0: case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM1:
  case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM2: case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3:
    c->stride = sizeof(D3D12_QUERY_DATA_SO_STATISTICS); break;
  default: c->stride = 8; break;
  }
}

void STDMETHODCALLTYPE CommandList::ExecuteIndirect(ID3D12CommandSignature *sig, UINT max_count, ID3D12Resource *args,
                                                    UINT64 args_offset, ID3D12Resource *count, UINT64 count_offset) {
  if (!sig || !args || !max_count) return;
  auto *s = static_cast<CommandSignature *>(sig);
  if (s->kind == D3DMTL_EI_DISPATCH_RAYS) {
    static std::atomic<int> logged{0};
    if (logged++ < 3) D3D12MTL_ERR("ExecuteIndirect: DISPATCH_RAYS not supported (skipped)");
    return;
  }
  bool dispatch = s->kind == D3DMTL_EI_DISPATCH;
  PipelineState *ei_pso = dispatch ? cur_cs_ : cur_pso_;
  flush_root_args(dispatch ? cmp_ : gfx_, ei_pso, dispatch ? D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS : D3DMTL_CMD_SET_ROOT_ARGS);
  auto *c = emit<d3dmtl_cmd_execute_indirect>(D3DMTL_CMD_EXECUTE_INDIRECT);
  c->kind = s->kind;
  c->primitive = primitive_;
  c->stride = s->stride;
  c->max_count = max_count;
  c->action_offset = s->action_offset;
  c->num_patches = s->num_patches;
  memcpy(c->patches, s->patches, sizeof(c->patches));
  if (c->num_patches > 0 && s->root() && ei_pso && ei_pso->root() && ei_pso->root() != s->root()) {
    const RootRemapPlan *plan = s->root()->remap_to(ei_pso->root());
    for (uint32_t k = 0; k < c->num_patches; k++) {
      for (const auto &rop : plan->ops) {
        if (rop.size > 0 && c->patches[k].dst_offset >= rop.src_off &&
            c->patches[k].dst_offset + c->patches[k].size <= rop.src_off + rop.size) {
          c->patches[k].dst_offset = rop.dst_off + (c->patches[k].dst_offset - rop.src_off);
          break;
        }
      }
    }
  }
  c->num_vb_args = s->num_vb_args;
  c->has_ib_arg = s->has_ib_arg;
  c->ib_offset = s->ib_offset;
  memcpy(c->vb_slots, s->vb_slots, sizeof(c->vb_slots));
  memcpy(c->vb_offsets, s->vb_offsets, sizeof(c->vb_offsets));
  c->args_va = args->GetGPUVirtualAddress() + args_offset;
  c->count_va = count ? count->GetGPUVirtualAddress() + count_offset : 0;
  if (dispatch && peek_enabled()) peek_outputs();
  static const bool log_ei = getenv_any("D3D12MTL_LOG_EI") != nullptr;
  if (log_ei) {
    static std::mutex m;
    static std::set<std::string> &seen = *new std::set<std::string>;
    char key[200];
    snprintf(key, sizeof(key), "%s args %p+%llu (va %#llx) count %p+%llu max %u stride %u patches %u pso %s", dispatch ? "dispatch" : "draw",
             (void *)args, (unsigned long long)args_offset, (unsigned long long)c->args_va, (void *)count, (unsigned long long)count_offset, max_count, s->stride,
             s->num_patches, dispatch && cur_cs_ ? cur_cs_->ps_name().c_str() : "-");
    std::lock_guard<std::mutex> g(m);
    if (seen.insert(key).second) D3D12MTL_ERR("EI: %s", key);
  }
  if (!dispatch && traced_pso_) trace_args(gfx_, "indirect draw", traced_pso_);
  trace_uses(dispatch ? cmp_ : gfx_, dispatch ? "indirect dispatch" : "indirect draw", dispatch ? cur_cs_ : cur_pso_);
}

void STDMETHODCALLTYPE CommandList::DrawInstanced(UINT vertices, UINT instances, UINT start_vertex, UINT start_instance) {
  if (skip_draws_) return;
  if (traced_pso_) trace_draw();
  trace_uses(gfx_, "draw", cur_pso_);
  flush_root_args(gfx_, cur_pso_, D3DMTL_CMD_SET_ROOT_ARGS);
  auto *c = emit<d3dmtl_cmd_draw>(D3DMTL_CMD_DRAW);
  c->primitive = primitive_;
  c->vertex_count = vertices;
  c->instance_count = instances;
  c->start_vertex = start_vertex;
  c->start_instance = start_instance;
  if (peek_draws()) peek_tables(gfx_); // after the draw: the backend copies once it ran
}

HRESULT STDMETHODCALLTYPE CommandList::Close() {
  if (closed_) return E_FAIL;
  closed_ = true;
  return S_OK;
}

void CommandList::note_cleared_tex(d3dmtl_handle h) {
  if (!h || cleared_tex_overflow_) return;
  for (uint32_t i = 0; i < num_cleared_tex_; i++)
    if (cleared_tex_[i] == h) return;
  if (num_cleared_tex_ < 32) cleared_tex_[num_cleared_tex_++] = h;
  else cleared_tex_overflow_ = true;
}

bool CommandList::is_cleared_tex(d3dmtl_handle h) const {
  if (cleared_tex_overflow_ || !h) return num_cleared_tex_ > 0 || cleared_tex_overflow_;
  for (uint32_t i = 0; i < num_cleared_tex_; i++)
    if (cleared_tex_[i] == h) return true;
  return false;
}

void STDMETHODCALLTYPE CommandList::ClearRenderTargetView(D3D12_CPU_DESCRIPTOR_HANDLE rtv, const FLOAT color[4],
                                                          UINT num_rects, const D3D12_RECT *rects) {
  auto *d = reinterpret_cast<const RtvDescriptor *>(rtv.ptr);
  if (!d->texture) return;
  if (!rects) num_rects = 0;
  auto *c = emit<d3dmtl_cmd_clear_rtv>(D3DMTL_CMD_CLEAR_RTV, sizeof(D3D12_RECT) * num_rects);
  if (num_rects) memcpy(c + 1, rects, sizeof(D3D12_RECT) * num_rects);
  c->texture = d->texture;
  c->level = d->level;
  c->slice = d->slice;
  c->layers = std::max<uint32_t>(1, d->layers);
  memcpy(c->color, color, sizeof(c->color));
  c->num_rects = num_rects;
  note_cleared_tex(d->texture);
}

static uint64_t mix_rt_key(d3dmtl_handle h, UINT sub, uint32_t kind) {
  uint64_t x = h ^ ((uint64_t)sub * 0x9e3779b97f4a7c15ull) ^ ((uint64_t)kind * 0x517cc1b727220a95ull);
  x ^= x >> 30;
  x *= 0xbf58476d1ce4e5b9ull;
  x ^= x >> 27;
  x *= 0x94d049bb133111ebull;
  x ^= x >> 31;
  return x ? x : 1ull;
}

void STDMETHODCALLTYPE CommandList::ResourceBarrier(UINT n, const D3D12_RESOURCE_BARRIER *b) {
  uint64_t after = 0, before = 0;
  uint32_t vis = 0, flags = 0;
  bool all_end_rt = true, all_begin_rt = true;
  uint64_t end_hash = 0, begin_hash = 0;
  auto bound = [&](ID3D12Resource *r, UINT subresource) {
    if (!targets_known_ || !r) return true;
    auto *res = static_cast<Resource *>(r);
    const d3dmtl_handle h = res->handle();
    if (subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
      for (uint32_t k = 0; k < num_bound_targets_; k++)
        if (bound_targets_[k].resource == h) return true;
      return false;
    }
    const uint32_t mips = std::max<uint32_t>(1, res->desc().MipLevels);
    const uint32_t arr = (res->desc().Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
                             ? 1u
                             : std::max<uint32_t>(1, (uint32_t)res->desc().DepthOrArraySize);
    const uint32_t in_plane = subresource % (mips * arr);
    const uint32_t mip = in_plane % mips;
    const uint32_t slice = in_plane / mips;
    for (uint32_t k = 0; k < num_bound_targets_; k++) {
      const auto &t = bound_targets_[k];
      if (t.resource == h && t.level == mip && slice >= t.slice && slice < (uint32_t)t.slice + t.layers) return true;
    }
    return false;
  };
  constexpr D3D12_RESOURCE_STATES kRtWrite = D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_DEPTH_WRITE;
  constexpr D3D12_RESOURCE_STATES kRtBound = kRtWrite | D3D12_RESOURCE_STATE_DEPTH_READ;
  for (UINT i = 0; i < n; i++) {
    switch (b[i].Type) {
    case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION: {
      // END_ONLY halves carry the work; BEGIN_ONLY (split barriers) is a hint we can skip.
      if (b[i].Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) continue;
      // Pure read-only -> read-only transitions need no GPU synchronization or layout change on Metal.
      // COMMON (0) is excluded because resources may have decayed after a write.
      constexpr D3D12_RESOURCE_STATES kReadOnly =
          D3D12_RESOURCE_STATE_GENERIC_READ | D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
      const D3D12_RESOURCE_STATES sb = b[i].Transition.StateBefore, sa = b[i].Transition.StateAfter;
      if (sb == sa) continue;
      if (sb && sa && !(sb & ~kReadOnly) && !(sa & ~kReadOnly)) continue;
      const uint64_t sa_st = stages_for(sa);
      after |= stages_for(sb);
      before |= sa_st;
      vis |= kVisibilityDevice;
      // Only flag VS_TRANS for states a vs_reads==false VS can consume (VB/CBV/IB/indirect/SO/COMMON);
      // pure SRV/UAV transitions are guarded mid-pass by prepare_draw() when vs_reads/gs/tess/mesh is true.
      constexpr D3D12_RESOURCE_STATES kVsInputStates =
          D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER |
          D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_STREAM_OUT;
      if (sa == D3D12_RESOURCE_STATE_COMMON || (sa & kVsInputStates)) flags |= D3DMTL_BARRIER_VS_TRANS;
      const bool is_bound = bound(b[i].Transition.pResource, b[i].Transition.Subresource);
      if (is_bound) flags |= D3DMTL_BARRIER_PASS;
      if (!b[i].Transition.pResource ||
          static_cast<Resource *>(b[i].Transition.pResource)->desc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        flags |= D3DMTL_BARRIER_BUFFER;
      const d3dmtl_handle rh = b[i].Transition.pResource ? static_cast<Resource *>(b[i].Transition.pResource)->handle() : 0;
      if (is_cleared_tex(rh)) flags |= D3DMTL_BARRIER_CLEARED_TEX;
      const bool out_rt = rh && sb && !(sb & ~kRtBound) && !(sa & kRtBound) && targets_known_ && is_bound;
      const bool in_rt = rh && sa && !(sa & ~kRtBound) && !(sb & kRtBound);
      if (out_rt)
        end_hash ^= mix_rt_key(rh, b[i].Transition.Subresource, (sb & kRtWrite) ? 1u : 0u);
      else
        all_end_rt = false;
      if (in_rt)
        begin_hash ^= mix_rt_key(rh, b[i].Transition.Subresource, (sa & kRtWrite) ? 1u : 0u);
      else
        all_begin_rt = false;
      break;
    }
    case D3D12_RESOURCE_BARRIER_TYPE_UAV:
      after |= kShaderStages;
      before |= kShaderStages;
      vis |= kVisibilityDevice;
      if (!b[i].UAV.pResource ||
          static_cast<Resource *>(b[i].UAV.pResource)->desc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        flags |= D3DMTL_BARRIER_BUFFER;
      all_end_rt = all_begin_rt = false;
      break;
    case D3D12_RESOURCE_BARRIER_TYPE_ALIASING:
      after |= kStageAll;
      before |= kStageAll;
      vis |= kVisibilityDevice | kVisibilityResourceAlias;
      flags |= D3DMTL_BARRIER_PASS | D3DMTL_BARRIER_VS_TRANS | D3DMTL_BARRIER_BUFFER;
      if (num_cleared_tex_ || cleared_tex_overflow_) flags |= D3DMTL_BARRIER_CLEARED_TEX;
      all_end_rt = all_begin_rt = false;
      break;
    }
  }
  if (!after) return;
  uint64_t rt_hash = 0;
  if (all_end_rt && end_hash) {
    flags |= D3DMTL_BARRIER_END_RT_ONLY;
    rt_hash = end_hash;
  } else if (all_begin_rt && begin_hash) {
    flags |= D3DMTL_BARRIER_BEGIN_RT_ONLY;
    rt_hash = begin_hash;
  }
  // Merge with a barrier recorded right before (games often issue barriers one by one).
  if (last_ != SIZE_MAX) {
    auto *prev = reinterpret_cast<d3dmtl_cmd_barrier *>(&words_[last_]);
    if (prev->h.op == D3DMTL_CMD_BARRIER) {
      constexpr uint32_t kRtFlags = D3DMTL_BARRIER_END_RT_ONLY | D3DMTL_BARRIER_BEGIN_RT_ONLY;
      const uint32_t pf = prev->flags & kRtFlags, cf = flags & kRtFlags;
      prev->after_stages |= after;
      prev->before_stages |= before;
      prev->visibility |= vis;
      if (pf && pf == cf) {
        prev->flags |= flags;
        prev->rt_hash ^= rt_hash;
      } else {
        prev->flags = (prev->flags & ~kRtFlags) | (flags & ~kRtFlags);
        prev->rt_hash = 0;
      }
      return;
    }
  }
  auto *c = emit<d3dmtl_cmd_barrier>(D3DMTL_CMD_BARRIER);
  c->after_stages = after;
  c->before_stages = before;
  c->visibility = vis;
  c->flags = flags;
  c->rt_hash = rt_hash;
}

// D3D12 enhanced barriers reduced like ResourceBarrier: stages that must finish and stages that wait. Metal has no
// layouts, so layout changes cost nothing; a transition between read-only accesses needs no synchronization at all.
void STDMETHODCALLTYPE CommandList::Barrier(UINT32 groups, const D3D12_BARRIER_GROUP *g) {
  uint64_t after = 0, before = 0;
  uint32_t vis = 0, flags = 0;
  auto bound = [&](ID3D12Resource *r, const D3D12_BARRIER_SUBRESOURCE_RANGE &sr) {
    if (!targets_known_ || !r) return true;
    auto *res = static_cast<Resource *>(r);
    const d3dmtl_handle h = res->handle();
    if (sr.NumMipLevels == 0 && sr.IndexOrFirstMipLevel == 0xffffffffu) {
      for (uint32_t k = 0; k < num_bound_targets_; k++)
        if (bound_targets_[k].resource == h) return true;
      return false;
    }
    if (sr.NumMipLevels == 0) {
      const uint32_t mips = std::max<uint32_t>(1, res->desc().MipLevels);
      const uint32_t arr = (res->desc().Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
                               ? 1u
                               : std::max<uint32_t>(1, (uint32_t)res->desc().DepthOrArraySize);
      const uint32_t in_plane = sr.IndexOrFirstMipLevel % (mips * arr);
      const uint32_t mip = in_plane % mips;
      const uint32_t slice = in_plane / mips;
      for (uint32_t k = 0; k < num_bound_targets_; k++) {
        const auto &t = bound_targets_[k];
        if (t.resource == h && t.level == mip && slice >= t.slice && slice < (uint32_t)t.slice + t.layers) return true;
      }
      return false;
    }
    for (uint32_t k = 0; k < num_bound_targets_; k++) {
      const auto &t = bound_targets_[k];
      if (t.resource != h) continue;
      if (t.level >= sr.IndexOrFirstMipLevel && t.level < sr.IndexOrFirstMipLevel + sr.NumMipLevels &&
          (uint32_t)t.slice + t.layers > sr.FirstArraySlice && t.slice < sr.FirstArraySlice + std::max<UINT>(1, sr.NumArraySlices))
        return true;
    }
    return false;
  };
  for (UINT32 i = 0; i < groups; i++) {
    for (UINT32 j = 0; j < g[i].NumBarriers; j++) {
      switch (g[i].Type) {
      case D3D12_BARRIER_TYPE_GLOBAL: {
        const auto &b = g[i].pGlobalBarriers[j];
        const uint64_t bst = sync_stages(b.SyncAfter);
        after |= sync_stages(b.SyncBefore);
        before |= bst;
        vis |= kVisibilityDevice;
        flags |= D3DMTL_BARRIER_PASS | D3DMTL_BARRIER_BUFFER;
        if (num_cleared_tex_ || cleared_tex_overflow_) flags |= D3DMTL_BARRIER_CLEARED_TEX;
        if (bst & (kStageVertex | kStageObject | kStageMesh)) flags |= D3DMTL_BARRIER_VS_TRANS;
        break;
      }
      case D3D12_BARRIER_TYPE_TEXTURE: {
        const auto &b = g[i].pTextureBarriers[j];
        const bool discard = (b.Flags & D3D12_TEXTURE_BARRIER_FLAG_DISCARD) != 0;
        if (b.SyncBefore != D3D12_BARRIER_SYNC_NONE && !access_writes(b.AccessBefore) && !access_writes(b.AccessAfter) && !discard)
          break;
        const uint64_t bst = sync_stages(b.SyncAfter);
        after |= sync_stages(b.SyncBefore);
        before |= bst;
        vis |= kVisibilityDevice;
        if ((bst & (kStageVertex | kStageObject | kStageMesh)) && b.AccessAfter == D3D12_BARRIER_ACCESS_COMMON)
          flags |= D3DMTL_BARRIER_VS_TRANS;
        const d3dmtl_handle rh = b.pResource ? static_cast<Resource *>(b.pResource)->handle() : 0;
        if (is_cleared_tex(rh)) flags |= D3DMTL_BARRIER_CLEARED_TEX;
        if (discard || bound(b.pResource, b.Subresources)) flags |= D3DMTL_BARRIER_PASS;
        break;
      }
      case D3D12_BARRIER_TYPE_BUFFER: {
        const auto &b = g[i].pBufferBarriers[j];
        if (b.SyncBefore != D3D12_BARRIER_SYNC_NONE && !access_writes(b.AccessBefore) && !access_writes(b.AccessAfter)) break;
        const uint64_t bst = sync_stages(b.SyncAfter);
        after |= sync_stages(b.SyncBefore);
        before |= bst;
        vis |= kVisibilityDevice;
        flags |= D3DMTL_BARRIER_BUFFER;
        constexpr D3D12_BARRIER_ACCESS kVsBufAccess =
            D3D12_BARRIER_ACCESS_VERTEX_BUFFER | D3D12_BARRIER_ACCESS_CONSTANT_BUFFER |
            D3D12_BARRIER_ACCESS_INDEX_BUFFER | D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT |
            D3D12_BARRIER_ACCESS_STREAM_OUTPUT;
        if ((bst & (kStageVertex | kStageObject | kStageMesh)) &&
            (b.AccessAfter == D3D12_BARRIER_ACCESS_COMMON || (b.AccessAfter & kVsBufAccess)))
          flags |= D3DMTL_BARRIER_VS_TRANS;
        break;
      }
      }
    }
  }
  if (!after) return;
  if (!before) before = kStageAll;
  if (last_ != SIZE_MAX) {
    auto *prev = reinterpret_cast<d3dmtl_cmd_barrier *>(&words_[last_]);
    if (prev->h.op == D3DMTL_CMD_BARRIER) {
      prev->after_stages |= after;
      prev->before_stages |= before;
      prev->visibility |= vis;
      prev->flags = (prev->flags & ~(D3DMTL_BARRIER_END_RT_ONLY | D3DMTL_BARRIER_BEGIN_RT_ONLY)) | flags;
      prev->rt_hash = 0;
      return;
    }
  }
  auto *c = emit<d3dmtl_cmd_barrier>(D3DMTL_CMD_BARRIER);
  c->after_stages = after;
  c->before_stages = before;
  c->visibility = vis;
  c->flags = flags;
  c->rt_hash = 0;
}

// ---- ray tracing (DXR 1.1 on Metal acceleration structures) ----
void rt_geoms(const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS &in, std::vector<d3dmtl_rt_geom_desc> &out) {
  out.clear();
  if (in.Type != D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL) return;
  for (UINT i = 0; i < in.NumDescs; i++) {
    const D3D12_RAYTRACING_GEOMETRY_DESC &g = in.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY ? in.pGeometryDescs[i] : *in.ppGeometryDescs[i];
    d3dmtl_rt_geom_desc d = {};
    d.flags = g.Flags;
    if (g.Type == D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES) {
      d.type = 0;
      d.transform_va = g.Triangles.Transform3x4;
      d.index_format = g.Triangles.IndexFormat;
      d.vertex_format = g.Triangles.VertexFormat;
      d.index_count = g.Triangles.IndexCount;
      d.vertex_count = g.Triangles.VertexCount;
      d.index_va = g.Triangles.IndexBuffer;
      d.vertex_va = g.Triangles.VertexBuffer.StartAddress;
      d.vertex_stride = g.Triangles.VertexBuffer.StrideInBytes;
    } else {
      d.type = 1;
      d.aabb_count = g.AABBs.AABBCount;
      d.aabb_va = g.AABBs.AABBs.StartAddress;
      d.aabb_stride = g.AABBs.AABBs.StrideInBytes;
    }
    out.push_back(d);
  }
}

void STDMETHODCALLTYPE CommandList::BuildRaytracingAccelerationStructure(
    const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC *desc, UINT num_post,
    const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *post) {
  if (!desc) return;
  const auto &in = desc->Inputs;
  std::vector<d3dmtl_rt_geom_desc> geoms;
  rt_geoms(in, geoms);
  const bool tlas = in.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
  auto *c = emit<d3dmtl_cmd_build_as>(D3DMTL_CMD_BUILD_AS, geoms.size() * sizeof(d3dmtl_rt_geom_desc));
  if (!geoms.empty()) memcpy(c + 1, geoms.data(), geoms.size() * sizeof(d3dmtl_rt_geom_desc));
  c->dst_va = desc->DestAccelerationStructureData;
  c->src_va = desc->SourceAccelerationStructureData;
  c->scratch_va = desc->ScratchAccelerationStructureData;
  c->scratch_size = 0; // the backend sizes it from Metal's requirement
  c->instance_va = tlas ? in.InstanceDescs : 0;
  c->is_tlas = tlas;
  c->build_flags = in.Flags;
  c->count = tlas ? in.NumDescs : (uint32_t)geoms.size();
  c->flags = ((in.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE) ? D3DMTL_AS_UPDATE : 0) |
             (tlas && in.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY_OF_POINTERS ? D3DMTL_AS_POINTERS : 0);
  for (UINT i = 0; i < num_post; i++) {
    D3D12_GPU_VIRTUAL_ADDRESS src = desc->DestAccelerationStructureData;
    EmitRaytracingAccelerationStructurePostbuildInfo(&post[i], 1, &src);
  }
}

void STDMETHODCALLTYPE CommandList::EmitRaytracingAccelerationStructurePostbuildInfo(
    const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *desc, UINT n, const D3D12_GPU_VIRTUAL_ADDRESS *srcs) {
  if (!desc || !n) return;
  auto *c = emit<d3dmtl_cmd_emit_as_postbuild>(D3DMTL_CMD_EMIT_AS_POSTBUILD, n * sizeof(uint64_t));
  c->dst_va = desc->DestBuffer;
  c->info_type = desc->InfoType;
  c->count = n;
  memcpy(c + 1, srcs, n * sizeof(uint64_t));
}

void STDMETHODCALLTYPE CommandList::CopyRaytracingAccelerationStructure(
    D3D12_GPU_VIRTUAL_ADDRESS dst, D3D12_GPU_VIRTUAL_ADDRESS src, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE mode) {
  auto *c = emit<d3dmtl_cmd_copy_as>(D3DMTL_CMD_COPY_AS);
  c->dst_va = dst;
  c->src_va = src;
  c->mode = mode;
}

// Depth bounds testing has no Metal equivalent that every Apple GPU has; the test is accepted and not applied
// (everything passes), which is what a game that merely enables it for an optimisation expects.
void STDMETHODCALLTYPE CommandList::OMSetDepthBounds(FLOAT, FLOAT) {}

void STDMETHODCALLTYPE CommandList::CopyBufferRegion(ID3D12Resource *pDst, UINT64 dst_off, ID3D12Resource *pSrc,
                                                     UINT64 src_off, UINT64 bytes) {
  static const bool log_ei = getenv_any("D3D12MTL_LOG_EI") != nullptr;
  static std::atomic<int> cb_logged{0};
  if (log_ei && bytes <= 4096 && cb_logged++ < 2000)
    D3D12MTL_ERR("copy buffer %p+%llu <- %p+%llu, %llu B (list %p)", (void *)pDst, (unsigned long long)dst_off, (void *)pSrc,
                 (unsigned long long)src_off, (unsigned long long)bytes, (void *)this);
  auto *c = emit<d3dmtl_cmd_copy_buffer>(D3DMTL_CMD_COPY_BUFFER);
  c->src = static_cast<Resource *>(pSrc)->handle();
  c->dst = static_cast<Resource *>(pDst)->handle();
  c->src_offset = src_off;
  c->dst_offset = dst_off;
  c->size = bytes;
}

void STDMETHODCALLTYPE CommandList::ResolveSubresource(ID3D12Resource *pDst, UINT dst_sub, ID3D12Resource *pSrc, UINT src_sub,
                                                       DXGI_FORMAT format) {
  ResolveSubresourceRegion(pDst, dst_sub, 0, 0, pSrc, src_sub, nullptr, format, D3D12_RESOLVE_MODE_AVERAGE);
}

void STDMETHODCALLTYPE CommandList::ResolveSubresourceRegion(ID3D12Resource *pDst, UINT dst_sub, UINT dx, UINT dy,
                                                             ID3D12Resource *pSrc, UINT src_sub, D3D12_RECT *rect,
                                                             DXGI_FORMAT, D3D12_RESOLVE_MODE mode) {
  auto *dst = static_cast<Resource *>(pDst);
  auto *src = static_cast<Resource *>(pSrc);
  if (!dst || !src) return;
  if (mode != D3D12_RESOLVE_MODE_AVERAGE && mode != D3D12_RESOLVE_MODE_MIN && mode != D3D12_RESOLVE_MODE_MAX) {
    static int n;
    if (n++ < 5) D3D12MTL_ERR("ResolveSubresourceRegion: mode %d is not implemented", (int)mode);
    return;
  }
  auto *c = emit<d3dmtl_cmd_resolve>(D3DMTL_CMD_RESOLVE);
  c->src = src->handle();
  c->dst = dst->handle();
  src->subresource(src_sub, &c->src_level, &c->src_slice);
  dst->subresource(dst_sub, &c->dst_level, &c->dst_slice);
  const auto &sd = src->desc();
  if (rect) {
    c->src_x = rect->left;
    c->src_y = rect->top;
    c->width = rect->right - rect->left;
    c->height = rect->bottom - rect->top;
  } else {
    c->width = std::max<uint32_t>(1, (uint32_t)(sd.Width >> c->src_level));
    c->height = std::max<uint32_t>(1, sd.Height >> c->src_level);
  }
  c->dst_x = dx;
  c->dst_y = dy;
  c->mode = mode == D3D12_RESOLVE_MODE_MIN ? D3DMTL_RESOLVE_MIN : mode == D3D12_RESOLVE_MODE_MAX ? D3DMTL_RESOLVE_MAX : D3DMTL_RESOLVE_AVERAGE;
}

void STDMETHODCALLTYPE CommandList::CopyTextureRegion(const D3D12_TEXTURE_COPY_LOCATION *pDst, UINT dx, UINT dy, UINT dz,
                                                      const D3D12_TEXTURE_COPY_LOCATION *pSrc, const D3D12_BOX *box) {
  auto *dst = static_cast<Resource *>(pDst->pResource);
  auto *src = static_cast<Resource *>(pSrc->pResource);
  bool dst_is_buf = pDst->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  bool src_is_buf = pSrc->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;

  // D3D12MTL_TRACE_TEX also logs texture copies from or to a matching texture (once per pair of sizes).
  if (static const char *want = getenv_any("D3D12MTL_TRACE_TEX"); want && trace_enabled() && trace_tex_armed()) {
    auto info = [](Resource *r, bool buf) {
      char t[96];
      const auto &rd = r->desc();
      if (buf) snprintf(t, sizeof(t), "buffer");
      else snprintf(t, sizeof(t), "%llux%ux%u dim %u res fmt %u", (unsigned long long)rd.Width, rd.Height, rd.DepthOrArraySize, rd.Dimension, rd.Format);
      return std::string(t);
    };
    std::string si = info(src, src_is_buf), di = info(dst, dst_is_buf);
    if (si.find(want) != std::string::npos || di.find(want) != std::string::npos) {
      static std::mutex m;
      static std::set<std::string> &seen = *new std::set<std::string>;
      std::string key = "copy " + si + " (sub " + std::to_string(src_is_buf ? 0 : pSrc->SubresourceIndex) + ") -> " + di + " (sub " +
                        std::to_string(dst_is_buf ? 0 : pDst->SubresourceIndex) + ") at " + std::to_string(dx) + "," + std::to_string(dy) +
                        (box ? " box " + std::to_string(box->left) + "," + std::to_string(box->top) + "-" + std::to_string(box->right) + "," + std::to_string(box->bottom) : "");
      std::lock_guard<std::mutex> g(m);
      if (seen.insert(key).second) D3D12MTL_ERR("uses: %s (src %p dst %p)", key.c_str(), (void *)src, (void *)dst);
    }
  }

  // D3D12MTL_TRACE_PS also logs uploads into 960-texel-wide BGRA textures (video frames): the first
  // bytes of the source rows, to tell a decoder's real pixel layout.
  if (trace_enabled() && !dst_is_buf && dst->desc().Width == 960) {
    static int m;
    if (m++ < 40) D3D12MTL_ERR("trace: copy into 960-wide texture %p from a %s", (void *)dst, src_is_buf ? "buffer" : "texture");
  }
  if (trace_enabled() && src_is_buf && !dst_is_buf && dst->desc().Width == 960) {
    static int n;
    const auto &fp = pSrc->PlacedFootprint;
    const uint8_t *p = dbg_cpu(src->GetGPUVirtualAddress() + fp.Offset, (uint64_t)fp.Footprint.RowPitch * 600);
    static int calls;
    calls++;
    if (!p && n < 3) {
      n++;
      D3D12MTL_ERR("trace: upload %ux%u fmt %u pitch %u from a buffer that is not CPU-visible", fp.Footprint.Width,
                   fp.Footprint.Height, fp.Footprint.Format, fp.Footprint.RowPitch);
    }
    static int every;
    if (p && (n < 3 || every++ % 100 == 0) && ++n)
      for (int row : {300}) {
        const uint8_t *r = p + (size_t)row * fp.Footprint.RowPitch + 1600;
        D3D12MTL_ERR("trace: upload %ux%u fmt %u pitch %u row %d @1600: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
                     fp.Footprint.Width, fp.Footprint.Height, fp.Footprint.Format, fp.Footprint.RowPitch, row, r[0], r[1], r[2],
                     r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
      }
  }

  if (!dst_is_buf && !src_is_buf) {
    auto *c = emit<d3dmtl_cmd_copy_tex_tex>(D3DMTL_CMD_COPY_TEX_TO_TEX);
    c->src = src->handle();
    c->dst = dst->handle();
    src->subresource(pSrc->SubresourceIndex, &c->src_level, &c->src_slice);
    dst->subresource(pDst->SubresourceIndex, &c->dst_level, &c->dst_slice);
    const auto &sd = src->desc();
    uint32_t w = std::max<uint32_t>(1, (uint32_t)(sd.Width >> c->src_level));
    uint32_t h = std::max<uint32_t>(1, sd.Height >> c->src_level);
    uint32_t d = sd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? std::max<uint32_t>(1, sd.DepthOrArraySize >> c->src_level) : 1;
    if (box) { c->src_x = box->left; c->src_y = box->top; c->src_z = box->front; w = box->right - box->left; h = box->bottom - box->top; d = box->back - box->front; }
    c->dst_x = dx; c->dst_y = dy; c->dst_z = dz;
    c->width = w; c->height = h; c->depth = d;
    return;
  }
  if (dst_is_buf && src_is_buf) {
    D3D12MTL_ERR("CopyTextureRegion between two footprints is invalid");
    return;
  }

  // One side is a texture, the other a buffer with a placed footprint.
  const D3D12_TEXTURE_COPY_LOCATION *tex_loc = dst_is_buf ? pSrc : pDst;
  const D3D12_TEXTURE_COPY_LOCATION *buf_loc = dst_is_buf ? pDst : pSrc;
  auto *tex = static_cast<Resource *>(tex_loc->pResource);
  const auto &fp = buf_loc->PlacedFootprint;
  FormatInfo fi = format_info(fp.Footprint.Format);

  auto *c = emit<d3dmtl_cmd_copy_tex_buf>(dst_is_buf ? D3DMTL_CMD_COPY_TEX_TO_BUF : D3DMTL_CMD_COPY_BUF_TO_TEX);
  c->texture = tex->handle();
  c->buffer = static_cast<Resource *>(buf_loc->pResource)->handle();
  tex->subresource(tex_loc->SubresourceIndex, &c->level, &c->slice);
  c->buffer_offset = fp.Offset;
  c->bytes_per_row = fp.Footprint.RowPitch;
  // Offsets in the footprint are in blocks for block-compressed formats; Metal sizes are in
  // texels (clamped to the mip level, which the backend's copy takes as is).
  const uint32_t blk = fi.block ? fi.block : 1;
  const uint64_t rows_per_image = (fp.Footprint.Height + blk - 1) / blk;
  auto buf_offset = [&](uint32_t x, uint32_t y, uint32_t z) {
    return (uint64_t)z * fp.Footprint.RowPitch * rows_per_image + (uint64_t)(y / blk) * fp.Footprint.RowPitch +
           (uint64_t)(x / blk) * fi.bytes;
  };
  if (dst_is_buf) {
    // texture -> buffer: the box selects texels; (dx,dy,dz) is the texel offset in the footprint
    uint32_t x = 0, y = 0, z = 0, w = fp.Footprint.Width, h = fp.Footprint.Height, d = fp.Footprint.Depth;
    if (box) { x = box->left; y = box->top; z = box->front; w = box->right - box->left; h = box->bottom - box->top; d = box->back - box->front; }
    c->x = x; c->y = y; c->z = z;
    c->width = w; c->height = h; c->depth = d;
    c->buffer_offset += buf_offset(dx, dy, dz);
  } else {
    // buffer -> texture: the box selects a region of the footprint; (dx,dy,dz) is the texel destination
    uint32_t w = fp.Footprint.Width, h = fp.Footprint.Height, d = fp.Footprint.Depth;
    if (box) {
      c->buffer_offset += buf_offset(box->left, box->top, box->front);
      w = box->right - box->left; h = box->bottom - box->top; d = box->back - box->front;
    }
    c->x = dx; c->y = dy; c->z = dz;
    c->width = w; c->height = h; c->depth = d;
  }
  // Clamp to the texture's mip size (block-compressed footprints are rounded up to blocks).
  {
    const auto &td = tex->desc();
    uint32_t mw = std::max<uint32_t>(1, (uint32_t)(td.Width >> c->level)), mh = std::max<uint32_t>(1, td.Height >> c->level);
    c->width = std::min(c->width, mw - std::min(mw, c->x));
    c->height = std::min(c->height, mh - std::min(mh, c->y));
  }
  c->bytes_per_image = (uint32_t)(fp.Footprint.RowPitch * rows_per_image);
}

static std::atomic<int> g_skip_presents{0};
void skip_next_presents(int n) { g_skip_presents.store(n); }
bool take_skip_present() {
  int n = g_skip_presents.load();
  while (n > 0 && !g_skip_presents.compare_exchange_weak(n, n - 1)) {}
  return n > 0;
}

HRESULT STDMETHODCALLTYPE CommandList::SetPrivateData(REFGUID guid, UINT size, const void *data) {
  static const GUID kRecord = D3DMTL_METALFX_GUID_INIT, kProbe = D3DMTL_METALFX_PROBE_INIT,
                    kFg = D3DMTL_METALFX_FG_GUID_INIT, kDenoise = D3DMTL_METALFX_DENOISE_GUID_INIT;
  if (guid == kProbe) return D3DMTL_METALFX_PROBE_OK;
  if (guid == kDenoise) {
    auto *r = static_cast<const d3dmtl_metalfx_denoise_params *>(data);
    if (!r || size < sizeof(*r) || r->version != D3DMTL_METALFX_VERSION || !r->color || !r->depth || !r->motion ||
        !r->diffuse_albedo || !r->specular_albedo || !r->normal || !r->roughness || !r->output)
      return E_INVALIDARG;
    auto h = [](ID3D12Resource *x) { return x ? static_cast<Resource *>(x)->handle() : (d3dmtl_handle)0; };
    auto *c = emit<d3dmtl_cmd_metalfx_denoise>(D3DMTL_CMD_METALFX_DENOISE);
    c->color = h(r->color); c->depth = h(r->depth); c->motion = h(r->motion);
    c->diffuse_albedo = h(r->diffuse_albedo); c->specular_albedo = h(r->specular_albedo);
    c->normal = h(r->normal); c->roughness = h(r->roughness); c->exposure = h(r->exposure);
    c->reactive = h(r->reactive); c->output = h(r->output);
    c->specular_hit_distance = h(r->specular_hit_distance);
    c->denoise_strength_mask = h(r->denoise_strength_mask);
    c->transparency_overlay = h(r->transparency_overlay);
    c->render_w = r->render_w; c->render_h = r->render_h; c->out_w = r->out_w; c->out_h = r->out_h;
    c->jitter_x = r->jitter_x; c->jitter_y = r->jitter_y; c->mv_scale_x = r->mv_scale_x; c->mv_scale_y = r->mv_scale_y;
    c->pre_exposure = r->pre_exposure; c->flags = r->flags;
    memcpy(c->world_to_view, r->world_to_view, sizeof(c->world_to_view));
    memcpy(c->view_to_clip, r->view_to_clip, sizeof(c->view_to_clip));
    return S_OK;
  }
  if (guid == kFg) {
    auto *f = static_cast<const d3dmtl_metalfx_fg_params *>(data);
    if (!f || size < sizeof(*f) || f->version != D3DMTL_METALFX_VERSION || !f->depth || !f->motion) return E_INVALIDARG;
    if (f->flags & D3DMTL_MFX_FG_SKIP_TWO) skip_next_presents(2);
    else if (f->flags & D3DMTL_MFX_FG_SKIP_ONE) skip_next_presents(1);
    auto *c = emit<d3dmtl_cmd_metalfx_fg_prepare>(D3DMTL_CMD_METALFX_FG_PREPARE);
    c->depth = static_cast<Resource *>(f->depth)->handle();
    c->motion = static_cast<Resource *>(f->motion)->handle();
    c->hudless = f->hudless ? static_cast<Resource *>(f->hudless)->handle() : 0;
    c->render_w = f->render_w;
    c->render_h = f->render_h;
    c->jitter_x = f->jitter_x;
    c->jitter_y = f->jitter_y;
    c->mv_scale_x = f->mv_scale_x;
    c->mv_scale_y = f->mv_scale_y;
    c->frame_time_ms = f->frame_time_ms;
    c->near_plane = f->near_plane;
    c->far_plane = f->far_plane;
    c->fov_y = f->fov_y;
    c->flags = f->flags;
    return S_OK;
  }
  if (guid != kRecord) return ComObject::SetPrivateData(guid, size, data);
  auto *p = static_cast<const d3dmtl_metalfx_params *>(data);
  if (!p || size < D3DMTL_METALFX_PARAMS_V1_SIZE ||
      (p->version != D3DMTL_METALFX_VERSION && p->version != D3DMTL_METALFX_VERSION_2) ||
      !p->color || !p->depth || !p->motion || !p->output)
    return E_INVALIDARG;
  const bool has_v2 = (p->version >= D3DMTL_METALFX_VERSION_2 && size >= sizeof(*p));
  auto h = [](ID3D12Resource *r) { return r ? static_cast<Resource *>(r)->handle() : (d3dmtl_handle)0; };
  auto *c = emit<d3dmtl_cmd_metalfx_upscale>(D3DMTL_CMD_METALFX_UPSCALE);
  c->color = h(p->color);
  c->depth = h(p->depth);
  c->motion = h(p->motion);
  c->exposure = h(p->exposure);
  c->reactive = h(p->reactive);
  c->output = h(p->output);
  c->render_w = p->render_w;
  c->render_h = p->render_h;
  c->out_w = p->out_w;
  c->out_h = p->out_h;
  c->jitter_x = p->jitter_x;
  c->jitter_y = p->jitter_y;
  c->mv_scale_x = p->mv_scale_x;
  c->mv_scale_y = p->mv_scale_y;
  c->pre_exposure = p->pre_exposure;
  c->flags = p->flags;
  c->color_off_x = has_v2 ? p->color_off_x : 0;
  c->color_off_y = has_v2 ? p->color_off_y : 0;
  c->depth_off_x = has_v2 ? p->depth_off_x : 0;
  c->depth_off_y = has_v2 ? p->depth_off_y : 0;
  c->mv_off_x = has_v2 ? p->mv_off_x : 0;
  c->mv_off_y = has_v2 ? p->mv_off_y : 0;
  c->reactive_off_x = has_v2 ? p->reactive_off_x : 0;
  c->reactive_off_y = has_v2 ? p->reactive_off_y : 0;
  c->out_off_x = has_v2 ? p->out_off_x : 0;
  c->out_off_y = has_v2 ? p->out_off_y : 0;
  return S_OK;
}

void STDMETHODCALLTYPE CommandList::CopyResource(ID3D12Resource *pDst, ID3D12Resource *pSrc) {
  auto *dst = static_cast<Resource *>(pDst);
  auto *src = static_cast<Resource *>(pSrc);
  if (src->is_buffer()) {
    CopyBufferRegion(pDst, 0, pSrc, 0, src->desc().Width);
    return;
  }
  const auto &d = src->desc();
  UINT array = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : d.DepthOrArraySize;
  for (UINT sub = 0; sub < (UINT)d.MipLevels * array; sub++) {
    D3D12_TEXTURE_COPY_LOCATION s = {pSrc, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION t = {pDst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    s.SubresourceIndex = sub;
    t.SubresourceIndex = sub;
    CopyTextureRegion(&t, 0, 0, 0, &s, nullptr);
  }
  (void)dst;
}

} // namespace d3d12mtl

// ---- ClearUnorderedAccessView* ----------------------------------------------------------------
namespace d3d12mtl {
namespace {

enum class Kind { Float, Unorm, Snorm, Uint, Sint };
struct Layout {
  uint8_t bits[4];
  uint8_t channels;
  Kind kind;
  bool bgra;
  bool alpha_only;
};

bool layout_of(DXGI_FORMAT f, Layout *l) {
  auto set = [&](std::initializer_list<int> b, Kind k, bool bgra = false, bool alpha_only = false) {
    int i = 0;
    for (int x : b) l->bits[i++] = (uint8_t)x;
    l->channels = (uint8_t)i;
    l->kind = k;
    l->bgra = bgra;
    l->alpha_only = alpha_only;
    return true;
  };
  switch (f) {
  case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_UINT: return set({32, 32, 32, 32}, Kind::Uint);
  case DXGI_FORMAT_R32G32B32A32_FLOAT: return set({32, 32, 32, 32}, Kind::Float);
  case DXGI_FORMAT_R32G32B32A32_SINT: return set({32, 32, 32, 32}, Kind::Sint);
  case DXGI_FORMAT_R32G32B32_TYPELESS: case DXGI_FORMAT_R32G32B32_UINT: return set({32, 32, 32}, Kind::Uint);
  case DXGI_FORMAT_R32G32B32_FLOAT: return set({32, 32, 32}, Kind::Float);
  case DXGI_FORMAT_R32G32B32_SINT: return set({32, 32, 32}, Kind::Sint);
  case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_UINT: return set({16, 16, 16, 16}, Kind::Uint);
  case DXGI_FORMAT_R16G16B16A16_FLOAT: return set({16, 16, 16, 16}, Kind::Float);
  case DXGI_FORMAT_R16G16B16A16_UNORM: return set({16, 16, 16, 16}, Kind::Unorm);
  case DXGI_FORMAT_R16G16B16A16_SNORM: return set({16, 16, 16, 16}, Kind::Snorm);
  case DXGI_FORMAT_R16G16B16A16_SINT: return set({16, 16, 16, 16}, Kind::Sint);
  case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G32_UINT: return set({32, 32}, Kind::Uint);
  case DXGI_FORMAT_R32G32_FLOAT: return set({32, 32}, Kind::Float);
  case DXGI_FORMAT_R32G32_SINT: return set({32, 32}, Kind::Sint);
  case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UINT: return set({10, 10, 10, 2}, Kind::Uint);
  case DXGI_FORMAT_R10G10B10A2_UNORM: return set({10, 10, 10, 2}, Kind::Unorm);
  case DXGI_FORMAT_R11G11B10_FLOAT: return set({11, 11, 10}, Kind::Float);
  case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UINT: return set({8, 8, 8, 8}, Kind::Uint);
  case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return set({8, 8, 8, 8}, Kind::Unorm);
  case DXGI_FORMAT_R8G8B8A8_SNORM: return set({8, 8, 8, 8}, Kind::Snorm);
  case DXGI_FORMAT_R8G8B8A8_SINT: return set({8, 8, 8, 8}, Kind::Sint);
  case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    return set({8, 8, 8, 8}, Kind::Unorm, true);
  case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_UINT: return set({16, 16}, Kind::Uint);
  case DXGI_FORMAT_R16G16_FLOAT: return set({16, 16}, Kind::Float);
  case DXGI_FORMAT_R16G16_UNORM: return set({16, 16}, Kind::Unorm);
  case DXGI_FORMAT_R16G16_SNORM: return set({16, 16}, Kind::Snorm);
  case DXGI_FORMAT_R16G16_SINT: return set({16, 16}, Kind::Sint);
  case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_R32_UINT: return set({32}, Kind::Uint);
  case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_D32_FLOAT: return set({32}, Kind::Float);
  case DXGI_FORMAT_R32_SINT: return set({32}, Kind::Sint);
  case DXGI_FORMAT_R8G8_TYPELESS: case DXGI_FORMAT_R8G8_UINT: return set({8, 8}, Kind::Uint);
  case DXGI_FORMAT_R8G8_UNORM: return set({8, 8}, Kind::Unorm);
  case DXGI_FORMAT_R8G8_SNORM: return set({8, 8}, Kind::Snorm);
  case DXGI_FORMAT_R8G8_SINT: return set({8, 8}, Kind::Sint);
  case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R16_UINT: return set({16}, Kind::Uint);
  case DXGI_FORMAT_R16_FLOAT: return set({16}, Kind::Float);
  case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_D16_UNORM: return set({16}, Kind::Unorm);
  case DXGI_FORMAT_R16_SNORM: return set({16}, Kind::Snorm);
  case DXGI_FORMAT_R16_SINT: return set({16}, Kind::Sint);
  case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UINT: return set({8}, Kind::Uint);
  case DXGI_FORMAT_R8_UNORM: return set({8}, Kind::Unorm);
  case DXGI_FORMAT_A8_UNORM: return set({8}, Kind::Unorm, false, true);
  case DXGI_FORMAT_R8_SNORM: return set({8}, Kind::Snorm);
  case DXGI_FORMAT_R8_SINT: return set({8}, Kind::Sint);
  default: return false;
  }
}

// float -> small float with `mant` mantissa bits and 5 exponent bits (half, 11- and 10-bit
// floats); sign kept only when `sign`. Rounds toward zero, flushes denormals.
uint32_t small_float(float v, int mant, bool sign) {
  uint32_t u;
  memcpy(&u, &v, 4);
  uint32_t s = u >> 31, e = (u >> 23) & 0xff, m = u & 0x7fffff;
  if (!sign && s) return 0;
  uint32_t out;
  if (e == 0xff) out = (0x1f << mant) | (m ? 1 : 0);
  else {
    int ne = (int)e - 127 + 15;
    if (ne >= 0x1f) out = (0x1e << mant) | ((1u << mant) - 1); // toward zero: the largest finite value
    else if (ne <= 0) out = 0;
    else out = ((uint32_t)ne << mant) | (m >> (23 - mant));
  }
  return sign ? (out | (s << (mant + 5))) : out;
}

} // namespace

uint32_t pack_clear_value(DXGI_FORMAT format, const void *values, bool is_float, uint8_t out[16]) {
  const uint32_t *u = static_cast<const uint32_t *>(values);
  const float *f = static_cast<const float *>(values);
  memset(out, 0, 16);
  if (format == DXGI_FORMAT_UNKNOWN) { // raw/structured: the first value as a 32-bit word
    memcpy(out, &u[0], 4);
    return 4;
  }
  Layout l;
  if (!layout_of(format, &l)) return 0;
  uint64_t lo = 0, hi = 0;
  int pos = 0;
  for (int c = 0; c < l.channels; c++) {
    int src = l.alpha_only ? 3 : (l.bgra && c < 3 ? 2 - c : c);
    int bits = l.bits[c];
    uint64_t mask = bits == 64 ? ~0ull : ((1ull << bits) - 1);
    uint64_t v = 0;
    if (!is_float) v = u[src] & mask; // integer clears write the low bits as they are
    else {
      float x = f[src];
      switch (l.kind) {
      case Kind::Float:
        if (bits == 32) { uint32_t b; memcpy(&b, &x, 4); v = b; }
        else v = small_float(x, bits == 16 ? 10 : bits - 5, bits == 16);
        break;
      case Kind::Unorm: v = (uint64_t)(std::clamp(x, 0.0f, 1.0f) * (float)mask + 0.5f); break;
      case Kind::Snorm: {
        float m = (float)(mask >> 1);
        v = (uint64_t)(int64_t)(std::clamp(x, -1.0f, 1.0f) * m + (x >= 0 ? 0.5f : -0.5f)) & mask;
        break;
      }
      case Kind::Uint: v = x <= 0 ? 0 : (uint64_t)x & mask; break;
      case Kind::Sint: v = (uint64_t)(int64_t)x & mask; break;
      }
    }
    if (pos < 64) {
      lo |= v << pos;
      if (pos + bits > 64) hi |= v >> (64 - pos);
    } else hi |= v << (pos - 64);
    pos += bits;
  }
  uint32_t bytes = (uint32_t)(pos + 7) / 8;
  memcpy(out, &lo, 8);
  memcpy(out + 8, &hi, 8);
  return bytes;
}

void CommandList::clear_uav(D3D12_CPU_DESCRIPTOR_HANDLE cpu, ID3D12Resource *res, const void *values, bool is_float) {
  auto *r = static_cast<Resource *>(res);
  UavInfo u;
  if (!r || !find_uav(cpu.ptr, &u)) {
    D3D12MTL_ERR("ClearUnorderedAccessView: unknown descriptor; not cleared");
    return;
  }
  auto *c = emit<d3dmtl_cmd_clear_uav>(D3DMTL_CMD_CLEAR_UAV);
  c->dst = r->handle();
  c->pattern_size = pack_clear_value(r->is_buffer() ? u.format : u.format, values, is_float, c->pattern);
  if (!c->pattern_size) {
    D3D12MTL_ERR("ClearUnorderedAccessView: format %u not supported; cleared to zero", u.format);
    c->pattern_size = std::max<uint32_t>(1, format_info(u.format).bytes);
  }
  if (r->is_buffer()) {
    c->offset = u.offset;
    c->size = u.size;
    return;
  }
  const auto &d = r->desc();
  c->is_texture = 1;
  c->level = u.level;
  c->first_slice = u.first_slice;
  c->num_slices = u.num_slices;
  c->width = std::max<uint32_t>(1, (uint32_t)(d.Width >> u.level));
  c->height = std::max<uint32_t>(1, d.Height >> u.level);
  c->depth = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? std::max<uint32_t>(1, d.DepthOrArraySize >> u.level) : 1;
}

void STDMETHODCALLTYPE CommandList::ClearUnorderedAccessViewUint(D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                                                                 ID3D12Resource *res, const UINT values[4], UINT,
                                                                 const D3D12_RECT *) {
  static const bool log_ei = getenv_any("D3D12MTL_LOG_EI") != nullptr;
  static std::atomic<int> cu_logged{0};
  if (log_ei && res && static_cast<Resource *>(res)->is_buffer() && cu_logged++ < 2000)
    D3D12MTL_ERR("clear UAV uint of buffer %p: %u %u %u %u (list %p)", (void *)res, values[0], values[1], values[2], values[3], (void *)this);
  clear_uav(cpu, res, values, false); // rects: the whole view is cleared
}

void STDMETHODCALLTYPE CommandList::ClearUnorderedAccessViewFloat(D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                                                                  ID3D12Resource *res, const FLOAT values[4], UINT,
                                                                  const D3D12_RECT *) {
  clear_uav(cpu, res, values, true);
}

} // namespace d3d12mtl
