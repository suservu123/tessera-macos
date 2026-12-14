// VK_LAYER_TESSERA_metal4 — Khronos Vulkan Layer bridging KosmicKrisp (Metal 4) into Tessera's
// Apple Silicon P-core QoS, GPU identity override, persistent disk VkPipelineCache, and zero-copy
// Metal 4 Post-Processing / Presentation Engine (FXAA, MetalFX Spatial + DXM-SR, ANR FG 2x/3x,
// HDR10 PQ->EDR, Metal HUD, Present Watchdog).
// SPDX-License-Identifier: LGPL-2.1-or-later
#import <Cocoa/Cocoa.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <objc/runtime.h>

#include "tessera_post.h"
#include "vk_cache.hpp"
#include "vk_mini.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

static constexpr const char *kLayerName = "VK_LAYER_TESSERA_metal4";
static constexpr const char *kLayerDesc = "Tessera Metal 4 Vulkan Enhancement & Post-Processing Layer";

static void *dispatch_key(const void *obj) {
  return obj ? *(void *const *)obj : nullptr;
}

static bool vk_log_on() {
  const char *v = getenv("TESSERA_VK_LOG");
  return v && atoi(v) != 0;
}

static bool post_mode_wanted() {
  auto env_on = [](const char *n) {
    const char *v = getenv(n);
    return v && atof(v) > 0.0;
  };
  return env_on("TESSERA_VK_POST") || env_on("TESSERA_VK_UPSCALE") || env_on("TESSERA_VK_FG") ||
         env_on("TESSERA_VK_AA") || env_on("TESSERA_VK_HDR") ||
         env_on("TESSERA_VK_PROBE") || env_on("TESSERA_VK_TEST_STALL_MS") || env_on("D3D12MTL_UPSCALE") ||
         env_on("D3D12MTL_FG_FORCE") || env_on("D3D12MTL_AA");
}

static const char *gpu_name_override() {
  const char *v = getenv("TESSERA_VK_GPU_NAME");
  if (!v || !*v) v = getenv("D3D12MTL_GPU_NAME");
  return (v && *v) ? v : nullptr;
}

// Guard against macOS 27.3 Apple AGX Metal 4 compiler abort:
//   "AGX: second-level indirections not handled in EI uniform ABI"
// KosmicKrisp (_kk_new_render_pipeline) speculatively compiles graphics pipelines with
// MTL4RenderPipelineDescriptor.supportIndirectCommandBuffers = Enabled (1) and relies on Metal
// returning nil + NSError so it can clear pipeline->supports_icb and recompile with Disabled (0).
// On macOS 27.3 AGX calls exit(1) instead of returning nil. Returning nil cleanly here triggers
// KosmicKrisp's built-in non-ICB fallback with accurate supports_icb tracking.
// Controlled by TESSERA_VK_NO_ICB (default 1; set 0 to disable).
using NewRpsImp = void *(*)(id, SEL, id, id, NSError *__autoreleasing *);
static std::atomic<NewRpsImp> g_orig_new_rps{nullptr};
static std::atomic<uint64_t> g_icb_bypass_count{0};

API_AVAILABLE(macos(26.0))
static void *tessera_new_rps_no_icb(id self, SEL _cmd, id desc, id opts, NSError *__autoreleasing *error) {
  if (desc && [desc isKindOfClass:[MTL4RenderPipelineDescriptor class]]) {
    MTL4RenderPipelineDescriptor *rpd = (MTL4RenderPipelineDescriptor *)desc;
    if (rpd.supportIndirectCommandBuffers == MTL4IndirectCommandBufferSupportStateEnabled) {
      g_icb_bypass_count.fetch_add(1, std::memory_order_relaxed);
      if (error) {
        *error = [NSError errorWithDomain:@"tessera.vk"
                                     code:1
                                 userInfo:@{NSLocalizedDescriptionKey: @"ICB bypassed by AGX EI uniform ABI guard"}];
      }
      return nullptr;
    }
  }
  NewRpsImp orig = g_orig_new_rps.load(std::memory_order_acquire);
  return orig ? orig(self, _cmd, desc, opts, error) : nullptr;
}

static void install_agx_icb_guard_once() {
  const char *env = getenv("TESSERA_VK_NO_ICB");
  if (env && atoi(env) == 0) return;
  static std::once_flag once;
  std::call_once(once, [] {
    if (@available(macOS 26.0, *)) {
      @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return;
        NSError *err = nil;
        MTL4CompilerDescriptor *cd = [MTL4CompilerDescriptor new];
        id<MTL4Compiler> comp = [dev newCompilerWithDescriptor:cd error:&err];
        if (!comp) return;
        Class cls = object_getClass(comp);
        SEL sel = @selector(newRenderPipelineStateWithDescriptor:compilerTaskOptions:error:);
        Method m = class_getInstanceMethod(cls, sel);
        if (!m) return;
        NewRpsImp orig = (NewRpsImp)method_getImplementation(m);
        if (orig && orig != tessera_new_rps_no_icb) {
          g_orig_new_rps.store(orig, std::memory_order_release);
          method_setImplementation(m, (IMP)tessera_new_rps_no_icb);
          if (vk_log_on()) {
            fprintf(stderr, "[tessera-vk] AGX EI uniform ABI guard installed on %s (TESSERA_VK_NO_ICB=1)\n",
                    class_getName(cls));
          }
        }
      }
    }
  });
}

static uint32_t parse_hex_env(const char *name) {
  const char *v = getenv(name);
  if (!v || !*v) return 0;
  return (uint32_t)strtoul(v, nullptr, 0);
}

struct InstanceData {
  VkInstance instance = nullptr;
  PFN_vkGetInstanceProcAddr gipa = nullptr;
  PFN_vkDestroyInstance DestroyInstance = nullptr;
  PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties = nullptr;
  PFN_vkGetPhysicalDeviceProperties2 GetPhysicalDeviceProperties2 = nullptr;
  PFN_vkGetPhysicalDeviceProperties2 GetPhysicalDeviceProperties2KHR = nullptr;
  PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties = nullptr;
  PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties = nullptr;
  PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties = nullptr;
  PFN_vkCreateMetalSurfaceEXT CreateMetalSurfaceEXT = nullptr;
  PFN_vkCreateMacOSSurfaceMVK CreateMacOSSurfaceMVK = nullptr;
  PFN_vkDestroySurfaceKHR DestroySurfaceKHR = nullptr;
  PFN_vkGetPhysicalDeviceSurfaceFormatsKHR GetPhysicalDeviceSurfaceFormatsKHR = nullptr;
  std::string app_name;
};

