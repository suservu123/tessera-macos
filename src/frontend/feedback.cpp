#include "feedback.hpp"
#include "desc_sidecar.hpp"

#include <algorithm>
#include <cstring>

namespace d3d12mtl {

namespace {

bool is_pow2(uint32_t v) { return v != 0u && (v & (v - 1u)) == 0u; }

uint16_t calc_full_mips_2d(uint64_t w, uint32_t h) {
  uint64_t m = std::max<uint64_t>(w, h);
  uint16_t n = 1;
  while (m > 1) {
    m >>= 1;
    n++;
  }
  return n;
}

}

bool validate_sampler_feedback_desc1(const D3D12_RESOURCE_DESC1 &d) {
  if (!is_sampler_feedback_format(d.Format)) return false;
  if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return false;
  if (d.Width == 0 || d.Width > 16384 || d.Height == 0 || d.Height > 16384) return false;
  if (d.DepthOrArraySize == 0 || d.DepthOrArraySize > 2048) return false;
  if (d.SampleDesc.Count != 1 || d.SampleDesc.Quality != 0) return false;
  if (d.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN) return false;
  if (d.Alignment != 0 && d.Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) return false;
  if (!(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return false;
  if (d.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                 D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS))
    return false;
  const uint16_t max_mips = calc_full_mips_2d(d.Width, d.Height);
  if (d.MipLevels > max_mips) return false;
  const uint32_t rw = d.SamplerFeedbackMipRegion.Width;
  const uint32_t rh = d.SamplerFeedbackMipRegion.Height;
  const uint32_t rd = d.SamplerFeedbackMipRegion.Depth;
  if (!is_pow2(rw) || rw < 4u || rw > 256u) return false;
  if (!is_pow2(rh) || rh < 4u || rh > 256u) return false;
  if (rd > 1u) return false;
  return true;
}

bool has_nonzero_mip_region(const D3D12_MIP_REGION &r) {
  return r.Width != 0u || r.Height != 0u || r.Depth != 0u;
}

FeedbackLayout compute_feedback_layout(const D3D12_RESOURCE_DESC &d, const D3D12_MIP_REGION &region) {
  FeedbackLayout fl = {};
  fl.width = std::max<uint32_t>(1u, static_cast<uint32_t>(d.Width));
  fl.height = std::max<uint32_t>(1u, d.Height);
  fl.slices = std::max<uint32_t>(1u, d.DepthOrArraySize);
  fl.mips = d.MipLevels ? d.MipLevels : calc_full_mips_2d(d.Width, d.Height);
  fl.rw = std::max<uint32_t>(4u, region.Width);
  fl.rh = std::max<uint32_t>(4u, region.Height);
  fl.is_used = (d.Format == kDxgiFormatFeedbackMipRegionUsed);
  fl.grid_x = (fl.width + fl.rw - 1u) / fl.rw;
  fl.grid_y = (fl.height + fl.rh - 1u) / fl.rh;
  uint64_t slice_bits = 0;
  for (uint32_t l = 0; l < fl.mips; l++) {
    const uint32_t rx = std::max<uint32_t>(fl.grid_x >> l, 1u);
    const uint32_t ry = std::max<uint32_t>(fl.grid_y >> l, 1u);
    slice_bits += static_cast<uint64_t>(rx) * ry;
  }
  fl.slice_words = static_cast<uint32_t>(std::max<uint64_t>(1ull, (slice_bits + 31ull) / 32ull));
  fl.bitset_bytes = fl.slices * fl.slice_words * 4u;
  fl.encoded_offset = (fl.bitset_bytes + 15u) & ~15u;
  const uint32_t enc_bytes = fl.is_used ? 0u : ((fl.slices * fl.grid_x * fl.grid_y + 3u) & ~3u);
  fl.total_bytes = std::max<uint32_t>(64u, (fl.encoded_offset + enc_bytes + 15u) & ~15u);
  return fl;
}

bool fill_resolve_feedback_cmd(d3dmtl_cmd_resolve_feedback *cmd, Resource *dst, UINT, UINT, UINT, Resource *src, UINT,
                               const D3D12_RECT *, DXGI_FORMAT format, D3D12_RESOLVE_MODE mode) {
  if (!cmd || !dst || !src) return false;
  if (format != DXGI_FORMAT_R8_UINT) return false;
  const bool is_decode = (mode == D3D12_RESOLVE_MODE_DECODE_SAMPLER_FEEDBACK);
  const bool is_encode = (mode == D3D12_RESOLVE_MODE_ENCODE_SAMPLER_FEEDBACK);
  if (!is_decode && !is_encode) return false;
  Resource *fb = is_decode ? src : dst;
  Resource *other = is_decode ? dst : src;
  if (!fb->is_feedback_map() || other->is_feedback_map()) return false;
  const FeedbackLayout fl = compute_feedback_layout(fb->desc(), fb->feedback_region());
  cmd->fb_buffer = fb->handle();
  cmd->other_res = other->handle();
  cmd->width = fl.width;
  cmd->height = fl.height;
  cmd->slices = fl.slices;
  cmd->mips = fl.mips;
  cmd->rw = fl.rw;
  cmd->rh = fl.rh;
  cmd->grid_x = fl.grid_x;
  cmd->grid_y = fl.grid_y;
  cmd->slice_words = fl.slice_words;
  cmd->encoded_offset = fl.encoded_offset;
  cmd->flags = (is_encode ? 1u : 0u) | (fl.is_used ? 2u : 0u) | (other->is_buffer() ? 4u : 0u);
  cmd->pad = 0;
  return true;
}

}
