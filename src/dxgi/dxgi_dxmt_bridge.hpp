#pragma once
#include "dxgi_common.hpp"

namespace d3d12mtl {

HMODULE d3d12_module();
template <class F> F d3d12_proc(const char *name) {
  HMODULE m = d3d12_module();
  return m ? reinterpret_cast<F>(reinterpret_cast<void *>(GetProcAddress(m, name))) : nullptr;
}

HMODULE dxmt_dxgi_module();
HRESULT dxmt_create_factory(UINT flags, REFIID riid, void **out);
uint32_t edr_headroom_x100();
BOOL CALLBACK collect_monitor(HMONITOR m, HDC, LPRECT, LPARAM out);
IDXGIOutput *create_dxgi_output(HMONITOR monitor, IDXGIAdapter *parent);
void dxgi_output_set_fullscreen_owner(HMONITOR monitor, bool owned);

}