struct DeviceData {
  VkDevice device = nullptr;
  VkPhysicalDevice physical_device = nullptr;
  InstanceData *inst = nullptr;
  PFN_vkGetDeviceProcAddr gdpa = nullptr;
  PFN_vkDestroyDevice DestroyDevice = nullptr;
  PFN_vkGetDeviceQueue GetDeviceQueue = nullptr;
  PFN_vkGetDeviceQueue2 GetDeviceQueue2 = nullptr;
  PFN_vkQueueSubmit QueueSubmit = nullptr;
  PFN_vkQueueWaitIdle QueueWaitIdle = nullptr;
  PFN_vkDeviceWaitIdle DeviceWaitIdle = nullptr;
  PFN_vkCreateImage CreateImage = nullptr;
  PFN_vkDestroyImage DestroyImage = nullptr;
  PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements = nullptr;
  PFN_vkBindImageMemory BindImageMemory = nullptr;
  PFN_vkCreateBuffer CreateBuffer = nullptr;
  PFN_vkDestroyBuffer DestroyBuffer = nullptr;
  PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements = nullptr;
  PFN_vkBindBufferMemory BindBufferMemory = nullptr;
  PFN_vkAllocateMemory AllocateMemory = nullptr;
  PFN_vkFreeMemory FreeMemory = nullptr;
  PFN_vkGetMemoryMetalHandleEXT GetMemoryMetalHandleEXT = nullptr;
  PFN_vkCreateFence CreateFence = nullptr;
  PFN_vkDestroyFence DestroyFence = nullptr;
  PFN_vkResetFences ResetFences = nullptr;
  PFN_vkWaitForFences WaitForFences = nullptr;
  PFN_vkCreateCommandPool CreateCommandPool = nullptr;
  PFN_vkDestroyCommandPool DestroyCommandPool = nullptr;
  PFN_vkAllocateCommandBuffers AllocateCommandBuffers = nullptr;
  PFN_vkBeginCommandBuffer BeginCommandBuffer = nullptr;
  PFN_vkEndCommandBuffer EndCommandBuffer = nullptr;
  PFN_vkCmdPipelineBarrier CmdPipelineBarrier = nullptr;
  PFN_vkCmdCopyImageToBuffer CmdCopyImageToBuffer = nullptr;
  PFN_vkCreatePipelineCache CreatePipelineCache = nullptr;
  PFN_vkDestroyPipelineCache DestroyPipelineCache = nullptr;
  PFN_vkGetPipelineCacheData GetPipelineCacheData = nullptr;
  PFN_vkMergePipelineCaches MergePipelineCaches = nullptr;
  PFN_vkCreateGraphicsPipelines CreateGraphicsPipelines = nullptr;
  PFN_vkCreateComputePipelines CreateComputePipelines = nullptr;
  PFN_vkCreateSwapchainKHR CreateSwapchainKHR = nullptr;
  PFN_vkDestroySwapchainKHR DestroySwapchainKHR = nullptr;
  PFN_vkGetSwapchainImagesKHR GetSwapchainImagesKHR = nullptr;
  PFN_vkAcquireNextImageKHR AcquireNextImageKHR = nullptr;
  PFN_vkAcquireNextImage2KHR AcquireNextImage2KHR = nullptr;
  PFN_vkQueuePresentKHR QueuePresentKHR = nullptr;

  uint32_t primary_qf = 0;
  VkQueue primary_queue = nullptr;
  bool has_ext_metal = false;
  VkPhysicalDeviceMemoryProperties mem_props = {};
  tessera_vk::DiskPipelineCache *disk_cache = nullptr;
};

struct VirtualSlot {
  VkImage img = nullptr;
  VkDeviceMemory img_mem = nullptr;
  VkBuffer buf = nullptr;
  VkDeviceMemory buf_mem = nullptr;
  VkCommandBuffer copy_cmd = nullptr;
  VkFence present_fence = nullptr;
  id<MTLHeap> mtl_heap = nil;
  id<MTLBuffer> mtl_buf = nil;
  id<MTLTexture> mtl_tex = nil;
};

struct VirtualSwapchain {
  DeviceData *dev = nullptr;
  CAMetalLayer *layer = nil;
  TesseraPost *post = nullptr;
  VkCommandPool copy_pool = nullptr;
  VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
  TesseraColorSpace color_space = TESSERA_CS_SDR_SRGB;
  uint32_t width = 0, height = 0;
  uint32_t next_idx = 0;
  std::vector<VirtualSlot> slots;
};

std::mutex &global_lock() {
  static auto *m = new std::mutex();
  return *m;
}

auto &instance_map() {
  static auto *m = new std::unordered_map<void *, InstanceData *>();
  return *m;
}

auto &device_map() {
  static auto *m = new std::unordered_map<void *, DeviceData *>();
  return *m;
}

auto &surface_layer_map() {
  static auto *m = new std::unordered_map<VkSurfaceKHR, CAMetalLayer *>();
  return *m;
}

struct PassthroughSwapchain {
  CAMetalLayer *layer = nil;
  TesseraColorSpace color_space = TESSERA_CS_SDR_SRGB;
};

auto &vswapchain_map() {
  static auto *m = new std::unordered_map<VkSwapchainKHR, VirtualSwapchain *>();
  return *m;
}

auto &pswapchain_map() {
  static auto *m = new std::unordered_map<VkSwapchainKHR, PassthroughSwapchain>();
  return *m;
}

std::mutex &stats_lock() {
  static auto *m = new std::mutex();
  return *m;
}
TesseraPostStats g_last_stats = {};

static void record_stats(const TesseraPost *post) {
  if (!post) return;
  TesseraPostStats s = {};
  tessera_post_get_stats(post, &s);
  std::lock_guard<std::mutex> g(stats_lock());
  g_last_stats = s;
}

static InstanceData *find_instance(const void *obj) {
  std::lock_guard<std::mutex> g(global_lock());
  auto it = instance_map().find(dispatch_key(obj));
  return it != instance_map().end() ? it->second : nullptr;
}

static DeviceData *find_device(const void *obj) {
  std::lock_guard<std::mutex> g(global_lock());
  auto it = device_map().find(dispatch_key(obj));
  return it != device_map().end() ? it->second : nullptr;
}

static uint32_t find_mem_type(const VkPhysicalDeviceMemoryProperties &mp, uint32_t bits, VkFlags want) {
  for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
    if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
  for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
    if (bits & (1u << i)) return i;
  return UINT32_MAX;
}

static bool vk_format_to_mtl(VkFormat f, MTLPixelFormat *out_mtl, uint32_t *out_bpp) {
  switch (f) {
  case VK_FORMAT_B8G8R8A8_UNORM: *out_mtl = MTLPixelFormatBGRA8Unorm; *out_bpp = 4; return true;
  case VK_FORMAT_B8G8R8A8_SRGB: *out_mtl = MTLPixelFormatBGRA8Unorm_sRGB; *out_bpp = 4; return true;
  case VK_FORMAT_R8G8B8A8_UNORM: *out_mtl = MTLPixelFormatRGBA8Unorm; *out_bpp = 4; return true;
  case VK_FORMAT_R8G8B8A8_SRGB: *out_mtl = MTLPixelFormatRGBA8Unorm_sRGB; *out_bpp = 4; return true;
  case VK_FORMAT_A2B10G10R10_UNORM_PACK32: *out_mtl = MTLPixelFormatRGB10A2Unorm; *out_bpp = 4; return true;
  case VK_FORMAT_A2R10G10B10_UNORM_PACK32: *out_mtl = MTLPixelFormatBGR10A2Unorm; *out_bpp = 4; return true;
  case VK_FORMAT_R16G16B16A16_SFLOAT: *out_mtl = MTLPixelFormatRGBA16Float; *out_bpp = 8; return true;
  default: return false;
  }
}

static TesseraColorSpace vk_colorspace_to_tessera(VkColorSpaceKHR cs, VkFormat fmt) {
  if (cs == VK_COLOR_SPACE_HDR10_ST2084_EXT) return TESSERA_CS_HDR10_PQ;
  if (cs == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT || fmt == VK_FORMAT_R16G16B16A16_SFLOAT)
    return TESSERA_CS_SCRGB_LINEAR;
  return TESSERA_CS_SDR_SRGB;
}

