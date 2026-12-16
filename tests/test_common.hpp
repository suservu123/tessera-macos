#pragma once
#ifdef _WIN32
#include <windows.h>
#include <directx/d3d12.h>
#include <dxguids/dxguids.h>
#else
#include <wsl/winadapter.h>
#include <directx/d3d12.h>
#include <dxguids/dxguids.h>
#endif
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "debug_calls.hpp"

static int failures = 0;
#define CHECK(cond, ...)                                                                           \
  do {                                                                                             \
    bool ok_ = (cond);                                                                             \
    printf("%s: ", ok_ ? "ok  " : "FAIL");                                                         \
    printf(__VA_ARGS__);                                                                           \
    printf("\n");                                                                                  \
    fflush(stdout);                                                                                \
    if (!ok_) failures++;                                                                          \
  } while (0)
#define HR(x)                                                                                      \
  do {                                                                                             \
    HRESULT hr_ = (x);                                                                             \
    if (FAILED(hr_)) { printf("FAIL: %s -> %#x\n", #x, (unsigned)hr_); fflush(stdout); return 1; } \
  } while (0)

static inline D3D12_CPU_DESCRIPTOR_HANDLE cpu_start(ID3D12DescriptorHeap *h) {
#if defined(_WIN32) && !defined(_MSC_VER)
  D3D12_CPU_DESCRIPTOR_HANDLE r;
  h->GetCPUDescriptorHandleForHeapStart(&r);
  return r;
#else
  return h->GetCPUDescriptorHandleForHeapStart();
#endif
}
static inline D3D12_GPU_DESCRIPTOR_HANDLE gpu_start(ID3D12DescriptorHeap *h) {
#if defined(_WIN32) && !defined(_MSC_VER)
  D3D12_GPU_DESCRIPTOR_HANDLE r;
  h->GetGPUDescriptorHandleForHeapStart(&r);
  return r;
#else
  return h->GetGPUDescriptorHandleForHeapStart();
#endif
}

static inline D3D12_RESOURCE_BARRIER transition(ID3D12Resource *r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
  D3D12_RESOURCE_BARRIER x = {};
  x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  x.Transition.pResource = r;
  x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  x.Transition.StateBefore = a;
  x.Transition.StateAfter = b;
  return x;
}

static inline ID3D12Resource *make_buffer(ID3D12Device *dev, D3D12_HEAP_TYPE type, UINT64 size,
                                          D3D12_RESOURCE_STATES state,
                                          D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
  D3D12_HEAP_PROPERTIES hp = {type};
  D3D12_RESOURCE_DESC d = {};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  d.Width = size;
  d.Height = 1;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.SampleDesc.Count = 1;
  d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  d.Flags = flags;
  ID3D12Resource *r = nullptr;
  dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, __uuidof(ID3D12Resource), (void **)&r);
  return r;
}

struct Gpu {
  ID3D12Device *dev = nullptr;
  ID3D12CommandQueue *queue = nullptr;
  ID3D12CommandAllocator *alloc = nullptr;
  ID3D12GraphicsCommandList *list = nullptr;
  ID3D12Fence *fence = nullptr;
  UINT64 value = 0;

  HRESULT init() {
    HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void **)&dev);
    if (FAILED(hr)) return hr;
    D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    if (FAILED(hr = dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&queue))) return hr;
    if (FAILED(hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                                (void **)&alloc)))
      return hr;
    if (FAILED(hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr,
                                           __uuidof(ID3D12GraphicsCommandList), (void **)&list)))
      return hr;
    list->Close();
    return dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fence);
  }
  void begin() {
    alloc->Reset();
    list->Reset(alloc, nullptr);
  }

  void submit_and_wait() {
    list->Close();
    ID3D12CommandList *l[] = {list};
    queue->ExecuteCommandLists(1, l);
    queue->Signal(fence, ++value);
    fence->SetEventOnCompletion(value, nullptr);
  }

  void flush() {
    queue->Signal(fence, ++value);
    fence->SetEventOnCompletion(value, nullptr);
  }
  ULONG release() {
    fence->Release();
    list->Release();
    alloc->Release();
    queue->Release();
    return dev->Release();
  }
};

static inline ID3D12RootSignature *make_root_signature(ID3D12Device *dev, const D3D12_ROOT_SIGNATURE_DESC &desc) {
  ID3DBlob *blob = nullptr, *err = nullptr;
  if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) return nullptr;
  ID3D12RootSignature *rs = nullptr;
  dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), (void **)&rs);
  blob->Release();
  return rs;
}

static inline int finish(const char *name) {
  printf("%s %s (%d failure%s)\n", name, failures ? "FAILED" : "passed", failures, failures == 1 ? "" : "s");
  return failures ? 1 : 0;
}
