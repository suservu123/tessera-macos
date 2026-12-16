#include "rootsig_deserialize.hpp"
#include "device_v11_v15.hpp"

#include <cstring>
#include <memory>
#include <vector>

namespace d3d12mtl {

bool validate_parsed_root_signature(const ParsedRootSignature &rs, uint32_t version, const char **out_err) {
  auto fail = [&](const char *msg) {
    if (out_err) *out_err = msg;
    return false;
  };
  const bool is_local = (rs.flags & D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE) != 0;
  const uint64_t max_cost = is_local ? 1016ull : 64ull;
  if (!is_local && rs.params.size() > D3DMTL_MAX_ROOT_PARAMS) return fail("too many root parameters (>64)");
  if (is_local && rs.params.size() > max_cost) return fail("too many local root parameters");
  uint64_t cost = 0;
  for (const auto &p : rs.params) {
    if (p.visibility > 7) return fail("invalid shader visibility");
    switch (p.type) {
    case D3DMTL_ROOT_PARAM_TABLE: {
      if (is_local) {
        cost = (cost + 1ull) & ~1ull;
        cost += 2ull;
      } else {
        cost += 1ull;
      }
      if (p.ranges + p.num_ranges > rs.ranges.size()) return fail("descriptor range out of bounds");
      bool has_sampler = false, has_view = false;
      for (uint32_t k = 0; k < p.num_ranges; k++) {
        const auto &r = rs.ranges[p.ranges + k];
        if (r.type > D3DMTL_RANGE_SAMPLER) return fail("invalid descriptor range type");
        if (r.num_descriptors == 0) return fail("descriptor range with 0 descriptors");
        if (r.type == D3DMTL_RANGE_SAMPLER) {
          has_sampler = true;
          if (r.num_descriptors == UINT32_MAX && !(r.flags & D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE)) {
            if (version >= 2) return fail("unbounded sampler range without DESCRIPTORS_VOLATILE");
          }
          constexpr uint32_t kSamplerAllowed =
              D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE |
              D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_STATIC_KEEPING_BUFFER_BOUNDS_CHECKS;
          if (r.flags & ~kSamplerAllowed) return fail("invalid sampler range flags");
          const uint32_t desc_bits = r.flags & kSamplerAllowed;
          if ((desc_bits & (desc_bits - 1)) != 0) return fail("conflicting sampler descriptor range flags");
        } else {
          has_view = true;
          constexpr uint32_t kAllViewRangeFlags =
              D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE |
              D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC |
              D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_STATIC_KEEPING_BUFFER_BOUNDS_CHECKS;
          if (r.flags & ~kAllViewRangeFlags) return fail("unknown descriptor range flags");
          const uint32_t data_bits = r.flags & (D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE |
                                                D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE |
                                                D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC);
          if ((data_bits & (data_bits - 1)) != 0) return fail("conflicting DATA_* flags on descriptor range");
          const uint32_t desc_bits = r.flags & (D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE |
                                                D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_STATIC_KEEPING_BUFFER_BOUNDS_CHECKS);
          if ((desc_bits & (desc_bits - 1)) != 0) return fail("conflicting DESCRIPTORS_* flags on descriptor range");
          if ((r.flags & D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE) &&
              (r.flags & D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC))
            return fail("DESCRIPTORS_VOLATILE incompatible with DATA_STATIC");
        }
      }
      if (has_sampler && has_view) return fail("descriptor table mixes samplers and views");
      break;
    }
    case D3DMTL_ROOT_PARAM_CONSTANTS:
      cost += p.num_32bit_values;
      break;
    case D3DMTL_ROOT_PARAM_CBV:
    case D3DMTL_ROOT_PARAM_SRV:
    case D3DMTL_ROOT_PARAM_UAV:
      if (is_local) cost = (cost + 1ull) & ~1ull;
      cost += 2ull;
      break;
    default:
      return fail("invalid root parameter type");
    }
    if (cost > max_cost) return fail("root signature exceeds maximum size");
  }
  for (const auto &s : rs.samplers) {
    if (s.visibility > 7 || s.address_u < 1 || s.address_u > 5 || s.address_v < 1 || s.address_v > 5 ||
        s.address_w < 1 || s.address_w > 5)
      return fail("invalid static sampler");
  }
  struct RegSpan {
    uint32_t cls;
    uint32_t space;
    uint32_t lo;
    uint32_t hi;
    uint32_t vis;
  };
  std::vector<RegSpan> spans;
  spans.reserve(rs.params.size() + rs.ranges.size() + rs.samplers.size());
  auto add_span = [&](uint32_t cls, uint32_t space, uint32_t base, uint32_t count, uint32_t vis) -> bool {
    uint32_t hi = UINT32_MAX;
    if (count != UINT32_MAX) {
      if ((uint64_t)base + (uint64_t)count - 1ull > UINT32_MAX) return false;
      hi = base + count - 1u;
    }
    for (const auto &e : spans) {
      if (e.cls == cls && e.space == space && (e.vis == 0 || vis == 0 || e.vis == vis) &&
          e.lo <= hi && base <= e.hi)
        return false;
    }
    spans.push_back({cls, space, base, hi, vis});
    return true;
  };
  for (const auto &p : rs.params) {
    if (p.type == D3DMTL_ROOT_PARAM_CONSTANTS || p.type == D3DMTL_ROOT_PARAM_CBV) {
      if (!add_span(2u, p.register_space, p.shader_register, 1u, p.visibility))
        return fail("overlapping CBV/constants shader register binding");
    } else if (p.type == D3DMTL_ROOT_PARAM_SRV) {
      if (!add_span(0u, p.register_space, p.shader_register, 1u, p.visibility))
        return fail("overlapping SRV shader register binding");
    } else if (p.type == D3DMTL_ROOT_PARAM_UAV) {
      if (!add_span(1u, p.register_space, p.shader_register, 1u, p.visibility))
        return fail("overlapping UAV shader register binding");
    } else if (p.type == D3DMTL_ROOT_PARAM_TABLE) {
      for (uint32_t k = 0; k < p.num_ranges; k++) {
        const auto &r = rs.ranges[p.ranges + k];
        if (!add_span(r.type, r.register_space, r.base_register, r.num_descriptors, p.visibility))
          return fail("overlapping descriptor table shader register binding");
      }
    }
  }
  for (const auto &s : rs.samplers) {
    if (!add_span(3u, s.register_space, s.shader_register, 1u, s.visibility))
      return fail("overlapping static sampler shader register binding");
  }
  return true;
}

std::vector<uint8_t> build_dxbc_rts0_container(const ParsedRootSignature &rs, uint32_t version,
                                               const std::vector<uint32_t> *sampler_flags,
                                               const std::vector<uint32_t> *param_desc_flags) {
  const uint32_t ver = (version >= 1 && version <= 3) ? version : 2;
  std::vector<uint8_t> rts;
  auto push32 = [&](uint32_t v) {
    size_t o = rts.size();
    rts.resize(o + 4);
    memcpy(rts.data() + o, &v, 4);
  };
  auto put32 = [&](size_t o, uint32_t v) { memcpy(rts.data() + o, &v, 4); };

  const uint32_t np = (uint32_t)rs.params.size();
  const uint32_t ns = (uint32_t)rs.samplers.size();
  push32(ver);
  push32(np);
  const size_t poff_pos = rts.size();
  push32(24);
  push32(ns);
  const size_t soff_pos = rts.size();
  push32(0);
  push32(rs.flags);

  const size_t params_start = rts.size();
  put32(poff_pos, (uint32_t)params_start);
  rts.resize(params_start + (size_t)np * 12, 0);

  for (uint32_t i = 0; i < np; i++) {
    const auto &p = rs.params[i];
    const size_t hdr = params_start + (size_t)i * 12;
    const uint32_t payload = (uint32_t)rts.size();
    put32(hdr + 0, p.type);
    put32(hdr + 4, p.visibility);
    put32(hdr + 8, payload);
    if (p.type == D3DMTL_ROOT_PARAM_TABLE) {
      const uint32_t nr = p.num_ranges;
      push32(nr);
      const uint32_t roff = (uint32_t)(rts.size() + 4);
      push32(roff);
      for (uint32_t k = 0; k < nr; k++) {
        const auto &r = rs.ranges[p.ranges + k];
        push32(r.type);
        push32(r.num_descriptors);
        push32(r.base_register);
        push32(r.register_space);
        if (ver >= 2) push32(r.flags);
        push32(r.offset_from_table_start);
      }
    } else if (p.type == D3DMTL_ROOT_PARAM_CONSTANTS) {
      push32(p.shader_register);
      push32(p.register_space);
      push32(p.num_32bit_values);
    } else {
      push32(p.shader_register);
      push32(p.register_space);
      if (ver >= 2) {
        uint32_t df = (param_desc_flags && i < param_desc_flags->size()) ? (*param_desc_flags)[i] : 0u;
        push32(df);
      }
    }
  }

  const uint32_t soff = (uint32_t)rts.size();
  put32(soff_pos, soff);
  for (uint32_t i = 0; i < ns; i++) {
    const size_t at = rts.size();
    rts.resize(at + sizeof(d3dmtl_static_sampler));
    memcpy(rts.data() + at, &rs.samplers[i], sizeof(d3dmtl_static_sampler));
    if (ver >= 3) {
      uint32_t sf = (sampler_flags && i < sampler_flags->size()) ? (*sampler_flags)[i] : 0u;
      push32(sf);
    }
  }

  const uint32_t chunk_sz = (uint32_t)rts.size();
  const uint32_t total_sz = 36u + 8u + chunk_sz;
  std::vector<uint8_t> dxbc(total_sz, 0);
  memcpy(dxbc.data(), "DXBC", 4);
  uint32_t one = 1, off0 = 36;
  memcpy(dxbc.data() + 20, &one, 4);
  memcpy(dxbc.data() + 24, &total_sz, 4);
  memcpy(dxbc.data() + 28, &one, 4);
  memcpy(dxbc.data() + 32, &off0, 4);
  memcpy(dxbc.data() + 36, "RTS0", 4);
  memcpy(dxbc.data() + 40, &chunk_sz, 4);
  if (chunk_sz) memcpy(dxbc.data() + 44, rts.data(), chunk_sz);
  auto digest = compute_dxbc_retail_hash(dxbc.data(), dxbc.size());
  memcpy(dxbc.data() + 4, digest.data(), 16);
  return dxbc;
}

namespace {

struct RawRts0 {
  uint32_t version = 1;
  uint32_t flags = 0;
  struct Range {
    uint32_t type = 0, num = 0, base = 0, space = 0, flags = 0, offset = 0;
  };
  struct Param {
    uint32_t type = 0, vis = 0, reg = 0, space = 0, num32 = 0, desc_flags = 0;
    std::vector<Range> ranges;
  };
  struct Sampler {
    D3D12_STATIC_SAMPLER_DESC1 s1 = {};
  };
  std::vector<Param> params;
  std::vector<Sampler> samplers;
};

bool decode_rts0_full(const uint8_t *d, size_t n, RawRts0 &out) {
  auto u32 = [&](size_t off, uint32_t *v) {
    if (off + 4 > n) return false;
    memcpy(v, d + off, 4);
    return true;
  };
  uint32_t ver = 0, np = 0, poff = 0, ns = 0, soff = 0, fl = 0;
  if (!u32(0, &ver) || !u32(4, &np) || !u32(8, &poff) || !u32(12, &ns) || !u32(16, &soff) || !u32(20, &fl)) return false;
  if (ver < 1 || ver > 3 || (fl & ~0xfffu) != 0) return false;
  if (np > 0 && (poff < 24 || (uint64_t)poff + (uint64_t)np * 12 > n)) return false;
  out.version = ver;
  out.flags = fl;
  out.params.resize(np);
  for (uint32_t i = 0; i < np; i++) {
    uint32_t type = 0, vis = 0, payload = 0;
    if (!u32(poff + i * 12, &type) || !u32(poff + i * 12 + 4, &vis) || !u32(poff + i * 12 + 8, &payload)) return false;
    if (type > D3DMTL_ROOT_PARAM_UAV || vis > 7 || payload < 24) return false;
    auto &p = out.params[i];
    p.type = type;
    p.vis = vis;
    if (type == D3DMTL_ROOT_PARAM_TABLE) {
      uint32_t nr = 0, roff = 0;
      if (!u32(payload, &nr) || !u32(payload + 4, &roff)) return false;
      if (nr > 0 && roff < 24) return false;
      const size_t stride = ver == 1 ? 20 : 24;
      if ((uint64_t)roff + (uint64_t)nr * stride > n) return false;
      p.ranges.resize(nr);
      for (uint32_t k = 0; k < nr; k++) {
        const size_t o = roff + k * stride;
        auto &r = p.ranges[k];
        if (!u32(o, &r.type) || !u32(o + 4, &r.num) || !u32(o + 8, &r.base) || !u32(o + 12, &r.space)) return false;
        if (r.type > 3 || r.num == 0) return false;
        if (ver == 1) {
          if (!u32(o + 16, &r.offset)) return false;
          r.flags = (r.type == D3DMTL_RANGE_SAMPLER)
                        ? D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE
                        : (D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE);
        } else {
          if (!u32(o + 16, &r.flags) || !u32(o + 20, &r.offset)) return false;
        }
      }
    } else if (type == D3DMTL_ROOT_PARAM_CONSTANTS) {
      if (!u32(payload, &p.reg) || !u32(payload + 4, &p.space) || !u32(payload + 8, &p.num32)) return false;
    } else {
      if (!u32(payload, &p.reg) || !u32(payload + 4, &p.space)) return false;
      if (ver == 1) {
        p.desc_flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE;
      } else {
        if (!u32(payload + 8, &p.desc_flags)) return false;
      }
    }
  }
  const size_t sstride = ver >= 3 ? 56 : 52;
  if (ns > 0 && (soff < 24 || (uint64_t)soff + (uint64_t)ns * sstride > n)) return false;
  out.samplers.resize(ns);
  for (uint32_t i = 0; i < ns; i++) {
    memset(&out.samplers[i].s1, 0, sizeof(D3D12_STATIC_SAMPLER_DESC1));
    memcpy(&out.samplers[i].s1, d + soff + i * sstride, sstride);
  }
  return true;
}

struct VersionStorage {
  D3D12_VERSIONED_ROOT_SIGNATURE_DESC vdesc = {};
  std::vector<D3D12_ROOT_PARAMETER> params10;
  std::vector<D3D12_ROOT_PARAMETER1> params11;
  std::vector<std::vector<D3D12_DESCRIPTOR_RANGE>> ranges10;
  std::vector<std::vector<D3D12_DESCRIPTOR_RANGE1>> ranges11;
  std::vector<D3D12_STATIC_SAMPLER_DESC> samplers10;
  std::vector<D3D12_STATIC_SAMPLER_DESC1> samplers12;

