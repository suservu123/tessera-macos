#pragma once
#include <d3d12.h>
#include <dxgi1_5.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void *ffxContext;
typedef uint32_t ffxReturnCode_t;
typedef uint64_t ffxStructType_t;

enum FfxApiReturnCodes {
  FFX_API_RETURN_OK = 0,
  FFX_API_RETURN_ERROR = 1,
  FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE = 2,
  FFX_API_RETURN_ERROR_RUNTIME_ERROR = 3,
  FFX_API_RETURN_NO_PROVIDER = 4,
  FFX_API_RETURN_ERROR_MEMORY = 5,
  FFX_API_RETURN_ERROR_PARAMETER = 6,
  FFX_API_RETURN_PROVIDER_NO_SUPPORT_NEW_DESCTYPE = 7,
};

#define FFX_API_EFFECT_MASK 0x00ff0000u
#define FFX_API_BACKEND_MASK 0xff000000u
#define FFX_API_EFFECT_ID_GENERAL 0x00000000u
#define FFX_API_EFFECT_ID_UPSCALE 0x00010000u
#define FFX_API_EFFECT_ID_FRAMEGENERATION 0x00020000u
#define FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN 0x00030000u
#define FFX_API_BACKEND_ID_DX12 0x00000000u

#define FFX_API_MAKE_EFFECT_SUB_ID(effectId, subversion) \
  (((effectId) & FFX_API_EFFECT_MASK) | ((subversion) & ~FFX_API_EFFECT_MASK))
#define FFX_API_MAKE_BACKEND_SUB_ID(backendId, subversion) \
  (((backendId) & FFX_API_BACKEND_MASK) | ((subversion) & ~FFX_API_BACKEND_MASK))
#define FFX_API_MAKE_BACKEND_EFFECT_SUB_ID(backendId, effectId, subversion) \
  (((effectId) & FFX_API_EFFECT_MASK) | ((backendId) & FFX_API_BACKEND_MASK) | \
   ((subversion) & ~(FFX_API_BACKEND_MASK | FFX_API_EFFECT_MASK)))

typedef struct ffxApiHeader {
  ffxStructType_t type;
  struct ffxApiHeader *pNext;
} ffxApiHeader;

typedef ffxApiHeader ffxCreateContextDescHeader;
typedef ffxApiHeader ffxConfigureDescHeader;
typedef ffxApiHeader ffxQueryDescHeader;
typedef ffxApiHeader ffxDispatchDescHeader;

typedef void (*ffxApiMessage)(uint32_t type, const wchar_t *message);
typedef void *(*ffxAlloc)(void *pUserData, uint64_t size);
typedef void (*ffxDealloc)(void *pUserData, void *pMem);

typedef struct ffxAllocationCallbacks {
  void *pUserData;
  ffxAlloc alloc;
  ffxDealloc dealloc;
} ffxAllocationCallbacks;

#define FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1 0x0000001u
#define FFX_API_QUERY_DESC_TYPE_GET_VERSIONS 4u
#define FFX_API_DESC_TYPE_OVERRIDE_VERSION 5u
#define FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION 6u
#define FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG 7u

struct ffxQueryDescGetVersions {
  ffxQueryDescHeader header;
  uint64_t createDescType;
  void *device;
  uint64_t *outputCount;
  uint64_t *versionIds;
  const char **versionNames;
};

struct ffxOverrideVersion {
  ffxApiHeader header;
  uint64_t versionId;
};

struct ffxQueryGetProviderVersion {
  ffxQueryDescHeader header;
  uint64_t versionId;
  const char *versionName;
};

struct ffxConfigureDescGlobalDebug {
  ffxConfigureDescHeader header;
  uint64_t effectId;
  ffxApiMessage fpMessage;
  uint32_t debugLevel;
};

struct FfxApiDimensions2D {
  uint32_t width;
  uint32_t height;
};

struct FfxApiFloatCoords2D {
  float x;
  float y;
};

struct FfxApiRect2D {
  int32_t left;
  int32_t top;
  int32_t width;
  int32_t height;
};

struct FfxApiResourceDescription {
  uint32_t type;
  uint32_t format;
  union {
    uint32_t width;
    uint32_t size;
  };
  union {
    uint32_t height;
    uint32_t stride;
  };
  union {
    uint32_t depth;
    uint32_t alignment;
  };
  uint32_t mipCount;
  uint32_t flags;
  uint32_t usage;
};

struct FfxApiResource {
  void *resource;
  struct FfxApiResourceDescription description;
  uint32_t state;
};

