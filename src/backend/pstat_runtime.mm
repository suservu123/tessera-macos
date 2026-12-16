#include "pstat_runtime.hpp"
#include "backend.hpp"

#include <mutex>
#include <unordered_map>

namespace d3d12mtl::backend {

namespace {

NSString *const kPstatRuntimeSrc = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct PstatAddParams {\n"
"  ulong targets[16];\n"
"  ulong pred_va;\n"
"  ulong delta[14];\n"
"  uint num_targets;\n"
"  uint pred_op;\n"
"  uint target_stride;\n"
"  uint pad;\n"
"};\n"
"struct PstatDrawParams {\n"
"  ulong targets[16];\n"
"  ulong pred_va;\n"
"  ulong args_va;\n"
"  ulong count_va;\n"
"  ulong ib_va;\n"
"  uint ib_size;\n"
"  uint isize;\n"
"  uint prim;\n"
"  uint cut_mode;\n"
"  uint indexed;\n"
"  uint indirect;\n"
"  uint max_count;\n"
"  uint stride;\n"
"  uint action_offset;\n"
"  uint has_ib_arg;\n"
"  uint ib_offset;\n"
"  uint in_count;\n"
"  uint instances;\n"
"  uint start_loc;\n"
"  uint flags;\n"
"  uint est_ps_quad;\n"
"  uint num_targets;\n"
"  uint pred_op;\n"
"  uint target_stride;\n"
"  uint cs_threads;\n"
"};\n"
"inline ulong ps_load_u64(ulong va) {\n"
"  const device uint *q = (const device uint *)va;\n"
"  return ((ulong)q[1] << 32) | (ulong)q[0];\n"
"}\n"
"inline void ps_add_u64(ulong va, ulong d) {\n"
"  if (!d) return;\n"
"  device uint *q = (device uint *)va;\n"
"  ulong cur = ((ulong)q[1] << 32) | (ulong)q[0];\n"
"  cur += d;\n"
"  q[0] = (uint)(cur & 0xfffffffful);\n"
"  q[1] = (uint)(cur >> 32);\n"
"}\n"
"inline bool ps_pred_skip(ulong pred_va, uint pred_op) {\n"
"  if (!pred_va) return false;\n"
"  ulong pv = ps_load_u64(pred_va);\n"
"  return (pred_op == 0u) ? (pv == 0ul) : (pv != 0ul);\n"
"}\n"
"inline uint ps_read_idx(ulong ib_va, uint ib_size, uint isize, uint start_loc, uint k) {\n"
"  ulong off = ((ulong)start_loc + (ulong)k) * (ulong)isize;\n"
"  if (!ib_va || off + (ulong)isize > (ulong)ib_size) return 0u;\n"
"  if (isize == 2u) return (uint)(*(const device ushort *)(ib_va + off));\n"
"  return *(const device uint *)(ib_va + off);\n"
"}\n"
"inline ulong ps_count_prims(uint prim, uint count, uint indexed, uint cut_mode, ulong ib_va, uint ib_size, uint isize, uint start_loc) {\n"
"  if (indexed && cut_mode != 0u && (prim == 2u || prim == 4u || prim == 6u || prim == 8u)) {\n"
"    uint cut_val = (cut_mode == 1u) ? 0xffffu : 0xffffffffu;\n"
"    ulong total = 0ul;\n"
"    uint run_len = 0u;\n"
"    for (uint k = 0u; k < count; k++) {\n"
"      uint v = ps_read_idx(ib_va, ib_size, isize, start_loc, k);\n"
"      if (v == cut_val) {\n"
"        if (prim == 2u && run_len >= 2u) total += (ulong)(run_len - 1u);\n"
"        else if (prim == 4u && run_len >= 3u) total += (ulong)(run_len - 2u);\n"
"        else if (prim == 6u && run_len >= 4u) total += (ulong)(run_len - 3u);\n"
"        else if (prim == 8u && run_len >= 6u) total += (ulong)((run_len - 4u) / 2u);\n"
"        run_len = 0u;\n"
"      } else {\n"
"        run_len++;\n"
"      }\n"
"    }\n"
"    if (prim == 2u && run_len >= 2u) total += (ulong)(run_len - 1u);\n"
"    else if (prim == 4u && run_len >= 3u) total += (ulong)(run_len - 2u);\n"
"    else if (prim == 6u && run_len >= 4u) total += (ulong)(run_len - 3u);\n"
"    else if (prim == 8u && run_len >= 6u) total += (ulong)((run_len - 4u) / 2u);\n"
"    return total;\n"
"  }\n"
"  if (prim == 0u) return (ulong)count;\n"
"  if (prim == 1u) return (ulong)(count / 2u);\n"
"  if (prim == 2u) return count >= 2u ? (ulong)(count - 1u) : 0ul;\n"
"  if (prim == 3u) return (ulong)(count / 3u);\n"
"  if (prim == 4u) return count >= 3u ? (ulong)(count - 2u) : 0ul;\n"
"  if (prim == 5u) return (ulong)(count / 4u);\n"
"  if (prim == 6u) return count >= 4u ? (ulong)(count - 3u) : 0ul;\n"
"  if (prim == 7u) return (ulong)(count / 6u);\n"
"  if (prim == 8u) return count >= 6u ? (ulong)((count - 4u) / 2u) : 0ul;\n"
"  if (prim >= 33u && prim <= 64u) return (ulong)(count / (prim - 32u));\n"
"  return (ulong)(count / 3u);\n"
"}\n"
"struct PstatBatchEntry {\n"
"  ulong va;\n"
"  uint stride;\n"
"  uint pad;\n"
"  ulong delta[14];\n"
"};\n"
"struct PstatBatchParams {\n"
"  ulong entries_va;\n"
"  uint count;\n"
"  uint pad;\n"
"};\n"
"kernel void pstat_batch_add_k(const device PstatBatchParams &p [[buffer(0)]],\n"
"                              uint tid [[thread_position_in_grid]]) {\n"
"  if (tid >= p.count) return;\n"
"  const device PstatBatchEntry *entries = (const device PstatBatchEntry *)p.entries_va;\n"
"  const device PstatBatchEntry &e = entries[tid];\n"
"  if (!e.va) return;\n"
"  uint nfields = (e.stride >= 112u) ? 14u : 11u;\n"
"  for (uint f = 0u; f < nfields; f++) ps_add_u64(e.va + (ulong)f * 8ul, e.delta[f]);\n"
"}\n"
"kernel void pstat_add_k(const device PstatAddParams &p [[buffer(0)]]) {\n"
"  if (ps_pred_skip(p.pred_va, p.pred_op)) return;\n"
"  uint nfields = (p.target_stride >= 112u) ? 14u : 11u;\n"
"  for (uint t = 0u; t < p.num_targets; t++) {\n"
"    ulong base = p.targets[t];\n"
"    if (!base) continue;\n"
"    for (uint f = 0u; f < nfields; f++) ps_add_u64(base + (ulong)f * 8ul, p.delta[f]);\n"
"  }\n"
"}\n"
"kernel void pstat_draw_k(const device PstatDrawParams &p [[buffer(0)]],\n"
"                         uint tid [[thread_index_in_threadgroup]],\n"
"                         uint tgsz [[threads_per_threadgroup]]) {\n"
"  if (ps_pred_skip(p.pred_va, p.pred_op)) return;\n"
"  ulong d[14] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0};\n"
"  uint ncmd = p.indirect ? p.max_count : 1u;\n"
"  if (p.indirect && p.count_va) {\n"
"    uint cnt = *(const device uint *)p.count_va;\n"
"    if (cnt < ncmd) ncmd = cnt;\n"
"  }\n"
"  uint step = tgsz > 0u ? tgsz : 1u;\n"
"  for (uint i = tid; i < ncmd; i += step) {\n"
"    if (p.flags & 64u) {\n"
"      const device uint *a = (const device uint *)(p.args_va + (ulong)i * (ulong)p.stride + (ulong)p.action_offset);\n"
"      ulong gx = (ulong)a[0], gy = (ulong)a[1], gz = (ulong)a[2];\n"
"      d[10] += gx * gy * gz * (ulong)p.cs_threads;\n"
"      continue;\n"
"    }\n"
"    uint cnt = p.in_count;\n"
"    uint inst = p.instances;\n"
"    uint sloc = p.start_loc;\n"
"    ulong ib_va = p.ib_va;\n"
"    uint ib_size = p.ib_size;\n"
"    uint isize = p.isize;\n"
"    if (p.indirect) {\n"
"      ulong cbase = p.args_va + (ulong)i * (ulong)p.stride;\n"
"      const device uint *a = (const device uint *)(cbase + (ulong)p.action_offset);\n"
"      cnt = a[0];\n"
"      inst = a[1];\n"
"      sloc = a[2];\n"
"      if (p.has_ib_arg) {\n"
"        const device uint *ibp = (const device uint *)(cbase + (ulong)p.ib_offset);\n"
"        ib_va = ((ulong)ibp[1] << 32) | (ulong)ibp[0];\n"
"        ib_size = ibp[2];\n"
"        isize = (ibp[3] == 42u) ? 4u : 2u;\n"
"      }\n"
"    }\n"
"    if (!cnt || !inst) continue;\n"
"    ulong verts = (ulong)cnt * (ulong)inst;\n"
"    ulong ppi = ps_count_prims(p.prim, cnt, p.indexed, p.cut_mode, ib_va, ib_size, isize, sloc);\n"
"    ulong prims = ppi * (ulong)inst;\n"
"    d[0] += verts;\n"
"    d[1] += prims;\n"
"    d[2] += verts;\n"
"    if (p.flags & 2u) {\n"
"      d[3] += prims;\n"
"      if (!(p.flags & 32u)) d[4] += prims;\n"
"    }\n"
"    if (p.flags & 4u) d[8] += prims;\n"
"    if (p.flags & 8u) d[9] += verts;\n"
"    if (p.flags & 16u) {\n"
"      d[5] += prims;\n"
"      d[6] += prims;\n"
"      if ((p.flags & 1u) && prims > 0ul && p.est_ps_quad > 0u) {\n"
"        ulong quads = (p.prim == 3u || p.prim == 4u || p.prim == 7u || p.prim == 8u) ? ((prims + 1ul) / 2ul) : prims;\n"
"        d[7] += quads * (ulong)p.est_ps_quad;\n"
"      }\n"
"    }\n"
"  }\n"
"  threadgroup ulong tg_sum[64][14];\n"
"  if (tid < 64u) {\n"
"    for (uint f = 0u; f < 14u; f++) tg_sum[tid][f] = d[f];\n"
"  }\n"
"  threadgroup_barrier(mem_flags::mem_threadgroup);\n"
"  uint active = min(step, 64u);\n"
"  for (uint off = 32u; off > 0u; off >>= 1u) {\n"
"    if (tid < off && tid + off < active) {\n"
"      for (uint f = 0u; f < 14u; f++) tg_sum[tid][f] += tg_sum[tid + off][f];\n"
"    }\n"
"    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
"  }\n"
"  if (tid == 0u) {\n"
"    uint nfields = (p.target_stride >= 112u) ? 14u : 11u;\n"
"    for (uint t = 0u; t < p.num_targets; t++) {\n"
"      ulong base = p.targets[t];\n"
"      if (!base) continue;\n"
"      for (uint f = 0u; f < nfields; f++) ps_add_u64(base + (ulong)f * 8ul, tg_sum[0][f]);\n"
"    }\n"
"  }\n"
"}\n";

struct PstatPipelines {
  id<MTLComputePipelineState> add = nil;
  id<MTLComputePipelineState> batch_add = nil;
  id<MTLComputePipelineState> draw = nil;
};

PstatPipelines get_pstat_pipelines(Device *d) {
  static std::mutex mu;
  static std::unordered_map<Device *, PstatPipelines> cache;
  std::lock_guard<std::mutex> g(mu);
  auto it = cache.find(d);
  if (it != cache.end()) return it->second;
  PstatPipelines res;
  NSError *err = nil;
  MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
  ld.source = kPstatRuntimeSrc;
  id<MTLLibrary> lib = [d->compiler newLibraryWithDescriptor:ld error:&err];
  if (lib) {
    auto mk = [&](NSString *name) -> id<MTLComputePipelineState> {
      MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
      fd.library = lib;
      fd.name = name;
      MTL4ComputePipelineDescriptor *cd = [MTL4ComputePipelineDescriptor new];
      cd.computeFunctionDescriptor = fd;
      return [d->compiler newComputePipelineStateWithDescriptor:cd compilerTaskOptions:nil error:&err];
    };
    res.add = mk(@"pstat_add_k");
    res.batch_add = mk(@"pstat_batch_add_k");
    res.draw = mk(@"pstat_draw_k");
  }
  cache[d] = res;
  return res;
}

}

id<MTLComputePipelineState> get_pstat_add_pso(Device *d) { return get_pstat_pipelines(d).add; }
id<MTLComputePipelineState> get_pstat_batch_add_pso(Device *d) { return get_pstat_pipelines(d).batch_add; }
id<MTLComputePipelineState> get_pstat_draw_pso(Device *d) { return get_pstat_pipelines(d).draw; }

}
