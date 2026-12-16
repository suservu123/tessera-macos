#include <windows.h>
#include <directx/d3d12.h>
#include <dxgi1_6.h>
#include <dxguids/dxguids.h>

#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "../include/d3d12mtl_abi.h"
#include "../include/d3d12mtl_metalfx.h"
#include "triangle_ps.h"
#include "triangle_vs.h"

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

static D3D12_CPU_DESCRIPTOR_HANDLE cpu_start(ID3D12DescriptorHeap *h) {
  D3D12_CPU_DESCRIPTOR_HANDLE r;
  h->GetCPUDescriptorHandleForHeapStart(&r);
  return r;
}

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_CLOSE) { DestroyWindow(hwnd); return 0; }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

static void pump() {
  MSG m;
  while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
    TranslateMessage(&m);
    DispatchMessageW(&m);
  }
}

static D3D12_RESOURCE_BARRIER transition(ID3D12Resource *r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
  D3D12_RESOURCE_BARRIER x = {};
  x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  x.Transition.pResource = r;
  x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  x.Transition.StateBefore = a;
  x.Transition.StateAfter = b;
  return x;
}

int main() {
  const UINT W = 640, H = 480, FRAMES = 300, N = 2;

  WNDCLASSW wc = {};
  wc.lpfnWndProc = wndproc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"d3d12mtl_m1c";
  wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
  RegisterClassW(&wc);

  const LONG ws = getenv("M1C_WINDOW_SCALE") ? atoi(getenv("M1C_WINDOW_SCALE")) : 1;
  RECT r = {0, 0, (LONG)W * ws, (LONG)H * ws};
  AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
  HWND hwnd = CreateWindowW(wc.lpszClassName, L"d3d12mtl - D3D12 on Metal 4", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                            100, 100, r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
  CHECK(hwnd != nullptr, "window created");
  if (!hwnd) return 1;
  pump();
  { RECT c; GetClientRect(hwnd, &c); printf("info: client area %ldx%ld\n", c.right - c.left, c.bottom - c.top); }

  IDXGIFactory4 *factory = nullptr;
  HR(CreateDXGIFactory2(0, __uuidof(IDXGIFactory4), (void **)&factory));
  IDXGIAdapter1 *adapter = nullptr;
  HR(factory->EnumAdapters1(0, &adapter));
  DXGI_ADAPTER_DESC1 ad;
  HR(adapter->GetDesc1(&ad));
  CHECK(ad.VendorId == 0x1002 || ad.VendorId == 0x106b, "DXGI adapter: %ls (vendor %#x, %llu MB)", ad.Description, ad.VendorId,
        (unsigned long long)(ad.DedicatedVideoMemory >> 20));

  ID3D12Device *dev = nullptr;
  HR(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void **)&dev));
  D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT};
  ID3D12CommandQueue *queue = nullptr;
  HR(dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&queue));

  DXGI_SWAP_CHAIN_DESC1 sd = {};
  sd.Width = W;
  sd.Height = H;
  sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  sd.SampleDesc.Count = 1;
  sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  sd.BufferCount = N;
  sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  IDXGISwapChain1 *sc1 = nullptr;
  HR(factory->CreateSwapChainForHwnd(queue, hwnd, &sd, nullptr, nullptr, &sc1));
  IDXGISwapChain3 *sc = nullptr;
  HR(sc1->QueryInterface(__uuidof(IDXGISwapChain3), (void **)&sc));
  sc1->Release();
  CHECK(sc != nullptr, "swap chain on the window (%ux%u, %u buffers)", W, H, N);

  D3D12_ROOT_PARAMETER param = {};
  param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  param.Constants.Num32BitValues = 4;
  D3D12_ROOT_SIGNATURE_DESC rsd = {1, &param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ID3DBlob *blob = nullptr;
  HR(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
  ID3D12RootSignature *root = nullptr;
  HR(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                              (void **)&root));
  blob->Release();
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
  HR(dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso));

  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, N};
  ID3D12DescriptorHeap *rtv_heap = nullptr;
  HR(dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtv_heap));
  UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  ID3D12Resource *bufs[N] = {};
  ID3D12CommandAllocator *allocs[N] = {};
  UINT64 fence_at[N] = {};
  for (UINT i = 0; i < N; i++) {
    HR(sc->GetBuffer(i, __uuidof(ID3D12Resource), (void **)&bufs[i]));
    D3D12_CPU_DESCRIPTOR_HANDLE h = cpu_start(rtv_heap);
    h.ptr += i * inc;
    dev->CreateRenderTargetView(bufs[i], nullptr, h);
    HR(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&allocs[i]));
  }
  ID3D12GraphicsCommandList *list = nullptr;
  HR(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs[0], pso, __uuidof(ID3D12GraphicsCommandList),
                            (void **)&list));
  list->Close();
  ID3D12Fence *fence = nullptr;
  HR(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fence));
  UINT64 fence_value = 0;

  ID3D12Resource *fg_depth = nullptr, *fg_motion = nullptr;
  {
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W / 2, H / 2, 1, 1, DXGI_FORMAT_D32_FLOAT, {1, 0},
                              D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
    HR(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&fg_depth));
    rd.Format = DXGI_FORMAT_R16G16_FLOAT;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    HR(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&fg_motion));
  }
  const GUID fg_guid = D3DMTL_METALFX_FG_GUID_INIT;
  UINT fg_refused = 0;

  LARGE_INTEGER freq, t0, t1;
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&t0);
  UINT present_fail = 0, index_wrong = 0;
  for (UINT f = 0; f < FRAMES && IsWindow(hwnd); f++) {
    pump();
    UINT i = sc->GetCurrentBackBufferIndex();
    if (i != f % N) index_wrong++;
    if (fence->GetCompletedValue() < fence_at[i]) fence->SetEventOnCompletion(fence_at[i], nullptr);
    allocs[i]->Reset();
    list->Reset(allocs[i], pso);

    D3D12_RESOURCE_BARRIER b = transition(bufs[i], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    list->ResourceBarrier(1, &b);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_start(rtv_heap);
    rtv.ptr += i * inc;
    float t = f / 60.0f;
    const float bg[4] = {0.10f + 0.10f * sinf(t), 0.12f, 0.20f + 0.10f * cosf(t), 1.0f};
    list->ClearRenderTargetView(rtv, bg, 0, nullptr);
    list->SetGraphicsRootSignature(root);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
    list->RSSetViewports(1, &vp);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    LONG x = (LONG)(W / 2 - 120 + 160 * sinf(t * 1.3f)), y = (LONG)(H / 2 - 90 + 100 * cosf(t * 0.9f));
    D3D12_RECT rect = {x, y, x + 240, y + 180};
    list->RSSetScissorRects(1, &rect);
    const float tint[4] = {0.95f, 0.55f + 0.4f * sinf(t * 2.0f), 0.10f, 1.0f};
    list->SetGraphicsRoot32BitConstants(0, 4, tint, 0);
    list->DrawInstanced(3, 1, 0, 0);
    b = transition(bufs[i], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    list->ResourceBarrier(1, &b);
    if (f >= 100 && f < 200) {
      d3dmtl_metalfx_fg_params fp = {};
      fp.version = D3DMTL_METALFX_VERSION;
      fp.flags = D3DMTL_MFX_FG_ENABLED | (f == 100 ? D3DMTL_MFX_RESET : 0);
      fp.depth = fg_depth;
      fp.motion = fg_motion;
      fp.render_w = W / 2;
      fp.render_h = H / 2;
      fp.mv_scale_x = W / 2;
      fp.mv_scale_y = H / 2;
      fp.frame_time_ms = 16.7f;
      fp.near_plane = 0.1f;
      fp.far_plane = 1000.0f;
      fp.fov_y = 1.0f;
      if (list->SetPrivateData(fg_guid, sizeof(fp), &fp) != S_OK) fg_refused++;
    }
    list->Close();

    ID3D12CommandList *lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    if (FAILED(sc->Present(1, 0))) present_fail++;
    queue->Signal(fence, ++fence_value);
    fence_at[i] = fence_value;
  }
  fence->SetEventOnCompletion(fence_value, nullptr);
  QueryPerformanceCounter(&t1);
  double ms = (t1.QuadPart - t0.QuadPart) * 1000.0 / freq.QuadPart;

  CHECK(present_fail == 0, "%u frames presented, %u Present failures", FRAMES, present_fail);
  CHECK(fg_refused == 0, "frame generation prepares accepted (%u refused)", fg_refused);
  CHECK(index_wrong == 0, "GetCurrentBackBufferIndex alternated correctly (%u wrong)", index_wrong);
  CHECK(fence->GetCompletedValue() == fence_value, "all frames completed on the GPU");
  printf("info: %.1f ms per frame (%.1f fps) with Present(1)\n", ms / FRAMES, FRAMES * 1000.0 / ms);
  {
    float t = (FRAMES - 1) / 60.0f;
    printf("info: last frame background should be B%d G%d R%d A255 (compare with the present probe)\n",
           (int)lroundf((0.20f + 0.10f * cosf(t)) * 255), (int)lroundf(0.12f * 255), (int)lroundf((0.10f + 0.10f * sinf(t)) * 255));
  }

  if (const char *hold = getenv("D3D12MTL_TEST_HOLD_MS")) {
    DWORD until = GetTickCount() + (DWORD)atoi(hold);
    while (GetTickCount() < until && IsWindow(hwnd)) { pump(); Sleep(15); }
  }

  for (UINT i = 0; i < N; i++) { bufs[i]->Release(); allocs[i]->Release(); }
  fg_depth->Release();
  fg_motion->Release();
  {

    IDXGISwapChain4 *sc4 = nullptr;
    HR(sc->QueryInterface(__uuidof(IDXGISwapChain4), (void **)&sc4));
    CHECK(SUCCEEDED(sc4->ResizeBuffers(0, W / 2, H / 2, DXGI_FORMAT_UNKNOWN, 0)), "ResizeBuffers through IDXGISwapChain4");
    sc4->Release();
    CHECK(SUCCEEDED(sc->ResizeBuffers(0, W, H, DXGI_FORMAT_UNKNOWN, 0)), "ResizeBuffers back");
  }
  {

    IDXGIOutput *out = nullptr;
    IDXGIOutput6 *out6 = nullptr;
    DXGI_OUTPUT_DESC1 od = {};
    if (SUCCEEDED(adapter->EnumOutputs(0, &out)) && SUCCEEDED(out->QueryInterface(__uuidof(IDXGIOutput6), (void **)&out6))) {
      out6->GetDesc1(&od);
      out6->Release();
    }
    if (out) out->Release();
    const bool hdr = od.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    printf("info: output colour space %d, %u bits, max %.0f nits\n", (int)od.ColorSpace, od.BitsPerColor, od.MaxLuminance);
    HR(sc->ResizeBuffers(0, W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, 0));
    UINT s10 = 0, sc_rgb = 0, sdr = 0;
    sc->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, &s10);
    sc->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, &sc_rgb);
    sc->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, &sdr);
    CHECK(sdr && !!s10 == hdr && !!sc_rgb == hdr, "colour spaces on FP16: SDR %u, HDR10 %u, scRGB %u (HDR screen %d)", sdr, s10, sc_rgb, hdr);
    if (hdr) {
      CHECK(SUCCEEDED(sc->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)), "SetColorSpace1 HDR10");
      CHECK(SUCCEEDED(sc->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709)), "SetColorSpace1 scRGB");
    }
    CHECK(SUCCEEDED(sc->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709)), "SetColorSpace1 SDR");
    HR(sc->ResizeBuffers(0, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 0));
  }
  list->Release();
  fence->Release();
  rtv_heap->Release();
  pso->Release();
  root->Release();
  sc->Release();
  queue->Release();
  dev->Release();
  adapter->Release();
  factory->Release();
  if (IsWindow(hwnd)) DestroyWindow(hwnd);

  printf("%s (%d failure%s)\n", failures ? "M1c window FAILED" : "M1c window passed", failures, failures == 1 ? "" : "s");
  return failures ? 1 : 0;
}
