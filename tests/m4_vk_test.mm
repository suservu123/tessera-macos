#import <Cocoa/Cocoa.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include "tessera_post.h"
#include "vk_mini.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <pthread/qos.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

static int g_failures = 0;
#define CHECK(cond, ...)                                                       \
  do {                                                                         \
    bool ok_ = (cond);                                                         \
    printf("%s: ", ok_ ? "PASS" : "FAIL");                                     \
    printf(__VA_ARGS__);                                                       \
    printf("\n");                                                              \
    fflush(stdout);                                                            \
    if (!ok_) g_failures++;                                                    \
  } while (0)

static const uint32_t kNoopComputeSpv[] = {
  0x07230203u, 0x00010000u, 0x00080000u, 5u, 0u,
  (2u << 16) | 17u, 1u,
  (3u << 16) | 14u, 0u, 1u,
  (5u << 16) | 15u, 5u, 4u, 0x6e69616du, 0u,
  (6u << 16) | 16u, 4u, 17u, 1u, 1u, 1u,
  (2u << 16) | 19u, 1u,
  (3u << 16) | 33u, 2u, 1u,
  (5u << 16) | 54u, 1u, 4u, 0u, 2u,
  (2u << 16) | 248u, 3u,
  (1u << 16) | 253u,
  (1u << 16) | 56u,
};

struct VkApi {
  PFN_vkGetInstanceProcAddr gipa = nullptr;
  PFN_vkEnumerateInstanceLayerProperties EnumerateInstanceLayerProperties = nullptr;
  PFN_vkCreateInstance CreateInstance = nullptr;
  PFN_vkDestroyInstance DestroyInstance = nullptr;
  PFN_vkEnumeratePhysicalDevices EnumeratePhysicalDevices = nullptr;
  PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties = nullptr;
  PFN_vkGetPhysicalDeviceProperties2 GetPhysicalDeviceProperties2 = nullptr;
  PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties = nullptr;
  PFN_vkCreateMetalSurfaceEXT CreateMetalSurfaceEXT = nullptr;
  PFN_vkDestroySurfaceKHR DestroySurfaceKHR = nullptr;
  PFN_vkCreateDevice CreateDevice = nullptr;
  PFN_vkGetDeviceProcAddr GetDeviceProcAddr = nullptr;
};

struct DevApi {
  PFN_vkDestroyDevice DestroyDevice = nullptr;
  PFN_vkGetDeviceQueue GetDeviceQueue = nullptr;
  PFN_vkQueueSubmit QueueSubmit = nullptr;
  PFN_vkQueueWaitIdle QueueWaitIdle = nullptr;
  PFN_vkDeviceWaitIdle DeviceWaitIdle = nullptr;
  PFN_vkCreateCommandPool CreateCommandPool = nullptr;
  PFN_vkDestroyCommandPool DestroyCommandPool = nullptr;
  PFN_vkAllocateCommandBuffers AllocateCommandBuffers = nullptr;
  PFN_vkResetCommandBuffer ResetCommandBuffer = nullptr;
  PFN_vkBeginCommandBuffer BeginCommandBuffer = nullptr;
  PFN_vkEndCommandBuffer EndCommandBuffer = nullptr;
  PFN_vkCmdPipelineBarrier CmdPipelineBarrier = nullptr;
  PFN_vkCmdClearColorImage CmdClearColorImage = nullptr;
  PFN_vkCreateSemaphore CreateSemaphore = nullptr;
  PFN_vkDestroySemaphore DestroySemaphore = nullptr;
  PFN_vkCreateFence CreateFence = nullptr;
  PFN_vkDestroyFence DestroyFence = nullptr;
  PFN_vkResetFences ResetFences = nullptr;
  PFN_vkWaitForFences WaitForFences = nullptr;
  PFN_vkCreateShaderModule CreateShaderModule = nullptr;
  PFN_vkDestroyShaderModule DestroyShaderModule = nullptr;
  PFN_vkCreatePipelineLayout CreatePipelineLayout = nullptr;
  PFN_vkDestroyPipelineLayout DestroyPipelineLayout = nullptr;
  PFN_vkCreateComputePipelines CreateComputePipelines = nullptr;
  PFN_vkDestroyPipeline DestroyPipeline = nullptr;
  PFN_vkCreateSwapchainKHR CreateSwapchainKHR = nullptr;
  PFN_vkDestroySwapchainKHR DestroySwapchainKHR = nullptr;
  PFN_vkGetSwapchainImagesKHR GetSwapchainImagesKHR = nullptr;
  PFN_vkAcquireNextImageKHR AcquireNextImageKHR = nullptr;
  PFN_vkQueuePresentKHR QueuePresentKHR = nullptr;
};

