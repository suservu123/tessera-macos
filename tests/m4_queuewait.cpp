#include "test_common.hpp"

#include <cstring>

int main() {
  Gpu g;
  HR(g.init());
  ID3D12Device *dev = g.dev;
  D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_COMPUTE};
  ID3D12CommandQueue *qb = nullptr;
  HR(dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&qb));
  ID3D12CommandAllocator *ab = nullptr;
  HR(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, __uuidof(ID3D12CommandAllocator), (void **)&ab));
  ID3D12GraphicsCommandList *lb = nullptr;
  HR(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, ab, nullptr, __uuidof(ID3D12GraphicsCommandList), (void **)&lb));
  lb->Close();
  ID3D12Fence *fa = nullptr, *fb = nullptr;
  HR(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fa));
  HR(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fb));
  const UINT64 size = 1 << 20;
  ID3D12Resource *up = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, size, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *mid = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, size, D3D12_RESOURCE_STATE_COMMON);
  ID3D12Resource *rb = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, size, D3D12_RESOURCE_STATE_COPY_DEST);
  uint32_t *upp = nullptr;
  HR(up->Map(0, nullptr, (void **)&upp));
  UINT64 va = 0, vb = 0;
  int bad[2] = {0, 0};
  for (int round = 0; round < 40; round++) {
    const bool pending = round & 1;
    const uint32_t pattern = 0x1000u + (uint32_t)round;
    for (UINT64 i = 0; i < size / 4; i++) upp[i] = pattern ^ (uint32_t)i;

    auto run_b = [&](UINT64 wait_for) {
      ab->Reset();
      lb->Reset(ab, nullptr);
      lb->CopyBufferRegion(rb, 0, mid, 0, size);
      lb->Close();
      qb->Wait(fa, wait_for);
      ID3D12CommandList *l[] = {lb};
      qb->ExecuteCommandLists(1, l);
      qb->Signal(fb, ++vb);
    };
    auto run_a = [&] {
      g.begin();
      g.list->CopyBufferRegion(mid, 0, up, 0, size);
      g.list->Close();
      ID3D12CommandList *l[] = {g.list};
      g.queue->ExecuteCommandLists(1, l);
      g.queue->Signal(fa, ++va);
    };
    if (pending) {
      run_b(va + 1);
      run_a();
    } else {
      run_a();
      fa->SetEventOnCompletion(va, nullptr);
      run_b(va);
    }
    fb->SetEventOnCompletion(vb, nullptr);
    uint32_t *r = nullptr;
    HR(rb->Map(0, nullptr, (void **)&r));
    for (UINT64 i = 0; i < size / 4; i += 997)
      if (r[i] != (pattern ^ (uint32_t)i)) { bad[pending]++; break; }
    rb->Unmap(0, nullptr);
    fa->SetEventOnCompletion(va, nullptr);
  }
  CHECK(bad[0] == 0, "waits for values already reached: 20 rounds read the writer's data (%d wrong)", bad[0]);
  CHECK(bad[1] == 0, "waits queued before the signal: 20 rounds read the writer's data (%d wrong)", bad[1]);

  ID3D12Fence *fc = nullptr;
  HR(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fc));
  const uint32_t cpu_pat = 0xCAFE1234u;
  for (UINT64 i = 0; i < size / 4; i++) upp[i] = cpu_pat ^ (uint32_t)i;
  g.begin();
  g.list->CopyBufferRegion(mid, 0, up, 0, size);
  g.submit_and_wait();
  ab->Reset();
  lb->Reset(ab, nullptr);
  lb->CopyBufferRegion(rb, 0, mid, 0, size);
  lb->Close();
  qb->Wait(fc, 1);
  {
    ID3D12CommandList *l[] = {lb};
    qb->ExecuteCommandLists(1, l);
  }
  qb->Signal(fb, ++vb);
  HR(fc->Signal(1));
  fb->SetEventOnCompletion(vb, nullptr);
  {
    uint32_t *r = nullptr;
    HR(rb->Map(0, nullptr, (void **)&r));
    bool ok_cpu = (r[0] == cpu_pat) && (r[1024] == (cpu_pat ^ 1024u));
    rb->Unmap(0, nullptr);
    CHECK(ok_cpu, "wait queued before late CPU fence->Signal flushes and reads data");
  }
  fc->Release();
  up->Unmap(0, nullptr);
  up->Release(); mid->Release(); rb->Release();
  fa->Release(); fb->Release(); lb->Release(); ab->Release(); qb->Release();
  g.release();
  return finish("m4_queuewait");
}
