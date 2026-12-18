#include "frontend.hpp"
#include "features_ext.hpp"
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
    if (!v && GetEnvironmentVariableA("D3D12MTL_ATOMIC64", buf, sizeof(buf))) v = buf[0] == '0' ? "0" : "1";
#endif
    return !v || v[0] != '0';
  }();
  return on;
}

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

bool env_on(const char *name) {
  const char *v = getenv_any(name);
  return !v || v[0] != '0';
}
template <class T> T *zeroed(void *data, UINT size) {
  if (size != sizeof(T)) return nullptr;
  memset(data, 0, sizeof(T));
  return static_cast<T *>(data);
}
}

D3D_FEATURE_LEVEL max_feature_level(Device *dev) {
  const bool tiled_ok = (!dev || dev->supports_placement_sparse()) && env_on("D3D12MTL_TILED_RESOURCES");
  const char *e = getenv_any("D3D12MTL_RAYTRACING");
  const char *me = getenv_any("MULLION_D3D12_RAYTRACING");
  const bool rt_ok = (!dev || dev->supports_raytracing()) && (!e || *e != '0') && (!me || *me != '0');
  const char *ve = getenv_any("D3D12MTL_VRS");
  const bool vrs_ok = !(ve && ve[0] == '0');
  const char *msh = getenv_any("D3D12MTL_MESH_SHADERS");
  const bool mesh_ok = !msh || *msh != '0';
  if (tiled_ok && rt_ok && vrs_ok && mesh_ok) return D3D_FEATURE_LEVEL_12_2;
  return D3D_FEATURE_LEVEL_12_1;
}

HRESULT STDMETHODCALLTYPE Device::CheckFeatureSupport(D3D12_FEATURE feature, void *data, UINT size) {
  HRESULT hr = check_feature(feature, data, size);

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

    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS, o)

    o->VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation = TRUE;

    o->ResourceBindingTier = D3D12_RESOURCE_BINDING_TIER_3;
    o->TiledResourcesTier = supports_placement_sparse() && env_on("D3D12MTL_TILED_RESOURCES") ? D3D12_TILED_RESOURCES_TIER_4
                                                                                      : D3D12_TILED_RESOURCES_TIER_NOT_SUPPORTED;
    o->ResourceHeapTier = D3D12_RESOURCE_HEAP_TIER_2;
    o->ConservativeRasterizationTier = D3D12_CONSERVATIVE_RASTERIZATION_TIER_3;
    o->CrossNodeSharingTier = D3D12_CROSS_NODE_SHARING_TIER_NOT_SUPPORTED;
    o->MaxGPUVirtualAddressBitsPerResource = 40;
    o->TypedUAVLoadAdditionalFormats = TRUE;
    o->OutputMergerLogicOp = TRUE;
    o->ROVsSupported = TRUE;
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
    const D3D_FEATURE_LEVEL max_fl = max_feature_level(this);
    f->MaxSupportedFeatureLevel = (D3D_FEATURE_LEVEL)0;
    for (UINT i = 0; i < f->NumFeatureLevels; i++)
      if (f->pFeatureLevelsRequested[i] <= max_fl)
        f->MaxSupportedFeatureLevel = std::max(f->MaxSupportedFeatureLevel, f->pFeatureLevelsRequested[i]);
    return f->MaxSupportedFeatureLevel ? S_OK : DXGI_ERROR_UNSUPPORTED;
  }
  case D3D12_FEATURE_SHADER_MODEL: {
    auto *s = static_cast<D3D12_FEATURE_DATA_SHADER_MODEL *>(data);
    if (size != sizeof(*s)) return E_INVALIDARG;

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
    if (r->HighestVersion < D3D_ROOT_SIGNATURE_VERSION_1_0 || r->HighestVersion > D3D_ROOT_SIGNATURE_VERSION_1_2)
      return E_INVALIDARG;
    r->HighestVersion = std::min(r->HighestVersion, D3D_ROOT_SIGNATURE_VERSION_1_2);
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
    if (m->SampleCount == 0 || m->SampleCount > D3D12_MAX_MULTISAMPLE_SAMPLE_COUNT) {
      m->NumQualityLevels = 0;
      return E_FAIL;
    }
    if (!is_valid_dxgi_format_enum(m->Format) || m->Format == DXGI_FORMAT_R1_UNORM) {
      m->NumQualityLevels = 0;
      return E_INVALIDARG;
    }
    if (m->SampleCount == 1) {
      m->NumQualityLevels = 1;
      return S_OK;
    }
    if (m->Flags != D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE) {
      m->NumQualityLevels = 0;
      return S_OK;
    }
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
    o->WaveOps = TRUE;
    o->WaveLaneCountMin = 32;
    o->WaveLaneCountMax = 32;
    o->TotalLaneCount = 32 * 16 * 32;
    o->ExpandedComputeResourceStates = TRUE;
    o->Int64ShaderOps = TRUE;
    return S_OK;
  }
  case D3D12_FEATURE_D3D12_OPTIONS9: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS9, o)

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
    c->SupportFlags = D3D12_SHADER_CACHE_SUPPORT_SINGLE_PSO | D3D12_SHADER_CACHE_SUPPORT_LIBRARY |
                      D3D12_SHADER_CACHE_SUPPORT_AUTOMATIC_INPROC_CACHE |
                      D3D12_SHADER_CACHE_SUPPORT_AUTOMATIC_DISK_CACHE;
    return S_OK;
  }
  case D3D12_FEATURE_D3D12_OPTIONS5: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS5, o)
    o->RenderPassesTier = D3D12_RENDER_PASS_TIER_0;

    const char *e = getenv_any("D3D12MTL_RAYTRACING");
    const char *me = getenv_any("MULLION_D3D12_RAYTRACING");
    const bool rt_opt_in = (!e || *e != '0') && (!me || *me != '0');
    o->RaytracingTier = supports_raytracing() && rt_opt_in ? D3D12_RAYTRACING_TIER_1_1 : D3D12_RAYTRACING_TIER_NOT_SUPPORTED;
    return S_OK;
  }
  case D3D12_FEATURE_D3D12_OPTIONS7: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS7, o)

    static const bool mesh = !getenv_any("D3D12MTL_MESH_SHADERS") || *getenv_any("D3D12MTL_MESH_SHADERS") != '0';
    o->MeshShaderTier = mesh ? D3D12_MESH_SHADER_TIER_1 : D3D12_MESH_SHADER_TIER_NOT_SUPPORTED;
    o->SamplerFeedbackTier = D3D12_SAMPLER_FEEDBACK_TIER_1_0;
    return S_OK;
  }

