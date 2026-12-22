#include "frontend.hpp"
#include "feedback.hpp"
#include "format_caps.hpp"
#include "query_stats.hpp"
#include "state_object.hpp"
#include "../common/stages.hpp"
#include "d3d12mtl_metalfx.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>
#include <string>
#include <cstring>

namespace d3d12mtl {

namespace {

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

uint64_t stages_for(D3D12_RESOURCE_STATES s) {
  if (s == D3D12_RESOURCE_STATE_COMMON) return kStageAll;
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
constexpr size_t kInitialCmdWords = 8192;
}

CommandList::CommandList(Device *device, D3D12_COMMAND_LIST_TYPE type) : ComObject(device), type_(type) {
  if (type_ != D3D12_COMMAND_LIST_TYPE_BUNDLE) grow_words(kInitialCmdWords);
}

CommandList::~CommandList() {
  if (alloc_) {
    alloc_->release(this);
    alloc_ = nullptr;
  }
  query_stats_destroy_cmdlist(this);
  release_held_psos();
  release_held_resources();
  std::free(words_buf_);
}

void CommandList::hold_pso(PipelineState *p) {
  p->internal_addref();
  held_psos_.push_back(p);
}

void CommandList::release_held_psos() {
  for (PipelineState *p : held_psos_) p->internal_release();
  held_psos_.clear();
}

void CommandList::hold(ID3D12Resource *p) {
  auto *r = static_cast<Resource *>(p);
  if (!r || (!held_res_.empty() && held_res_.back() == r)) return;
  r->internal_addref();
  held_res_.push_back(r);
}

void CommandList::release_held_resources() {
  for (Resource *r : held_res_) r->internal_release();
  held_res_.clear();
}

void CommandList::grow_words(size_t min_words) {
  size_t cap = words_cap_ ? words_cap_ * 2 : kInitialCmdWords;
  if (cap < min_words) cap = (min_words + 4095u) & ~size_t(4095u);
  auto *nbuf = static_cast<uint64_t *>(std::realloc(words_buf_, cap * sizeof(uint64_t)));
  if (!nbuf) std::abort();
  words_buf_ = nbuf;
  words_cap_ = cap;
}

HRESULT STDMETHODCALLTYPE CommandList::Reset(ID3D12CommandAllocator *pAllocator, ID3D12PipelineState *pInitialState) {
  if (!pAllocator) return E_INVALIDARG;
  if (!closed_) return E_FAIL;
  if (list_error_) return list_hr_ != S_OK ? list_hr_ : E_FAIL;
  auto *alloc = static_cast<CommandAllocator *>(pAllocator);
  if (alloc->type() != type_) return E_INVALIDARG;
  if (!alloc->try_acquire(this)) {
    words_len_ = 0;
    closed_ = true;
    return E_INVALIDARG;
  }
  alloc_ = alloc;
  release_held_psos();
  release_held_resources();
  if (words_cap_ > (512u * 1024u)) {
    std::free(words_buf_);
    words_buf_ = nullptr;
    words_cap_ = 0;
    words_len_ = 0;
    if (type_ != D3D12_COMMAND_LIST_TYPE_BUNDLE) grow_words(kInitialCmdWords);
  } else {
    words_len_ = 0;
  }
  last_ = SIZE_MAX;
  query_stats_reset_cmdlist(this);
  has_vp_ = false;
  cur_vp_count_ = 0;
  has_sc_ = false;
  cur_sc_count_ = 0;
  targets_known_ = false;
  num_bound_targets_ = 0;
  rp_end_discard_count_ = 0;
  rp_end_resolves_.clear();
  bundle_ops_.clear();
  num_cleared_tex_ = 0;
  cleared_tex_overflow_ = false;
  in_render_pass_ = false;
  has_as_postbuild_ = false;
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
  dyn_depth_bias_set_ = false;
  dyn_depth_bias_ = dyn_depth_bias_clamp_ = dyn_depth_bias_slope_ = 0.0f;
  view_instance_mask_ = 0;
  if (type_ != D3D12_COMMAND_LIST_TYPE_BUNDLE) SetViewInstanceMask(0);
  traced_pso_ = nullptr;
  traced_cs_ = nullptr;
  primitive_ = 3;
  if (pInitialState) SetPipelineState(pInitialState);
  return S_OK;
}

void STDMETHODCALLTYPE CommandList::ClearState(ID3D12PipelineState *pPipelineState) {
  if (in_render_pass_) {
    list_error_ = true;
    return;
  }
  has_vp_ = false;
  cur_vp_count_ = 0;
  has_sc_ = false;
  cur_sc_count_ = 0;
  targets_known_ = true;
  num_bound_targets_ = 0;
  rp_end_discard_count_ = 0;
  rp_end_resolves_.clear();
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
  dyn_depth_bias_set_ = false;
  dyn_depth_bias_ = dyn_depth_bias_clamp_ = dyn_depth_bias_slope_ = 0.0f;
  query_stats_set_predication(this, nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  traced_pso_ = nullptr;
  traced_cs_ = nullptr;
  skip_draws_ = false;
  peek_inputs_ = false;
  primitive_ = 3;
  emit<d3dmtl_cmd_set_pso>(D3DMTL_CMD_SET_PSO);
  emit<d3dmtl_cmd_set_compute_pso>(D3DMTL_CMD_SET_COMPUTE_PSO);
  emit<d3dmtl_cmd_set_descriptor_heaps>(D3DMTL_CMD_SET_DESCRIPTOR_HEAPS);
  emit<d3dmtl_cmd_set_render_targets>(D3DMTL_CMD_SET_RENDER_TARGETS);
  emit<d3dmtl_cmd_set_viewports>(D3DMTL_CMD_SET_VIEWPORTS);
  emit<d3dmtl_cmd_set_scissors>(D3DMTL_CMD_SET_SCISSORS);
  emit<d3dmtl_cmd_set_index_buffer>(D3DMTL_CMD_SET_INDEX_BUFFER);
  {
    auto *vb = emit<d3dmtl_cmd_set_vertex_buffers>(D3DMTL_CMD_SET_VERTEX_BUFFERS);
    vb->start = 0;
    vb->count = D3DMTL_MAX_VERTEX_BUFFERS;
  }
  {
    auto *so = emit<d3dmtl_cmd_set_so_targets>(D3DMTL_CMD_SET_SO_TARGETS);
    so->start = 0;
    so->count = D3DMTL_MAX_SO_SLOTS;
  }
  OMSetBlendFactor(nullptr);
  OMSetStencilRef(0);
  OMSetDepthBounds(0.0f, 1.0f);
  SetViewInstanceMask(0);
  SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  {
    auto *sr = emit<d3dmtl_cmd_set_shading_rate>(D3DMTL_CMD_SET_SHADING_RATE);
    sr->rate_x = 1;
    sr->rate_y = 1;
    sr->combiner0 = 0;
    sr->combiner1 = 0;
    sr->base_rate = 0;
    auto *sri = emit<d3dmtl_cmd_set_shading_rate_image>(D3DMTL_CMD_SET_SHADING_RATE_IMAGE);
    sri->texture = 0;
    sri->width = 0;
    sri->height = 0;
  }
  if (pPipelineState) SetPipelineState(pPipelineState);
}

void STDMETHODCALLTYPE CommandList::SetPipelineState(ID3D12PipelineState *pPipelineState) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op;
    op.kind = BundleOpKind::SetPso;
    op.ptr0 = pPipelineState;
    bundle_ops_.push_back(std::move(op));
    if (pPipelineState) hold_pso(static_cast<PipelineState *>(pPipelineState));
    return;
  }
  if (!pPipelineState) return;
  auto *p = static_cast<PipelineState *>(pPipelineState);
  if (p != (p->is_compute() ? cur_cs_ : cur_pso_)) hold_pso(p);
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
  const bool same_pso = (p == cur_pso_);
  if (!same_pso) dyn_depth_bias_set_ = false;
  auto *c = emit<d3dmtl_cmd_set_pso>(D3DMTL_CMD_SET_PSO);
  p->fill(c);
  if (same_pso && p->dynamic_depth_bias() && dyn_depth_bias_set_) {
    c->depth_bias = dyn_depth_bias_;
    c->depth_bias_clamp = dyn_depth_bias_clamp_;
    c->depth_bias_slope = dyn_depth_bias_slope_;
  }
  traced_pso_ = p->traced() ? p : nullptr;
  cur_pso_ = p;
  skip_draws_ = p->skipped();
}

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

void CommandList::set_root_signature(RootState &st, ID3D12RootSignature *sig) {
  auto *rs = static_cast<RootSignature *>(sig);
  if (rs == st.sig) return;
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

void STDMETHODCALLTYPE CommandList::SetGraphicsRootSignature(ID3D12RootSignature *s) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::SetGraphicsRootSig; op.ptr0 = s; bundle_ops_.push_back(std::move(op));
    return;
  }
  set_root_signature(gfx_, s);
}
void STDMETHODCALLTYPE CommandList::SetComputeRootSignature(ID3D12RootSignature *s) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::SetComputeRootSig; op.ptr0 = s; bundle_ops_.push_back(std::move(op));
    return;
  }
  set_root_signature(cmp_, s);
}

