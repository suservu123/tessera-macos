#include "dxgi_buffers.hpp"
#include "dxgi_dxmt_bridge.hpp"

#include <d3d10.h>
#include <d3d11.h>

#include <cctype>
#include <mutex>
#include <string_view>
#include <unordered_set>

namespace d3d12mtl {

namespace {

std::mutex g_local_hwnd_mu;
std::unordered_set<HWND> g_local_hwnds;

std::string_view trim_sv(std::string_view s) {
  while (!s.empty() && std::isspace((unsigned char)s.front())) s.remove_prefix(1);
  while (!s.empty() && std::isspace((unsigned char)s.back())) s.remove_suffix(1);
  return s;
}

bool eq_icase_bool(std::string_view s) {
  s = trim_sv(s);
  if (s == "1") return true;
  if (s.size() == 3) {
    return (std::tolower((unsigned char)s[0]) == 'y' && std::tolower((unsigned char)s[1]) == 'e' &&
            std::tolower((unsigned char)s[2]) == 's');
  }
  if (s.size() == 4) {
    return (std::tolower((unsigned char)s[0]) == 't' && std::tolower((unsigned char)s[1]) == 'r' &&
            std::tolower((unsigned char)s[2]) == 'u' && std::tolower((unsigned char)s[3]) == 'e');
  }
  return false;
}

}

bool is_valid_swap_effect(DXGI_SWAP_EFFECT e) {
  return e == DXGI_SWAP_EFFECT_DISCARD || e == DXGI_SWAP_EFFECT_SEQUENTIAL ||
         e == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL || e == DXGI_SWAP_EFFECT_FLIP_DISCARD;
}

bool is_flip_effect(DXGI_SWAP_EFFECT e) {
  return e == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL || e == DXGI_SWAP_EFFECT_FLIP_DISCARD;
}

bool is_sequential_effect(DXGI_SWAP_EFFECT e) {
  return e == DXGI_SWAP_EFFECT_SEQUENTIAL || e == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
}

bool is_flip_format(DXGI_FORMAT f) {
  return f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM ||
         f == DXGI_FORMAT_R10G10B10A2_UNORM || f == DXGI_FORMAT_R16G16B16A16_FLOAT;
}

bool is_gdi_format(DXGI_FORMAT f) {
  return f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
}

UINT query_device_max_dim(IUnknown *device) {
  if (!device) return 16384u;
  ID3D11Device *d11 = nullptr;
  if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D11Device), (void **)&d11)) && d11) {
    D3D_FEATURE_LEVEL fl = d11->GetFeatureLevel();
    d11->Release();
    if (fl >= D3D_FEATURE_LEVEL_11_0) return 16384u;
    if (fl >= D3D_FEATURE_LEVEL_10_0) return 8192u;
    if (fl >= D3D_FEATURE_LEVEL_9_3) return 4096u;
    return 2048u;
  }
  ID3D10Device *d10 = nullptr;
  if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D10Device), (void **)&d10)) && d10) {
    d10->Release();
    return 8192u;
  }
  return 16384u;
}

bool device_supports_display_format(IUnknown *device, DXGI_FORMAT fmt) {
  if (!device || fmt == DXGI_FORMAT_UNKNOWN) return false;
  UINT support = 0;
  ID3D11Device *d11 = nullptr;
  if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D11Device), (void **)&d11)) && d11) {
    HRESULT hr = d11->CheckFormatSupport(fmt, &support);
    d11->Release();
    return SUCCEEDED(hr) && (support & D3D11_FORMAT_SUPPORT_DISPLAY) != 0;
  }
  ID3D10Device *d10 = nullptr;
  if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D10Device), (void **)&d10)) && d10) {
    HRESULT hr = d10->CheckFormatSupport(fmt, &support);
    d10->Release();
    return SUCCEEDED(hr) && (support & D3D10_FORMAT_SUPPORT_DISPLAY) != 0;
  }
  return true;
}

HRESULT validate_swapchain_create_desc(IUnknown *device, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1 *desc,
                                       bool composition) {
  if (!device || !desc) return DXGI_ERROR_INVALID_CALL;
  if (!is_valid_swap_effect(desc->SwapEffect)) return DXGI_ERROR_INVALID_CALL;
  const bool flip = is_flip_effect(desc->SwapEffect);
  if (desc->BufferCount == 0 || desc->BufferCount > DXGI_MAX_SWAP_CHAIN_BUFFERS) return DXGI_ERROR_INVALID_CALL;
  if (flip) {
    if (desc->BufferCount < 2) return DXGI_ERROR_INVALID_CALL;
    if (desc->SampleDesc.Count != 1 || desc->SampleDesc.Quality != 0) return DXGI_ERROR_INVALID_CALL;
    if (!is_flip_format(desc->Format)) return DXGI_ERROR_INVALID_CALL;
  } else {
    if (desc->Flags & (DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING | DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))
      return DXGI_ERROR_INVALID_CALL;
  }
  if (desc->Flags & DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE) {
    if (!is_gdi_format(desc->Format) || desc->SampleDesc.Count != 1) return DXGI_ERROR_INVALID_CALL;
  }
  const UINT max_dim = query_device_max_dim(device);
  if (desc->Width > max_dim || desc->Height > max_dim) return DXGI_ERROR_INVALID_CALL;
  if (composition) {
    if (!desc->Width || !desc->Height || !flip || desc->Scaling != DXGI_SCALING_STRETCH)
      return DXGI_ERROR_INVALID_CALL;
  } else {
    if (!hwnd || !IsWindow(hwnd)) return DXGI_ERROR_INVALID_CALL;
    if (hwnd == GetDesktopWindow()) return E_ACCESSDENIED;
  }
  if (!flip && !device_supports_display_format(device, desc->Format)) return E_INVALIDARG;
  return S_OK;
}

