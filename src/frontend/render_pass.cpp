#include "frontend.hpp"

#include <algorithm>
#include <atomic>

namespace d3d12mtl {

namespace {
void count_hint(const char *what, std::atomic<uint64_t> &n) {
  uint64_t v = ++n;
  if (v == 1 || v == 100 || v == 10000 || v == 1000000) D3D12MTL_ERR("hint: %s called %llu times", what, (unsigned long long)v);
}
} // namespace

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

void STDMETHODCALLTYPE CommandList::BeginRenderPass(UINT n, const D3D12_RENDER_PASS_RENDER_TARGET_DESC *rts,
                                                    const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC *ds,
                                                    D3D12_RENDER_PASS_FLAGS flags) {
  static std::atomic<uint64_t> calls{0}, discards{0};
  count_hint("BeginRenderPass", calls);
  if (in_render_pass_ || n > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT || (n > 0 && !rts) || (flags & ~0x3fu)) {
    list_error_ = true;
    return;
  }
  in_render_pass_ = true;
  rp_end_discard_count_ = 0;
  auto emit_discard_tex = [&](d3dmtl_handle tex) {
    if (!tex) return;
    auto *c = emit<d3dmtl_cmd_discard>(D3DMTL_CMD_DISCARD);
    c->texture = tex;
    c->pad = 0;
  };
  D3D12_CPU_DESCRIPTOR_HANDLE handles[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
  if (!rts) n = 0;
  n = std::min<UINT>(n, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT);
  for (UINT i = 0; i < n && rts; i++) {
    handles[i] = rts[i].cpuDescriptor;
    const auto *desc = reinterpret_cast<const RtvDescriptor *>(rts[i].cpuDescriptor.ptr);
    const d3dmtl_handle tex = desc ? desc->texture : 0;
    if (rts[i].BeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR) {
      ClearRenderTargetView(rts[i].cpuDescriptor, rts[i].BeginningAccess.Clear.ClearValue.Color, 0, nullptr);
    } else if (rts[i].BeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD && tex) {
      emit_discard_tex(tex);
    }
    if (rts[i].EndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_DISCARD) {
      count_hint("render pass DISCARD ending access", discards);
      if (tex && rp_end_discard_count_ < D3DMTL_MAX_RTS + 1) rp_end_discards_[rp_end_discard_count_++] = tex;
    } else if (rts[i].EndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE) {
      D3D12MTL_ERR("render pass resolves are not implemented yet");
    }
  }
  if (ds) {
    const auto *desc = reinterpret_cast<const RtvDescriptor *>(ds->cpuDescriptor.ptr);
    const d3dmtl_handle tex = desc ? desc->texture : 0;
    const bool stencil = desc && has_stencil(desc->mtl_format);
    UINT cflags = 0;
    if (ds->DepthBeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR) cflags |= D3D12_CLEAR_FLAG_DEPTH;
    if (ds->StencilBeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR) cflags |= D3D12_CLEAR_FLAG_STENCIL;
    if (cflags) {
      ClearDepthStencilView(ds->cpuDescriptor, (D3D12_CLEAR_FLAGS)cflags,
                            ds->DepthBeginningAccess.Clear.ClearValue.DepthStencil.Depth,
                            ds->StencilBeginningAccess.Clear.ClearValue.DepthStencil.Stencil, 0, nullptr);
    } else if (tex && ds->DepthBeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD &&
               (!stencil || ds->StencilBeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD ||
                ds->StencilBeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS)) {
      emit_discard_tex(tex);
    }
    if (ds->DepthEndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_DISCARD) {
      count_hint("render pass DISCARD ending access", discards);
      if (tex && rp_end_discard_count_ < D3DMTL_MAX_RTS + 1 &&
          (!stencil || ds->StencilEndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_DISCARD ||
           ds->StencilEndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS)) {
        rp_end_discards_[rp_end_discard_count_++] = tex;
      }
    }
  }
  OMSetRenderTargets(n, handles, FALSE, ds ? &ds->cpuDescriptor : nullptr);
}

void STDMETHODCALLTYPE CommandList::EndRenderPass() {
  if (!in_render_pass_) {
    list_error_ = true;
    return;
  }
  in_render_pass_ = false;
  for (uint32_t i = 0; i < rp_end_discard_count_; i++) {
    auto *c = emit<d3dmtl_cmd_discard>(D3DMTL_CMD_DISCARD);
    c->texture = rp_end_discards_[i];
    c->pad = 0;
  }
  rp_end_discard_count_ = 0;
}

} // namespace d3d12mtl