static DevApi load_dev_api(const VkApi &vk, VkDevice dev) {
  DevApi d = {};
#define LD(fn) d.fn = (PFN_vk##fn)vk.GetDeviceProcAddr(dev, "vk" #fn)
  LD(DestroyDevice);
  LD(GetDeviceQueue);
  LD(QueueSubmit);
  LD(QueueWaitIdle);
  LD(DeviceWaitIdle);
  LD(CreateCommandPool);
  LD(DestroyCommandPool);
  LD(AllocateCommandBuffers);
  LD(ResetCommandBuffer);
  LD(BeginCommandBuffer);
  LD(EndCommandBuffer);
  LD(CmdPipelineBarrier);
  LD(CmdClearColorImage);
  LD(CreateSemaphore);
  LD(DestroySemaphore);
  LD(CreateFence);
  LD(DestroyFence);
  LD(ResetFences);
  LD(WaitForFences);
  LD(CreateShaderModule);
  LD(DestroyShaderModule);
  LD(CreatePipelineLayout);
  LD(DestroyPipelineLayout);
  LD(CreateComputePipelines);
  LD(DestroyPipeline);
  LD(CreateSwapchainKHR);
  LD(DestroySwapchainKHR);
  LD(GetSwapchainImagesKHR);
  LD(AcquireNextImageKHR);
  LD(QueuePresentKHR);
#undef LD
  return d;
}

static size_t find_cache_file_size(const std::string &dir) {
  DIR *d = opendir(dir.c_str());
  if (!d) return 0;
  size_t best = 0;
  while (dirent *e = readdir(d)) {
    if (strncmp(e->d_name, "vkcache_", 8) == 0) {
      std::string p = dir + "/" + e->d_name;
      struct stat st = {};
      if (stat(p.c_str(), &st) == 0 && (size_t)st.st_size > best) best = (size_t)st.st_size;
    }
  }
  closedir(d);
  return best;
}

static void rm_cache_dir(const std::string &dir) {
  DIR *d = opendir(dir.c_str());
  if (!d) return;
  while (dirent *e = readdir(d)) {
    if (e->d_name[0] == '.') continue;
    unlink((dir + "/" + e->d_name).c_str());
  }
  closedir(d);
  rmdir(dir.c_str());
}

static void run_present_frames(const DevApi &d, VkDevice dev, VkQueue queue, uint32_t qf, VkSwapchainKHR sc,
                               uint32_t frames, const float base_rgba[4], bool animate) {
  uint32_t img_cnt = 0;
  d.GetSwapchainImagesKHR(dev, sc, &img_cnt, nullptr);
  std::vector<VkImage> imgs(img_cnt);
  d.GetSwapchainImagesKHR(dev, sc, &img_cnt, imgs.data());

  VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                  VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qf};
  VkCommandPool pool = nullptr;
  d.CreateCommandPool(dev, &cpci, nullptr, &pool);
  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool,
                                      VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
  VkCommandBuffer cmd = nullptr;
  d.AllocateCommandBuffers(dev, &cbai, &cmd);

  VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
  VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
  VkSemaphore acq_sem = nullptr, ren_sem = nullptr;
  VkFence fence = nullptr;
  d.CreateSemaphore(dev, &sci, nullptr, &acq_sem);
  d.CreateSemaphore(dev, &sci, nullptr, &ren_sem);
  d.CreateFence(dev, &fci, nullptr, &fence);

  for (uint32_t f = 0; f < frames; f++) {
    uint32_t idx = 0;
    d.AcquireNextImageKHR(dev, sc, 2000000000ULL, acq_sem, nullptr, &idx);

    d.ResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                    VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    d.BeginCommandBuffer(cmd, &cbi);
    VkImageSubresourceRange sr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier to_dst = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                                   VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, imgs[idx], sr};
    d.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &to_dst);
    VkClearColorValue cc = {};
    cc.float32[0] = base_rgba[0] + (animate ? 0.03f * (float)(f % 6) : 0.0f);
    cc.float32[1] = base_rgba[1];
    cc.float32[2] = base_rgba[2];
    cc.float32[3] = base_rgba[3];
    d.CmdClearColorImage(cmd, imgs[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &sr);
    VkImageMemoryBarrier to_pres = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
                                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                    VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, imgs[idx], sr};
    d.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &to_pres);
    d.EndCommandBuffer(cmd);

    VkFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 1, &acq_sem, &stage, 1, &cmd, 1, &ren_sem};
    d.ResetFences(dev, 1, &fence);
    d.QueueSubmit(queue, 1, &si, fence);

    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr, 1, &ren_sem, 1, &sc, &idx, nullptr};
    d.QueuePresentKHR(queue, &pi);
    d.WaitForFences(dev, 1, &fence, VK_TRUE, 2000000000ULL);
  }

  d.DeviceWaitIdle(dev);
  d.DestroyFence(dev, fence, nullptr);
  d.DestroySemaphore(dev, ren_sem, nullptr);
  d.DestroySemaphore(dev, acq_sem, nullptr);
  d.DestroyCommandPool(dev, pool, nullptr);
}

