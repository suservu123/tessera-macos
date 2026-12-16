#include "d3d11_fence.hpp"
#include "d3d11_device_child.hpp"
#include "d3d11_resource.hpp"
#include "util_win32_compat.h"
#include "../../common/metal_interop.h"

#include <cstring>

#ifndef DXGI_ERROR_NAME_ALREADY_EXISTS
#define DXGI_ERROR_NAME_ALREADY_EXISTS ((HRESULT)0x887A002CL)
#endif

namespace dxmt {

namespace {

struct kmt_alloc_info2_local {
  D3DKMT_HANDLE hAllocation;
  const void *pSystemMem;
  void *pPrivateDriverData;
  UINT PrivateDriverDataSize;
  UINT VidPnSourceId;
  UINT Flags;
  UINT64 GpuVirtualAddress;
  UINT_PTR Priority;
  void *Reserved[5];
};

struct kmt_create_alloc_local {
  D3DKMT_HANDLE hDevice;
  D3DKMT_HANDLE hResource;
  D3DKMT_HANDLE hGlobalShare;
  const void *pPrivateRuntimeData;
  UINT PrivateRuntimeDataSize;
  const void *pPrivateDriverData;
  UINT PrivateDriverDataSize;
  UINT NumAllocations;
  kmt_alloc_info2_local *pAllocationInfo;
  UINT Flags;
  HANDLE hPrivateRuntimeResourceHandle;
};

struct kmt_destroy_alloc_local {
  D3DKMT_HANDLE hDevice;
  D3DKMT_HANDLE hResource;
  const D3DKMT_HANDLE *phAllocationList;
  UINT AllocationCount;
};

using fn_create_alloc_t = NTSTATUS(WINAPI *)(kmt_create_alloc_local *);
using fn_destroy_alloc_t = NTSTATUS(WINAPI *)(const kmt_destroy_alloc_local *);

fn_create_alloc_t get_kmt_create_alloc() {
  static fn_create_alloc_t fn = [] {
    HMODULE g = GetModuleHandleA("gdi32.dll");
    if (!g) g = LoadLibraryA("gdi32.dll");
    if (!g) return (fn_create_alloc_t)nullptr;
    auto f = reinterpret_cast<fn_create_alloc_t>(GetProcAddress(g, "D3DKMTCreateAllocation2"));
    if (!f) f = reinterpret_cast<fn_create_alloc_t>(GetProcAddress(g, "D3DKMTCreateAllocation"));
    return f;
  }();
  return fn;
}

fn_destroy_alloc_t get_kmt_destroy_alloc() {
  static fn_destroy_alloc_t fn = [] {
    HMODULE g = GetModuleHandleA("gdi32.dll");
    if (!g) g = LoadLibraryA("gdi32.dll");
    if (!g) return (fn_destroy_alloc_t)nullptr;
    return reinterpret_cast<fn_destroy_alloc_t>(GetProcAddress(g, "D3DKMTDestroyAllocation"));
  }();
  return fn;
}

}

class MTLD3D11FenceImpl : public MTLD3D11DeviceChild<MTLD3D11Fence> {
public:
  MTLD3D11FenceImpl(MTLD3D11Device *pDevice, WMT::Reference<WMT::SharedEvent> ev, D3DKMT_HANDLE res_handle)
      : MTLD3D11DeviceChild<MTLD3D11Fence>(pDevice) {
    this->event = std::move(ev);
    local_kmt = res_handle;
  }