void STDMETHODCALLTYPE CommandList::SetGraphicsRoot32BitConstant(UINT index, UINT data, UINT offset) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    SetGraphicsRoot32BitConstants(index, 1, &data, offset);
    return;
  }
  write_root(gfx_, index, &data, 4, offset * 4);
}
void STDMETHODCALLTYPE CommandList::SetGraphicsRoot32BitConstants(UINT index, UINT num, const void *data, UINT offset) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    if (!data || !num) return;
    BundleOp op; op.kind = BundleOpKind::SetGraphicsRootConst; op.u32_0 = index; op.u32_1 = offset;
    op.bytes.assign((const uint8_t *)data, (const uint8_t *)data + (size_t)num * 4);
    bundle_ops_.push_back(std::move(op));
    return;
  }
  write_root(gfx_, index, data, num * 4, offset * 4);
}
void STDMETHODCALLTYPE CommandList::SetComputeRoot32BitConstant(UINT index, UINT data, UINT offset) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    SetComputeRoot32BitConstants(index, 1, &data, offset);
    return;
  }
  write_root(cmp_, index, &data, 4, offset * 4);
}
void STDMETHODCALLTYPE CommandList::SetComputeRoot32BitConstants(UINT index, UINT num, const void *data, UINT offset) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    if (!data || !num) return;
    BundleOp op; op.kind = BundleOpKind::SetComputeRootConst; op.u32_0 = index; op.u32_1 = offset;
    op.bytes.assign((const uint8_t *)data, (const uint8_t *)data + (size_t)num * 4);
    bundle_ops_.push_back(std::move(op));
    return;
  }
  write_root(cmp_, index, data, num * 4, offset * 4);
}

void STDMETHODCALLTYPE CommandList::SetGraphicsRootConstantBufferView(UINT i, D3D12_GPU_VIRTUAL_ADDRESS va) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::SetGraphicsRootView; op.u32_0 = i; op.u32_1 = 0; op.u64_0 = va;
    bundle_ops_.push_back(std::move(op)); return;
  }
  write_root(gfx_, i, &va, 8);
}
void STDMETHODCALLTYPE CommandList::SetGraphicsRootShaderResourceView(UINT i, D3D12_GPU_VIRTUAL_ADDRESS va) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::SetGraphicsRootView; op.u32_0 = i; op.u32_1 = 1; op.u64_0 = va;
    bundle_ops_.push_back(std::move(op)); return;
  }
  write_root(gfx_, i, &va, 8);
}
void STDMETHODCALLTYPE CommandList::SetGraphicsRootUnorderedAccessView(UINT i, D3D12_GPU_VIRTUAL_ADDRESS va) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::SetGraphicsRootView; op.u32_0 = i; op.u32_1 = 2; op.u64_0 = va;
    bundle_ops_.push_back(std::move(op)); return;
  }
  write_root(gfx_, i, &va, 8);
}
void STDMETHODCALLTYPE CommandList::SetGraphicsRootDescriptorTable(UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::SetGraphicsRootTable; op.u32_0 = i; op.u64_0 = h.ptr;
    bundle_ops_.push_back(std::move(op)); return;
  }
  write_root(gfx_, i, &h.ptr, 8);
}
void STDMETHODCALLTYPE CommandList::SetComputeRootConstantBufferView(UINT i, D3D12_GPU_VIRTUAL_ADDRESS va) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::SetComputeRootView; op.u32_0 = i; op.u32_1 = 0; op.u64_0 = va;
    bundle_ops_.push_back(std::move(op)); return;
  }
  write_root(cmp_, i, &va, 8);
}
void STDMETHODCALLTYPE CommandList::SetComputeRootShaderResourceView(UINT i, D3D12_GPU_VIRTUAL_ADDRESS va) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::SetComputeRootView; op.u32_0 = i; op.u32_1 = 1; op.u64_0 = va;
    bundle_ops_.push_back(std::move(op)); return;
  }
  write_root(cmp_, i, &va, 8);
}
void STDMETHODCALLTYPE CommandList::SetComputeRootUnorderedAccessView(UINT i, D3D12_GPU_VIRTUAL_ADDRESS va) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::SetComputeRootView; op.u32_0 = i; op.u32_1 = 2; op.u64_0 = va;
    bundle_ops_.push_back(std::move(op)); return;
  }
  write_root(cmp_, i, &va, 8);
}
void STDMETHODCALLTYPE CommandList::SetComputeRootDescriptorTable(UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::SetComputeRootTable; op.u32_0 = i; op.u64_0 = h.ptr;
    bundle_ops_.push_back(std::move(op)); return;
  }
  write_root(cmp_, i, &h.ptr, 8);
}

void STDMETHODCALLTYPE CommandList::SetDescriptorHeaps(UINT n, ID3D12DescriptorHeap *const *heaps) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::SetDescriptorHeaps; op.u32_0 = std::min<UINT>(n, 2u);
    if (n > 0 && heaps) op.ptr0 = heaps[0];
    if (n > 1 && heaps) op.ptr1 = heaps[1];
    bundle_ops_.push_back(std::move(op));
    return;
  }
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
  if (in_render_pass_) {
    list_error_ = true;
    return;
  }
  if (cur_cs_ && cur_cs_->skipped()) return;
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::Dispatch; op.u32_0 = x; op.u32_1 = y; op.u32_2 = z;
    bundle_ops_.push_back(std::move(op)); return;
  }
  flush_root_args(cmp_, cur_cs_, D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS);
  query_stats_note_dispatch(this, cur_cs_, x, y, z);
  auto *c = emit<d3dmtl_cmd_dispatch>(D3DMTL_CMD_DISPATCH);
  c->x = x;
  c->y = y;
  c->z = z;
  if (peek_enabled()) peek_outputs();
  if (traced_cs_) trace_args(cmp_, "dispatch", traced_cs_);
  trace_uses(cmp_, "dispatch", cur_cs_);
}

void STDMETHODCALLTYPE CommandList::DispatchMesh(UINT x, UINT y, UINT z) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::DispatchMesh; op.u32_0 = x; op.u32_1 = y; op.u32_2 = z;
    bundle_ops_.push_back(std::move(op)); return;
  }
  if (skip_draws_) return;
  trace_uses(gfx_, "dispatch mesh", cur_pso_);
  flush_root_args(gfx_, cur_pso_, D3DMTL_CMD_SET_ROOT_ARGS);
  query_stats_note_dispatch_mesh(this, cur_pso_, x, y, z);
  auto *c = emit<d3dmtl_cmd_dispatch>(D3DMTL_CMD_DISPATCH_MESH);
  c->x = x;
  c->y = y;
  c->z = z;
}

static bool trace_tex_armed() {
  static const char *file = getenv_any("D3D12MTL_TRACE_TEX_ARM");
  if (!file) return true;
  static std::atomic<int64_t> next{0};
  static std::atomic<bool> armed{false};
  int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  if (now >= next.load(std::memory_order_relaxed)) {
    next = now + 500;
    FILE *f = fopen(file, "rb");
    armed = f != nullptr;
    if (f) fclose(f);
  }
  return armed.load(std::memory_order_relaxed);
}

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

bool CommandList::peek_draws() {
  static const bool on = peek_enabled() && getenv_any("D3D12MTL_PEEK_DRAWS");
  return on;
}

void CommandList::peek_outputs() { peek_tables(cmp_, true); }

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

      if (!e[1] || !(dbg_uav(e[1], &u) || ((!compute || traced_cs_ || peek_inputs_) && dbg_srv(e[1], &u)))) continue;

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
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::SetTopology; op.u32_0 = (uint32_t)t;
    bundle_ops_.push_back(std::move(op)); return;
  }
  switch (t) {
  case D3D_PRIMITIVE_TOPOLOGY_POINTLIST: primitive_ = 0; break;
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST: primitive_ = 1; break;
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP: primitive_ = 2; break;
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST: primitive_ = 3; break;
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP: primitive_ = 4; break;
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ: primitive_ = 5; break;
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ: primitive_ = 6; break;
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ: primitive_ = 7; break;
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ: primitive_ = 8; break;
  default:

    if (t >= D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST && t <= D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST) {
      primitive_ = 32u + (uint32_t)(t - D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST + 1);
      break;
    } D3D12MTL_ERR("primitive topology %u not supported", t); break;
  }
}

void STDMETHODCALLTYPE CommandList::RSSetViewports(UINT n, const D3D12_VIEWPORT *v) {
  static_assert(sizeof(D3D12_VIEWPORT) == sizeof(float[6]));
  const UINT cnt = std::min<UINT>(n, D3DMTL_MAX_VIEWPORTS);
  if (cnt > 0 && !v) return;
  if (has_vp_ && cnt == cur_vp_count_ && (cnt == 0 || std::memcmp(cur_vp_, v, cnt * sizeof(float[6])) == 0)) return;
  has_vp_ = true;
  cur_vp_count_ = cnt;
  if (cnt) std::memcpy(cur_vp_, v, cnt * sizeof(float[6]));
  d3dmtl_cmd_set_viewports *c = nullptr;
  if (last_ != SIZE_MAX && reinterpret_cast<d3dmtl_cmd_header *>(&words_buf_[last_])->op == D3DMTL_CMD_SET_VIEWPORTS) {
    c = reinterpret_cast<d3dmtl_cmd_set_viewports *>(&words_buf_[last_]);
    std::memset(c->vp, 0, sizeof(c->vp));
  } else {
    c = emit<d3dmtl_cmd_set_viewports>(D3DMTL_CMD_SET_VIEWPORTS);
  }
  c->count = cnt;
  if (cnt) std::memcpy(c->vp, cur_vp_, cnt * sizeof(float[6]));
}

void STDMETHODCALLTYPE CommandList::RSSetScissorRects(UINT n, const D3D12_RECT *r) {
  static_assert(sizeof(D3D12_RECT) == sizeof(int32_t[4]));
  const UINT cnt = std::min<UINT>(n, D3DMTL_MAX_VIEWPORTS);
  if (cnt > 0 && !r) return;
  if (has_sc_ && cnt == cur_sc_count_ && (cnt == 0 || std::memcmp(cur_sc_, r, cnt * sizeof(int32_t[4])) == 0)) return;
  has_sc_ = true;
  cur_sc_count_ = cnt;
  if (cnt) std::memcpy(cur_sc_, r, cnt * sizeof(int32_t[4]));
  d3dmtl_cmd_set_scissors *c = nullptr;
  if (last_ != SIZE_MAX && reinterpret_cast<d3dmtl_cmd_header *>(&words_buf_[last_])->op == D3DMTL_CMD_SET_SCISSORS) {
    c = reinterpret_cast<d3dmtl_cmd_set_scissors *>(&words_buf_[last_]);
    std::memset(c->rect, 0, sizeof(c->rect));
  } else {
    c = emit<d3dmtl_cmd_set_scissors>(D3DMTL_CMD_SET_SCISSORS);
  }
  c->count = cnt;
  if (cnt) std::memcpy(c->rect, cur_sc_, cnt * sizeof(int32_t[4]));
}

