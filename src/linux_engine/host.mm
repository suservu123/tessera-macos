// Tessera on the Linux engine: the host plugin (arm64 macOS). SPDX-License-Identifier: LGPL-2.1-or-later
//
// The Linux engine (voile-lkd: LKD + FEX's Darwin port) runs an x86-64 Linux Wine inside native macOS processes, so
// games whose Easy Anti-Cheat has a Linux module run with it on. There, our PE front end (d3d12.dll, x86-64) calls
// its unix library, d3d12.so for x86-64 Linux (src/linux_engine/guest.c), which hands every call to this plugin
// through one FEX thunk. fexdarwin-run loads the plugin at startup (FEXDARWIN_THUNKS) and calls
// fexdarwin_thunk_init; the plugin runs the Metal backend in the game's own process, on the calling thread.
//
// Guest address g is host address base + g. Calls carry guest pointers (command streams, shader bytecode, root
// signature tables): each call's struct is copied, its pointers translated, the backend called, and the struct copied
// back with the guest's pointers restored. Memory the PE side reads or writes (shared buffers) is mapped by guest.c
// and handed to the backend through d3d12mtl_host_hooks, so the cpu_address the backend hands back is a guest address.
#include "d3d12mtl_abi.h"

#include <CommonCrypto/CommonDigest.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <pthread.h>
#include <unordered_map>
#include <vector>

extern "C" uint32_t d3d12mtl_present_to_memory(uint64_t queue, uint64_t texture, void *mem, uint64_t size, uint32_t stride,
                                              uint32_t width, uint32_t height, uint32_t format, uint64_t *fence);
extern "C" uint32_t d3d12mtl_present_wait(uint64_t queue, uint64_t value);
extern "C" void d3d12mtl_present_forget(void *mem);

// fexdarwin-run's plugin interface (its fexdarwin_thunks.h, API version 1), declared here as the ABI facts it is.
extern "C" {
struct fexdarwin_thunk_api {
  uint32_t version;
  uint64_t guest_base;
  uint64_t window_size;
  int64_t (*guest_syscall)(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5);
};
struct fexdarwin_thunk_export {
  uint8_t sha256[32];
  void (*function)(uint64_t guest_args);
};
}