  void build(const RawRts0 &raw, D3D_ROOT_SIGNATURE_VERSION target) {
    vdesc = {};
    vdesc.Version = target;
    if (target == D3D_ROOT_SIGNATURE_VERSION_1_0) {
      params10.resize(raw.params.size());
      ranges10.resize(raw.params.size());
      for (size_t i = 0; i < raw.params.size(); i++) {
        const auto &sp = raw.params[i];
        auto &dp = params10[i];
        memset(&dp, 0, sizeof(dp));
        dp.ParameterType = (D3D12_ROOT_PARAMETER_TYPE)sp.type;
        dp.ShaderVisibility = (D3D12_SHADER_VISIBILITY)sp.vis;
        if (sp.type == D3DMTL_ROOT_PARAM_TABLE) {
          ranges10[i].resize(sp.ranges.size());
          for (size_t k = 0; k < sp.ranges.size(); k++) {
            const auto &sr = sp.ranges[k];
            ranges10[i][k] = {(D3D12_DESCRIPTOR_RANGE_TYPE)sr.type, sr.num, sr.base, sr.space, sr.offset};
          }
          dp.DescriptorTable.NumDescriptorRanges = (UINT)ranges10[i].size();
          dp.DescriptorTable.pDescriptorRanges = ranges10[i].empty() ? nullptr : ranges10[i].data();
        } else if (sp.type == D3DMTL_ROOT_PARAM_CONSTANTS) {
          dp.Constants = {sp.reg, sp.space, sp.num32};
        } else {
          dp.Descriptor = {sp.reg, sp.space};
        }
      }
      samplers10.resize(raw.samplers.size());
      for (size_t i = 0; i < raw.samplers.size(); i++) {
        memcpy(&samplers10[i], &raw.samplers[i].s1, sizeof(D3D12_STATIC_SAMPLER_DESC));
      }
      vdesc.Desc_1_0.NumParameters = (UINT)params10.size();
      vdesc.Desc_1_0.pParameters = params10.empty() ? nullptr : params10.data();
      vdesc.Desc_1_0.NumStaticSamplers = (UINT)samplers10.size();
      vdesc.Desc_1_0.pStaticSamplers = samplers10.empty() ? nullptr : samplers10.data();
      vdesc.Desc_1_0.Flags = (D3D12_ROOT_SIGNATURE_FLAGS)raw.flags;
    } else {
      params11.resize(raw.params.size());
      ranges11.resize(raw.params.size());
      for (size_t i = 0; i < raw.params.size(); i++) {
        const auto &sp = raw.params[i];
        auto &dp = params11[i];
        memset(&dp, 0, sizeof(dp));
        dp.ParameterType = (D3D12_ROOT_PARAMETER_TYPE)sp.type;
        dp.ShaderVisibility = (D3D12_SHADER_VISIBILITY)sp.vis;
        if (sp.type == D3DMTL_ROOT_PARAM_TABLE) {
          ranges11[i].resize(sp.ranges.size());
          for (size_t k = 0; k < sp.ranges.size(); k++) {
            const auto &sr = sp.ranges[k];
            ranges11[i][k] = {(D3D12_DESCRIPTOR_RANGE_TYPE)sr.type, sr.num, sr.base, sr.space,
                              (D3D12_DESCRIPTOR_RANGE_FLAGS)sr.flags, sr.offset};
          }
          dp.DescriptorTable.NumDescriptorRanges = (UINT)ranges11[i].size();
          dp.DescriptorTable.pDescriptorRanges = ranges11[i].empty() ? nullptr : ranges11[i].data();
        } else if (sp.type == D3DMTL_ROOT_PARAM_CONSTANTS) {
          dp.Constants = {sp.reg, sp.space, sp.num32};
        } else {
          dp.Descriptor = {sp.reg, sp.space, (D3D12_ROOT_DESCRIPTOR_FLAGS)sp.desc_flags};
        }
      }
      if (target == D3D_ROOT_SIGNATURE_VERSION_1_1) {
        samplers10.resize(raw.samplers.size());
        for (size_t i = 0; i < raw.samplers.size(); i++)
          memcpy(&samplers10[i], &raw.samplers[i].s1, sizeof(D3D12_STATIC_SAMPLER_DESC));
        vdesc.Desc_1_1.NumParameters = (UINT)params11.size();
        vdesc.Desc_1_1.pParameters = params11.empty() ? nullptr : params11.data();
        vdesc.Desc_1_1.NumStaticSamplers = (UINT)samplers10.size();
        vdesc.Desc_1_1.pStaticSamplers = samplers10.empty() ? nullptr : samplers10.data();
        vdesc.Desc_1_1.Flags = (D3D12_ROOT_SIGNATURE_FLAGS)raw.flags;
      } else {
        samplers12.resize(raw.samplers.size());
        for (size_t i = 0; i < raw.samplers.size(); i++) samplers12[i] = raw.samplers[i].s1;
        vdesc.Desc_1_2.NumParameters = (UINT)params11.size();
        vdesc.Desc_1_2.pParameters = params11.empty() ? nullptr : params11.data();
        vdesc.Desc_1_2.NumStaticSamplers = (UINT)samplers12.size();
        vdesc.Desc_1_2.pStaticSamplers = samplers12.empty() ? nullptr : samplers12.data();
        vdesc.Desc_1_2.Flags = (D3D12_ROOT_SIGNATURE_FLAGS)raw.flags;
      }
    }
  }
};

class RootSigDeserializer10 final
    : public ComObject<ID3D12RootSignatureDeserializer, ID3D12RootSignatureDeserializer> {
public:
  explicit RootSigDeserializer10(const RawRts0 &raw) { store_.build(raw, D3D_ROOT_SIGNATURE_VERSION_1_0); }
  const D3D12_ROOT_SIGNATURE_DESC *STDMETHODCALLTYPE GetRootSignatureDesc() override {
    return &store_.vdesc.Desc_1_0;
  }

private:
  VersionStorage store_;
};

class VersionedRootSigDeserializer final
    : public ComObject<ID3D12VersionedRootSignatureDeserializer, ID3D12VersionedRootSignatureDeserializer> {
public:
  explicit VersionedRootSigDeserializer(const RawRts0 &raw) : raw_(raw) {
    D3D_ROOT_SIGNATURE_VERSION native_ver =
        raw.version == 1 ? D3D_ROOT_SIGNATURE_VERSION_1_0
                         : (raw.version == 2 ? D3D_ROOT_SIGNATURE_VERSION_1_1 : D3D_ROOT_SIGNATURE_VERSION_1_2);
    auto &ns = slot_ref(native_ver);
    ns = std::make_unique<VersionStorage>();
    ns->build(raw_, native_ver);
    unconverted_ = &ns->vdesc;
  }
  HRESULT STDMETHODCALLTYPE GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION ver,
                                                          const D3D12_VERSIONED_ROOT_SIGNATURE_DESC **ppDesc) override {
    if (!ppDesc) return E_INVALIDARG;
    *ppDesc = nullptr;
    if (ver != D3D_ROOT_SIGNATURE_VERSION_1_0 && ver != D3D_ROOT_SIGNATURE_VERSION_1_1 &&
        ver != D3D_ROOT_SIGNATURE_VERSION_1_2)
      return E_INVALIDARG;
    std::lock_guard<std::mutex> g(lock_);
    std::unique_ptr<VersionStorage> &s = slot_ref(ver);
    if (!s) {
      s = std::make_unique<VersionStorage>();
      s->build(raw_, ver);
    }
    *ppDesc = &s->vdesc;
    return S_OK;
  }
  const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *STDMETHODCALLTYPE GetUnconvertedRootSignatureDesc() override {
    return unconverted_;
  }

private:
  std::unique_ptr<VersionStorage> &slot_ref(D3D_ROOT_SIGNATURE_VERSION v) {
    return slots_[v == D3D_ROOT_SIGNATURE_VERSION_1_0 ? 0 : (v == D3D_ROOT_SIGNATURE_VERSION_1_1 ? 1 : 2)];
  }
  RawRts0 raw_;
  std::mutex lock_;
  std::unique_ptr<VersionStorage> slots_[3];
  const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *unconverted_ = nullptr;
};

HRESULT make_rs_blobs(const std::vector<uint8_t> &data, ID3DBlob **ppBlob, ID3DBlob **ppError, const char *err) {
  if (ppBlob) *ppBlob = nullptr;
  if (ppError) *ppError = nullptr;
  if (err) {
    if (ppError) *ppError = new Blob(err, strlen(err) + 1);
    return E_INVALIDARG;
  }
  if (!ppBlob) return E_INVALIDARG;
  *ppBlob = new Blob(data.data(), data.size());
  return S_OK;
}

template <class ParamT>
bool extract_params(UINT n, const ParamT *ps, ParsedRootSignature &rs, std::vector<uint32_t> &desc_flags,
                    const char **err) {
  if (n > 0 && !ps) {
    *err = "null pParameters with non-zero NumParameters";
    return false;
  }
  rs.params.resize(n);
  desc_flags.assign(n, 0);
  for (UINT i = 0; i < n; i++) {
    const ParamT &p = ps[i];
    auto &q = rs.params[i];
    memset(&q, 0, sizeof(q));
    q.type = p.ParameterType;
    q.visibility = p.ShaderVisibility;
    if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
      if (p.DescriptorTable.NumDescriptorRanges > 0 && !p.DescriptorTable.pDescriptorRanges) {
        *err = "null pDescriptorRanges";
        return false;
      }
      q.num_ranges = p.DescriptorTable.NumDescriptorRanges;
      q.ranges = rs.ranges.size();
      for (UINT k = 0; k < q.num_ranges; k++) {
        const auto &r = p.DescriptorTable.pDescriptorRanges[k];
        uint32_t fl = 0;
        if constexpr (std::is_same_v<ParamT, D3D12_ROOT_PARAMETER1>) fl = r.Flags;
        rs.ranges.push_back({(uint32_t)r.RangeType, r.NumDescriptors, r.BaseShaderRegister, r.RegisterSpace,
                             r.OffsetInDescriptorsFromTableStart, fl});
      }
    } else if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
      q.shader_register = p.Constants.ShaderRegister;
      q.register_space = p.Constants.RegisterSpace;
      q.num_32bit_values = p.Constants.Num32BitValues;
    } else if (p.ParameterType <= D3D12_ROOT_PARAMETER_TYPE_UAV) {
      q.shader_register = p.Descriptor.ShaderRegister;
      q.register_space = p.Descriptor.RegisterSpace;
      if constexpr (std::is_same_v<ParamT, D3D12_ROOT_PARAMETER1>) {
        desc_flags[i] = p.Descriptor.Flags;
        const uint32_t db = desc_flags[i] & (D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE |
                                             D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE |
                                             D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC);
        if ((db & (db - 1)) != 0 || (desc_flags[i] & ~0xeu) != 0) {
          *err = "invalid root descriptor flags";
          return false;
        }
      }
    } else {
      *err = "invalid root parameter type";
      return false;
    }
  }
  return true;
}

}