#define NOT_SUPPORTED(F, T)                                                                        \
  case F: {                                                                                        \
    FEATURE(T, o)                                                                                  \
    (void)o;                                                                                       \
    return S_OK;                                                                                   \
  }
  case D3D12_FEATURE_D3D12_OPTIONS2: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS2, o)
    o->DepthBoundsTestSupported = TRUE;
    o->ProgrammableSamplePositionsTier = D3D12_PROGRAMMABLE_SAMPLE_POSITIONS_TIER_NOT_SUPPORTED;
    return S_OK;
  }
  case D3D12_FEATURE_D3D12_OPTIONS3: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS3, o)
    o->CopyQueueTimestampQueriesSupported = TRUE;
    o->CastingFullyTypedFormatSupported = TRUE;
    o->WriteBufferImmediateSupportFlags = D3D12_COMMAND_LIST_SUPPORT_FLAG_DIRECT |
                                          D3D12_COMMAND_LIST_SUPPORT_FLAG_COMPUTE |
                                          D3D12_COMMAND_LIST_SUPPORT_FLAG_COPY;
    o->ViewInstancingTier = D3D12_VIEW_INSTANCING_TIER_1;
    o->BarycentricsSupported = FALSE;
    return S_OK;
  }
  case D3D12_FEATURE_D3D12_OPTIONS12: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS12, o)
    o->EnhancedBarriersSupported = TRUE;
    o->RelaxedFormatCastingSupported = TRUE;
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
    o->VariableShadingRateTier = vrs ? D3D12_VARIABLE_SHADING_RATE_TIER_2 : D3D12_VARIABLE_SHADING_RATE_TIER_NOT_SUPPORTED;
    o->ShadingRateImageTileSize = vrs ? 16u : 0u;
    o->BackgroundProcessingSupported = FALSE;
    return S_OK;
  }
    NOT_SUPPORTED(D3D12_FEATURE_D3D12_OPTIONS8, D3D12_FEATURE_DATA_D3D12_OPTIONS8)
  case D3D12_FEATURE_D3D12_OPTIONS10: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS10, o)
    const char *vrs_env = getenv_any("D3D12MTL_VRS");
    const bool vrs = !(vrs_env && vrs_env[0] == '0');
    o->VariableRateShadingSumCombinerSupported = vrs ? TRUE : FALSE;
    o->MeshShaderPerPrimitiveShadingRateSupported = FALSE;
    return S_OK;
  }
  case D3D12_FEATURE_D3D12_OPTIONS13: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS13, o)
    o->UnrestrictedBufferTextureCopyPitchSupported = FALSE;
    o->UnrestrictedVertexElementAlignmentSupported = FALSE;
    o->InvertedViewportHeightFlipsYSupported = FALSE;
    o->InvertedViewportDepthFlipsZSupported = FALSE;
    o->TextureCopyBetweenDimensionsSupported = FALSE;
    o->AlphaBlendFactorSupported = TRUE;
    return S_OK;
  }
  case D3D12_FEATURE_D3D12_OPTIONS14: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS14, o)
    o->AdvancedTextureOpsSupported = TRUE;
    o->WriteableMSAATexturesSupported = FALSE;
    o->IndependentFrontAndBackStencilRefMaskSupported = TRUE;
    return S_OK;
  }
    NOT_SUPPORTED(D3D12_FEATURE_D3D12_OPTIONS15, D3D12_FEATURE_DATA_D3D12_OPTIONS15)
  case D3D12_FEATURE_D3D12_OPTIONS16: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS16, o)
    o->DynamicDepthBiasSupported = TRUE;
    o->GPUUploadHeapSupported = FALSE;
    return S_OK;
  }
  case D3D12_FEATURE_D3D12_OPTIONS17: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS17, o)
    o->NonNormalizedCoordinateSamplersSupported = TRUE;
    o->ManualWriteTrackingResourceSupported = FALSE;
    return S_OK;
  }
  case D3D12_FEATURE_D3D12_OPTIONS18: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS18, o)
    o->RenderPassesValid = TRUE;
    return S_OK;
  }
  case D3D12_FEATURE_D3D12_OPTIONS19: {
    FEATURE(D3D12_FEATURE_DATA_D3D12_OPTIONS19, o)
    o->SupportedSampleCountsWithNoOutputs = 1;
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
    o->SampleCmpGradientAndBiasSupported = TRUE;
    o->ExtendedCommandInfoSupported = TRUE;
    return S_OK;
  }
  case D3D12_FEATURE_EXISTING_HEAPS: {
    FEATURE(D3D12_FEATURE_DATA_EXISTING_HEAPS, o)
    o->Supported = TRUE;
    return S_OK;
  }
    NOT_SUPPORTED(D3D12_FEATURE_SERIALIZATION, D3D12_FEATURE_DATA_SERIALIZATION)
    NOT_SUPPORTED(D3D12_FEATURE_CROSS_NODE, D3D12_FEATURE_DATA_CROSS_NODE)
    NOT_SUPPORTED(D3D12_FEATURE_PROTECTED_RESOURCE_SESSION_SUPPORT, D3D12_FEATURE_DATA_PROTECTED_RESOURCE_SESSION_SUPPORT)
#undef NOT_SUPPORTED
  default: {
    static const bool mesh = !getenv_any("D3D12MTL_MESH_SHADERS") || *getenv_any("D3D12MTL_MESH_SHADERS") != '0';
    HRESULT ext_hr = E_INVALIDARG;
    if (check_extended_feature_support((UINT)feature, data, size, mesh, &ext_hr)) return ext_hr;
    D3D12MTL_LOG("CheckFeatureSupport: feature %u not answered", feature);
    return E_INVALIDARG;
  }
  }
#undef FEATURE
}

}
