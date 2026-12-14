// d3d12mtl front end: D3D12 COM objects (PE side under Wine). No Metal here: everything that
// touches the GPU goes through backend_call() as described in include/d3d12mtl_abi.h.
// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <string>
#include <typeinfo>

#ifdef _WIN32
#include <windows.h>
#else
#include <wsl/winadapter.h>
#endif
#include <directx/d3d12.h>
// __uuidof() specializations: needed for the native (WSL-stub) build and for mingw alike.
#include <dxguids/dxguids.h>
// dxguids.h has no ID3D10Blob (ID3DBlob); GUID from directx/d3dcommon.idl.
__CRT_UUID_DECL(ID3D10Blob, 0x8ba5fb08, 0x5195, 0x40e2, 0xac, 0x58, 0x0d, 0x98, 0x9c, 0x3a, 0x01, 0x02)

#include <atomic>
#include <initializer_list>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>
#include <condition_variable>
#include <thread>
#include <map>
#include <memory>
#include <unordered_map>

#include "d3d12mtl_abi.h"
#include "d3d12mtl_log.hpp"
#include "d3d12_stubs.hpp"

#ifdef _WIN32
#define D3D12MTL_EXPORT // exports come from the .def file
#else
#define D3D12MTL_EXPORT __attribute__((visibility("default")))
#endif

namespace d3d12mtl {

// Highest feature level reported and accepted by D3D12CreateDevice.
constexpr D3D_FEATURE_LEVEL kMaxFeatureLevel = D3D_FEATURE_LEVEL_12_0;

// ---- backend boundary ----
// Every call to the backend goes through here, so the number of PE->unix transitions can be
// counted (exported as d3d12mtl_debug_backend_calls for tests and benchmarks).
extern std::atomic<uint64_t> g_backend_calls;
#ifdef _WIN32
uint32_t wine_unix_call(uint32_t code, void *params); // src/wine/pe_main.cpp: Wine unix call
#endif
inline uint32_t backend_call(uint32_t code, void *params) {
  g_backend_calls.fetch_add(1, std::memory_order_relaxed);
#ifdef _WIN32
  return wine_unix_call(code, params);
#else
  return d3d12mtl_backend_call(code, params);
#endif
}

// ---- formats ----
struct FormatInfo {
  uint32_t mtl;        // MTLPixelFormat raw value, 0 = unsupported
  uint32_t bytes;      // bytes per pixel, or per block for block-compressed formats
  uint32_t block;      // 1, or 4 for 4x4 block-compressed formats
};
FormatInfo format_info(DXGI_FORMAT f);

// What ClearUnorderedAccessView* needs about a UAV, recorded by CreateUnorderedAccessView under the
// descriptor's CPU address (descriptors themselves hold only GPU addresses).
struct UavInfo {
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; // view format (UNKNOWN: raw/structured buffer)
  uint64_t offset = 0, size = 0;            // buffer: byte range
  uint32_t level = 0, first_slice = 0, num_slices = 1;
};
bool find_uav(uint64_t cpu_address, UavInfo *out);
// D3D12MTL_PEEK_DIR: texture UAV descriptors by view id, so dispatches can name their outputs.
struct DbgUav { d3dmtl_handle texture; uint32_t level, slice; };
bool peek_enabled();
void dbg_note_uav(uint64_t id, DbgUav u);
void dbg_note_srv(uint64_t id, DbgUav u);
bool dbg_srv(uint64_t id, DbgUav *out);
bool dbg_uav(uint64_t id, DbgUav *out);
void dbg_forget_texture(d3dmtl_handle h);

// D3D12MTL_TRACE_PS=<substring of a pixel shader's entry name>: draws with a matching pipeline log
// their root constant buffers and sampler tables (debugging a game's rendering).
const char *getenv_any(const char *name);
bool trace_enabled();
void dbg_register_memory(uint64_t gpu, uint64_t size, const void *cpu);
void dbg_unregister_memory(uint64_t gpu);
const uint8_t *dbg_cpu(uint64_t gpu, uint64_t bytes);
const D3D12_SAMPLER_DESC *dbg_sampler(uint64_t id);
void dbg_note_texture(uint64_t id, const char *info);
std::string dbg_texture(uint64_t id);
// Packs a clear value into one element of `format`; returns its size in bytes (0: unsupported).
uint32_t pack_clear_value(DXGI_FORMAT format, const void *values, bool is_float, uint8_t out[16]);
uint32_t vertex_format(DXGI_FORMAT f); // MTLVertexFormat, 0 = unsupported
bool is_depth_format(uint32_t mtl_format);
bool has_stencil(uint32_t mtl_format);
struct Placement;
HRESULT make_resource(class Device *dev, const D3D12_HEAP_PROPERTIES &heap, D3D12_HEAP_FLAGS flags,
                      const D3D12_RESOURCE_DESC &desc, const Placement &place, bool force_view, bool sparse,
                      REFIID riid, void **ppv);

// ---- COM plumbing ----

template <class Impl, class... Ifaces> class ComObject : public Impl {
public:
  using Impl::Impl;
  virtual ~ComObject() = default;

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (riid == __uuidof(IUnknown) || ((riid == __uuidof(Ifaces)) || ...)) {
      AddRef();
      // Every implemented interface is on one single-inheritance chain, so they share `this`.
      *ppv = static_cast<IUnknown *>(this);
      return S_OK;
    }
    if (log_enabled()) {
      static const bool trace_all = getenv("D3D12MTL_TRACE_QI") && atoi(getenv("D3D12MTL_TRACE_QI")) != 0;
      const GUID &g = riid;
      bool should_log = trace_all;
      if (!should_log) {
        // Deduplicate per (IID, class): Streamline probes IID_Unwrap / ID3D12GraphicsCommandList7..10 thousands of times/s.
        static std::atomic<uint64_t> seen[64] = {};
        const uint64_t key = ((((uint64_t)g.Data1 << 32) | ((uint64_t)g.Data2 << 16) | g.Data3) ^
                              ((uint64_t)(uintptr_t)typeid(*this).name() * 11400714819323198485ull)) | 1ull;
        for (auto &slot : seen) {
          uint64_t cur = slot.load(std::memory_order_relaxed);
          if (cur == key) break;
          if (cur == 0 && slot.compare_exchange_strong(cur, key, std::memory_order_relaxed)) {
            should_log = true;
            break;
          }
        }
      }
      if (should_log)
        D3D12MTL_LOG("QueryInterface: no {%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x} on %s", (unsigned long)g.Data1,
                     g.Data2, g.Data3, g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6],
                     g.Data4[7], typeid(*this).name());
    }
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG r = --refs_;
    if (r == 0) delete this;
    return r;
  }
  bool try_addref() {
    ULONG cur = refs_.load(std::memory_order_relaxed);
    while (cur > 0) {
      if (refs_.compare_exchange_weak(cur, cur + 1, std::memory_order_acq_rel, std::memory_order_relaxed))
        return true;
    }
    return false;
  }

protected:
  std::atomic<ULONG> refs_{1};
};

// ID3D12Object: private data and names.
template <class Stub> class ObjectBase : public Stub {
public:
  ~ObjectBase() {
    for (auto &e : pd_)
      if (e.is_iface && e.iface) e.iface->Release();
  }
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT *pDataSize, void *pData) override {
    std::lock_guard<std::mutex> g(pd_lock_);
    if (!pDataSize) return E_INVALIDARG;
    for (auto &e : pd_) {
      if (e.guid == guid) {
        if (e.is_iface) {
          const UINT need = (UINT)sizeof(IUnknown *);
          if (!pData) { *pDataSize = need; return S_OK; }
          if (*pDataSize < need) { *pDataSize = need; return DXGI_ERROR_MORE_DATA; }
          *pDataSize = need;
          if (e.iface) e.iface->AddRef();
          memcpy(pData, &e.iface, need);
          return S_OK;
        }
        const UINT need = (UINT)e.bytes.size();
        if (!pData) { *pDataSize = need; return S_OK; }
        if (*pDataSize < need) { *pDataSize = need; return DXGI_ERROR_MORE_DATA; }
        *pDataSize = need;
        if (need) memcpy(pData, e.bytes.data(), need);
        return S_OK;
      }
    }
    *pDataSize = 0;
    return DXGI_ERROR_NOT_FOUND;
  }
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT DataSize, const void *pData) override {
    if (!pData && DataSize) return E_INVALIDARG;
    std::lock_guard<std::mutex> g(pd_lock_);
    bool existed = false;
    for (size_t i = 0; i < pd_.size(); i++) {
      if (pd_[i].guid == guid) {
        if (pd_[i].is_iface && pd_[i].iface) pd_[i].iface->Release();
        pd_.erase(pd_.begin() + i);
        existed = true;
        break;
      }
    }
    if (!pData) return existed ? S_OK : (HRESULT)1 /* S_FALSE */;
    PdEntry e;
    e.guid = guid;
    e.is_iface = false;
    e.iface = nullptr;
    if (DataSize) e.bytes.assign((const uint8_t *)pData, (const uint8_t *)pData + DataSize);
    pd_.push_back(std::move(e));
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown *pData) override {
    std::lock_guard<std::mutex> g(pd_lock_);
    IUnknown *nc = const_cast<IUnknown *>(pData);
    if (nc) nc->AddRef();
    for (size_t i = 0; i < pd_.size(); i++) {
      if (pd_[i].guid == guid) {
        if (pd_[i].is_iface && pd_[i].iface) pd_[i].iface->Release();
        pd_.erase(pd_.begin() + i);
        break;
      }
    }
    PdEntry e;
    e.guid = guid;
    e.is_iface = true;
    e.iface = nc;
    pd_.push_back(std::move(e));
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetName(LPCWSTR Name) override { return S_OK; }

private:
  struct PdEntry {
    GUID guid;
    bool is_iface = false;
    IUnknown *iface = nullptr;
    std::vector<uint8_t> bytes;
  };
  std::mutex pd_lock_;
  std::vector<PdEntry> pd_;
};

