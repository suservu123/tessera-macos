#include "vk_cache.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace tessera_vk {

namespace {

bool cache_enabled() {
  const char *v = getenv("TESSERA_VK_CACHE");
  return !v || atoi(v) != 0;
}

bool log_enabled() {
  const char *v = getenv("TESSERA_VK_LOG");
  return v && atoi(v) != 0;
}

uint64_t fnv1a64(const void *data, size_t len) {
  const uint8_t *p = (const uint8_t *)data;
  uint64_t h = 14695981039346656037ULL;
  for (size_t i = 0; i < len; i++) {
    h ^= p[i];
    h *= 1099511628211ULL;
  }
  return h;
}

void mkdir_p(const std::string &path) {
  std::string cur;
  for (size_t i = 0; i < path.size(); i++) {
    cur.push_back(path[i]);
    if (path[i] == '/' && cur.size() > 1) mkdir(cur.c_str(), 0755);
  }
  mkdir(path.c_str(), 0755);
}

std::string build_cache_path(const char *app_name, const uint8_t uuid[16]) {
  const char *dir_env = getenv("TESSERA_VK_CACHE_DIR");
  std::string dir;
  if (dir_env && *dir_env) {
    dir = dir_env;
  } else {
    const char *home = getenv("HOME");
    dir = std::string(home ? home : "/tmp") + "/Library/Caches/tessera-vk";
  }
  mkdir_p(dir);

  const char *prog = (app_name && *app_name) ? app_name : getprogname();
  if (!prog || !*prog) prog = "vulkan_app";
  const uint64_t app_h = fnv1a64(prog, strlen(prog));
  char uuid_hex[33];
  for (int i = 0; i < 16; i++) snprintf(uuid_hex + i * 2, 3, "%02x", uuid[i]);
  char fname[128];
  snprintf(fname, sizeof(fname), "/vkcache_%016llx_%s.bin", (unsigned long long)app_h, uuid_hex);
  return dir + fname;
}

std::vector<uint8_t> read_file_bytes(const std::string &path) {
  FILE *f = fopen(path.c_str(), "rb");
  if (!f) return {};
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  if (sz <= 0 || sz > 256L * 1024L * 1024L) {
    fclose(f);
    return {};
  }
  rewind(f);
  std::vector<uint8_t> buf((size_t)sz);
  size_t n = fread(buf.data(), 1, (size_t)sz, f);
  fclose(f);
  buf.resize(n);
  return buf;
}

bool write_file_atomic(const std::string &path, const void *data, size_t size) {
  std::string tmp = path + ".tmp." + std::to_string((long)getpid());
  FILE *f = fopen(tmp.c_str(), "wb");
  if (!f) return false;
  bool ok = (fwrite(data, 1, size, f) == size) && (fflush(f) == 0);
  ok &= (fclose(f) == 0);
  if (!ok) {
    unlink(tmp.c_str());
    return false;
  }
  if (rename(tmp.c_str(), path.c_str()) != 0) {
    unlink(tmp.c_str());
    return false;
  }
  return true;
}

}

struct DiskPipelineCache {
  VkDevice device = nullptr;
  VkPipelineCache handle = nullptr;
  std::string path;
  size_t last_saved_size = 0;
  uint64_t pipelines_created = 0;
  uint64_t pipelines_since_flush = 0;
  std::atomic<bool> flush_in_flight{false};
  PFN_vkCreatePipelineCache create_fn = nullptr;
  PFN_vkDestroyPipelineCache destroy_fn = nullptr;
  PFN_vkGetPipelineCacheData get_data_fn = nullptr;
  PFN_vkMergePipelineCaches merge_fn = nullptr;
  std::mutex lock;
};