static void apply_gpu_overrides(VkPhysicalDeviceProperties *p) {
  if (!p) return;
  if (const char *name = gpu_name_override()) {
    snprintf(p->deviceName, sizeof(p->deviceName), "%s", name);
  }
  if (uint32_t vid = parse_hex_env("TESSERA_VK_VENDOR_ID")) p->vendorID = vid;
  if (uint32_t did = parse_hex_env("TESSERA_VK_DEVICE_ID")) p->deviceID = did;
}

static void destroy_virtual_swapchain(VirtualSwapchain *sc) {
  if (!sc) return;
  DeviceData *D = sc->dev;
  if (D && D->DeviceWaitIdle) D->DeviceWaitIdle(D->device);
  if (sc->post) {
    record_stats(sc->post);
    tessera_post_destroy(sc->post);
    sc->post = nullptr;
  }
  for (auto &s : sc->slots) {
    s.mtl_tex = nil;
    s.mtl_buf = nil;
    s.mtl_heap = nil;
    if (s.present_fence && D && D->DestroyFence) D->DestroyFence(D->device, s.present_fence, nullptr);
    if (s.buf && D && D->DestroyBuffer) D->DestroyBuffer(D->device, s.buf, nullptr);
    if (s.buf_mem && D && D->FreeMemory) D->FreeMemory(D->device, s.buf_mem, nullptr);
    if (s.img && D && D->DestroyImage) D->DestroyImage(D->device, s.img, nullptr);
    if (s.img_mem && D && D->FreeMemory) D->FreeMemory(D->device, s.img_mem, nullptr);
  }
  if (sc->copy_pool && D && D->DestroyCommandPool) D->DestroyCommandPool(D->device, sc->copy_pool, nullptr);
  delete sc;
}

// ---- Hooked Instance Functions ----

static VkResult VKAPI_CALL hook_CreateInstance(const VkInstanceCreateInfo *pCreateInfo,
                                               const VkAllocationCallbacks *pAllocator, VkInstance *pInstance) {
  VkLayerInstanceCreateInfo *chain = (VkLayerInstanceCreateInfo *)pCreateInfo->pNext;
  while (chain && !(chain->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && chain->function == VK_LAYER_LINK_INFO)) {
    chain = (VkLayerInstanceCreateInfo *)chain->pNext;
  }
  if (!chain || !chain->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;

  PFN_vkGetInstanceProcAddr next_gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;

  auto next_create = (PFN_vkCreateInstance)next_gipa(nullptr, "vkCreateInstance");
  if (!next_create) return VK_ERROR_INITIALIZATION_FAILED;

  VkResult r = next_create(pCreateInfo, pAllocator, pInstance);
  if (r != VK_SUCCESS) return r;

  tessera_qos_enable();
  tessera_qos_promote_thread("vk-init");

  auto *I = new InstanceData();
  I->instance = *pInstance;
  I->gipa = next_gipa;
  if (pCreateInfo->pApplicationInfo && pCreateInfo->pApplicationInfo->pApplicationName) {
    I->app_name = pCreateInfo->pApplicationInfo->pApplicationName;
  }
#define LOAD_I(fn) I->fn = (PFN_vk##fn)next_gipa(*pInstance, "vk" #fn)
  LOAD_I(DestroyInstance);
  LOAD_I(GetPhysicalDeviceProperties);
  LOAD_I(GetPhysicalDeviceProperties2);
  I->GetPhysicalDeviceProperties2KHR = (PFN_vkGetPhysicalDeviceProperties2)next_gipa(*pInstance, "vkGetPhysicalDeviceProperties2KHR");
  LOAD_I(GetPhysicalDeviceMemoryProperties);
  LOAD_I(GetPhysicalDeviceQueueFamilyProperties);
  LOAD_I(EnumerateDeviceExtensionProperties);
  LOAD_I(CreateMetalSurfaceEXT);
  LOAD_I(CreateMacOSSurfaceMVK);
  LOAD_I(DestroySurfaceKHR);
  LOAD_I(GetPhysicalDeviceSurfaceFormatsKHR);
#undef LOAD_I

  {
    std::lock_guard<std::mutex> g(global_lock());
    instance_map()[dispatch_key(*pInstance)] = I;
  }
  if (vk_log_on()) {
    fprintf(stderr, "[tessera-vk] layer %s attached (app=\"%s\", qos=%d)\n",
            kLayerName, I->app_name.c_str(), (int)tessera_qos_is_enabled());
  }
  return VK_SUCCESS;
}

static void VKAPI_CALL hook_DestroyInstance(VkInstance instance, const VkAllocationCallbacks *pAllocator) {
  InstanceData *I = nullptr;
  {
    std::lock_guard<std::mutex> g(global_lock());
    auto it = instance_map().find(dispatch_key(instance));
    if (it != instance_map().end()) {
      I = it->second;
      instance_map().erase(it);
    }
  }
  if (I) {
    if (I->DestroyInstance) I->DestroyInstance(instance, pAllocator);
    delete I;
  }
}

static void VKAPI_CALL hook_GetPhysicalDeviceProperties(VkPhysicalDevice pd, VkPhysicalDeviceProperties *pProps) {
  InstanceData *I = find_instance(pd);
  if (!I || !I->GetPhysicalDeviceProperties) return;
  I->GetPhysicalDeviceProperties(pd, pProps);
  apply_gpu_overrides(pProps);
}

static void VKAPI_CALL hook_GetPhysicalDeviceProperties2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *pProps) {
  InstanceData *I = find_instance(pd);
  if (!I) return;
  auto fn = I->GetPhysicalDeviceProperties2 ? I->GetPhysicalDeviceProperties2 : I->GetPhysicalDeviceProperties2KHR;
  if (!fn) return;
  fn(pd, pProps);
  if (pProps) apply_gpu_overrides(&pProps->properties);
}

static VkResult VKAPI_CALL hook_CreateMetalSurfaceEXT(VkInstance instance, const VkMetalSurfaceCreateInfoEXT *pCreateInfo,
                                                      const VkAllocationCallbacks *pAllocator, VkSurfaceKHR *pSurface) {
  InstanceData *I = find_instance(instance);
  if (!I || !I->CreateMetalSurfaceEXT) return VK_ERROR_EXTENSION_NOT_PRESENT;
  VkResult r = I->CreateMetalSurfaceEXT(instance, pCreateInfo, pAllocator, pSurface);
  if (r == VK_SUCCESS && pCreateInfo && pCreateInfo->pLayer && pSurface && *pSurface) {
    CAMetalLayer *layer = (__bridge CAMetalLayer *)pCreateInfo->pLayer;
    std::lock_guard<std::mutex> g(global_lock());
    surface_layer_map()[*pSurface] = layer;
  }
  return r;
}

static VkResult VKAPI_CALL hook_CreateMacOSSurfaceMVK(VkInstance instance, const VkMacOSSurfaceCreateInfoMVK *pCreateInfo,
                                                      const VkAllocationCallbacks *pAllocator, VkSurfaceKHR *pSurface) {
  InstanceData *I = find_instance(instance);
  if (!I || !I->CreateMacOSSurfaceMVK) return VK_ERROR_EXTENSION_NOT_PRESENT;
  VkResult r = I->CreateMacOSSurfaceMVK(instance, pCreateInfo, pAllocator, pSurface);
  if (r == VK_SUCCESS && pCreateInfo && pCreateInfo->pView && pSurface && *pSurface) {
    NSView *view = (__bridge NSView *)pCreateInfo->pView;
    if ([view.layer isKindOfClass:[CAMetalLayer class]]) {
      std::lock_guard<std::mutex> g(global_lock());
      surface_layer_map()[*pSurface] = (CAMetalLayer *)view.layer;
    }
  }
  return r;
}

