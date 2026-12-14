// d3d12mtl — SPDX-License-Identifier: LGPL-2.1-or-later
// Root signatures, their serialization, and graphics pipeline states.
#include "frontend.hpp"
#include "dxbc_validate.hpp"
#include "format_caps.hpp"
#include "../common/formats.hpp"

#include <array>
#include <cctype>
#include <cstddef>
#include <initializer_list>
#include <string>

#ifndef D3D12_ERROR_DRIVER_VERSION_MISMATCH
#define D3D12_ERROR_DRIVER_VERSION_MISMATCH ((HRESULT)0x887E0002L)
#endif

namespace d3d12mtl {

// The ABI passes D3D12's values through; the backend checks MSC uses the same ones.
static_assert(D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE == D3DMTL_ROOT_PARAM_TABLE);
static_assert(D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS == D3DMTL_ROOT_PARAM_CONSTANTS);
static_assert(D3D12_ROOT_PARAMETER_TYPE_CBV == D3DMTL_ROOT_PARAM_CBV);
static_assert(D3D12_ROOT_PARAMETER_TYPE_SRV == D3DMTL_ROOT_PARAM_SRV);
static_assert(D3D12_ROOT_PARAMETER_TYPE_UAV == D3DMTL_ROOT_PARAM_UAV);
static_assert(D3D12_DESCRIPTOR_RANGE_TYPE_SRV == D3DMTL_RANGE_SRV && D3D12_DESCRIPTOR_RANGE_TYPE_UAV == D3DMTL_RANGE_UAV);
static_assert(D3D12_DESCRIPTOR_RANGE_TYPE_CBV == D3DMTL_RANGE_CBV && D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER == D3DMTL_RANGE_SAMPLER);
static_assert(sizeof(D3D12_STATIC_SAMPLER_DESC) == sizeof(d3dmtl_static_sampler));
static_assert(offsetof(D3D12_STATIC_SAMPLER_DESC, ShaderVisibility) == offsetof(d3dmtl_static_sampler, visibility));
static_assert(D3D12_SHADER_VISIBILITY_ALL == 0 && D3D12_SHADER_VISIBILITY_VERTEX == 1 && D3D12_SHADER_VISIBILITY_PIXEL == 5 &&
              D3D12_SHADER_VISIBILITY_MESH == 7); // = IRShaderVisibility, asserted in backend/shader.mm

// ---- serialized root signature ("D3MR" blob) ----
//
// D3D12SerializeRootSignature output is opaque to applications: they hand it back to
// CreateRootSignature. Our format is a flat copy of the description. Real D3D12 blobs (DXBC
// container with an RTS0 part, as produced by fxc/dxc for games that precompile root
// signatures) are not parsed yet — TODO before M3.

namespace {

template <class Range> d3dmtl_descriptor_range to_range(const Range &r, uint32_t flags) {
  return {(uint32_t)r.RangeType, r.NumDescriptors, r.BaseShaderRegister, r.RegisterSpace,
          r.OffsetInDescriptorsFromTableStart, flags};
}

// Serializes 1.0 and 1.1 descriptions alike.
template <class Desc, class Param>
std::vector<uint8_t> serialize(const Desc &d, bool v11) {
  std::vector<d3dmtl_root_param> params(d.NumParameters);
  std::vector<d3dmtl_descriptor_range> ranges;
  for (UINT i = 0; i < d.NumParameters; i++) {
    const Param &p = d.pParameters[i];
    d3dmtl_root_param &q = params[i];
    memset(&q, 0, sizeof(q));
    q.type = p.ParameterType;
    q.visibility = p.ShaderVisibility;
    switch (p.ParameterType) {
    case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
      q.num_ranges = p.DescriptorTable.NumDescriptorRanges;
      q.ranges = ranges.size();
      for (UINT j = 0; j < q.num_ranges; j++) {
        const auto &r = p.DescriptorTable.pDescriptorRanges[j];
        uint32_t flags = 0;
        if constexpr (std::is_same_v<Param, D3D12_ROOT_PARAMETER1>) flags = r.Flags;
        ranges.push_back(to_range(r, flags));
      }
      break;
    case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
      q.shader_register = p.Constants.ShaderRegister;
      q.register_space = p.Constants.RegisterSpace;
      q.num_32bit_values = p.Constants.Num32BitValues;
      break;
    default:
      q.shader_register = p.Descriptor.ShaderRegister;
      q.register_space = p.Descriptor.RegisterSpace;
      break;
    }
  }
  RootSigBlobHeader h = {{kRootSigBlobMagic[0], kRootSigBlobMagic[1], kRootSigBlobMagic[2], kRootSigBlobMagic[3]}, 1,
                         d.NumParameters, (uint32_t)d.Flags, d.NumStaticSamplers, (uint32_t)ranges.size()};
  std::vector<uint8_t> out(sizeof(h) + params.size() * sizeof(params[0]) + ranges.size() * sizeof(ranges[0]) +
                           d.NumStaticSamplers * sizeof(D3D12_STATIC_SAMPLER_DESC));
  uint8_t *w = out.data();
  memcpy(w, &h, sizeof(h)); w += sizeof(h);
  if (!params.empty()) { memcpy(w, params.data(), params.size() * sizeof(params[0])); w += params.size() * sizeof(params[0]); }
  if (!ranges.empty()) { memcpy(w, ranges.data(), ranges.size() * sizeof(ranges[0])); w += ranges.size() * sizeof(ranges[0]); }
  // Static samplers (1.1 adds Flags in newer headers; we store the 1.0 layout of the fields we use)
  for (UINT i = 0; i < d.NumStaticSamplers; i++) {
    D3D12_STATIC_SAMPLER_DESC s;
    memset(&s, 0, sizeof(s));
    const auto &src = d.pStaticSamplers[i];
    s.Filter = src.Filter; s.AddressU = src.AddressU; s.AddressV = src.AddressV; s.AddressW = src.AddressW;
    s.MipLODBias = src.MipLODBias; s.MaxAnisotropy = src.MaxAnisotropy; s.ComparisonFunc = src.ComparisonFunc;
    s.BorderColor = src.BorderColor; s.MinLOD = src.MinLOD; s.MaxLOD = src.MaxLOD;
    s.ShaderRegister = src.ShaderRegister; s.RegisterSpace = src.RegisterSpace; s.ShaderVisibility = src.ShaderVisibility;
    memcpy(w, &s, sizeof(s)); w += sizeof(s);
  }
  (void)v11;
  return out;
}

HRESULT make_blobs(const std::vector<uint8_t> &data, ID3DBlob **ppBlob, ID3DBlob **ppError, const char *error) {
  if (ppBlob) *ppBlob = nullptr;
  if (ppError) *ppError = nullptr;
  if (error) {
    if (ppError) *ppError = new Blob(error, strlen(error) + 1);
    return E_INVALIDARG;
  }
  if (!ppBlob) return E_POINTER;
  *ppBlob = new Blob(data.data(), data.size());
  return S_OK;
}
} // namespace

// ---- RootSignature ----

RootSignature::RootSignature(Device *device, const void *blob, size_t size)
    : ComObject(device), blob_((const uint8_t *)blob, (const uint8_t *)blob + size) {
  static std::atomic<uint64_t> next_uid{1};
  uid_ = next_uid.fetch_add(1, std::memory_order_relaxed);
}

HRESULT RootSignature::init() {
  ParsedRootSignature rs;
  if (blob_.size() >= 4 && !memcmp(blob_.data(), kRootSigBlobMagic, 4)) {
    if (!parse_d3mr(blob_, rs)) {
      D3D12MTL_ERR("CreateRootSignature: malformed D3MR root signature blob");
      return E_INVALIDARG;
    }
  } else {
    if (!validate_dxbc_container(blob_.data(), blob_.size(), device()->experimental_shaders())) {
      D3D12MTL_ERR("CreateRootSignature: invalid DXBC container or hash");
      return E_INVALIDARG;
    }
    size_t rts0_size = 0;
    const uint8_t *rts0 = find_rts0(blob_.data(), blob_.size(), &rts0_size);
    if (!rts0) {
      D3D12MTL_ERR("CreateRootSignature: valid DXBC container has no RTS0 chunk");
      return E_FAIL;
    }
    if (!parse_rts0(rts0, rts0_size, rs)) {
      D3D12MTL_ERR("CreateRootSignature: malformed RTS0 root signature");
      return E_INVALIDARG;
    }
  }
  if (rs.params.size() > D3DMTL_MAX_ROOT_PARAMS) return E_INVALIDARG;
  params_ = rs.params;
  ranges_ = rs.ranges;
  samplers_ = rs.samplers;
  for (auto &p : rs.params) {
    if (p.type != D3DMTL_ROOT_PARAM_TABLE) continue;
    if (p.ranges + p.num_ranges > rs.ranges.size()) return E_INVALIDARG;
    p.ranges = (uint64_t)(uintptr_t)(rs.ranges.data() + p.ranges); // index -> pointer for the backend
  }

  d3dmtl_rootsig_create a = {};
  a.device = device()->handle();
  a.params = (uint64_t)(uintptr_t)rs.params.data();
  a.num_params = (uint32_t)rs.params.size();
  a.flags = rs.flags;
  a.num_static_samplers = (uint32_t)rs.samplers.size();
  a.static_samplers = (uint64_t)(uintptr_t)rs.samplers.data();
  if (backend_call(D3DMTL_CALL_ROOTSIG_CREATE, &a) != D3DMTL_OK) {
    D3D12MTL_ERR("CreateRootSignature failed in the backend");
    return E_INVALIDARG;
  }
  handle_ = a.rootsig;
  top_level_size_ = a.top_level_size;
  template_.assign(top_level_size_, 0);
  if (a.static_table_offset != UINT32_MAX && a.static_table_offset + 8 <= top_level_size_)
    memcpy(template_.data() + a.static_table_offset, &a.static_table_va, 8);
  offsets_.assign(a.param_offset, a.param_offset + rs.params.size());
  for (auto &p : rs.params) types_.push_back(p.type);
  return S_OK;
}

const RootRemapPlan *RootSignature::remap_to(const RootSignature *dst) const {
  std::lock_guard<std::mutex> g(remap_lock_);
  if (auto it = remap_cache_.find(dst->uid()); it != remap_cache_.end()) return it->second.get();

  struct ExpRange {
    uint32_t param_idx;
    uint32_t type;
    uint32_t base_reg;
    uint32_t num_descs;
    uint32_t space;
    uint32_t table_off;
    uint32_t vis;
  };
  auto expand = [](const RootSignature *rs) {
    std::vector<ExpRange> out;
    for (uint32_t i = 0; i < rs->params_.size(); i++) {
      const auto &p = rs->params_[i];
      if (p.type != D3DMTL_ROOT_PARAM_TABLE) continue;
      uint32_t next_off = 0;
      for (uint32_t k = 0; k < p.num_ranges && p.ranges + k < rs->ranges_.size(); k++) {
        const auto &r = rs->ranges_[p.ranges + k];
        const uint32_t off = (r.offset_from_table_start == 0xffffffffu) ? next_off : r.offset_from_table_start;
        out.push_back({i, r.type, r.base_register, r.num_descriptors, r.register_space, off, p.visibility});
        next_off = (r.num_descriptors == 0xffffffffu) ? off : off + r.num_descriptors;
      }
    }
    return out;
  };
  auto vis_score = [](uint32_t sv, uint32_t dv) -> int {
    if (sv == dv) return 2;
    if (sv == D3D12_SHADER_VISIBILITY_ALL || dv == D3D12_SHADER_VISIBILITY_ALL) return 1;
    return 0;
  };
  auto reg_end = [](uint32_t base, uint32_t num) -> uint64_t {
    return num == 0xffffffffu ? UINT64_MAX : (uint64_t)base + num;
  };

  const std::vector<ExpRange> src_ranges = expand(this);
  const std::vector<ExpRange> dst_ranges = expand(dst);
  auto plan = std::make_unique<RootRemapPlan>();
  std::vector<bool> src_used(params_.size(), false);

  for (uint32_t j = 0; j < dst->params_.size(); j++) {
    const auto &dp = dst->params_[j];
    if (dp.type == D3DMTL_ROOT_PARAM_TABLE) {
      bool any_match = false;
      bool conflict = false;
      uint32_t chosen_src = 0;
      int64_t chosen_delta = 0;
      for (const auto &dr : dst_ranges) {
        if (dr.param_idx != j) continue;
        const uint64_t d_lo = dr.base_reg, d_hi = reg_end(dr.base_reg, dr.num_descs);
        int best_vs = 0;
        bool best_exact_base = false;
        uint64_t best_overlap = 0;
        uint32_t best_src = 0;
        int64_t best_delta = 0;
        bool found = false;
        for (const auto &sr : src_ranges) {
          if (sr.type != dr.type || sr.space != dr.space) continue;
          const int vs = vis_score(sr.vis, dr.vis);
          if (!vs) continue;
          const uint64_t s_lo = sr.base_reg, s_hi = reg_end(sr.base_reg, sr.num_descs);
          if (s_lo >= d_hi || d_lo >= s_hi) continue;
          const uint64_t ov = std::min(s_hi, d_hi) - std::max(s_lo, d_lo);
          const bool exact_base = sr.base_reg == dr.base_reg;
          const int64_t delta_descs = ((int64_t)sr.table_off - (int64_t)dr.table_off) - ((int64_t)sr.base_reg - (int64_t)dr.base_reg);
          const int64_t byte_delta = delta_descs * (int64_t)D3DMTL_DESCRIPTOR_SIZE;
          if (found && (sr.param_idx != best_src || byte_delta != best_delta) && vs == best_vs) conflict = true;
          if (!found || vs > best_vs || (vs == best_vs && exact_base && !best_exact_base) ||
              (vs == best_vs && exact_base == best_exact_base && ov > best_overlap)) {
            found = true;
            best_vs = vs;
            best_exact_base = exact_base;
            best_overlap = ov;
            best_src = sr.param_idx;
            best_delta = byte_delta;
          }
        }
        if (found) {
          if (!any_match) {
            any_match = true;
            chosen_src = best_src;
            chosen_delta = best_delta;
          } else if (chosen_src != best_src || chosen_delta != best_delta) {
            conflict = true;
          }
        }
      }
      if (any_match) {
        if (conflict) plan->exact = false;
        plan->ops.push_back({dst->param_offset(j), param_offset(chosen_src), 0u, chosen_delta});
        src_used[chosen_src] = true;
      }
    } else if (dp.type == D3DMTL_ROOT_PARAM_CBV || dp.type == D3DMTL_ROOT_PARAM_SRV || dp.type == D3DMTL_ROOT_PARAM_UAV) {
      int best_vs = 0;
      uint32_t best_src = 0;
      for (uint32_t i = 0; i < params_.size(); i++) {
        const auto &sp = params_[i];
        if (sp.type != dp.type || sp.shader_register != dp.shader_register || sp.register_space != dp.register_space) continue;
        const int vs = vis_score(sp.visibility, dp.visibility);
        if (vs > best_vs) { best_vs = vs; best_src = i; }
      }
      if (best_vs) {
        plan->ops.push_back({dst->param_offset(j), param_offset(best_src), 8u, 0});
        src_used[best_src] = true;
      }
    } else if (dp.type == D3DMTL_ROOT_PARAM_CONSTANTS) {
      int best_vs = 0;
      uint32_t best_src = 0;
      for (uint32_t i = 0; i < params_.size(); i++) {
        const auto &sp = params_[i];
        if (sp.type != dp.type || sp.shader_register != dp.shader_register || sp.register_space != dp.register_space) continue;
        const int vs = vis_score(sp.visibility, dp.visibility);
        if (vs > best_vs) { best_vs = vs; best_src = i; }
      }
      if (best_vs) {
        const uint32_t bytes = std::min(params_[best_src].num_32bit_values, dp.num_32bit_values) * 4u;
        plan->ops.push_back({dst->param_offset(j), param_offset(best_src), bytes, 0});
        src_used[best_src] = true;
      }
    }
  }

  if (!samplers_.empty() &&
      (samplers_.size() != dst->samplers_.size() ||
       memcmp(samplers_.data(), dst->samplers_.data(), samplers_.size() * sizeof(d3dmtl_static_sampler)) != 0))
    plan->exact = false;

  uint32_t unmapped_src = 0;
  for (bool u : src_used) if (!u) unmapped_src++;
  if (!plan->exact || unmapped_src > 0) {
    static std::atomic<int> n_warn{0};
    if (n_warn.fetch_add(1, std::memory_order_relaxed) < 16)
      D3D12MTL_ERR("root signature remap: src(%zu params) -> dst(%zu params) incomplete (exact=%d, unmapped_src=%u)",
                   params_.size(), dst->params_.size(), (int)plan->exact, unmapped_src);
  }
  const RootRemapPlan *ret = plan.get();
  remap_cache_.emplace(dst->uid(), std::move(plan));
  return ret;
}

RootSignature::~RootSignature() {
  if (handle_) {
    d3dmtl_handle_arg a = {handle_};
    backend_call(D3DMTL_CALL_ROOTSIG_DESTROY, &a);
  }
}

// ---- PipelineState ----

PipelineState::PipelineState(Device *device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc)
    : ComObject(device), desc_(desc) {}

PipelineState::PipelineState(Device *device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc, const D3D12_SHADER_BYTECODE &as,
                             const D3D12_SHADER_BYTECODE &ms)
    : ComObject(device), desc_(desc), as_(as), ms_(ms) {}

PipelineState::PipelineState(Device *device, const D3D12_COMPUTE_PIPELINE_STATE_DESC &desc)
    : ComObject(device), cdesc_(desc), compute_(true) {}

// A root signature compiled into one of the shaders ([RootSignature(...)] in HLSL).
RootSignature *PipelineState::embedded_root_signature(std::initializer_list<const D3D12_SHADER_BYTECODE *> shaders,
                                                      bool *out_mismatch) {
  if (out_mismatch) *out_mismatch = false;
  RootSignature *chosen = nullptr;
  ParsedRootSignature first_parsed;
  bool have_first = false;
  for (const D3D12_SHADER_BYTECODE *b : shaders) {
    size_t n = 0;
    if (!b || !b->pShaderBytecode || !b->BytecodeLength) continue;
    const uint8_t *rts = find_rts0((const uint8_t *)b->pShaderBytecode, b->BytecodeLength, &n);
    if (!rts) continue;
    ParsedRootSignature cur;
    if (!parse_rts0(rts, n, cur)) {
      if (chosen) chosen->Release();
      if (out_mismatch) *out_mismatch = true;
      return nullptr;
    }
    if (!have_first) {
      auto *rs = new RootSignature(device(), b->pShaderBytecode, b->BytecodeLength);
      if (FAILED(rs->init())) {
        rs->Release();
        if (out_mismatch) *out_mismatch = true;
        return nullptr;
      }
      chosen = rs;
      first_parsed = std::move(cur);
      have_first = true;
    } else if (!same_parsed_rs(first_parsed, cur)) {
      D3D12MTL_ERR("PSO: embedded root signatures across stages do not match");
      if (chosen) chosen->Release();
      if (out_mismatch) *out_mismatch = true;
      return nullptr;
    }
  }
  return chosen;
}

HRESULT PipelineState::init_compute() {
  desc_fingerprint_ = compute_compute_fingerprint(cdesc_);
  if (cdesc_.CachedPSO.pCachedBlob || cdesc_.CachedPSO.CachedBlobSizeInBytes) {
    if (!cdesc_.CachedPSO.pCachedBlob || cdesc_.CachedPSO.CachedBlobSizeInBytes != 16)
      return D3D12_ERROR_DRIVER_VERSION_MISMATCH;
    uint64_t hdr[2] = {};
    memcpy(hdr, cdesc_.CachedPSO.pCachedBlob, 16);
    if (hdr[0] != kCachedPsoMagic || hdr[1] != desc_fingerprint_)
      return D3D12_ERROR_DRIVER_VERSION_MISMATCH;
  }
  if (!validate_shader_container(cdesc_.CS, /*required=*/true, device()->experimental_shaders())) {
    D3D12MTL_ERR("CreateComputePipelineState: invalid CS container or hash");
    return E_INVALIDARG;
  }
  bool rs_mismatch = false;
  if (cdesc_.pRootSignature) {
    root_ = static_cast<RootSignature *>(cdesc_.pRootSignature);
    root_->AddRef();
  } else if (!(root_ = embedded_root_signature({&cdesc_.CS}, &rs_mismatch))) {
    D3D12MTL_ERR("CreateComputePipelineState: no valid root signature");
    return E_INVALIDARG;
  }
  cdesc_.pRootSignature = nullptr;
  d3dmtl_compute_pso_create a = {};
  a.device = device()->handle();
  a.rootsig = root_->handle();
  a.cs = (uint64_t)(uintptr_t)cdesc_.CS.pShaderBytecode;
  a.cs_size = dxbc_effective_size(cdesc_.CS.pShaderBytecode, cdesc_.CS.BytecodeLength);
  if (backend_call(D3DMTL_CALL_PSO_CREATE_COMPUTE, &a) != D3DMTL_OK) {
    D3D12MTL_ERR("CreateComputePipelineState: %s", a.error);
    return E_INVALIDARG;
  }
  handle_ = a.pso;
  if (trace_enabled() && a.error[0]) {
    const char *want = getenv_any("D3D12MTL_TRACE_PS");
    // "h:<16 hex digits>": FNV-1a of the DXIL container (names like MainCS are not unique)
    uint64_t h = 1469598103934665603ull;
    for (SIZE_T i = 0; i < a.cs_size; i++)
      h = (h ^ static_cast<const uint8_t *>(cdesc_.CS.pShaderBytecode)[i]) * 1099511628211ull;
    char hs[24];
    snprintf(hs, sizeof(hs), "h:%016llx", (unsigned long long)h);
    memcpy(trace_hash_, hs, sizeof(hs));
    traced_ = want && (strstr(a.error, want) || !strcmp(want, hs));
    ps_name_ = a.error;
    if (traced_) D3D12MTL_ERR("trace: compute pipeline %p (%s) matches", (void *)this, a.error);
  }
  return S_OK;
}

HRESULT PipelineState::init() {
  if (compute_) return init_compute();
  const auto &d = desc_;
  desc_fingerprint_ = compute_graphics_fingerprint(d, as_, ms_);
  if (d.CachedPSO.pCachedBlob || d.CachedPSO.CachedBlobSizeInBytes) {
    if (!d.CachedPSO.pCachedBlob || d.CachedPSO.CachedBlobSizeInBytes != 16)
      return D3D12_ERROR_DRIVER_VERSION_MISMATCH;
    uint64_t hdr[2] = {};
    memcpy(hdr, d.CachedPSO.pCachedBlob, 16);
    if (hdr[0] != kCachedPsoMagic || hdr[1] != desc_fingerprint_)
      return D3D12_ERROR_DRIVER_VERSION_MISMATCH;
  }
  const bool has_ms = ms_.pShaderBytecode != nullptr || ms_.BytecodeLength != 0;
  const bool exp = device()->experimental_shaders();
  if ((has_ms && (d.VS.BytecodeLength || d.GS.BytecodeLength || d.HS.BytecodeLength || d.DS.BytecodeLength)) ||
      (!has_ms && !validate_shader_container(d.VS, /*required=*/true, exp)) ||
      (has_ms && !validate_shader_container(ms_, /*required=*/true, exp)) ||
      !validate_shader_container(as_, /*required=*/false, exp) ||
      !validate_shader_container(d.PS, /*required=*/false, exp) ||
      !validate_shader_container(d.GS, /*required=*/false, exp) ||
      !validate_shader_container(d.HS, /*required=*/false, exp) ||
      !validate_shader_container(d.DS, /*required=*/false, exp) ||
      (bool(d.HS.BytecodeLength) != bool(d.DS.BytecodeLength))) {
    D3D12MTL_ERR("CreateGraphicsPipelineState: invalid shader stage container or stage combination");
    return E_INVALIDARG;
  }
  if (d.InputLayout.NumElements > 0 && !d.InputLayout.pInputElementDescs) return E_INVALIDARG;
  for (UINT i = 0; i < d.InputLayout.NumElements; i++) {
    const auto &e = d.InputLayout.pInputElementDescs[i];
    if (!e.SemanticName || e.InputSlot >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) return E_INVALIDARG;
  }
  if (d.NumRenderTargets > D3DMTL_MAX_RTS) return E_INVALIDARG;
  if (d.SampleDesc.Count != 1 && d.SampleDesc.Count != 2 && d.SampleDesc.Count != 4) return E_INVALIDARG;
  if (!is_valid_dxgi_format_enum(d.DSVFormat)) return E_INVALIDARG;
  if (d.DSVFormat != DXGI_FORMAT_UNKNOWN && is_typeless_dxgi_format(d.DSVFormat)) return E_INVALIDARG;
  if (d.BlendState.IndependentBlendEnable && d.BlendState.RenderTarget[0].LogicOpEnable) return E_INVALIDARG;
  for (UINT i = 0; i < D3DMTL_MAX_RTS; i++) {
    if (!is_valid_dxgi_format_enum(d.RTVFormats[i])) return E_INVALIDARG;
    if (i < d.NumRenderTargets) {
      DXGI_FORMAT rtf = d.RTVFormats[i];
      if (rtf != DXGI_FORMAT_UNKNOWN && is_typeless_dxgi_format(rtf)) return E_INVALIDARG;
      if (d.SampleDesc.Count > 1 && rtf != DXGI_FORMAT_UNKNOWN && is_renderable_rt_format(rtf) &&
          msaa_quality_levels(rtf, d.SampleDesc.Count) == 0)
        return E_INVALIDARG;
      const auto &b = d.BlendState.RenderTarget[d.BlendState.IndependentBlendEnable ? i : 0];
      if (b.LogicOpEnable && d.BlendState.IndependentBlendEnable) return E_INVALIDARG;
      if (b.LogicOpEnable && b.BlendEnable) return E_INVALIDARG;
      if (b.LogicOpEnable && rtf != DXGI_FORMAT_UNKNOWN && is_renderable_rt_format(rtf) && !is_integer_dxgi_format(rtf))
        return E_INVALIDARG;
      if (b.BlendEnable && is_integer_dxgi_format(rtf)) return E_INVALIDARG;
    }
  }
  bool rs_mismatch = false;
  if (d.pRootSignature) {
    // Even with an explicit root signature, verify any embedded RTS0 chunks are structurally well-formed
    // (explicit root signature overrides mismatched embedded signatures, per D3D12 spec).
    root_ = static_cast<RootSignature *>(d.pRootSignature);
    root_->AddRef();
  } else if (!(root_ = embedded_root_signature({&d.VS, &d.PS, &d.GS, &d.HS, &d.DS, &as_, &ms_}, &rs_mismatch))) {
    D3D12MTL_ERR("CreateGraphicsPipelineState: no valid root signature (mismatch=%d)", (int)rs_mismatch);
    return E_INVALIDARG;
  }
  desc_.pRootSignature = nullptr; // do not keep a dangling pointer around
  // Geometry and hull/domain shaders (including combined HS+DS+GS): MSC's emulation (D3D12MTL_NO_GS=1
  // turns geometry shaders off, D3D12MTL_NO_TESS=1 tessellation; their PSOs become placeholders).
  static const bool no_gs = getenv_any("D3D12MTL_NO_GS") != nullptr, no_tess = getenv_any("D3D12MTL_NO_TESS") != nullptr;
  const bool want_tess = d.HS.BytecodeLength && d.DS.BytecodeLength;
  const bool tess = want_tess && !no_tess && (!d.GS.BytecodeLength || !no_gs);
  uint32_t skipped = tess ? 0 : (d.HS.BytecodeLength ? D3DMTL_STAGE_HS : 0) | (d.DS.BytecodeLength ? D3DMTL_STAGE_DS : 0);
  if (d.GS.BytecodeLength && (no_gs || (want_tess && !tess))) skipped |= D3DMTL_STAGE_GS;
  if (skipped) {
    static int n;
    if (n++ < 10) D3D12MTL_ERR("PSO: shader stages %#x not translated (placeholder)", skipped);
  }
  if (d.StreamOutput.NumEntries && want_tess)
    D3D12MTL_ERR("PSO: stream output with tessellation (%u entries) is not supported yet; ignored",
                 d.StreamOutput.NumEntries);

  d3dmtl_graphics_pso_create a = {};
  a.device = device()->handle();
  a.rootsig = root_->handle();
  a.skipped_stages = skipped;
  a.vs = (uint64_t)(uintptr_t)d.VS.pShaderBytecode;
  a.vs_size = dxbc_effective_size(d.VS.pShaderBytecode, d.VS.BytecodeLength);
  a.ps = (uint64_t)(uintptr_t)d.PS.pShaderBytecode;
  a.ps_size = dxbc_effective_size(d.PS.pShaderBytecode, d.PS.BytecodeLength);
  if (!skipped && d.GS.BytecodeLength) {
    a.gs = (uint64_t)(uintptr_t)d.GS.pShaderBytecode;
    a.gs_size = dxbc_effective_size(d.GS.pShaderBytecode, d.GS.BytecodeLength);
  }
  if (ms_.BytecodeLength) {
    a.ms = (uint64_t)(uintptr_t)ms_.pShaderBytecode;
    a.ms_size = dxbc_effective_size(ms_.pShaderBytecode, ms_.BytecodeLength);
    a.as = (uint64_t)(uintptr_t)as_.pShaderBytecode;
    a.as_size = as_.pShaderBytecode ? dxbc_effective_size(as_.pShaderBytecode, as_.BytecodeLength) : 0;
  }
  if (tess) {
    a.hs = (uint64_t)(uintptr_t)d.HS.pShaderBytecode;
    a.hs_size = dxbc_effective_size(d.HS.pShaderBytecode, d.HS.BytecodeLength);
    a.ds = (uint64_t)(uintptr_t)d.DS.pShaderBytecode;
    a.ds_size = dxbc_effective_size(d.DS.pShaderBytecode, d.DS.BytecodeLength);
  }
  d3dmtl_so_entry so_entries[D3DMTL_MAX_SO_ENTRIES] = {};
  if (d.StreamOutput.NumEntries && d.StreamOutput.pSODeclaration && !want_tess) {
    a.num_so_entries = std::min<UINT>(d.StreamOutput.NumEntries, D3DMTL_MAX_SO_ENTRIES);
    a.so_rasterized_stream = d.StreamOutput.RasterizedStream;
    for (UINT i = 0; i < d.StreamOutput.NumStrides && i < D3DMTL_MAX_SO_SLOTS && d.StreamOutput.pBufferStrides; i++)
      a.so_strides[i] = d.StreamOutput.pBufferStrides[i];
    for (UINT i = 0; i < a.num_so_entries; i++) {
      const D3D12_SO_DECLARATION_ENTRY &se = d.StreamOutput.pSODeclaration[i];
      d3dmtl_so_entry &o = so_entries[i];
      if (se.SemanticName) {
        for (size_t k = 0; se.SemanticName[k] && k + 1 < sizeof(o.semantic); k++)
          o.semantic[k] = (char)tolower((unsigned char)se.SemanticName[k]);
      }
      o.semantic_index = se.SemanticIndex;
      o.stream = (uint8_t)se.Stream;
      o.start_component = se.StartComponent;
      o.component_count = se.ComponentCount;
      o.output_slot = se.OutputSlot;
    }
    a.so_entries = (uint64_t)(uintptr_t)so_entries;
  }
  a.num_rts = std::min<UINT>(d.NumRenderTargets, D3DMTL_MAX_RTS);
  for (UINT i = 0; i < a.num_rts; i++) {
    a.rt_format[i] = is_renderable_rt_format(d.RTVFormats[i]) ? format_info(d.RTVFormats[i]).mtl : 0;
    UINT rt = d.BlendState.IndependentBlendEnable ? i : 0;
    a.rt_write_mask[i] = a.rt_format[i] ? d.BlendState.RenderTarget[rt].RenderTargetWriteMask : 0;
  }
  a.sample_count = d.SampleDesc.Count;
  a.alpha_to_coverage = d.BlendState.AlphaToCoverageEnable;
  for (UINT i = 0; i < a.num_rts; i++) {
    const auto &b = d.BlendState.RenderTarget[d.BlendState.IndependentBlendEnable ? i : 0];
    if (b.LogicOpEnable)
      D3D12MTL_LOG("PSO: logic op %u on RT %u (format %u, write mask %#x, blend %d): emulated in the pixel shader (framebuffer fetch)",
                   (unsigned)b.LogicOp, i, d.RTVFormats[i], b.RenderTargetWriteMask, (int)b.BlendEnable);
    a.blend[i] = {(uint32_t)b.BlendEnable, (uint32_t)b.SrcBlend, (uint32_t)b.DestBlend, (uint32_t)b.BlendOp,
                  (uint32_t)b.SrcBlendAlpha, (uint32_t)b.DestBlendAlpha, (uint32_t)b.BlendOpAlpha,
                  b.LogicOpEnable ? 0x100u | (uint32_t)b.LogicOp : 0u};
  }
  // Input layout: resolve APPEND_ALIGNED offsets per slot, map formats, lower-case semantics
  // (MSC's reflection names vertex inputs "position0", "texcoord3", ...).
  d3dmtl_input_element elems[D3DMTL_MAX_INPUT_ELEMENTS] = {};
  uint32_t slot_end[D3DMTL_MAX_VERTEX_BUFFERS] = {};
  a.num_elements = std::min<UINT>(d.InputLayout.NumElements, D3DMTL_MAX_INPUT_ELEMENTS);
  for (UINT i = 0; i < a.num_elements; i++) {
    const D3D12_INPUT_ELEMENT_DESC &e = d.InputLayout.pInputElementDescs[i];
    d3dmtl_input_element &o = elems[i];
    for (size_t k = 0; e.SemanticName[k] && k + 1 < sizeof(o.semantic); k++) o.semantic[k] = (char)tolower(e.SemanticName[k]);
    o.semantic_index = e.SemanticIndex;
    o.vertex_format = vertex_format(e.Format);
    if (!o.vertex_format) {
      D3D12MTL_ERR("PSO: vertex format %u not supported", e.Format);
      return E_INVALIDARG;
    }
    o.slot = std::min<UINT>(e.InputSlot, D3DMTL_MAX_VERTEX_BUFFERS - 1);
    o.offset = e.AlignedByteOffset == D3D12_APPEND_ALIGNED_ELEMENT ? ((slot_end[o.slot] + 3) & ~3u) : e.AlignedByteOffset;
    UINT bytes = format_info(e.Format).bytes;
    if (!bytes) { // vertex-only formats not in the texture table
      switch (e.Format) {
      case DXGI_FORMAT_R32G32B32_FLOAT: case DXGI_FORMAT_R32G32B32_UINT: case DXGI_FORMAT_R32G32B32_SINT: bytes = 12; break;
      case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT: bytes = 16; break;
      case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT: bytes = 8; break;
      case DXGI_FORMAT_R32_SINT: bytes = 4; break;
      default: bytes = 8; break;
      }
    }
    slot_end[o.slot] = o.offset + bytes;
    o.per_instance = e.InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;
    o.step_rate = e.InstanceDataStepRate;
    o.dxgi_format = e.Format;
  }
  a.elements = (uint64_t)(uintptr_t)elems;
  const auto &dsd = d.DepthStencilState;
  if (d.DSVFormat != DXGI_FORMAT_UNKNOWN) {
    a.depth_stencil.depth_enable = dsd.DepthEnable;
    a.depth_stencil.depth_write = dsd.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL;
    a.depth_stencil.depth_func = dsd.DepthFunc;
    a.depth_stencil.stencil_enable = dsd.StencilEnable;
    a.depth_stencil.stencil_read_mask = dsd.StencilReadMask;
    a.depth_stencil.stencil_write_mask = dsd.StencilWriteMask;
    const D3D12_DEPTH_STENCILOP_DESC *faces[2] = {&dsd.FrontFace, &dsd.BackFace};
    uint32_t *outs[2] = {a.depth_stencil.front, a.depth_stencil.back};
    for (int f = 0; f < 2; f++) {
      outs[f][0] = faces[f]->StencilFailOp;
      outs[f][1] = faces[f]->StencilDepthFailOp;
      outs[f][2] = faces[f]->StencilPassOp;
      outs[f][3] = faces[f]->StencilFunc;
    }
  }
  switch (d.PrimitiveTopologyType) {
  case D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT: a.topology_class = 1; break;
  case D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE: a.topology_class = 2; break;
  case D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE: a.topology_class = 3; break;
  case D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH: a.topology_class = 0; break; // a mesh pipeline: no input topology
  case D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED:
    if (ms_.BytecodeLength) { a.topology_class = 0; break; } // mesh pipelines have no input topology
    if (a.num_so_entries) { a.topology_class = 1; break; }   // VS-only stream output without explicit topology
    [[fallthrough]];
  default:
    D3D12MTL_ERR("PSO: primitive topology type %u not supported", d.PrimitiveTopologyType);
    return E_INVALIDARG;
  }
  if (backend_call(D3DMTL_CALL_PSO_CREATE_GRAPHICS, &a) != D3DMTL_OK) {
    D3D12MTL_ERR("CreateGraphicsPipelineState: %s", a.error);
    return E_INVALIDARG;
  }
  if (const char *skip = getenv_any("D3D12MTL_SKIP_PS"); skip && a.error[0] && strstr(a.error, skip)) {
    skipped_ = true; // debugging: draws with this pixel shader are dropped
    D3D12MTL_ERR("debug: draws with %s are skipped", a.error);
  }
  if (trace_enabled() && a.error[0]) {
    const char *want = getenv_any("D3D12MTL_TRACE_PS");
    uint64_t h = 1469598103934665603ull;
    for (SIZE_T i = 0; i < a.ps_size; i++)
      h = (h ^ static_cast<const uint8_t *>(desc_.PS.pShaderBytecode)[i]) * 1099511628211ull;
    char hs[24];
    snprintf(hs, sizeof(hs), "h:%016llx", (unsigned long long)h);
    memcpy(trace_hash_, hs, sizeof(hs));
    traced_ = want && (strstr(a.error, want) || !strcmp(want, hs));
    ps_name_ = a.error;
    if (traced_) {
      D3D12MTL_ERR("trace: pipeline %p (%s) matches", (void *)this, a.error);
      for (UINT i = 0; i < d.InputLayout.NumElements; i++) {
        const D3D12_INPUT_ELEMENT_DESC &e = d.InputLayout.pInputElementDescs[i];
        D3D12MTL_ERR("trace:   input %s%u format %u slot %u offset %u class %u step %u", e.SemanticName, e.SemanticIndex, e.Format,
                     e.InputSlot, e.AlignedByteOffset, e.InputSlotClass, e.InstanceDataStepRate);
      }
    }
  }
  handle_ = a.pso;

  // Raster state that Metal sets on the encoder (values asserted in backend.mm)
  const auto &rs = d.RasterizerState;
  cull_ = rs.CullMode == D3D12_CULL_MODE_FRONT ? 1 : rs.CullMode == D3D12_CULL_MODE_BACK ? 2 : 0;
  winding_ = rs.FrontCounterClockwise ? 1 : 0;
  fill_ = rs.FillMode == D3D12_FILL_MODE_WIREFRAME ? 1 : 0;
  clip_ = rs.DepthClipEnable ? 0 : 1;
  // D3D12's DepthBias is in units of the depth format's minimum resolvable difference; Metal's
  // setDepthBias takes the same kind of constant (float formats differ slightly).
  depth_bias_ = (float)rs.DepthBias;
  depth_bias_slope_ = rs.SlopeScaledDepthBias;
  depth_bias_clamp_ = rs.DepthBiasClamp;
  return S_OK;
}

PipelineState::~PipelineState() {
  if (handle_) {
    d3dmtl_handle_arg a = {handle_};
    backend_call(D3DMTL_CALL_PSO_DESTROY, &a);
  }
  if (root_) root_->Release();
}

void PipelineState::fill(d3dmtl_cmd_set_pso *c) const {
  c->pso = handle_;
  c->cull_mode = cull_;
  c->winding = winding_;
  c->fill_mode = fill_;
  c->depth_clip_mode = clip_;
  c->depth_bias = depth_bias_;
  c->depth_bias_slope = depth_bias_slope_;
  c->depth_bias_clamp = depth_bias_clamp_;
}

// ---- Device ----

HRESULT STDMETHODCALLTYPE Device::CreateRootSignature(UINT nodeMask, const void *blob, SIZE_T size, REFIID riid,
                                                      void **ppv) {
  if (!blob || !size) return E_INVALIDARG;
  return create_object<RootSignature>(riid, ppv, this, blob, (size_t)size);
}

HRESULT STDMETHODCALLTYPE Device::CreateComputePipelineState(const D3D12_COMPUTE_PIPELINE_STATE_DESC *pDesc, REFIID riid,
                                                             void **ppv) {
  if (!pDesc) return E_INVALIDARG;
  return create_object<PipelineState>(riid, ppv, this, *pDesc);
}

HRESULT STDMETHODCALLTYPE Device::CreateGraphicsPipelineState(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc,
                                                              REFIID riid, void **ppv) {
  if (!pDesc) return E_INVALIDARG;
  return create_object<PipelineState>(riid, ppv, this, *pDesc);
}

} // namespace d3d12mtl

