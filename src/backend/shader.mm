#include <atomic>
// d3d12mtl backend: root signatures and pipelines through Apple's Metal Shader Converter.
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// libmetalirconverter is loaded with dlopen at first use, not linked: the user installs MSC
// (its binary's redistribution terms are unknown, docs/NOTES.md), and a missing library must
// fail pipeline creation with a clear message rather than the whole DLL load.
// Path: $D3D12MTL_MSC_PATH, else /usr/local/lib/libmetalirconverter.dylib.
#include "backend.hpp"
#include "compiler_guard.hpp"
#include "dxil_lower_msc.hpp"
#include "../common/stages.hpp"

#include <metal_irconverter/metal_irconverter.h>
// MSC's tessellator lookup tables (0.7 MB of data, Apache-2.0), read by emulated tessellation at buffer 7.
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

// The ABI's root-signature numbers must be MSC's (they are also D3D12's).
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
// D3D12_SHADER_VISIBILITY values are passed through (front end asserts the D3D12 side).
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
  MSC_FN(IRCompilerSetFramebufferFetchResourceSpace) // optional (logic-op emulation)
  MSC_FN(IRCompilerSetDualSourceBlendingConfiguration) // optional (dual-source color(0), index(1))
  MSC_FN(IRCompilerIgnoreDebugInformation) // optional (MSC 4.0: strip debug info to shrink PSOs)
  MSC_FN(IRCompilerSetValidationFlags) // optional (MSC 4.0: skip redundant validation in gameplay)
  MSC_FN(IRCompilerSetIntRTMask) // optional (MSC 4.0: integer render targets mask)
  MSC_FN(IRCompilerSetSampleMask) // optional (MSC 4.0: static sample mask)
  void (*IRCompilerEnableFP64Emulation)(IRCompiler *, bool) = nullptr; // optional (MSC 4.0b3+)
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
        reinterpret_cast<decltype(m.IRCompilerEnableFP64Emulation)>(dlsym(lib, "IRCompilerEnableFP64Emulation"));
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

} // namespace

struct RootSignature {
  Device *device = nullptr;
  IRRootSignature *ir = nullptr;
  id<MTLBuffer> static_table; // static samplers (IRDescriptorTableEntry each)
  std::string text; // its parameters (and static sampler registers): logs and the shader cache key
  std::string sampler_text; // static samplers in full (D3D12MTL_TRACE_PS logs; not part of the cache key)
  // Where each register lives in the root arguments: range type (D3DMTL_RANGE_*), registers [reg, reg + count) of `space`, the
  // root parameter's top-level offset and the first register's descriptor index in its table
  // (-1: a root descriptor).
  struct Bind { uint32_t type, reg, count, space, top; int32_t index; uint32_t vis; };
  std::vector<Bind> binds;
  // Saved descriptor so a collapsed GS can synthesize an alternate IRRootSignature exposing
  // a GS-only CB parameter to the VS at an unused register space with identical topLevelOffsets.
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
    uint32_t uav_offset[D3DMTL_MAX_SO_SLOTS] = {};
    uint32_t static_offset = UINT32_MAX;
    uint32_t orig_size = 0;
    uint32_t total_size = 0;
  };
  std::unique_ptr<SoRootSig> so_cache;
  ~RootSignature() {
    if (ir) msc().IRRootSignatureDestroy(ir);
    if (static_table) device->remove(static_table);
  }
};