static void VKAPI_CALL hook_DestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface,
                                              const VkAllocationCallbacks *pAllocator) {
  {
    std::lock_guard<std::mutex> g(global_lock());
    surface_layer_map().erase(surface);
  }
  if (InstanceData *I = find_instance(instance); I && I->DestroySurfaceKHR) {
    I->DestroySurfaceKHR(instance, surface, pAllocator);
  }
}

static VkResult VKAPI_CALL hook_GetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice pd, VkSurfaceKHR surface,
                                                                   uint32_t *pCount, VkSurfaceFormatKHR *pFormats) {
  InstanceData *I = find_instance(pd);
  if (!I || !I->GetPhysicalDeviceSurfaceFormatsKHR) return VK_ERROR_EXTENSION_NOT_PRESENT;
  if (!post_mode_wanted()) return I->GetPhysicalDeviceSurfaceFormatsKHR(pd, surface, pCount, pFormats);

  uint32_t n = 0;
  VkResult r = I->GetPhysicalDeviceSurfaceFormatsKHR(pd, surface, &n, nullptr);
  if (r != VK_SUCCESS) return r;
  std::vector<VkSurfaceFormatKHR> list(n);
  if (n) I->GetPhysicalDeviceSurfaceFormatsKHR(pd, surface, &n, list.data());

  auto ensure_fmt = [&](VkFormat f, VkColorSpaceKHR cs) {
    for (const auto &e : list)
      if (e.format == f && e.colorSpace == cs) return;
    list.push_back({f, cs});
  };
  ensure_fmt(VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR);
  ensure_fmt(VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT);
  ensure_fmt(VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT);

  if (!pFormats) {
    *pCount = (uint32_t)list.size();
    return VK_SUCCESS;
  }
  uint32_t copy_n = std::min<uint32_t>(*pCount, (uint32_t)list.size());
  memcpy(pFormats, list.data(), copy_n * sizeof(VkSurfaceFormatKHR));
  *pCount = copy_n;
  return copy_n < list.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

static VkResult VKAPI_CALL hook_CreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo *pCreateInfo,
                                             const VkAllocationCallbacks *pAllocator, VkDevice *pDevice) {
  install_agx_icb_guard_once();
  VkLayerDeviceCreateInfo *chain = (VkLayerDeviceCreateInfo *)pCreateInfo->pNext;
  while (chain && !(chain->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && chain->function == VK_LAYER_LINK_INFO)) {
    chain = (VkLayerDeviceCreateInfo *)chain->pNext;
  }
  if (!chain || !chain->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;

  PFN_vkGetInstanceProcAddr next_gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  PFN_vkGetDeviceProcAddr next_gdpa = chain->u.pLayerInfo->pfnNextGetDeviceProcAddr;
  chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;

  auto next_create = (PFN_vkCreateDevice)next_gipa(nullptr, "vkCreateDevice");
  if (!next_create) return VK_ERROR_INITIALIZATION_FAILED;

  InstanceData *I = find_instance(pd);
  bool pd_has_ext_metal = false;
  if (I && I->EnumerateDeviceExtensionProperties) {
    uint32_t n = 0;
    I->EnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> exts(n);
    if (n) I->EnumerateDeviceExtensionProperties(pd, nullptr, &n, exts.data());
    for (const auto &e : exts)
      if (!strcmp(e.extensionName, "VK_EXT_external_memory_metal")) pd_has_ext_metal = true;
  }

  // Transparently enable VK_EXT_external_memory_metal so post-chain virtual swapchain works on any app.
  VkDeviceCreateInfo mod_ci = *pCreateInfo;
  std::vector<const char *> enabled_exts;
  if (pCreateInfo->enabledExtensionCount && pCreateInfo->ppEnabledExtensionNames) {
    enabled_exts.assign(pCreateInfo->ppEnabledExtensionNames,
                        pCreateInfo->ppEnabledExtensionNames + pCreateInfo->enabledExtensionCount);
  }
  bool already_ext_metal = false;
  for (const char *s : enabled_exts)
    if (s && !strcmp(s, "VK_EXT_external_memory_metal")) already_ext_metal = true;
  if (pd_has_ext_metal && !already_ext_metal) {
    enabled_exts.push_back("VK_EXT_external_memory_metal");
    mod_ci.enabledExtensionCount = (uint32_t)enabled_exts.size();
    mod_ci.ppEnabledExtensionNames = enabled_exts.data();
  }

  VkResult r = next_create(pd, &mod_ci, pAllocator, pDevice);
  if (r != VK_SUCCESS) return r;

  auto *D = new DeviceData();
  D->device = *pDevice;
  D->physical_device = pd;
  D->inst = I;
  D->gdpa = next_gdpa;
  D->has_ext_metal = pd_has_ext_metal;
  if (pCreateInfo->queueCreateInfoCount > 0 && pCreateInfo->pQueueCreateInfos) {
    D->primary_qf = pCreateInfo->pQueueCreateInfos[0].queueFamilyIndex;
  }
  if (I && I->GetPhysicalDeviceMemoryProperties) {
    I->GetPhysicalDeviceMemoryProperties(pd, &D->mem_props);
  }

#define LOAD_D(fn) D->fn = (PFN_vk##fn)next_gdpa(*pDevice, "vk" #fn)
  LOAD_D(DestroyDevice);
  LOAD_D(GetDeviceQueue);
  LOAD_D(GetDeviceQueue2);
  LOAD_D(QueueSubmit);
  LOAD_D(QueueWaitIdle);
  LOAD_D(DeviceWaitIdle);
  LOAD_D(CreateImage);
  LOAD_D(DestroyImage);
  LOAD_D(GetImageMemoryRequirements);
  LOAD_D(BindImageMemory);
  LOAD_D(CreateBuffer);
  LOAD_D(DestroyBuffer);
  LOAD_D(GetBufferMemoryRequirements);
  LOAD_D(BindBufferMemory);
  LOAD_D(AllocateMemory);
  LOAD_D(FreeMemory);
  LOAD_D(GetMemoryMetalHandleEXT);
  LOAD_D(CreateFence);
  LOAD_D(DestroyFence);
  LOAD_D(ResetFences);
  LOAD_D(WaitForFences);
  LOAD_D(CreateCommandPool);
  LOAD_D(DestroyCommandPool);
  LOAD_D(AllocateCommandBuffers);
  LOAD_D(BeginCommandBuffer);
  LOAD_D(EndCommandBuffer);
  LOAD_D(CmdPipelineBarrier);
  LOAD_D(CmdCopyImageToBuffer);
  LOAD_D(CreatePipelineCache);
  LOAD_D(DestroyPipelineCache);
  LOAD_D(GetPipelineCacheData);
  LOAD_D(MergePipelineCaches);
  LOAD_D(CreateGraphicsPipelines);
  LOAD_D(CreateComputePipelines);
  LOAD_D(CreateSwapchainKHR);
  LOAD_D(DestroySwapchainKHR);
  LOAD_D(GetSwapchainImagesKHR);
  LOAD_D(AcquireNextImageKHR);
  LOAD_D(AcquireNextImage2KHR);
  LOAD_D(QueuePresentKHR);
#undef LOAD_D

  if (D->GetDeviceQueue) {
    D->GetDeviceQueue(*pDevice, D->primary_qf, 0, &D->primary_queue);
  }

  // Initialize persistent disk VkPipelineCache keyed by app name + KosmicKrisp driver UUID.
  uint8_t uuid[16] = {};
  if (I && I->GetPhysicalDeviceProperties) {
    VkPhysicalDeviceProperties props = {};
    I->GetPhysicalDeviceProperties(pd, &props);
    memcpy(uuid, props.pipelineCacheUUID, 16);
  }
  D->disk_cache = tessera_vk::disk_cache_create(*pDevice, I ? I->app_name.c_str() : nullptr, uuid,
                                                D->CreatePipelineCache, D->DestroyPipelineCache,
                                                D->GetPipelineCacheData, D->MergePipelineCaches);

  {
    std::lock_guard<std::mutex> g(global_lock());
    device_map()[dispatch_key(*pDevice)] = D;
  }
  return VK_SUCCESS;
}

// ---- Hooked Device Functions ----

static void VKAPI_CALL hook_DestroyDevice(VkDevice device, const VkAllocationCallbacks *pAllocator) {
  DeviceData *D = nullptr;
  {
    std::lock_guard<std::mutex> g(global_lock());
    auto it = device_map().find(dispatch_key(device));
    if (it != device_map().end()) {
      D = it->second;
      device_map().erase(it);
    }
  }
  if (D) {
    if (D->disk_cache) {
      tessera_vk::disk_cache_flush_and_destroy(D->disk_cache);
      D->disk_cache = nullptr;
    }
    if (vk_log_on()) {
      uint64_t n = g_icb_bypass_count.load(std::memory_order_relaxed);
      if (n) fprintf(stderr, "[tessera-vk] AGX EI uniform ABI guard bypassed %llu speculative ICB pipeline compile(s)\n",
                     (unsigned long long)n);
    }
    if (D->DestroyDevice) D->DestroyDevice(device, pAllocator);
    delete D;
  }
}

static void VKAPI_CALL hook_GetDeviceQueue(VkDevice device, uint32_t qf, uint32_t qi, VkQueue *pQueue) {
  DeviceData *D = find_device(device);
  if (!D || !D->GetDeviceQueue) return;
  D->GetDeviceQueue(device, qf, qi, pQueue);
  if (pQueue && *pQueue && !D->primary_queue) {
    D->primary_queue = *pQueue;
    D->primary_qf = qf;
  }
}

static void VKAPI_CALL hook_GetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2 *pInfo, VkQueue *pQueue) {
  DeviceData *D = find_device(device);
  if (!D || !D->GetDeviceQueue2) return;
  D->GetDeviceQueue2(device, pInfo, pQueue);
  if (pQueue && *pQueue && !D->primary_queue && pInfo) {
    D->primary_queue = *pQueue;
    D->primary_qf = pInfo->queueFamilyIndex;
  }
}

