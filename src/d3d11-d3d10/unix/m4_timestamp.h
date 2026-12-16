#ifndef D3D11_M4_TIMESTAMP_H
#define D3D11_M4_TIMESTAMP_H

#import <Metal/Metal.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define D3D11_M4_MAX_TIMESTAMP_COUNT 4096u
#define D3D11_M4_MAX_LIVE_TIMESTAMP_HEAPS 256u

id d3d11_m4_timestamp_new_heap(id<MTLDevice> device, uint64_t count);
void d3d11_m4_timestamp_resolve_range(id sample_buffer, uint64_t start, uint64_t len, void *data_out, uint64_t data_length);
uint32_t d3d11_m4_timestamp_live_count(id<MTLDevice> device);

#ifdef __cplusplus
}
#endif

#endif