void STDMETHODCALLTYPE CommandList::OMSetRenderTargets(UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE *rtvs, BOOL single_range,
                                                       const D3D12_CPU_DESCRIPTOR_HANDLE *dsv) {
  if (in_render_pass_) {
    list_error_ = true;
    return;
  }

  auto *c = emit<d3dmtl_cmd_set_render_targets>(D3DMTL_CMD_SET_RENDER_TARGETS);
  c->num_rts = std::min<UINT>(n, D3DMTL_MAX_RTS);
  targets_known_ = true;
  num_bound_targets_ = 0;
  for (UINT i = 0; i < c->num_rts; i++) {
    SIZE_T ptr = single_range ? rtvs[0].ptr + i * sizeof(RtvDescriptor) : rtvs[i].ptr;
    auto *d = reinterpret_cast<const RtvDescriptor *>(ptr);
    if (!d) continue;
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
    c->dsv = {d->texture, d->level, d->slice, d->layers, d->dsv_flags};
    c->dsv_has_stencil = has_stencil(d->mtl_format);
    if (d->resource)
      bound_targets_[num_bound_targets_++] = {d->resource, (uint16_t)d->level, (uint16_t)d->slice,
                                              (uint16_t)std::max<uint32_t>(1, d->layers)};
  }
}

void STDMETHODCALLTYPE CommandList::IASetIndexBuffer(const D3D12_INDEX_BUFFER_VIEW *v) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::SetIndexBuffer;
    if (v) { op.u32_0 = 1; op.u64_0 = v->BufferLocation; op.u32_1 = v->SizeInBytes; op.u32_2 = (uint32_t)v->Format; }
    bundle_ops_.push_back(std::move(op)); return;
  }
  auto *c = emit<d3dmtl_cmd_set_index_buffer>(D3DMTL_CMD_SET_INDEX_BUFFER);
  if (!v) return;
  c->va = v->BufferLocation;
  c->size = v->SizeInBytes;
  c->index_type = v->Format == DXGI_FORMAT_R32_UINT ? 1 : 0;
}

void STDMETHODCALLTYPE CommandList::IASetVertexBuffers(UINT start, UINT n, const D3D12_VERTEX_BUFFER_VIEW *views) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    if (!n || !views) return;
    BundleOp op; op.kind = BundleOpKind::SetVertexBuffers; op.u32_0 = start; op.u32_1 = n;
    op.bytes.assign((const uint8_t *)views, (const uint8_t *)(views + n));
    bundle_ops_.push_back(std::move(op)); return;
  }
  if (!n || !views || start >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT ||
      n > D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - start)
    return;
  auto *c = emit_sized<d3dmtl_cmd_set_vertex_buffers>(
      D3DMTL_CMD_SET_VERTEX_BUFFERS, offsetof(d3dmtl_cmd_set_vertex_buffers, vb) + n * sizeof(d3dmtl_vertex_buffer));
  c->start = start;
  c->count = n;
  for (UINT i = 0; i < n; i++)
    c->vb[i] = {views[i].BufferLocation, views[i].SizeInBytes, views[i].StrideInBytes};
}

void STDMETHODCALLTYPE CommandList::AtomicCopyBufferUINT(ID3D12Resource *dst, UINT64 dst_off, ID3D12Resource *src,
                                                         UINT64 src_off, UINT, ID3D12Resource *const *,
                                                         const D3D12_SUBRESOURCE_RANGE_UINT64 *) {
  auto *b = emit<d3dmtl_cmd_barrier>(D3DMTL_CMD_BARRIER);
  b->after_stages = kStageBlit;
  b->before_stages = kStageBlit;
  b->visibility = kVisibilityDevice;
  CopyBufferRegion(dst, dst_off, src, src_off, sizeof(UINT));
}

void STDMETHODCALLTYPE CommandList::AtomicCopyBufferUINT64(ID3D12Resource *dst, UINT64 dst_off, ID3D12Resource *src,
                                                           UINT64 src_off, UINT, ID3D12Resource *const *,
                                                           const D3D12_SUBRESOURCE_RANGE_UINT64 *) {
  auto *b = emit<d3dmtl_cmd_barrier>(D3DMTL_CMD_BARRIER);
  b->after_stages = kStageBlit;
  b->before_stages = kStageBlit;
  b->visibility = kVisibilityDevice;
  CopyBufferRegion(dst, dst_off, src, src_off, sizeof(UINT64));
}

void STDMETHODCALLTYPE CommandList::SOSetTargets(UINT start, UINT n, const D3D12_STREAM_OUTPUT_BUFFER_VIEW *views) {
  query_stats_so_targets(this, start, n, views);
  auto *c = emit<d3dmtl_cmd_set_so_targets>(D3DMTL_CMD_SET_SO_TARGETS);
  c->start = start;
  const UINT rem = start < D3DMTL_MAX_SO_SLOTS ? (D3DMTL_MAX_SO_SLOTS - start) : 0u;
  c->count = views ? std::min<UINT>(n, rem) : rem;
  for (UINT i = 0; i < c->count; i++)
    if (views) c->targets[i] = {views[i].BufferLocation, views[i].SizeInBytes, views[i].BufferFilledSizeLocation};
}

void STDMETHODCALLTYPE CommandList::DrawIndexedInstanced(UINT indices, UINT instances, UINT start_index, INT base_vertex,
                                                         UINT start_instance) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::DrawIndexedInstanced;
    op.u32_0 = indices; op.u32_1 = instances; op.u32_2 = start_index; op.i32_0 = base_vertex; op.u32_3 = start_instance;
    bundle_ops_.push_back(std::move(op)); return;
  }
  if (skip_draws_) return;
  if (traced_pso_) trace_draw();
  trace_uses(gfx_, "draw", cur_pso_);
  flush_root_args(gfx_, cur_pso_, D3DMTL_CMD_SET_ROOT_ARGS);
  query_stats_note_draw(this, cur_pso_, primitive_, indices, instances);
  auto *c = emit<d3dmtl_cmd_draw_indexed>(D3DMTL_CMD_DRAW_INDEXED);
  c->primitive = primitive_;
  c->index_count = indices;
  c->instance_count = instances;
  c->start_index = start_index;
  c->base_vertex = base_vertex;
  c->start_instance = start_instance;
  if (peek_draws()) peek_tables(gfx_);
}

void STDMETHODCALLTYPE CommandList::OMSetBlendFactor(const FLOAT f[4]) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::SetBlendFactor; op.u32_0 = f ? 1u : 0u;
    if (f) for (int i = 0; i < 4; i++) op.f32[i] = f[i];
    bundle_ops_.push_back(std::move(op)); return;
  }
  auto *c = emit<d3dmtl_cmd_set_blend_factor>(D3DMTL_CMD_SET_BLEND_FACTOR);
  for (int i = 0; i < 4; i++) c->rgba[i] = f ? f[i] : 1.0f;
}

void STDMETHODCALLTYPE CommandList::OMSetStencilRef(UINT ref) {
  const uint32_t masked = ref & 0xffu;
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::SetStencilRef; op.u32_0 = masked;
    bundle_ops_.push_back(std::move(op)); return;
  }
  emit<d3dmtl_cmd_set_stencil_ref>(D3DMTL_CMD_SET_STENCIL_REF)->ref = masked;
}

void STDMETHODCALLTYPE CommandList::ClearDepthStencilView(D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS flags,
                                                          FLOAT depth, UINT8 stencil, UINT nrects, const D3D12_RECT *rects) {
  if (in_render_pass_) {
    list_error_ = true;
    return;
  }
  auto *d = reinterpret_cast<const RtvDescriptor *>(dsv.ptr);
  if (!d->texture) return;
  if (!rects) nrects = 0;
  auto *c = emit<d3dmtl_cmd_clear_dsv>(D3DMTL_CMD_CLEAR_DSV, sizeof(D3D12_RECT) * nrects);
  if (nrects) memcpy(c + 1, rects, sizeof(D3D12_RECT) * nrects);
  c->dsv = {d->texture, d->level, d->slice, d->layers, 0};
  c->flags = ((flags & D3D12_CLEAR_FLAG_DEPTH) ? D3DMTL_CLEAR_DEPTH : 0) | ((flags & D3D12_CLEAR_FLAG_STENCIL) ? D3DMTL_CLEAR_STENCIL : 0);
  c->depth = !(depth >= 0.0f) ? 0.0f : (depth > 1.0f ? 1.0f : depth);
  c->stencil = stencil;
  c->has_stencil = has_stencil(d->mtl_format);
  c->num_rects = nrects;
  c->pad = 0;
  note_cleared_tex(d->resource ? d->resource : d->texture);
}

void STDMETHODCALLTYPE CommandList::SetPredication(ID3D12Resource *pBuffer, UINT64 offset, D3D12_PREDICATION_OP op) {
  query_stats_set_predication(this, static_cast<Resource *>(pBuffer), offset, op);
  auto *c = emit<d3dmtl_cmd_set_predication>(D3DMTL_CMD_SET_PREDICATION);
  c->va = pBuffer ? pBuffer->GetGPUVirtualAddress() + offset : 0;
  c->op = (op == D3D12_PREDICATION_OP_NOT_EQUAL_ZERO) ? 1u : 0u;
  c->enabled = pBuffer ? 1u : 0u;
}

void STDMETHODCALLTYPE CommandList::RSSetShadingRate(D3D12_SHADING_RATE base, const D3D12_SHADING_RATE_COMBINER *combiners) {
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
  c->combiner0 = combiners ? static_cast<uint8_t>(combiners[0]) : 0u;
  c->combiner1 = combiners ? static_cast<uint8_t>(combiners[1]) : 0u;
  c->base_rate = static_cast<uint32_t>(base);
}

