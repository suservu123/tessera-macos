#include "test_common.hpp"

#include <cstddef>
#include <cstdlib>
#include <vector>

namespace {

struct FakeFResources {
  uint8_t pad0[0x70] = {};
  uint32_t page_count = 0;
  uint8_t pad1[0x14] = {};
  uint32_t root_pages = 0;
};
static_assert(offsetof(FakeFResources, page_count) == 0x70, "FResources page_count offset");

struct FakeEntry {
  uint64_t res = 0;
  uint32_t id = 0;
  uint32_t base = 0;
  uint64_t more = 0;
};
static_assert(sizeof(FakeEntry) == 24, "Nanite resource table entry size");

struct FakeMgr {
  uint8_t pad0[0x10] = {};
  uint64_t table_ptr = 0;
  uint32_t table_size = 0;
  uint32_t pad1 = 0;
};
static_assert(offsetof(FakeMgr, table_ptr) == 0x10, "NaniteMgr table_ptr offset");
static_assert(offsetof(FakeMgr, table_size) == 0x18, "NaniteMgr table_size offset");

constexpr UINT64 kNaniteBufSize = 6144 * 12;
constexpr UINT64 kDataBufSize = 1 << 18;
constexpr uint32_t kResId = 1u;
constexpr uint32_t kResPages = 16u;

void fill_nanite_payload(uint32_t *w, uint32_t prio_seed) {
  memset(w, 0, kNaniteBufSize);
  w[0] = 2u;
  w[1] = 0u;
  w[2] = 0u;

  w[3] = kResId;
  w[4] = (2u << 3) | 1u;
  w[5] = 0x1000u + prio_seed;

  w[6] = kResId;
  w[7] = (500u << 3) | 1u;
  w[8] = 0x2000u + prio_seed;
}

bool check_nanite_defused(ID3D12Resource *rb, uint32_t *out_valid_id = nullptr, uint32_t *out_bad_id = nullptr) {
  uint32_t *r = nullptr;
  if (FAILED(rb->Map(0, nullptr, (void **)&r))) return false;
  const uint32_t v0 = r[3];
  const uint32_t v1 = r[6];
  rb->Unmap(0, nullptr);
  if (out_valid_id) *out_valid_id = v0;
  if (out_bad_id) *out_bad_id = v1;
  return v0 == kResId && v1 == 0xffffffffu;
}

}

