#pragma once

#include "vk_mini.h"

namespace tessera_vk {

struct DiskPipelineCache;

DiskPipelineCache *disk_cache_create(VkDevice device, const char *app_name, const uint8_t driver_uuid[16],
                                     PFN_vkCreatePipelineCache create_fn, PFN_vkDestroyPipelineCache destroy_fn,
                                     PFN_vkGetPipelineCacheData get_data_fn, PFN_vkMergePipelineCaches merge_fn);
VkPipelineCache disk_cache_resolve(DiskPipelineCache *cache, VkPipelineCache app_cache);
void disk_cache_note_pipelines(DiskPipelineCache *cache, VkPipelineCache app_cache, uint32_t count);
void disk_cache_flush_and_destroy(DiskPipelineCache *cache);

}
