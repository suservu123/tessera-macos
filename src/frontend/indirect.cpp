// d3d12mtl — command signatures for ExecuteIndirect. SPDX-License-Identifier: LGPL-2.1-or-later
#include "frontend.hpp"
#ifndef D3D12_ERROR_DRIVER_VERSION_MISMATCH
#define D3D12_ERROR_DRIVER_VERSION_MISMATCH ((HRESULT)0x887E0002L)
#endif

namespace d3d12mtl {

CommandSignature::CommandSignature(Device *device, const D3D12_COMMAND_SIGNATURE_DESC &desc, ID3D12RootSignature *root)
    : ComObject(device), args_(desc.pArgumentDescs, desc.pArgumentDescs + desc.NumArgumentDescs),
      root_(static_cast<RootSignature *>(root)) {
  stride = desc.ByteStride;
}

HRESULT CommandSignature::init() {
  uint32_t offset = 0;
  bool have_action = false;
  bool has_vb = false, has_ib = false;
  uint32_t vb_mask = 0;
  int64_t last_root_param = -1;
  uint64_t last_const_end = 0;
  bool last_was_view = false;
  for (const auto &a : args_) {
    if (have_action) {
      D3D12MTL_ERR("CreateCommandSignature: arguments after the draw/dispatch");
      return E_INVALIDARG;
    }
    auto check_root = [&](UINT index, uint32_t expected_type, uint32_t dst_words, uint32_t count_words, bool is_const) {
      if (!root_ || index >= root_->num_params() || root_->param_type(index) != expected_type) return false;
      if ((int64_t)index < last_root_param) return false;
      if ((int64_t)index == last_root_param) {
        if (!is_const || last_was_view) return false; // duplicate root view or mixed
        if (dst_words < last_const_end) return false; // overlapping or descending constants
      }
      if (is_const) {
        if (count_words == 0) return false;
        const uint32_t limit = root_->params()[index].num_32bit_values;
        if ((uint64_t)dst_words + count_words > limit) return false;
        last_const_end = (uint64_t)dst_words + count_words;
        last_was_view = false;
      } else {
        last_const_end = 0;
        last_was_view = true;
      }
      last_root_param = (int64_t)index;
      if (num_patches >= D3DMTL_MAX_EI_PATCHES) return false;
      patches[num_patches++] = {offset, root_->param_offset(index) + dst_words * 4u, count_words * 4u, 0};
      return true;
    };
    switch (a.Type) {
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:
      kind = D3DMTL_EI_DRAW; action_offset = offset; offset += 16; have_action = true; break;
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
      kind = D3DMTL_EI_DRAW_INDEXED; action_offset = offset; offset += 20; have_action = true; break;
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
      kind = D3DMTL_EI_DISPATCH; action_offset = offset; offset += 12; have_action = true; break;
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH:
      kind = D3DMTL_EI_DISPATCH_MESH; action_offset = offset; offset += 12; have_action = true; break;
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS:
      kind = D3DMTL_EI_DISPATCH_RAYS; action_offset = offset; offset += sizeof(D3D12_DISPATCH_RAYS_DESC); have_action = true; break;
    case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
      if (!check_root(a.Constant.RootParameterIndex, D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS,
                      a.Constant.DestOffsetIn32BitValues, a.Constant.Num32BitValuesToSet, true))
        return E_INVALIDARG;
      offset += a.Constant.Num32BitValuesToSet * 4;
      break;
    case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
      if (!check_root(a.ConstantBufferView.RootParameterIndex, D3D12_ROOT_PARAMETER_TYPE_CBV, 0, 2, false))
        return E_INVALIDARG;
      offset += 8;
      break;
    case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
      if (!check_root(a.ShaderResourceView.RootParameterIndex, D3D12_ROOT_PARAMETER_TYPE_SRV, 0, 2, false))
        return E_INVALIDARG;
      offset += 8;
      break;
    case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
      if (!check_root(a.UnorderedAccessView.RootParameterIndex, D3D12_ROOT_PARAMETER_TYPE_UAV, 0, 2, false))
        return E_INVALIDARG;
      offset += 8;
      break;
    case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
      if (a.VertexBuffer.Slot >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) return E_INVALIDARG;
      if (vb_mask & (1u << a.VertexBuffer.Slot)) return E_INVALIDARG;
      vb_mask |= (1u << a.VertexBuffer.Slot);
      has_vb = true;
      if (num_vb_args < D3DMTL_MAX_EI_VBS) {
        vb_slots[num_vb_args] = a.VertexBuffer.Slot;
        vb_offsets[num_vb_args] = offset;
        num_vb_args++;
      }
      offset += 16;
      break;
    case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
      if (has_ib) return E_INVALIDARG;
      has_ib = true;
      has_ib_arg = 1;
      ib_offset = offset;
      offset += 16;
      break;
    default:
      D3D12MTL_ERR("CreateCommandSignature: argument type %u not supported", a.Type);
      return E_INVALIDARG;
    }
  }
  if (!have_action) return E_INVALIDARG;
  if (has_ib && kind != D3DMTL_EI_DRAW_INDEXED) return E_INVALIDARG;
  if (has_vb && kind != D3DMTL_EI_DRAW && kind != D3DMTL_EI_DRAW_INDEXED) return E_INVALIDARG;
  if (stride < offset) return E_INVALIDARG;
  return S_OK;
}

HRESULT STDMETHODCALLTYPE Device::CreateCommandSignature(const D3D12_COMMAND_SIGNATURE_DESC *desc, ID3D12RootSignature *root,
                                                         REFIID riid, void **ppv) {
  if (ppv) *ppv = nullptr;
  if (!desc || (desc->NumArgumentDescs && !desc->pArgumentDescs)) return E_INVALIDARG;
  if (!ppv) return S_FALSE;
  return create_object<CommandSignature>(riid, ppv, this, *desc, root);
}

HRESULT QueryHeap::init() {
  static const bool fake_occ = getenv_any("D3D12MTL_OCCLUSION_FAKE") != nullptr;
  static const bool fake_ts = getenv_any("D3D12MTL_FAKE_TIMESTAMPS") != nullptr;
  const bool want_occ = (desc_.Type == D3D12_QUERY_HEAP_TYPE_OCCLUSION) && !fake_occ;
  const bool want_ts = is_timestamp() && !fake_ts;
  if ((!want_occ && !want_ts) || !desc_.Count) return S_OK;
  const UINT nchunks = (desc_.Count + kVisChunkQueries - 1) / kVisChunkQueries;
  vis_chunks_.reserve(nchunks);
  D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_READBACK};
  for (UINT ci = 0; ci < nchunks; ci++) {
    const UINT cnt = std::min<UINT>(kVisChunkQueries, desc_.Count - ci * kVisChunkQueries);
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = (UINT64)cnt * 8;
    rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    Resource *r = new Resource(device(), hp, D3D12_HEAP_FLAG_NONE, rd);
    HRESULT hr = r->init();
    if (FAILED(hr)) {
      r->Release();
      for (Resource *prev : vis_chunks_) prev->Release();
      vis_chunks_.clear();
      return hr;
    }
    void *p = nullptr;
    if (SUCCEEDED(r->Map(0, nullptr, &p)) && p) {
      memset(p, 0, rd.Width);
      r->Unmap(0, nullptr);
    }
    vis_chunks_.push_back(r);
  }
  return S_OK;
}

QueryHeap::~QueryHeap() {
  for (Resource *r : vis_chunks_)
    if (r) r->Release();
  vis_chunks_.clear();
}

HRESULT STDMETHODCALLTYPE Device::CreateQueryHeap(const D3D12_QUERY_HEAP_DESC *desc, REFIID riid, void **ppv) {
  if (!desc) return E_INVALIDARG;
  return create_object<QueryHeap>(riid, ppv, this, *desc);
}

} // namespace d3d12mtl