void STDMETHODCALLTYPE CommandList::RSSetShadingRateImage(ID3D12Resource *img) {
  hold(img);
  auto *c = emit<d3dmtl_cmd_set_shading_rate_image>(D3DMTL_CMD_SET_SHADING_RATE_IMAGE);
  if (img) {
    auto *r = static_cast<Resource *>(img);
    c->texture = r->handle();
    c->width = static_cast<uint32_t>(r->desc().Width);
    c->height = r->desc().Height;
  } else {
    c->texture = 0;
    c->width = 0;
    c->height = 0;
  }
}

void STDMETHODCALLTYPE CommandList::WriteBufferImmediate(UINT n, const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *params,
                                                         const D3D12_WRITEBUFFERIMMEDIATE_MODE *modes) {
  if (!n || !params) return;
  if (modes) {
    for (UINT i = 0; i < n; i++) {
      if ((uint32_t)modes[i] > D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT) {
        list_error_ = true;
        list_hr_ = E_INVALIDARG;
        return;
      }
    }
  }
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
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::BeginQuery; op.ptr0 = heap; op.u32_0 = (uint32_t)type; op.u32_1 = index;
    bundle_ops_.push_back(std::move(op)); return;
  }
  auto *q = static_cast<QueryHeap *>(heap);
  if (!q || index >= q->desc().Count) return;
  if (type >= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 && type <= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3) {
    if (q->has_visibility() && q->is_so_stats()) {
      Resource *chunk = q->visibility_chunk(index);
      if (chunk) {
        auto *c = emit<d3dmtl_cmd_query>(D3DMTL_CMD_QUERY);
        c->buffer = chunk->handle();
        c->offset = (uint64_t)(index % QueryHeap::kVisChunkQueries) * 16;
        c->begin = 1;
        c->pad = D3DMTL_QUERY_KIND_SO_STAT0 + (uint32_t)(type - D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0);
      }
      return;
    }
    query_stats_begin(this, q, type, index);
    return;
  }
  if (type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS || type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1) {
    if (q->has_visibility() && q->is_pstat()) {
      Resource *chunk = q->visibility_chunk(index);
      if (chunk) {
        const uint64_t st = type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1 ? sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1)
                                                                          : sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
        auto *c = emit<d3dmtl_cmd_query>(D3DMTL_CMD_QUERY);
        c->buffer = chunk->handle();
        c->offset = (uint64_t)(index % QueryHeap::kVisChunkQueries) * st;
        c->begin = 1;
        c->pad = type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1 ? D3DMTL_QUERY_KIND_PSTAT1 : D3DMTL_QUERY_KIND_PSTAT;
      }
      return;
    }
    query_stats_begin(this, q, type, index);
    return;
  }
  if (!q->has_visibility()) return;
  if (type != D3D12_QUERY_TYPE_OCCLUSION && type != D3D12_QUERY_TYPE_BINARY_OCCLUSION) return;
  Resource *chunk = q->visibility_chunk(index);
  if (!chunk) return;
  auto *c = emit<d3dmtl_cmd_query>(D3DMTL_CMD_QUERY);
  c->buffer = chunk->handle();
  c->offset = (uint64_t)(index % QueryHeap::kVisChunkQueries) * 8;
  c->begin = 1;
  c->pad = (type == D3D12_QUERY_TYPE_BINARY_OCCLUSION) ? D3DMTL_QUERY_KIND_BINARY_OCCLUSION : D3DMTL_QUERY_KIND_OCCLUSION;
}

void STDMETHODCALLTYPE CommandList::EndQuery(ID3D12QueryHeap *heap, D3D12_QUERY_TYPE type, UINT index) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::EndQuery; op.ptr0 = heap; op.u32_0 = (uint32_t)type; op.u32_1 = index;
    bundle_ops_.push_back(std::move(op)); return;
  }
  auto *q = static_cast<QueryHeap *>(heap);
  if (!q || index >= q->desc().Count) return;
  if (type >= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 && type <= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3) {
    if (q->has_visibility() && q->is_so_stats()) {
      Resource *chunk = q->visibility_chunk(index);
      if (chunk) {
        auto *c = emit<d3dmtl_cmd_query>(D3DMTL_CMD_QUERY);
        c->buffer = chunk->handle();
        c->offset = (uint64_t)(index % QueryHeap::kVisChunkQueries) * 16;
        c->begin = 0;
        c->pad = D3DMTL_QUERY_KIND_SO_STAT0 + (uint32_t)(type - D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0);
      }
      return;
    }
    query_stats_end(this, q, type, index);
    return;
  }
  if (type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS || type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1) {
    if (q->has_visibility() && q->is_pstat()) {
      Resource *chunk = q->visibility_chunk(index);
      if (chunk) {
        const uint64_t st = type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1 ? sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1)
                                                                          : sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
        auto *c = emit<d3dmtl_cmd_query>(D3DMTL_CMD_QUERY);
        c->buffer = chunk->handle();
        c->offset = (uint64_t)(index % QueryHeap::kVisChunkQueries) * st;
        c->begin = 0;
        c->pad = type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1 ? D3DMTL_QUERY_KIND_PSTAT1 : D3DMTL_QUERY_KIND_PSTAT;
      }
      return;
    }
    query_stats_end(this, q, type, index);
    return;
  }
  if (!q->has_visibility()) return;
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
  c->pad = (type == D3D12_QUERY_TYPE_BINARY_OCCLUSION) ? D3DMTL_QUERY_KIND_BINARY_OCCLUSION : D3DMTL_QUERY_KIND_OCCLUSION;
}

