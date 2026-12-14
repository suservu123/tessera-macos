// d3d12mtl — SPDX-License-Identifier: LGPL-2.1-or-later
#include "frontend.hpp"
#include "format_caps.hpp"
#include "view_validate.hpp"
#include "../common/formats.hpp"

#include <algorithm>

namespace d3d12mtl {

std::atomic<uint64_t> g_backend_calls{0};
static std::atomic<bool> g_experimental_shader_models{false};

#ifndef _WIN32
void log_line(const char *text) {
  fputs(text, stderr);
  fputc('\n', stderr);
}
#endif

FormatInfo format_info(DXGI_FORMAT f) {
  namespace m = mtlfmt;
  // {MTLPixelFormat, bytes per pixel (per 4x4 block when block = 4), block size}
  switch (f) {
  case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT: return {m::RGBA32Float, 16, 1};
  case DXGI_FORMAT_R32G32B32A32_UINT: return {m::RGBA32Uint, 16, 1};
  case DXGI_FORMAT_R32G32B32A32_SINT: return {m::RGBA32Sint, 16, 1};
  case DXGI_FORMAT_R32G32B32_TYPELESS: case DXGI_FORMAT_R32G32B32_FLOAT:
  case DXGI_FORMAT_R32G32B32_UINT: case DXGI_FORMAT_R32G32B32_SINT: return {0, 12, 1};
  case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: return {m::RGBA16Float, 8, 1};
  case DXGI_FORMAT_R16G16B16A16_UNORM: return {m::RGBA16Unorm, 8, 1};
  case DXGI_FORMAT_R16G16B16A16_UINT: return {m::RGBA16Uint, 8, 1};
  case DXGI_FORMAT_R16G16B16A16_SNORM: return {m::RGBA16Snorm, 8, 1};
  case DXGI_FORMAT_R16G16B16A16_SINT: return {m::RGBA16Sint, 8, 1};
  case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G32_FLOAT: return {m::RG32Float, 8, 1};
  case DXGI_FORMAT_R32G32_UINT: return {m::RG32Uint, 8, 1};
  case DXGI_FORMAT_R32G32_SINT: return {m::RG32Sint, 8, 1};
  case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    return {m::Depth32Float_Stencil8, 4, 1};
  case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT: return {m::X32_Stencil8, 4, 1};
  case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: return {m::RGB10A2Unorm, 4, 1};
  case DXGI_FORMAT_R10G10B10A2_UINT: return {m::RGB10A2Uint, 4, 1};
  case DXGI_FORMAT_R11G11B10_FLOAT: return {m::RG11B10Float, 4, 1};
  case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: return {m::RGBA8Unorm, 4, 1};
  case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return {m::RGBA8Unorm_sRGB, 4, 1};
  case DXGI_FORMAT_R8G8B8A8_UINT: return {m::RGBA8Uint, 4, 1};
  case DXGI_FORMAT_R8G8B8A8_SNORM: return {m::RGBA8Snorm, 4, 1};
  case DXGI_FORMAT_R8G8B8A8_SINT: return {m::RGBA8Sint, 4, 1};
  case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_FLOAT: return {m::RG16Float, 4, 1};
  case DXGI_FORMAT_R16G16_UNORM: return {m::RG16Unorm, 4, 1};
  case DXGI_FORMAT_R16G16_UINT: return {m::RG16Uint, 4, 1};
  case DXGI_FORMAT_R16G16_SNORM: return {m::RG16Snorm, 4, 1};
  case DXGI_FORMAT_R16G16_SINT: return {m::RG16Sint, 4, 1};
  case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_R32_FLOAT: return {m::R32Float, 4, 1};
  case DXGI_FORMAT_D32_FLOAT: return {m::Depth32Float, 4, 1};
  case DXGI_FORMAT_R32_UINT: return {m::R32Uint, 4, 1};
  case DXGI_FORMAT_R32_SINT: return {m::R32Sint, 4, 1};
  // Apple GPUs have no 24-bit depth: D24S8 becomes D32S8.
  case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    return {m::Depth32Float_Stencil8, 4, 1};
  case DXGI_FORMAT_X24_TYPELESS_G8_UINT: return {m::X32_Stencil8, 4, 1};
  case DXGI_FORMAT_R8G8_TYPELESS: case DXGI_FORMAT_R8G8_UNORM: return {m::RG8Unorm, 2, 1};
  case DXGI_FORMAT_R8G8_UINT: return {m::RG8Uint, 2, 1};
  case DXGI_FORMAT_R8G8_SNORM: return {m::RG8Snorm, 2, 1};
  case DXGI_FORMAT_R8G8_SINT: return {m::RG8Sint, 2, 1};
  case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R16_FLOAT: return {m::R16Float, 2, 1};
  case DXGI_FORMAT_D16_UNORM: return {m::Depth16Unorm, 2, 1};
  case DXGI_FORMAT_R16_UNORM: return {m::R16Unorm, 2, 1};
  case DXGI_FORMAT_R16_UINT: return {m::R16Uint, 2, 1};
  case DXGI_FORMAT_R16_SNORM: return {m::R16Snorm, 2, 1};
  case DXGI_FORMAT_R16_SINT: return {m::R16Sint, 2, 1};
  case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UNORM: return {m::R8Unorm, 1, 1};
  case DXGI_FORMAT_R8_UINT: return {m::R8Uint, 1, 1};
  case DXGI_FORMAT_R8_SNORM: return {m::R8Snorm, 1, 1};
  case DXGI_FORMAT_R8_SINT: return {m::R8Sint, 1, 1};
  case DXGI_FORMAT_A8_UNORM: return {m::A8Unorm, 1, 1};
  case DXGI_FORMAT_R9G9B9E5_SHAREDEXP: return {m::RGB9E5Float, 4, 1};
  case DXGI_FORMAT_B5G6R5_UNORM: return {m::B5G6R5Unorm, 2, 1};
  case DXGI_FORMAT_B5G5R5A1_UNORM: return {m::BGR5A1Unorm, 2, 1};
  case DXGI_FORMAT_B4G4R4A4_UNORM: return {m::ABGR4Unorm, 2, 1};
  case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM:
  case DXGI_FORMAT_B8G8R8X8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_UNORM: return {m::BGRA8Unorm, 4, 1};
  case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return {m::BGRA8Unorm_sRGB, 4, 1};
  // Block-compressed (4x4 texel blocks)
  case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: return {m::BC1_RGBA, 8, 4};
  case DXGI_FORMAT_BC1_UNORM_SRGB: return {m::BC1_RGBA_sRGB, 8, 4};
  case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM: return {m::BC2_RGBA, 16, 4};
  case DXGI_FORMAT_BC2_UNORM_SRGB: return {m::BC2_RGBA_sRGB, 16, 4};
  case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: return {m::BC3_RGBA, 16, 4};
  case DXGI_FORMAT_BC3_UNORM_SRGB: return {m::BC3_RGBA_sRGB, 16, 4};
  case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: return {m::BC4_RUnorm, 8, 4};
  case DXGI_FORMAT_BC4_SNORM: return {m::BC4_RSnorm, 8, 4};
  case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: return {m::BC5_RGUnorm, 16, 4};
  case DXGI_FORMAT_BC5_SNORM: return {m::BC5_RGSnorm, 16, 4};
  case DXGI_FORMAT_BC6H_TYPELESS: case DXGI_FORMAT_BC6H_UF16: return {m::BC6H_RGBUfloat, 16, 4};
  case DXGI_FORMAT_BC6H_SF16: return {m::BC6H_RGBFloat, 16, 4};
  case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM: return {m::BC7_RGBAUnorm, 16, 4};
  case DXGI_FORMAT_BC7_UNORM_SRGB: return {m::BC7_RGBAUnorm_sRGB, 16, 4};
  default: return {0, 0, 1};
  }
}

uint32_t vertex_format(DXGI_FORMAT f) {
  namespace v = mtlvtx;
  switch (f) {
  case DXGI_FORMAT_R32_FLOAT: return v::Float;
  case DXGI_FORMAT_R32G32_FLOAT: return v::Float2;
  case DXGI_FORMAT_R32G32B32_FLOAT: return v::Float3;
  case DXGI_FORMAT_R32G32B32A32_FLOAT: return v::Float4;
  case DXGI_FORMAT_R32_SINT: return v::Int;
  case DXGI_FORMAT_R32G32_SINT: return v::Int2;
  case DXGI_FORMAT_R32G32B32_SINT: return v::Int3;
  case DXGI_FORMAT_R32G32B32A32_SINT: return v::Int4;
  case DXGI_FORMAT_R32_UINT: return v::UInt;
  case DXGI_FORMAT_R32G32_UINT: return v::UInt2;
  case DXGI_FORMAT_R32G32B32_UINT: return v::UInt3;
  case DXGI_FORMAT_R32G32B32A32_UINT: return v::UInt4;
  case DXGI_FORMAT_R16_FLOAT: return v::Half;
  case DXGI_FORMAT_R16G16_FLOAT: return v::Half2;
  case DXGI_FORMAT_R16G16B16A16_FLOAT: return v::Half4;
  case DXGI_FORMAT_R16G16_UNORM: return v::UShort2Normalized;
  case DXGI_FORMAT_R16G16B16A16_UNORM: return v::UShort4Normalized;
  case DXGI_FORMAT_R16G16_SNORM: return v::Short2Normalized;
  case DXGI_FORMAT_R16G16B16A16_SNORM: return v::Short4Normalized;
  case DXGI_FORMAT_R8G8_UNORM: return v::UChar2Normalized;
  case DXGI_FORMAT_R8G8B8A8_UNORM: return v::UChar4Normalized;
  case DXGI_FORMAT_R8G8B8A8_UINT: return v::UChar4;
  case DXGI_FORMAT_B8G8R8A8_UNORM: return v::UChar4Normalized_BGRA;
  case DXGI_FORMAT_R10G10B10A2_UNORM: return v::UInt1010102Normalized;
  case DXGI_FORMAT_R11G11B10_FLOAT: return v::FloatRG11B10;
  case DXGI_FORMAT_R8G8B8A8_SNORM: return v::Char4Normalized;
  case DXGI_FORMAT_R8G8B8A8_SINT: return v::Char4;
  case DXGI_FORMAT_R8G8_UINT: return v::UChar2;
  case DXGI_FORMAT_R8G8_SINT: return v::Char2;
  case DXGI_FORMAT_R8G8_SNORM: return v::Char2Normalized;
  case DXGI_FORMAT_R16G16_UINT: return v::UShort2;
  case DXGI_FORMAT_R16G16B16A16_UINT: return v::UShort4;
  case DXGI_FORMAT_R16G16_SINT: return v::Short2;
  case DXGI_FORMAT_R16G16B16A16_SINT: return v::Short4;
  case DXGI_FORMAT_R8_UINT: return v::UChar;
  case DXGI_FORMAT_R8_SINT: return v::Char;
  case DXGI_FORMAT_R8_UNORM: return v::UCharNormalized;
  case DXGI_FORMAT_R8_SNORM: return v::CharNormalized;
  case DXGI_FORMAT_R16_UINT: return v::UShort;
  case DXGI_FORMAT_R16_SINT: return v::Short;
  case DXGI_FORMAT_R16_UNORM: return v::UShortNormalized;
  case DXGI_FORMAT_R16_SNORM: return v::ShortNormalized;
  default: return 0;
  }
}

bool is_depth_format(uint32_t m) {
  return m == mtlfmt::Depth16Unorm || m == mtlfmt::Depth32Float || m == mtlfmt::Depth32Float_Stencil8;
}
bool has_stencil(uint32_t m) { return m == mtlfmt::Depth32Float_Stencil8; }

D3D12_RESOURCE_DESC normalize_desc(const D3D12_RESOURCE_DESC &in) {
  D3D12_RESOURCE_DESC d = in;
  if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
    d.MipLevels = 1;
    if (!d.Alignment) d.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    return d;
  }
  if (d.MipLevels == 0) {
    uint64_t m = std::max<uint64_t>(d.Width, d.Height);
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) m = std::max<uint64_t>(m, d.DepthOrArraySize);
    UINT16 levels = 1;
    while (m > 1) { m >>= 1; levels++; }
    d.MipLevels = levels;
  }
  if (!d.Alignment)
    d.Alignment = d.SampleDesc.Count > 1 ? D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT
                                         : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  return d;
}