#include "../wine/x64_bridge.hpp"

using namespace d3d12mtl;

extern "C" D3D12MTL_EXPORT HRESULT WINAPI D3D12SerializeRootSignature(const D3D12_ROOT_SIGNATURE_DESC *pDesc,
                                                                      D3D_ROOT_SIGNATURE_VERSION Version,
                                                                      ID3DBlob **ppBlob, ID3DBlob **ppErrorBlob) {
  D3D12MTL_X64_FWD(D3D12SerializeRootSignature, pDesc, Version, ppBlob, ppErrorBlob);
  if (!pDesc) return make_blobs({}, ppBlob, ppErrorBlob, "null root signature description");
  return make_blobs(serialize<D3D12_ROOT_SIGNATURE_DESC, D3D12_ROOT_PARAMETER>(*pDesc, false), ppBlob, ppErrorBlob, nullptr);
}

extern "C" D3D12MTL_EXPORT HRESULT WINAPI D3D12SerializeVersionedRootSignature(
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *pDesc, ID3DBlob **ppBlob, ID3DBlob **ppErrorBlob) {
  D3D12MTL_X64_FWD(D3D12SerializeVersionedRootSignature, pDesc, ppBlob, ppErrorBlob);
  if (!pDesc) return make_blobs({}, ppBlob, ppErrorBlob, "null root signature description");
  switch (pDesc->Version) {
  case D3D_ROOT_SIGNATURE_VERSION_1_0:
    return make_blobs(serialize<D3D12_ROOT_SIGNATURE_DESC, D3D12_ROOT_PARAMETER>(pDesc->Desc_1_0, false), ppBlob,
                      ppErrorBlob, nullptr);
  case D3D_ROOT_SIGNATURE_VERSION_1_1:
    return make_blobs(serialize<D3D12_ROOT_SIGNATURE_DESC1, D3D12_ROOT_PARAMETER1>(pDesc->Desc_1_1, true), ppBlob,
                      ppErrorBlob, nullptr);
  default:
    return make_blobs({}, ppBlob, ppErrorBlob, "root signature version 1.2 is not supported yet");
  }
}