static VkResult VKAPI_CALL hook_CreateGraphicsPipelines(VkDevice device, VkPipelineCache pipelineCache,
                                                        uint32_t createInfoCount,
                                                        const VkGraphicsPipelineCreateInfo *pCreateInfos,
                                                        const VkAllocationCallbacks *pAllocator,
                                                        VkPipeline *pPipelines) {
  DeviceData *D = find_device(device);
  if (!D || !D->CreateGraphicsPipelines) return VK_ERROR_INITIALIZATION_FAILED;
  VkPipelineCache use_cache = tessera_vk::disk_cache_resolve(D->disk_cache, pipelineCache);
  tessera_post_shader_task_add(createInfoCount);
  VkResult r = D->CreateGraphicsPipelines(device, use_cache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
  tessera_post_shader_task_sub(createInfoCount);
  if (r == VK_SUCCESS) tessera_vk::disk_cache_note_pipelines(D->disk_cache, pipelineCache, createInfoCount);
  return r;
}

static VkResult VKAPI_CALL hook_CreateComputePipelines(VkDevice device, VkPipelineCache pipelineCache,
                                                       uint32_t createInfoCount,
                                                       const VkComputePipelineCreateInfo *pCreateInfos,
                                                       const VkAllocationCallbacks *pAllocator,
                                                       VkPipeline *pPipelines) {
  DeviceData *D = find_device(device);
  if (!D || !D->CreateComputePipelines) return VK_ERROR_INITIALIZATION_FAILED;
  VkPipelineCache use_cache = tessera_vk::disk_cache_resolve(D->disk_cache, pipelineCache);
  tessera_post_shader_task_add(createInfoCount);
  VkResult r = D->CreateComputePipelines(device, use_cache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
  tessera_post_shader_task_sub(createInfoCount);
  if (r == VK_SUCCESS) tessera_vk::disk_cache_note_pipelines(D->disk_cache, pipelineCache, createInfoCount);
  return r;
}

static VkResult VKAPI_CALL hook_CreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR *pCreateInfo,
                                                   const VkAllocationCallbacks *pAllocator,
                                                   VkSwapchainKHR *pSwapchain) {
  DeviceData *D = find_device(device);
  if (!D || !pCreateInfo || !pSwapchain) return VK_ERROR_INITIALIZATION_FAILED;

  CAMetalLayer *layer = nil;
  {
    std::lock_guard<std::mutex> g(global_lock());
    auto it = surface_layer_map().find(pCreateInfo->surface);
    if (it != surface_layer_map().end()) layer = it->second;
  }

  MTLPixelFormat mtl_fmt = MTLPixelFormatInvalid;
  uint32_t bpp = 0;
  const bool want_post = post_mode_wanted() && layer != nil && D->has_ext_metal && D->GetMemoryMetalHandleEXT != nullptr &&
                         vk_format_to_mtl(pCreateInfo->imageFormat, &mtl_fmt, &bpp);

  if (!want_post) {
    if (!D->CreateSwapchainKHR) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkResult r = D->CreateSwapchainKHR(device, pCreateInfo, pAllocator, pSwapchain);
    if (r == VK_SUCCESS && *pSwapchain) {
      PassthroughSwapchain ps = {layer, vk_colorspace_to_tessera(pCreateInfo->imageColorSpace, pCreateInfo->imageFormat)};
      {
        std::lock_guard<std::mutex> g(global_lock());
        pswapchain_map()[*pSwapchain] = ps;
      }
      if (vk_log_on()) {
        fprintf(stderr, "[tessera-vk] pass-through Metal 4 swapchain %ux%u fmt=%u cs=%u (zero-copy direct present)\n",
                pCreateInfo->imageExtent.width, pCreateInfo->imageExtent.height,
                (unsigned)pCreateInfo->imageFormat, (unsigned)ps.color_space);
      }
    }
    return r;
  }

  auto *sc = new VirtualSwapchain();
  sc->dev = D;
  sc->layer = layer;
  sc->format = pCreateInfo->imageFormat;
  sc->color_space = vk_colorspace_to_tessera(pCreateInfo->imageColorSpace, pCreateInfo->imageFormat);
  sc->width = pCreateInfo->imageExtent.width;
  sc->height = pCreateInfo->imageExtent.height;

  const uint32_t count = std::max<uint32_t>(3u, pCreateInfo->minImageCount);
  VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                  VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, D->primary_qf};
  if (D->CreateCommandPool(device, &cpci, nullptr, &sc->copy_pool) != VK_SUCCESS) {
    destroy_virtual_swapchain(sc);
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  }

  id<MTLDevice> mtl_dev = layer.device ?: MTLCreateSystemDefaultDevice();
  NSUInteger lin_align = std::max<NSUInteger>(256, [mtl_dev minimumLinearTextureAlignmentForPixelFormat:mtl_fmt]);
  uint32_t row_bytes = (uint32_t)((sc->width * bpp + lin_align - 1) & ~(lin_align - 1));
  uint64_t buf_size = (uint64_t)row_bytes * sc->height;

  sc->slots.resize(count);
  std::vector<VkCommandBuffer> cmds(count);
  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, sc->copy_pool,
                                      VK_COMMAND_BUFFER_LEVEL_PRIMARY, count};
  if (D->AllocateCommandBuffers(device, &cbai, cmds.data()) != VK_SUCCESS) {
    destroy_virtual_swapchain(sc);
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  }

  for (uint32_t i = 0; i < count; i++) {
    VirtualSlot &s = sc->slots[i];
    s.copy_cmd = cmds[i];

    // 1. Optimal KosmicKrisp VkImage for full-speed Vulkan rendering
    VkImageCreateInfo ici = {
        VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0, VK_IMAGE_TYPE_2D, pCreateInfo->imageFormat,
        {sc->width, sc->height, 1}, 1, std::max<uint32_t>(1u, pCreateInfo->imageArrayLayers), VK_SAMPLE_COUNT_1_BIT,
        VK_IMAGE_TILING_OPTIMAL, pCreateInfo->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        pCreateInfo->imageSharingMode, pCreateInfo->queueFamilyIndexCount, pCreateInfo->pQueueFamilyIndices,
        VK_IMAGE_LAYOUT_UNDEFINED};
    if (D->CreateImage(device, &ici, nullptr, &s.img) != VK_SUCCESS) {
      destroy_virtual_swapchain(sc);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    VkMemoryRequirements imr = {};
    D->GetImageMemoryRequirements(device, s.img, &imr);
    uint32_t imt = find_mem_type(D->mem_props, imr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo imai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, imr.size, imt};
    if (D->AllocateMemory(device, &imai, nullptr, &s.img_mem) != VK_SUCCESS ||
        D->BindImageMemory(device, s.img, s.img_mem, 0) != VK_SUCCESS) {
      destroy_virtual_swapchain(sc);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    // 2. Companion VK_EXT_external_memory_metal buffer -> zero-copy MTLHeap -> MTLBuffer -> linear MTLTexture
    VkExternalMemoryBufferCreateInfo emb = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, nullptr,
                                            VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLBUFFER_BIT_EXT};
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &emb, 0, buf_size,
                              VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                              VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    if (D->CreateBuffer(device, &bci, nullptr, &s.buf) != VK_SUCCESS) {
      destroy_virtual_swapchain(sc);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    VkMemoryRequirements bmr = {};
    D->GetBufferMemoryRequirements(device, s.buf, &bmr);
    uint32_t bmt = find_mem_type(D->mem_props, bmr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryDedicatedAllocateInfo bdai = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, nullptr, nullptr, s.buf};
    VkExportMemoryAllocateInfo bemai = {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, &bdai,
                                        VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLBUFFER_BIT_EXT};
    VkMemoryAllocateInfo bmai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &bemai, bmr.size, bmt};
    if (D->AllocateMemory(device, &bmai, nullptr, &s.buf_mem) != VK_SUCCESS ||
        D->BindBufferMemory(device, s.buf, s.buf_mem, 0) != VK_SUCCESS) {
      destroy_virtual_swapchain(sc);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    void *mhandle = nullptr;
    VkMemoryGetMetalHandleInfoEXT ghi = {VK_STRUCTURE_TYPE_MEMORY_GET_METAL_HANDLE_INFO_EXT, nullptr, s.buf_mem,
                                         VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLBUFFER_BIT_EXT};
    if (D->GetMemoryMetalHandleEXT(device, &ghi, &mhandle) != VK_SUCCESS || !mhandle) {
      destroy_virtual_swapchain(sc);
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    id mobj = (__bridge id)mhandle;
    if ([mobj conformsToProtocol:@protocol(MTLBuffer)]) {
      s.mtl_buf = (id<MTLBuffer>)mobj;
    } else if ([mobj conformsToProtocol:@protocol(MTLHeap)]) {
      s.mtl_heap = (id<MTLHeap>)mobj;
      mtl_dev = s.mtl_heap.device;
      s.mtl_buf = [s.mtl_heap newBufferWithLength:(NSUInteger)buf_size
                                          options:(MTLResourceOptions)((s.mtl_heap.storageMode << MTLResourceStorageModeShift) |
                                                                       (s.mtl_heap.cpuCacheMode << MTLResourceCPUCacheModeShift) |
                                                                       (s.mtl_heap.hazardTrackingMode << MTLResourceHazardTrackingModeShift))
                                           offset:0];
    }
    if (!s.mtl_buf) {
      destroy_virtual_swapchain(sc);
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    mtl_dev = s.mtl_buf.device;

    MTLTextureDescriptor *ltd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:mtl_fmt width:sc->width
                                                                                  height:sc->height mipmapped:NO];
    ltd.storageMode = s.mtl_buf.storageMode;
    ltd.cpuCacheMode = s.mtl_buf.cpuCacheMode;
    ltd.hazardTrackingMode = s.mtl_buf.hazardTrackingMode;
    ltd.usage = MTLTextureUsageShaderRead;
    s.mtl_tex = [s.mtl_buf newTextureWithDescriptor:ltd offset:0 bytesPerRow:row_bytes];
    if (!s.mtl_tex) {
      destroy_virtual_swapchain(sc);
      return VK_ERROR_INITIALIZATION_FAILED;
    }

    // 3. Pre-record GPU image->buffer copy command buffer for this slot
    VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, 0, nullptr};
    D->BeginCommandBuffer(s.copy_cmd, &cbi);
    VkImageMemoryBarrier to_src = {
        VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, s.img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    D->CmdPipelineBarrier(s.copy_cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                          0, nullptr, 1, &to_src);
    VkBufferImageCopy region = {0, row_bytes / bpp, sc->height, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                {0, 0, 0}, {sc->width, sc->height, 1}};
    D->CmdCopyImageToBuffer(s.copy_cmd, s.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.buf, 1, &region);
    VkImageMemoryBarrier back_pres = {
        VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_READ_BIT, 0,
        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_QUEUE_FAMILY_IGNORED,
        VK_QUEUE_FAMILY_IGNORED, s.img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    D->CmdPipelineBarrier(s.copy_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                          nullptr, 0, nullptr, 1, &back_pres);
    D->EndCommandBuffer(s.copy_cmd);

    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
    if (D->CreateFence(device, &fci, nullptr, &s.present_fence) != VK_SUCCESS) {
      destroy_virtual_swapchain(sc);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
  }

  TesseraPostConfig pcfg = {};
  tessera_post_config_from_env(&pcfg);
  const char *hud_api = getenv("TESSERA_HUD_API");
  pcfg.api_label = (hud_api && hud_api[0]) ? hud_api : "Vulkan";
  sc->post = tessera_post_create(mtl_dev, layer, &pcfg);
  if (!sc->post) {
    destroy_virtual_swapchain(sc);
    return VK_ERROR_INITIALIZATION_FAILED;
  }

  VkSwapchainKHR handle = (VkSwapchainKHR)(uintptr_t)sc;
  {
    std::lock_guard<std::mutex> g(global_lock());
    vswapchain_map()[handle] = sc;
  }
  *pSwapchain = handle;
  if (vk_log_on()) {
    fprintf(stderr, "[tessera-vk] virtual Metal 4 swapchain %ux%u fmt=%u cs=%u slots=%u (upscale=%d aa=%.2f fg=%d)\n",
            sc->width, sc->height, (unsigned)sc->format, (unsigned)sc->color_space, count,
            (int)pcfg.upscale, pcfg.aa_amount, pcfg.fg_mode);
  }
  return VK_SUCCESS;
}

static void VKAPI_CALL hook_DestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                const VkAllocationCallbacks *pAllocator) {
  VirtualSwapchain *sc = nullptr;
  {
    std::lock_guard<std::mutex> g(global_lock());
    auto it = vswapchain_map().find(swapchain);
    if (it != vswapchain_map().end()) {
      sc = it->second;
      vswapchain_map().erase(it);
    }
    pswapchain_map().erase(swapchain);
  }
  if (sc) {
    destroy_virtual_swapchain(sc);
    return;
  }
  if (DeviceData *D = find_device(device); D && D->DestroySwapchainKHR) {
    D->DestroySwapchainKHR(device, swapchain, pAllocator);
  }
}

static VkResult VKAPI_CALL hook_GetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain, uint32_t *pCount,
                                                      VkImage *pImages) {
  VirtualSwapchain *sc = nullptr;
  {
    std::lock_guard<std::mutex> g(global_lock());
    auto it = vswapchain_map().find(swapchain);
    if (it != vswapchain_map().end()) sc = it->second;
  }
  if (sc) {
    if (!pImages) {
      *pCount = (uint32_t)sc->slots.size();
      return VK_SUCCESS;
    }
    uint32_t n = std::min<uint32_t>(*pCount, (uint32_t)sc->slots.size());
    for (uint32_t i = 0; i < n; i++) pImages[i] = sc->slots[i].img;
    *pCount = n;
    return n < sc->slots.size() ? VK_INCOMPLETE : VK_SUCCESS;
  }
  DeviceData *D = find_device(device);
  return (D && D->GetSwapchainImagesKHR) ? D->GetSwapchainImagesKHR(device, swapchain, pCount, pImages)
                                         : VK_ERROR_EXTENSION_NOT_PRESENT;
}

static VkResult acquire_virtual_image(DeviceData *D, VirtualSwapchain *sc, uint64_t timeout, VkSemaphore semaphore,
                                      VkFence fence, uint32_t *pImageIndex) {
  uint32_t idx = sc->next_idx % (uint32_t)sc->slots.size();
  sc->next_idx = (idx + 1u) % (uint32_t)sc->slots.size();
  VirtualSlot &s = sc->slots[idx];
  if (s.present_fence) D->WaitForFences(D->device, 1, &s.present_fence, VK_TRUE, timeout);

  if ((semaphore || fence) && D->primary_queue && D->QueueSubmit) {
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 0, nullptr,
                       semaphore ? 1u : 0u, semaphore ? &semaphore : nullptr};
    D->QueueSubmit(D->primary_queue, semaphore ? 1u : 0u, semaphore ? &si : nullptr, fence);
  }
  *pImageIndex = idx;
  return VK_SUCCESS;
}

static VkResult VKAPI_CALL hook_AcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout,
                                                    VkSemaphore semaphore, VkFence fence, uint32_t *pImageIndex) {
  VirtualSwapchain *sc = nullptr;
  {
    std::lock_guard<std::mutex> g(global_lock());
    auto it = vswapchain_map().find(swapchain);
    if (it != vswapchain_map().end()) sc = it->second;
  }
  DeviceData *D = find_device(device);
  if (sc && D) return acquire_virtual_image(D, sc, timeout, semaphore, fence, pImageIndex);
  return (D && D->AcquireNextImageKHR) ? D->AcquireNextImageKHR(device, swapchain, timeout, semaphore, fence, pImageIndex)
                                       : VK_ERROR_EXTENSION_NOT_PRESENT;
}