DiskPipelineCache *disk_cache_create(VkDevice device, const char *app_name, const uint8_t driver_uuid[16],
                                     PFN_vkCreatePipelineCache create_fn, PFN_vkDestroyPipelineCache destroy_fn,
                                     PFN_vkGetPipelineCacheData get_data_fn, PFN_vkMergePipelineCaches merge_fn) {
  if (!cache_enabled() || !device || !create_fn || !destroy_fn || !get_data_fn) return nullptr;
  auto *c = new DiskPipelineCache();
  c->device = device;
  c->path = build_cache_path(app_name, driver_uuid);
  c->create_fn = create_fn;
  c->destroy_fn = destroy_fn;
  c->get_data_fn = get_data_fn;
  c->merge_fn = merge_fn;

  std::vector<uint8_t> init_data = read_file_bytes(c->path);
  VkPipelineCacheCreateInfo ci = {
      VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, nullptr, 0, init_data.size(),
      init_data.empty() ? nullptr : init_data.data(),
  };
  VkResult r = create_fn(device, &ci, nullptr, &c->handle);
  if (r != VK_SUCCESS && !init_data.empty()) {

    ci.initialDataSize = 0;
    ci.pInitialData = nullptr;
    r = create_fn(device, &ci, nullptr, &c->handle);
    init_data.clear();
  }
  if (r != VK_SUCCESS || !c->handle) {
    delete c;
    return nullptr;
  }
  c->last_saved_size = init_data.size();
  if (log_enabled()) {
    fprintf(stderr, "[tessera-vk] disk pipeline cache ready: %s (loaded %zu bytes)\n", c->path.c_str(),
            init_data.size());
  }
  return c;
}

VkPipelineCache disk_cache_resolve(DiskPipelineCache *cache, VkPipelineCache app_cache) {
  if (!cache || !cache->handle) return app_cache;
  return app_cache ? app_cache : cache->handle;
}

void disk_cache_note_pipelines(DiskPipelineCache *cache, VkPipelineCache app_cache, uint32_t count) {
  if (!cache || !cache->handle) return;
  std::lock_guard<std::mutex> g(cache->lock);
  if (app_cache && app_cache != cache->handle && cache->merge_fn) {
    cache->merge_fn(cache->device, cache->handle, 1, &app_cache);
  }
  cache->pipelines_created += count;
  cache->pipelines_since_flush += count;

  if (cache->pipelines_since_flush >= 64 && !cache->flush_in_flight.exchange(true, std::memory_order_acq_rel)) {
    cache->pipelines_since_flush = 0;
    size_t sz = 0;
    if (cache->get_data_fn(cache->device, cache->handle, &sz, nullptr) == VK_SUCCESS && sz > cache->last_saved_size) {
      auto buf = std::make_shared<std::vector<uint8_t>>(sz);
      if (cache->get_data_fn(cache->device, cache->handle, &sz, buf->data()) == VK_SUCCESS && sz > 0) {
        buf->resize(sz);
        cache->last_saved_size = sz;
        std::string path = cache->path;
        auto flag = &cache->flush_in_flight;
        const char *ec_env = getenv("D3D12MTL_ECORE_HOUSEKEEPING");
        qos_class_t io_qos = (ec_env && ec_env[0] == '0') ? QOS_CLASS_UTILITY : QOS_CLASS_BACKGROUND;
        dispatch_async(dispatch_get_global_queue(io_qos, 0), ^{
          write_file_atomic(path, buf->data(), buf->size());
          flag->store(false, std::memory_order_release);
        });
        return;
      }
    }
    cache->flush_in_flight.store(false, std::memory_order_release);
  }
}

void disk_cache_flush_and_destroy(DiskPipelineCache *cache) {
  if (!cache) return;
  {
    std::lock_guard<std::mutex> g(cache->lock);
    if (cache->handle && cache->get_data_fn) {
      size_t sz = 0;
      if (cache->get_data_fn(cache->device, cache->handle, &sz, nullptr) == VK_SUCCESS && sz > 0 &&
          (sz != cache->last_saved_size || cache->pipelines_created > 0)) {
        std::vector<uint8_t> buf(sz);
        if (cache->get_data_fn(cache->device, cache->handle, &sz, buf.data()) == VK_SUCCESS && sz > 0) {
          if (write_file_atomic(cache->path, buf.data(), sz)) {
            cache->last_saved_size = sz;
            if (log_enabled()) {
              fprintf(stderr, "[tessera-vk] disk pipeline cache saved: %s (%zu bytes, %llu pipelines)\n",
                      cache->path.c_str(), sz, (unsigned long long)cache->pipelines_created);
            }
          }
        }
      }
      cache->destroy_fn(cache->device, cache->handle, nullptr);
      cache->handle = nullptr;
    }
  }
  delete cache;
}

}
