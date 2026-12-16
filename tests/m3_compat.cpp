#include "test_common.hpp"
#include "compat_ps.h"
#include "compat_rs.h"
#include "compat_vs.h"
#ifdef _WIN32
#include <dxgi1_6.h>
#endif

#include <cstddef>
#include <vector>
#include <initializer_list>

template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, class T> struct alignas(void *) Sub {
  D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
  T inner;
};

static int byte_of(float f) { return (int)std::lround(f * 255.0f); }

int main() {
  const UINT W = 64, H = 64;
  ID3D12Device *dev0 = nullptr;
  HR(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void **)&dev0));
  ID3D12Device9 *dev = nullptr;
  HR(dev0->QueryInterface(__uuidof(ID3D12Device9), (void **)&dev));
  dev0->Release();
  CHECK(dev != nullptr, "ID3D12Device9");

  D3D12_FEATURE_DATA_ROOT_SIGNATURE rsf = {D3D_ROOT_SIGNATURE_VERSION_1_1};
  HR(dev->CheckFeatureSupport(D3D12_FEATURE_ROOT_SIGNATURE, &rsf, sizeof(rsf)));
  D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1 = {};
  HR(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof(o1)));
  D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5 = {};
  D3D12_FEATURE_DATA_D3D12_OPTIONS12 o12 = {};
  D3D12_FEATURE_DATA_SHADER_MODEL sm = {D3D_SHADER_MODEL_6_6};
  bool ok = SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof(o5))) &&
            SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &o12, sizeof(o12))) &&
            SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm)));
  CHECK(ok && rsf.HighestVersion == D3D_ROOT_SIGNATURE_VERSION_1_1 && o1.WaveOps && o1.WaveLaneCountMin == 32,
        "CheckFeatureSupport: root sig 1.%d, wave ops %d (lanes %u), shader model %#x, raytracing tier %d",
        rsf.HighestVersion == D3D_ROOT_SIGNATURE_VERSION_1_1, o1.WaveOps, o1.WaveLaneCountMin, sm.HighestShaderModel,
        o5.RaytracingTier);

  D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT};
  ID3D12CommandQueue *queue = nullptr;
  HR(dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&queue));
  ID3D12CommandAllocator *alloc = nullptr;
  HR(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&alloc));
  ID3D12GraphicsCommandList6 *list = nullptr;
  HR(dev->CreateCommandList1(0, D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_FLAG_NONE,
                             __uuidof(ID3D12GraphicsCommandList6), (void **)&list));
  ID3D12Fence1 *fence = nullptr;
  HR(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence1), (void **)&fence));
  CHECK(list && fence, "ID3D12GraphicsCommandList6 from CreateCommandList1, ID3D12Fence1");

  ID3D12RootSignature *rs = nullptr;
  HR(dev->CreateRootSignature(0, compat_rs, compat_rs_len, __uuidof(ID3D12RootSignature), (void **)&rs));
  CHECK(rs != nullptr, "CreateRootSignature from a DXC-compiled RTS0 container (%u bytes)", compat_rs_len);
  D3D12_BLEND_DESC blend = {};
  blend.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  D3D12_RASTERIZER_DESC raster = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE, FALSE, 0, 0, 0, TRUE, FALSE, FALSE, 0,
                                  D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF};
  D3D12_DEPTH_STENCIL_DESC depth_off = {};
  D3D12_RT_FORMAT_ARRAY rtf = {};
  rtf.NumRenderTargets = 1;
  rtf.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  struct Stream {
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature *> root;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, D3D12_SHADER_BYTECODE> vs;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC> blend;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> raster;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> depth;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE> topo;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> rts;
  } stream = {{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, rs},
              {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, {compat_vs, compat_vs_len}},
              {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, {compat_ps, compat_ps_len}},
              {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, blend},
              {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, raster},
              {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, depth_off},
              {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE},
              {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, rtf}};
  D3D12_PIPELINE_STATE_STREAM_DESC sd = {sizeof(stream), &stream};
  ID3D12PipelineState *pso_stream = nullptr;
  HR(dev->CreatePipelineState(&sd, __uuidof(ID3D12PipelineState), (void **)&pso_stream));
  CHECK(pso_stream != nullptr, "CreatePipelineState from a pipeline state stream (%zu bytes)", sizeof(stream));

  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
  pd.VS = {compat_vs, compat_vs_len};
  pd.PS = {compat_ps, compat_ps_len};
  pd.BlendState = blend;
  pd.SampleMask = UINT_MAX;
  pd.RasterizerState = raster;
  pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pd.NumRenderTargets = 1;
  pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  pd.SampleDesc.Count = 1;
  ID3D12PipelineState *pso_embedded = nullptr;
  HR(dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso_embedded));
  CHECK(pso_embedded != nullptr, "PSO with the root signature embedded in its shaders");

  D3D12_RESOURCE_DESC td = {};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = W;
  td.Height = H;
  td.DepthOrArraySize = 1;
  td.MipLevels = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
