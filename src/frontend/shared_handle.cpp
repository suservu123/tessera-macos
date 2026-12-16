#include "shared_handle.hpp"
#include "../common/metal_interop.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <cwctype>
#endif

#ifndef DXGI_ERROR_NAME_ALREADY_EXISTS
#define DXGI_ERROR_NAME_ALREADY_EXISTS ((HRESULT)0x887A002CL)
#endif

namespace d3d12mtl {

namespace {

struct FallbackSharedEntry {
  IUnknown *object = nullptr;
  std::shared_ptr<FenceCore> fence_core;
  D3D12_FENCE_FLAGS fence_flags = D3D12_FENCE_FLAG_NONE;
};

std::mutex &fb_lock() {
  static auto *m = new std::mutex;
  return *m;
}

std::unordered_map<uintptr_t, FallbackSharedEntry> &fb_map() {
  static auto *m = new std::unordered_map<uintptr_t, FallbackSharedEntry>;
  return *m;
}

std::unordered_map<std::wstring, uintptr_t> &fb_names() {
  static auto *m = new std::unordered_map<std::wstring, uintptr_t>;
  return *m;
}

std::atomic<uintptr_t> g_fb_next{0x53480004u};

#ifdef _WIN32

using kmt_handle_t = UINT;
using ntstatus_t = LONG;

struct kmt_unicode_string {
  USHORT Length;
  USHORT MaximumLength;
  PWSTR Buffer;
};

struct kmt_object_attributes {
  ULONG Length;
  HANDLE RootDirectory;
  kmt_unicode_string *ObjectName;
  ULONG Attributes;
  PVOID SecurityDescriptor;
  PVOID SecurityQualityOfService;
};

struct kmt_open_adapter_from_luid {
  LUID AdapterLuid;
  kmt_handle_t hAdapter;
};

struct kmt_create_device {
  union {
    kmt_handle_t hAdapter;
    VOID *pAdapter;
  };
  UINT Flags;
  kmt_handle_t hDevice;
  VOID *pCommandBuffer;
  UINT CommandBufferSize;
  VOID *pAllocationList;
  UINT AllocationListSize;
  VOID *pPatchLocationList;
  UINT PatchLocationListSize;
};

struct kmt_sync_info2 {
  UINT Type;
  UINT Flags;
  union {
    struct {
      UINT64 InitialFenceValue;
      VOID *FenceValueCPUVirtualAddress;
      UINT64 FenceValueGPUVirtualAddress;
      UINT EngineAffinity;
    } MonitoredFence;
    UINT64 Reserved[8];
  };
  kmt_handle_t SharedHandle;
};

struct kmt_create_sync2 {
  kmt_handle_t hDevice;
  kmt_sync_info2 Info;
  kmt_handle_t hSyncObject;
};

struct kmt_destroy_sync {
  kmt_handle_t hSyncObject;
};

struct kmt_escape {
  kmt_handle_t hAdapter;
  kmt_handle_t hDevice;
  UINT Type;
  UINT Flags;
  VOID *pPrivateDriverData;
  UINT PrivateDriverDataSize;
  kmt_handle_t hContext;
};

struct kmt_query_res_info_nt {
  kmt_handle_t hDevice;
  HANDLE hNtHandle;
  VOID *pPrivateRuntimeData;
  UINT PrivateRuntimeDataSize;
  UINT TotalPrivateDriverDataSize;
  UINT ResourcePrivateDriverDataSize;
  UINT NumAllocations;
};

struct kmt_open_sync_nt2 {
  HANDLE hNtHandle;
  kmt_handle_t hDevice;
  UINT Flags;
  kmt_handle_t hSyncObject;
  union {
    struct {
      VOID *FenceValueCPUVirtualAddress;
      UINT64 FenceValueGPUVirtualAddress;
      UINT EngineAffinity;
    } MonitoredFence;
    UINT64 Reserved[8];
  };
};

struct kmt_open_nt_from_name {
  DWORD dwDesiredAccess;
  kmt_object_attributes *pObjAttrib;
  HANDLE hNtHandle;
};

struct kmt_alloc_info2 {
  kmt_handle_t hAllocation;
  const VOID *pSystemMem;
  VOID *pPrivateDriverData;
  UINT PrivateDriverDataSize;
  UINT VidPnSourceId;
  UINT Flags;
  UINT64 GpuVirtualAddress;
  UINT_PTR Priority;
  VOID *Reserved[5];
};

struct kmt_create_alloc {
  kmt_handle_t hDevice;
  kmt_handle_t hResource;
  kmt_handle_t hGlobalShare;
  const VOID *pPrivateRuntimeData;
  UINT PrivateRuntimeDataSize;
  const VOID *pPrivateDriverData;
  UINT PrivateDriverDataSize;
  UINT NumAllocations;
  kmt_alloc_info2 *pAllocationInfo;
  UINT Flags;
  HANDLE hPrivateRuntimeResourceHandle;
};

struct kmt_destroy_alloc {
  kmt_handle_t hDevice;
  kmt_handle_t hResource;
  const kmt_handle_t *phAllocationList;
  UINT AllocationCount;
};

struct kmt_open_res_nt {
  kmt_handle_t hDevice;
  HANDLE hNtHandle;
  UINT NumAllocations;
  VOID *pOpenAllocationInfo2;
  UINT PrivateRuntimeDataSize;
  VOID *pPrivateRuntimeData;
  UINT ResourcePrivateDriverDataSize;
  VOID *pResourcePrivateDriverData;
  UINT TotalPrivateDriverDataBufferSize;
  VOID *pTotalPrivateDriverDataBuffer;
  kmt_handle_t hResource;
  kmt_handle_t hKeyedMutex;
  VOID *pKeyedMutexPrivateRuntimeData;
  UINT KeyedMutexPrivateRuntimeDataSize;
  kmt_handle_t hSyncObject;
};

struct dxmt_tex1d_desc {
  UINT Width;
  UINT MipLevels;
  UINT ArraySize;
  DXGI_FORMAT Format;
  UINT Usage;
  UINT BindFlags;
  UINT CPUAccessFlags;
  UINT MiscFlags;
};

struct dxmt_tex2d_desc1 {
  UINT Width;
  UINT Height;
  UINT MipLevels;
  UINT ArraySize;
  DXGI_FORMAT Format;
  DXGI_SAMPLE_DESC SampleDesc;
  UINT Usage;
  UINT BindFlags;
  UINT CPUAccessFlags;
  UINT MiscFlags;
  UINT TextureLayout;
};

struct dxmt_tex3d_desc1 {
  UINT Width;
  UINT Height;
  UINT Depth;
  UINT MipLevels;
  DXGI_FORMAT Format;
  UINT Usage;
  UINT BindFlags;
  UINT CPUAccessFlags;
  UINT MiscFlags;
  UINT TextureLayout;
};

struct dxmt_shared_tex_data {
  char mach_port_name[54];
  uint16_t pad0;
  uint32_t dimension;
  union {
    dxmt_tex1d_desc d1d;
    dxmt_tex2d_desc1 d2d;
    dxmt_tex3d_desc1 d3d;
  };
  uint32_t keyed_mutex;
};

static_assert(sizeof(dxmt_shared_tex_data) == 112, "dxmt_shared_tex_data size mismatch");

static bool is_planar_shared_format(DXGI_FORMAT f) {
  switch (f) {
  case DXGI_FORMAT_NV12:
  case DXGI_FORMAT_420_OPAQUE:
  case DXGI_FORMAT_YUY2:
  case DXGI_FORMAT_NV11:
  case DXGI_FORMAT_P010:
  case DXGI_FORMAT_P016:
  case DXGI_FORMAT_Y210:
  case DXGI_FORMAT_Y216:
  case DXGI_FORMAT_P208:
  case DXGI_FORMAT_V208:
  case DXGI_FORMAT_V408:
    return true;
  default:
    return false;
  }
}

struct KmtApi {
  using fn_open_luid = ntstatus_t(WINAPI *)(kmt_open_adapter_from_luid *);
  using fn_create_dev = ntstatus_t(WINAPI *)(kmt_create_device *);
  using fn_create_sync2 = ntstatus_t(WINAPI *)(kmt_create_sync2 *);
  using fn_destroy_sync = ntstatus_t(WINAPI *)(const kmt_destroy_sync *);
  using fn_escape = ntstatus_t(WINAPI *)(const kmt_escape *);
  using fn_share = ntstatus_t(WINAPI *)(UINT, const kmt_handle_t *, kmt_object_attributes *, UINT, HANDLE *);
  using fn_query_nt = ntstatus_t(WINAPI *)(kmt_query_res_info_nt *);
  using fn_open_sync_nt2 = ntstatus_t(WINAPI *)(kmt_open_sync_nt2 *);
  using fn_open_name = ntstatus_t(WINAPI *)(kmt_open_nt_from_name *);
  using fn_create_alloc = ntstatus_t(WINAPI *)(kmt_create_alloc *);
  using fn_destroy_alloc = ntstatus_t(WINAPI *)(const kmt_destroy_alloc *);
  using fn_open_res_nt = ntstatus_t(WINAPI *)(kmt_open_res_nt *);