void STDMETHODCALLTYPE CommandList::ResolveQueryData(ID3D12QueryHeap *heap, D3D12_QUERY_TYPE type, UINT start, UINT n,
                                                     ID3D12Resource *dst, UINT64 offset) {
  if (in_render_pass_ || type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    list_error_ = true;
    list_hr_ = E_INVALIDARG;
    return;
  }
  if (!heap || !dst) {
    list_error_ = true;
    list_hr_ = E_INVALIDARG;
    return;
  }
  auto *dres_chk = static_cast<Resource *>(dst);
  if (!dres_chk->is_buffer() || (offset & 7ull) != 0) {
    list_error_ = true;
    list_hr_ = E_INVALIDARG;
    return;
  }
  auto *qh = static_cast<QueryHeap *>(heap);
  const D3D12_QUERY_HEAP_TYPE ht = qh->desc().Type;
  UINT64 elem_bytes = 0;
  bool compat = false;
  if (ht == D3D12_QUERY_HEAP_TYPE_OCCLUSION &&
      (type == D3D12_QUERY_TYPE_OCCLUSION || type == D3D12_QUERY_TYPE_BINARY_OCCLUSION)) {
    elem_bytes = sizeof(UINT64);
    compat = (type_ == D3D12_COMMAND_LIST_TYPE_DIRECT);
  } else if (ht == D3D12_QUERY_HEAP_TYPE_TIMESTAMP && type == D3D12_QUERY_TYPE_TIMESTAMP) {
    elem_bytes = sizeof(UINT64);
    compat = (type_ == D3D12_COMMAND_LIST_TYPE_DIRECT || type_ == D3D12_COMMAND_LIST_TYPE_COMPUTE);
  } else if (ht == D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP && type == D3D12_QUERY_TYPE_TIMESTAMP) {
    elem_bytes = sizeof(UINT64);
    compat = (type_ == D3D12_COMMAND_LIST_TYPE_COPY);
  } else if (ht == D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS && type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS) {
    elem_bytes = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
    compat = (type_ == D3D12_COMMAND_LIST_TYPE_DIRECT);
  } else if (ht == D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1 && type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1) {
    elem_bytes = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1);
    compat = (type_ == D3D12_COMMAND_LIST_TYPE_DIRECT);
  } else if (ht == D3D12_QUERY_HEAP_TYPE_SO_STATISTICS &&
             type >= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 && type <= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3) {
    elem_bytes = sizeof(D3D12_QUERY_DATA_SO_STATISTICS);
    compat = (type_ == D3D12_COMMAND_LIST_TYPE_DIRECT);
  }
  const UINT64 qcount = qh->desc().Count;
  const UINT64 buf_bytes = dres_chk->desc().Width;
  if (!compat || (UINT64)start > qcount || (UINT64)n > qcount - (UINT64)start || offset > buf_bytes ||
      (n > 0 && (UINT64)n > (buf_bytes - offset) / elem_bytes)) {
    list_error_ = true;
    list_hr_ = E_INVALIDARG;
    return;
  }
  if (!n) return;
  hold(dst);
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
  if (qh->has_visibility() && qh->is_so_stats() &&
      type >= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 && type <= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3 &&
      start < qh->desc().Count) {
    UINT rem = std::min<UINT>(n, qh->desc().Count - start);
    UINT cur = start;
    UINT64 cur_dst = offset;
    while (rem > 0) {
      Resource *chunk = qh->visibility_chunk(cur);
      if (!chunk) break;
      const UINT lo = cur % QueryHeap::kVisChunkQueries;
      const UINT take = std::min<UINT>(rem, QueryHeap::kVisChunkQueries - lo);
      auto *cp = emit<d3dmtl_cmd_copy_buffer>(D3DMTL_CMD_COPY_BUFFER);
      cp->dst = static_cast<Resource *>(dst)->handle();
      cp->dst_offset = cur_dst;
      cp->src = chunk->handle();
      cp->src_offset = (uint64_t)lo * 16;
      cp->size = (uint64_t)take * 16;
      cur += take;
      cur_dst += (uint64_t)take * 16;
      rem -= take;
    }
    return;
  }
  if (qh->has_visibility() && qh->is_pstat() &&
      (type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS || type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1) &&
      start < qh->desc().Count) {
    const UINT64 st = type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1 ? sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1)
                                                                    : sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
    UINT rem = std::min<UINT>(n, qh->desc().Count - start);
    UINT cur = start;
    UINT64 cur_dst = offset;
    while (rem > 0) {
      Resource *chunk = qh->visibility_chunk(cur);
      if (!chunk) break;
      const UINT lo = cur % QueryHeap::kVisChunkQueries;
      const UINT take = std::min<UINT>(rem, QueryHeap::kVisChunkQueries - lo);
      auto *cp = emit<d3dmtl_cmd_copy_buffer>(D3DMTL_CMD_COPY_BUFFER);
      cp->dst = static_cast<Resource *>(dst)->handle();
      cp->dst_offset = cur_dst;
      cp->src = chunk->handle();
      cp->src_offset = (uint64_t)lo * st;
      cp->size = (uint64_t)take * st;
      cur += take;
      cur_dst += (uint64_t)take * st;
      rem -= take;
    }
    return;
  }
  if (type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS || type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1 ||
      (type >= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 && type <= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3)) {
    d3dmtl_handle sbuf = 0;
    uint64_t soff = 0, sbytes = 0;
    if (query_stats_resolve(this, qh, type, start, n, &sbuf, &soff, &sbytes)) {
      auto *cp = emit<d3dmtl_cmd_copy_buffer>(D3DMTL_CMD_COPY_BUFFER);
      cp->dst = static_cast<Resource *>(dst)->handle();
      cp->dst_offset = offset;
      cp->src = sbuf;
      cp->src_offset = soff;
      cp->size = sbytes;
      return;
    }
    const size_t stride = type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS ? sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS)
                        : type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1 ? sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1)
                        : sizeof(D3D12_QUERY_DATA_SO_STATISTICS);
    const size_t words = stride / sizeof(UINT64);
    auto *dres = static_cast<Resource *>(dst);
    for (UINT i = 0; i < n && start + i < qh->desc().Count; i++) {
      UINT64 buf[16] = {};
      if (type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS || type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1) {
        D3D12_QUERY_DATA_PIPELINE_STATISTICS1 st = {};
        query_stats_read_pipeline(qh, start + i, &st);
        memcpy(buf, &st, stride);
      } else {
        D3D12_QUERY_DATA_SO_STATISTICS st = {};
        query_stats_read_so(qh, start + i, (UINT)(type - D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0), &st);
        memcpy(buf, &st, stride);
      }
      for (size_t w = 0; w < words; w++) {
        auto *f = emit<d3dmtl_cmd_fill_u64>(D3DMTL_CMD_FILL_U64);
        f->dst = dres->handle();
        f->dst_offset = offset + (UINT64)i * stride + (UINT64)w * 8;
        f->count = 1;
        f->stride = 8;
        f->value = buf[w];
      }
    }
    return;
  }
  auto *c = emit<d3dmtl_cmd_fill_u64>(D3DMTL_CMD_FILL_U64);
  c->dst = static_cast<Resource *>(dst)->handle();
  c->dst_offset = offset;
  c->count = n;
  switch (type) {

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
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::ExecuteIndirect; op.ptr0 = sig; op.u32_0 = max_count;
    op.ptr1 = args; op.u64_0 = args_offset; op.ptr2 = count; op.u64_1 = count_offset;
    bundle_ops_.push_back(std::move(op)); return;
  }
  if (!sig) return;
  auto *s = static_cast<CommandSignature *>(sig);
  bool dispatch = s->kind == D3DMTL_EI_DISPATCH || s->kind == D3DMTL_EI_DISPATCH_RAYS;
  if (dispatch && in_render_pass_) {
    list_error_ = true;
    return;
  }
  auto invalidate_ei_bindings = [&]() {
    RootState &st = dispatch ? cmp_ : gfx_;
    if (s->num_patches > 0 && st.sig) {
      if (s->root() && st.sig != s->root()) {
        const RootRemapPlan *plan = s->root()->remap_to(st.sig);
        for (uint32_t k = 0; k < s->num_patches; k++) {
          for (const auto &rop : plan->ops) {
            if (rop.size > 0 && s->patches[k].dst_offset >= rop.src_off &&
                s->patches[k].dst_offset + s->patches[k].size <= rop.src_off + rop.size) {
              uint32_t doff = rop.dst_off + (s->patches[k].dst_offset - rop.src_off);
              if (doff + s->patches[k].size <= st.bytes.size())
                memset(st.bytes.data() + doff, 0, s->patches[k].size);
              break;
            }
          }
        }
      } else {
        for (uint32_t k = 0; k < s->num_patches; k++) {
          if (s->patches[k].dst_offset + s->patches[k].size <= st.bytes.size())
            memset(st.bytes.data() + s->patches[k].dst_offset, 0, s->patches[k].size);
        }
      }
      st.dirty = true;
      st.flushed_target = nullptr;
    }
    if (!dispatch) {
      if (s->has_ib_arg) IASetIndexBuffer(nullptr);
      if (s->num_vb_args > 0) {
        D3D12_VERTEX_BUFFER_VIEW z = {};
        for (uint32_t v = 0; v < s->num_vb_args; v++) IASetVertexBuffers(s->vb_slots[v], 1, &z);
      }
    }
  };
  if (!args || !max_count) {
    invalidate_ei_bindings();
    return;
  }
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
  invalidate_ei_bindings();
}

void STDMETHODCALLTYPE CommandList::DrawInstanced(UINT vertices, UINT instances, UINT start_vertex, UINT start_instance) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op; op.kind = BundleOpKind::DrawInstanced;
    op.u32_0 = vertices; op.u32_1 = instances; op.u32_2 = start_vertex; op.u32_3 = start_instance;
    bundle_ops_.push_back(std::move(op)); return;
  }
  if (skip_draws_) return;
  if (traced_pso_) trace_draw();
  trace_uses(gfx_, "draw", cur_pso_);
  flush_root_args(gfx_, cur_pso_, D3DMTL_CMD_SET_ROOT_ARGS);
  query_stats_note_draw(this, cur_pso_, primitive_, vertices, instances);
  auto *c = emit<d3dmtl_cmd_draw>(D3DMTL_CMD_DRAW);
  c->primitive = primitive_;
  c->vertex_count = vertices;
  c->instance_count = instances;
  c->start_vertex = start_vertex;
  c->start_instance = start_instance;
  if (peek_draws()) peek_tables(gfx_);
}

