#pragma once

#include <atomic>
#include <cstdint>

#ifdef _WIN32
#include <unknwn.h>
#else
#include <wsl/winadapter.h>
#endif

namespace d3d12mtl {

struct SwapChainRefGroup {
  IUnknown *owner = nullptr;
  std::atomic<uint32_t> held_buffers{0};

  void on_buffer_acquired() {
    if (held_buffers.fetch_add(1, std::memory_order_acq_rel) == 0 && owner) owner->AddRef();
  }
  void on_buffer_released() {
    if (held_buffers.fetch_sub(1, std::memory_order_acq_rel) == 1 && owner) owner->Release();
  }
  bool has_held() const { return held_buffers.load(std::memory_order_acquire) != 0; }
};

struct SwapChainBufferHook {
  SwapChainRefGroup *group = nullptr;
  std::atomic<ULONG> ext_refs{0};

  ULONG add_ref() {
    ULONG prev = ext_refs.fetch_add(1, std::memory_order_acq_rel);
    if (prev == 0 && group) group->on_buffer_acquired();
    return prev + 1;
  }
  ULONG release() {
    SwapChainRefGroup *g = group;
    ULONG prev = ext_refs.fetch_sub(1, std::memory_order_acq_rel);
    ULONG r = prev - 1;
    if (r == 0 && g) g->on_buffer_released();
    return r;
  }
};

}