typedef struct FfxApiEffectMemoryUsage {
  uint64_t totalUsageInBytes;
  uint64_t aliasableUsageInBytes;
} FfxApiEffectMemoryUsage;

#define FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12 \
  FFX_API_MAKE_BACKEND_SUB_ID(FFX_API_BACKEND_ID_DX12, 0x02)
struct ffxCreateBackendDX12Desc {
  ffxCreateContextDescHeader header;
  ID3D12Device *device;
};

enum FfxApiUpscaleQualityMode {
  FFX_UPSCALE_QUALITY_MODE_NATIVEAA = 0,
  FFX_UPSCALE_QUALITY_MODE_QUALITY = 1,
  FFX_UPSCALE_QUALITY_MODE_BALANCED = 2,
  FFX_UPSCALE_QUALITY_MODE_PERFORMANCE = 3,
  FFX_UPSCALE_QUALITY_MODE_ULTRA_PERFORMANCE = 4,
};

enum FfxApiCreateContextUpscaleFlags {
  FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE = (1 << 0),
  FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS = (1 << 1),
  FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION = (1 << 2),
  FFX_UPSCALE_ENABLE_DEPTH_INVERTED = (1 << 3),
  FFX_UPSCALE_ENABLE_DEPTH_INFINITE = (1 << 4),
  FFX_UPSCALE_ENABLE_AUTO_EXPOSURE = (1 << 5),
  FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION = (1 << 6),
  FFX_UPSCALE_ENABLE_DEBUG_CHECKING = (1 << 7),
  FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE = (1 << 8),
  FFX_UPSCALE_ENABLE_DEBUG_VISUALIZATION = (1 << 9),
};

#define FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE \
  FFX_API_MAKE_EFFECT_SUB_ID(FFX_API_EFFECT_ID_UPSCALE, 0x00)
struct ffxCreateContextDescUpscale {
  ffxCreateContextDescHeader header;
  uint32_t flags;
  struct FfxApiDimensions2D maxRenderSize;
  struct FfxApiDimensions2D maxUpscaleSize;
  ffxApiMessage fpMessage;
};

#define FFX_API_DISPATCH_DESC_TYPE_UPSCALE \
  FFX_API_MAKE_EFFECT_SUB_ID(FFX_API_EFFECT_ID_UPSCALE, 0x01)
struct ffxDispatchDescUpscale {
  ffxDispatchDescHeader header;
  void *commandList;
  struct FfxApiResource color;
  struct FfxApiResource depth;
  struct FfxApiResource motionVectors;
  struct FfxApiResource exposure;
  struct FfxApiResource reactive;
  struct FfxApiResource transparencyAndComposition;
  struct FfxApiResource output;
  struct FfxApiFloatCoords2D jitterOffset;
  struct FfxApiFloatCoords2D motionVectorScale;
  struct FfxApiDimensions2D renderSize;
  struct FfxApiDimensions2D upscaleSize;
  bool enableSharpening;
  float sharpness;
  float frameTimeDelta;
  float preExposure;
  bool reset;
  float cameraNear;
  float cameraFar;
  float cameraFovAngleVertical;
  float viewSpaceToMetersFactor;
  uint32_t flags;
};

#define FFX_API_QUERY_DESC_TYPE_UPSCALE_GETUPSCALERATIOFROMQUALITYMODE \
  FFX_API_MAKE_EFFECT_SUB_ID(FFX_API_EFFECT_ID_UPSCALE, 0x02)
struct ffxQueryDescUpscaleGetUpscaleRatioFromQualityMode {
  ffxQueryDescHeader header;
  uint32_t qualityMode;
  float *pOutUpscaleRatio;
};

#define FFX_API_QUERY_DESC_TYPE_UPSCALE_GETRENDERRESOLUTIONFROMQUALITYMODE \
  FFX_API_MAKE_EFFECT_SUB_ID(FFX_API_EFFECT_ID_UPSCALE, 0x03)
struct ffxQueryDescUpscaleGetRenderResolutionFromQualityMode {
  ffxQueryDescHeader header;
  uint32_t displayWidth;
  uint32_t displayHeight;
  uint32_t qualityMode;
  uint32_t *pOutRenderWidth;
  uint32_t *pOutRenderHeight;
};

#define FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT \
  FFX_API_MAKE_EFFECT_SUB_ID(FFX_API_EFFECT_ID_UPSCALE, 0x04)
struct ffxQueryDescUpscaleGetJitterPhaseCount {
  ffxQueryDescHeader header;
  uint32_t renderWidth;
  uint32_t displayWidth;
  int32_t *pOutPhaseCount;
};

