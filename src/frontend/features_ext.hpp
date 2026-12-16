#pragma once

#include "frontend.hpp"
#include <cstdint>
#include <cstring>

namespace d3d12mtl {

struct FeatureShaderCacheAbiSupport {
  WCHAR adapter_family[128];
  UINT64 min_abi;
  UINT64 max_abi;
  UINT64 compiler_version;
  UINT64 app_profile_version;
};

struct FeatureD3D12Options22 {
  BOOL ser_actually_reorders;
  BOOL create_byte_offset_views;
  UINT max_1d_dispatch_size;
  UINT max_1d_dispatch_mesh_size;
};

struct FeatureBarrierLayout {
  D3D12_COMMAND_LIST_TYPE cmd_type;
  D3D12_BARRIER_LAYOUT layout;
  BOOL supported;
};

inline bool check_extended_feature_support(UINT feature, void *data, UINT size, bool mesh_enabled, HRESULT *hr_out) {
  switch (feature) {
  case 50:
  case 52:
    *hr_out = E_NOTIMPL;
    return true;
  case 56:
  case 57:
    if (size != sizeof(BOOL)) { *hr_out = E_INVALIDARG; return true; }
    *static_cast<BOOL *>(data) = FALSE;
    *hr_out = S_OK;
    return true;
  case 54:
    if (size != sizeof(UINT)) { *hr_out = E_INVALIDARG; return true; }
    *static_cast<UINT *>(data) = 0;
    *hr_out = S_OK;
    return true;
  case 61:
    if (size != sizeof(FeatureShaderCacheAbiSupport)) { *hr_out = E_INVALIDARG; return true; }
    memset(data, 0, size);
    *hr_out = E_FAIL;
    return true;
  case 65: {
    if (size != sizeof(FeatureD3D12Options22)) { *hr_out = E_INVALIDARG; return true; }
    auto *o = static_cast<FeatureD3D12Options22 *>(data);
    memset(o, 0, sizeof(*o));
    o->max_1d_dispatch_size = D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
    o->max_1d_dispatch_mesh_size = mesh_enabled ? 65535u : 0u;
    *hr_out = S_OK;
    return true;
  }
  case 64: {
    if (size != sizeof(FeatureBarrierLayout)) { *hr_out = E_INVALIDARG; return true; }
    auto *q = static_cast<FeatureBarrierLayout *>(data);
    const UINT kind = (UINT)q->cmd_type;
    const UINT layout = (UINT)q->layout;
    bool ok = false;
    if (layout == (UINT)D3D12_BARRIER_LAYOUT_UNDEFINED) {
      ok = true;
    } else if (layout == (UINT)D3D12_BARRIER_LAYOUT_COMMON) {
      ok = true;
    } else if (layout >= (UINT)D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON &&
               layout <= (UINT)D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_DEST) {
      ok = (kind == (UINT)D3D12_COMMAND_LIST_TYPE_DIRECT);
    } else if (layout >= (UINT)D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COMMON &&
               layout <= (UINT)D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_DEST) {
      ok = (kind == (UINT)D3D12_COMMAND_LIST_TYPE_COMPUTE);
    } else if (layout >= (UINT)D3D12_BARRIER_LAYOUT_VIDEO_DECODE_READ &&
               layout <= (UINT)D3D12_BARRIER_LAYOUT_VIDEO_ENCODE_WRITE) {
      const UINT stride = (UINT)D3D12_BARRIER_LAYOUT_VIDEO_PROCESS_READ - (UINT)D3D12_BARRIER_LAYOUT_VIDEO_DECODE_READ;
      ok = (kind == (UINT)D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE + (layout - (UINT)D3D12_BARRIER_LAYOUT_VIDEO_DECODE_READ) / stride);
    } else if (layout == 30u) {
      ok = (kind >= (UINT)D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE && kind <= (UINT)D3D12_COMMAND_LIST_TYPE_VIDEO_ENCODE);
    } else {
      const bool compute = layout == (UINT)D3D12_BARRIER_LAYOUT_GENERIC_READ ||
                           layout == (UINT)D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS ||
                           layout == (UINT)D3D12_BARRIER_LAYOUT_SHADER_RESOURCE ||
                           layout == (UINT)D3D12_BARRIER_LAYOUT_COPY_SOURCE ||
                           layout == (UINT)D3D12_BARRIER_LAYOUT_COPY_DEST ||
                           layout == 31u;
      ok = (kind == (UINT)D3D12_COMMAND_LIST_TYPE_DIRECT) || (compute && kind == (UINT)D3D12_COMMAND_LIST_TYPE_COMPUTE);
    }
    q->supported = ok ? TRUE : FALSE;
    *hr_out = S_OK;
    return true;
  }
  default:
    return false;
  }
}

}