class Device;

// Private IID: QueryInterface on a d3d12mtl ID3D12CommandQueue for it returns the CommandQueue.
// {5d8c1e47-3a0b-4d6e-9f21-7c4b8e2a6d13}
inline constexpr GUID kCommandQueueIID = {0x5d8c1e47, 0x3a0b, 0x4d6e, {0x9f, 0x21, 0x7c, 0x4b, 0x8e, 0x2a, 0x6d, 0x13}};

// ID3D12DeviceChild: holds a reference on the device, as D3D12 does.
template <class Stub> class DeviceChildBase : public ObjectBase<Stub> {
public:
  explicit DeviceChildBase(Device *device);
  ~DeviceChildBase();
  HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void **ppvDevice) override;
  Device *device() const { return device_; }

private:
  Device *device_;
};

// ---- objects ----

// A placed resource's place in an ID3D12Heap that has an MTLHeap (D3D12MTL_HEAP_ALIAS).
struct Placement { d3dmtl_handle heap = 0; uint64_t offset = 0; IUnknown *ref = nullptr; };

class Resource final
    : public ComObject<DeviceChildBase<Stub_ID3D12Resource2<ID3D12Resource2>>, ID3D12Resource2, ID3D12Resource1,
                       ID3D12Resource, ID3D12Pageable, ID3D12DeviceChild, ID3D12Object> {
public:
  Resource(Device *device, const D3D12_HEAP_PROPERTIES &heap, D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC &desc,
           const Placement &place = Placement());
  // ID3D12Device10: castable formats make views in other formats likely (relaxed format casting); reserved
  // resources are Metal placement-sparse (tiles mapped by UpdateTileMappings).
  bool force_format_view = false, sparse = false;
  // Placement-sparse geometry (textures): tile size in texels at 64 KiB pages, first mip in the tail, tail bytes.
  uint32_t sparse_tile_w = 0, sparse_tile_h = 0, sparse_tile_d = 0, first_mip_in_tail = 0, tail_size_bytes = 0;
  HRESULT texture_args(d3dmtl_texture_create &a, uint32_t storage); // the backend's texture description
  ~Resource();
  HRESULT init();
  uint64_t atomic_buffer_va() const { return buffer_va_; }
  uint64_t atomic_buffer_size() const { return buffer_size_; }

  HRESULT STDMETHODCALLTYPE Map(UINT Subresource, const D3D12_RANGE *pReadRange, void **ppData) override;
  void STDMETHODCALLTYPE Unmap(UINT Subresource, const D3D12_RANGE *pWrittenRange) override;
  HRESULT STDMETHODCALLTYPE WriteToSubresource(UINT DstSubresource, const D3D12_BOX *pDstBox, const void *pSrcData,
                                               UINT SrcRowPitch, UINT SrcDepthPitch) override;
  HRESULT STDMETHODCALLTYPE ReadFromSubresource(void *pDstData, UINT DstRowPitch, UINT DstDepthPitch, UINT SrcSubresource,
                                                const D3D12_BOX *pSrcBox) override;
#if defined(_MSC_VER) || !defined(_WIN32)
  D3D12_RESOURCE_DESC STDMETHODCALLTYPE GetDesc() override { return desc_; }
#else
  D3D12_RESOURCE_DESC *STDMETHODCALLTYPE GetDesc(D3D12_RESOURCE_DESC *RetVal) override { *RetVal = desc_; return RetVal; }
#endif
  D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE GetGPUVirtualAddress() override { return gpu_va_; }
#if defined(_MSC_VER) || !defined(_WIN32)
  D3D12_RESOURCE_DESC1 STDMETHODCALLTYPE GetDesc1() override { D3D12_RESOURCE_DESC1 r; desc1(&r); return r; }
#else
  D3D12_RESOURCE_DESC1 *STDMETHODCALLTYPE GetDesc1(D3D12_RESOURCE_DESC1 *r) override { desc1(r); return r; }
#endif
  void desc1(D3D12_RESOURCE_DESC1 *r) const {
    memset(r, 0, sizeof(*r));
    r->Dimension = desc_.Dimension; r->Alignment = desc_.Alignment; r->Width = desc_.Width; r->Height = desc_.Height;
    r->DepthOrArraySize = desc_.DepthOrArraySize; r->MipLevels = desc_.MipLevels; r->Format = desc_.Format;
    r->SampleDesc = desc_.SampleDesc; r->Layout = desc_.Layout; r->Flags = desc_.Flags;
  }
  HRESULT STDMETHODCALLTYPE GetHeapProperties(D3D12_HEAP_PROPERTIES *pHeapProperties, D3D12_HEAP_FLAGS *pHeapFlags) override;

  bool is_buffer() const { return desc_.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER; }
  d3dmtl_handle handle() const { return handle_; }
  const D3D12_RESOURCE_DESC &desc() const { return desc_; }
  uint32_t mtl_format() const { return mtl_format_; }
  uint64_t resource_id() const { return resource_id_; } // MTLResourceID of the whole texture
  // MTLResourceID of a texture view (created once per distinct view, kept with the resource).
  uint64_t view_id(uint32_t pixel_format, uint32_t texture_type, uint32_t level_start, uint32_t level_count,
                   uint32_t slice_start, uint32_t slice_count, bool need_object = false);
  uint32_t texture_type() const { return texture_type_; }
  // Handle of a texture view (for RTVs/DSVs in another format); 0 when the texture itself fits.
  d3dmtl_handle view_handle(uint32_t pixel_format, uint32_t texture_type, uint32_t level, uint32_t slice);
  // Typed buffer view: MTLResourceID of a texture-buffer view and the element offset MSC adds.
  bool typed_view(uint32_t pixel_format, uint32_t element_size, uint64_t first, uint32_t count, bool writable,
                  uint64_t *resource_id, uint32_t *element_offset, bool rgb32 = false);
  uint32_t array_size() const { return desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc_.DepthOrArraySize; }
  uint32_t plane_count() const { return has_stencil(mtl_format_) ? 2u : 1u; }
  // D3D12 subresource index -> (mip level, array slice, plane slice).
  void subresource(UINT index, uint32_t *level, uint32_t *slice, uint32_t *plane = nullptr) const {
    const uint32_t mips = std::max<uint32_t>(1, desc_.MipLevels);
    const uint32_t arr = std::max<uint32_t>(1, array_size());
    const uint32_t per_plane = mips * arr;
    *level = index % mips;
    *slice = (index / mips) % arr;
    if (plane) *plane = index / per_plane;
  }

private:
  D3D12_HEAP_PROPERTIES heap_;
  D3D12_HEAP_FLAGS heap_flags_;
  D3D12_RESOURCE_DESC desc_;
  d3dmtl_handle handle_ = 0;
  uint64_t gpu_va_ = 0;
  uint8_t *cpu_ = nullptr;
  uint32_t mtl_format_ = 0;
  uint64_t resource_id_ = 0;
  uint64_t buffer_va_ = 0, buffer_size_ = 0; // texture kept in a buffer (64-bit atomic emulation)
  Placement place_;           // placed in an MTLHeap (place_.ref holds the ID3D12Heap)
  bool placed_ = false;       // it really lives in the heap (else own memory: the fallback)
  uint32_t texture_type_ = 0; // MTLTextureType
  struct ViewKey {
    uint32_t k[6];
    bool operator==(const ViewKey &o) const {
      for (int i = 0; i < 6; ++i)
        if (k[i] != o.k[i]) return false;
      return true;
    }
  };
  struct ViewKeyHash {
    size_t operator()(const ViewKey &v) const {
      uint64_t h = 0x9e3779b97f4a7c15ull;
      for (int i = 0; i < 6; i += 2) {
        uint64_t w = (uint64_t)v.k[i] | ((uint64_t)v.k[i + 1] << 32);
        w ^= w >> 30;
        w *= 0xbf58476d1ce4e5b9ull;
        w ^= w >> 27;
        w *= 0x94d049bb133111ebull;
        w ^= w >> 31;
        h ^= w + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
      }
      return (size_t)h;
    }
  };
  struct View { uint32_t key[6]; d3dmtl_handle handle; uint64_t id; uint32_t elem_off = 0; bool is_object = false; };
  std::vector<View> views_;
  std::unordered_map<ViewKey, size_t, ViewKeyHash> views_map_;
  std::unordered_map<ViewKey, size_t, ViewKeyHash> views_obj_map_;
  std::mutex views_lock_;
  struct TexMap {
    std::vector<uint8_t> data;
    UINT row_pitch = 0;
    UINT depth_pitch = 0;
    uint32_t refs = 0;
  };
  std::mutex tex_map_lock_;
  std::unordered_map<UINT, TexMap> tex_maps_;
public:
  d3dmtl_handle last_view_ = 0; // the texture behind the id view_id returned last (debugging, D3D12MTL_PEEK_DIR)
private:
};

// What a CPU descriptor handle of an RTV heap points at.
// DLSS frame generation through Streamline: set by a frame generation prepare with
// D3DMTL_MFX_FG_SKIP_ONE/TWO (our NGX core), taken by the next Present of any swap chain: Streamline
// presents its generated frame(s) first, then the real one; ANR makes ours at the real one's present.
void skip_next_presents(int n);
bool take_skip_present();

