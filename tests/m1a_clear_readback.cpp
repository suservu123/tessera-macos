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
#include <cstdint>

#include <cmath>
#include <cstdio>
#include <cstring>

#include "debug_calls.hpp"

static D3D12_CPU_DESCRIPTOR_HANDLE cpu_start(ID3D12DescriptorHeap *h) {
#if defined(_WIN32) && !defined(_MSC_VER)
  D3D12_CPU_DESCRIPTOR_HANDLE r;
  h->GetCPUDescriptorHandleForHeapStart(&r);
  return r;
#else
  return h->GetCPUDescriptorHandleForHeapStart();
#endif
}

static int failures = 0;
#define CHECK(cond, ...)                                                                           \
  do {                                                                                             \
    bool ok_ = (cond);                                                                             \
    printf("%s: ", ok_ ? "ok  " : "FAIL");                                                         \
    printf(__VA_ARGS__);                                                                           \
    printf("\n");                                                                                  \
    if (!ok_) failures++;                                                                          \
  } while (0)
#define HR(x)                                                                                      \
  do {                                                                                             \
    HRESULT hr_ = (x);                                                                             \
    if (FAILED(hr_)) { printf("FAIL: %s -> %#x\n", #x, (unsigned)hr_); return 1; }                 \
  } while (0)

static D3D12_RESOURCE_BARRIER transition(ID3D12Resource *r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
  D3D12_RESOURCE_BARRIER x = {};
  x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  x.Transition.pResource = r;
  x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  x.Transition.StateBefore = a;
  x.Transition.StateAfter = b;
  return x;
}

static ID3D12Resource *make_buffer(ID3D12Device *dev, D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_STATES state) {
  D3D12_HEAP_PROPERTIES hp = {type};
  D3D12_RESOURCE_DESC d = {};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  d.Width = size;
  d.Height = 1;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.SampleDesc.Count = 1;
  d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ID3D12Resource *r = nullptr;
  dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r));
  return r;
}

static int byte_of(float f) { return (int)std::lround(f * 255.0f); }

