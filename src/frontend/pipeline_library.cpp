#include "frontend.hpp"
#include "dxbc_validate.hpp"

#include <cstring>

#ifndef D3D12_ERROR_DRIVER_VERSION_MISMATCH
#define D3D12_ERROR_DRIVER_VERSION_MISMATCH ((HRESULT)0x887E0002L)
#endif

namespace d3d12mtl {

namespace {

struct Fnv1a {
  uint64_t h = 14695981039346656037ull;
  void add(const void *p, size_t n) {
    const auto *b = static_cast<const uint8_t *>(p);
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
  }
  template <class T> void val(const T &v) { add(&v, sizeof(v)); }
  void bc(const D3D12_SHADER_BYTECODE &s) {
    const size_t eff = (s.pShaderBytecode && s.BytecodeLength) ? dxbc_effective_size(s.pShaderBytecode, s.BytecodeLength) : 0;
    val(eff);
    if (s.pShaderBytecode && eff) add(s.pShaderBytecode, eff);
  }
  void rs(ID3D12RootSignature *sig) {
    if (!sig) { uint32_t z = 0; val(z); return; }
    auto *r = static_cast<RootSignature *>(sig);
    uint32_t np = (uint32_t)r->params().size(), nr = (uint32_t)r->ranges().size();
    val(np); val(nr);
    if (np) add(r->params().data(), np * sizeof(d3dmtl_root_param));
    if (nr) add(r->ranges().data(), nr * sizeof(d3dmtl_descriptor_range));
  }
};

}

uint64_t PipelineState::compute_compute_fingerprint(const D3D12_COMPUTE_PIPELINE_STATE_DESC &d) {
  Fnv1a f;
  f.val((uint8_t)2);
  f.rs(d.pRootSignature);
  f.bc(d.CS);
  f.val(d.NodeMask);
  f.val(d.Flags);
  return f.h;
}

uint64_t PipelineState::compute_graphics_fingerprint(const D3D12_GRAPHICS_PIPELINE_STATE_DESC &d,
                                                     const D3D12_SHADER_BYTECODE &as, const D3D12_SHADER_BYTECODE &ms,
                                                     bool indep_stencil, uint8_t back_sread, uint8_t back_swrite,
                                                     bool depth_bounds) {
  Fnv1a f;
  f.val((uint8_t)1);
  f.rs(d.pRootSignature);
  f.bc(d.VS); f.bc(d.PS); f.bc(d.DS); f.bc(d.HS); f.bc(d.GS); f.bc(as); f.bc(ms);
  f.val(d.StreamOutput.NumEntries);
  if (d.StreamOutput.NumEntries && d.StreamOutput.pSODeclaration) {
    for (UINT i = 0; i < d.StreamOutput.NumEntries; i++) {
      const auto &e = d.StreamOutput.pSODeclaration[i];
      f.val(e.Stream);
      if (e.SemanticName) { f.val((uint8_t)1); f.add(e.SemanticName, strlen(e.SemanticName) + 1); }
      else f.val((uint8_t)0);
      f.val(e.SemanticIndex); f.val(e.StartComponent); f.val(e.ComponentCount); f.val(e.OutputSlot);
    }
  }
  f.val(d.StreamOutput.NumStrides);
  if (d.StreamOutput.NumStrides && d.StreamOutput.pBufferStrides) {
    for (UINT i = 0; i < d.StreamOutput.NumStrides; i++) f.val(d.StreamOutput.pBufferStrides[i]);
  }
  f.val(d.StreamOutput.RasterizedStream);
  f.val(d.BlendState.AlphaToCoverageEnable);
  f.val(d.BlendState.IndependentBlendEnable);
  const UINT blend_n = d.BlendState.IndependentBlendEnable ? std::min<UINT>(d.NumRenderTargets, 8u) : 1u;
  for (UINT i = 0; i < blend_n; i++) {
    const auto &b = d.BlendState.RenderTarget[i];
    f.val(b.BlendEnable); f.val(b.LogicOpEnable); f.val(b.SrcBlend); f.val(b.DestBlend); f.val(b.BlendOp);
    f.val(b.SrcBlendAlpha); f.val(b.DestBlendAlpha); f.val(b.BlendOpAlpha); f.val(b.LogicOp); f.val(b.RenderTargetWriteMask);
  }
  f.val(d.SampleMask);
  {
    const auto &r = d.RasterizerState;
    f.val(r.FillMode); f.val(r.CullMode); f.val(r.FrontCounterClockwise); f.val(r.DepthBias);
    f.val(r.DepthBiasClamp); f.val(r.SlopeScaledDepthBias); f.val(r.DepthClipEnable);
    f.val(r.MultisampleEnable); f.val(r.AntialiasedLineEnable); f.val(r.ForcedSampleCount); f.val(r.ConservativeRaster);
  }
  {
    const auto &ds = d.DepthStencilState;
    f.val(ds.DepthEnable); f.val(ds.DepthWriteMask); f.val(ds.DepthFunc);
    f.val(ds.StencilEnable); f.val(ds.StencilReadMask); f.val(ds.StencilWriteMask);
    f.val(ds.FrontFace.StencilFailOp); f.val(ds.FrontFace.StencilDepthFailOp);
    f.val(ds.FrontFace.StencilPassOp); f.val(ds.FrontFace.StencilFunc);
    f.val(ds.BackFace.StencilFailOp); f.val(ds.BackFace.StencilDepthFailOp);
    f.val(ds.BackFace.StencilPassOp); f.val(ds.BackFace.StencilFunc);
  }
  f.val((uint8_t)(depth_bounds ? 1 : 0));
  f.val(indep_stencil ? back_sread : d.DepthStencilState.StencilReadMask);
  f.val(indep_stencil ? back_swrite : d.DepthStencilState.StencilWriteMask);
  f.val(d.InputLayout.NumElements);
  for (UINT i = 0; i < d.InputLayout.NumElements && d.InputLayout.pInputElementDescs; i++) {
    const auto &e = d.InputLayout.pInputElementDescs[i];
    if (e.SemanticName) { f.val((uint8_t)1); f.add(e.SemanticName, strlen(e.SemanticName) + 1); }
    else f.val((uint8_t)0);
    f.val(e.SemanticIndex); f.val(e.Format); f.val(e.InputSlot);
    f.val(e.AlignedByteOffset); f.val(e.InputSlotClass); f.val(e.InstanceDataStepRate);
  }
  f.val(d.IBStripCutValue);
  f.val(d.PrimitiveTopologyType);
  f.val(d.NumRenderTargets);
  for (UINT i = 0; i < std::min<UINT>(d.NumRenderTargets, 8u); i++) f.val(d.RTVFormats[i]);
  f.val(d.DSVFormat);
  f.val(d.SampleDesc.Count); f.val(d.SampleDesc.Quality);
  f.val(d.NodeMask);
  f.val(d.Flags);
  return f.h;
}

HRESULT STDMETHODCALLTYPE PipelineState::GetCachedBlob(ID3DBlob **ppBlob) {
  if (!ppBlob) return E_INVALIDARG;
  uint64_t payload[2] = {kCachedPsoMagic, desc_fingerprint_};
  *ppBlob = new Blob(payload, sizeof(payload));
  return S_OK;
}

HRESULT STDMETHODCALLTYPE Device::CreatePipelineLibrary(const void *blob, SIZE_T size, REFIID riid, void **ppv) {
  if (ppv) *ppv = nullptr;
  if (size && !blob) return E_INVALIDARG;
  if (FAILED(GetDeviceRemovedReason())) return GetDeviceRemovedReason();
  auto *lib = new PipelineLibrary(this, blob, size);
  HRESULT hr = lib->init();
  if (FAILED(hr)) {
    lib->Release();
    return hr;
  }
  if (!ppv) {
    lib->Release();
    return S_FALSE;
  }
  hr = lib->QueryInterface(riid, ppv);
  lib->Release();
  return hr;
}

HRESULT PipelineLibrary::init() {
  if (init_blob_.empty()) return S_OK;
  if (init_blob_.size() < sizeof(kMagic) + sizeof(uint32_t)) return D3D12_ERROR_DRIVER_VERSION_MISMATCH;
  uint64_t magic = 0;
  uint32_t count = 0;
  memcpy(&magic, init_blob_.data(), sizeof(magic));
  if (magic != kMagic) return D3D12_ERROR_DRIVER_VERSION_MISMATCH;
  memcpy(&count, init_blob_.data() + sizeof(magic), sizeof(count));
  size_t pos = sizeof(magic) + sizeof(count);
  for (uint32_t i = 0; i < count; i++) {
    if (pos + 4 + 1 + 8 > init_blob_.size()) return E_INVALIDARG;
    uint32_t chars = 0;
    memcpy(&chars, init_blob_.data() + pos, 4);
    pos += 4;
    if (chars > (1u << 16) || pos + (size_t)chars * sizeof(wchar_t) + 9 > init_blob_.size()) return E_INVALIDARG;
    std::wstring name;
    name.resize(chars);
    if (chars) memcpy(&name[0], init_blob_.data() + pos, (size_t)chars * sizeof(wchar_t));
    pos += (size_t)chars * sizeof(wchar_t);
    uint8_t kind = init_blob_[pos++];
    uint64_t fp = 0;
    memcpy(&fp, init_blob_.data() + pos, 8);
    pos += 8;
    if ((kind != 1 && kind != 2) || entries_.count(name)) return E_INVALIDARG;
    entries_[std::move(name)] = {kind, fp, nullptr};
  }
  if (pos != init_blob_.size()) return E_INVALIDARG;
  init_blob_.clear();
  return S_OK;
}

PipelineLibrary::~PipelineLibrary() {
  for (auto &e : entries_)
    if (e.second.pso) e.second.pso->Release();
}

HRESULT STDMETHODCALLTYPE PipelineLibrary::StorePipeline(LPCWSTR name, ID3D12PipelineState *pso) {
  if (!name || !pso) return E_INVALIDARG;
  auto *p = static_cast<PipelineState *>(pso);
  const uint8_t kind = p->is_compute() ? 2u : 1u;
  const uint64_t fp = p->desc_fingerprint();
  std::lock_guard<std::mutex> g(lock_);
  std::wstring key(name);
  if (entries_.count(key)) return E_INVALIDARG;
  pso->AddRef();
  entries_[std::move(key)] = {kind, fp, pso};
  return S_OK;
}

HRESULT STDMETHODCALLTYPE PipelineLibrary::LoadGraphicsPipeline(LPCWSTR name,
                                                                const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
                                                                REFIID riid, void **ppv) {
  if (ppv) *ppv = nullptr;
  if (!name || !desc || !ppv) return E_INVALIDARG;
  if ((desc->InputLayout.NumElements && !desc->InputLayout.pInputElementDescs) ||
      (desc->StreamOutput.NumEntries && !desc->StreamOutput.pSODeclaration) ||
      (desc->StreamOutput.NumStrides && !desc->StreamOutput.pBufferStrides) ||
      (desc->VS.BytecodeLength && !desc->VS.pShaderBytecode) ||
      (desc->PS.BytecodeLength && !desc->PS.pShaderBytecode) ||
      (desc->GS.BytecodeLength && !desc->GS.pShaderBytecode) ||
      (desc->HS.BytecodeLength && !desc->HS.pShaderBytecode) ||
      (desc->DS.BytecodeLength && !desc->DS.pShaderBytecode))
    return E_INVALIDARG;
  const bool empty_probe = !desc->VS.BytecodeLength && !desc->PS.BytecodeLength && !desc->GS.BytecodeLength &&
                           !desc->HS.BytecodeLength && !desc->DS.BytecodeLength;
  const uint64_t want_fp = PipelineState::compute_graphics_fingerprint(*desc, {}, {});
  ID3D12PipelineState *cached = nullptr;
  {
    std::lock_guard<std::mutex> g(lock_);
    auto it = entries_.find(name);
    if (it == entries_.end() || it->second.kind != 1u) return E_INVALIDARG;
    if (!(empty_probe && it->second.pso) && it->second.fingerprint != want_fp) return E_INVALIDARG;
    if (it->second.pso) {
      cached = it->second.pso;
      cached->AddRef();
    }
  }
  if (cached) {
    HRESULT hr = cached->QueryInterface(riid, ppv);
    cached->Release();
    return hr;
  }
  D3D12_GRAPHICS_PIPELINE_STATE_DESC clean = *desc;
  clean.CachedPSO = {};
  ID3D12PipelineState *fresh = nullptr;
  HRESULT hr = device()->CreateGraphicsPipelineState(&clean, __uuidof(ID3D12PipelineState), (void **)&fresh);
  if (FAILED(hr) || !fresh) return hr;
  {
    std::lock_guard<std::mutex> g(lock_);
    auto it = entries_.find(name);
    if (it != entries_.end() && !it->second.pso) {
      fresh->AddRef();
      it->second.pso = fresh;
    }
  }
  hr = fresh->QueryInterface(riid, ppv);
  fresh->Release();
  return hr;
}

HRESULT STDMETHODCALLTYPE PipelineLibrary::LoadComputePipeline(LPCWSTR name,
                                                               const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc,
                                                               REFIID riid, void **ppv) {
  if (ppv) *ppv = nullptr;
  if (!name || !desc || !ppv) return E_INVALIDARG;
  if (desc->CS.BytecodeLength && !desc->CS.pShaderBytecode) return E_INVALIDARG;
  const uint64_t want_fp = PipelineState::compute_compute_fingerprint(*desc);
  ID3D12PipelineState *cached = nullptr;
  {
    std::lock_guard<std::mutex> g(lock_);
    auto it = entries_.find(name);
    if (it == entries_.end() || it->second.kind != 2u || it->second.fingerprint != want_fp) return E_INVALIDARG;
    if (it->second.pso) {
      cached = it->second.pso;
      cached->AddRef();
    }
  }
  if (cached) {
    HRESULT hr = cached->QueryInterface(riid, ppv);
    cached->Release();
    return hr;
  }
  D3D12_COMPUTE_PIPELINE_STATE_DESC clean = *desc;
  clean.CachedPSO = {};
  ID3D12PipelineState *fresh = nullptr;
  HRESULT hr = device()->CreateComputePipelineState(&clean, __uuidof(ID3D12PipelineState), (void **)&fresh);
  if (FAILED(hr) || !fresh) return hr;
  {
    std::lock_guard<std::mutex> g(lock_);
    auto it = entries_.find(name);
    if (it != entries_.end() && !it->second.pso) {
      fresh->AddRef();
      it->second.pso = fresh;
    }
  }
  hr = fresh->QueryInterface(riid, ppv);
  fresh->Release();
  return hr;
}

HRESULT STDMETHODCALLTYPE PipelineLibrary::LoadPipeline(LPCWSTR name, const D3D12_PIPELINE_STATE_STREAM_DESC *desc,
                                                        REFIID riid, void **ppv) {
  if (ppv) *ppv = nullptr;
  if (!name || !desc || !ppv) return E_INVALIDARG;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC g = {};
  D3D12_COMPUTE_PIPELINE_STATE_DESC c = {};
  D3D12_SHADER_BYTECODE as = {}, ms = {};
  bool compute = false, indep_stencil = false, depth_bounds = false;
  uint8_t back_sr = 0xff, back_sw = 0xff;
  HRESULT hr = device()->parse_pipeline_stream(desc, g, c, as, ms, compute, &indep_stencil, &back_sr, &back_sw, &depth_bounds);
  if (FAILED(hr)) return hr;
  const uint8_t want_kind = compute ? 2u : 1u;
  const uint64_t want_fp =
      compute ? PipelineState::compute_compute_fingerprint(c)
              : PipelineState::compute_graphics_fingerprint(g, as, ms, indep_stencil, back_sr, back_sw, depth_bounds);
  ID3D12PipelineState *cached = nullptr;
  {
    std::lock_guard<std::mutex> lk(lock_);
    auto it = entries_.find(name);
    if (it == entries_.end() || it->second.kind != want_kind || it->second.fingerprint != want_fp) return E_INVALIDARG;
    if (it->second.pso) {
      cached = it->second.pso;
      cached->AddRef();
    }
  }
  if (cached) {
    hr = cached->QueryInterface(riid, ppv);
    cached->Release();
    return hr;
  }
  ID3D12PipelineState *fresh = nullptr;
  hr = device()->CreatePipelineState(desc, __uuidof(ID3D12PipelineState), (void **)&fresh);
  if (FAILED(hr) || !fresh) return hr;
  {
    std::lock_guard<std::mutex> lk(lock_);
    auto it = entries_.find(name);
    if (it != entries_.end() && !it->second.pso) {
      fresh->AddRef();
      it->second.pso = fresh;
    }
  }
  hr = fresh->QueryInterface(riid, ppv);
  fresh->Release();
  return hr;
}

SIZE_T STDMETHODCALLTYPE PipelineLibrary::GetSerializedSize() {
  std::lock_guard<std::mutex> g(lock_);
  SIZE_T total = sizeof(kMagic) + sizeof(uint32_t);
  for (const auto &kv : entries_) {
    total += sizeof(uint32_t) + kv.first.size() * sizeof(wchar_t) + 1 + sizeof(uint64_t);
  }
  return total;
}

HRESULT STDMETHODCALLTYPE PipelineLibrary::Serialize(void *data, SIZE_T size) {
  std::lock_guard<std::mutex> g(lock_);
  SIZE_T need = sizeof(kMagic) + sizeof(uint32_t);
  for (const auto &kv : entries_) {
    need += sizeof(uint32_t) + kv.first.size() * sizeof(wchar_t) + 1 + sizeof(uint64_t);
  }
  if (!data || size < need) return E_INVALIDARG;
  auto *w = static_cast<uint8_t *>(data);
  memcpy(w, &kMagic, sizeof(kMagic));
  w += sizeof(kMagic);
  const uint32_t count = (uint32_t)entries_.size();
  memcpy(w, &count, sizeof(count));
  w += sizeof(count);
  for (const auto &kv : entries_) {
    const uint32_t chars = (uint32_t)kv.first.size();
    memcpy(w, &chars, sizeof(chars));
    w += sizeof(chars);
    if (chars) {
      memcpy(w, kv.first.data(), (size_t)chars * sizeof(wchar_t));
      w += (size_t)chars * sizeof(wchar_t);
    }
    *w++ = kv.second.kind;
    memcpy(w, &kv.second.fingerprint, sizeof(uint64_t));
    w += sizeof(uint64_t);
  }
  return S_OK;
}

}