HRESULT validate_swapchain_resize_args(IUnknown *device, const DXGI_SWAP_CHAIN_DESC1 &desc, bool composition,
                                       UINT max_dim, UINT count, UINT width, UINT height, DXGI_FORMAT format,
                                       UINT flags) {
  const bool flip = is_flip_effect(desc.SwapEffect);
  UINT immut = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
  if (flip) immut |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
  if (((flags ^ desc.Flags) & immut) != 0) return DXGI_ERROR_INVALID_CALL;
  if (!flip && (flags & (DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING | DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)))
    return DXGI_ERROR_INVALID_CALL;
  if (composition && (!width || !height)) return DXGI_ERROR_INVALID_CALL;
  if (width > max_dim || height > max_dim) return DXGI_ERROR_INVALID_CALL;
  if (count > DXGI_MAX_SWAP_CHAIN_BUFFERS) return DXGI_ERROR_INVALID_CALL;
  if (count != 0 && flip && count < 2) return DXGI_ERROR_INVALID_CALL;
  if (format != DXGI_FORMAT_UNKNOWN) {
    if (flip) {
      if (!is_flip_format(format)) return DXGI_ERROR_INVALID_CALL;
    } else {
      if (!device_supports_display_format(device, format)) return E_INVALIDARG;
    }
  }
  const DXGI_FORMAT eff_fmt = (format != DXGI_FORMAT_UNKNOWN) ? format : desc.Format;
  if ((flags & DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE) && (!is_gdi_format(eff_fmt) || desc.SampleDesc.Count != 1))
    return DXGI_ERROR_INVALID_CALL;
  return S_OK;
}

HRESULT validate_resize_buffers1_arrays(IUnknown *device, const DXGI_SWAP_CHAIN_DESC1 &desc, UINT count,
                                        const UINT *node_masks, IUnknown *const *present_queues) {
  if (!node_masks && !present_queues) return S_OK;
  if (!node_masks || !present_queues) return DXGI_ERROR_INVALID_CALL;
  const UINT eff_count = count ? count : desc.BufferCount;
  if (eff_count == 0 || eff_count > DXGI_MAX_SWAP_CHAIN_BUFFERS) return DXGI_ERROR_INVALID_CALL;
  IUnknown *dev_unk = nullptr;
  if (device) device->QueryInterface(__uuidof(IUnknown), (void **)&dev_unk);
  for (UINT i = 0; i < eff_count; i++) {
    if (!present_queues[i] || node_masks[i] > 1) {
      if (dev_unk) dev_unk->Release();
      return DXGI_ERROR_INVALID_CALL;
    }
    IUnknown *q_dev_unk = nullptr;
    ID3D11Device *d11 = nullptr;
    ID3D10Device *d10 = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    if (SUCCEEDED(present_queues[i]->QueryInterface(__uuidof(ID3D11Device), (void **)&d11)) && d11) {
      d11->QueryInterface(__uuidof(IUnknown), (void **)&q_dev_unk);
      d11->Release();
    } else if (SUCCEEDED(present_queues[i]->QueryInterface(__uuidof(ID3D10Device), (void **)&d10)) && d10) {
      d10->QueryInterface(__uuidof(IUnknown), (void **)&q_dev_unk);
      d10->Release();
    } else if (SUCCEEDED(present_queues[i]->QueryInterface(__uuidof(ID3D11DeviceContext), (void **)&ctx)) && ctx) {
      ID3D11Device *cd = nullptr;
      ctx->GetDevice(&cd);
      if (cd) {
        cd->QueryInterface(__uuidof(IUnknown), (void **)&q_dev_unk);
        cd->Release();
      }
      ctx->Release();
    } else {
      if (dev_unk) dev_unk->Release();
      return DXGI_ERROR_INVALID_CALL;
    }
    const bool same = (!dev_unk || q_dev_unk == dev_unk);
    if (q_dev_unk) q_dev_unk->Release();
    if (!same) {
      if (dev_unk) dev_unk->Release();
      return DXGI_ERROR_INVALID_CALL;
    }
  }
  if (dev_unk) dev_unk->Release();
  return S_OK;
}