namespace {

fexdarwin_thunk_api g_api;

template <class T = void> T *host(uint64_t guest) { return guest ? (T *)(uintptr_t)(g_api.guest_base + guest) : nullptr; }
uint64_t hp(uint64_t guest) { return guest ? g_api.guest_base + guest : 0; } // a guest pointer field, as a host one

// Shared buffers live in guest memory, so the PE side reaches them. guest.c maps it (anonymous, one host page more
// than needed) before each shared BUFFER_CREATE and passes the mapping with the call; alloc_shared hands its 16 KiB
// aligned part to Metal (newBufferWithBytesNoCopy needs host-page alignment). Metal frees buffers on any thread, after
// the GPU is done with them, so freed mappings queue up here and guest.c unmaps them (tessera_reclaim_v1).
constexpr uint64_t kHostPage = 16384;
struct Mapping {
  uint64_t orig, len; // guest
};
thread_local Mapping t_prealloc{};
thread_local bool t_prealloc_used = false;
std::mutex g_maps_lock;
auto *g_maps = new std::unordered_map<uint64_t, Mapping>; // aligned guest address -> mapping
auto *g_freed = new std::vector<Mapping>;

void *alloc_shared(uint64_t size) {
  const Mapping m = t_prealloc;
  if (!m.orig || t_prealloc_used) return nullptr;
  const uint64_t aligned = (m.orig + kHostPage - 1) & ~(kHostPage - 1);
  if (aligned + size > m.orig + m.len) return nullptr;
  t_prealloc_used = true;
  std::lock_guard<std::mutex> l(g_maps_lock);
  (*g_maps)[aligned] = m;
  return host(aligned);
}
void free_shared(void *p, uint64_t) {
  const uint64_t aligned = (uintptr_t)p - g_api.guest_base;
  std::lock_guard<std::mutex> l(g_maps_lock);
  auto it = g_maps->find(aligned);
  if (it == g_maps->end()) return;
  g_freed->push_back(it->second);
  g_maps->erase(it);
}
uint64_t pe_address(const void *p) {
  const uint64_t h = (uintptr_t)p;
  return h >= g_api.guest_base && h - g_api.guest_base < g_api.window_size ? h - g_api.guest_base : 0;
}
const d3d12mtl_host_hooks g_hooks = {1, 16384, alloc_shared, free_shared, pe_address};

// Copy the guest's struct, let fix() translate its pointers, call, copy it back with the guest's pointers kept.
template <class T, class Fix> uint32_t call_copied(uint32_t code, uint64_t guest, Fix fix) {
  T *g = host<T>(guest);
  if (!g) return D3DMTL_E_INVALIDARG;
  T t;
  memcpy(&t, g, sizeof t);
  fix(t);
  const uint32_t r = d3d12mtl_backend_call(code, &t);
  T back;
  memcpy(&back, &t, sizeof back);
  fix.restore(back, *g);
  memcpy(g, &back, sizeof back);
  return r;
}

struct Submit {
  std::vector<d3dmtl_stream> streams;
  void operator()(d3dmtl_queue_submit &s) {
    const d3dmtl_stream *in = host<const d3dmtl_stream>(s.streams);
    streams.assign(in, in + s.count);
    for (auto &st : streams) st.data = hp(st.data);
    s.streams = (uintptr_t)streams.data();
  }
  void restore(d3dmtl_queue_submit &out, const d3dmtl_queue_submit &guest) { out.streams = guest.streams; }
};

struct RootSig {
  std::vector<d3dmtl_root_param> params;
  void operator()(d3dmtl_rootsig_create &r) {
    const d3dmtl_root_param *in = host<const d3dmtl_root_param>(r.params);
    if (in) params.assign(in, in + r.num_params);
    for (auto &p : params) p.ranges = hp(p.ranges);
    r.params = in ? (uintptr_t)params.data() : 0;
    r.static_samplers = hp(r.static_samplers);
  }
  void restore(d3dmtl_rootsig_create &out, const d3dmtl_rootsig_create &g) {
    out.params = g.params;
    out.static_samplers = g.static_samplers;
  }
};

struct GraphicsPso {
  void operator()(d3dmtl_graphics_pso_create &p) {
    p.vs = hp(p.vs);
    p.ps = hp(p.ps);
    p.gs = hp(p.gs);
    p.hs = hp(p.hs);
    p.ds = hp(p.ds);
    p.as = hp(p.as);
    p.ms = hp(p.ms);
    p.elements = hp(p.elements);
  }
  void restore(d3dmtl_graphics_pso_create &out, const d3dmtl_graphics_pso_create &g) {
    out.vs = g.vs;
    out.ps = g.ps;
    out.gs = g.gs;
    out.hs = g.hs;
    out.ds = g.ds;
    out.as = g.as;
    out.ms = g.ms;
    out.elements = g.elements;
  }
};

struct TileUpdate {
  void operator()(d3dmtl_tile_mapping_update &t) { t.ops = hp(t.ops); }
  void restore(d3dmtl_tile_mapping_update &out, const d3dmtl_tile_mapping_update &g) { out.ops = g.ops; }
};

struct TileCopy {
  void operator()(d3dmtl_tile_mapping_copy &t) { t.ops = hp(t.ops); }
  void restore(d3dmtl_tile_mapping_copy &out, const d3dmtl_tile_mapping_copy &g) { out.ops = g.ops; }
};

struct RtPrebuild {
  void operator()(d3dmtl_rt_prebuild_info &r) { r.geoms = hp(r.geoms); }
  void restore(d3dmtl_rt_prebuild_info &out, const d3dmtl_rt_prebuild_info &g) { out.geoms = g.geoms; }
};

struct ComputePso {
  void operator()(d3dmtl_compute_pso_create &p) { p.cs = hp(p.cs); }
  void restore(d3dmtl_compute_pso_create &out, const d3dmtl_compute_pso_create &g) { out.cs = g.cs; }
};

struct DeviceCreate {
  void operator()(d3dmtl_device_create &d) { d.exe_base = hp(d.exe_base); }
  void restore(d3dmtl_device_create &out, const d3dmtl_device_create &g) { out.exe_base = g.exe_base; }
};

struct TexSubresourceIO {
  void operator()(d3dmtl_texture_subresource_io &io) { io.data_ptr = hp(io.data_ptr); }
  void restore(d3dmtl_texture_subresource_io &out, const d3dmtl_texture_subresource_io &g) { out.data_ptr = g.data_ptr; }
};

uint32_t dispatch(uint32_t code, uint64_t guest) {
  switch (code) {
  case D3DMTL_CALL_QUEUE_SUBMIT: return call_copied<d3dmtl_queue_submit>(code, guest, Submit{});
  case D3DMTL_CALL_ROOTSIG_CREATE: return call_copied<d3dmtl_rootsig_create>(code, guest, RootSig{});
  case D3DMTL_CALL_PSO_CREATE_GRAPHICS: return call_copied<d3dmtl_graphics_pso_create>(code, guest, GraphicsPso{});
  case D3DMTL_CALL_PSO_CREATE_COMPUTE: return call_copied<d3dmtl_compute_pso_create>(code, guest, ComputePso{});
  case D3DMTL_CALL_UPDATE_TILE_MAPPINGS: return call_copied<d3dmtl_tile_mapping_update>(code, guest, TileUpdate{});
  case D3DMTL_CALL_COPY_TILE_MAPPINGS: return call_copied<d3dmtl_tile_mapping_copy>(code, guest, TileCopy{});
  case D3DMTL_CALL_RT_PREBUILD_INFO: return call_copied<d3dmtl_rt_prebuild_info>(code, guest, RtPrebuild{});
  case D3DMTL_CALL_TEXTURE_WRITE_SUBRESOURCE:
  case D3DMTL_CALL_TEXTURE_READ_SUBRESOURCE:
    return call_copied<d3dmtl_texture_subresource_io>(code, guest, TexSubresourceIO{});
  case D3DMTL_CALL_DEVICE_CREATE:
  case D3DMTL_CALL_ADAPTER_INFO: return call_copied<d3dmtl_device_create>(code, guest, DeviceCreate{});
  default: return d3d12mtl_backend_call(code, host(guest)); // no pointers in the struct
  }
}

// The guest's call record (src/linux_engine/guest.c).
struct BridgeCall {
  uint64_t code, params, ret;
  uint64_t map, map_len; // BUFFER_CREATE: guest memory for a shared buffer; map_len 0 on return when it was not used
};

void call_thunk(uint64_t guest_args) {
  BridgeCall *c = host<BridgeCall>(guest_args);
  if (!c) return;
  if (c->code == D3DMTL_CALL_BUFFER_CREATE && c->map) {
    t_prealloc = {c->map, c->map_len};
    t_prealloc_used = false;
    c->ret = dispatch((uint32_t)c->code, c->params);
    if (!t_prealloc_used) c->map_len = 0;
    t_prealloc = {};
    return;
  }
  c->ret = dispatch((uint32_t)c->code, c->params);
}

// Mappings of freed shared buffers, for guest.c to unmap.
struct BridgeReclaim {
  uint64_t count;
  uint64_t maps[64][2];
};

void reclaim_thunk(uint64_t guest_args) {
  BridgeReclaim *r = host<BridgeReclaim>(guest_args);
  if (!r) return;
  std::lock_guard<std::mutex> l(g_maps_lock);
  uint64_t n = 0;
  while (n < 64 && !g_freed->empty()) {
    r->maps[n][0] = g_freed->back().orig;
    r->maps[n][1] = g_freed->back().len;
    g_freed->pop_back();
    n++;
  }
  r->count = n;
}

// guest.c's present record. op 0: copy the back buffer into a wsd frame (guest memory) and wait for the GPU;
// op 1: the same without the wait, fence = the value to wait for; op 2: wait for fence; op 3: forget the frame at mem.
struct BridgePresent {
  uint64_t op, queue, texture, mem, size, stride, width, height, ret;
  uint64_t format; // the frame's layout, as a Metal pixel format
  uint64_t fence;
};

void present_thunk(uint64_t guest_args) {
  BridgePresent *p = host<BridgePresent>(guest_args);
  if (!p) return;
  switch (p->op) {
  case 0:
  case 1:
    p->ret = d3d12mtl_present_to_memory(p->queue, p->texture, host(p->mem), p->size, (uint32_t)p->stride,
                                        (uint32_t)p->width, (uint32_t)p->height, (uint32_t)p->format,
                                        p->op == 1 ? &p->fence : nullptr);
    break;
  case 2: p->ret = d3d12mtl_present_wait(p->queue, p->fence); break;
  case 3:
    d3d12mtl_present_forget(host(p->mem));
    p->ret = 0;
    break;
  default: p->ret = D3DMTL_E_INVALIDARG;
  }
}

fexdarwin_thunk_export g_exports[3];

} // namespace

