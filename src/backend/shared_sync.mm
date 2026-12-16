#include "shared_sync.hpp"
#include "../common/metal_interop.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mach/mach.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <unistd.h>

extern "C" {
typedef char name_t[128];
extern kern_return_t bootstrap_register2(mach_port_t bp, name_t service_name, mach_port_t sp, int flags);
extern kern_return_t bootstrap_look_up(mach_port_t bp, const name_t service_name, mach_port_t *sp);
}

@protocol D3D12MTLDeviceSPI <MTLDevice>
- (id<MTLSharedEvent>)newSharedEventWithMachPort:(mach_port_t)machPort;
@end

@interface MTLSharedEventHandle (D3D12MTLPrivate)
- (mach_port_t)eventPort;
@end

@interface MTLSharedTextureHandle (D3D12MTLPrivate)
- (instancetype)initWithMachPort:(mach_port_t)port;
- (mach_port_t)createMachPort;
@end

namespace d3d12mtl::backend {

namespace {

std::mutex g_sh_mu;
std::unordered_set<d3dmtl_handle> g_sh_handles;
std::unordered_map<const void *, uint32_t> g_sh_objs;
std::unordered_map<d3dmtl_handle, std::string> g_sh_names;
std::unordered_map<d3dmtl_handle, std::string> g_sh_tex_names;
std::unordered_map<d3dmtl_handle, mach_port_t> g_sh_tex_ports;
std::atomic<uint64_t> g_sh_seq{1};

}

void shared_event_mark(d3dmtl_handle h, id<MTLSharedEvent> ev) {
  std::lock_guard<std::mutex> lk(g_sh_mu);
  if (h) g_sh_handles.insert(h);
  if (ev) g_sh_objs[(__bridge const void *)ev]++;
}

bool shared_event_is_shared(d3dmtl_handle h) {
  if (!h) return false;
  std::lock_guard<std::mutex> lk(g_sh_mu);
  return g_sh_handles.count(h) != 0;
}

bool shared_event_is_shared_obj(id<MTLSharedEvent> ev) {
  if (!ev) return false;
  std::lock_guard<std::mutex> lk(g_sh_mu);
  return g_sh_objs.count((__bridge const void *)ev) != 0;
}

void shared_event_on_destroy(d3dmtl_handle h, id<MTLSharedEvent> ev) {
  std::string reg_name;
  {
    std::lock_guard<std::mutex> lk(g_sh_mu);
    if (h) {
      g_sh_handles.erase(h);
      auto nit = g_sh_names.find(h);
      if (nit != g_sh_names.end()) {
        reg_name = std::move(nit->second);
        g_sh_names.erase(nit);
      }
    }
    if (ev) {
      auto it = g_sh_objs.find((__bridge const void *)ev);
      if (it != g_sh_objs.end()) {
        if (it->second <= 1u) g_sh_objs.erase(it);
        else it->second--;
      }
    }
  }
  if (!reg_name.empty()) tessera_interop_unregister_event(reg_name.c_str());
}

uint32_t shared_event_export(Device *d, d3dmtl_shared_event_export *a, id<MTLSharedEvent> ev) {
  if (!d || !a || !ev) return D3DMTL_E_INVALIDARG;
  {
    std::lock_guard<std::mutex> lk(g_sh_mu);
    auto it = g_sh_names.find(a->event);
    if (it != g_sh_names.end()) {
      std::memset(a->name, 0, sizeof(a->name));
      std::snprintf(a->name, 54, "%s", it->second.c_str());
      return D3DMTL_OK;
    }
  }
  MTLSharedEventHandle *handle = [ev newSharedEventHandle];
  if (!handle) return D3DMTL_E_FAIL;
  mach_port_t port = [handle eventPort];
  if (port == MACH_PORT_NULL) return D3DMTL_E_FAIL;
  if (mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, 1) != KERN_SUCCESS) return D3DMTL_E_FAIL;

  char nm[54] = {};
  uint64_t seq = g_sh_seq.fetch_add(1, std::memory_order_relaxed);
  std::snprintf(nm, sizeof(nm), "dxmt.d3d12.ev.%08x.%012llx", (unsigned)getpid(), (unsigned long long)seq);

  mach_port_t bp = MACH_PORT_NULL;
  if (task_get_bootstrap_port(mach_task_self(), &bp) != KERN_SUCCESS) {
    mach_port_deallocate(mach_task_self(), port);
    return D3DMTL_E_FAIL;
  }
  name_t sname = {};
  std::snprintf(sname, sizeof(sname), "%s", nm);
  kern_return_t kr = bootstrap_register2(bp, sname, port, 0);
  mach_port_deallocate(mach_task_self(), bp);
  if (kr != KERN_SUCCESS) {
    mach_port_deallocate(mach_task_self(), port);
    return D3DMTL_E_FAIL;
  }

