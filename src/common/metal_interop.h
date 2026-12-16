#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define D3DMTL_SHARED_FENCE_MAGIC 0x434E4653u

struct d3dmtl_shared_fence_data {
  uint32_t magic;
  uint32_t pad0;
  char mach_port_name[54];
  uint16_t pad1;
};

void tessera_interop_register_event(const char *name, void *mtl_shared_event);
void *tessera_interop_lookup_event(const char *name);
void tessera_interop_unregister_event(const char *name);

void tessera_interop_register_texture(const char *name, void *mtl_texture);
void *tessera_interop_lookup_texture(const char *name);
void tessera_interop_unregister_texture(const char *name);

void tessera_interop_register_buffer(const char *name, void *mtl_buffer);
void *tessera_interop_lookup_buffer(const char *name);
void tessera_interop_unregister_buffer(const char *name);

#ifdef __cplusplus
}
#endif
