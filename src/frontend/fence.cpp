#include "frontend.hpp"
#include "shared_handle.hpp"

#include <algorithm>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace d3d12mtl {

#ifdef _WIN32
static void note_fence_wait(UINT64 asked);

void FenceCore::drain_reached(UINT64 done) {
  std::lock_guard<std::mutex> g(wait_lock);
  while (!waits.empty() && waits.begin()->first <= done) {
    SetEvent(waits.begin()->second.first);
    CloseHandle(waits.begin()->second.first);
    note_fence_wait(waits.begin()->second.second);
    waits.erase(waits.begin());
  }
}

void FenceCore::shutdown_waiters() {
  if (waiter.joinable()) {
    {
      std::lock_guard<std::mutex> g(wait_lock);
      stop = true;
    }
    wait_cv.notify_all();
    waiter.join();
  }
  std::lock_guard<std::mutex> g(wait_lock);
  for (auto &w : waits) {
    if (!is_shared) SetEvent(w.second.first);
    CloseHandle(w.second.first);
  }
  waits.clear();
}
#endif

FenceCore::~FenceCore() {
#ifdef _WIN32
  shutdown_waiters();
#endif
  if (d3dkmt_sync) {
    shared_handle_destroy_sync(d3dkmt_sync);
    d3dkmt_sync = 0;
  }
  if (event) {
    d3dmtl_handle_arg a = {event};
    backend_call(D3DMTL_CALL_EVENT_DESTROY, &a);
  }
}

Fence::Fence(Device *device, std::shared_ptr<FenceCore> core, D3D12_FENCE_FLAGS flags)
    : ComObject(device), flags_(flags), core_(std::move(core)) {
  if (core_) {
#ifdef _WIN32
    {
      std::lock_guard<std::mutex> g(core_->wait_lock);
      core_->stop = false;
    }
#endif
    core_->public_wrappers.fetch_add(1, std::memory_order_acq_rel);
  }
}

HRESULT Fence::init() {
  if (core_) return S_OK;
  if (FAILED(device()->GetDeviceRemovedReason())) return device()->GetDeviceRemovedReason();
  d3dmtl_event_create a = {device()->handle(), initial_, 0};
  if (backend_call(D3DMTL_CALL_EVENT_CREATE, &a) != D3DMTL_OK) return E_FAIL;
  core_ = std::make_shared<FenceCore>();
  core_->event = a.event;
  core_->public_wrappers.store(1, std::memory_order_release);
  device()->register_fence_core(core_);
  return S_OK;
}

Fence::~Fence() {
  if (core_ && core_->public_wrappers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    uint64_t final_val = 0;
    if (core_->event) {
      d3dmtl_event_op q = {core_->event, 0, 0};
      backend_call(D3DMTL_CALL_EVENT_VALUE, &q);
      final_val = q.value;
    }
    core_->final_value.store(final_val, std::memory_order_release);
    core_->dead.store(true, std::memory_order_release);
    const bool shared = core_->is_shared;
    if (core_->event && !shared) {
      d3dmtl_event_op op = {core_->event, UINT64_MAX, 0};
      backend_call(D3DMTL_CALL_EVENT_SIGNAL_CPU, &op);
    }
#ifdef _WIN32
    core_->shutdown_waiters();
#endif
  }
  core_.reset();
}

UINT64 STDMETHODCALLTYPE Fence::GetCompletedValue() {
  if (FAILED(device()->GetDeviceRemovedReason())) return UINT64_MAX;
  d3dmtl_event_op a = {handle(), 0, 0};
  backend_call(D3DMTL_CALL_EVENT_VALUE, &a);
  if (FAILED(device()->GetDeviceRemovedReason())) return UINT64_MAX;
  return a.value;
}

bool Fence::wait_value(UINT64 value, UINT64 timeout_ms, UINT64 *out_completed) {
  if (FAILED(device()->GetDeviceRemovedReason())) {
    if (out_completed) *out_completed = UINT64_MAX;
    return true;
  }
  d3dmtl_event_op a = {handle(), value, timeout_ms};
  const bool ok = backend_call(D3DMTL_CALL_EVENT_WAIT_CPU, &a) == D3DMTL_OK;
  if (FAILED(device()->GetDeviceRemovedReason())) a.value = UINT64_MAX;
  if (out_completed) *out_completed = a.value;
  return ok || a.value >= value;
}

bool Fence::wait(UINT64 value, UINT64 timeout_ms) { return wait_value(value, timeout_ms, nullptr); }