HRESULT serialize_versioned_rootsig_impl(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *pDesc, ID3DBlob **ppBlob,
                                         ID3DBlob **ppErrorBlob) {
  if (!pDesc) return make_rs_blobs({}, ppBlob, ppErrorBlob, "null root signature description");
  ParsedRootSignature rs;
  std::vector<uint32_t> desc_flags;
  std::vector<uint32_t> sampler_flags;
  const char *err = nullptr;
  uint32_t ver = 0;
  if (pDesc->Version == D3D_ROOT_SIGNATURE_VERSION_1_0) {
    ver = 1;
    const auto &d = pDesc->Desc_1_0;
    if (d.NumStaticSamplers > 0 && !d.pStaticSamplers) return make_rs_blobs({}, ppBlob, ppErrorBlob, "null static samplers");
    rs.flags = d.Flags;
    if (!extract_params(d.NumParameters, d.pParameters, rs, desc_flags, &err))
      return make_rs_blobs({}, ppBlob, ppErrorBlob, err);
    rs.samplers.resize(d.NumStaticSamplers);
    for (UINT i = 0; i < d.NumStaticSamplers; i++) memcpy(&rs.samplers[i], &d.pStaticSamplers[i], sizeof(d3dmtl_static_sampler));
  } else if (pDesc->Version == D3D_ROOT_SIGNATURE_VERSION_1_1) {
    ver = 2;
    const auto &d = pDesc->Desc_1_1;
    if (d.NumStaticSamplers > 0 && !d.pStaticSamplers) return make_rs_blobs({}, ppBlob, ppErrorBlob, "null static samplers");
    rs.flags = d.Flags;
    if (!extract_params(d.NumParameters, d.pParameters, rs, desc_flags, &err))
      return make_rs_blobs({}, ppBlob, ppErrorBlob, err);
    rs.samplers.resize(d.NumStaticSamplers);
    for (UINT i = 0; i < d.NumStaticSamplers; i++) memcpy(&rs.samplers[i], &d.pStaticSamplers[i], sizeof(d3dmtl_static_sampler));
  } else if (pDesc->Version == D3D_ROOT_SIGNATURE_VERSION_1_2) {
    ver = 3;
    const auto &d = pDesc->Desc_1_2;
    if (d.NumStaticSamplers > 0 && !d.pStaticSamplers) return make_rs_blobs({}, ppBlob, ppErrorBlob, "null static samplers");
    rs.flags = d.Flags;
    if (!extract_params(d.NumParameters, d.pParameters, rs, desc_flags, &err))
      return make_rs_blobs({}, ppBlob, ppErrorBlob, err);
    rs.samplers.resize(d.NumStaticSamplers);
    sampler_flags.resize(d.NumStaticSamplers);
    for (UINT i = 0; i < d.NumStaticSamplers; i++) {
      memcpy(&rs.samplers[i], &d.pStaticSamplers[i], sizeof(d3dmtl_static_sampler));
      sampler_flags[i] = d.pStaticSamplers[i].Flags;
    }
  } else {
    return make_rs_blobs({}, ppBlob, ppErrorBlob, "unsupported root signature version");
  }
  if ((rs.flags & ~0xfffu) != 0) return make_rs_blobs({}, ppBlob, ppErrorBlob, "invalid root signature flags");
  if (!validate_parsed_root_signature(rs, ver, &err)) return make_rs_blobs({}, ppBlob, ppErrorBlob, err);
  return make_rs_blobs(build_dxbc_rts0_container(rs, ver, &sampler_flags, &desc_flags), ppBlob, ppErrorBlob, nullptr);
}

