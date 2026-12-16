#include "test_common.hpp"
#include "waveappend_cs66.h"

#include <vector>

static uint32_t hash32(uint32_t x) {
  x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
  return x;
}

int main() {
  Gpu g;
  HR(g.init());
  D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
  D3D12_ROOT_PARAMETER rp[2] = {};
  rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  rp[0].DescriptorTable = {1, &range};
  rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  rp[1].Constants = {0, 0, 2};
  ID3D12RootSignature *root = make_root_signature(g.dev, {2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
  cd.pRootSignature = root;
  cd.CS = {waveappend_cs66, waveappend_cs66_len};
  ID3D12PipelineState *pso = nullptr;
  HR(g.dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&pso));

  const uint32_t THREADS = 64 * 4096, MAX = 1u << 20;
  const UINT64 bytes = (UINT64)MAX * 12;
  ID3D12Resource *buf = make_buffer(g.dev, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *zero = make_buffer(g.dev, D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *readback = make_buffer(g.dev, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  void *zp = nullptr;
  HR(zero->Map(0, nullptr, &zp));
  memset(zp, 0, 256);
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ID3D12DescriptorHeap *heap = nullptr;
  HR(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap));
  D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
  ud.Format = DXGI_FORMAT_UNKNOWN;
  ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  ud.Buffer.NumElements = MAX;
  ud.Buffer.StructureByteStride = 12;
  g.dev->CreateUnorderedAccessView(buf, nullptr, &ud, cpu_start(heap));

  uint32_t bad_count = 0, bad_records = 0, dup = 0, missing = 0, runs = 8;
  for (uint32_t frame = 0; frame < runs; frame++) {

    std::vector<uint8_t> want((size_t)THREADS * 4, 0);
    uint32_t expected = 0;
    for (uint32_t tid = 0; tid < THREADS; tid++) {
      uint32_t h = hash32(tid + frame * 0x9e3779b9u), n = h % 4;
      for (uint32_t k = 0; k < n; k++)
        if ((hash32(h + k) & 7u) != 0u) { want[tid] |= (uint8_t)(1u << k); expected++; }
    }
    g.begin();
    D3D12_RESOURCE_BARRIER b = transition(buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
    g.list->ResourceBarrier(1, &b);
    g.list->CopyBufferRegion(buf, 0, zero, 0, 12);
    b = transition(buf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g.list->ResourceBarrier(1, &b);
    ID3D12DescriptorHeap *heaps[] = {heap};
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->SetPipelineState(pso);
    g.list->SetComputeRootSignature(root);
    g.list->SetComputeRootDescriptorTable(0, gpu_start(heap));
    const uint32_t consts[2] = {frame, MAX};
    g.list->SetComputeRoot32BitConstants(1, 2, consts, 0);
    g.list->Dispatch(THREADS / 64, 1, 1);
    b = transition(buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->ResourceBarrier(1, &b);
    g.list->CopyBufferRegion(readback, 0, buf, 0, bytes);
    b = transition(buf, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g.list->ResourceBarrier(1, &b);
    g.submit_and_wait();
    const uint32_t *m = nullptr;
    HR(readback->Map(0, nullptr, (void **)&m));
    uint32_t count = m[0];
    if (count != expected) {
      if (!bad_count) printf("      frame %u: counter %u, %u records expected\n", frame, count, expected);
      bad_count++;
    }
    std::vector<uint8_t> seen((size_t)THREADS, 0);
    uint32_t shown = 0;
    for (uint32_t i = 0; i < count && i + 1 < MAX; i++) {
      const uint32_t *r = m + 3 * (i + 1);
      uint32_t tid = r[0], k = r[1] - tid * 8u;
      bool ok = tid < THREADS && k < 4 && (want[tid] >> k & 1) && r[2] == hash32(tid ^ (k << 24));
      if (!ok) {
        if (shown++ < 4) printf("      frame %u: slot %u holds {%#x %#x %#x}\n", frame, i, r[0], r[1], r[2]);
        bad_records++;
        continue;
      }
      if (seen[tid] >> k & 1) dup++;
      seen[tid] |= (uint8_t)(1u << k);
    }
    for (uint32_t tid = 0; tid < THREADS; tid++) missing += (uint32_t)__builtin_popcount(want[tid] & ~seen[tid]);
    readback->Unmap(0, nullptr);
  }
  CHECK(bad_count == 0, "counter equals the number of records in %u of %u frames", runs - bad_count, runs);
  CHECK(bad_records == 0, "no torn or stale records (%u bad)", bad_records);
  CHECK(dup == 0 && missing == 0, "every record in exactly one slot (%u duplicates, %u missing)", dup, missing);
  readback->Release();
  zero->Release();
  buf->Release();
  heap->Release();
  pso->Release();
  root->Release();
  g.release();
  return finish("m4_waveappend");
}
