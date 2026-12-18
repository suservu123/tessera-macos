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

  void BackoffQuerySpin(uint64_t cur_seq) {
    if (last_event_poll_seq_ != cur_seq) {
      last_event_poll_seq_ = cur_seq;
      event_poll_count_ = 0;
    }
    const uint32_t polls = ++event_poll_count_;
    if (polls >= 4u) {
      using NtDelayExecutionFn = LONG(NTAPI *)(BOOLEAN, PLARGE_INTEGER);
      static const NtDelayExecutionFn nt_delay = []() -> NtDelayExecutionFn {
        HMODULE ntdll = GetModuleHandleA("ntdll.dll");
        return ntdll ? (NtDelayExecutionFn)GetProcAddress(ntdll, "NtDelayExecution") : nullptr;
      }();
      if (nt_delay) {
        LARGE_INTEGER li;
        li.QuadPart = -2500;
        nt_delay(FALSE, &li);
      } else {
        Sleep(1);
      }
    }
  }

  HRESULT STDMETHODCALLTYPE GetData(ID3D11Asynchronous *pAsync, void *pData, UINT DataSize,
                                    UINT GetDataFlags) override {
    if (pAsync && (!DataSize || pData)) {
      ID3D11Query *q = nullptr;
      if (SUCCEEDED(pAsync->QueryInterface(__uuidof(ID3D11Query), reinterpret_cast<void **>(&q))) && q) {
        D3D11_QUERY_DESC desc = {};
        q->GetDesc(&desc);
        q->Release();
        if (desc.Query == D3D11_QUERY_EVENT || desc.Query == D3D11_QUERY_TIMESTAMP_DISJOINT) {
          if (DataSize && DataSize != pAsync->GetDataSize())
            return E_INVALIDARG;
          const EventState st =
              static_cast<MTLD3D11EventQuery *>(pAsync)->CheckEventState(cmd_queue.SignaledEventSeqId());
          if (st == EventState::Invalid)
            return DXGI_ERROR_INVALID_CALL;
          if (desc.Query == D3D11_QUERY_EVENT) {
            if (pData)
              *static_cast<BOOL *>(pData) = (st == EventState::Signaled) ? TRUE : FALSE;
          } else {
            if (pData)
              *static_cast<D3D11_QUERY_DATA_TIMESTAMP_DISJOINT *>(pData) = {1'000'000'000, FALSE};
          }
          if (st == EventState::Signaled) {
            last_getdata_flush_seq_ = ~0ull;
            event_poll_count_ = 0;
            return S_OK;
          }
          const uint64_t cur_seq = cmd_queue.CurrentSeqId();
          if ((!(GetDataFlags & D3D11_ASYNC_GETDATA_DONOTFLUSH) || st == EventState::Stall) &&
              last_getdata_flush_seq_ != cur_seq) {
            cmd_queue.CurrentFrameStatistics().event_stall++;
            Flush();
            last_getdata_flush_seq_ = cmd_queue.CurrentSeqId();
            last_event_poll_seq_ = last_getdata_flush_seq_;
            event_poll_count_ = 0;
            return S_FALSE;
          }
          if (last_getdata_flush_seq_ == cur_seq || st == EventState::Stall) {
            BackoffQuerySpin(cur_seq);
          }
          return S_FALSE;
        }
      }
    }
    UINT eff_flags = GetDataFlags;
    const uint64_t cur_seq = cmd_queue.CurrentSeqId();
    if (!(GetDataFlags & D3D11_ASYNC_GETDATA_DONOTFLUSH) && last_getdata_flush_seq_ == cur_seq) {
      eff_flags |= D3D11_ASYNC_GETDATA_DONOTFLUSH;
    }
    HRESULT hr = MTLD3D11ImmediateContext::GetData(pAsync, pData, DataSize, eff_flags);
    if (hr == S_FALSE) {
      if (!(eff_flags & D3D11_ASYNC_GETDATA_DONOTFLUSH)) {
        last_getdata_flush_seq_ = cmd_queue.CurrentSeqId();
        last_event_poll_seq_ = last_getdata_flush_seq_;
        event_poll_count_ = 0;
      } else if (last_getdata_flush_seq_ == cur_seq) {
        BackoffQuerySpin(cur_seq);
      }
    } else if (hr == S_OK) {
      last_getdata_flush_seq_ = ~0ull;
      event_poll_count_ = 0;
    }
    return hr;
  }

private:
  uint64_t last_getdata_flush_seq_ = ~0ull;
  uint64_t last_event_poll_seq_ = ~0ull;
  uint32_t event_poll_count_ = 0;
};

std::unique_ptr<MTLD3D11DeviceContextBase> InitializeImmediateContext(MTLD3D11Device *pDevice,
                                                                      CommandQueue &cmd_queue) {
  return std::make_unique<MTLD3D11ImmediateContextExt>(pDevice, cmd_queue);
}

}
