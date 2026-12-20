#include "test_common.hpp"
#include "atomic64ps_ps66.h"
#include "atomic64ps_vs.h"

#include <cstdlib>
#include <algorithm>
#include <chrono>
#include <vector>

static uint32_t hash32(uint32_t x) {
  x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
  return x;
}

int main() {
  const bool bench = std::getenv("D3D12MTL_BENCH_A64_PS") != nullptr;
  const UINT W = bench ? 512 : 16, H = bench ? 288 : 8, N = bench ? 16 : 64;
  std::vector<double> elapsed;
  Gpu g;
  HR(g.init());
  D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
  D3D12_ROOT_PARAMETER rp = {};
  rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  rp.DescriptorTable = {1, &range};
  ID3D12RootSignature *root = make_root_signature(g.dev, {1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
  pd.pRootSignature = root;
  pd.VS = {atomic64ps_vs, atomic64ps_vs_len};
  pd.PS = {atomic64ps_ps66, atomic64ps_ps66_len};
  pd.SampleMask = UINT_MAX;
  pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pd.NumRenderTargets = 0;
  pd.SampleDesc.Count = 1;
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso));
  D3D12_HEAP_PROPERTIES def = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, DXGI_FORMAT_R32G32_UINT, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  ID3D12Resource *tex = nullptr;
  HR(g.dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&tex));
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  D3D12_DESCRIPTOR_HEAP_DESC chd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
  ID3D12DescriptorHeap *heap = nullptr, *cheap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap));
  HR(g.dev->CreateDescriptorHeap(&chd, __uuidof(ID3D12DescriptorHeap), (void **)&cheap));
  g.dev->CreateUnorderedAccessView(tex, nullptr, nullptr, cpu_start(heap));
  g.dev->CreateUnorderedAccessView(tex, nullptr, nullptr, cpu_start(cheap));
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
  UINT64 total = 0;
  g.dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &total);
  ID3D12Resource *readback = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);

  std::vector<uint64_t> want(W * H);
  for (uint32_t i = 0; i < N; i++)
    for (uint32_t y = 0; y < H; y++)
      for (uint32_t x = 0; x < W; x++) {
        uint64_t v = ((uint64_t)(hash32(i * 131u + x * 7u + y * 977u) % 20u + 1u) << 32) | (uint64_t)(i + 1u);
        if (v > want[y * W + x]) want[y * W + x] = v;
      }
  UINT bad_px = 0, bad_hi = 0;
  uint64_t first_bad = 0, first_want = 0;
  for (int run = 0; run < 20; run++) {
    const auto start = std::chrono::steady_clock::now();
    g.begin();
    ID3D12DescriptorHeap *heaps[] = {heap};
    g.list->SetDescriptorHeaps(1, heaps);
    const UINT zero[4] = {};
    g.list->ClearUnorderedAccessViewUint(gpu_start(heap), cpu_start(cheap), tex, zero, 0, nullptr);
    D3D12_RESOURCE_BARRIER ub = {};
    ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    ub.UAV.pResource = tex;
    g.list->ResourceBarrier(1, &ub);
    g.list->SetPipelineState(pso);
    g.list->SetGraphicsRootSignature(root);
    g.list->SetGraphicsRootDescriptorTable(0, gpu_start(heap));
    g.list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
    D3D12_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
    g.list->RSSetViewports(1, &vp);
    D3D12_RECT sc = {0, 0, (LONG)W, (LONG)H};
    g.list->RSSetScissorRects(1, &sc);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->DrawInstanced(3, N, 0, 0);
    D3D12_RESOURCE_BARRIER b = transition(tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src = {tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    b = transition(tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g.list->ResourceBarrier(1, &b);
    g.submit_and_wait();
    if (bench && run >= 4)
      elapsed.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    uint8_t *m = nullptr;
    HR(readback->Map(0, nullptr, (void **)&m));
    for (UINT y = 0; y < H; y++)
      for (UINT x = 0; x < W; x++) {
        const uint32_t *p = reinterpret_cast<const uint32_t *>(m + fp.Offset + y * fp.Footprint.RowPitch + x * 8);
        uint64_t got = (uint64_t)p[1] << 32 | p[0];
        if (got >> 32 != want[y * W + x] >> 32) bad_hi++;
        if (got != want[y * W + x]) {
          if (!bad_px) { first_bad = got; first_want = want[y * W + x]; }
          bad_px++;
        }
      }
    readback->Unmap(0, nullptr);
  }
  if (bench) {
    std::sort(elapsed.begin(), elapsed.end());
    const size_t mid = elapsed.size() / 2;
    printf("A64PS %ux%u x%u median_ms=%.4f bad64=%u bad_depth=%u\n",
           W, H, N, (elapsed[mid - 1] + elapsed[mid]) / 2, bad_px, bad_hi);
  }
  CHECK(bad_hi == 0, "pixel-shader 64-bit InterlockedMax, high word (depth), 20 runs x %u pixels: %u wrong", W * H, bad_hi);
  const bool rov = getenv("D3D12MTL_A64_ROV") && getenv("D3D12MTL_A64_ROV")[0] != '0';
  const bool fbf = getenv("D3D12MTL_A64_FBF") && getenv("D3D12MTL_A64_FBF")[0] != '0';
  if (rov || fbf)
    CHECK(bad_px == 0, "pixel-shader 64-bit InterlockedMax (%s), exact 64-bit value: %u of %u pixels differ (first got %016llx, want %016llx)",
          fbf ? "FBF" : "ROV", bad_px, 20 * W * H, (unsigned long long)first_bad, (unsigned long long)first_want);
  else
    printf("info: atomic emulation: %u of %u pixels differ in the low word (first got %016llx, want %016llx)\n", bad_px,
           20 * W * H, (unsigned long long)first_bad, (unsigned long long)first_want);
  readback->Release(); heap->Release(); cheap->Release(); tex->Release(); pso->Release(); root->Release();
  g.release();
  return finish("m4_atomic64ps");
}