// ---- Device ----

HRESULT Device::init() {
  d3dmtl_device_create a = {};
  a.abi_version = D3DMTL_ABI_VERSION;
#ifdef _WIN32
  a.exe_base = (uint64_t)(uintptr_t)GetModuleHandleW(nullptr);
#endif
  if (backend_call(D3DMTL_CALL_DEVICE_CREATE, &a) != D3DMTL_OK) return E_FAIL;
  handle_ = a.device;
  memcpy(name_, a.name, sizeof(name_));
  argument_buffers_tier_ = a.argument_buffers_tier;
  caps_sparse_ = a.supports_placement_sparse != 0;
  caps_rt_ = a.supports_raytracing != 0;
  caps_denoiser_ = a.supports_denoiser != 0;
  experimental_shaders_ = g_experimental_shader_models.load(std::memory_order_acquire);
  total_memory_ = a.total_memory ? a.total_memory : (64ull << 30);
#ifdef _WIN32
  {
    struct D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME {
      WCHAR DeviceName[CCHDEVICENAME];
      UINT hAdapter;
      LUID AdapterLuid;
      UINT VidPnSourceId;
    };
    struct D3DKMT_CLOSEADAPTER { UINT hAdapter; };
    luid_ = {0x4d544c34, 0};
    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    if (!gdi) gdi = LoadLibraryW(L"gdi32.dll");
    if (gdi) {
      using PFN_Open = LONG(WINAPI *)(D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME *);
      using PFN_Close = LONG(WINAPI *)(const D3DKMT_CLOSEADAPTER *);
      auto open_fn = reinterpret_cast<PFN_Open>(reinterpret_cast<void *>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromGdiDisplayName")));
      auto close_fn = reinterpret_cast<PFN_Close>(reinterpret_cast<void *>(GetProcAddress(gdi, "D3DKMTCloseAdapter")));
      if (open_fn) {
        WCHAR dev_name[CCHDEVICENAME] = L"\\\\.\\DISPLAY1";
        DISPLAY_DEVICEW dd = {};
        dd.cb = sizeof(dd);
        for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); i++) {
          if (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) {
            memcpy(dev_name, dd.DeviceName, sizeof(dev_name));
            break;
          }
        }
        D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME open = {};
        memcpy(open.DeviceName, dev_name, sizeof(dev_name));
        if (open_fn(&open) == 0 && (open.AdapterLuid.LowPart || open.AdapterLuid.HighPart)) {
          if (close_fn && open.hAdapter) {
            D3DKMT_CLOSEADAPTER cl = {open.hAdapter};
            close_fn(&cl);
          }
          luid_ = open.AdapterLuid;
        }
      }
    }
  }
