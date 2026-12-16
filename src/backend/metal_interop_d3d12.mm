#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "../common/metal_interop.h"

#include <cstring>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mutex>
#include <string>
#include <unordered_map>

namespace {

struct InteropTable {
  std::mutex mu;
  std::unordered_map<std::string, void *> events;
  std::unordered_map<std::string, void *> textures;
  std::unordered_map<std::string, void *> buffers;
};

InteropTable &local_table() {
  static auto *t = new InteropTable;
  return *t;
}

using fn_reg_t = void (*)(const char *, void *);
using fn_lkp_t = void *(*)(const char *);
using fn_unreg_t = void (*)(const char *);

struct PeerApi {
  bool probed = false;
  fn_reg_t reg_ev = nullptr;
  fn_lkp_t lkp_ev = nullptr;
  fn_unreg_t unreg_ev = nullptr;
  fn_reg_t reg_tx = nullptr;
  fn_lkp_t lkp_tx = nullptr;
  fn_unreg_t unreg_tx = nullptr;
  fn_reg_t reg_bf = nullptr;
  fn_lkp_t lkp_bf = nullptr;
  fn_unreg_t unreg_bf = nullptr;
  std::mutex mu;

  void probe() {
    std::lock_guard<std::mutex> lk(mu);
    if (probed) return;
    probed = true;
    auto find_peer = [](const char *sym, void *self) -> void * {
      void *p = dlsym(RTLD_DEFAULT, sym);
      if (p && p != self) return p;
      uint32_t n = _dyld_image_count();
      for (uint32_t i = 0; i < n; i++) {
        const char *img = _dyld_get_image_name(i);
        if (!img) continue;
        if (!std::strstr(img, "winemetal") && !std::strstr(img, "d3d12.so")) continue;
        void *h = dlopen(img, RTLD_NOLOAD | RTLD_NOW);
        if (!h) continue;
        p = dlsym(h, sym);
        if (p && p != self) return p;
      }
      return nullptr;
    };
    reg_ev = (fn_reg_t)find_peer("tessera_interop_register_event", (void *)&tessera_interop_register_event);
    lkp_ev = (fn_lkp_t)find_peer("tessera_interop_lookup_event", (void *)&tessera_interop_lookup_event);
    unreg_ev = (fn_unreg_t)find_peer("tessera_interop_unregister_event", (void *)&tessera_interop_unregister_event);
    reg_tx = (fn_reg_t)find_peer("tessera_interop_register_texture", (void *)&tessera_interop_register_texture);
    lkp_tx = (fn_lkp_t)find_peer("tessera_interop_lookup_texture", (void *)&tessera_interop_lookup_texture);
    unreg_tx = (fn_unreg_t)find_peer("tessera_interop_unregister_texture", (void *)&tessera_interop_unregister_texture);
    reg_bf = (fn_reg_t)find_peer("tessera_interop_register_buffer", (void *)&tessera_interop_register_buffer);
    lkp_bf = (fn_lkp_t)find_peer("tessera_interop_lookup_buffer", (void *)&tessera_interop_lookup_buffer);
    unreg_bf = (fn_unreg_t)find_peer("tessera_interop_unregister_buffer", (void *)&tessera_interop_unregister_buffer);
  }
};

PeerApi &peer() {
  static auto *p = new PeerApi;
  return *p;
}

void table_reg(std::unordered_map<std::string, void *> &m, const char *name, void *obj) {
  if (!name || !*name || !obj) return;
  auto &t = local_table();
  std::lock_guard<std::mutex> lk(t.mu);
  auto it = m.find(name);
  if (it != m.end()) {
    if (it->second == obj) return;
    CFRelease(it->second);
  }
  CFRetain(obj);
  m[name] = obj;
}

void *table_lookup(std::unordered_map<std::string, void *> &m, const char *name) {
  if (!name || !*name) return nullptr;
  auto &t = local_table();
  std::lock_guard<std::mutex> lk(t.mu);
  auto it = m.find(name);
  if (it == m.end() || !it->second) return nullptr;
  CFRetain(it->second);
  return it->second;
}

void table_unreg(std::unordered_map<std::string, void *> &m, const char *name) {
  if (!name || !*name) return;
  auto &t = local_table();
  std::lock_guard<std::mutex> lk(t.mu);
  auto it = m.find(name);
  if (it != m.end()) {
    if (it->second) CFRelease(it->second);
    m.erase(it);
  }
}

}

extern "C" __attribute__((visibility("default"))) void tessera_interop_register_event(const char *name, void *ev) {
  table_reg(local_table().events, name, ev);
}

extern "C" __attribute__((visibility("default"))) void *tessera_interop_lookup_event(const char *name) {
  if (void *v = table_lookup(local_table().events, name)) return v;
  peer().probe();
  return peer().lkp_ev ? peer().lkp_ev(name) : nullptr;
}

extern "C" __attribute__((visibility("default"))) void tessera_interop_unregister_event(const char *name) {
  table_unreg(local_table().events, name);
}

extern "C" __attribute__((visibility("default"))) void tessera_interop_register_texture(const char *name, void *tex) {
  table_reg(local_table().textures, name, tex);
}

extern "C" __attribute__((visibility("default"))) void *tessera_interop_lookup_texture(const char *name) {
  if (void *v = table_lookup(local_table().textures, name)) return v;
  peer().probe();
  return peer().lkp_tx ? peer().lkp_tx(name) : nullptr;
}

extern "C" __attribute__((visibility("default"))) void tessera_interop_unregister_texture(const char *name) {
  table_unreg(local_table().textures, name);
}

extern "C" __attribute__((visibility("default"))) void tessera_interop_register_buffer(const char *name, void *buf) {
  table_reg(local_table().buffers, name, buf);
}

extern "C" __attribute__((visibility("default"))) void *tessera_interop_lookup_buffer(const char *name) {
  if (void *v = table_lookup(local_table().buffers, name)) return v;
  peer().probe();
  return peer().lkp_bf ? peer().lkp_bf(name) : nullptr;
}

extern "C" __attribute__((visibility("default"))) void tessera_interop_unregister_buffer(const char *name) {
  table_unreg(local_table().buffers, name);
}
