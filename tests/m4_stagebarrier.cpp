#include "test_common.hpp"
#include "fullscreen_ps.h"
#include "fullscreen_vs.h"
#include "listinc_cs.h"
#include "texture_ps.h"
#include "texture_vs.h"
#include "uavread_cs.h"

static uint32_t cpu_step(uint32_t v, uint32_t k) {
  for (uint32_t j = 0; j < 16; j++) v = v * 3u + k + j;
  return v;
}

static D3D12_RESOURCE_BARRIER uav_barrier(ID3D12Resource *r) {
  D3D12_RESOURCE_BARRIER x = {};
  x.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  x.UAV.pResource = r;
  return x;
}

int main() {
  Gpu g;
  HR(g.init());

  D3D12_ROOT_PARAMETER crp[3] = {};
  crp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  crp[0].Constants = {0, 0, 2};
  crp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  crp[1].Descriptor = {0, 0};
  crp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  crp[2].Descriptor = {1, 0};
  ID3D12RootSignature *cs_root = make_root_signature(g.dev, {3, crp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_COMPUTE_PIPELINE_STATE_DESC cpd = {};
  cpd.pRootSignature = cs_root;
  cpd.CS = {listinc_cs, listinc_cs_len};
  ID3D12PipelineState *cs_inc = nullptr;
  HR(g.dev->CreateComputePipelineState(&cpd, __uuidof(ID3D12PipelineState), (void **)&cs_inc));

  D3D12_DESCRIPTOR_RANGE srv_rng = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
  D3D12_ROOT_PARAMETER urp[2] = {};
  urp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  urp[0].DescriptorTable = {1, &srv_rng};
  urp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  urp[1].Descriptor = {0, 0};
  ID3D12RootSignature *uavread_root = make_root_signature(g.dev, {2, urp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  cpd.pRootSignature = uavread_root;
  cpd.CS = {uavread_cs, uavread_cs_len};
  ID3D12PipelineState *cs_uavread = nullptr;
  HR(g.dev->CreateComputePipelineState(&cpd, __uuidof(ID3D12PipelineState), (void **)&cs_uavread));

  D3D12_ROOT_PARAMETER frp = {};
  frp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  frp.Constants = {0, 0, 4};
  ID3D12RootSignature *fs_root = make_root_signature(g.dev, {1, &frp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd = {};
  gpd.pRootSignature = fs_root;
  gpd.VS = {fullscreen_vs, fullscreen_vs_len};
  gpd.PS = {fullscreen_ps, fullscreen_ps_len};
  gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  gpd.SampleMask = UINT_MAX;
  gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  gpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  gpd.NumRenderTargets = 1;
  gpd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  gpd.SampleDesc.Count = 1;
  ID3D12PipelineState *pso_solid = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&gpd, __uuidof(ID3D12PipelineState), (void **)&pso_solid));

  D3D12_STATIC_SAMPLER_DESC ss = {};
  ss.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
  ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  D3D12_ROOT_PARAMETER trp = {};
  trp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  trp.DescriptorTable = {1, &srv_rng};
  trp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  ID3D12RootSignature *tex_root = make_root_signature(g.dev, {1, &trp, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  gpd.pRootSignature = tex_root;
  gpd.VS = {texture_vs, texture_vs_len};
  gpd.PS = {texture_ps, texture_ps_len};
  ID3D12PipelineState *pso_tex = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&gpd, __uuidof(ID3D12PipelineState), (void **)&pso_tex));

  D3D12_DESCRIPTOR_HEAP_DESC rhd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4};
  ID3D12DescriptorHeap *rtv_heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&rhd, __uuidof(ID3D12DescriptorHeap), (void **)&rtv_heap));
  const UINT rtv_inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  auto rtv_at = [&](UINT i) { D3D12_CPU_DESCRIPTOR_HANDLE h = cpu_start(rtv_heap); h.ptr += (SIZE_T)i * rtv_inc; return h; };

  D3D12_DESCRIPTOR_HEAP_DESC shd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ID3D12DescriptorHeap *srv_heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&shd, __uuidof(ID3D12DescriptorHeap), (void **)&srv_heap));
  D3D12_DESCRIPTOR_HEAP_DESC uhd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
  ID3D12DescriptorHeap *cpu_heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&uhd, __uuidof(ID3D12DescriptorHeap), (void **)&cpu_heap));
  const UINT srv_inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  auto cpu_at = [&](ID3D12DescriptorHeap *hp, UINT i) { D3D12_CPU_DESCRIPTOR_HANDLE h = cpu_start(hp); h.ptr += (SIZE_T)i * srv_inc; return h; };
  auto gpu_at = [&](ID3D12DescriptorHeap *hp, UINT i) { D3D12_GPU_DESCRIPTOR_HANDLE h = gpu_start(hp); h.ptr += (UINT64)i * srv_inc; return h; };

  D3D12_HEAP_PROPERTIES hp_def = {D3D12_HEAP_TYPE_DEFAULT};
  const UINT W = 64, H = 64;
  auto make_tex2d = [&](DXGI_FORMAT fmt, UINT w, UINT h, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES st) -> ID3D12Resource * {
    D3D12_RESOURCE_DESC d = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, fmt, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, fl};
    ID3D12Resource *r = nullptr;
    g.dev->CreateCommittedResource(&hp_def, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, __uuidof(ID3D12Resource), (void **)&r);
    return r;
  };
  ID3D12Resource *rt0 = make_tex2d(DXGI_FORMAT_R8G8B8A8_UNORM, W, H, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
  ID3D12Resource *rt1 = make_tex2d(DXGI_FORMAT_R8G8B8A8_UNORM, W, H, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
  ID3D12Resource *tex_u32 = make_tex2d(DXGI_FORMAT_R32_UINT, W, H, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  ID3D12Resource *tex_f16 = make_tex2d(DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  ID3D12Resource *tex_u8  = make_tex2d(DXGI_FORMAT_R8G8B8A8_UNORM, W, H, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  D3D12_RESOURCE_DESC d3 = {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 0, 16, 16, 8, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  ID3D12Resource *tex_3d = nullptr;
  HR(g.dev->CreateCommittedResource(&hp_def, D3D12_HEAP_FLAG_NONE, &d3, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, __uuidof(ID3D12Resource), (void **)&tex_3d));

  g.dev->CreateRenderTargetView(rt0, nullptr, rtv_at(0));
  g.dev->CreateRenderTargetView(rt1, nullptr, rtv_at(1));

  const UINT N = 16384;
  ID3D12Resource *bufA = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *bufB = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *bufOut = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 64 * 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *up = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, N * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, 256 * 1024, D3D12_RESOURCE_STATE_COPY_DEST);

  D3D12_UNORDERED_ACCESS_VIEW_DESC uvd = {};
  uvd.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
  uvd.Format = DXGI_FORMAT_R32_UINT;
  g.dev->CreateUnorderedAccessView(tex_u32, nullptr, &uvd, cpu_at(cpu_heap, 0));
  g.dev->CreateUnorderedAccessView(tex_u32, nullptr, &uvd, cpu_at(srv_heap, 0));
  uvd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  g.dev->CreateUnorderedAccessView(tex_f16, nullptr, &uvd, cpu_at(cpu_heap, 1));
  g.dev->CreateUnorderedAccessView(tex_f16, nullptr, &uvd, cpu_at(srv_heap, 1));
  uvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  g.dev->CreateUnorderedAccessView(tex_u8, nullptr, &uvd, cpu_at(cpu_heap, 2));
  g.dev->CreateUnorderedAccessView(tex_u8, nullptr, &uvd, cpu_at(srv_heap, 2));
  uvd.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
  uvd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  uvd.Texture3D = {0, 0, 8};
  g.dev->CreateUnorderedAccessView(tex_3d, nullptr, &uvd, cpu_at(cpu_heap, 3));
  g.dev->CreateUnorderedAccessView(tex_3d, nullptr, &uvd, cpu_at(srv_heap, 3));
  uvd = {};
  uvd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  uvd.Format = DXGI_FORMAT_R32_UINT;
  uvd.Buffer = {0, N, 0, 0, D3D12_BUFFER_UAV_FLAG_NONE};
  g.dev->CreateUnorderedAccessView(bufA, nullptr, &uvd, cpu_at(cpu_heap, 4));
  g.dev->CreateUnorderedAccessView(bufA, nullptr, &uvd, cpu_at(srv_heap, 4));

  D3D12_SHADER_RESOURCE_VIEW_DESC svd = {};
  svd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  svd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  svd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  svd.Texture2D.MipLevels = 1;
  g.dev->CreateShaderResourceView(tex_u8, &svd, cpu_at(srv_heap, 8));
  g.dev->CreateShaderResourceView(rt1, &svd, cpu_at(srv_heap, 9));

  D3D12_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
  D3D12_RECT sc = {0, 0, (LONG)W, (LONG)H};
  const float red[4] = {1, 0, 0, 1}, green[4] = {0, 1, 0, 1}, blue[4] = {0, 0, 1, 1};

  {
    g.begin();
    ID3D12DescriptorHeap *heaps[1] = {srv_heap};
    g.list->SetDescriptorHeaps(1, heaps);
    const UINT u0[4] = {0, 0, 0, 0}, uval[4] = {0x12345678u, 0, 0, 0};
    const float fval[4] = {1.0f, 0.5f, 0.25f, 1.0f};
    g.list->ClearUnorderedAccessViewUint(gpu_at(srv_heap, 0), cpu_at(cpu_heap, 0), tex_u32, u0, 0, nullptr);
    g.list->ClearUnorderedAccessViewUint(gpu_at(srv_heap, 0), cpu_at(cpu_heap, 0), tex_u32, uval, 0, nullptr);
    g.list->ClearUnorderedAccessViewFloat(gpu_at(srv_heap, 1), cpu_at(cpu_heap, 1), tex_f16, fval, 0, nullptr);
    g.list->ClearUnorderedAccessViewFloat(gpu_at(srv_heap, 3), cpu_at(cpu_heap, 3), tex_3d, fval, 0, nullptr);
    D3D12_RESOURCE_BARRIER uavb = uav_barrier(nullptr);
    g.list->ResourceBarrier(1, &uavb);
    D3D12_RESOURCE_BARRIER bs[3] = {
        transition(tex_u32, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
        transition(tex_f16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
        transition(tex_3d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
    };
    g.list->ResourceBarrier(3, bs);
    D3D12_TEXTURE_COPY_LOCATION d0 = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}}, s0 = {tex_u32, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    d0.PlacedFootprint = {0, {DXGI_FORMAT_R32_UINT, W, H, 1, 256}};
    g.list->CopyTextureRegion(&d0, 0, 0, 0, &s0, nullptr);
    D3D12_TEXTURE_COPY_LOCATION d1 = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}}, s1 = {tex_f16, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    d1.PlacedFootprint = {32768, {DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, 1, 512}};
    g.list->CopyTextureRegion(&d1, 0, 0, 0, &s1, nullptr);
    D3D12_TEXTURE_COPY_LOCATION d2 = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}}, s2 = {tex_3d, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    d2.PlacedFootprint = {98304, {DXGI_FORMAT_R16G16B16A16_FLOAT, 16, 16, 8, 256}};
    g.list->CopyTextureRegion(&d2, 0, 0, 0, &s2, nullptr);
    D3D12_RESOURCE_BARRIER bs2[3] = {
        transition(tex_u32, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        transition(tex_f16, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        transition(tex_3d, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
    };
    g.list->ResourceBarrier(3, bs2);
    g.submit_and_wait();

    uint8_t *m = nullptr;
    HR(rb->Map(0, nullptr, (void **)&m));
    uint32_t bad_u32 = 0, bad_f16 = 0, bad_3d = 0;
    for (UINT y = 0; y < H; y++)
      for (UINT x = 0; x < W; x++) {
        uint32_t v = *reinterpret_cast<uint32_t *>(m + y * 256 + x * 4);
        if (v != 0x12345678u) bad_u32++;
        const uint16_t *h4 = reinterpret_cast<uint16_t *>(m + 32768 + y * 512 + x * 8);
        if (h4[0] != 0x3C00 || h4[1] != 0x3800 || h4[2] != 0x3400 || h4[3] != 0x3C00) bad_f16++;
      }
    for (UINT z = 0; z < 8; z++)
      for (UINT y = 0; y < 16; y++)
        for (UINT x = 0; x < 16; x++) {
          const uint16_t *h4 = reinterpret_cast<uint16_t *>(m + 98304 + (z * 16 + y) * 256 + x * 8);
          if (h4[0] != 0x3C00 || h4[1] != 0x3800 || h4[2] != 0x3400 || h4[3] != 0x3C00) bad_3d++;
        }
    rb->Unmap(0, nullptr);
    CHECK(bad_u32 == 0 && bad_f16 == 0 && bad_3d == 0, "ClearUAV CS textures: bad u32=%u f16=%u 3d=%u", bad_u32, bad_f16, bad_3d);
  }

  {
    uint32_t *up_p = nullptr;
    HR(up->Map(0, nullptr, (void **)&up_p));
    for (UINT i = 0; i < N; i++) up_p[i] = i + 1u;
    up->Unmap(0, nullptr);

    g.begin();
    ID3D12DescriptorHeap *heaps[1] = {srv_heap};
    g.list->SetDescriptorHeaps(1, heaps);
    D3D12_RESOURCE_BARRIER b = transition(bufA, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
    g.list->ResourceBarrier(1, &b);
    g.list->CopyBufferRegion(bufA, 0, up, 0, N * 4);
    b = transition(bufA, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g.list->ResourceBarrier(1, &b);
    g.list->SetComputeRootSignature(cs_root);
    g.list->SetPipelineState(cs_inc);
    for (UINT step = 0; step < 6; step++) {
      UINT k[2] = {step + 1u, N};
      g.list->SetComputeRoot32BitConstants(0, 2, k, 0);
      g.list->SetComputeRootUnorderedAccessView(1, (step & 1 ? bufB : bufA)->GetGPUVirtualAddress());
      g.list->SetComputeRootUnorderedAccessView(2, (step & 1 ? bufA : bufB)->GetGPUVirtualAddress());
      g.list->Dispatch(N / 64, 1, 1);

      D3D12_RESOURCE_BARRIER fb = transition(rt1, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      g.list->ResourceBarrier(1, &fb);
      D3D12_RESOURCE_BARRIER ub = uav_barrier(nullptr);
      g.list->ResourceBarrier(1, &ub);
      fb = transition(rt1, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      g.list->ResourceBarrier(1, &fb);
    }

    b = transition(bufA, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b);
    g.list->CopyBufferRegion(rb, 0, bufA, 0, N * 4);
    b = transition(bufA, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g.list->ResourceBarrier(1, &b);
    UINT k7[2] = {99u, N};
    g.list->SetComputeRoot32BitConstants(0, 2, k7, 0);
    g.list->SetComputeRootUnorderedAccessView(1, bufB->GetGPUVirtualAddress());
    g.list->SetComputeRootUnorderedAccessView(2, bufA->GetGPUVirtualAddress());
    g.list->Dispatch(N / 64, 1, 1);
    D3D12_RESOURCE_BARRIER ub = uav_barrier(bufA);
    g.list->ResourceBarrier(1, &ub);
    const UINT clr[4] = {0x5A5A5A5Au, 0, 0, 0};
    g.list->ClearUnorderedAccessViewUint(gpu_at(srv_heap, 4), cpu_at(cpu_heap, 4), bufA, clr, 0, nullptr);
    b = transition(bufA, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b);
    g.list->CopyBufferRegion(rb, N * 4, bufA, 0, N * 4);
    b = transition(bufA, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g.list->ResourceBarrier(1, &b);
    g.submit_and_wait();

    uint32_t *m = nullptr;
    HR(rb->Map(0, nullptr, (void **)&m));
    uint32_t bad_chain = 0, bad_waw = 0;
    for (UINT i = 0; i < N; i++) {
      uint32_t idx = i;
      uint32_t want = (idx + 1u);

      for (UINT s = 0; s < 6; s++) want = cpu_step(want, s + 1u);
      if (m[i] != want) bad_chain++;
      if (m[N + i] != 0x5A5A5A5Au) bad_waw++;
    }
    rb->Unmap(0, nullptr);
    CHECK(bad_chain == 0 && bad_waw == 0, "compute chain + WAW Blit ClearUAV: bad_chain=%u bad_waw=%u", bad_chain, bad_waw);
  }

  {
    g.begin();
    ID3D12DescriptorHeap *heaps[1] = {srv_heap};
    g.list->SetDescriptorHeaps(1, heaps);

    D3D12_CPU_DESCRIPTOR_HANDLE r0 = rtv_at(0), r1 = rtv_at(1);
    g.list->SetGraphicsRootSignature(fs_root);
    g.list->SetPipelineState(pso_solid);
    g.list->OMSetRenderTargets(1, &r0, FALSE, nullptr);
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->SetGraphicsRoot32BitConstants(0, 4, red, 0);
    g.list->DrawInstanced(3, 1, 0, 0);

    UINT k[2] = {7u, N};
    g.list->SetComputeRootSignature(cs_root);
    g.list->SetPipelineState(cs_inc);
    g.list->SetComputeRoot32BitConstants(0, 2, k, 0);
    g.list->SetComputeRootUnorderedAccessView(1, bufA->GetGPUVirtualAddress());
    g.list->SetComputeRootUnorderedAccessView(2, bufB->GetGPUVirtualAddress());
    g.list->Dispatch(N / 64, 1, 1);

    g.list->SetGraphicsRootSignature(fs_root);
    g.list->SetPipelineState(pso_solid);
    g.list->OMSetRenderTargets(1, &r0, FALSE, nullptr);
    g.list->SetGraphicsRoot32BitConstants(0, 4, green, 0);
    g.list->DrawInstanced(3, 1, 0, 0);

    D3D12_RESOURCE_BARRIER b = transition(rt0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION d0 = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}}, s0 = {rt0, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    d0.PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, 256}};
    g.list->CopyTextureRegion(&d0, 0, 0, 0, &s0, nullptr);
    b = transition(rt0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g.list->ResourceBarrier(1, &b);

    g.list->ClearUnorderedAccessViewFloat(gpu_at(srv_heap, 2), cpu_at(cpu_heap, 2), tex_u8, blue, 0, nullptr);
    b = transition(tex_u8, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    g.list->ResourceBarrier(1, &b);
    g.list->SetGraphicsRootSignature(tex_root);
    g.list->SetPipelineState(pso_tex);
    g.list->OMSetRenderTargets(1, &r0, FALSE, nullptr);
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    g.list->SetGraphicsRootDescriptorTable(0, gpu_at(srv_heap, 8));
    g.list->DrawInstanced(3, 1, 0, 0);
    b = transition(tex_u8, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g.list->ResourceBarrier(1, &b);
    b = transition(rt0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b);
    d0.PlacedFootprint.Offset = 32768;
    g.list->CopyTextureRegion(&d0, 0, 0, 0, &s0, nullptr);
    b = transition(rt0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g.list->ResourceBarrier(1, &b);

    g.list->SetGraphicsRootSignature(fs_root);
    g.list->SetPipelineState(pso_solid);
    g.list->OMSetRenderTargets(1, &r1, FALSE, nullptr);
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    g.list->SetGraphicsRoot32BitConstants(0, 4, red, 0);
    g.list->DrawInstanced(3, 1, 0, 0);

    g.list->SetComputeRootSignature(cs_root);
    g.list->SetPipelineState(cs_inc);
    g.list->SetComputeRoot32BitConstants(0, 2, k, 0);
    g.list->SetComputeRootUnorderedAccessView(1, bufA->GetGPUVirtualAddress());
    g.list->SetComputeRootUnorderedAccessView(2, bufB->GetGPUVirtualAddress());
    g.list->Dispatch(N / 64, 1, 1);

    b = transition(rt1, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g.list->ResourceBarrier(1, &b);
    g.list->SetComputeRootSignature(uavread_root);
    g.list->SetPipelineState(cs_uavread);
    g.list->SetComputeRootDescriptorTable(0, gpu_at(srv_heap, 9));
    g.list->SetComputeRootUnorderedAccessView(1, bufOut->GetGPUVirtualAddress());
    g.list->Dispatch(1, 1, 1);
    b = transition(bufOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b);
    g.list->CopyBufferRegion(rb, 65536, bufOut, 0, 64 * 16);
    D3D12_RESOURCE_BARRIER restore[2] = {
        transition(bufOut, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        transition(rt1, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
    };
    g.list->ResourceBarrier(2, restore);
    g.submit_and_wait();

    uint8_t *m = nullptr;
    HR(rb->Map(0, nullptr, (void **)&m));
    UINT bad_t4 = 0, bad_t5 = 0, bad_t6 = 0;
    for (UINT y = 0; y < H; y++)
      for (UINT x = 0; x < W; x++) {
        const uint8_t *p4 = m + y * 256 + x * 4;
        if (p4[0] != 0 || p4[1] != 255 || p4[2] != 0) bad_t4++;
        const uint8_t *p5 = m + 32768 + y * 256 + x * 4;
        if (p5[0] != 0 || p5[1] != 0 || p5[2] != 255) bad_t5++;
      }
    const float *f6 = reinterpret_cast<const float *>(m + 65536);
    for (UINT i = 0; i < 64; i++)
      if (f6[i * 4 + 0] < 0.99f || f6[i * 4 + 1] > 0.01f || f6[i * 4 + 2] > 0.01f) bad_t6++;
    rb->Unmap(0, nullptr);
    CHECK(bad_t4 == 0 && bad_t5 == 0 && bad_t6 == 0, "stage barriers T4=%u T5=%u T6=%u", bad_t4, bad_t5, bad_t6);
  }

  {
    ID3D12CommandAllocator *alloc2 = nullptr;
    ID3D12GraphicsCommandList *list2 = nullptr;
    HR(g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&alloc2));
    HR(g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc2, nullptr, __uuidof(ID3D12GraphicsCommandList), (void **)&list2));
    HR(list2->Close());

    D3D12_CPU_DESCRIPTOR_HANDLE r0 = rtv_at(0);
    g.begin();
    g.list->SetGraphicsRootSignature(fs_root);
    g.list->SetPipelineState(pso_solid);
    g.list->OMSetRenderTargets(1, &r0, FALSE, nullptr);
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->SetGraphicsRoot32BitConstants(0, 4, red, 0);
    g.list->DrawInstanced(3, 1, 0, 0);
    HR(g.list->Close());

    HR(alloc2->Reset());
    HR(list2->Reset(alloc2, nullptr));
    UINT k[2] = {3u, N};
    list2->SetComputeRootSignature(cs_root);
    list2->SetPipelineState(cs_inc);
    list2->SetComputeRoot32BitConstants(0, 2, k, 0);
    list2->SetComputeRootUnorderedAccessView(1, bufA->GetGPUVirtualAddress());
    list2->SetComputeRootUnorderedAccessView(2, bufB->GetGPUVirtualAddress());
    list2->Dispatch(N / 64, 1, 1);

    list2->SetGraphicsRootSignature(fs_root);
    list2->SetPipelineState(pso_solid);
    list2->OMSetRenderTargets(1, &r0, FALSE, nullptr);
    list2->RSSetViewports(1, &vp);
    list2->RSSetScissorRects(1, &sc);
    list2->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list2->SetGraphicsRoot32BitConstants(0, 4, blue, 0);
    list2->DrawInstanced(3, 1, 0, 0);
    D3D12_RESOURCE_BARRIER b = transition(rt0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list2->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION d0 = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}}, s0 = {rt0, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    d0.PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, 256}};
    list2->CopyTextureRegion(&d0, 0, 0, 0, &s0, nullptr);
    HR(list2->Close());

    ID3D12CommandList *cls[2] = {g.list, list2};
    g.queue->ExecuteCommandLists(2, cls);
    HR(g.queue->Signal(g.fence, ++g.value));
    HR(g.fence->SetEventOnCompletion(g.value, nullptr));

    uint8_t *m = nullptr;
    HR(rb->Map(0, nullptr, (void **)&m));
    UINT bad_t7 = 0;
    for (UINT y = 0; y < H; y++)
      for (UINT x = 0; x < W; x++) {
        const uint8_t *p = m + y * 256 + x * 4;
        if (p[0] != 0 || p[1] != 0 || p[2] != 255) bad_t7++;
      }
    rb->Unmap(0, nullptr);
    CHECK(bad_t7 == 0, "cross-list producer barrier T7: bad=%u", bad_t7);

    D3D12_CPU_DESCRIPTOR_HANDLE r1 = rtv_at(1);
    g.begin();
    g.list->SetGraphicsRootSignature(fs_root);
    g.list->SetPipelineState(pso_solid);
    g.list->OMSetRenderTargets(1, &r1, FALSE, nullptr);
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->SetGraphicsRoot32BitConstants(0, 4, red, 0);
    g.list->DrawInstanced(3, 1, 0, 0);

    g.list->SetComputeRootSignature(cs_root);
    g.list->SetPipelineState(cs_inc);
    g.list->SetComputeRoot32BitConstants(0, 2, k, 0);
    g.list->SetComputeRootUnorderedAccessView(1, bufA->GetGPUVirtualAddress());
    g.list->SetComputeRootUnorderedAccessView(2, bufB->GetGPUVirtualAddress());
    g.list->Dispatch(N / 64, 1, 1);
    HR(g.list->Close());

    HR(alloc2->Reset());
    HR(list2->Reset(alloc2, nullptr));
    ID3D12DescriptorHeap *heaps8[1] = {srv_heap};
    list2->SetDescriptorHeaps(1, heaps8);

    D3D12_RESOURCE_BARRIER b8 = transition(rt1, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    list2->ResourceBarrier(1, &b8);
    list2->SetComputeRootSignature(uavread_root);
    list2->SetPipelineState(cs_uavread);
    list2->SetComputeRootDescriptorTable(0, gpu_at(srv_heap, 9));
    list2->SetComputeRootUnorderedAccessView(1, bufOut->GetGPUVirtualAddress());
    list2->Dispatch(1, 1, 1);
    b8 = transition(bufOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list2->ResourceBarrier(1, &b8);
    list2->CopyBufferRegion(rb, 0, bufOut, 0, 64 * 16);
    HR(list2->Close());

    g.queue->ExecuteCommandLists(2, cls);
    HR(g.queue->Signal(g.fence, ++g.value));
    HR(g.fence->SetEventOnCompletion(g.value, nullptr));
    HR(rb->Map(0, nullptr, (void **)&m));
    const float *f8 = reinterpret_cast<const float *>(m);
    UINT bad_t8 = 0;
    for (UINT i = 0; i < 64; i++)
      if (f8[i * 4 + 0] < 0.99f || f8[i * 4 + 1] > 0.01f || f8[i * 4 + 2] > 0.01f) bad_t8++;
    rb->Unmap(0, nullptr);
    CHECK(bad_t8 == 0, "list_merge compute continuation after overlapped Render T8: bad=%u", bad_t8);

    list2->Release();
    alloc2->Release();
  }

  {
    ID3D12Resource *ei_args = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 64, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource *ei_cnt  = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 64, D3D12_RESOURCE_STATE_COPY_DEST);
    uint8_t *um = nullptr;
    HR(up->Map(0, nullptr, (void **)&um));
    UINT draw_args[4] = {3, 1, 0, 0};
    UINT draw_cnt[1]  = {1};
    memcpy(um, draw_args, sizeof(draw_args));
    memcpy(um + 64, draw_cnt, sizeof(draw_cnt));
    up->Unmap(0, nullptr);

    D3D12_INDIRECT_ARGUMENT_DESC iad = {};
    iad.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
    D3D12_COMMAND_SIGNATURE_DESC csd = {};
    csd.ByteStride = 16;
    csd.NumArgumentDescs = 1;
    csd.pArgumentDescs = &iad;
    ID3D12CommandSignature *csig = nullptr;
    HR(g.dev->CreateCommandSignature(&csd, nullptr, __uuidof(ID3D12CommandSignature), (void **)&csig));

    D3D12_CPU_DESCRIPTOR_HANDLE r0 = rtv_at(0);
    ID3D12DescriptorHeap *heaps[1] = {srv_heap};
    g.begin();
    g.list->SetDescriptorHeaps(1, heaps);

    D3D12_RESOURCE_BARRIER init_b[1] = {transition(rt0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET)};
    g.list->ResourceBarrier(1, init_b);
    g.list->CopyBufferRegion(ei_args, 0, up, 0, 16);
    g.list->CopyBufferRegion(ei_cnt, 0, up, 64, 4);
    D3D12_RESOURCE_BARRIER ei_b[2] = {
        transition(ei_args, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT),
        transition(ei_cnt, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT),
    };
    g.list->ResourceBarrier(2, ei_b);

    UINT k[2] = {5u, N};
    g.list->SetComputeRootSignature(cs_root);
    g.list->SetPipelineState(cs_inc);
    g.list->SetComputeRoot32BitConstants(0, 2, k, 0);
    g.list->SetComputeRootUnorderedAccessView(1, bufA->GetGPUVirtualAddress());
    g.list->SetComputeRootUnorderedAccessView(2, bufB->GetGPUVirtualAddress());
    g.list->Dispatch(N / 64, 1, 1);
    D3D12_RESOURCE_BARRIER ub = uav_barrier(bufB);
    g.list->ResourceBarrier(1, &ub);
    g.list->ClearUnorderedAccessViewFloat(gpu_at(srv_heap, 2), cpu_at(cpu_heap, 2), tex_u8, green, 0, nullptr);
    D3D12_RESOURCE_BARRIER b = transition(tex_u8, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    g.list->ResourceBarrier(1, &b);
    g.list->SetGraphicsRootSignature(tex_root);
    g.list->SetPipelineState(pso_tex);
    g.list->OMSetRenderTargets(1, &r0, FALSE, nullptr);
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->SetGraphicsRootDescriptorTable(0, gpu_at(srv_heap, 8));
    g.list->DrawInstanced(3, 1, 0, 0);
    b = transition(tex_u8, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g.list->ResourceBarrier(1, &b);
    b = transition(rt0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION d0 = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}}, s0 = {rt0, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    d0.PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, 256}};
    g.list->CopyTextureRegion(&d0, 0, 0, 0, &s0, nullptr);
    b = transition(rt0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g.list->ResourceBarrier(1, &b);

    g.list->SetComputeRootSignature(cs_root);
    g.list->SetPipelineState(cs_inc);
    g.list->SetComputeRoot32BitConstants(0, 2, k, 0);
    g.list->SetComputeRootUnorderedAccessView(1, bufA->GetGPUVirtualAddress());
    g.list->SetComputeRootUnorderedAccessView(2, bufB->GetGPUVirtualAddress());
    g.list->Dispatch(N / 64, 1, 1);
    g.list->SetGraphicsRootSignature(fs_root);
    g.list->SetPipelineState(pso_solid);
    g.list->OMSetRenderTargets(1, &r0, FALSE, nullptr);
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    g.list->SetGraphicsRoot32BitConstants(0, 4, red, 0);
    g.list->ExecuteIndirect(csig, 1, ei_args, 0, ei_cnt, 0);
    b = transition(rt0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b);
    d0.PlacedFootprint.Offset = 32768;
    g.list->CopyTextureRegion(&d0, 0, 0, 0, &s0, nullptr);
    b = transition(rt0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g.list->ResourceBarrier(1, &b);

    g.list->DiscardResource(rt0, nullptr);
    g.list->SetGraphicsRootSignature(fs_root);
    g.list->SetPipelineState(pso_solid);
    g.list->OMSetRenderTargets(1, &r0, FALSE, nullptr);
    g.list->RSSetViewports(1, &vp);
    g.list->RSSetScissorRects(1, &sc);
    g.list->SetGraphicsRoot32BitConstants(0, 4, red, 0);
    g.list->DrawInstanced(3, 1, 0, 0);
    g.list->ClearRenderTargetView(r0, blue, 0, nullptr);
    b = transition(rt0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b);
    d0.PlacedFootprint.Offset = 65536;
    g.list->CopyTextureRegion(&d0, 0, 0, 0, &s0, nullptr);
    g.submit_and_wait();

    uint8_t *m = nullptr;
    HR(rb->Map(0, nullptr, (void **)&m));
    UINT bad_t9 = 0, bad_t10 = 0, bad_t11 = 0;
    for (UINT y = 0; y < H; y++)
      for (UINT x = 0; x < W; x++) {
        const uint8_t *p9  = m + y * 256 + x * 4;
        if (p9[0] != 0 || p9[1] != 255 || p9[2] != 0) bad_t9++;
        const uint8_t *p10 = m + 32768 + y * 256 + x * 4;
        if (p10[0] != 255 || p10[1] != 0 || p10[2] != 0) bad_t10++;
        const uint8_t *p11 = m + 65536 + y * 256 + x * 4;
        if (p11[0] != 0 || p11[1] != 0 || p11[2] != 255) bad_t11++;
      }
    rb->Unmap(0, nullptr);
    CHECK(bad_t9 == 0 && bad_t10 == 0 && bad_t11 == 0, "phase4 T9(frag_only)=%u T10(fuse_ei)=%u T11(tbdr_dc)=%u", bad_t9, bad_t10, bad_t11);

    csig->Release();
    ei_cnt->Release();
    ei_args->Release();
  }

  {
    ID3D12Resource *ei_dargs = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 512, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource *t12_src = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 24 * 64 * 4, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ID3D12Resource *t12_dst = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, 24 * 64 * 4, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

    uint8_t *um = nullptr;
    HR(up->Map(0, nullptr, (void **)&um));
    uint32_t *u32 = reinterpret_cast<uint32_t *>(um);
    for (UINT i = 0; i < 24 * 64; i++) u32[i] = 100u + i;
    const UINT one_args[3] = {1, 1, 1};
    const UINT zero_args[3] = {0, 0, 0};
    memcpy(um + 8192, one_args, sizeof(one_args));
    memcpy(um + 8224, zero_args, sizeof(zero_args));
    memset(um + 16384, 0, 24 * 64 * 4);
    up->Unmap(0, nullptr);

    D3D12_INDIRECT_ARGUMENT_DESC dad = {};
    dad.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    D3D12_COMMAND_SIGNATURE_DESC dsd = {};
    dsd.ByteStride = 12;
    dsd.NumArgumentDescs = 1;
    dsd.pArgumentDescs = &dad;
    ID3D12CommandSignature *dsig = nullptr;
    HR(g.dev->CreateCommandSignature(&dsd, nullptr, __uuidof(ID3D12CommandSignature), (void **)&dsig));

    g.begin();
    ID3D12DescriptorHeap *heaps[1] = {srv_heap};
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->CopyBufferRegion(t12_src, 0, up, 0, 24 * 64 * 4);
    g.list->CopyBufferRegion(t12_dst, 0, up, 16384, 24 * 64 * 4);
    D3D12_RESOURCE_BARRIER b12[2] = {
        transition(t12_src, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        transition(t12_dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
    };
    g.list->ResourceBarrier(2, b12);

    g.list->SetComputeRootSignature(cs_root);
    g.list->SetPipelineState(cs_inc);

    for (UINT r = 0; r < 16; r++) {
      const UINT64 slot = (UINT64)r * 16;
      g.list->CopyBufferRegion(ei_dargs, slot, up, 8192, 12);
      UINT k[2] = {r + 1u, 64u};
      g.list->SetComputeRoot32BitConstants(0, 2, k, 0);
      g.list->SetComputeRootUnorderedAccessView(1, t12_src->GetGPUVirtualAddress() + (UINT64)r * 256);
      g.list->SetComputeRootUnorderedAccessView(2, t12_dst->GetGPUVirtualAddress() + (UINT64)r * 256);
      g.list->ExecuteIndirect(dsig, 1, ei_dargs, slot, nullptr, 0);
      g.list->CopyBufferRegion(ei_dargs, slot, up, 8224, 12);
    }

    g.list->CopyBufferRegion(ei_dargs, 256, up, 8192, 12);
    D3D12_RESOURCE_BARRIER ab = transition(ei_dargs, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    g.list->ResourceBarrier(1, &ab);
    for (UINT r = 16; r < 24; r++) {
      UINT k[2] = {r + 1u, 64u};
      g.list->SetComputeRoot32BitConstants(0, 2, k, 0);
      g.list->SetComputeRootUnorderedAccessView(1, t12_src->GetGPUVirtualAddress() + (UINT64)r * 256);
      g.list->SetComputeRootUnorderedAccessView(2, t12_dst->GetGPUVirtualAddress() + (UINT64)r * 256);
      g.list->ExecuteIndirect(dsig, 1, ei_dargs, 256, nullptr, 0);
    }
    D3D12_RESOURCE_BARRIER rb12 = transition(t12_dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &rb12);
    g.list->CopyBufferRegion(rb, 0, t12_dst, 0, 24 * 64 * 4);

    D3D12_CPU_DESCRIPTOR_HANDLE r0 = rtv_at(0);
    D3D12_RESOURCE_BARRIER rt_b = transition(rt0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g.list->ResourceBarrier(1, &rt_b);
    UINT k13[2] = {7u, N};
    g.list->SetComputeRootSignature(cs_root);
    g.list->SetPipelineState(cs_inc);
    g.list->SetComputeRoot32BitConstants(0, 2, k13, 0);
    g.list->SetComputeRootUnorderedAccessView(1, bufA->GetGPUVirtualAddress());
    g.list->SetComputeRootUnorderedAccessView(2, bufB->GetGPUVirtualAddress());
    g.list->Dispatch(N / 64, 1, 1);
    D3D12_RESOURCE_BARRIER ub13 = uav_barrier(bufB);
    g.list->ResourceBarrier(1, &ub13);
    g.list->ClearUnorderedAccessViewFloat(gpu_at(srv_heap, 2), cpu_at(cpu_heap, 2), tex_u8, green, 0, nullptr);
    D3D12_RESOURCE_BARRIER tb13 = transition(tex_u8, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    g.list->ResourceBarrier(1, &tb13);

    g.list->OMSetRenderTargets(1, &r0, FALSE, nullptr);
    g.list->RSSetViewports(1, &vp);
    D3D12_RECT sc_l = {0, 0, (LONG)(W / 2), (LONG)H};
    D3D12_RECT sc_r = {(LONG)(W / 2), 0, (LONG)W, (LONG)H};
    g.list->RSSetScissorRects(1, &sc_l);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->SetGraphicsRootSignature(tex_root);
    g.list->SetPipelineState(pso_tex);
    g.list->SetGraphicsRootDescriptorTable(0, gpu_at(srv_heap, 8));
    g.list->DrawInstanced(3, 1, 0, 0);

    g.list->ResourceBarrier(1, &ub13);
    g.list->RSSetScissorRects(1, &sc_r);
    g.list->SetGraphicsRootSignature(fs_root);
    g.list->SetPipelineState(pso_solid);
    g.list->SetGraphicsRoot32BitConstants(0, 4, red, 0);
    g.list->DrawInstanced(3, 1, 0, 0);
    tb13 = transition(tex_u8, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g.list->ResourceBarrier(1, &tb13);
    rt_b = transition(rt0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &rt_b);
    D3D12_TEXTURE_COPY_LOCATION d13 = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}}, s13 = {rt0, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    d13.PlacedFootprint = {32768, {DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, 256}};
    g.list->CopyTextureRegion(&d13, 0, 0, 0, &s13, nullptr);
    g.submit_and_wait();

    uint8_t *m = nullptr;
    HR(rb->Map(0, nullptr, (void **)&m));
    const uint32_t *out12 = reinterpret_cast<const uint32_t *>(m);
    UINT bad_t12 = 0, bad_t13 = 0;
    for (UINT r = 0; r < 24; r++)
      for (UINT j = 0; j < 64; j++) {
        const UINT src_idx = r * 64 + (63u - j);
        if (out12[r * 64 + j] != cpu_step(100u + src_idx, r + 1u)) bad_t12++;
      }
    for (UINT y = 0; y < H; y++)
      for (UINT x = 0; x < W; x++) {
        const uint8_t *p = m + 32768 + y * 256 + x * 4;
        if (x < W / 2) {
          if (p[0] != 0 || p[1] != 255 || p[2] != 0) bad_t13++;
        } else {
          if (p[0] != 255 || p[1] != 0 || p[2] != 0) bad_t13++;
        }
      }
    rb->Unmap(0, nullptr);
    CHECK(bad_t12 == 0 && bad_t13 == 0, "wave2 T12(ei_disp_batch)=%u T13(keep_late_pass)=%u", bad_t12, bad_t13);

    dsig->Release();
    t12_dst->Release();
    t12_src->Release();
    ei_dargs->Release();
  }

  {
    D3D12_RESOURCE_DESC d3r = {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 0, 32, 32, 16, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0},
                               D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ID3D12Resource *rt_3d = nullptr;
    HR(g.dev->CreateCommittedResource(&hp_def, D3D12_HEAP_FLAG_NONE, &d3r, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      __uuidof(ID3D12Resource), (void **)&rt_3d));
    D3D12_RENDER_TARGET_VIEW_DESC rvd = {};
    rvd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    rvd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
    rvd.Texture3D = {0, 0, 16};
    g.dev->CreateRenderTargetView(rt_3d, &rvd, rtv_at(2));

    g.begin();
    const float c_init[4] = {1.0f, 0.0f, 0.5f, 1.0f};
    const float c_final[4] = {0.25f, 0.5f, 0.75f, 1.0f};

    g.list->ClearRenderTargetView(rtv_at(2), c_init, 0, nullptr);
    g.list->ClearRenderTargetView(rtv_at(2), c_final, 0, nullptr);
    D3D12_RESOURCE_BARRIER b14 = transition(rt_3d, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b14);
    D3D12_TEXTURE_COPY_LOCATION d14 = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
                                s14 = {rt_3d, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    d14.PlacedFootprint = {0, {DXGI_FORMAT_R16G16B16A16_FLOAT, 32, 32, 16, 256}};
    g.list->CopyTextureRegion(&d14, 0, 0, 0, &s14, nullptr);
    g.submit_and_wait();

    uint8_t *m = nullptr;
    HR(rb->Map(0, nullptr, (void **)&m));
    UINT bad_t14 = 0;
    for (UINT z = 0; z < 16; z++)
      for (UINT y = 0; y < 32; y++)
        for (UINT x = 0; x < 32; x++) {
          const uint16_t *h4 = reinterpret_cast<const uint16_t *>(m + (SIZE_T)(z * 32 + y) * 256 + x * 8);
          if (h4[0] != 0x3400 || h4[1] != 0x3800 || h4[2] != 0x3A00 || h4[3] != 0x3C00) bad_t14++;
        }
    rb->Unmap(0, nullptr);
    CHECK(bad_t14 == 0, "layered 3D RTV clear T14: bad=%u", bad_t14);
    rt_3d->Release();
  }

  rb->Release(); up->Release(); bufOut->Release(); bufB->Release(); bufA->Release();
  tex_3d->Release(); tex_u8->Release(); tex_f16->Release(); tex_u32->Release(); rt1->Release(); rt0->Release();
  cpu_heap->Release(); srv_heap->Release(); rtv_heap->Release();
  pso_tex->Release(); tex_root->Release(); pso_solid->Release(); fs_root->Release();
  cs_uavread->Release(); uavread_root->Release(); cs_inc->Release(); cs_root->Release();
  g.release();
  return finish("m4_stagebarrier");
}