#if defined(_WIN32) && !defined(_MSC_VER)
  D3D12_RESOURCE_ALLOCATION_INFO ai;
  dev->GetResourceAllocationInfo(&ai, 0, 1, &td);
#else
  D3D12_RESOURCE_ALLOCATION_INFO ai = dev->GetResourceAllocationInfo(0, 1, &td);
#endif
  CHECK(ai.SizeInBytes >= W * H * 4 && ai.Alignment == 65536, "GetResourceAllocationInfo: %llu bytes, alignment %llu",
        (unsigned long long)ai.SizeInBytes, (unsigned long long)ai.Alignment);
  D3D12_HEAP_DESC hd = {ai.SizeInBytes, {D3D12_HEAP_TYPE_DEFAULT}, ai.Alignment, D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES};
  ID3D12Heap *heap = nullptr;
  HR(dev->CreateHeap(&hd, __uuidof(ID3D12Heap), (void **)&heap));
  ID3D12Resource2 *rt = nullptr;
  HR(dev->CreatePlacedResource(heap, 0, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, __uuidof(ID3D12Resource2),
                               (void **)&rt));
#if defined(_WIN32) && !defined(_MSC_VER)
  D3D12_RESOURCE_DESC1 d1;
  rt->GetDesc1(&d1);
#else
  D3D12_RESOURCE_DESC1 d1 = rt->GetDesc1();