int main() {

  FakeFResources fres;
  fres.page_count = kResPages;
  fres.root_pages = 1;

  FakeEntry entries[64];
  entries[kResId] = {(uint64_t)(uintptr_t)&fres, kResId, 0u, 0u};

  FakeMgr mgr;
  mgr.table_ptr = (uint64_t)(uintptr_t)entries;
  mgr.table_size = 64u;

  char addr_buf[32];
  snprintf(addr_buf, sizeof(addr_buf), "%llx", (unsigned long long)(uintptr_t)&mgr);
  setenv("D3D12MTL_NANITE_MGR", addr_buf, 1);

  Gpu g;
  HR(g.init());
  ID3D12Device *dev = g.dev;

  constexpr int kLists = 8;
  ID3D12CommandAllocator *allocs[kLists] = {};
  ID3D12GraphicsCommandList *lists[kLists] = {};
  for (int i = 0; i < kLists; i++) {
    HR(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&allocs[i]));
    HR(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs[i], nullptr,
                              __uuidof(ID3D12GraphicsCommandList), (void **)&lists[i]));
    lists[i]->Close();
  }

  D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_COMPUTE};
  ID3D12CommandQueue *qb = nullptr;
  ID3D12CommandAllocator *ab = nullptr;
  ID3D12GraphicsCommandList *lb = nullptr;
  ID3D12Fence *fb = nullptr;
  HR(dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&qb));
  HR(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, __uuidof(ID3D12CommandAllocator), (void **)&ab));
  HR(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, ab, nullptr, __uuidof(ID3D12GraphicsCommandList), (void **)&lb));
  lb->Close();
  HR(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fb));

  ID3D12Resource *n_up = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, kNaniteBufSize, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *n_gpu = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, kNaniteBufSize, D3D12_RESOURCE_STATE_COMMON);
  ID3D12Resource *n_rb = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, kNaniteBufSize, D3D12_RESOURCE_STATE_COPY_DEST);

  ID3D12Resource *d_up = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, kDataBufSize, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *d_gpu = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, kDataBufSize, D3D12_RESOURCE_STATE_COMMON);
  ID3D12Resource *d_rb = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, kDataBufSize, D3D12_RESOURCE_STATE_COPY_DEST);

  uint32_t *n_upp = nullptr, *d_upp = nullptr;
  HR(n_up->Map(0, nullptr, (void **)&n_upp));
  HR(d_up->Map(0, nullptr, (void **)&d_upp));

  auto submit_copy = [&](int slot, ID3D12Resource *dst, ID3D12Resource *src, UINT64 sz) {
    allocs[slot]->Reset();
    lists[slot]->Reset(allocs[slot], nullptr);
    lists[slot]->CopyBufferRegion(dst, 0, src, 0, sz);
    lists[slot]->Close();
    ID3D12CommandList *cl[] = {lists[slot]};
    g.queue->ExecuteCommandLists(1, cl);
  };

  UINT64 vb = 0;

  {
    fill_nanite_payload(n_upp, 1u);
    const uint32_t pat = 0xA11CE001u;
    for (UINT64 i = 0; i < kDataBufSize / 4; i++) d_upp[i] = pat ^ (uint32_t)i;

    submit_copy(0, d_gpu, d_up, kDataBufSize);
    submit_copy(1, n_gpu, n_up, kNaniteBufSize);
    submit_copy(2, d_gpu, d_up, kDataBufSize);
    submit_copy(3, n_rb, n_gpu, kNaniteBufSize);
    submit_copy(4, d_gpu, d_up, kDataBufSize);
    submit_copy(5, d_rb, d_gpu, kDataBufSize);
    g.flush();

    uint32_t v0 = 0, v1 = 0;
    const bool n_ok = check_nanite_defused(n_rb, &v0, &v1);
    uint32_t *dr = nullptr;
    HR(d_rb->Map(0, nullptr, (void **)&dr));
    bool d_ok = (dr[0] == pat) && (dr[1024] == (pat ^ 1024u)) && (dr[kDataBufSize / 4 - 1] == (pat ^ (uint32_t)(kDataBufSize / 4 - 1)));
    d_rb->Unmap(0, nullptr);
    CHECK(n_ok && d_ok, "T1 multi-submit OpenBatch + Nanite defusal (valid=%#x bad=%#x data=%d)", v0, v1, (int)d_ok);
  }

  {
    fill_nanite_payload(n_upp, 2u);
    const uint32_t pat = 0xB22CE002u;
    for (UINT64 i = 0; i < kDataBufSize / 4; i++) d_upp[i] = pat ^ (uint32_t)i;

    submit_copy(0, n_gpu, n_up, kNaniteBufSize);
    submit_copy(1, d_gpu, d_up, kDataBufSize);
    submit_copy(2, n_rb, n_gpu, kNaniteBufSize);
    const UINT64 v_mid = ++g.value;
    g.queue->Signal(g.fence, v_mid);
    submit_copy(3, d_gpu, d_up, kDataBufSize);
    const UINT64 v_end = ++g.value;
    g.queue->Signal(g.fence, v_end);

    ab->Reset();
    lb->Reset(ab, nullptr);
    lb->CopyBufferRegion(d_rb, 0, d_gpu, 0, kDataBufSize);
    lb->Close();
    qb->Wait(g.fence, v_mid);
    ID3D12CommandList *clb[] = {lb};
    qb->ExecuteCommandLists(1, clb);
    qb->Signal(fb, ++vb);

    fb->SetEventOnCompletion(vb, nullptr);
    g.fence->SetEventOnCompletion(v_end, nullptr);

    uint32_t v0 = 0, v1 = 0;
    const bool n_ok = check_nanite_defused(n_rb, &v0, &v1);
    uint32_t *dr = nullptr;
    HR(d_rb->Map(0, nullptr, (void **)&dr));
    bool d_ok = true;
    for (UINT64 i = 0; i < kDataBufSize / 4; i += 257)
      if (dr[i] != (pat ^ (uint32_t)i)) { d_ok = false; break; }
    d_rb->Unmap(0, nullptr);
    CHECK(n_ok && d_ok, "T2 batched signal + cross-queue wait + Nanite defusal (valid=%#x bad=%#x data=%d)", v0, v1, (int)d_ok);
  }

  {
    fill_nanite_payload(n_upp, 3u);
    const uint32_t pat = 0xC33CE003u;
    for (UINT64 i = 0; i < kDataBufSize / 4; i++) d_upp[i] = pat ^ (uint32_t)i;

    submit_copy(0, n_gpu, n_up, kNaniteBufSize);
    submit_copy(1, n_rb, n_gpu, kNaniteBufSize);
    const UINT64 v_self = ++g.value;
    g.queue->Signal(g.fence, v_self);
    g.queue->Wait(g.fence, v_self);
    submit_copy(2, d_gpu, d_up, kDataBufSize);
    submit_copy(3, d_rb, d_gpu, kDataBufSize);
    g.flush();

    uint32_t v0 = 0, v1 = 0;
    const bool n_ok = check_nanite_defused(n_rb, &v0, &v1);
    uint32_t *dr = nullptr;
    HR(d_rb->Map(0, nullptr, (void **)&dr));
    bool d_ok = (dr[0] == pat) && (dr[4096] == (pat ^ 4096u));
    d_rb->Unmap(0, nullptr);
    CHECK(n_ok && d_ok, "T3 same-queue self-wait after Nanite signal (valid=%#x bad=%#x data=%d)", v0, v1, (int)d_ok);
  }

  {
    constexpr int kRing = 3;
    constexpr int kFrames = 20;
    ID3D12Resource *ring_up[kRing] = {}, *ring_gpu[kRing] = {}, *ring_rb[kRing] = {};
    uint32_t *ring_upp[kRing] = {};
    ID3D12CommandAllocator *ring_alloc[kRing * 4] = {};
    ID3D12GraphicsCommandList *ring_list[kRing * 4] = {};
    UINT64 ring_fence[kRing] = {};

    for (int s = 0; s < kRing; s++) {
      ring_up[s] = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, kNaniteBufSize, D3D12_RESOURCE_STATE_GENERIC_READ);
      ring_gpu[s] = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, kNaniteBufSize, D3D12_RESOURCE_STATE_COMMON);
      ring_rb[s] = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, kNaniteBufSize, D3D12_RESOURCE_STATE_COPY_DEST);
      HR(ring_up[s]->Map(0, nullptr, (void **)&ring_upp[s]));
      for (int k = 0; k < 4; k++) {
        int idx = s * 4 + k;
        HR(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&ring_alloc[idx]));
        HR(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ring_alloc[idx], nullptr,
                                  __uuidof(ID3D12GraphicsCommandList), (void **)&ring_list[idx]));
        ring_list[idx]->Close();
      }
    }

    int bad_frames = 0;
    auto verify_slot = [&](int s) {
      if (ring_fence[s] == 0) return;
      g.fence->SetEventOnCompletion(ring_fence[s], nullptr);
      if (!check_nanite_defused(ring_rb[s])) bad_frames++;
      ring_fence[s] = 0;
    };

    for (int f = 0; f < kFrames; f++) {
      const int s = f % kRing;
      verify_slot(s);
      fill_nanite_payload(ring_upp[s], 100u + (uint32_t)f);

      auto sub = [&](int k, ID3D12Resource *dst, ID3D12Resource *src, UINT64 sz) {
        int idx = s * 4 + k;
        ring_alloc[idx]->Reset();
        ring_list[idx]->Reset(ring_alloc[idx], nullptr);
        ring_list[idx]->CopyBufferRegion(dst, 0, src, 0, sz);
        ring_list[idx]->Close();
        ID3D12CommandList *cl[] = {ring_list[idx]};
        g.queue->ExecuteCommandLists(1, cl);
      };

      sub(0, ring_gpu[s], ring_up[s], kNaniteBufSize);
      sub(1, d_gpu, d_up, kDataBufSize);
      sub(2, ring_rb[s], ring_gpu[s], kNaniteBufSize);
      sub(3, d_gpu, d_up, kDataBufSize);
      ring_fence[s] = ++g.value;
      g.queue->Signal(g.fence, ring_fence[s]);
    }
    for (int s = 0; s < kRing; s++) verify_slot(s);

    CHECK(bad_frames == 0, "T4 20-frame pipelined stress with inflight Nanite listeners (%d bad frames)", bad_frames);

    for (int s = 0; s < kRing; s++) {
      ring_up[s]->Unmap(0, nullptr);
      ring_up[s]->Release();
      ring_gpu[s]->Release();
      ring_rb[s]->Release();
      for (int k = 0; k < 4; k++) {
        ring_list[s * 4 + k]->Release();
        ring_alloc[s * 4 + k]->Release();
      }
    }
  }

  n_up->Unmap(0, nullptr);
  d_up->Unmap(0, nullptr);
  n_up->Release(); n_gpu->Release(); n_rb->Release();
  d_up->Release(); d_gpu->Release(); d_rb->Release();
  fb->Release(); lb->Release(); ab->Release(); qb->Release();
  for (int i = 0; i < kLists; i++) {
    lists[i]->Release();
    allocs[i]->Release();
  }
  g.release();
  return finish("m4_nanite_batch");
}
