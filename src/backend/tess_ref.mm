#include "tess_ref.hpp"
#include "tess_ref_msl.inc"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace d3d12mtl::backend {

namespace {

constexpr NSUInteger kIRDescriptorHeapBindPoint = 0;
constexpr NSUInteger kIRSamplerHeapBindPoint = 1;
constexpr NSUInteger kIRArgumentBufferBindPoint = 2;

struct TessRefCBHost {
  uint32_t count;
  uint32_t instances;
  uint32_t start_vertex;
  uint32_t start_instance;
  uint32_t in_cp;
  uint32_t out_cp;
  uint32_t patches_per_inst;
  uint32_t total_patches;
  uint32_t domain;
  uint32_t partitioning;
  uint32_t output_prim;
  uint32_t corners_per_prim;
  float max_tess_factor;
  uint32_t gs_vertex_stride;
  uint32_t max_points;
  uint32_t max_verts;
  uint32_t indexed;
  int32_t base_vertex;
  uint32_t ib_stride;
  uint32_t ib_size;
  uint32_t indirect_is_indexed;
  uint32_t base_patch;
  uint32_t pred_va_lo;
  uint32_t pred_va_hi;
  uint32_t pred_op;
  uint32_t override_root_va_lo;
  uint32_t override_root_va_hi;
  uint32_t override_root_dwords;
  uint32_t gs_instance_count;
};

struct TessIndirectOutHost {
  uint32_t draw_vertex_count;
  uint32_t draw_instance_count;
  uint32_t draw_vertex_start;
  uint32_t draw_base_instance;
  uint32_t gs_grid_x;
  uint32_t gs_grid_y;
  uint32_t gs_grid_z;
  uint32_t total_points;
  uint32_t total_verts;
  uint32_t total_prims;
  uint32_t vs_grid_x;
  uint32_t vs_grid_y;
  uint32_t vs_grid_z;
  uint32_t hs_grid_x;
  uint32_t hs_grid_y;
  uint32_t hs_grid_z;
  uint32_t tess_grid_x;
  uint32_t tess_grid_y;
  uint32_t tess_grid_z;
  uint32_t pad;
};

struct TessDevPool {
  id<MTLLibrary> lib = nil;
  id<MTLComputePipelineState> pso_prep = nil;
  id<MTLComputePipelineState> pso_count = nil;
  id<MTLComputePipelineState> pso_scan = nil;
  id<MTLComputePipelineState> pso_emit = nil;
  bool init_tried = false;
  id<MTLBuffer> vs_buf = nil;
  id<MTLBuffer> cp_buf = nil;
  id<MTLBuffer> pc_buf = nil;
  id<MTLBuffer> factors_buf = nil;
  id<MTLBuffer> counts_buf = nil;
  id<MTLBuffer> offsets_buf = nil;
  id<MTLBuffer> pts_buf = nil;
  id<MTLBuffer> verts_buf = nil;
  std::unordered_map<uint64_t, id<MTLComputePipelineState>> cs_cache;
};

uint64_t tess_ref_cs_key(uint64_t rs_tag, const void *dxil, size_t size) {
  uint64_t h = 14695981039346656037ull ^ rs_tag;
  h *= 1099511628211ull;
  h ^= (uint64_t)size;
  h *= 1099511628211ull;
  const auto *p = static_cast<const uint8_t *>(dxil);
  for (size_t i = 0; i < size; i++) {
    h ^= p[i];
    h *= 1099511628211ull;
  }
  return h;
}

std::mutex g_tr_mu;
std::unordered_map<Device *, TessDevPool> g_tr_pools;

bool ensure_pool_psos(Device *d, TessDevPool &pool) {
  if (pool.pso_emit) return true;
  if (pool.init_tried) return false;
  pool.init_tried = true;
  MTLCompileOptions *opts = [MTLCompileOptions new];
  if (@available(macOS 15.0, *)) {
    opts.mathMode = MTLMathModeSafe;
  }
  NSError *err = nil;
  pool.lib = [d->mtl newLibraryWithSource:@(kTessRefMsl) options:opts error:&err];
  if (!pool.lib) {
    BERR("tess_ref MSL compile failed: %s", err ? err.localizedDescription.UTF8String : "unknown");
    return false;
  }
  auto mk = [&](NSString *name) -> id<MTLComputePipelineState> {
    id<MTLFunction> f = [pool.lib newFunctionWithName:name];
    if (!f) return nil;
    NSError *pe = nil;
    id<MTLComputePipelineState> p = [d->mtl newComputePipelineStateWithFunction:f error:&pe];
    if (!p) BERR("tess_ref PSO %s failed: %s", name.UTF8String, pe ? pe.localizedDescription.UTF8String : "unknown");
    return p;
  };
  pool.pso_prep = mk(@"tess_ref_prep_indirect");
  pool.pso_count = mk(@"tess_ref_count");
  pool.pso_scan = mk(@"tess_ref_scan");
  pool.pso_emit = mk(@"tess_ref_emit");
  return pool.pso_prep && pool.pso_count && pool.pso_scan && pool.pso_emit;
}

id<MTLBuffer> ensure_priv_buf(Device *d, id<MTLBuffer> __strong &buf, size_t need) {
  const size_t aligned = std::max<size_t>(4096u, (need + 4095u) & ~4095ull);
  if (buf && buf.length >= aligned) return buf;
  size_t alloc_sz = aligned;
  if (buf && buf.length * 2u > alloc_sz) alloc_sz = buf.length * 2u;
  id<MTLBuffer> nb = [d->mtl newBufferWithLength:alloc_sz options:MTLResourceStorageModePrivate];
  if (!nb) return nil;
  d->add(nb);
  d->commit_residency();
  buf = nb;
  return buf;
}

uint64_t build_cs_root(const TessRefAllocFn &alloc, const TessRefRootLayout &lay,
                       const void *user_root_cpu, size_t user_root_size,
                       uint64_t cb_va, uint64_t t0_va, uint64_t t1_va,
                       uint64_t u0_va, uint64_t u1_va) {
  void *cpu = nullptr;
  uint64_t va = alloc(std::max<size_t>(16u, lay.total_size), 16, &cpu);
  std::memset(cpu, 0, std::max<size_t>(16u, lay.total_size));
  if (user_root_cpu && user_root_size && lay.orig_size) {
    std::memcpy(cpu, user_root_cpu, std::min<size_t>(user_root_size, lay.orig_size));
  }
  auto *b = static_cast<uint8_t *>(cpu);
  if (lay.static_offset != UINT32_MAX && lay.static_va) std::memcpy(b + lay.static_offset, &lay.static_va, 8);
  if (lay.cb_offset != UINT32_MAX) std::memcpy(b + lay.cb_offset, &cb_va, 8);
  if (lay.srv_offset[0] != UINT32_MAX) std::memcpy(b + lay.srv_offset[0], &t0_va, 8);
  if (lay.srv_offset[1] != UINT32_MAX) std::memcpy(b + lay.srv_offset[1], &t1_va, 8);
  if (lay.uav_offset[0] != UINT32_MAX) std::memcpy(b + lay.uav_offset[0], &u0_va, 8);
  if (lay.uav_offset[1] != UINT32_MAX) std::memcpy(b + lay.uav_offset[1], &u1_va, 8);
  return va;
}

}

