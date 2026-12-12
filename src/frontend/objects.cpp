// d3d12mtl — SPDX-License-Identifier: LGPL-2.1-or-later
// Resources, descriptor heaps, fences, command queues.
#include <atomic>
#include "frontend.hpp"
#include "../common/formats.hpp"

#include <algorithm>
#include <ctime>
#include <thread>

namespace d3d12mtl {

// ---- Resource ----

namespace {
bool is_typeless(DXGI_FORMAT f) {
  switch (f) {
  case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_R10G10B10A2_TYPELESS:
  case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32_TYPELESS:
    return true;
  default: return false;
  }
}
// Formats games commonly view as their sRGB twin (or the reverse).
bool has_srgb_pair(DXGI_FORMAT f) {
  return f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM ||
         f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
}
} // namespace

Resource::Resource(Device *device, const D3D12_HEAP_PROPERTIES &heap, D3D12_HEAP_FLAGS flags,
                   const D3D12_RESOURCE_DESC &desc, const Placement &place)
    : ComObject(device), heap_(heap), heap_flags_(flags), desc_(normalize_desc(desc)), place_(place) {
  if (place_.ref) place_.ref->AddRef();
}

HRESULT Resource::texture_args(d3dmtl_texture_create &a, uint32_t storage) {
  FormatInfo fi = format_info(desc_.Format);
  if (!fi.mtl) {
    D3D12MTL_ERR("CreateCommittedResource: unsupported format %u", desc_.Format);
    return E_INVALIDARG;
  }
  mtl_format_ = fi.mtl;
  // A depth buffer made from a typeless/colour-looking format (R32_TYPELESS, R16 for depth):
  // Metal needs the depth format on the texture itself. Its SRVs then read the depth texture.
  if (desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
    if (mtl_format_ == mtlfmt::R32Float) mtl_format_ = mtlfmt::Depth32Float;
    if (mtl_format_ == mtlfmt::R16Float || mtl_format_ == mtlfmt::R16Unorm) mtl_format_ = mtlfmt::Depth16Unorm;
  }
  a.device = device()->handle();
  a.pixel_format = mtl_format_;
  a.width = (uint32_t)desc_.Width;
  a.height = desc_.Height;
  a.depth_or_array = desc_.DepthOrArraySize;
  a.mip_levels = desc_.MipLevels;
  a.sample_count = desc_.SampleDesc.Count;
  bool array = desc_.DepthOrArraySize > 1;
  switch (desc_.Dimension) {
  case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
    // Metal shader converter reads HLSL 1D textures as 2D (arrays): allocate them 2D, 1 texel high.
    a.kind = array ? D3DMTL_TEX_2D_ARRAY : D3DMTL_TEX_2D;
    texture_type_ = array ? mtltex::Type2DArray : mtltex::Type2D;
    break;
  case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
    if (desc_.SampleDesc.Count > 1) {
      a.kind = array ? D3DMTL_TEX_2D_MS_ARRAY : D3DMTL_TEX_2D_MS;
      texture_type_ = array ? mtltex::Type2DMultisampleArray : mtltex::Type2DMultisample;
    } else {
      a.kind = array ? D3DMTL_TEX_2D_ARRAY : D3DMTL_TEX_2D;
      texture_type_ = array ? mtltex::Type2DArray : mtltex::Type2D;
    }
    break;
  case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
    a.kind = D3DMTL_TEX_3D;
    texture_type_ = mtltex::Type3D;
    break;
  default: return E_INVALIDARG;
  }
  // Views in another format need MTLTextureUsagePixelFormatView, which disables Apple GPU
  // lossless framebuffer compression (2.17x read / 1.41x write bandwidth loss on M1-M5).
  // Metal exempts Linear <-> sRGB view pairs from PixelFormatView, so only attach it for
  // typeless formats, explicit castable formats, or UAV-capable sRGB pairs.
  static const bool force_srgb_view = getenv_any("D3D12MTL_FORCE_SRGB_FORMAT_VIEW") != nullptr;
  if ((is_typeless(desc_.Format) ||
       (has_srgb_pair(desc_.Format) &&
        (force_srgb_view || (desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))) &&
      !is_depth_format(mtl_format_))
    a.usage |= D3DMTL_TEX_USAGE_PIXEL_FORMAT_VIEW;
  // Depth-stencil textures that shaders may read get stencil views (X32_Stencil8, swizzled).
  if (mtl_format_ == mtlfmt::Depth32Float_Stencil8 && !(desc_.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
    a.usage |= D3DMTL_TEX_USAGE_PIXEL_FORMAT_VIEW;
  if (force_format_view) a.usage |= D3DMTL_TEX_USAGE_PIXEL_FORMAT_VIEW; // castable formats (ID3D12Device10)
  if (sparse) a.usage |= D3DMTL_TEX_USAGE_SPARSE;
  if (!(desc_.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) a.usage |= D3DMTL_TEX_USAGE_SHADER_READ;
  if (desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) a.usage |= D3DMTL_TEX_USAGE_SHADER_WRITE;
  if (desc_.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
    a.usage |= D3DMTL_TEX_USAGE_RENDER_TARGET;
  // Textures stay private even in CPU-visible heaps: D3D12 maps those only for
  // WriteToSubresource/ReadFromSubresource, which go through copies here.
  a.storage = D3DMTL_STORAGE_PRIVATE;
  return S_OK;
}

HRESULT Resource::init() {
  // On Apple silicon all memory is unified. UPLOAD/READBACK (and CPU-visible custom heaps)
  // become shared storage, DEFAULT becomes private.
  bool cpu_visible = heap_.Type == D3D12_HEAP_TYPE_UPLOAD || heap_.Type == D3D12_HEAP_TYPE_READBACK ||
                     (heap_.Type == D3D12_HEAP_TYPE_CUSTOM && heap_.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE);
  // D3D12MTL_SHARED_BUFFERS=1 (debugging): every buffer CPU-visible, so D3D12MTL_TRACE_PS can print them.
  static const bool shared_buffers = getenv_any("D3D12MTL_SHARED_BUFFERS") != nullptr;
  uint32_t storage = cpu_visible || (shared_buffers && is_buffer()) ? D3DMTL_STORAGE_SHARED : D3DMTL_STORAGE_PRIVATE;

  if (is_buffer()) {
    d3dmtl_buffer_create a = {};
    a.device = device()->handle();
    a.size = std::max<UINT64>(desc_.Width, 1);
    a.storage = storage;
    a.heap = place_.heap;
    a.heap_offset = place_.offset;
    a.sparse = sparse;
    if (backend_call(D3DMTL_CALL_BUFFER_CREATE, &a) != D3DMTL_OK) {
      D3D12MTL_ERR("buffer of %llu bytes (storage %u): backend allocation failed", (unsigned long long)a.size, storage);
      return E_OUTOFMEMORY;
    }
    handle_ = a.buffer;
    placed_ = a.placed != 0;
    gpu_va_ = a.gpu_address;
    dbg_register_memory(gpu_va_, a.size, (const void *)(uintptr_t)a.cpu_address);
    cpu_ = reinterpret_cast<uint8_t *>((uintptr_t)a.cpu_address);
    // D3D12MTL_LOG_MAPS=1 (debugging): CPU ranges of mappable buffers, to place a faulting address.
    static const bool log_maps = getenv_any("D3D12MTL_LOG_MAPS") != nullptr;
    if (log_maps && cpu_)
      D3D12MTL_ERR("map %p-%p (%llu bytes, heap %u)", (void *)cpu_, (void *)(cpu_ + a.size), (unsigned long long)a.size,
                   (unsigned)heap_.Type);
    return S_OK;
  }

  d3dmtl_texture_create a = {};
  if (HRESULT hr = texture_args(a, storage); FAILED(hr)) return hr;
  a.heap = place_.heap;
  a.heap_offset = place_.offset;
  if (backend_call(D3DMTL_CALL_TEXTURE_CREATE, &a) != D3DMTL_OK) {
    D3D12MTL_ERR("texture %llux%u x%u, format %u, %u mips, flags %#x: backend creation failed", (unsigned long long)desc_.Width,
                 desc_.Height, desc_.DepthOrArraySize, desc_.Format, desc_.MipLevels, desc_.Flags);
    return E_OUTOFMEMORY;
  }
  handle_ = a.texture;
  placed_ = a.placed != 0;
  sparse_tile_w = a.sparse_tile_w; sparse_tile_h = a.sparse_tile_h; sparse_tile_d = a.sparse_tile_d;
  first_mip_in_tail = a.first_mip_in_tail; tail_size_bytes = a.tail_size_bytes;
  resource_id_ = a.resource_id;
  buffer_va_ = a.buffer_va;
  // D3D12MTL_LOG_TEXTURES=1, or =N: textures at least N wide (default 1024)
  static const uint64_t log_tex = getenv_any("D3D12MTL_LOG_TEXTURES") ? std::max(1024 * (atoi(getenv_any("D3D12MTL_LOG_TEXTURES")) <= 1), atoi(getenv_any("D3D12MTL_LOG_TEXTURES"))) : 0;
  if (log_tex && desc_.Width >= log_tex && desc_.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
    D3D12MTL_ERR("texture %p created: %llux%u fmt %u, flags %#x, id %#llx, placed %d, handle %#llx", (void *)this,
                 (unsigned long long)desc_.Width, desc_.Height, desc_.Format, desc_.Flags, (unsigned long long)resource_id_,
                 (int)placed_, (unsigned long long)handle_);
  buffer_size_ = a.buffer_size;
  return S_OK;
}

uint64_t Resource::view_id(uint32_t fmt, uint32_t type, uint32_t level_start, uint32_t level_count, uint32_t slice_start,
                           uint32_t slice_count, bool need_object) {
  last_view_ = handle_;
  // The whole texture as it is: its own resource ID, no view.
  if (fmt == mtl_format_ && type == texture_type_ && level_start == 0 && level_count == desc_.MipLevels &&
      slice_start == 0 && slice_count == array_size())
    return resource_id_;
  ViewKey vk = {{fmt, type, level_start, level_count, slice_start, slice_count}};
  std::lock_guard<std::mutex> g(views_lock_);
  const auto &lookup = need_object ? views_obj_map_ : views_map_;
  if (auto it = lookup.find(vk); it != lookup.end()) {
    const View &v = views_[it->second];
    last_view_ = v.handle;
    return v.id;
  }
  d3dmtl_texture_view_create a = {};
  a.device = device()->handle();
  a.texture = handle_;
  a.pixel_format = fmt;
  a.texture_type = type;
  a.level_start = level_start;
  a.level_count = level_count;
  a.slice_start = slice_start;
  a.slice_count = slice_count;
  a.view = need_object ? D3DMTL_TEX_VIEW_NEED_OBJECT : 0;
  if (backend_call(D3DMTL_CALL_TEXTURE_VIEW_CREATE, &a) != D3DMTL_OK) return 0;
  View v;
  memcpy(v.key, vk.k, sizeof(vk.k));
  v.handle = a.view;
  v.id = a.resource_id;
  v.is_object = need_object || ((a.view & 1ull) == 0);
  const size_t idx = views_.size();
  views_.push_back(v);
  views_map_[vk] = idx;
  if (v.is_object) views_obj_map_[vk] = idx;
  last_view_ = v.handle;
  return v.id;
}

d3dmtl_handle Resource::view_handle(uint32_t fmt, uint32_t type, uint32_t level, uint32_t slice) {
  if (!view_id(fmt, type, level, 1, slice, 1, true)) return 0;
  std::lock_guard<std::mutex> g(views_lock_);
  ViewKey vk = {{fmt, type, level, 1, slice, 1}};
  if (auto it = views_obj_map_.find(vk); it != views_obj_map_.end())
    return views_[it->second].handle;
  return 0;
}

bool Resource::typed_view(uint32_t fmt, uint32_t esize, uint64_t first, uint32_t count, bool writable, uint64_t *id,
                          uint32_t *elem_off, bool rgb32) {
  // Cached like texture views; the key marks buffer views with type 0xffffffff.
  ViewKey vk = {{fmt, 0xffffffffu, (uint32_t)first, (uint32_t)(first >> 32), count,
                 (uint32_t)writable | (rgb32 ? 2u : 0u)}};
  std::lock_guard<std::mutex> g(views_lock_);
  if (auto it = views_map_.find(vk); it != views_map_.end()) {
    const View &v = views_[it->second];
    *id = v.id;
    *elem_off = v.elem_off;
    return true;
  }
  d3dmtl_buffer_view_create a = {};
  a.device = device()->handle();
  a.buffer = handle_;
  a.offset = first * esize;
  a.elements = count;
  a.pixel_format = fmt;
  a.element_size = esize;
  a.writable = writable;
  a.flags = rgb32 ? D3DMTL_BUF_VIEW_RGB32 : 0u;
  if (backend_call(D3DMTL_CALL_BUFFER_VIEW_CREATE, &a) != D3DMTL_OK) return false;
  View v;
  memcpy(v.key, vk.k, sizeof(vk.k));
  v.handle = a.view;
  v.id = a.resource_id;
  v.elem_off = a.element_offset;
  const size_t idx = views_.size();
  views_.push_back(v);
  views_map_.emplace(vk, idx);
  *id = v.id;
  *elem_off = v.elem_off;
  return true;
}

Resource::~Resource() {
  if (is_buffer()) dbg_unregister_memory(gpu_va_);
  // D3D12MTL_LOG_TEXTURES=1 (debugging): creation and destruction of full-screen-sized textures.
  static const uint64_t log_tex = getenv_any("D3D12MTL_LOG_TEXTURES") ? std::max(1024 * (atoi(getenv_any("D3D12MTL_LOG_TEXTURES")) <= 1), atoi(getenv_any("D3D12MTL_LOG_TEXTURES"))) : 0;
  if (log_tex && !is_buffer() && desc_.Width >= log_tex)
    D3D12MTL_ERR("texture %p destroyed: %llux%u fmt %u, id %#llx, %zu views", (void *)this, (unsigned long long)desc_.Width,
                 desc_.Height, desc_.Format, (unsigned long long)resource_id_, views_.size());
  static const bool log_maps = getenv_any("D3D12MTL_LOG_MAPS") != nullptr;
  if (log_maps && cpu_ && is_buffer()) D3D12MTL_ERR("unmap %p", (void *)cpu_);
  if (!is_buffer() && peek_enabled()) {
    dbg_forget_texture(handle_);
    for (auto &v : views_) dbg_forget_texture(v.handle);
  }
  for (auto &v : views_) {
    d3dmtl_handle_arg r = {v.handle};
    backend_call(D3DMTL_CALL_OBJECT_RELEASE, &r);
  }
  if (handle_) {
    d3dmtl_resource_destroy a = {device()->handle(), handle_};
    backend_call(D3DMTL_CALL_RESOURCE_DESTROY, &a);
  }
  if (place_.ref) place_.ref->Release(); // the Metal resource keeps its MTLHeap alive by itself
}

HRESULT STDMETHODCALLTYPE Resource::Map(UINT Subresource, const D3D12_RANGE *pReadRange, void **ppData) {
  if (!is_buffer() || !cpu_) {
    if (ppData) *ppData = nullptr;
    D3D12MTL_ERR("Map of a %s resource is not supported", is_buffer() ? "GPU-only" : "texture");
    return E_INVALIDARG;
  }
  if (ppData) *ppData = cpu_; // shared storage on unified memory: coherent, nothing to flush
  return S_OK;
}

HRESULT STDMETHODCALLTYPE Resource::GetHeapProperties(D3D12_HEAP_PROPERTIES *pHeapProperties, D3D12_HEAP_FLAGS *pHeapFlags) {
  if (pHeapProperties) *pHeapProperties = heap_;
  if (pHeapFlags) *pHeapFlags = heap_flags_;
  return S_OK;
}

// ---- DescriptorHeap ----

DescriptorHeap::DescriptorHeap(Device *device, const D3D12_DESCRIPTOR_HEAP_DESC &desc) : ComObject(device), desc_(desc) {}

UINT DescriptorHeap::increment(D3D12_DESCRIPTOR_HEAP_TYPE type) {
  switch (type) {
  case D3D12_DESCRIPTOR_HEAP_TYPE_RTV:
  case D3D12_DESCRIPTOR_HEAP_TYPE_DSV: return sizeof(RtvDescriptor);
  default: return D3DMTL_DESCRIPTOR_SIZE; // MSC's IRDescriptorTableEntry
  }
}

HRESULT DescriptorHeap::init() {
  size_t bytes = (size_t)std::max<UINT>(desc_.NumDescriptors, 1) * increment(desc_.Type);
  bool gpu = (desc_.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) &&
             (desc_.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || desc_.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
  if (!gpu) {
    cpu_ = static_cast<uint8_t *>(calloc(1, bytes));
    return cpu_ ? S_OK : E_OUTOFMEMORY;
  }
  // Shader-visible: one shared MTLBuffer. The PE side writes descriptors straight into it, the
  // GPU reads them by address (bindless); it is in the device residency set like any buffer.
  d3dmtl_buffer_create a = {};
  a.device = device()->handle();
  a.size = bytes;
  a.storage = D3DMTL_STORAGE_SHARED;
  if (backend_call(D3DMTL_CALL_BUFFER_CREATE, &a) != D3DMTL_OK) {
    D3D12MTL_ERR("buffer of %llu bytes: backend allocation failed", (unsigned long long)a.size);
    return E_OUTOFMEMORY;
  }
  buffer_ = a.buffer;
  cpu_ = reinterpret_cast<uint8_t *>((uintptr_t)a.cpu_address);
  gpu_ = a.gpu_address;
  memset(cpu_, 0, bytes);
  dbg_register_memory(gpu_, bytes, cpu_);
  return S_OK;
}

DescriptorHeap::~DescriptorHeap() {
  if (buffer_) {
    dbg_unregister_memory(gpu_);
    d3dmtl_resource_destroy a = {device()->handle(), buffer_};
    backend_call(D3DMTL_CALL_RESOURCE_DESTROY, &a);
  } else {
    free(cpu_);
  }
}

// ---- Fence ----

HRESULT Fence::init() {
  d3dmtl_event_create a = {device()->handle(), initial_, 0};
  if (backend_call(D3DMTL_CALL_EVENT_CREATE, &a) != D3DMTL_OK) return E_FAIL;
  event_ = a.event;
  return S_OK;
}

Fence::~Fence() {
#ifdef _WIN32
  if (waiter_.joinable()) {
    {
      std::lock_guard<std::mutex> g(wait_lock_);
      stop_ = true;
    }
    wait_cv_.notify_all();
    waiter_.join();
  }
  for (auto &w : waits_) CloseHandle(w.second.first);
#endif
  if (event_) {
    d3dmtl_handle_arg a = {event_};
    backend_call(D3DMTL_CALL_EVENT_DESTROY, &a);
  }
}

UINT64 STDMETHODCALLTYPE Fence::GetCompletedValue() {
  // TODO(M2): one unix call per poll. Games spin on this; mirror the value into shared
  // memory from a backend listener so the PE side reads it without crossing.
  d3dmtl_event_op a = {event_, 0, 0};
  backend_call(D3DMTL_CALL_EVENT_VALUE, &a);
  return a.value;
}

bool Fence::wait_value(UINT64 value, UINT64 timeout_ms, UINT64 *out_completed) {
  d3dmtl_event_op a = {event_, value, timeout_ms};
  const bool ok = backend_call(D3DMTL_CALL_EVENT_WAIT_CPU, &a) == D3DMTL_OK;
  if (out_completed) *out_completed = a.value;
  return ok;
}

bool Fence::wait(UINT64 value, UINT64 timeout_ms) { return wait_value(value, timeout_ms, nullptr); }

#ifdef _WIN32
// D3D12MTL_PROFILE=1: how often the game waits on the CPU for the GPU (a fence event not yet
// reached when asked), and for how long until we set the event. Logged every 5 s.
static void note_fence_wait(UINT64 asked) {
  static const bool on = [] { char v[4]; return GetEnvironmentVariableA("D3D12MTL_PROFILE", v, sizeof(v)) && v[0] == '1'; }();
  if (!on) return;
  static std::atomic<uint64_t> n{0}, ticks{0}, last{0};
  LARGE_INTEGER now, f;
  QueryPerformanceCounter(&now);
  QueryPerformanceFrequency(&f);
  n++;
  ticks += (uint64_t)now.QuadPart - asked;
  uint64_t l = last.load();
  if (!l) last.compare_exchange_strong(l, (uint64_t)now.QuadPart);
  else if ((uint64_t)now.QuadPart - l > (uint64_t)f.QuadPart * 5 && last.compare_exchange_strong(l, (uint64_t)now.QuadPart)) {
    const uint64_t cn = n.exchange(0), ct = ticks.exchange(0);
    D3D12MTL_ERR("fence waits: %llu in %.1f s (CPU waiting for the GPU), %.2f ms each, %.1f ms a second", (unsigned long long)cn,
                 ((uint64_t)now.QuadPart - l) / (double)f.QuadPart, cn ? ct * 1000.0 / f.QuadPart / cn : 0.0,
                 ct * 1000.0 / f.QuadPart / (((uint64_t)now.QuadPart - l) / (double)f.QuadPart));
  }
}
#endif

#ifdef _WIN32
// D3D12MTL_PROFILE=1: which threads ask to wait for fences not yet reached (by Unreal's thread
// names), logged every 5 s.
static void note_waiter_thread(bool with_event) {
  static const bool on = [] { char v[4]; return GetEnvironmentVariableA("D3D12MTL_PROFILE", v, sizeof(v)) && v[0] == '1'; }();
  if (!on) return;
  static std::mutex m;
  static std::map<DWORD, std::pair<std::string, uint64_t>> counts;
  static ULONGLONG last = GetTickCount64();
  std::lock_guard<std::mutex> g(m);
  auto &e = counts[GetCurrentThreadId()];
  if (e.first.empty()) {
    PWSTR desc = nullptr;
    char name[128] = "?";
    if (SUCCEEDED(GetThreadDescription(GetCurrentThread(), &desc)) && desc) {
      WideCharToMultiByte(CP_UTF8, 0, desc, -1, name, sizeof(name), nullptr, nullptr);
      LocalFree(desc);
    }
    e.first = std::string(name) + (with_event ? " (event)" : " (blocking)");
  }
  e.second++;
  if (GetTickCount64() - last > 5000) {
    last = GetTickCount64();
    std::string out;
    for (auto &c : counts) out += c.second.first + " " + std::to_string(c.second.second) + "; ";
    D3D12MTL_ERR("fence waits asked by thread (5 s): %s", out.c_str());
    counts.clear();
  }
}
#endif

HRESULT STDMETHODCALLTYPE Fence::SetEventOnCompletion(UINT64 Value, HANDLE hEvent) {
#ifdef _WIN32
  const UINT64 cur = GetCompletedValue();
  if (cur < Value) note_waiter_thread(hEvent != nullptr);
  if (!hEvent) return cur >= Value ? S_OK : (wait(Value, UINT64_MAX) ? S_OK : E_FAIL);
  // Games wait on a Win32 event: already-reached values set it at once, others go to the fence's
  // waiter thread.
  if (cur >= Value) {
    SetEvent(hEvent);
    return S_OK;
  }
#else
  if (!hEvent) return wait(Value, UINT64_MAX) ? S_OK : E_FAIL;
#endif
#ifdef _WIN32
  HANDLE ev = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), hEvent, GetCurrentProcess(), &ev, 0, FALSE, DUPLICATE_SAME_ACCESS)) return E_FAIL;
  {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    std::lock_guard<std::mutex> g(wait_lock_);
    waits_.emplace(Value, std::make_pair(ev, (UINT64)t.QuadPart));
    if (!waiter_.joinable()) waiter_ = std::thread([this] { waiter_loop(); });
  }
  wait_cv_.notify_one();
  return S_OK;
#else
  D3D12MTL_ERR("SetEventOnCompletion with an event handle needs the Windows build");
  return E_NOTIMPL;
#endif
}

#ifdef _WIN32
void Fence::waiter_loop() {
  std::unique_lock<std::mutex> lk(wait_lock_);
  while (!stop_) {
    if (waits_.empty()) {
      wait_cv_.wait(lk);
      continue;
    }
    UINT64 v = waits_.begin()->first;
    lk.unlock();
    // Bounded timeout: a request for a lower value may arrive meanwhile (requests are almost always
    // increasing, so this rarely matters); reaching v wakes the wait at once and returns signaledValue.
    UINT64 done = 0;
    wait_value(v, 16, &done);
    lk.lock();
    while (!waits_.empty() && waits_.begin()->first <= done) {
      SetEvent(waits_.begin()->second.first);
      CloseHandle(waits_.begin()->second.first);
      note_fence_wait(waits_.begin()->second.second);
      waits_.erase(waits_.begin());
    }
  }
}
#endif

HRESULT STDMETHODCALLTYPE Fence::Signal(UINT64 Value) {
  d3dmtl_event_op a = {event_, Value, 0};
  return backend_call(D3DMTL_CALL_EVENT_SIGNAL_CPU, &a) == D3DMTL_OK ? S_OK : E_FAIL;
}

// ---- CommandQueue ----

HRESULT CommandQueue::init() {
  d3dmtl_queue_create a = {};
  a.device = device()->handle();
  a.type = desc_.Type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? D3DMTL_QUEUE_COMPUTE
           : desc_.Type == D3D12_COMMAND_LIST_TYPE_COPY  ? D3DMTL_QUEUE_COPY
                                                         : D3DMTL_QUEUE_DIRECT;
  if (backend_call(D3DMTL_CALL_QUEUE_CREATE, &a) != D3DMTL_OK) return E_FAIL;
  queue_ = a.queue;
  return S_OK;
}

CommandQueue::~CommandQueue() {
  if (queue_) {
    d3dmtl_handle_arg a = {queue_};
    backend_call(D3DMTL_CALL_QUEUE_DESTROY, &a);
  }
}

void STDMETHODCALLTYPE CommandQueue::ExecuteCommandLists(UINT n, ID3D12CommandList *const *lists) {
  if (!n) return;
  d3dmtl_stream small[8];
  std::vector<d3dmtl_stream> big;
  d3dmtl_stream *streams = small;
  if (n > 8) { big.resize(n); streams = big.data(); }
  for (UINT i = 0; i < n; i++) {
    auto *l = static_cast<CommandList *>(lists[i]);
    if (!l->closed()) {
      D3D12MTL_ERR("ExecuteCommandLists: list %u is not closed; dropping the whole call", i);
      return;
    }
    streams[i] = l->stream();
  }
  d3dmtl_queue_submit a = {queue_, (uint64_t)(uintptr_t)streams, n, 0};
  backend_call(D3DMTL_CALL_QUEUE_SUBMIT, &a); // the ONE crossing for the whole batch
}

HRESULT STDMETHODCALLTYPE CommandQueue::Signal(ID3D12Fence *pFence, UINT64 Value) {
  if (!pFence) return E_INVALIDARG;
  d3dmtl_queue_event a = {queue_, static_cast<Fence *>(pFence)->handle(), Value};
  return backend_call(D3DMTL_CALL_QUEUE_SIGNAL, &a) == D3DMTL_OK ? S_OK : E_FAIL;
}

HRESULT STDMETHODCALLTYPE CommandQueue::Wait(ID3D12Fence *pFence, UINT64 Value) {
  if (!pFence) return E_INVALIDARG;
  d3dmtl_queue_event a = {queue_, static_cast<Fence *>(pFence)->handle(), Value};
  return backend_call(D3DMTL_CALL_QUEUE_WAIT, &a) == D3DMTL_OK ? S_OK : E_FAIL;
}

uint64_t now_ns() {
#ifdef _WIN32
  LARGE_INTEGER t, f;
  QueryPerformanceCounter(&t);
  QueryPerformanceFrequency(&f);
  return (uint64_t)((double)t.QuadPart * 1e9 / (double)f.QuadPart);
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
#endif
}

// GPU timestamps are in nanoseconds on the CPU's clock (see GetTimestampFrequency).
HRESULT STDMETHODCALLTYPE CommandQueue::GetClockCalibration(UINT64 *gpu, UINT64 *cpu) {
  if (!gpu || !cpu) return E_INVALIDARG;
#ifdef _WIN32
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  *cpu = t.QuadPart;
#else
  *cpu = now_ns();
#endif
  *gpu = now_ns();
  return S_OK;
}

HRESULT STDMETHODCALLTYPE CommandQueue::GetTimestampFrequency(UINT64 *pFrequency) {
  if (!pFrequency) return E_INVALIDARG;
  *pFrequency = 1000000000ull; // timestamps arrive in M4 (MTL4CounterHeap); nanoseconds by then
  return S_OK;
}

// Size and alignment Metal needs for a texture placed in an MTLHeap (D3D12MTL_HEAP_ALIAS).
bool texture_heap_size(Device *device, const D3D12_RESOURCE_DESC &desc, uint64_t *size, uint64_t *align) {
  D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
  auto *r = new Resource(device, hp, D3D12_HEAP_FLAG_NONE, desc);
  d3dmtl_texture_create a = {};
  bool ok = SUCCEEDED(r->texture_args(a, D3DMTL_STORAGE_PRIVATE)) && backend_call(D3DMTL_CALL_TEXTURE_SIZE, &a) == D3DMTL_OK;
  r->Release();
  if (ok) { *size = a.heap_size; *align = a.heap_align; }
  return ok;
}

} // namespace d3d12mtl