#define FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET \
  FFX_API_MAKE_EFFECT_SUB_ID(FFX_API_EFFECT_ID_UPSCALE, 0x05)
struct ffxQueryDescUpscaleGetJitterOffset {
  ffxQueryDescHeader header;
  int32_t index;
  int32_t phaseCount;
  float *pOutX;
  float *pOutY;
};

#define FFX_API_DISPATCH_DESC_TYPE_UPSCALE_GENERATEREACTIVEMASK \
  FFX_API_MAKE_EFFECT_SUB_ID(FFX_API_EFFECT_ID_UPSCALE, 0x06)
#define FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE \
  FFX_API_MAKE_EFFECT_SUB_ID(FFX_API_EFFECT_ID_UPSCALE, 0x07)

#define FFX_API_QUERY_DESC_TYPE_UPSCALE_GPU_MEMORY_USAGE \
  FFX_API_MAKE_EFFECT_SUB_ID(FFX_API_EFFECT_ID_UPSCALE, 0x08)
struct ffxQueryDescUpscaleGetGPUMemoryUsage {
  ffxQueryDescHeader header;
  struct FfxApiEffectMemoryUsage *gpuMemoryUsageUpscaler;
};

#define FFX_API_QUERY_DESC_TYPE_UPSCALE_GPU_MEMORY_USAGE_V2 \
  FFX_API_MAKE_EFFECT_SUB_ID(FFX_API_EFFECT_ID_UPSCALE, 0x09)
struct ffxQueryDescUpscaleGetGPUMemoryUsageV2 {
  ffxQueryDescHeader header;
  void *device;
  struct FfxApiDimensions2D maxRenderSize;
  struct FfxApiDimensions2D maxUpscaleSize;
  uint32_t flags;
  struct FfxApiEffectMemoryUsage *gpuMemoryUsageUpscaler;
};

enum FfxApiQueryResourceIdentifiers {
  FFX_API_QUERY_RESOURCE_INPUT_COLOR = (1 << 0),
  FFX_API_QUERY_RESOURCE_INPUT_DEPTH = (1 << 1),
  FFX_API_QUERY_RESOURCE_INPUT_MV = (1 << 2),
  FFX_API_QUERY_RESOURCE_INPUT_EXPOSURE = (1 << 3),
  FFX_API_QUERY_RESOURCE_INPUT_REACTIVEMASK = (1 << 4),
  FFX_API_QUERY_RESOURCE_INPUT_TRANSPARENCYCOMPOSITION = (1 << 5),
};

#define FFX_API_QUERY_DESC_TYPE_UPSCALE_GET_RESOURCE_REQUIREMENTS \
  FFX_API_MAKE_EFFECT_SUB_ID(FFX_API_EFFECT_ID_UPSCALE, 0x0a)
struct ffxQueryDescUpscaleGetResourceRequirements {
  ffxQueryDescHeader header;
  uint64_t required_resources;
  uint64_t optional_resources;
};

enum FfxApiCreateContextFramegenerationFlags {
  FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT = (1 << 0),
  FFX_FRAMEGENERATION_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS = (1 << 1),
  FFX_FRAMEGENERATION_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION = (1 << 2),
  FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED = (1 << 3),
  FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE = (1 << 4),
  FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE = (1 << 5),
  FFX_FRAMEGENERATION_ENABLE_DEBUG_CHECKING = (1 << 6),
};

#define FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION \
  FFX_API_MAKE_EFFECT_SUB_ID(FFX_API_EFFECT_ID_FRAMEGENERATION, 0x01)
struct ffxCreateContextDescFrameGeneration {
  ffxCreateContextDescHeader header;
  uint32_t flags;
  struct FfxApiDimensions2D displaySize;
  struct FfxApiDimensions2D maxRenderSize;
  uint32_t backBufferFormat;
};

typedef struct ffxCallbackDescFrameGenerationPresent {
  ffxDispatchDescHeader header;
  void *device;
  void *commandList;
  struct FfxApiResource currentBackBuffer;
  struct FfxApiResource currentUI;
  struct FfxApiResource outputSwapChainBuffer;
  bool isGeneratedFrame;
  uint64_t frameID;
} ffxCallbackDescFrameGenerationPresent;

#define FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION \
  FFX_API_MAKE_EFFECT_SUB_ID(FFX_API_EFFECT_ID_FRAMEGENERATION, 0x03)