#else
  luid_.LowPart = 0x4d544c34;
#endif
  D3D12MTL_LOG("device: %s (apple%u, argument buffers tier %u)", name_, a.gpu_family_apple, a.argument_buffers_tier + 1);
  return S_OK;
}

namespace {
std::mutex &device_singleton_lock() {
  static auto *m = new std::mutex;
  return *m;
}
Device *&live_singleton_device() {
  static Device *d = nullptr;
  return d;
}
} // namespace

ULONG STDMETHODCALLTYPE Device::Release() {
  ULONG r = --refs_;
  if (r == 0) {
    {
      std::lock_guard<std::mutex> g(device_singleton_lock());
      if (live_singleton_device() == this) live_singleton_device() = nullptr;
    }
    delete this;
  }
  return r;
}

Device::~Device() {
  if (handle_) {
    d3dmtl_handle_arg a = {handle_};
    backend_call(D3DMTL_CALL_DEVICE_DESTROY, &a);
  }
}

void Device::register_fence_core(const std::shared_ptr<FenceCore> &c) {
  if (!c) return;
  bool removed = false;
  {
    std::lock_guard<std::mutex> g(fences_lock_);
    fences_.erase(std::remove_if(fences_.begin(), fences_.end(), [](const auto &w) { return w.expired(); }), fences_.end());
    fences_.push_back(c);
    removed = FAILED(removed_reason_.load(std::memory_order_acquire));
  }
  if (removed && c->event) {
    d3dmtl_event_op op = {c->event, UINT64_MAX, 0};
    backend_call(D3DMTL_CALL_EVENT_SIGNAL_CPU, &op);
  }
}

