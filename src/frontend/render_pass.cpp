#include "frontend.hpp"

#include <algorithm>
#include <atomic>

namespace d3d12mtl {

namespace {
void count_hint(const char *what, std::atomic<uint64_t> &n) {
  uint64_t v = ++n;
  if (v == 1 || v == 100 || v == 10000 || v == 1000000) D3D12MTL_ERR("hint: %s called %llu times", what, (unsigned long long)v);
}
static uint32_t encode_discard_sub(uint32_t level, uint32_t slice) {
  return (1u << 31) | ((slice & 0x7fffu) << 8) | (level & 0xffu);
}
}

void STDMETHODCALLTYPE CommandList::DiscardResource(ID3D12Resource *r, const D3D12_DISCARD_REGION *reg) {
  if (in_render_pass_) {
    list_error_ = true;
    return;
  }
  static std::atomic<uint64_t> n{0};
  count_hint("DiscardResource", n);
  if (!r || (reg && reg->NumRects > 0)) return;
  auto *res = static_cast<Resource *>(r);
  if (res->is_buffer()) return;
  if (reg && reg->NumSubresources > 0) {
    for (UINT s = 0; s < reg->NumSubresources; s++) {
      uint32_t lvl = 0, sl = 0, pl = 0;
      res->subresource(reg->FirstSubresource + s, &lvl, &sl, &pl);
      auto *c = emit<d3dmtl_cmd_discard>(D3DMTL_CMD_DISCARD);
      c->texture = res->handle();
      c->pad = encode_discard_sub(lvl, sl);
    }
    return;
  }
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
  const bool suspending = (flags & D3D12_RENDER_PASS_FLAG_SUSPENDING_PASS) != 0;
  const bool resuming = (flags & D3D12_RENDER_PASS_FLAG_RESUMING_PASS) != 0;
  rp_end_discard_count_ = 0;
  rp_end_resolves_.clear();
  auto emit_discard_tex = [&](d3dmtl_handle tex, uint32_t pad) {
    if (!tex) return;
    auto *c = emit<d3dmtl_cmd_discard>(D3DMTL_CMD_DISCARD);
    c->texture = tex;
    c->pad = pad;
  };
  auto push_resolve = [&](const D3D12_RENDER_PASS_ENDING_ACCESS_RESOLVE_PARAMETERS &rp, d3dmtl_handle src_tex, uint32_t src_pad) {
    if (!rp.pSrcResource || !rp.pDstResource || !rp.SubresourceCount || !rp.pSubresourceParameters) return;
    RpEndResolve er;
    er.src = rp.pSrcResource;
    er.dst = rp.pDstResource;
    er.format = rp.Format;
    er.mode = rp.ResolveMode;
    er.preserve = rp.PreserveResolveSource;
    er.src_tex = src_tex;
    er.src_pad = src_pad;
    er.subs.assign(rp.pSubresourceParameters, rp.pSubresourceParameters + rp.SubresourceCount);
    rp_end_resolves_.push_back(std::move(er));
  };
  D3D12_CPU_DESCRIPTOR_HANDLE handles[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
  UINT bound_n = 0;
  if (!rts) n = 0;
  n = std::min<UINT>(n, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT);
  for (UINT i = 0; i < n && rts; i++) {
    const bool unbound =
        rts[i].cpuDescriptor.ptr == 0 ||
        (rts[i].BeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS &&
         rts[i].EndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS);
    if (unbound) continue;
    handles[bound_n++] = rts[i].cpuDescriptor;
    const auto *desc = reinterpret_cast<const RtvDescriptor *>(rts[i].cpuDescriptor.ptr);
    const d3dmtl_handle tex = desc ? desc->texture : 0;
    const uint32_t dpad = desc ? encode_discard_sub(desc->level, desc->slice) : 0;
    if (!resuming) {
      if (rts[i].BeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR) {
        ClearRenderTargetView(rts[i].cpuDescriptor, rts[i].BeginningAccess.Clear.ClearValue.Color, 0, nullptr);
      } else if (rts[i].BeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD && tex) {
        emit_discard_tex(tex, dpad);
      }
    }
    if (!suspending) {
      if (rts[i].EndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_DISCARD) {
        count_hint("render pass DISCARD ending access", discards);
        if (tex && rp_end_discard_count_ < D3DMTL_MAX_RTS + 1) rp_end_discards_[rp_end_discard_count_++] = {tex, dpad};
      } else if (rts[i].EndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE) {
        push_resolve(rts[i].EndingAccess.Resolve, tex, dpad);
      }
    }
  }
  bool bind_ds = false;
  if (ds && ds->cpuDescriptor.ptr != 0 &&
      (resuming || ds->DepthBeginningAccess.Type != D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS ||
       ds->StencilBeginningAccess.Type != D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS ||
       ds->DepthEndingAccess.Type != D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS ||
       ds->StencilEndingAccess.Type != D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS)) {
    bind_ds = true;
    const auto *desc = reinterpret_cast<const RtvDescriptor *>(ds->cpuDescriptor.ptr);
    const d3dmtl_handle tex = desc ? desc->texture : 0;
    const uint32_t dpad = desc ? encode_discard_sub(desc->level, desc->slice) : 0;
    const bool stencil = desc && has_stencil(desc->mtl_format);
    if (!resuming) {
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
        emit_discard_tex(tex, dpad);
      }
    }
    if (!suspending) {
      if (ds->DepthEndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_DISCARD) {
        count_hint("render pass DISCARD ending access", discards);
        if (tex && rp_end_discard_count_ < D3DMTL_MAX_RTS + 1 &&
            (!stencil || ds->StencilEndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_DISCARD ||
             ds->StencilEndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS)) {
          rp_end_discards_[rp_end_discard_count_++] = {tex, dpad};
        }
      } else if (ds->DepthEndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE) {
        push_resolve(ds->DepthEndingAccess.Resolve, tex, dpad);
      } else if (stencil && ds->StencilEndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE) {
        push_resolve(ds->StencilEndingAccess.Resolve, tex, dpad);
      }
    }
  }
  OMSetRenderTargets(bound_n, handles, FALSE, bind_ds ? &ds->cpuDescriptor : nullptr);
  in_render_pass_ = true;
}

void STDMETHODCALLTYPE CommandList::EndRenderPass() {
  if (!in_render_pass_) {
    list_error_ = true;
    return;
  }
  in_render_pass_ = false;
  OMSetRenderTargets(0, nullptr, FALSE, nullptr);
  for (const auto &er : rp_end_resolves_) {
    for (const auto &sp : er.subs) {
      D3D12_RECT rect = sp.SrcRect;
      const bool has_rect = rect.right > rect.left && rect.bottom > rect.top;
      ResolveSubresourceRegion(er.dst, sp.DstSubresource, sp.DstX, sp.DstY, er.src, sp.SrcSubresource,
                               has_rect ? &rect : nullptr, er.format, er.mode);
    }
    if (!er.preserve && er.src_tex) {
      auto *c = emit<d3dmtl_cmd_discard>(D3DMTL_CMD_DISCARD);
      c->texture = er.src_tex;
      c->pad = er.src_pad;
    }
  }
  rp_end_resolves_.clear();
  for (uint32_t i = 0; i < rp_end_discard_count_; i++) {
    auto *c = emit<d3dmtl_cmd_discard>(D3DMTL_CMD_DISCARD);
    c->texture = rp_end_discards_[i].tex;
    c->pad = rp_end_discards_[i].pad;
  }
  rp_end_discard_count_ = 0;
}

}