HRESULT validate_present_args(UINT sync_interval, UINT flags, const DXGI_SWAP_CHAIN_DESC1 &desc, bool fullscreen,
                              bool has_restrict_output) {
  if (sync_interval > 4) return DXGI_ERROR_INVALID_CALL;
  constexpr UINT kKnownFlags = DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_SEQUENCE | DXGI_PRESENT_RESTART |
                               DXGI_PRESENT_DO_NOT_WAIT | DXGI_PRESENT_STEREO_PREFER_RIGHT |
                               DXGI_PRESENT_STEREO_TEMPORARY_MONO | DXGI_PRESENT_RESTRICT_TO_OUTPUT |
                               DXGI_PRESENT_USE_DURATION | DXGI_PRESENT_ALLOW_TEARING;
  if (flags & ~kKnownFlags) return DXGI_ERROR_INVALID_CALL;
  if ((flags & DXGI_PRESENT_STEREO_PREFER_RIGHT) && !desc.Stereo) return DXGI_ERROR_INVALID_CALL;
  if (flags & DXGI_PRESENT_STEREO_TEMPORARY_MONO) return DXGI_ERROR_INVALID_CALL;
  if ((flags & DXGI_PRESENT_RESTRICT_TO_OUTPUT) && !has_restrict_output) return DXGI_ERROR_INVALID_CALL;
  if (flags & DXGI_PRESENT_USE_DURATION) return DXGI_ERROR_INVALID_CALL;
  if (flags & DXGI_PRESENT_ALLOW_TEARING) {
    if (sync_interval != 0 || fullscreen || !(desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING))
      return DXGI_ERROR_INVALID_CALL;
  }
  return S_OK;
}

bool validate_get_buffer_index(const DXGI_SWAP_CHAIN_DESC1 &desc, UINT idx) {
  const UINT accessible = is_sequential_effect(desc.SwapEffect) ? desc.BufferCount : 1u;
  return idx < accessible;
}

bool gdi_present_enabled_fast() {
  char buf[4096];
  DWORD n = GetEnvironmentVariableA("MULLION_CONFIG", buf, sizeof(buf));
  if (!n || n >= sizeof(buf)) return false;
  std::string_view cfg(buf, n);
  bool enabled = false;
  size_t pos = 0;
  while (pos < cfg.size()) {
    size_t end = cfg.find_first_of(";\r\n", pos);
    if (end == std::string_view::npos) end = cfg.size();
    std::string_view line = trim_sv(cfg.substr(pos, end - pos));
    pos = end + 1;
    size_t eq = line.find('=');
    if (eq == std::string_view::npos) continue;
    if (trim_sv(line.substr(0, eq)) == "dxgi.presentThroughGDI") enabled = eq_icase_bool(line.substr(eq + 1));
  }
  return enabled;
}

bool flip_hwnd_acquire(HWND hwnd) {
  if (!hwnd) return true;
  static PFN_d3d12mtl_hwnd_flip_acquire fn = d3d12_proc<PFN_d3d12mtl_hwnd_flip_acquire>("d3d12mtl_hwnd_flip_acquire");
  if (fn) return fn(hwnd) != FALSE;
  std::lock_guard<std::mutex> g(g_local_hwnd_mu);
  return g_local_hwnds.insert(hwnd).second;
}

void flip_hwnd_release(HWND hwnd) {
  if (!hwnd) return;
  static PFN_d3d12mtl_hwnd_flip_release fn = d3d12_proc<PFN_d3d12mtl_hwnd_flip_release>("d3d12mtl_hwnd_flip_release");
  if (fn) {
    fn(hwnd);
    return;
  }
  std::lock_guard<std::mutex> g(g_local_hwnd_mu);
  g_local_hwnds.erase(hwnd);
}

void SwapChainBufferTracker::snapshot(IDXGISwapChain *inner, const DXGI_SWAP_CHAIN_DESC1 &desc) {
  base_refs_.clear();
  if (!inner) return;
  const UINT n = is_sequential_effect(desc.SwapEffect) ? desc.BufferCount : 1u;
  base_refs_.reserve(n);
  for (UINT i = 0; i < n; i++) {
    IUnknown *b = nullptr;
    if (SUCCEEDED(inner->GetBuffer(i, __uuidof(IUnknown), (void **)&b)) && b) {
      base_refs_.push_back((int64_t)b->Release());
    } else {
      break;
    }
  }
}

bool SwapChainBufferTracker::has_outstanding_refs(IDXGISwapChain *inner, IUnknown *stereo_tex) const {
  if (stereo_tex) {
    stereo_tex->AddRef();
    if (stereo_tex->Release() > 1) return true;
  }
  if (!inner) return false;
  for (UINT i = 0; i < (UINT)base_refs_.size(); i++) {
    if (base_refs_[i] < 0) continue;
    IUnknown *b = nullptr;
    if (SUCCEEDED(inner->GetBuffer(i, __uuidof(IUnknown), (void **)&b)) && b) {
      int64_t cur = (int64_t)b->Release();
      if (cur > base_refs_[i]) return true;
    }
  }
  return false;
}

void SwapChainBufferTracker::clear() { base_refs_.clear(); }

}