int main() {
  const UINT W = 64, H = 64;
  ID3D12Device *dev = nullptr;
  HR(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));

  D3D12_FEATURE_DATA_ARCHITECTURE arch = {};
  HR(dev->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &arch, sizeof(arch)));
  CHECK(arch.UMA && arch.CacheCoherentUMA, "architecture: UMA=%d CacheCoherentUMA=%d", arch.UMA, arch.CacheCoherentUMA);

  D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT};
  ID3D12CommandQueue *queue = nullptr;
  HR(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
  ID3D12CommandAllocator *alloc = nullptr;
  HR(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
  ID3D12GraphicsCommandList *list = nullptr;
  HR(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list)));
  ID3D12Fence *fence = nullptr;
  HR(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));

  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC td = {};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = W;
  td.Height = H;
  td.DepthOrArraySize = 1;
  td.MipLevels = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  ID3D12Resource *rt = nullptr;
  HR(dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                  IID_PPV_ARGS(&rt)));

  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ID3D12DescriptorHeap *rtv_heap = nullptr;
  HR(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap)));
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_start(rtv_heap);
  dev->CreateRenderTargetView(rt, nullptr, rtv);

  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
  UINT rows = 0;
  UINT64 row_size = 0, total = 0;
  dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, &rows, &row_size, &total);
  CHECK(fp.Footprint.RowPitch == 256 && rows == H && row_size == W * 4 && total == 256 * (H - 1) + W * 4,
        "GetCopyableFootprints: pitch %u rows %u row %llu total %llu", fp.Footprint.RowPitch, rows,
        (unsigned long long)row_size, (unsigned long long)total);

  ID3D12Resource *readback = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
  const UINT64 N = 4096;
  ID3D12Resource *upload = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, N, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *gpu_buf = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, N, D3D12_RESOURCE_STATE_COPY_DEST);
  ID3D12Resource *buf_back = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, N, D3D12_RESOURCE_STATE_COPY_DEST);
  CHECK(readback && upload && gpu_buf && buf_back, "buffers created");
  CHECK(gpu_buf->GetGPUVirtualAddress() != 0, "DEFAULT buffer GPU VA %#llx", (unsigned long long)gpu_buf->GetGPUVirtualAddress());

  uint8_t *up = nullptr;
  HR(upload->Map(0, nullptr, (void **)&up));
  for (UINT64 i = 0; i < N; i++) up[i] = (uint8_t)(i * 7 + 3);
  upload->Unmap(0, nullptr);

  const float colors[2][4] = {{0.25f, 0.5f, 0.75f, 1.0f}, {1.0f, 0.0f, 0.5f, 0.0f}};
  for (int frame = 0; frame < 2; frame++) {
    if (frame > 0) {
      HR(alloc->Reset());
      HR(list->Reset(alloc, nullptr));
    }
    uint64_t calls_before = d3d12mtl_debug_backend_calls();

    list->ClearRenderTargetView(rtv, colors[frame], 0, nullptr);
    D3D12_RESOURCE_BARRIER b = transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src = {rt, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    src.SubresourceIndex = 0;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    b = transition(rt, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    list->ResourceBarrier(1, &b);
    if (frame == 0) {
      list->CopyBufferRegion(gpu_buf, 0, upload, 0, N);
      D3D12_RESOURCE_BARRIER bb = transition(gpu_buf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
      list->ResourceBarrier(1, &bb);
      list->CopyResource(buf_back, gpu_buf);
    }
    HR(list->Close());

    uint64_t calls_recording = d3d12mtl_debug_backend_calls() - calls_before;
    CHECK(calls_recording == 0, "frame %d: backend calls while recording = %llu", frame,
          (unsigned long long)calls_recording);

    ID3D12CommandList *lists[] = {list};
    uint64_t c0 = d3d12mtl_debug_backend_calls();
    queue->ExecuteCommandLists(1, lists);
    CHECK(d3d12mtl_debug_backend_calls() - c0 == 1, "frame %d: ExecuteCommandLists = 1 backend call", frame);
    HR(queue->Signal(fence, frame + 1));
    HR(fence->SetEventOnCompletion(frame + 1, nullptr));
    CHECK(fence->GetCompletedValue() == (UINT64)frame + 1, "frame %d: fence reached %llu", frame,
          (unsigned long long)fence->GetCompletedValue());

    uint8_t *px = nullptr;
    HR(readback->Map(0, nullptr, (void **)&px));
    int want[4] = {byte_of(colors[frame][0]), byte_of(colors[frame][1]), byte_of(colors[frame][2]), byte_of(colors[frame][3])};
    int bad = 0;
    for (UINT y = 0; y < H; y++)
      for (UINT x = 0; x < W; x++)
        for (int c = 0; c < 4; c++)
          if (std::abs(px[y * fp.Footprint.RowPitch + x * 4 + c] - want[c]) > 1) bad++;
    CHECK(bad == 0, "frame %d: clear colour %d,%d,%d,%d read back (pixel 0: %u,%u,%u,%u; %d bad channels)", frame,
          want[0], want[1], want[2], want[3], px[0], px[1], px[2], px[3], bad);
    readback->Unmap(0, nullptr);

    if (frame == 0) {
      uint8_t *back = nullptr;
      HR(buf_back->Map(0, nullptr, (void **)&back));
      int mismatches = 0;
      for (UINT64 i = 0; i < N; i++) if (back[i] != (uint8_t)(i * 7 + 3)) mismatches++;
      CHECK(mismatches == 0, "upload -> default -> readback buffer copy (%d mismatches of %llu)", mismatches,
            (unsigned long long)N);
      buf_back->Unmap(0, nullptr);
    }
  }

  buf_back->Release();
  gpu_buf->Release();
  upload->Release();
  readback->Release();
  rtv_heap->Release();
  rt->Release();
  fence->Release();
  list->Release();
  alloc->Release();
  queue->Release();
  ULONG left = dev->Release();
  CHECK(left == 0, "device released (refcount %lu)", (unsigned long)left);

  printf("%s (%d failure%s)\n", failures ? "M1a FAILED" : "M1a passed", failures, failures == 1 ? "" : "s");
  return failures ? 1 : 0;
}