HRESULT STDMETHODCALLTYPE CommandList::Close() {
  if (closed_) return E_FAIL;
  closed_ = true;
  CommandAllocator *a = alloc_;
  alloc_ = nullptr;
  if (a) a->release(this);
  const uint64_t rec_bytes = (uint64_t)words_len_ * sizeof(uint32_t);
  if (!in_render_pass_ && !list_error_ && a && words_len_ > 0 && !a->ensure_arena(rec_bytes)) {
    list_error_ = true;
    list_hr_ = E_OUTOFMEMORY;
  }
  if (in_render_pass_ || list_error_) {
    in_render_pass_ = false;
    words_len_ = 0;
    if (!list_error_) {
      list_error_ = true;
      list_hr_ = E_FAIL;
    }
    return list_hr_ != S_OK ? list_hr_ : E_FAIL;
  }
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
  if (in_render_pass_) {
    list_error_ = true;
    return;
  }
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
  note_cleared_tex(d->resource ? d->resource : d->texture);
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

      if (b[i].Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) continue;

      constexpr D3D12_RESOURCE_STATES kReadOnly =
          D3D12_RESOURCE_STATE_GENERIC_READ | D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
      const D3D12_RESOURCE_STATES sb = b[i].Transition.StateBefore, sa = b[i].Transition.StateAfter;
      if (sb == sa) continue;
      if (sb && sa && !(sb & ~kReadOnly) && !(sa & ~kReadOnly)) continue;
      const uint64_t sa_st = stages_for(sa);
      after |= stages_for(sb);
      before |= sa_st;
      vis |= kVisibilityDevice;

      constexpr D3D12_RESOURCE_STATES kVsInputStates =
          D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER |
          D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_STREAM_OUT |
          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
      if (sa == D3D12_RESOURCE_STATE_COMMON || (sa & kVsInputStates)) flags |= D3DMTL_BARRIER_VS_TRANS;
      const bool is_bound = bound(b[i].Transition.pResource, b[i].Transition.Subresource);
      if (is_bound) flags |= D3DMTL_BARRIER_PASS;
      if (!b[i].Transition.pResource ||
          static_cast<Resource *>(b[i].Transition.pResource)->desc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        flags |= D3DMTL_BARRIER_BUFFER;
      const d3dmtl_handle rh = b[i].Transition.pResource ? static_cast<Resource *>(b[i].Transition.pResource)->handle() : 0;
      if (b[i].Transition.pResource && static_cast<Resource *>(b[i].Transition.pResource)->has_bc_cast_view() &&
          ((sb | sa) & D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
        flags |= D3DMTL_BARRIER_BC_UAV;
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
      if (b[i].UAV.pResource && static_cast<Resource *>(b[i].UAV.pResource)->has_bc_cast_view())
        flags |= D3DMTL_BARRIER_BC_UAV;
      all_end_rt = all_begin_rt = false;
      break;
    case D3D12_RESOURCE_BARRIER_TYPE_ALIASING:
      after |= kStageAll;
      before |= kStageAll;
      vis |= kVisibilityDevice | kVisibilityResourceAlias;
      flags |= D3DMTL_BARRIER_PASS | D3DMTL_BARRIER_VS_TRANS | D3DMTL_BARRIER_BUFFER;
      if (!b[i].Aliasing.pResourceBefore && !b[i].Aliasing.pResourceAfter)
        flags |= D3DMTL_BARRIER_UNNAMED_ALIAS;
      if ((b[i].Aliasing.pResourceBefore && static_cast<Resource *>(b[i].Aliasing.pResourceBefore)->has_bc_cast_view()) ||
          (b[i].Aliasing.pResourceAfter && static_cast<Resource *>(b[i].Aliasing.pResourceAfter)->has_bc_cast_view()))
        flags |= D3DMTL_BARRIER_BC_UAV;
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

  if (last_ != SIZE_MAX) {
    auto *prev = reinterpret_cast<d3dmtl_cmd_barrier *>(&words_buf_[last_]);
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
  bool any_barrier = false;
  struct PendingDiscard { d3dmtl_handle tex; uint32_t pad; };
  PendingDiscard bar_discards[16];
  uint32_t num_bar_discards = 0;
  for (UINT32 i = 0; i < groups; i++) {
    for (UINT32 j = 0; j < g[i].NumBarriers; j++) {
      switch (g[i].Type) {
      case D3D12_BARRIER_TYPE_GLOBAL: {
        const auto &b = g[i].pGlobalBarriers[j];
        const bool alias_no_access =
            b.AccessBefore == D3D12_BARRIER_ACCESS_NO_ACCESS || b.AccessAfter == D3D12_BARRIER_ACCESS_NO_ACCESS;
        const uint64_t bst = sync_stages(b.SyncAfter);
        after |= sync_stages(b.SyncBefore);
        before |= bst;
        vis |= kVisibilityDevice | (alias_no_access ? kVisibilityResourceAlias : 0u);
        flags |= D3DMTL_BARRIER_PASS | D3DMTL_BARRIER_BUFFER;
        if (num_cleared_tex_ || cleared_tex_overflow_) flags |= D3DMTL_BARRIER_CLEARED_TEX;
        if (bst & (kStageVertex | kStageObject | kStageMesh)) flags |= D3DMTL_BARRIER_VS_TRANS;
        any_barrier = true;
        break;
      }
      case D3D12_BARRIER_TYPE_TEXTURE: {
        const auto &b = g[i].pTextureBarriers[j];
        const bool discard = (b.Flags & D3D12_TEXTURE_BARRIER_FLAG_DISCARD) != 0;
        const bool alias_no_access =
            b.AccessBefore == D3D12_BARRIER_ACCESS_NO_ACCESS || b.AccessAfter == D3D12_BARRIER_ACCESS_NO_ACCESS;
        const bool layout_undef = b.LayoutBefore == D3D12_BARRIER_LAYOUT_UNDEFINED;
        auto *res = b.pResource ? static_cast<Resource *>(b.pResource) : nullptr;
        const bool is_aliased = !res || !res->is_committed();
        if (b.SyncBefore != D3D12_BARRIER_SYNC_NONE && !access_writes(b.AccessBefore) && !access_writes(b.AccessAfter) &&
            !discard && !alias_no_access)
          break;
        const uint64_t ast = (b.SyncBefore == D3D12_BARRIER_SYNC_NONE)
                                 ? ((is_aliased && alias_no_access) ? kStageAll : 0ull)
                                 : sync_stages(b.SyncBefore);
        const uint64_t bst = (b.SyncAfter == D3D12_BARRIER_SYNC_NONE)
                                 ? ((is_aliased && alias_no_access) ? kStageAll : 0ull)
                                 : sync_stages(b.SyncAfter);
        after |= ast;
        before |= bst;
        vis |= kVisibilityDevice | ((is_aliased && (alias_no_access || discard || layout_undef)) ? kVisibilityResourceAlias : 0u);
        if ((bst & (kStageVertex | kStageObject | kStageMesh)) &&
            (b.AccessAfter == D3D12_BARRIER_ACCESS_COMMON || (b.AccessAfter & D3D12_BARRIER_ACCESS_SHADER_RESOURCE) ||
             (is_aliased && alias_no_access)))
          flags |= D3DMTL_BARRIER_VS_TRANS;
        const d3dmtl_handle rh = res ? res->handle() : 0;
        if (res && res->has_bc_cast_view() &&
            ((b.AccessBefore | b.AccessAfter) & D3D12_BARRIER_ACCESS_UNORDERED_ACCESS))
          flags |= D3DMTL_BARRIER_BC_UAV;
        if (is_cleared_tex(rh)) flags |= D3DMTL_BARRIER_CLEARED_TEX;
        if ((is_aliased && (discard || alias_no_access)) || bound(b.pResource, b.Subresources)) flags |= D3DMTL_BARRIER_PASS;
        if (res && rh && !res->is_buffer() && num_bar_discards < 16u &&
            (discard || (layout_undef && (b.AccessAfter & (D3D12_BARRIER_ACCESS_RENDER_TARGET | D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE))))) {
          if (b.Subresources.NumMipLevels == 0 && b.Subresources.IndexOrFirstMipLevel == 0xffffffffu) {
            bar_discards[num_bar_discards++] = {rh, 0u};
          } else if (b.Subresources.NumMipLevels == 0) {
            uint32_t lvl = 0, sl = 0, pl = 0;
            res->subresource(b.Subresources.IndexOrFirstMipLevel, &lvl, &sl, &pl);
            bar_discards[num_bar_discards++] = {rh, (1u << 31) | ((sl & 0x7fffu) << 8) | (lvl & 0xffu)};
          }
        }
        any_barrier = true;
        break;
      }
      case D3D12_BARRIER_TYPE_BUFFER: {
        const auto &b = g[i].pBufferBarriers[j];
        const bool alias_no_access =
            b.AccessBefore == D3D12_BARRIER_ACCESS_NO_ACCESS || b.AccessAfter == D3D12_BARRIER_ACCESS_NO_ACCESS;
        auto *res = b.pResource ? static_cast<Resource *>(b.pResource) : nullptr;
        const bool is_aliased = !res || !res->is_committed();
        if (b.SyncBefore != D3D12_BARRIER_SYNC_NONE && !access_writes(b.AccessBefore) && !access_writes(b.AccessAfter) &&
            !alias_no_access)
          break;
        const uint64_t ast = (b.SyncBefore == D3D12_BARRIER_SYNC_NONE)
                                 ? ((is_aliased && alias_no_access) ? kStageAll : 0ull)
                                 : sync_stages(b.SyncBefore);
        const uint64_t bst = (b.SyncAfter == D3D12_BARRIER_SYNC_NONE)
                                 ? ((is_aliased && alias_no_access) ? kStageAll : 0ull)
                                 : sync_stages(b.SyncAfter);
        after |= ast;
        before |= bst;
        vis |= kVisibilityDevice | ((is_aliased && alias_no_access) ? kVisibilityResourceAlias : 0u);
        flags |= D3DMTL_BARRIER_BUFFER;
        if (is_aliased && alias_no_access) flags |= D3DMTL_BARRIER_PASS;
        constexpr D3D12_BARRIER_ACCESS kVsBufAccess =
            D3D12_BARRIER_ACCESS_VERTEX_BUFFER | D3D12_BARRIER_ACCESS_CONSTANT_BUFFER |
            D3D12_BARRIER_ACCESS_INDEX_BUFFER | D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT |
            D3D12_BARRIER_ACCESS_STREAM_OUTPUT | D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
        if ((bst & (kStageVertex | kStageObject | kStageMesh)) &&
            (b.AccessAfter == D3D12_BARRIER_ACCESS_COMMON || (b.AccessAfter & kVsBufAccess) ||
             (is_aliased && alias_no_access)))
          flags |= D3DMTL_BARRIER_VS_TRANS;
        any_barrier = true;
        break;
      }
      }
    }
  }
  if (!any_barrier) return;
  if (!after) after = kStageAll;
  if (!before) before = kStageAll;
  bool coalesced = false;
  if (last_ != SIZE_MAX) {
    auto *prev = reinterpret_cast<d3dmtl_cmd_barrier *>(&words_buf_[last_]);
    if (prev->h.op == D3DMTL_CMD_BARRIER) {
      prev->after_stages |= after;
      prev->before_stages |= before;
      prev->visibility |= vis;
      prev->flags = (prev->flags & ~(D3DMTL_BARRIER_END_RT_ONLY | D3DMTL_BARRIER_BEGIN_RT_ONLY)) | flags;
      prev->rt_hash = 0;
      coalesced = true;
    }
  }
  if (!coalesced) {
    auto *c = emit<d3dmtl_cmd_barrier>(D3DMTL_CMD_BARRIER);
    c->after_stages = after;
    c->before_stages = before;
    c->visibility = vis;
    c->flags = flags;
    c->rt_hash = 0;
  }
  for (uint32_t k = 0; k < num_bar_discards; k++) {
    auto *d = emit<d3dmtl_cmd_discard>(D3DMTL_CMD_DISCARD);
    d->texture = bar_discards[k].tex;
    d->pad = bar_discards[k].pad;
  }
}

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
  if (in_render_pass_) { list_error_ = true; return; }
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
  c->scratch_size = 0;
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
  if (in_render_pass_) { list_error_ = true; return; }
  if (!desc || !n) return;
  has_as_postbuild_ = true;
  auto *c = emit<d3dmtl_cmd_emit_as_postbuild>(D3DMTL_CMD_EMIT_AS_POSTBUILD, n * sizeof(uint64_t));
  c->dst_va = desc->DestBuffer;
  c->info_type = desc->InfoType;
  c->count = n;
  memcpy(c + 1, srcs, n * sizeof(uint64_t));
}

void STDMETHODCALLTYPE CommandList::CopyRaytracingAccelerationStructure(
    D3D12_GPU_VIRTUAL_ADDRESS dst, D3D12_GPU_VIRTUAL_ADDRESS src, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE mode) {
  if (in_render_pass_) { list_error_ = true; return; }
  auto *c = emit<d3dmtl_cmd_copy_as>(D3DMTL_CMD_COPY_AS);
  c->dst_va = dst;
  c->src_va = src;
  c->mode = mode;
}

void STDMETHODCALLTYPE CommandList::SetPipelineState1(ID3D12StateObject *pStateObject) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op;
    op.kind = BundleOpKind::SetPipelineState1;
    op.ptr0 = pStateObject;
    bundle_ops_.push_back(std::move(op));
    return;
  }
  auto *so = static_cast<StateObject *>(pStateObject);
  auto *c = emit<d3dmtl_cmd_set_rt_pso>(D3DMTL_CMD_SET_RT_PSO);
  c->rt_pso = so ? so->backend_handle() : 0;
}

void STDMETHODCALLTYPE CommandList::DispatchRays(const D3D12_DISPATCH_RAYS_DESC *pDesc) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    if (!pDesc) return;
    BundleOp op;
    op.kind = BundleOpKind::DispatchRays;
    op.bytes.resize(sizeof(*pDesc));
    memcpy(op.bytes.data(), pDesc, sizeof(*pDesc));
    bundle_ops_.push_back(std::move(op));
    return;
  }
  if (in_render_pass_) { list_error_ = true; return; }
  if (!pDesc) return;
  flush_root_args(cmp_, nullptr, D3DMTL_CMD_SET_COMPUTE_ROOT_ARGS);
  auto *c = emit<d3dmtl_cmd_dispatch_rays>(D3DMTL_CMD_DISPATCH_RAYS);
  c->rg_addr = pDesc->RayGenerationShaderRecord.StartAddress;
  c->rg_size = pDesc->RayGenerationShaderRecord.SizeInBytes;
  c->ms_addr = pDesc->MissShaderTable.StartAddress;
  c->ms_size = pDesc->MissShaderTable.SizeInBytes;
  c->ms_stride = pDesc->MissShaderTable.StrideInBytes;
  c->hg_addr = pDesc->HitGroupTable.StartAddress;
  c->hg_size = pDesc->HitGroupTable.SizeInBytes;
  c->hg_stride = pDesc->HitGroupTable.StrideInBytes;
  c->cb_addr = pDesc->CallableShaderTable.StartAddress;
  c->cb_size = pDesc->CallableShaderTable.SizeInBytes;
  c->cb_stride = pDesc->CallableShaderTable.StrideInBytes;
  c->width = pDesc->Width;
  c->height = pDesc->Height;
  c->depth = pDesc->Depth;
}