int main() {
  @autoreleasepool {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];

    const char *lib_path = getenv("TESSERA_VK_LOADER");
    std::string default_lib = std::string(getenv("HOME")) +
                              "/projects/protium-release/runtime-d3d12mtl/lib/external/libvulkan.1.dylib";
    if (!lib_path) lib_path = default_lib.c_str();

    std::string tmp_cache_dir = "/tmp/tessera_vk_test_cache_" + std::to_string((long)getpid());
    rm_cache_dir(tmp_cache_dir);
    setenv("TESSERA_VK_CACHE_DIR", tmp_cache_dir.c_str(), 1);
    setenv("TESSERA_VK_GPU_NAME", "Apple M1 Pro (16-Core GPU)", 1);
    setenv("TESSERA_VK_QOS", "1", 1);

    void *vk_so = dlopen(lib_path, RTLD_NOW | RTLD_GLOBAL);
    CHECK(vk_so != nullptr, "dlopen libvulkan.1.dylib (%s)", lib_path);
    if (!vk_so) return 1;

    VkApi vk = {};
    vk.gipa = (PFN_vkGetInstanceProcAddr)dlsym(vk_so, "vkGetInstanceProcAddr");
    vk.EnumerateInstanceLayerProperties = (PFN_vkEnumerateInstanceLayerProperties)vk.gipa(nullptr, "vkEnumerateInstanceLayerProperties");
    vk.CreateInstance = (PFN_vkCreateInstance)vk.gipa(nullptr, "vkCreateInstance");

    uint32_t n_layers = 0;
    vk.EnumerateInstanceLayerProperties(&n_layers, nullptr);
    std::vector<VkLayerProperties> layers(n_layers);
    if (n_layers) vk.EnumerateInstanceLayerProperties(&n_layers, layers.data());
    bool found_layer = false;
    for (const auto &l : layers)
      if (!strcmp(l.layerName, "VK_LAYER_TESSERA_metal4")) found_layer = true;
    CHECK(found_layer, "Test 1a: VK_LAYER_TESSERA_metal4 discovered by Vulkan loader");

    const char *iexts[] = {"VK_KHR_surface", "VK_EXT_metal_surface", "VK_EXT_swapchain_colorspace",
                           "VK_KHR_portability_enumeration"};
    const char *layer_names[] = {"VK_LAYER_TESSERA_metal4"};
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "m4_vk_test", 1, "tessera", 1, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr,
                                VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR, &app, 1, layer_names, 4, iexts};
    VkInstance inst = nullptr;
    VkResult r = vk.CreateInstance(&ici, nullptr, &inst);
    CHECK(r == VK_SUCCESS && inst != nullptr, "Test 1b: vkCreateInstance with VK_LAYER_TESSERA_metal4 (r=%d)", r);
    if (r != VK_SUCCESS) return 1;

    vk.DestroyInstance = (PFN_vkDestroyInstance)vk.gipa(inst, "vkDestroyInstance");
    vk.EnumeratePhysicalDevices = (PFN_vkEnumeratePhysicalDevices)vk.gipa(inst, "vkEnumeratePhysicalDevices");
    vk.GetPhysicalDeviceProperties = (PFN_vkGetPhysicalDeviceProperties)vk.gipa(inst, "vkGetPhysicalDeviceProperties");
    vk.GetPhysicalDeviceProperties2 = (PFN_vkGetPhysicalDeviceProperties2)vk.gipa(inst, "vkGetPhysicalDeviceProperties2");
    vk.GetPhysicalDeviceQueueFamilyProperties = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)vk.gipa(inst, "vkGetPhysicalDeviceQueueFamilyProperties");
    vk.CreateMetalSurfaceEXT = (PFN_vkCreateMetalSurfaceEXT)vk.gipa(inst, "vkCreateMetalSurfaceEXT");
    vk.DestroySurfaceKHR = (PFN_vkDestroySurfaceKHR)vk.gipa(inst, "vkDestroySurfaceKHR");
    vk.CreateDevice = (PFN_vkCreateDevice)vk.gipa(inst, "vkCreateDevice");
    vk.GetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)vk.gipa(inst, "vkGetDeviceProcAddr");

    using GetStatsFn = void (*)(TesseraPostStats *);
    const char *ldir = getenv("VK_ADD_LAYER_PATH");
    std::string lpath = std::string(ldir && *ldir ? ldir : "build") + "/libtessera_vk.dylib";
    void *layer_so = dlopen(lpath.c_str(), RTLD_NOLOAD | RTLD_LOCAL);
    auto get_last_stats = layer_so ? (GetStatsFn)dlsym(layer_so, "tessera_vk_get_last_stats") : nullptr;
    CHECK(get_last_stats != nullptr, "Test 1c: tessera_vk_get_last_stats resolved via RTLD_NOLOAD (%s)", lpath.c_str());

    uint32_t n_pd = 0;
    vk.EnumeratePhysicalDevices(inst, &n_pd, nullptr);
    std::vector<VkPhysicalDevice> pds(n_pd);
    vk.EnumeratePhysicalDevices(inst, &n_pd, pds.data());
    CHECK(n_pd >= 1, "Found %u Vulkan physical device(s)", n_pd);
    VkPhysicalDevice pd = pds[0];

    VkPhysicalDeviceProperties p1 = {};
    vk.GetPhysicalDeviceProperties(pd, &p1);
    VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, nullptr, {}};
    vk.GetPhysicalDeviceProperties2(pd, &p2);
    CHECK(!strcmp(p1.deviceName, "Apple M1 Pro (16-Core GPU)") && !strcmp(p2.properties.deviceName, "Apple M1 Pro (16-Core GPU)"),
          "Test 1d: GPU name override applied to Properties1 & Properties2 (\"%s\", vendor=0x%04x)",
          p1.deviceName, p1.vendorID);

    CHECK(qos_class_self() == QOS_CLASS_USER_INTERACTIVE,
          "Test 2: P-core QoS steering promoted init thread to USER_INTERACTIVE (qos=0x%x)", (unsigned)qos_class_self());

    uint32_t n_qf = 0;
    vk.GetPhysicalDeviceQueueFamilyProperties(pd, &n_qf, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(n_qf);
    vk.GetPhysicalDeviceQueueFamilyProperties(pd, &n_qf, qfs.data());
    uint32_t qf = 0;
    for (uint32_t i = 0; i < n_qf; i++)
      if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { qf = i; break; }

    auto make_device = [&]() -> VkDevice {
      float prio = 1.0f;
      VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, qf, 1, &prio};
      const char *dexts[] = {"VK_KHR_swapchain"};
      VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &qci, 0, nullptr, 1, dexts, nullptr};
      VkDevice dev = nullptr;
      VkResult dr = vk.CreateDevice(pd, &dci, nullptr, &dev);
      return dr == VK_SUCCESS ? dev : nullptr;
    };

    {
      VkDevice d1 = make_device();
      DevApi da = load_dev_api(vk, d1);
      VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
                                       sizeof(kNoopComputeSpv), kNoopComputeSpv};
      VkShaderModule sm = nullptr;
      da.CreateShaderModule(d1, &smci, nullptr, &sm);
      VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 0, nullptr, 0, nullptr};
      VkPipelineLayout pl = nullptr;
      da.CreatePipelineLayout(d1, &plci, nullptr, &pl);
      VkComputePipelineCreateInfo cpci = {
          VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
          {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", nullptr},
          pl, nullptr, -1};
      VkPipeline pipe = nullptr;
      VkResult pr = da.CreateComputePipelines(d1, nullptr, 1, &cpci, nullptr, &pipe);
      da.DestroyPipeline(d1, pipe, nullptr);
      da.DestroyPipelineLayout(d1, pl, nullptr);
      da.DestroyShaderModule(d1, sm, nullptr);
      da.DestroyDevice(d1, nullptr);

      size_t saved_bytes = find_cache_file_size(tmp_cache_dir);
      CHECK(pr == VK_SUCCESS && saved_bytes > 0,
            "Test 3a: persistent disk VkPipelineCache saved %zu bytes (app passed VK_NULL_HANDLE)", saved_bytes);

      VkDevice d2 = make_device();
      DevApi da2 = load_dev_api(vk, d2);
      da2.CreateShaderModule(d2, &smci, nullptr, &sm);
      da2.CreatePipelineLayout(d2, &plci, nullptr, &pl);
      cpci.stage.module = sm;
      cpci.layout = pl;
      VkResult pr2 = da2.CreateComputePipelines(d2, nullptr, 1, &cpci, nullptr, &pipe);
      da2.DestroyPipeline(d2, pipe, nullptr);
      da2.DestroyPipelineLayout(d2, pl, nullptr);
      da2.DestroyShaderModule(d2, sm, nullptr);
      da2.DestroyDevice(d2, nullptr);
      CHECK(pr2 == VK_SUCCESS, "Test 3b: persistent disk VkPipelineCache reloaded cleanly on 2nd device");
    }

    NSWindow *win = [[NSWindow alloc] initWithContentRect:NSMakeRect(60, 60, 1280, 960)
                                                styleMask:NSWindowStyleMaskTitled
                                                  backing:NSBackingStoreBuffered
                                                    defer:NO];
    win.releasedWhenClosed = NO;
    NSView *view = win.contentView;
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.bounds = CGRectMake(0, 0, 1280, 960);
    layer.contentsScale = 1.0;
    layer.drawableSize = CGSizeMake(1280, 960);
    view.wantsLayer = YES;
    view.layer = layer;
    [win orderFront:nil];

    VkMetalSurfaceCreateInfoEXT sci_mtl = {VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT, nullptr, 0,
                                           (__bridge const void *)layer};
    VkSurfaceKHR surf = nullptr;
    r = vk.CreateMetalSurfaceEXT(inst, &sci_mtl, nullptr, &surf);
    CHECK(r == VK_SUCCESS && surf != nullptr, "Created VK_EXT_metal_surface on CAMetalLayer");

    VkDevice dev = make_device();
    DevApi da = load_dev_api(vk, dev);
    VkQueue queue = nullptr;
    da.GetDeviceQueue(dev, qf, 0, &queue);

    {
      setenv("TESSERA_VK_POST", "1", 1);
      setenv("TESSERA_VK_UPSCALE", "1", 1);
      setenv("TESSERA_VK_SR", "1", 1);
      setenv("TESSERA_VK_AA", "0.75", 1);
      setenv("TESSERA_VK_HDR", "0", 1);
      setenv("TESSERA_VK_FG", "0", 1);
      setenv("TESSERA_VK_PROBE", "1", 1);
      setenv("TESSERA_VK_TEST_STALL_MS", "0", 1);

      VkSwapchainCreateInfoKHR swci = {
          VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, nullptr, 0, surf, 3,
          VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, {640, 480}, 1,
          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
          VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
          VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_PRESENT_MODE_FIFO_KHR, VK_TRUE, nullptr};
      VkSwapchainKHR sc = nullptr;
      VkResult sr = da.CreateSwapchainKHR(dev, &swci, nullptr, &sc);
      const float col[4] = {0.25f, 0.50f, 0.75f, 1.0f};
      if (sr == VK_SUCCESS) {
        run_present_frames(da, dev, queue, qf, sc, 4, col, false);
        da.DestroySwapchainKHR(dev, sc, nullptr);
      }
      TesseraPostStats st = {};
      if (get_last_stats) get_last_stats(&st);
      uint8_t pr = st.last_probe_rgba & 0xff, pg = (st.last_probe_rgba >> 8) & 0xff, pb = (st.last_probe_rgba >> 16) & 0xff;
      CHECK(sr == VK_SUCCESS && st.upscaled_frames >= 4 && st.aa_frames >= 4 &&
            st.last_input_w == 640 && st.last_output_w == 1280 && st.last_output_h == 960 &&
            abs((int)pr - 64) <= 6 && abs((int)pg - 128) <= 6 && abs((int)pb - 191) <= 6,
            "Test 4: FXAA + MTL4FXSpatialScaler + DXM-SR %ux%u -> %ux%u (up=%llu aa=%llu probe RGBA=%u,%u,%u)",
            st.last_input_w, st.last_input_h, st.last_output_w, st.last_output_h,
            (unsigned long long)st.upscaled_frames, (unsigned long long)st.aa_frames, pr, pg, pb);
    }

    {
      setenv("TESSERA_VK_UPSCALE", "0", 1);
      setenv("TESSERA_VK_AA", "0", 1);
      setenv("TESSERA_VK_HDR", "1", 1);
      setenv("TESSERA_VK_PROBE", "1", 1);

      VkSwapchainCreateInfoKHR swci = {
          VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, nullptr, 0, surf, 3,
          VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT, {640, 480}, 1,
          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
          VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
          VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_PRESENT_MODE_FIFO_KHR, VK_TRUE, nullptr};
      VkSwapchainKHR sc = nullptr;
      VkResult sr = da.CreateSwapchainKHR(dev, &swci, nullptr, &sc);
      const float pq_203nits[4] = {0.58f, 0.58f, 0.58f, 1.0f};
      if (sr == VK_SUCCESS) {
        run_present_frames(da, dev, queue, qf, sc, 3, pq_203nits, false);
      }
      bool edr_layer_ok = (layer.pixelFormat == MTLPixelFormatRGBA16Float && layer.wantsExtendedDynamicRangeContent);
      if (sc) da.DestroySwapchainKHR(dev, sc, nullptr);
      TesseraPostStats st = {};
      if (get_last_stats) get_last_stats(&st);
      CHECK(sr == VK_SUCCESS && edr_layer_ok && st.hdr_frames >= 3 &&
            st.last_probe_linear[0] > 0.7f && st.last_probe_linear[0] < 1.5f,
            "Test 5: HDR10 PQ -> Extended Linear EDR (hdr=%llu fmt=%lu edr=%d linear=%.3f,%.3f,%.3f)",
            (unsigned long long)st.hdr_frames, (unsigned long)layer.pixelFormat, (int)edr_layer_ok,
            st.last_probe_linear[0], st.last_probe_linear[1], st.last_probe_linear[2]);
    }

    {
      setenv("TESSERA_VK_HDR", "0", 1);
      setenv("TESSERA_VK_UPSCALE", "0", 1);
      setenv("TESSERA_VK_AA", "0", 1);
      setenv("TESSERA_VK_FG", "0", 1);
      setenv("TESSERA_VK_PROBE", "1", 1);
      setenv("TESSERA_VK_TEST_STALL_MS", "100", 1);

      VkSwapchainCreateInfoKHR swci = {
          VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, nullptr, 0, surf, 3,
          VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, {640, 480}, 1,
          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
          VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
          VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_PRESENT_MODE_FIFO_KHR, VK_TRUE, nullptr};
      VkSwapchainKHR sc = nullptr;
      VkResult sr = da.CreateSwapchainKHR(dev, &swci, nullptr, &sc);
      const float green[4] = {0.10f, 0.80f, 0.20f, 1.0f};
      if (sr == VK_SUCCESS) {
        run_present_frames(da, dev, queue, qf, sc, 4, green, false);
        da.DestroySwapchainKHR(dev, sc, nullptr);
      }
      TesseraPostStats st = {};
      if (get_last_stats) get_last_stats(&st);
      uint8_t pr = st.last_probe_rgba & 0xff, pg = (st.last_probe_rgba >> 8) & 0xff, pb = (st.last_probe_rgba >> 16) & 0xff;
      CHECK(sr == VK_SUCCESS && st.watchdog_recoveries >= 1 && st.presented_frames >= 4 &&
            abs((int)pr - 26) <= 4 && abs((int)pg - 204) <= 4 && abs((int)pb - 51) <= 4,
            "Test 6a: Present Watchdog recovered from 100ms stall (recoveries=%llu frames=%llu post-recovery RGBA=%u,%u,%u)",
            (unsigned long long)st.watchdog_recoveries, (unsigned long long)st.presented_frames, pr, pg, pb);
    }

    {
      setenv("TESSERA_VK_TEST_STALL_MS", "0", 1);
      setenv("TESSERA_VK_FG", "1", 1);
      setenv("TESSERA_VK_FG_MODE", "2", 1);
      setenv("TESSERA_VK_FG_ENGINE", "next", 1);
      setenv("TESSERA_VK_PROBE", "0", 1);
      VkSwapchainCreateInfoKHR swci = {
          VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, nullptr, 0, surf, 3,
          VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, {640, 480}, 1,
          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
          VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
          VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_PRESENT_MODE_FIFO_KHR, VK_TRUE, nullptr};
      VkSwapchainKHR sc = nullptr;
      VkResult sr = da.CreateSwapchainKHR(dev, &swci, nullptr, &sc);
      const float col[4] = {0.20f, 0.40f, 0.60f, 1.0f};
      if (sr == VK_SUCCESS) {
        run_present_frames(da, dev, queue, qf, sc, 8, col, true);
        da.DestroySwapchainKHR(dev, sc, nullptr);
      }
      TesseraPostStats st = {};
      if (get_last_stats) get_last_stats(&st);
      CHECK(sr == VK_SUCCESS && st.fg_generated_frames >= 4,
            "Test 6b: DXM-FG Next v3.2 2x (built-in) generated %llu frames over %llu real frames",
            (unsigned long long)st.fg_generated_frames, (unsigned long long)st.presented_frames);
    }

    {
      std::string anr_manifest = std::string(getenv("HOME")) + "/projects/protium-release/anr_runtime_v20/manifest.json";
      if (access(anr_manifest.c_str(), R_OK) == 0) {
        setenv("TESSERA_VK_FG", "1", 1);
        setenv("TESSERA_VK_FG_MODE", "2", 1);
        setenv("TESSERA_VK_FG_ENGINE", "anr", 1);
        VkSwapchainCreateInfoKHR swci = {
            VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, nullptr, 0, surf, 3,
            VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, {640, 480}, 1,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
            VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_PRESENT_MODE_FIFO_KHR, VK_TRUE, nullptr};
        VkSwapchainKHR sc = nullptr;
        VkResult sr = da.CreateSwapchainKHR(dev, &swci, nullptr, &sc);
        const float col[4] = {0.25f, 0.35f, 0.55f, 1.0f};
        if (sr == VK_SUCCESS) {
          run_present_frames(da, dev, queue, qf, sc, 6, col, true);
          da.DestroySwapchainKHR(dev, sc, nullptr);
        }
        TesseraPostStats st = {};
        if (get_last_stats) get_last_stats(&st);
        CHECK(sr == VK_SUCCESS && st.fg_generated_frames >= 2,
              "Test 6c: Legacy ANR FG-V.B20 2x fallback generated %llu frames over %llu real frames",
              (unsigned long long)st.fg_generated_frames, (unsigned long long)st.presented_frames);
      } else {
        printf("SKIP: Test 6c (legacy ANR runtime not found at %s)\n", anr_manifest.c_str());
      }
    }

    da.DestroyDevice(dev, nullptr);
    vk.DestroySurfaceKHR(inst, surf, nullptr);
    vk.DestroyInstance(inst, nullptr);
    [win close];
    rm_cache_dir(tmp_cache_dir);

    printf("m4_vk_test finished: %d failure(s)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
  }
}