  {
    std::lock_guard<std::mutex> lk(g_sh_mu);
    g_sh_handles.insert(a->event);
    g_sh_objs[(__bridge const void *)ev]++;
    g_sh_names[a->event] = nm;
  }
  tessera_interop_register_event(nm, (__bridge void *)ev);
  std::memset(a->name, 0, sizeof(a->name));
  std::memcpy(a->name, nm, sizeof(nm));
  return D3DMTL_OK;
}

uint32_t shared_event_open(Device *d, d3dmtl_shared_event_open *a, id<MTLSharedEvent> *out_ev) {
  if (!d || !a || !out_ev || !a->name[0]) return D3DMTL_E_INVALIDARG;
  if (void *raw = tessera_interop_lookup_event(a->name)) {
    id<MTLSharedEvent> ev = (__bridge_transfer id<MTLSharedEvent>)raw;
    *out_ev = ev;
    a->signaled_value = ev.signaledValue;
    return D3DMTL_OK;
  }
  mach_port_t bp = MACH_PORT_NULL;
  if (task_get_bootstrap_port(mach_task_self(), &bp) != KERN_SUCCESS) return D3DMTL_E_FAIL;
  name_t sname = {};
  std::snprintf(sname, sizeof(sname), "%.*s", 53, a->name);
  mach_port_t port = MACH_PORT_NULL;
  kern_return_t kr = bootstrap_look_up(bp, sname, &port);
  mach_port_deallocate(mach_task_self(), bp);
  if (kr != KERN_SUCCESS || port == MACH_PORT_NULL) return D3DMTL_E_INVALIDARG;

  id<D3D12MTLDeviceSPI> dev_spi = (id<D3D12MTLDeviceSPI>)d->mtl;
  id<MTLSharedEvent> ev = [dev_spi newSharedEventWithMachPort:port];
  mach_port_deallocate(mach_task_self(), port);
  if (!ev) return D3DMTL_E_FAIL;
  *out_ev = ev;
  a->signaled_value = ev.signaledValue;
  return D3DMTL_OK;
}

void shared_texture_on_destroy(d3dmtl_handle h) {
  if (!h) return;
  mach_port_t port = MACH_PORT_NULL;
  std::string reg_name;
  {
    std::lock_guard<std::mutex> lk(g_sh_mu);
    auto nit = g_sh_tex_names.find(h);
    if (nit != g_sh_tex_names.end()) {
      reg_name = std::move(nit->second);
      g_sh_tex_names.erase(nit);
    }
    auto it = g_sh_tex_ports.find(h);
    if (it != g_sh_tex_ports.end()) {
      port = it->second;
      g_sh_tex_ports.erase(it);
    }
  }
  if (!reg_name.empty()) tessera_interop_unregister_texture(reg_name.c_str());
  if (port != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), port);
}

uint32_t shared_texture_export(Device *d, d3dmtl_shared_texture_export *a, id<MTLTexture> tex) {
  if (!d || !a || !tex) return D3DMTL_E_INVALIDARG;
  {
    std::lock_guard<std::mutex> lk(g_sh_mu);
    auto it = g_sh_tex_names.find(a->texture);
    if (it != g_sh_tex_names.end()) {
      std::memset(a->name, 0, sizeof(a->name));
      std::snprintf(a->name, 54, "%s", it->second.c_str());
      return D3DMTL_OK;
    }
  }
  MTLSharedTextureHandle *handle = [tex newSharedTextureHandle];
  if (!handle) return D3DMTL_E_FAIL;
  mach_port_t port = [handle createMachPort];
  if (port == MACH_PORT_NULL) return D3DMTL_E_FAIL;

  char nm[54] = {};
  uint64_t seq = g_sh_seq.fetch_add(1, std::memory_order_relaxed);
  std::snprintf(nm, sizeof(nm), "dxmt.d3d12.tx.%08x.%012llx", (unsigned)getpid(), (unsigned long long)seq);

  mach_port_t bp = MACH_PORT_NULL;
  if (task_get_bootstrap_port(mach_task_self(), &bp) != KERN_SUCCESS) {
    mach_port_deallocate(mach_task_self(), port);
    return D3DMTL_E_FAIL;
  }
  name_t sname = {};
  std::snprintf(sname, sizeof(sname), "%s", nm);
  kern_return_t kr = bootstrap_register2(bp, sname, port, 0);
  mach_port_deallocate(mach_task_self(), bp);
  if (kr != KERN_SUCCESS) {
    mach_port_deallocate(mach_task_self(), port);
    return D3DMTL_E_FAIL;
  }

  {
    std::lock_guard<std::mutex> lk(g_sh_mu);
    g_sh_tex_names[a->texture] = nm;
    g_sh_tex_ports[a->texture] = port;
  }
  tessera_interop_register_texture(nm, (__bridge void *)tex);
  std::memset(a->name, 0, sizeof(a->name));
  std::memcpy(a->name, nm, sizeof(nm));
  return D3DMTL_OK;
}