HRESULT create_rootsig_deserializer_impl(const void *data, SIZE_T size, REFIID riid, void **ppv, bool versioned) {
  if (ppv) *ppv = nullptr;
  if (!data || !size || !ppv) return E_INVALIDARG;
  RawRts0 raw;
  const auto *b = static_cast<const uint8_t *>(data);
  if (size >= sizeof(RootSigBlobHeader) && memcmp(b, kRootSigBlobMagic, 4) == 0) {
    std::vector<uint8_t> copy(b, b + size);
    ParsedRootSignature prs;
    if (!parse_d3mr(copy, prs)) return E_INVALIDARG;
    auto dxbc = build_dxbc_rts0_container(prs, 2);
    size_t rsz = 0;
    const uint8_t *rts0 = find_rts0(dxbc.data(), dxbc.size(), &rsz);
    if (!rts0 || !decode_rts0_full(rts0, rsz, raw)) return E_INVALIDARG;
  } else {
    if (!validate_dxbc_container(b, size, true)) return E_INVALIDARG;
    size_t rsz = 0;
    const uint8_t *rts0 = find_rts0(b, size, &rsz);
    if (!rts0) {
      RdatRsLookup st = extract_rootsig_from_rdat(b, size, nullptr, &rts0, &rsz);
      if (st == RdatRsLookup::Ambiguous) return E_INVALIDARG;
      if (st != RdatRsLookup::Ok || !rts0) return E_FAIL;
    }
    if (!decode_rts0_full(rts0, rsz, raw)) return E_INVALIDARG;
  }
  if (versioned) {
    auto *obj = new VersionedRootSigDeserializer(raw);
    HRESULT hr = obj->QueryInterface(riid, ppv);
    obj->Release();
    return hr;
  }
  auto *obj = new RootSigDeserializer10(raw);
  HRESULT hr = obj->QueryInterface(riid, ppv);
  obj->Release();
  return hr;
}