#endif
  CHECK(d1.Width == W && d1.Format == DXGI_FORMAT_R8G8B8A8_UNORM, "placed render target, ID3D12Resource2::GetDesc1");
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
  UINT64 total = 0;
  dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &total);
  D3D12_HEAP_DESC rhd = {65536, {D3D12_HEAP_TYPE_READBACK}, 65536, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS};
  ID3D12Heap *rheap = nullptr;
  HR(dev->CreateHeap(&rhd, __uuidof(ID3D12Heap), (void **)&rheap));
  D3D12_RESOURCE_DESC bd = {};
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bd.Width = total;
  bd.Height = 1;
  bd.DepthOrArraySize = 1;
  bd.MipLevels = 1;
  bd.SampleDesc.Count = 1;
  bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ID3D12Resource *readback = nullptr;
  HR(dev->CreatePlacedResource(rheap, 0, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void **)&readback));

  D3D12_DESCRIPTOR_HEAP_DESC dh = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ID3D12DescriptorHeap *rtv_heap = nullptr;
  HR(dev->CreateDescriptorHeap(&dh, __uuidof(ID3D12DescriptorHeap), (void **)&rtv_heap));
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_start(rtv_heap);
  dev->CreateRenderTargetView(rt, nullptr, rtv);

  HR(alloc->Reset());
  HR(list->Reset(alloc, nullptr));
  D3D12_RENDER_PASS_RENDER_TARGET_DESC rp = {};
  rp.cpuDescriptor = rtv;
  rp.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
  rp.BeginningAccess.Clear.ClearValue.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  rp.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
  list->BeginRenderPass(1, &rp, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
  D3D12_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
  list->RSSetViewports(1, &vp);
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  const float tintA[4] = {0.2f, 0.4f, 0.6f, 1.0f}, tintB[4] = {0.9f, 0.1f, 0.3f, 1.0f};
  D3D12_RECT left = {0, 0, (LONG)W / 2, (LONG)H}, right = {(LONG)W / 2, 0, (LONG)W, (LONG)H};
  list->SetPipelineState(pso_stream);
  list->SetGraphicsRootSignature(rs);
  list->SetGraphicsRoot32BitConstants(0, 4, tintA, 0);
  list->RSSetScissorRects(1, &left);
  list->DrawInstanced(3, 1, 0, 0);
  list->SetPipelineState(pso_embedded);
  list->SetGraphicsRoot32BitConstants(0, 4, tintB, 0);
  list->RSSetScissorRects(1, &right);
  list->DrawInstanced(3, 1, 0, 0);
  list->EndRenderPass();
  D3D12_RESOURCE_BARRIER b = transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->ResourceBarrier(1, &b);
  D3D12_TEXTURE_COPY_LOCATION dst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
  dst.PlacedFootprint = fp;
  D3D12_TEXTURE_COPY_LOCATION src = {rt, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  HR(list->Close());
  ID3D12CommandList *lists[] = {list};
  queue->ExecuteCommandLists(1, lists);
  HR(queue->Signal(fence, 1));

#ifdef _WIN32
  HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  HR(fence->SetEventOnCompletion(1, ev));
  DWORD w = WaitForSingleObject(ev, 5000);
  CloseHandle(ev);
  CHECK(w == WAIT_OBJECT_0, "SetEventOnCompletion signalled a Win32 event (wait result %lu)", (unsigned long)w);
#else
  HR(fence->SetEventOnCompletion(1, nullptr));
#endif
  CHECK(fence->GetCompletedValue() == 1, "fence completed");

  uint8_t *px = nullptr;
  HR(readback->Map(0, nullptr, (void **)&px));
  UINT bad = 0;
  for (UINT y = 0; y < H; y++)
    for (UINT x = 0; x < W; x++) {
      const float *t = x < W / 2 ? tintA : tintB;
      const uint8_t *p = px + y * fp.Footprint.RowPitch + x * 4;
      for (int c = 0; c < 4; c++)
        if (std::abs(p[c] - byte_of(t[c])) > 1) { bad++; break; }
    }
  const uint8_t *l = px + 10 * fp.Footprint.RowPitch + 5 * 4, *r = px + 10 * fp.Footprint.RowPitch + 60 * 4;
  CHECK(bad == 0, "stream PSO (left %u,%u,%u) and embedded-root-signature PSO (right %u,%u,%u): %u wrong pixels",
        l[0], l[1], l[2], r[0], r[1], r[2], bad);
  readback->Unmap(0, nullptr);

  {
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC wd = bd;
    wd.Width = 256;
    ID3D12Resource *marks = nullptr;
    HR(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &wd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&marks));
    ID3D12GraphicsCommandList2 *l2 = nullptr;
    HR(list->QueryInterface(__uuidof(ID3D12GraphicsCommandList2), (void **)&l2));
    HR(alloc->Reset());
    HR(list->Reset(alloc, nullptr));
    D3D12_GPU_VIRTUAL_ADDRESS va = marks->GetGPUVirtualAddress();
    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER wp[3] = {{va + 4, 0x11111111u}, {va + 12, 0xdeadbeefu}, {va + 4, 0xcafef00du}};
    l2->WriteBufferImmediate(3, wp, nullptr);
    HR(list->Close());
    queue->ExecuteCommandLists(1, lists);
    HR(queue->Signal(fence, 2));
    HR(fence->SetEventOnCompletion(2, nullptr));
    uint32_t *m = nullptr;
    HR(marks->Map(0, nullptr, (void **)&m));
    CHECK(m[1] == 0xcafef00du && m[3] == 0xdeadbeefu, "WriteBufferImmediate: %08x %08x", m[1], m[3]);
    marks->Unmap(0, nullptr);

    {
      D3D12_HEAP_PROPERTIES up = {D3D12_HEAP_TYPE_UPLOAD};
      ID3D12Resource *src = nullptr;
      HR(dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &wd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&src));
      uint32_t *s = nullptr;
      HR(src->Map(0, nullptr, (void **)&s));
      for (int i = 0; i < 64; i++) s[i] = 0x100 + i;
      src->Unmap(0, nullptr);
      HR(alloc->Reset());
      HR(list->Reset(alloc, nullptr));
      D3D12_WRITEBUFFERIMMEDIATE_PARAMETER a[1] = {{va + 20, 0xa1u}}, b[2] = {{va + 24, 0xb2u}, {va + 28, 0xb3u}};
      l2->WriteBufferImmediate(1, a, nullptr);
      list->CopyBufferRegion(marks, 128, src, 0, 64);
      l2->WriteBufferImmediate(2, b, nullptr);
      HR(list->Close());
      queue->ExecuteCommandLists(1, lists);
      HR(queue->Signal(fence, 3));
      HR(fence->SetEventOnCompletion(3, nullptr));
      HR(marks->Map(0, nullptr, (void **)&m));
      CHECK(m[5] == 0xa1u && m[6] == 0xb2u && m[7] == 0xb3u && m[32] == 0x100 && m[47] == 0x10f,
            "WriteBufferImmediate around a copy: %x %x %x, copy %x %x", m[5], m[6], m[7], m[32], m[47]);
      marks->Unmap(0, nullptr);

      HR(alloc->Reset());
      HR(list->Reset(alloc, nullptr));
      const D3D12_WRITEBUFFERIMMEDIATE_MODE in[2] = {D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN, D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN};
      D3D12_WRITEBUFFERIMMEDIATE_PARAMETER c1[2] = {{va + 32, 0xc1u}, {va + 36, 0xc2u}};
      l2->WriteBufferImmediate(2, c1, in);
      HR(list->Close());
      queue->ExecuteCommandLists(1, lists);
      HR(alloc->Reset());
      HR(list->Reset(alloc, nullptr));
      const D3D12_WRITEBUFFERIMMEDIATE_MODE out[1] = {D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT};
      D3D12_WRITEBUFFERIMMEDIATE_PARAMETER c2[1] = {{va + 36, 0xc3u}};
      l2->WriteBufferImmediate(1, c2, out);
      list->CopyBufferRegion(marks, 192, src, 0, 16);
      HR(list->Close());
      queue->ExecuteCommandLists(1, lists);
      HR(queue->Signal(fence, 4));
      HR(fence->SetEventOnCompletion(4, nullptr));
      HR(marks->Map(0, nullptr, (void **)&m));
      CHECK(m[8] == 0xc1u && m[9] == 0xc3u && m[48] == 0x100,
            "markers carried to the next submit: %x %x (want c1 c3), copy %x", m[8], m[9], m[48]);
      marks->Unmap(0, nullptr);
      src->Release();
    }
    l2->Release();
    marks->Release();
  }

  {
    ID3D12Device1 *d1 = nullptr;
    HR(dev->QueryInterface(__uuidof(ID3D12Device1), (void **)&d1));
    ID3D12PipelineLibrary *lib = nullptr;
    HR(d1->CreatePipelineLibrary(nullptr, 0, __uuidof(ID3D12PipelineLibrary), (void **)&lib));
    HR(lib->StorePipeline(L"stream", pso_stream));
    CHECK(lib->StorePipeline(L"stream", pso_stream) == E_INVALIDARG, "pipeline library: a name is stored once");
    ID3D12PipelineState *got = nullptr;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC none = {};
    HRESULT hr = lib->LoadGraphicsPipeline(L"stream", &none, __uuidof(ID3D12PipelineState), (void **)&got);
    CHECK(hr == S_OK && got == pso_stream, "pipeline library: load by name");
    if (got) got->Release();
    CHECK(lib->LoadGraphicsPipeline(L"other", &none, __uuidof(ID3D12PipelineState), (void **)&got) == E_INVALIDARG,
          "pipeline library: unknown name");
    std::vector<uint8_t> blob(lib->GetSerializedSize());
    HR(lib->Serialize(blob.data(), blob.size()));
    lib->Release();
    HR(d1->CreatePipelineLibrary(blob.data(), blob.size(), __uuidof(ID3D12PipelineLibrary), (void **)&lib));
    lib->Release();
    const uint8_t foreign[16] = {1, 2, 3};
    hr = d1->CreatePipelineLibrary(foreign, sizeof(foreign), __uuidof(ID3D12PipelineLibrary), (void **)&lib);
    CHECK(hr == (HRESULT)0x887E0002, "pipeline library: foreign blob refused (%#lx)", (unsigned long)hr);
    d1->Release();
  }