void Device::register_swapchain_latency(HANDLE ev, bool add) {
  if (!ev) return;
  std::lock_guard<std::mutex> g(swapchain_lat_lock_);
  if (add) {
    swapchain_latency_events_.push_back(ev);
  } else {
    swapchain_latency_events_.erase(
        std::remove(swapchain_latency_events_.begin(), swapchain_latency_events_.end(), ev),
        swapchain_latency_events_.end());
  }
}

void STDMETHODCALLTYPE Device::RemoveDevice() {
  std::vector<std::shared_ptr<FenceCore>> live;
  {
    std::lock_guard<std::mutex> g(fences_lock_);
    HRESULT expected = S_OK;
    removed_reason_.compare_exchange_strong(expected, DXGI_ERROR_DEVICE_REMOVED, std::memory_order_acq_rel);
    for (auto &w : fences_)
      if (auto sp = w.lock()) live.push_back(std::move(sp));
  }
  for (auto &c : live) {
    if (c && c->event) {
      d3dmtl_event_op op = {c->event, UINT64_MAX, 0};
      backend_call(D3DMTL_CALL_EVENT_SIGNAL_CPU, &op);
    }
  }
#ifdef _WIN32
  {
    std::lock_guard<std::mutex> g(swapchain_lat_lock_);
    for (HANDLE ev : swapchain_latency_events_)
      if (ev) SetEvent(ev);
  }
#endif
}

HRESULT STDMETHODCALLTYPE Device::CreateCommandQueue(const D3D12_COMMAND_QUEUE_DESC *pDesc, REFIID riid, void **ppv) {
  if (ppv) *ppv = nullptr;
  if (!pDesc) return E_INVALIDARG;
  if (FAILED(GetDeviceRemovedReason())) return GetDeviceRemovedReason();
  if (!ppv) return S_FALSE;
  return create_object<CommandQueue>(riid, ppv, this, *pDesc);
}

HRESULT STDMETHODCALLTYPE Device::CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE type, REFIID riid, void **ppv) {
  if (ppv) *ppv = nullptr;
  auto *a = new CommandAllocator(this, type);
  if (!ppv) { a->Release(); return S_FALSE; }
  HRESULT hr = a->QueryInterface(riid, ppv);
  a->Release();
  return hr;
}

HRESULT STDMETHODCALLTYPE Device::CreateCommandList(UINT nodeMask, D3D12_COMMAND_LIST_TYPE type,
                                                    ID3D12CommandAllocator *pAllocator, ID3D12PipelineState *pInitialState,
                                                    REFIID riid, void **ppv) {
  if (ppv) *ppv = nullptr;
  if (!pAllocator) return E_INVALIDARG;
  auto *l = new CommandList(this, type);
  l->Reset(pAllocator, pInitialState); // a new list starts open, recording
  if (!ppv) { l->Release(); return S_FALSE; }
  HRESULT hr = l->QueryInterface(riid, ppv);
  l->Release();
  return hr;
}

HRESULT STDMETHODCALLTYPE Device::CreateDescriptorHeap(const D3D12_DESCRIPTOR_HEAP_DESC *pDesc, REFIID riid, void **ppv) {
  if (!pDesc) return E_INVALIDARG;
  return create_object<DescriptorHeap>(riid, ppv, this, *pDesc);
}

UINT STDMETHODCALLTYPE Device::GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE type) {
  return DescriptorHeap::increment(type);
}

void STDMETHODCALLTYPE Device::CreateDepthStencilView(ID3D12Resource *pResource, const D3D12_DEPTH_STENCIL_VIEW_DESC *pDesc,
                                                      D3D12_CPU_DESCRIPTOR_HANDLE dest) {
  auto *d = reinterpret_cast<RtvDescriptor *>(dest.ptr);
  memset(d, 0, sizeof(*d));
  if (!pResource) return;
  auto *r = static_cast<Resource *>(pResource);
  uint32_t lvl = 0, sl0 = 0, nsl = 1;
  DXGI_FORMAT resolved_fmt = DXGI_FORMAT_UNKNOWN;
  if (!validate_texture_dsv(r, pDesc, lvl, sl0, nsl, resolved_fmt)) {
    D3D12MTL_ERR("CreateDepthStencilView: invalid DSV refused (res fmt %u, view fmt %u)",
                 r->desc().Format, pDesc ? pDesc->Format : 0);
    return;
  }
  d->texture = r->handle();
  d->resource = r->handle();
  d->mtl_format = format_info(resolved_fmt).mtl ? format_info(resolved_fmt).mtl : r->mtl_format();
  d->level = lvl;
  d->slice = sl0;
  d->layers = (nsl && !sl0) ? nsl : 1;
}