  fn_open_luid open_luid = nullptr;
  fn_create_dev create_dev = nullptr;
  fn_create_sync2 create_sync2 = nullptr;
  fn_destroy_sync destroy_sync = nullptr;
  fn_escape escape = nullptr;
  fn_share share = nullptr;
  fn_query_nt query_nt = nullptr;
  fn_open_sync_nt2 open_sync_nt2 = nullptr;
  fn_open_name open_name = nullptr;
  fn_create_alloc create_alloc = nullptr;
  fn_destroy_alloc destroy_alloc = nullptr;
  fn_open_res_nt open_res_nt = nullptr;
  kmt_handle_t h_adapter = 0;
  kmt_handle_t h_device = 0;
  bool inited = false;
  bool ready = false;
  std::mutex mu;

  bool ensure(Device *dev) {
    std::lock_guard<std::mutex> lk(mu);
    if (inited) return ready;
    inited = true;
    HMODULE gdi = GetModuleHandleA("gdi32.dll");
    if (!gdi) gdi = LoadLibraryA("gdi32.dll");
    if (!gdi) return false;
    open_luid = reinterpret_cast<fn_open_luid>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid"));
    create_dev = reinterpret_cast<fn_create_dev>(GetProcAddress(gdi, "D3DKMTCreateDevice"));
    create_sync2 = reinterpret_cast<fn_create_sync2>(GetProcAddress(gdi, "D3DKMTCreateSynchronizationObject2"));
    destroy_sync = reinterpret_cast<fn_destroy_sync>(GetProcAddress(gdi, "D3DKMTDestroySynchronizationObject"));
    escape = reinterpret_cast<fn_escape>(GetProcAddress(gdi, "D3DKMTEscape"));
    share = reinterpret_cast<fn_share>(GetProcAddress(gdi, "D3DKMTShareObjects"));
    query_nt = reinterpret_cast<fn_query_nt>(GetProcAddress(gdi, "D3DKMTQueryResourceInfoFromNtHandle"));
    open_sync_nt2 = reinterpret_cast<fn_open_sync_nt2>(GetProcAddress(gdi, "D3DKMTOpenSyncObjectFromNtHandle2"));
    open_name = reinterpret_cast<fn_open_name>(GetProcAddress(gdi, "D3DKMTOpenNtHandleFromName"));
    create_alloc = reinterpret_cast<fn_create_alloc>(GetProcAddress(gdi, "D3DKMTCreateAllocation2"));
    if (!create_alloc) create_alloc = reinterpret_cast<fn_create_alloc>(GetProcAddress(gdi, "D3DKMTCreateAllocation"));
    destroy_alloc = reinterpret_cast<fn_destroy_alloc>(GetProcAddress(gdi, "D3DKMTDestroyAllocation"));
    open_res_nt = reinterpret_cast<fn_open_res_nt>(GetProcAddress(gdi, "D3DKMTOpenResourceFromNtHandle"));
    if (!open_luid || !create_dev || !create_sync2 || !destroy_sync || !escape || !share || !query_nt ||
        !open_sync_nt2 || !open_name || !create_alloc || !destroy_alloc || !open_res_nt)
      return false;
    LUID luid = {};
    if (dev) {
#if defined(_MSC_VER)
      luid = dev->GetAdapterLuid();
#else
      dev->GetAdapterLuid(&luid);
#endif
    }
    kmt_open_adapter_from_luid oa = {};
    oa.AdapterLuid = luid;
    if (open_luid(&oa) != 0 || !oa.hAdapter) {
      oa = {};
      if (open_luid(&oa) != 0 || !oa.hAdapter) return false;
    }
    kmt_create_device cd = {};
    cd.hAdapter = oa.hAdapter;
    if (create_dev(&cd) != 0 || !cd.hDevice) return false;
    h_adapter = oa.hAdapter;
    h_device = cd.hDevice;
    ready = true;
    return true;
  }
};

KmtApi &kmt() {
  static auto *a = new KmtApi;
  return *a;
}

void build_session_obj_attr(const SECURITY_ATTRIBUTES *sa, LPCWSTR name, std::wstring &buf,
                            kmt_unicode_string &ustr, kmt_object_attributes &attr) {
  std::memset(&attr, 0, sizeof(attr));
  attr.Length = sizeof(attr);
  if (sa) {
    attr.SecurityDescriptor = sa->lpSecurityDescriptor;
    if (sa->bInheritHandle) attr.Attributes |= 0x00000002u;
  }
  if (name && *name) {
    DWORD sid = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sid);
    wchar_t pfx[64] = {};
    std::swprintf(pfx, 64, L"\\Sessions\\%lu\\BaseNamedObjects\\", (unsigned long)sid);
    buf = pfx;
    buf += name;
    ustr.Length = (USHORT)(buf.size() * sizeof(wchar_t));
    ustr.MaximumLength = (USHORT)((buf.size() + 1) * sizeof(wchar_t));
    ustr.Buffer = buf.data();
    attr.ObjectName = &ustr;
    attr.Attributes |= 0x00000040u;
  }
}

#endif

}