#ifdef _WIN32
  IDXGIFactory4 *factory = nullptr;
  IDXGIAdapter1 *adapter = nullptr;
  IDXGIOutput *output = nullptr;
  if (SUCCEEDED(CreateDXGIFactory2(0, __uuidof(IDXGIFactory4), (void **)&factory)) && SUCCEEDED(factory->EnumAdapters1(0, &adapter)) &&
      SUCCEEDED(adapter->EnumOutputs(0, &output))) {
    DXGI_OUTPUT_DESC od;
    output->GetDesc(&od);
    UINT modes = 0;
    output->GetDisplayModeList(DXGI_FORMAT_R8G8B8A8_UNORM, 0, &modes, nullptr);
    CHECK(modes > 0, "DXGI output %ls: %ldx%ld desktop, %u display modes", od.DeviceName,
          od.DesktopCoordinates.right - od.DesktopCoordinates.left, od.DesktopCoordinates.bottom - od.DesktopCoordinates.top, modes);
    output->Release();
  } else {
    CHECK(false, "DXGI EnumOutputs(0)");
  }
  if (adapter) adapter->Release();
  if (factory) factory->Release();
#endif

  for (auto *o : {(IUnknown *)rtv_heap, (IUnknown *)readback, (IUnknown *)rheap, (IUnknown *)rt, (IUnknown *)heap,
                  (IUnknown *)pso_embedded, (IUnknown *)pso_stream, (IUnknown *)rs, (IUnknown *)fence, (IUnknown *)list,
                  (IUnknown *)alloc, (IUnknown *)queue})
    o->Release();
  CHECK(dev->Release() == 0, "device released");
  return finish("M3 compat");
}