void STDMETHODCALLTYPE Device::CreateRenderTargetView(ID3D12Resource *pResource, const D3D12_RENDER_TARGET_VIEW_DESC *pDesc,
                                                      D3D12_CPU_DESCRIPTOR_HANDLE dest) {
  auto *d = reinterpret_cast<RtvDescriptor *>(dest.ptr);
  memset(d, 0, sizeof(*d));
  if (!pResource) return; // null descriptor
  auto *r = static_cast<Resource *>(pResource);
  uint32_t lvl = 0, sl0 = 0, nsl = 1;
  DXGI_FORMAT resolved_fmt = DXGI_FORMAT_UNKNOWN;
  if (!validate_texture_rtv(r, pDesc, lvl, sl0, nsl, resolved_fmt)) {
    D3D12MTL_ERR("CreateRenderTargetView: invalid RTV refused (res fmt %u, view fmt %u)",
                 r->desc().Format, pDesc ? pDesc->Format : 0);
    return;
  }
  d->texture = r->handle();
  d->resource = r->handle();
  d->mtl_format = r->mtl_format();
  d->level = lvl;
  d->slice = sl0;
  d->layers = nsl;
  uint32_t fmt = format_info(resolved_fmt).mtl;
  if (fmt && fmt != r->mtl_format()) {
    uint32_t type = r->texture_type() == mtltex::Type3D ? mtltex::Type3D : mtltex::Type2D;
    if (d3dmtl_handle v = r->view_handle(fmt, type, d->level, type == mtltex::Type3D ? 0 : d->slice)) {
      d->texture = v;
      d->level = 0;
      if (type != mtltex::Type3D) d->slice = 0;
      else d->layers = std::max<uint32_t>(1, d->layers);
      if (type != mtltex::Type3D) d->layers = 1;
      d->mtl_format = fmt;
    } else {
      memset(d, 0, sizeof(*d));
      return;
    }
  }
  if (!d->layers) d->layers = 1;
  if (d->layers > 1 && d->slice) {
    static bool once;
    if (!once) { once = true; D3D12MTL_ERR("layered render target view starting at slice %u: only that slice is bound", d->slice); }
    d->layers = 1;
  }
}

D3D12_HEAP_PROPERTIES Device::custom_heap_properties(UINT nodeMask, D3D12_HEAP_TYPE heapType) const {
  D3D12_HEAP_PROPERTIES p = {};
  p.Type = D3D12_HEAP_TYPE_CUSTOM;
  p.MemoryPoolPreference = D3D12_MEMORY_POOL_L0; // UMA (features.cpp reports UMA = TRUE, CacheCoherentUMA = TRUE)
  const UINT mask = nodeMask ? nodeMask : 1u;
  p.CreationNodeMask = mask;
  p.VisibleNodeMask = mask;
  switch ((int)heapType) {
  case D3D12_HEAP_TYPE_DEFAULT:
    p.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
    break;
  case D3D12_HEAP_TYPE_UPLOAD:
  case 5 /* D3D12_HEAP_TYPE_GPU_UPLOAD */:
    // CacheCoherentUMA = TRUE -> WRITE_BACK in L0 per D3D12 GPU Upload Heaps specification.
    p.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
    break;
  case D3D12_HEAP_TYPE_READBACK:
    p.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
    break;
  default:
    p.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    p.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    break;
  }
  return p;
}

