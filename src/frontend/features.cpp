// d3d12mtl — ID3D12Device::CheckFeatureSupport. SPDX-License-Identifier: LGPL-2.1-or-later
//
// Every answer is a promise to the application. What is implemented is reported; everything
// else is "not supported" (zeroed option structs), which engines handle by taking their
// fallback paths. Values for Apple GPUs: SIMD width 32, unified memory, tile-based.
#include "frontend.hpp"
#include "format_caps.hpp"
#include "../common/formats.hpp"

#include <algorithm>

namespace d3d12mtl {

namespace {
bool experimental_atomic64() {
  static const bool on = [] {
    const char *v = std::getenv("D3D12MTL_ATOMIC64");
#ifdef _WIN32
    char buf[8];
    if (!v && GetEnvironmentVariableA("D3D12MTL_ATOMIC64", buf, sizeof(buf))) v = buf[0] == '1' ? "1" : nullptr;
#endif
    return v && v[0] == '1';
  }();
  return on;
}
// Native 16-bit shader ops (OPTIONS4), reported by default since 2026-11-30 (D3D12MTL_NATIVE16=0 turns
// it off). Apple GPUs run half at ~1.5x the float rate (our bench: 915 vs 617 G FMA/s) and Metal Shader
// Converter translates DXIL's 16-bit types (m4_native16). Without it, HelixSR's FSR 4 picked an int8
// dot-product path that runs 3.5x slower than fp32 on M1 (74 vs 13 ms a frame).
bool native16() {
  static const bool on = [] {
    const char *v = std::getenv("D3D12MTL_NATIVE16");
#ifdef _WIN32
    char buf[8];
    if (!v && GetEnvironmentVariableA("D3D12MTL_NATIVE16", buf, sizeof(buf))) v = buf[0] == '0' ? "0" : "1";
#endif
    return !v || v[0] != '0';
  }();
  return on;
}
// D3D12MTL_TILED_RESOURCES=0 / D3D12MTL_RAYTRACING=0: report none, for a game that breaks when they are exposed.
bool env_on(const char *name) {
  const char *v = getenv_any(name);
  return !v || v[0] != '0';
}
template <class T> T *zeroed(void *data, UINT size) {
  if (size != sizeof(T)) return nullptr;
  memset(data, 0, sizeof(T));
  return static_cast<T *>(data);
}
} // namespace

HRESULT STDMETHODCALLTYPE Device::CheckFeatureSupport(D3D12_FEATURE feature, void *data, UINT size) {
  HRESULT hr = check_feature(feature, data, size);
  // Bring-up trace: which capabilities games ask for, and what we said.
  static std::atomic<uint64_t> seen{0};
  uint64_t bit = 1ull << ((unsigned)feature & 63);
  if (!(seen.fetch_or(bit) & bit) || feature == D3D12_FEATURE_SHADER_MODEL || feature == D3D12_FEATURE_FEATURE_LEVELS) {
    uint32_t first = size >= 4 ? *static_cast<const uint32_t *>(data) : 0;
    log_printf("d3d12mtl feature: ", "%u (size %u) -> %#x, first field %#x", feature, size, (unsigned)hr, first);
  }
  return hr;
}

HRESULT Device::check_feature(D3D12_FEATURE feature, void *data, UINT size) {
  if (!data) return E_INVALIDARG;
#define FEATURE(T, name)                                                                           \
  auto *name = zeroed<T>(data, size);                                                              \
  if (!name) return E_INVALIDARG;
  switch (feature) {
  case D3D12_FEATURE_D3D12_OPTIONS: {
    // Read the requested fields first? No: D3D12_OPTIONS is all output.
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS, o)
    // Metal takes the layer and viewport from the vertex stage (render_target_array_index,
    // viewport_array_index), so engines need no geometry shader for volume/cube rendering.
    o->VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation = TRUE;
    // Tier 3: the whole heap is reachable (MSC tables and SM 6.6 heap indexing are bindless).
    o->ResourceBindingTier = D3D12_RESOURCE_BINDING_TIER_3;
    o->TiledResourcesTier = supports_placement_sparse() && env_on("D3D12MTL_TILED_RESOURCES") ? D3D12_TILED_RESOURCES_TIER_4
                                                                                      : D3D12_TILED_RESOURCES_TIER_NOT_SUPPORTED;
    o->ResourceHeapTier = D3D12_RESOURCE_HEAP_TIER_2;
    o->ConservativeRasterizationTier = D3D12_CONSERVATIVE_RASTERIZATION_TIER_NOT_SUPPORTED;
    o->CrossNodeSharingTier = D3D12_CROSS_NODE_SHARING_TIER_NOT_SUPPORTED;
    o->MaxGPUVirtualAddressBitsPerResource = 40;
    o->TypedUAVLoadAdditionalFormats = TRUE;
    o->OutputMergerLogicOp = TRUE;
    return S_OK;
  }
  case D3D12_FEATURE_ARCHITECTURE: {
    auto *a = static_cast<D3D12_FEATURE_DATA_ARCHITECTURE *>(data);
    if (size != sizeof(*a) || a->NodeIndex != 0) return E_INVALIDARG;
    a->TileBasedRenderer = TRUE;
    a->UMA = TRUE;
    a->CacheCoherentUMA = TRUE;
    return S_OK;
  }
  case D3D12_FEATURE_ARCHITECTURE1: {
    auto *a = static_cast<D3D12_FEATURE_DATA_ARCHITECTURE1 *>(data);
    if (size != sizeof(*a) || a->NodeIndex != 0) return E_INVALIDARG;
    a->TileBasedRenderer = TRUE;
    a->UMA = TRUE;
    a->CacheCoherentUMA = TRUE;
    a->IsolatedMMU = TRUE;
    return S_OK;
  }
  case D3D12_FEATURE_FEATURE_LEVELS: {
    auto *f = static_cast<D3D12_FEATURE_DATA_FEATURE_LEVELS *>(data);
    if (size != sizeof(*f)) return E_INVALIDARG;
    f->MaxSupportedFeatureLevel = (D3D_FEATURE_LEVEL)0;
    for (UINT i = 0; i < f->NumFeatureLevels; i++)
      if (f->pFeatureLevelsRequested[i] <= kMaxFeatureLevel)
        f->MaxSupportedFeatureLevel = std::max(f->MaxSupportedFeatureLevel, f->pFeatureLevelsRequested[i]);
    return f->MaxSupportedFeatureLevel ? S_OK : DXGI_ERROR_UNSUPPORTED;
  }
  case D3D12_FEATURE_SHADER_MODEL: {
    auto *s = static_cast<D3D12_FEATURE_DATA_SHADER_MODEL *>(data);
    if (size != sizeof(*s)) return E_INVALIDARG;
    // Metal Shader Converter 4.0.3 supports up to SM 6.8 (including ms_6_8/as_6_8/ps_6_8/cs_6_8;
    // Work Graphs & Sampler Feedback remain reported unsupported in OPTIONS7/OPTIONS21).
    // D3D12MTL_SHADER_MODEL=66|67|68 overrides the cap for A/B compatibility testing.
    static const D3D_SHADER_MODEL max_sm = [] {
      const char *e = getenv_any("D3D12MTL_SHADER_MODEL");
      if (e) {
        int v = atoi(e);
        if (v == 66) return D3D_SHADER_MODEL_6_6;
        if (v == 67) return D3D_SHADER_MODEL_6_7;
        if (v == 68) return D3D_SHADER_MODEL_6_8;
      }
      return D3D_SHADER_MODEL_6_8;
    }();
    s->HighestShaderModel = std::min(s->HighestShaderModel, max_sm);
    return S_OK;
  }
  case D3D12_FEATURE_ROOT_SIGNATURE: {
    auto *r = static_cast<D3D12_FEATURE_DATA_ROOT_SIGNATURE *>(data);
    if (size != sizeof(*r)) return E_INVALIDARG;
    r->HighestVersion = std::min(r->HighestVersion, D3D_ROOT_SIGNATURE_VERSION_1_1);
    return S_OK;
  }
  case D3D12_FEATURE_FORMAT_SUPPORT: {
    auto *s = static_cast<D3D12_FEATURE_DATA_FORMAT_SUPPORT *>(data);
    if (size != sizeof(*s)) return E_INVALIDARG;
    return query_dxgi_format_support(s->Format, s->Support1, s->Support2);
  }
  case D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS: {
    auto *m = static_cast<D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS *>(data);
    if (size != sizeof(*m)) return E_INVALIDARG;
    if (!is_valid_dxgi_format_enum(m->Format)) return E_INVALIDARG;
    m->NumQualityLevels = msaa_quality_levels(m->Format, m->SampleCount);
    return S_OK;
  }
  case D3D12_FEATURE_FORMAT_INFO: {
    auto *f = static_cast<D3D12_FEATURE_DATA_FORMAT_INFO *>(data);
    if (size != sizeof(*f)) return E_INVALIDARG;
    return query_dxgi_format_plane_count(f->Format, f->PlaneCount);
  }
  case D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT: {
    FEATURE(D3D12_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT, g)
    g->MaxGPUVirtualAddressBitsPerResource = 40;
    g->MaxGPUVirtualAddressBitsPerProcess = 40;
    return S_OK;
  }
  case D3D12_FEATURE_D3D12_OPTIONS1: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS1, o)
    o->WaveOps = TRUE; // MSC supports SM 6.0 wave intrinsics
    o->WaveLaneCountMin = 32;
    o->WaveLaneCountMax = 32;
    o->TotalLaneCount = 32 * 16 * 32; // order of magnitude for a 16-core GPU; engines use it to size work
    o->ExpandedComputeResourceStates = TRUE;
    o->Int64ShaderOps = TRUE;
    return S_OK;
  }
  case D3D12_FEATURE_D3D12_OPTIONS9: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS9, o)
    // 64-bit atomics on typed resources: Apple7 (M1) GPUs have no hardware for them. Off unless
    // D3D12MTL_ATOMIC64=1 asks for an experiment (shaders that use them may then fail).
    o->AtomicInt64OnTypedResourceSupported = experimental_atomic64();
    o->AtomicInt64OnGroupSharedSupported = experimental_atomic64();
    o->WaveMMATier = D3D12_WAVE_MMA_TIER_NOT_SUPPORTED;
    return S_OK;
  }
  case D3D12_FEATURE_D3D12_OPTIONS11: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS11, o)
    o->AtomicInt64OnDescriptorHeapResourceSupported = experimental_atomic64();
    return S_OK;
  }
  case D3D12_FEATURE_COMMAND_QUEUE_PRIORITY: {
    auto *q = static_cast<D3D12_FEATURE_DATA_COMMAND_QUEUE_PRIORITY *>(data);
    if (size != sizeof(*q)) return E_INVALIDARG;
    q->PriorityForTypeIsSupported = q->Priority != D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME;
    return S_OK;
  }
  case D3D12_FEATURE_SHADER_CACHE: {
    FEATURE(D3D12_FEATURE_DATA_SHADER_CACHE, c)
    c->SupportFlags = D3D12_SHADER_CACHE_SUPPORT_SINGLE_PSO | D3D12_SHADER_CACHE_SUPPORT_LIBRARY;
    return S_OK;
  }
  case D3D12_FEATURE_D3D12_OPTIONS5: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS5, o)
    o->RenderPassesTier = D3D12_RENDER_PASS_TIER_0;
    // Inline RayQuery + BLAS/TLAS (DXR 1.1) is implemented, but DXR 1.0 raytracing pipelines
    // (CreateStateObject / DispatchRays) are not yet. Keep opt-in (D3D12MTL_RAYTRACING=1) so games
    // that initialize DXR 1.0 state objects at startup whenever RaytracingTier >= 1.0 (e.g. Cyberpunk 2077)
    // do not fail during startup.
    static const bool rt_opt_in = [] {
      const char *e = getenv_any("D3D12MTL_RAYTRACING");
      return e && *e != '0';
    }();
    o->RaytracingTier = supports_raytracing() && rt_opt_in ? D3D12_RAYTRACING_TIER_1_1 : D3D12_RAYTRACING_TIER_NOT_SUPPORTED;
    return S_OK;
  }
  case D3D12_FEATURE_D3D12_OPTIONS7: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS7, o)
    // Mesh and amplification shaders through MSC and Metal mesh pipelines (Apple7+); D3D12MTL_MESH_SHADERS=0 reports none.
    static const bool mesh = !getenv_any("D3D12MTL_MESH_SHADERS") || *getenv_any("D3D12MTL_MESH_SHADERS") != '0';
    o->MeshShaderTier = mesh ? D3D12_MESH_SHADER_TIER_1 : D3D12_MESH_SHADER_TIER_NOT_SUPPORTED;
    o->SamplerFeedbackTier = D3D12_SAMPLER_FEEDBACK_TIER_NOT_SUPPORTED;
    return S_OK;
  }
  // Option blocks whose every capability is "not supported" here.
