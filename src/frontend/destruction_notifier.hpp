#pragma once
#include <directx/d3dcommon.h>
#include <directx/d3d12.h>
#include <dxguids/dxguids.h>
#include <mutex>
#include <vector>

#ifndef __CRT_UUID_DECL
#define D3D12MTL_HAS_NO_CRT_UUID 1
#endif

#if defined(__CRT_UUID_DECL)
__CRT_UUID_DECL(ID3DDestructionNotifier, 0xa06eb39a, 0x50da, 0x425b, 0x8c, 0x31, 0x4e, 0xec, 0xd6, 0xc2, 0x70, 0xf3)
#endif

namespace d3d12mtl {

inline constexpr GUID kIidDestructionNotifier = {
    0xa06eb39a, 0x50da, 0x425b, {0x8c, 0x31, 0x4e, 0xec, 0xd6, 0xc2, 0x70, 0xf3}};

class DestructionNotifierState {
public:
  HRESULT register_cb(PFN_DESTRUCTION_CALLBACK fn, void *data, UINT *out_id) {
    if (!fn) return DXGI_ERROR_INVALID_CALL;
    std::lock_guard<std::mutex> g(lock_);
    const UINT id = ++next_id_;
    entries_.push_back({id, fn, data});
    if (out_id) *out_id = id;
    return S_OK;
  }
  HRESULT unregister_cb(UINT id) {
    if (!id) return DXGI_ERROR_NOT_FOUND;
    std::lock_guard<std::mutex> g(lock_);
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
      if (it->id == id) {
        entries_.erase(it);
        return S_OK;
      }
    }
    return DXGI_ERROR_NOT_FOUND;
  }
  void fire_all() {
    for (;;) {
      Entry cur = {};
      {
        std::lock_guard<std::mutex> g(lock_);
        if (entries_.empty()) break;
        cur = entries_.back();
        entries_.pop_back();
      }
      if (cur.fn) cur.fn(cur.data);
    }
  }

private:
  struct Entry {
    UINT id;
    PFN_DESTRUCTION_CALLBACK fn;
    void *data;
  };
  std::mutex lock_;
  UINT next_id_ = 0;
  std::vector<Entry> entries_;
};

template <class Owner> class DestructionNotifierTearoff final : public ID3DDestructionNotifier {
public:
  explicit DestructionNotifierTearoff(Owner *owner) : owner_(owner) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
    return owner_->QueryInterface(riid, ppv);
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return owner_->AddRef(); }
  ULONG STDMETHODCALLTYPE Release() override { return owner_->Release(); }
  HRESULT STDMETHODCALLTYPE RegisterDestructionCallback(PFN_DESTRUCTION_CALLBACK fn, void *data, UINT *id) override {
    return owner_->destruction_state().register_cb(fn, data, id);
  }
  HRESULT STDMETHODCALLTYPE UnregisterDestructionCallback(UINT id) override {
    return owner_->destruction_state().unregister_cb(id);
  }

private:
  Owner *owner_;
};

}
