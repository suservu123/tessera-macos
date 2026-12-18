#include <atomic>

#include "backend.hpp"
#include "diag_capture.hpp"
#include "ps_rootconst_spec.hpp"
#include "pso_format_variants.hpp"
#include "sample_mask_fs.hpp"
#include "tbo_lazy.hpp"
#include "dsv_ro_state.hpp"
#include "compiler_guard.hpp"
#include "gpu_guard.hpp"
#include "dxil_lower_msc.hpp"
#include "dxil_viewport_idx.hpp"
#include "dxil_patch_id.hpp"
#include "dxil_msaa_emu.hpp"
#include "dxil_float_blend.hpp"
#include "dxil_vtx_norm.hpp"
#include "dxil_cmp_sample.hpp"
#include "dxil_null_uav_guard.hpp"
#include "dxil_ps_msaa_uav.hpp"
#include "dxil_early_depth.hpp"
#include "dxil_view_id.hpp"
#include "desc_sidecar_bk.hpp"
#include "atomic64_locks.hpp"
#include "dxil_atomic64_full.hpp"
#include "pso_qos.hpp"
#include "dxil_desc_sidecar.hpp"
#include "dxil_sampler_sidecar.hpp"
#include "dxil_feedback.hpp"
#include "dxil_vrs.hpp"
#include "vrs_tier2.hpp"
#include "depth_bias_emu.hpp"
#include "viewport_reach.hpp"
#include "tir_forced_samples.hpp"
#include "tess_ref.hpp"
#include "dxil_point_gs_vs.hpp"
#include "dxil_coherent_loop.hpp"
#include "dxil_psout_cast.hpp"
#include "dxil_gs_limit.hpp"
#include "dxil_gs_point_emit.hpp"
#include "dxil_mesh_grid.hpp"
#include "dxil_cull_prim.hpp"
#include "dxil_raster_line.hpp"
#include "dxil_conservative.hpp"
#include "dxil_so_gs.hpp"
#include "dxil_wave_helpers.hpp"
#include "dxil_sm67.hpp"
#include "dxil_denorm_preserve.hpp"
#include "dxil_d24_quant.hpp"
#include "rt_split.hpp"
#include "../common/stages.hpp"

#include <metal_irconverter/metal_irconverter.h>

#define IR_PRIVATE_IMPLEMENTATION
#define IR_INLINE
typedef id<MTLBuffer> buffer_t;
#include <metal_irconverter_runtime/ir_tessellator_tables.h>
#undef IR_INLINE
#undef IR_PRIVATE_IMPLEMENTATION

#include <dlfcn.h>
#include <libkern/OSByteOrder.h>
#include <mach-o/dyld.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <malloc/malloc.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <CommonCrypto/CommonDigest.h>
#import <QuartzCore/QuartzCore.h>
#include <cstddef>
#include <cstring>
#include <memory>
#include <functional>
#include <thread>
#include <deque>
#include <set>
#include <pthread.h>
#include <QuartzCore/QuartzCore.h>

namespace d3d12mtl::backend {

bool dxil_declares_uav(const void *ptr, uint64_t size);

static_assert(MTLStencilOperationKeep == 0 && MTLStencilOperationDecrementWrap == 7);

static_assert(D3DMTL_ROOT_PARAM_TABLE == IRRootParameterTypeDescriptorTable);
static_assert(D3DMTL_ROOT_PARAM_CONSTANTS == IRRootParameterType32BitConstants);
static_assert(D3DMTL_ROOT_PARAM_CBV == IRRootParameterTypeCBV);
static_assert(D3DMTL_ROOT_PARAM_SRV == IRRootParameterTypeSRV);
static_assert(D3DMTL_ROOT_PARAM_UAV == IRRootParameterTypeUAV);
static_assert(D3DMTL_RANGE_SRV == IRDescriptorRangeTypeSRV && D3DMTL_RANGE_UAV == IRDescriptorRangeTypeUAV);
static_assert(D3DMTL_RANGE_CBV == IRDescriptorRangeTypeCBV && D3DMTL_RANGE_SAMPLER == IRDescriptorRangeTypeSampler);
static_assert(sizeof(d3dmtl_root_param) == 32 && sizeof(d3dmtl_descriptor_range) == 24);
static_assert(sizeof(d3dmtl_static_sampler) == sizeof(IRStaticSamplerDescriptor));
static_assert(offsetof(d3dmtl_static_sampler, shader_register) == offsetof(IRStaticSamplerDescriptor, ShaderRegister));
static_assert(offsetof(d3dmtl_static_sampler, visibility) == offsetof(IRStaticSamplerDescriptor, ShaderVisibility));
static_assert(IRFilterMinMagMipLinear == 0x15 && IRTextureAddressModeClamp == 3 && IRComparisonFunctionLessEqual == 4);

static_assert(IRShaderVisibilityAll == 0 && IRShaderVisibilityVertex == 1 && IRShaderVisibilityPixel == 5 &&
              IRShaderVisibilityMesh == 7);

namespace {

struct Msc {
#define MSC_FN(name) decltype(&::name) name = nullptr;
  MSC_FN(IRCompilerCreate)
  MSC_FN(IRCompilerDestroy)
  MSC_FN(IRCompilerSetMinimumGPUFamily)
  MSC_FN(IRCompilerSetMinimumDeploymentTarget)
  MSC_FN(IRCompilerSetGlobalRootSignature)
  MSC_FN(IRCompilerSetCompatibilityFlags)
  MSC_FN(IRCompilerAllocCompileAndLink)
  MSC_FN(IRObjectCreateFromDXIL)
  MSC_FN(IRObjectDestroy)
  MSC_FN(IRObjectGetMetalIRShaderStage)
  MSC_FN(IRObjectGetMetalLibBinary)
  MSC_FN(IRObjectGetReflection)
  MSC_FN(IRMetalLibBinaryCreate)
  MSC_FN(IRMetalLibBinaryDestroy)
  MSC_FN(IRMetalLibGetBytecodeData)
  MSC_FN(IRShaderReflectionCreate)
  MSC_FN(IRShaderReflectionDestroy)
  MSC_FN(IRShaderReflectionGetEntryPointFunctionName)
  MSC_FN(IRShaderReflectionCopyComputeInfo)
  MSC_FN(IRShaderReflectionCopyVertexInfo)
  MSC_FN(IRShaderReflectionReleaseVertexInfo)
  MSC_FN(IRShaderReflectionReleaseComputeInfo)
  MSC_FN(IRShaderReflectionCopyMeshInfo)
  MSC_FN(IRShaderReflectionReleaseMeshInfo)
  MSC_FN(IRShaderReflectionCopyAmplificationInfo)
  MSC_FN(IRShaderReflectionReleaseAmplificationInfo)
  MSC_FN(IRErrorGetCode)
  MSC_FN(IRErrorDestroy)
  MSC_FN(IRRootSignatureCreateFromDescriptor)
  MSC_FN(IRRootSignatureDestroy)
  MSC_FN(IRRootSignatureGetResourceCount)
  MSC_FN(IRRootSignatureGetResourceLocations)
  MSC_FN(IRCompilerEnableGeometryAndTessellationEmulation)
  MSC_FN(IRCompilerSetStageInGenerationMode)
  MSC_FN(IRCompilerSetInputTopology)
  MSC_FN(IRMetalLibSynthesizeStageInFunction)
  MSC_FN(IRShaderReflectionCopyGeometryInfo)
  MSC_FN(IRShaderReflectionReleaseGeometryInfo)
  MSC_FN(IRShaderReflectionCopyHullInfo)
  MSC_FN(IRShaderReflectionReleaseHullInfo)
  MSC_FN(IRShaderReflectionCopyDomainInfo)
  MSC_FN(IRShaderReflectionReleaseDomainInfo)
  MSC_FN(IRShaderReflectionCopyFragmentInfo)
  MSC_FN(IRShaderReflectionReleaseFragmentInfo)
  MSC_FN(IRCompilerSetFramebufferFetchResourceSpace)
  MSC_FN(IRCompilerSetDualSourceBlendingConfiguration)
  MSC_FN(IRCompilerIgnoreDebugInformation)
  MSC_FN(IRCompilerSetValidationFlags)
  MSC_FN(IRCompilerSetIntRTMask)
  MSC_FN(IRCompilerSetSampleMask)
  void (*IRCompilerEnableFP64Emulation)(IRCompiler *, bool) = nullptr;
  void (*IRCompilerEnableFeedback)(IRCompiler *, bool) = nullptr;
  void (*IRCompilerSupportGloballyCoherent)(IRCompiler *, bool) = nullptr;
  void (*IRCompilerSupportRGB32TypedBuffers)(IRCompiler *, bool) = nullptr;
  void (*IRCompilerEnableGOSPayloadReadWAP)(IRCompiler *, bool) = nullptr;
#undef MSC_FN
  bool ok = false;
  std::string error;
};

Msc &msc() {
  static Msc m;
  static std::once_flag once;
  std::call_once(once, [] {
    const char *path = getenv("D3D12MTL_MSC_PATH");
    if (!path) path = "/usr/local/lib/libmetalirconverter.dylib";
    void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
      m.error = std::string("cannot load Metal Shader Converter (") + path + "): " + dlerror() +
                ". Install it from developer.apple.com/metal/shader-converter.";
      BERR("%s", m.error.c_str());
      return;
    }
    bool all = true;
#define MSC_LOAD(name)                                                                             \
  m.name = reinterpret_cast<decltype(m.name)>(dlsym(lib, #name));                                  \
  if (!m.name) { all = false; m.error += " missing " #name; }
    MSC_LOAD(IRCompilerCreate) MSC_LOAD(IRCompilerDestroy) MSC_LOAD(IRCompilerSetMinimumGPUFamily)
    MSC_LOAD(IRCompilerSetMinimumDeploymentTarget) MSC_LOAD(IRCompilerSetGlobalRootSignature)
    MSC_LOAD(IRCompilerSetCompatibilityFlags)
    MSC_LOAD(IRCompilerAllocCompileAndLink) MSC_LOAD(IRObjectCreateFromDXIL) MSC_LOAD(IRObjectDestroy)
    MSC_LOAD(IRObjectGetMetalIRShaderStage) MSC_LOAD(IRObjectGetMetalLibBinary) MSC_LOAD(IRObjectGetReflection)
    MSC_LOAD(IRMetalLibBinaryCreate) MSC_LOAD(IRMetalLibBinaryDestroy) MSC_LOAD(IRMetalLibGetBytecodeData)
    MSC_LOAD(IRShaderReflectionCreate) MSC_LOAD(IRShaderReflectionDestroy)
    MSC_LOAD(IRShaderReflectionGetEntryPointFunctionName) MSC_LOAD(IRErrorGetCode) MSC_LOAD(IRErrorDestroy)
    MSC_LOAD(IRShaderReflectionCopyComputeInfo) MSC_LOAD(IRShaderReflectionReleaseComputeInfo)
    MSC_LOAD(IRShaderReflectionCopyMeshInfo) MSC_LOAD(IRShaderReflectionReleaseMeshInfo)
    MSC_LOAD(IRShaderReflectionCopyAmplificationInfo) MSC_LOAD(IRShaderReflectionReleaseAmplificationInfo)
    MSC_LOAD(IRShaderReflectionCopyVertexInfo) MSC_LOAD(IRShaderReflectionReleaseVertexInfo)
    MSC_LOAD(IRRootSignatureCreateFromDescriptor) MSC_LOAD(IRRootSignatureDestroy)
    MSC_LOAD(IRRootSignatureGetResourceCount) MSC_LOAD(IRRootSignatureGetResourceLocations)
    MSC_LOAD(IRCompilerEnableGeometryAndTessellationEmulation) MSC_LOAD(IRCompilerSetStageInGenerationMode) MSC_LOAD(IRCompilerSetInputTopology)
    MSC_LOAD(IRMetalLibSynthesizeStageInFunction) MSC_LOAD(IRShaderReflectionCopyGeometryInfo)
    MSC_LOAD(IRShaderReflectionReleaseGeometryInfo) MSC_LOAD(IRShaderReflectionCopyFragmentInfo)
    MSC_LOAD(IRShaderReflectionReleaseFragmentInfo)
    MSC_LOAD(IRShaderReflectionCopyHullInfo) MSC_LOAD(IRShaderReflectionReleaseHullInfo)
    MSC_LOAD(IRShaderReflectionCopyDomainInfo) MSC_LOAD(IRShaderReflectionReleaseDomainInfo)
#undef MSC_LOAD
    m.IRCompilerSetFramebufferFetchResourceSpace =
        reinterpret_cast<decltype(m.IRCompilerSetFramebufferFetchResourceSpace)>(dlsym(lib, "IRCompilerSetFramebufferFetchResourceSpace"));
    m.IRCompilerSetDualSourceBlendingConfiguration =
        reinterpret_cast<decltype(m.IRCompilerSetDualSourceBlendingConfiguration)>(dlsym(lib, "IRCompilerSetDualSourceBlendingConfiguration"));
    m.IRCompilerIgnoreDebugInformation =
        reinterpret_cast<decltype(m.IRCompilerIgnoreDebugInformation)>(dlsym(lib, "IRCompilerIgnoreDebugInformation"));
    m.IRCompilerSetValidationFlags =
        reinterpret_cast<decltype(m.IRCompilerSetValidationFlags)>(dlsym(lib, "IRCompilerSetValidationFlags"));
    m.IRCompilerSetIntRTMask =
        reinterpret_cast<decltype(m.IRCompilerSetIntRTMask)>(dlsym(lib, "IRCompilerSetIntRTMask"));
    m.IRCompilerSetSampleMask =
        reinterpret_cast<decltype(m.IRCompilerSetSampleMask)>(dlsym(lib, "IRCompilerSetSampleMask"));
    m.IRCompilerEnableFP64Emulation =
        reinterpret_cast<decltype(m.IRCompilerEnableFP64Emulation)>(dlsym(lib, "_Z29IRCompilerEnableFP64EmulationP10IRCompilerb"));
    if (!m.IRCompilerEnableFP64Emulation)
      m.IRCompilerEnableFP64Emulation =
          reinterpret_cast<decltype(m.IRCompilerEnableFP64Emulation)>(dlsym(lib, "IRCompilerEnableFP64Emulation"));
    m.IRCompilerEnableFeedback =
        reinterpret_cast<decltype(m.IRCompilerEnableFeedback)>(dlsym(lib, "_Z24IRCompilerEnableFeedbackP10IRCompilerb"));
    m.IRCompilerSupportGloballyCoherent =
        reinterpret_cast<decltype(m.IRCompilerSupportGloballyCoherent)>(dlsym(lib, "_Z33IRCompilerSupportGloballyCoherentP10IRCompilerb"));
    m.IRCompilerSupportRGB32TypedBuffers =
        reinterpret_cast<decltype(m.IRCompilerSupportRGB32TypedBuffers)>(dlsym(lib, "_Z34IRCompilerSupportRGB32TypedBuffersP10IRCompilerb"));
    m.IRCompilerEnableGOSPayloadReadWAP =
        reinterpret_cast<decltype(m.IRCompilerEnableGOSPayloadReadWAP)>(dlsym(lib, "_Z32IRCompilerEnableGOSPayloadReadWAP10IRCompilerb"));
    if (!all) {
      m.error = "Metal Shader Converter at " + std::string(path) + " lacks symbols:" + m.error;
      BERR("%s", m.error.c_str());
      return;
    }
    m.ok = true;
    BLOG("Metal Shader Converter loaded from %s", path);
  });
  return m;
}

void set_error(char *out, size_t n, const std::string &s) {
  snprintf(out, n, "%s", s.c_str());
  BERR("%s", s.c_str());
}

}

struct RootSignature {
  Device *device = nullptr;
  IRRootSignature *ir = nullptr;
  id<MTLBuffer> static_table;
  std::string text;
  std::string sampler_text;

  struct Bind { uint32_t type, reg, count, space, top; int32_t index; uint32_t vis; };
  std::vector<Bind> binds;

  uint32_t flags = 0;
  std::vector<d3dmtl_root_param> raw_params;
  std::vector<std::vector<d3dmtl_descriptor_range>> raw_ranges;
  std::vector<d3dmtl_static_sampler> raw_samplers;
  std::vector<uint32_t> param_offsets;
  uint32_t top_level_size = 0;
  std::mutex alt_lock;
  std::unordered_map<uint64_t, std::unique_ptr<RootSignature>> alt_cache;
  struct SoRootSig {
    std::unique_ptr<RootSignature> rs;
    uint32_t cb_offset = 0;
    uint32_t vid_srv_offset = 0;
    uint32_t uav_offset[D3DMTL_MAX_SO_SLOTS] = {};
    uint32_t static_offset = UINT32_MAX;
    uint32_t orig_size = 0;
    uint32_t total_size = 0;
  };
  std::unique_ptr<SoRootSig> so_cache;
  struct VpDepthRootSig {
    std::unique_ptr<RootSignature> rs;
    uint32_t cb_offset = 0;
    uint32_t static_offset = UINT32_MAX;
    uint32_t orig_size = 0;
    uint32_t total_size = 0;
  };
  std::unique_ptr<VpDepthRootSig> vpd_cache;
  struct MeshGridRootSig {
    std::unique_ptr<RootSignature> rs;
    uint32_t cb_offset = 0;
    uint32_t static_offset = UINT32_MAX;
    uint32_t orig_size = 0;
    uint32_t total_size = 0;
  };
  std::unique_ptr<MeshGridRootSig> mg_cache;
  struct SidecarRootSig {
    std::unique_ptr<RootSignature> rs;
    Pipeline::SidecarLayout layout;
  };
  std::unique_ptr<SidecarRootSig> sc_cache[2];
  struct TessRefRootSig {
    std::unique_ptr<RootSignature> rs;
    TessRefRootLayout layout;
  };
  std::unique_ptr<TessRefRootSig> tess_cache[3];
  bool owns_static_table = true;
  id<MTLBuffer> static_smp_sc_buf;
  ~RootSignature() {
    if (ir) msc().IRRootSignatureDestroy(ir);
    if (static_table && owns_static_table) device->remove(static_table);
    if (static_smp_sc_buf) device->remove(static_smp_sc_buf);
  }
};

RootSignature *get_gs_cb_vs_rootsig(RootSignature *rs, uint32_t cb_reg, uint32_t cb_space, uint32_t *out_alt_space) {
  if (!rs || (rs->flags & 0x2u)) return nullptr;
  auto matches_param = [&](uint32_t i, uint32_t want_vis) -> bool {
    const d3dmtl_root_param &p = rs->raw_params[i];
    if (p.visibility != want_vis) return false;
    if (p.type == D3DMTL_ROOT_PARAM_CBV || p.type == D3DMTL_ROOT_PARAM_CONSTANTS)
      return p.shader_register == cb_reg && p.register_space == cb_space;
    if (p.type == D3DMTL_ROOT_PARAM_TABLE) {
      for (const auto &r : rs->raw_ranges[i]) {
        if (r.type == D3DMTL_RANGE_CBV && r.register_space == cb_space && cb_reg >= r.base_register &&
            (r.num_descriptors == UINT32_MAX || (uint64_t)(cb_reg - r.base_register) < (uint64_t)r.num_descriptors))
          return true;
      }
    }
    return false;
  };
  int p_idx = -1;
  uint32_t found_vis = 0;
  for (uint32_t i = 0; i < (uint32_t)rs->raw_params.size(); i++) {
    if (matches_param(i, 4u)) { p_idx = (int)i; found_vis = 4u; break; }
  }
  if (p_idx < 0) {
    for (uint32_t i = 0; i < (uint32_t)rs->raw_params.size(); i++) {
      if (matches_param(i, 0u)) { p_idx = (int)i; found_vis = 0u; break; }
    }
  }
  if (p_idx < 0) return nullptr;
  if (found_vis == 0u) {
    *out_alt_space = cb_space;
    return rs;
  }

  std::set<uint32_t> used_spaces;
  for (size_t i = 0; i < rs->raw_params.size(); i++) {
    const auto &p = rs->raw_params[i];
    if (p.type == D3DMTL_ROOT_PARAM_TABLE) {
      for (const auto &r : rs->raw_ranges[i]) used_spaces.insert(r.register_space);
    } else {
      used_spaces.insert(p.register_space);
    }
  }
  for (const auto &s : rs->raw_samplers) used_spaces.insert(s.register_space);
  uint32_t alt_space = 100;
  while (used_spaces.count(alt_space)) alt_space++;
  *out_alt_space = alt_space;

  const uint64_t ckey = ((uint64_t)(uint32_t)p_idx << 32) | alt_space;
  std::lock_guard<std::mutex> g(rs->alt_lock);
  if (auto it = rs->alt_cache.find(ckey); it != rs->alt_cache.end()) return it->second.get();

  Msc &m = msc();
  const uint32_t np = (uint32_t)rs->raw_params.size();
  std::vector<IRRootParameter1> ir(np);
  std::vector<std::vector<IRDescriptorRange1>> ranges(np);
  for (uint32_t i = 0; i < np; i++) {
    const d3dmtl_root_param &p = rs->raw_params[i];
    IRRootParameter1 &q = ir[i];
    memset(&q, 0, sizeof(q));
    q.ParameterType = (IRRootParameterType)p.type;
    q.ShaderVisibility = (i == (uint32_t)p_idx) ? IRShaderVisibilityVertex : (IRShaderVisibility)p.visibility;
    switch (p.type) {
    case D3DMTL_ROOT_PARAM_TABLE:
      for (const auto &r : rs->raw_ranges[i]) {
        uint32_t sp = (i == (uint32_t)p_idx) ? alt_space : r.register_space;
        ranges[i].push_back({(IRDescriptorRangeType)r.type, r.num_descriptors, r.base_register, sp,
                             (IRDescriptorRangeFlags)r.flags, r.offset_from_table_start});
      }
      q.DescriptorTable.NumDescriptorRanges = (uint32_t)ranges[i].size();
      q.DescriptorTable.pDescriptorRanges = ranges[i].data();
      break;
    case D3DMTL_ROOT_PARAM_CONSTANTS:
      q.Constants = {p.shader_register, (i == (uint32_t)p_idx) ? alt_space : p.register_space, p.num_32bit_values};
      break;
    default:
      q.Descriptor = {p.shader_register, (i == (uint32_t)p_idx) ? alt_space : p.register_space, IRRootDescriptorFlagNone};
      break;
    }
  }
  IRVersionedRootSignatureDescriptor desc;
  memset(&desc, 0, sizeof(desc));
  desc.version = IRRootSignatureVersion_1_1;
  desc.desc_1_1.NumParameters = np;
  desc.desc_1_1.pParameters = ir.data();
  desc.desc_1_1.Flags = (IRRootSignatureFlags)rs->flags;
  desc.desc_1_1.NumStaticSamplers = (uint32_t)rs->raw_samplers.size();
  desc.desc_1_1.pStaticSamplers = rs->raw_samplers.empty()
                                      ? nullptr
                                      : reinterpret_cast<IRStaticSamplerDescriptor *>(rs->raw_samplers.data());
  IRError *err = nullptr;
  IRRootSignature *alt_ir = m.IRRootSignatureCreateFromDescriptor(&desc, &err);
  if (!alt_ir) {
    BERR("cubemap GS alt rootsig creation failed (code %u)", err ? m.IRErrorGetCode(err) : 0);
    if (err) m.IRErrorDestroy(err);
    return nullptr;
  }
  const size_t expected_n = np + (rs->raw_samplers.empty() ? 0 : 1);
  const size_t got_n = m.IRRootSignatureGetResourceCount(alt_ir);
  bool layout_ok = (got_n == expected_n);
  if (layout_ok && got_n) {
    std::vector<IRResourceLocation> locs(got_n);
    m.IRRootSignatureGetResourceLocations(alt_ir, locs.data());
    for (uint32_t i = 0; i < np; i++) {
      if (locs[i].topLevelOffset != rs->param_offsets[i]) { layout_ok = false; break; }
    }
  }
  if (!layout_ok) {
    BERR("cubemap GS alt rootsig topLevelOffset mismatch (got %zu vs %zu)", got_n, expected_n);
    m.IRRootSignatureDestroy(alt_ir);
    return nullptr;
  }
  auto alt = std::make_unique<RootSignature>();
  alt->device = rs->device;
  alt->ir = alt_ir;
  alt->text = rs->text + "|gscb " + std::to_string(p_idx) + ":" + std::to_string(alt_space);
  RootSignature *ret = alt.get();
  rs->alt_cache.emplace(ckey, std::move(alt));
  return ret;
}

RootSignature::SoRootSig *get_so_rootsig(RootSignature *rs) {
  if (!rs) return nullptr;
  std::lock_guard<std::mutex> g(rs->alt_lock);
  if (rs->so_cache) return rs->so_cache.get();

  Msc &m = msc();
  const uint32_t np = (uint32_t)rs->raw_params.size();
  const uint32_t total_p = np + 2 + D3DMTL_MAX_SO_SLOTS;
  std::vector<IRRootParameter1> ir(total_p);
  std::vector<std::vector<IRDescriptorRange1>> ranges(np);
  for (uint32_t i = 0; i < np; i++) {
    const d3dmtl_root_param &p = rs->raw_params[i];
    IRRootParameter1 &q = ir[i];
    memset(&q, 0, sizeof(q));
    q.ParameterType = (IRRootParameterType)p.type;
    q.ShaderVisibility = (IRShaderVisibility)p.visibility;
    switch (p.type) {
    case D3DMTL_ROOT_PARAM_TABLE:
      for (const auto &r : rs->raw_ranges[i])
        ranges[i].push_back({(IRDescriptorRangeType)r.type, r.num_descriptors, r.base_register, r.register_space,
                             (IRDescriptorRangeFlags)r.flags, r.offset_from_table_start});
      q.DescriptorTable.NumDescriptorRanges = (uint32_t)ranges[i].size();
      q.DescriptorTable.pDescriptorRanges = ranges[i].data();
      break;
    case D3DMTL_ROOT_PARAM_CONSTANTS:
      q.Constants = {p.shader_register, p.register_space, p.num_32bit_values};
      break;
    default:
      q.Descriptor = {p.shader_register, p.register_space, IRRootDescriptorFlagNone};
      break;
    }
  }

  memset(&ir[np], 0, sizeof(IRRootParameter1));
  ir[np].ParameterType = IRRootParameterTypeCBV;
  ir[np].ShaderVisibility = IRShaderVisibilityAll;
  ir[np].Descriptor = {0u, kStreamOutSpace, IRRootDescriptorFlagNone};

  memset(&ir[np + 1], 0, sizeof(IRRootParameter1));
  ir[np + 1].ParameterType = IRRootParameterTypeSRV;
  ir[np + 1].ShaderVisibility = IRShaderVisibilityAll;
  ir[np + 1].Descriptor = {0u, kStreamOutSpace, IRRootDescriptorFlagNone};

  for (uint32_t s = 0; s < D3DMTL_MAX_SO_SLOTS; s++) {
    IRRootParameter1 &q = ir[np + 2 + s];
    memset(&q, 0, sizeof(q));
    q.ParameterType = IRRootParameterTypeUAV;
    q.ShaderVisibility = IRShaderVisibilityAll;
    q.Descriptor = {s, kStreamOutSpace, IRRootDescriptorFlagNone};
  }

  IRVersionedRootSignatureDescriptor desc;
  memset(&desc, 0, sizeof(desc));
  desc.version = IRRootSignatureVersion_1_1;
  desc.desc_1_1.NumParameters = total_p;
  desc.desc_1_1.pParameters = ir.data();
  desc.desc_1_1.Flags = (IRRootSignatureFlags)(rs->flags & ~0x12u);
  desc.desc_1_1.NumStaticSamplers = (uint32_t)rs->raw_samplers.size();
  desc.desc_1_1.pStaticSamplers = rs->raw_samplers.empty()
                                      ? nullptr
                                      : reinterpret_cast<IRStaticSamplerDescriptor *>(rs->raw_samplers.data());
  IRError *err = nullptr;
  IRRootSignature *so_ir = m.IRRootSignatureCreateFromDescriptor(&desc, &err);
  if (!so_ir) {
    BERR("stream output rootsig creation failed (code %u)", err ? m.IRErrorGetCode(err) : 0);
    if (err) m.IRErrorDestroy(err);
    return nullptr;
  }
  const size_t expected_n = total_p + (rs->raw_samplers.empty() ? 0 : 1);
  const size_t got_n = m.IRRootSignatureGetResourceCount(so_ir);
  if (got_n != expected_n) {
    BERR("stream output rootsig resource count mismatch (got %zu vs %zu)", got_n, expected_n);
    m.IRRootSignatureDestroy(so_ir);
    return nullptr;
  }
  std::vector<IRResourceLocation> locs(got_n);
  m.IRRootSignatureGetResourceLocations(so_ir, locs.data());
  for (uint32_t i = 0; i < np; i++) {
    if (locs[i].topLevelOffset != rs->param_offsets[i]) {
      BERR("stream output rootsig param %u offset mismatch (%u vs %u)", i, locs[i].topLevelOffset, rs->param_offsets[i]);
      m.IRRootSignatureDestroy(so_ir);
      return nullptr;
    }
  }
  auto info = std::make_unique<RootSignature::SoRootSig>();
  info->rs = std::make_unique<RootSignature>();
  info->rs->device = rs->device;
  info->rs->ir = so_ir;
  info->rs->text = rs->text + "|so";
  info->cb_offset = locs[np].topLevelOffset;
  info->vid_srv_offset = locs[np + 1].topLevelOffset;
  for (uint32_t s = 0; s < D3DMTL_MAX_SO_SLOTS; s++)
    info->uav_offset[s] = locs[np + 2 + s].topLevelOffset;
  info->static_offset = rs->raw_samplers.empty() ? UINT32_MAX : locs[got_n - 1].topLevelOffset;
  info->orig_size = rs->top_level_size;
  uint32_t end = 0;
  for (size_t i = 0; i < got_n; i++)
    end = std::max<uint32_t>(end, locs[i].topLevelOffset + (uint32_t)locs[i].sizeBytes);
  info->total_size = (std::max<uint32_t>(end, 16u) + 15u) & ~15u;
  RootSignature::SoRootSig *ret = info.get();
  rs->so_cache = std::move(info);
  return ret;
}

RootSignature::VpDepthRootSig *get_vpd_rootsig(RootSignature *rs) {
  if (!rs) return nullptr;
  std::lock_guard<std::mutex> g(rs->alt_lock);
  if (rs->vpd_cache) return rs->vpd_cache.get();

  Msc &m = msc();
  const uint32_t np = (uint32_t)rs->raw_params.size();
  const uint32_t total_p = np + 1;
  std::vector<IRRootParameter1> ir(total_p);
  std::vector<std::vector<IRDescriptorRange1>> ranges(np);
  for (uint32_t i = 0; i < np; i++) {
    const d3dmtl_root_param &p = rs->raw_params[i];
    IRRootParameter1 &q = ir[i];
    memset(&q, 0, sizeof(q));
    q.ParameterType = (IRRootParameterType)p.type;
    q.ShaderVisibility = (IRShaderVisibility)p.visibility;
    switch (p.type) {
    case D3DMTL_ROOT_PARAM_TABLE:
      for (const auto &r : rs->raw_ranges[i])
        ranges[i].push_back({(IRDescriptorRangeType)r.type, r.num_descriptors, r.base_register, r.register_space,
                             (IRDescriptorRangeFlags)r.flags, r.offset_from_table_start});
      q.DescriptorTable.NumDescriptorRanges = (uint32_t)ranges[i].size();
      q.DescriptorTable.pDescriptorRanges = ranges[i].data();
      break;
    case D3DMTL_ROOT_PARAM_CONSTANTS:
      q.Constants = {p.shader_register, p.register_space, p.num_32bit_values};
      break;
    default:
      q.Descriptor = {p.shader_register, p.register_space, IRRootDescriptorFlagNone};
      break;
    }
  }
  memset(&ir[np], 0, sizeof(IRRootParameter1));
  ir[np].ParameterType = IRRootParameterTypeCBV;
  ir[np].ShaderVisibility = IRShaderVisibilityPixel;
  ir[np].Descriptor = {0u, kVpDepthSpace, IRRootDescriptorFlagNone};

  IRVersionedRootSignatureDescriptor desc;
  memset(&desc, 0, sizeof(desc));
  desc.version = IRRootSignatureVersion_1_1;
  desc.desc_1_1.NumParameters = total_p;
  desc.desc_1_1.pParameters = ir.data();
  desc.desc_1_1.Flags = (IRRootSignatureFlags)(rs->flags & ~0x12u);
  desc.desc_1_1.NumStaticSamplers = (uint32_t)rs->raw_samplers.size();
  desc.desc_1_1.pStaticSamplers = rs->raw_samplers.empty()
                                      ? nullptr
                                      : reinterpret_cast<IRStaticSamplerDescriptor *>(rs->raw_samplers.data());
  IRError *err = nullptr;
  IRRootSignature *vpd_ir = m.IRRootSignatureCreateFromDescriptor(&desc, &err);
  if (!vpd_ir) {
    if (err) m.IRErrorDestroy(err);
    return nullptr;
  }
  const size_t expected_n = total_p + (rs->raw_samplers.empty() ? 0 : 1);
  const size_t got_n = m.IRRootSignatureGetResourceCount(vpd_ir);
  if (got_n != expected_n) {
    m.IRRootSignatureDestroy(vpd_ir);
    return nullptr;
  }
  std::vector<IRResourceLocation> locs(got_n);
  m.IRRootSignatureGetResourceLocations(vpd_ir, locs.data());
  for (uint32_t i = 0; i < np; i++) {
    if (locs[i].topLevelOffset != rs->param_offsets[i]) {
      m.IRRootSignatureDestroy(vpd_ir);
      return nullptr;
    }
  }
  auto info = std::make_unique<RootSignature::VpDepthRootSig>();
  info->rs = std::make_unique<RootSignature>();
  info->rs->device = rs->device;
  info->rs->ir = vpd_ir;
  info->rs->text = rs->text + "|vpd";
  info->cb_offset = locs[np].topLevelOffset;
  info->static_offset = rs->raw_samplers.empty() ? UINT32_MAX : locs[got_n - 1].topLevelOffset;
  info->orig_size = rs->top_level_size;
  uint32_t end = 0;
  for (size_t i = 0; i < got_n; i++)
    end = std::max<uint32_t>(end, locs[i].topLevelOffset + (uint32_t)locs[i].sizeBytes);
  info->total_size = (std::max<uint32_t>(end, 16u) + 15u) & ~15u;
  RootSignature::VpDepthRootSig *ret = info.get();
  rs->vpd_cache = std::move(info);
  return ret;
}

RootSignature::TessRefRootSig *get_tess_rootsig(RootSignature *rs, uint32_t stage_mode) {
  if (!rs || stage_mode > 2u) return nullptr;
  std::lock_guard<std::mutex> g(rs->alt_lock);
  if (rs->tess_cache[stage_mode]) return rs->tess_cache[stage_mode].get();

  Msc &m = msc();
  const uint32_t np = (uint32_t)rs->raw_params.size();
  const bool is_cs = (stage_mode < 2u);
  const uint32_t extra = is_cs ? 5u : 3u;
  const uint32_t total_p = np + extra;
  auto remap_vis = [&](uint32_t v) -> uint32_t {
    if (stage_mode == 0u) return (v == 0u || v == 1u) ? 0u : 5u;
    if (stage_mode == 1u) return (v == 0u || v == 2u) ? 0u : 5u;
    if (v == 3u) return 1u;
    if (v == 1u) return 2u;
    return v;
  };

  std::vector<IRRootParameter1> ir(total_p);
  std::vector<std::vector<IRDescriptorRange1>> ranges(np);
  for (uint32_t i = 0; i < np; i++) {
    const d3dmtl_root_param &p = rs->raw_params[i];
    IRRootParameter1 &q = ir[i];
    memset(&q, 0, sizeof(q));
    q.ParameterType = (IRRootParameterType)p.type;
    q.ShaderVisibility = (IRShaderVisibility)remap_vis(p.visibility);
    switch (p.type) {
    case D3DMTL_ROOT_PARAM_TABLE:
      for (const auto &r : rs->raw_ranges[i])
        ranges[i].push_back({(IRDescriptorRangeType)r.type, r.num_descriptors, r.base_register, r.register_space,
                             (IRDescriptorRangeFlags)r.flags, r.offset_from_table_start});
      q.DescriptorTable.NumDescriptorRanges = (uint32_t)ranges[i].size();
      q.DescriptorTable.pDescriptorRanges = ranges[i].data();
      break;
    case D3DMTL_ROOT_PARAM_CONSTANTS:
      q.Constants = {p.shader_register, p.register_space, p.num_32bit_values};
      break;
    default:
      q.Descriptor = {p.shader_register, p.register_space, IRRootDescriptorFlagNone};
      break;
    }
  }
  if (is_cs) {
    const IRRootParameterType pts[5] = {
        IRRootParameterTypeCBV, IRRootParameterTypeSRV, IRRootParameterTypeSRV,
        IRRootParameterTypeUAV, IRRootParameterTypeUAV,
    };
    const uint32_t regs[5] = {0u, 0u, 1u, 0u, 1u};
    for (uint32_t k = 0; k < 5u; k++) {
      memset(&ir[np + k], 0, sizeof(IRRootParameter1));
      ir[np + k].ParameterType = pts[k];
      ir[np + k].ShaderVisibility = IRShaderVisibilityAll;
      ir[np + k].Descriptor = {regs[k], kTessRefSpace, IRRootDescriptorFlagNone};
    }
  } else {
    for (uint32_t k = 0; k < 3u; k++) {
      memset(&ir[np + k], 0, sizeof(IRRootParameter1));
      ir[np + k].ParameterType = IRRootParameterTypeSRV;
      ir[np + k].ShaderVisibility = IRShaderVisibilityVertex;
      ir[np + k].Descriptor = {k, kTessRefSpace, IRRootDescriptorFlagNone};
    }
  }

  std::vector<d3dmtl_static_sampler> smps = rs->raw_samplers;
  for (auto &s : smps) s.visibility = remap_vis(s.visibility);

  IRVersionedRootSignatureDescriptor desc;
  memset(&desc, 0, sizeof(desc));
  desc.version = IRRootSignatureVersion_1_1;
  desc.desc_1_1.NumParameters = total_p;
  desc.desc_1_1.pParameters = ir.data();
  desc.desc_1_1.Flags = (IRRootSignatureFlags)(rs->flags & ~0x1eu);
  desc.desc_1_1.NumStaticSamplers = (uint32_t)smps.size();
  desc.desc_1_1.pStaticSamplers = smps.empty() ? nullptr : reinterpret_cast<IRStaticSamplerDescriptor *>(smps.data());
  IRError *err = nullptr;
  IRRootSignature *tr_ir = m.IRRootSignatureCreateFromDescriptor(&desc, &err);
  if (!tr_ir) {
    if (err) m.IRErrorDestroy(err);
    return nullptr;
  }
  const size_t expected_n = total_p + (smps.empty() ? 0 : 1);
  const size_t got_n = m.IRRootSignatureGetResourceCount(tr_ir);
  if (got_n != expected_n) {
    m.IRRootSignatureDestroy(tr_ir);
    return nullptr;
  }
  std::vector<IRResourceLocation> locs(got_n);
  m.IRRootSignatureGetResourceLocations(tr_ir, locs.data());
  for (uint32_t i = 0; i < np; i++) {
    if (locs[i].topLevelOffset != rs->param_offsets[i]) {
      m.IRRootSignatureDestroy(tr_ir);
      return nullptr;
    }
  }

  auto info = std::make_unique<RootSignature::TessRefRootSig>();
  info->rs = std::make_unique<RootSignature>();
  info->rs->device = rs->device;
  info->rs->ir = tr_ir;
  info->rs->text = rs->text + (stage_mode == 0u ? "|tr_vs" : stage_mode == 1u ? "|tr_hs" : "|tr_ds");
  info->rs->sampler_text = rs->sampler_text;
  info->rs->flags = rs->flags & ~0x1eu;
  info->rs->static_table = rs->static_table;
  info->rs->owns_static_table = false;
  info->rs->raw_samplers = smps;
  info->rs->raw_params = rs->raw_params;
  info->rs->raw_ranges = rs->raw_ranges;
  info->rs->param_offsets.resize(total_p);
  for (uint32_t i = 0; i < np; i++) {
    info->rs->raw_params[i].visibility = remap_vis(info->rs->raw_params[i].visibility);
    info->rs->param_offsets[i] = locs[i].topLevelOffset;
  }
  if (!is_cs) {
    for (uint32_t k = 0; k < 3u; k++) {
      d3dmtl_root_param ep = {};
      ep.type = D3DMTL_ROOT_PARAM_SRV;
      ep.visibility = 1u;
      ep.shader_register = k;
      ep.register_space = kTessRefSpace;
      info->rs->raw_params.push_back(ep);
      info->rs->raw_ranges.emplace_back();
      info->rs->param_offsets[np + k] = locs[np + k].topLevelOffset;
    }
  } else {
    for (uint32_t k = 0; k < 5u; k++) info->rs->param_offsets[np + k] = locs[np + k].topLevelOffset;
  }

  TessRefRootLayout &lay = info->layout;
  lay.orig_size = rs->top_level_size;
  lay.static_offset = smps.empty() ? UINT32_MAX : locs[got_n - 1].topLevelOffset;
  lay.static_va = rs->static_table ? rs->static_table.gpuAddress : 0ull;
  if (is_cs) {
    lay.cb_offset = locs[np].topLevelOffset;
    lay.srv_offset[0] = locs[np + 1].topLevelOffset;
    lay.srv_offset[1] = locs[np + 2].topLevelOffset;
    lay.uav_offset[0] = locs[np + 3].topLevelOffset;
    lay.uav_offset[1] = locs[np + 4].topLevelOffset;
  } else {
    lay.srv_offset[0] = locs[np].topLevelOffset;
    lay.srv_offset[1] = locs[np + 1].topLevelOffset;
    lay.srv_offset[2] = locs[np + 2].topLevelOffset;
  }
  uint32_t end = 0;
  for (size_t i = 0; i < got_n; i++)
    end = std::max<uint32_t>(end, locs[i].topLevelOffset + (uint32_t)locs[i].sizeBytes);
  lay.total_size = (std::max<uint32_t>(end, 16u) + 15u) & ~15u;
  info->rs->top_level_size = lay.total_size;
  RootSignature::TessRefRootSig *ret = info.get();
  rs->tess_cache[stage_mode] = std::move(info);
  return ret;
}

RootSignature::MeshGridRootSig *get_mesh_grid_rootsig(RootSignature *rs) {
  if (!rs) return nullptr;
  std::lock_guard<std::mutex> g(rs->alt_lock);
  if (rs->mg_cache) return rs->mg_cache.get();
  Msc &m = msc();
  const uint32_t np = (uint32_t)rs->raw_params.size();
  const uint32_t total_p = np + 1;
  std::vector<IRRootParameter1> ir(total_p);
  std::vector<std::vector<IRDescriptorRange1>> ranges(np);
  for (uint32_t i = 0; i < np; i++) {
    const d3dmtl_root_param &p = rs->raw_params[i];
    IRRootParameter1 &q = ir[i];
    memset(&q, 0, sizeof(q));
    q.ParameterType = (IRRootParameterType)p.type;
    q.ShaderVisibility = (IRShaderVisibility)p.visibility;
    switch (p.type) {
    case D3DMTL_ROOT_PARAM_TABLE:
      for (const auto &r : rs->raw_ranges[i])
        ranges[i].push_back({(IRDescriptorRangeType)r.type, r.num_descriptors, r.base_register, r.register_space,
                             (IRDescriptorRangeFlags)r.flags, r.offset_from_table_start});
      q.DescriptorTable.NumDescriptorRanges = (uint32_t)ranges[i].size();
      q.DescriptorTable.pDescriptorRanges = ranges[i].data();
      break;
    case D3DMTL_ROOT_PARAM_CONSTANTS:
      q.Constants = {p.shader_register, p.register_space, p.num_32bit_values};
      break;
    default:
      q.Descriptor = {p.shader_register, p.register_space, IRRootDescriptorFlagNone};
      break;
    }
  }
  memset(&ir[np], 0, sizeof(IRRootParameter1));
  ir[np].ParameterType = IRRootParameterType32BitConstants;
  ir[np].ShaderVisibility = IRShaderVisibilityAll;
  ir[np].Constants = {0u, kMeshGridSpace, 4u};

  IRVersionedRootSignatureDescriptor desc;
  memset(&desc, 0, sizeof(desc));
  desc.version = IRRootSignatureVersion_1_1;
  desc.desc_1_1.NumParameters = total_p;
  desc.desc_1_1.pParameters = ir.data();
  desc.desc_1_1.Flags = (IRRootSignatureFlags)(rs->flags & ~0x12u);
  desc.desc_1_1.NumStaticSamplers = (uint32_t)rs->raw_samplers.size();
  desc.desc_1_1.pStaticSamplers = rs->raw_samplers.empty()
                                      ? nullptr
                                      : reinterpret_cast<IRStaticSamplerDescriptor *>(rs->raw_samplers.data());
  IRError *err = nullptr;
  IRRootSignature *mg_ir = m.IRRootSignatureCreateFromDescriptor(&desc, &err);
  if (!mg_ir) {
    if (err) m.IRErrorDestroy(err);
    return nullptr;
  }
  const size_t expected_n = total_p + (rs->raw_samplers.empty() ? 0 : 1);
  const size_t got_n = m.IRRootSignatureGetResourceCount(mg_ir);
  if (got_n != expected_n) {
    m.IRRootSignatureDestroy(mg_ir);
    return nullptr;
  }
  std::vector<IRResourceLocation> locs(got_n);
  m.IRRootSignatureGetResourceLocations(mg_ir, locs.data());
  for (uint32_t i = 0; i < np; i++) {
    if (locs[i].topLevelOffset != rs->param_offsets[i]) {
      m.IRRootSignatureDestroy(mg_ir);
      return nullptr;
    }
  }
  auto info = std::make_unique<RootSignature::MeshGridRootSig>();
  info->rs = std::make_unique<RootSignature>();
  info->rs->device = rs->device;
  info->rs->ir = mg_ir;
  info->rs->text = rs->text + "|mg";
  info->rs->raw_samplers = rs->raw_samplers;
  info->rs->sampler_text = rs->sampler_text;
  info->cb_offset = locs[np].topLevelOffset;
  info->static_offset = rs->raw_samplers.empty() ? UINT32_MAX : locs[got_n - 1].topLevelOffset;
  info->orig_size = rs->top_level_size;
  uint32_t end = 0;
  for (size_t i = 0; i < got_n; i++)
    end = std::max<uint32_t>(end, locs[i].topLevelOffset + (uint32_t)locs[i].sizeBytes);
  info->total_size = (std::max<uint32_t>(end, 16u) + 15u) & ~15u;
  RootSignature::MeshGridRootSig *ret = info.get();
  rs->mg_cache = std::move(info);
  return ret;
}

static void build_sidecar_maps(const RootSignature *rs, std::vector<SidecarTableMap> &tables,
                               std::vector<SidecarStaticSamplerMap> &statics) {
  tables.clear();
  statics.clear();
  if (!rs) return;
  for (uint32_t i = 0; i < (uint32_t)rs->raw_params.size(); i++) {
    if (rs->raw_params[i].type == D3DMTL_ROOT_PARAM_SRV) {
      SidecarTableMap tm;
      tm.res_class = D3DMTL_RANGE_SRV;
      tm.space = rs->raw_params[i].register_space;
      tm.base_reg = rs->raw_params[i].shader_register;
      tm.num_descs = 1u;
      tm.root_param = i;
      tm.table_offset = 0x80000000u;
      tables.push_back(tm);
      continue;
    }
    if (rs->raw_params[i].type != D3DMTL_ROOT_PARAM_TABLE) continue;
    uint32_t cur_off = 0;
    for (const auto &r : rs->raw_ranges[i]) {
      if (r.offset_from_table_start != UINT32_MAX) cur_off = r.offset_from_table_start;
      SidecarTableMap tm;
      tm.res_class = r.type;
      tm.space = r.register_space;
      tm.base_reg = r.base_register;
      tm.num_descs = r.num_descriptors;
      tm.root_param = i;
      tm.table_offset = cur_off;
      tables.push_back(tm);
      if (r.num_descriptors != UINT32_MAX) cur_off += r.num_descriptors;
    }
  }
  for (uint32_t i = 0; i < (uint32_t)rs->raw_samplers.size(); i++) {
    const auto &ss = rs->raw_samplers[i];
    const uint32_t red = (ss.filter >> 7) & 3u;
    const uint32_t fl = (red == 2u || red == 3u) ? 1u : 0u;
    statics.push_back({ss.register_space, ss.shader_register, i, ss.visibility, fl});
  }
}

RootSignature::SidecarRootSig *get_sidecar_rootsig(RootSignature *rs, bool also_vpd) {
  if (!rs) return nullptr;
  const int slot = also_vpd ? 1 : 0;
  std::lock_guard<std::mutex> g(rs->alt_lock);
  if (rs->sc_cache[slot]) return rs->sc_cache[slot].get();
  Msc &m = msc();
  const uint32_t np = (uint32_t)rs->raw_params.size();
  const uint32_t extra = also_vpd ? 8u : 7u;
  const uint32_t total_p = np + extra;
  std::vector<IRRootParameter1> ir(total_p);
  std::vector<std::vector<IRDescriptorRange1>> ranges(np);
  for (uint32_t i = 0; i < np; i++) {
    const d3dmtl_root_param &p = rs->raw_params[i];
    IRRootParameter1 &q = ir[i];
    memset(&q, 0, sizeof(q));
    q.ParameterType = (IRRootParameterType)p.type;
    q.ShaderVisibility = (IRShaderVisibility)p.visibility;
    switch (p.type) {
    case D3DMTL_ROOT_PARAM_TABLE:
      for (const auto &r : rs->raw_ranges[i])
        ranges[i].push_back({(IRDescriptorRangeType)r.type, r.num_descriptors, r.base_register, r.register_space,
                             (IRDescriptorRangeFlags)r.flags, r.offset_from_table_start});
      q.DescriptorTable.NumDescriptorRanges = (uint32_t)ranges[i].size();
      q.DescriptorTable.pDescriptorRanges = ranges[i].data();
      break;
    case D3DMTL_ROOT_PARAM_CONSTANTS:
      q.Constants = {p.shader_register, p.register_space, p.num_32bit_values};
      break;
    default:
      q.Descriptor = {p.shader_register, p.register_space, IRRootDescriptorFlagNone};
      break;
    }
  }
  uint32_t cur = np;
  uint32_t vpd_idx = UINT32_MAX;
  if (also_vpd) {
    vpd_idx = cur;
    memset(&ir[cur], 0, sizeof(IRRootParameter1));
    ir[cur].ParameterType = IRRootParameterTypeCBV;
    ir[cur].ShaderVisibility = IRShaderVisibilityPixel;
    ir[cur].Descriptor = {0u, kVpDepthSpace, IRRootDescriptorFlagNone};
    cur++;
  }
  const uint32_t cb_idx = cur++;
  memset(&ir[cb_idx], 0, sizeof(IRRootParameter1));
  ir[cb_idx].ParameterType = IRRootParameterTypeCBV;
  ir[cb_idx].ShaderVisibility = IRShaderVisibilityAll;
  ir[cb_idx].Descriptor = {0u, D3DMTL_SIDECAR_SPACE, IRRootDescriptorFlagNone};
  const uint32_t srv_idx[5] = {cur, cur + 1, cur + 2, cur + 3, cur + 4};
  for (uint32_t k = 0; k < 5; k++) {
    memset(&ir[srv_idx[k]], 0, sizeof(IRRootParameter1));
    ir[srv_idx[k]].ParameterType = IRRootParameterTypeSRV;
    ir[srv_idx[k]].ShaderVisibility = IRShaderVisibilityAll;
    ir[srv_idx[k]].Descriptor = {k, D3DMTL_SIDECAR_SPACE, IRRootDescriptorFlagNone};
  }
  const uint32_t a64_idx = cur + 5;
  memset(&ir[a64_idx], 0, sizeof(IRRootParameter1));
  ir[a64_idx].ParameterType = IRRootParameterTypeUAV;
  ir[a64_idx].ShaderVisibility = IRShaderVisibilityAll;
  ir[a64_idx].Descriptor = {0u, kA64LockSpace, IRRootDescriptorFlagNone};
  IRVersionedRootSignatureDescriptor desc;
  memset(&desc, 0, sizeof(desc));
  desc.version = IRRootSignatureVersion_1_1;
  desc.desc_1_1.NumParameters = total_p;
  desc.desc_1_1.pParameters = ir.data();
  desc.desc_1_1.Flags = (IRRootSignatureFlags)(rs->flags & ~0x12u);
  desc.desc_1_1.NumStaticSamplers = (uint32_t)rs->raw_samplers.size();
  desc.desc_1_1.pStaticSamplers = rs->raw_samplers.empty()
                                      ? nullptr
                                      : reinterpret_cast<IRStaticSamplerDescriptor *>(rs->raw_samplers.data());
  IRError *err = nullptr;
  IRRootSignature *sc_ir = m.IRRootSignatureCreateFromDescriptor(&desc, &err);
  if (!sc_ir) {
    if (err) m.IRErrorDestroy(err);
    return nullptr;
  }
  const size_t expected_n = total_p + (rs->raw_samplers.empty() ? 0 : 1);
  const size_t got_n = m.IRRootSignatureGetResourceCount(sc_ir);
  if (got_n != expected_n) {
    m.IRRootSignatureDestroy(sc_ir);
    return nullptr;
  }
  std::vector<IRResourceLocation> locs(got_n);
  m.IRRootSignatureGetResourceLocations(sc_ir, locs.data());
  for (uint32_t i = 0; i < np; i++) {
    if (locs[i].topLevelOffset != rs->param_offsets[i]) {
      m.IRRootSignatureDestroy(sc_ir);
      return nullptr;
    }
  }
  if (!rs->static_smp_sc_buf && !rs->raw_samplers.empty()) {
    id<MTLBuffer> tmp = nil;
    sidecar_build_static_sampler_buf(rs->device, rs->raw_samplers.data(), (uint32_t)rs->raw_samplers.size(), &tmp);
    rs->static_smp_sc_buf = tmp;
  }
  auto info = std::make_unique<RootSignature::SidecarRootSig>();
  info->rs = std::make_unique<RootSignature>();
  info->rs->device = rs->device;
  info->rs->ir = sc_ir;
  info->rs->text = rs->text + (also_vpd ? "|scvpd" : "|sc");
  info->rs->raw_samplers = rs->raw_samplers;
  info->rs->sampler_text = rs->sampler_text;
  auto &L = info->layout;
  L.cb_offset = locs[cb_idx].topLevelOffset;
  L.srv_sc_offset = locs[srv_idx[0]].topLevelOffset;
  L.smp_sc_offset = locs[srv_idx[1]].topLevelOffset;
  L.res_pool_offset = locs[srv_idx[2]].topLevelOffset;
  L.static_smp_sc_offset = locs[srv_idx[3]].topLevelOffset;
  L.vrs_img_offset = locs[srv_idx[4]].topLevelOffset;
  L.a64_lock_offset = locs[a64_idx].topLevelOffset;
  L.vpd_cb_offset = also_vpd ? locs[vpd_idx].topLevelOffset : UINT32_MAX;
  L.static_offset = rs->raw_samplers.empty() ? UINT32_MAX : locs[got_n - 1].topLevelOffset;
  L.orig_size = rs->top_level_size;
  L.static_va = rs->static_table ? rs->static_table.gpuAddress : 0;
  L.static_smp_sc_va = rs->static_smp_sc_buf ? rs->static_smp_sc_buf.gpuAddress : 0;
  L.num_static_samplers = (uint32_t)rs->raw_samplers.size();
  L.num_params = std::min<uint32_t>(np, 32u);
  for (uint32_t i = 0; i < L.num_params; i++) {
    L.param_offsets[i] = rs->param_offsets[i];
    if (rs->raw_params[i].type == D3DMTL_ROOT_PARAM_TABLE && !rs->raw_ranges[i].empty()) {
      L.param_is_table[i] = 1u;
      L.param_is_sampler[i] = (rs->raw_ranges[i][0].type == D3DMTL_RANGE_SAMPLER) ? 1u : 0u;
    } else if (rs->raw_params[i].type == D3DMTL_ROOT_PARAM_SRV) {
      L.param_is_table[i] = 2u;
      L.param_is_sampler[i] = 0u;
    }
  }
  uint32_t end = 0;
  for (size_t i = 0; i < got_n; i++)
    end = std::max<uint32_t>(end, locs[i].topLevelOffset + (uint32_t)locs[i].sizeBytes);
  L.total_size = (std::max<uint32_t>(end, 16u) + 15u) & ~15u;
  RootSignature::SidecarRootSig *ret = info.get();
  rs->sc_cache[slot] = std::move(info);
  return ret;
}

uint32_t rootsig_create(d3dmtl_rootsig_create *a) {
  Msc &m = msc();
  if (!m.ok) return D3DMTL_E_FAIL;
  if (a->num_params > D3DMTL_MAX_ROOT_PARAMS) return D3DMTL_E_INVALIDARG;
  auto *params = reinterpret_cast<const d3dmtl_root_param *>((uintptr_t)a->params);
  std::vector<IRRootParameter1> ir(a->num_params);
  std::vector<std::vector<IRDescriptorRange1>> ranges(a->num_params);
  for (uint32_t i = 0; i < a->num_params; i++) {
    const d3dmtl_root_param &p = params[i];
    IRRootParameter1 &q = ir[i];
    memset(&q, 0, sizeof(q));
    q.ParameterType = (IRRootParameterType)p.type;
    q.ShaderVisibility = (IRShaderVisibility)p.visibility;
    switch (p.type) {
    case D3DMTL_ROOT_PARAM_TABLE: {
      auto *r = reinterpret_cast<const d3dmtl_descriptor_range *>((uintptr_t)p.ranges);
      for (uint32_t j = 0; j < p.num_ranges; j++)
        ranges[i].push_back({(IRDescriptorRangeType)r[j].type, r[j].num_descriptors, r[j].base_register,
                             r[j].register_space, (IRDescriptorRangeFlags)r[j].flags, r[j].offset_from_table_start});
      q.DescriptorTable.NumDescriptorRanges = p.num_ranges;
      q.DescriptorTable.pDescriptorRanges = ranges[i].data();
      break;
    }
    case D3DMTL_ROOT_PARAM_CONSTANTS:
      q.Constants = {p.shader_register, p.register_space, p.num_32bit_values};
      break;
    default:
      q.Descriptor = {p.shader_register, p.register_space, IRRootDescriptorFlagNone};
      break;
    }
  }
  std::string text = "flags " + std::to_string(a->flags) + ", " + std::to_string(a->num_static_samplers) + " static samplers;";
  for (uint32_t i = 0; i < a->num_params; i++) {
    const d3dmtl_root_param &p = params[i];
    text += " [" + std::to_string(i) + "] type " + std::to_string(p.type) + " vis " + std::to_string(p.visibility);
    if (p.type == D3DMTL_ROOT_PARAM_TABLE)
      for (auto &r : ranges[i])
        text += " {range " + std::to_string((int)r.RangeType) + " n " + std::to_string(r.NumDescriptors) + " reg " +
                std::to_string(r.BaseShaderRegister) + " space " + std::to_string(r.RegisterSpace) + " off " +
                std::to_string(r.OffsetInDescriptorsFromTableStart) + " flags " + std::to_string((int)r.Flags) + "}";
    else
      text += " reg " + std::to_string(p.shader_register) + " space " + std::to_string(p.register_space) + " n32 " +
              std::to_string(p.num_32bit_values);
  }
  {
    auto *ss = reinterpret_cast<const d3dmtl_static_sampler *>((uintptr_t)a->static_samplers);
    for (uint32_t i = 0; i < a->num_static_samplers; i++)
      text += " {sampler reg " + std::to_string(ss[i].shader_register) + " space " + std::to_string(ss[i].register_space) +
              " vis " + std::to_string(ss[i].visibility) + "}";
  }
  std::string sampler_text;
  {
    auto *ss = reinterpret_cast<const d3dmtl_static_sampler *>((uintptr_t)a->static_samplers);
    for (uint32_t i = 0; i < a->num_static_samplers; i++) {
      char b[160];
      snprintf(b, sizeof(b), " {s%u filter %#x address %u/%u/%u comparison %u border %u lod %g..%g}", ss[i].shader_register,
               ss[i].filter, ss[i].address_u, ss[i].address_v, ss[i].address_w, ss[i].comparison, ss[i].border_color,
               ss[i].min_lod, ss[i].max_lod);
      sampler_text += b;
    }
  }
  IRVersionedRootSignatureDescriptor desc;
  memset(&desc, 0, sizeof(desc));
  desc.version = IRRootSignatureVersion_1_1;
  desc.desc_1_1.NumParameters = a->num_params;
  desc.desc_1_1.pParameters = ir.data();
  desc.desc_1_1.Flags = (IRRootSignatureFlags)a->flags;

  desc.desc_1_1.NumStaticSamplers = a->num_static_samplers;
  desc.desc_1_1.pStaticSamplers = reinterpret_cast<IRStaticSamplerDescriptor *>((uintptr_t)a->static_samplers);

  IRError *err = nullptr;
  IRRootSignature *rs = m.IRRootSignatureCreateFromDescriptor(&desc, &err);
  if (!rs) {
    BERR("IRRootSignatureCreateFromDescriptor failed (code %u)", err ? m.IRErrorGetCode(err) : 0);
    if (err) m.IRErrorDestroy(err);
    return D3DMTL_E_INVALIDARG;
  }

  size_t n = m.IRRootSignatureGetResourceCount(rs);

  bool static_table = a->num_static_samplers > 0;
  const bool local_rs_no_top_static = static_table && ((a->flags & 0x80u) != 0) && (n == a->num_params);
  if (n != a->num_params + (static_table ? 1 : 0) && !local_rs_no_top_static) {
    BERR("root signature: MSC reports %zu top-level entries for %u parameters", n, a->num_params);
    std::vector<IRResourceLocation> dbg(n);
    m.IRRootSignatureGetResourceLocations(rs, dbg.data());
    for (auto &l : dbg)
      BERR("  type %d space %u slot %u offset %u size %llu", (int)l.resourceType, l.space, l.slot, l.topLevelOffset,
           (unsigned long long)l.sizeBytes);
    m.IRRootSignatureDestroy(rs);
    return D3DMTL_E_FAIL;
  }
  std::vector<IRResourceLocation> locs(n);
  if (n) m.IRRootSignatureGetResourceLocations(rs, locs.data());
  uint32_t end = 0;
  for (size_t i = 0; i < n; i++) {
    if (i < a->num_params) a->param_offset[i] = locs[i].topLevelOffset;
    end = std::max<uint32_t>(end, locs[i].topLevelOffset + (uint32_t)locs[i].sizeBytes);
  }
  a->top_level_size = end;
  a->static_table_offset = UINT32_MAX;
  a->static_table_va = 0;
  auto *R = new RootSignature;
  R->device = dev(a->device);
  R->ir = rs;
  R->text = text;
  R->sampler_text = sampler_text;
  R->flags = a->flags;
  R->raw_params.assign(params, params + a->num_params);
  R->raw_ranges.resize(a->num_params);
  R->param_offsets.assign(a->param_offset, a->param_offset + a->num_params);
  R->top_level_size = end;
  for (uint32_t i = 0; i < a->num_params; i++) {
    if (params[i].type == D3DMTL_ROOT_PARAM_TABLE && params[i].num_ranges) {
      auto *rr = reinterpret_cast<const d3dmtl_descriptor_range *>((uintptr_t)params[i].ranges);
      R->raw_ranges[i].assign(rr, rr + params[i].num_ranges);
    }
  }
  if (a->num_static_samplers) {
    auto *ss = reinterpret_cast<const d3dmtl_static_sampler *>((uintptr_t)a->static_samplers);
    R->raw_samplers.assign(ss, ss + a->num_static_samplers);
  }
  for (uint32_t i = 0; i < a->num_params; i++) {
    const d3dmtl_root_param &p = params[i];
    if (p.type == D3DMTL_ROOT_PARAM_TABLE) {
      uint32_t next = 0;
      for (auto &r : ranges[i]) {
        uint32_t start = r.OffsetInDescriptorsFromTableStart == 0xffffffffu ? next : r.OffsetInDescriptorsFromTableStart;
        R->binds.push_back({(uint32_t)r.RangeType, r.BaseShaderRegister, r.NumDescriptors, r.RegisterSpace, a->param_offset[i], (int32_t)start, p.visibility});
        next = start + r.NumDescriptors;
      }
    } else if (p.type == D3DMTL_ROOT_PARAM_CBV || p.type == D3DMTL_ROOT_PARAM_SRV || p.type == D3DMTL_ROOT_PARAM_UAV) {
      uint32_t t = p.type == D3DMTL_ROOT_PARAM_CBV ? D3DMTL_RANGE_CBV : p.type == D3DMTL_ROOT_PARAM_SRV ? D3DMTL_RANGE_SRV : D3DMTL_RANGE_UAV;
      R->binds.push_back({t, p.shader_register, 1, p.register_space, a->param_offset[i], -1, p.visibility});
    }
  }
  if (static_table) {
    auto *ss = reinterpret_cast<const d3dmtl_static_sampler *>((uintptr_t)a->static_samplers);
    id<MTLBuffer> buf = [R->device->mtl newBufferWithLength:a->num_static_samplers * D3DMTL_DESCRIPTOR_SIZE
                                                    options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    auto *entries = static_cast<d3dmtl_descriptor *>(buf.contents);
    for (uint32_t i = 0; i < a->num_static_samplers; i++) {
      d3dmtl_sampler_create sc = {};
      sc.device = a->device;
      sc.filter = ss[i].filter;
      sc.address_u = ss[i].address_u;
      sc.address_v = ss[i].address_v;
      sc.address_w = ss[i].address_w;
      sc.mip_lod_bias = ss[i].mip_lod_bias;
      sc.max_anisotropy = ss[i].max_anisotropy;
      sc.comparison = ss[i].comparison;

      float w = (ss[i].border_color == 2 || ss[i].border_color == 4) ? 1.0f : 0.0f;
      float al = ss[i].border_color == 0 ? 0.0f : 1.0f;
      sc.border_color[0] = sc.border_color[1] = sc.border_color[2] = w;
      sc.border_color[3] = al;
      sc.min_lod = ss[i].min_lod;
      sc.max_lod = ss[i].max_lod;
      if (sampler_create(&sc) != D3DMTL_OK) { delete R; return D3DMTL_E_FAIL; }
      uint32_t bias;
      memcpy(&bias, &ss[i].mip_lod_bias, 4);
      entries[i] = {sc.resource_id, 0, bias};
    }
    R->device->add(buf);
    R->static_table = buf;
    a->static_table_offset = (n > a->num_params) ? locs[n - 1].topLevelOffset : UINT32_MAX;
    a->static_table_va = buf.gpuAddress;
  }
  a->rootsig = (d3dmtl_handle)(uintptr_t)R;
  return D3DMTL_OK;
}

IRRootSignature *rootsig_get_ir(RootSignature *rs) { return rs ? rs->ir : nullptr; }
uint64_t rootsig_get_static_va(RootSignature *rs) { return (rs && rs->static_table) ? rs->static_table.gpuAddress : 0; }
uint64_t rootsig_get_content_key(RootSignature *rs) {
  if (!rs) return 0;
  uint64_t h = 14695981039346656037ull ^ rs->flags;
  h *= 1099511628211ull;
  for (char c : rs->text) { h ^= (uint8_t)c; h *= 1099511628211ull; }
  h ^= 0xff; h *= 1099511628211ull;
  for (char c : rs->sampler_text) { h ^= (uint8_t)c; h *= 1099511628211ull; }
  return h;
}

std::atomic<uint64_t> g_msc_hits{0}, g_msc_misses{0}, g_msc_us{0}, g_pso_us{0}, g_pso_n{0};
static bool is_serializer_db_error(NSError *err) {
  if (!err || !err.localizedDescription) return false;
  const char *s = err.localizedDescription.UTF8String;
  if (!s) return false;
  return strstr(s, "MDB_MAP_FULL") != nullptr || strstr(s, "MDB_BAD_TXN") != nullptr ||
         strstr(s, "UNITSMAPPINGS") != nullptr || strstr(s, "PersistentState") != nullptr ||
         strstr(s, "gpuarchiver") != nullptr || strstr(s, "cannot commit transaction") != nullptr ||
         strstr(s, "cannot open 'META'") != nullptr;
}

template <class F>
auto compile_pso_with_state(id<MTL4Compiler> plain_compiler, const std::shared_ptr<PsoArchiveState> &st,
                            NSError **out_err, F fn) {
  if (st && st->capture_enabled.load(std::memory_order_acquire)) {
    if (st->captured.load(std::memory_order_relaxed) >= st->max_psos) {
      if (st->capture_enabled.exchange(false, std::memory_order_acq_rel))
        BLOG("MTL4Archive capture cap reached (%llu PSOs); switching remaining pipelines to plain MTL4Compiler",
             (unsigned long long)st->max_psos);
      flush_pso_archive_state(st, false);
    } else {
      decltype(fn(plain_compiler, out_err)) r = nil;
      NSError *local_err = nil;
      bool tried_archive = false;
      {
        std::shared_lock<std::shared_mutex> rl(pso_compiler_rwlock());
        if (st->capture_enabled.load(std::memory_order_acquire) && st->archive_compiler) {
          id<MTL4Compiler> ac = st->archive_compiler;
          tried_archive = true;
          double t0 = CACurrentMediaTime();
          r = fn(ac, &local_err);
          g_pso_us += (uint64_t)((CACurrentMediaTime() - t0) * 1e6);
          g_pso_n++;
        }
      }
      if (tried_archive) {
        if (r != nil) {
          uint64_t n = st->captured.fetch_add(1, std::memory_order_relaxed) + 1;
          st->dirty.fetch_add(1, std::memory_order_release);
          st->last_compile_t.store(CACurrentMediaTime(), std::memory_order_relaxed);
          if (n >= st->max_psos && st->capture_enabled.exchange(false, std::memory_order_acq_rel))
            BLOG("MTL4Archive capture cap reached (%llu PSOs); switching remaining pipelines to plain MTL4Compiler",
                 (unsigned long long)st->max_psos);
          flush_pso_archive_state(st, false);
          if (out_err) *out_err = nil;
          return r;
        }
        if (is_serializer_db_error(local_err)) {
          st->serializer_poisoned.store(true, std::memory_order_release);
          if (st->capture_enabled.exchange(false, std::memory_order_acq_rel))
            BERR("MTL4Archive serializer hit LMDB/archiver limit (%s); disabling serializer capture and retrying on plain MTL4Compiler",
                 local_err && local_err.localizedDescription ? local_err.localizedDescription.UTF8String : "unknown");
          flush_pso_archive_state(st, false);

        } else {
          if (out_err) *out_err = local_err;
          return r;
        }
      }
    }
  }
  NSError *plain_err = nil;
  double t0 = CACurrentMediaTime();
  auto r = fn(plain_compiler, &plain_err);
  g_pso_us += (uint64_t)((CACurrentMediaTime() - t0) * 1e6);
  g_pso_n++;
  if (out_err) *out_err = r ? nil : plain_err;
  return r;
}

template <class F> auto compile_pso(Device *d, NSError **out_err, F fn) {
  return compile_pso_with_state(d->compiler, d ? d->pso_archive_state : nullptr, out_err, std::move(fn));
}

void pso_stats(uint64_t *n, uint64_t *us) {
  *n = g_pso_n;
  *us = g_pso_us;
}
void msc_stats(uint64_t *hits, uint64_t *misses, uint64_t *us) {
  *hits = g_msc_hits;
  *misses = g_msc_misses;
  *us = g_msc_us;
}

uint32_t rootsig_destroy(d3dmtl_handle_arg *a) {
  delete reinterpret_cast<RootSignature *>((uintptr_t)a->handle);
  return D3DMTL_OK;
}

namespace {

constexpr uint32_t kCacheVersion = 8;

const std::string &cache_dir() {
  static const std::string dir = [] {
    if (getenv("D3D12MTL_NO_SHADER_CACHE")) return std::string();
    std::string d;
    if (const char *e = getenv("D3D12MTL_CACHE_DIR")) d = e;
    else if (const char *h = getenv("HOME")) d = std::string(h) + "/Library/Caches/d3d12mtl";
    else return std::string();
    d += "/msc";
    [[NSFileManager defaultManager] createDirectoryAtPath:@(d.c_str()) withIntermediateDirectories:YES attributes:nil error:nil];
    return d;
  }();
  return dir;
}

static std::string format_uuid16(const uint8_t u[16]) {
  char hex[33];
  for (int i = 0; i < 16; i++) snprintf(hex + i * 2, 3, "%02x", u[i]);
  return std::string(hex, 32);
}

static std::string macho_uuid_from_header(const struct mach_header_64 *mh, size_t max_bytes = 0) {
  if (!mh || mh->magic != MH_MAGIC_64) return {};
  const size_t lim = max_bytes ? max_bytes : (sizeof(*mh) + (size_t)mh->sizeofcmds);
  if (sizeof(*mh) > lim) return {};
  const uint8_t *base = reinterpret_cast<const uint8_t *>(mh);
  size_t off = sizeof(*mh);
  for (uint32_t i = 0; i < mh->ncmds && off + sizeof(struct load_command) <= lim; i++) {
    const auto *lc = reinterpret_cast<const struct load_command *>(base + off);
    if (lc->cmdsize < sizeof(struct load_command) || off + lc->cmdsize > lim) break;
    if (lc->cmd == LC_UUID && lc->cmdsize >= sizeof(struct uuid_command)) {
      const auto *uc = reinterpret_cast<const struct uuid_command *>(base + off);
      return format_uuid16(uc->uuid);
    }
    off += lc->cmdsize;
  }
  return {};
}

static std::string macho_uuid_from_file(const char *path) {
  if (!path || !*path) return {};
  FILE *f = fopen(path, "rb");
  if (!f) return {};
  uint32_t magic = 0;
  if (fread(&magic, 4, 1, f) != 1) { fclose(f); return {}; }
  uint64_t slice_off = 0;
  if (magic == FAT_MAGIC || magic == FAT_CIGAM) {
    const bool swap = (magic == FAT_CIGAM);
    uint32_t nfat = 0;
    if (fread(&nfat, 4, 1, f) != 1) { fclose(f); return {}; }
    if (swap) nfat = OSSwapInt32(nfat);
    bool found = false;
    for (uint32_t i = 0; i < nfat && i < 16; i++) {
      struct fat_arch fa = {};
      if (fread(&fa, sizeof(fa), 1, f) != 1) break;
      cpu_type_t ct = swap ? (cpu_type_t)OSSwapInt32((uint32_t)fa.cputype) : fa.cputype;
      uint32_t off = swap ? OSSwapInt32(fa.offset) : fa.offset;
      if (!found) { slice_off = off; found = true; }
      if (ct == CPU_TYPE_ARM64) { slice_off = off; break; }
    }
    if (!found) { fclose(f); return {}; }
  } else if (magic != MH_MAGIC_64) {
    fclose(f);
    return {};
  }
  if (fseeko(f, (off_t)slice_off, SEEK_SET) != 0) { fclose(f); return {}; }
  struct mach_header_64 mh = {};
  if (fread(&mh, sizeof(mh), 1, f) != 1 || mh.magic != MH_MAGIC_64 || mh.sizeofcmds > (4u << 20)) {
    fclose(f);
    return {};
  }
  std::vector<uint8_t> buf(sizeof(mh) + mh.sizeofcmds);
  memcpy(buf.data(), &mh, sizeof(mh));
  if (fread(buf.data() + sizeof(mh), 1, mh.sizeofcmds, f) != mh.sizeofcmds) {
    fclose(f);
    return {};
  }
  fclose(f);
  return macho_uuid_from_header(reinterpret_cast<const struct mach_header_64 *>(buf.data()), buf.size());
}

const std::string &msc_identity() {
  static const std::string id = [] {
    const char *path = getenv("D3D12MTL_MSC_PATH");
    if (!path) path = "/usr/local/lib/libmetalirconverter.dylib";
    std::string uuid;
    const uint32_t n = _dyld_image_count();
    for (uint32_t i = 0; i < n && uuid.empty(); i++) {
      const char *name = _dyld_get_image_name(i);
      if (!name) continue;
      if (!strcmp(name, path) || strstr(name, "/libmetalirconverter.dylib") != nullptr) {
        const auto *mh = reinterpret_cast<const struct mach_header_64 *>(_dyld_get_image_header(i));
        uuid = macho_uuid_from_header(mh);
      }
    }
    if (uuid.empty()) uuid = macho_uuid_from_file(path);
    std::string out;
    if (!uuid.empty()) {
      out = "uuid:" + uuid;
    } else {
      struct stat st = {};
      stat(path, &st);
      out = std::string(path) + ":" + std::to_string((long long)st.st_size) + ":" + std::to_string((long long)st.st_mtime);
    }
    BLOG("MSC cache identity: %s", out.c_str());
    return out;
  }();
  return id;
}

std::string cache_key(const std::string &head, const void *dxil, size_t size) {
  CC_SHA256_CTX c;
  CC_SHA256_Init(&c);
  CC_SHA256_Update(&c, head.data(), (CC_LONG)head.size());
  CC_SHA256_Update(&c, dxil, (CC_LONG)size);
  unsigned char md[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256_Final(md, &c);
  char hex[2 * CC_SHA256_DIGEST_LENGTH + 1];
  for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) snprintf(hex + 2 * i, 3, "%02x", md[i]);
  return hex;
}

struct CacheEntry {
  uint32_t stage = 0, threads[3] = {1, 1, 1};
  std::string fn;
  std::vector<std::pair<std::string, uint32_t>> vin;
  std::vector<uint8_t> lib;
};

bool cache_read(const std::string &path, CacheEntry &e) {
  FILE *f = fopen(path.c_str(), "rb");
  if (!f) return false;
  std::vector<uint8_t> b;
  uint8_t buf[65536];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) b.insert(b.end(), buf, buf + n);
  fclose(f);
  size_t o = 0;
  auto u32 = [&](uint32_t &v) { if (o + 4 > b.size()) return false; memcpy(&v, &b[o], 4); o += 4; return true; };
  auto str = [&](std::string &v) { uint32_t l; if (!u32(l) || o + l > b.size()) return false; v.assign((const char *)&b[o], l); o += l; return true; };
  uint32_t magic, ver, nvi, nlib;
  if (!u32(magic) || magic != 0x434d3344 || !u32(ver) || ver != kCacheVersion) return false;
  if (!u32(e.stage) || !u32(e.threads[0]) || !u32(e.threads[1]) || !u32(e.threads[2]) || !str(e.fn) || !u32(nvi)) return false;
  for (uint32_t i = 0; i < nvi; i++) {
    std::string nm; uint32_t at;
    if (!str(nm) || !u32(at)) return false;
    e.vin.emplace_back(nm, at);
  }
  if (!u32(nlib) || o + nlib != b.size()) return false;
  e.lib.assign(b.begin() + o, b.end());
  return true;
}

void cache_write(const std::string &path, const CacheEntry &e) {
  std::vector<uint8_t> b;
  auto u32 = [&](uint32_t v) { b.insert(b.end(), (uint8_t *)&v, (uint8_t *)&v + 4); };
  auto str = [&](const std::string &v) { u32((uint32_t)v.size()); b.insert(b.end(), v.begin(), v.end()); };
  u32(0x434d3344); u32(kCacheVersion); u32(e.stage); u32(e.threads[0]); u32(e.threads[1]); u32(e.threads[2]);
  str(e.fn); u32((uint32_t)e.vin.size());
  for (auto &v : e.vin) { str(v.first); u32(v.second); }
  u32((uint32_t)e.lib.size());
  b.insert(b.end(), e.lib.begin(), e.lib.end());
  std::string tmp = path + ".tmp" + std::to_string(getpid()) + "_" + std::to_string((uintptr_t)&e);
  FILE *f = fopen(tmp.c_str(), "wb");
  if (!f) return;
  bool ok = fwrite(b.data(), 1, b.size(), f) == b.size();
  ok = fclose(f) == 0 && ok;
  if (ok) rename(tmp.c_str(), path.c_str());
  else unlink(tmp.c_str());
}

bool is_dxbc_sm5(const void *code, size_t size) {
  const uint8_t *b = (const uint8_t *)code;
  if (size < 32 || memcmp(b, "DXBC", 4)) return false;
  uint32_t n;
  memcpy(&n, b + 28, 4);
  bool dxil = false, sm5 = false;
  for (uint32_t i = 0; i < n && 32 + 4 * i + 4 <= size; i++) {
    uint32_t off;
    memcpy(&off, b + 32 + 4 * i, 4);
    if (off + 4 > size) continue;
    if (!memcmp(b + off, "DXIL", 4)) dxil = true;
    if (!memcmp(b + off, "SHEX", 4) || !memcmp(b + off, "SHDR", 4)) sm5 = true;
  }
  return sm5 && !dxil;
}

struct DxbcConv {
  struct GUIDx { uint32_t a; uint16_t b, c; uint8_t d[8]; };
  typedef int32_t (*CreateFn)(const GUIDx &, const GUIDx &, void **);
  typedef uint32_t (*ReleaseFn)(void *);
  typedef int32_t (*ConvertFn)(void *, const void *, uint32_t, const wchar_t *, void **, uint32_t *, wchar_t **);
  CreateFn create = nullptr;
  std::atomic<uint64_t> converted{0}, us{0};
};

DxbcConv &dxbc_conv() {
  static DxbcConv c;
  static std::once_flag once;
  std::call_once(once, [] {
    std::vector<std::string> paths;
    if (const char *e = getenv("D3D12MTL_DXILCONV_PATH")) paths.push_back(e);
    Dl_info info;
    if (dladdr((const void *)&dxbc_conv, &info) && info.dli_fname) {
      std::string self = info.dli_fname;
      paths.push_back(self.substr(0, self.rfind('/') + 1) + "libdxilconv.dylib");
    }
    paths.push_back("/usr/local/lib/libdxilconv.dylib");
    for (auto &p : paths) {
      void *lib = dlopen(p.c_str(), RTLD_NOW | RTLD_LOCAL);
      if (!lib) continue;
      auto create = (DxbcConv::CreateFn)dlsym(lib, "DxcCreateInstance");
      if (create) {
        c.create = create;
        BLOG("DXBC converter loaded from %s (per-shader parallel)", p.c_str());
        return;
      }
    }
    BERR("DXBC converter (libdxilconv.dylib) not found: shader model 5 pipelines become placeholders");
  });
  return c;
}

static inline uint64_t fnv1a_bytes(const void *data, size_t n, uint64_t seed) {
  uint64_t h = 14695981039346656037ull ^ seed;
  if (!data || !n) return h;
  const uint8_t *p = static_cast<const uint8_t *>(data);
  for (size_t i = 0; i < n; i++) {
    h ^= (uint64_t)p[i];
    h *= 1099511628211ull;
  }
  return h ? h : 1ull;
}

bool dxbc_to_dxil(const void *code, size_t size, std::vector<uint8_t> *out, std::string &error) {
  if (code && size) {
    unsigned char md[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(code, (CC_LONG)size, md);
    std::string key((const char *)md, sizeof(md));
    static std::mutex &mu = *new std::mutex;
    static std::unordered_map<std::string, std::vector<uint8_t>> &cache =
        *new std::unordered_map<std::string, std::vector<uint8_t>>;
    static std::deque<std::string> &fifo = *new std::deque<std::string>;
    {
      std::lock_guard<std::mutex> g(mu);
      auto it = cache.find(key);
      if (it != cache.end()) {
        *out = it->second;
        return true;
      }
    }
    DxbcConv &c = dxbc_conv();
    if (!c.create) { error = "Unsupported DXBC (shader model 5) bytecode: no converter"; return false; }
    static const DxbcConv::GUIDx clsid = {0x4900391e, 0xb752, 0x4edd, {0xa8, 0x85, 0x6f, 0xb7, 0x6e, 0x25, 0xad, 0xdb}};
    static const DxbcConv::GUIDx iid = {0x5f956ed5, 0x78d1, 0x4b15, {0x82, 0x47, 0xf7, 0x18, 0x76, 0x14, 0xa0, 0x41}};
    void *conv = nullptr;
    if (c.create(clsid, iid, &conv) < 0 || !conv) {
      error = "Unsupported DXBC (shader model 5) bytecode: no converter";
      return false;
    }
    const uint64_t qhash = fnv1a_bytes(code, size, 0x44584243ull);
    if (gpu_guard_shader_is_refused(qhash)) {
      error = "quarantined faulting DXBC shader";
      return false;
    }
    double t0 = CACurrentMediaTime();
    void *dxil = nullptr;
    uint32_t n = 0;
    wchar_t *diag = nullptr;
    void **vt = *(void ***)conv;
    int32_t hr = -1;
    std::string guard_err;
    bool faulted = false;
    const bool ok = run_compiler_guarded(
        [&]() -> bool {
          hr = ((DxbcConv::ConvertFn)vt[3])(conv, code, (uint32_t)size, nullptr, &dxil, &n, &diag);
          return true;
        },
        guard_err, "dxbc_to_dxil", &faulted);
    if (faulted) gpu_guard_shader_record_refused(qhash, "dxbc", guard_err.c_str());
    if (ok) ((DxbcConv::ReleaseFn)vt[2])(conv);
    if (diag) free(diag);
    c.us += (uint64_t)((CACurrentMediaTime() - t0) * 1e6);
    if (!ok || hr < 0 || !dxil) {
      error = !ok ? ("Unsupported DXBC (shader model 5) bytecode: " + guard_err)
                  : ("Unsupported DXBC (shader model 5) bytecode: conversion failed (hr " + std::to_string(hr) + ")");
      return false;
    }
    out->assign((const uint8_t *)dxil, (const uint8_t *)dxil + n);
    free(dxil);
    c.converted++;
    {
      std::lock_guard<std::mutex> g(mu);
      auto [it, inserted] = cache.emplace(key, *out);
      if (inserted) {
        fifo.push_back(key);
        while (cache.size() > 1024 && !fifo.empty()) {
          cache.erase(fifo.front());
          fifo.pop_front();
        }
      }
    }
    return true;
  }
  error = "Unsupported DXBC (shader model 5) bytecode: empty";
  return false;
}

using CompilerPtr = std::unique_ptr<IRCompiler, void (*)(IRCompiler *)>;

uint64_t dxil_sfi0(const void *ptr, uint64_t size) {
  const uint8_t *p = (const uint8_t *)ptr;
  if (!p || size < 32 || memcmp(p, "DXBC", 4)) return 0;
  uint32_t parts;
  memcpy(&parts, p + 28, 4);
  for (uint32_t i = 0; i < parts && 32 + 4ull * (i + 1) <= size; i++) {
    uint32_t off;
    memcpy(&off, p + 32 + 4 * i, 4);
    if (off + 16ull <= size && !memcmp(p + off, "SFI0", 4)) {
      uint64_t f;
      memcpy(&f, p + off + 8, 8);
      return f;
    }
  }
  return 0;
}

static thread_local bool g_tess_ref_no_bounds = false;
static thread_local int g_tbo_override = -1;

bool no_bounds_for(const void *dxil, size_t size, IRShaderStage want) {
  if (g_tess_ref_no_bounds) return true;
  static const bool on16 = getenv("D3D12MTL_NO_BOUNDS_NATIVE16") && getenv("D3D12MTL_NO_BOUNDS_NATIVE16")[0] == '1';
  static const int ro_mode = [] {
    const char *e = getenv("D3D12MTL_RO_NOBOUNDS");
    return e ? atoi(e) : 0;
  }();
  if (on16 && (dxil_sfi0(dxil, size) & 0x40000)) return true;
  if (ro_mode >= 2 && !::d3d12mtl::backend::dxil_declares_uav(dxil, size)) return true;
  if (ro_mode == 1 && want == IRShaderStageFragment && !::d3d12mtl::backend::dxil_declares_uav(dxil, size)) return true;
  return false;
}

static bool no_sample_nan0_on() {
  static const bool on = getenv("D3D12MTL_NO_SAMPLE_NAN0") && getenv("D3D12MTL_NO_SAMPLE_NAN0")[0] == '1';
  return on;
}

bool conformance_sidecar_enabled() {
  return live_value("D3D12MTL_CONFORMANCE_SIDECAR", 1.0) > 0.0;
}

CompilerPtr new_compiler(Device *d, RootSignature *rs, bool no_bounds = false, uint8_t int_rt_mask = 0,
                         IRShaderStage want = IRShaderStageInvalid) {
  Msc &m = msc();
  static const bool tg_coherency = getenv("D3D12MTL_TG_COHERENCY") != nullptr;
  static const bool disable_nan_inf = getenv("D3D12MTL_DISABLE_NAN_INF_OPT") && getenv("D3D12MTL_DISABLE_NAN_INF_OPT")[0] == '1';
  static const bool keep_debug = getenv("D3D12MTL_KEEP_DEBUG_INFO") && getenv("D3D12MTL_KEEP_DEBUG_INFO")[0] == '1';
  static const bool fp64_emu = getenv("D3D12MTL_FP64_EMU") && getenv("D3D12MTL_FP64_EMU")[0] == '1';
  static const bool msc_validate = (getenv("MTL_DEBUG_LAYER") && getenv("MTL_DEBUG_LAYER")[0] != '0') ||
                                   (getenv("D3D12MTL_MSC_VALIDATE") && getenv("D3D12MTL_MSC_VALIDATE")[0] == '1');
  CompilerPtr c(m.IRCompilerCreate(), m.IRCompilerDestroy);

  const uint32_t fam = std::clamp<uint32_t>(d->apple_family, 7u, 10u);
  m.IRCompilerSetMinimumGPUFamily(c.get(), (IRGPUFamily)(1000 + fam));
  m.IRCompilerSetMinimumDeploymentTarget(c.get(), IROperatingSystem_macOS, "26.0.0");
  if (rs) m.IRCompilerSetGlobalRootSignature(c.get(), rs->ir);
  if (m.IRCompilerIgnoreDebugInformation) m.IRCompilerIgnoreDebugInformation(c.get(), !keep_debug);
  if (m.IRCompilerSetValidationFlags && !msc_validate) m.IRCompilerSetValidationFlags(c.get(), IRCompilerValidationFlagNone);
  if (m.IRCompilerSetIntRTMask && int_rt_mask) m.IRCompilerSetIntRTMask(c.get(), int_rt_mask);
  if (m.IRCompilerEnableFP64Emulation && fp64_emu) m.IRCompilerEnableFP64Emulation(c.get(), true);
  if (conformance_sidecar_enabled()) {
    if (m.IRCompilerEnableFeedback) m.IRCompilerEnableFeedback(c.get(), true);
    if (m.IRCompilerSupportGloballyCoherent) m.IRCompilerSupportGloballyCoherent(c.get(), true);
    if (m.IRCompilerEnableGOSPayloadReadWAP) m.IRCompilerEnableGOSPayloadReadWAP(c.get(), true);
  }

  static const bool no_sample_nan0 = no_sample_nan0_on();
  static const uint32_t compat = getenv("D3D12MTL_COMPAT") ? (uint32_t)strtoul(getenv("D3D12MTL_COMPAT"), nullptr, 16)
      : (getenv("D3D12MTL_NO_BOUNDS_CHECK") ? 0u : (uint32_t)IRCompatibilityFlagBoundsCheck) |
        IRCompatibilityFlagVertexPositionInfToNan | IRCompatibilityFlagTextureMinLODClamp | IRCompatibilityFlagSamplerLODBias |
        IRCompatibilityFlagPositionInvariance | (no_sample_nan0 ? 0u : (uint32_t)IRCompatibilityFlagSampleNanToZero) |
        (disable_nan_inf ? (uint32_t)IRCompatibilityFlagDisableNanInfOptimization : 0u);
  const bool non_geom_stage = (want == IRShaderStageFragment || want == IRShaderStageCompute);
  uint32_t stage_compat = (no_bounds ? compat & ~(uint32_t)IRCompatibilityFlagBoundsCheck : compat);
  if (non_geom_stage) {
    stage_compat &= ~(uint32_t)(IRCompatibilityFlagVertexPositionInfToNan | IRCompatibilityFlagPositionInvariance);
  }
  m.IRCompilerSetCompatibilityFlags(c.get(), (IRCompatibilityFlags)(stage_compat |
                                                                    IRCompatibilityFlagForceTextureArray |
                                                                    (tg_coherency ? IRCompatibilityFlagEnsureTGMemoryCoherency : 0)));

  return c;
}

static bool is_integer_mtl_format(uint32_t f) {
  switch ((MTLPixelFormat)f) {
  case MTLPixelFormatR8Uint: case MTLPixelFormatR8Sint:
  case MTLPixelFormatR16Uint: case MTLPixelFormatR16Sint:
  case MTLPixelFormatRG8Uint: case MTLPixelFormatRG8Sint:
  case MTLPixelFormatR32Uint: case MTLPixelFormatR32Sint:
  case MTLPixelFormatRG16Uint: case MTLPixelFormatRG16Sint:
  case MTLPixelFormatRGBA8Uint: case MTLPixelFormatRGBA8Sint:
  case MTLPixelFormatRGB10A2Uint:
  case MTLPixelFormatRG32Uint: case MTLPixelFormatRG32Sint:
  case MTLPixelFormatRGBA16Uint: case MTLPixelFormatRGBA16Sint:
  case MTLPixelFormatRGBA32Uint: case MTLPixelFormatRGBA32Sint:
    return true;
  default: return false;
  }
}

static bool is_blendable_mtl_format(uint32_t f) {
  if (!f) return false;
  if (is_integer_mtl_format(f)) return false;
  if ((MTLPixelFormat)f == MTLPixelFormatRGB9E5Float) return false;
  return true;
}

static uint8_t mtl_rt_out_kind(uint32_t f) {
  if (!f) return 0u;
  switch ((MTLPixelFormat)f) {
  case MTLPixelFormatR8Sint: case MTLPixelFormatR16Sint: case MTLPixelFormatRG8Sint:
  case MTLPixelFormatR32Sint: case MTLPixelFormatRG16Sint: case MTLPixelFormatRGBA8Sint:
  case MTLPixelFormatRG32Sint: case MTLPixelFormatRGBA16Sint: case MTLPixelFormatRGBA32Sint:
    return 2u;
  case MTLPixelFormatR8Uint: case MTLPixelFormatR16Uint: case MTLPixelFormatRG8Uint:
  case MTLPixelFormatR32Uint: case MTLPixelFormatRG16Uint: case MTLPixelFormatRGBA8Uint:
  case MTLPixelFormatRGB10A2Uint: case MTLPixelFormatRG32Uint: case MTLPixelFormatRGBA16Uint:
  case MTLPixelFormatRGBA32Uint:
    return 3u;
  default: return 1u;
  }
}

static void compute_rt_out_kinds(const d3dmtl_graphics_pso_create *a, uint8_t out[8]) {
  memset(out, 0, 8);
  for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++)
    out[i] = mtl_rt_out_kind(a->rt_format[i]);
}

static uint8_t compute_int_rt_mask(const d3dmtl_graphics_pso_create *a) {
  uint8_t mask = 0;
  for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++)
    if (is_integer_mtl_format(a->rt_format[i])) mask |= (uint8_t)(1u << i);
  return mask;
}

static MTL4CompilerTaskOptions *pso_task_options(Device *d) {
  if (!d || !d->pso_archive_state) return nil;
  id<MTL4Archive> base = d->pso_archive_state->archive;
  id<MTL4Archive> delta = d->pso_archive_state->delta_archive;
  if (!base && !delta) return nil;
  MTL4CompilerTaskOptions *opts = [MTL4CompilerTaskOptions new];
  if (base && delta) opts.lookupArchives = @[delta, base];
  else opts.lookupArchives = @[base ? base : delta];
  return opts;
}

struct MemLib {
  id<MTLLibrary> lib;
  NSString *fn;
  uint32_t stage = 0;
  uint32_t threads[3] = {};
  std::vector<std::pair<std::string, uint32_t>> vin;
  bool a64_hsr = false;
  bool a64_fbf = false;
  uint32_t a64_fbf_space = 0, a64_fbf_reg = 0;
};
std::mutex &mem_lib_lock() { static auto *m = new std::mutex; return *m; }
std::unordered_map<std::string, MemLib> &mem_lib_cache() {
  static auto *c = new std::unordered_map<std::string, MemLib>;
  return *c;
}

std::deque<std::pair<std::string, size_t>> &mem_lib_order() { static auto *q = new std::deque<std::pair<std::string, size_t>>; return *q; }
void mem_lib_put(const std::string &key, MemLib &&ml, size_t bytes) {
  if (!mem_lib_cache().emplace(key, std::move(ml)).second) return;
  mem_lib_order().emplace_back(key, bytes);
  g_mem_lib_bytes += bytes;
  const uint64_t cap = (uint64_t)(lib_cache_cap());
  while (cap && g_mem_lib_bytes > cap && mem_lib_order().size() > 1) {
    auto &f = mem_lib_order().front();
    mem_lib_cache().erase(f.first);
    g_mem_lib_bytes -= f.second;
    g_mem_lib_evicted++;
    mem_lib_order().pop_front();
  }
}

}

void evict_mem_lib_cache_pressure(uint64_t keep_bytes) {
  std::lock_guard<std::mutex> g(mem_lib_lock());
  size_t evicted = 0;
  while (g_mem_lib_bytes > keep_bytes && mem_lib_order().size() > 1) {
    auto &f = mem_lib_order().front();
    mem_lib_cache().erase(f.first);
    g_mem_lib_bytes -= f.second;
    g_mem_lib_evicted++;
    mem_lib_order().pop_front();
    evicted++;
  }
  if (evicted) BLOG("memory pressure: evicted %zu MTLLibrary entries (remaining %.1f MB)", evicted,
                    (double)g_mem_lib_bytes / (1024.0 * 1024.0));
}

namespace {

constexpr uint32_t kCacheStageMask = 0xFFu;
constexpr uint32_t kCacheStageA64Hsr = 0x100u;
constexpr uint32_t kCacheStageA64Fbf = 0x200u;

bool find_fbf_uav_bind(const RootSignature *rs, uint32_t space, uint32_t reg, uint32_t *out_top, int32_t *out_idx) {
  if (!rs) return false;
  for (const auto &b : rs->binds) {
    if (b.type == D3DMTL_RANGE_UAV && b.space == space && (b.vis == 0 || b.vis == 5) &&
        reg >= b.reg && (uint64_t)(reg - b.reg) < (uint64_t)b.count) {
      *out_top = b.top;
      *out_idx = b.index >= 0 ? b.index + (int32_t)(reg - b.reg) : -1;
      return true;
    }
  }
  return false;
}

static id<MTLLibrary> get_null_ps_library(Device *d) {
  static std::mutex lock;
  static std::unordered_map<void *, id<MTLLibrary>> cache;
  std::lock_guard<std::mutex> g(lock);
  void *k = (__bridge void *)d->mtl;
  if (auto it = cache.find(k); it != cache.end()) return it->second;
  NSError *err = nil;
  id<MTLLibrary> lib = [d->mtl newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\nfragment void d3d12mtl_null_ps() {}\n"
                                            options:nil
                                              error:&err];
  if (lib) cache[k] = lib;
  return lib;
}

static bool dxil_ps_writes_coverage(const void *ptr, uint64_t size) {
  const auto *p = static_cast<const uint8_t *>(ptr);
  if (!p || size < 32 || memcmp(p, "DXBC", 4) != 0) return false;
  static const char kCov[] = "SV_Coverage";
  for (size_t i = 0; i + sizeof(kCov) - 1 <= size; i++) {
    if (strncasecmp(reinterpret_cast<const char *>(p + i), kCov, sizeof(kCov) - 1) == 0) return true;
  }
  return false;
}

static bool can_enable_alpha_to_coverage(const d3dmtl_graphics_pso_create *a) {
  if (!a->alpha_to_coverage || !a->ps || !a->ps_size) return false;
  if (a->num_rts > 0 && (a->rt_format[0] == 0 || !is_blendable_mtl_format(a->rt_format[0]))) return false;
  if (dxil_ps_writes_coverage(reinterpret_cast<const void *>((uintptr_t)a->ps), a->ps_size)) return false;
  return true;
}

bool convert_inner(Device *d, RootSignature *rs, const void *dxil, size_t size, IRShaderStage want, id<MTLLibrary> *lib,
                   NSString **fn, std::string &error, uint32_t *threads = nullptr,
                   std::vector<std::pair<std::string, uint32_t>> *vertex_inputs = nullptr,
                   const uint32_t *logic_ops = nullptr, bool writes_no_attachment = false,
                   bool dual_source = false, bool *out_a64_hsr = nullptr,
                   bool allow_a64_fbf = false, bool *out_a64_fbf = nullptr,
                   uint32_t *out_a64_fbf_space = nullptr, uint32_t *out_a64_fbf_reg = nullptr,
                   uint8_t int_rt_mask = 0, std::string *out_cache_key = nullptr, uint32_t sample_mask = ~0u,
                   uint32_t rt_sample_count = 1, const FloatBlendEmul *float_zsub = nullptr,
                   const uint8_t *rt_out_kinds = nullptr, bool a2c_guard = false,
                   IRInputTopology input_topology = IRInputTopologyUndefined, uint32_t msaa_flags = 0);

bool convert(Device *d, RootSignature *rs, const void *dxil, size_t size, IRShaderStage want, id<MTLLibrary> *lib,
             NSString **fn, std::string &error, uint32_t *threads = nullptr,
             std::vector<std::pair<std::string, uint32_t>> *vertex_inputs = nullptr,
             const uint32_t *logic_ops = nullptr, bool writes_no_attachment = false,
             bool dual_source = false, bool *out_a64_hsr = nullptr,
             bool allow_a64_fbf = false, bool *out_a64_fbf = nullptr,
             uint32_t *out_a64_fbf_space = nullptr, uint32_t *out_a64_fbf_reg = nullptr,
             uint8_t int_rt_mask = 0, std::string *out_cache_key = nullptr, uint32_t sample_mask = ~0u,
             uint32_t rt_sample_count = 1, const FloatBlendEmul *float_zsub = nullptr,
             const uint8_t *rt_out_kinds = nullptr, bool a2c_guard = false,
             IRInputTopology input_topology = IRInputTopologyUndefined, uint32_t msaa_flags = 0) {
  const uint64_t qhash = fnv1a_bytes(dxil, size, (uint64_t)want ^ 0x4d534353ull);
  if (gpu_guard_shader_is_refused(qhash)) {
    error = "quarantined faulting shader";
    return false;
  }
  bool faulted = false;
  const bool ok = run_compiler_guarded([&]() {
    return convert_inner(d, rs, dxil, size, want, lib, fn, error, threads, vertex_inputs, logic_ops,
                         writes_no_attachment, dual_source, out_a64_hsr, allow_a64_fbf, out_a64_fbf,
                         out_a64_fbf_space, out_a64_fbf_reg, int_rt_mask, out_cache_key, sample_mask,
                         rt_sample_count, float_zsub, rt_out_kinds, a2c_guard, input_topology, msaa_flags);
  }, error, "MSC shader convert", &faulted);
  if (faulted) gpu_guard_shader_record_refused(qhash, "msc", error.c_str());
  return ok;
}

bool convert_inner(Device *d, RootSignature *rs, const void *dxil, size_t size, IRShaderStage want, id<MTLLibrary> *lib,
                   NSString **fn, std::string &error, uint32_t *threads,
                   std::vector<std::pair<std::string, uint32_t>> *vertex_inputs,
                   const uint32_t *logic_ops, bool writes_no_attachment,
                   bool dual_source, bool *out_a64_hsr,
                   bool allow_a64_fbf, bool *out_a64_fbf,
                   uint32_t *out_a64_fbf_space, uint32_t *out_a64_fbf_reg,
                   uint8_t int_rt_mask, std::string *out_cache_key, uint32_t sample_mask,
                   uint32_t rt_sample_count, const FloatBlendEmul *float_zsub,
                   const uint8_t *rt_out_kinds, bool a2c_guard, IRInputTopology input_topology, uint32_t msaa_flags) {
  if (out_a64_hsr) *out_a64_hsr = false;
  if (out_a64_fbf) *out_a64_fbf = false;
  if (out_a64_fbf_space) *out_a64_fbf_space = 0;
  if (out_a64_fbf_reg) *out_a64_fbf_reg = 0;
  if (out_cache_key) out_cache_key->clear();
  Msc &m = msc();
  static const bool tg_coherency = getenv("D3D12MTL_TG_COHERENCY") != nullptr;
  static const bool no_bounds_env = getenv("D3D12MTL_NO_BOUNDS_CHECK") != nullptr;
  static const bool no_sample_nan0 = no_sample_nan0_on();
  static const bool disable_nan_inf = getenv("D3D12MTL_DISABLE_NAN_INF_OPT") && getenv("D3D12MTL_DISABLE_NAN_INF_OPT")[0] == '1';
  static const bool fp64_emu = getenv("D3D12MTL_FP64_EMU") && getenv("D3D12MTL_FP64_EMU")[0] == '1';
  static const bool dxbc_minprec = getenv("D3D12MTL_DXBC_MINPREC") && getenv("D3D12MTL_DXBC_MINPREC")[0] != '0';
  static const std::string compat_env = getenv("D3D12MTL_COMPAT") ? getenv("D3D12MTL_COMPAT") : "-";
  const bool conf_sc = conformance_sidecar_enabled();
  bool has_cmp_static_sampler = false;
  if (conf_sc && rs) {
    for (const auto &ss : rs->raw_samplers) {
      if (ss.comparison >= 1 && ss.comparison <= 8) { has_cmp_static_sampler = true; break; }
    }
  }
  const bool ps_needs_cast = want == IRShaderStageFragment && rt_out_kinds != nullptr &&
                             dxil_ps_needs_out_cast(dxil, size, rt_out_kinds, dual_source);
  const bool ps_use_rtk = want == IRShaderStageFragment && rt_out_kinds != nullptr && (conf_sc || ps_needs_cast);
  std::string head = "v" + std::to_string(conf_sc ? kCacheVersion : 3u) + "|" + msc_identity() + "|fam " + std::to_string(std::clamp<uint32_t>(d->apple_family, 7u, 10u)) +
                     "|tg " + std::to_string(tg_coherency) + "|nobounds " + std::to_string(no_bounds_env) +
                     (no_bounds_for(dxil, size, want) ? "|nobounds16" : "") +
                     (no_sample_nan0 ? "|nonan0" : "") +
                     (disable_nan_inf ? "|nonaninf" : "") +
                     (fp64_emu ? "|fp64" : "") +
                     (int_rt_mask ? "|intrt " + std::to_string(int_rt_mask) : "") +
                     (want == IRShaderStageFragment && sample_mask != ~0u ? "|smask " + std::to_string(sample_mask) : "") +
                     (conf_sc && want == IRShaderStageFragment && rt_sample_count > 1 ? "|rtsc " + std::to_string(rt_sample_count) : "") +
                     (conf_sc && want == IRShaderStageFragment && msaa_flags ? "|mf " + std::to_string(msaa_flags) : "") +
                     (const_div_fix() ? "|cdiv1" : "") +
                     (dxil_opt_enabled() ? (conf_sc ? "|dopt8" : "|dopt1") : "") +
                     (conf_sc ? "|msclow81" : "|msclow1") +
                     (conf_sc && want == IRShaderStageVertex && input_topology == IRInputTopologyPoint ? "|itop 1" : "") +
                     (ps_use_rtk
                          ? "|rtk " + std::to_string((uint32_t)rt_out_kinds[0] | ((uint32_t)rt_out_kinds[1] << 2) |
                                                     ((uint32_t)rt_out_kinds[2] << 4) | ((uint32_t)rt_out_kinds[3] << 6) |
                                                     ((uint32_t)rt_out_kinds[4] << 8) | ((uint32_t)rt_out_kinds[5] << 10) |
                                                     ((uint32_t)rt_out_kinds[6] << 12) | ((uint32_t)rt_out_kinds[7] << 14))
                          : "") +
                     (conf_sc && want == IRShaderStageFragment && a2c_guard ? "|a2cg1" : "") +
                     (has_cmp_static_sampler ? "|cmpsmp " + rs->sampler_text : "") +
                     "|compat " + compat_env + "|stage " + std::to_string(want) + "|vin " +
                     std::to_string(vertex_inputs != nullptr) + "|rs " + (rs ? rs->text : std::string("none")) + "|";

  if (is_dxbc_sm5(dxil, size)) head += dxbc_minprec ? "dxbc 3 minprec|" : "dxbc 3|";
  if (emulate_atomic64(d) && dxil_uses_i64_atomics(dxil, size)) {
    const bool is_ps = want == IRShaderStageFragment;
    const bool use_fbf = is_ps && allow_a64_fbf && rs != nullptr && a64_fbf();
    const bool use_rov = !use_fbf && is_ps && a64_rov();
    const bool use_hsr = is_ps && writes_no_attachment && a64_hsr();
    head += "a64emu 8";
    if (use_fbf) head += " fbf2";
    else if (use_rov) head += " rov";
    else {
      if (!is_ps && a64_sw_xchg()) head += " swx";
      else if (a64_v2()) head += " v2";
      if (!getenv("D3D12MTL_A64_EARLYZ") || getenv("D3D12MTL_A64_EARLYZ")[0] != '0') head += " earlyz";
    }
    if (use_hsr) head += a64_hsr_masked() ? " hsrm" : " hsr";
    if (a64_compact()) head += " compact";
    else if (a64_pitch() != 32768) head += " pitch " + std::to_string(a64_pitch());
    head += "|";
  }
  const bool use_tbo = typed_offset_fix() && (g_tbo_override >= 0 ? (g_tbo_override != 0) : d->uses_tbo_offset.load(std::memory_order_acquire));
  if (use_tbo && dxil_uses_typed_buffers(dxil, size)) head += "tbo 8|";
  const bool cull_dist = cull_distance_fix() && dxil_uses_cull_distance(dxil, size);
  if (cull_dist) head += conf_sc ? "cull2clip 2|" : "cull2clip 1|";

  std::string lop_tag;
  if (logic_ops && logic_op_emulation())
    for (int i = 0; i < D3DMTL_MAX_RTS; i++)
      if (logic_ops[i]) lop_tag += std::to_string(i) + ":" + std::to_string(logic_ops[i] & 0xff) + "." + std::to_string((logic_ops[i] >> 16) & 0xff) + " ";
  if (!lop_tag.empty()) head += "lop 1 " + lop_tag + "|";
  std::string fz_tag;
  bool fz_needs_fbf = false;
  if (float_zsub && want == IRShaderStageFragment)
    for (int i = 0; i < D3DMTL_MAX_RTS; i++)
      if (float_zsub[i].mode) {
        const auto &fb = float_zsub[i];
        fz_tag += std::to_string(i) + ":" + std::to_string(fb.mode) + " ";
        if (fb.mode == 4) fz_needs_fbf = true;
      }
  if (!fz_tag.empty()) head += "fzsub 5 " + fz_tag + "|";
  const bool ret_disc = writes_no_attachment && want == IRShaderStageFragment && ps_return_fix();
  if (ret_disc) head += "retdisc 1|";
  const bool vsm_ez = vsm_earlyz_enabled() && dxil_uses_tex_uav(dxil, size);
  if (vsm_ez) head += "vsmez 1|";
  const bool use_dsb = dual_source && want == IRShaderStageFragment && m.IRCompilerSetDualSourceBlendingConfiguration != nullptr &&
                       (!getenv("D3D12MTL_DUAL_SOURCE") || getenv("D3D12MTL_DUAL_SOURCE")[0] != '0');
  if (use_dsb) head += "dsb 1|";
  const std::string key = cache_key(head, dxil, size);
  const std::string mem_key = std::to_string((uintptr_t)(__bridge void *)d->mtl) + ":" + key;
  auto lookup_mem_lib = [&]() -> bool {
    std::lock_guard<std::mutex> g(mem_lib_lock());
    auto it = mem_lib_cache().find(mem_key);
    if (it != mem_lib_cache().end() && it->second.stage == (uint32_t)want) {
      *lib = it->second.lib;
      *fn = it->second.fn;
      if (threads) for (int i = 0; i < 3; i++) threads[i] = it->second.threads[i];
      if (vertex_inputs) *vertex_inputs = it->second.vin;
      if (out_a64_hsr) *out_a64_hsr = it->second.a64_hsr;
      if (out_a64_fbf) *out_a64_fbf = it->second.a64_fbf;
      if (out_a64_fbf_space) *out_a64_fbf_space = it->second.a64_fbf_space;
      if (out_a64_fbf_reg) *out_a64_fbf_reg = it->second.a64_fbf_reg;
      if (out_cache_key && !cache_dir().empty()) *out_cache_key = key;
      g_msc_hits++;
      return true;
    }
    return false;
  };
  if (lookup_mem_lib()) return true;
  struct FlightGuard {
    static std::mutex &mu() { static auto *m = new std::mutex; return *m; }
    static std::condition_variable &cv() { static auto *c = new std::condition_variable; return *c; }
    static std::unordered_set<std::string> &active() { static auto *s = new std::unordered_set<std::string>; return *s; }
    std::string k;
    bool owned = false;
    explicit FlightGuard(const std::string &mk) : k(mk) {
      std::unique_lock<std::mutex> l(mu());
      cv().wait(l, [&] { return active().find(k) == active().end(); });
      active().insert(k);
      owned = true;
    }
    ~FlightGuard() {
      if (!owned) return;
      {
        std::lock_guard<std::mutex> l(mu());
        active().erase(k);
      }
      cv().notify_all();
    }
  };
  FlightGuard flight_guard(mem_key);
  if (lookup_mem_lib()) return true;
  std::string cpath;
  std::vector<uint8_t> converted;
  if (!cache_dir().empty()) {
    cpath = cache_dir() + "/" + key + ".bin";
    CacheEntry e;
    if (cache_read(cpath, e) && (e.stage & kCacheStageMask) == (uint32_t)want) {
      dispatch_data_t data = dispatch_data_create(e.lib.data(), e.lib.size(), nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
      NSError *nserr = nil;
      *lib = [d->mtl newLibraryWithData:data error:&nserr];
      if (*lib) {
        const bool cached_hsr = (e.stage & kCacheStageA64Hsr) != 0;
        const bool cached_fbf = (e.stage & kCacheStageA64Fbf) != 0;
        const uint32_t cached_fbf_space = cached_fbf ? e.threads[0] : 0;
        const uint32_t cached_fbf_reg = cached_fbf ? e.threads[1] : 0;
        *fn = @(e.fn.c_str());
        if (threads) for (int i = 0; i < 3; i++) threads[i] = e.threads[i];
        if (vertex_inputs) *vertex_inputs = e.vin;
        if (out_a64_hsr) *out_a64_hsr = cached_hsr;
        if (out_a64_fbf) *out_a64_fbf = cached_fbf;
        if (out_a64_fbf_space) *out_a64_fbf_space = cached_fbf_space;
        if (out_a64_fbf_reg) *out_a64_fbf_reg = cached_fbf_reg;
        {
          std::lock_guard<std::mutex> g(mem_lib_lock());
          MemLib ml{*lib, *fn, (uint32_t)want, {e.threads[0], e.threads[1], e.threads[2]}, e.vin,
                    cached_hsr, cached_fbf, cached_fbf_space, cached_fbf_reg};
          mem_lib_put(mem_key, std::move(ml), e.lib.size());
        }
        if (out_cache_key && !cache_dir().empty()) *out_cache_key = key;
        g_msc_hits++;
        return true;
      }
    }
  }
  struct MscTimer { double t0 = CACurrentMediaTime(); ~MscTimer() { g_msc_us += (uint64_t)((CACurrentMediaTime() - t0) * 1e6); g_msc_misses++; } } timer;
  if (is_dxbc_sm5(dxil, size)) {
    if (!dxbc_to_dxil(dxil, size, &converted, error)) return false;
    dxil = converted.data();
    size = converted.size();
  }
  const void *orig_dxil = dxil;
  const size_t orig_size = size;
  std::vector<uint8_t> d24_buf;
  if (conf_sc && want == IRShaderStageFragment && (msaa_flags & 8u) != 0u) {
    int d24_rep = 0;
    std::string d24_err;
    if (dxil_ps_quantize_d24_depth(dxil, size, &d24_buf, &d24_rep, d24_err) && d24_rep > 0) {
      dxil = d24_buf.data();
      size = d24_buf.size();
    }
  }
  std::vector<uint8_t> psout_buf;
  uint8_t eff_int_rt = int_rt_mask;
  if (want == IRShaderStageFragment && ((rt_out_kinds != nullptr && (conf_sc || dxil_ps_needs_out_cast(dxil, size, rt_out_kinds, dual_source))) || (conf_sc && a2c_guard))) {
    uint8_t rk_zero[8] = {};
    int poc_rep = 0;
    std::string poc_err;
    if (dxil_patch_psout_cast(dxil, size, rt_out_kinds ? rt_out_kinds : rk_zero, dual_source, conf_sc && a2c_guard,
                              &psout_buf, &poc_rep, poc_err)) {
      if (poc_rep > 0) {
        dxil = psout_buf.data();
        size = psout_buf.size();
        if (rt_out_kinds != nullptr) eff_int_rt = 0;
      } else if (conf_sc && rt_out_kinds != nullptr) {
        eff_int_rt = 0;
      }
    }
  }
  CompilerPtr c = new_compiler(d, rs, no_bounds_for(dxil, size, want), want == IRShaderStageFragment ? eff_int_rt : 0, want);
  if (want == IRShaderStageVertex && input_topology != IRInputTopologyUndefined)
    m.IRCompilerSetInputTopology(c.get(), input_topology);
  std::vector<uint8_t> msaa_q;
  bool msaa_fbf_cov = false;
  const uint32_t hw_sc_here = (uint32_t)metal_sample_count(d->mtl, rt_sample_count);
  if (conf_sc && want == IRShaderStageFragment && (rt_sample_count > 1 || (msaa_flags & 7u) != 0u || dxil_uses_rt_sample_query(dxil, size))) {
    int replaced = 0;
    std::string why;
    if (dxil_emulate_rt_sample_query(dxil, size, rt_sample_count, &msaa_q, &replaced, why, hw_sc_here, msaa_flags,
                                     sample_mask, &msaa_fbf_cov) && replaced > 0) {
      dxil = msaa_q.data();
      size = msaa_q.size();
    }
  }
  if (msaa_fbf_cov && m.IRCompilerSetFramebufferFetchResourceSpace) {
    m.IRCompilerSetFramebufferFetchResourceSpace(c.get(), kLogicOpSpace);
  } else if (want == IRShaderStageFragment && sample_mask != ~0u && m.IRCompilerSetSampleMask) {
    m.IRCompilerSetSampleMask(c.get(), sample_mask);
  }
  std::vector<uint8_t> ps_msaa_uav;
  if (conf_sc && want == IRShaderStageFragment && rt_sample_count > 1 && dxil_ps_has_uav_writes(dxil, size)) {
    int replaced = 0;
    std::string why;
    if (dxil_ps_msaa_gate_uav_writes(dxil, size, &ps_msaa_uav, &replaced, why) && replaced > 0) {
      dxil = ps_msaa_uav.data();
      size = ps_msaa_uav.size();
    }
  }

  const bool want_a64 = emulate_atomic64(d) && dxil_uses_i64_atomics(dxil, size);
  const bool allow_fbf_here = want == IRShaderStageFragment && allow_a64_fbf && rs != nullptr && a64_fbf();
  std::vector<uint8_t> rd_pre;
  bool ret_disc_done = false;
  if (ret_disc && want_a64 && (allow_fbf_here || (want == IRShaderStageFragment && writes_no_attachment && a64_hsr()))) {
    int replaced = 0;
    std::string why;
    if (!dxil_ps_returns_to_discards(dxil, size, &rd_pre, &replaced, why)) {
      static std::atomic<int> logged{0};
      if (logged++ < 20) BERR("pixel shader returns as discards: %s", why.c_str());
    } else if (replaced) {
      static std::atomic<int> logged{0};
      if (logged++ < 20) BLOG("pixel shader returns as discards: %d branches rewritten in a %zu-byte shader (pre-FBF)", replaced, size);
      dxil = rd_pre.data();
      size = rd_pre.size();
    }
    ret_disc_done = true;
  }
  std::vector<uint8_t> emulated;
  bool a64_hsr_used = false, a64_fbf_used = false;
  uint32_t a64_fbf_space = 0, a64_fbf_reg = 0;
  if (want_a64) {
    int replaced = 0;
    std::string why;
    if (!dxil_emulate_i64_atomics(dxil, size, want == IRShaderStageFragment, writes_no_attachment && a64_hsr(), allow_fbf_here,
                                  &emulated, &replaced, &a64_hsr_used, &a64_fbf_used, &a64_fbf_space, &a64_fbf_reg, why)) {
      BERR("64-bit atomic emulation: %s", why.c_str());
    } else if (replaced) {
      static std::atomic<int> logged{0};
      if (logged++ < 20)
        BLOG("64-bit atomic emulation: %d atomics rewritten in a %zu-byte %s shader%s", replaced, size,
             want == IRShaderStageFragment ? (a64_fbf_used ? "PS (FBF)" : a64_rov() ? "PS (ROV)" : "PS") : "CS",
             a64_hsr_used ? " + HSR" : "");
      dxil = emulated.data();
      size = emulated.size();
      if (a64_fbf_used && m.IRCompilerSetFramebufferFetchResourceSpace)
        m.IRCompilerSetFramebufferFetchResourceSpace(c.get(), kLogicOpSpace);
    }
  }

  std::vector<uint8_t> tbo;
  if (use_tbo && dxil_uses_typed_buffers(dxil, size)) {
    int replaced = 0;
    std::string why;
    if (!dxil_fix_typed_offsets(dxil, size, &tbo, &replaced, why)) {
      static std::atomic<int> logged{0};
      if (logged++ < 20) BERR("typed buffer offsets: %s", why.c_str());
    } else if (!replaced) {
      BLOG("typed buffer offsets: nothing to rewrite in a %zu-byte shader", size);
    } else if (replaced) {
      static std::atomic<int> logged{0};
      if (logged++ < 10) BLOG("typed buffer offsets: %d accesses rewritten in a %zu-byte shader", replaced, size);
      dxil = tbo.data();
      size = tbo.size();
    }
  }

  std::vector<uint8_t> c2c;
  if (cull_dist) {
    int replaced = 0;
    std::string why;
    if (!dxil_cull_to_clip(dxil, size, &c2c, &replaced, why)) {
      static std::atomic<int> logged{0};
      if (logged++ < 20) BERR("cull distance as clip distance: %s", why.c_str());
    } else if (replaced) {
      dxil = c2c.data();
      size = c2c.size();
    }
  }

  std::vector<uint8_t> rd;
  if (ret_disc && !ret_disc_done && !a64_fbf_used) {
    int replaced = 0;
    std::string why;
    if (!dxil_ps_returns_to_discards(dxil, size, &rd, &replaced, why)) {
      static std::atomic<int> logged{0};
      if (logged++ < 20) BERR("pixel shader returns as discards: %s", why.c_str());
    } else if (replaced) {
      static std::atomic<int> logged{0};
      if (logged++ < 20) BLOG("pixel shader returns as discards: %d branches rewritten in a %zu-byte shader", replaced, size);
      dxil = rd.data();
      size = rd.size();
    }
  }

  std::vector<uint8_t> vez;
  if (vsm_ez) {
    int replaced = 0;
    std::string why;
    if (!dxil_vsm_earlyz(dxil, size, &vez, &replaced, why)) {
      static std::atomic<int> logged{0};
      if (logged++ < 20) BERR("VSM 32-bit early-z: %s", why.c_str());
    } else if (replaced) {
      static std::atomic<int> logged{0};
      if (logged++ < 20) BLOG("VSM 32-bit early-z: %d texture UMax atomics guarded in a %zu-byte shader", replaced, size);
      dxil = vez.data();
      size = vez.size();
    }
  }

  std::vector<uint8_t> lop;
  if (!lop_tag.empty()) {
    int replaced = 0;
    std::string why;
    if (!dxil_emulate_logic_ops(dxil, size, logic_ops, &lop, &replaced, why)) {
      BERR("logic-op emulation: %s", why.c_str());
    } else if (replaced) {
      static std::atomic<int> logged{0};
      if (logged++ < 20) BLOG("logic-op emulation: %d target stores rewritten (%s)", replaced, lop_tag.c_str());
      dxil = lop.data();
      size = lop.size();
      if (m.IRCompilerSetFramebufferFetchResourceSpace) m.IRCompilerSetFramebufferFetchResourceSpace(c.get(), kLogicOpSpace);
    }
  }
  std::vector<uint8_t> fz_buf;
  if (!fz_tag.empty()) {
    int replaced = 0;
    std::string why;
    if (dxil_emulate_float_zero_sub(dxil, size, float_zsub, &fz_buf, &replaced, why) && replaced > 0) {
      dxil = fz_buf.data();
      size = fz_buf.size();
      if (fz_needs_fbf && m.IRCompilerSetFramebufferFetchResourceSpace)
        m.IRCompilerSetFramebufferFetchResourceSpace(c.get(), kLogicOpSpace);
    }
  }

  std::vector<uint8_t> cmp_smp;
  if (conf_sc && rs && !rs->raw_samplers.empty() &&
      dxil_needs_cmp_sample_lowering(dxil, size, rs->raw_samplers.data(), rs->raw_samplers.size())) {
    int cs_n = 0;
    std::string why;
    if (!dxil_lower_cmp_sample(dxil, size, rs->raw_samplers.data(), rs->raw_samplers.size(), &cmp_smp, &cs_n, why)) {
      BERR("dxil_lower_cmp_sample: %s", why.c_str());
    } else if (cs_n > 0) {
      dxil = cmp_smp.data();
      size = cmp_smp.size();
    }
  }
  std::vector<uint8_t> cdiv;
  if (dxil_opt_enabled() || const_div_fix()) {
    int opt_n = 0, cdiv_n = 0;
    std::string why;
    if (!dxil_optimize_and_fix_const_div(dxil, size, dxil_opt_enabled(), const_div_fix(), &cdiv, &opt_n, &cdiv_n, why, conf_sc)) {
      static std::atomic<int> logged{0};
      if (logged++ < 20) BERR("dxil opt/const-div pass: %s", why.c_str());
    } else if (opt_n || cdiv_n) {
      static std::atomic<int> logged{0};
      if (logged++ < 20) BLOG("dxil pass: %d opt + %d const-div rewrites in a %zu-byte shader", opt_n, cdiv_n, size);
      dxil = cdiv.data();
      size = cdiv.size();
    }
  }
  std::vector<uint8_t> msc_low;
  if (conf_sc && dxil_needs_msc_lowering(dxil, size)) {
    int low_n = 0;
    std::string why;
    if (dxil_lower_for_msc(dxil, size, &msc_low, &low_n, why) && low_n > 0) {
      dxil = msc_low.data();
      size = msc_low.size();
    }
  }
  std::vector<uint8_t> nug_buf;
  if (conf_sc && dxil_needs_null_uav_guard(dxil, size)) {
    int nug_n = 0;
    std::string why;
    if (!dxil_guard_null_heap_uav(dxil, size, &nug_buf, &nug_n, why)) {
      BERR("dxil_guard_null_heap_uav: %s", why.c_str());
    } else if (nug_n > 0) {
      dxil = nug_buf.data();
      size = nug_buf.size();
    }
  }
  std::vector<uint8_t> wh_buf;
  if (conf_sc && want == IRShaderStageFragment) {
    int wh_n = 0;
    std::string why;
    if (!dxil_patch_wave_helpers(dxil, size, &wh_buf, &wh_n, why)) {
      BERR("dxil_patch_wave_helpers: %s", why.c_str());
    } else if (wh_n > 0) {
      dxil = wh_buf.data();
      size = wh_buf.size();
    }
  }
  std::vector<uint8_t> sm67_buf;
  if (conf_sc) {
    int s67_n = 0;
    std::string why;
    if (!dxil_patch_sm67(dxil, size, &sm67_buf, &s67_n, why)) {
      BERR("dxil_patch_sm67: %s", why.c_str());
    } else if (s67_n > 0) {
      dxil = sm67_buf.data();
      size = sm67_buf.size();
    }
  }
  std::vector<uint8_t> dp_buf;
  if (conf_sc) {
    int dp_n = 0;
    std::string why;
    if (!dxil_patch_denorm_preserve(dxil, size, &dp_buf, &dp_n, why)) {
      BERR("dxil_patch_denorm_preserve: %s", why.c_str());
    } else if (dp_n > 0) {
      dxil = dp_buf.data();
      size = dp_buf.size();
    }
  }
  auto compile_msc = [&](const void *bytes, size_t len, IRObject **out_obj, IRError **out_err,
                         std::string &guard_err) -> bool {
    *out_obj = nullptr;
    *out_err = nullptr;
    return run_compiler_guarded([&]() {
      IRObject *in = m.IRObjectCreateFromDXIL((const uint8_t *)bytes, len, IRBytecodeOwnershipNone);
      if (!in) { guard_err = "not a DXIL container"; return false; }
      if (use_dsb) m.IRCompilerSetDualSourceBlendingConfiguration(c.get(), IRDualSourceBlendingConfigurationForceEnabled);
      IRError *e = nullptr;
      IRObject *o = m.IRCompilerAllocCompileAndLink(c.get(), nullptr, in, &e);
      if (!o && use_dsb) {
        if (e) { m.IRErrorDestroy(e); e = nullptr; }
        m.IRCompilerSetDualSourceBlendingConfiguration(c.get(), IRDualSourceBlendingConfigurationForceDisabled);
        o = m.IRCompilerAllocCompileAndLink(c.get(), nullptr, in, &e);
      }
      m.IRObjectDestroy(in);
      *out_obj = o;
      *out_err = e;
      return o != nullptr;
    }, guard_err, "MSC shader convert");
  };
  IRError *err = nullptr;
  IRObject *out = nullptr;
  std::string msc_guard_err;
  compile_msc(dxil, size, &out, &err, msc_guard_err);
  if (!out && dxil != orig_dxil) {
    if (err) { m.IRErrorDestroy(err); err = nullptr; }
    std::string retry_err;
    if (compile_msc(orig_dxil, orig_size, &out, &err, retry_err)) {
      BLOG("MSC rewrite fallback succeeded on original %zu-byte DXIL (rewritten failed: %s)",
           orig_size, msc_guard_err.empty() ? "compile error" : msc_guard_err.c_str());
      dxil = orig_dxil;
      size = orig_size;
      msc_guard_err.clear();
    } else if (!retry_err.empty()) {
      msc_guard_err = retry_err;
    }
  }
  if (!out && !msc_guard_err.empty()) {
    if (err) m.IRErrorDestroy(err);
    error = msc_guard_err;
    return false;
  }
  if (!out) {

    std::string parts;
    const uint8_t *b = (const uint8_t *)dxil;
    if (size >= 32 && !memcmp(b, "DXBC", 4)) {
      uint32_t n;
      memcpy(&n, b + 28, 4);
      for (uint32_t i = 0; i < n && 32 + 4 * i + 4 <= size; i++) {
        uint32_t off;
        memcpy(&off, b + 32 + 4 * i, 4);
        if (off + 4 <= size) parts += std::string((const char *)b + off, 4) + " ";
      }
    }
    BERR("MSC failed on a %zu-byte shader with parts: %s", size, parts.c_str());
    if (const char *dir = getenv("D3D12MTL_DUMP_DIR")) {
      static std::atomic<int> nfail{0};
      std::string path = std::string(dir) + "/failed_" + std::to_string(nfail++) + ".bin";
      if (FILE *f = fopen(path.c_str(), "wb")) { fwrite(dxil, 1, size, f); fclose(f); }
    }
    error = "Metal Shader Converter failed (error code " + std::to_string(err ? m.IRErrorGetCode(err) : 0) + ")";

    if (parts.find("SHEX") != std::string::npos || parts.find("SHDR") != std::string::npos)
      error = "Unsupported DXBC (shader model 5) bytecode: " + error;
    if (err) m.IRErrorDestroy(err);
    return false;
  }
  IRShaderStage stage = m.IRObjectGetMetalIRShaderStage(out);
  if (stage != want) {
    error = "shader stage " + std::to_string(stage) + " where " + std::to_string(want) + " was expected";
    m.IRObjectDestroy(out);
    return false;
  }
  IRMetalLibBinary *bin = m.IRMetalLibBinaryCreate();
  m.IRObjectGetMetalLibBinary(out, stage, bin);
  dispatch_data_t data = m.IRMetalLibGetBytecodeData(bin);
  IRShaderReflection *refl = m.IRShaderReflectionCreate();
  m.IRObjectGetReflection(out, stage, refl);
  *fn = @(m.IRShaderReflectionGetEntryPointFunctionName(refl));
  if (vertex_inputs && want == IRShaderStageVertex) {
    IRVersionedVSInfo vs;
    memset(&vs, 0, sizeof(vs));
    if (m.IRShaderReflectionCopyVertexInfo(refl, IRReflectionVersion_1_0, &vs)) {
      for (size_t i = 0; i < vs.info_1_0.num_vertex_inputs; i++)
        vertex_inputs->emplace_back(vs.info_1_0.vertex_inputs[i].name, vs.info_1_0.vertex_inputs[i].attributeIndex);
      m.IRShaderReflectionReleaseVertexInfo(&vs);
    }
  }

  if (threads && want == IRShaderStageMesh) {
    IRVersionedMSInfo ms;
    memset(&ms, 0, sizeof(ms));
    if (!m.IRShaderReflectionCopyMeshInfo(refl, IRReflectionVersion_1_0, &ms)) { error = "no mesh shader reflection"; m.IRShaderReflectionDestroy(refl); m.IRMetalLibBinaryDestroy(bin); m.IRObjectDestroy(out); return false; }
    for (int i = 0; i < 3; i++) threads[i] = std::max<uint32_t>(1, ms.info_1_0.num_threads[i]);
    if (vertex_inputs) {
      vertex_inputs->emplace_back("#payload", ms.info_1_0.max_payload_size_in_bytes);
      vertex_inputs->emplace_back("#topology", ms.info_1_0.primitive_topology);
      vertex_inputs->emplace_back("#vertices", ms.info_1_0.max_vertex_output_count);
      vertex_inputs->emplace_back("#primitives", ms.info_1_0.max_primitive_output_count);
    }
    m.IRShaderReflectionReleaseMeshInfo(&ms);
  } else if (threads && want == IRShaderStageAmplification) {
    IRVersionedASInfo as;
    memset(&as, 0, sizeof(as));
    if (!m.IRShaderReflectionCopyAmplificationInfo(refl, IRReflectionVersion_1_0, &as)) { error = "no amplification shader reflection"; m.IRShaderReflectionDestroy(refl); m.IRMetalLibBinaryDestroy(bin); m.IRObjectDestroy(out); return false; }
    for (int i = 0; i < 3; i++) threads[i] = std::max<uint32_t>(1, as.info_1_0.num_threads[i]);
    if (vertex_inputs) vertex_inputs->emplace_back("#payload", as.info_1_0.max_payload_size_in_bytes);
    m.IRShaderReflectionReleaseAmplificationInfo(&as);
  } else if (threads) {
    IRVersionedCSInfo cs;
    memset(&cs, 0, sizeof(cs));
    if (m.IRShaderReflectionCopyComputeInfo(refl, IRReflectionVersion_1_0, &cs)) {
      for (int i = 0; i < 3; i++) threads[i] = std::max<uint32_t>(1, cs.info_1_0.tg_size[i]);
      m.IRShaderReflectionReleaseComputeInfo(&cs);
    } else {
      threads[0] = threads[1] = threads[2] = 1;
    }
  }
  m.IRShaderReflectionDestroy(refl);

  if (!cpath.empty()) {
    CacheEntry e;
    e.stage = (uint32_t)want | (a64_hsr_used ? kCacheStageA64Hsr : 0u) | (a64_fbf_used ? kCacheStageA64Fbf : 0u);
    e.fn = (*fn).UTF8String;
    if (threads) for (int i = 0; i < 3; i++) e.threads[i] = threads[i];
    if (a64_fbf_used && want == IRShaderStageFragment) { e.threads[0] = a64_fbf_space; e.threads[1] = a64_fbf_reg; }
    if (vertex_inputs) e.vin = *vertex_inputs;
    std::vector<uint8_t> *out = &e.lib;
    dispatch_data_apply(data, ^bool(dispatch_data_t, size_t, const void *buf, size_t len) {
      out->insert(out->end(), (const uint8_t *)buf, (const uint8_t *)buf + len);
      return true;
    });
    cache_write(cpath, e);
  }
  NSError *nserr = nil;
  *lib = [d->mtl newLibraryWithData:data error:&nserr];
  m.IRMetalLibBinaryDestroy(bin);
  m.IRObjectDestroy(out);
  if (!*lib) {
    error = std::string("newLibraryWithData: ") + nserr.localizedDescription.UTF8String;
    return false;
  }
  if (!*fn || ![(*lib).functionNames containsObject:*fn]) {
    error = std::string("entry function missing in MTLLibrary: ") + (*fn ? (*fn).UTF8String : "(nil)");
    *lib = nil;
    return false;
  }
  if (out_a64_hsr) *out_a64_hsr = a64_hsr_used;
  if (out_a64_fbf) *out_a64_fbf = a64_fbf_used;
  if (out_a64_fbf_space) *out_a64_fbf_space = a64_fbf_space;
  if (out_a64_fbf_reg) *out_a64_fbf_reg = a64_fbf_reg;
  {
    std::lock_guard<std::mutex> g(mem_lib_lock());
    MemLib ml;
    ml.lib = *lib;
    ml.fn = *fn;
    ml.stage = (uint32_t)want;
    ml.a64_hsr = a64_hsr_used;
    ml.a64_fbf = a64_fbf_used;
    ml.a64_fbf_space = a64_fbf_space;
    ml.a64_fbf_reg = a64_fbf_reg;
    if (threads) for (int i = 0; i < 3; i++) ml.threads[i] = threads[i];
    if (vertex_inputs) ml.vin = *vertex_inputs;
    mem_lib_put(mem_key, std::move(ml), dispatch_data_get_size(data));
  }
  if (out_cache_key && !cpath.empty()) *out_cache_key = key;
  return true;
}

static void apply_compute_hints(MTL4ComputePipelineDescriptor *cpd) {
  if (@available(macOS 27.0, *)) {
    static const int cr = [] {
      const char *e = getenv("D3D12MTL_CMP_CONTENTION_RELIEF");
      if (!e || !*e) return 0;
      if (!strcmp(e, "none") || !strcmp(e, "0")) return 1;
      return 0;
    }();
    static const int fp = [] {
      const char *e = getenv("D3D12MTL_CMP_FORWARD_PROGRESS");
      if (!e || !*e) return 0;
      if (!strcmp(e, "weak")) return 1;
      if (!strcmp(e, "simd")) return 2;
      return 0;
    }();
    static const bool persistent = [] {
      const char *e = getenv("D3D12MTL_CMP_PERSISTENT");
      return e && e[0] == '1';
    }();
    if (cr == 1) cpd.contentionRelief = MTLContentionReliefNone;
    if (fp == 1) cpd.forwardProgressUsage = MTLForwardProgressUsageWeak;
    else if (fp == 2) cpd.forwardProgressUsage = MTLForwardProgressUsageSIMDGroupParallel;
    if (persistent) cpd.optimizeForPersistentKernel = YES;
  }
}

constexpr uint32_t kPsoManifestMagic = 0x4d503344u;
constexpr uint32_t kPsoManifestVer = 1u;
constexpr uint8_t kManifestKindCompute = 1u;
constexpr uint8_t kManifestKindGraphics = 2u;

struct ManifestVAttr {
  uint8_t attr = 0, buf = 0, step_fn = 0, pad = 0;
  uint32_t format = 0, offset = 0, step_rate = 0;
};

struct ManifestGfxDesc {
  uint8_t num_rts = 0, alpha_to_coverage = 0, sample_count = 1, topology_class = 0;
  uint8_t rasterization_enabled = 1, rt_remap_inherited = 0, dual_source_fallback = 0, num_attrs = 0;
  uint32_t rt_formats[D3DMTL_MAX_RTS] = {};
  uint8_t rt_write_mask[D3DMTL_MAX_RTS] = {};
  d3dmtl_blend_rt blend[D3DMTL_MAX_RTS] = {};
};

static uint64_t manifest_fnv64(const void *data, size_t n) {
  const uint8_t *p = static_cast<const uint8_t *>(data);
  uint64_t h = 14695981039346656037ull;
  for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
  return h;
}

static void manifest_enqueue(const std::shared_ptr<PsoArchiveState> &st, uint8_t kind, const std::vector<uint8_t> &payload) {
  if (!st || st->manifest_path.empty() || !st->max_manifest || payload.empty()) return;
  uint64_t h = manifest_fnv64(payload.data(), payload.size()) ^ ((uint64_t)kind << 56);
  bool should_flush = false;
  {
    std::lock_guard<std::mutex> g(st->manifest_lock);
    if (st->manifest_hashes.size() >= st->max_manifest) return;
    if (!st->manifest_hashes.insert(h).second) return;
    std::vector<uint8_t> rec;
    uint32_t len = (uint32_t)(8 + 1 + payload.size());
    rec.reserve(4 + len);
    auto put = [&](const void *p, size_t n) {
      const uint8_t *b = static_cast<const uint8_t *>(p);
      rec.insert(rec.end(), b, b + n);
    };
    put(&len, 4);
    put(&h, 8);
    put(&kind, 1);
    put(payload.data(), payload.size());
    st->manifest_pending.push_back(std::move(rec));
    should_flush = st->manifest_pending.size() >= 64;
  }
  if (should_flush) flush_pso_archive_state(st, false);
}

static void manifest_record_compute(Device *d, const std::string &cs_key, const uint32_t threads[3]) {
  if (!d || !d->pso_archive_state || cs_key.empty() || cs_key.size() > 128) return;
  std::vector<uint8_t> p;
  p.push_back((uint8_t)cs_key.size());
  p.insert(p.end(), cs_key.begin(), cs_key.end());
  const uint8_t *tp = reinterpret_cast<const uint8_t *>(threads);
  p.insert(p.end(), tp, tp + 12);
  manifest_enqueue(d->pso_archive_state, kManifestKindCompute, p);
}

static void manifest_record_graphics(Device *d, const std::string &vs_key, const std::string &ps_key,
                                     const ManifestGfxDesc &desc, const std::vector<ManifestVAttr> &attrs) {
  if (!d || !d->pso_archive_state || vs_key.empty() || vs_key.size() > 128 || ps_key.size() > 128) return;
  ManifestGfxDesc dm = desc;
  dm.num_attrs = (uint8_t)std::min<size_t>(attrs.size(), 64);
  std::vector<uint8_t> p;
  p.push_back((uint8_t)vs_key.size());
  p.insert(p.end(), vs_key.begin(), vs_key.end());
  p.push_back((uint8_t)ps_key.size());
  p.insert(p.end(), ps_key.begin(), ps_key.end());
  const uint8_t *dp = reinterpret_cast<const uint8_t *>(&dm);
  p.insert(p.end(), dp, dp + sizeof(dm));
  if (dm.num_attrs) {
    const uint8_t *ap = reinterpret_cast<const uint8_t *>(attrs.data());
    p.insert(p.end(), ap, ap + dm.num_attrs * sizeof(ManifestVAttr));
  }
  manifest_enqueue(d->pso_archive_state, kManifestKindGraphics, p);
}

constexpr NSUInteger kVertexBufferBindPoint = 6;
constexpr NSUInteger kStageInAttributeStart = 11;

MTLBlendFactor blend_factor(uint32_t b) {
  switch (b) {
  case 1: return MTLBlendFactorZero;
  case 2: return MTLBlendFactorOne;
  case 3: return MTLBlendFactorSourceColor;
  case 4: return MTLBlendFactorOneMinusSourceColor;
  case 5: return MTLBlendFactorSourceAlpha;
  case 6: return MTLBlendFactorOneMinusSourceAlpha;
  case 7: return MTLBlendFactorDestinationAlpha;
  case 8: return MTLBlendFactorOneMinusDestinationAlpha;
  case 9: return MTLBlendFactorDestinationColor;
  case 10: return MTLBlendFactorOneMinusDestinationColor;
  case 11: return MTLBlendFactorSourceAlphaSaturated;
  case 14: return MTLBlendFactorBlendColor;
  case 15: return MTLBlendFactorOneMinusBlendColor;
  case 16: return MTLBlendFactorSource1Color;
  case 17: return MTLBlendFactorOneMinusSource1Color;
  case 18: return MTLBlendFactorSource1Alpha;
  case 19: return MTLBlendFactorOneMinusSource1Alpha;
  case 20: return MTLBlendFactorBlendAlpha;
  case 21: return MTLBlendFactorOneMinusBlendAlpha;
  default: return MTLBlendFactorOne;
  }
}

MTLBlendOperation blend_op(uint32_t o) {
  switch (o) {
  case 2: return MTLBlendOperationSubtract;
  case 3: return MTLBlendOperationReverseSubtract;
  case 4: return MTLBlendOperationMin;
  case 5: return MTLBlendOperationMax;
  default: return MTLBlendOperationAdd;
  }
}

MTLColorWriteMask write_mask(uint32_t d3d) {
  MTLColorWriteMask m = MTLColorWriteMaskNone;
  if (d3d & 1) m |= MTLColorWriteMaskRed;
  if (d3d & 2) m |= MTLColorWriteMaskGreen;
  if (d3d & 4) m |= MTLColorWriteMaskBlue;
  if (d3d & 8) m |= MTLColorWriteMaskAlpha;
  return m;
}

std::atomic<uint32_t> pso_counter{0};

static bool dump_match(const char *name) {
  const char *m = getenv("D3D12MTL_DUMP_MATCH");
  if (!m) return true;
  for (std::string alt; ; m++) {
    if (*m == '|' || !*m) { if (!alt.empty() && strstr(name, alt.c_str())) return true; alt.clear(); if (!*m) return false; }
    else alt += *m;
  }
}

bool unsupported_feature(const std::string &err) {
  static const bool strict = getenv("D3D12MTL_STRICT_PSO") != nullptr;
  return !strict && (err.find("i64 atomic") != std::string::npos || err.find("Unsupported") != std::string::npos);
}

void dump_i64(const std::string &err, const char *kind, std::initializer_list<std::pair<uint64_t, uint64_t>> parts) {
  const char *dir = getenv("D3D12MTL_DUMP_I64_DIR");
  if (!dir || err.find("i64 atomic") == std::string::npos) return;
  static std::atomic<int> n{0};
  int k = n++, i = 0;
  for (auto &p : parts) {
    if (!p.first || !p.second) { i++; continue; }
    std::string path = std::string(dir) + "/" + kind + "_" + std::to_string(k) + "_" + std::to_string(i++) + ".bin";
    if (FILE *f = fopen(path.c_str(), "wb")) { fwrite((const void *)(uintptr_t)p.first, 1, p.second, f); fclose(f); }
  }
}

uint32_t placeholder_pso(d3dmtl_handle *out, const std::string &err, const char *kind) {
  static int count;
  if (count++ < 20) BLOG("%s PSO #%u replaced by a placeholder (%s)", kind, pso_counter + 1, err.c_str());
  auto *P = new Pipeline;
  P->placeholder = true;
  P->id = ++pso_counter;
  *out = (d3dmtl_handle)(uintptr_t)P;
  return D3DMTL_OK;
}

}

bool dxil_declares_uav(const void *ptr, uint64_t size);
bool dxil_declares_resource(const void *ptr, uint64_t size);

static bool ps_has_force_early_depth(const void *ptr, uint64_t size) {
  if (!ptr || size < 32) return false;
  const uint8_t *p = static_cast<const uint8_t *>(ptr);
  if (memcmp(p, "DXBC", 4) != 0) return false;
  uint32_t parts = 0;
  memcpy(&parts, p + 28, 4);
  bool has_dxil = false;
  for (uint32_t i = 0; i < parts && 32 + 4ull * (i + 1) <= size; i++) {
    uint32_t off = 0;
    memcpy(&off, p + 32 + 4 * i, 4);
    if (off + 8ull > size) continue;
    if (!memcmp(p + off, "DXIL", 4)) {
      has_dxil = true;
      continue;
    }
    if (memcmp(p + off, "SHEX", 4) && memcmp(p + off, "SHDR", 4)) continue;
    uint32_t psize = 0;
    memcpy(&psize, p + off + 4, 4);
    if (off + 8ull + psize > size || psize < 8) return false;
    const uint8_t *q = p + off + 8;
    uint32_t len = 0;
    memcpy(&len, q + 4, 4);
    if (len * 4ull > psize) return false;
    for (uint32_t k = 2; k < len;) {
      uint32_t tok = 0;
      memcpy(&tok, q + 4 * k, 4);
      const uint32_t op = tok & 0x7ffu;
      uint32_t n = (tok >> 24) & 0x7fu;
      if (op == 106u && (tok & (1u << 13))) return true;
      if (op == 53u) {
        if (k + 1 >= len) break;
        memcpy(&n, q + 4 * (k + 1), 4);
      }
      if (!n) break;
      k += n;
    }
  }
  if (has_dxil) return dxil_has_force_early_depth(ptr, (size_t)size);
  return false;
}

void finish_graphics(Device *d, d3dmtl_graphics_pso_create *a, Pipeline *P, NSString *vsName, NSString *psName) {
  P->depth_bounds = (a->pad_strip_cut & D3DMTL_PSO_FLAG_DEPTH_BOUNDS) != 0;
  P->ps_early_depth = P->depth_bounds && a->ps && ps_has_force_early_depth((const void *)(uintptr_t)a->ps, a->ps_size);
  uint8_t rtm = 0;
  for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++) {
    P->rt_format[i] = a->rt_format[i];
    if (a->rt_format[i]) rtm |= (uint8_t)(1u << i);
  }
  P->rt_mask = rtm;
  const d3dmtl_depth_stencil &ds = a->depth_stencil;
  P->depth_stencil_desc = ds;
  if (ds.depth_enable || ds.stencil_enable) {
    P->depth_stencil = build_depth_stencil_state(d->mtl, ds, 0u);
    P->depth_stencil_ro[0] = P->depth_stencil;
  }
  a->pso = (d3dmtl_handle)(uintptr_t)P;
  const bool gfx_used_tbo = g_tbo_override >= 0 ? (g_tbo_override != 0) : d->uses_tbo_offset.load(std::memory_order_acquire);
  attach_tbo_graphics(d, P, a, gfx_used_tbo);
  P->id = ++pso_counter;
  P->name = std::string(vsName.UTF8String) + "/" + (psName ? psName.UTF8String : "-");
  std::string lop;
  for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++)
    if (a->blend[i].logic_op) { lop = "+logic" + std::to_string(a->blend[i].logic_op & 0xff); break; }
  P->name += lop;
  if (a->ps) {
    uint64_t h = 1469598103934665603ull;
    for (uint64_t i = 0; i < a->ps_size; i++) h = (h ^ ((const uint8_t *)(uintptr_t)a->ps)[i]) * 1099511628211ull;
    char hs[24];
    snprintf(hs, sizeof(hs), " h:%016llx", (unsigned long long)h);
    P->name += hs;
  }
  if (!lop.empty()) BLOG("graphics PSO #%u (%s) uses a logic op", P->id, P->name.c_str());
  if (psName) snprintf(a->error, sizeof(a->error), "%s%s #%u", psName.UTF8String, lop.c_str(), P->id);
  if (const char *want = getenv("D3D12MTL_TRACE_PS"); want && !strncmp(want, "h:", 2) && a->ps) {
    uint64_t h = 1469598103934665603ull;
    for (uint64_t i = 0; i < a->ps_size; i++) h = (h ^ ((const uint8_t *)(uintptr_t)a->ps)[i]) * 1099511628211ull;
    if (strtoull(want + 2, nullptr, 16) == h) BERR("trace: graphics PSO #%u root signature: %s", P->id, reinterpret_cast<RootSignature *>((uintptr_t)a->rootsig)->text.c_str());
  }
  else a->error[0] = 0;

  std::string ddir = getenv("D3D12MTL_DUMP_DIR") ? std::string(getenv("D3D12MTL_DUMP_DIR")) : diag_shader_dump_dir();
  if (!ddir.empty()) {
    const char *dir = ddir.c_str();
    if (psName && dump_match(P->name.c_str())) {
      auto dump = [&](const char *stage, uint64_t ptr, uint64_t size) {
        std::string path = std::string(dir) + "/" + std::to_string(P->id) + "_" + psName.UTF8String + "." + stage + ".dxil";
        if (FILE *f = fopen(path.c_str(), "wb")) { fwrite((const void *)(uintptr_t)ptr, 1, size, f); fclose(f); }
      };
      dump("vs", a->vs, a->vs_size);
      dump("ps", a->ps, a->ps_size);
      for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++) {
        const d3dmtl_blend_rt &b = a->blend[i];
        BERR("dump: PSO #%u RT %u format %u mask %#x blend %u src %u dst %u op %u / alpha src %u dst %u op %u logic %#x a2c %u samples %u",
             P->id, i, a->rt_format[i], a->rt_write_mask[i], b.enable, b.src, b.dst, b.op, b.src_alpha, b.dst_alpha, b.op_alpha,
             b.logic_op, a->alpha_to_coverage, a->sample_count);
      }
      const d3dmtl_depth_stencil &z = a->depth_stencil;
      BERR("dump: PSO #%u depth %u write %u func %u stencil %u read %#x write %#x front %u/%u/%u/%u back %u/%u/%u/%u",
           P->id, z.depth_enable, z.depth_write, z.depth_func, z.stencil_enable, z.stencil_read_mask, z.stencil_write_mask,
           z.front[0], z.front[1], z.front[2], z.front[3], z.back[0], z.back[1], z.back[2], z.back[3]);
      if (a->gs) dump("gs", a->gs, a->gs_size);
      if (a->hs) dump("hs", a->hs, a->hs_size);
      if (a->ds) dump("ds", a->ds, a->ds_size);
      auto *els = reinterpret_cast<const d3dmtl_input_element *>((uintptr_t)a->elements);
      for (uint32_t k = 0; k < a->num_elements; k++)
        BERR("dump: PSO #%u input %s%u: dxgi format %u, slot %u, offset %u%s", P->id, els[k].semantic, els[k].semantic_index,
             els[k].dxgi_format, els[k].slot, els[k].offset, els[k].per_instance ? ", per instance" : "");
    }
  }
  BLOG("graphics PSO #%u: vs %s, ps %s%s", P->id, vsName.UTF8String, psName ? psName.UTF8String : "(none)",
       P->tess_has_gs             ? " (tessellation + geometry shader emulated)"
       : (P->gs && P->stream_out) ? " (geometry shader + stream output emulated)"
       : P->gs                    ? " (geometry shader emulated)"
       : P->tess                  ? " (tessellation emulated)"
       : P->stream_out            ? " (stream output emulated)"
                                  : "");
}

namespace {

struct GsCompiled {
  id<MTLLibrary> vs, gs, stage_in, hs, ds;
  NSString *vs_fn = nil, *gs_fn = nil, *stage_in_fn = nil;
  uint32_t vertex_size = 0, max_prims = 0, gs_instance_count = 1;
  uint32_t tess_prim = 0, patches = 0, control_points = 0, threads_per_patch = 0;
  float max_factor = 64;
};

bool compile_gs_inner(Device *d, RootSignature *rs, const d3dmtl_graphics_pso_create *a, GsCompiled *out, std::string &error,
                      const void *override_gs = nullptr, size_t override_gs_size = 0,
                      const void *override_ds = nullptr, size_t override_ds_size = 0,
                      const void *override_vs = nullptr, size_t override_vs_size = 0);

bool compile_gs(Device *d, RootSignature *rs, const d3dmtl_graphics_pso_create *a, GsCompiled *out, std::string &error,
                const void *override_gs = nullptr, size_t override_gs_size = 0,
                const void *override_ds = nullptr, size_t override_ds_size = 0,
                const void *override_vs = nullptr, size_t override_vs_size = 0) {
  uint64_t qhash = 0x47535453ull;
  if (override_vs && override_vs_size) qhash = fnv1a_bytes(override_vs, override_vs_size, qhash);
  else if (a && a->vs && a->vs_size) qhash = fnv1a_bytes((const void *)(uintptr_t)a->vs, a->vs_size, qhash);
  if (override_gs && override_gs_size) qhash = fnv1a_bytes(override_gs, override_gs_size, qhash);
  else if (a && a->gs && a->gs_size) qhash = fnv1a_bytes((const void *)(uintptr_t)a->gs, a->gs_size, qhash);
  if (override_ds && override_ds_size) qhash = fnv1a_bytes(override_ds, override_ds_size, qhash);
  else if (a && a->ds && a->ds_size) qhash = fnv1a_bytes((const void *)(uintptr_t)a->ds, a->ds_size, qhash);
  if (gpu_guard_shader_is_refused(qhash)) {
    error = "quarantined faulting GS/Tess shader";
    return false;
  }
  bool faulted = false;
  const bool ok = run_compiler_guarded([&]() {
    return compile_gs_inner(d, rs, a, out, error, override_gs, override_gs_size, override_ds, override_ds_size,
                            override_vs, override_vs_size);
  }, error, "MSC GS/Tess compile", &faulted);
  if (faulted) gpu_guard_shader_record_refused(qhash, "gs_tess", error.c_str());
  return ok;
}

bool compile_gs_inner(Device *d, RootSignature *rs, const d3dmtl_graphics_pso_create *a, GsCompiled *out, std::string &error,
                      const void *override_gs, size_t override_gs_size,
                      const void *override_ds, size_t override_ds_size,
                      const void *override_vs, size_t override_vs_size) {
  Msc &m = msc();
  CompilerPtr c = new_compiler(d, rs);
  m.IRCompilerEnableGeometryAndTessellationEmulation(c.get(), true);
  m.IRCompilerSetStageInGenerationMode(c.get(), IRStageInCodeGenerationModeUseSeparateStageInFunction);

  m.IRCompilerSetInputTopology(c.get(), a->hs ? IRInputTopologyPatch : (IRInputTopology)std::min<uint32_t>(a->topology_class, 3));
  auto compile = [&](uint64_t ptr, uint64_t size, IRShaderStage want, const char *what) -> IRObject * {
    const void *code = (const void *)(uintptr_t)ptr;
    std::vector<uint8_t> converted;
    if (is_dxbc_sm5(code, size)) {
      if (!dxbc_to_dxil(code, size, &converted, error)) return nullptr;
      code = converted.data();
      size = converted.size();
    }
    std::vector<uint8_t> tbo;
    int replaced = 0;
    std::string why;
    if (typed_offset_fix() && (g_tbo_override >= 0 ? (g_tbo_override != 0) : d->uses_tbo_offset.load(std::memory_order_acquire)) && dxil_uses_typed_buffers(code, size)) {
      if (!dxil_fix_typed_offsets(code, size, &tbo, &replaced, why)) BERR("typed buffer offsets: %s", why.c_str());
      else if (replaced) { code = tbo.data(); size = tbo.size(); }
    }
    const bool conf_sc_gs = conformance_sidecar_enabled();
    const bool orig_has_clip = conf_sc_gs && dxil_uses_clip_distance(code, size);
    const bool orig_has_cull = dxil_uses_cull_distance(code, size);
    std::vector<uint8_t> io_cc_in, io_cc_out;
    const bool feeds_next_geom =
        (want == IRShaderStageVertex) || (want == IRShaderStageHull) ||
        (want == IRShaderStageDomain && (a->gs != 0 || override_gs != nullptr));
    const bool reads_prev_geom =
        (want == IRShaderStageGeometry) || (want == IRShaderStageHull) || (want == IRShaderStageDomain);
    if (conf_sc_gs && reads_prev_geom && (orig_has_clip || orig_has_cull)) {
      int cc_r = 0;
      why.clear();
      if (dxil_rename_stage_io_clip_cull(code, size, false, &io_cc_in, &cc_r, why) && cc_r > 0) {
        code = io_cc_in.data();
        size = io_cc_in.size();
      }
    }
    if (conf_sc_gs && feeds_next_geom && (orig_has_clip || orig_has_cull)) {
      int cc_r = 0;
      why.clear();
      if (dxil_rename_stage_io_clip_cull(code, size, true, &io_cc_out, &cc_r, why) && cc_r > 0) {
        code = io_cc_out.data();
        size = io_cc_out.size();
      }
    }
    std::vector<uint8_t> c2c;
    bool did_gs_cull = false;
    if (!feeds_next_geom && orig_has_cull) {
      replaced = 0;
      why.clear();
      if (conf_sc_gs && want == IRShaderStageGeometry && dxil_gs_cull_prim(code, size, &c2c, &replaced, why) && replaced > 0) {
        code = c2c.data();
        size = c2c.size();
        did_gs_cull = true;
      } else {
        if (conf_sc_gs && want == IRShaderStageGeometry && !why.empty()) BERR("gs cull prim: %s", why.c_str());
        if (cull_distance_fix()) {
          replaced = 0;
          why.clear();
          if (!dxil_cull_to_clip(code, size, &c2c, &replaced, why)) BERR("cull distance as clip distance: %s", why.c_str());
          else if (replaced) { code = c2c.data(); size = c2c.size(); }
        }
      }
    }
    std::vector<uint8_t> gs_sc_clip;
    if (conf_sc_gs && want == IRShaderStageGeometry && orig_has_clip &&
        !(a->ps && dxil_uses_clip_distance((const void *)(uintptr_t)a->ps, a->ps_size))) {
      int sc_r = 0;
      why.clear();
      if (dxil_gs_scalarize_clip_out(code, size, &gs_sc_clip, &sc_r, why) && sc_r > 0) {
        code = gs_sc_clip.data();
        size = gs_sc_clip.size();
      }
    }
    std::vector<uint8_t> cdiv;
    if (dxil_opt_enabled() || const_div_fix()) {
      int opt_n = 0, cdiv_n = 0;
      why.clear();
      if (!dxil_optimize_and_fix_const_div(code, size, dxil_opt_enabled(), const_div_fix(), &cdiv, &opt_n, &cdiv_n, why, conf_sc_gs))
        BERR("dxil opt/const-div pass: %s", why.c_str());
      else if (opt_n || cdiv_n) { code = cdiv.data(); size = cdiv.size(); }
    }
    std::vector<uint8_t> gs_lim;
    if (conf_sc_gs && want == IRShaderStageGeometry && !did_gs_cull && !override_gs) {
      int gl_n = 0;
      why.clear();
      if (dxil_patch_gs_limit(code, size, &gs_lim, &gl_n, why) && gl_n > 0) {
        code = gs_lim.data();
        size = gs_lim.size();
      }
    }
    std::vector<uint8_t> gs_pe;
    if (conf_sc_gs && want == IRShaderStageGeometry && !did_gs_cull && !override_gs && a->num_so_entries == 0) {
      int gpe_n = 0;
      why.clear();
      if (dxil_patch_gs_point_emit(code, size, &gs_pe, &gpe_n, why) && gpe_n > 0) {
        code = gs_pe.data();
        size = gs_pe.size();
      }
    }
    std::vector<uint8_t> msc_low;
    if (conf_sc_gs && dxil_needs_msc_lowering(code, size)) {
      int low_n = 0;
      why.clear();
      if (dxil_lower_for_msc(code, size, &msc_low, &low_n, why) && low_n > 0) {
        code = msc_low.data();
        size = msc_low.size();
      }
    }
    IRObject *in = m.IRObjectCreateFromDXIL((const uint8_t *)code, size, IRBytecodeOwnershipNone);
    if (!in) { error = std::string(what) + ": not a DXIL container"; return nullptr; }
    IRError *err = nullptr;
    IRObject *o = m.IRCompilerAllocCompileAndLink(c.get(), nullptr, in, &err);
    m.IRObjectDestroy(in);
    if (!o) {
      error = std::string(what) + ": Metal Shader Converter failed (error code " + std::to_string(err ? m.IRErrorGetCode(err) : 0) + ")";
      if (err) m.IRErrorDestroy(err);
      return nullptr;
    }
    if (m.IRObjectGetMetalIRShaderStage(o) != want) {
      error = std::string(what) + ": unexpected shader stage";
      m.IRObjectDestroy(o);
      return nullptr;
    }
    return o;
  };
  auto library = [&](IRMetalLibBinary *bin) -> id<MTLLibrary> {
    NSError *nserr = nil;
    id<MTLLibrary> lib = [d->mtl newLibraryWithData:m.IRMetalLibGetBytecodeData(bin) error:&nserr];
    if (!lib) error = std::string("newLibraryWithData: ") + nserr.localizedDescription.UTF8String;
    return lib;
  };
  bool ok = false;
  IRObject *vso = nullptr, *gso = nullptr, *dso = nullptr, *gso2 = nullptr;
  IRShaderReflection *vr = m.IRShaderReflectionCreate(), *gr = m.IRShaderReflectionCreate(),
                     *dr = m.IRShaderReflectionCreate(), *gr2 = m.IRShaderReflectionCreate();
  IRMetalLibBinary *vbin = m.IRMetalLibBinaryCreate(), *gbin = m.IRMetalLibBinaryCreate(), *sbin = m.IRMetalLibBinaryCreate(),
                   *dbin = m.IRMetalLibBinaryCreate(), *gbin2 = m.IRMetalLibBinaryCreate();
  do {
    const uint64_t vs_ptr = override_vs ? (uint64_t)(uintptr_t)override_vs : a->vs;
    const uint64_t vs_sz = override_vs ? (uint64_t)override_vs_size : a->vs_size;
    if (!(vso = compile(vs_ptr, vs_sz, IRShaderStageVertex, "vertex shader"))) break;
    m.IRObjectGetMetalLibBinary(vso, IRShaderStageVertex, vbin);
    m.IRObjectGetReflection(vso, IRShaderStageVertex, vr);
    out->vs_fn = [NSString stringWithFormat:@"%s.dxil_irconverter_object_shader", m.IRShaderReflectionGetEntryPointFunctionName(vr)];
    IRVersionedVSInfo vi;
    memset(&vi, 0, sizeof(vi));
    if (m.IRShaderReflectionCopyVertexInfo(vr, IRReflectionVersion_1_0, &vi)) {
      out->vertex_size = vi.info_1_0.vertex_output_size_in_bytes;
      m.IRShaderReflectionReleaseVertexInfo(&vi);
    }
    IRVersionedInputLayoutDescriptor layout;
    memset(&layout, 0, sizeof(layout));
    layout.version = IRInputLayoutDescriptorVersion_1;
    auto *els = reinterpret_cast<const d3dmtl_input_element *>((uintptr_t)a->elements);
    for (uint32_t k = 0; k < a->num_elements && k < 31; k++) {
      IRInputElementDescriptor1 &e = layout.desc_1_0.inputElementDescs[k];
      layout.desc_1_0.semanticNames[k] = els[k].semantic;
      e.semanticIndex = els[k].semantic_index;
      e.format = (IRFormat)els[k].dxgi_format;
      e.inputSlot = els[k].slot;
      e.alignedByteOffset = els[k].offset;
      e.instanceDataStepRate = els[k].step_rate;
      e.inputSlotClass = els[k].per_instance ? IRInputClassificationPerInstanceData : IRInputClassificationPerVertexData;
      layout.desc_1_0.numElements = k + 1;
    }
    if (!m.IRMetalLibSynthesizeStageInFunction(c.get(), vr, &layout, sbin)) { error = "stage-in function synthesis failed"; break; }
    if (a->hs) {
      if (!(gso = compile(a->hs, a->hs_size, IRShaderStageHull, "hull shader"))) break;
      m.IRObjectGetMetalLibBinary(gso, IRShaderStageHull, gbin);
      m.IRObjectGetReflection(gso, IRShaderStageHull, gr);
      IRVersionedHSInfo hi;
      memset(&hi, 0, sizeof(hi));
      if (m.IRShaderReflectionCopyHullInfo(gr, IRReflectionVersion_1_0, &hi)) {
        out->tess_prim = hi.info_1_0.tessellator_output_primitive;
        out->patches = hi.info_1_0.max_patches_per_object_threadgroup;
        out->control_points = hi.info_1_0.input_control_point_count;
        out->threads_per_patch = hi.info_1_0.max_object_threads_per_patch;
        out->max_factor = hi.info_1_0.max_tessellation_factor;
        m.IRShaderReflectionReleaseHullInfo(&hi);
      }
      if (!out->tess_prim || !out->patches || !out->control_points || !out->threads_per_patch) {
        error = "tessellation emulation: no hull shader sizes in the reflection";
        break;
      }
      uint64_t ds_ptr = override_ds ? (uint64_t)(uintptr_t)override_ds : a->ds;
      uint64_t ds_sz = override_ds ? override_ds_size : a->ds_size;
      std::vector<uint8_t> ds_cull_dxil, ds_cull_ds, ds_cull_gs;
      bool use_ds_cull_gs = false;
      if (conformance_sidecar_enabled() && !a->gs && !override_gs && ds_ptr && ds_sz &&
          dxil_uses_cull_distance((const void *)(uintptr_t)ds_ptr, ds_sz)) {
        const void *dp = (const void *)(uintptr_t)ds_ptr;
        size_t dn = (size_t)ds_sz;
        std::string dc_err;
        bool dc_ok = true;
        if (is_dxbc_sm5(dp, dn)) {
          dc_ok = dxbc_to_dxil(dp, dn, &ds_cull_dxil, dc_err);
          if (dc_ok) { dp = ds_cull_dxil.data(); dn = ds_cull_dxil.size(); }
        }
        const uint32_t ds_topo = out->tess_prim == IRTessellatorOutputPoint ? 1u
                               : out->tess_prim == IRTessellatorOutputLine  ? 2u
                                                                            : 3u;
        const bool ps_rc = a->ps && dxil_uses_cull_distance((const void *)(uintptr_t)a->ps, a->ps_size);
        const bool ps_rcl = a->ps && dxil_uses_clip_distance((const void *)(uintptr_t)a->ps, a->ps_size);
        if (dc_ok && dxil_vs_synth_cull_gs(dp, dn, ds_topo, ps_rc, false, &ds_cull_ds, &ds_cull_gs, nullptr, dc_err, nullptr, ps_rcl)) {
          ds_ptr = (uint64_t)(uintptr_t)ds_cull_ds.data();
          ds_sz = ds_cull_ds.size();
          use_ds_cull_gs = true;
        }
      }
      if (!(dso = compile(ds_ptr, ds_sz, IRShaderStageDomain, "domain shader"))) break;
      m.IRObjectGetMetalLibBinary(dso, IRShaderStageDomain, dbin);
      m.IRObjectGetReflection(dso, IRShaderStageDomain, dr);
      if (a->gs || use_ds_cull_gs || override_gs) {
        const IRInputTopology gs_topo = out->tess_prim == IRTessellatorOutputPoint  ? IRInputTopologyPoint
                                      : out->tess_prim == IRTessellatorOutputLine   ? IRInputTopologyLine
                                                                                    : IRInputTopologyTriangle;
        m.IRCompilerSetInputTopology(c.get(), gs_topo);
        const uint64_t g2_ptr = use_ds_cull_gs ? (uint64_t)(uintptr_t)ds_cull_gs.data()
                                               : (override_gs ? (uint64_t)(uintptr_t)override_gs : a->gs);
        const uint64_t g2_sz = use_ds_cull_gs ? ds_cull_gs.size()
                                              : (override_gs ? (uint64_t)override_gs_size : a->gs_size);
        if (!(gso2 = compile(g2_ptr, g2_sz, IRShaderStageGeometry, "geometry shader"))) break;
        m.IRObjectGetMetalLibBinary(gso2, IRShaderStageGeometry, gbin2);
        m.IRObjectGetReflection(gso2, IRShaderStageGeometry, gr2);
        out->gs_fn = @(m.IRShaderReflectionGetEntryPointFunctionName(gr2));
        IRVersionedGSInfo gi;
        memset(&gi, 0, sizeof(gi));
        if (m.IRShaderReflectionCopyGeometryInfo(gr2, IRReflectionVersion_1_0, &gi)) {
          out->max_prims = gi.info_1_0.max_input_primitives_per_mesh_threadgroup;
          out->gs_instance_count = std::max<uint32_t>(1, gi.info_1_0.instance_count);
          m.IRShaderReflectionReleaseGeometryInfo(&gi);
        }
      } else {
        IRVersionedDSInfo di;
        memset(&di, 0, sizeof(di));
        if (m.IRShaderReflectionCopyDomainInfo(dr, IRReflectionVersion_1_0, &di)) {
          out->max_prims = di.info_1_0.max_input_prims_per_mesh_threadgroup;
          m.IRShaderReflectionReleaseDomainInfo(&di);
        }
        out->gs_fn = out->tess_prim == IRTessellatorOutputPoint  ? @"irconverter_domain_shader_point_passthrough"
                     : out->tess_prim == IRTessellatorOutputLine ? @"irconverter_domain_shader_line_passthrough"
                                                                 : @"irconverter_domain_shader_triangle_passthrough";
      }
    } else {
      const uint64_t gs_ptr = override_gs ? (uint64_t)(uintptr_t)override_gs : a->gs;
      const uint64_t gs_sz = override_gs ? (uint64_t)override_gs_size : a->gs_size;
      if (!(gso = compile(gs_ptr, gs_sz, IRShaderStageGeometry, "geometry shader"))) break;
      m.IRObjectGetMetalLibBinary(gso, IRShaderStageGeometry, gbin);
      m.IRObjectGetReflection(gso, IRShaderStageGeometry, gr);
      out->gs_fn = @(m.IRShaderReflectionGetEntryPointFunctionName(gr));
      IRVersionedGSInfo gi;
      memset(&gi, 0, sizeof(gi));
      if (m.IRShaderReflectionCopyGeometryInfo(gr, IRReflectionVersion_1_0, &gi)) {
        out->max_prims = gi.info_1_0.max_input_primitives_per_mesh_threadgroup;
        out->gs_instance_count = std::max<uint32_t>(1, gi.info_1_0.instance_count);
        m.IRShaderReflectionReleaseGeometryInfo(&gi);
      }
    }
    if (!out->max_prims) {
      error = "geometry/tessellation emulation: max_prims=0 in reflection (vertex_size=" +
              std::to_string(out->vertex_size) + ", tess_prim=" + std::to_string(out->tess_prim) + ")";
      break;
    }
    if (!(out->vs = library(vbin)) || !(out->stage_in = library(sbin))) break;
    if (a->hs) {
      if (!(out->hs = library(gbin)) || !(out->ds = library(dbin))) break;
      if (gso2 && !(out->gs = library(gbin2))) break;
    } else {
      if (!(out->gs = library(gbin))) break;
    }
    out->stage_in_fn = out->stage_in.functionNames.firstObject;
    auto can_specialize = [](id<MTLLibrary> l, NSString *n, MTLFunctionConstantValues *cv) {
      if (!l || !n || ![l.functionNames containsObject:n]) return false;
      if (!cv) return [l newFunctionWithName:n] != nil;
      NSError *fe = nil;
      return [l newFunctionWithName:n constantValues:cv error:&fe] != nil;
    };
    const bool tess_flag = a->hs != 0;
    BOOL tess_b = tess_flag ? YES : NO;
    int32_t vsize_i = (int32_t)out->vertex_size;
    MTLFunctionConstantValues *oc_chk = [MTLFunctionConstantValues new];
    [oc_chk setConstantValue:&tess_b type:MTLDataTypeBool withName:@"tessellationEnabled"];
    ok = out->stage_in_fn != nil && can_specialize(out->stage_in, out->stage_in_fn, nil) &&
         can_specialize(out->vs, out->vs_fn, oc_chk);
    if (!ok) {
      error = out->stage_in_fn == nil ? "stage-in library has no function" : "VS object function failed specialization in MTLLibrary";
    } else if (a->hs) {
      MTLFunctionConstantValues *hc_chk = [MTLFunctionConstantValues new];
      [hc_chk setConstantValue:&vsize_i type:MTLDataTypeInt withName:@"vertex_shader_output_size_fc"];
      [hc_chk setConstantValue:&out->max_factor type:MTLDataTypeFloat withName:@"max_tessellation_factor_fc"];
      if (!can_specialize(out->hs, @"irconverter_hull_shader", hc_chk) ||
          !can_specialize(out->hs, @"irconverter_tessellator", hc_chk) ||
          !can_specialize(out->ds, @"irconverter_dxil_domain_shader", nil)) {
        ok = false;
        error = "HS/DS function failed specialization in MTLLibrary";
      } else if (a->gs || gso2) {
        MTLFunctionConstantValues *mc_chk = [MTLFunctionConstantValues new];
        BOOL so_b = NO;
        [mc_chk setConstantValue:&tess_b type:MTLDataTypeBool withName:@"tessellationEnabled"];
        [mc_chk setConstantValue:&so_b type:MTLDataTypeBool withName:@"streamOutEnabled"];
        [mc_chk setConstantValue:&vsize_i type:MTLDataTypeInt withName:@"vertex_shader_output_size_fc"];
        if (!can_specialize(out->gs, out->gs_fn, mc_chk)) {
          ok = false;
          error = "GS mesh function failed specialization in MTLLibrary";
        }
      } else if (!can_specialize(out->ds, out->gs_fn, nil)) {
        ok = false;
        error = "DS passthrough mesh function failed specialization in MTLLibrary";
      }
    } else {
      MTLFunctionConstantValues *mc_chk = [MTLFunctionConstantValues new];
      [mc_chk setConstantValue:&tess_b type:MTLDataTypeBool withName:@"tessellationEnabled"];
      [mc_chk setConstantValue:&vsize_i type:MTLDataTypeInt withName:@"vertex_shader_output_size_fc"];
      if (!can_specialize(out->gs, out->gs_fn, mc_chk)) {
        ok = false;
        error = "GS mesh function failed specialization in MTLLibrary";
      }
    }
  } while (false);
  if (vso) m.IRObjectDestroy(vso);
  if (gso) m.IRObjectDestroy(gso);
  if (dso) m.IRObjectDestroy(dso);
  if (gso2) m.IRObjectDestroy(gso2);
  m.IRShaderReflectionDestroy(vr);
  m.IRShaderReflectionDestroy(gr);
  m.IRShaderReflectionDestroy(dr);
  m.IRShaderReflectionDestroy(gr2);
  m.IRMetalLibBinaryDestroy(vbin);
  m.IRMetalLibBinaryDestroy(gbin);
  m.IRMetalLibBinaryDestroy(sbin);
  m.IRMetalLibBinaryDestroy(dbin);
  m.IRMetalLibBinaryDestroy(gbin2);
  return ok;
}

}

static MTLBlendFactor fallback_source1(MTLBlendFactor f) {
  static const bool src0 = getenv("D3D12MTL_DUAL_SRC1_MISSING") && !strcmp(getenv("D3D12MTL_DUAL_SRC1_MISSING"), "src0");
  switch (f) {
  case MTLBlendFactorSource1Color: return src0 ? MTLBlendFactorSourceColor : MTLBlendFactorOne;
  case MTLBlendFactorOneMinusSource1Color: return src0 ? MTLBlendFactorOneMinusSourceColor : MTLBlendFactorZero;
  case MTLBlendFactorSource1Alpha: return src0 ? MTLBlendFactorSourceAlpha : MTLBlendFactorOne;
  case MTLBlendFactorOneMinusSource1Alpha: return src0 ? MTLBlendFactorOneMinusSourceAlpha : MTLBlendFactorZero;
  default: return f;
  }
}
template <class Desc> static void fallback_source1_all(Desc *pd, NSUInteger first) {
  for (NSUInteger i = first; i < 8; i++) {
    MTL4RenderPipelineColorAttachmentDescriptor *ca = pd.colorAttachments[i];
    ca.sourceRGBBlendFactor = fallback_source1(ca.sourceRGBBlendFactor);
    ca.destinationRGBBlendFactor = fallback_source1(ca.destinationRGBBlendFactor);
    ca.sourceAlphaBlendFactor = fallback_source1(ca.sourceAlphaBlendFactor);
    ca.destinationAlphaBlendFactor = fallback_source1(ca.destinationAlphaBlendFactor);
  }
}
template <class Desc> static void dual_source_single_target(Desc *pd) {
  int targets = 0;
  for (NSUInteger i = 0; i < 8; i++) targets += pd.colorAttachments[i].pixelFormat != MTLPixelFormatInvalid;
  fallback_source1_all(pd, targets > 1 ? 0 : 1);
}

static bool uses_single_target_dual_source(const d3dmtl_graphics_pso_create *a) {
  auto is_src1 = [](uint32_t f) { return f >= 16 && f <= 19; };
  int targets = 0;
  for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++) targets += a->rt_format[i] != 0;
  if (targets != 1 || a->num_rts == 0 || !is_blendable_mtl_format(a->rt_format[0]) || !a->blend[0].enable) return false;
  const d3dmtl_blend_rt &b = a->blend[0];
  return is_src1(b.src) || is_src1(b.dst) || is_src1(b.src_alpha) || is_src1(b.dst_alpha);
}

NSUInteger metal_sample_count(id<MTLDevice> dev, uint32_t n) {
  NSUInteger c = n ? n : 1;
  while (c > 1 && ![dev supportsTextureSampleCount:c]) c >>= 1;
  return c;
}

static int input_component_type(const void *ptr, uint64_t size, const std::string &name) {
  const uint8_t *p = (const uint8_t *)ptr;
  if (!p || size < 32 || memcmp(p, "DXBC", 4)) return 0;
  uint32_t parts;
  memcpy(&parts, p + 28, 4);
  for (uint32_t i = 0; i < parts && 32 + 4ull * (i + 1) <= size; i++) {
    uint32_t off, psize;
    memcpy(&off, p + 32 + 4 * i, 4);
    if (off + 8ull > size) continue;
    const bool isg1 = !memcmp(p + off, "ISG1", 4);
    if (!isg1 && memcmp(p + off, "ISGN", 4)) continue;
    memcpy(&psize, p + off + 4, 4);
    const uint8_t *q = p + off + 8;
    if (off + 8ull + psize > size || psize < 8) return 0;
    uint32_t count, eoff;
    memcpy(&count, q, 4);
    memcpy(&eoff, q + 4, 4);
    const uint32_t esize = isg1 ? 32 : 24, base = isg1 ? 4 : 0;
    for (uint32_t k = 0; k < count && eoff + (k + 1ull) * esize <= psize; k++) {
      const uint8_t *el = q + eoff + k * esize + base;
      uint32_t noff, sidx, ctype;
      memcpy(&noff, el, 4);
      memcpy(&sidx, el + 4, 4);
      memcpy(&ctype, el + 12, 4);
      if (noff >= psize) continue;
      std::string sem((const char *)q + noff, strnlen((const char *)q + noff, psize - noff));
      sem += std::to_string(sidx);
      if (sem.size() == name.size() && !strncasecmp(sem.c_str(), name.c_str(), sem.size())) return (int)ctype;
    }
  }
  return 0;
}

static uint32_t pso_create_mesh(Device *d, RootSignature *rs, d3dmtl_graphics_pso_create *a) {
  std::string error;
  id<MTLLibrary> asLib = nil, msLib = nil, psLib = nil;
  NSString *asName = nil, *msName = nil, *psName = nil;
  uint32_t as_threads[3] = {0, 0, 0}, ms_threads[3] = {1, 1, 1};
  std::vector<std::pair<std::string, uint32_t>> as_info, ms_info;
  std::vector<uint8_t> as_mg, ms_mg;
  const void *as_code = (const void *)(uintptr_t)a->as;
  size_t as_sz = a->as_size;
  const void *ms_code = (const void *)(uintptr_t)a->ms;
  size_t ms_sz = a->ms_size;
  bool as_uses_mg = false, ms_uses_mg = false;
  RootSignature *mesh_rs = rs;
  RootSignature::MeshGridRootSig *mg_rs_info = nullptr;
  RootSignature::SidecarRootSig *cr_sc_rs = nullptr;
  const bool conf_sc_mesh = conformance_sidecar_enabled();
  const bool want_cr_mesh = conf_sc_mesh && (a->pad_strip_cut & D3DMTL_PSO_FLAG_CONSERVATIVE) != 0u && rs != nullptr;
  if (conf_sc_mesh && !want_cr_mesh && a->as) {
    int rep = 0;
    std::string mg_err;
    if (!dxil_patch_mesh_grid(as_code, as_sz, true, &as_mg, &as_uses_mg, &rep, mg_err)) {
      BERR("mesh grid AS patch: %s", mg_err.c_str());
    } else if (rep > 0) {
      as_code = as_mg.data();
      as_sz = as_mg.size();
    }
  }
  if (conf_sc_mesh && !want_cr_mesh) {
    int rep = 0;
    std::string mg_err;
    if (!dxil_patch_mesh_grid(ms_code, ms_sz, !a->as, &ms_mg, &ms_uses_mg, &rep, mg_err)) {
      BERR("mesh grid MS patch: %s", mg_err.c_str());
    } else if (rep > 0) {
      ms_code = ms_mg.data();
      ms_sz = ms_mg.size();
    }
  }
  std::vector<uint8_t> ms_cp, ps_cp;
  const void *ps_code = (const void *)(uintptr_t)a->ps;
  size_t ps_sz = a->ps_size;
  const bool ps_reads_clip = conf_sc_mesh && ps_code && dxil_uses_clip_distance(ps_code, ps_sz);
  const bool ms_has_cull = conf_sc_mesh && dxil_uses_cull_distance(ms_code, ms_sz);
  const bool ms_has_cull_prim = conf_sc_mesh && dxil_uses_cull_primitive(ms_code, ms_sz);
  const bool ms_has_clip = conf_sc_mesh && dxil_uses_clip_distance(ms_code, ms_sz);
  bool ms_did_cp = false;
  if (conf_sc_mesh && (ms_has_cull || ms_has_cull_prim || (ms_has_clip && ps_reads_clip))) {
    int rep = 0;
    std::string cp_err;
    if (dxil_ms_cull_and_clip(ms_code, ms_sz, ps_reads_clip, &ms_cp, &rep, cp_err) && rep > 0) {
      ms_code = ms_cp.data();
      ms_sz = ms_cp.size();
      ms_did_cp = true;
    } else if (!cp_err.empty()) {
      BERR("ms cull/clip: %s", cp_err.c_str());
    }
  }
  if (ms_did_cp && ps_code && ((ms_has_cull && dxil_uses_cull_distance(ps_code, ps_sz)) || (ms_has_clip && ps_reads_clip))) {
    int rep = 0;
    std::string cp_err;
    if (dxil_ps_cull_and_clip(ps_code, ps_sz, ms_has_cull, ms_has_clip && ps_reads_clip, -1, &ps_cp, &rep, cp_err) && rep > 0) {
      ps_code = ps_cp.data();
      ps_sz = ps_cp.size();
    }
  }
  std::vector<uint8_t> cr_ms_buf, cr_ps_buf;
  bool use_cr_mesh = false;
  if (want_cr_mesh) {
    ConservativeConfig ccfg;
    ccfg.ccw = (a->pad_strip_cut & D3DMTL_PSO_FLAG_CCW) != 0u;
    ccfg.depth_clip = (a->pad_strip_cut & D3DMTL_PSO_FLAG_DEPTH_CLIP) != 0u;
    ccfg.cull_mode = (a->pad_strip_cut & D3DMTL_PSO_FLAG_CULL_FRONT) ? 1u
                   : (a->pad_strip_cut & D3DMTL_PSO_FLAG_CULL_BACK)  ? 2u
                                                                     : 0u;
    if (ps_code && ps_sz) {
      dxil_ps_analyze_conservative(ps_code, ps_sz, &ccfg.need_inner, &ccfg.persp_row_mask, &ccfg.nopersp_row_mask);
    }
    int cr_denom = -1, cr_inner = -1;
    std::string cr_err;
    if (dxil_ms_rewrite_conservative(ms_code, ms_sz, ccfg, &cr_ms_buf, &cr_denom, &cr_inner, cr_err)) {
      bool ps_ok = true;
      const bool cr_want_dc = (a->depth_stencil.depth_enable != 0 && a->depth_stencil.depth_write != 0) &&
                              ps_code && ps_sz && !bytecode_mentions_depth_out(ps_code, ps_sz);
      if (ps_code && ps_sz && (cr_denom >= 0 || cr_inner >= 0 || cr_want_dc)) {
        const bool patched = dxil_ps_patch_conservative(ps_code, ps_sz, cr_denom, cr_inner, ccfg.depth_clip, cr_want_dc, &cr_ps_buf, cr_err);
        if (!patched && (cr_denom >= 0 || cr_inner >= 0)) ps_ok = false;
      }
      if (ps_ok && (cr_sc_rs = get_sidecar_rootsig(rs, false)) != nullptr) {
        ms_code = cr_ms_buf.data();
        ms_sz = cr_ms_buf.size();
        if (!cr_ps_buf.empty()) {
          ps_code = cr_ps_buf.data();
          ps_sz = cr_ps_buf.size();
        }
        mesh_rs = cr_sc_rs->rs.get();
        use_cr_mesh = true;
      } else if (!cr_err.empty()) {
        BERR("conservative mesh PS patch: %s", cr_err.c_str());
      }
    } else if (!cr_err.empty()) {
      BERR("conservative mesh MS rewrite: %s", cr_err.c_str());
    }
  }
  if (!use_cr_mesh && (as_uses_mg || ms_uses_mg) && rs) {
    mg_rs_info = get_mesh_grid_rootsig(rs);
    if (mg_rs_info) mesh_rs = mg_rs_info->rs.get();
  }
  if (a->as && !convert(d, mesh_rs, as_code, as_sz, IRShaderStageAmplification, &asLib, &asName, error,
                        as_threads, &as_info))
    return placeholder_pso(&a->pso, "amplification shader: " + error, "graphics (mesh)");
  if (!convert(d, mesh_rs, ms_code, ms_sz, IRShaderStageMesh, &msLib, &msName, error, ms_threads, &ms_info))
    return placeholder_pso(&a->pso, "mesh shader: " + error, "graphics (mesh)");
  bool mesh_writes_rt = false;
  for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++) mesh_writes_rt |= a->rt_write_mask[i] != 0;
  const d3dmtl_depth_stencil &mds = a->depth_stencil;
  const bool mesh_writes_none = !mesh_writes_rt && !(mds.depth_enable && mds.depth_write) && !(mds.stencil_enable && mds.stencil_write_mask);
  const bool mesh_allow_fbf = mesh_writes_none && !mds.depth_enable && !mds.stencil_enable && a->num_rts == 0 && rs != nullptr && a64_fbf();
  bool mesh_a64_hsr = false, mesh_a64_fbf = false;
  uint32_t mesh_fbf_space = 0, mesh_fbf_reg = 0, mesh_fbf_top = 0;
  int32_t mesh_fbf_idx = -1;
  const uint8_t mesh_int_rt = compute_int_rt_mask(a);
  uint8_t mesh_rt_kinds[8];
  compute_rt_out_kinds(a, mesh_rt_kinds);
  const uint32_t mesh_rt_sc = a->sample_count ? a->sample_count : 1u;
  const bool mesh_a2c_g = a->alpha_to_coverage != 0;
  const uint32_t mesh_msaa_flags = (conf_sc_mesh && (a->pad_strip_cut & D3DMTL_PSO_FLAG_DSV_D24) && mds.depth_enable) ? 8u : 0u;
  if (a->ps && !convert(d, mesh_rs, ps_code, ps_sz, IRShaderStageFragment, &psLib, &psName, error,
                        nullptr, nullptr, nullptr, mesh_writes_none, uses_single_target_dual_source(a), &mesh_a64_hsr,
                        mesh_allow_fbf, &mesh_a64_fbf, &mesh_fbf_space, &mesh_fbf_reg, mesh_int_rt, nullptr, a->sample_mask,
                        mesh_rt_sc, nullptr, mesh_rt_kinds, conf_sc_mesh && mesh_a2c_g,
                        IRInputTopologyUndefined, mesh_msaa_flags))
    return placeholder_pso(&a->pso, "pixel shader: " + error, "graphics (mesh)");
  if (mesh_a64_fbf) {
    if (!mesh_allow_fbf || !find_fbf_uav_bind(rs, mesh_fbf_space, mesh_fbf_reg, &mesh_fbf_top, &mesh_fbf_idx))
      return placeholder_pso(&a->pso, "64-bit atomic FBF: UAV binding not found in root signature", "graphics (mesh)");
  }
  auto info = [](const std::vector<std::pair<std::string, uint32_t>> &v, const char *k) -> uint32_t {
    for (auto &[n, x] : v) if (n == k) return x;
    return 0;
  };
  auto fn = [](id<MTLLibrary> lib, NSString *name) {
    MTL4LibraryFunctionDescriptor *f = [MTL4LibraryFunctionDescriptor new];
    f.library = lib;
    f.name = name;
    return f;
  };
  MTL4MeshRenderPipelineDescriptor *mpd = [MTL4MeshRenderPipelineDescriptor new];
  if (asLib) {
    mpd.objectFunctionDescriptor = fn(asLib, asName);
    mpd.requiredThreadsPerObjectThreadgroup = MTLSizeMake(as_threads[0], as_threads[1], as_threads[2]);
    const uint64_t as_n = (uint64_t)as_threads[0] * as_threads[1] * as_threads[2];
    if (as_n > 0 && (as_n % 32) == 0) mpd.objectThreadgroupSizeIsMultipleOfThreadExecutionWidth = YES;
    if (uint32_t payload = info(as_info, "#payload")) mpd.payloadMemoryLength = (payload + 15u) & ~15u;
  }
  mpd.meshFunctionDescriptor = fn(msLib, msName);
  mpd.requiredThreadsPerMeshThreadgroup = MTLSizeMake(ms_threads[0], ms_threads[1], ms_threads[2]);
  const uint64_t ms_n = (uint64_t)ms_threads[0] * ms_threads[1] * ms_threads[2];
  if (ms_n > 0 && (ms_n % 32) == 0) mpd.meshThreadgroupSizeIsMultipleOfThreadExecutionWidth = YES;
  const bool mesh_null_ps = !psLib;
  bool mesh_any_rt = false;
  for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++) mesh_any_rt |= (a->rt_format[i] != 0);
  const uint32_t mesh_sc = (uint32_t)metal_sample_count(d->mtl, a->sample_count);
  const uint32_t mesh_full_mask = mesh_sc >= 32u ? ~0u : ((1u << mesh_sc) - 1u);
  const uint32_t mesh_eff_mask = a->sample_mask & mesh_full_mask;
  if (mesh_null_ps && mesh_eff_mask != mesh_full_mask) {
    psLib = d3d12mtl::backend::get_sample_mask_ps_library(d, mesh_eff_mask);
    psName = @"d3d12mtl_sm_ps";
  } else if (mesh_null_ps && mesh_any_rt) {
    psLib = get_null_ps_library(d);
    psName = @"d3d12mtl_null_ps";
  }
  if (psLib) mpd.fragmentFunctionDescriptor = fn(psLib, psName);
  for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++) {
    auto *ca = mpd.colorAttachments[i];
    ca.pixelFormat = (MTLPixelFormat)a->rt_format[i];
    ca.writeMask = mesh_null_ps ? MTLColorWriteMaskNone : write_mask(a->rt_write_mask[i]);
    const d3dmtl_blend_rt &b = a->blend[i];
    if (!mesh_null_ps && b.enable && is_blendable_mtl_format(a->rt_format[i])) {
      ca.blendingState = MTL4BlendStateEnabled;
      ca.sourceRGBBlendFactor = blend_factor(b.src);
      ca.destinationRGBBlendFactor = blend_factor(b.dst);
      ca.rgbBlendOperation = blend_op(b.op);
      ca.sourceAlphaBlendFactor = blend_factor(b.src_alpha);
      ca.destinationAlphaBlendFactor = blend_factor(b.dst_alpha);
      ca.alphaBlendOperation = blend_op(b.op_alpha);
    }
  }
  if (mesh_a64_fbf) {
    mpd.colorAttachments[0].pixelFormat = MTLPixelFormatRG32Uint;
    mpd.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
    mpd.colorAttachments[0].blendingState = MTL4BlendStateDisabled;
  }
  if (can_enable_alpha_to_coverage(a)) mpd.alphaToCoverageState = MTL4AlphaToCoverageStateEnabled;
  mpd.rasterSampleCount = metal_sample_count(d->mtl, a->sample_count);
  const bool remap_inh = rt_remap_pso_on();
  if (remap_inh) mpd.colorAttachmentMappingState = MTL4LogicalToPhysicalColorAttachmentMappingStateInherited;
  dual_source_single_target(mpd);
  NSError *nserr = nil;
  MTL4CompilerTaskOptions *task_opts = pso_task_options(d);
  id<MTLRenderPipelineState> pso = compile_pso(d, &nserr, [&](id<MTL4Compiler> c, NSError **e) {
    return [c newRenderPipelineStateWithDescriptor:mpd compilerTaskOptions:task_opts error:e];
  });
  if (!pso) return placeholder_pso(&a->pso, std::string("mesh pipeline: ") + (nserr ? nserr.localizedDescription.UTF8String : "unknown error"), "graphics (mesh)");
  auto *P = new GraphicsPipeline;
  P->pso = pso;
  P->rt_remap_inherited = remap_inh;
  P->mesh = true;
  if (use_cr_mesh && cr_sc_rs) {
    P->conservative_raster = true;
    P->uses_sidecar = true;
    P->sc_layout = cr_sc_rs->layout;
  }
  P->storage_sample_count = (uint8_t)(a->view_pad[1] ? a->view_pad[1] : mesh_rt_sc);
  if (mg_rs_info) {
    P->mesh_grid_cb = true;
    P->mg_cb_offset = mg_rs_info->cb_offset;
    P->mg_static_offset = mg_rs_info->static_offset;
    P->mg_orig_size = mg_rs_info->orig_size;
    P->mg_top_size = mg_rs_info->total_size;
    P->mg_static_va = rs && rs->static_table ? rs->static_table.gpuAddress : 0;
  }
  P->mesh_threads = MTLSizeMake(ms_threads[0], ms_threads[1], ms_threads[2]);
  if (asLib) P->object_threads = MTLSizeMake(as_threads[0], as_threads[1], as_threads[2]);
  P->writes_uav = (a->as && dxil_declares_uav((const void *)(uintptr_t)a->as, a->as_size)) ||
                  (a->ms && dxil_declares_uav((const void *)(uintptr_t)a->ms, a->ms_size)) ||
                  (a->ps && dxil_declares_uav((const void *)(uintptr_t)a->ps, a->ps_size));
  P->samples = mpd.rasterSampleCount;
  finish_graphics(d, a, P, asLib ? [NSString stringWithFormat:@"%@+%@", asName, msName] : msName, psName);
  if (mesh_a64_fbf) {
    P->rt_mask |= 1u;
    P->a64_fbf = true;
    P->a64_fbf_top = mesh_fbf_top;
    P->a64_fbf_index = mesh_fbf_idx;
    static std::atomic<int> logged{0};
    if (logged++ < 20)
      BLOG("64-bit atomic FBF enabled on mesh PSO #%u (%s, u%u/s%u top=%u idx=%d)",
           P->id, P->name.c_str(), mesh_fbf_reg, mesh_fbf_space, mesh_fbf_top, mesh_fbf_idx);
  }
  if (mesh_a64_hsr && mesh_writes_none && !mds.depth_enable && !mds.stencil_enable) {
    P->a64_hsr = true;
    MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
    dsd.depthCompareFunction = MTLCompareFunctionGreaterEqual;
    dsd.depthWriteEnabled = YES;
    P->depth_stencil = [d->mtl newDepthStencilStateWithDescriptor:dsd];
    static std::atomic<int> logged{0};
    if (logged++ < 120) BLOG("64-bit atomic HSR enabled on mesh PSO #%u (%s)", P->id, P->name.c_str());
  }
  BLOG("mesh PSO #%u %s: mesh numthreads %u,%u,%u (%u vertices, %u primitives, topology %u), amplification %u,%u,%u payload %u B",
       P->id, P->name.c_str(), ms_threads[0], ms_threads[1], ms_threads[2], info(ms_info, "#vertices"), info(ms_info, "#primitives"),
       info(ms_info, "#topology"), as_threads[0], as_threads[1], as_threads[2], info(as_info, "#payload"));
  return D3DMTL_OK;
}

static thread_local uint32_t g_tess_ref_list_vpp = 0;

uint32_t pso_create_graphics_now(d3dmtl_graphics_pso_create *a) {
  Msc &m = msc();
  if (!m.ok) { set_error(a->error, sizeof(a->error), m.error); return D3DMTL_E_FAIL; }
  Device *d = dev(a->device);
  auto *rs = reinterpret_cast<RootSignature *>((uintptr_t)a->rootsig);
  std::string error;
  if (a->skipped_stages & (D3DMTL_STAGE_HS | D3DMTL_STAGE_DS))
    return placeholder_pso(&a->pso, "tessellation not emulated (off, or with a geometry shader)", "graphics");
  if (a->view_instance_count > 0 && a->view_instance_count <= 4) {
    const uint8_t nviews = a->view_instance_count;
    const int feeder = a->ms ? 6 : a->gs ? 2 : a->ds ? 4 : 0;
    Pipeline *variants[4] = {};
    bool writes_vpi = false, writes_rtai = false;
    for (uint8_t v = 0; v < nviews; v++) {
      d3dmtl_graphics_pso_create sub = *a;
      sub.view_instance_count = 0;
      sub.pso = 0;
      std::vector<uint8_t> conv[7], patched[7];
      auto patch_stage = [&](int idx, uint64_t &ptr, uint64_t &sz) -> bool {
        if (!ptr || !sz) return true;
        const void *src = (const void *)(uintptr_t)ptr;
        size_t slen = (size_t)sz;
        if (is_dxbc_sm5(src, slen)) {
          if (!dxbc_to_dxil(src, slen, &conv[idx], error)) return false;
          src = conv[idx].data();
          slen = conv[idx].size();
        }
        bool mod = false, wv = false, wr = false;
        std::string perr;
        if (!dxil_patch_view_instancing(src, slen, v, a->view_vp[v], a->view_rt[v], idx == feeder, &patched[idx],
                                        &mod, &wv, &wr, perr)) {
          error = "view instancing patch: " + perr;
          return false;
        }
        if (idx == feeder) {
          writes_vpi |= wv;
          writes_rtai |= wr;
        }
        if (mod) {
          ptr = (uint64_t)(uintptr_t)patched[idx].data();
          sz = patched[idx].size();
        } else if (!conv[idx].empty()) {
          ptr = (uint64_t)(uintptr_t)conv[idx].data();
          sz = conv[idx].size();
        }
        return true;
      };
      bool pok = patch_stage(0, sub.vs, sub.vs_size) && patch_stage(1, sub.ps, sub.ps_size) &&
                 patch_stage(2, sub.gs, sub.gs_size) && patch_stage(3, sub.hs, sub.hs_size) &&
                 patch_stage(4, sub.ds, sub.ds_size) && patch_stage(5, sub.as, sub.as_size) &&
                 patch_stage(6, sub.ms, sub.ms_size);
      if (!pok) {
        for (uint8_t k = 0; k < v; k++) delete variants[k];
        set_error(a->error, sizeof(a->error), error);
        return D3DMTL_E_FAIL;
      }
      uint32_t rv = pso_create_graphics_now(&sub);
      if (rv != D3DMTL_OK) {
        for (uint8_t k = 0; k < v; k++) delete variants[k];
        memcpy(a->error, sub.error, sizeof(a->error));
        return rv;
      }
      variants[v] = reinterpret_cast<Pipeline *>((uintptr_t)sub.pso);
    }
    Pipeline *P = variants[0];
    P->vi_count = nviews;
    P->vi_masking = (a->view_instance_flags & 1u) != 0;
    P->vi_writes_vpi = writes_vpi;
    P->vi_writes_rtai = writes_rtai;
    memcpy(P->vi_vp, a->view_vp, 4);
    memcpy(P->vi_rt, a->view_rt, 4);
    for (uint8_t v = 0; v < nviews; v++) P->vi_variants[v] = variants[v];
    a->pso = (d3dmtl_handle)(uintptr_t)P;
    return D3DMTL_OK;
  }
  const bool gfx_tbo_snap = d->uses_tbo_offset.load(std::memory_order_acquire);
  struct TboOvGuard {
    int prev;
    explicit TboOvGuard(bool v) : prev(g_tbo_override) { g_tbo_override = v ? 1 : 0; }
    ~TboOvGuard() { g_tbo_override = prev; }
  } gfx_tbo_guard(gfx_tbo_snap);
  if (a->ms) return pso_create_mesh(d, rs, a);
  {
    uint8_t lo_mask = 0, hi_mask = 0;
    if (compute_rt_split_masks(d->apple_family, a, &lo_mask, &hi_mask)) {
      d3dmtl_graphics_pso_create a_lo = *a, a_hi = *a;
      for (uint32_t i = 0; i < D3DMTL_MAX_RTS; i++) {
        if (!(lo_mask & (1u << i))) {
          a_lo.rt_format[i] = 0;
          a_lo.rt_write_mask[i] = 0;
          memset(&a_lo.blend[i], 0, sizeof(a_lo.blend[i]));
        }
        if (!(hi_mask & (1u << i))) {
          a_hi.rt_format[i] = 0;
          a_hi.rt_write_mask[i] = 0;
          memset(&a_hi.blend[i], 0, sizeof(a_hi.blend[i]));
        }
      }
      uint32_t r_lo = pso_create_graphics_now(&a_lo);
      if (r_lo != D3DMTL_OK) { memcpy(a->error, a_lo.error, sizeof(a->error)); return r_lo; }
      uint32_t r_hi = pso_create_graphics_now(&a_hi);
      if (r_hi != D3DMTL_OK) {
        delete reinterpret_cast<Pipeline *>((uintptr_t)a_lo.pso);
        memcpy(a->error, a_hi.error, sizeof(a->error));
        return r_hi;
      }
      auto *p_lo = reinterpret_cast<Pipeline *>((uintptr_t)a_lo.pso);
      auto *p_hi = reinterpret_cast<Pipeline *>((uintptr_t)a_hi.pso);
      p_lo->split_rt_hi = p_hi;
      a->pso = a_lo.pso;
      memcpy(a->error, a_lo.error, sizeof(a->error));
      return D3DMTL_OK;
    }
  }
  const bool conf_sc = conformance_sidecar_enabled();
  if (conf_sc && a->hs && a->hs_size && a->ds && a->ds_size && a->vs && a->vs_size && rs &&
      (a->num_elements == 0 || a->num_so_entries > 0) &&
      (!getenv("D3D12MTL_TESS_REF") || atoi(getenv("D3D12MTL_TESS_REF")) != 0)) {
    const void *vs_p = (const void *)(uintptr_t)a->vs;
    size_t vs_n = a->vs_size;
    const void *hs_p = (const void *)(uintptr_t)a->hs;
    size_t hs_n = a->hs_size;
    const void *ds_p = (const void *)(uintptr_t)a->ds;
    size_t ds_n = a->ds_size;
    const void *gs_p = (const void *)(uintptr_t)a->gs;
    size_t gs_n = a->gs_size;
    const void *ps_p = (const void *)(uintptr_t)a->ps;
    size_t ps_n = a->ps_size;
    std::vector<uint8_t> vs_d, hs_d, ds_d, gs_d, ps_d;
    std::string cerr;
    bool conv_ok = true;
    if (is_dxbc_sm5(vs_p, vs_n)) { conv_ok &= dxbc_to_dxil(vs_p, vs_n, &vs_d, cerr); vs_p = vs_d.data(); vs_n = vs_d.size(); }
    if (conv_ok && is_dxbc_sm5(hs_p, hs_n)) { conv_ok &= dxbc_to_dxil(hs_p, hs_n, &hs_d, cerr); hs_p = hs_d.data(); hs_n = hs_d.size(); }
    if (conv_ok && is_dxbc_sm5(ds_p, ds_n)) { conv_ok &= dxbc_to_dxil(ds_p, ds_n, &ds_d, cerr); ds_p = ds_d.data(); ds_n = ds_d.size(); }
    if (conv_ok && gs_p && gs_n && is_dxbc_sm5(gs_p, gs_n)) { conv_ok &= dxbc_to_dxil(gs_p, gs_n, &gs_d, cerr); gs_p = gs_d.data(); gs_n = gs_d.size(); }
    if (conv_ok && ps_p && ps_n && is_dxbc_sm5(ps_p, ps_n)) { conv_ok &= dxbc_to_dxil(ps_p, ps_n, &ps_d, cerr); ps_p = ps_d.data(); ps_n = ps_d.size(); }
    const bool ps_pid = !a->gs && ps_p && ps_n && bytecode_mentions_prim_id(ps_p, ps_n);
    TessRefLowered lowered;
    std::string tr_err;
    if (conv_ok && dxil_tess_lower_pipeline(vs_p, vs_n, hs_p, hs_n, ds_p, ds_n, gs_p, gs_n, ps_pid, &lowered, tr_err)) {
      auto *vs_rs = get_tess_rootsig(rs, 0u);
      auto *hs_rs = get_tess_rootsig(rs, 1u);
      auto *ds_rs = get_tess_rootsig(rs, 2u);
      auto build_cs = [&](RootSignature *crs, const std::vector<uint8_t> &dxil) -> id<MTLComputePipelineState> {
        const uint64_t rtag = (uint64_t)(uintptr_t)crs;
        if (id<MTLComputePipelineState> hit = tess_ref_cs_cache_get(d, rtag, dxil.data(), dxil.size())) return hit;
        id<MTLLibrary> clib = nil;
        NSString *cname = nil;
        uint32_t cth[3] = {1, 1, 1};
        std::string ce;
        if (!convert(d, crs, dxil.data(), dxil.size(), IRShaderStageCompute, &clib, &cname, ce, cth)) {
          BERR("tess_ref CS convert failed: %s", ce.c_str());
          return nil;
        }
        MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
        fd.library = clib;
        fd.name = cname;
        MTL4ComputePipelineDescriptor *cpd = [MTL4ComputePipelineDescriptor new];
        cpd.computeFunctionDescriptor = fd;
        cpd.requiredThreadsPerThreadgroup = MTLSizeMake(cth[0], cth[1], cth[2]);
        if (((uint64_t)cth[0] * cth[1] * cth[2]) % 32 == 0)
          cpd.threadGroupSizeIsMultipleOfThreadExecutionWidth = YES;
        apply_compute_hints(cpd);
        NSError *ne = nil;
        MTL4CompilerTaskOptions *topts = pso_task_options(d);
        id<MTLComputePipelineState> cpso = compile_pso(d, &ne, [&](id<MTL4Compiler> c, NSError **e) {
          return [c newComputePipelineStateWithDescriptor:cpd compilerTaskOptions:topts error:e];
        });
        if (!cpso) BERR("tess_ref CS PSO failed: %s", ne ? ne.localizedDescription.UTF8String : "unknown");
        else tess_ref_cs_cache_put(d, rtag, dxil.data(), dxil.size(), cpso);
        return cpso;
      };
      if (vs_rs && hs_rs && ds_rs) {
        auto tr_st = std::make_shared<TessRefState>();
        tr_st->plan = lowered.plan;
        tr_st->cs_layout = vs_rs->layout;
        tr_st->ds_layout = ds_rs->layout;
        const bool prev_tr_nb = g_tess_ref_no_bounds;
        g_tess_ref_no_bounds = (ds_rs->layout.orig_size == 0u);
        tr_st->vs_pso = build_cs(vs_rs->rs.get(), lowered.vs_cs);
        if (!lowered.plan.pass_through_hs) tr_st->hs_cp_pso = build_cs(hs_rs->rs.get(), lowered.hs_cp_cs);
        tr_st->hs_pc_pso = build_cs(hs_rs->rs.get(), lowered.hs_pc_cs);
        if (tr_st->vs_pso && (lowered.plan.pass_through_hs || tr_st->hs_cp_pso) && tr_st->hs_pc_pso) {
          d3dmtl_graphics_pso_create mod_a = *a;
          mod_a.pso = 0;
          mod_a.rootsig = (d3dmtl_handle)(uintptr_t)ds_rs->rs.get();
          mod_a.hs = 0;
          mod_a.hs_size = 0;
          mod_a.ds = 0;
          mod_a.ds_size = 0;
          mod_a.vs = (uint64_t)(uintptr_t)lowered.ds_vs.data();
          mod_a.vs_size = lowered.ds_vs.size();
          mod_a.num_elements = 0;
          mod_a.elements = 0;
          mod_a.topology_class = (lowered.plan.output_prim == 1u) ? 1u : (lowered.plan.output_prim == 2u) ? 2u : 3u;
          if (lowered.gs_was_patched) {
            mod_a.gs = (uint64_t)(uintptr_t)lowered.gs_patched.data();
            mod_a.gs_size = lowered.gs_patched.size();
          } else if (gs_p && gs_n && !gs_d.empty()) {
            mod_a.gs = (uint64_t)(uintptr_t)gs_d.data();
            mod_a.gs_size = gs_d.size();
          }
          std::vector<uint8_t> ps_pid_buf, fused_pt_vs, fused_pt_ps;
          bool fused_pt = false;
          if (lowered.plan.output_prim == 1u && mod_a.gs && mod_a.gs_size && !a->num_so_entries) {
            uint32_t finst = 1u;
            int fprow = -1, fpcol = 0;
            std::string ferr;
            if (dxil_fuse_vs_point_gs(lowered.ds_vs.data(), lowered.ds_vs.size(),
                                      (const void *)(uintptr_t)mod_a.gs, mod_a.gs_size,
                                      &fused_pt_vs, &finst, &fprow, &fpcol, ferr) && !fused_pt_vs.empty()) {
              fused_pt = true;
              tr_st->plan.gs_instance_count = finst;
              mod_a.vs = (uint64_t)(uintptr_t)fused_pt_vs.data();
              mod_a.vs_size = fused_pt_vs.size();
              mod_a.gs = 0;
              mod_a.gs_size = 0;
              if (fprow >= 0 && ps_p && ps_n && bytecode_mentions_prim_id(ps_p, ps_n)) {
                std::string pferr;
                if (dxil_patch_ps_read_gs_prim_id_attr(ps_p, ps_n, fprow, fpcol, &fused_pt_ps, pferr) && !fused_pt_ps.empty()) {
                  mod_a.ps = (uint64_t)(uintptr_t)fused_pt_ps.data();
                  mod_a.ps_size = fused_pt_ps.size();
                } else if (!ps_d.empty()) {
                  mod_a.ps = (uint64_t)(uintptr_t)ps_d.data();
                  mod_a.ps_size = ps_d.size();
                }
              } else if (ps_p && ps_n && !ps_d.empty()) {
                mod_a.ps = (uint64_t)(uintptr_t)ps_d.data();
                mod_a.ps_size = ps_d.size();
              }
            } else if (!ferr.empty()) {
              BLOG("point GS fuse skipped: %s", ferr.c_str());
            }
          }
          if (!fused_pt) {
            if (!a->gs && lowered.plan.pid_row >= 0 && ps_p && ps_n) {
              int prep = 0;
              std::string perr;
              if (dxil_ps_cull_and_clip(ps_p, ps_n, false, false, lowered.plan.pid_row, &ps_pid_buf, &prep, perr) && prep > 0) {
                mod_a.ps = (uint64_t)(uintptr_t)ps_pid_buf.data();
                mod_a.ps_size = ps_pid_buf.size();
              }
            } else if (ps_p && ps_n && !ps_d.empty()) {
              mod_a.ps = (uint64_t)(uintptr_t)ps_d.data();
              mod_a.ps_size = ps_d.size();
            }
          }
          const uint32_t prev_vpp = g_tess_ref_list_vpp;
          g_tess_ref_list_vpp = lowered.plan.corners_per_prim;
          uint32_t tr_rv = pso_create_graphics_now(&mod_a);
          g_tess_ref_list_vpp = prev_vpp;
          g_tess_ref_no_bounds = prev_tr_nb;
          if (tr_rv == D3DMTL_OK && mod_a.pso) {
            auto *P = reinterpret_cast<Pipeline *>((uintptr_t)mod_a.pso);
            P->tess_ref = tr_st;
            a->pso = mod_a.pso;
            memcpy(a->error, mod_a.error, sizeof(a->error));
            return D3DMTL_OK;
          }
        }
        g_tess_ref_no_bounds = prev_tr_nb;
      }
    } else if (!tr_err.empty()) {
      BLOG("tess_ref skipped: %s", tr_err.c_str());
    }
  }
  if (!a->gs && !a->hs && !a->ds && a->num_so_entries && a->so_entries && a->vs && a->vs_size && rs &&
      a->ps && a->so_rasterized_stream != 0xffffffffu && a->topology_class >= 1u && a->topology_class <= 3u &&
      dxil_uses_cull_distance((const void *)(uintptr_t)a->vs, a->vs_size)) {
    d3dmtl_graphics_pso_create a_so = *a, a_rast = *a;
    a_so.ps = 0;
    a_so.ps_size = 0;
    a_so.so_rasterized_stream = 0xffffffffu;
    a_rast.num_so_entries = 0;
    a_rast.so_entries = 0;
    uint32_t r_so = pso_create_graphics_now(&a_so);
    if (r_so == D3DMTL_OK) {
      uint32_t r_rast = pso_create_graphics_now(&a_rast);
      if (r_rast == D3DMTL_OK) {
        auto *p_rast = reinterpret_cast<Pipeline *>((uintptr_t)a_rast.pso);
        p_rast->so_cull_companion = reinterpret_cast<Pipeline *>((uintptr_t)a_so.pso);
        a->pso = a_rast.pso;
        memcpy(a->error, a_rast.error, sizeof(a->error));
        return D3DMTL_OK;
      }
      delete reinterpret_cast<Pipeline *>((uintptr_t)a_so.pso);
    }
  }

  id<MTLLibrary> vsLib = nil, psLib = nil;
  NSString *vsName = nil, *psName = nil;
  std::vector<std::pair<std::string, uint32_t>> inputs;
  GsCompiled gsc;
  const void *use_vs = (const void *)(uintptr_t)a->vs;
  uint64_t use_vs_size = a->vs_size;
  std::vector<uint8_t> vrs_vs_buf, vrs_gs_buf;
  int vrs_prim_row = -1, vrs_prim_col = -1;
  const bool gs_has_sr = conf_sc && a->gs && a->gs_size && dxil_has_shading_rate_sig((const void *)(uintptr_t)a->gs, a->gs_size);
  const bool vs_has_sr = conf_sc && a->vs && a->vs_size && dxil_has_shading_rate_sig((const void *)(uintptr_t)a->vs, a->vs_size);
  if (vs_has_sr) {
    std::string sr_err;
    int vr = -1, vc = -1;
    if (dxil_rewrite_stage_shading_rate(use_vs, use_vs_size, &vrs_vs_buf, &vr, &vc, sr_err) && !vrs_vs_buf.empty()) {
      use_vs = vrs_vs_buf.data();
      use_vs_size = vrs_vs_buf.size();
      if (!a->gs) { vrs_prim_row = vr; vrs_prim_col = vc; }
    }
  }
  if (gs_has_sr) {
    std::string sr_err;
    int gr = -1, gc = -1;
    if (dxil_rewrite_stage_shading_rate((const void *)(uintptr_t)a->gs, a->gs_size, &vrs_gs_buf, &gr, &gc, sr_err) && !vrs_gs_buf.empty()) {
      vrs_prim_row = gr;
      vrs_prim_col = gc;
    }
  }
  std::vector<uint8_t> collapsed_vs_buf;
  bool collapsed_gs = false;
  RootSignature *vs_rs = rs;
  uint32_t collapsed_inst_mult = 1;
  const bool want_cr_gfx = conf_sc && (a->pad_strip_cut & D3DMTL_PSO_FLAG_CONSERVATIVE) != 0u &&
                           !a->ms && !a->num_so_entries && rs != nullptr &&
                           (a->topology_class == MTLPrimitiveTopologyClassTriangle || a->hs != 0 || a->gs != 0);
  const bool rl_want_line = (a->topology_class == MTLPrimitiveTopologyClassLine);
  const bool rl_want_wire = (a->topology_class == MTLPrimitiveTopologyClassTriangle &&
                             (a->pad_strip_cut & D3DMTL_PSO_FLAG_WIREFRAME) != 0u);
  const bool rl_is_quad = (a->pad_strip_cut & D3DMTL_PSO_FLAG_MULTISAMPLE) != 0u;
  const bool rl_cand = !want_cr_gfx && (rl_want_line || rl_want_wire) && !a->hs && !a->ds && !a->ms && !a->num_so_entries &&
                       a->ps != 0 && a->ps_size != 0 && rs != nullptr &&
                       (rl_is_quad || (a->depth_stencil.depth_enable == 0 && a->depth_stencil.stencil_enable == 0));
  if (!want_cr_gfx && a->gs && !a->hs && !a->ds && !a->num_so_entries && a->vs && a->vs_size && a->gs_size && !gs_has_sr && !vs_has_sr &&
      (a->topology_class == MTLPrimitiveTopologyClassTriangle || rl_want_line) && gs_passthrough_collapse_enabled() &&
      (rl_cand || !dxil_uses_cull_distance((const void *)(uintptr_t)a->gs, a->gs_size))) {
    const void *vs_p = (const void *)(uintptr_t)a->vs;
    size_t vs_n = a->vs_size;
    const void *gs_p = (const void *)(uintptr_t)a->gs;
    size_t gs_n = a->gs_size;
    std::vector<uint8_t> vs_dxil, gs_dxil;
    std::string conv_err;
    bool conv_ok = true;
    if (is_dxbc_sm5(vs_p, vs_n)) {
      conv_ok = dxbc_to_dxil(vs_p, vs_n, &vs_dxil, conv_err);
      if (conv_ok) { vs_p = vs_dxil.data(); vs_n = vs_dxil.size(); }
    }
    if (conv_ok && is_dxbc_sm5(gs_p, gs_n)) {
      conv_ok = dxbc_to_dxil(gs_p, gs_n, &gs_dxil, conv_err);
      if (conv_ok) { gs_p = gs_dxil.data(); gs_n = gs_dxil.size(); }
    }
    if (conv_ok) {
      CC_SHA256_CTX sc;
      CC_SHA256_Init(&sc);
      uint64_t lens[2] = {(uint64_t)vs_n, (uint64_t)gs_n};
      CC_SHA256_Update(&sc, lens, sizeof(lens));
      CC_SHA256_Update(&sc, vs_p, (CC_LONG)vs_n);
      CC_SHA256_Update(&sc, gs_p, (CC_LONG)gs_n);
      unsigned char md[CC_SHA256_DIGEST_LENGTH];
      CC_SHA256_Final(md, &sc);
      std::string key((const char *)md, sizeof(md));
      struct GsCollapseEntry { bool ok = false; std::vector<uint8_t> vs; };
      static constexpr size_t kMaxGsCollapseCache = 2048;
      static std::mutex lock;
      static std::unordered_map<std::string, GsCollapseEntry> cache;
      static std::deque<std::string> cache_fifo;
      bool found = false;
      {
        std::lock_guard<std::mutex> g(lock);
        auto it = cache.find(key);
        if (it != cache.end()) {
          found = true;
          if (it->second.ok) { collapsed_vs_buf = it->second.vs; collapsed_gs = true; }
        }
      }
      if (!found) {
        std::vector<uint8_t> out_vs;
        std::string why;
        bool ok = dxil_collapse_passthrough_gs(vs_p, vs_n, gs_p, gs_n, &out_vs, why);
        if (!ok && !why.empty()) BERR("GS passthrough collapse failed: %s", why.c_str());
        {
          std::lock_guard<std::mutex> g(lock);
          auto [it, inserted] = cache.emplace(key, GsCollapseEntry{ok, ok ? out_vs : std::vector<uint8_t>{}});
          if (inserted) {
            cache_fifo.push_back(key);
            while (cache.size() > kMaxGsCollapseCache && !cache_fifo.empty()) {
              cache.erase(cache_fifo.front());
              cache_fifo.pop_front();
            }
            if (ok) BLOG("GS passthrough collapsed into VS (%zu -> %zu B)", vs_n, out_vs.size());
          }
        }
        if (ok) { collapsed_vs_buf = std::move(out_vs); collapsed_gs = true; }
      }
      if (!collapsed_gs && rs && gs_cubemap_collapse_enabled()) {

        struct CmPeek { bool ok = false; uint32_t cb_reg = 0, cb_space = 0, faces = 0; };
        static constexpr size_t kMaxCmPeekCache = 2048;
        static std::mutex peek_lock;
        static std::unordered_map<std::string, CmPeek> peek_cache;
        static std::deque<std::string> peek_fifo;
        CC_SHA256_CTX gsc_ctx;
        CC_SHA256_Init(&gsc_ctx);
        CC_SHA256_Update(&gsc_ctx, gs_p, (CC_LONG)gs_n);
        unsigned char gmd[CC_SHA256_DIGEST_LENGTH];
        CC_SHA256_Final(gmd, &gsc_ctx);
        std::string gkey((const char *)gmd, sizeof(gmd));
        CmPeek pk;
        bool pk_found = false;
        {
          std::lock_guard<std::mutex> g(peek_lock);
          if (auto it = peek_cache.find(gkey); it != peek_cache.end()) { pk = it->second; pk_found = true; }
        }
        if (!pk_found) {
          pk.ok = dxil_peek_cubemap_gs_cb(gs_p, gs_n, &pk.cb_reg, &pk.cb_space, &pk.faces);
          std::lock_guard<std::mutex> g(peek_lock);
          auto [it, inserted] = peek_cache.emplace(gkey, pk);
          if (inserted) {
            peek_fifo.push_back(gkey);
            while (peek_cache.size() > kMaxCmPeekCache && !peek_fifo.empty()) {
              peek_cache.erase(peek_fifo.front());
              peek_fifo.pop_front();
            }
          }
        }
        if (pk.ok) {
          uint32_t alt_space = 0;
          if (RootSignature *alt_rs = get_gs_cb_vs_rootsig(rs, pk.cb_reg, pk.cb_space, &alt_space)) {
            std::string cm_key = key + "|" + std::to_string(alt_space);
            struct CmEntry { bool ok = false; uint32_t mult = 1; std::vector<uint8_t> vs; };
            static std::mutex cm_lock;
            static std::unordered_map<std::string, CmEntry> cm_cache;
            bool cm_found = false;
            {
              std::lock_guard<std::mutex> g(cm_lock);
              if (auto it = cm_cache.find(cm_key); it != cm_cache.end()) {
                cm_found = true;
                if (it->second.ok) {
                  collapsed_vs_buf = it->second.vs;
                  collapsed_gs = true;
                  vs_rs = alt_rs;
                  collapsed_inst_mult = it->second.mult;
                }
              }
            }
            if (!cm_found) {
              std::vector<uint8_t> out_vs;
              uint32_t mult = 1;
              std::string why;
              bool ok = dxil_collapse_cubemap_gs(vs_p, vs_n, gs_p, gs_n, alt_space, &out_vs, &mult, why);
              {
                std::lock_guard<std::mutex> g(cm_lock);
                auto [it, inserted] = cm_cache.emplace(cm_key, CmEntry{ok, ok ? mult : 1u, ok ? out_vs : std::vector<uint8_t>{}});
                static std::atomic<int> cm_logged{0};
                if (inserted && ok && cm_logged.fetch_add(1) < 20)
                  BLOG("GS cubemap collapsed into %ux instanced VS (%zu -> %zu B, space %u)", mult, vs_n, out_vs.size(), alt_space);
              }
              if (ok) {
                collapsed_vs_buf = std::move(out_vs);
                collapsed_gs = true;
                vs_rs = alt_rs;
                collapsed_inst_mult = mult;
              }
            }
          }
        }
      }
      if (collapsed_gs) {
        use_vs = collapsed_vs_buf.data();
        use_vs_size = collapsed_vs_buf.size();
      }
    }
  }
  bool use_gs_emu = (a->gs && !collapsed_gs) || a->hs;
  std::vector<VtxNormSpec> vtx_norm_specs;
  std::vector<uint8_t> vtx_norm_vs_dxil, vtx_norm_vs_buf;
  bool vtx_norm_applied = false;
  if (!collapsed_gs && !use_gs_emu && a->num_elements && a->elements && use_vs && use_vs_size) {
    auto *els = reinterpret_cast<const d3dmtl_input_element *>((uintptr_t)a->elements);
    for (uint32_t k = 0; k < a->num_elements; k++) {
      if (!conf_sc && els[k].dxgi_format != 25u && els[k].dxgi_format != 88u) continue;
      uint8_t nk = 0, nc = 0;
      bool bgra = false;
      (void)vtx_norm_unorm_mtl_format(els[k].vertex_format, els[k].dxgi_format, &nk, &nc, &bgra);
      if (nk) {
        vtx_norm_specs.push_back({els[k].semantic, els[k].semantic_index, nk, nc, bgra});
      }
    }
    if (!vtx_norm_specs.empty()) {
      const void *vp = use_vs;
      size_t vn = use_vs_size;
      std::string vn_err;
      bool ok = true;
      if (is_dxbc_sm5(vp, vn)) {
        ok = dxbc_to_dxil(vp, vn, &vtx_norm_vs_dxil, vn_err);
        if (ok) { vp = vtx_norm_vs_dxil.data(); vn = vtx_norm_vs_dxil.size(); }
      }
      int vn_rep = 0;
      if (ok && dxil_emulate_vtx_norm(vp, vn, vtx_norm_specs, &vtx_norm_vs_buf, &vn_rep, vn_err) && vn_rep > 0) {
        use_vs = vtx_norm_vs_buf.data();
        use_vs_size = vtx_norm_vs_buf.size();
        vtx_norm_applied = true;
      }
    }
  }
  bool use_stream_out = false;
  bool so_no_raster = false;
  bool use_so_gs_two_pass = false;
  uint32_t so_max_verts = 1;
  RootSignature::SoRootSig *so_rs_info = nullptr;
  uint32_t so_resolved_strides[D3DMTL_MAX_SO_SLOTS] = {};
  std::vector<uint8_t> so_vs_buf, so_gs_buf, so_gs_vs_buf;
  SoGsPlan so_gs_plan;
  RootSignature *gs_rs = rs;

  if (use_gs_emu && !a->hs && !a->ms && a->gs && a->num_so_entries && a->so_entries && a->vs && a->vs_size && rs) {
    const void *vs_p = use_vs;
    size_t vs_n = use_vs_size;
    const void *gs_p = (const void *)(uintptr_t)a->gs;
    size_t gs_n = a->gs_size;
    std::vector<uint8_t> vs_dxil, gs_dxil;
    std::string so_err;
    bool conv_ok = true;
    if (is_dxbc_sm5(vs_p, vs_n)) {
      conv_ok = dxbc_to_dxil(vs_p, vs_n, &vs_dxil, so_err);
      if (conv_ok) { vs_p = vs_dxil.data(); vs_n = vs_dxil.size(); }
    }
    if (conv_ok && is_dxbc_sm5(gs_p, gs_n)) {
      conv_ok = dxbc_to_dxil(gs_p, gs_n, &gs_dxil, so_err);
      if (conv_ok) { gs_p = gs_dxil.data(); gs_n = gs_dxil.size(); }
    }
    if (conv_ok && dxil_is_passthrough_point_gs(vs_p, vs_n, gs_p, gs_n)) {
      BLOG("stream output: collapsed passthrough point GS into VS SO (%u entries)", a->num_so_entries);
      use_gs_emu = false;
    } else if (conv_ok) {
      auto *so_entries = reinterpret_cast<const d3dmtl_so_entry *>((uintptr_t)a->so_entries);
      so_no_raster = !a->ps || a->so_rasterized_stream == 0xffffffffu;
      const uint32_t eff_rast = so_no_raster ? 0xffffffffu : a->so_rasterized_stream;
      int vs_iid_row = 0;
      if (dxil_vs_forward_instance_id(vs_p, vs_n, &so_gs_vs_buf, &vs_iid_row, so_err, g_tess_ref_list_vpp != 0) &&
          dxil_so_gs_rewrite(gs_p, gs_n, so_entries, a->num_so_entries, a->so_strides, eff_rast,
                             vs_iid_row, &so_gs_plan, &so_gs_buf, so_err, g_tess_ref_list_vpp)) {
        if ((so_rs_info = get_so_rootsig(rs)) != nullptr) {
          gs_rs = so_rs_info->rs.get();
          use_stream_out = true;
          use_so_gs_two_pass = true;
          so_max_verts = so_gs_plan.max_verts;
          memcpy(so_resolved_strides, so_gs_plan.slot_strides, sizeof(so_resolved_strides));
        }
      } else {
        BERR("stream output GS rewrite failed: %s", so_err.c_str());
      }
    } else {
      BERR("stream output GS DXBC->DXIL failed: %s", so_err.c_str());
    }
  }
  if (!use_gs_emu && !collapsed_gs && a->num_so_entries && a->so_entries && a->vs && a->vs_size && rs) {
    so_no_raster = !a->ps || a->so_rasterized_stream == 0xffffffffu;
    const void *so_src = use_vs;
    size_t so_src_size = use_vs_size;
    std::vector<uint8_t> vs_dxil;
    std::string so_err;
    bool conv_ok = true;
    if (is_dxbc_sm5(so_src, so_src_size)) {
      conv_ok = dxbc_to_dxil(so_src, so_src_size, &vs_dxil, so_err);
      if (conv_ok) { so_src = vs_dxil.data(); so_src_size = vs_dxil.size(); }
    }
    auto *so_entries = reinterpret_cast<const d3dmtl_so_entry *>((uintptr_t)a->so_entries);
    if (conv_ok && dxil_emulate_stream_out(so_src, so_src_size, so_entries, a->num_so_entries, a->so_strides,
                                           so_no_raster, so_resolved_strides, &so_vs_buf, so_err, &so_max_verts)) {
      if ((so_rs_info = get_so_rootsig(rs)) != nullptr) {
        use_vs = so_vs_buf.data();
        use_vs_size = so_vs_buf.size();
        vs_rs = so_rs_info->rs.get();
        use_stream_out = true;
      }
    } else {
      BERR("stream output VS rewrite failed: %s", so_err.c_str());
    }
  }
  std::string vs_cache_key, ps_cache_key;
  const IRInputTopology vs_itop = (a->topology_class == 1u) ? IRInputTopologyPoint : IRInputTopologyUndefined;
  std::vector<uint8_t> rl_vs_dxil, rl_vs_buf, rl_gs_buf, rl_ps_dxil, rl_ps_buf;
  bool use_raster_line = false;
  RootSignature::SidecarRootSig *rl_sc_rs = nullptr;
  const void *use_ps = (const void *)(uintptr_t)a->ps;
  size_t use_ps_size = a->ps_size;
  if (conformance_sidecar_enabled() && rl_cand && (!use_gs_emu || collapsed_gs) && !use_stream_out && use_vs && use_vs_size &&
      !bytecode_mentions_prim_id(use_ps, use_ps_size) &&
      !dxil_uses_clip_distance(use_ps, use_ps_size) &&
      !dxil_uses_cull_distance(use_ps, use_ps_size)) {
    const void *vp = use_vs;
    size_t vn = use_vs_size;
    std::string rl_err;
    bool ok = true;
    if (is_dxbc_sm5(vp, vn)) {
      ok = dxbc_to_dxil(vp, vn, &rl_vs_dxil, rl_err);
      if (ok) { vp = rl_vs_dxil.data(); vn = rl_vs_dxil.size(); }
    }
    RasterLineConfig rcfg;
    rcfg.is_wireframe = rl_want_wire;
    rcfg.is_quad = rl_is_quad;
    rcfg.ccw = (a->pad_strip_cut & D3DMTL_PSO_FLAG_CCW) != 0u;
    rcfg.depth_clip = (a->pad_strip_cut & D3DMTL_PSO_FLAG_DEPTH_CLIP) != 0u;
    rcfg.cull_mode = (a->pad_strip_cut & D3DMTL_PSO_FLAG_CULL_FRONT) ? 1u
                   : (a->pad_strip_cut & D3DMTL_PSO_FLAG_CULL_BACK)  ? 2u
                                                                     : 0u;
    if (rcfg.is_quad && use_ps && use_ps_size) {
      const void *qpp = use_ps;
      size_t qpn = use_ps_size;
      std::vector<uint8_t> qps_dxil;
      if (is_dxbc_sm5(qpp, qpn)) {
        std::string qerr;
        if (dxbc_to_dxil(qpp, qpn, &qps_dxil, qerr)) { qpp = qps_dxil.data(); qpn = qps_dxil.size(); }
      }
      rcfg.nopersp_row_mask = dxil_ps_nopersp_rows(qpp, qpn);
    }
    int ab_row = -1, zw_row = -1, bi_row = -1;
    if (ok && dxil_vs_synth_raster_line_gs(vp, vn, rcfg, &rl_vs_buf, &rl_gs_buf, &ab_row, &zw_row, &bi_row, rl_err)) {
      bool ps_ok = true;
      if (!rcfg.is_quad) {
        const void *pp = use_ps;
        size_t pn = use_ps_size;
        if (is_dxbc_sm5(pp, pn)) {
          ps_ok = dxbc_to_dxil(pp, pn, &rl_ps_dxil, rl_err);
          if (ps_ok) { pp = rl_ps_dxil.data(); pn = rl_ps_dxil.size(); }
        }
        if (ps_ok) ps_ok = dxil_ps_patch_raster_line(pp, pn, ab_row, zw_row, bi_row, &rl_ps_buf, rl_err);
      }
      if (ps_ok && (rl_sc_rs = get_sidecar_rootsig(rs, true)) != nullptr) {
        use_raster_line = true;
        use_gs_emu = true;
        collapsed_gs = false;
        gs_rs = rl_sc_rs->rs.get();
        if (!rcfg.is_quad) {
          use_ps = rl_ps_buf.data();
          use_ps_size = rl_ps_buf.size();
        }
      } else if (!rl_err.empty()) {
        BERR("raster line PS patch: %s", rl_err.c_str());
      }
    } else if (!rl_err.empty()) {
      BERR("raster line GS synth: %s", rl_err.c_str());
    }
  }
  std::vector<uint8_t> cr_stage_dxil, cr_vs_buf, cr_ds_buf, cr_gs_buf, cr_ps_dxil, cr_ps_buf;
  bool use_conservative = false;
  bool cr_did_depth_clamp = false;
  RootSignature::SidecarRootSig *cr_sc_rs = nullptr;
  if (want_cr_gfx && !use_stream_out && !use_raster_line) {
    ConservativeConfig ccfg;
    ccfg.ccw = (a->pad_strip_cut & D3DMTL_PSO_FLAG_CCW) != 0u;
    ccfg.depth_clip = (a->pad_strip_cut & D3DMTL_PSO_FLAG_DEPTH_CLIP) != 0u;
    ccfg.cull_mode = (a->pad_strip_cut & D3DMTL_PSO_FLAG_CULL_FRONT) ? 1u
                   : (a->pad_strip_cut & D3DMTL_PSO_FLAG_CULL_BACK)  ? 2u
                                                                     : 0u;
    const void *cr_ps_in = use_ps;
    size_t cr_ps_in_sz = use_ps_size;
    std::string cr_err;
    bool cr_ps_conv_ok = true;
    if (cr_ps_in && cr_ps_in_sz) {
      if (is_dxbc_sm5(cr_ps_in, cr_ps_in_sz)) {
        cr_ps_conv_ok = dxbc_to_dxil(cr_ps_in, cr_ps_in_sz, &cr_ps_dxil, cr_err);
        if (cr_ps_conv_ok) { cr_ps_in = cr_ps_dxil.data(); cr_ps_in_sz = cr_ps_dxil.size(); }
      }
      if (cr_ps_conv_ok) {
        dxil_ps_analyze_conservative(cr_ps_in, cr_ps_in_sz, &ccfg.need_inner, &ccfg.persp_row_mask, &ccfg.nopersp_row_mask);
      }
    }
    int cr_denom = -1, cr_inner = -1;
    bool cr_ok = false;
    if (cr_ps_conv_ok) {
      if (a->gs && a->gs_size) {
        const void *gp = !vrs_gs_buf.empty() ? vrs_gs_buf.data() : (const void *)(uintptr_t)a->gs;
        size_t gn = !vrs_gs_buf.empty() ? vrs_gs_buf.size() : (size_t)a->gs_size;
        bool gok = true;
        if (is_dxbc_sm5(gp, gn)) {
          gok = dxbc_to_dxil(gp, gn, &cr_stage_dxil, cr_err);
          if (gok) { gp = cr_stage_dxil.data(); gn = cr_stage_dxil.size(); }
        }
        if (gok) cr_ok = dxil_gs_rewrite_conservative(gp, gn, ccfg, &cr_gs_buf, &cr_denom, &cr_inner, cr_err);
      } else if (a->hs && a->ds && a->ds_size) {
        const void *dp = (const void *)(uintptr_t)a->ds;
        size_t dn = a->ds_size;
        bool dok = true;
        if (is_dxbc_sm5(dp, dn)) {
          dok = dxbc_to_dxil(dp, dn, &cr_stage_dxil, cr_err);
          if (dok) { dp = cr_stage_dxil.data(); dn = cr_stage_dxil.size(); }
        }
        if (dok) cr_ok = dxil_vs_synth_conservative_gs(dp, dn, ccfg, &cr_ds_buf, &cr_gs_buf, &cr_denom, &cr_inner, cr_err);
      } else if (use_vs && use_vs_size) {
        const void *vp = use_vs;
        size_t vn = use_vs_size;
        bool vok = true;
        if (is_dxbc_sm5(vp, vn)) {
          vok = dxbc_to_dxil(vp, vn, &cr_stage_dxil, cr_err);
          if (vok) { vp = cr_stage_dxil.data(); vn = cr_stage_dxil.size(); }
        }
        if (vok) cr_ok = dxil_vs_synth_conservative_gs(vp, vn, ccfg, &cr_vs_buf, &cr_gs_buf, &cr_denom, &cr_inner, cr_err);
      }
    }
    if (cr_ok) {
      bool ps_ok = true;
      const bool cr_want_dc = (a->depth_stencil.depth_enable != 0 && a->depth_stencil.depth_write != 0) &&
                              cr_ps_in && cr_ps_in_sz && !bytecode_mentions_depth_out(cr_ps_in, cr_ps_in_sz);
      if (cr_ps_in && cr_ps_in_sz && (cr_denom >= 0 || cr_inner >= 0 || cr_want_dc)) {
        const bool patched = dxil_ps_patch_conservative(cr_ps_in, cr_ps_in_sz, cr_denom, cr_inner, ccfg.depth_clip, cr_want_dc, &cr_ps_buf, cr_err);
        if (!patched && (cr_denom >= 0 || cr_inner >= 0)) ps_ok = false;
        if (patched && cr_want_dc && bytecode_mentions_depth_out(cr_ps_buf.data(), cr_ps_buf.size()))
          cr_did_depth_clamp = true;
      }
      if (ps_ok && (cr_sc_rs = get_sidecar_rootsig(rs, true)) != nullptr) {
        use_conservative = true;
        use_gs_emu = true;
        collapsed_gs = false;
        gs_rs = cr_sc_rs->rs.get();
        if (!cr_ps_buf.empty()) {
          use_ps = cr_ps_buf.data();
          use_ps_size = cr_ps_buf.size();
        }
      } else if (!cr_err.empty()) {
        BERR("conservative PS patch: %s", cr_err.c_str());
      }
    } else if (!cr_err.empty()) {
      BERR("conservative stage rewrite: %s", cr_err.c_str());
    }
  }
  if (collapsed_gs) {
    if (!convert(d, vs_rs, use_vs, use_vs_size, IRShaderStageVertex, &vsLib, &vsName, error, nullptr, &inputs,
                 nullptr, false, false, nullptr, false, nullptr, nullptr, nullptr, 0, &vs_cache_key, ~0u, 1,
                 nullptr, nullptr, false, vs_itop)) {
      BERR("collapsed GS vertex shader convert failed (%s); falling back to GS emulation", error.c_str());
      collapsed_gs = false;
      vs_rs = rs;
      collapsed_inst_mult = 1;
      use_gs_emu = true;
      use_vs = (const void *)(uintptr_t)a->vs;
      use_vs_size = a->vs_size;
      error.clear();
      inputs.clear();
      vs_cache_key.clear();
      vsLib = nil;
      vsName = nil;
    }
  }
  std::vector<uint8_t> ps_dxil_conv, pid_ds_buf, pid_ds_conv, vs_cull_dxil, vs_cull_vs, vs_cull_gs, ps_cull_dxil, ps_cull_buf;
  bool use_vs_cull_gs = false;
  bool vs_cull_has_flat = false;
  int vs_cull_pid_row = -1;
  if (conf_sc && !use_gs_emu && !collapsed_gs && !use_stream_out && !a->hs && !a->ds && !a->gs &&
      a->topology_class >= 1u && a->topology_class <= 3u && use_vs && use_vs_size &&
      dxil_uses_cull_distance(use_vs, use_vs_size)) {
    const void *vp = use_vs;
    size_t vn = use_vs_size;
    std::string vc_err;
    bool ok = true;
    if (is_dxbc_sm5(vp, vn)) {
      ok = dxbc_to_dxil(vp, vn, &vs_cull_dxil, vc_err);
      if (ok) { vp = vs_cull_dxil.data(); vn = vs_cull_dxil.size(); }
    }
    const bool ps_rc = use_ps && dxil_uses_cull_distance(use_ps, use_ps_size);
    const bool ps_rcl = use_ps && dxil_uses_clip_distance(use_ps, use_ps_size);
    const bool ps_pid = use_ps && bytecode_mentions_prim_id(use_ps, use_ps_size);
    if (ok && dxil_vs_synth_cull_gs(vp, vn, a->topology_class, ps_rc, ps_pid, &vs_cull_vs, &vs_cull_gs, &vs_cull_pid_row, vc_err, &vs_cull_has_flat, ps_rcl)) {
      use_gs_emu = true;
      use_vs_cull_gs = true;
    } else if (!vc_err.empty()) {
      BERR("vs cull gs synth: %s", vc_err.c_str());
    }
  }
  const bool ps_need_cull_ren = conf_sc && use_ps && use_ps_size &&
      (use_vs_cull_gs || (a->gs && dxil_uses_cull_distance((const void *)(uintptr_t)a->gs, a->gs_size)) ||
       (!a->gs && a->ds && dxil_uses_cull_distance((const void *)(uintptr_t)a->ds, a->ds_size))) &&
      dxil_uses_cull_distance(use_ps, use_ps_size);
  const bool ps_need_clip_ren = conf_sc && use_ps && use_ps_size &&
      (use_vs_cull_gs || (!a->gs && a->ds && dxil_uses_cull_distance((const void *)(uintptr_t)a->ds, a->ds_size))) &&
      dxil_uses_clip_distance(use_ps, use_ps_size);
  const bool ps_need_pid_ren = conf_sc && use_ps && use_ps_size && use_vs_cull_gs && vs_cull_pid_row >= 0;
  if (ps_need_cull_ren || ps_need_clip_ren || ps_need_pid_ren) {
    const void *pp = use_ps;
    size_t pn = use_ps_size;
    std::string pc_err;
    bool ok = true;
    if (is_dxbc_sm5(pp, pn)) {
      ok = dxbc_to_dxil(pp, pn, &ps_cull_dxil, pc_err);
      if (ok) { pp = ps_cull_dxil.data(); pn = ps_cull_dxil.size(); }
    }
    int rep = 0;
    if (ok && dxil_ps_cull_and_clip(pp, pn, ps_need_cull_ren, ps_need_clip_ren, ps_need_pid_ren ? vs_cull_pid_row : -1,
                                     &ps_cull_buf, &rep, pc_err) && rep > 0) {
      use_ps = ps_cull_buf.data();
      use_ps_size = ps_cull_buf.size();
    }
  }
  const bool producer_has_vpi = conf_sc &&
      ((a->gs && bytecode_mentions_vpi((const void *)(uintptr_t)a->gs, a->gs_size)) ||
       (!a->gs && a->ds && bytecode_mentions_vpi((const void *)(uintptr_t)a->ds, a->ds_size)) ||
       (!a->gs && !a->ds && a->vs && bytecode_mentions_vpi((const void *)(uintptr_t)a->vs, a->vs_size)));
  if (conf_sc && a->ps && is_dxbc_sm5(use_ps, use_ps_size) &&
      (a->depth_stencil.depth_enable != 0 || producer_has_vpi || (use_gs_emu && a->hs && a->ds && !a->gs))) {
    std::string conv_err;
    if (dxbc_to_dxil(use_ps, use_ps_size, &ps_dxil_conv, conv_err)) {
      use_ps = ps_dxil_conv.data();
      use_ps_size = ps_dxil_conv.size();
    }
  }
  bool tess_patch_id_fwd = false;
  if (conf_sc && !use_conservative && use_gs_emu && a->hs && a->ds && !a->gs && a->ps &&
      bytecode_mentions_prim_id(use_ps, use_ps_size)) {
    const void *ds_p = (const void *)(uintptr_t)a->ds;
    size_t ds_n = a->ds_size;
    std::string pid_err;
    bool ds_ok = true;
    if (is_dxbc_sm5(ds_p, ds_n)) {
      ds_ok = dxbc_to_dxil(ds_p, ds_n, &pid_ds_conv, pid_err);
      if (ds_ok) { ds_p = pid_ds_conv.data(); ds_n = pid_ds_conv.size(); }
    }
    if (ds_ok && dxil_patch_ds_emit_patch_id(ds_p, ds_n, &pid_ds_buf, pid_err)) tess_patch_id_fwd = true;
  }
  std::vector<uint8_t> gs_pid_conv, gs_pid_buf, ps_gspid_conv, ps_gspid_buf;
  int gs_pid_row = -1, gs_pid_col = 0;
  if (conf_sc && !use_conservative && use_gs_emu && a->gs && a->gs_size && !use_stream_out && !use_vs_cull_gs &&
      use_ps && use_ps_size &&
      bytecode_mentions_prim_id((const void *)(uintptr_t)a->gs, a->gs_size) &&
      bytecode_mentions_prim_id(use_ps, use_ps_size)) {
    const void *gp = !vrs_gs_buf.empty() ? vrs_gs_buf.data() : (const void *)(uintptr_t)a->gs;
    size_t gn = !vrs_gs_buf.empty() ? vrs_gs_buf.size() : (size_t)a->gs_size;
    std::string gperr;
    bool gok = true;
    if (is_dxbc_sm5(gp, gn)) {
      gok = dxbc_to_dxil(gp, gn, &gs_pid_conv, gperr);
      if (gok) { gp = gs_pid_conv.data(); gn = gs_pid_conv.size(); }
    }
    if (gok && dxil_patch_gs_emit_prim_id_attr(gp, gn, &gs_pid_buf, &gs_pid_row, &gs_pid_col, gperr) && !gs_pid_buf.empty()) {
      const void *pp = use_ps;
      size_t pn = use_ps_size;
      bool pok = true;
      if (is_dxbc_sm5(pp, pn)) {
        pok = dxbc_to_dxil(pp, pn, &ps_gspid_conv, gperr);
        if (pok) { pp = ps_gspid_conv.data(); pn = ps_gspid_conv.size(); }
      }
      if (pok && dxil_patch_ps_read_gs_prim_id_attr(pp, pn, gs_pid_row, gs_pid_col, &ps_gspid_buf, gperr) && !ps_gspid_buf.empty()) {
        use_ps = ps_gspid_buf.data();
        use_ps_size = ps_gspid_buf.size();
      } else {
        gs_pid_buf.clear();
      }
    }
  }
  if (use_gs_emu) {
    const void *ov_gs = use_conservative ? cr_gs_buf.data() : (use_raster_line ? rl_gs_buf.data() : (use_vs_cull_gs ? vs_cull_gs.data() : (!so_gs_buf.empty() ? so_gs_buf.data() : (!gs_pid_buf.empty() ? gs_pid_buf.data() : (!vrs_gs_buf.empty() ? vrs_gs_buf.data() : nullptr)))));
    const size_t ov_gs_sz = use_conservative ? cr_gs_buf.size() : (use_raster_line ? rl_gs_buf.size() : (use_vs_cull_gs ? vs_cull_gs.size() : (!so_gs_buf.empty() ? so_gs_buf.size() : (!gs_pid_buf.empty() ? gs_pid_buf.size() : vrs_gs_buf.size()))));
    const void *ov_vs = (use_conservative && !cr_vs_buf.empty()) ? cr_vs_buf.data() : (use_raster_line ? rl_vs_buf.data() : (use_vs_cull_gs ? vs_cull_vs.data() : (!so_gs_vs_buf.empty() ? so_gs_vs_buf.data() : (!vrs_vs_buf.empty() ? vrs_vs_buf.data() : nullptr))));
    const size_t ov_vs_sz = (use_conservative && !cr_vs_buf.empty()) ? cr_vs_buf.size() : (use_raster_line ? rl_vs_buf.size() : (use_vs_cull_gs ? vs_cull_vs.size() : (!so_gs_vs_buf.empty() ? so_gs_vs_buf.size() : vrs_vs_buf.size())));
    const void *ov_ds = (use_conservative && !cr_ds_buf.empty()) ? cr_ds_buf.data() : (pid_ds_buf.empty() ? nullptr : pid_ds_buf.data());
    const size_t ov_ds_sz = (use_conservative && !cr_ds_buf.empty()) ? cr_ds_buf.size() : pid_ds_buf.size();
    if (!compile_gs(d, gs_rs, a, &gsc, error, ov_gs, ov_gs_sz, ov_ds, ov_ds_sz, ov_vs, ov_vs_sz))
      return placeholder_pso(&a->pso, error, a->hs ? "graphics (tessellation)" : "graphics (geometry shader)");
    vsName = gsc.vs_fn;
  } else if (!collapsed_gs && !convert(d, vs_rs, use_vs, use_vs_size, IRShaderStageVertex, &vsLib, &vsName, error, nullptr,
                                       &inputs, nullptr, false, false, nullptr, false, nullptr, nullptr, nullptr, 0,
                                       &vs_cache_key, ~0u, 1, nullptr, nullptr, false, vs_itop)) {
    if (unsupported_feature(error) || a->skipped_stages || error.find("faulted with signal") != std::string::npos)
      return placeholder_pso(&a->pso, error, "graphics");
    set_error(a->error, sizeof(a->error), "vertex shader: " + error);
    return D3DMTL_E_INVALIDARG;
  }
  auto logic_fmt_tag = [](uint32_t mtl_fmt) -> uint32_t {
    switch ((MTLPixelFormat)mtl_fmt) {
    case MTLPixelFormatR8Uint: case MTLPixelFormatRG8Uint: case MTLPixelFormatRGBA8Uint: return 1u;
    case MTLPixelFormatR16Uint: case MTLPixelFormatRG16Uint: case MTLPixelFormatRGBA16Uint: return 2u;
    case MTLPixelFormatRGB10A2Uint: return 3u;
    case MTLPixelFormatR8Sint: case MTLPixelFormatRG8Sint: case MTLPixelFormatRGBA8Sint: return 4u;
    case MTLPixelFormatR16Sint: case MTLPixelFormatRG16Sint: case MTLPixelFormatRGBA16Sint: return 5u;
    default: return 0u;
    }
  };
  uint32_t logic_ops[D3DMTL_MAX_RTS] = {};
  FloatBlendEmul float_zsub[D3DMTL_MAX_RTS] = {};
  bool any_lop = false;
  bool any_fzsub = false;
  bool any_fzsub_bf = false;
  bool writes_rt = false;
  auto is_float_rt_fmt = [](uint32_t f) {
    switch ((MTLPixelFormat)f) {
    case MTLPixelFormatRGBA32Float:
    case MTLPixelFormatRG32Float:
    case MTLPixelFormatR32Float:
    case MTLPixelFormatRGBA16Float:
    case MTLPixelFormatRG16Float:
    case MTLPixelFormatR16Float:
      return true;
    default:
      return false;
    }
  };
  for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++) {
    uint32_t lo = a->blend[i].logic_op;
    if (lo) lo |= (logic_fmt_tag(a->rt_format[i]) << 16);
    any_lop |= (logic_ops[i] = lo) != 0;
    const d3dmtl_blend_rt &b = a->blend[i];
    if (conf_sc && !lo && b.enable && a->sample_count <= 1 && is_float_rt_fmt(a->rt_format[i])) {
      const bool rgb_arith = (b.op >= 1 && b.op <= 3);
      const bool a_arith = (b.op_alpha >= 1 && b.op_alpha <= 3);
      if (rgb_arith || a_arith) {
        if (rs) {
          float_zsub[i].mode = 4u;
          float_zsub[i].src = (uint8_t)b.src;
          float_zsub[i].dst = (uint8_t)b.dst;
          float_zsub[i].op = (uint8_t)b.op;
          float_zsub[i].src_a = (uint8_t)b.src_alpha;
          float_zsub[i].dst_a = (uint8_t)b.dst_alpha;
          float_zsub[i].op_a = (uint8_t)b.op_alpha;
          float_zsub[i].write_mask = (uint8_t)a->rt_write_mask[i];
          any_fzsub = true;
          any_fzsub_bf = true;
        }
      }
    }
    writes_rt |= a->rt_write_mask[i] != 0;
  }
  const d3dmtl_depth_stencil &ds = a->depth_stencil;
  const bool writes_none = !writes_rt && !(ds.depth_enable && ds.depth_write) && !(ds.stencil_enable && ds.stencil_write_mask);
  const bool dual_src = uses_single_target_dual_source(a) && !(a->num_rts > 0 && float_zsub[0].mode == 4u);
  const bool ps_allow_fbf = writes_none && !ds.depth_enable && !ds.stencil_enable && a->num_rts == 0 && rs != nullptr && a64_fbf();
  bool ps_a64_hsr = false, ps_a64_fbf = false;
  uint32_t ps_fbf_space = 0, ps_fbf_reg = 0, ps_fbf_top = 0;
  int32_t ps_fbf_idx = -1;
  const uint8_t ps_int_rt = compute_int_rt_mask(a);
  RootSignature *ps_rs = rs;
  RootSignature::VpDepthRootSig *vpd_rs_info = nullptr;
  std::vector<uint8_t> vpd_ps_buf, pid_ps_buf, ed_ps_dxil, ed_ps_buf;
  bool stripped_early_depth = false;
  if (conf_sc && use_ps && use_ps_size && bytecode_mentions_depth_out(use_ps, use_ps_size)) {
    const void *ep = use_ps;
    size_t en = use_ps_size;
    std::string ed_err;
    bool ok = true;
    if (is_dxbc_sm5(ep, en)) {
      ok = dxbc_to_dxil(ep, en, &ed_ps_dxil, ed_err);
      if (ok) { ep = ed_ps_dxil.data(); en = ed_ps_dxil.size(); }
    }
    int ed_rep = 0;
    if (ok && dxil_strip_early_depth_output(ep, en, &ed_ps_buf, &ed_rep, ed_err) && ed_rep > 0) {
      use_ps = ed_ps_buf.data();
      use_ps_size = ed_ps_buf.size();
      stripped_early_depth = true;
    }
  }
  if (conf_sc && a->ps && tess_patch_id_fwd) {
    std::string pid_err;
    if (dxil_patch_ps_read_patch_id(use_ps, use_ps_size, &pid_ps_buf, pid_err)) {
      use_ps = pid_ps_buf.data();
      use_ps_size = pid_ps_buf.size();
    }
  }
  if (conf_sc && a->ps && rs &&
      ((producer_has_vpi && (bytecode_mentions_vpi(use_ps, use_ps_size) ||
                             bytecode_mentions_vpi((const void *)(uintptr_t)a->ps, a->ps_size))) ||
       (!stripped_early_depth && !cr_did_depth_clamp &&
        (bytecode_mentions_depth_out(use_ps, use_ps_size) ||
         bytecode_mentions_depth_out((const void *)(uintptr_t)a->ps, a->ps_size))))) {
    std::string vpd_err;
    bool needs_vpd_cb = false;
    if (dxil_patch_ps_vpi_and_depth(use_ps, use_ps_size, producer_has_vpi, &needs_vpd_cb, &vpd_ps_buf, vpd_err)) {
      if (!needs_vpd_cb) {
        use_ps = vpd_ps_buf.data();
        use_ps_size = vpd_ps_buf.size();
      } else if ((vpd_rs_info = get_vpd_rootsig(rs)) != nullptr) {
        use_ps = vpd_ps_buf.data();
        use_ps_size = vpd_ps_buf.size();
        ps_rs = vpd_rs_info->rs.get();
      }
    }
  }
  if (a->ps && rs && any_fzsub_bf && !vpd_rs_info) {
    if ((vpd_rs_info = get_vpd_rootsig(rs)) != nullptr) ps_rs = vpd_rs_info->rs.get();
  }
  RootSignature::SidecarRootSig *sc_rs_info = nullptr;
  std::vector<uint8_t> sc_ps_dxil, sc_ps_buf, sc_ps_buf2, sc_ps_fb, sc_ps_vrs;
  const bool ps_outputs_depth = conf_sc && a->ps && !stripped_early_depth &&
                                (bytecode_mentions_depth_out(use_ps, use_ps_size) ||
                                 dxil_ps_outputs_depth(use_ps, use_ps_size));
  const bool ps_has_sr = conf_sc && a->ps && dxil_has_shading_rate_sig(use_ps, use_ps_size);
  bool vrs_baked = false;
  if (conf_sc && a->ps && rs && !use_stream_out) {
    const bool want_dsc = dxil_needs_desc_sidecar(use_ps, use_ps_size);
    const bool want_smp = dxil_needs_sampler_sidecar(use_ps, use_ps_size);
    const bool want_fb = dxil_may_use_feedback(use_ps, use_ps_size);
    const bool want_vrs_now = !ps_outputs_depth && (ps_has_sr || vrs_prim_row >= 0);
    if (want_dsc || want_smp || want_fb || want_vrs_now) {
      const void *sp = use_ps;
      size_t sn = use_ps_size;
      std::string sc_err;
      bool ok = true;
      if (is_dxbc_sm5(sp, sn)) {
        ok = dxbc_to_dxil(sp, sn, &sc_ps_dxil, sc_err);
        if (ok) { sp = sc_ps_dxil.data(); sn = sc_ps_dxil.size(); }
      }
      if (ok) {
        std::vector<SidecarTableMap> stabs;
        std::vector<SidecarStaticSamplerMap> sstats;
        build_sidecar_maps(rs, stabs, sstats);
        SidecarPatchInput scin{&stabs, &sstats, (uint32_t)metal_sample_count(d->mtl, 8)};
        bool any_sc = false;
        if (want_fb) {
          int fb_rep = 0;
          if (dxil_patch_feedback(sp, sn, scin, &sc_ps_fb, &fb_rep, sc_err)) {
            if (fb_rep > 0) {
              sp = sc_ps_fb.data();
              sn = sc_ps_fb.size();
              any_sc = true;
            }
          } else {
            BERR("feedback PS patch failed: %s", sc_err.c_str());
          }
        }
        if (want_vrs_now) {
          int vrs_rep = 0;
          if (dxil_patch_vrs_ps(sp, sn, vrs_prim_row, vrs_prim_col, &sc_ps_vrs, &vrs_rep, sc_err)) {
            if (vrs_rep > 0) {
              sp = sc_ps_vrs.data();
              sn = sc_ps_vrs.size();
              any_sc = true;
              vrs_baked = true;
            }
          } else {
            BERR("VRS baked PS patch failed: %s", sc_err.c_str());
          }
        }
        if (want_dsc) {
          int sc_rep = 0;
          if (dxil_patch_desc_sidecar(sp, sn, scin, &sc_ps_buf, &sc_rep, sc_err)) {
            if (sc_rep > 0) {
              sp = sc_ps_buf.data();
              sn = sc_ps_buf.size();
              any_sc = true;
            }
          } else {
            BLOG("desc sidecar PS patch failed: %s", sc_err.c_str());
          }
        }
        if (want_smp) {
          int smp_rep = 0;
          if (dxil_patch_sampler_sidecar(sp, sn, scin, &sc_ps_buf2, &smp_rep, sc_err)) {
            if (smp_rep > 0) {
              sp = sc_ps_buf2.data();
              sn = sc_ps_buf2.size();
              any_sc = true;
            }
          } else {
            BLOG("sampler sidecar PS patch failed: %s", sc_err.c_str());
          }
        }
        if (any_sc && (sc_rs_info = get_sidecar_rootsig(rs, vpd_rs_info != nullptr || use_raster_line || use_conservative)) != nullptr) {
          use_ps = sp;
          use_ps_size = sn;
          ps_rs = sc_rs_info->rs.get();
        }
      }
    }
  }
  if (use_conservative && cr_sc_rs) {
    sc_rs_info = cr_sc_rs;
    ps_rs = cr_sc_rs->rs.get();
  }
  if (use_raster_line && rl_sc_rs) {
    sc_rs_info = rl_sc_rs;
    ps_rs = rl_sc_rs->rs.get();
  }
  const uint32_t ps_hw_sc = (uint32_t)metal_sample_count(d->mtl, a->sample_count);
  const uint32_t ps_rt_sc = a->sample_count ? a->sample_count : 1u;
  const uint32_t forced_sc = a->view_pad[0];
  const uint32_t storage_sc = a->view_pad[1] ? a->view_pad[1] : ps_rt_sc;
  const bool centered_msaa = (a->pad_strip_cut & D3DMTL_PSO_FLAG_CENTERED_MSAA) != 0u;
  const bool forced_msaa_1x = (forced_sc == 1u && storage_sc > 1u);
  const bool is_rtv_forced = (forced_sc >= 4u && storage_sc == 1u && a->num_rts > 0u);
  bool has_any_target = (a->depth_stencil.depth_enable != 0 || a->depth_stencil.stencil_enable != 0);
  bool any_blend = false;
  for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++) {
    if (a->rt_format[i] != 0) has_any_target = true;
    if (a->blend[i].enable) any_blend = true;
  }
  const uint32_t full_rt_sm = ps_rt_sc >= 32u ? ~0u : ((1u << ps_rt_sc) - 1u);
  const bool sample_mask_kills_all = is_rtv_forced ? ((a->sample_mask & 1u) == 0u)
                                                   : (has_any_target && ((a->sample_mask & full_rt_sm) == 0u));
  uint32_t eff_sample_mask = (has_any_target && !is_rtv_forced) ? a->sample_mask : ~0u;
  if (has_any_target && !is_rtv_forced && (eff_sample_mask & full_rt_sm) == full_rt_sm) {
    eff_sample_mask = ~0u;
  }
  if (has_any_target && !is_rtv_forced && ps_rt_sc == 8u && ps_hw_sc == 4u && eff_sample_mask != ~0u) {
    uint32_t hw_m = 0;
    if (eff_sample_mask & 0x03u) hw_m |= 1u;
    if (eff_sample_mask & 0x0cu) hw_m |= 2u;
    if (eff_sample_mask & 0x30u) hw_m |= 4u;
    if (eff_sample_mask & 0xc0u) hw_m |= 8u;
    eff_sample_mask = (hw_m == 0xfu) ? ~0u : hw_m;
  }
  uint8_t ps_rt_kinds[8];
  compute_rt_out_kinds(a, ps_rt_kinds);
  if (uses_single_target_dual_source(a) && ps_rt_kinds[0]) ps_rt_kinds[1] = ps_rt_kinds[0];
  const bool ps_a2c_g = a->alpha_to_coverage != 0;
  std::vector<uint8_t> ps_dxil_chk;
  const void *ps_chk_p = use_ps;
  size_t ps_chk_n = use_ps_size;
  if (conf_sc && a->ps && use_ps && use_ps_size && is_dxbc_sm5(use_ps, use_ps_size) &&
      (forced_sc == 8u || (ps_rt_sc == 8u && ps_hw_sc == 4u))) {
    std::string chk_err;
    if (dxbc_to_dxil(use_ps, use_ps_size, &ps_dxil_chk, chk_err) && !ps_dxil_chk.empty()) {
      ps_chk_p = ps_dxil_chk.data();
      ps_chk_n = ps_dxil_chk.size();
    }
  }
  const bool ps_has_uav_w = conf_sc && a->ps && dxil_ps_has_uav_writes(ps_chk_p, ps_chk_n);
  const bool ps_fbf_cov_ok = (conf_sc && ps_rt_sc > 1u && ps_hw_sc == ps_rt_sc && a->num_rts > 0u &&
                              !a->depth_stencil.depth_enable && !a->depth_stencil.stencil_enable &&
                              !ps_a2c_g && !any_lop && !any_fzsub && !any_blend && !ps_has_uav_w &&
                              !dual_src && !writes_none && ps_int_rt == 0u);
  const bool ps_d24_q = conf_sc && (a->pad_strip_cut & D3DMTL_PSO_FLAG_DSV_D24) != 0u && a->depth_stencil.depth_enable && !ps_has_uav_w;
  const uint32_t ps_msaa_flags = conf_sc ? ((centered_msaa ? 1u : 0u) | (forced_msaa_1x ? 2u : 0u) | (ps_fbf_cov_ok ? 4u : 0u) | (ps_d24_q ? 8u : 0u)) : 0u;
  if (a->ps && !sample_mask_kills_all &&
      !convert(d, ps_rs, use_ps, use_ps_size, IRShaderStageFragment, &psLib, &psName, error, nullptr,
               nullptr, any_lop ? logic_ops : nullptr, writes_none, dual_src, &ps_a64_hsr,
               ps_allow_fbf, &ps_a64_fbf, &ps_fbf_space, &ps_fbf_reg, ps_int_rt, &ps_cache_key, eff_sample_mask,
               ps_rt_sc, any_fzsub ? float_zsub : nullptr, ps_rt_kinds, conf_sc && ps_a2c_g,
               IRInputTopologyUndefined, ps_msaa_flags)) {
    if (unsupported_feature(error) || a->skipped_stages || error.find("faulted with signal") != std::string::npos)
      return placeholder_pso(&a->pso, error, "graphics");
    set_error(a->error, sizeof(a->error), "pixel shader: " + error);
    return D3DMTL_E_INVALIDARG;
  }
  if (ps_a64_fbf) {
    if (!ps_allow_fbf || !find_fbf_uav_bind(rs, ps_fbf_space, ps_fbf_reg, &ps_fbf_top, &ps_fbf_idx)) {
      set_error(a->error, sizeof(a->error), "64-bit atomic FBF: UAV binding not found in root signature");
      return D3DMTL_E_INVALIDARG;
    }
  }

  NSError *nserr = nil;
  id<MTLRenderPipelineState> pso = nil;
  if (use_gs_emu) {

    MTL4MeshRenderPipelineDescriptor *mpd = [MTL4MeshRenderPipelineDescriptor new];
    const uint32_t mesh_threads = gsc.max_prims;
    if (mesh_threads >= 1 && mesh_threads <= 1024) {
      mpd.maxTotalThreadsPerMeshThreadgroup = mesh_threads;
      if ((mesh_threads % 32) == 0) mpd.meshThreadgroupSizeIsMultipleOfThreadExecutionWidth = YES;
    }
    if (a->hs) {
      const uint32_t obj_threads = gsc.patches * gsc.threads_per_patch;
      if (obj_threads >= 1 && obj_threads <= 1024) {
        mpd.maxTotalThreadsPerObjectThreadgroup = obj_threads;
        if ((obj_threads % 32) == 0) mpd.objectThreadgroupSizeIsMultipleOfThreadExecutionWidth = YES;
      }
    }
    auto fn = [](id<MTLLibrary> lib, NSString *name) {
      MTL4LibraryFunctionDescriptor *f = [MTL4LibraryFunctionDescriptor new];
      f.library = lib;
      f.name = name;
      return f;
    };
    auto special = [&](id<MTLLibrary> lib, NSString *name, MTLFunctionConstantValues *cv) {
      MTL4SpecializedFunctionDescriptor *f = [MTL4SpecializedFunctionDescriptor new];
      f.functionDescriptor = fn(lib, name);
      f.constantValues = cv;
      return f;
    };
    const bool tess = a->hs != 0;
    int32_t vsize = (int32_t)gsc.vertex_size;
    MTLFunctionConstantValues *oc = [MTLFunctionConstantValues new];
    BOOL tess_on = tess;
    [oc setConstantValue:&tess_on type:MTLDataTypeBool withName:@"tessellationEnabled"];
    mpd.objectFunctionDescriptor = special(gsc.vs, gsc.vs_fn, oc);
    MTL4StaticLinkingDescriptor *olink = [MTL4StaticLinkingDescriptor new];
    if (tess) {
      MTLFunctionConstantValues *hc = [MTLFunctionConstantValues new];
      [hc setConstantValue:&vsize type:MTLDataTypeInt withName:@"vertex_shader_output_size_fc"];
      [hc setConstantValue:&gsc.max_factor type:MTLDataTypeFloat withName:@"max_tessellation_factor_fc"];
      olink.functionDescriptors = @[ fn(gsc.stage_in, gsc.stage_in_fn), special(gsc.hs, @"irconverter_hull_shader", hc) ];
      MTL4StaticLinkingDescriptor *mlink = [MTL4StaticLinkingDescriptor new];
      mlink.functionDescriptors = @[ special(gsc.hs, @"irconverter_tessellator", hc),
                                     fn(gsc.ds, @"irconverter_dxil_domain_shader") ];
      mpd.meshStaticLinkingDescriptor = mlink;
      if (a->gs || gsc.gs) {
        MTLFunctionConstantValues *mc = [MTLFunctionConstantValues new];
        BOOL so_off = NO;
        [mc setConstantValue:&tess_on type:MTLDataTypeBool withName:@"tessellationEnabled"];
        [mc setConstantValue:&so_off type:MTLDataTypeBool withName:@"streamOutEnabled"];
        [mc setConstantValue:&vsize type:MTLDataTypeInt withName:@"vertex_shader_output_size_fc"];
        mpd.meshFunctionDescriptor = special(gsc.gs, gsc.gs_fn, mc);
      } else {
        mpd.meshFunctionDescriptor = fn(gsc.ds, gsc.gs_fn);
      }
    } else {
      MTLFunctionConstantValues *mc = [MTLFunctionConstantValues new];
      [mc setConstantValue:&tess_on type:MTLDataTypeBool withName:@"tessellationEnabled"];
      [mc setConstantValue:&vsize type:MTLDataTypeInt withName:@"vertex_shader_output_size_fc"];
      mpd.meshFunctionDescriptor = special(gsc.gs, gsc.gs_fn, mc);
      olink.functionDescriptors = @[ fn(gsc.stage_in, gsc.stage_in_fn) ];
    }
    mpd.objectStaticLinkingDescriptor = olink;
    const bool gs_null_ps = !psLib;
    bool gs_any_rt = false;
    for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++) gs_any_rt |= (a->rt_format[i] != 0);
    const uint32_t gs_sc = (uint32_t)metal_sample_count(d->mtl, a->sample_count);
    const uint32_t gs_full_mask = gs_sc >= 32u ? ~0u : ((1u << gs_sc) - 1u);
    const uint32_t gs_eff_mask = a->sample_mask & gs_full_mask;
    if (gs_null_ps && !sample_mask_kills_all && gs_eff_mask != gs_full_mask) {
      psLib = d3d12mtl::backend::get_sample_mask_ps_library(d, gs_eff_mask);
      psName = @"d3d12mtl_sm_ps";
    } else if (gs_null_ps && !sample_mask_kills_all && gs_any_rt) {
      psLib = get_null_ps_library(d);
      psName = @"d3d12mtl_null_ps";
    }
    if (psLib) mpd.fragmentFunctionDescriptor = fn(psLib, psName);
    for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++) {
      auto *ca = mpd.colorAttachments[i];
      ca.pixelFormat = (MTLPixelFormat)a->rt_format[i];
      ca.writeMask = gs_null_ps ? MTLColorWriteMaskNone : write_mask(a->rt_write_mask[i]);
      const d3dmtl_blend_rt &b = a->blend[i];
      if (!gs_null_ps && b.enable && float_zsub[i].mode != 4u && is_blendable_mtl_format(a->rt_format[i])) {
        ca.blendingState = MTL4BlendStateEnabled;
        ca.sourceRGBBlendFactor = (float_zsub[i].mode & 1u) ? MTLBlendFactorOne : blend_factor(b.src);
        ca.destinationRGBBlendFactor = blend_factor(b.dst);
        ca.rgbBlendOperation = blend_op(b.op);
        ca.sourceAlphaBlendFactor = (float_zsub[i].mode & 2u) ? MTLBlendFactorOne : blend_factor(b.src_alpha);
        ca.destinationAlphaBlendFactor = blend_factor(b.dst_alpha);
        ca.alphaBlendOperation = blend_op(b.op_alpha);
      }
    }
    if (ps_a64_fbf) {
      mpd.colorAttachments[0].pixelFormat = MTLPixelFormatRG32Uint;
      mpd.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
      mpd.colorAttachments[0].blendingState = MTL4BlendStateDisabled;
    }
    if (can_enable_alpha_to_coverage(a)) mpd.alphaToCoverageState = MTL4AlphaToCoverageStateEnabled;
    mpd.rasterSampleCount = metal_sample_count(d->mtl, a->sample_count);
    const bool remap_inh = rt_remap_pso_on();
    if (remap_inh) mpd.colorAttachmentMappingState = MTL4LogicalToPhysicalColorAttachmentMappingStateInherited;
    dual_source_single_target(mpd);
    MTL4CompilerTaskOptions *task_opts = pso_task_options(d);
    pso = compile_pso(d, &nserr, [&](id<MTL4Compiler> c, NSError **e) {
      return [c newRenderPipelineStateWithDescriptor:mpd compilerTaskOptions:task_opts error:e];
    });
    if (!pso) {
      std::string e = nserr ? nserr.localizedDescription.UTF8String : "unknown error";
      return placeholder_pso(&a->pso, (tess ? "tessellation pipeline: " : "geometry shader pipeline: ") + e, "graphics");
    }
    if (tess) {
      static std::mutex lock;
      std::lock_guard<std::mutex> l(lock);
      if (!d->tess_tables) {
        id<MTLBuffer> t = [d->mtl newBufferWithLength:IRRuntimeTessellatorTablesSize()
                                              options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
        IRRuntimeLoadTessellatorTables(t);
        d->add(t);
        d->tess_tables = t;
      }
    }
    auto *P = new GraphicsPipeline;
    P->pso = pso;
    P->gs = !tess;
    P->tess = tess;
    P->has_ps = (a->ps != 0);
    P->tess_has_gs = tess && (a->gs != 0 || gsc.gs != nil);
    P->gs_vertex_size = gsc.vertex_size;
    P->gs_max_prims = gsc.max_prims;
    P->gs_instance_count = gsc.gs_instance_count;
    P->gs_point_safe = !tess && a->topology_class == 1u && gsc.max_prims >= 64u && gsc.gs_instance_count == 1u && a->gs_size >= 3500u;
    P->ib_strip_cut = a->ib_strip_cut_value;
    P->vs_cull_gs = use_vs_cull_gs;
    P->vs_cull_has_flat = vs_cull_has_flat;
    P->raster_line_emu = use_raster_line;
    P->conservative_raster = use_conservative;
    P->centered_msaa = centered_msaa;
    P->forced_sample_count = (uint8_t)forced_sc;
    P->storage_sample_count = (uint8_t)storage_sc;
    if (conf_sc && !sample_mask_kills_all && !use_stream_out && !(use_raster_line && rl_want_wire) && a->ps && rs) {
      const bool ps_sidx = dxil_ps_uses_sample_index(ps_chk_p, ps_chk_n);
      const bool want_cov_tir = (forced_sc >= 4u && storage_sc == 1u && dxil_ps_uses_coverage_input(use_ps, use_ps_size));
      const bool want_msaa8_uav_pix =
          ps_has_uav_w && !ps_sidx && ((forced_sc == 8u && storage_sc == 1u) || (ps_rt_sc == 8u && ps_hw_sc == 4u));
      const bool want_msaa8_uav_smp = ps_has_uav_w && ps_sidx && (ps_rt_sc == 8u && ps_hw_sc == 4u);
      if (want_cov_tir || want_msaa8_uav_pix) {
        std::string tir_err;
        P->tir_state = tir_build_state(d, rs, want_msaa8_uav_pix ? 8u : forced_sc, nil, mpd, use_ps, use_ps_size,
                                       ps_int_rt, ps_rt_kinds, a, tir_err, want_msaa8_uav_pix);
        if (!P->tir_state && !tir_err.empty()) BERR("TIR mesh build: %s", tir_err.c_str());
      } else if (want_msaa8_uav_smp) {
        P->tir_state = tir_make_msaa8_sample_twopass();
      }
    }
    P->tess_prim = gsc.tess_prim;
    P->tess_patches = gsc.patches;
    P->tess_control_points = gsc.control_points;
    P->tess_threads_per_patch = gsc.threads_per_patch;
    P->writes_uav = use_stream_out ||
                    (a->vs && dxil_declares_uav((const void *)(uintptr_t)a->vs, a->vs_size)) ||
                    (a->gs && dxil_declares_uav((const void *)(uintptr_t)a->gs, a->gs_size)) ||
                    (a->hs && dxil_declares_uav((const void *)(uintptr_t)a->hs, a->hs_size)) ||
                    (a->ds && dxil_declares_uav((const void *)(uintptr_t)a->ds, a->ds_size)) ||
                    (a->ps && dxil_declares_uav((const void *)(uintptr_t)a->ps, a->ps_size));
    if (use_stream_out && so_rs_info) {
      P->stream_out = true;
      P->so_no_raster = so_no_raster;
      P->so_gs_two_pass = use_so_gs_two_pass;
      if (use_so_gs_two_pass) P->so_gs_plan = so_gs_plan;
      P->so_max_verts = std::max<uint32_t>(1u, so_max_verts);
      P->so_cb_offset = so_rs_info->cb_offset;
      P->so_vid_srv_offset = so_rs_info->vid_srv_offset;
      memcpy(P->so_uav_offset, so_rs_info->uav_offset, sizeof(P->so_uav_offset));
      P->so_static_offset = so_rs_info->static_offset;
      P->so_static_va = rs->static_table ? rs->static_table.gpuAddress : 0;
      P->so_orig_size = so_rs_info->orig_size;
      P->so_top_size = so_rs_info->total_size;
      memcpy(P->so_strides, so_resolved_strides, sizeof(P->so_strides));
      BLOG("stream output GS PSO: %u entries, max_verts %u, strides %u/%u/%u/%u (top %u B, cb @%u)",
           a->num_so_entries, P->so_max_verts, P->so_strides[0], P->so_strides[1], P->so_strides[2], P->so_strides[3],
           P->so_top_size, P->so_cb_offset);
    }
    if (sc_rs_info && !use_stream_out) {
      P->uses_sidecar = true;
      P->sc_layout = sc_rs_info->layout;
    }
    P->vrs_outputs_depth = ps_outputs_depth;
    P->vrs_baked = vrs_baked;
    P->vrs_prim_row = vrs_prim_row;
    if (conf_sc && a->ps && rs && !use_stream_out && !ps_outputs_depth && !vrs_baked && !ps_a64_fbf && !any_lop && !any_fzsub && !dual_src) {
      auto vs = std::make_shared<VrsLazyState>();
      vs->is_mesh_pipe = true;
      vs->also_vpd = (vpd_rs_info != nullptr);
      vs->ps_a2c = ps_a2c_g;
      vs->eff_sample_mask = eff_sample_mask;
      vs->rt_sc = ps_rt_sc;
      memcpy(vs->rt_kinds, ps_rt_kinds, 8);
      vs->ps_int_rt = ps_int_rt;
      vs->prim_row = vrs_prim_row;
      vs->prim_col = vrs_prim_col;
      vs->rs = rs;
      vs->ps_src.assign((const uint8_t *)use_ps, (const uint8_t *)use_ps + use_ps_size);
      vs->mpd = [mpd copy];
      P->vrs_state = std::move(vs);
    }
    if (conf_sc && gs_null_ps && gs_eff_mask == gs_full_mask && a->topology_class == 3u && a->depth_stencil.depth_enable && !use_stream_out) {
      const uint32_t fvp = a->view_instance_count > 0u ? (uint32_t)a->view_vp[0] : 0u;
      P->db_emu_state = depth_bias_make_mesh_state(mpd, fvp);
    }
    if (vpd_rs_info && !use_stream_out) {
      P->vpd_depth = true;
      P->vpd_cb_offset = vpd_rs_info->cb_offset;
      P->vpd_static_offset = vpd_rs_info->static_offset;
      P->vpd_static_va = rs->static_table ? rs->static_table.gpuAddress : 0;
      P->vpd_orig_size = vpd_rs_info->orig_size;
      P->vpd_top_size = vpd_rs_info->total_size;
      if (any_fzsub) {
        P->uses_float_blend = true;
        for (uint32_t i = 0; i < D3DMTL_MAX_RTS; i++) {
          const auto &fb = float_zsub[i];
          P->float_blend_rows[i][0] = (uint32_t)fb.op | ((uint32_t)fb.src << 8) | ((uint32_t)fb.dst << 16);
          P->float_blend_rows[i][1] = (uint32_t)fb.op_a | ((uint32_t)fb.src_a << 8) | ((uint32_t)fb.dst_a << 16);
          P->float_blend_rows[i][2] = (uint32_t)fb.write_mask;
          P->float_blend_rows[i][3] = 0u;
        }
      }
    }
    P->samples = mpd.rasterSampleCount;
    P->rt_remap_inherited = remap_inh;
    finish_graphics(d, a, P, vsName, psName);
    if (ps_a64_fbf) {
      P->rt_mask |= 1u;
      P->a64_fbf = true;
      P->a64_fbf_top = ps_fbf_top;
      P->a64_fbf_index = ps_fbf_idx;
    }
    if (ps_a64_hsr && writes_none && !ds.depth_enable && !ds.stencil_enable) {
      P->a64_hsr = true;
      MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
      dsd.depthCompareFunction = MTLCompareFunctionGreaterEqual;
      dsd.depthWriteEnabled = YES;
      P->depth_stencil = [d->mtl newDepthStencilStateWithDescriptor:dsd];
    }
    return D3DMTL_OK;
  }

  MTL4RenderPipelineDescriptor *rpd = [MTL4RenderPipelineDescriptor new];
  MTL4LibraryFunctionDescriptor *vf = [MTL4LibraryFunctionDescriptor new];
  vf.library = vsLib;
  vf.name = vsName;
  rpd.vertexFunctionDescriptor = vf;
  const bool gfx_null_ps = !psLib;
  bool gfx_any_rt = false;
  for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++) gfx_any_rt |= (a->rt_format[i] != 0);
  const uint32_t gfx_sc = (uint32_t)metal_sample_count(d->mtl, a->sample_count);
  const uint32_t gfx_full_mask = gfx_sc >= 32u ? ~0u : ((1u << gfx_sc) - 1u);
  const uint32_t gfx_eff_mask = a->sample_mask & gfx_full_mask;
  if (gfx_null_ps && gfx_eff_mask != gfx_full_mask) {
    psLib = d3d12mtl::backend::get_sample_mask_ps_library(d, gfx_eff_mask);
    psName = @"d3d12mtl_sm_ps";
  } else if (gfx_null_ps && gfx_any_rt) {
    psLib = get_null_ps_library(d);
    psName = @"d3d12mtl_null_ps";
  }
  if (psLib) {
    MTL4LibraryFunctionDescriptor *ff = [MTL4LibraryFunctionDescriptor new];
    ff.library = psLib;
    ff.name = psName;
    rpd.fragmentFunctionDescriptor = ff;
  }
  for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++) {
    auto *ca = rpd.colorAttachments[i];
    ca.pixelFormat = (MTLPixelFormat)a->rt_format[i];
    ca.writeMask = gfx_null_ps ? MTLColorWriteMaskNone : write_mask(a->rt_write_mask[i]);
    const d3dmtl_blend_rt &b = a->blend[i];
    if (!gfx_null_ps && b.enable && float_zsub[i].mode != 4u && is_blendable_mtl_format(a->rt_format[i])) {
      ca.blendingState = MTL4BlendStateEnabled;
      ca.sourceRGBBlendFactor = (float_zsub[i].mode & 1u) ? MTLBlendFactorOne : blend_factor(b.src);
      ca.destinationRGBBlendFactor = blend_factor(b.dst);
      ca.rgbBlendOperation = blend_op(b.op);
      ca.sourceAlphaBlendFactor = (float_zsub[i].mode & 2u) ? MTLBlendFactorOne : blend_factor(b.src_alpha);
      ca.destinationAlphaBlendFactor = blend_factor(b.dst_alpha);
      ca.alphaBlendOperation = blend_op(b.op_alpha);
    }
  }
  if (ps_a64_fbf) {
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRG32Uint;
    rpd.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
    rpd.colorAttachments[0].blendingState = MTL4BlendStateDisabled;
  }
  const bool gfx_a2c = can_enable_alpha_to_coverage(a);
  if (gfx_a2c) rpd.alphaToCoverageState = MTL4AlphaToCoverageStateEnabled;

  std::vector<ManifestVAttr> manifest_attrs;
  bool has_high_vb = false;
  uint8_t phys_to_d3d[kMetalVertexBufferSlots];
  for (uint32_t m = 0; m < kMetalVertexBufferSlots; m++) phys_to_d3d[m] = (uint8_t)m;

  uint32_t vb_used_mask = 0;
  uint32_t vb_per_vertex_mask = 0;
  if (a->num_elements) {
    auto *els = reinterpret_cast<const d3dmtl_input_element *>((uintptr_t)a->elements);
    bool used_phys[kMetalVertexBufferSlots] = {};
    int8_t d3d_to_phys[D3DMTL_MAX_VERTEX_BUFFERS];
    memset(d3d_to_phys, -1, sizeof(d3d_to_phys));
    for (uint32_t k = 0; k < a->num_elements; k++) {
      if (els[k].slot < kMetalVertexBufferSlots) {
        used_phys[els[k].slot] = true;
        d3d_to_phys[els[k].slot] = (int8_t)els[k].slot;
      }
    }
    for (uint32_t k = 0; k < a->num_elements; k++) {
      const uint32_t s = els[k].slot;
      if (s >= kMetalVertexBufferSlots && s < D3DMTL_MAX_VERTEX_BUFFERS && d3d_to_phys[s] < 0) {
        for (uint32_t m = 0; m < kMetalVertexBufferSlots; m++) {
          if (!used_phys[m]) {
            used_phys[m] = true;
            phys_to_d3d[m] = (uint8_t)s;
            d3d_to_phys[s] = (int8_t)m;
            has_high_vb = true;
            break;
          }
        }
      }
    }
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    for (auto &in : inputs) {
      const d3dmtl_input_element *e = nullptr;
      for (uint32_t k = 0; k < a->num_elements && !e; k++)
        if (in.first == std::string(els[k].semantic) + std::to_string(els[k].semantic_index)) e = &els[k];
      if (!e || e->slot >= D3DMTL_MAX_VERTEX_BUFFERS || d3d_to_phys[e->slot] < 0) {

        NSUInteger attr = kStageInAttributeStart + in.second, buf = kVertexBufferBindPoint + kMetalVertexBufferSlots;
        int ct = input_component_type(use_vs, use_vs_size, in.first);
        vd.attributes[attr].format = ct == 1 ? MTLVertexFormatUInt4 : ct == 2 ? MTLVertexFormatInt4 : MTLVertexFormatFloat4;
        vd.attributes[attr].offset = 0;
        vd.attributes[attr].bufferIndex = buf;
        vd.layouts[buf].stride = MTLBufferLayoutStrideDynamic;
        vd.layouts[buf].stepFunction = MTLVertexStepFunctionConstant;
        vd.layouts[buf].stepRate = 0;
        manifest_attrs.push_back({(uint8_t)attr, (uint8_t)buf, (uint8_t)MTLVertexStepFunctionConstant, 0,
                                  (uint32_t)vd.attributes[attr].format, 0, 0});
        static std::atomic<int> logged{0};
        if (logged++ < 20) BLOG("vertex shader input %s is not in the input layout: reads 0 (type %d)", in.first.c_str(), ct);
        continue;
      }
      NSUInteger attr = kStageInAttributeStart + in.second, buf = kVertexBufferBindPoint + (NSUInteger)d3d_to_phys[e->slot];
      vb_used_mask |= (1u << (uint32_t)d3d_to_phys[e->slot]);
      uint32_t eff_vfmt = e->vertex_format;
      if (vtx_norm_applied) {
        if (conf_sc || e->dxgi_format == 25u || e->dxgi_format == 88u) {
          uint8_t nk = 0, nc = 0;
          bool bgra = false;
          uint32_t uf = vtx_norm_unorm_mtl_format(eff_vfmt, e->dxgi_format, &nk, &nc, &bgra);
          if (nk) eff_vfmt = uf;
        }
      }
      vd.attributes[attr].format = (MTLVertexFormat)eff_vfmt;
      vd.attributes[attr].offset = e->offset;
      vd.attributes[attr].bufferIndex = buf;
      vd.layouts[buf].stride = MTLBufferLayoutStrideDynamic;
      if (e->per_instance && collapsed_inst_mult > 1 && e->step_rate == 0) {
        vd.layouts[buf].stepFunction = MTLVertexStepFunctionConstant;
        vd.layouts[buf].stepRate = 0;
      } else {
        vd.layouts[buf].stepFunction = e->per_instance ? MTLVertexStepFunctionPerInstance : MTLVertexStepFunctionPerVertex;
        if (e->per_instance) {
          const uint64_t sr = e->step_rate == 0 ? 0xffffffffull : (uint64_t)e->step_rate * collapsed_inst_mult;
          vd.layouts[buf].stepRate = (NSUInteger)std::min<uint64_t>(sr, 0xffffffffull);
        } else {
          vd.layouts[buf].stepRate = 1;
          vb_per_vertex_mask |= (1u << (uint32_t)d3d_to_phys[e->slot]);
        }
      }
      manifest_attrs.push_back({(uint8_t)attr, (uint8_t)buf, (uint8_t)vd.layouts[buf].stepFunction, 0,
                                (uint32_t)vd.attributes[attr].format, (uint32_t)e->offset,
                                (uint32_t)vd.layouts[buf].stepRate});
    }
    rpd.vertexDescriptor = vd;
  }
  rpd.rasterSampleCount = metal_sample_count(d->mtl, a->sample_count);
  const bool remap_inh = rt_remap_pso_on();
  if (remap_inh) rpd.colorAttachmentMappingState = MTL4LogicalToPhysicalColorAttachmentMappingStateInherited;
  dual_source_single_target(rpd);
  rpd.inputPrimitiveTopology = use_stream_out ? MTLPrimitiveTopologyClassUnspecified : (MTLPrimitiveTopologyClass)a->topology_class;
  if ((use_stream_out && so_no_raster) || (sample_mask_kills_all && !use_stream_out)) rpd.rasterizationEnabled = NO;
  if (gfx_null_ps && !gfx_any_rt && !ds.depth_enable && !ds.stencil_enable) rpd.rasterizationEnabled = NO;

  bool used_dsb_fallback = false;
  std::string fb_pso_key;
  static std::mutex &fb_pso_mu = *new std::mutex;
  static std::unordered_map<std::string, id<MTLRenderPipelineState>> &fb_pso_cache =
      *new std::unordered_map<std::string, id<MTLRenderPipelineState>>;
  if (!use_stream_out && !ps_a64_fbf) {
    fb_pso_key.reserve(224);
    auto app_u = [&](uint64_t v) { fb_pso_key.append(reinterpret_cast<const char *>(&v), sizeof(v)); };
    app_u((uintptr_t)(__bridge void *)d->mtl);
    app_u((uintptr_t)(__bridge void *)vsLib);
    app_u((uintptr_t)(__bridge void *)psLib);
    app_u(vsName ? (uint64_t)[vsName hash] : 0ull);
    app_u(psName ? (uint64_t)[psName hash] : 0ull);
    app_u(((uint64_t)a->num_rts << 32) | ((uint64_t)rpd.rasterSampleCount << 16) |
          ((uint64_t)a->topology_class << 8) | ((uint64_t)dual_src << 3) | ((uint64_t)gfx_a2c << 2) |
          ((uint64_t)remap_inh << 1) | (uint64_t)(rpd.rasterizationEnabled ? 1u : 0u));
    for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++) {
      const d3dmtl_blend_rt &b = a->blend[i];
      uint64_t bv = ((uint64_t)a->rt_format[i] << 32) | ((uint64_t)a->rt_write_mask[i] << 24) |
                    ((uint64_t)float_zsub[i].mode << 16);
      uint64_t bv2 = 0;
      if (!gfx_null_ps && float_zsub[i].mode != 4u && b.enable && is_blendable_mtl_format(a->rt_format[i])) {
        bv |= (1ull << 63);
        bv2 = ((uint64_t)b.src) | ((uint64_t)b.dst << 8) | ((uint64_t)b.op << 16) |
              ((uint64_t)b.src_alpha << 24) | ((uint64_t)b.dst_alpha << 32) | ((uint64_t)b.op_alpha << 40);
      }
      app_u(bv);
      app_u(bv2);
    }
    for (const auto &ma : manifest_attrs) {
      app_u(((uint64_t)ma.attr << 56) | ((uint64_t)ma.buf << 48) | ((uint64_t)ma.step_fn << 40) |
            ((uint64_t)ma.format << 16) | (uint64_t)(ma.offset & 0xffffu));
      app_u((uint64_t)ma.step_rate);
    }
    std::lock_guard<std::mutex> g(fb_pso_mu);
    auto it = fb_pso_cache.find(fb_pso_key);
    if (it != fb_pso_cache.end()) pso = it->second;
  }
  struct PsoFlight {
    static std::mutex &mu() { static auto *m = new std::mutex; return *m; }
    static std::condition_variable &cv() { static auto *c = new std::condition_variable; return *c; }
    static std::unordered_set<std::string> &active() { static auto *s = new std::unordered_set<std::string>; return *s; }
    std::string k;
    bool owned = false;
    void acquire(const std::string &pk) {
      if (pk.empty()) return;
      k = pk;
      std::unique_lock<std::mutex> l(mu());
      cv().wait(l, [&] { return active().find(k) == active().end(); });
      active().insert(k);
      owned = true;
    }
    ~PsoFlight() {
      if (!owned) return;
      {
        std::lock_guard<std::mutex> l(mu());
        active().erase(k);
      }
      cv().notify_all();
    }
  } pso_flight;
  MTL4CompilerTaskOptions *task_opts = pso_task_options(d);
  if (!pso && !fb_pso_key.empty()) {
    pso_flight.acquire(fb_pso_key);
    std::lock_guard<std::mutex> g(fb_pso_mu);
    auto it = fb_pso_cache.find(fb_pso_key);
    if (it != fb_pso_cache.end()) pso = it->second;
  }
  if (!pso) {
    pso = compile_pso(d, &nserr, [&](id<MTL4Compiler> c, NSError **e) {
      return [c newRenderPipelineStateWithDescriptor:rpd compilerTaskOptions:task_opts error:e];
    });
    if (pso && !fb_pso_key.empty()) {
      std::lock_guard<std::mutex> g(fb_pso_mu);
      if (fb_pso_cache.size() < 16384) fb_pso_cache.emplace(fb_pso_key, pso);
    }
  }

  if (!pso && nserr && strstr(nserr.localizedDescription.UTF8String, "return type is void")) {
    rpd.rasterizationEnabled = NO;
    nserr = nil;
    pso = compile_pso(d, &nserr, [&](id<MTL4Compiler> c, NSError **e) {
      return [c newRenderPipelineStateWithDescriptor:rpd compilerTaskOptions:task_opts error:e];
    });
  }
  if (!pso && nserr && strstr(nserr.localizedDescription.UTF8String, "return type is not void")) {
    rpd.rasterizationEnabled = YES;
    nserr = nil;
    pso = compile_pso(d, &nserr, [&](id<MTL4Compiler> c, NSError **e) {
      return [c newRenderPipelineStateWithDescriptor:rpd compilerTaskOptions:task_opts error:e];
    });
  }

  if (!pso && nserr && strstr(nserr.localizedDescription.UTF8String, "required for blending")) {
    fallback_source1_all(rpd, 0);
    used_dsb_fallback = true;
    nserr = nil;
    pso = compile_pso(d, &nserr, [&](id<MTL4Compiler> c, NSError **e) {
      return [c newRenderPipelineStateWithDescriptor:rpd compilerTaskOptions:task_opts error:e];
    });
    if (pso) BLOG("graphics pipeline: dual-source blend factors without a second output (source 1 read as 1)");
  }
  if (!pso) {
    std::string e = nserr.localizedDescription.UTF8String;
    dump_i64(e, "gfx", {{a->vs, a->vs_size}, {a->ps, a->ps_size}});
    if (unsupported_feature(e) || a->skipped_stages) return placeholder_pso(&a->pso, e, "graphics");
    set_error(a->error, sizeof(a->error), std::string("render pipeline: ") + nserr.localizedDescription.UTF8String);
    return D3DMTL_E_INVALIDARG;
  }
  if (!vs_cache_key.empty() && !gfx_null_ps && (!a->ps || !ps_cache_key.empty())) {
    ManifestGfxDesc md = {};
    md.num_rts = (uint8_t)std::min<uint32_t>(a->num_rts, D3DMTL_MAX_RTS);
    md.alpha_to_coverage = gfx_a2c ? 1u : 0u;
    md.sample_count = (uint8_t)std::min<NSUInteger>(rpd.rasterSampleCount, 255);
    md.topology_class = (uint8_t)a->topology_class;
    md.rasterization_enabled = rpd.rasterizationEnabled ? 1u : 0u;
    md.rt_remap_inherited = remap_inh ? 1u : 0u;
    md.dual_source_fallback = used_dsb_fallback ? 1u : 0u;
    for (uint32_t i = 0; i < md.num_rts; i++) {
      md.rt_formats[i] = a->rt_format[i];
      md.rt_write_mask[i] = a->rt_write_mask[i];
      md.blend[i] = a->blend[i];
    }
    if (ps_a64_fbf) {
      if (md.num_rts == 0) md.num_rts = 1;
      md.rt_formats[0] = (uint32_t)MTLPixelFormatRG32Uint;
      md.rt_write_mask[0] = 0xFu;
      md.blend[0].enable = 0;
    }
    manifest_record_graphics(d, vs_cache_key, ps_cache_key, md, manifest_attrs);
  }
  auto *P = new GraphicsPipeline;
  P->pso = pso;
  if (conf_sc) {
    auto fv = std::make_shared<PsoFormatVariants>();
    fv->rpd_template = [rpd copy];
    fv->vb_used_mask = vb_used_mask;
    P->fmt_variants = std::move(fv);
  }
  P->writes_uav = use_stream_out || dxil_declares_uav(use_vs, use_vs_size) ||
                  (a->ps && dxil_declares_uav((const void *)(uintptr_t)a->ps, a->ps_size));
  P->vs_reads = dxil_declares_resource(use_vs, use_vs_size);
  P->has_ps = (a->ps != 0);
  P->samples = rpd.rasterSampleCount;
  P->has_high_vb = has_high_vb;
  memcpy(P->vb_phys_to_d3d, phys_to_d3d, sizeof(phys_to_d3d));
  P->rt_remap_inherited = remap_inh;
  P->gs_inst_mult = collapsed_inst_mult;
  P->ib_strip_cut = a->ib_strip_cut_value;
  if (use_stream_out && so_rs_info) {
    P->stream_out = true;
    P->so_no_raster = so_no_raster;
    P->so_cb_offset = so_rs_info->cb_offset;
    P->so_vid_srv_offset = so_rs_info->vid_srv_offset;
    P->so_per_vertex_vb_mask = vb_per_vertex_mask;
    memcpy(P->so_uav_offset, so_rs_info->uav_offset, sizeof(P->so_uav_offset));
    P->so_static_offset = so_rs_info->static_offset;
    P->so_static_va = rs->static_table ? rs->static_table.gpuAddress : 0;
    P->so_orig_size = so_rs_info->orig_size;
    P->so_top_size = so_rs_info->total_size;
    memcpy(P->so_strides, so_resolved_strides, sizeof(P->so_strides));
    BLOG("stream output PSO: %u entries, strides %u/%u/%u/%u (top %u B, cb @%u)",
         a->num_so_entries, P->so_strides[0], P->so_strides[1], P->so_strides[2], P->so_strides[3],
         P->so_top_size, P->so_cb_offset);
  }
  if (sc_rs_info && !use_stream_out) {
    P->uses_sidecar = true;
    P->sc_layout = sc_rs_info->layout;
  }
  P->vrs_outputs_depth = ps_outputs_depth;
  P->vrs_baked = vrs_baked;
  P->vrs_prim_row = vrs_prim_row;
  if (conf_sc && a->ps && rs && !use_stream_out && !ps_outputs_depth && !vrs_baked && !ps_a64_fbf && !any_lop && !any_fzsub && !dual_src) {
    auto vs = std::make_shared<VrsLazyState>();
    vs->is_mesh_pipe = false;
    vs->also_vpd = (vpd_rs_info != nullptr);
    vs->ps_a2c = ps_a2c_g;
    vs->eff_sample_mask = eff_sample_mask;
    vs->rt_sc = ps_rt_sc;
    memcpy(vs->rt_kinds, ps_rt_kinds, 8);
    vs->ps_int_rt = ps_int_rt;
    vs->prim_row = vrs_prim_row;
    vs->prim_col = vrs_prim_col;
    vs->rs = rs;
    vs->ps_src.assign((const uint8_t *)use_ps, (const uint8_t *)use_ps + use_ps_size);
    vs->rpd = [rpd copy];
    P->vrs_state = std::move(vs);
  }
  if (conf_sc && gfx_null_ps && gfx_eff_mask == gfx_full_mask && a->topology_class == 3u && a->depth_stencil.depth_enable && !use_stream_out) {
    const uint32_t fvp = a->view_instance_count > 0u ? (uint32_t)a->view_vp[0] : 0u;
    P->db_emu_state = depth_bias_make_state(rpd, fvp);
  }
  if (conf_sc && !use_gs_emu && !a->ms && !use_stream_out && !collapsed_gs && use_vs && use_vs_size && vs_rs && a->topology_class == 3u) {
    P->vp_reach_state = viewport_reach_make_state(rpd, vs_rs, use_vs, use_vs_size, a->topology_class);
  }
  P->centered_msaa = centered_msaa;
  P->forced_sample_count = (uint8_t)forced_sc;
  P->storage_sample_count = (uint8_t)storage_sc;
  if (conf_sc && !sample_mask_kills_all && !use_stream_out && a->ps && rs) {
    const bool ps_sidx = dxil_ps_uses_sample_index(ps_chk_p, ps_chk_n);
    const bool want_cov_tir = (forced_sc >= 4u && storage_sc == 1u && dxil_ps_uses_coverage_input(use_ps, use_ps_size));
    const bool want_msaa8_uav_pix =
        ps_has_uav_w && !ps_sidx && ((forced_sc == 8u && storage_sc == 1u) || (ps_rt_sc == 8u && ps_hw_sc == 4u));
    const bool want_msaa8_uav_smp = ps_has_uav_w && ps_sidx && (ps_rt_sc == 8u && ps_hw_sc == 4u);
    if (want_cov_tir || want_msaa8_uav_pix) {
      std::string tir_err;
      P->tir_state = tir_build_state(d, rs, want_msaa8_uav_pix ? 8u : forced_sc, rpd, nil, use_ps, use_ps_size,
                                     ps_int_rt, ps_rt_kinds, a, tir_err, want_msaa8_uav_pix);
      if (!P->tir_state && !tir_err.empty()) BERR("TIR gfx build: %s", tir_err.c_str());
    } else if (want_msaa8_uav_smp) {
      P->tir_state = tir_make_msaa8_sample_twopass();
    }
  }
  if (vpd_rs_info && !use_stream_out) {
    P->vpd_depth = true;
    P->vpd_cb_offset = vpd_rs_info->cb_offset;
    P->vpd_static_offset = vpd_rs_info->static_offset;
    P->vpd_static_va = rs->static_table ? rs->static_table.gpuAddress : 0;
    P->vpd_orig_size = vpd_rs_info->orig_size;
    P->vpd_top_size = vpd_rs_info->total_size;
    if (any_fzsub) {
      P->uses_float_blend = true;
      for (uint32_t i = 0; i < D3DMTL_MAX_RTS; i++) {
        const auto &fb = float_zsub[i];
        P->float_blend_rows[i][0] = (uint32_t)fb.op | ((uint32_t)fb.src << 8) | ((uint32_t)fb.dst << 16);
        P->float_blend_rows[i][1] = (uint32_t)fb.op_a | ((uint32_t)fb.src_a << 8) | ((uint32_t)fb.dst_a << 16);
        P->float_blend_rows[i][2] = (uint32_t)fb.write_mask;
        P->float_blend_rows[i][3] = 0u;
      }
    }
  }
  finish_graphics(d, a, P, vsName, psName);
  if (ps_a64_fbf) {
    P->rt_mask |= 1u;
    P->a64_fbf = true;
    P->a64_fbf_top = ps_fbf_top;
    P->a64_fbf_index = ps_fbf_idx;
    static std::atomic<int> logged{0};
    if (logged++ < 20)
      BLOG("64-bit atomic FBF enabled on graphics PSO #%u (%s, u%u/s%u top=%u idx=%d)",
           P->id, P->name.c_str(), ps_fbf_reg, ps_fbf_space, ps_fbf_top, ps_fbf_idx);
  }
  if (ps_a64_hsr && writes_none && !ds.depth_enable && !ds.stencil_enable) {
    P->a64_hsr = true;
    MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
    dsd.depthCompareFunction = MTLCompareFunctionGreaterEqual;
    dsd.depthWriteEnabled = YES;
    P->depth_stencil = [d->mtl newDepthStencilStateWithDescriptor:dsd];
    static std::atomic<int> logged{0};
    if (logged++ < 20) BLOG("64-bit atomic HSR enabled on graphics PSO #%u (%s)", P->id, P->name.c_str());
  }
  return D3DMTL_OK;
}

uint32_t pso_destroy(d3dmtl_handle_arg *a) {
  auto *P = reinterpret_cast<Pipeline *>((uintptr_t)a->handle);
  ps_spec_forget_pipeline(P);
  if (P && P->async) P->async->destroy_async();
  if (P) delete P->split_rt_hi;
  if (P) delete P->so_cull_companion;
  if (P) {
    for (uint8_t v = 1; v < P->vi_count && v < 4; v++) {
      if (P->vi_variants[v]) {
        delete P->vi_variants[v]->split_rt_hi;
        delete P->vi_variants[v]->so_cull_companion;
        delete P->vi_variants[v];
      }
    }
  }
  delete P;
  return D3DMTL_OK;
}

static int dxbc_shex_declares_uav(const uint8_t *p, uint64_t size, uint32_t parts, bool srv) {
  for (uint32_t i = 0; i < parts && 32 + 4ull * (i + 1) <= size; i++) {
    uint32_t off;
    memcpy(&off, p + 32 + 4 * i, 4);
    if (off + 8ull > size || (memcmp(p + off, "SHEX", 4) && memcmp(p + off, "SHDR", 4))) continue;
    uint32_t psize;
    memcpy(&psize, p + off + 4, 4);
    if (off + 8ull + psize > size || psize < 8) return -1;
    const uint8_t *q = p + off + 8;
    uint32_t len;
    memcpy(&len, q + 4, 4);
    if (len * 4ull > psize) return -1;
    for (uint32_t k = 2; k < len;) {
      uint32_t tok;
      memcpy(&tok, q + 4 * k, 4);
      const uint32_t op = tok & 0x7ff;
      uint32_t n = (tok >> 24) & 0x7f;
      if (op == 53) {
        if (k + 1 >= len) return -1;
        memcpy(&n, q + 4 * (k + 1), 4);
      }
      if (op >= 156 && op <= 158) return 1;
      if (srv && (op == 88 || op == 161 || op == 162)) return 1;
      if (!n) return -1;
      k += n;
    }
    return 0;
  }
  return -1;
}

static int dxbc_rdef_declares_uav(const uint8_t *p, uint64_t size, uint32_t parts, bool srv) {
  for (uint32_t i = 0; i < parts && 32 + 4ull * (i + 1) <= size; i++) {
    uint32_t off;
    memcpy(&off, p + 32 + 4 * i, 4);
    if (off + 8ull > size || memcmp(p + off, "RDEF", 4)) continue;
    uint32_t psize;
    memcpy(&psize, p + off + 4, 4);
    const uint8_t *q = p + off + 8;
    if (off + 8ull + psize > size || psize < 28) return -1;
    uint32_t count, roff;
    memcpy(&count, q + 8, 4);
    memcpy(&roff, q + 12, 4);
    const uint8_t minor = q[16], major = q[17];
    const uint32_t esize = major > 5 || (major == 5 && minor >= 1) ? 40 : 32;
    if ((uint64_t)roff + (uint64_t)count * esize > psize) return -1;
    for (uint32_t k = 0; k < count; k++) {
      uint32_t type;
      memcpy(&type, q + roff + k * esize + 4, 4);
      if (type == 4 || (type >= 6 && type != 7 && type <= 11)) return 1;
      if (srv && (type == 1 || type == 2 || type == 5 || type == 7)) return 1;
    }
    return 0;
  }
  return -1;
}

static bool dxil_declares(const void *ptr, uint64_t size, bool srv) {
  const uint8_t *p = (const uint8_t *)ptr;
  if (!p || size < 32 || memcmp(p, "DXBC", 4)) return true;
  uint32_t parts;
  memcpy(&parts, p + 28, 4);

  bool has_psv = false;
  for (uint32_t i = 0; i < parts && 32 + 4ull * (i + 1) <= size; i++) {
    uint32_t off;
    memcpy(&off, p + 32 + 4 * i, 4);
    if (off + 4ull <= size && !memcmp(p + off, "PSV0", 4)) has_psv = true;
  }
  if (!has_psv) {
    int r = dxbc_rdef_declares_uav(p, size, parts, srv);
    if (r < 0) r = dxbc_shex_declares_uav(p, size, parts, srv);
    if (r >= 0) return r == 1;
  }
  for (uint32_t i = 0; i < parts && 32 + 4ull * (i + 1) <= size; i++) {
    uint32_t off;
    memcpy(&off, p + 32 + 4 * i, 4);
    if (off + 8ull > size || memcmp(p + off, "PSV0", 4)) continue;
    uint32_t psize;
    memcpy(&psize, p + off + 4, 4);
    const uint8_t *q = p + off + 8, *end = q + psize;
    if (end > p + size || q + 4 > end) return true;
    uint32_t info;
    memcpy(&info, q, 4);
    q += 4 + info;
    if (q + 4 > end) return true;
    uint32_t count;
    memcpy(&count, q, 4);
    q += 4;
    if (!count) return false;
    if (q + 4 > end) return true;
    uint32_t esize;
    memcpy(&esize, q, 4);
    q += 4;
    if (esize < 16) return true;
    for (uint32_t k = 0; k < count; k++, q += esize) {
      if (q + esize > end) return true;
      uint32_t type;
      memcpy(&type, q, 4);
      if (type >= 6 && type <= 9) return true;
      if (srv && type >= 3 && type <= 5) return true;
    }
    return false;
  }
  return true;
}
bool dxil_declares_uav(const void *ptr, uint64_t size) { return dxil_declares(ptr, size, false); }
bool dxil_declares_resource(const void *ptr, uint64_t size) { return dxil_declares(ptr, size, true); }

std::string dxil_feature_text(const void *ptr, uint64_t size) {
  const uint8_t *p = (const uint8_t *)ptr;
  if (!p || size < 32 || memcmp(p, "DXBC", 4)) return "?";
  uint32_t parts;
  memcpy(&parts, p + 28, 4);
  std::string out;
  for (uint32_t i = 0; i < parts && 32 + 4ull * (i + 1) <= size; i++) {
    uint32_t off;
    memcpy(&off, p + 32 + 4 * i, 4);
    if (off + 8ull > size) continue;
    uint32_t len;
    memcpy(&len, p + off + 4, 4);
    const uint8_t *d = p + off + 8;
    if (off + 8ull + len > size) continue;
    if (!memcmp(p + off, "DXIL", 4) && len >= 4) {
      uint32_t ver;
      memcpy(&ver, d, 4);
      char b[32];
      snprintf(b, sizeof(b), "sm %u.%u", (ver >> 4) & 15, ver & 15);
      out += b;
    } else if (!memcmp(p + off, "SFI0", 4) && len >= 8) {
      uint64_t f;
      memcpy(&f, d, 8);
      const struct { uint64_t bit; const char *name; } names[] = {
          {0x1, "doubles"}, {0x20, "minprec"}, {0x4000, "wave-ops"}, {0x8000, "int64"}, {0x40000, "native16"},
          {0x400000, "atomic64-typed"}, {0x800000, "atomic64-groupshared"}, {0x2000000, "res-heap-index"},
          {0x8000000, "wave-mma"}};
      for (auto &n : names)
        if (f & n.bit) out += std::string(" ") + n.name;
    } else if (!memcmp(p + off, "PSV0", 4) && len >= 4 + 24) {
      uint32_t info_size, wmin, wmax;
      memcpy(&info_size, d, 4);
      if (info_size >= 24) {
        memcpy(&wmin, d + 4 + 16, 4);
        memcpy(&wmax, d + 4 + 20, 4);
        if (wmin || wmax != 0xffffffffu) {
          char b[48];
          snprintf(b, sizeof(b), " wave %u-%u", wmin, wmax);
          out += b;
        }
      }
    }
  }
  return out;
}

uint32_t pso_create_compute_now(d3dmtl_compute_pso_create *a) {
  Msc &m = msc();
  if (!m.ok) { set_error(a->error, sizeof(a->error), m.error); return D3DMTL_E_FAIL; }
  Device *d = dev(a->device);
  auto *rs = reinterpret_cast<RootSignature *>((uintptr_t)a->rootsig);
  std::string error;
  const bool cs_tbo_snap = d->uses_tbo_offset.load(std::memory_order_acquire);
  struct CsTboOvGuard {
    int prev;
    explicit CsTboOvGuard(bool v) : prev(g_tbo_override) { g_tbo_override = v ? 1 : 0; }
    ~CsTboOvGuard() { g_tbo_override = prev; }
  } cs_tbo_guard(cs_tbo_snap);
  id<MTLLibrary> lib = nil;
  NSString *name = nil;
  uint32_t threads[3] = {1, 1, 1};
  std::string cs_cache_key;
  const void *use_cs = (const void *)(uintptr_t)a->cs;
  size_t use_cs_size = a->cs_size;
  RootSignature *cs_rs = rs;
  RootSignature::SidecarRootSig *cs_sc_info = nullptr;
  std::vector<uint8_t> sc_cs_dxil, sc_cs_buf, sc_cs_buf2, sc_cs_fb, a64_cs_buf, cl_cs_buf;
  bool cs_has_coherent_loop = false;
  bool cs_cl_needs_sidecar = false;
  if (use_cs && use_cs_size && rs && conformance_sidecar_enabled()) {
    const bool want_dsc = dxil_needs_desc_sidecar(use_cs, use_cs_size);
    const bool want_smp = dxil_needs_sampler_sidecar(use_cs, use_cs_size);
    const bool want_fb = dxil_may_use_feedback(use_cs, use_cs_size);
    const bool want_a64_full = emulate_atomic64(d) && dxil_needs_a64_full(use_cs, use_cs_size);
    const bool want_cl = dxil_may_have_coherent_uav(use_cs, use_cs_size);
    if (want_dsc || want_smp || want_fb || want_a64_full || want_cl) {
      const void *sp = use_cs;
      size_t sn = use_cs_size;
      std::string sc_err;
      bool ok = true;
      if (is_dxbc_sm5(sp, sn)) {
        ok = dxbc_to_dxil(sp, sn, &sc_cs_dxil, sc_err);
        if (ok) { sp = sc_cs_dxil.data(); sn = sc_cs_dxil.size(); }
      }
      if (ok) {
        std::vector<SidecarTableMap> stabs;
        std::vector<SidecarStaticSamplerMap> sstats;
        build_sidecar_maps(rs, stabs, sstats);
        SidecarPatchInput scin{&stabs, &sstats, (uint32_t)metal_sample_count(d->mtl, 8)};
        bool any_sc = false;
        if (want_fb) {
          int fb_rep = 0;
          if (dxil_patch_feedback(sp, sn, scin, &sc_cs_fb, &fb_rep, sc_err)) {
            if (fb_rep > 0) {
              sp = sc_cs_fb.data();
              sn = sc_cs_fb.size();
              any_sc = true;
            }
          } else {
            BERR("feedback CS patch failed: %s", sc_err.c_str());
          }
        }
        if (want_dsc) {
          int sc_rep = 0;
          if (dxil_patch_desc_sidecar(sp, sn, scin, &sc_cs_buf, &sc_rep, sc_err) && sc_rep > 0) {
            sp = sc_cs_buf.data();
            sn = sc_cs_buf.size();
            any_sc = true;
          }
        }
        if (want_smp) {
          int smp_rep = 0;
          if (dxil_patch_sampler_sidecar(sp, sn, scin, &sc_cs_buf2, &smp_rep, sc_err) && smp_rep > 0) {
            sp = sc_cs_buf2.data();
            sn = sc_cs_buf2.size();
            any_sc = true;
          }
        }
        if (want_a64_full) {
          int a64_rep = 0;
          bool need_lock = false;
          std::string a64_err;
          if (dxil_emulate_i64_atomics_full(sp, sn, &a64_cs_buf, &a64_rep, &need_lock, a64_err)) {
            if (a64_rep > 0) {
              sp = a64_cs_buf.data();
              sn = a64_cs_buf.size();
              if (need_lock) any_sc = true;
              else { use_cs = sp; use_cs_size = sn; }
            }
          } else {
            BERR("atomic64 full CS patch failed: %s", a64_err.c_str());
          }
        }
        if (want_cl) {
          bool cl_loop = false, cl_sc = false, cl_mod = false;
          std::string cl_err;
          if (dxil_patch_coherent_loop(sp, sn, &cl_cs_buf, &cl_loop, &cl_sc, &cl_mod, cl_err)) {
            if (cl_loop) {
              cs_has_coherent_loop = true;
              cs_cl_needs_sidecar = cl_sc;
            }
            if (cl_mod) {
              sp = cl_cs_buf.data();
              sn = cl_cs_buf.size();
              if (cl_sc) any_sc = true;
              else { use_cs = sp; use_cs_size = sn; }
            }
          } else {
            BERR("coherent loop CS patch failed: %s", cl_err.c_str());
          }
        }
        if (any_sc && (cs_sc_info = get_sidecar_rootsig(rs, false)) != nullptr) {
          use_cs = sp;
          use_cs_size = sn;
          cs_rs = cs_sc_info->rs.get();
        }
      }
    }
  }
  if (!convert(d, cs_rs, use_cs, use_cs_size, IRShaderStageCompute, &lib, &name, error, threads,
               nullptr, nullptr, false, false, nullptr, false, nullptr, nullptr, nullptr, 0, &cs_cache_key)) {
    if (unsupported_feature(error)) return placeholder_pso(&a->pso, error, "compute");
    set_error(a->error, sizeof(a->error), "compute shader: " + error);
    return D3DMTL_E_INVALIDARG;
  }
  MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
  fd.library = lib;
  fd.name = name;
  MTL4ComputePipelineDescriptor *cpd = [MTL4ComputePipelineDescriptor new];
  cpd.computeFunctionDescriptor = fd;
  cpd.requiredThreadsPerThreadgroup = MTLSizeMake(threads[0], threads[1], threads[2]);
  if (((uint64_t)threads[0] * threads[1] * threads[2]) % 32 == 0)
    cpd.threadGroupSizeIsMultipleOfThreadExecutionWidth = YES;
  apply_compute_hints(cpd);
  NSError *nserr = nil;
  MTL4CompilerTaskOptions *task_opts = pso_task_options(d);
  id<MTLComputePipelineState> pso = compile_pso(d, &nserr, [&](id<MTL4Compiler> c, NSError **e) {
    return [c newComputePipelineStateWithDescriptor:cpd compilerTaskOptions:task_opts error:e];
  });
  if (!pso) {
    std::string e = nserr.localizedDescription.UTF8String;
    dump_i64(e, "cs", {{a->cs, a->cs_size}});
    if (unsupported_feature(e)) return placeholder_pso(&a->pso, e, "compute");
    set_error(a->error, sizeof(a->error), std::string("compute pipeline: ") + nserr.localizedDescription.UTF8String);
    return D3DMTL_E_INVALIDARG;
  }
  if (!cs_cache_key.empty()) manifest_record_compute(d, cs_cache_key, threads);
  auto *P = new Pipeline;
  P->compute = pso;
  P->threads = MTLSizeMake(threads[0], threads[1], threads[2]);
  P->cs_coherent_loop = cs_has_coherent_loop && (!cs_cl_needs_sidecar || cs_sc_info != nullptr);
  if (cs_sc_info) {
    P->uses_sidecar = true;
    P->sc_layout = cs_sc_info->layout;
  }
  memcpy(a->threads, threads, sizeof(threads));
  a->pso = (d3dmtl_handle)(uintptr_t)P;
  attach_tbo_compute(d, P, a, cs_tbo_snap);
  P->id = ++pso_counter;
  P->name = name.UTF8String;
  BLOG("compute PSO #%u %s, numthreads %u,%u,%u; %s; Metal: simd %lu, max threads %lu, threadgroup memory %lu B", P->id,
       name.UTF8String, threads[0], threads[1], threads[2], dxil_feature_text((const void *)(uintptr_t)a->cs, a->cs_size).c_str(),
       (unsigned long)pso.threadExecutionWidth, (unsigned long)pso.maxTotalThreadsPerThreadgroup,
       (unsigned long)pso.staticThreadgroupMemoryLength);
  snprintf(a->error, sizeof(a->error), "%s #%u", name.UTF8String, P->id);
  if (const char *want = getenv("D3D12MTL_TRACE_PS"); want && !strncmp(want, "h:", 2)) {
    uint64_t h = 1469598103934665603ull;
    for (uint64_t i = 0; i < a->cs_size; i++) h = (h ^ ((const uint8_t *)(uintptr_t)a->cs)[i]) * 1099511628211ull;
    if (strtoull(want + 2, nullptr, 16) == h) BERR("trace: PSO #%u root signature: %s", P->id, rs->text.c_str());
  }
  if (const char *want = getenv("D3D12MTL_TRACE_PS"); want && strncmp(want, "h:", 2) && strstr(a->error, want))
    BERR("trace: PSO #%u root signature: %s; static samplers:%s", P->id, rs->text.c_str(), rs->sampler_text.c_str());
  if (const char *want = getenv("D3D12MTL_PROBE_PSO"); want && !strncmp(want, "h:", 2)) {
    uint64_t h = 1469598103934665603ull;
    for (uint64_t i = 0; i < a->cs_size; i++) h = (h ^ ((const uint8_t *)(uintptr_t)a->cs)[i]) * 1099511628211ull;
    P->probe = strtoull(want + 2, nullptr, 16) == h;
  }
  std::string cddir = getenv("D3D12MTL_DUMP_DIR") ? std::string(getenv("D3D12MTL_DUMP_DIR")) : diag_shader_dump_dir();
  if (!cddir.empty()) {
    const char *dir = cddir.c_str();
    if (dump_match(name.UTF8String)) {
      std::string path = std::string(dir) + "/" + std::to_string(P->id) + "_" + name.UTF8String + ".cs.dxil";
      if (FILE *f = fopen(path.c_str(), "wb")) { fwrite((const void *)(uintptr_t)a->cs, 1, a->cs_size, f); fclose(f); }
    }
  }
  return D3DMTL_OK;
}

}

namespace d3d12mtl::backend {

bool dxil_declares_uav(const void *ptr, uint64_t size);

int async_pso_mode() {
  static const int m = [] {
    if (getenv("D3D12MTL_SYNC_PSO") && getenv("D3D12MTL_SYNC_PSO")[0] == '1') return 0;
    if (getenv("D3D12MTL_TRACE_PS") || getenv("D3D12MTL_SKIP_PS")) return 0;
    const char *e = getenv("D3D12MTL_ASYNC_PSO");
    return e ? atoi(e) : 1;
  }();
  return m;
}

std::atomic<uint64_t> g_async_psos{0}, g_async_late{0}, g_async_waits{0}, g_async_wait_us{0}, g_async_skips{0};

std::atomic<uint32_t> g_pso_in_flight{0};
uint32_t pso_in_flight() { return g_pso_in_flight.load(); }

namespace {

malloc_zone_t *pso_job_zone() {
  static malloc_zone_t *z = []() -> malloc_zone_t * {
    malloc_zone_t *zone = malloc_create_zone(0, 0);
    if (zone) malloc_set_zone_name(zone, "d3d12mtl.pso_jobs");
    return zone;
  }();
  return z;
}

void *pso_zone_alloc(size_t n) {
  malloc_zone_t *z = pso_job_zone();
  return z ? malloc_zone_malloc(z, n ? n : 1) : std::malloc(n ? n : 1);
}

void pso_zone_free(void *p) {
  if (!p) return;
  malloc_zone_t *z = pso_job_zone();
  if (z) malloc_zone_free(z, p);
  else std::free(p);
}

template <class T>
struct PsoZoneAllocator {
  using value_type = T;
  PsoZoneAllocator() noexcept = default;
  template <class U>
  constexpr PsoZoneAllocator(const PsoZoneAllocator<U> &) noexcept {}
  T *allocate(std::size_t n) {
    if (n > SIZE_MAX / sizeof(T)) throw std::bad_alloc();
    void *p = pso_zone_alloc(n * sizeof(T));
    if (!p) throw std::bad_alloc();
    return static_cast<T *>(p);
  }
  void deallocate(T *p, std::size_t) noexcept { pso_zone_free(p); }
  template <class U>
  bool operator==(const PsoZoneAllocator<U> &) const noexcept { return true; }
  template <class U>
  bool operator!=(const PsoZoneAllocator<U> &) const noexcept { return false; }
};

struct SharedShaderBlob;
using ShaderInternMap = std::unordered_multimap<
    uint64_t, std::weak_ptr<SharedShaderBlob>,
    std::hash<uint64_t>, std::equal_to<uint64_t>,
    PsoZoneAllocator<std::pair<const uint64_t, std::weak_ptr<SharedShaderBlob>>>>;

std::mutex &shader_intern_lock() { static auto *m = new std::mutex; return *m; }
ShaderInternMap &shader_intern_table() { static auto *t = new ShaderInternMap; return *t; }
std::atomic<uint32_t> g_pso_burst_peak{0};
std::atomic<uint64_t> g_shader_intern_hits{0}, g_shader_intern_misses{0};

uint64_t hash_shader_blob(const void *ptr, size_t size) {
  const auto *p = static_cast<const uint8_t *>(ptr);
  uint64_t h = 14695981039346656037ull ^ (uint64_t)size;
  size_t i = 0;
  for (; i + 8 <= size; i += 8) {
    uint64_t w;
    std::memcpy(&w, p + i, 8);
    h ^= w;
    h *= 1099511628211ull;
  }
  for (; i < size; i++) {
    h ^= p[i];
    h *= 1099511628211ull;
  }
  h ^= h >> 33;
  h *= 0xff51afd7ed558ccdull;
  h ^= h >> 33;
  return h;
}

struct SharedShaderBlob {
  uint8_t *data = nullptr;
  size_t size = 0;
  uint64_t hash = 0;
  bool in_table = false;

  SharedShaderBlob(const void *src, size_t sz, uint64_t h) : size(sz), hash(h) {
    if (sz) {
      data = static_cast<uint8_t *>(pso_zone_alloc(sz));
      if (!data) throw std::bad_alloc();
      std::memcpy(data, src, sz);
    }
  }
  ~SharedShaderBlob() {
    if (in_table) {
      std::lock_guard<std::mutex> g(shader_intern_lock());
      auto &t = shader_intern_table();
      auto range = t.equal_range(hash);
      for (auto it = range.first; it != range.second; ) {
        if (it->second.expired()) it = t.erase(it);
        else ++it;
      }
    }
    pso_zone_free(data);
  }
  SharedShaderBlob(const SharedShaderBlob &) = delete;
  SharedShaderBlob &operator=(const SharedShaderBlob &) = delete;
};

std::shared_ptr<SharedShaderBlob> intern_shader_blob(const void *ptr, size_t size) {
  if (!ptr || !size) return {};
  const uint64_t h = hash_shader_blob(ptr, size);
  {
    std::lock_guard<std::mutex> g(shader_intern_lock());
    auto &t = shader_intern_table();
    auto range = t.equal_range(h);
    for (auto it = range.first; it != range.second; ) {
      if (auto sp = it->second.lock()) {
        if (sp->size == size && std::memcmp(sp->data, ptr, size) == 0) {
          g_shader_intern_hits.fetch_add(1, std::memory_order_relaxed);
          return sp;
        }
        ++it;
      } else {
        it = t.erase(it);
      }
    }
  }
  auto fresh = std::allocate_shared<SharedShaderBlob>(PsoZoneAllocator<SharedShaderBlob>{}, ptr, size, h);
  {
    std::lock_guard<std::mutex> g(shader_intern_lock());
    auto &t = shader_intern_table();
    auto range = t.equal_range(h);
    for (auto it = range.first; it != range.second; ) {
      if (auto sp = it->second.lock()) {
        if (sp->size == size && std::memcmp(sp->data, ptr, size) == 0) {
          g_shader_intern_hits.fetch_add(1, std::memory_order_relaxed);
          return sp;
        }
        ++it;
      } else {
        it = t.erase(it);
      }
    }
    fresh->in_table = true;
    t.emplace(h, fresh);
    g_shader_intern_misses.fetch_add(1, std::memory_order_relaxed);
  }
  return fresh;
}

void on_pso_job_finished(bool drained) {
  static std::atomic<uint64_t> completed{0};
  const uint64_t n = completed.fetch_add(1, std::memory_order_relaxed) + 1;
  if (drained) {
    reclaim_pso_memory(true);
  } else if ((n & 4095u) == 0) {
    reclaim_pso_memory(false);
  }
}

void run_async_job(const std::shared_ptr<AsyncPso> &st) {
  std::function<Pipeline *()> fn;
  {
    std::lock_guard<std::mutex> g(st->m);
    if (st->state != AsyncPso::Queued) return;
    st->state = AsyncPso::Running;
    fn = std::move(st->create);
  }
  Pipeline *real = nullptr;
  try {
    @autoreleasepool { real = fn(); }
  } catch (const std::exception &e) {
    BERR("async PSO exception: %s", e.what());
  } catch (...) {
    BERR("async PSO unknown exception");
  }
  fn = nullptr;
  bool kill = false;
  {
    std::lock_guard<std::mutex> g(st->m);
    if (st->destroy_on_done) {
      kill = true;
    } else {
      st->real.store(real, std::memory_order_release);
    }
    st->state = AsyncPso::Done;
    st->cv.notify_all();
  }
  const uint32_t prev_in_flight = g_pso_in_flight.fetch_sub(1, std::memory_order_acq_rel);
  if (kill) delete real;
  on_pso_job_finished(prev_in_flight == 1);
}

class PsoPool;
PsoPool &pso_pool();

class PsoPool {
public:
  bool is_stopping() const { return stopping_.load(std::memory_order_acquire); }
  void shutdown() {
    std::vector<pthread_t> to_join;
    std::deque<std::shared_ptr<AsyncPso>, PsoZoneAllocator<std::shared_ptr<AsyncPso>>> dropped;
    std::deque<std::shared_ptr<AsyncPso>, PsoZoneAllocator<std::shared_ptr<AsyncPso>>> dropped_urgent;
    {
      std::lock_guard<std::mutex> g(m_);
      if (stopping_.load(std::memory_order_relaxed)) return;
      stopping_.store(true, std::memory_order_release);
      dropped.swap(jobs_);
      dropped_urgent.swap(urgent_jobs_);
      to_join.swap(threads_);
      if (has_urgent_thread_) {
        to_join.push_back(urgent_thread_);
        has_urgent_thread_ = false;
      }
    }
    auto cancel_deque = [](auto &q) {
      for (auto &st : q) {
        std::lock_guard<std::mutex> lg(st->m);
        if (st->state == AsyncPso::Queued) {
          st->create = nullptr;
          st->state = AsyncPso::Done;
          st->cv.notify_all();
          g_pso_in_flight.fetch_sub(1, std::memory_order_relaxed);
        }
      }
    };
    cancel_deque(dropped_urgent);
    cancel_deque(dropped);
    cv_.notify_all();
    urgent_cv_.notify_all();
    for (pthread_t t : to_join) pthread_join(t, nullptr);
  }
  uint32_t enqueue(std::shared_ptr<AsyncPso> st) {

    msc();
    std::lock_guard<std::mutex> g(m_);
    if (stopping_.load(std::memory_order_relaxed)) return 0;
    if (threads_.empty()) {
      unsigned max_workers = 6u;
      uint64_t mem_bytes = 0;
      size_t mem_sz = sizeof(mem_bytes);
      if (sysctlbyname("hw.memsize", &mem_bytes, &mem_sz, nullptr, 0) == 0 && mem_bytes > 0 &&
          mem_bytes <= (16ull << 30)) {
        max_workers = 4u;
      }
      unsigned n = std::max(2u, std::min(max_workers, std::thread::hardware_concurrency() / 2));
      if (const char *e = getenv("D3D12MTL_PSO_THREADS")) n = std::max(1, atoi(e));
      num_workers_ = n;

      pthread_attr_t attr;
      pthread_attr_init(&attr);
      pthread_attr_setstacksize(&attr, 8u * 1024u * 1024u);
      for (unsigned i = 0; i < n; i++) {
        pthread_t tid{};
        if (pthread_create(&tid, &attr, &PsoPool::worker_entry, this) == 0)
          threads_.push_back(tid);
      }
      pthread_attr_destroy(&attr);
      static std::once_flag atexit_once;
      std::call_once(atexit_once, [] {
        pso_qos_set_wake_callback([] { pso_pool().notify_qos_change(); });
        std::atexit([] { pso_pool().shutdown(); });
      });
    }
    uint32_t in_flight = ++g_pso_in_flight;
    uint32_t pk = g_pso_burst_peak.load(std::memory_order_relaxed);
    while (in_flight > pk && !g_pso_burst_peak.compare_exchange_weak(pk, in_flight, std::memory_order_relaxed)) {}
    jobs_.push_back(std::move(st));
    cv_.notify_one();
    return in_flight;
  }
  void promote_urgent(const std::shared_ptr<AsyncPso> &st) {
    if (!st) return;
    {
      std::lock_guard<std::mutex> lg(st->m);
      if (st->state != AsyncPso::Queued) return;
    }
    std::lock_guard<std::mutex> g(m_);
    if (stopping_.load(std::memory_order_relaxed)) return;
    if (!has_urgent_thread_) {
      pthread_attr_t attr;
      pthread_attr_init(&attr);
      pthread_attr_setstacksize(&attr, 8u * 1024u * 1024u);
      if (pthread_create(&urgent_thread_, &attr, &PsoPool::urgent_worker_entry, this) == 0)
        has_urgent_thread_ = true;
      pthread_attr_destroy(&attr);
    }
    urgent_jobs_.push_back(st);
    urgent_cv_.notify_one();
    cv_.notify_one();
  }
  void shrink_if_empty() {
    std::lock_guard<std::mutex> g(m_);
    if (jobs_.empty()) {
      decltype(jobs_) empty;
      jobs_.swap(empty);
    }
    if (urgent_jobs_.empty()) {
      decltype(urgent_jobs_) empty;
      urgent_jobs_.swap(empty);
    }
  }
  void drain_device(uint64_t dev_h) {
    std::vector<std::shared_ptr<AsyncPso>> cancelled;
    {
      std::unique_lock<std::mutex> l(m_);
      auto erase_dev = [&](auto &q) {
        for (auto it = q.begin(); it != q.end(); ) {
          if ((*it)->dev_handle == dev_h) {
            cancelled.push_back(std::move(*it));
            it = q.erase(it);
          } else {
            ++it;
          }
        }
      };
      erase_dev(urgent_jobs_);
      erase_dev(jobs_);
    }
    for (auto &st : cancelled) {
      std::lock_guard<std::mutex> lg(st->m);
      if (st->state == AsyncPso::Queued) {
        st->create = nullptr;
        st->state = AsyncPso::Done;
        st->cv.notify_all();
        g_pso_in_flight.fetch_sub(1, std::memory_order_relaxed);
      }
    }
    std::unique_lock<std::mutex> l(m_);
    idle_cv_.wait(l, [&] { return running_ == 0; });
  }
  unsigned worker_count() const { return num_workers_; }
  void notify_qos_change() {
    std::lock_guard<std::mutex> g(m_);
    cv_.notify_all();
  }
private:
  static void *worker_entry(void *arg) {
    static_cast<PsoPool *>(arg)->worker_loop();
    return nullptr;
  }
  static void *urgent_worker_entry(void *arg) {
    static_cast<PsoPool *>(arg)->urgent_worker_loop();
    return nullptr;
  }
  void urgent_worker_loop() {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
    pthread_setname_np("d3d12mtl.pso.urgent");
    for (;;) {
      std::shared_ptr<AsyncPso> job;
      {
        std::unique_lock<std::mutex> l(m_);
        urgent_cv_.wait(l, [&] { return stopping_.load(std::memory_order_relaxed) || !urgent_jobs_.empty(); });
        if (stopping_.load(std::memory_order_relaxed)) break;
        job = std::move(urgent_jobs_.front());
        urgent_jobs_.pop_front();
        running_++;
      }
      run_async_job(job);
      {
        std::lock_guard<std::mutex> l(m_);
        if (--running_ == 0) idle_cv_.notify_all();
      }
    }
  }
  void worker_loop() {

    PsoQosTier last_tier = PsoQosTier::Utility;
    const unsigned ecore_cap = pso_qos_ecore_limit();
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    pthread_setname_np("d3d12mtl.pso");
    for (;;) {
      std::shared_ptr<AsyncPso> job;
      bool was_urgent = false;
      {
        std::unique_lock<std::mutex> l(m_);
        cv_.wait(l, [&] {
          if (stopping_.load(std::memory_order_relaxed)) return true;
          if (!urgent_jobs_.empty()) return true;
          if (jobs_.empty()) return false;
          if (pso_qos_current_tier() == PsoQosTier::Background && bg_running_ >= ecore_cap) return false;
          return true;
        });
        if (stopping_.load(std::memory_order_relaxed)) break;
        if (!urgent_jobs_.empty()) {
          job = std::move(urgent_jobs_.front());
          urgent_jobs_.pop_front();
          was_urgent = true;
        } else {
          job = std::move(jobs_.front());
          jobs_.pop_front();
          bg_running_++;
        }
        running_++;
      }
      if (was_urgent) {
        if (last_tier != PsoQosTier::Burst) {
          pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
          last_tier = PsoQosTier::Burst;
        }
      } else {
        pso_qos_apply_worker(&last_tier);
      }
      run_async_job(job);
      {
        std::lock_guard<std::mutex> l(m_);
        if (!was_urgent && bg_running_ > 0) --bg_running_;
        if (--running_ == 0) idle_cv_.notify_all();
        if (!jobs_.empty()) cv_.notify_one();
      }
    }
  }
  std::mutex m_;
  std::condition_variable cv_;
  std::condition_variable urgent_cv_;
  std::condition_variable idle_cv_;
  std::deque<std::shared_ptr<AsyncPso>, PsoZoneAllocator<std::shared_ptr<AsyncPso>>> jobs_;
  std::deque<std::shared_ptr<AsyncPso>, PsoZoneAllocator<std::shared_ptr<AsyncPso>>> urgent_jobs_;
  std::vector<pthread_t> threads_;
  pthread_t urgent_thread_{};
  bool has_urgent_thread_ = false;
  std::atomic<bool> stopping_{false};
  unsigned num_workers_ = 0;
  uint32_t running_ = 0;
  uint32_t bg_running_ = 0;
};
PsoPool &pso_pool() { static PsoPool &p = *new PsoPool; return p; }

Pipeline *start_async(uint64_t dev_handle, std::function<Pipeline *()> create, bool writes_uav) {
  if (pso_pool().is_stopping()) return create();
  auto st = std::make_shared<AsyncPso>();
  st->dev_handle = dev_handle;
  st->create = std::move(create);
  const uint64_t async_seq = ++g_async_psos;
  uint32_t in_flight = pso_pool().enqueue(st);
  if (in_flight == 0) return st->create ? st->create() : nullptr;
  pso_qos_note_enqueue(dev(dev_handle), in_flight);
  static const int grace_ms = getenv("D3D12MTL_PSO_GRACE_MS") ? atoi(getenv("D3D12MTL_PSO_GRACE_MS")) : 8;
  const int eff_grace = (in_flight > 1) ? 0 : ((async_seq <= 2 && grace_ms > 0) ? std::max(grace_ms, 500) : grace_ms);

  if (eff_grace > 0 && in_flight <= pso_pool().worker_count()) {
    std::unique_lock<std::mutex> l(st->m);
    if (st->cv.wait_for(l, std::chrono::milliseconds(eff_grace), [&] { return st->state == AsyncPso::Done; }))
      return st->real.load(std::memory_order_acquire);
  }
  if (g_async_late++ == 0) BLOG("pipelines compile in the background (not ready within %d ms: the first command list using one waits)", grace_ms);
  auto *P = new Pipeline;
  P->placeholder = true;
  P->writes_uav = writes_uav;
  P->name = "(compiling)";
  P->async = st;
  return P;
}
}

void pso_pool_drain_device(Device *d) {
  if (d) pso_pool().drain_device((uint64_t)(uintptr_t)d);
}

void reclaim_pso_memory(bool drained) {
  if (pso_pool().is_stopping()) return;
  bool should_relief = !drained;
  if (drained) {
    {
      std::lock_guard<std::mutex> g(shader_intern_lock());
      auto &t = shader_intern_table();
      for (auto it = t.begin(); it != t.end(); ) {
        if (it->second.expired()) it = t.erase(it);
        else ++it;
      }
      if (t.empty()) ShaderInternMap().swap(t);
    }
    pso_pool().shrink_if_empty();
    const uint32_t peak = g_pso_burst_peak.exchange(0, std::memory_order_acq_rel);
    if (peak >= 512) {
      evict_mem_lib_cache_pressure();
      const uint64_t hits = g_shader_intern_hits.exchange(0, std::memory_order_relaxed);
      const uint64_t misses = g_shader_intern_misses.exchange(0, std::memory_order_relaxed);
      BLOG("PSO burst drained (peak %u in-flight; shader intern %llu hits / %llu unique); reclaiming memory",
           peak, (unsigned long long)hits, (unsigned long long)misses);
    }
    should_relief = (peak >= 64);
  }
  if (!should_relief) return;
  static std::atomic<bool> trim_busy{false};
  if (!trim_busy.exchange(true, std::memory_order_acq_rel)) {
    dispatch_async(dispatch_get_global_queue(
        pso_qos_ecore_housekeeping_enabled() ? QOS_CLASS_BACKGROUND : QOS_CLASS_UTILITY, 0), ^{
      if (malloc_zone_t *z = pso_job_zone()) malloc_zone_pressure_relief(z, 0);
      malloc_zone_pressure_relief(nullptr, 0);
      trim_busy.store(false, std::memory_order_release);
    });
  }
}

Pipeline *AsyncPso::wait() {
  std::function<Pipeline *()> fn;
  {
    std::unique_lock<std::mutex> l(m);
    if (state == Queued && pthread_get_stacksize_np(pthread_self()) >= (4u << 20)) {
      state = Running;
      fn = std::move(create);
    } else {
      cv.wait(l, [&] { return state == Done; });
      return real.load(std::memory_order_acquire);
    }
  }
  Pipeline *r = nullptr;
  try {
    @autoreleasepool { r = fn(); }
  } catch (const std::exception &e) {
    BERR("inline PSO exception: %s", e.what());
  } catch (...) {
    BERR("inline PSO unknown exception");
  }
  fn = nullptr;
  bool kill = false;
  {
    std::lock_guard<std::mutex> g(m);
    if (destroy_on_done) {
      kill = true;
    } else {
      real.store(r, std::memory_order_release);
    }
    state = Done;
    cv.notify_all();
  }
  const uint32_t prev_in_flight = g_pso_in_flight.fetch_sub(1, std::memory_order_acq_rel);
  on_pso_job_finished(prev_in_flight == 1);
  if (kill) { delete r; return nullptr; }
  return r;
}

void AsyncPso::destroy_async() {
  Pipeline *r = nullptr;
  bool cancelled_queued = false;
  {
    std::unique_lock<std::mutex> l(m);
    if (state == Queued) {
      create = nullptr;
      state = Done;
      cancelled_queued = true;
      cv.notify_all();
    } else if (state == Running) {
      destroy_on_done = true;
      cv.wait(l, [&] { return state == Done; });
      r = real.exchange(nullptr, std::memory_order_acq_rel);
    } else {
      r = real.exchange(nullptr, std::memory_order_acq_rel);
    }
  }
  if (cancelled_queued) {
    const uint32_t prev_in_flight = g_pso_in_flight.fetch_sub(1, std::memory_order_acq_rel);
    on_pso_job_finished(prev_in_flight == 1);
  }
  delete r;
}

void pso_promote_if_pending(Pipeline *p) {
  if (!p || !p->async || p->async->ready()) return;
  pso_pool().promote_urgent(p->async);
}

Pipeline *resolve_pso(Pipeline *p, bool can_skip) {
  if (!p || !p->async) return p;
  if (Pipeline *r = p->async->ready()) return r;
  if (can_skip && async_pso_mode() == 2) {
    g_async_skips++;
    return p;
  }
  double t0 = CACurrentMediaTime();
  if (pthread_get_stacksize_np(pthread_self()) < (4u << 20))
    pso_pool().promote_urgent(p->async);
  Pipeline *r = p->async->wait();
  g_async_waits++;
  g_async_wait_us += (uint64_t)((CACurrentMediaTime() - t0) * 1e6);
  return r ? r : p;
}

uint32_t pso_create_graphics(d3dmtl_graphics_pso_create *a) {
  if (!async_pso_mode()) return pso_create_graphics_now(a);

  struct Job {
    d3dmtl_graphics_pso_create args;
    std::shared_ptr<SharedShaderBlob> vs, ps, gs, hs, ds, as, ms;
    std::vector<d3dmtl_input_element, PsoZoneAllocator<d3dmtl_input_element>> elems;
    std::vector<d3dmtl_so_entry, PsoZoneAllocator<d3dmtl_so_entry>> so_entries;
  };
  auto job = std::allocate_shared<Job>(PsoZoneAllocator<Job>{});
  job->args = *a;
  auto take = [](uint64_t ptr, uint64_t size, std::shared_ptr<SharedShaderBlob> &b) -> uint64_t {
    if (!ptr || !size) return 0;
    b = intern_shader_blob((const void *)(uintptr_t)ptr, (size_t)size);
    return b ? (uint64_t)(uintptr_t)b->data : 0;
  };
  job->args.vs = take(a->vs, a->vs_size, job->vs);
  job->args.ps = take(a->ps, a->ps_size, job->ps);
  job->args.gs = take(a->gs, a->gs_size, job->gs);
  job->args.hs = take(a->hs, a->hs_size, job->hs);
  job->args.ds = take(a->ds, a->ds_size, job->ds);
  job->args.as = take(a->as, a->as_size, job->as);
  job->args.ms = take(a->ms, a->ms_size, job->ms);
  if (a->elements && a->num_elements) {
    auto *e = (const d3dmtl_input_element *)(uintptr_t)a->elements;
    job->elems.assign(e, e + a->num_elements);
    job->args.elements = (uint64_t)(uintptr_t)job->elems.data();
  }
  if (a->so_entries && a->num_so_entries) {
    auto *se = (const d3dmtl_so_entry *)(uintptr_t)a->so_entries;
    job->so_entries.assign(se, se + a->num_so_entries);
    job->args.so_entries = (uint64_t)(uintptr_t)job->so_entries.data();
  }
  const bool uav = (a->num_so_entries != 0) ||
                   (a->vs && dxil_declares_uav((const void *)(uintptr_t)a->vs, a->vs_size)) ||
                   (a->ps && dxil_declares_uav((const void *)(uintptr_t)a->ps, a->ps_size)) ||
                   (a->gs && dxil_declares_uav((const void *)(uintptr_t)a->gs, a->gs_size)) ||
                   (a->hs && dxil_declares_uav((const void *)(uintptr_t)a->hs, a->hs_size)) ||
                   (a->ds && dxil_declares_uav((const void *)(uintptr_t)a->ds, a->ds_size)) ||
                   (a->as && dxil_declares_uav((const void *)(uintptr_t)a->as, a->as_size)) ||
                   (a->ms && dxil_declares_uav((const void *)(uintptr_t)a->ms, a->ms_size));
  Pipeline *P = start_async(a->device, [job]() -> Pipeline * {
    if (pso_create_graphics_now(&job->args) == D3DMTL_OK) return reinterpret_cast<Pipeline *>((uintptr_t)job->args.pso);
    return nullptr;
  }, uav);
  if (!P) {
    memcpy(a->error, job->args.error, sizeof(a->error));
    return D3DMTL_E_INVALIDARG;
  }
  a->pso = (d3dmtl_handle)(uintptr_t)P;
  if (!P->async) memcpy(a->error, job->args.error, sizeof(a->error));
  return D3DMTL_OK;
}

uint32_t pso_create_compute(d3dmtl_compute_pso_create *a) {
  if (!async_pso_mode()) return pso_create_compute_now(a);
  struct Job {
    d3dmtl_compute_pso_create args;
    std::shared_ptr<SharedShaderBlob> cs;
  };
  auto job = std::allocate_shared<Job>(PsoZoneAllocator<Job>{});
  job->args = *a;
  if (a->cs && a->cs_size) {
    job->cs = intern_shader_blob((const void *)(uintptr_t)a->cs, (size_t)a->cs_size);
    job->args.cs = job->cs ? (uint64_t)(uintptr_t)job->cs->data : 0;
  }
  Pipeline *P = start_async(a->device, [job]() -> Pipeline * {
    if (pso_create_compute_now(&job->args) == D3DMTL_OK) return reinterpret_cast<Pipeline *>((uintptr_t)job->args.pso);
    return nullptr;
  }, true);
  if (!P) {
    memcpy(a->error, job->args.error, sizeof(a->error));
    return D3DMTL_E_INVALIDARG;
  }
  a->pso = (d3dmtl_handle)(uintptr_t)P;
  if (!P->async) {
    memcpy(a->error, job->args.error, sizeof(a->error));
    memcpy(a->threads, job->args.threads, sizeof(a->threads));
  }
  return D3DMTL_OK;
}

void pso_manifest_load_existing(const std::shared_ptr<PsoArchiveState> &st) {
  if (!st || st->manifest_path.empty()) return;
  FILE *f = fopen(st->manifest_path.c_str(), "rb");
  if (!f) return;
  uint32_t hdr[2] = {};
  if (fread(hdr, 4, 2, f) != 2 || hdr[0] != kPsoManifestMagic || hdr[1] != kPsoManifestVer) {
    fclose(f);
    return;
  }
  std::lock_guard<std::mutex> g(st->manifest_lock);
  for (;;) {
    uint32_t len = 0;
    if (fread(&len, 4, 1, f) != 1 || len < 9 || len > 65536) break;
    uint64_t h = 0;
    if (fread(&h, 8, 1, f) != 1) break;
    if (fseeko(f, (off_t)(len - 8), SEEK_CUR) != 0) break;
    st->manifest_hashes.insert(h);
  }
  fclose(f);
}

void pso_manifest_flush_locked(const std::shared_ptr<PsoArchiveState> &st) {
  if (!st || st->manifest_path.empty()) return;
  std::vector<std::vector<uint8_t>> batch;
  {
    std::lock_guard<std::mutex> g(st->manifest_lock);
    if (st->manifest_pending.empty()) return;
    batch.swap(st->manifest_pending);
  }
  struct stat sb = {};
  const bool need_hdr = (stat(st->manifest_path.c_str(), &sb) != 0 || sb.st_size < 8);
  FILE *f = fopen(st->manifest_path.c_str(), need_hdr ? "wb" : "ab");
  if (!f) return;
  if (need_hdr) {
    uint32_t hdr[2] = {kPsoManifestMagic, kPsoManifestVer};
    fwrite(hdr, 4, 2, f);
  }
  for (const auto &rec : batch) fwrite(rec.data(), 1, rec.size(), f);
  fclose(f);
}

static bool prewarm_load_lib(id<MTLDevice> mtl, const std::string &dir, const std::string &key,
                             uint32_t want_stage, id<MTLLibrary> *out_lib, NSString **out_fn) {
  if (dir.empty() || key.empty()) return false;
  CacheEntry e;
  if (!cache_read(dir + "/" + key + ".bin", e) || (e.stage & kCacheStageMask) != want_stage) return false;
  dispatch_data_t data = dispatch_data_create(e.lib.data(), e.lib.size(), nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
  NSError *err = nil;
  id<MTLLibrary> lib = [mtl newLibraryWithData:data error:&err];
  if (!lib) return false;
  *out_lib = lib;
  *out_fn = @(e.fn.c_str());
  return true;
}

void pso_manifest_start_prewarm(id<MTLDevice> mtl, id<MTL4Compiler> plain_compiler,
                                const std::shared_ptr<PsoArchiveState> &st) {
  if (!mtl || !plain_compiler || !st || st->manifest_path.empty() || !st->capture_enabled.load(std::memory_order_acquire))
    return;
  if (const char *e = getenv("D3D12MTL_NO_PSO_PREWARM"); e && e[0] != '0') return;
  const std::string msc_dir = cache_dir();
  if (msc_dir.empty()) return;

  FILE *f = fopen(st->manifest_path.c_str(), "rb");
  if (!f) return;
  uint32_t hdr[2] = {};
  if (fread(hdr, 4, 2, f) != 2 || hdr[0] != kPsoManifestMagic || hdr[1] != kPsoManifestVer) {
    fclose(f);
    return;
  }
  struct RawRec { uint8_t kind; std::vector<uint8_t> payload; };
  auto records = std::make_shared<std::vector<RawRec>>();
  const size_t limit = (size_t)std::min<uint64_t>(st->max_psos, st->max_manifest);
  while (records->size() < limit) {
    uint32_t len = 0;
    if (fread(&len, 4, 1, f) != 1 || len < 9 || len > 65536) break;
    uint64_t h = 0;
    uint8_t kind = 0;
    if (fread(&h, 8, 1, f) != 1 || fread(&kind, 1, 1, f) != 1) break;
    std::vector<uint8_t> p(len - 9);
    if (!p.empty() && fread(p.data(), 1, p.size(), f) != p.size()) break;
    records->push_back({kind, std::move(p)});
  }
  fclose(f);
  if (records->empty()) return;

  st->prewarm_total.store(records->size(), std::memory_order_relaxed);
  const bool sync_mode = getenv("D3D12MTL_PSO_PREWARM_SYNC") && getenv("D3D12MTL_PSO_PREWARM_SYNC")[0] == '1';

  auto run = [mtl, plain_compiler, st, records, msc_dir, sync_mode]() {
    if (!sync_mode) pso_qos_pin_ecore("d3d12mtl.prewarm");
    @autoreleasepool {
      const double t0 = CACurrentMediaTime();
      const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
      const unsigned cap = sync_mode ? std::min(4u, std::max(1u, hw / 2u)) : pso_qos_ecore_limit();
      const unsigned nworkers = (unsigned)std::min<size_t>(records->size(), cap);
      std::atomic<size_t> cursor{0};
      std::atomic<uint64_t> compiled{0};
      auto worker = [&]() {
        if (!sync_mode) pso_qos_pin_ecore("d3d12mtl.prewarm");
        @autoreleasepool {
          for (;;) {
            if (st->prewarm_stop.load(std::memory_order_acquire) ||
                !st->capture_enabled.load(std::memory_order_acquire))
              break;
            const size_t idx = cursor.fetch_add(1, std::memory_order_relaxed);
            if (idx >= records->size()) break;
            const auto &rec = (*records)[idx];
            const uint8_t *p = rec.payload.data();
            const size_t n = rec.payload.size();
            size_t o = 0;
            auto read_str = [&](std::string &s) -> bool {
              if (o >= n) return false;
              uint8_t l = p[o++];
              if (o + l > n) return false;
              s.assign(reinterpret_cast<const char *>(p + o), l);
              o += l;
              return true;
            };
            if (rec.kind == kManifestKindCompute) {
              std::string cs_key;
              if (!read_str(cs_key) || o + 12 > n) continue;
              uint32_t th[3];
              memcpy(th, p + o, 12);
              id<MTLLibrary> lib = nil;
              NSString *fn = nil;
              if (!prewarm_load_lib(mtl, msc_dir, cs_key, (uint32_t)IRShaderStageCompute, &lib, &fn)) continue;
              MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new];
              fd.library = lib;
              fd.name = fn;
              MTL4ComputePipelineDescriptor *cpd = [MTL4ComputePipelineDescriptor new];
              cpd.computeFunctionDescriptor = fd;
              cpd.requiredThreadsPerThreadgroup = MTLSizeMake(th[0], th[1], th[2]);
              if (((uint64_t)th[0] * th[1] * th[2]) % 32 == 0)
                cpd.threadGroupSizeIsMultipleOfThreadExecutionWidth = YES;
              apply_compute_hints(cpd);
              NSError *err = nil;
              id<MTLComputePipelineState> pso = compile_pso_with_state(plain_compiler, st, &err,
                  [&](id<MTL4Compiler> c, NSError **e) {
                    return [c newComputePipelineStateWithDescriptor:cpd compilerTaskOptions:nil error:e];
                  });
              if (pso) compiled.fetch_add(1, std::memory_order_relaxed);
            } else if (rec.kind == kManifestKindGraphics) {
              std::string vs_key, ps_key;
              if (!read_str(vs_key) || !read_str(ps_key) || o + sizeof(ManifestGfxDesc) > n) continue;
              ManifestGfxDesc dm;
              memcpy(&dm, p + o, sizeof(dm));
              o += sizeof(dm);
              if (o + dm.num_attrs * sizeof(ManifestVAttr) > n) continue;
              id<MTLLibrary> vsLib = nil, psLib = nil;
              NSString *vsName = nil, *psName = nil;
              if (!prewarm_load_lib(mtl, msc_dir, vs_key, (uint32_t)IRShaderStageVertex, &vsLib, &vsName)) continue;
              if (!ps_key.empty() &&
                  !prewarm_load_lib(mtl, msc_dir, ps_key, (uint32_t)IRShaderStageFragment, &psLib, &psName))
                continue;
              MTL4RenderPipelineDescriptor *rpd = [MTL4RenderPipelineDescriptor new];
              MTL4LibraryFunctionDescriptor *vf = [MTL4LibraryFunctionDescriptor new];
              vf.library = vsLib;
              vf.name = vsName;
              rpd.vertexFunctionDescriptor = vf;
              if (psLib) {
                MTL4LibraryFunctionDescriptor *ff = [MTL4LibraryFunctionDescriptor new];
                ff.library = psLib;
                ff.name = psName;
                rpd.fragmentFunctionDescriptor = ff;
              }
              for (uint32_t i = 0; i < dm.num_rts && i < D3DMTL_MAX_RTS; i++) {
                auto *ca = rpd.colorAttachments[i];
                ca.pixelFormat = (MTLPixelFormat)dm.rt_formats[i];
                ca.writeMask = write_mask(dm.rt_write_mask[i]);
                const d3dmtl_blend_rt &b = dm.blend[i];
                if (b.enable && is_blendable_mtl_format(dm.rt_formats[i])) {
                  ca.blendingState = MTL4BlendStateEnabled;
                  ca.sourceRGBBlendFactor = blend_factor(b.src);
                  ca.destinationRGBBlendFactor = blend_factor(b.dst);
                  ca.rgbBlendOperation = blend_op(b.op);
                  ca.sourceAlphaBlendFactor = blend_factor(b.src_alpha);
                  ca.destinationAlphaBlendFactor = blend_factor(b.dst_alpha);
                  ca.alphaBlendOperation = blend_op(b.op_alpha);
                }
              }
              if (dm.alpha_to_coverage) rpd.alphaToCoverageState = MTL4AlphaToCoverageStateEnabled;
              if (dm.num_attrs) {
                MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
                for (uint32_t k = 0; k < dm.num_attrs; k++) {
                  ManifestVAttr va;
                  memcpy(&va, p + o + k * sizeof(ManifestVAttr), sizeof(va));
                  vd.attributes[va.attr].format = (MTLVertexFormat)va.format;
                  vd.attributes[va.attr].offset = va.offset;
                  vd.attributes[va.attr].bufferIndex = va.buf;
                  vd.layouts[va.buf].stride = MTLBufferLayoutStrideDynamic;
                  vd.layouts[va.buf].stepFunction = (MTLVertexStepFunction)va.step_fn;
                  vd.layouts[va.buf].stepRate = va.step_rate;
                }
                rpd.vertexDescriptor = vd;
              }
              rpd.rasterSampleCount = metal_sample_count(mtl, dm.sample_count);
              if (dm.rt_remap_inherited)
                rpd.colorAttachmentMappingState = MTL4LogicalToPhysicalColorAttachmentMappingStateInherited;
              dual_source_single_target(rpd);
              if (dm.dual_source_fallback) fallback_source1_all(rpd, 0);
              rpd.inputPrimitiveTopology = (MTLPrimitiveTopologyClass)dm.topology_class;
              rpd.rasterizationEnabled = dm.rasterization_enabled != 0;
              NSError *err = nil;
              id<MTLRenderPipelineState> pso = compile_pso_with_state(plain_compiler, st, &err,
                  [&](id<MTL4Compiler> c, NSError **e) {
                    return [c newRenderPipelineStateWithDescriptor:rpd compilerTaskOptions:nil error:e];
                  });
              if (pso) compiled.fetch_add(1, std::memory_order_relaxed);
            }
          }
        }
      };
      if (nworkers <= 1) {
        worker();
      } else {
        std::vector<std::thread> threads;
        threads.reserve(nworkers);
        for (unsigned i = 0; i < nworkers; i++) threads.emplace_back(worker);
        for (auto &th : threads) th.join();
      }
      const uint64_t ok = compiled.load(std::memory_order_relaxed);
      st->prewarm_compiled.store(ok, std::memory_order_relaxed);
      if (ok > 0) flush_pso_archive_state(st, true);
      BLOG("PSO manifest prewarm: compiled %llu/%zu PSOs on %u threads in %.1f ms -> %s",
           (unsigned long long)ok, records->size(), nworkers, (CACurrentMediaTime() - t0) * 1000.0,
           st->path.c_str());
    }
  };

  if (sync_mode) {
    run();
    if (!st->archive && !st->path.empty()) {
      NSURL *url = [NSURL fileURLWithPath:@(st->path.c_str())];
      if ([[NSFileManager defaultManager] fileExistsAtPath:url.path]) {
        NSError *ignore = nil;
        st->archive = [mtl newArchiveWithURL:url error:&ignore];
      }
    }
  } else {
    std::thread(std::move(run)).detach();
  }
}

bool ensure_tbo_compute(Device *d, Pipeline *p) {
  if (!d || !p || !p->tbo_rebuild || !d->uses_tbo_offset.load(std::memory_order_acquire)) return false;
  auto r = p->tbo_rebuild;
  if (!r || !r->is_compute) return false;
  std::lock_guard<std::mutex> g(r->lock);
  if (!p->tbo_rebuild) return false;
  bool rebuilt = false;
  d3dmtl_compute_pso_create a = {};
  a.device = r->device;
  a.rootsig = r->rootsig;
  a.cs = (uint64_t)(uintptr_t)r->cs.data();
  a.cs_size = r->cs.size();
  if (pso_create_compute_now(&a) == D3DMTL_OK && a.pso) {
    auto *tmp = reinterpret_cast<Pipeline *>((uintptr_t)a.pso);
    p->compute = tmp->compute;
    p->threads = tmp->threads;
    delete tmp;
    rebuilt = true;
  }
  p->tbo_rebuild.reset();
  return rebuilt;
}

bool ensure_tbo_graphics(Device *d, Pipeline *p) {
  if (!d || !p || !p->tbo_rebuild || !d->uses_tbo_offset.load(std::memory_order_acquire)) return false;
  auto r = p->tbo_rebuild;
  if (!r || r->is_compute) return false;
  std::lock_guard<std::mutex> g(r->lock);
  if (!p->tbo_rebuild) return false;
  bool rebuilt = false;
  d3dmtl_graphics_pso_create a = r->gfx;
  a.pso = 0;
  a.vs = r->vs.empty() ? 0 : (uint64_t)(uintptr_t)r->vs.data();
  a.vs_size = r->vs.size();
  a.ps = r->ps.empty() ? 0 : (uint64_t)(uintptr_t)r->ps.data();
  a.ps_size = r->ps.size();
  a.gs = r->gs.empty() ? 0 : (uint64_t)(uintptr_t)r->gs.data();
  a.gs_size = r->gs.size();
  a.hs = r->hs.empty() ? 0 : (uint64_t)(uintptr_t)r->hs.data();
  a.hs_size = r->hs.size();
  a.ds = r->ds.empty() ? 0 : (uint64_t)(uintptr_t)r->ds.data();
  a.ds_size = r->ds.size();
  a.as = r->as_bc.empty() ? 0 : (uint64_t)(uintptr_t)r->as_bc.data();
  a.as_size = r->as_bc.size();
  a.ms = r->ms_bc.empty() ? 0 : (uint64_t)(uintptr_t)r->ms_bc.data();
  a.ms_size = r->ms_bc.size();
  a.elements = r->elems.empty() ? 0 : (uint64_t)(uintptr_t)r->elems.data();
  a.num_elements = (uint32_t)r->elems.size();
  a.so_entries = r->so.empty() ? 0 : (uint64_t)(uintptr_t)r->so.data();
  a.num_so_entries = (uint32_t)r->so.size();
  if (pso_create_graphics_now(&a) == D3DMTL_OK && a.pso) {
    auto *tmp = reinterpret_cast<Pipeline *>((uintptr_t)a.pso);
    p->pso = tmp->pso;
    p->fmt_variants.reset();
    delete tmp;
    rebuilt = true;
  }
  p->tbo_rebuild.reset();
  return rebuilt;
}

bool vrs_dxbc_to_dxil(const void *dxbc, size_t size, std::vector<uint8_t> *out, std::string &error) {
  return dxbc_to_dxil(dxbc, size, out, error);
}

bool convert_fragment_for_vrs(Device *d, RootSignature *rs, bool also_vpd, const void *code, size_t size,
                              id<MTLLibrary> __strong *out_lib, NSString *__strong *out_name,
                              Pipeline::SidecarLayout *out_layout, std::string &error,
                              uint8_t ps_int_rt, uint32_t eff_sample_mask, uint32_t ps_rt_sc,
                              const uint8_t *ps_rt_kinds, bool ps_a2c) {
  RootSignature::SidecarRootSig *sc_rs = get_sidecar_rootsig(rs, also_vpd);
  if (!sc_rs) { error = "sidecar rootsig failed"; return false; }
  std::string key;
  id<MTLLibrary> lib = nil;
  NSString *name = nil;
  bool ok = convert(d, sc_rs->rs.get(), code, size, IRShaderStageFragment, &lib, &name, error, nullptr, nullptr, nullptr,
                    false, false, nullptr, false, nullptr, nullptr, nullptr, ps_int_rt, &key, eff_sample_mask,
                    ps_rt_sc, nullptr, ps_rt_kinds, ps_a2c);
  if (ok) {
    *out_lib = lib;
    *out_name = name;
    if (out_layout) *out_layout = sc_rs->layout;
  }
  return ok;
}

bool convert_vertex_for_vp_reach(Device *d, RootSignature *rs, const void *code, size_t size,
                                 uint32_t topo_class, id<MTLLibrary> __strong *out_lib,
                                 NSString *__strong *out_name, std::string &error) {
  const IRInputTopology itop = topo_class == 1u ? IRInputTopologyPoint
                             : topo_class == 2u ? IRInputTopologyLine
                             : topo_class == 3u ? IRInputTopologyTriangle
                                                : IRInputTopologyUndefined;
  id<MTLLibrary> lib = nil;
  NSString *name = nil;
  bool ok = convert(d, rs, code, size, IRShaderStageVertex, &lib, &name, error, nullptr, nullptr, nullptr,
                    false, false, nullptr, false, nullptr, nullptr, nullptr, 0, nullptr, ~0u, 1,
                    nullptr, nullptr, false, itop);
  if (ok) {
    *out_lib = lib;
    *out_name = name;
  }
  return ok;
}

id<MTLRenderPipelineState> compile_vrs_rpd(Device *d, MTL4RenderPipelineDescriptor *rpd, std::string &error) {
  NSError *nserr = nil;
  MTL4CompilerTaskOptions *task_opts = pso_task_options(d);
  id<MTLRenderPipelineState> pso = compile_pso(d, &nserr, [&](id<MTL4Compiler> c, NSError **e) {
    return [c newRenderPipelineStateWithDescriptor:rpd compilerTaskOptions:task_opts error:e];
  });
  if (!pso && nserr) error = nserr.localizedDescription.UTF8String;
  return pso;
}

id<MTLRenderPipelineState> compile_vrs_mpd(Device *d, MTL4MeshRenderPipelineDescriptor *mpd, std::string &error) {
  NSError *nserr = nil;
  MTL4CompilerTaskOptions *task_opts = pso_task_options(d);
  id<MTLRenderPipelineState> pso = compile_pso(d, &nserr, [&](id<MTL4Compiler> c, NSError **e) {
    return [c newRenderPipelineStateWithDescriptor:mpd compilerTaskOptions:task_opts error:e];
  });
  if (!pso && nserr) error = nserr.localizedDescription.UTF8String;
  return pso;
}

}
