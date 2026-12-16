#ifndef D3D11_M4_EVENT_LISTENER_H
#define D3D11_M4_EVENT_LISTENER_H

#import <Metal/Metal.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

uint64_t d3d11_m4_event_listener_create(void);
void d3d11_m4_event_listener_start(uint64_t handle);
void d3d11_m4_event_listener_destroy(uint64_t handle);
void d3d11_m4_event_listener_notify(id<MTLSharedEvent> event, uint64_t handle, void *nt_event_handle, uint64_t value);

#ifdef __cplusplus
}
#endif

#endif
