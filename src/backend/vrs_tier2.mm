#include "vrs_tier2.hpp"
#include "dxil_vrs.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

namespace d3d12mtl::backend {

bool vrs_dxbc_to_dxil(const void *dxbc, size_t size, std::vector<uint8_t> *out, std::string &error);
bool convert_fragment_for_vrs(Device *d, RootSignature *rs, bool also_vpd, const void *code, size_t size,
                              id<MTLLibrary> __strong *out_lib, NSString *__strong *out_name,
                              Pipeline::SidecarLayout *out_layout, std::string &error,
                              uint8_t ps_int_rt, uint32_t eff_sample_mask, uint32_t ps_rt_sc,
                              const uint8_t *ps_rt_kinds, bool ps_a2c);
id<MTLRenderPipelineState> compile_vrs_rpd(Device *d, MTL4RenderPipelineDescriptor *rpd, std::string &error);
id<MTLRenderPipelineState> compile_vrs_mpd(Device *d, MTL4MeshRenderPipelineDescriptor *mpd, std::string &error);

namespace {

struct VrsImgState {
  id<MTLBuffer> buf = nil;
  uint32_t cap = 0;
};

std::mutex g_vrs_mu;
std::unordered_map<Device *, VrsImgState> g_vrs_devs;

}

void vrs_device_cleanup(Device *d) {
  std::lock_guard<std::mutex> lk(g_vrs_mu);
  g_vrs_devs.erase(d);
}

bool vrs_prepare_image_buffer(Device *d, id<MTL4ComputeCommandEncoder> enc, id<MTLTexture> tex,
                              uint32_t w, uint32_t h, uint64_t *out_va, uint32_t *out_row_bytes) {
  if (!d || !enc || !tex || !w || !h || !out_va || !out_row_bytes) return false;
  const uint32_t row = (w + 15u) & ~15u;
  const uint32_t need = std::max<uint32_t>(64u, row * h);
  id<MTLBuffer> buf = nil;
  {
    std::lock_guard<std::mutex> lk(g_vrs_mu);
    auto &st = g_vrs_devs[d];
    if (!st.buf || st.cap < need) {
      const uint32_t sz = std::max<uint32_t>(need, 4096u);
      id<MTLBuffer> b = [d->mtl newBufferWithLength:sz options:MTLResourceStorageModePrivate];
      if (!b) return false;
      d->add(b);
      d->commit_residency();
      st.buf = b;
      st.cap = sz;
    }
    buf = st.buf;
  }
  [enc barrierAfterQueueStages:MTLStageAll
                  beforeStages:MTLStageBlit
             visibilityOptions:MTL4VisibilityOptionDevice];
  [enc copyFromTexture:tex
           sourceSlice:0
           sourceLevel:0
          sourceOrigin:MTLOriginMake(0, 0, 0)
            sourceSize:MTLSizeMake(w, h, 1)
              toBuffer:buf
     destinationOffset:0
destinationBytesPerRow:row
destinationBytesPerImage:row * h];
  [enc barrierAfterEncoderStages:MTLStageBlit
             beforeEncoderStages:MTLStageDispatch | MTLStageBlit
               visibilityOptions:MTL4VisibilityOptionDevice];
  *out_va = buf.gpuAddress;
  *out_row_bytes = row;
  return true;
}

id<MTLRenderPipelineState> vrs_get_or_compile_pso(Device *d, Pipeline *P) {
  if (!d || !P || !P->vrs_state) return nil;
  auto &vs = *P->vrs_state;
  std::lock_guard<std::mutex> lk(vs.lock);
  if (vs.pso) return vs.pso;
  if (vs.attempted) return nil;
  vs.attempted = true;
  if (vs.ps_src.empty() || !vs.rs) return nil;
  const void *sp = vs.ps_src.data();
  size_t sn = vs.ps_src.size();
  std::vector<uint8_t> dxil_buf, patched_buf;
  std::string err;
  if (sn >= 32 && std::memcmp(sp, "DXBC", 4) == 0) {
    bool is_sm5 = false;
    uint32_t parts = 0;
    std::memcpy(&parts, (const uint8_t *)sp + 28, 4);
    for (uint32_t i = 0; i < parts && 32 + (size_t)i * 4 + 4 <= sn; i++) {
      uint32_t off = 0;
      std::memcpy(&off, (const uint8_t *)sp + 32 + i * 4, 4);
      if ((size_t)off + 4 <= sn && (std::memcmp((const uint8_t *)sp + off, "SHEX", 4) == 0 ||
                                    std::memcmp((const uint8_t *)sp + off, "SHDR", 4) == 0)) {
        is_sm5 = true;
        break;
      }
    }
    if (is_sm5) {
      if (!vrs_dxbc_to_dxil(sp, sn, &dxil_buf, err)) {
        BERR("VRS PS dxbc_to_dxil failed: %s", err.c_str());
        return nil;
      }
      sp = dxil_buf.data();
      sn = dxil_buf.size();
    }
  }
  int rep = 0;
  if (!dxil_patch_vrs_ps(sp, sn, vs.prim_row, vs.prim_col, &patched_buf, &rep, err) || rep <= 0) {
    BERR("VRS PS patch failed: %s", err.c_str());
    return nil;
  }
  id<MTLLibrary> psLib = nil;
  NSString *psName = nil;
  Pipeline::SidecarLayout sc_layout;
  if (!convert_fragment_for_vrs(d, vs.rs, vs.also_vpd, patched_buf.data(), patched_buf.size(), &psLib, &psName,
                                &sc_layout, err, vs.ps_int_rt, vs.eff_sample_mask, vs.rt_sc, vs.rt_kinds, vs.ps_a2c)) {
    BERR("VRS PS convert failed: %s", err.c_str());
    return nil;
  }
  MTL4LibraryFunctionDescriptor *ff = [MTL4LibraryFunctionDescriptor new];
  ff.library = psLib;
  ff.name = psName;
  id<MTLRenderPipelineState> built = nil;
  if (vs.is_mesh_pipe && vs.mpd) {
    MTL4MeshRenderPipelineDescriptor *mpd = [vs.mpd copy];
    mpd.fragmentFunctionDescriptor = ff;
    built = compile_vrs_mpd(d, mpd, err);
  } else if (vs.rpd) {
    MTL4RenderPipelineDescriptor *rpd = [vs.rpd copy];
    rpd.fragmentFunctionDescriptor = ff;
    built = compile_vrs_rpd(d, rpd, err);
  }
  if (!built) {
    BERR("VRS PSO compile failed: %s", err.c_str());
    return nil;
  }
  vs.sc_layout = sc_layout;
  vs.pso = built;
  return built;
}

}
