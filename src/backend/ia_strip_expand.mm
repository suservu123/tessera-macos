#include "ia_strip_expand.hpp"
#include "backend.hpp"
#include "ia_index_emu.hpp"

#include <mutex>
#include <unordered_map>

namespace d3d12mtl::backend {

namespace {

NSString *const kIaStripExpandSrc = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct IaStripExpandParams {\n"
"  ulong ib_va;\n"
"  ulong out_ib_va;\n"
"  ulong in_args_va;\n"
"  ulong out_args_va;\n"
"  ulong out_grid_va;\n"
"  uint ib_size;\n"
"  uint isize;\n"
"  uint prim;\n"
"  uint cut_mode;\n"
"  uint indexed;\n"
"  uint indirect;\n"
"  uint in_count;\n"
"  uint instances;\n"
"  uint start_loc;\n"
"  int base_vertex;\n"
"  uint start_instance;\n"
"  uint obj_stride;\n"
"  uint max_out_indices;\n"
"  uint strip_adj;\n"
"};\n"
"inline uint read_idx(const device IaStripExpandParams &p, uint start_loc, uint k) {\n"
"  if (!p.indexed) return k;\n"
"  ulong pos = (ulong)start_loc + (ulong)k;\n"
"  ulong off = pos * (ulong)p.isize;\n"
"  if (off + p.isize > (ulong)p.ib_size) return 0u;\n"
"  if (p.isize == 2u) return (uint)(*(const device ushort *)(p.ib_va + off));\n"
"  return *(const device uint *)(p.ib_va + off);\n"
"}\n"
"kernel void ia_strip_expand_k(const device IaStripExpandParams &p [[buffer(0)]]) {\n"
"  uint count = p.in_count;\n"
"  uint instances = p.instances;\n"
"  uint start_loc = p.start_loc;\n"
"  int base_vtx = p.indexed ? p.base_vertex : (int)p.start_loc;\n"
"  uint start_inst = p.start_instance;\n"
"  if (p.indirect) {\n"
"    const device uint *a = (const device uint *)p.in_args_va;\n"
"    count = a[0];\n"
"    instances = a[1];\n"
"    start_loc = a[2];\n"
"    if (p.indexed) {\n"
"      base_vtx = (int)a[3];\n"
"      start_inst = a[4];\n"
"    } else {\n"
"      base_vtx = (int)a[2];\n"
"      start_inst = a[3];\n"
"    }\n"
"  }\n"
"  device uint *out = (device uint *)p.out_ib_va;\n"
"  uint out_n = 0u;\n"
"  uint has_cut = (p.indexed && p.cut_mode != 0u) ? 1u : 0u;\n"
"  uint cut_val = (p.cut_mode == 1u) ? 0xffffu : 0xffffffffu;\n"
"  if (p.prim == 5u && p.strip_adj) {\n"
"    uint np = count / 4u;\n"
"    for (uint i = 0u; i < np && out_n + 2u <= p.max_out_indices; i++) {\n"
"      out[out_n++] = read_idx(p, start_loc, i * 4u + 1u);\n"
"      out[out_n++] = read_idx(p, start_loc, i * 4u + 2u);\n"
"    }\n"
"  } else if (p.prim == 7u && p.strip_adj) {\n"
"    uint np = count / 6u;\n"
"    for (uint i = 0u; i < np && out_n + 3u <= p.max_out_indices; i++) {\n"
"      out[out_n++] = read_idx(p, start_loc, i * 6u + 0u);\n"
"      out[out_n++] = read_idx(p, start_loc, i * 6u + 2u);\n"
"      out[out_n++] = read_idx(p, start_loc, i * 6u + 4u);\n"
"    }\n"
"  } else if (p.prim == 2u) {\n"
"    uint run_len = 0u, prev = 0u;\n"
"    for (uint k = 0u; k < count; k++) {\n"
"      uint v = read_idx(p, start_loc, k);\n"
"      if (has_cut && v == cut_val) { run_len = 0u; continue; }\n"
"      if (run_len >= 1u && out_n + 2u <= p.max_out_indices) {\n"
"        out[out_n++] = prev;\n"
"        out[out_n++] = v;\n"
"      }\n"
"      prev = v;\n"
"      run_len++;\n"
"    }\n"
"  } else if (p.prim == 4u) {\n"
"    uint run_len = 0u, p0 = 0u, p1 = 0u;\n"
"    for (uint k = 0u; k < count; k++) {\n"
"      uint v = read_idx(p, start_loc, k);\n"
"      if (has_cut && v == cut_val) { run_len = 0u; continue; }\n"
"      if (run_len >= 2u && out_n + 3u <= p.max_out_indices) {\n"
"        uint odd = (run_len - 2u) & 1u;\n"
"        if (p.strip_adj == 2u) {\n"
"          out[out_n++] = odd ? p1 : p0;\n"
"          out[out_n++] = odd ? p0 : p1;\n"
"          out[out_n++] = v;\n"
"        } else {\n"
"          out[out_n++] = p0;\n"
"          out[out_n++] = odd ? v : p1;\n"
"          out[out_n++] = odd ? p1 : v;\n"
"        }\n"
"      }\n"
"      p0 = p1; p1 = v;\n"
"      run_len++;\n"
"    }\n"
"  } else if (p.prim == 6u) {\n"
"    uint run_start = 0u;\n"
"    for (uint k = 0u; k <= count; k++) {\n"
"      uint is_end = (k == count);\n"
"      uint v = is_end ? 0u : read_idx(p, start_loc, k);\n"
"      if (is_end || (has_cut && v == cut_val)) {\n"
"        uint rlen = k - run_start;\n"
"        if (rlen >= 4u) {\n"
"          for (uint i = 0u; i + 3u < rlen; i++) {\n"
"            if (p.strip_adj) {\n"
"              if (out_n + 2u <= p.max_out_indices) {\n"
"                out[out_n++] = read_idx(p, start_loc, run_start + i + 1u);\n"
"                out[out_n++] = read_idx(p, start_loc, run_start + i + 2u);\n"
"              }\n"
"            } else if (out_n + 4u <= p.max_out_indices) {\n"
"              out[out_n++] = read_idx(p, start_loc, run_start + i + 0u);\n"
"              out[out_n++] = read_idx(p, start_loc, run_start + i + 1u);\n"
"              out[out_n++] = read_idx(p, start_loc, run_start + i + 2u);\n"
"              out[out_n++] = read_idx(p, start_loc, run_start + i + 3u);\n"
"            }\n"
"          }\n"
"        }\n"
"        run_start = k + 1u;\n"
"      }\n"
"    }\n"
"  } else if (p.prim == 8u) {\n"
"    uint run_start = 0u;\n"
"    for (uint k = 0u; k <= count; k++) {\n"
"      uint is_end = (k == count);\n"
"      uint v = is_end ? 0u : read_idx(p, start_loc, k);\n"
"      if (is_end || (has_cut && v == cut_val)) {\n"
"        uint rlen = k - run_start;\n"
"        if (rlen >= 6u) {\n"
"          for (uint n = 0u; 2u * n + 5u < rlen; n++) {\n"
"            uint at = 2u * n;\n"
"            uint odd = n & 1u;\n"
"            uint v0 = read_idx(p, start_loc, run_start + at);\n"
"            uint v2 = read_idx(p, start_loc, run_start + at + 2u);\n"
"            uint v4 = read_idx(p, start_loc, run_start + at + 4u);\n"
"            if (p.strip_adj) {\n"
"              if (out_n + 3u <= p.max_out_indices) {\n"
"                out[out_n++] = v0;\n"
"                out[out_n++] = odd ? v4 : v2;\n"
"                out[out_n++] = odd ? v2 : v4;\n"
"              }\n"
"            } else if (out_n + 6u <= p.max_out_indices) {\n"
"              uint back = read_idx(p, start_loc, run_start + (n == 0u ? at + 1u : at - 2u));\n"
"              uint side = read_idx(p, start_loc, run_start + at + 3u);\n"
"              uint ahead = read_idx(p, start_loc, run_start + (at + 7u >= rlen ? at + 5u : at + 6u));\n"
"              out[out_n++] = v0;\n"
"              out[out_n++] = odd ? side : back;\n"
"              out[out_n++] = odd ? v4 : v2;\n"
"              out[out_n++] = ahead;\n"
"              out[out_n++] = odd ? v2 : v4;\n"
"              out[out_n++] = odd ? back : side;\n"
"            }\n"
"          }\n"
"        }\n"
"        run_start = k + 1u;\n"
"      }\n"
"    }\n"
"  }\n"
"  device uint *oa = (device uint *)p.out_args_va;\n"
"  oa[0] = out_n;\n"
"  oa[1] = out_n ? instances : 0u;\n"
"  oa[2] = 0u;\n"
"  oa[3] = (uint)base_vtx;\n"
"  oa[4] = start_inst;\n"
"  device uint *og = (device uint *)p.out_grid_va;\n"
"  uint stride = p.obj_stride ? p.obj_stride : 1u;\n"
"  og[0] = (out_n && instances) ? ((out_n + stride - 1u) / stride) : 0u;\n"
"  og[1] = (out_n && instances) ? instances : 0u;\n"
"  og[2] = 1u;\n"
"}\n";

}

bool ia_gs_needs_strip_expand(uint32_t prim, bool indexed, uint32_t ib_strip_cut, bool strip_adj) {
  if (strip_adj && ia_is_adjacency(prim)) return true;
  if (prim == kIaPrimLineStripAdj || prim == kIaPrimTriStripAdj) return true;
  if (prim == 2u || (indexed && prim == 4u) || (strip_adj && prim == 4u)) return true;
  (void)ib_strip_cut;
  return false;
}

uint32_t ia_expanded_list_prim(uint32_t prim, bool strip_adj) {
  if (prim == 2u) return 1u;
  if (prim == 4u) return 3u;
  if (prim == kIaPrimLineListAdj || prim == kIaPrimLineStripAdj) return strip_adj ? 1u : kIaPrimLineListAdj;
  if (prim == kIaPrimTriListAdj || prim == kIaPrimTriStripAdj) return strip_adj ? 3u : kIaPrimTriListAdj;
  return prim;
}

uint32_t ia_expanded_max_indices(uint32_t prim, uint32_t in_count, bool strip_adj) {
  if (!in_count) return 1u;
  if (prim == 2u) return std::max<uint32_t>(2u, in_count * 2u);
  if (prim == 4u) return std::max<uint32_t>(3u, in_count * 3u);
  if (prim == kIaPrimLineListAdj) return std::max<uint32_t>(2u, (in_count / 4u) * (strip_adj ? 2u : 4u));
  if (prim == kIaPrimTriListAdj) return std::max<uint32_t>(3u, (in_count / 6u) * (strip_adj ? 3u : 6u));
  if (prim == kIaPrimLineStripAdj) return std::max<uint32_t>(4u, in_count * (strip_adj ? 2u : 4u));
  if (prim == kIaPrimTriStripAdj) return std::max<uint32_t>(6u, in_count * 3u);
  return std::max<uint32_t>(1u, in_count);
}

id<MTLComputePipelineState> get_ia_strip_expand_pso(Device *d) {
  static std::mutex mu;
  static std::unordered_map<Device *, id<MTLComputePipelineState>> cache;
  std::lock_guard<std::mutex> g(mu);
  auto it = cache.find(d);
  if (it != cache.end()) return it->second;
  NSError *err = nil;
  MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
  ld.source = kIaStripExpandSrc;
  id<MTLLibrary> lib = [d->compiler newLibraryWithDescriptor:ld error:&err];
  id<MTLComputePipelineState> pso = nil;
  if (lib) {
    MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
    fd.library = lib;
    fd.name = @"ia_strip_expand_k";
    MTL4ComputePipelineDescriptor *cd = [MTL4ComputePipelineDescriptor new];
    cd.computeFunctionDescriptor = fd;
    pso = [d->compiler newComputePipelineStateWithDescriptor:cd compilerTaskOptions:nil error:&err];
  }
  cache[d] = pso;
  return pso;
}

}