void shared_handle_destroy_sync(uint32_t d3dkmt_sync) {
#ifdef _WIN32
  if (!d3dkmt_sync) return;
  auto &k = kmt();
  if (k.ready && k.destroy_alloc) {
    kmt_destroy_alloc da = {k.h_device, d3dkmt_sync, nullptr, 0u};
    k.destroy_alloc(&da);
  }
#else
  (void)d3dkmt_sync;
#endif
}

void shared_handle_destroy_resource(uint32_t d3dkmt_res) {
#ifdef _WIN32
  if (!d3dkmt_res) return;
  auto &k = kmt();
  if (k.ready && k.destroy_alloc) {
    kmt_destroy_alloc da = {k.h_device, d3dkmt_res, nullptr, 0u};
    k.destroy_alloc(&da);
  }
#else
  (void)d3dkmt_res;
#endif
}

HRESULT shared_handle_create(Device *dev, ID3D12DeviceChild *pObject, const SECURITY_ATTRIBUTES *pAttributes,
                             DWORD Access, LPCWSTR Name, HANDLE *pHandle) {
  if (pHandle) *pHandle = nullptr;
  if (!dev || !pObject || !pHandle) return E_INVALIDARG;
#ifdef _WIN32
  if (Access != GENERIC_ALL) return E_INVALIDARG;
#else
  (void)pAttributes;
  (void)Access;
#endif

  ID3D12Fence *as_fence = nullptr;
  if (SUCCEEDED(pObject->QueryInterface(__uuidof(ID3D12Fence), (void **)&as_fence)) && as_fence) {
    auto *f = static_cast<Fence *>(as_fence);
    const D3D12_FENCE_FLAGS fl = f->GetCreationFlags();
    const bool ok = (fl & (D3D12_FENCE_FLAG_SHARED | D3D12_FENCE_FLAG_SHARED_CROSS_ADAPTER)) != 0;
    auto core = f->core();
    as_fence->Release();
    if (!ok || !core) return E_INVALIDARG;
    core->is_shared = true;
#ifdef _WIN32
    auto &k = kmt();
    if (k.ensure(dev)) {
      bool kmt_ok = true;
      kmt_handle_t sync_h = core->d3dkmt_sync;
      if (!sync_h) {
        d3dmtl_shared_event_export ex = {};
        ex.device = dev->handle();
        ex.event = core->event;
        if (backend_call(D3DMTL_CALL_EVENT_EXPORT_SHARED, &ex) != D3DMTL_OK) {
          kmt_ok = false;
        } else {
          d3dmtl_shared_fence_data sf = {};
          sf.magic = D3DMTL_SHARED_FENCE_MAGIC;
          std::memcpy(sf.mach_port_name, ex.name, sizeof(sf.mach_port_name));
          uint32_t res_drv[6] = {1u, 0u, 0u, 0u, 0u, 0u};
          uint8_t alloc_drv[32] = {};
          kmt_alloc_info2 ai = {};
          ai.pSystemMem = alloc_drv;
          kmt_create_alloc ca = {};
          ca.hDevice = k.h_device;
          ca.pPrivateRuntimeData = &sf;
          ca.PrivateRuntimeDataSize = (UINT)sizeof(sf);
          ca.pPrivateDriverData = res_drv;
          ca.PrivateDriverDataSize = 0u;
          ca.NumAllocations = 1u;
          ca.pAllocationInfo = &ai;
          ca.Flags = 0x00010063u;
          if (k.create_alloc(&ca) != 0 || !ca.hResource) {
            kmt_ok = false;
          } else {
            sync_h = ca.hResource;
            core->d3dkmt_sync = sync_h;
          }
        }
      }
      if (kmt_ok && sync_h) {
        std::wstring nbuf;
        kmt_unicode_string ustr = {};
        kmt_object_attributes attr = {};
        build_session_obj_attr(pAttributes, Name, nbuf, ustr, attr);
        HANDLE out_h = nullptr;
        ntstatus_t st = k.share(1u, &sync_h, &attr, Access, &out_h);
        if (st == (ntstatus_t)0xC0000035L) return DXGI_ERROR_NAME_ALREADY_EXISTS;
        if (st == 0 && out_h) {
          *pHandle = out_h;
          return S_OK;
        }
      }
    }
#endif
    std::lock_guard<std::mutex> g(fb_lock());
    std::wstring key;
    if (Name && *Name) {
      key = Name;
      if (fb_names().count(key)) return DXGI_ERROR_NAME_ALREADY_EXISTS;
    }
    uintptr_t tok = g_fb_next.fetch_add(4);
    FallbackSharedEntry entry;
    entry.fence_core = std::move(core);
    entry.fence_flags = fl;
    fb_map()[tok] = std::move(entry);
    if (!key.empty()) fb_names()[key] = tok;
    *pHandle = (HANDLE)tok;
    return S_OK;
  }

  FallbackSharedEntry entry = {};
  ID3D12Heap *as_heap = nullptr;
  ID3D12Resource *as_res = nullptr;
  if (SUCCEEDED(pObject->QueryInterface(__uuidof(ID3D12Heap), (void **)&as_heap)) && as_heap) {
    auto *h = static_cast<Heap *>(as_heap);
    const bool ok = (h->desc().Flags & D3D12_HEAP_FLAG_SHARED) != 0;
    as_heap->Release();
    if (!ok) return E_INVALIDARG;
    entry.object = pObject;
  } else if (SUCCEEDED(pObject->QueryInterface(__uuidof(ID3D12Resource), (void **)&as_res)) && as_res) {
    auto *r = static_cast<Resource *>(as_res);
    const bool ok = (r->heap_flags() & D3D12_HEAP_FLAG_SHARED) != 0 && r->is_committed();
    if (!ok) {
      as_res->Release();
      return E_INVALIDARG;
    }
#ifdef _WIN32
    if (!r->is_buffer() && !r->is_nv12() && !is_planar_shared_format(r->desc().Format)) {
      auto &k = kmt();
      if (k.ensure(dev)) {
        kmt_handle_t res_h = r->d3dkmt_res();
        if (!res_h) {
          d3dmtl_shared_texture_export ex = {};
          ex.device = dev->handle();
          ex.texture = r->handle();
          if (backend_call(D3DMTL_CALL_TEXTURE_EXPORT_SHARED, &ex) != D3DMTL_OK) {
            as_res->Release();
            return E_FAIL;
          }
          const D3D12_RESOURCE_DESC &rd = r->desc();
          dxmt_shared_tex_data priv = {};
          std::memcpy(priv.mach_port_name, ex.name, sizeof(priv.mach_port_name));
          UINT bind = 0;
          if (!(rd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) bind |= 0x8u;
          if (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) bind |= 0x20u;
          if (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) bind |= 0x40u;
          if (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) bind |= 0x80u;
          const UINT misc = 0x800u | 0x2u;
          if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
            priv.dimension = 2u;
            priv.d1d.Width = (UINT)rd.Width;
            priv.d1d.MipLevels = rd.MipLevels;
            priv.d1d.ArraySize = rd.DepthOrArraySize;
            priv.d1d.Format = rd.Format;
            priv.d1d.Usage = 0u;
            priv.d1d.BindFlags = bind;
            priv.d1d.CPUAccessFlags = 0u;
            priv.d1d.MiscFlags = misc;
          } else if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
            priv.dimension = 4u;
            priv.d3d.Width = (UINT)rd.Width;
            priv.d3d.Height = rd.Height;
            priv.d3d.Depth = rd.DepthOrArraySize;
            priv.d3d.MipLevels = rd.MipLevels;
            priv.d3d.Format = rd.Format;
            priv.d3d.Usage = 0u;
            priv.d3d.BindFlags = bind;
            priv.d3d.CPUAccessFlags = 0u;
            priv.d3d.MiscFlags = misc;
            priv.d3d.TextureLayout = 0u;
          } else {
            priv.dimension = 3u;
            priv.d2d.Width = (UINT)rd.Width;
            priv.d2d.Height = rd.Height;
            priv.d2d.MipLevels = rd.MipLevels;
            priv.d2d.ArraySize = rd.DepthOrArraySize;
            priv.d2d.Format = rd.Format;
            priv.d2d.SampleDesc = rd.SampleDesc;
            priv.d2d.Usage = 0u;
            priv.d2d.BindFlags = bind;
            priv.d2d.CPUAccessFlags = 0u;
            priv.d2d.MiscFlags = misc;
            priv.d2d.TextureLayout = 0u;
          }
          priv.keyed_mutex = 0u;

          uint32_t res_drv[6] = {1u, 0u, 0u, 0u, 0u, 0u};
          uint8_t alloc_drv[32] = {};
          kmt_alloc_info2 ai = {};
          ai.pSystemMem = alloc_drv;
          kmt_create_alloc ca = {};
          ca.hDevice = k.h_device;
          ca.pPrivateRuntimeData = &priv;
          ca.PrivateRuntimeDataSize = (UINT)sizeof(priv);
          ca.pPrivateDriverData = res_drv;
          ca.PrivateDriverDataSize = 0u;
          ca.NumAllocations = 1u;
          ca.pAllocationInfo = &ai;
          ca.Flags = 0x00010063u;
          if (k.create_alloc(&ca) != 0 || !ca.hResource) {
            as_res->Release();
            return E_FAIL;
          }
          res_h = ca.hResource;
          r->set_d3dkmt_res(res_h);
        }
        std::wstring nbuf;
        kmt_unicode_string ustr = {};
        kmt_object_attributes attr = {};
        build_session_obj_attr(pAttributes, Name, nbuf, ustr, attr);
        HANDLE out_h = nullptr;
        ntstatus_t st = k.share(1u, &res_h, &attr, Access, &out_h);
        as_res->Release();
        if (st == (ntstatus_t)0xC0000035L) return DXGI_ERROR_NAME_ALREADY_EXISTS;
        if (st != 0 || !out_h) return E_FAIL;
        *pHandle = out_h;
        return S_OK;
      }
    }
#endif
    as_res->Release();
    entry.object = pObject;
  } else {
    return E_INVALIDARG;
  }

  std::lock_guard<std::mutex> g(fb_lock());
  std::wstring key;
  if (Name && *Name) {
    key = Name;
    if (fb_names().count(key)) return DXGI_ERROR_NAME_ALREADY_EXISTS;
  }
  uintptr_t tok = g_fb_next.fetch_add(4);
  if (entry.object) entry.object->AddRef();
  fb_map()[tok] = std::move(entry);
  if (!key.empty()) fb_names()[key] = tok;
  *pHandle = (HANDLE)tok;
  return S_OK;
}