void STDMETHODCALLTYPE CommandList::OMSetDepthBounds(FLOAT Min, FLOAT Max) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op;
    op.kind = BundleOpKind::SetDepthBounds;
    op.f32[0] = Min;
    op.f32[1] = Max;
    bundle_ops_.push_back(std::move(op));
    return;
  }
  auto *c = emit<d3dmtl_cmd_set_depth_bounds>(D3DMTL_CMD_SET_DEPTH_BOUNDS);
  c->min_depth = Min;
  c->max_depth = Max;
}

void STDMETHODCALLTYPE CommandList::SetViewInstanceMask(UINT Mask) {
  if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
    BundleOp op;
    op.kind = BundleOpKind::SetViewInstanceMask;
    op.u32_0 = Mask;
    bundle_ops_.push_back(std::move(op));
    return;
  }
  view_instance_mask_ = Mask;
  auto *c = emit<d3dmtl_cmd_set_view_instance_mask>(D3DMTL_CMD_SET_VIEW_INSTANCE_MASK);
  c->mask = Mask;
  c->pad = 0;
}

void STDMETHODCALLTYPE CommandList::CopyBufferRegion(ID3D12Resource *pDst, UINT64 dst_off, ID3D12Resource *pSrc,
                                                     UINT64 src_off, UINT64 bytes) {
  if (in_render_pass_) { list_error_ = true; return; }
  static const bool log_ei = getenv_any("D3D12MTL_LOG_EI") != nullptr;
  static std::atomic<int> cb_logged{0};
  if (log_ei && bytes <= 4096 && cb_logged++ < 2000)
    D3D12MTL_ERR("copy buffer %p+%llu <- %p+%llu, %llu B (list %p)", (void *)pDst, (unsigned long long)dst_off, (void *)pSrc,
                 (unsigned long long)src_off, (unsigned long long)bytes, (void *)this);
  hold(pSrc);
  hold(pDst);
  auto *c = emit<d3dmtl_cmd_copy_buffer>(D3DMTL_CMD_COPY_BUFFER);
  c->src = static_cast<Resource *>(pSrc)->handle();
  c->dst = static_cast<Resource *>(pDst)->handle();
  c->src_offset = src_off;
  c->dst_offset = dst_off;
  c->size = bytes;
}

#if defined(__arm64ec__)
__attribute__((noinline))
#endif
void STDMETHODCALLTYPE CommandList::ResolveSubresource(ID3D12Resource *pDst, UINT dst_sub, ID3D12Resource *pSrc, UINT src_sub,
                                                       DXGI_FORMAT format) {
  ResolveSubresourceRegion(pDst, dst_sub, 0, 0, pSrc, src_sub, nullptr, format, D3D12_RESOLVE_MODE_AVERAGE);
}

void STDMETHODCALLTYPE CommandList::ResolveSubresourceRegion(ID3D12Resource *pDst, UINT dst_sub, UINT dx, UINT dy,
                                                             ID3D12Resource *pSrc, UINT src_sub, D3D12_RECT *rect,
                                                             DXGI_FORMAT format, D3D12_RESOLVE_MODE mode) {
  if (in_render_pass_) { list_error_ = true; return; }
  auto *dst = static_cast<Resource *>(pDst);
  auto *src = static_cast<Resource *>(pSrc);
  if (!dst || !src) { list_error_ = true; return; }
  hold(src);
  hold(dst);
  if (mode == D3D12_RESOLVE_MODE_DECODE_SAMPLER_FEEDBACK || mode == D3D12_RESOLVE_MODE_ENCODE_SAMPLER_FEEDBACK) {
    d3dmtl_cmd_resolve_feedback tmp = {};
    if (!fill_resolve_feedback_cmd(&tmp, dst, dst_sub, dx, dy, src, src_sub, rect, format, mode)) {
      list_error_ = true;
      list_hr_ = E_INVALIDARG;
      return;
    }
    auto *c = emit<d3dmtl_cmd_resolve_feedback>(D3DMTL_CMD_RESOLVE_FEEDBACK);
    tmp.h = c->h;
    *c = tmp;
    return;
  }
  if (format == DXGI_FORMAT_UNKNOWN || (is_typeless_dxgi_format(format) && !is_depth_plane_view_only_format(format))) {
    list_error_ = true;
    list_hr_ = E_INVALIDARG;
    return;
  }
  const uint32_t sf = dxgi_format_family(src->desc().Format);
  const uint32_t df = dxgi_format_family(dst->desc().Format);
  const uint32_t ff = dxgi_format_family(format);
  if (!sf || sf != df || ff != sf) {
    list_error_ = true;
    list_hr_ = E_INVALIDARG;
    return;
  }
  if (mode != D3D12_RESOLVE_MODE_AVERAGE && mode != D3D12_RESOLVE_MODE_MIN &&
      mode != D3D12_RESOLVE_MODE_MAX && mode != D3D12_RESOLVE_MODE_DECOMPRESS) {
    static int n;
    if (n++ < 5) D3D12MTL_ERR("ResolveSubresourceRegion: mode %d is not implemented", (int)mode);
    list_error_ = true;
    list_hr_ = E_INVALIDARG;
    return;
  }
  auto *c = emit<d3dmtl_cmd_resolve>(D3DMTL_CMD_RESOLVE);
  c->src = src->handle();
  c->dst = dst->handle();
  uint32_t src_plane = 0, dst_plane = 0;
  src->subresource(src_sub, &c->src_level, &c->src_slice, &src_plane);
  dst->subresource(dst_sub, &c->dst_level, &c->dst_slice, &dst_plane);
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
  c->mode = mode == D3D12_RESOLVE_MODE_MIN ? D3DMTL_RESOLVE_MIN
          : mode == D3D12_RESOLVE_MODE_MAX ? D3DMTL_RESOLVE_MAX
          : mode == D3D12_RESOLVE_MODE_DECOMPRESS ? D3DMTL_RESOLVE_DECOMPRESS
                                                  : D3DMTL_RESOLVE_AVERAGE;
  c->pad = (src_plane & 3u) | ((dst_plane & 3u) << 2);
}

