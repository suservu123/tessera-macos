#pragma once

#include "frontend.hpp"
#include <dxgi1_4.h>
#include <cstdint>
#include <vector>

namespace d3d12mtl {

bool present_through_gdi_enabled();

struct GdiPresentJob {
  HWND hwnd = nullptr;
  d3dmtl_handle device = 0;
  d3dmtl_handle texture = 0;
  UINT tex_w = 0;
  UINT tex_h = 0;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  DXGI_COLOR_SPACE_TYPE color_space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
  DXGI_SCALING scaling = DXGI_SCALING_STRETCH;
  UINT src_w = 0;
  UINT src_h = 0;
  DXGI_MODE_ROTATION rotation = DXGI_MODE_ROTATION_IDENTITY;
  DXGI_RGBA bg = {0.0f, 0.0f, 0.0f, 1.0f};
  bool stereo = false;
  UINT eye_slice = 0;
  bool skip_gdi = false;
  std::vector<RECT> dirty_rects;
  bool has_scroll = false;
  RECT scroll_rect = {};
  POINT scroll_offset = {};
  HANDLE latency_sem = nullptr;
  ID3D12Fence *fence = nullptr;
  UINT64 fence_val = 0;
  ID3D12Fence *done_fence = nullptr;
  UINT64 done_val = 0;
  IUnknown *owner = nullptr;
  void *tag = nullptr;
};

void gdi_present_enqueue(GdiPresentJob &&job);
void gdi_present_drain_tag(void *tag);
void gdi_present_reset_tag(void *tag);

}