struct RtvDescriptor {
  d3dmtl_handle texture;
  d3dmtl_handle resource; // the resource's own texture (texture may be a view of it)
  uint32_t level;
  uint32_t slice;
  uint32_t mtl_format;
  uint32_t layers; // slices the view covers (layered rendering when > 1)
};

class DescriptorHeap final
    : public ComObject<DeviceChildBase<Stub_ID3D12DescriptorHeap<ID3D12DescriptorHeap>>, ID3D12DescriptorHeap,
                       ID3D12Pageable, ID3D12DeviceChild, ID3D12Object> {
public:
  DescriptorHeap(Device *device, const D3D12_DESCRIPTOR_HEAP_DESC &desc);
  ~DescriptorHeap();
  HRESULT init();
  static UINT increment(D3D12_DESCRIPTOR_HEAP_TYPE type);

#if defined(_MSC_VER) || !defined(_WIN32)
  D3D12_DESCRIPTOR_HEAP_DESC STDMETHODCALLTYPE GetDesc() override { return desc_; }
  D3D12_CPU_DESCRIPTOR_HANDLE STDMETHODCALLTYPE GetCPUDescriptorHandleForHeapStart() override { return {(SIZE_T)cpu_}; }
  D3D12_GPU_DESCRIPTOR_HANDLE STDMETHODCALLTYPE GetGPUDescriptorHandleForHeapStart() override { return {gpu_}; }
#else
  D3D12_DESCRIPTOR_HEAP_DESC *STDMETHODCALLTYPE GetDesc(D3D12_DESCRIPTOR_HEAP_DESC *r) override { *r = desc_; return r; }
  D3D12_CPU_DESCRIPTOR_HANDLE *STDMETHODCALLTYPE GetCPUDescriptorHandleForHeapStart(D3D12_CPU_DESCRIPTOR_HANDLE *r) override { r->ptr = (SIZE_T)cpu_; return r; }
  D3D12_GPU_DESCRIPTOR_HANDLE *STDMETHODCALLTYPE GetGPUDescriptorHandleForHeapStart(D3D12_GPU_DESCRIPTOR_HANDLE *r) override { r->ptr = gpu_; return r; }
#endif

private:
  D3D12_DESCRIPTOR_HEAP_DESC desc_;
  uint8_t *cpu_ = nullptr;
  uint64_t gpu_ = 0;            // shader-visible: the MTLBuffer's GPU address
  d3dmtl_handle buffer_ = 0;    // shader-visible: shared MTLBuffer holding the descriptors
};

class CommandAllocator final
    : public ComObject<DeviceChildBase<Stub_ID3D12CommandAllocator<ID3D12CommandAllocator>>, ID3D12CommandAllocator,
                       ID3D12Pageable, ID3D12DeviceChild, ID3D12Object> {
public:
  CommandAllocator(Device *device, D3D12_COMMAND_LIST_TYPE type) : ComObject(device), type_(type) {}
  // Streams are copied into Metal command buffers during ExecuteCommandLists, so nothing
  // here outlives a submit yet. When encoding moves to worker threads (after M1), the
  // allocator will own the stream memory and Reset will have to respect GPU completion.
  HRESULT STDMETHODCALLTYPE Reset() override { return S_OK; }
  D3D12_COMMAND_LIST_TYPE type() const { return type_; }

private:
  D3D12_COMMAND_LIST_TYPE type_;
};

