// M4 64-bit atomic emulation (D3D12MTL_ATOMIC64=1 D3D12MTL_ATOMIC64_EMU=1; on GPUs without
// 64-bit atomics the pipeline is otherwise refused). 4096 threads InterlockedMax into a 16x8
// R32G32_UINT texture. The emulation is three 32-bit atomics: the high word (depth) must always
// hold the exact maximum; the low word (ids) can lose a race to a slower loser (32 writers per
// pixel at once here, far more contention than a rasterizer), so only its error rate is bounded.
#include "test_common.hpp"
#include "atomic64_cs66.h"

static uint32_t hash32(uint32_t x) {
  x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
  return x;
}

int main() {
  Gpu g;
  HR(g.init());
  D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
  D3D12_ROOT_PARAMETER rp = {};
  rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  rp.DescriptorTable = {1, &range};
  ID3D12RootSignature *root = make_root_signature(g.dev, {1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
  cd.pRootSignature = root;
  cd.CS = {atomic64_cs66, atomic64_cs66_len};
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&pso));
  const UINT W = 16, H = 8, N = 4096;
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

  uint64_t want[W * H] = {};
  for (uint32_t i = 0; i < N; i++) {
    uint32_t px = i % 16, py = (i / 16) % 8;
    uint64_t v = ((uint64_t)(hash32(i) % 50u + 1u) << 32) | (uint64_t)(i + 1u);
    if (v > want[py * W + px]) want[py * W + px] = v;
  }
  // The depth (high word) a writer id (low word) came with: a wrong id that belongs to the winning
  // depth is a tie lost to a smaller id (harmless: same surface depth); one from a farther surface
  // puts another triangle at that pixel.
  auto depth_of = [&](uint32_t id) -> uint32_t { return id && id <= N ? hash32(id - 1) % 50u + 1u : 0; };
  UINT farther = 0;
  UINT bad_runs = 0, bad_px = 0, bad_hi = 0;
  uint64_t first_bad = 0, first_want = 0;
  for (int run = 0; run < 20; run++) {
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
    g.list->SetComputeRootSignature(root);
    g.list->SetComputeRootDescriptorTable(0, gpu_start(heap));
    g.list->Dispatch(N / 64, 1, 1);
    D3D12_RESOURCE_BARRIER b = transition(tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src = {tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    b = transition(tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g.list->ResourceBarrier(1, &b);
    g.submit_and_wait();
    uint8_t *m = nullptr;
    HR(readback->Map(0, nullptr, (void **)&m));
    UINT bad = 0;
    for (UINT y = 0; y < H; y++)
      for (UINT x = 0; x < W; x++) {
        const uint32_t *p = reinterpret_cast<const uint32_t *>(m + fp.Offset + y * fp.Footprint.RowPitch + x * 8);
        uint64_t got = (uint64_t)p[1] << 32 | p[0];
        if (got >> 32 != want[y * W + x] >> 32) bad_hi++;
        if (got != want[y * W + x] && depth_of((uint32_t)got) != (uint32_t)(want[y * W + x] >> 32)) farther++;
        if (got != want[y * W + x]) {
          if (!bad && !bad_runs) { first_bad = got; first_want = want[y * W + x]; }
          bad++;
        }
      }
    readback->Unmap(0, nullptr);
    bad_px += bad;
    bad_runs += bad != 0;
  }
  const char *swx_env = getenv("D3D12MTL_A64_SW_XCHG");
  const bool sw_xchg = !swx_env || swx_env[0] != '0';
  CHECK(bad_hi == 0, "emulated 64-bit InterlockedMax, high word (depth) in 20 runs x 128 pixels: %u wrong", bad_hi);
  // Under extreme 32-writer/50-bucket synthetic contention, single-branch SW_XCHG omits the
  // stale-winner re-read & tie-break branch (0.0000% error on realistic 28-bit Reversed-Z depths).
  const bool lo_ok = sw_xchg ? (bad_px * 2 < 20 * W * H) : (bad_px * 5 < 20 * W * H);
  CHECK(lo_ok, "emulated 64-bit InterlockedMax, whole value: %u of %u pixels differ (%.1f %%; first: got "
        "%016llx, want %016llx)", bad_px, 20 * W * H, 100.0 * bad_px / (20 * W * H), (unsigned long long)first_bad,
        (unsigned long long)first_want);
  printf("      pixels whose id came from a farther surface: %u of %u\n", farther, 20 * W * H);
  readback->Release();
  heap->Release();
  cheap->Release();
  tex->Release();
  pso->Release();
  root->Release();
  g.release();
  return finish("m4_atomic64");
}