static VkResult VKAPI_CALL hook_AcquireNextImage2KHR(VkDevice device, const VkAcquireNextImageInfoKHR *pInfo,
                                                     uint32_t *pImageIndex) {
  VirtualSwapchain *sc = nullptr;
  if (pInfo) {
    std::lock_guard<std::mutex> g(global_lock());
    auto it = vswapchain_map().find(pInfo->swapchain);
    if (it != vswapchain_map().end()) sc = it->second;
  }
  DeviceData *D = find_device(device);
  if (sc && D) return acquire_virtual_image(D, sc, pInfo->timeout, pInfo->semaphore, pInfo->fence, pImageIndex);
  return (D && D->AcquireNextImage2KHR) ? D->AcquireNextImage2KHR(device, pInfo, pImageIndex)
                                        : VK_ERROR_EXTENSION_NOT_PRESENT;
}

static VkResult VKAPI_CALL hook_QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *pPresentInfo) {
  tessera_qos_promote_thread("vk-present");
  tessera_qos_sweep_threads();

  DeviceData *D = find_device(queue);
  if (!D || !pPresentInfo) return VK_ERROR_DEVICE_LOST;

  bool any_virtual = false;
  CAMetalLayer *pt_layer = nil;
  TesseraColorSpace pt_cs = TESSERA_CS_SDR_SRGB;
  {
    std::lock_guard<std::mutex> g(global_lock());
    for (uint32_t i = 0; i < pPresentInfo->swapchainCount; i++) {
      if (vswapchain_map().count(pPresentInfo->pSwapchains[i])) {
        any_virtual = true;
        break;
      }
      if (!pt_layer) {
        auto pit = pswapchain_map().find(pPresentInfo->pSwapchains[i]);
        if (pit != pswapchain_map().end()) {
          pt_layer = pit->second.layer;
          pt_cs = pit->second.color_space;
        }
      }
    }
  }
  if (!any_virtual) {
    VkResult r = D->QueuePresentKHR ? D->QueuePresentKHR(queue, pPresentInfo) : VK_ERROR_EXTENSION_NOT_PRESENT;
    const char *hud_api = getenv("TESSERA_HUD_API");
    tessera_post_hud_tick_simple((hud_api && hud_api[0]) ? hud_api : "Vulkan", "Metal 4", pt_cs);
    tessera_bg_helper_pace((__bridge void *)pt_layer);
    return r;
  }

  VkResult overall = VK_SUCCESS;
  std::vector<VkFlags> wait_stages(pPresentInfo->waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
  bool semaphores_consumed = false;

  for (uint32_t i = 0; i < pPresentInfo->swapchainCount; i++) {
    VirtualSwapchain *sc = nullptr;
    {
      std::lock_guard<std::mutex> g(global_lock());
      auto it = vswapchain_map().find(pPresentInfo->pSwapchains[i]);
      if (it != vswapchain_map().end()) sc = it->second;
    }
    VkResult res = VK_SUCCESS;
    if (sc) {
      uint32_t idx = pPresentInfo->pImageIndices[i];
      if (idx >= sc->slots.size()) {
        res = VK_ERROR_OUT_OF_DATE_KHR;
      } else {
        VirtualSlot &s = sc->slots[idx];
        D->ResetFences(D->device, 1, &s.present_fence);
        VkSubmitInfo si = {
            VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr,
            (!semaphores_consumed ? pPresentInfo->waitSemaphoreCount : 0u),
            (!semaphores_consumed ? pPresentInfo->pWaitSemaphores : nullptr),
            (!semaphores_consumed ? wait_stages.data() : nullptr),
            1, &s.copy_cmd, 0, nullptr};
        semaphores_consumed = true;
        res = D->QueueSubmit(queue, 1, &si, s.present_fence);
        if (res == VK_SUCCESS) {
          D->WaitForFences(D->device, 1, &s.present_fence, VK_TRUE, 2000000000ULL);
          id<MTLAllocation> backing = s.mtl_heap ? (id<MTLAllocation>)s.mtl_heap : (id<MTLAllocation>)s.mtl_buf;
          if (!tessera_post_present(sc->post, s.mtl_tex, backing, sc->color_space, nullptr)) {
            res = VK_ERROR_SURFACE_LOST_KHR;
          }
          record_stats(sc->post);
        }
      }
    } else if (D->QueuePresentKHR) {
      VkPresentInfoKHR single = *pPresentInfo;
      single.swapchainCount = 1;
      single.pSwapchains = &pPresentInfo->pSwapchains[i];
      single.pImageIndices = &pPresentInfo->pImageIndices[i];
      single.pResults = nullptr;
      if (semaphores_consumed) {
        single.waitSemaphoreCount = 0;
        single.pWaitSemaphores = nullptr;
      }
      semaphores_consumed = true;
      res = D->QueuePresentKHR(queue, &single);
    }
    if (pPresentInfo->pResults) pPresentInfo->pResults[i] = res;
    if (res != VK_SUCCESS && overall == VK_SUCCESS) overall = res;
  }
  return overall;
}

} // namespace