HRESULT shared_handle_open(Device *dev, HANDLE NTHandle, REFIID riid, void **ppvObj) {
  if (ppvObj) *ppvObj = nullptr;
  if (!dev || !NTHandle) return E_INVALIDARG;

#ifdef _WIN32
  auto &k = kmt();
  if (k.ensure(dev)) {
    uint8_t priv_buf[128] = {};
    kmt_query_res_info_nt q = {};
    q.hDevice = k.h_device;
    q.hNtHandle = NTHandle;
    q.pPrivateRuntimeData = priv_buf;
    q.PrivateRuntimeDataSize = (UINT)sizeof(dxmt_shared_tex_data);
    if (k.query_nt(&q) == 0) {
      if (q.PrivateRuntimeDataSize == sizeof(dxmt_shared_tex_data)) {
        uint8_t alloc_info_buf[128] = {};
        uint8_t dummy_drv = 0;
        kmt_open_res_nt orn = {};
        orn.hDevice = k.h_device;
        orn.hNtHandle = NTHandle;
        orn.NumAllocations = 1u;
        orn.pOpenAllocationInfo2 = alloc_info_buf;
        orn.PrivateRuntimeDataSize = (UINT)sizeof(dxmt_shared_tex_data);
        orn.pPrivateRuntimeData = priv_buf;
        orn.TotalPrivateDriverDataBufferSize = 0u;
        orn.pTotalPrivateDriverDataBuffer = &dummy_drv;
        if (k.open_res_nt(&orn) != 0) return E_INVALIDARG;
        if (orn.hResource) {
          kmt_destroy_alloc da = {k.h_device, orn.hResource, nullptr, 0u};
          k.destroy_alloc(&da);
        }
        if (orn.hSyncObject) {
          kmt_destroy_sync ds = {orn.hSyncObject};
          k.destroy_sync(&ds);
        }
        dxmt_shared_tex_data td = {};
        std::memcpy(&td, priv_buf, sizeof(td));
        D3D12_RESOURCE_DESC desc = {};
        desc.Alignment = 0;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        UINT bind = 0;
        if (td.dimension == 2u) {
          desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
          desc.Width = td.d1d.Width;
          desc.Height = 1u;
          desc.DepthOrArraySize = (UINT16)std::max<UINT>(1u, td.d1d.ArraySize);
          desc.MipLevels = (UINT16)std::max<UINT>(1u, td.d1d.MipLevels);
          desc.Format = td.d1d.Format;
          desc.SampleDesc = {1u, 0u};
          bind = td.d1d.BindFlags;
        } else if (td.dimension == 3u) {
          desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
          desc.Width = td.d2d.Width;
          desc.Height = td.d2d.Height;
          desc.DepthOrArraySize = (UINT16)std::max<UINT>(1u, td.d2d.ArraySize);
          desc.MipLevels = (UINT16)std::max<UINT>(1u, td.d2d.MipLevels);
          desc.Format = td.d2d.Format;
          desc.SampleDesc = td.d2d.SampleDesc.Count ? td.d2d.SampleDesc : DXGI_SAMPLE_DESC{1u, 0u};
          bind = td.d2d.BindFlags;
        } else if (td.dimension == 4u) {
          desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
          desc.Width = td.d3d.Width;
          desc.Height = td.d3d.Height;
          desc.DepthOrArraySize = (UINT16)std::max<UINT>(1u, td.d3d.Depth);
          desc.MipLevels = (UINT16)std::max<UINT>(1u, td.d3d.MipLevels);
          desc.Format = td.d3d.Format;
          desc.SampleDesc = {1u, 0u};
          bind = td.d3d.BindFlags;
        } else {
          return E_INVALIDARG;
        }
        if (is_planar_shared_format(desc.Format)) return E_INVALIDARG;
        if (bind & 0x20u) desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (bind & 0x40u) desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        if (bind & 0x80u) desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (!(bind & 0x8u) && (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
          desc.Flags |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;

        d3dmtl_shared_texture_open op = {};
        op.device = dev->handle();
        std::memcpy(op.name, td.mach_port_name, sizeof(td.mach_port_name));
        op.name[54] = '\0';
        if (backend_call(D3DMTL_CALL_TEXTURE_OPEN_SHARED, &op) != D3DMTL_OK || !op.texture)
          return E_INVALIDARG;
        if (!ppvObj) {
          d3dmtl_resource_destroy dr = {dev->handle(), op.texture};
          backend_call(D3DMTL_CALL_RESOURCE_DESTROY, &dr);
          return S_OK;
        }
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        auto *res = new Resource(dev, hp, D3D12_HEAP_FLAG_SHARED, desc);
        res->init_imported_texture(op.texture, op.resource_id, op.pixel_format, op.texture_type);
        HRESULT hr = res->QueryInterface(riid, ppvObj);
        res->Release();
        return hr;
      }
      if (q.PrivateRuntimeDataSize == sizeof(d3dmtl_shared_fence_data)) {
        uint8_t alloc_info_buf[128] = {};
        uint8_t dummy_drv = 0;
        kmt_open_res_nt orn = {};
        orn.hDevice = k.h_device;
        orn.hNtHandle = NTHandle;
        orn.NumAllocations = 1u;
        orn.pOpenAllocationInfo2 = alloc_info_buf;
        orn.PrivateRuntimeDataSize = (UINT)sizeof(d3dmtl_shared_fence_data);
        orn.pPrivateRuntimeData = priv_buf;
        orn.TotalPrivateDriverDataBufferSize = 0u;
        orn.pTotalPrivateDriverDataBuffer = &dummy_drv;
        if (k.open_res_nt(&orn) != 0) return E_INVALIDARG;
        if (orn.hResource) {
          kmt_destroy_alloc da = {k.h_device, orn.hResource, nullptr, 0u};
          k.destroy_alloc(&da);
        }
        if (orn.hSyncObject) {
          kmt_destroy_sync ds = {orn.hSyncObject};
          k.destroy_sync(&ds);
        }
        d3dmtl_shared_fence_data sf = {};
        std::memcpy(&sf, priv_buf, sizeof(sf));
        if (sf.magic != D3DMTL_SHARED_FENCE_MAGIC) return E_INVALIDARG;
        d3dmtl_shared_event_open op = {};
        op.device = dev->handle();
        std::memcpy(op.name, sf.mach_port_name, sizeof(sf.mach_port_name));
        op.name[54] = '\0';
        if (backend_call(D3DMTL_CALL_EVENT_OPEN_SHARED, &op) != D3DMTL_OK || !op.event)
          return E_INVALIDARG;
        if (!ppvObj) {
          d3dmtl_handle_arg da = {op.event};
          backend_call(D3DMTL_CALL_EVENT_DESTROY, &da);
          const bool ok_iid = riid == __uuidof(ID3D12Fence) || riid == __uuidof(ID3D12Fence1) ||
                              riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12DeviceChild) ||
                              riid == __uuidof(ID3D12Object) || riid == __uuidof(IUnknown);
          return ok_iid ? S_OK : E_NOINTERFACE;
        }
        auto core = std::make_shared<FenceCore>();
        core->event = op.event;
        core->is_shared = true;
        dev->register_fence_core(core);
        return create_object<Fence>(riid, ppvObj, dev, std::move(core), D3D12_FENCE_FLAG_SHARED);
      }
    }
  }
#endif

  FallbackSharedEntry entry = {};
  {
    std::lock_guard<std::mutex> g(fb_lock());
    auto it = fb_map().find((uintptr_t)NTHandle);
    if (it == fb_map().end()) return E_INVALIDARG;
    entry = it->second;
    if (entry.object) entry.object->AddRef();
  }
  if (entry.fence_core) {
    if (!ppvObj) return S_OK;
    return create_object<Fence>(riid, ppvObj, dev, entry.fence_core, entry.fence_flags);
  }
  if (!entry.object) return E_INVALIDARG;
  if (!ppvObj) {
    entry.object->Release();
    return S_OK;
  }
  HRESULT hr = entry.object->QueryInterface(riid, ppvObj);
  entry.object->Release();
  return hr;
}

HRESULT shared_handle_open_by_name(LPCWSTR Name, DWORD Access, HANDLE *pNTHandle) {
  if (pNTHandle) *pNTHandle = nullptr;
  if (!Name || !*Name || !pNTHandle) return E_INVALIDARG;
#ifdef _WIN32
  if (Access != GENERIC_ALL) return E_INVALIDARG;
  auto &k = kmt();
  if (k.ensure(nullptr)) {
    std::wstring nbuf;
    kmt_unicode_string ustr = {};
    kmt_object_attributes attr = {};
    build_session_obj_attr(nullptr, Name, nbuf, ustr, attr);
    kmt_open_nt_from_name on = {};
    on.dwDesiredAccess = Access;
    on.pObjAttrib = &attr;
    if (k.open_name(&on) == 0 && on.hNtHandle) {
      *pNTHandle = on.hNtHandle;
      return S_OK;
    }
  }
#else
  (void)Access;
#endif
  std::lock_guard<std::mutex> g(fb_lock());
  auto it = fb_names().find(std::wstring(Name));
  if (it == fb_names().end()) return DXGI_ERROR_NOT_FOUND;
  *pNTHandle = (HANDLE)it->second;
  return S_OK;
}

}