typedef struct ffxDispatchDescFrameGeneration {
  ffxDispatchDescHeader header;
  void *commandList;
  struct FfxApiResource presentColor;
  struct FfxApiResource outputs[4];
  uint32_t numGeneratedFrames;
  bool reset;
  uint32_t backbufferTransferFunction;
  float minMaxLuminance[2];
  struct FfxApiRect2D generationRect;
  uint64_t frameID;
} ffxDispatchDescFrameGeneration;

typedef ffxReturnCode_t (*FfxApiPresentCallbackFunc)(ffxCallbackDescFrameGenerationPresent *params, void *pUserCtx);
typedef ffxReturnCode_t (*FfxApiFrameGenerationDispatchFunc)(ffxDispatchDescFrameGeneration *params, void *pUserCtx);

#define FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION \
  FFX_API_MAKE_EFFECT_SUB_ID(FFX_API_EFFECT_ID_FRAMEGENERATION, 0x02)
struct ffxConfigureDescFrameGeneration {
  ffxConfigureDescHeader header;
  void *swapChain;
  FfxApiPresentCallbackFunc presentCallback;
  void *presentCallbackUserContext;
  FfxApiFrameGenerationDispatchFunc frameGenerationCallback;
  void *frameGenerationCallbackUserContext;
  bool frameGenerationEnabled;
  bool allowAsyncWorkloads;
  struct FfxApiResource HUDLessColor;
  uint32_t flags;
  bool onlyPresentGenerated;
  struct FfxApiRect2D generationRect;
  uint64_t frameID;
};

#define FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE \
  FFX_API_MAKE_EFFECT_SUB_ID(FFX_API_EFFECT_ID_FRAMEGENERATION, 0x04)
struct ffxDispatchDescFrameGenerationPrepare {
  ffxDispatchDescHeader header;
  uint64_t frameID;
  uint32_t flags;
  void *commandList;
  struct FfxApiDimensions2D renderSize;
  struct FfxApiFloatCoords2D jitterOffset;
  struct FfxApiFloatCoords2D motionVectorScale;
  float frameTimeDelta;
  bool unused_reset;
  float cameraNear;
  float cameraFar;
  float cameraFovAngleVertical;
  float viewSpaceToMetersFactor;
  struct FfxApiResource depth;
  struct FfxApiResource motionVectors;
};

#define FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION_KEYVALUE \
  FFX_API_MAKE_EFFECT_SUB_ID(FFX_API_EFFECT_ID_FRAMEGENERATION, 0x06)

#define FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE \
  FFX_API_MAKE_EFFECT_SUB_ID(FFX_API_EFFECT_ID_FRAMEGENERATION, 0x07)
struct ffxQueryDescFrameGenerationGetGPUMemoryUsage {
  ffxQueryDescHeader header;
  struct FfxApiEffectMemoryUsage *gpuMemoryUsageFrameGeneration;
};

#define FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE_V2 \
  FFX_API_MAKE_EFFECT_SUB_ID(FFX_API_EFFECT_ID_FRAMEGENERATION, 0x0b)
struct ffxQueryDescFrameGenerationGetGPUMemoryUsageV2 {
  ffxQueryDescHeader header;
  void *device;
  struct FfxApiDimensions2D maxRenderSize;
  struct FfxApiDimensions2D displaySize;
  uint32_t createFlags;
  uint32_t dispatchFlags;
  uint32_t backBufferFormat;
  uint32_t hudlessBackBufferFormat;
  struct FfxApiEffectMemoryUsage *gpuMemoryUsageFrameGeneration;
};

#define FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2 \
  FFX_API_MAKE_EFFECT_SUB_ID(FFX_API_EFFECT_ID_FRAMEGENERATION, 0x0c)
struct ffxDispatchDescFrameGenerationPrepareV2 {
  ffxDispatchDescHeader header;
  uint64_t frameID;
  uint32_t flags;
  void *commandList;
  struct FfxApiDimensions2D renderSize;
  struct FfxApiFloatCoords2D jitterOffset;
  struct FfxApiFloatCoords2D motionVectorScale;
  float frameTimeDelta;
  bool reset;
  float cameraNear;
  float cameraFar;
  float cameraFovAngleVertical;
  float viewSpaceToMetersFactor;
  struct FfxApiResource depth;
  struct FfxApiResource motionVectors;
  float cameraPosition[3];
  float cameraUp[3];
  float cameraRight[3];
  float cameraForward[3];
};

#define FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WRAP_DX12 \
  FFX_API_MAKE_BACKEND_EFFECT_SUB_ID(FFX_API_BACKEND_ID_DX12, FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN, 0x01)
struct ffxCreateContextDescFrameGenerationSwapChainWrapDX12 {
  ffxCreateContextDescHeader header;
  IDXGISwapChain4 **swapchain;
  ID3D12CommandQueue *gameQueue;
};