// ---- Exported Khronos Layer Entry Points ----
extern "C" {

__attribute__((visibility("default")))
void tessera_vk_get_last_stats(TesseraPostStats *out) {
  if (!out) return;
  std::lock_guard<std::mutex> g(stats_lock());
  *out = g_last_stats;
}

__attribute__((visibility("default")))
VkResult VKAPI_CALL vkEnumerateInstanceLayerProperties(uint32_t *pPropertyCount, VkLayerProperties *pProperties) {
  if (!pPropertyCount) return VK_ERROR_INITIALIZATION_FAILED;
  if (!pProperties) {
    *pPropertyCount = 1;
    return VK_SUCCESS;
  }
  if (*pPropertyCount == 0) return VK_INCOMPLETE;
  *pPropertyCount = 1;
  memset(pProperties, 0, sizeof(*pProperties));
  snprintf(pProperties[0].layerName, sizeof(pProperties[0].layerName), "%s", kLayerName);
  pProperties[0].specVersion = VK_API_VERSION_1_3;
  pProperties[0].implementationVersion = 1;
  snprintf(pProperties[0].description, sizeof(pProperties[0].description), "%s", kLayerDesc);
  return VK_SUCCESS;
}

__attribute__((visibility("default")))
VkResult VKAPI_CALL vkEnumerateDeviceLayerProperties(VkPhysicalDevice, uint32_t *pPropertyCount,
                                                     VkLayerProperties *pProperties) {
  return vkEnumerateInstanceLayerProperties(pPropertyCount, pProperties);
}

__attribute__((visibility("default")))
PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char *pName) {
  if (!pName) return nullptr;
#define HOOK_D(fn) if (!strcmp(pName, "vk" #fn)) return (PFN_vkVoidFunction)hook_##fn
  HOOK_D(DestroyDevice);
  HOOK_D(GetDeviceQueue);
  HOOK_D(GetDeviceQueue2);
  HOOK_D(CreateGraphicsPipelines);
  HOOK_D(CreateComputePipelines);
  HOOK_D(CreateSwapchainKHR);
  HOOK_D(DestroySwapchainKHR);
  HOOK_D(GetSwapchainImagesKHR);
  HOOK_D(AcquireNextImageKHR);
  HOOK_D(AcquireNextImage2KHR);
  HOOK_D(QueuePresentKHR);
#undef HOOK_D
  if (!strcmp(pName, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)vkGetDeviceProcAddr;
  DeviceData *D = find_device(device);
  return (D && D->gdpa) ? D->gdpa(device, pName) : nullptr;
}

__attribute__((visibility("default")))
PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char *pName) {
  if (!pName) return nullptr;
  if (!strcmp(pName, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)vkGetInstanceProcAddr;
  if (!strcmp(pName, "vkEnumerateInstanceLayerProperties")) return (PFN_vkVoidFunction)vkEnumerateInstanceLayerProperties;
  if (!strcmp(pName, "vkEnumerateDeviceLayerProperties")) return (PFN_vkVoidFunction)vkEnumerateDeviceLayerProperties;
  if (!strcmp(pName, "vkCreateInstance")) return (PFN_vkVoidFunction)hook_CreateInstance;
  if (!strcmp(pName, "vkDestroyInstance")) return (PFN_vkVoidFunction)hook_DestroyInstance;
  if (!strcmp(pName, "vkGetPhysicalDeviceProperties")) return (PFN_vkVoidFunction)hook_GetPhysicalDeviceProperties;
  if (!strcmp(pName, "vkGetPhysicalDeviceProperties2")) return (PFN_vkVoidFunction)hook_GetPhysicalDeviceProperties2;
  if (!strcmp(pName, "vkGetPhysicalDeviceProperties2KHR")) return (PFN_vkVoidFunction)hook_GetPhysicalDeviceProperties2;
  if (!strcmp(pName, "vkCreateMetalSurfaceEXT")) return (PFN_vkVoidFunction)hook_CreateMetalSurfaceEXT;
  if (!strcmp(pName, "vkCreateMacOSSurfaceMVK")) return (PFN_vkVoidFunction)hook_CreateMacOSSurfaceMVK;
  if (!strcmp(pName, "vkDestroySurfaceKHR")) return (PFN_vkVoidFunction)hook_DestroySurfaceKHR;
  if (!strcmp(pName, "vkGetPhysicalDeviceSurfaceFormatsKHR")) return (PFN_vkVoidFunction)hook_GetPhysicalDeviceSurfaceFormatsKHR;
  if (!strcmp(pName, "vkCreateDevice")) return (PFN_vkVoidFunction)hook_CreateDevice;
  if (!strcmp(pName, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)vkGetDeviceProcAddr;

  // Device-level functions queried via vkGetInstanceProcAddr
  if (PFN_vkVoidFunction dev_fn = vkGetDeviceProcAddr(nullptr, pName)) return dev_fn;

  InstanceData *I = find_instance(instance);
  return (I && I->gipa) ? I->gipa(instance, pName) : nullptr;
}

__attribute__((visibility("default")))
VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *pVersionStruct) {
  if (!pVersionStruct || pVersionStruct->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  // Pin ObjC/Metal dylib in memory so Vulkan loader dlclose() never unmaps ObjC runtime metadata or blocks.
  static std::once_flag pin_once;
  std::call_once(pin_once, [] {
    Dl_info info = {};
    if (dladdr((const void *)&vkNegotiateLoaderLayerInterfaceVersion, &info) && info.dli_fname) {
      dlopen(info.dli_fname, RTLD_NOLOAD | RTLD_NODELETE);
    }
  });
  if (pVersionStruct->loaderLayerInterfaceVersion > 2) {
    pVersionStruct->loaderLayerInterfaceVersion = 2;
  }
  pVersionStruct->pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
  pVersionStruct->pfnGetDeviceProcAddr = vkGetDeviceProcAddr;
  pVersionStruct->pfnGetPhysicalDeviceProcAddr = nullptr;
  return VK_SUCCESS;
}

} // extern "C"