uint32_t shared_texture_open(Device *d, d3dmtl_shared_texture_open *a, id<MTLTexture> *out_tex) {
  if (!d || !a || !out_tex || !a->name[0]) return D3DMTL_E_INVALIDARG;
  if (void *raw = tessera_interop_lookup_texture(a->name)) {
    id<MTLTexture> tex = (__bridge_transfer id<MTLTexture>)raw;
    d->add(tex);
    *out_tex = tex;
    a->resource_id = tex.gpuResourceID._impl;
    a->pixel_format = (uint32_t)tex.pixelFormat;
    a->texture_type = (uint32_t)tex.textureType;
    a->width = (uint32_t)tex.width;
    a->height = (uint32_t)tex.height;
    a->depth = (uint32_t)tex.depth;
    a->array_length = (uint32_t)tex.arrayLength;
    a->mip_levels = (uint32_t)tex.mipmapLevelCount;
    a->sample_count = (uint32_t)tex.sampleCount;
    return D3DMTL_OK;
  }
  mach_port_t bp = MACH_PORT_NULL;
  if (task_get_bootstrap_port(mach_task_self(), &bp) != KERN_SUCCESS) return D3DMTL_E_FAIL;
  name_t sname = {};
  std::snprintf(sname, sizeof(sname), "%.*s", 53, a->name);
  mach_port_t port = MACH_PORT_NULL;
  kern_return_t kr = bootstrap_look_up(bp, sname, &port);
  mach_port_deallocate(mach_task_self(), bp);
  if (kr != KERN_SUCCESS || port == MACH_PORT_NULL) return D3DMTL_E_INVALIDARG;

  MTLSharedTextureHandle *handle = [[MTLSharedTextureHandle alloc] initWithMachPort:port];
  id<MTLTexture> tex = handle ? [d->mtl newSharedTextureWithHandle:handle] : nil;
  mach_port_deallocate(mach_task_self(), port);
  if (!tex) return D3DMTL_E_FAIL;
  d->add(tex);
  *out_tex = tex;
  a->resource_id = tex.gpuResourceID._impl;
  a->pixel_format = (uint32_t)tex.pixelFormat;
  a->texture_type = (uint32_t)tex.textureType;
  a->width = (uint32_t)tex.width;
  a->height = (uint32_t)tex.height;
  a->depth = (uint32_t)tex.depth;
  a->array_length = (uint32_t)tex.arrayLength;
  a->mip_levels = (uint32_t)tex.mipmapLevelCount;
  a->sample_count = (uint32_t)tex.sampleCount;
  return D3DMTL_OK;
}

uint32_t on12_export_resource(Device *d, d3dmtl_on12_export_resource *a, id obj) {
  if (!d || !a || !obj) return D3DMTL_E_INVALIDARG;
  char nm[54] = {};
  uint64_t seq = g_sh_seq.fetch_add(1, std::memory_order_relaxed);
  std::snprintf(nm, sizeof(nm), "on12.res.%08x.%012llx", (unsigned)getpid(), (unsigned long long)seq);
  if (a->is_buffer) {
    id<MTLBuffer> buf = (id<MTLBuffer>)obj;
    a->length = (uint64_t)buf.length;
    tessera_interop_register_buffer(nm, (__bridge void *)buf);
  } else {
    id<MTLTexture> tex = (id<MTLTexture>)obj;
    a->length = 0;
    tessera_interop_register_texture(nm, (__bridge void *)tex);
  }
  std::memset(a->name, 0, sizeof(a->name));
  std::memcpy(a->name, nm, sizeof(nm));
  return D3DMTL_OK;
}

uint32_t on12_export_fence(Device *d, d3dmtl_on12_export_fence *a, id<MTLSharedEvent> ev) {
  if (!d || !a || !ev) return D3DMTL_E_INVALIDARG;
  char nm[54] = {};
  uint64_t seq = g_sh_seq.fetch_add(1, std::memory_order_relaxed);
  std::snprintf(nm, sizeof(nm), "on12.ev.%08x.%012llx", (unsigned)getpid(), (unsigned long long)seq);
  shared_event_mark(a->event, ev);
  tessera_interop_register_event(nm, (__bridge void *)ev);
  std::memset(a->name, 0, sizeof(a->name));
  std::memcpy(a->name, nm, sizeof(nm));
  return D3DMTL_OK;
}

}
