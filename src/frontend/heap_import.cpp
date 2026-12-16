#include "heap_import.hpp"

namespace d3d12mtl {

bool validate_imported_heap_placement(const Heap *h, UINT64 offset, const D3D12_RESOURCE_DESC &desc,
                                      D3D12_RESOURCE_ALLOCATION_INFO &ai) {
  if (!h || !h->imported_ptr()) return false;
  if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return false;
  if (desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) return false;
  const UINT64 heap_sz = h->desc().SizeInBytes;
  if ((offset & 4095ull) != 0 || offset > heap_sz || desc.Width > heap_sz - offset) return false;
  ai.SizeInBytes = desc.Width;
  ai.Alignment = 4096;
  return true;
}

static HRESULT create_imported_heap(Device *dev, void *ptr, UINT64 size, bool unmap_on_destroy, REFIID riid, void **ppv) {
  if (!ptr || size == 0 || ((uintptr_t)ptr & 4095ull) != 0) {
#ifdef _WIN32
    if (unmap_on_destroy && ptr) UnmapViewOfFile(ptr);
#endif
    return E_INVALIDARG;
  }
  D3D12_HEAP_DESC hd = {};
  hd.SizeInBytes = size;
  hd.Properties.Type = D3D12_HEAP_TYPE_CUSTOM;
  hd.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
  hd.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
  hd.Properties.CreationNodeMask = 1;
  hd.Properties.VisibleNodeMask = 1;
  hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS | D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER;
  auto *h = new Heap(dev, hd);
  h->set_imported(ptr, unmap_on_destroy);
  if (!ppv) {
    h->Release();
    return S_FALSE;
  }
  HRESULT hr = h->QueryInterface(riid, ppv);
  h->Release();
  return hr;
}

HRESULT STDMETHODCALLTYPE Device::OpenExistingHeapFromAddress(const void *pAddress, REFIID riid, void **ppvHeap) {
  if (ppvHeap) *ppvHeap = nullptr;
  if (!pAddress) return E_INVALIDARG;
  if (FAILED(GetDeviceRemovedReason())) return GetDeviceRemovedReason();
#ifdef _WIN32
  if (((uintptr_t)pAddress & 4095ull) != 0) return E_INVALIDARG;
  MEMORY_BASIC_INFORMATION mbi = {};
  if (!VirtualQuery(pAddress, &mbi, sizeof(mbi))) return E_INVALIDARG;
  if (mbi.State != MEM_COMMIT || mbi.RegionSize == 0) return E_INVALIDARG;
  if (mbi.AllocationBase != pAddress) return E_INVALIDARG;
  const UINT64 avail = (UINT64)mbi.RegionSize;
  if (avail == 0) return E_INVALIDARG;
  return create_imported_heap(this, const_cast<void *>(pAddress), avail, false, riid, ppvHeap);
#else
  return create_imported_heap(this, const_cast<void *>(pAddress), 65536, false, riid, ppvHeap);
#endif
}

HRESULT open_existing_heap_from_address_sized(Device *dev, const void *pAddress, SIZE_T size, REFIID riid,
                                              void **ppvHeap) {
  if (ppvHeap) *ppvHeap = nullptr;
  if (!dev || !pAddress || size == 0) return E_INVALIDARG;
  if (FAILED(dev->GetDeviceRemovedReason())) return dev->GetDeviceRemovedReason();
  if (((uintptr_t)pAddress & 4095ull) != 0 || (size & 4095ull) != 0) return E_INVALIDARG;
#ifdef _WIN32
  MEMORY_BASIC_INFORMATION mbi = {};
  if (!VirtualQuery(pAddress, &mbi, sizeof(mbi))) return E_INVALIDARG;
  if (mbi.State != MEM_COMMIT || mbi.RegionSize == 0) return E_INVALIDARG;
  const UINT64 avail = (UINT64)mbi.RegionSize - ((uintptr_t)pAddress - (uintptr_t)mbi.BaseAddress);
  if (size > avail) return E_INVALIDARG;
#endif
  return create_imported_heap(dev, const_cast<void *>(pAddress), static_cast<UINT64>(size), false, riid, ppvHeap);
}

HRESULT STDMETHODCALLTYPE Device::OpenExistingHeapFromFileMapping(HANDLE hFileMapping, REFIID riid, void **ppvHeap) {
  if (ppvHeap) *ppvHeap = nullptr;
  if (!hFileMapping || hFileMapping == (HANDLE)(intptr_t)-1) return E_INVALIDARG;
  if (FAILED(GetDeviceRemovedReason())) return GetDeviceRemovedReason();
#ifdef _WIN32
  void *view = MapViewOfFile(hFileMapping, FILE_MAP_ALL_ACCESS, 0, 0, 0);
  if (!view) view = MapViewOfFile(hFileMapping, FILE_MAP_READ, 0, 0, 0);
  if (!view) return E_INVALIDARG;
  MEMORY_BASIC_INFORMATION mbi = {};
  if (!VirtualQuery(view, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || mbi.RegionSize == 0) {
    UnmapViewOfFile(view);
    return E_INVALIDARG;
  }
  return create_imported_heap(this, view, (UINT64)mbi.RegionSize, true, riid, ppvHeap);
#else
  return E_NOTIMPL;
#endif
}

}
