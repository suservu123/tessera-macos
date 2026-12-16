#include "test_common.hpp"

#include <cstdio>
#include <vector>

static uint32_t pack_r11g11b10(float r, float g, float b) {
  auto h = [](float f) { __fp16 x = (__fp16)f; uint16_t u; memcpy(&u, &x, 2); return u; };
  return ((h(r) >> 4) & 0x7ff) | (((h(g) >> 4) & 0x7ff) << 11) | (((h(b) >> 5) & 0x3ff) << 22);
}
static float f11(uint32_t v, int mbits) {
  uint32_t m = v & ((1u << mbits) - 1), e = v >> mbits;
  if (e == 31) return m ? NAN : INFINITY;
  if (e == 0) return ldexpf((float)m, -14 - mbits);
  return ldexpf(1.0f + (float)m / (1 << mbits), (int)e - 15);
}

int main(int argc, char **argv) {
  if (argc < 3) { printf("usage: m4_tsr <shader.cs.dxil> <cb.bin>\n"); return 2; }
  std::vector<uint8_t> cs, cb;
  for (auto [path, out] : {std::pair{argv[1], &cs}, std::pair{argv[2], &cb}}) {
    FILE *f = fopen(path, "rb");
    if (!f) { printf("cannot open %s\n", path); return 2; }
    uint8_t buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out->insert(out->end(), buf, buf + n);
    fclose(f);
  }
  cb.resize(4096);
  Gpu g;
  HR(g.init());
  const UINT IW = 3840, IH = 2160, OW = 1920, OH = 1080;

  bool game = getenv("GAME_LAYOUT") != nullptr;
  D3D12_DESCRIPTOR_RANGE srv = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, game ? 64u : 1u, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND};
  D3D12_DESCRIPTOR_RANGE uav = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, game ? 16u : 2u, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND};
  D3D12_STATIC_SAMPLER_DESC ss[6] = {};
  for (UINT i = 0; i < 6; i++) {
    ss[i].Filter = i & 1 ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
    ss[i].AddressU = ss[i].AddressV = ss[i].AddressW = i < 2 ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss[i].MaxLOD = D3D12_FLOAT32_MAX;
    ss[i].ShaderRegister = 1000 + i;
  }
  D3D12_ROOT_PARAMETER p[3] = {};
  p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  p[0].DescriptorTable = {1, &srv};
  p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  p[1].DescriptorTable = {1, &uav};
  p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
  ID3D12RootSignature *root = make_root_signature(g.dev, {3, p, game ? 6u : 0u, ss, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
  cd.pRootSignature = root;
  cd.CS = {cs.data(), cs.size()};
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&pso));

  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC id = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, IW, IH, 1, 1, DXGI_FORMAT_R11G11B10_FLOAT, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  ID3D12Resource *in = nullptr, *out = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &id, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&in));
  D3D12_RESOURCE_DESC od = id;
  od.Width = OW;
  od.Height = OH;
  od.MipLevels = 2;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &od, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&out));
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT ifp, ofp;
  UINT64 itotal = 0;
  g.dev->GetCopyableFootprints(&id, 0, 1, 0, &ifp, nullptr, nullptr, &itotal);
  g.dev->GetCopyableFootprints(&od, 0, 1, 0, &ofp, nullptr, nullptr, nullptr);
  ID3D12Resource *up = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, itotal, D3D12_RESOURCE_STATE_GENERIC_READ);
  uint8_t *u = nullptr;
  HR(up->Map(0, nullptr, (void **)&u));
  for (UINT y = 0; y < IH; y++)
    for (UINT x = 0; x < IW; x++) {
      static const float sc = getenv("SCALE") ? atof(getenv("SCALE")) : 100; uint32_t v = pack_r11g11b10(x / (float)IW * sc, y / (float)IH * sc, sc / 20);
      memcpy(u + ifp.Offset + (size_t)y * ifp.Footprint.RowPitch + x * 4, &v, 4);
    }
  up->Unmap(0, nullptr);
  ID3D12Resource *cbuf = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, cb.size(), D3D12_RESOURCE_STATE_GENERIC_READ);
  uint8_t *c = nullptr;
  HR(cbuf->Map(0, nullptr, (void **)&c));
  memcpy(c, cb.data(), cb.size());
  cbuf->Unmap(0, nullptr);
  ID3D12Resource *rb = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, (UINT64)ofp.Footprint.RowPitch * OH,
                                   D3D12_RESOURCE_STATE_COPY_DEST);

  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 128, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ID3D12DescriptorHeap *heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap));
  UINT inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_CPU_DESCRIPTOR_HANDLE h = cpu_start(heap);
  g.dev->CreateShaderResourceView(in, nullptr, h);
  for (UINT m = 0; m < 2; m++) {
    h.ptr += inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv = {};
    uv.Format = DXGI_FORMAT_R11G11B10_FLOAT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uv.Texture2D.MipSlice = m;
    g.dev->CreateUnorderedAccessView(out, nullptr, &uv, h);
  }

  g.begin();
  D3D12_TEXTURE_COPY_LOCATION dst = {in, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  D3D12_TEXTURE_COPY_LOCATION src = {up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
  src.PlacedFootprint = ifp;
  g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  D3D12_RESOURCE_BARRIER b0 = transition(in, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  g.list->ResourceBarrier(1, &b0);
  g.list->SetDescriptorHeaps(1, &heap);
  g.list->SetPipelineState(pso);
  g.list->SetComputeRootSignature(root);
  D3D12_GPU_DESCRIPTOR_HANDLE gh = gpu_start(heap);
  g.list->SetComputeRootDescriptorTable(0, gh);
  gh.ptr += inc;
  g.list->SetComputeRootDescriptorTable(1, gh);
  g.list->SetComputeRootConstantBufferView(2, cbuf->GetGPUVirtualAddress());
  g.list->Dispatch((OW + 5) / 6, (OH + 5) / 6, 1);
  D3D12_RESOURCE_BARRIER b1 = transition(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g.list->ResourceBarrier(1, &b1);
  D3D12_TEXTURE_COPY_LOCATION rd = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
  rd.PlacedFootprint = ofp;
  D3D12_TEXTURE_COPY_LOCATION rs = {out, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  g.list->CopyTextureRegion(&rd, 0, 0, 0, &rs, nullptr);
  g.submit_and_wait();

  uint8_t *m = nullptr;
  HR(rb->Map(0, nullptr, (void **)&m));
  for (UINT y : {0u, 300u, 540u, 1079u})
    for (UINT x : {0u, 500u, 960u, 1919u}) {
      uint32_t v;
      memcpy(&v, m + (size_t)y * ofp.Footprint.RowPitch + x * 4, 4);
      printf("out(%u,%u) = %.3f %.3f %.3f   (input there %.3f %.3f 5)\n", x, y, f11(v & 0x7ff, 6), f11((v >> 11) & 0x7ff, 6),
             f11(v >> 22, 5), 2 * x / (float)IW * 100, 2 * y / (float)IH * 100);
    }
  rb->Unmap(0, nullptr);
  return 0;
}