extern "C" __attribute__((visibility("default"))) const fexdarwin_thunk_export *
fexdarwin_thunk_init(const fexdarwin_thunk_api *api, size_t *count) {
  if (!api || api->version != 1) {
    *count = 0;
    return nullptr;
  }
  g_api = *api;
  // guest.c's thunk bytes are the SHA-256 of these names
  static const char kCall[] = "tessera_d3d12_call_v1", kPresent[] = "tessera_present_v1",
                    kReclaim[] = "tessera_reclaim_v1";
  CC_SHA256(kCall, (CC_LONG)strlen(kCall), g_exports[0].sha256);
  g_exports[0].function = call_thunk;
  CC_SHA256(kPresent, (CC_LONG)strlen(kPresent), g_exports[1].sha256);
  g_exports[1].function = present_thunk;
  CC_SHA256(kReclaim, (CC_LONG)strlen(kReclaim), g_exports[2].sha256);
  g_exports[2].function = reclaim_thunk;
  d3d12mtl_set_host_hooks(&g_hooks);
  fprintf(stderr, "tessera: Linux engine bridge loaded (guest base %#llx, window %#llx)\n",
          (unsigned long long)g_api.guest_base, (unsigned long long)g_api.window_size);
  *count = 3;
  return g_exports;
}
