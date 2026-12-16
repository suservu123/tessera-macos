#pragma once

#include "frontend.hpp"
#include <cstdint>

namespace d3d12mtl {

constexpr DXGI_FORMAT kDxgiFormatFeedbackMinMip = static_cast<DXGI_FORMAT>(189);
constexpr DXGI_FORMAT kDxgiFormatFeedbackMipRegionUsed = static_cast<DXGI_FORMAT>(190);

struct FeedbackLayout {
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t slices = 1;
  uint32_t mips = 1;
  uint32_t rw = 4;
  uint32_t rh = 4;
  uint32_t grid_x = 1;
  uint32_t grid_y = 1;
  uint32_t slice_words = 1;
  uint32_t bitset_bytes = 4;
  uint32_t encoded_offset = 16;
  uint32_t total_bytes = 64;
  bool is_used = false;
};

inline bool is_sampler_feedback_format(DXGI_FORMAT f) {
  return f == kDxgiFormatFeedbackMinMip || f == kDxgiFormatFeedbackMipRegionUsed;
}

bool validate_sampler_feedback_desc1(const D3D12_RESOURCE_DESC1 &d);
bool has_nonzero_mip_region(const D3D12_MIP_REGION &r);
FeedbackLayout compute_feedback_layout(const D3D12_RESOURCE_DESC &d, const D3D12_MIP_REGION &region);
bool fill_resolve_feedback_cmd(d3dmtl_cmd_resolve_feedback *cmd, Resource *dst, UINT dst_sub, UINT dx, UINT dy,
                               Resource *src, UINT src_sub, const D3D12_RECT *rect, DXGI_FORMAT format,
                               D3D12_RESOLVE_MODE mode);

}