#define NOT_SUPPORTED(F, T)                                                                        \
  case F: {                                                                                        \
    FEATURE(T, o)                                                                                  \
    (void)o;                                                                                       \
    return S_OK;                                                                                   \
  }
    NOT_SUPPORTED(D3D12_FEATURE_D3D12_OPTIONS2, D3D12_FEATURE_DATA_D3D12_OPTIONS2)
  case D3D12_FEATURE_D3D12_OPTIONS3: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS3, o)
    o->CopyQueueTimestampQueriesSupported = TRUE;
    o->CastingFullyTypedFormatSupported = TRUE;
    o->WriteBufferImmediateSupportFlags = D3D12_COMMAND_LIST_SUPPORT_FLAG_NONE;
    o->ViewInstancingTier = D3D12_VIEW_INSTANCING_TIER_NOT_SUPPORTED;
    o->BarycentricsSupported = FALSE;
    return S_OK;
  }
  case D3D12_FEATURE_D3D12_OPTIONS12: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS12, o)
    o->EnhancedBarriersSupported = TRUE;      // Barrier() on ID3D12GraphicsCommandList7
    o->RelaxedFormatCastingSupported = TRUE;  // castable formats make views in other formats
    return S_OK;
  }
  case D3D12_FEATURE_D3D12_OPTIONS4: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS4, o)
    o->Native16BitShaderOpsSupported = native16();
    return S_OK;
  }
  case D3D12_FEATURE_D3D12_OPTIONS6: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS6, o)
    const char *vrs_env = getenv_any("D3D12MTL_VRS");
    const bool vrs = !(vrs_env && vrs_env[0] == '0');
    o->AdditionalShadingRatesSupported = vrs ? TRUE : FALSE;
    o->PerPrimitiveShadingRateSupportedWithViewportIndexing = FALSE;
    o->VariableShadingRateTier = vrs ? D3D12_VARIABLE_SHADING_RATE_TIER_1 : D3D12_VARIABLE_SHADING_RATE_TIER_NOT_SUPPORTED;
    o->ShadingRateImageTileSize = 0;
    o->BackgroundProcessingSupported = FALSE;
    return S_OK;
  }
    NOT_SUPPORTED(D3D12_FEATURE_D3D12_OPTIONS8, D3D12_FEATURE_DATA_D3D12_OPTIONS8)
    NOT_SUPPORTED(D3D12_FEATURE_D3D12_OPTIONS10, D3D12_FEATURE_DATA_D3D12_OPTIONS10)
    NOT_SUPPORTED(D3D12_FEATURE_D3D12_OPTIONS13, D3D12_FEATURE_DATA_D3D12_OPTIONS13)
    NOT_SUPPORTED(D3D12_FEATURE_D3D12_OPTIONS14, D3D12_FEATURE_DATA_D3D12_OPTIONS14)
    NOT_SUPPORTED(D3D12_FEATURE_D3D12_OPTIONS15, D3D12_FEATURE_DATA_D3D12_OPTIONS15)
    NOT_SUPPORTED(D3D12_FEATURE_D3D12_OPTIONS16, D3D12_FEATURE_DATA_D3D12_OPTIONS16)
    NOT_SUPPORTED(D3D12_FEATURE_D3D12_OPTIONS17, D3D12_FEATURE_DATA_D3D12_OPTIONS17)
    NOT_SUPPORTED(D3D12_FEATURE_D3D12_OPTIONS18, D3D12_FEATURE_DATA_D3D12_OPTIONS18)
  case D3D12_FEATURE_D3D12_OPTIONS19: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS19, o)
    o->MismatchingOutputDimensionsSupported = TRUE;
    o->SupportedSampleCountsWithNoOutputs = (1u << 1) | (1u << 2) | (1u << 4);
    o->MaxSamplerDescriptorHeapSize = 2048;
    o->MaxSamplerDescriptorHeapSizeWithStaticSamplers = 2048;
    o->MaxViewDescriptorHeapSize = 1000000;
    return S_OK;
  }
    NOT_SUPPORTED(D3D12_FEATURE_D3D12_OPTIONS20, D3D12_FEATURE_DATA_D3D12_OPTIONS20)
  case D3D12_FEATURE_D3D12_OPTIONS21: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS21, o)
    o->WorkGraphsTier = D3D12_WORK_GRAPHS_TIER_NOT_SUPPORTED;
    o->ExecuteIndirectTier = D3D12_EXECUTE_INDIRECT_TIER_1_0;
    o->SampleCmpGradientAndBiasSupported = TRUE; // SM 6.8 expanded comparison sampling
    return S_OK;
  }
    NOT_SUPPORTED(D3D12_FEATURE_EXISTING_HEAPS, D3D12_FEATURE_DATA_EXISTING_HEAPS)
    NOT_SUPPORTED(D3D12_FEATURE_SERIALIZATION, D3D12_FEATURE_DATA_SERIALIZATION)
    NOT_SUPPORTED(D3D12_FEATURE_CROSS_NODE, D3D12_FEATURE_DATA_CROSS_NODE)
    NOT_SUPPORTED(D3D12_FEATURE_PROTECTED_RESOURCE_SESSION_SUPPORT, D3D12_FEATURE_DATA_PROTECTED_RESOURCE_SESSION_SUPPORT)
#undef NOT_SUPPORTED
  default:
    D3D12MTL_LOG("CheckFeatureSupport: feature %u not answered", feature);
    return E_INVALIDARG;
  }
#undef FEATURE
}

} // namespace d3d12mtl
