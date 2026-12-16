#include "d3d11_context.hpp"
#include "d3d11_context_state.hpp"
#include "d3d11_device.hpp"
#include "d3d11_multithread.hpp"
#include "d3d11_query.hpp"
#include "d3d11_resource.hpp"
#include "dxmt_buffer.hpp"
#include "dxmt_command_queue.hpp"
#include "dxmt_dynamic.hpp"
#include "dxmt_staging.hpp"
#include "config/config.hpp"
#include <ranges>
#include <unordered_map>
#include <vector>

#define InitializeImmediateContext InitializeImmediateContext_orig
#define private protected
#include "d3d11_context_imm.cpp"
#undef private
#undef InitializeImmediateContext

namespace dxmt {

class MTLD3D11ImmediateContextExt final : public MTLD3D11ImmediateContext {
public:
  MTLD3D11ImmediateContextExt(MTLD3D11Device *pDevice, CommandQueue &q)
      : MTLD3D11ImmediateContext(pDevice, q) {}

  HRESULT STDMETHODCALLTYPE Map(ID3D11Resource *pResource, UINT Subresource, D3D11_MAP MapType, UINT MapFlags,
                                D3D11_MAPPED_SUBRESOURCE *pMappedResource) override {
    if (pResource && Subresource == 0) {
      D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
      pResource->GetType(&dim);
      if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        D3D11_BUFFER_DESC desc = {};
        static_cast<ID3D11Buffer *>(pResource)->GetDesc(&desc);
        if (desc.Usage == D3D11_USAGE_DEFAULT && desc.CPUAccessFlags != 0) {
          std::lock_guard<d3d11_device_mutex> lock(mutex);
          const bool want_read = (MapType == D3D11_MAP_READ || MapType == D3D11_MAP_READ_WRITE);
          const bool want_write = (MapType == D3D11_MAP_WRITE || MapType == D3D11_MAP_READ_WRITE);
          if (!want_read && !want_write) return E_INVALIDARG;
          if (want_read && !(desc.CPUAccessFlags & D3D11_CPU_ACCESS_READ)) return E_INVALIDARG;
          if (want_write && !(desc.CPUAccessFlags & D3D11_CPU_ACCESS_WRITE)) return E_INVALIDARG;
          auto common = GetResourceCommon(pResource);
          Rc<Buffer> buf = common ? common->buffer() : Rc<Buffer>();
          if (!buf || !buf->current() || !buf->current()->mappedMemory(0)) return E_INVALIDARG;
          const uint64_t cur_seq = cmd_queue.CurrentSeqId();
          const uint64_t coh_seq = cmd_queue.CoherentSeqId();
          if (coh_seq < cur_seq) {
            if ((MapFlags & D3D11_MAP_FLAG_DO_NOT_WAIT) && !ignore_map_flag_no_wait_)
              return DXGI_ERROR_WAS_STILL_DRAWING;
            Flush();
            cmd_queue.WaitCPUFence(cmd_queue.CurrentSeqId() > 0 ? cmd_queue.CurrentSeqId() - 1 : 0);
          }
          if (pMappedResource) {
            pMappedResource->pData = buf->current()->mappedMemory(0);
            pMappedResource->RowPitch = desc.ByteWidth;
            pMappedResource->DepthPitch = desc.ByteWidth;
          }
          return S_OK;
        }
      }
    }
    return MTLD3D11ImmediateContext::Map(pResource, Subresource, MapType, MapFlags, pMappedResource);
  }

  HRESULT STDMETHODCALLTYPE GetData(ID3D11Asynchronous *pAsync, void *pData, UINT DataSize,
                                    UINT GetDataFlags) override {
    UINT eff_flags = GetDataFlags;
    const uint64_t cur_seq = cmd_queue.CurrentSeqId();
    if (!(GetDataFlags & D3D11_ASYNC_GETDATA_DONOTFLUSH) && last_getdata_flush_seq_ == cur_seq) {
      eff_flags |= D3D11_ASYNC_GETDATA_DONOTFLUSH;
    }
    HRESULT hr = MTLD3D11ImmediateContext::GetData(pAsync, pData, DataSize, eff_flags);
    if (hr == S_FALSE && !(eff_flags & D3D11_ASYNC_GETDATA_DONOTFLUSH)) {
      last_getdata_flush_seq_ = cmd_queue.CurrentSeqId();
    } else if (hr == S_OK) {
      last_getdata_flush_seq_ = ~0ull;
    }
    return hr;
  }

private:
  uint64_t last_getdata_flush_seq_ = ~0ull;
};

std::unique_ptr<MTLD3D11DeviceContextBase> InitializeImmediateContext(MTLD3D11Device *pDevice,
                                                                      CommandQueue &cmd_queue) {
  return std::make_unique<MTLD3D11ImmediateContextExt>(pDevice, cmd_queue);
}

}