  ~MTLD3D11FenceImpl() {
    if (local_kmt) {
      if (auto fn = get_kmt_destroy_alloc()) {
        kmt_destroy_alloc_local da = {m_parent->GetLocalD3DKMT(), local_kmt, nullptr, 0u};
        fn(&da);
      }
      local_kmt = 0;
    }
  }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) final {
    if (ppvObject == nullptr) return E_POINTER;
    *ppvObject = nullptr;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11DeviceChild) || riid == __uuidof(ID3D11Fence)) {
      *ppvObject = ref(this);
      return S_OK;
    }
    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE CreateSharedHandle(const SECURITY_ATTRIBUTES *pAttributes, DWORD Access,
                                               const WCHAR *Name, HANDLE *pHandle) final {
    if (!pHandle) return DXGI_ERROR_INVALID_CALL;
    *pHandle = nullptr;
    if (!local_kmt) return E_INVALIDARG;
    if (Access != GENERIC_ALL) return DXGI_ERROR_INVALID_CALL;

    OBJECT_ATTRIBUTES attr = {};
    attr.Length = sizeof(attr);
    if (pAttributes) {
      attr.SecurityDescriptor = pAttributes->lpSecurityDescriptor;
      if (pAttributes->bInheritHandle) attr.Attributes |= 0x00000002u;
    }
    WCHAR buffer[MAX_PATH + 64];
    UNICODE_STRING name_str = {};
    if (Name && *Name) {
      size_t orig_len = wcslen(Name);
      if (orig_len >= MAX_PATH) return DXGI_ERROR_INVALID_CALL;
      const WCHAR *leaf = Name;
      bool global_ns = false;
      if (orig_len >= 6 && _wcsnicmp(Name, L"Local\\", 6) == 0) {
        leaf = Name + 6;
      } else if (orig_len >= 7 && _wcsnicmp(Name, L"Global\\", 7) == 0) {
        leaf = Name + 7;
        global_ns = true;
      }
      size_t leaf_len = wcslen(leaf);
      int len = 0;
      if (global_ns) {
        len = swprintf(buffer, ARRAYSIZE(buffer), L"\\BaseNamedObjects\\");
      } else {
        DWORD session = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &session);
        len = swprintf(buffer, ARRAYSIZE(buffer), L"\\Sessions\\%lu\\BaseNamedObjects\\", (unsigned long)session);
      }
      if (len < 0 || (size_t)len + leaf_len + 1 >= ARRAYSIZE(buffer)) return DXGI_ERROR_INVALID_CALL;
      memcpy(buffer + len, leaf, (leaf_len + 1) * sizeof(WCHAR));
      name_str.Length = (USHORT)((len + leaf_len) * sizeof(WCHAR));
      name_str.MaximumLength = (USHORT)((len + leaf_len + 1) * sizeof(WCHAR));
      name_str.Buffer = buffer;
      attr.ObjectName = &name_str;
      attr.Attributes |= OBJ_CASE_INSENSITIVE;
    }

    NTSTATUS st = D3DKMTShareObjects(1, &local_kmt, &attr, Access, pHandle);
    if (st == (NTSTATUS)0xC0000035L) return DXGI_ERROR_NAME_ALREADY_EXISTS;
    if (st != 0 || !*pHandle) return E_FAIL;
    return S_OK;
  }

  UINT64 STDMETHODCALLTYPE GetCompletedValue() final {
    return event.signaledValue();
  }

  HRESULT STDMETHODCALLTYPE SetEventOnCompletion(UINT64 Value, HANDLE Event) final {
    auto shared_event_listener = this->m_parent->GetDXMTDevice().queue().GetSharedEventListener();
    if (!Event) {
      if (event.signaledValue() >= Value) return S_OK;
      HANDLE tmp = CreateEventA(nullptr, FALSE, FALSE, nullptr);
      if (!tmp) return E_FAIL;
      MTLSharedEvent_setWin32EventAtValue(event.handle, shared_event_listener, tmp, Value);
      WaitForSingleObject(tmp, INFINITE);
      CloseHandle(tmp);
      return S_OK;
    }
    MTLSharedEvent_setWin32EventAtValue(event.handle, shared_event_listener, Event, Value);
    return S_OK;
  }
};

HRESULT CreateFence(MTLD3D11Device *pDevice, UINT64 InitialValue, D3D11_FENCE_FLAG Flags, REFIID riid, void **ppFence) {
  InitReturnPtr(ppFence);
  const bool shared = (Flags & (D3D11_FENCE_FLAG_SHARED | D3D11_FENCE_FLAG_SHARED_CROSS_ADAPTER)) != 0;
  auto ev = pDevice->GetMTLDevice().newSharedEvent();
  ev.signalValue(InitialValue);
  D3DKMT_HANDLE local_kmt = 0;
  if (shared) {
    auto create_alloc = get_kmt_create_alloc();
    if (!create_alloc || !pDevice->GetLocalD3DKMT()) return E_FAIL;
    mach_port_t mach_port = ev.createMachPort();
    if (!mach_port) return E_FAIL;
    d3dmtl_shared_fence_data sf = {};
    sf.magic = D3DMTL_SHARED_FENCE_MAGIC;
    MakeUniqueSharedName(sf.mach_port_name);
    if (!WMTBootstrapRegister(sf.mach_port_name, mach_port)) return E_FAIL;
    uint32_t res_drv[6] = {1u, 0u, 0u, 0u, 0u, 0u};
    uint8_t alloc_drv[32] = {};
    kmt_alloc_info2_local ai = {};
    ai.pSystemMem = alloc_drv;
    kmt_create_alloc_local ca = {};
    ca.hDevice = pDevice->GetLocalD3DKMT();
    ca.pPrivateRuntimeData = &sf;
    ca.PrivateRuntimeDataSize = (UINT)sizeof(sf);
    ca.pPrivateDriverData = res_drv;
    ca.PrivateDriverDataSize = 0u;
    ca.NumAllocations = 1u;
    ca.pAllocationInfo = &ai;
    ca.Flags = 0x00010063u;
    if (create_alloc(&ca) != 0 || !ca.hResource) return E_FAIL;
    local_kmt = ca.hResource;
  }
  auto fence = Com(new MTLD3D11FenceImpl(pDevice, std::move(ev), local_kmt));
  return fence->QueryInterface(riid, ppFence);
}

