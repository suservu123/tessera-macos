#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <string.h>
#define WINEMETAL_API
#include "../winemetal_thunks.h"
#include "winemetal_metal4.h"

typedef int NTSTATUS;
#define STATUS_SUCCESS 0

typedef void *(*fn_interop_lookup_t)(const char *);
typedef void (*fn_interop_unreg_t)(const char *);

static void *find_d3d12_sym(const char *sym) {
  void *p = dlsym(RTLD_DEFAULT, sym);
  if (p) return p;
  uint32_t n = _dyld_image_count();
  for (uint32_t i = 0; i < n; i++) {
    const char *img = _dyld_get_image_name(i);
    if (!img || !strstr(img, "d3d12.so")) continue;
    void *h = dlopen(img, RTLD_NOLOAD | RTLD_NOW);
    if (!h) continue;
    p = dlsym(h, sym);
    if (p) return p;
  }
  return NULL;
}

NTSTATUS _WMTInterop_lookupTexture(void *obj) {
  struct unixcall_interop_lookup_texture *params = obj;
  params->ret = 0;
  const char *name = (const char *)params->name.ptr;
  if (!name || !*name) return STATUS_SUCCESS;
  fn_interop_lookup_t lkp = (fn_interop_lookup_t)find_d3d12_sym("tessera_interop_lookup_texture");
  fn_interop_unreg_t unreg = (fn_interop_unreg_t)find_d3d12_sym("tessera_interop_unregister_texture");
  if (!lkp) return STATUS_SUCCESS;
  id<MTLTexture> tex = (id<MTLTexture>)lkp(name);
  if (unreg) unreg(name);
  if (!tex) return STATUS_SUCCESS;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  if (device) d3d11_m4_register(device, tex);
  struct WMTTextureInfo *info = (struct WMTTextureInfo *)params->info.ptr;
  if (info) {
    info->pixel_format = (enum WMTPixelFormat)[tex pixelFormat];
    info->width = (uint32_t)[tex width];
    info->height = (uint32_t)[tex height];
    info->depth = (uint32_t)[tex depth];
    info->array_length = (uint32_t)[tex arrayLength];
    info->type = (enum WMTTextureType)[tex textureType];
    info->mipmap_level_count = (uint32_t)[tex mipmapLevelCount];
    info->sample_count = (uint32_t)[tex sampleCount];
    info->usage = (enum WMTTextureUsage)[tex usage];
    info->options = (enum WMTResourceOptions)[tex resourceOptions];
    info->mach_port = 0;
    info->gpu_resource_id = [tex gpuResourceID]._impl;
  }
  params->ret = (obj_handle_t)tex;
  return STATUS_SUCCESS;
}

NTSTATUS _WMTInterop_lookupBuffer(void *obj) {
  struct unixcall_interop_lookup_buffer *params = obj;
  params->ret = 0;
  const char *name = (const char *)params->name.ptr;
  if (!name || !*name) return STATUS_SUCCESS;
  fn_interop_lookup_t lkp = (fn_interop_lookup_t)find_d3d12_sym("tessera_interop_lookup_buffer");
  fn_interop_unreg_t unreg = (fn_interop_unreg_t)find_d3d12_sym("tessera_interop_unregister_buffer");
  if (!lkp) return STATUS_SUCCESS;
  id<MTLBuffer> buf = (id<MTLBuffer>)lkp(name);
  if (unreg) unreg(name);
  if (!buf) return STATUS_SUCCESS;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  if (device) d3d11_m4_register(device, buf);
  struct WMTBufferInfo *info = (struct WMTBufferInfo *)params->info.ptr;
  if (info) {
    info->length = (uint64_t)[buf length];
    info->options = (enum WMTResourceOptions)[buf resourceOptions];
    info->memory.ptr = [buf storageMode] == MTLStorageModePrivate ? NULL : [buf contents];
    info->gpu_address = [buf gpuAddress];
  }
  params->ret = (obj_handle_t)buf;
  return STATUS_SUCCESS;
}

NTSTATUS _WMTInterop_lookupEvent(void *obj) {
  struct unixcall_interop_lookup_event *params = obj;
  params->ret = 0;
  const char *name = (const char *)params->name.ptr;
  if (!name || !*name) return STATUS_SUCCESS;
  fn_interop_lookup_t lkp = (fn_interop_lookup_t)find_d3d12_sym("tessera_interop_lookup_event");
  fn_interop_unreg_t unreg = (fn_interop_unreg_t)find_d3d12_sym("tessera_interop_unregister_event");
  if (!lkp) return STATUS_SUCCESS;
  id<MTLSharedEvent> ev = (id<MTLSharedEvent>)lkp(name);
  if (unreg) unreg(name);
  params->ret = (obj_handle_t)ev;
  return STATUS_SUCCESS;
}