namespace {
inline constexpr GUID kExpShaderModelsGuid = {
    0x76f5573e, 0xf13a, 0x40f5, {0xb2, 0x97, 0x81, 0xce, 0x9e, 0x18, 0x93, 0x3f}};

class DeviceConfigurationTearoff final : public ID3D12DeviceConfiguration1 {
public:
  explicit DeviceConfigurationTearoff(Device *dev) : dev_(dev) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
    return dev_->QueryInterface(riid, ppv);
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return dev_->AddRef(); }
  ULONG STDMETHODCALLTYPE Release() override { return dev_->Release(); }
#if defined(_MSC_VER) || !defined(_WIN32)
  D3D12_DEVICE_CONFIGURATION_DESC STDMETHODCALLTYPE GetDesc() override {
    D3D12_DEVICE_CONFIGURATION_DESC d = {};
    d.SDKVersion = 614;
    d.NumEnabledExperimentalFeatures = dev_->experimental_shaders() ? 1u : 0u;
    return d;
  }
#else
  D3D12_DEVICE_CONFIGURATION_DESC *STDMETHODCALLTYPE GetDesc(D3D12_DEVICE_CONFIGURATION_DESC *RetVal) override {
    *RetVal = {};
    RetVal->SDKVersion = 614;
    RetVal->NumEnabledExperimentalFeatures = dev_->experimental_shaders() ? 1u : 0u;
    return RetVal;
  }
#endif
  HRESULT STDMETHODCALLTYPE GetEnabledExperimentalFeatures(GUID *pGuids, UINT NumGuids) override {
    const UINT n = dev_->experimental_shaders() ? 1u : 0u;
    if (NumGuids < n || (n > 0 && !pGuids)) return E_INVALIDARG;
    if (n > 0) pGuids[0] = kExpShaderModelsGuid;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SerializeVersionedRootSignature(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *pDesc,
                                                            ID3DBlob **ppResult, ID3DBlob **ppError) override {
    return serialize_versioned_rootsig_impl(pDesc, ppResult, ppError);
  }
  HRESULT STDMETHODCALLTYPE CreateVersionedRootSignatureDeserializer(const void *pBlob, SIZE_T Size, REFIID riid,
                                                                     void **ppvDeserializer) override {
    return create_rootsig_deserializer_impl(pBlob, Size, riid, ppvDeserializer, true);
  }
  HRESULT STDMETHODCALLTYPE CreateVersionedRootSignatureDeserializerFromSubobjectInLibrary(
      const void *pLibraryBlob, SIZE_T Size, LPCWSTR pSubobjectName, REFIID riid, void **ppvDeserializer) override {
    if (ppvDeserializer) *ppvDeserializer = nullptr;
    if (!pLibraryBlob || Size < 32 || !ppvDeserializer) return E_INVALIDARG;
    if (!validate_dxbc_container(pLibraryBlob, Size, true)) return E_INVALIDARG;
    const uint8_t *rts0 = nullptr;
    size_t rsz = 0;
    RdatRsLookup st = extract_rootsig_from_rdat(static_cast<const uint8_t *>(pLibraryBlob), Size, pSubobjectName,
                                                &rts0, &rsz);
    if (st != RdatRsLookup::Ok || !rts0) return E_INVALIDARG;
    auto wrapped = wrap_rts0_in_dxbc(rts0, rsz);
    return create_rootsig_deserializer_impl(wrapped.data(), wrapped.size(), riid, ppvDeserializer, true);
  }

private:
  Device *dev_;
};

std::mutex &dev_cfg_lock() {
  static auto *m = new std::mutex;
  return *m;
}
std::unordered_map<Device *, std::unique_ptr<DeviceConfigurationTearoff>> &dev_cfg_map() {
  static auto *m = new std::unordered_map<Device *, std::unique_ptr<DeviceConfigurationTearoff>>;
  return *m;
}
}

ID3D12DeviceConfiguration1 *get_device_configuration_tearoff(Device *dev) {
  std::lock_guard<std::mutex> g(dev_cfg_lock());
  auto &p = dev_cfg_map()[dev];
  if (!p) p = std::make_unique<DeviceConfigurationTearoff>(dev);
  return p.get();
}

void destroy_device_configuration_tearoff(Device *dev) {
  std::lock_guard<std::mutex> g(dev_cfg_lock());
  dev_cfg_map().erase(dev);
}

}
