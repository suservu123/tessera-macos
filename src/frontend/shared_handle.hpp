#pragma once

#include "frontend.hpp"

namespace d3d12mtl {

HRESULT shared_handle_create(Device *dev, ID3D12DeviceChild *pObject, const SECURITY_ATTRIBUTES *pAttributes,
                             DWORD Access, LPCWSTR Name, HANDLE *pHandle);
HRESULT shared_handle_open(Device *dev, HANDLE NTHandle, REFIID riid, void **ppvObj);
HRESULT shared_handle_open_by_name(LPCWSTR Name, DWORD Access, HANDLE *pNTHandle);
void shared_handle_destroy_sync(uint32_t d3dkmt_sync);
void shared_handle_destroy_resource(uint32_t d3dkmt_res);

}