// Returns a RootSignature usable by a VS that reads a GS's CB at (cb_reg, cb_space), with
// identical topLevelOffsets to `rs`. If the binding is already VISIBILITY_ALL, returns `rs`
// directly with *out_alt_space = cb_space; if VISIBILITY_GEOMETRY, synthesizes & caches a
// cloned IRRootSignature exposing that parameter to VS at an unused register space >= 100.
RootSignature *get_gs_cb_vs_rootsig(RootSignature *rs, uint32_t cb_reg, uint32_t cb_space, uint32_t *out_alt_space) {
  if (!rs || (rs->flags & 0x2u)) return nullptr; // D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS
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
  // Pick an unused register space >= 100.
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

// Clones `rs` with 5 appended root parameters in private space kStreamOutSpace (visible to both
// VS and GS): b0 (16 x 32-bit constants) and u0..u3 (4 raw UAVs for SO slots 0..3), keeping original
// parameters 0..np-1 at identical topLevelOffsets.
RootSignature::SoRootSig *get_so_rootsig(RootSignature *rs) {
  if (!rs) return nullptr;
  std::lock_guard<std::mutex> g(rs->alt_lock);
  if (rs->so_cache) return rs->so_cache.get();

  Msc &m = msc();
  const uint32_t np = (uint32_t)rs->raw_params.size();
  const uint32_t total_p = np + 1 + D3DMTL_MAX_SO_SLOTS;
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
  // Appended SO root constants: b0, space kStreamOutSpace (16 uint32s = 64 bytes).
  memset(&ir[np], 0, sizeof(IRRootParameter1));
  ir[np].ParameterType = IRRootParameterType32BitConstants;
  ir[np].ShaderVisibility = IRShaderVisibilityAll;
  ir[np].Constants = {0u, kStreamOutSpace, 16u};
  // Appended SO root UAVs: u0..u3, space kStreamOutSpace.
  for (uint32_t s = 0; s < D3DMTL_MAX_SO_SLOTS; s++) {
    IRRootParameter1 &q = ir[np + 1 + s];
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
  desc.desc_1_1.Flags = (IRRootSignatureFlags)(rs->flags & ~0x12u); // clear DENY_VERTEX + DENY_GEOMETRY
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
  for (uint32_t s = 0; s < D3DMTL_MAX_SO_SLOTS; s++)
    info->uav_offset[s] = locs[np + 1 + s].topLevelOffset;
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
  // Static samplers: d3dmtl_static_sampler has IRStaticSamplerDescriptor's layout (asserted above).
  desc.desc_1_1.NumStaticSamplers = a->num_static_samplers;
  desc.desc_1_1.pStaticSamplers = reinterpret_cast<IRStaticSamplerDescriptor *>((uintptr_t)a->static_samplers);

  IRError *err = nullptr;
  IRRootSignature *rs = m.IRRootSignatureCreateFromDescriptor(&desc, &err);
  if (!rs) {
    BERR("IRRootSignatureCreateFromDescriptor failed (code %u)", err ? m.IRErrorGetCode(err) : 0);
    if (err) m.IRErrorDestroy(err);
    return D3DMTL_E_INVALIDARG;
  }
  // MSC reports one top-level entry per root parameter, in parameter order (verified with
  // tools/m0/msc_smoke.c). Anything else means our offset mapping would be wrong: refuse.
  size_t n = m.IRRootSignatureGetResourceCount(rs);
  // Static samplers add exactly one table entry after the parameters (verified with 1 and 3
  // samplers, see docs/NOTES.md).
  bool static_table = a->num_static_samplers > 0;
  if (n != a->num_params + (static_table ? 1 : 0)) {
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
    // The table, in declaration order: {sampler resource ID, 0, LOD bias} per sampler.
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
      // D3D12_STATIC_BORDER_COLOR: 0 transparent black, 1/3 opaque black, 2/4 opaque white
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
    a->static_table_offset = locs[n - 1].topLevelOffset;
    a->static_table_va = buf.gpuAddress;
  }
  a->rootsig = (d3dmtl_handle)(uintptr_t)R;
  return D3DMTL_OK;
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

// Compile a Metal 4 PSO through the bounded archive_compiler while under max_psos, with instant
// fallback to the plain (serializer-free) compiler if the cap is reached or Apple's gpuarchiver
// LMDB hits MDB_MAP_FULL/MDB_BAD_TXN. Never calls flush_pso_archive_state() while holding shared_lock.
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
          // Fall through immediately to plain compiler below.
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
// Shader cache counters (cumulative): served from the on-disk cache, converted by MSC, MSC time.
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

// ---- On-disk cache of Metal Shader Converter output ----
// MSC costs CPU time per shader (UE creates thousands of PSOs while loading); the converted
// metallib, entry point name and reflection are stored under ~/Library/Caches/d3d12mtl/msc (or
// D3D12MTL_CACHE_DIR), keyed by SHA-256 of everything that affects the output. Metal's own shader
// cache then skips the GPU back-end compile for the same metallib. D3D12MTL_NO_SHADER_CACHE=1 turns
// it off. Bump kCacheVersion when convert() changes what it asks MSC for.
constexpr uint32_t kCacheVersion = 3; // 2: bounds checks, 3: D3DMetal default flags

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

// Identifies the converter build via immutable Mach-O LC_UUID (codesign/cp/mtime invariant),
// falling back to path:size:mtime only if LC_UUID cannot be read.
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

// File: "D3MC", version, stage, threads[3], name, vertex inputs, metallib.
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
  if (ok) rename(tmp.c_str(), path.c_str()); // atomic: readers see a whole file or none
  else unlink(tmp.c_str());
}

// ---- DXBC (shader model 5.x, FXC) -> DXIL ----
// D3D12 accepts SM 5.x bytecode, MSC reads only DXIL. DXC's DXBC converter (projects/dxilconv,
// ported to macOS in third_party/dxc-src, built as libdxilconv.dylib) translates it first. Looked
// up next to this library, then D3D12MTL_DXILCONV_PATH, then /usr/local/lib.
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

// DxbcConverter is single-use (no Reset(); member maps like m_HandleMap / m_IndexableRegs /
// m_pIcbGV retain LLVM Value* pointers from prior modules). Create and release one instance per
// conversion so worker threads run in parallel with a clean LLVMContext and zero stale state.
bool dxbc_to_dxil(const void *code, size_t size, std::vector<uint8_t> *out, std::string &error) {
  DxbcConv &c = dxbc_conv();
  if (!c.create) { error = "Unsupported DXBC (shader model 5) bytecode: no converter"; return false; }
  static const DxbcConv::GUIDx clsid = {0x4900391e, 0xb752, 0x4edd, {0xa8, 0x85, 0x6f, 0xb7, 0x6e, 0x25, 0xad, 0xdb}};
  static const DxbcConv::GUIDx iid = {0x5f956ed5, 0x78d1, 0x4b15, {0x82, 0x47, 0xf7, 0x18, 0x76, 0x14, 0xa0, 0x41}};
  void *conv = nullptr;
  if (c.create(clsid, iid, &conv) < 0 || !conv) {
    error = "Unsupported DXBC (shader model 5) bytecode: no converter";
    return false;
  }
  double t0 = CACurrentMediaTime();
  void *dxil = nullptr;
  uint32_t n = 0;
  wchar_t *diag = nullptr;
  void **vt = *(void ***)conv;
  int32_t hr = ((DxbcConv::ConvertFn)vt[3])(conv, code, (uint32_t)size, nullptr, &dxil, &n, &diag);
  ((DxbcConv::ReleaseFn)vt[2])(conv);
  if (diag) free(diag);
  c.us += (uint64_t)((CACurrentMediaTime() - t0) * 1e6);
  if (hr < 0 || !dxil) {
    error = "Unsupported DXBC (shader model 5) bytecode: conversion failed (hr " + std::to_string(hr) + ")";
    return false;
  }
  out->assign((const uint8_t *)dxil, (const uint8_t *)dxil + n);
  free(dxil); // CoTaskMemAlloc outside Windows is malloc (DXC's WinAdapter)
  c.converted++;
  return true;
}

using CompilerPtr = std::unique_ptr<IRCompiler, void (*)(IRCompiler *)>;

// An MSC compiler set up the way every d3d12mtl shader is compiled.
// SFI0 shader feature flags of a DXIL container (0 when absent).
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
// D3D12MTL_NO_BOUNDS_NATIVE16=1 (measurement): no bounds checks in shaders that use native 16-bit
// types (none of Expedition 33's; HelixSR's FSR 4 kernels all do).
// D3D12MTL_RO_NOBOUNDS: 0 = off, 1 = default (read-only fragment shaders with no UAVs — keeps
// robust OOB zero reads on UE5 vertex/compute shaders such as VSM), 2 = all read-only stages.
bool no_bounds_for(const void *dxil, size_t size, IRShaderStage want) {
  static const bool on16 = getenv("D3D12MTL_NO_BOUNDS_NATIVE16") && getenv("D3D12MTL_NO_BOUNDS_NATIVE16")[0] == '1';
  static const int ro_mode = [] {
    const char *e = getenv("D3D12MTL_RO_NOBOUNDS");
    return e ? atoi(e) : 1;
  }();
  if (on16 && (dxil_sfi0(dxil, size) & 0x40000)) return true;
  if (ro_mode >= 2 && !::d3d12mtl::backend::dxil_declares_uav(dxil, size)) return true;
  if (ro_mode == 1 && want == IRShaderStageFragment && !::d3d12mtl::backend::dxil_declares_uav(dxil, size)) return true;
  return false;
}

static bool no_sample_nan0_on() {
  static const bool on = !(getenv("D3D12MTL_NO_SAMPLE_NAN0") && getenv("D3D12MTL_NO_SAMPLE_NAN0")[0] == '0');
  return on;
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
  // GAP-D-07: clamp GPU family enum to IRGPUFamilyApple10 so Apple11+ hardware never passes an invalid enum.
  const uint32_t fam = std::clamp<uint32_t>(d->apple_family, 7u, 10u);
  m.IRCompilerSetMinimumGPUFamily(c.get(), (IRGPUFamily)(1000 + fam));
  m.IRCompilerSetMinimumDeploymentTarget(c.get(), IROperatingSystem_macOS, "26.0.0");
  if (rs) m.IRCompilerSetGlobalRootSignature(c.get(), rs->ir);
  if (m.IRCompilerIgnoreDebugInformation) m.IRCompilerIgnoreDebugInformation(c.get(), !keep_debug);
  if (m.IRCompilerSetValidationFlags && !msc_validate) m.IRCompilerSetValidationFlags(c.get(), IRCompilerValidationFlagNone);
  if (m.IRCompilerSetIntRTMask && int_rt_mask) m.IRCompilerSetIntRTMask(c.get(), int_rt_mask);
  if (m.IRCompilerEnableFP64Emulation && fp64_emu) m.IRCompilerEnableFP64Emulation(c.get(), true);
  // HLSL may read an array view through a Texture2D declaration and a 2D view through a
  // Texture2DArray one (UE 5.4's TSR does both with its history); Metal needs the view type to
  // match the shader. With this flag every 1D/2D texture is a 2D array in the shader (cubes are
  // cube arrays, MS textures MS arrays), and descriptors always hold array views
  // (descriptors.cpp, array_view_type).
  // The compatibility flags Apple's D3DMetal turns on by default (D3DM_BOUNDS_CHECK,
  // D3DM_FLUSH_POS_INF_TO_NAN, D3DM_MIN_LOD_CLAMP, D3DM_LOD_BIAS, D3DM_POSITION_INVARIANCE,
  // D3DM_SAMPLE_NAN_TO_ZERO all default to 1 in its option parser), plus ForceTextureArray:
  // - bounds checks: D3D12 buffer views are robust (reads past the view return 0, writes are
  //   dropped); without them out-of-range writes land in the next allocation (intermittent garbage,
  //   230 ms skin-cache passes and VSM timeouts in Expedition 33 with FSR);
  // - min LOD clamp / LOD bias: the SRV's ResourceMinLODClamp and the sampler's MipLODBias, both
  //   already in our descriptors' metadata (upscalers use a negative bias);
  // - position invariance: a depth pre-pass and the base pass compute identical positions;
  // - NaN to zero on sampling, +-Inf positions to NaN (D3D hardware behaviour).
  // D3D12MTL_COMPAT=<hex mask> replaces the set (experiments).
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

// D3D12 silently ignores BlendEnable on integer and non-blendable RTV formats (e.g. RE Engine
// PSOs with RGBA8_UINT + BlendEnable=TRUE, or IndependentBlendEnable=FALSE broadcasting RT0);
// Metal aborts during pipeline validation if blendingState is enabled on a non-blendable format.
static bool is_blendable_mtl_format(uint32_t f) {
  if (!f) return false;
  if (is_integer_mtl_format(f)) return false;
  if ((MTLPixelFormat)f == MTLPixelFormatRGB9E5Float) return false;
  return true;
}

static uint8_t compute_int_rt_mask(const d3dmtl_graphics_pso_create *a) {
  uint8_t mask = 0;
  for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++)
    if (is_integer_mtl_format(a->rt_format[i])) mask |= (uint8_t)(1u << i);
  return mask;
}

static MTL4CompilerTaskOptions *pso_task_options(Device *d) {
  if (!d || !d->pso_archive_state || !d->pso_archive_state->archive) return nil;
  MTL4CompilerTaskOptions *opts = [MTL4CompilerTaskOptions new];
  opts.lookupArchives = @[d->pso_archive_state->archive];
  return opts;
}

// DXIL -> metallib -> MTLLibrary, with the function name MSC gave the entry point.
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
// The cache held every library of the run (Elden Ring: ~8000, ~150 MB of metallibs). Above D3D12MTL_LIB_CACHE_MB
// (live, default 32; 0 = no cap) the oldest go (pipelines keep their own code; a later miss reads the disk cache).
// shortcut: first in, first out, hits do not refresh an entry; an LRU only if misses show up in the log.
std::deque<std::pair<std::string, size_t>> &mem_lib_order() { static auto *q = new std::deque<std::pair<std::string, size_t>>; return *q; }
void mem_lib_put(const std::string &key, MemLib &&ml, size_t bytes) { // under mem_lib_lock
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

} // namespace

// UMA-01: evict compiled MTLLibrary memory cache down to <= 8 MB under macOS memory pressure
// (pipelines retain their compiled GPU binaries; subsequent misses reload from disk cache).
void evict_mem_lib_cache_pressure() {
  std::lock_guard<std::mutex> g(mem_lib_lock());
  constexpr uint64_t kPressureCap = 8ull << 20;
  size_t evicted = 0;
  while (g_mem_lib_bytes > kPressureCap && mem_lib_order().size() > 1) {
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
                   uint8_t int_rt_mask = 0, std::string *out_cache_key = nullptr);

bool convert(Device *d, RootSignature *rs, const void *dxil, size_t size, IRShaderStage want, id<MTLLibrary> *lib,
             NSString **fn, std::string &error, uint32_t *threads = nullptr,
             std::vector<std::pair<std::string, uint32_t>> *vertex_inputs = nullptr,
             const uint32_t *logic_ops = nullptr, bool writes_no_attachment = false,
             bool dual_source = false, bool *out_a64_hsr = nullptr,
             bool allow_a64_fbf = false, bool *out_a64_fbf = nullptr,
             uint32_t *out_a64_fbf_space = nullptr, uint32_t *out_a64_fbf_reg = nullptr,
             uint8_t int_rt_mask = 0, std::string *out_cache_key = nullptr) {
  return run_compiler_guarded([&]() {
    return convert_inner(d, rs, dxil, size, want, lib, fn, error, threads, vertex_inputs, logic_ops,
                         writes_no_attachment, dual_source, out_a64_hsr, allow_a64_fbf, out_a64_fbf,
                         out_a64_fbf_space, out_a64_fbf_reg, int_rt_mask, out_cache_key);
  }, error, "MSC shader convert");
}

bool convert_inner(Device *d, RootSignature *rs, const void *dxil, size_t size, IRShaderStage want, id<MTLLibrary> *lib,
                   NSString **fn, std::string &error, uint32_t *threads,
                   std::vector<std::pair<std::string, uint32_t>> *vertex_inputs,
                   const uint32_t *logic_ops, bool writes_no_attachment,
                   bool dual_source, bool *out_a64_hsr,
                   bool allow_a64_fbf, bool *out_a64_fbf,
                   uint32_t *out_a64_fbf_space, uint32_t *out_a64_fbf_reg,
                   uint8_t int_rt_mask, std::string *out_cache_key) {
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
  std::string head = "v" + std::to_string(kCacheVersion) + "|" + msc_identity() + "|fam " + std::to_string(std::clamp<uint32_t>(d->apple_family, 7u, 10u)) +
                     "|tg " + std::to_string(tg_coherency) + "|nobounds " + std::to_string(no_bounds_env) +
                     (no_bounds_for(dxil, size, want) ? "|nobounds16" : "") +
                     (no_sample_nan0 ? "|nonan0" : "") +
                     (disable_nan_inf ? "|nonaninf" : "") +
                     (fp64_emu ? "|fp64" : "") +
                     (int_rt_mask ? "|intrt " + std::to_string(int_rt_mask) : "") +
                     (const_div_fix() ? "|cdiv1" : "") +
                     (dxil_opt_enabled() ? "|dopt1" : "") +
                     "|msclow1" +
                     "|compat " + compat_env + "|stage " + std::to_string(want) + "|vin " +
                     std::to_string(vertex_inputs != nullptr) + "|rs " + (rs ? rs->text : std::string("none")) + "|";
  // SM 5.x: what dxilconv makes of it (GAP-D-07: include D3D12MTL_DXBC_MINPREC in cache key).
  if (is_dxbc_sm5(dxil, size)) head += dxbc_minprec ? "dxbc 3 minprec|" : "dxbc 3|";
  if (emulate_atomic64(d) && dxil_uses_i64_atomics(dxil, size)) {
    const bool is_ps = want == IRShaderStageFragment;
    const bool use_fbf = is_ps && allow_a64_fbf && rs != nullptr && a64_fbf();
    const bool use_rov = !use_fbf && is_ps && a64_rov();
    const bool use_hsr = is_ps && writes_no_attachment && a64_hsr();
    head += "a64emu 7";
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
  if (typed_offset_fix() && dxil_uses_typed_buffers(dxil, size)) head += "tbo 6|";
  const bool cull_dist = cull_distance_fix() && dxil_uses_cull_distance(dxil, size);
  if (cull_dist) head += "cull2clip 1|";
  // D3D12 logic ops (pixel shaders of PSOs that use them): rewritten to framebuffer fetch.
  std::string lop_tag;
  if (logic_ops && logic_op_emulation())
    for (int i = 0; i < D3DMTL_MAX_RTS; i++)
      if (logic_ops[i]) lop_tag += std::to_string(i) + ":" + std::to_string(logic_ops[i] & 0xff) + " ";
  if (!lop_tag.empty()) head += "lop 1 " + lop_tag + "|";
  const bool ret_disc = writes_no_attachment && want == IRShaderStageFragment && ps_return_fix();
  if (ret_disc) head += "retdisc 1|";
  const bool vsm_ez = vsm_earlyz_enabled() && dxil_uses_tex_uav(dxil, size);
  if (vsm_ez) head += "vsmez 1|";
  const bool use_dsb = dual_source && want == IRShaderStageFragment && m.IRCompilerSetDualSourceBlendingConfiguration != nullptr &&
                       (!getenv("D3D12MTL_DUAL_SOURCE") || getenv("D3D12MTL_DUAL_SOURCE")[0] != '0');
  if (use_dsb) head += "dsb 1|";
  const std::string key = cache_key(head, dxil, size);
  const std::string mem_key = std::to_string((uintptr_t)(__bridge void *)d->mtl) + ":" + key;
  {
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
  }
  std::string cpath;
  std::vector<uint8_t> converted; // SM 5.x bytecode as DXIL (the cache key stays the original bytes)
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
  CompilerPtr c = new_compiler(d, rs, no_bounds_for(dxil, size, want), want == IRShaderStageFragment ? int_rt_mask : 0, want);

  if (is_dxbc_sm5(dxil, size)) {
    if (!dxbc_to_dxil(dxil, size, &converted, error)) return false;
    dxil = converted.data();
    size = converted.size();
  }
  // D3D12MTL_ATOMIC64_EMU=1: 64-bit atomics (Nanite) rewritten as FBF / ROV (PS) or atomic/early-z (CS/PS) (dxil_patch.cpp).
  // For FBF candidates, convert early returns to discards BEFORE adding SV_Target0 storeOutput so masked shaders
  // keep accurate quad derivatives while FBF's storeOutput before ret void stays intact.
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
  // Typed buffer views not 16-byte aligned: index + (width & 15), see dxil_patch.cpp.
  std::vector<uint8_t> tbo;
  if (typed_offset_fix() && dxil_uses_typed_buffers(dxil, size)) {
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
  // SV_CullDistance (MSC drops it) as SV_ClipDistance, see dxil_patch.cpp.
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
  // Early returns as discards (attachment-less PSOs: implicit derivatives after a return), see dxil_patch.cpp.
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
  // VSM 32-bit texture UMax early-z guard: skip texture atomic when plain textureLoad >= new value.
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
  // Logic ops: op(value, target) in the shader, the target read through framebuffer fetch.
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
  // Single-pass DXIL IR optimization (D3D12MTL_DXIL_OPT=1) + MUL-03 constant dividend guard.
  std::vector<uint8_t> cdiv;
  if (dxil_opt_enabled() || const_div_fix()) {
    int opt_n = 0, cdiv_n = 0;
    std::string why;
    if (!dxil_optimize_and_fix_const_div(dxil, size, dxil_opt_enabled(), const_div_fix(), &cdiv, &opt_n, &cdiv_n, why)) {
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
  if (dxil_needs_msc_lowering(dxil, size)) {
    int low_n = 0;
    std::string why;
    if (dxil_lower_for_msc(dxil, size, &msc_low, &low_n, why) && low_n > 0) {
      dxil = msc_low.data();
      size = msc_low.size();
    }
  }
  IRObject *in = m.IRObjectCreateFromDXIL((const uint8_t *)dxil, size, IRBytecodeOwnershipNone);
  if (!in) { error = "not a DXIL container"; return false; }
  if (use_dsb) m.IRCompilerSetDualSourceBlendingConfiguration(c.get(), IRDualSourceBlendingConfigurationForceEnabled);
  IRError *err = nullptr;
  IRObject *out = m.IRCompilerAllocCompileAndLink(c.get(), nullptr, in, &err);
  if (!out && use_dsb) {
    if (err) { m.IRErrorDestroy(err); err = nullptr; }
    m.IRCompilerSetDualSourceBlendingConfiguration(c.get(), IRDualSourceBlendingConfigurationForceDisabled);
    out = m.IRCompilerAllocCompileAndLink(c.get(), nullptr, in, &err);
  }
  m.IRObjectDestroy(in);
  if (!out) {
    // Name the container's parts (DXIL has "DXIL"; SM 5.x DXBC from FXC has "SHEX"/"SHDR", which
    // MSC cannot read) and keep the bytecode for inspection.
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
    // SM 5.x bytecode (FXC's DXBC) is valid in D3D12 but MSC reads only DXIL: such pipelines become
    // placeholders (their draws are skipped) instead of a failure the engine treats as fatal.
    // TODO: convert DXBC to DXIL (DXC's dxilconv) so they draw.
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
  // Mesh and amplification shaders: numthreads in `threads`, the payload size and output limits as named
  // "vertex inputs" (so the shader cache keeps them without a format change).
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

// ---- Metal 4.1 Compute Scheduling Hints (macOS 27.0+) ----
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

// ---- Portable OS/GPU-independent PsoManifest (.p2m) + Cold-Device Parallel Prewarm ----
constexpr uint32_t kPsoManifestMagic = 0x4d503344u; // "D3PM"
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

constexpr NSUInteger kVertexBufferBindPoint = 6;   // metal_irconverter_runtime.h
constexpr NSUInteger kStageInAttributeStart = 11;  // kIRStageInAttributeStartIndex

MTLBlendFactor blend_factor(uint32_t b) { // D3D12_BLEND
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

MTLBlendOperation blend_op(uint32_t o) { // D3D12_BLEND_OP
  switch (o) {
  case 2: return MTLBlendOperationSubtract;
  case 3: return MTLBlendOperationReverseSubtract;
  case 4: return MTLBlendOperationMin;
  case 5: return MTLBlendOperationMax;
  default: return MTLBlendOperationAdd;
  }
}

// D3D12_COMPARISON_FUNC 1..8 (NEVER..ALWAYS) = MTLCompareFunction 0..7
MTLCompareFunction compare(uint32_t f) { return f >= 1 && f <= 8 ? (MTLCompareFunction)(f - 1) : MTLCompareFunctionAlways; }

// D3D12_STENCIL_OP 1..8 (KEEP..DECR) = MTLStencilOperation 0..7
MTLStencilOperation stencil_op(uint32_t o) { return o >= 1 && o <= 8 ? (MTLStencilOperation)(o - 1) : MTLStencilOperationKeep; }

MTLStencilDescriptor *stencil(const uint32_t face[4], uint32_t read_mask, uint32_t write_mask) {
  MTLStencilDescriptor *s = [MTLStencilDescriptor new];
  s.stencilFailureOperation = stencil_op(face[0]);
  s.depthFailureOperation = stencil_op(face[1]);
  s.depthStencilPassOperation = stencil_op(face[2]);
  s.stencilCompareFunction = compare(face[3]);
  s.readMask = read_mask;
  s.writeMask = write_mask;
  return s;
}

MTLColorWriteMask write_mask(uint32_t d3d) {
  MTLColorWriteMask m = MTLColorWriteMaskNone;
  if (d3d & 1) m |= MTLColorWriteMaskRed;
  if (d3d & 2) m |= MTLColorWriteMaskGreen;
  if (d3d & 4) m |= MTLColorWriteMaskBlue;
  if (d3d & 8) m |= MTLColorWriteMaskAlpha;
  return m;
}

// A shader this GPU cannot run (MSC or Metal reject it for a missing hardware feature): hand back a
// placeholder PSO instead of failing, since engines treat a failed PSO as fatal. Its draws and
// dispatches are skipped. Off with D3D12MTL_STRICT_PSO=1.
std::atomic<uint32_t> pso_counter{0};

// D3D12MTL_DUMP_MATCH: substrings of a pipeline name, '|' between alternatives; unset matches all.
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

// D3D12MTL_DUMP_I64_DIR=<dir>: keep the bytecode of pipelines Metal refuses for 64-bit atomics
// (Nanite, virtual shadow maps on Apple7), for the emulation work.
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

} // namespace

bool dxil_declares_uav(const void *ptr, uint64_t size);
bool dxil_declares_resource(const void *ptr, uint64_t size);

// Depth/stencil state, id, name, log and dumps of a new graphics pipeline.
void finish_graphics(Device *d, d3dmtl_graphics_pso_create *a, Pipeline *P, NSString *vsName, NSString *psName) {
  uint8_t rtm = 0;
  for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++)
    if (a->rt_format[i]) rtm |= (uint8_t)(1u << i);
  P->rt_mask = rtm;
  const d3dmtl_depth_stencil &ds = a->depth_stencil;
  if (ds.depth_enable || ds.stencil_enable) {
    MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
    if (ds.depth_enable) {
      dsd.depthCompareFunction = compare(ds.depth_func);
      dsd.depthWriteEnabled = ds.depth_write != 0;
    }
    if (ds.stencil_enable) {
      dsd.frontFaceStencil = stencil(ds.front, ds.stencil_read_mask, ds.stencil_write_mask);
      dsd.backFaceStencil = stencil(ds.back, ds.stencil_read_mask, ds.stencil_write_mask);
    }
    P->depth_stencil = [d->mtl newDepthStencilStateWithDescriptor:dsd];
  }
  a->pso = (d3dmtl_handle)(uintptr_t)P;
  P->id = ++pso_counter;
  P->name = std::string(vsName.UTF8String) + "/" + (psName ? psName.UTF8String : "-");
  std::string lop; // "+logic<op>": a logic-op PSO, findable by peek/trace filters
  for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++)
    if (a->blend[i].logic_op) { lop = "+logic" + std::to_string(a->blend[i].logic_op & 0xff); break; }
  P->name += lop;
  if (a->ps) { // " h:<FNV-1a of the PS container>": stable across runs (PSO ids are not); D3D12MTL_DUMP_MATCH / peek filters
    uint64_t h = 1469598103934665603ull;
    for (uint64_t i = 0; i < a->ps_size; i++) h = (h ^ ((const uint8_t *)(uintptr_t)a->ps)[i]) * 1099511628211ull;
    char hs[24];
    snprintf(hs, sizeof(hs), " h:%016llx", (unsigned long long)h);
    P->name += hs;
  }
  if (!lop.empty()) BLOG("graphics PSO #%u (%s) uses a logic op", P->id, P->name.c_str());
  if (psName) snprintf(a->error, sizeof(a->error), "%s%s #%u", psName.UTF8String, lop.c_str(), P->id); // on success: the PS entry name
  if (const char *want = getenv("D3D12MTL_TRACE_PS"); want && !strncmp(want, "h:", 2) && a->ps) {
    uint64_t h = 1469598103934665603ull;
    for (uint64_t i = 0; i < a->ps_size; i++) h = (h ^ ((const uint8_t *)(uintptr_t)a->ps)[i]) * 1099511628211ull;
    if (strtoull(want + 2, nullptr, 16) == h) BERR("trace: graphics PSO #%u root signature: %s", P->id, reinterpret_cast<RootSignature *>((uintptr_t)a->rootsig)->text.c_str());
  }
  else a->error[0] = 0;
  // D3D12MTL_DUMP_DIR=<dir> [D3D12MTL_DUMP_MATCH=<substring of the PS name>]: write the DXIL of
  // matching pipelines (for disassembly with dxc -dumpbin).
  if (const char *dir = getenv("D3D12MTL_DUMP_DIR")) {
    if (psName && dump_match(P->name.c_str())) { // match on "vs/ps"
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

// Geometry shader emulation (MSC): the vertex shader becomes an object function that fetches
// vertices through a linked "stage-in" function synthesized from the input layout, the geometry
// shader a mesh function; draws are drawMeshThreadgroups (backend.mm, draw_mesh). Compiled without
// the disk cache: few pipelines, and the stage-in synthesis needs the live reflection.
// Tessellation (a->hs): the hull shader runs in the object stage after the vertex shader (MSC's
// irconverter_hull_shader, linked), the tessellator and the domain shader in the mesh stage, whose
// function is MSC's passthrough geometry shader for the tessellator's output primitive.
struct GsCompiled {
  id<MTLLibrary> vs, gs, stage_in, hs, ds;
  NSString *vs_fn = nil, *gs_fn = nil, *stage_in_fn = nil;
  uint32_t vertex_size = 0, max_prims = 0, gs_instance_count = 1;
  uint32_t tess_prim = 0, patches = 0, control_points = 0, threads_per_patch = 0; // hull shader reflection
  float max_factor = 64;
};

bool compile_gs_inner(Device *d, RootSignature *rs, const d3dmtl_graphics_pso_create *a, GsCompiled *out, std::string &error,
                      const void *override_gs = nullptr, size_t override_gs_size = 0);

bool compile_gs(Device *d, RootSignature *rs, const d3dmtl_graphics_pso_create *a, GsCompiled *out, std::string &error,
                const void *override_gs = nullptr, size_t override_gs_size = 0) {
  return run_compiler_guarded([&]() {
    return compile_gs_inner(d, rs, a, out, error, override_gs, override_gs_size);
  }, error, "MSC GS/Tess compile");
}

bool compile_gs_inner(Device *d, RootSignature *rs, const d3dmtl_graphics_pso_create *a, GsCompiled *out, std::string &error,
                      const void *override_gs, size_t override_gs_size) {
  Msc &m = msc();
  CompilerPtr c = new_compiler(d, rs);
  m.IRCompilerEnableGeometryAndTessellationEmulation(c.get(), true);
  m.IRCompilerSetStageInGenerationMode(c.get(), IRStageInCodeGenerationModeUseSeparateStageInFunction);
  // MSC wants the input primitive for shaders that render points (metal_irconverter.h); topology_class 1..3 =
  // IRInputTopologyPoint..Triangle.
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
    if (typed_offset_fix() && dxil_uses_typed_buffers(code, size)) {
      if (!dxil_fix_typed_offsets(code, size, &tbo, &replaced, why)) BERR("typed buffer offsets: %s", why.c_str());
      else if (replaced) { code = tbo.data(); size = tbo.size(); }
    }
    std::vector<uint8_t> c2c; // SV_CullDistance as SV_ClipDistance (dxil_patch.cpp)
    if (cull_distance_fix() && dxil_uses_cull_distance(code, size)) {
      replaced = 0;
      why.clear();
      if (!dxil_cull_to_clip(code, size, &c2c, &replaced, why)) BERR("cull distance as clip distance: %s", why.c_str());
      else if (replaced) { code = c2c.data(); size = c2c.size(); }
    }
    std::vector<uint8_t> cdiv;
    if (dxil_opt_enabled() || const_div_fix()) {
      int opt_n = 0, cdiv_n = 0;
      why.clear();
      if (!dxil_optimize_and_fix_const_div(code, size, dxil_opt_enabled(), const_div_fix(), &cdiv, &opt_n, &cdiv_n, why))
        BERR("dxil opt/const-div pass: %s", why.c_str());
      else if (opt_n || cdiv_n) { code = cdiv.data(); size = cdiv.size(); }
    }
    std::vector<uint8_t> msc_low;
    if (dxil_needs_msc_lowering(code, size)) {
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
  IRObject *vso = nullptr, *gso = nullptr, *dso = nullptr, *gso2 = nullptr; // gso: GS (gs-only) or HS (tess); gso2: GS when tess+GS
  IRShaderReflection *vr = m.IRShaderReflectionCreate(), *gr = m.IRShaderReflectionCreate(),
                     *dr = m.IRShaderReflectionCreate(), *gr2 = m.IRShaderReflectionCreate();
  IRMetalLibBinary *vbin = m.IRMetalLibBinaryCreate(), *gbin = m.IRMetalLibBinaryCreate(), *sbin = m.IRMetalLibBinaryCreate(),
                   *dbin = m.IRMetalLibBinaryCreate(), *gbin2 = m.IRMetalLibBinaryCreate();
  do {
    if (!(vso = compile(a->vs, a->vs_size, IRShaderStageVertex, "vertex shader"))) break;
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
      if (!(dso = compile(a->ds, a->ds_size, IRShaderStageDomain, "domain shader"))) break;
      m.IRObjectGetMetalLibBinary(gso, IRShaderStageHull, gbin);
      m.IRObjectGetReflection(gso, IRShaderStageHull, gr);
      m.IRObjectGetMetalLibBinary(dso, IRShaderStageDomain, dbin);
      m.IRObjectGetReflection(dso, IRShaderStageDomain, dr);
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
      if (a->gs) {
        // Combined tessellation + geometry shader (IRRuntimeNewGeometryTessellationEmulationPipeline):
        // GS consumes the tessellator's output primitive (point, line, or triangle).
        const IRInputTopology gs_topo = out->tess_prim == IRTessellatorOutputPoint  ? IRInputTopologyPoint
                                      : out->tess_prim == IRTessellatorOutputLine   ? IRInputTopologyLine
                                                                                    : IRInputTopologyTriangle;
        m.IRCompilerSetInputTopology(c.get(), gs_topo);
        if (!(gso2 = compile(a->gs, a->gs_size, IRShaderStageGeometry, "geometry shader"))) break;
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
      if (a->gs && !(out->gs = library(gbin2))) break;
    } else {
      if (!(out->gs = library(gbin))) break;
    }
    out->stage_in_fn = out->stage_in.functionNames.firstObject;
    ok = out->stage_in_fn != nil;
    if (!ok) error = "stage-in library has no function";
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

} // namespace


// Source1 blend factors Metal cannot honour: several colour attachments (Metal aborts; D3D12 leaves
// it undefined) or a pixel shader with no second output (Metal refuses the pipeline). Cyberpunk
// 2077's mirror glass is both (three targets, src + dst * SRC1_COLOR, SV_Target1 declared but never
// written): D3D12 hardware leaves the reflection behind it visible, so missing source 1 reads as 1
// (Source1 -> One, OneMinusSource1 -> Zero). The Source0 twins used before multiplied the reflection
// by the dark glass colour: black mirrors. D3D12MTL_DUAL_SRC1_MISSING=src0 brings the twins back.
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

// Sample counts the GPU lacks (8 on Apple7) become the largest it has, for render targets and
// pipelines alike, so that they still match.
NSUInteger metal_sample_count(id<MTLDevice> dev, uint32_t n) {
  NSUInteger c = n ? n : 1;
  while (c > 1 && ![dev supportsTextureSampleCount:c]) c >>= 1;
  return c;
}

// The component type (1 uint, 2 sint, 3 float; 0 unknown) of a vertex shader input named
// SEMANTICn, from the container's input signature (ISG1 for DXIL, ISGN for DXBC).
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
    const uint32_t esize = isg1 ? 32 : 24, base = isg1 ? 4 : 0; // ISG1 starts with the stream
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


// A D3D12 mesh shader pipeline: MSC converts the amplification shader to a Metal object function and the mesh shader
// to a mesh function; DispatchMesh is drawMeshThreadgroups (the object grid, or the mesh grid without an
// amplification shader).
static uint32_t pso_create_mesh(Device *d, RootSignature *rs, d3dmtl_graphics_pso_create *a) {
  std::string error;
  id<MTLLibrary> asLib = nil, msLib = nil, psLib = nil;
  NSString *asName = nil, *msName = nil, *psName = nil;
  uint32_t as_threads[3] = {0, 0, 0}, ms_threads[3] = {1, 1, 1};
  std::vector<std::pair<std::string, uint32_t>> as_info, ms_info;
  if (a->as && !convert(d, rs, (const void *)(uintptr_t)a->as, a->as_size, IRShaderStageAmplification, &asLib, &asName, error,
                        as_threads, &as_info))
    return placeholder_pso(&a->pso, "amplification shader: " + error, "graphics (mesh)");
  if (!convert(d, rs, (const void *)(uintptr_t)a->ms, a->ms_size, IRShaderStageMesh, &msLib, &msName, error, ms_threads, &ms_info))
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
  if (a->ps && !convert(d, rs, (const void *)(uintptr_t)a->ps, a->ps_size, IRShaderStageFragment, &psLib, &psName, error,
                        nullptr, nullptr, nullptr, mesh_writes_none, uses_single_target_dual_source(a), &mesh_a64_hsr,
                        mesh_allow_fbf, &mesh_a64_fbf, &mesh_fbf_space, &mesh_fbf_reg, mesh_int_rt))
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
    if (uint32_t payload = info(as_info, "#payload")) mpd.payloadMemoryLength = payload;
  }
  mpd.meshFunctionDescriptor = fn(msLib, msName);
  mpd.requiredThreadsPerMeshThreadgroup = MTLSizeMake(ms_threads[0], ms_threads[1], ms_threads[2]);
  const uint64_t ms_n = (uint64_t)ms_threads[0] * ms_threads[1] * ms_threads[2];
  if (ms_n > 0 && (ms_n % 32) == 0) mpd.meshThreadgroupSizeIsMultipleOfThreadExecutionWidth = YES;
  const bool mesh_null_ps = !psLib;
  bool mesh_any_rt = false;
  for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++) mesh_any_rt |= (a->rt_format[i] != 0);
  if (mesh_null_ps && mesh_any_rt) {
    psLib = get_null_ps_library(d);
    psName = @"d3d12mtl_null_ps";
  }
  if (psLib) mpd.fragmentFunctionDescriptor = fn(psLib, msName && mesh_null_ps ? @"d3d12mtl_null_ps" : psName);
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

uint32_t pso_create_graphics_now(d3dmtl_graphics_pso_create *a) {
  Msc &m = msc();
  if (!m.ok) { set_error(a->error, sizeof(a->error), m.error); return D3DMTL_E_FAIL; }
  Device *d = dev(a->device);
  auto *rs = reinterpret_cast<RootSignature *>((uintptr_t)a->rootsig);
  std::string error;
  if (a->skipped_stages & (D3DMTL_STAGE_HS | D3DMTL_STAGE_DS))
    return placeholder_pso(&a->pso, "tessellation not emulated (off, or with a geometry shader)", "graphics");
  if (a->ms) return pso_create_mesh(d, rs, a);

  id<MTLLibrary> vsLib = nil, psLib = nil;
  NSString *vsName = nil, *psName = nil;
  std::vector<std::pair<std::string, uint32_t>> inputs;
  GsCompiled gsc;
  const void *use_vs = (const void *)(uintptr_t)a->vs;
  uint64_t use_vs_size = a->vs_size;
  std::vector<uint8_t> collapsed_vs_buf;
  bool collapsed_gs = false;
  RootSignature *vs_rs = rs;
  uint32_t collapsed_inst_mult = 1;
  if (a->gs && !a->hs && !a->ds && !a->num_so_entries && a->vs && a->vs_size && a->gs_size &&
      a->topology_class == MTLPrimitiveTopologyClassTriangle && gs_passthrough_collapse_enabled()) {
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
        // Cache cubemap GS CB inspection by GS bytes to avoid repeated disassembly across PSOs.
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
  bool use_stream_out = false;
  bool so_no_raster = false;
  uint32_t so_max_verts = 1;
  RootSignature::SoRootSig *so_rs_info = nullptr;
  uint32_t so_resolved_strides[D3DMTL_MAX_SO_SLOTS] = {};
  std::vector<uint8_t> so_vs_buf, so_gs_buf;
  RootSignature *gs_rs = rs;
  // VS + GS + StreamOutput: collapse passthrough point GS into fast VS-only SO, else rewrite GS for SO.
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
      use_gs_emu = false; // fall through to VS-only SO path below
    } else if (conv_ok) {
      auto *so_entries = reinterpret_cast<const d3dmtl_so_entry *>((uintptr_t)a->so_entries);
      if (dxil_emulate_stream_out(gs_p, gs_n, so_entries, a->num_so_entries, a->so_strides, false,
                                  so_resolved_strides, &so_gs_buf, so_err, &so_max_verts)) {
        if ((so_rs_info = get_so_rootsig(rs)) != nullptr) {
          gs_rs = so_rs_info->rs.get();
          use_stream_out = true;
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
  if (collapsed_gs) {
    if (!convert(d, vs_rs, use_vs, use_vs_size, IRShaderStageVertex, &vsLib, &vsName, error, nullptr, &inputs,
                 nullptr, false, false, nullptr, false, nullptr, nullptr, nullptr, 0, &vs_cache_key)) {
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
  if (use_gs_emu) {
    if (!compile_gs(d, gs_rs, a, &gsc, error, so_gs_buf.empty() ? nullptr : so_gs_buf.data(), so_gs_buf.size()))
      return placeholder_pso(&a->pso, error, a->hs ? "graphics (tessellation)" : "graphics (geometry shader)");
    vsName = gsc.vs_fn;
  } else if (!collapsed_gs && !convert(d, vs_rs, use_vs, use_vs_size, IRShaderStageVertex, &vsLib, &vsName, error, nullptr,
                                       &inputs, nullptr, false, false, nullptr, false, nullptr, nullptr, nullptr, 0,
                                       &vs_cache_key)) {
    if (unsupported_feature(error) || a->skipped_stages) return placeholder_pso(&a->pso, error, "graphics");
    set_error(a->error, sizeof(a->error), "vertex shader: " + error);
    return D3DMTL_E_INVALIDARG;
  }
  uint32_t logic_ops[D3DMTL_MAX_RTS] = {};
  bool any_lop = false;
  bool writes_rt = false;
  for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++) {
    any_lop |= (logic_ops[i] = a->blend[i].logic_op) != 0;
    writes_rt |= a->rt_write_mask[i] != 0;
  }
  const d3dmtl_depth_stencil &ds = a->depth_stencil;
  const bool writes_none = !writes_rt && !(ds.depth_enable && ds.depth_write) && !(ds.stencil_enable && ds.stencil_write_mask);
  const bool dual_src = uses_single_target_dual_source(a);
  const bool ps_allow_fbf = writes_none && !ds.depth_enable && !ds.stencil_enable && a->num_rts == 0 && rs != nullptr && a64_fbf();
  bool ps_a64_hsr = false, ps_a64_fbf = false;
  uint32_t ps_fbf_space = 0, ps_fbf_reg = 0, ps_fbf_top = 0;
  int32_t ps_fbf_idx = -1;
  const uint8_t ps_int_rt = compute_int_rt_mask(a);
  if (a->ps && !convert(d, rs, (const void *)(uintptr_t)a->ps, a->ps_size, IRShaderStageFragment, &psLib, &psName, error, nullptr,
                        nullptr, any_lop ? logic_ops : nullptr, writes_none, dual_src, &ps_a64_hsr,
                        ps_allow_fbf, &ps_a64_fbf, &ps_fbf_space, &ps_fbf_reg, ps_int_rt, &ps_cache_key)) {
    if (unsupported_feature(error) || a->skipped_stages) return placeholder_pso(&a->pso, error, "graphics");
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
    // Object function = the vertex shader (MSC's ".dxil_irconverter_object_shader" variant, linked
    // with the stage-in function), mesh function = the geometry shader; both specialized as
    // IRRuntimeNewGeometryEmulationPipeline does. With tessellation, as
    // IRRuntimeNewGeometryTessellationEmulationPipeline: the hull shader is linked to the object stage,
    // the tessellator and the domain shader to the mesh stage (MSC's passthrough geometry shader).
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
      if (a->gs) {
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
    if (gs_null_ps && gs_any_rt) {
      psLib = get_null_ps_library(d);
      psName = @"d3d12mtl_null_ps";
    }
    if (psLib) mpd.fragmentFunctionDescriptor = fn(psLib, gs_null_ps ? @"d3d12mtl_null_ps" : psName);
    for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++) {
      auto *ca = mpd.colorAttachments[i];
      ca.pixelFormat = (MTLPixelFormat)a->rt_format[i];
      ca.writeMask = gs_null_ps ? MTLColorWriteMaskNone : write_mask(a->rt_write_mask[i]);
      const d3dmtl_blend_rt &b = a->blend[i];
      if (!gs_null_ps && b.enable && is_blendable_mtl_format(a->rt_format[i])) {
        ca.blendingState = MTL4BlendStateEnabled;
        ca.sourceRGBBlendFactor = blend_factor(b.src);
        ca.destinationRGBBlendFactor = blend_factor(b.dst);
        ca.rgbBlendOperation = blend_op(b.op);
        ca.sourceAlphaBlendFactor = blend_factor(b.src_alpha);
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
    P->tess_has_gs = tess && (a->gs != 0);
    P->gs_vertex_size = gsc.vertex_size;
    P->gs_max_prims = gsc.max_prims;
    P->gs_instance_count = gsc.gs_instance_count;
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
      P->so_max_verts = std::max<uint32_t>(1u, so_max_verts);
      P->so_cb_offset = so_rs_info->cb_offset;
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
  if (gfx_null_ps && gfx_any_rt) {
    psLib = get_null_ps_library(d);
    psName = @"d3d12mtl_null_ps";
  }
  if (psLib) {
    MTL4LibraryFunctionDescriptor *ff = [MTL4LibraryFunctionDescriptor new];
    ff.library = psLib;
    ff.name = gfx_null_ps ? @"d3d12mtl_null_ps" : psName;
    rpd.fragmentFunctionDescriptor = ff;
  }
  for (uint32_t i = 0; i < a->num_rts && i < D3DMTL_MAX_RTS; i++) {
    auto *ca = rpd.colorAttachments[i];
    ca.pixelFormat = (MTLPixelFormat)a->rt_format[i];
    ca.writeMask = gfx_null_ps ? MTLColorWriteMaskNone : write_mask(a->rt_write_mask[i]);
    const d3dmtl_blend_rt &b = a->blend[i];
    if (!gfx_null_ps && b.enable && is_blendable_mtl_format(a->rt_format[i])) {
      ca.blendingState = MTL4BlendStateEnabled;
      ca.sourceRGBBlendFactor = blend_factor(b.src);
      ca.destinationRGBBlendFactor = blend_factor(b.dst);
      ca.rgbBlendOperation = blend_op(b.op);
      ca.sourceAlphaBlendFactor = blend_factor(b.src_alpha);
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
  // Vertex input: MSC's "Metal vertex fetch". Shader input i (reflection) is Metal attribute
  // 11 + i (kIRStageInAttributeStartIndex); D3D12 input slot s (0..23) is buffer 6 + s
  // (kIRVertexBufferBindPoint), while high D3D12 slots (24..31) remap onto unused physical slots < 24.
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
        // D3D12 reads 0 for an input the layout lacks (Cyberpunk's vehicle shaders rely on it):
        // the attribute reads one constant element of a zero buffer bound after the vertex buffers.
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
      vd.attributes[attr].format = (MTLVertexFormat)e->vertex_format;
      vd.attributes[attr].offset = e->offset;
      vd.attributes[attr].bufferIndex = buf;
      vd.layouts[buf].stride = MTLBufferLayoutStrideDynamic;
      if (e->per_instance && collapsed_inst_mult > 1 && e->step_rate == 0) {
        vd.layouts[buf].stepFunction = MTLVertexStepFunctionConstant;
        vd.layouts[buf].stepRate = 0;
      } else {
        vd.layouts[buf].stepFunction = e->per_instance ? MTLVertexStepFunctionPerInstance : MTLVertexStepFunctionPerVertex;
        vd.layouts[buf].stepRate = e->per_instance ? std::max<uint32_t>(1, e->step_rate) * collapsed_inst_mult : 1;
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
  rpd.inputPrimitiveTopology = (MTLPrimitiveTopologyClass)a->topology_class;
  if (use_stream_out && so_no_raster) rpd.rasterizationEnabled = NO;
  if (gfx_null_ps && !gfx_any_rt && !ds.depth_enable && !ds.stencil_enable) rpd.rasterizationEnabled = NO;

  bool used_dsb_fallback = false;
  MTL4CompilerTaskOptions *task_opts = pso_task_options(d);
  pso = compile_pso(d, &nserr, [&](id<MTL4Compiler> c, NSError **e) {
    return [c newRenderPipelineStateWithDescriptor:rpd compilerTaskOptions:task_opts error:e];
  });
  // A vertex shader with no outputs (it only writes UAVs): D3D12 just runs it, Metal wants
  // rasterization off for that.
  if (!pso && nserr && strstr(nserr.localizedDescription.UTF8String, "return type is void")) {
    rpd.rasterizationEnabled = NO;
    nserr = nil;
    pso = compile_pso(d, &nserr, [&](id<MTL4Compiler> c, NSError **e) {
      return [c newRenderPipelineStateWithDescriptor:rpd compilerTaskOptions:task_opts error:e];
    });
  }
  // Dual-source blend factors with a pixel shader that writes no second output: D3D12 accepts
  // the pipeline (UE with virtual shadow maps off, Cyberpunk's mirror glass), Metal refuses it.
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
  P->writes_uav = use_stream_out || dxil_declares_uav(use_vs, use_vs_size) ||
                  (a->ps && dxil_declares_uav((const void *)(uintptr_t)a->ps, a->ps_size));
  P->vs_reads = dxil_declares_resource(use_vs, use_vs_size);
  P->samples = rpd.rasterSampleCount;
  P->has_high_vb = has_high_vb;
  memcpy(P->vb_phys_to_d3d, phys_to_d3d, sizeof(phys_to_d3d));
  P->rt_remap_inherited = remap_inh;
  P->gs_inst_mult = collapsed_inst_mult;
  if (use_stream_out && so_rs_info) {
    P->stream_out = true;
    P->so_cb_offset = so_rs_info->cb_offset;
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
  if (P && P->async) P->async->destroy_async(); // non-blocking if still queued/compiling
  delete P;
  return D3DMTL_OK;
}

// Whether a DXIL container's PSV0 part lists a UAV binding (true when it cannot tell).
// Shader model 5 (DXBC) has no PSV0 part: its RDEF part lists the bound resources (D3D_SHADER_INPUT_TYPE:
// 4 RWTyped, 6 RWStructured, 8 RWByteAddress, 9 Append, 10 Consume, 11 RWStructured with counter).
// Returns -1 when it cannot tell.
// Shipping shaders are often stripped of RDEF: then the SHEX/SHDR token stream's declarations tell
// (dcl_uav_typed 156, dcl_uav_raw 157, dcl_uav_structured 158; custom data 53 carries its length).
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
    memcpy(&len, q + 4, 4); // dwords, version and length tokens included
    if (len * 4ull > psize) return -1;
    for (uint32_t k = 2; k < len;) {
      uint32_t tok;
      memcpy(&tok, q + 4 * k, 4);
      const uint32_t op = tok & 0x7ff;
      uint32_t n = (tok >> 24) & 0x7f;
      if (op == 53) { // customdata: length in the next token
        if (k + 1 >= len) return -1;
        memcpy(&n, q + 4 * (k + 1), 4);
      }
      if (op >= 156 && op <= 158) return 1;
      if (srv && (op == 88 || op == 161 || op == 162)) return 1; // dcl_resource, _raw, _structured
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
    const uint8_t minor = q[16], major = q[17]; // RDEF header: cb count, cb offset, bind count, bind offset, minor, major, type
    const uint32_t esize = major > 5 || (major == 5 && minor >= 1) ? 40 : 32; // SM 5.1 adds space and id
    if ((uint64_t)roff + (uint64_t)count * esize > psize) return -1;
    for (uint32_t k = 0; k < count; k++) {
      uint32_t type;
      memcpy(&type, q + roff + k * esize + 4, 4);
      if (type == 4 || (type >= 6 && type != 7 && type <= 11)) return 1;
      if (srv && (type == 1 || type == 2 || type == 5 || type == 7)) return 1; // tbuffer, texture, structured, byte address
    }
    return 0;
  }
  return -1;
}

// srv: SRVs count too (the shader reads more than constant buffers).
static bool dxil_declares(const void *ptr, uint64_t size, bool srv) {
  const uint8_t *p = (const uint8_t *)ptr;
  if (!p || size < 32 || memcmp(p, "DXBC", 4)) return true;
  uint32_t parts;
  memcpy(&parts, p + 28, 4);
  // DXBC (no PSV0): the RDEF part (dxilconv's DXIL has PSV0, the game's bytecode is what we get here)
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
      if (type >= 6 && type <= 9) return true; // UAVTyped, UAVRaw, UAVStructured, ...WithCounter
      if (srv && type >= 3 && type <= 5) return true; // SRVTyped, SRVRaw, SRVStructured
    }
    return false;
  }
  return true;
}
bool dxil_declares_uav(const void *ptr, uint64_t size) { return dxil_declares(ptr, size, false); }
bool dxil_declares_resource(const void *ptr, uint64_t size) { return dxil_declares(ptr, size, true); }


// The shader's declared features, from its DXIL container (for logs): shader model, SFI0 feature
// flags that matter for speed, PSV0's expected wave size.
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
  id<MTLLibrary> lib = nil;
  NSString *name = nil;
  uint32_t threads[3] = {1, 1, 1};
  std::string cs_cache_key;
  if (!convert(d, rs, (const void *)(uintptr_t)a->cs, a->cs_size, IRShaderStageCompute, &lib, &name, error, threads,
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
  memcpy(a->threads, threads, sizeof(threads));
  a->pso = (d3dmtl_handle)(uintptr_t)P;
  P->id = ++pso_counter;
  P->name = name.UTF8String;
  BLOG("compute PSO #%u %s, numthreads %u,%u,%u; %s; Metal: simd %lu, max threads %lu, threadgroup memory %lu B", P->id,
       name.UTF8String, threads[0], threads[1], threads[2], dxil_feature_text((const void *)(uintptr_t)a->cs, a->cs_size).c_str(),
       (unsigned long)pso.threadExecutionWidth, (unsigned long)pso.maxTotalThreadsPerThreadgroup,
       (unsigned long)pso.staticThreadgroupMemoryLength);
  snprintf(a->error, sizeof(a->error), "%s #%u", name.UTF8String, P->id); // for D3D12MTL_TRACE_PS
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
  if (const char *dir = getenv("D3D12MTL_DUMP_DIR")) {
    if (dump_match(name.UTF8String)) {
      std::string path = std::string(dir) + "/" + std::to_string(P->id) + "_" + name.UTF8String + ".cs.dxil";
      if (FILE *f = fopen(path.c_str(), "wb")) { fwrite((const void *)(uintptr_t)a->cs, 1, a->cs_size, f); fclose(f); }
    }
  }
  return D3DMTL_OK;
}

} // namespace d3d12mtl::backend


namespace d3d12mtl::backend {

bool dxil_declares_uav(const void *ptr, uint64_t size);

// ---- Pipelines compiled on background threads (D3D12MTL_ASYNC_PSO) ----
// Create*PipelineState converts DXIL with Metal Shader Converter and compiles the Metal pipeline:
// milliseconds with the shader cache warm, much more on a first run (thousands of shaders). By
// default (mode 1) the work runs on a pool of worker threads (QoS user-initiated): the call waits a
// few ms, which covers cached pipelines, then returns a proxy. The first command list that uses the
// proxy waits for it, so results are as with synchronous creation, but compilation overlaps the
// game's own work until then. Mode 2 also skips draws of a still-compiling graphics pipeline that
// writes no UAV (a frame without that object); one-off draws (a lookup table drawn once) would then
// be lost, so it is not the default. D3D12MTL_SYNC_PSO=1 or D3D12MTL_ASYNC_PSO=0: synchronous.
// Debug options that need the shader names at creation (D3D12MTL_TRACE_PS, D3D12MTL_SKIP_PS) keep it
// synchronous too.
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

std::atomic<uint32_t> g_pso_in_flight{0}; // pipelines queued or compiling in the pool (HUD)
uint32_t pso_in_flight() { return g_pso_in_flight.load(); }

namespace {
// Dedicated malloc zone for temporary async PSO job payloads and deduplicated in-flight DXIL blobs.
// Keeping short-lived startup shader compile bursts out of DefaultMallocZone prevents permanent
// Pipeline / AsyncPso / MTL*PipelineState objects from pinning gigabytes of fragmented small slabs.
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
    if (st->state != AsyncPso::Queued) return; // already claimed by resolve_pso() / wait()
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
  fn = nullptr; // release copied shader bytecode immediately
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
    {
      std::lock_guard<std::mutex> g(m_);
      if (stopping_.load(std::memory_order_relaxed)) return;
      stopping_.store(true, std::memory_order_release);
      dropped.swap(jobs_);
      to_join.swap(threads_);
    }
    for (auto &st : dropped) {
      std::lock_guard<std::mutex> lg(st->m);
      if (st->state == AsyncPso::Queued) {
        st->create = nullptr;
        st->state = AsyncPso::Done;
        st->cv.notify_all();
        g_pso_in_flight.fetch_sub(1, std::memory_order_relaxed);
      }
    }
    cv_.notify_all();
    for (pthread_t t : to_join) pthread_join(t, nullptr);
  }
  uint32_t enqueue(std::shared_ptr<AsyncPso> st) {
    // Ensure libmetalirconverter is initialized before registering our LIFO atexit shutdown hook.
    msc();
    std::lock_guard<std::mutex> g(m_);
    if (stopping_.load(std::memory_order_relaxed)) return 0;
    if (threads_.empty()) {
      unsigned max_workers = 6u;
      uint64_t mem_bytes = 0;
      size_t mem_sz = sizeof(mem_bytes);
      if (sysctlbyname("hw.memsize", &mem_bytes, &mem_sz, nullptr, 0) == 0 && mem_bytes > 0 &&
          mem_bytes <= (16ull << 30)) {
        max_workers = 4u; // ECORE-01 / UMA-01: cap LLVM/MSC peak RSS on <=16 GB Macs
      }
      unsigned n = std::max(2u, std::min(max_workers, std::thread::hardware_concurrency() / 2));
      if (const char *e = getenv("D3D12MTL_PSO_THREADS")) n = std::max(1, atoi(e));
      num_workers_ = n;
      // macOS defaults secondary pthreads (std::thread) to a 512 KB stack, which overflows inside
      // DXC / Metal Shader Converter LLVM codegen on large (~50 KB) UE5 SM 6.6 shaders (e.g.
      // Black Myth: Wukong). Give compiler workers an 8 MB demand-paged stack.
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
      std::call_once(atexit_once, [] { std::atexit([] { pso_pool().shutdown(); }); });
    }
    uint32_t in_flight = ++g_pso_in_flight;
    uint32_t pk = g_pso_burst_peak.load(std::memory_order_relaxed);
    while (in_flight > pk && !g_pso_burst_peak.compare_exchange_weak(pk, in_flight, std::memory_order_relaxed)) {}
    jobs_.push_back(std::move(st));
    cv_.notify_one();
    return in_flight;
  }
  void shrink_if_empty() {
    std::lock_guard<std::mutex> g(m_);
    if (jobs_.empty()) {
      decltype(jobs_) empty;
      jobs_.swap(empty);
    }
  }
  void drain_device(uint64_t dev_h) {
    std::vector<std::shared_ptr<AsyncPso>> cancelled;
    {
      std::unique_lock<std::mutex> l(m_);
      for (auto it = jobs_.begin(); it != jobs_.end(); ) {
        if ((*it)->dev_handle == dev_h) {
          cancelled.push_back(std::move(*it));
          it = jobs_.erase(it);
        } else {
          ++it;
        }
      }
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
private:
  static void *worker_entry(void *arg) {
    static_cast<PsoPool *>(arg)->worker_loop();
    return nullptr;
  }
  void worker_loop() {
    // ECORE-01: keep background shader/PSO compilation on Apple Silicon E-cores so
    // game render/simulation threads keep uncontested P-cores and L2 cache.
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    pthread_setname_np("d3d12mtl.pso");
    for (;;) {
      std::shared_ptr<AsyncPso> job;
      {
        std::unique_lock<std::mutex> l(m_);
        cv_.wait(l, [&] { return stopping_.load(std::memory_order_relaxed) || !jobs_.empty(); });
        if (stopping_.load(std::memory_order_relaxed)) break;
        job = std::move(jobs_.front());
        jobs_.pop_front();
        running_++;
      }
      run_async_job(job);
      {
        std::lock_guard<std::mutex> l(m_);
        if (--running_ == 0) idle_cv_.notify_all();
      }
    }
  }
  std::mutex m_;
  std::condition_variable cv_;
  std::condition_variable idle_cv_;
  std::deque<std::shared_ptr<AsyncPso>, PsoZoneAllocator<std::shared_ptr<AsyncPso>>> jobs_;
  std::vector<pthread_t> threads_;
  std::atomic<bool> stopping_{false};
  unsigned num_workers_ = 0;
  uint32_t running_ = 0;
};
PsoPool &pso_pool() { static PsoPool &p = *new PsoPool; return p; }

// Runs `create` (which makes the real pipeline from copied inputs) in the pool. Returns the real
// pipeline when it is ready within the grace period, else a proxy.
Pipeline *start_async(uint64_t dev_handle, std::function<Pipeline *()> create, bool writes_uav) {
  if (pso_pool().is_stopping()) return create();
  auto st = std::make_shared<AsyncPso>();
  st->dev_handle = dev_handle;
  st->create = std::move(create);
  g_async_psos++;
  uint32_t in_flight = pso_pool().enqueue(st);
  if (in_flight == 0) return st->create ? st->create() : nullptr;
  static const int grace_ms = getenv("D3D12MTL_PSO_GRACE_MS") ? atoi(getenv("D3D12MTL_PSO_GRACE_MS")) : 8;
  // Skip the grace wait when all workers are already busy with a backlog (e.g. UE4/UE5 precompiling
  // thousands of shaders): waiting 8 ms per queued PSO wastes minutes without a chance to finish.
  if (grace_ms > 0 && in_flight <= pso_pool().worker_count()) {
    std::unique_lock<std::mutex> l(st->m);
    if (st->cv.wait_for(l, std::chrono::milliseconds(grace_ms), [&] { return st->state == AsyncPso::Done; }))
      return st->real.load(std::memory_order_acquire);
  }
  if (g_async_late++ == 0) BLOG("pipelines compile in the background (not ready within %d ms: the first command list using one waits)", grace_ms);
  auto *P = new Pipeline;
  P->placeholder = true; // until resolved, the proxy behaves as a pipeline whose draws are skipped
  P->writes_uav = writes_uav;
  P->name = "(compiling)";
  P->async = st;
  return P;
}
} // namespace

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
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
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
    if (state == Queued) {
      // Priority promotion: claim and compile this urgently needed PSO inline instead of stalling
      // behind thousands of background precompilation jobs in the FIFO pool.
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

Pipeline *resolve_pso(Pipeline *p, bool can_skip) {
  if (!p || !p->async) return p;
  if (Pipeline *r = p->async->ready()) return r;
  if (can_skip && async_pso_mode() == 2) {
    g_async_skips++;
    return p;
  }
  double t0 = CACurrentMediaTime();
  Pipeline *r = p->async->wait();
  g_async_waits++;
  g_async_wait_us += (uint64_t)((CACurrentMediaTime() - t0) * 1e6);
  return r ? r : p;
}

uint32_t pso_create_graphics(d3dmtl_graphics_pso_create *a) {
  if (!async_pso_mode()) return pso_create_graphics_now(a);
  // Copies of everything the game may free once the call returns, kept in the dedicated PSO job zone
  // and deduplicated across queued PSOs sharing identical DXIL shader bytecode.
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
  if (!P->async) memcpy(a->error, job->args.error, sizeof(a->error)); // names, as the synchronous path gives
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

  auto run = [mtl, plain_compiler, st, records, msc_dir]() {
    @autoreleasepool {
      const double t0 = CACurrentMediaTime();
      const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
      const unsigned nworkers = (unsigned)std::min<size_t>(records->size(), std::min(4u, std::max(1u, hw / 2u)));
      std::atomic<size_t> cursor{0};
      std::atomic<uint64_t> compiled{0};
      auto worker = [&]() {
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

} // namespace d3d12mtl::backend
