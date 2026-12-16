#pragma once
#include <windows.h>
#include <cstdint>
#include <string>

namespace d3d12mtl {

struct DxgiAdapterIdentity {
  UINT vendor_id = 0x106bu;
  UINT device_id = 0u;
  UINT subsys_id = 0u;
  UINT revision = 0u;
  uint64_t max_device_memory_mb = 0;
  std::string custom_desc;
};

DxgiAdapterIdentity query_dxgi_adapter_identity(const char *default_name);

}