#ifdef _WIN32
static void note_fence_wait(UINT64 asked) {
  static const bool on = [] { char v[4]; return GetEnvironmentVariableA("D3D12MTL_PROFILE", v, sizeof(v)) && v[0] == '1'; }();
  if (!on) return;
  static std::atomic<uint64_t> n{0}, ticks{0}, last{0};
  LARGE_INTEGER now, f;
  QueryPerformanceCounter(&now);
  QueryPerformanceFrequency(&f);
  n++;
  ticks += (uint64_t)now.QuadPart - asked;
  uint64_t l = last.load();
  if (!l) last.compare_exchange_strong(l, (uint64_t)now.QuadPart);
  else if ((uint64_t)now.QuadPart - l > (uint64_t)f.QuadPart * 5 && last.compare_exchange_strong(l, (uint64_t)now.QuadPart)) {
    const uint64_t cn = n.exchange(0), ct = ticks.exchange(0);
    D3D12MTL_ERR("fence waits: %llu in %.1f s (CPU waiting for the GPU), %.2f ms each, %.1f ms a second", (unsigned long long)cn,
                 ((uint64_t)now.QuadPart - l) / (double)f.QuadPart, cn ? ct * 1000.0 / f.QuadPart / cn : 0.0,
                 ct * 1000.0 / f.QuadPart / (((uint64_t)now.QuadPart - l) / (double)f.QuadPart));
  }
}

static void note_waiter_thread(bool with_event) {
  static const bool on = [] { char v[4]; return GetEnvironmentVariableA("D3D12MTL_PROFILE", v, sizeof(v)) && v[0] == '1'; }();
  if (!on) return;
  static std::mutex m;
  static std::map<DWORD, std::pair<std::string, uint64_t>> counts;
  static ULONGLONG last = GetTickCount64();
  std::lock_guard<std::mutex> g(m);
  auto &e = counts[GetCurrentThreadId()];
  if (e.first.empty()) {
    PWSTR desc = nullptr;
    char name[128] = "?";
    if (SUCCEEDED(GetThreadDescription(GetCurrentThread(), &desc)) && desc) {
      WideCharToMultiByte(CP_UTF8, 0, desc, -1, name, sizeof(name), nullptr, nullptr);
      LocalFree(desc);
    }
    e.first = std::string(name) + (with_event ? " (event)" : " (blocking)");
  }
  e.second++;
  if (GetTickCount64() - last > 5000) {
    last = GetTickCount64();
    std::string out;
    for (auto &c : counts) out += c.second.first + " " + std::to_string(c.second.second) + "; ";
    D3D12MTL_ERR("fence waits asked by thread (5 s): %s", out.c_str());
    counts.clear();
  }
}
#endif

HRESULT STDMETHODCALLTYPE Fence::SetEventOnCompletion(UINT64 Value, HANDLE hEvent) {
#ifdef _WIN32
  const UINT64 cur = GetCompletedValue();
  if (cur < Value) note_waiter_thread(hEvent != nullptr);
  if (!hEvent) return cur >= Value ? S_OK : (wait(Value, UINT64_MAX) ? S_OK : E_FAIL);
  if (cur >= Value) {
    SetEvent(hEvent);
    return S_OK;
  }
#else
  if (!hEvent) return wait(Value, UINT64_MAX) ? S_OK : E_FAIL;
#endif
#ifdef _WIN32
  if (!core_) return E_FAIL;
  HANDLE ev = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), hEvent, GetCurrentProcess(), &ev, 0, FALSE, DUPLICATE_SAME_ACCESS)) return E_FAIL;
  {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    std::lock_guard<std::mutex> g(core_->wait_lock);
    core_->waits.emplace(Value, std::make_pair(ev, (UINT64)t.QuadPart));
    if (!core_->waiter.joinable()) {
      FenceCore *fc = core_.get();
      Device *dev = device();
      core_->waiter = std::thread([fc, dev]() {
        std::unique_lock<std::mutex> lk(fc->wait_lock);
        while (!fc->stop) {
          if (fc->waits.empty()) {
            fc->wait_cv.wait(lk);
            continue;
          }
          UINT64 v = fc->waits.begin()->first;
          lk.unlock();
          UINT64 done = 0;
          if (FAILED(dev->GetDeviceRemovedReason())) {
            done = UINT64_MAX;
          } else {
            d3dmtl_event_op op = {fc->event, v, 16};
            backend_call(D3DMTL_CALL_EVENT_WAIT_CPU, &op);
            done = FAILED(dev->GetDeviceRemovedReason()) ? UINT64_MAX : op.value;
          }
          lk.lock();
          while (!fc->waits.empty() && fc->waits.begin()->first <= done) {
            SetEvent(fc->waits.begin()->second.first);
            CloseHandle(fc->waits.begin()->second.first);
            note_fence_wait(fc->waits.begin()->second.second);
            fc->waits.erase(fc->waits.begin());
          }
        }
      });
    }
  }
  core_->wait_cv.notify_one();
  return S_OK;