#define FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_REGISTERUIRESOURCE_DX12 \
  FFX_API_MAKE_BACKEND_EFFECT_SUB_ID(FFX_API_BACKEND_ID_DX12, FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN, 0x02)
struct ffxConfigureDescFrameGenerationSwapChainRegisterUiResourceDX12 {
  ffxConfigureDescHeader header;
  struct FfxApiResource uiResource;
  uint32_t flags;
};

#define FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_INTERPOLATIONCOMMANDLIST_DX12 \
  FFX_API_MAKE_BACKEND_EFFECT_SUB_ID(FFX_API_BACKEND_ID_DX12, FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN, 0x03)
struct ffxQueryDescFrameGenerationSwapChainInterpolationCommandListDX12 {
  ffxQueryDescHeader header;
  void **pOutCommandList;
};

#define FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_INTERPOLATIONTEXTURE_DX12 \
  FFX_API_MAKE_BACKEND_EFFECT_SUB_ID(FFX_API_BACKEND_ID_DX12, FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN, 0x04)
struct ffxQueryDescFrameGenerationSwapChainInterpolationTextureDX12 {
  ffxQueryDescHeader header;
  struct FfxApiResource *pOutTexture;
};

#define FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_NEW_DX12 \
  FFX_API_MAKE_BACKEND_EFFECT_SUB_ID(FFX_API_BACKEND_ID_DX12, FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN, 0x05)
struct ffxCreateContextDescFrameGenerationSwapChainNewDX12 {
  ffxCreateContextDescHeader header;
  IDXGISwapChain4 **swapchain;
  DXGI_SWAP_CHAIN_DESC *desc;
  IDXGIFactory *dxgiFactory;
  ID3D12CommandQueue *gameQueue;
};

#define FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12 \
  FFX_API_MAKE_BACKEND_EFFECT_SUB_ID(FFX_API_BACKEND_ID_DX12, FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN, 0x06)
struct ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 {
  ffxCreateContextDescHeader header;
  IDXGISwapChain4 **swapchain;
  HWND hwnd;
  DXGI_SWAP_CHAIN_DESC1 *desc;
  DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreenDesc;
  IDXGIFactory *dxgiFactory;
  ID3D12CommandQueue *gameQueue;
};

#define FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12 \
  FFX_API_MAKE_BACKEND_EFFECT_SUB_ID(FFX_API_BACKEND_ID_DX12, FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN, 0x07)
#define FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_KEYVALUE_DX12 \
  FFX_API_MAKE_BACKEND_EFFECT_SUB_ID(FFX_API_BACKEND_ID_DX12, FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN, 0x08)

#define FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_GPU_MEMORY_USAGE_DX12 \
  FFX_API_MAKE_BACKEND_EFFECT_SUB_ID(FFX_API_BACKEND_ID_DX12, FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN, 0x09)
struct ffxQueryFrameGenerationSwapChainGetGPUMemoryUsageDX12 {
  ffxQueryDescHeader header;
  struct FfxApiEffectMemoryUsage *gpuMemoryUsageFrameGenerationSwapchain;
};

#define FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_GPU_MEMORY_USAGE_DX12_V2 \
  FFX_API_MAKE_BACKEND_EFFECT_SUB_ID(FFX_API_BACKEND_ID_DX12, FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN, 0x0a)
struct ffxQueryFrameGenerationSwapChainGetGPUMemoryUsageDX12V2 {
  ffxQueryDescHeader header;
  void *device;
  struct FfxApiDimensions2D displaySize;
  uint32_t backBufferFormat;
  uint32_t backBufferCount;
  struct FfxApiDimensions2D uiResourceSize;
  uint32_t uiResourceFormat;
  uint32_t flags;
  struct FfxApiEffectMemoryUsage *gpuMemoryUsageFrameGenerationSwapchain;
};

typedef ffxReturnCode_t (*PfnFfxCreateContext)(ffxContext *, ffxCreateContextDescHeader *, const ffxAllocationCallbacks *);
typedef ffxReturnCode_t (*PfnFfxDestroyContext)(ffxContext *, const ffxAllocationCallbacks *);
typedef ffxReturnCode_t (*PfnFfxConfigure)(ffxContext *, const ffxConfigureDescHeader *);
typedef ffxReturnCode_t (*PfnFfxQuery)(ffxContext *, ffxQueryDescHeader *);
typedef ffxReturnCode_t (*PfnFfxDispatch)(ffxContext *, const ffxDispatchDescHeader *);

#ifdef __cplusplus
}
#endif