HRESULT STDMETHODCALLTYPE Device::CreateCommittedResource(const D3D12_HEAP_PROPERTIES *pHeap, D3D12_HEAP_FLAGS flags,
                                                          const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES state,
                                                          const D3D12_CLEAR_VALUE *pClear, REFIID riid, void **ppv) {
  if (ppv) *ppv = nullptr;
  if (!pHeap || !pDesc) return E_INVALIDARG;
  if (FAILED(GetDeviceRemovedReason())) return GetDeviceRemovedReason();
  // Validate UMA heap properties: L1 and GPU_UPLOAD (when unsupported) are invalid on UMA.
  if ((int)pHeap->Type == 5 /* D3D12_HEAP_TYPE_GPU_UPLOAD */) return E_INVALIDARG;
  if (pHeap->Type == D3D12_HEAP_TYPE_CUSTOM) {
    if (pHeap->MemoryPoolPreference != D3D12_MEMORY_POOL_L0) return E_INVALIDARG;
    if (pHeap->CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE &&
        pHeap->CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE &&
        pHeap->CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_WRITE_BACK)
      return E_INVALIDARG;
  } else if (pHeap->Type != D3D12_HEAP_TYPE_DEFAULT && pHeap->Type != D3D12_HEAP_TYPE_UPLOAD &&
             pHeap->Type != D3D12_HEAP_TYPE_READBACK) {
    return E_INVALIDARG;
  } else if (pHeap->MemoryPoolPreference != D3D12_MEMORY_POOL_UNKNOWN ||
             pHeap->CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_UNKNOWN) {
    return E_INVALIDARG;
  }
  if ((pHeap->Type == D3D12_HEAP_TYPE_UPLOAD || pHeap->Type == D3D12_HEAP_TYPE_READBACK) &&
      (pDesc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
    return E_INVALIDARG;
  D3D12_RESOURCE_ALLOCATION_INFO ai = allocation_info(1, pDesc, nullptr);
  if (ai.SizeInBytes == UINT64_MAX) return E_INVALIDARG;
  if (ai.SizeInBytes > total_memory_) return E_OUTOFMEMORY;
  if (!ppv) return S_FALSE;
  return create_object<Resource>(riid, ppv, this, *pHeap, flags, *pDesc);
}

HRESULT STDMETHODCALLTYPE Device::CreateFence(UINT64 initial, D3D12_FENCE_FLAGS flags, REFIID riid, void **ppv) {
  if (ppv) *ppv = nullptr;
  if (FAILED(GetDeviceRemovedReason())) return GetDeviceRemovedReason();
  if (!ppv) return S_FALSE;
  return create_object<Fence>(riid, ppv, this, initial, flags);
}

void STDMETHODCALLTYPE Device::GetCopyableFootprints(const D3D12_RESOURCE_DESC *pDesc, UINT first, UINT num,
                                                     UINT64 base, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *layouts,
                                                     UINT *num_rows, UINT64 *row_sizes, UINT64 *total) {
  if (!pDesc) {
    if (total) *total = UINT64_MAX;
    return;
  }
  D3D12_RESOURCE_DESC d = normalize_desc(*pDesc);
  if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
    if (first == 0 && num > 0) {
      if (layouts) {
        layouts[0].Offset = base;
        layouts[0].Footprint = {DXGI_FORMAT_UNKNOWN, (UINT)d.Width, 1, 1, (UINT)d.Width};
      }
      if (num_rows) num_rows[0] = 1;
      if (row_sizes) row_sizes[0] = d.Width;
      if (total) *total = d.Width;
    } else if (total) {
      *total = UINT64_MAX;
    }
    return;
  }
  FormatInfo fi = format_info(d.Format);
  if (!fi.bytes) {
    D3D12MTL_ERR("GetCopyableFootprints: unsupported format %u", d.Format);
    if (total) *total = UINT64_MAX;
    return;
  }
  const bool planar_ds = (d.Format == DXGI_FORMAT_D24_UNORM_S8_UINT || d.Format == DXGI_FORMAT_R24G8_TYPELESS ||
                          d.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT || d.Format == DXGI_FORMAT_R32G8X24_TYPELESS);
  const UINT planes = planar_ds ? 2u : 1u;
  const UINT array = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : (UINT)d.DepthOrArraySize;
  const UINT per_plane = (UINT)d.MipLevels * array;
  const UINT max_subs = per_plane * planes;
  if (first >= max_subs && num > 0) {
    if (total) *total = UINT64_MAX;
    return;
  }
  const UINT64 pitch_align = planar_ds ? D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT : D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
  UINT64 rel_off = 0, end = 0;
  for (UINT i = 0; i < num; i++) {
    UINT sub = first + i;
    if (sub >= max_subs) break;
    UINT plane = sub / per_plane;
    UINT level = sub % d.MipLevels;
    UINT w = std::max<UINT>(1, (UINT)(d.Width >> level));
    UINT h = std::max<UINT>(1, d.Height >> level);
    UINT depth = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? std::max<UINT>(1, d.DepthOrArraySize >> level) : 1;
    UINT block = planar_ds ? 1u : fi.block;
    UINT bpp = planar_ds ? (plane == 0 ? 4u : 1u) : fi.bytes;
    DXGI_FORMAT fp_fmt = planar_ds ? (plane == 0 ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R8_TYPELESS) : d.Format;
    UINT bw = (w + block - 1) / block, bh = (h + block - 1) / block; // in blocks
    UINT64 row = (UINT64)bw * bpp;
    UINT pitch = (UINT)((row + pitch_align - 1) & ~(pitch_align - 1));
    if (layouts) {
      layouts[i].Offset = base + rel_off;
      // D3D12 rounds block-compressed footprints up to whole blocks
      layouts[i].Footprint = {fp_fmt, block > 1 ? bw * block : w, block > 1 ? bh * block : h, depth, pitch};
    }
    if (num_rows) num_rows[i] = bh;
    if (row_sizes) row_sizes[i] = row;
    end = rel_off + (UINT64)pitch * (bh * depth - 1) + row;
    rel_off = (end + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) & ~(UINT64)(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
  }
  if (total) *total = end;
}

} // namespace d3d12mtl

// ---- exports ----

#include "../wine/x64_bridge.hpp"

using namespace d3d12mtl;

extern "C" D3D12MTL_EXPORT HRESULT WINAPI D3D12CreateDevice(IUnknown *pAdapter, D3D_FEATURE_LEVEL MinimumFeatureLevel, REFIID riid,
                                            void **ppDevice) {
  D3D12MTL_X64_FWD(D3D12CreateDevice, pAdapter, MinimumFeatureLevel, riid, ppDevice);
  if (ppDevice) *ppDevice = nullptr;
  log_printf("d3d12mtl: ", "D3D12CreateDevice(adapter %p, minimum feature level %#x)", (void *)pAdapter, MinimumFeatureLevel);
  if (MinimumFeatureLevel < D3D_FEATURE_LEVEL_11_0 || MinimumFeatureLevel > kMaxFeatureLevel) {
    D3D12MTL_ERR("D3D12CreateDevice: feature level %#x requested, valid range is 11_0..%#x", MinimumFeatureLevel, kMaxFeatureLevel);
    return E_INVALIDARG;
  }
#ifdef _WIN32
  if (pAdapter) {
    // Accept IDXGIAdapter or IDXCoreAdapter without leaking any reference on pAdapter.
    static constexpr GUID kIdxgiAdapter = {0x2411e7e1, 0x12ac, 0x4ccf, {0xbd, 0x14, 0x97, 0x98, 0xe8, 0x53, 0x4d, 0xc0}};
    static constexpr GUID kIdxcoreAdapter = {0xf0db4c7f, 0xfe5a, 0x42a2, {0xbd, 0x62, 0xf2, 0xa6, 0xcf, 0x6f, 0xc8, 0x3e}};
    IUnknown *probe = nullptr;
    if (SUCCEEDED(pAdapter->QueryInterface(kIdxgiAdapter, (void **)&probe)) && probe) {
      probe->Release();
    } else if (SUCCEEDED(pAdapter->QueryInterface(kIdxcoreAdapter, (void **)&probe)) && probe) {
      probe->Release();
    } else {
      return E_INVALIDARG;
    }
  }
#endif
  // Singleton per adapter LUID while a live Device exists (matches D3D12 on Windows).
  {
    std::lock_guard<std::mutex> g(device_singleton_lock());
    Device *cur = live_singleton_device();
    if (cur && cur->try_addref()) {
      HRESULT removed = cur->GetDeviceRemovedReason();
      if (FAILED(removed)) {
        cur->Release();
        return removed;
      }
      if (!ppDevice) {
        cur->Release();
        return S_FALSE;
      }
      HRESULT hr = cur->QueryInterface(riid, ppDevice);
      cur->Release();
      return hr;
    }
  }
  // Capability probe (ppDevice == nullptr): avoid constructing/destroying a Metal device + MTL4Compiler.
  if (!ppDevice) return S_FALSE;
  auto *obj = new Device;
  HRESULT hr = obj->init();
  if (FAILED(hr)) { obj->Release(); return hr; }
  {
    std::lock_guard<std::mutex> g(device_singleton_lock());
    if (!live_singleton_device()) live_singleton_device() = obj;
  }
  hr = obj->QueryInterface(riid, ppDevice);
  obj->Release();
  return hr;
}

extern "C" D3D12MTL_EXPORT HRESULT WINAPI D3D12GetDebugInterface(REFIID riid, void **ppvDebug) {
  D3D12MTL_X64_FWD(D3D12GetDebugInterface, riid, ppvDebug);
  D3D12MTL_LOG("D3D12GetDebugInterface: no debug layer");
  if (ppvDebug) *ppvDebug = nullptr;
  return E_NOINTERFACE;
}

namespace {
// CLSID_D3D12SDKConfiguration & CLSID_D3D12DeviceFactory: defined inline so PE builds do not depend on an external GUID archive.
static constexpr GUID kClsidD3D12SDKConfiguration = {
    0x7cda6aca, 0xa03e, 0x49c8, {0x94, 0x58, 0x03, 0x34, 0xd2, 0x0e, 0x07, 0xce}};
static constexpr GUID kClsidD3D12DeviceFactory = {
    0x114863bf, 0xc386, 0x4aee, {0xb3, 0x9d, 0x8f, 0x0b, 0xbb, 0x06, 0x29, 0x55}};

class DeviceFactory final : public ComObject<ID3D12DeviceFactory, ID3D12DeviceFactory> {
public:
  HRESULT STDMETHODCALLTYPE InitializeFromGlobalState() override { return S_OK; }
  HRESULT STDMETHODCALLTYPE ApplyToGlobalState() override { return S_OK; }
  HRESULT STDMETHODCALLTYPE SetFlags(D3D12_DEVICE_FACTORY_FLAGS flags) override {
    flags_ = flags;
    return S_OK;
  }
  D3D12_DEVICE_FACTORY_FLAGS STDMETHODCALLTYPE GetFlags() override { return flags_; }
  HRESULT STDMETHODCALLTYPE GetConfigurationInterface(REFCLSID clsid, REFIID iid, void **ppv) override {
    return D3D12GetInterface(clsid, iid, ppv);
  }
  HRESULT STDMETHODCALLTYPE EnableExperimentalFeatures(UINT n, const IID *iids, void *configs, UINT *sizes) override {
    return D3D12EnableExperimentalFeatures(n, iids, configs, sizes);
  }
  HRESULT STDMETHODCALLTYPE CreateDevice(IUnknown *adapter, D3D_FEATURE_LEVEL feature_level, REFIID riid,
                                         void **ppvDevice) override {
    if (ppvDevice) *ppvDevice = nullptr;
    if (feature_level > kMaxFeatureLevel) return E_INVALIDARG;
    if (!ppvDevice) return S_FALSE;
    if (flags_ & D3D12_DEVICE_FACTORY_FLAG_DISALLOW_STORING_NEW_DEVICE_AS_SINGLETON) {
      return create_object<Device>(riid, ppvDevice);
    }
    return D3D12CreateDevice(adapter, feature_level, riid, ppvDevice);
  }

private:
  D3D12_DEVICE_FACTORY_FLAGS flags_ = D3D12_DEVICE_FACTORY_FLAG_NONE;
};

class SDKConfiguration final
    : public ComObject<ID3D12SDKConfiguration1, ID3D12SDKConfiguration1, ID3D12SDKConfiguration> {
public:
  HRESULT STDMETHODCALLTYPE SetSDKVersion(UINT version, LPCSTR path) override {
    D3D12MTL_LOG("ID3D12SDKConfiguration::SetSDKVersion(%u, %s): ok", version, path ? path : "(null)");
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE CreateDeviceFactory(UINT version, LPCSTR path, REFIID riid, void **ppvFactory) override {
    if (ppvFactory) *ppvFactory = nullptr;
    if (!ppvFactory) return E_POINTER;
    D3D12MTL_LOG("ID3D12SDKConfiguration1::CreateDeviceFactory(%u, %s): ok", version, path ? path : "(null)");
    auto *fac = new DeviceFactory;
    HRESULT hr = fac->QueryInterface(riid, ppvFactory);
    fac->Release();
    return hr;
  }
  void STDMETHODCALLTYPE FreeUnusedSDKs() override {}
};
} // namespace

// Agility SDK version symbol (619 matches GPTK 4.0b3 d3d12core.dll).
extern "C" D3D12MTL_EXPORT const UINT D3D12SDKVersion = 619;

// Agility SDK configuration (ID3D12SDKConfiguration1) & ID3D12DeviceFactory via D3D12GetInterface.
extern "C" D3D12MTL_EXPORT HRESULT WINAPI D3D12GetInterface(REFCLSID clsid, REFIID riid, void **ppv) {
  D3D12MTL_X64_FWD(D3D12GetInterface, clsid, riid, ppv);
  if (ppv) *ppv = nullptr;
  if (clsid == kClsidD3D12SDKConfiguration) {
    if (!ppv) return E_POINTER;
    auto *cfg = new SDKConfiguration;
    HRESULT hr = cfg->QueryInterface(riid, ppv);
    cfg->Release();
    return hr;
  }
  if (clsid == kClsidD3D12DeviceFactory) {
    if (!ppv) return E_POINTER;
    auto *fac = new DeviceFactory;
    HRESULT hr = fac->QueryInterface(riid, ppv);
    fac->Release();
    return hr;
  }
  D3D12MTL_LOG("D3D12GetInterface: not supported");
  return E_NOINTERFACE;
}

extern "C" D3D12MTL_EXPORT HRESULT WINAPI D3D12EnableExperimentalFeatures(UINT n, const IID *iids, void *configs,
                                                                         UINT *sizes) {
  D3D12MTL_X64_FWD(D3D12EnableExperimentalFeatures, n, iids, configs, sizes);
  static constexpr GUID kD3D12ExperimentalShaderModels = {
      0x76f5573e, 0xf13a, 0x40f5, {0xb2, 0x97, 0x81, 0xce, 0x9e, 0x18, 0x93, 0x3f}};
  if (n == 0) {
    g_experimental_shader_models.store(false, std::memory_order_release);
    return S_OK;
  }
  if (!iids) return E_INVALIDARG;
  for (UINT i = 0; i < n; i++) {
    if (iids[i] != kD3D12ExperimentalShaderModels) {
      D3D12MTL_LOG("D3D12EnableExperimentalFeatures(%u): unrecognized feature", n);
      return E_NOINTERFACE;
    }
  }
  g_experimental_shader_models.store(true, std::memory_order_release);
  return S_OK;
}

extern "C" D3D12MTL_EXPORT HRESULT WINAPI D3D12CreateRootSignatureDeserializer(const void *data, SIZE_T size, REFIID riid, void **ppv) {
  D3D12MTL_X64_FWD(D3D12CreateRootSignatureDeserializer, data, size, riid, ppv);
  D3D12MTL_ERR("D3D12CreateRootSignatureDeserializer is not implemented yet");
  if (ppv) *ppv = nullptr;
  return E_NOTIMPL;
}

extern "C" D3D12MTL_EXPORT HRESULT WINAPI D3D12CreateVersionedRootSignatureDeserializer(const void *data, SIZE_T size, REFIID riid,
                                                                                       void **ppv) {
  D3D12MTL_X64_FWD(D3D12CreateVersionedRootSignatureDeserializer, data, size, riid, ppv);
  D3D12MTL_ERR("D3D12CreateVersionedRootSignatureDeserializer is not implemented yet");
  if (ppv) *ppv = nullptr;
  return E_NOTIMPL;
}

extern "C" D3D12MTL_EXPORT uint64_t d3d12mtl_debug_backend_calls(void) {
  D3D12MTL_X64_FWD(d3d12mtl_debug_backend_calls);
  return g_backend_calls.load();
}