#else
  D3D12MTL_ERR("SetEventOnCompletion with an event handle needs the Windows build");
  return E_NOTIMPL;
#endif
}

HRESULT STDMETHODCALLTYPE Fence::Signal(UINT64 Value) {
  if (FAILED(device()->GetDeviceRemovedReason())) return S_OK;
  d3dmtl_event_op a = {handle(), Value, 0};
  if (backend_call(D3DMTL_CALL_EVENT_SIGNAL_CPU, &a) != D3DMTL_OK) return E_FAIL;
#ifdef _WIN32
  if (core_) {
    d3dmtl_event_op cur = {handle(), 0, 0};
    backend_call(D3DMTL_CALL_EVENT_VALUE, &cur);
    core_->drain_reached(cur.value);
  }
#endif
  return S_OK;
}

HRESULT STDMETHODCALLTYPE Device::SetEventOnMultipleFenceCompletion(ID3D12Fence *const *fences, const UINT64 *values, UINT n,
                                                                    D3D12_MULTIPLE_FENCE_WAIT_FLAGS flags, HANDLE event) {
  if (!n || !fences || !values) return E_INVALIDARG;
  if (flags & ~D3D12_MULTIPLE_FENCE_WAIT_FLAG_ANY) return E_INVALIDARG;
  if (n == 1) {
    if (!fences[0]) return E_INVALIDARG;
    return static_cast<Fence *>(fences[0])->SetEventOnCompletion(values[0], event);
  }
  const bool any = (flags & D3D12_MULTIPLE_FENCE_WAIT_FLAG_ANY) != 0;
  std::vector<std::pair<std::shared_ptr<FenceCore>, UINT64>> waits;
  waits.reserve(n);
  bool all_done_now = true, one_done_now = false;
  for (UINT i = 0; i < n; i++) {
    if (!fences[i]) return E_INVALIDARG;
    auto *f = static_cast<Fence *>(fences[i]);
    const UINT64 cur = f->GetCompletedValue();
    const bool done = cur >= values[i];
    all_done_now &= done;
    one_done_now |= done;
    waits.emplace_back(f->core(), values[i]);
  }
  if (any ? one_done_now : all_done_now) {
#ifdef _WIN32
    if (event) SetEvent(event);
#endif
    return S_OK;
  }
  auto read_core = [this](const std::shared_ptr<FenceCore> &c) -> UINT64 {
    if (FAILED(GetDeviceRemovedReason()) || !c || !c->event) return UINT64_MAX;
    d3dmtl_event_op a = {c->event, 0, 0};
    backend_call(D3DMTL_CALL_EVENT_VALUE, &a);
    return FAILED(GetDeviceRemovedReason()) ? UINT64_MAX : a.value;
  };
  auto wait_fn = [this, waits, any, read_core]() -> bool {
    for (;;) {
      if (FAILED(GetDeviceRemovedReason())) return true;
      bool all_done = true, one_done = false;
      for (const auto &w : waits) {
        const bool dead = !w.first || w.first->dead.load(std::memory_order_acquire);
        const bool done = dead || (read_core(w.first) >= w.second);
        all_done &= done;
        one_done |= done;
      }
      if (any ? one_done : all_done) return true;
      for (const auto &w : waits) {
        if (w.first && !w.first->dead.load(std::memory_order_acquire) && w.first->event && read_core(w.first) < w.second) {
          d3dmtl_event_op op = {w.first->event, w.second, 4};
          backend_call(D3DMTL_CALL_EVENT_WAIT_CPU, &op);
          break;
        }
      }
    }
  };
  if (!event) {
    wait_fn();
    return S_OK;
  }
#ifdef _WIN32
  HANDLE dup = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), event, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS))
    return E_INVALIDARG;
  std::thread([wait_fn, dup]() {
    if (wait_fn()) SetEvent(dup);
    CloseHandle(dup);
  }).detach();
  return S_OK;
#else
  return E_NOTIMPL;
#endif
}

}
