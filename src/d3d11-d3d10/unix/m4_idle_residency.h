#ifndef D3D11_M4_IDLE_RESIDENCY_H
#define D3D11_M4_IDLE_RESIDENCY_H

#import <Metal/Metal.h>
#include <os/lock.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct D3D11M4IdleResidency D3D11M4IdleResidency;
typedef void (*d3d11_m4_idle_flush_fn)(void *ctx);

D3D11M4IdleResidency *d3d11_m4_idle_residency_start(id<MTLResidencySet> residency, os_unfair_lock *state_lock,
                                                    d3d11_m4_idle_flush_fn flush_cb, void *flush_ctx);
void d3d11_m4_idle_residency_note_submit(D3D11M4IdleResidency *hb);
void d3d11_m4_idle_residency_stop(D3D11M4IdleResidency *hb);
bool d3d11_m4_idle_residency_is_active(const D3D11M4IdleResidency *hb);
uint32_t d3d11_m4_idle_residency_pressure(const D3D11M4IdleResidency *hb);

#ifdef __cplusplus
}
#endif

#endif