void STDMETHODCALLTYPE CommandList::CopyTextureRegion(const D3D12_TEXTURE_COPY_LOCATION *pDst, UINT dx, UINT dy, UINT dz,
                                                      const D3D12_TEXTURE_COPY_LOCATION *pSrc, const D3D12_BOX *box) {
  if (in_render_pass_) { list_error_ = true; return; }
  auto *dst = static_cast<Resource *>(pDst->pResource);
  auto *src = static_cast<Resource *>(pSrc->pResource);
  hold(src);
  hold(dst);
  bool dst_is_buf = pDst->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  bool src_is_buf = pSrc->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;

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

  if (trace_enabled() && !dst_is_buf && dst->desc().Width == 960) {
    static int m;
    if (m++ < 40) D3D12MTL_ERR("trace: copy into 960-wide texture %p from a %s", (void *)dst, src_is_buf ? "buffer" : "texture");
  }
  if (trace_enabled() && src_is_buf && !dst_is_buf && dst->desc().Width == 960) {
    static int n;
    const auto &fp = pSrc->PlacedFootprint;
    const uint8_t *p = dbg_cpu(src->GetGPUVirtualAddress() + fp.Offset, (uint64_t)fp.Footprint.RowPitch * 600);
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
    uint32_t src_plane = 0, dst_plane = 0;
    src->subresource(pSrc->SubresourceIndex, &c->src_level, &c->src_slice, &src_plane);
    dst->subresource(pDst->SubresourceIndex, &c->dst_level, &c->dst_slice, &dst_plane);
    c->src = src->plane_handle(src_plane);
    c->dst = dst->plane_handle(dst_plane);
    if (!src->is_nv12()) c->src_slice |= (src_plane << 16);
    if (!dst->is_nv12()) c->dst_slice |= (dst_plane << 16);
    const auto &sd = src->desc();
    uint32_t w = std::max<uint32_t>(1, src->plane_width(src_plane) >> c->src_level);
    uint32_t h = std::max<uint32_t>(1, src->plane_height(src_plane) >> c->src_level);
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

  const D3D12_TEXTURE_COPY_LOCATION *tex_loc = dst_is_buf ? pSrc : pDst;
  const D3D12_TEXTURE_COPY_LOCATION *buf_loc = dst_is_buf ? pDst : pSrc;
  auto *tex = static_cast<Resource *>(tex_loc->pResource);
  const auto &fp = buf_loc->PlacedFootprint;
  FormatInfo fi = format_info(fp.Footprint.Format);
  FormatInfo tfi = format_info(tex->desc().Format);

  auto *c = emit<d3dmtl_cmd_copy_tex_buf>(dst_is_buf ? D3DMTL_CMD_COPY_TEX_TO_BUF : D3DMTL_CMD_COPY_BUF_TO_TEX);
  uint32_t plane = 0;
  tex->subresource(tex_loc->SubresourceIndex, &c->level, &c->slice, &plane);
  c->texture = tex->plane_handle(plane);
  c->buffer = static_cast<Resource *>(buf_loc->pResource)->handle();
  if (!tex->is_nv12()) c->slice |= (plane << 16);
  c->buffer_offset = fp.Offset;
  c->bytes_per_row = fp.Footprint.RowPitch;

  const uint32_t blk = fi.block ? fi.block : 1;
  const uint32_t tblk = tfi.block ? tfi.block : 1;
  const uint64_t rows_per_image = (fp.Footprint.Height + blk - 1) / blk;
  auto buf_offset = [&](uint32_t x, uint32_t y, uint32_t z) {
    return (uint64_t)z * fp.Footprint.RowPitch * rows_per_image + (uint64_t)(y / blk) * fp.Footprint.RowPitch +
           (uint64_t)(x / blk) * fi.bytes;
  };
  const auto &td = tex->desc();
  const uint32_t mw = std::max<uint32_t>(1, tex->plane_width(plane) >> c->level);
  const uint32_t mh = std::max<uint32_t>(1, tex->plane_height(plane) >> c->level);
  const uint32_t md = td.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
                          ? std::max<uint32_t>(1, td.DepthOrArraySize >> c->level)
                          : 1u;
  if (dst_is_buf) {
    uint32_t x = 0, y = 0, z = 0;
    uint32_t w = (tblk == blk) ? fp.Footprint.Width : mw;
    uint32_t h = (tblk == blk) ? fp.Footprint.Height : mh;
    uint32_t d = (tblk == blk) ? fp.Footprint.Depth : md;
    if (box) { x = box->left; y = box->top; z = box->front; w = box->right - box->left; h = box->bottom - box->top; d = box->back - box->front; }
    c->x = x; c->y = y; c->z = z;
    c->width = w; c->height = h; c->depth = d;
    c->buffer_offset += buf_offset(dx, dy, dz);
  } else {
    uint32_t w = fp.Footprint.Width, h = fp.Footprint.Height, d = fp.Footprint.Depth;
    if (box) {
      c->buffer_offset += buf_offset(box->left, box->top, box->front);
      w = box->right - box->left; h = box->bottom - box->top; d = box->back - box->front;
    }
    if (tblk != blk) {
      w = ((w + blk - 1) / blk) * tblk;
      h = ((h + blk - 1) / blk) * tblk;
    }
    c->x = dx; c->y = dy; c->z = dz;
    c->width = w; c->height = h; c->depth = d;
  }

  {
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
    auto h = [this](ID3D12Resource *x) { hold(x); return x ? static_cast<Resource *>(x)->handle() : (d3dmtl_handle)0; };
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
    hold(f->depth);
    hold(f->motion);
    hold(f->hudless);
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
    memcpy(c->clip_to_prev, f->clip_to_prev, sizeof(c->clip_to_prev));
    return S_OK;
  }
  if (guid != kRecord) return ComObject::SetPrivateData(guid, size, data);
  auto *p = static_cast<const d3dmtl_metalfx_params *>(data);
  if (!p || size < D3DMTL_METALFX_PARAMS_V1_SIZE ||
      (p->version != D3DMTL_METALFX_VERSION && p->version != D3DMTL_METALFX_VERSION_2) ||
      !p->color || !p->depth || !p->motion || !p->output)
    return E_INVALIDARG;
  const bool has_v2 = (p->version >= D3DMTL_METALFX_VERSION_2 && size >= sizeof(*p));
  auto h = [this](ID3D12Resource *r) { hold(r); return r ? static_cast<Resource *>(r)->handle() : (d3dmtl_handle)0; };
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
  if (in_render_pass_) { list_error_ = true; return; }
  auto *dst = static_cast<Resource *>(pDst);
  auto *src = static_cast<Resource *>(pSrc);
  if (src->is_buffer()) {
    CopyBufferRegion(pDst, 0, pSrc, 0, src->desc().Width);
    return;
  }
  const auto &d = src->desc();
  UINT array = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : d.DepthOrArraySize;
  const UINT total_subs = (UINT)d.MipLevels * array * src->plane_count();
  for (UINT sub = 0; sub < total_subs; sub++) {
    D3D12_TEXTURE_COPY_LOCATION s = {pSrc, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION t = {pDst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    s.SubresourceIndex = sub;
    t.SubresourceIndex = sub;
    CopyTextureRegion(&t, 0, 0, 0, &s, nullptr);
  }
  (void)dst;
}

}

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
  case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    return set({8, 8, 8, 8}, Kind::Unorm, true);
  case DXGI_FORMAT_B5G6R5_UNORM: return set({5, 6, 5}, Kind::Unorm, true);
  case DXGI_FORMAT_B5G5R5A1_UNORM: return set({5, 5, 5, 1}, Kind::Unorm, true);
  case DXGI_FORMAT_B4G4R4A4_UNORM: return set({4, 4, 4, 4}, Kind::Unorm, true);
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

uint32_t small_float(float v, int mant, bool sign) {
  uint32_t u;
  memcpy(&u, &v, 4);
  uint32_t s = u >> 31, e = (u >> 23) & 0xff, m = u & 0x7fffff;
  if (!sign && s) return 0;
  uint32_t out;
  if (e == 0xff) out = (0x1f << mant) | (m ? 1 : 0);
  else {
    int ne = (int)e - 127 + 15;
    if (ne >= 0x1f) out = (0x1e << mant) | ((1u << mant) - 1);
    else if (ne <= 0) out = 0;
    else out = ((uint32_t)ne << mant) | (m >> (23 - mant));
  }
  return sign ? (out | (s << (mant + 5))) : out;
}

}

uint32_t pack_clear_value(DXGI_FORMAT format, const void *values, bool is_float, uint8_t out[16]) {
  const uint32_t *u = static_cast<const uint32_t *>(values);
  const float *f = static_cast<const float *>(values);
  memset(out, 0, 16);
  if (format == DXGI_FORMAT_UNKNOWN) {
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
    if (!is_float) v = u[src] & mask;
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

void CommandList::clear_uav(D3D12_CPU_DESCRIPTOR_HANDLE cpu, ID3D12Resource *res, const void *values, bool is_float,
                            UINT num_rects, const D3D12_RECT *rects) {
  if (in_render_pass_) { list_error_ = true; return; }
  auto *r = static_cast<Resource *>(res);
  UavInfo u;
  if (!r || !find_uav(cpu.ptr, &u)) {
    D3D12MTL_ERR("ClearUnorderedAccessView: unknown descriptor; not cleared");
    return;
  }
  hold(r);
  if (r->is_feedback_map()) {
    auto *c = emit<d3dmtl_cmd_clear_uav>(D3DMTL_CMD_CLEAR_UAV);
    c->dst = r->handle();
    c->pattern_size = 4;
    memset(c->pattern, 0, sizeof(c->pattern));
    c->offset = 0;
    c->size = r->feedback_buf_size();
    c->width = 4;
    return;
  }
  if (!rects) num_rects = 0;
  auto *c = emit<d3dmtl_cmd_clear_uav>(D3DMTL_CMD_CLEAR_UAV, (size_t)num_rects * sizeof(D3D12_RECT));
  if (num_rects) memcpy(c + 1, rects, (size_t)num_rects * sizeof(D3D12_RECT));
  c->dst = r->plane_handle(u.plane);
  c->pattern_size = pack_clear_value(r->is_buffer() ? u.format : u.format, values, is_float, c->pattern);
  if (!c->pattern_size) {
    D3D12MTL_ERR("ClearUnorderedAccessView: format %u not supported; cleared to zero", u.format);
    c->pattern_size = std::max<uint32_t>(1, format_info(u.format).bytes);
  }
  if (r->is_buffer()) {
    c->offset = u.offset;
    c->size = u.size;
    c->width = u.elem_stride;
    return;
  }
  const auto &d = r->desc();
  c->is_texture = 1;
  c->level = u.level;
  c->first_slice = u.first_slice;
  c->num_slices = u.num_slices;
  c->width = std::max<uint32_t>(1, r->plane_width(u.plane) >> u.level);
  c->height = std::max<uint32_t>(1, r->plane_height(u.plane) >> u.level);
  c->depth = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? std::max<uint32_t>(1, d.DepthOrArraySize >> u.level) : 1;
}

void STDMETHODCALLTYPE CommandList::ClearUnorderedAccessViewUint(D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                                                                 ID3D12Resource *res, const UINT values[4], UINT num_rects,
                                                                 const D3D12_RECT *rects) {
  static const bool log_ei = getenv_any("D3D12MTL_LOG_EI") != nullptr;
  static std::atomic<int> cu_logged{0};
  if (log_ei && res && static_cast<Resource *>(res)->is_buffer() && cu_logged++ < 2000)
    D3D12MTL_ERR("clear UAV uint of buffer %p: %u %u %u %u (list %p)", (void *)res, values[0], values[1], values[2], values[3], (void *)this);
  clear_uav(cpu, res, values, false, num_rects, rects);
}

void STDMETHODCALLTYPE CommandList::ClearUnorderedAccessViewFloat(D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                                                                  ID3D12Resource *res, const FLOAT values[4], UINT num_rects,
                                                                  const D3D12_RECT *rects) {
  clear_uav(cpu, res, values, true, num_rects, rects);
}

}