void tess_ref_device_cleanup(Device *d) {
  std::lock_guard<std::mutex> g(g_tr_mu);
  g_tr_pools.erase(d);
}

id<MTLComputePipelineState> tess_ref_cs_cache_get(Device *d, uint64_t rs_tag, const void *dxil, size_t size) {
  if (!d || !dxil || !size) return nil;
  const uint64_t k = tess_ref_cs_key(rs_tag, dxil, size);
  std::lock_guard<std::mutex> g(g_tr_mu);
  auto it = g_tr_pools.find(d);
  if (it == g_tr_pools.end()) return nil;
  auto cit = it->second.cs_cache.find(k);
  return cit != it->second.cs_cache.end() ? cit->second : nil;
}

void tess_ref_cs_cache_put(Device *d, uint64_t rs_tag, const void *dxil, size_t size, id<MTLComputePipelineState> pso) {
  if (!d || !dxil || !size || !pso) return;
  const uint64_t k = tess_ref_cs_key(rs_tag, dxil, size);
  std::lock_guard<std::mutex> g(g_tr_mu);
  g_tr_pools[d].cs_cache[k] = pso;
}

bool tess_ref_encode_prepass(Device *d,
                             id<MTL4ComputeCommandEncoder> enc,
                             id<MTL4ArgumentTable> aux_args,
                             id<MTLBuffer> zero_vb,
                             const TessRefAllocFn &alloc,
                             const TessRefState &st,
                             const void *user_root_cpu,
                             size_t user_root_size,
                             uint64_t override_root_va,
                             uint64_t res_heap_va,
                             uint64_t smp_heap_va,
                             bool indexed,
                             bool indirect,
                             uint32_t count,
                             uint32_t instances,
                             uint32_t base_patch,
                             uint32_t chunk_patches,
                             uint32_t start_vertex,
                             int32_t base_vertex,
                             uint32_t start_instance,
                             uint64_t ib_va,
                             uint32_t ib_size,
                             uint32_t ib_stride,
                             uint64_t indirect_args_va,
                             uint32_t gs_vertex_stride,
                             uint64_t pred_va,
                             uint32_t pred_op,
                             TessRefPrepassOut *out) {
  if (!d || !enc || !aux_args || !out || !st.vs_pso || (!st.plan.pass_through_hs && !st.hs_cp_pso) || !st.hs_pc_pso) return false;
  const uint32_t in_cp = std::max<uint32_t>(1u, st.plan.in_cp);
  const uint32_t out_cp = std::max<uint32_t>(1u, st.plan.out_cp);
  const uint32_t ppi = indirect ? std::max<uint32_t>(1u, chunk_patches) : (count / in_cp);
  const uint32_t total_patches = indirect ? std::max<uint32_t>(1u, chunk_patches) : chunk_patches;
  if (!indirect && total_patches == 0u) {
    void *ind_cpu = nullptr;
    uint64_t ind_va = alloc(sizeof(TessIndirectOutHost), 16, &ind_cpu);
    std::memset(ind_cpu, 0, sizeof(TessIndirectOutHost));
    uint64_t zva = zero_vb ? zero_vb.gpuAddress : 0ull;
    out->emit_verts_va = zva;
    out->hs_cp_va = zva;
    out->hs_pc_va = zva;
    out->draw_args_va = ind_va;
    out->gs_grid_va = ind_va + offsetof(TessIndirectOutHost, gs_grid_x);
    out->ds_root_va = zva;
    out->ds_root_cpu = nullptr;
    out->max_verts = 0;
    out->max_prims = 0;
    return true;
  }

  const uint32_t mf = (uint32_t)std::clamp<float>(std::ceil(st.plan.max_tess_factor), 1.0f, 64.0f);
  const uint32_t max_pts_pp = (st.plan.domain == 1u) ? (mf * (mf + 1u))
                            : (st.plan.domain == 2u) ? (1u + 3u * (mf / 2u + 1u) * (mf / 2u + 2u))
                                                     : ((mf + 1u) * (mf + 1u));
  const uint32_t max_verts_pp = (st.plan.output_prim == 1u) ? max_pts_pp
                              : (st.plan.output_prim == 2u) ? (mf * mf * 2u + 64u)
                                                            : (mf * mf * 6u + 64u);
  const uint32_t est_patches = std::max<uint32_t>(1u, total_patches);
  const uint32_t max_pts = (uint32_t)std::min<uint64_t>((uint64_t)est_patches * max_pts_pp, 4ull * 1024ull * 1024ull);
  const uint32_t max_verts = (uint32_t)std::min<uint64_t>((uint64_t)est_patches * max_verts_pp, 4ull * 1024ull * 1024ull);

  id<MTLComputePipelineState> pso_prep = nil, pso_count = nil, pso_scan = nil, pso_emit = nil;
  id<MTLBuffer> vs_buf = nil, cp_buf = nil, pc_buf = nil, factors_buf = nil;
  id<MTLBuffer> counts_buf = nil, offsets_buf = nil, pts_buf = nil, verts_buf = nil;
  {
    std::lock_guard<std::mutex> g(g_tr_mu);
    auto &pool = g_tr_pools[d];
    if (!ensure_pool_psos(d, pool)) return false;
    pso_prep = pool.pso_prep;
    pso_count = pool.pso_count;
    pso_scan = pool.pso_scan;
    pso_emit = pool.pso_emit;
    vs_buf = ensure_priv_buf(d, pool.vs_buf, (size_t)est_patches * in_cp * st.plan.vs_stride_dwords * 4u);
    cp_buf = ensure_priv_buf(d, pool.cp_buf, (size_t)est_patches * out_cp * st.plan.cp_stride_dwords * 4u);
    pc_buf = ensure_priv_buf(d, pool.pc_buf, (size_t)est_patches * st.plan.pc_stride_dwords * 4u);
    factors_buf = ensure_priv_buf(d, pool.factors_buf, (size_t)est_patches * 32u);
    counts_buf = ensure_priv_buf(d, pool.counts_buf, (size_t)est_patches * 8u);
    offsets_buf = ensure_priv_buf(d, pool.offsets_buf, (size_t)est_patches * 8u);
    pts_buf = ensure_priv_buf(d, pool.pts_buf, (size_t)max_pts * 8u);
    verts_buf = ensure_priv_buf(d, pool.verts_buf, (size_t)max_verts * 16u);
  }
  if (!vs_buf || !cp_buf || !pc_buf || !factors_buf || !counts_buf || !offsets_buf || !pts_buf || !verts_buf) return false;

  TessRefCBHost *cb_cpu = nullptr;
  const uint64_t cb_va = alloc(sizeof(TessRefCBHost), 16, (void **)&cb_cpu);
  std::memset(cb_cpu, 0, sizeof(TessRefCBHost));
  cb_cpu->count = count;
  cb_cpu->instances = instances;
  cb_cpu->start_vertex = start_vertex;
  cb_cpu->start_instance = start_instance;
  cb_cpu->in_cp = in_cp;
  cb_cpu->out_cp = out_cp;
  cb_cpu->patches_per_inst = ppi;
  cb_cpu->total_patches = total_patches;
  cb_cpu->domain = st.plan.domain;
  cb_cpu->partitioning = st.plan.partitioning;
  cb_cpu->output_prim = st.plan.output_prim;
  cb_cpu->corners_per_prim = st.plan.corners_per_prim;
  cb_cpu->max_tess_factor = st.plan.max_tess_factor;
  cb_cpu->gs_vertex_stride = gs_vertex_stride;
  cb_cpu->max_points = max_pts;
  cb_cpu->max_verts = max_verts;
  cb_cpu->indexed = indexed ? 1u : 0u;
  cb_cpu->base_vertex = base_vertex;
  cb_cpu->ib_stride = ib_stride;
  cb_cpu->ib_size = ib_size;
  cb_cpu->indirect_is_indexed = indexed ? 1u : 0u;
  cb_cpu->base_patch = base_patch;
  cb_cpu->pred_va_lo = (uint32_t)(pred_va & 0xffffffffull);
  cb_cpu->pred_va_hi = (uint32_t)(pred_va >> 32);
  cb_cpu->pred_op = pred_op;
  cb_cpu->override_root_va_lo = (uint32_t)(override_root_va & 0xffffffffull);
  cb_cpu->override_root_va_hi = (uint32_t)(override_root_va >> 32);
  cb_cpu->override_root_dwords = override_root_va ? (std::min<uint32_t>(st.cs_layout.orig_size, st.ds_layout.orig_size) / 4u) : 0u;
  cb_cpu->gs_instance_count = std::max<uint32_t>(1u, st.plan.gs_instance_count);

  TessIndirectOutHost *ind_cpu = nullptr;
  const uint64_t ind_va = alloc(sizeof(TessIndirectOutHost), 16, (void **)&ind_cpu);
  std::memset(ind_cpu, 0, sizeof(TessIndirectOutHost));

  const uint64_t zva = zero_vb ? zero_vb.gpuAddress : 0ull;
  const uint64_t eff_ib_va = (indexed && ib_va) ? ib_va : zva;
  const uint64_t eff_cp_va = st.plan.pass_through_hs ? vs_buf.gpuAddress : cp_buf.gpuAddress;
  const uint64_t vs_root = build_cs_root(alloc, st.cs_layout, user_root_cpu, user_root_size,
                                         cb_va, eff_ib_va, zva, vs_buf.gpuAddress, zva);
  const uint64_t hscp_root = build_cs_root(alloc, st.cs_layout, user_root_cpu, user_root_size,
                                           cb_va, vs_buf.gpuAddress, zva, cp_buf.gpuAddress, zva);
  const uint64_t hspc_root = build_cs_root(alloc, st.cs_layout, user_root_cpu, user_root_size,
                                           cb_va, vs_buf.gpuAddress, eff_cp_va,
                                           pc_buf.gpuAddress, factors_buf.gpuAddress);

  void *ds_root_cpu = nullptr;
  const size_t ds_root_sz = std::max<size_t>(16u, st.ds_layout.total_size);
  const uint64_t ds_root_va = alloc(ds_root_sz, 16, &ds_root_cpu);
  std::memset(ds_root_cpu, 0, ds_root_sz);
  if (user_root_cpu && user_root_size && st.ds_layout.orig_size) {
    std::memcpy(ds_root_cpu, user_root_cpu, std::min<size_t>(user_root_size, st.ds_layout.orig_size));
  }
  {
    auto *b = static_cast<uint8_t *>(ds_root_cpu);
    const uint64_t ev = verts_buf.gpuAddress, cpv = eff_cp_va, pcv = pc_buf.gpuAddress;
    if (st.ds_layout.static_offset != UINT32_MAX && st.ds_layout.static_va)
      std::memcpy(b + st.ds_layout.static_offset, &st.ds_layout.static_va, 8);
    if (st.ds_layout.srv_offset[0] != UINT32_MAX) std::memcpy(b + st.ds_layout.srv_offset[0], &ev, 8);
    if (st.ds_layout.srv_offset[1] != UINT32_MAX) std::memcpy(b + st.ds_layout.srv_offset[1], &cpv, 8);
    if (st.ds_layout.srv_offset[2] != UINT32_MAX) std::memcpy(b + st.ds_layout.srv_offset[2], &pcv, 8);
  }

  auto disp_barrier = [&]() {
    [enc barrierAfterEncoderStages:MTLStageDispatch
                beforeEncoderStages:MTLStageDispatch
                  visibilityOptions:MTL4VisibilityOptionDevice];
  };

  if (indirect && indirect_args_va) {
    [enc setComputePipelineState:pso_prep];
    [aux_args setAddress:cb_va atIndex:0];
    [aux_args setAddress:indirect_args_va atIndex:1];
    [aux_args setAddress:ind_va atIndex:2];
    [aux_args setAddress:vs_root atIndex:3];
    [aux_args setAddress:hscp_root atIndex:4];
    [aux_args setAddress:hspc_root atIndex:5];
    [aux_args setAddress:ds_root_va atIndex:6];
    [enc setArgumentTable:aux_args];
    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    disp_barrier();
  }

  [aux_args setAddress:res_heap_va ? res_heap_va : zva atIndex:kIRDescriptorHeapBindPoint];
  [aux_args setAddress:smp_heap_va ? smp_heap_va : zva atIndex:kIRSamplerHeapBindPoint];

  [enc setComputePipelineState:st.vs_pso];
  [aux_args setAddress:vs_root atIndex:kIRArgumentBufferBindPoint];
  [enc setArgumentTable:aux_args];
  if (indirect && indirect_args_va) {
    [enc dispatchThreadgroupsWithIndirectBuffer:ind_va + offsetof(TessIndirectOutHost, vs_grid_x)
                          threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
  } else {
    const uint32_t vs_inv = total_patches * in_cp;
    const uint32_t vs_g = (vs_inv + 63u) / 64u;
    [enc dispatchThreadgroups:MTLSizeMake(vs_g, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
  }
  disp_barrier();

  if (!st.plan.pass_through_hs) {
    [enc setComputePipelineState:st.hs_cp_pso];
    [aux_args setAddress:hscp_root atIndex:kIRArgumentBufferBindPoint];
    [enc setArgumentTable:aux_args];
    if (indirect && indirect_args_va) {
      [enc dispatchThreadgroupsWithIndirectBuffer:ind_va + offsetof(TessIndirectOutHost, hs_grid_x)
                            threadsPerThreadgroup:MTLSizeMake(out_cp, 1, 1)];
    } else {
      [enc dispatchThreadgroups:MTLSizeMake(total_patches, 1, 1) threadsPerThreadgroup:MTLSizeMake(out_cp, 1, 1)];
    }
    disp_barrier();
  }

  [enc setComputePipelineState:st.hs_pc_pso];
  [aux_args setAddress:hspc_root atIndex:kIRArgumentBufferBindPoint];
  [enc setArgumentTable:aux_args];
  if (indirect && indirect_args_va) {
    [enc dispatchThreadgroupsWithIndirectBuffer:ind_va + offsetof(TessIndirectOutHost, tess_grid_x)
                          threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
  } else {
    const uint32_t tg = (total_patches + 63u) / 64u;
    [enc dispatchThreadgroups:MTLSizeMake(tg, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
  }
  disp_barrier();

  [enc setComputePipelineState:pso_count];
  [aux_args setAddress:cb_va atIndex:0];
  [aux_args setAddress:factors_buf.gpuAddress atIndex:1];
  [aux_args setAddress:counts_buf.gpuAddress atIndex:2];
  [enc setArgumentTable:aux_args];
  if (indirect && indirect_args_va) {
    [enc dispatchThreadgroupsWithIndirectBuffer:ind_va + offsetof(TessIndirectOutHost, tess_grid_x)
                          threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
  } else {
    const uint32_t tg = (total_patches + 63u) / 64u;
    [enc dispatchThreadgroups:MTLSizeMake(tg, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
  }
  disp_barrier();

  [enc setComputePipelineState:pso_scan];
  [aux_args setAddress:cb_va atIndex:0];
  [aux_args setAddress:counts_buf.gpuAddress atIndex:1];
  [aux_args setAddress:offsets_buf.gpuAddress atIndex:2];
  [aux_args setAddress:ind_va atIndex:3];
  [enc setArgumentTable:aux_args];
  [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
  disp_barrier();

  [enc setComputePipelineState:pso_emit];
  [aux_args setAddress:cb_va atIndex:0];
  [aux_args setAddress:factors_buf.gpuAddress atIndex:1];
  [aux_args setAddress:offsets_buf.gpuAddress atIndex:2];
  [aux_args setAddress:pts_buf.gpuAddress atIndex:3];
  [aux_args setAddress:verts_buf.gpuAddress atIndex:4];
  [enc setArgumentTable:aux_args];
  if (indirect && indirect_args_va) {
    [enc dispatchThreadgroupsWithIndirectBuffer:ind_va + offsetof(TessIndirectOutHost, tess_grid_x)
                          threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
  } else {
    const uint32_t tg = (total_patches + 63u) / 64u;
    [enc dispatchThreadgroups:MTLSizeMake(tg, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
  }

  out->emit_verts_va = verts_buf.gpuAddress;
  out->hs_cp_va = eff_cp_va;
  out->hs_pc_va = pc_buf.gpuAddress;
  out->draw_args_va = ind_va + offsetof(TessIndirectOutHost, draw_vertex_count);
  out->gs_grid_va = ind_va + offsetof(TessIndirectOutHost, gs_grid_x);
  out->ds_root_va = ds_root_va;
  out->ds_root_cpu = static_cast<const uint8_t *>(ds_root_cpu);
  out->max_verts = max_verts;
  out->max_prims = st.plan.corners_per_prim ? (max_verts / st.plan.corners_per_prim) : max_verts;
  return true;
}

}
