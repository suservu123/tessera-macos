#include "test_common.hpp"
#include "nullread_cs.h"
#include "oob_cs.h"

#include <cstring>
#include <initializer_list>

int main() {
  Gpu g;
  HR(g.init());
  D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 6, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 6}};
  D3D12_ROOT_PARAMETER rp[2] = {};
  rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  rp[0].DescriptorTable = {2, ranges};
  rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  rp[1].Descriptor = {2, 0};
  D3D12_STATIC_SAMPLER_DESC ss = {};
  ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
  ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  ss.MaxLOD = D3D12_FLOAT32_MAX;
  ID3D12RootSignature *root = make_root_signature(g.dev, {2, rp, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
  cd.pRootSignature = root;
  cd.CS = {nullread_cs, nullread_cs_len};
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&pso));

  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ID3D12DescriptorHeap *heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap));
  UINT inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_CPU_DESCRIPTOR_HANDLE h = cpu_start(heap);
  auto srv = [&](D3D12_SRV_DIMENSION dim, DXGI_FORMAT f, UINT stride = 0, bool raw = false) {
    D3D12_SHADER_RESOURCE_VIEW_DESC v = {};
    v.Format = f;
    v.ViewDimension = dim;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (dim == D3D12_SRV_DIMENSION_BUFFER) {
      v.Buffer.NumElements = 16;
      v.Buffer.StructureByteStride = stride;
      v.Buffer.Flags = raw ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE;
    } else {
      v.Texture2D.MipLevels = 1;
    }
    g.dev->CreateShaderResourceView(nullptr, &v, h);
    h.ptr += inc;
  };
  srv(D3D12_SRV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R8G8B8A8_UNORM);
  srv(D3D12_SRV_DIMENSION_BUFFER, DXGI_FORMAT_R32G32B32A32_FLOAT);
  srv(D3D12_SRV_DIMENSION_BUFFER, DXGI_FORMAT_R32_TYPELESS, 0, true);
  srv(D3D12_SRV_DIMENSION_TEXTURECUBE, DXGI_FORMAT_R16G16B16A16_FLOAT);
  srv(D3D12_SRV_DIMENSION_TEXTURE3D, DXGI_FORMAT_R11G11B10_FLOAT);
  srv(D3D12_SRV_DIMENSION_BUFFER, DXGI_FORMAT_UNKNOWN, 4);
  D3D12_UNORDERED_ACCESS_VIEW_DESC u = {};
  u.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
  g.dev->CreateUnorderedAccessView(nullptr, nullptr, &u, h);
  h.ptr += inc;
  u.Format = DXGI_FORMAT_R32_UINT;
  u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  u.Buffer.NumElements = 16;
  g.dev->CreateUnorderedAccessView(nullptr, nullptr, &u, h);

  ID3D12Resource *ob = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 256, D3D12_RESOURCE_STATE_COPY_DEST);
  int bad = 0;
  uint32_t last[9] = {};
  for (int round = 0; round < 4; round++) {
    g.begin();
    g.list->SetDescriptorHeaps(1, &heap);
    g.list->SetPipelineState(pso);
    g.list->SetComputeRootSignature(root);
    g.list->SetComputeRootDescriptorTable(0, gpu_start(heap));
    g.list->SetComputeRootUnorderedAccessView(1, ob->GetGPUVirtualAddress());
    g.list->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER b = transition(ob, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b);
    g.list->CopyBufferRegion(rb, 0, ob, 0, 64);
    b = transition(ob, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g.list->ResourceBarrier(1, &b);
    g.submit_and_wait();
    uint32_t *m = nullptr;
    HR(rb->Map(0, nullptr, (void **)&m));
    memcpy(last, m, sizeof(last));
    rb->Unmap(0, nullptr);
    if (last[8] != 0x1234) bad++;
    for (int i = 0; i < 8; i++)
      if (last[i]) bad++;
  }
  CHECK(bad == 0, "null descriptors read 0: t2d %x buf %x raw %x cube %x 3d %x struct %x uav2d %x uavbuf %x, ran %x",
        last[0], last[1], last[2], last[3], last[4], last[5], last[6], last[7], last[8]);

  {
    D3D12_DESCRIPTOR_RANGE r2[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 3}};
    D3D12_ROOT_PARAMETER p2[2] = {};
    p2[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p2[0].DescriptorTable = {2, r2};
    p2[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p2[1].Descriptor = {1, 0};
    ID3D12RootSignature *root2 = make_root_signature(g.dev, {2, p2, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    D3D12_COMPUTE_PIPELINE_STATE_DESC c2 = {};
    c2.pRootSignature = root2;
    c2.CS = {oob_cs, oob_cs_len};
    ID3D12PipelineState *pso2 = nullptr;
    HR(g.dev->CreateComputePipelineState(&c2, __uuidof(ID3D12PipelineState), (void **)&pso2));

    ID3D12Resource *up = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint32_t *u = nullptr;
    HR(up->Map(0, nullptr, (void **)&u));
    for (int i = 0; i < 64; i++) u[i] = 0x100 + i;
    up->Unmap(0, nullptr);
    ID3D12Resource *data = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_COPY_DEST,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ID3D12Resource *wr = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_COPY_DEST,
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    D3D12_CPU_DESCRIPTOR_HANDLE h2 = cpu_start(heap);
    D3D12_SHADER_RESOURCE_VIEW_DESC v = {};
    v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Format = DXGI_FORMAT_R32_UINT;
    v.Buffer.NumElements = 4;
    g.dev->CreateShaderResourceView(data, &v, h2);
    h2.ptr += inc;
    v.Format = DXGI_FORMAT_R32_TYPELESS;
    v.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    g.dev->CreateShaderResourceView(data, &v, h2);
    h2.ptr += inc;
    v.Format = DXGI_FORMAT_UNKNOWN;
    v.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
    v.Buffer.StructureByteStride = 4;
    g.dev->CreateShaderResourceView(data, &v, h2);
    h2.ptr += inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv = {};
    uv.Format = DXGI_FORMAT_R32_UINT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uv.Buffer.NumElements = 4;
    g.dev->CreateUnorderedAccessView(wr, nullptr, &uv, h2);
    g.begin();
    g.list->CopyBufferRegion(data, 0, up, 0, 256);
    g.list->CopyBufferRegion(wr, 0, up, 0, 256);
    D3D12_RESOURCE_BARRIER bb[2] = {transition(data, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                                    transition(wr, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
    g.list->ResourceBarrier(2, bb);
    g.list->SetDescriptorHeaps(1, &heap);
    g.list->SetPipelineState(pso2);
    g.list->SetComputeRootSignature(root2);
    g.list->SetComputeRootDescriptorTable(0, gpu_start(heap));
    g.list->SetComputeRootUnorderedAccessView(1, ob->GetGPUVirtualAddress());
    g.list->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER b2[2] = {transition(ob, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                    transition(wr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE)};
    g.list->ResourceBarrier(2, b2);
    g.list->CopyBufferRegion(rb, 0, ob, 0, 16);
    g.list->CopyBufferRegion(rb, 64, wr, 0, 64);
    g.submit_and_wait();
    uint32_t *m = nullptr;
    HR(rb->Map(0, nullptr, (void **)&m));
    CHECK(m[0] == 0x102 && m[1] == 0 && m[2] == 0 && m[3] == 0,
          "reads past buffer views return 0: inside %#x, typed %#x, raw %#x, structured %#x", m[0], m[1], m[2], m[3]);
    CHECK(m[16 + 1] == 0xbeef && m[16 + 12] == 0x100 + 12, "writes past a buffer view are dropped: inside %#x, past it %#x (want %#x)",
          m[16 + 1], m[16 + 12], 0x100 + 12);
    rb->Unmap(0, nullptr);
    for (auto *o : {(IUnknown *)up, (IUnknown *)data, (IUnknown *)wr, (IUnknown *)pso2, (IUnknown *)root2}) o->Release();
  }

  for (auto *o : {(IUnknown *)ob, (IUnknown *)rb, (IUnknown *)heap, (IUnknown *)pso, (IUnknown *)root}) o->Release();
  CHECK(g.release() == 0, "device released");
  return finish("M3 null descriptors and robust buffers");
}
