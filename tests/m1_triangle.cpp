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

#include "triangle_ps.h"
#include "triangle_vs.h"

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

static int byte_of(float f) { return (int)std::lround(f * 255.0f); }

int main() {
  const UINT W = 64, H = 64;
  ID3D12Device *dev = nullptr;
  HR(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));

  D3D12_ROOT_PARAMETER param = {};
  param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  param.Constants.ShaderRegister = 0;
  param.Constants.Num32BitValues = 4;
  param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  D3D12_ROOT_SIGNATURE_DESC rsd = {1, &param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ID3DBlob *blob = nullptr, *err = nullptr;
  HR(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err));
  ID3D12RootSignature *root = nullptr;
  size_t blob_size = blob->GetBufferSize();
  HR(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob_size, IID_PPV_ARGS(&root)));
  blob->Release();
  CHECK(root != nullptr, "root signature created (%zu-byte serialized blob)", blob_size);

  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
  pd.pRootSignature = root;
  pd.VS = {triangle_vs, triangle_vs_len};
  pd.PS = {triangle_ps, triangle_ps_len};
  pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  pd.SampleMask = UINT_MAX;
  pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pd.RasterizerState.DepthClipEnable = TRUE;
  pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pd.NumRenderTargets = 1;
  pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  pd.SampleDesc.Count = 1;
  ID3D12PipelineState *pso = nullptr;
  uint64_t c0 = d3d12mtl_debug_backend_calls();
  HR(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)));
  CHECK(pso != nullptr, "graphics PSO from DXIL (%u + %u bytes) in %llu backend call", triangle_vs_len, triangle_ps_len,
        (unsigned long long)(d3d12mtl_debug_backend_calls() - c0));

  D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT};
  ID3D12CommandQueue *queue = nullptr;
  HR(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
  ID3D12CommandAllocator *alloc = nullptr;
  HR(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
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
  UINT64 total = 0;
  dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &total);
  D3D12_HEAP_PROPERTIES rb = {D3D12_HEAP_TYPE_READBACK};
  D3D12_RESOURCE_DESC bd = {};
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bd.Width = total;
  bd.Height = 1;
  bd.DepthOrArraySize = 1;
  bd.MipLevels = 1;
  bd.SampleDesc.Count = 1;
  bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ID3D12Resource *readback = nullptr;
  HR(dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                  IID_PPV_ARGS(&readback)));

  ID3D12GraphicsCommandList *list = nullptr;
  HR(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, pso, IID_PPV_ARGS(&list)));
  uint64_t calls_before = d3d12mtl_debug_backend_calls();

  const float black[4] = {0, 0, 0, 0};
  const float tintA[4] = {1.0f, 0.5f, 0.0f, 1.0f};
  const float tintB[4] = {0.0f, 0.25f, 1.0f, 1.0f};
  list->ClearRenderTargetView(rtv, black, 0, nullptr);
  list->SetGraphicsRootSignature(root);
  list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  D3D12_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
  list->RSSetViewports(1, &vp);
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

  D3D12_RECT left = {0, 0, (LONG)W / 2, (LONG)H};
  list->RSSetScissorRects(1, &left);
  list->SetGraphicsRoot32BitConstants(0, 4, tintA, 0);
  list->DrawInstanced(3, 1, 0, 0);

  D3D12_RECT right = {(LONG)W / 2, 0, (LONG)W, (LONG)H};
  list->RSSetScissorRects(1, &right);
  list->SetGraphicsRoot32BitConstants(0, 4, tintB, 0);
  list->DrawInstanced(3, 1, 0, 0);

  D3D12_RESOURCE_BARRIER b = {};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition.pResource = rt;
  b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
  b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
  list->ResourceBarrier(1, &b);
  D3D12_TEXTURE_COPY_LOCATION dst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
  dst.PlacedFootprint = fp;
  D3D12_TEXTURE_COPY_LOCATION src = {rt, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  HR(list->Close());
  CHECK(d3d12mtl_debug_backend_calls() - calls_before == 0, "backend calls while recording = %llu",
        (unsigned long long)(d3d12mtl_debug_backend_calls() - calls_before));

  ID3D12CommandList *lists[] = {list};
  queue->ExecuteCommandLists(1, lists);
  HR(queue->Signal(fence, 1));
  HR(fence->SetEventOnCompletion(1, nullptr));

  uint8_t *px = nullptr;
  HR(readback->Map(0, nullptr, (void **)&px));
  int badA = 0, badB = 0;
  for (UINT y = 0; y < H; y++)
    for (UINT x = 0; x < W; x++) {
      const float *want = x < W / 2 ? tintA : tintB;
      const uint8_t *p = px + y * fp.Footprint.RowPitch + x * 4;
      for (int c = 0; c < 4; c++)
        if (std::abs(p[c] - byte_of(want[c])) > 1) (x < W / 2 ? badA : badB)++;
    }
  const uint8_t *l = px + 32 * fp.Footprint.RowPitch + 8 * 4, *r = px + 32 * fp.Footprint.RowPitch + 56 * 4;
  CHECK(badA == 0, "draw 1 (left half) = tint A: pixel %u,%u,%u,%u, %d bad channels", l[0], l[1], l[2], l[3], badA);
  CHECK(badB == 0, "draw 2 (right half) = tint B: pixel %u,%u,%u,%u, %d bad channels", r[0], r[1], r[2], r[3], badB);
  readback->Unmap(0, nullptr);

  list->Release();
  readback->Release();
  rtv_heap->Release();
  rt->Release();
  fence->Release();
  alloc->Release();
  queue->Release();
  pso->Release();
  root->Release();
  ULONG left_refs = dev->Release();
  CHECK(left_refs == 0, "device released (refcount %lu)", (unsigned long)left_refs);

  printf("%s (%d failure%s)\n", failures ? "M1 triangle FAILED" : "M1 triangle passed", failures, failures == 1 ? "" : "s");
  return failures ? 1 : 0;
}