class CommandList final
    : public ComObject<DeviceChildBase<Stub_ID3D12GraphicsCommandList7<ID3D12GraphicsCommandList7>>,
                       ID3D12GraphicsCommandList7, ID3D12GraphicsCommandList6, ID3D12GraphicsCommandList5, ID3D12GraphicsCommandList4,
                       ID3D12GraphicsCommandList3, ID3D12GraphicsCommandList2, ID3D12GraphicsCommandList1,
                       ID3D12GraphicsCommandList, ID3D12CommandList, ID3D12DeviceChild, ID3D12Object> {
public:
  CommandList(Device *device, D3D12_COMMAND_LIST_TYPE type);
  ~CommandList() override;

  D3D12_COMMAND_LIST_TYPE STDMETHODCALLTYPE GetType() override { return type_; }
  // D3DMTL_METALFX_GUID (include/d3d12mtl_metalfx.h) records a MetalFX upscale.
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT DataSize, const void *pData) override;
  HRESULT STDMETHODCALLTYPE Close() override;
  HRESULT STDMETHODCALLTYPE Reset(ID3D12CommandAllocator *pAllocator, ID3D12PipelineState *pInitialState) override;
  void STDMETHODCALLTYPE ClearState(ID3D12PipelineState *pPipelineState) override;
  void STDMETHODCALLTYPE ClearRenderTargetView(D3D12_CPU_DESCRIPTOR_HANDLE RenderTargetView, const FLOAT ColorRGBA[4],
                                               UINT NumRects, const D3D12_RECT *pRects) override;
  void STDMETHODCALLTYPE ResourceBarrier(UINT NumBarriers, const D3D12_RESOURCE_BARRIER *pBarriers) override;
  void STDMETHODCALLTYPE CopyBufferRegion(ID3D12Resource *pDstBuffer, UINT64 DstOffset, ID3D12Resource *pSrcBuffer,
                                          UINT64 SrcOffset, UINT64 NumBytes) override;
  void STDMETHODCALLTYPE CopyTextureRegion(const D3D12_TEXTURE_COPY_LOCATION *pDst, UINT DstX, UINT DstY, UINT DstZ,
                                           const D3D12_TEXTURE_COPY_LOCATION *pSrc, const D3D12_BOX *pSrcBox) override;
  void STDMETHODCALLTYPE CopyResource(ID3D12Resource *pDstResource, ID3D12Resource *pSrcResource) override;
  void STDMETHODCALLTYPE CopyTiles(ID3D12Resource *pTiledResource,
                                   const D3D12_TILED_RESOURCE_COORDINATE *pTileRegionStartCoordinate,
                                   const D3D12_TILE_REGION_SIZE *pTileRegionSize, ID3D12Resource *pBuffer,
                                   UINT64 BufferStartOffsetInBytes, D3D12_TILE_COPY_FLAGS Flags) override;
  void STDMETHODCALLTYPE ResolveSubresource(ID3D12Resource *pDstResource, UINT DstSubresource, ID3D12Resource *pSrcResource,
                                            UINT SrcSubresource, DXGI_FORMAT Format) override;
  void STDMETHODCALLTYPE ResolveSubresourceRegion(ID3D12Resource *pDstResource, UINT DstSubresource, UINT DstX, UINT DstY,
                                                  ID3D12Resource *pSrcResource, UINT SrcSubresource, D3D12_RECT *pSrcRect,
                                                  DXGI_FORMAT Format, D3D12_RESOLVE_MODE ResolveMode) override;

  // Graphics state and draws
  void STDMETHODCALLTYPE SetPipelineState(ID3D12PipelineState *pPipelineState) override;
  void STDMETHODCALLTYPE SetGraphicsRootSignature(ID3D12RootSignature *pRootSignature) override;
  void STDMETHODCALLTYPE SetGraphicsRoot32BitConstant(UINT RootParameterIndex, UINT SrcData,
                                                      UINT DestOffsetIn32BitValues) override;
  void STDMETHODCALLTYPE SetGraphicsRoot32BitConstants(UINT RootParameterIndex, UINT Num32BitValuesToSet,
                                                       const void *pSrcData, UINT DestOffsetIn32BitValues) override;
  void STDMETHODCALLTYPE SetGraphicsRootConstantBufferView(UINT RootParameterIndex,
                                                           D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override;
  void STDMETHODCALLTYPE SetGraphicsRootShaderResourceView(UINT RootParameterIndex,
                                                           D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override;
  void STDMETHODCALLTYPE SetGraphicsRootUnorderedAccessView(UINT RootParameterIndex,
                                                            D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override;
  void STDMETHODCALLTYPE SetGraphicsRootDescriptorTable(UINT RootParameterIndex,
                                                        D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor) override;
  void STDMETHODCALLTYPE IASetPrimitiveTopology(D3D12_PRIMITIVE_TOPOLOGY PrimitiveTopology) override;
  void STDMETHODCALLTYPE RSSetViewports(UINT NumViewports, const D3D12_VIEWPORT *pViewports) override;
  void STDMETHODCALLTYPE RSSetScissorRects(UINT NumRects, const D3D12_RECT *pRects) override;
  void STDMETHODCALLTYPE OMSetRenderTargets(UINT NumRenderTargetDescriptors,
                                            const D3D12_CPU_DESCRIPTOR_HANDLE *pRenderTargetDescriptors,
                                            BOOL RTsSingleHandleToDescriptorRange,
                                            const D3D12_CPU_DESCRIPTOR_HANDLE *pDepthStencilDescriptor) override;
  void STDMETHODCALLTYPE DrawInstanced(UINT VertexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation,
                                       UINT StartInstanceLocation) override;
  void STDMETHODCALLTYPE SetDescriptorHeaps(UINT NumDescriptorHeaps, ID3D12DescriptorHeap *const *ppDescriptorHeaps) override;
  void STDMETHODCALLTYPE SetComputeRootSignature(ID3D12RootSignature *pRootSignature) override;
  void STDMETHODCALLTYPE SetComputeRoot32BitConstant(UINT RootParameterIndex, UINT SrcData,
                                                     UINT DestOffsetIn32BitValues) override;
  void STDMETHODCALLTYPE SetComputeRoot32BitConstants(UINT RootParameterIndex, UINT Num32BitValuesToSet,
                                                      const void *pSrcData, UINT DestOffsetIn32BitValues) override;
  void STDMETHODCALLTYPE SetComputeRootConstantBufferView(UINT RootParameterIndex,
                                                          D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override;
  void STDMETHODCALLTYPE SetComputeRootShaderResourceView(UINT RootParameterIndex,
                                                          D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override;
  void STDMETHODCALLTYPE SetComputeRootUnorderedAccessView(UINT RootParameterIndex,
                                                           D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override;
  void STDMETHODCALLTYPE SetComputeRootDescriptorTable(UINT RootParameterIndex,
                                                       D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor) override;
  void STDMETHODCALLTYPE Dispatch(UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ) override;
  void STDMETHODCALLTYPE DispatchMesh(UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ) override;
  void STDMETHODCALLTYPE IASetIndexBuffer(const D3D12_INDEX_BUFFER_VIEW *pView) override;
  void STDMETHODCALLTYPE IASetVertexBuffers(UINT StartSlot, UINT NumViews, const D3D12_VERTEX_BUFFER_VIEW *pViews) override;
  void STDMETHODCALLTYPE SOSetTargets(UINT StartSlot, UINT NumViews, const D3D12_STREAM_OUTPUT_BUFFER_VIEW *pViews) override;
  void STDMETHODCALLTYPE DrawIndexedInstanced(UINT IndexCountPerInstance, UINT InstanceCount, UINT StartIndexLocation,
                                              INT BaseVertexLocation, UINT StartInstanceLocation) override;
  void STDMETHODCALLTYPE OMSetBlendFactor(const FLOAT BlendFactor[4]) override;
  void STDMETHODCALLTYPE OMSetStencilRef(UINT StencilRef) override;
  void STDMETHODCALLTYPE ClearDepthStencilView(D3D12_CPU_DESCRIPTOR_HANDLE DepthStencilView, D3D12_CLEAR_FLAGS ClearFlags,
                                               FLOAT Depth, UINT8 Stencil, UINT NumRects, const D3D12_RECT *pRects) override;
  void STDMETHODCALLTYPE BeginRenderPass(UINT NumRenderTargets, const D3D12_RENDER_PASS_RENDER_TARGET_DESC *pRenderTargets,
                                         const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC *pDepthStencil,
                                         D3D12_RENDER_PASS_FLAGS Flags) override;
  void STDMETHODCALLTYPE EndRenderPass() override;
  void STDMETHODCALLTYPE SetProtectedResourceSession(ID3D12ProtectedResourceSession *) override {}
  void STDMETHODCALLTYPE BeginQuery(ID3D12QueryHeap *heap, D3D12_QUERY_TYPE type, UINT index) override;
  void STDMETHODCALLTYPE EndQuery(ID3D12QueryHeap *heap, D3D12_QUERY_TYPE type, UINT index) override;
  void STDMETHODCALLTYPE ClearUnorderedAccessViewUint(D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                                                      ID3D12Resource *pResource, const UINT Values[4], UINT NumRects,
                                                      const D3D12_RECT *pRects) override;
  void STDMETHODCALLTYPE ClearUnorderedAccessViewFloat(D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                                                       ID3D12Resource *pResource, const FLOAT Values[4], UINT NumRects,
                                                       const D3D12_RECT *pRects) override;
  void STDMETHODCALLTYPE DiscardResource(ID3D12Resource *r, const D3D12_DISCARD_REGION *region) override;
  void clear_uav(D3D12_CPU_DESCRIPTOR_HANDLE cpu, ID3D12Resource *res, const void *values, bool is_float);
  void STDMETHODCALLTYPE WriteBufferImmediate(UINT Count, const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *pParams,
                                              const D3D12_WRITEBUFFERIMMEDIATE_MODE *pModes) override;
  void STDMETHODCALLTYPE ResolveQueryData(ID3D12QueryHeap *pQueryHeap, D3D12_QUERY_TYPE Type, UINT StartIndex,
                                          UINT NumQueries, ID3D12Resource *pDestinationBuffer,
                                          UINT64 AlignedDestinationBufferOffset) override;
  void STDMETHODCALLTYPE SetPredication(ID3D12Resource *pBuffer, UINT64 AlignedBufferOffset,
                                        D3D12_PREDICATION_OP Operation) override;
  void STDMETHODCALLTYPE RSSetShadingRate(D3D12_SHADING_RATE baseShadingRate,
                                          const D3D12_SHADING_RATE_COMBINER *combiners) override;
  void STDMETHODCALLTYPE RSSetShadingRateImage(ID3D12Resource *shadingRateImage) override;
  void STDMETHODCALLTYPE ExecuteIndirect(ID3D12CommandSignature *pCommandSignature, UINT MaxCommandCount,
                                         ID3D12Resource *pArgumentBuffer, UINT64 ArgumentBufferOffset,
                                         ID3D12Resource *pCountBuffer, UINT64 CountBufferOffset) override;
  void STDMETHODCALLTYPE AtomicCopyBufferUINT(ID3D12Resource *pDstBuffer, UINT64 DstOffset, ID3D12Resource *pSrcBuffer,
                                              UINT64 SrcOffset, UINT Dependencies,
                                              ID3D12Resource *const *ppDependentResources,
                                              const D3D12_SUBRESOURCE_RANGE_UINT64 *pDependentSubresourceRanges) override;
  void STDMETHODCALLTYPE AtomicCopyBufferUINT64(
      ID3D12Resource *pDstBuffer, UINT64 DstOffset, ID3D12Resource *pSrcBuffer, UINT64 SrcOffset, UINT Dependencies,
      ID3D12Resource *const *ppDependentResources,
      const D3D12_SUBRESOURCE_RANGE_UINT64 *pDependentSubresourceRanges) override;

  // Enhanced barriers (ID3D12GraphicsCommandList7), depth bounds, ray tracing (rt.cpp)
  void STDMETHODCALLTYPE Barrier(UINT32 NumBarrierGroups, const D3D12_BARRIER_GROUP *pBarrierGroups) override;
  void STDMETHODCALLTYPE OMSetDepthBounds(FLOAT Min, FLOAT Max) override;
  void STDMETHODCALLTYPE BuildRaytracingAccelerationStructure(
      const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC *pDesc, UINT NumPostbuildInfoDescs,
      const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *pPostbuildInfoDescs) override;
  void STDMETHODCALLTYPE EmitRaytracingAccelerationStructurePostbuildInfo(
      const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *pDesc, UINT NumSourceAccelerationStructures,
      const D3D12_GPU_VIRTUAL_ADDRESS *pSourceAccelerationStructureData) override;
  void STDMETHODCALLTYPE CopyRaytracingAccelerationStructure(
      D3D12_GPU_VIRTUAL_ADDRESS DestAccelerationStructureData, D3D12_GPU_VIRTUAL_ADDRESS SourceAccelerationStructureData,
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE Mode) override;

  bool closed() const { return closed_; }
  d3dmtl_stream stream() const { return {(uint64_t)(uintptr_t)words_buf_, words_len_ * 8}; }

private:
  void grow_words(size_t min_words);
  template <class T> T *emit_sized(uint16_t op, size_t raw_bytes) {
    const size_t bytes = (raw_bytes + 7) & ~size_t(7);
    const size_t nwords = bytes >> 3;
    const size_t at = words_len_;
    if (__builtin_expect(at + nwords > words_cap_, 0)) grow_words(at + nwords);
    uint64_t *dst = words_buf_ + at;
    __builtin_memset(dst, 0, bytes);
    words_len_ = at + nwords;
    T *cmd = reinterpret_cast<T *>(dst);
    cmd->h.op = op;
    cmd->h.size = (uint32_t)bytes;
    last_ = at;
    return cmd;
  }
  template <class T> T *emit(uint16_t op, size_t extra = 0) {
    static_assert(sizeof(T) % 8 == 0);
    return emit_sized<T>(op, sizeof(T) + extra);
  }
  // Root arguments: a CPU copy of a top-level argument buffer (MSC layout), sent as one record
  // before a draw/dispatch when it changed. Graphics and compute have one each.
  struct RootState {
    class RootSignature *sig = nullptr;
    class RootSignature *flushed_target = nullptr;
    std::vector<uint8_t> bytes;
    std::vector<uint8_t> scratch;
    bool dirty = false;
  };
  void set_root_signature(RootState &st, ID3D12RootSignature *sig);
  void write_root(RootState &st, UINT index, const void *data, size_t bytes, size_t offset = 0);
  void flush_root_args(RootState &st, class PipelineState *pso, uint16_t op);

  D3D12_COMMAND_LIST_TYPE type_;
  bool closed_ = true;
  bool in_render_pass_ = false;
  bool list_error_ = false;
  uint64_t *words_buf_ = nullptr; // 8-byte aligned bump-allocated command stream (64 KB initial)
  size_t words_len_ = 0;
  size_t words_cap_ = 0;
  size_t last_ = SIZE_MAX;        // word index of the last record (to merge barriers)
  bool has_vp_ = false;
  uint32_t cur_vp_count_ = 0;
  float cur_vp_[D3DMTL_MAX_VIEWPORTS][6] = {};
  bool has_sc_ = false;
  uint32_t cur_sc_count_ = 0;
  int32_t cur_sc_[D3DMTL_MAX_VIEWPORTS][4] = {};
  // Resources bound as render / depth targets (OMSetRenderTargets), for D3DMTL_BARRIER_PASS.
  struct BoundTarget {
    d3dmtl_handle resource = 0;
    uint16_t level = 0, slice = 0, layers = 1;
  };
  BoundTarget bound_targets_[D3DMTL_MAX_RTS + 1] = {};
  uint32_t num_bound_targets_ = 0;
  d3dmtl_handle rp_end_discards_[D3DMTL_MAX_RTS + 1] = {};
  uint32_t rp_end_discard_count_ = 0;
  bool targets_known_ = false; // false at the start of a list: a pass of the list before may go on
  d3dmtl_handle cleared_tex_[32] = {};
  uint32_t num_cleared_tex_ = 0;
  bool cleared_tex_overflow_ = false;
  void note_cleared_tex(d3dmtl_handle h);
  bool is_cleared_tex(d3dmtl_handle h) const;

  RootState gfx_, cmp_;
  uint32_t primitive_ = 3; // MTLPrimitiveTypeTriangle
  class PipelineState *traced_pso_ = nullptr, *traced_cs_ = nullptr;
  class PipelineState *cur_pso_ = nullptr, *cur_cs_ = nullptr; // D3D12MTL_TRACE_TEX
  void trace_uses(RootState &st, const char *what, PipelineState *pso);
  bool peek_inputs_ = false;
  bool skip_draws_ = false; // D3D12MTL_SKIP_PS
  void trace_draw();
  void trace_args(RootState &st, const char *what, PipelineState *pso);
  void peek_outputs();
  void peek_tables(RootState &st, bool compute = false);
  static bool peek_draws();
};

// ---- root signatures and pipelines (pipeline.cpp) ----

struct RootRemapOp {
  uint32_t dst_off;
  uint32_t src_off;
  uint32_t size;       // >0: raw bytes copy (constants / root desc); 0: descriptor table VA copy
  int64_t table_delta; // byte delta added to non-zero table VA when size == 0
};
struct RootRemapPlan {
  std::vector<RootRemapOp> ops;
  bool exact = true;
};

class RootSignature final
    : public ComObject<DeviceChildBase<Stub_ID3D12RootSignature<ID3D12RootSignature>>, ID3D12RootSignature,
                       ID3D12DeviceChild, ID3D12Object> {
public:
  RootSignature(Device *device, const void *blob, size_t size);
  ~RootSignature();
  HRESULT init();

  d3dmtl_handle handle() const { return handle_; }
  uint64_t uid() const { return uid_; }
  uint32_t top_level_size() const { return top_level_size_; }
  // Initial top-level argument buffer contents (the static sampler table pointer, if any).
  const std::vector<uint8_t> &root_template() const { return template_; }
  uint32_t num_params() const { return (uint32_t)offsets_.size(); }
  uint32_t param_offset(UINT i) const { return offsets_[i]; }
  uint32_t param_type(UINT i) const { return types_[i]; }
  const std::vector<d3dmtl_root_param> &params() const { return params_; }
  const std::vector<d3dmtl_descriptor_range> &ranges() const { return ranges_; }
  const RootRemapPlan *remap_to(const RootSignature *dst) const;

private:
  std::vector<uint8_t> blob_;
  uint64_t uid_ = 0;
  d3dmtl_handle handle_ = 0;
  uint32_t top_level_size_ = 0;
  std::vector<uint32_t> offsets_, types_;
  std::vector<uint8_t> template_;
  std::vector<d3dmtl_root_param> params_;
  std::vector<d3dmtl_descriptor_range> ranges_;
  std::vector<d3dmtl_static_sampler> samplers_;
  mutable std::mutex remap_lock_;
  mutable std::unordered_map<uint64_t, std::unique_ptr<RootRemapPlan>> remap_cache_;
};

class PipelineState final
    : public ComObject<DeviceChildBase<Stub_ID3D12PipelineState<ID3D12PipelineState>>, ID3D12PipelineState,
                       ID3D12Pageable, ID3D12DeviceChild, ID3D12Object> {
public:
  PipelineState(Device *device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc);
  // A mesh shader pipeline: desc without VS/GS/HS/DS, `as` may be empty.
  PipelineState(Device *device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc, const D3D12_SHADER_BYTECODE &as,
                const D3D12_SHADER_BYTECODE &ms);
  PipelineState(Device *device, const D3D12_COMPUTE_PIPELINE_STATE_DESC &desc);
  ~PipelineState();
  HRESULT init();
  bool is_compute() const { return compute_; }
  bool traced() const { return traced_; }
  bool skipped() const { return skipped_; }
  const std::string &ps_name() const { return ps_name_; }
  const char *trace_hash() const { return trace_hash_; }
  mutable int trace_count = 0;
  d3dmtl_handle handle() const { return handle_; }
  RootSignature *root() const { return root_; }
  uint64_t desc_fingerprint() const { return desc_fingerprint_; }
  static uint64_t compute_graphics_fingerprint(const D3D12_GRAPHICS_PIPELINE_STATE_DESC &d,
                                               const D3D12_SHADER_BYTECODE &as, const D3D12_SHADER_BYTECODE &ms);
  static uint64_t compute_compute_fingerprint(const D3D12_COMPUTE_PIPELINE_STATE_DESC &d);
  HRESULT STDMETHODCALLTYPE GetCachedBlob(ID3DBlob **ppBlob) override;
  // The SET_PSO record for this pipeline, including encoder-side raster state.
  void fill(d3dmtl_cmd_set_pso *c) const;

private:
  HRESULT init_compute();
  RootSignature *embedded_root_signature(std::initializer_list<const D3D12_SHADER_BYTECODE *> shaders,
                                         bool *out_mismatch = nullptr);
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc_ = {};
  D3D12_COMPUTE_PIPELINE_STATE_DESC cdesc_ = {};
  D3D12_SHADER_BYTECODE as_ = {}, ms_ = {};
  bool compute_ = false;
  RootSignature *root_ = nullptr;
  d3dmtl_handle handle_ = 0;
  uint64_t desc_fingerprint_ = 0;
  uint32_t cull_ = 0, winding_ = 0, fill_ = 0, clip_ = 0;
  bool traced_ = false;
  bool skipped_ = false;
  char trace_hash_[24] = {};
  std::string ps_name_;
  float depth_bias_ = 0, depth_bias_slope_ = 0, depth_bias_clamp_ = 0;
};

// ID3DBlob holding a copy of some bytes.
class Blob final : public ComObject<ID3DBlob, ID3DBlob> {
public:
  Blob(const void *data, size_t size) : data_((const uint8_t *)data, (const uint8_t *)data + size) {}
  LPVOID STDMETHODCALLTYPE GetBufferPointer() override { return data_.data(); }
  SIZE_T STDMETHODCALLTYPE GetBufferSize() override { return data_.size(); }

private:
  std::vector<uint8_t> data_;
};

struct FenceCore {
  d3dmtl_handle event = 0;
  std::atomic<uint32_t> public_wrappers{0};
#ifdef _WIN32
  std::mutex wait_lock;
  std::condition_variable wait_cv;
  std::multimap<UINT64, std::pair<HANDLE, UINT64>> waits;
  std::thread waiter;
  bool stop = false;
  void drain_reached(UINT64 done);
  void shutdown_waiters();
#endif
  ~FenceCore();
};

class Fence final
    : public ComObject<DeviceChildBase<Stub_ID3D12Fence1<ID3D12Fence1>>, ID3D12Fence1, ID3D12Fence, ID3D12Pageable,
                       ID3D12DeviceChild, ID3D12Object> {
public:
  Fence(Device *device, UINT64 initial, D3D12_FENCE_FLAGS flags = D3D12_FENCE_FLAG_NONE)
      : ComObject(device), initial_(initial), flags_(flags) {}
  Fence(Device *device, std::shared_ptr<FenceCore> core, D3D12_FENCE_FLAGS flags = D3D12_FENCE_FLAG_SHARED);
  ~Fence();
  HRESULT init();
  UINT64 STDMETHODCALLTYPE GetCompletedValue() override;
  HRESULT STDMETHODCALLTYPE SetEventOnCompletion(UINT64 Value, HANDLE hEvent) override;
  HRESULT STDMETHODCALLTYPE Signal(UINT64 Value) override;
  d3dmtl_handle handle() const { return core_ ? core_->event : 0; }
  const std::shared_ptr<FenceCore> &core() const { return core_; }
  D3D12_FENCE_FLAGS STDMETHODCALLTYPE GetCreationFlags() override { return flags_; }
  // Block until the fence reaches `value` or `timeout_ms` passes (UINT64_MAX = forever).
  bool wait_value(UINT64 value, UINT64 timeout_ms, UINT64 *out_completed = nullptr);
  bool wait(UINT64 value, UINT64 timeout_ms);

private:
  UINT64 initial_ = 0;
  D3D12_FENCE_FLAGS flags_ = D3D12_FENCE_FLAG_NONE;
  std::shared_ptr<FenceCore> core_;
};

// ID3D12CommandSignature: the argument layout of ExecuteIndirect, resolved against the root
// signature into MSC top-level offsets (patches) and the final draw/dispatch.
class CommandSignature final
    : public ComObject<DeviceChildBase<Stub_ID3D12CommandSignature<ID3D12CommandSignature>>, ID3D12CommandSignature,
                       ID3D12Pageable, ID3D12DeviceChild, ID3D12Object> {
public:
  CommandSignature(Device *device, const D3D12_COMMAND_SIGNATURE_DESC &desc, ID3D12RootSignature *root);
  HRESULT init();
  RootSignature *root() const { return root_; }
  uint32_t kind = 0, stride = 0, action_offset = 0, num_patches = 0;
  d3dmtl_ei_patch patches[D3DMTL_MAX_EI_PATCHES] = {};
  uint32_t num_vb_args = 0, has_ib_arg = 0, ib_offset = 0;
  uint32_t vb_slots[D3DMTL_MAX_EI_VBS] = {};
  uint32_t vb_offsets[D3DMTL_MAX_EI_VBS] = {};

private:
  std::vector<D3D12_INDIRECT_ARGUMENT_DESC> args_;
  class RootSignature *root_;
};

// Query heap. Occlusion heaps own 128 KB (16,384-slot) chunked buffers of 64-bit sample counts
// (Apple Silicon silently wraps setVisibilityResultMode:offset: at 256 KB / 32,768 slots, so large
// heaps like UE4's 65,536-slot occlusion ring must be chunked). Other queries are written by
// ResolveQueryData with safe values: timestamps advance, statistics 0. D3D12MTL_OCCLUSION_FAKE=1:
// no buffer, occlusion queries read as fully visible.
class QueryHeap final
    : public ComObject<DeviceChildBase<Stub_ID3D12QueryHeap<ID3D12QueryHeap>>, ID3D12QueryHeap, ID3D12Pageable,
                       ID3D12DeviceChild, ID3D12Object> {
public:
  static constexpr UINT kVisChunkQueries = 16384; // 128 KB per Metal visibilityResultBuffer (< 256 KB HW wrap)

  QueryHeap(Device *device, const D3D12_QUERY_HEAP_DESC &desc) : ComObject(device), desc_(desc) {}
  ~QueryHeap();
  HRESULT init();
  const D3D12_QUERY_HEAP_DESC &desc() const { return desc_; }
  bool has_visibility() const { return !vis_chunks_.empty(); }
  bool is_timestamp() const {
    return desc_.Type == D3D12_QUERY_HEAP_TYPE_TIMESTAMP ||
           desc_.Type == D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP;
  }
  Resource *visibility_chunk(UINT index) const {
    const UINT ci = index / kVisChunkQueries;
    return ci < vis_chunks_.size() ? vis_chunks_[ci] : nullptr;
  }
  Resource *visibility() const { return vis_chunks_.empty() ? nullptr : vis_chunks_[0]; }

private:
  D3D12_QUERY_HEAP_DESC desc_;
  std::vector<Resource *> vis_chunks_;
};

// Pipeline library: pipelines stored by name for this run. Metal keeps compiled pipelines in its
// own cache, so the serialized form is only a header: a library loaded from it is empty, Load*
// returns E_INVALIDARG and the game creates (and stores) the pipeline again, as after a driver
// update. Blobs of another driver get D3D12_ERROR_DRIVER_VERSION_MISMATCH.
class PipelineLibrary final
    : public ComObject<DeviceChildBase<Stub_ID3D12DeviceChild<ID3D12PipelineLibrary1>>, ID3D12PipelineLibrary1,
                       ID3D12PipelineLibrary, ID3D12DeviceChild, ID3D12Object> {
public:
  PipelineLibrary(Device *device, const void *blob = nullptr, SIZE_T size = 0)
      : ComObject(device), init_blob_((const uint8_t *)blob, (const uint8_t *)blob + (blob ? size : 0)) {}
  ~PipelineLibrary();
  HRESULT init();
  static constexpr uint64_t kMagic = 0x3262694c4c4d5844ull; // "DXMLLib2"
  HRESULT STDMETHODCALLTYPE StorePipeline(LPCWSTR pName, ID3D12PipelineState *pPipeline) override;
  HRESULT STDMETHODCALLTYPE LoadGraphicsPipeline(LPCWSTR pName, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc,
                                                 REFIID riid, void **ppPipelineState) override;
  HRESULT STDMETHODCALLTYPE LoadComputePipeline(LPCWSTR pName, const D3D12_COMPUTE_PIPELINE_STATE_DESC *pDesc,
                                                REFIID riid, void **ppPipelineState) override;
  HRESULT STDMETHODCALLTYPE LoadPipeline(LPCWSTR pName, const D3D12_PIPELINE_STATE_STREAM_DESC *pDesc, REFIID riid,
                                         void **ppPipelineState) override;
  SIZE_T STDMETHODCALLTYPE GetSerializedSize() override;
  HRESULT STDMETHODCALLTYPE Serialize(void *pData, SIZE_T DataSizeInBytes) override;

private:
  struct Entry {
    uint8_t kind = 0; // 1 = graphics/mesh, 2 = compute
    uint64_t fingerprint = 0;
    ID3D12PipelineState *pso = nullptr;
  };
  std::vector<uint8_t> init_blob_;
  std::mutex lock_;
  std::unordered_map<std::wstring, Entry> entries_;
};

// Nanoseconds on the CPU clock that GetClockCalibration and timestamp queries share.
uint64_t now_ns();

class Heap final
    : public ComObject<DeviceChildBase<Stub_ID3D12Heap1<ID3D12Heap1>>, ID3D12Heap1, ID3D12Heap, ID3D12Pageable,
                       ID3D12DeviceChild, ID3D12Object> {
public:
  Heap(Device *device, const D3D12_HEAP_DESC &desc);
  ~Heap();
  HRESULT init();
  const D3D12_HEAP_DESC &desc() const { return desc_; }
  d3dmtl_handle mtl_heap() const { return heap_; } // 0 without D3D12MTL_HEAP_ALIAS
  d3dmtl_handle ensure_mtl_heap(); // creates the MTLHeap now when there is none (tile mappings need one)
#if defined(_MSC_VER) || !defined(_WIN32)
  D3D12_HEAP_DESC STDMETHODCALLTYPE GetDesc() override { return desc_; }
#else
  D3D12_HEAP_DESC *STDMETHODCALLTYPE GetDesc(D3D12_HEAP_DESC *r) override { *r = desc_; return r; }
#endif

private:
  D3D12_HEAP_DESC desc_;
  d3dmtl_handle heap_ = 0;
};

class CommandQueue final
    : public ComObject<DeviceChildBase<Stub_ID3D12CommandQueue<ID3D12CommandQueue>>, ID3D12CommandQueue,
                       ID3D12Pageable, ID3D12DeviceChild, ID3D12Object> {
public:
  CommandQueue(Device *device, const D3D12_COMMAND_QUEUE_DESC &desc) : ComObject(device), desc_(desc) {}
  ~CommandQueue();
  HRESULT init();
  d3dmtl_handle handle() const { return queue_; }

  // Also answers kCommandQueueIID with itself, so dxgi.dll can tell our queues from others.
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
    if (ppv && riid == kCommandQueueIID) {
      AddRef();
      *ppv = this;
      return S_OK;
    }
    return ComObject::QueryInterface(riid, ppv);
  }

  void STDMETHODCALLTYPE ExecuteCommandLists(UINT NumCommandLists, ID3D12CommandList *const *ppCommandLists) override;
  HRESULT STDMETHODCALLTYPE Signal(ID3D12Fence *pFence, UINT64 Value) override;
  HRESULT STDMETHODCALLTYPE Wait(ID3D12Fence *pFence, UINT64 Value) override;
  HRESULT STDMETHODCALLTYPE GetTimestampFrequency(UINT64 *pFrequency) override;
  HRESULT STDMETHODCALLTYPE GetClockCalibration(UINT64 *pGpuTimestamp, UINT64 *pCpuTimestamp) override;
  void STDMETHODCALLTYPE UpdateTileMappings(ID3D12Resource *pResource, UINT NumResourceRegions,
                                            const D3D12_TILED_RESOURCE_COORDINATE *pResourceRegionStartCoordinates,
                                            const D3D12_TILE_REGION_SIZE *pResourceRegionSizes, ID3D12Heap *pHeap,
                                            UINT NumRanges, const D3D12_TILE_RANGE_FLAGS *pRangeFlags,
                                            const UINT *pHeapRangeStartOffsets, const UINT *pRangeTileCounts,
                                            D3D12_TILE_MAPPING_FLAGS Flags) override;
  void STDMETHODCALLTYPE CopyTileMappings(ID3D12Resource *pDstResource,
                                          const D3D12_TILED_RESOURCE_COORDINATE *pDstRegionStartCoordinate,
                                          ID3D12Resource *pSrcResource,
                                          const D3D12_TILED_RESOURCE_COORDINATE *pSrcRegionStartCoordinate,
                                          const D3D12_TILE_REGION_SIZE *pRegionSize, D3D12_TILE_MAPPING_FLAGS Flags) override;
#if defined(_MSC_VER) || !defined(_WIN32)
  D3D12_COMMAND_QUEUE_DESC STDMETHODCALLTYPE GetDesc() override { return desc_; }
#else
  D3D12_COMMAND_QUEUE_DESC *STDMETHODCALLTYPE GetDesc(D3D12_COMMAND_QUEUE_DESC *r) override { *r = desc_; return r; }
#endif

private:
  D3D12_COMMAND_QUEUE_DESC desc_;
  d3dmtl_handle queue_ = 0;
};

class Device final
    : public ComObject<ObjectBase<Stub_ID3D12Device10<ID3D12Device10>>, ID3D12Device10, ID3D12Device9, ID3D12Device8, ID3D12Device7,
                       ID3D12Device6, ID3D12Device5, ID3D12Device4, ID3D12Device3, ID3D12Device2, ID3D12Device1,
                       ID3D12Device, ID3D12Object> {
public:
  Device() = default;
  ~Device();
  ULONG STDMETHODCALLTYPE Release() override;
  HRESULT init();

  d3dmtl_handle handle() const { return handle_; }
  const char *adapter_name() const { return name_; }
  bool supports_placement_sparse() const { return caps_sparse_; }
  bool supports_raytracing() const { return caps_rt_; }
  bool supports_denoiser() const { return caps_denoiser_; }

  // ID3D12Device10: resource creation with castable formats; reserved (tiled) resources; ray tracing sizes
  HRESULT STDMETHODCALLTYPE CreateCommittedResource3(const D3D12_HEAP_PROPERTIES *pHeapProperties, D3D12_HEAP_FLAGS HeapFlags,
                                                     const D3D12_RESOURCE_DESC1 *pDesc, D3D12_BARRIER_LAYOUT InitialLayout,
                                                     const D3D12_CLEAR_VALUE *pOptimizedClearValue,
                                                     ID3D12ProtectedResourceSession *pProtectedSession, UINT32 NumCastableFormats,
                                                     const DXGI_FORMAT *pCastableFormats, REFIID riidResource,
                                                     void **ppvResource) override;
  HRESULT STDMETHODCALLTYPE CreatePlacedResource2(ID3D12Heap *pHeap, UINT64 HeapOffset, const D3D12_RESOURCE_DESC1 *pDesc,
                                                  D3D12_BARRIER_LAYOUT InitialLayout, const D3D12_CLEAR_VALUE *pOptimizedClearValue,
                                                  UINT32 NumCastableFormats, const DXGI_FORMAT *pCastableFormats, REFIID riid,
                                                  void **ppvResource) override;
  HRESULT STDMETHODCALLTYPE CreateReservedResource(const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState,
                                                   const D3D12_CLEAR_VALUE *pOptimizedClearValue, REFIID riid,
                                                   void **ppvResource) override;
  HRESULT STDMETHODCALLTYPE CreateReservedResource1(const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState,
                                                    const D3D12_CLEAR_VALUE *pOptimizedClearValue,
                                                    ID3D12ProtectedResourceSession *pProtectedSession, REFIID riid,
                                                    void **ppvResource) override;
  HRESULT STDMETHODCALLTYPE CreateReservedResource2(const D3D12_RESOURCE_DESC *pDesc, D3D12_BARRIER_LAYOUT InitialLayout,
                                                    const D3D12_CLEAR_VALUE *pOptimizedClearValue,
                                                    ID3D12ProtectedResourceSession *pProtectedSession, UINT32 NumCastableFormats,
                                                    const DXGI_FORMAT *pCastableFormats, REFIID riid, void **ppvResource) override;
  void STDMETHODCALLTYPE GetResourceTiling(ID3D12Resource *pTiledResource, UINT *pNumTilesForEntireResource,
                                           D3D12_PACKED_MIP_INFO *pPackedMipDesc,
                                           D3D12_TILE_SHAPE *pStandardTileShapeForNonPackedMips, UINT *pNumSubresourceTilings,
                                           UINT FirstSubresourceTilingToGet,
                                           D3D12_SUBRESOURCE_TILING *pSubresourceTilingsForNonPackedMips) override;
  void STDMETHODCALLTYPE GetRaytracingAccelerationStructurePrebuildInfo(
      const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS *pDesc,
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO *pInfo) override;

  UINT STDMETHODCALLTYPE GetNodeCount() override { return 1; }
  HRESULT STDMETHODCALLTYPE CreateCommandQueue(const D3D12_COMMAND_QUEUE_DESC *pDesc, REFIID riid,
                                               void **ppCommandQueue) override;
  HRESULT STDMETHODCALLTYPE CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE type, REFIID riid,
                                                   void **ppCommandAllocator) override;
  HRESULT STDMETHODCALLTYPE CreateCommandList(UINT nodeMask, D3D12_COMMAND_LIST_TYPE type,
                                              ID3D12CommandAllocator *pCommandAllocator,
                                              ID3D12PipelineState *pInitialState, REFIID riid,
                                              void **ppCommandList) override;
  HRESULT STDMETHODCALLTYPE CheckFeatureSupport(D3D12_FEATURE Feature, void *pFeatureSupportData,
                                                UINT FeatureSupportDataSize) override;
  HRESULT STDMETHODCALLTYPE CreateDescriptorHeap(const D3D12_DESCRIPTOR_HEAP_DESC *pDescriptorHeapDesc, REFIID riid,
                                                 void **ppvHeap) override;
  UINT STDMETHODCALLTYPE GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapType) override;
  void STDMETHODCALLTYPE CreateRenderTargetView(ID3D12Resource *pResource, const D3D12_RENDER_TARGET_VIEW_DESC *pDesc,
                                                D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override;
  void STDMETHODCALLTYPE CreateDepthStencilView(ID3D12Resource *pResource, const D3D12_DEPTH_STENCIL_VIEW_DESC *pDesc,
                                                D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override;
  HRESULT STDMETHODCALLTYPE CreateCommittedResource(const D3D12_HEAP_PROPERTIES *pHeapProperties,
                                                    D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC *pDesc,
                                                    D3D12_RESOURCE_STATES InitialResourceState,
                                                    const D3D12_CLEAR_VALUE *pOptimizedClearValue, REFIID riidResource,
                                                    void **ppvResource) override;
  HRESULT STDMETHODCALLTYPE CreateFence(UINT64 InitialValue, D3D12_FENCE_FLAGS Flags, REFIID riid,
                                        void **ppFence) override;
  HRESULT STDMETHODCALLTYPE CreateRootSignature(UINT nodeMask, const void *pBlobWithRootSignature,
                                                SIZE_T blobLengthInBytes, REFIID riid,
                                                void **ppvRootSignature) override;
  HRESULT STDMETHODCALLTYPE CreateGraphicsPipelineState(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc, REFIID riid,
                                                        void **ppPipelineState) override;
  HRESULT STDMETHODCALLTYPE CreateComputePipelineState(const D3D12_COMPUTE_PIPELINE_STATE_DESC *pDesc, REFIID riid,
                                                       void **ppPipelineState) override;
  void STDMETHODCALLTYPE CreateConstantBufferView(const D3D12_CONSTANT_BUFFER_VIEW_DESC *pDesc,
                                                  D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override;
  void STDMETHODCALLTYPE CreateShaderResourceView(ID3D12Resource *pResource, const D3D12_SHADER_RESOURCE_VIEW_DESC *pDesc,
                                                  D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override;
  void STDMETHODCALLTYPE CreateUnorderedAccessView(ID3D12Resource *pResource, ID3D12Resource *pCounterResource,
                                                   const D3D12_UNORDERED_ACCESS_VIEW_DESC *pDesc,
                                                   D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override;
  void STDMETHODCALLTYPE CreateSampler(const D3D12_SAMPLER_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor) override;
  void STDMETHODCALLTYPE CopyDescriptorsSimple(UINT NumDescriptors, D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptorRangeStart,
                                               D3D12_CPU_DESCRIPTOR_HANDLE SrcDescriptorRangeStart,
                                               D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapsType) override;
  void STDMETHODCALLTYPE CopyDescriptors(UINT NumDestDescriptorRanges,
                                         const D3D12_CPU_DESCRIPTOR_HANDLE *pDestDescriptorRangeStarts,
                                         const UINT *pDestDescriptorRangeSizes, UINT NumSrcDescriptorRanges,
                                         const D3D12_CPU_DESCRIPTOR_HANDLE *pSrcDescriptorRangeStarts,
                                         const UINT *pSrcDescriptorRangeSizes,
                                         D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapsType) override;
  HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override { return removed_reason_.load(std::memory_order_acquire); }
  void STDMETHODCALLTYPE RemoveDevice() override;
  uint64_t total_system_memory() const { return total_memory_; }
  bool experimental_shaders() const { return experimental_shaders_; }
  void register_fence_core(const std::shared_ptr<FenceCore> &c);
  void register_swapchain_latency(HANDLE ev, bool add);
  HRESULT parse_pipeline_stream(const D3D12_PIPELINE_STATE_STREAM_DESC *desc, D3D12_GRAPHICS_PIPELINE_STATE_DESC &g,
                                D3D12_COMPUTE_PIPELINE_STATE_DESC &c, D3D12_SHADER_BYTECODE &as,
                                D3D12_SHADER_BYTECODE &ms, bool &compute) const;
  HRESULT STDMETHODCALLTYPE CreateCommandQueue1(const D3D12_COMMAND_QUEUE_DESC *pDesc, REFIID CreatorID, REFIID riid,
                                                void **ppCommandQueue) override;
  void STDMETHODCALLTYPE GetCopyableFootprints(const D3D12_RESOURCE_DESC *pResourceDesc, UINT FirstSubresource,
                                               UINT NumSubresources, UINT64 BaseOffset,
                                               D3D12_PLACED_SUBRESOURCE_FOOTPRINT *pLayouts, UINT *pNumRows,
                                               UINT64 *pRowSizeInBytes, UINT64 *pTotalBytes) override;
  D3D12_HEAP_PROPERTIES custom_heap_properties(UINT nodeMask, D3D12_HEAP_TYPE heapType) const;
#if defined(_MSC_VER) || !defined(_WIN32)
  D3D12_HEAP_PROPERTIES STDMETHODCALLTYPE GetCustomHeapProperties(UINT nodeMask, D3D12_HEAP_TYPE heapType) override {
    return custom_heap_properties(nodeMask, heapType);
  }
  LUID STDMETHODCALLTYPE GetAdapterLuid() override { return luid_; }
#else
  D3D12_HEAP_PROPERTIES *STDMETHODCALLTYPE GetCustomHeapProperties(D3D12_HEAP_PROPERTIES *RetVal, UINT nodeMask,
                                                                   D3D12_HEAP_TYPE heapType) override {
    *RetVal = custom_heap_properties(nodeMask, heapType);
    return RetVal;
  }
  LUID *STDMETHODCALLTYPE GetAdapterLuid(LUID *r) override { *r = luid_; return r; }
#endif

  // device_ext.cpp: Device1..9, heaps, placed resources, pipeline state streams
  HRESULT STDMETHODCALLTYPE CreateHeap(const D3D12_HEAP_DESC *pDesc, REFIID riid, void **ppvHeap) override;
  HRESULT STDMETHODCALLTYPE CreateHeap1(const D3D12_HEAP_DESC *pDesc, ID3D12ProtectedResourceSession *pProtectedSession,
                                        REFIID riid, void **ppvHeap) override;
  HRESULT STDMETHODCALLTYPE CreatePlacedResource(ID3D12Heap *pHeap, UINT64 HeapOffset, const D3D12_RESOURCE_DESC *pDesc,
                                                 D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *pOptimizedClearValue,
                                                 REFIID riid, void **ppvResource) override;
  HRESULT STDMETHODCALLTYPE CreatePlacedResource1(ID3D12Heap *pHeap, UINT64 HeapOffset, const D3D12_RESOURCE_DESC1 *pDesc,
                                                  D3D12_RESOURCE_STATES InitialState,
                                                  const D3D12_CLEAR_VALUE *pOptimizedClearValue, REFIID riid,
                                                  void **ppvResource) override;
  HRESULT STDMETHODCALLTYPE CreateCommittedResource1(const D3D12_HEAP_PROPERTIES *pHeapProperties, D3D12_HEAP_FLAGS HeapFlags,
                                                     const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialResourceState,
                                                     const D3D12_CLEAR_VALUE *pOptimizedClearValue,
                                                     ID3D12ProtectedResourceSession *pProtectedSession, REFIID riidResource,
                                                     void **ppvResource) override;
  HRESULT STDMETHODCALLTYPE CreateCommittedResource2(const D3D12_HEAP_PROPERTIES *pHeapProperties, D3D12_HEAP_FLAGS HeapFlags,
                                                     const D3D12_RESOURCE_DESC1 *pDesc, D3D12_RESOURCE_STATES InitialResourceState,
                                                     const D3D12_CLEAR_VALUE *pOptimizedClearValue,
                                                     ID3D12ProtectedResourceSession *pProtectedSession, REFIID riidResource,
                                                     void **ppvResource) override;
  void STDMETHODCALLTYPE GetCopyableFootprints1(const D3D12_RESOURCE_DESC1 *pResourceDesc, UINT FirstSubresource,
                                                UINT NumSubresources, UINT64 BaseOffset,
                                                D3D12_PLACED_SUBRESOURCE_FOOTPRINT *pLayouts, UINT *pNumRows,
                                                UINT64 *pRowSizeInBytes, UINT64 *pTotalBytes) override;
#if defined(_MSC_VER) || !defined(_WIN32)
  D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE GetResourceAllocationInfo(UINT visibleMask, UINT numResourceDescs,
                                                                             const D3D12_RESOURCE_DESC *pResourceDescs) override;
  D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE GetResourceAllocationInfo1(
      UINT visibleMask, UINT numResourceDescs, const D3D12_RESOURCE_DESC *pResourceDescs,
      D3D12_RESOURCE_ALLOCATION_INFO1 *pResourceAllocationInfo1) override;
  D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE GetResourceAllocationInfo2(
      UINT visibleMask, UINT numResourceDescs, const D3D12_RESOURCE_DESC1 *pResourceDescs,
      D3D12_RESOURCE_ALLOCATION_INFO1 *pResourceAllocationInfo1) override;
#else
  D3D12_RESOURCE_ALLOCATION_INFO *STDMETHODCALLTYPE GetResourceAllocationInfo(D3D12_RESOURCE_ALLOCATION_INFO *RetVal,
                                                                              UINT visibleMask, UINT numResourceDescs,
                                                                              const D3D12_RESOURCE_DESC *pResourceDescs) override;
  D3D12_RESOURCE_ALLOCATION_INFO *STDMETHODCALLTYPE GetResourceAllocationInfo1(
      D3D12_RESOURCE_ALLOCATION_INFO *RetVal, UINT visibleMask, UINT numResourceDescs,
      const D3D12_RESOURCE_DESC *pResourceDescs, D3D12_RESOURCE_ALLOCATION_INFO1 *pResourceAllocationInfo1) override;
  D3D12_RESOURCE_ALLOCATION_INFO *STDMETHODCALLTYPE GetResourceAllocationInfo2(
      D3D12_RESOURCE_ALLOCATION_INFO *RetVal, UINT visibleMask, UINT numResourceDescs,
      const D3D12_RESOURCE_DESC1 *pResourceDescs, D3D12_RESOURCE_ALLOCATION_INFO1 *pResourceAllocationInfo1) override;
#endif
  HRESULT STDMETHODCALLTYPE CreateCommandList1(UINT nodeMask, D3D12_COMMAND_LIST_TYPE type, D3D12_COMMAND_LIST_FLAGS flags,
                                               REFIID riid, void **ppCommandList) override;
  HRESULT STDMETHODCALLTYPE MakeResident(UINT NumObjects, ID3D12Pageable *const *ppObjects) override;
  HRESULT STDMETHODCALLTYPE Evict(UINT NumObjects, ID3D12Pageable *const *ppObjects) override;
  HRESULT STDMETHODCALLTYPE SetResidencyPriority(UINT NumObjects, ID3D12Pageable *const *ppObjects,
                                                 const D3D12_RESIDENCY_PRIORITY *pPriorities) override;
  HRESULT STDMETHODCALLTYPE EnqueueMakeResident(D3D12_RESIDENCY_FLAGS Flags, UINT NumObjects,
                                                ID3D12Pageable *const *ppObjects, ID3D12Fence *pFenceToSignal,
                                                UINT64 FenceValueToSignal) override;
  HRESULT STDMETHODCALLTYPE SetEventOnMultipleFenceCompletion(ID3D12Fence *const *ppFences, const UINT64 *pFenceValues,
                                                              UINT NumFences, D3D12_MULTIPLE_FENCE_WAIT_FLAGS Flags,
                                                              HANDLE hEvent) override;
  HRESULT STDMETHODCALLTYPE CreatePipelineState(const D3D12_PIPELINE_STATE_STREAM_DESC *pDesc, REFIID riid,
                                                void **ppPipelineState) override;
  HRESULT check_feature(D3D12_FEATURE feature, void *data, UINT size);
  HRESULT STDMETHODCALLTYPE CreateQueryHeap(const D3D12_QUERY_HEAP_DESC *pDesc, REFIID riid, void **ppvHeap) override;
  HRESULT STDMETHODCALLTYPE CreatePipelineLibrary(const void *pLibraryBlob, SIZE_T BlobLength, REFIID riid,
                                                  void **ppPipelineLibrary) override;
  HRESULT STDMETHODCALLTYPE CreateCommandSignature(const D3D12_COMMAND_SIGNATURE_DESC *pDesc,
                                                   ID3D12RootSignature *pRootSignature, REFIID riid,
                                                   void **ppvCommandSignature) override;
  HRESULT STDMETHODCALLTYPE CreateSharedHandle(ID3D12DeviceChild *pObject, const SECURITY_ATTRIBUTES *pAttributes,
                                               DWORD Access, LPCWSTR Name, HANDLE *pHandle) override;
  HRESULT STDMETHODCALLTYPE OpenSharedHandle(HANDLE NTHandle, REFIID riid, void **ppvObj) override;
  HRESULT STDMETHODCALLTYPE OpenSharedHandleByName(LPCWSTR Name, DWORD Access, HANDLE *pNTHandle) override;
  D3D12_RESOURCE_ALLOCATION_INFO allocation_info(UINT n, const D3D12_RESOURCE_DESC *descs,
                                                 D3D12_RESOURCE_ALLOCATION_INFO1 *each, bool castable = false);

private:
  d3dmtl_handle handle_ = 0;
  char name_[128] = {};
  LUID luid_ = {};
  uint32_t argument_buffers_tier_ = 0;
  bool caps_sparse_ = false, caps_rt_ = false, caps_denoiser_ = false;
  bool experimental_shaders_ = false;
  std::atomic<HRESULT> removed_reason_{S_OK};
  uint64_t total_memory_ = 64ull << 30;
  std::mutex fences_lock_;
  std::vector<std::weak_ptr<FenceCore>> fences_;
  std::mutex swapchain_lat_lock_;
  std::vector<HANDLE> swapchain_latency_events_;
};

// Geometry of a bottom-level build, reduced to the ABI's layout (empty for a top-level input).
void rt_geoms(const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS &in, std::vector<d3dmtl_rt_geom_desc> &out);

// Fill in D3D12 defaults (MipLevels 0 = full chain, Alignment 0, ...).
D3D12_RESOURCE_DESC normalize_desc(const D3D12_RESOURCE_DESC &in);

template <class Stub> DeviceChildBase<Stub>::DeviceChildBase(Device *device) : device_(device) { device_->AddRef(); }
template <class Stub> DeviceChildBase<Stub>::~DeviceChildBase() { device_->Release(); }
template <class Stub> HRESULT STDMETHODCALLTYPE DeviceChildBase<Stub>::GetDevice(REFIID riid, void **ppvDevice) {
  return device_->QueryInterface(riid, ppvDevice);
}

// Create a ComObject, run init(), hand out the requested interface.
bool texture_heap_size(Device *device, const D3D12_RESOURCE_DESC &desc, uint64_t *size, uint64_t *align);
bool heap_alias();

template <class T, class... Args> HRESULT create_object(REFIID riid, void **ppv, Args &&...args) {
  if (ppv) *ppv = nullptr;
  T *obj = new T(std::forward<Args>(args)...);
  HRESULT hr = obj->init();
  if (FAILED(hr)) { obj->Release(); return hr; }
  if (!ppv) { obj->Release(); return S_FALSE; }
  hr = obj->QueryInterface(riid, ppv);
  obj->Release();
  return hr;
}

} // namespace d3d12mtl
