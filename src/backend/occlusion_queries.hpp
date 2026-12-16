#pragma once

#import <Metal/Metal.h>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace d3d12mtl::backend {

static constexpr uint32_t kVisScratchSlots = 2048u;
static constexpr uint64_t kVisScratchBytes = (uint64_t)kVisScratchSlots * 8ull;

struct VisSlotKey {
  uint64_t handle;
  uint64_t offset;
  bool operator==(const VisSlotKey &) const = default;
};

struct VisSlotHash {
  size_t operator()(const VisSlotKey &k) const noexcept {
    return (size_t)(k.handle * 11400714819323198485ull ^ (k.offset * 0x9e3779b97f4a7c15ull));
  }
};

struct ActiveVisQuery {
  id<MTLBuffer> buf;
  uint64_t handle;
  uint64_t offset;
  uint64_t dst_va;
  bool binary;
};

struct VisDestJob {
  uint64_t dst_va;
  uint32_t first;
  uint32_t count;
  uint32_t reset_first;
  uint32_t pad;
};

struct VisBatchHeader {
  uint64_t jobs_va;
  uint64_t slots_va;
  uint64_t scratch_va;
  uint32_t num_jobs;
  uint32_t pad;
};

static inline id<MTLComputePipelineState> ensure_vis_accum_pso(id<MTLDevice> mtl, id<MTL4Compiler> compiler,
                                                               std::mutex &lock,
                                                               __strong id<MTLComputePipelineState> &slot) {
  std::lock_guard<std::mutex> g(lock);
  if (slot) return slot;
  static NSString *const src =
      @"#include <metal_stdlib>\n"
      @"using namespace metal;\n"
      @"struct VisDestJob { ulong dst_va; uint first; uint count; uint reset_first; uint pad; };\n"
      @"struct VisBatchHeader { ulong jobs_va; ulong slots_va; ulong scratch_va; uint num_jobs; uint pad; };\n"
      @"kernel void d3d12mtl_vis_accum_batch(constant VisBatchHeader &h [[buffer(0)]],\n"
      @"                                     uint tid [[thread_position_in_grid]]) {\n"
      @"  if (tid >= h.num_jobs) return;\n"
      @"  auto jobs = (const device VisDestJob *)h.jobs_va;\n"
      @"  auto slots = (const device uint *)h.slots_va;\n"
      @"  auto scratch = (const device ulong *)h.scratch_va;\n"
      @"  VisDestJob j = jobs[tid];\n"
      @"  auto dst = (device ulong *)j.dst_va;\n"
      @"  ulong acc = j.reset_first ? 0ul : dst[0];\n"
      @"  for (uint i = 0; i < j.count; i++) acc += scratch[slots[j.first + i]];\n"
      @"  dst[0] = (j.pad != 0u && acc != 0ul) ? 1ul : acc;\n"
      @"}\n";
  NSError *err = nil;
  if (compiler) {
    MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
    ld.source = src;
    id<MTLLibrary> lib = [compiler newLibraryWithDescriptor:ld error:&err];
    if (lib) {
      MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
      fd.library = lib;
      fd.name = @"d3d12mtl_vis_accum_batch";
      MTL4ComputePipelineDescriptor *cpd = [MTL4ComputePipelineDescriptor new];
      cpd.computeFunctionDescriptor = fd;
      slot = [compiler newComputePipelineStateWithDescriptor:cpd compilerTaskOptions:nil error:&err];
      if (slot) return slot;
    }
  }
  id<MTLLibrary> lib = [mtl newLibraryWithSource:src options:nil error:&err];
  if (!lib) return nil;
  id<MTLFunction> fn = [lib newFunctionWithName:@"d3d12mtl_vis_accum_batch"];
  if (!fn) return nil;
  slot = [mtl newComputePipelineStateWithFunction:fn error:&err];
  return slot;
}

struct PendingVisDest {
  uint64_t dst_va = 0;
  bool reset_first = false;
  bool binary = false;
  std::vector<uint32_t> slots;
};

struct OcclusionState {
  std::vector<ActiveVisQuery> active;
  id<MTLBuffer> enc_buf = nil;
  bool enc_counting = false;
  uint64_t enc_off = 0;
  bool slot_open = false;
  uint32_t slot_idx = 0;
  uint64_t span_est_samples = 0;
  std::vector<PendingVisDest> pending;
  std::unordered_map<uint64_t, size_t> pending_idx;

  bool has_active() const { return !active.empty(); }
  bool has_pending() const { return !pending.empty(); }

  void note_begin_dest(uint64_t dst_va, bool binary = false) {
    auto it = pending_idx.find(dst_va);
    if (it != pending_idx.end()) {
      pending[it->second].reset_first = true;
      pending[it->second].binary = binary;
      pending[it->second].slots.clear();
    } else {
      pending_idx[dst_va] = pending.size();
      PendingVisDest d;
      d.dst_va = dst_va;
      d.reset_first = true;
      d.binary = binary;
      pending.push_back(std::move(d));
    }
  }

  void note_slot_for_active(uint32_t slot) {
    for (const auto &q : active) {
      auto it = pending_idx.find(q.dst_va);
      if (it != pending_idx.end()) {
        pending[it->second].binary |= q.binary;
        pending[it->second].slots.push_back(slot);
      } else {
        pending_idx[q.dst_va] = pending.size();
        PendingVisDest d;
        d.dst_va = q.dst_va;
        d.reset_first = false;
        d.binary = q.binary;
        d.slots.push_back(slot);
        pending.push_back(std::move(d));
      }
    }
  }

  void clear_pending() {
    pending.clear();
    pending_idx.clear();
  }

  void on_new_render_pass(id<MTLBuffer> attached) {
    enc_buf = attached;
    enc_counting = false;
    enc_off = 0;
    slot_open = false;
    span_est_samples = 0;
  }

  void on_end_render_pass() {
    enc_buf = nil;
    enc_counting = false;
    enc_off = 0;
    slot_open = false;
    span_est_samples = 0;
  }
};

}
