#include "test_common.hpp"
#include "constdiv_cs.h"

#include <cstdint>

int main() {

  const uint64_t calls0 = d3d12mtl_debug_backend_calls();
  HRESULT hr_probe = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), nullptr);
  CHECK(hr_probe == S_FALSE, "MUL-01: D3D12CreateDevice(ppDevice=nullptr) -> S_FALSE (%#x)", (unsigned)hr_probe);
  CHECK(d3d12mtl_debug_backend_calls() == calls0, "MUL-01: null probe made 0 backend calls (%llu vs %llu)",
        (unsigned long long)d3d12mtl_debug_backend_calls(), (unsigned long long)calls0);

  Gpu g;
  HR(g.init());

  ID3D12Device *dev2 = nullptr;
  HR(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void **)&dev2));
  CHECK(dev2 == g.dev, "MUL-01: second D3D12CreateDevice returns live singleton (%p == %p)", (void *)dev2, (void *)g.dev);
  if (dev2) dev2->Release();

  {
    static constexpr GUID kClsidSdk = {0x7cda6aca, 0xa03e, 0x49c8, {0x94, 0x58, 0x03, 0x34, 0xd2, 0x0e, 0x07, 0xce}};
    static constexpr GUID kClsidFac = {0x114863bf, 0xc386, 0x4aee, {0xb3, 0x9d, 0x8f, 0x0b, 0xbb, 0x06, 0x29, 0x55}};
    ID3D12SDKConfiguration1 *cfg1 = nullptr;
    HRESULT hr_cfg = D3D12GetInterface(kClsidSdk, __uuidof(ID3D12SDKConfiguration1), (void **)&cfg1);
    CHECK(SUCCEEDED(hr_cfg) && cfg1 != nullptr, "P1.2: D3D12GetInterface(ID3D12SDKConfiguration1) ok (%#x)", (unsigned)hr_cfg);
    ID3D12DeviceFactory *fac = nullptr;
    if (cfg1) {
      CHECK(cfg1->SetSDKVersion(619, ".\\D3D12\\") == S_OK, "P1.2: SetSDKVersion(619) ok");
      HRESULT hr_f = cfg1->CreateDeviceFactory(619, ".\\D3D12\\", __uuidof(ID3D12DeviceFactory), (void **)&fac);
      CHECK(SUCCEEDED(hr_f) && fac != nullptr, "P1.2: CreateDeviceFactory ok (%#x)", (unsigned)hr_f);
      cfg1->FreeUnusedSDKs();
      cfg1->Release();
    }
    if (fac) {
      ID3D12Device *fdev = nullptr;
      CHECK(fac->CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), (void **)&fdev) == S_OK && fdev == g.dev,
            "P1.2: ID3D12DeviceFactory::CreateDevice returns singleton (%p == %p)", (void *)fdev, (void *)g.dev);
      if (fdev) fdev->Release();
      fac->Release();
    }
    ID3D12DeviceFactory *fac2 = nullptr;
    CHECK(D3D12GetInterface(kClsidFac, __uuidof(ID3D12DeviceFactory), (void **)&fac2) == S_OK && fac2 != nullptr,
          "P1.2: D3D12GetInterface(CLSID_D3D12DeviceFactory) ok");
    if (fac2) fac2->Release();
  }

  const UINT N = 4096;
  D3D12_DESCRIPTOR_RANGE ranges[2] = {};
  ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
  ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1};
  D3D12_ROOT_PARAMETER param = {};
  param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  param.DescriptorTable = {2, ranges};
  D3D12_ROOT_SIGNATURE_DESC rsd = {1, &param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ID3D12RootSignature *root = make_root_signature(g.dev, rsd);
  CHECK(root != nullptr, "MUL-03: root signature created");

  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
  cd.pRootSignature = root;
  cd.CS = {constdiv_cs, constdiv_cs_len};
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&pso));

  ID3D12Resource *in_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, N * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *out_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, N * 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *rb_buf = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, N * 16, D3D12_RESOURCE_STATE_COPY_DEST);

  uint32_t *in_p = nullptr;
  HR(in_buf->Map(0, nullptr, (void **)&in_p));
  for (UINT i = 0; i < N; i++) in_p[i] = i + 1;
  in_buf->Unmap(0, nullptr);

  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ID3D12DescriptorHeap *heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap));
  UINT inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

  D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
  srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  srv.Buffer.NumElements = N;
  srv.Buffer.StructureByteStride = 4;
  D3D12_CPU_DESCRIPTOR_HANDLE ch = cpu_start(heap);
  g.dev->CreateShaderResourceView(in_buf, &srv, ch);

  D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
  uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  uav.Buffer.NumElements = N;
  uav.Buffer.StructureByteStride = 16;
  ch.ptr += inc;
  g.dev->CreateUnorderedAccessView(out_buf, nullptr, &uav, ch);

  D3D12_HEAP_PROPERTIES def_hp = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 64, 64, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ID3D12Resource *rt = nullptr;
  HR(g.dev->CreateCommittedResource(&def_hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&rt));
  D3D12_DESCRIPTOR_HEAP_DESC rhd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ID3D12DescriptorHeap *rheap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&rhd, __uuidof(ID3D12DescriptorHeap), (void **)&rheap));
  D3D12_RENDER_TARGET_VIEW_DESC rtvd = {};
  rtvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
  rtvd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
  g.dev->CreateRenderTargetView(rt, &rtvd, cpu_start(rheap));

  g.begin();
  const float clr[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  g.list->ClearRenderTargetView(cpu_start(rheap), clr, 0, nullptr);
  g.list->SetPipelineState(pso);
  g.list->SetComputeRootSignature(root);
  g.list->SetDescriptorHeaps(1, &heap);
  g.list->SetComputeRootDescriptorTable(0, gpu_start(heap));
  g.list->Dispatch(N / 64, 1, 1);
  D3D12_RESOURCE_BARRIER bar = transition(out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g.list->ResourceBarrier(1, &bar);
  g.list->CopyBufferRegion(rb_buf, 0, out_buf, 0, N * 16);
  g.submit_and_wait();

  uint32_t *out_p = nullptr;
  HR(rb_buf->Map(0, nullptr, (void **)&out_p));
  UINT bad = 0;
  uint32_t first_d = 0, first_got = 0, first_exp = 0;
  for (UINT i = 0; i < N; i++) {
    uint32_t d = i + 1;
    int32_t sd = (int32_t)d;
    uint32_t euq = 0xfffffffeu / d;
    uint32_t eur = 0xfffffffeu % d;
    uint32_t esq = (uint32_t)((int32_t)(-2) / sd);
    uint32_t esr = (uint32_t)((int32_t)(-2) % sd);
    if (out_p[i * 4 + 0] != euq || out_p[i * 4 + 1] != eur || out_p[i * 4 + 2] != esq || out_p[i * 4 + 3] != esr) {
      if (!bad) { first_d = d; first_got = out_p[i * 4 + 0]; first_exp = euq; }
      bad++;
    }
  }
  CHECK(bad == 0, "MUL-03: 0/%u wrong 32-bit const dividends (div3: got=%#x exp=%#x; first_bad d=%u got=%#x exp=%#x)",
        N, out_p[2 * 4 + 0], 0xfffffffeu / 3u, first_d, first_got, first_exp);
  rb_buf->Unmap(0, nullptr);

  rheap->Release();
  rt->Release();
  heap->Release();
  rb_buf->Release();
  out_buf->Release();
  in_buf->Release();
  pso->Release();
  root->Release();
  CHECK(g.release() == 0, "device released cleanly (including residency heartbeat teardown)");
  return finish("m4_constdiv");
}
