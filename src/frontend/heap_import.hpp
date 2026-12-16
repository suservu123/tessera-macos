#pragma once

#include "frontend.hpp"

namespace d3d12mtl {

bool validate_imported_heap_placement(const Heap *h, UINT64 offset, const D3D12_RESOURCE_DESC &desc,
                                      D3D12_RESOURCE_ALLOCATION_INFO &ai);
HRESULT open_existing_heap_from_address_sized(Device *dev, const void *pAddress, SIZE_T size, REFIID riid,
                                              void **ppvHeap);

}