HRESULT OpenSharedFence(MTLD3D11Device *pDevice, HANDLE hResource, REFIID riid, void **ppFence) {
  InitReturnPtr(ppFence);
  if (!hResource || (reinterpret_cast<uintptr_t>(hResource) & 0xc0000000)) return E_INVALIDARG;

  D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE query = {};
  query.hDevice = pDevice->GetLocalD3DKMT();
  query.hNtHandle = hResource;
  if (D3DKMTQueryResourceInfoFromNtHandle(&query) != 0) return E_INVALIDARG;
  if (query.PrivateRuntimeDataSize != sizeof(d3dmtl_shared_fence_data)) return E_INVALIDARG;

  d3dmtl_shared_fence_data sf = {};
  D3DDDI_OPENALLOCATIONINFO2 alloc_info = {};
  uint8_t dummy_drv = 0;
  D3DKMT_OPENRESOURCEFROMNTHANDLE open = {};
  open.hDevice = pDevice->GetLocalD3DKMT();
  open.hNtHandle = hResource;
  open.NumAllocations = 1u;
  open.pOpenAllocationInfo2 = &alloc_info;
  open.PrivateRuntimeDataSize = (UINT)sizeof(sf);
  open.pPrivateRuntimeData = &sf;
  open.TotalPrivateDriverDataBufferSize = 0u;
  open.pTotalPrivateDriverDataBuffer = &dummy_drv;
  if (D3DKMTOpenResourceFromNtHandle(&open) != 0) return E_INVALIDARG;
  if (open.hSyncObject) {
    D3DKMT_DESTROYSYNCHRONIZATIONOBJECT ds = {open.hSyncObject};
    D3DKMTDestroySynchronizationObject(&ds);
  }
  auto cleanup_kmt = [&] {
    if (open.hResource) {
      if (auto fn = get_kmt_destroy_alloc()) {
        kmt_destroy_alloc_local da = {pDevice->GetLocalD3DKMT(), open.hResource, nullptr, 0u};
        fn(&da);
      }
      open.hResource = 0;
    }
  };
  if (sf.magic != D3DMTL_SHARED_FENCE_MAGIC) {
    cleanup_kmt();
    return E_INVALIDARG;
  }
  if (!ppFence) {
    cleanup_kmt();
    return S_FALSE;
  }

  mach_port_t mach_port = 0;
  if (!WMTBootstrapLookUp(sf.mach_port_name, &mach_port) || !mach_port) {
    cleanup_kmt();
    return E_INVALIDARG;
  }
  auto ev = pDevice->GetMTLDevice().newSharedEventWithMachPort(mach_port);
  if (!ev) {
    cleanup_kmt();
    return E_FAIL;
  }
  auto fence = Com(new MTLD3D11FenceImpl(pDevice, std::move(ev), open.hResource));
  return fence->QueryInterface(riid, ppFence);
}

HRESULT CreateFenceFromSharedEvent(MTLD3D11Device *pDevice, WMT::Reference<WMT::SharedEvent> ev,
                                   ID3D11Fence **ppFence) {
  if (!pDevice || !ev || !ppFence) return E_INVALIDARG;
  *ppFence = nullptr;
  auto fence = Com(new MTLD3D11FenceImpl(pDevice, std::move(ev), 0));
  return fence->QueryInterface(IID_PPV_ARGS(ppFence));
}

}
