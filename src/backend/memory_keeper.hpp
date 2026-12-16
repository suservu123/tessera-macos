#pragma once

#include <cstdint>
#ifdef __OBJC__
#import <Metal/Metal.h>
#endif

namespace d3d12mtl::backend {

struct Device;

void memory_keeper_init_device(Device *d);
void memory_keeper_destroy_device(Device *d);
#ifdef __OBJC__
void memory_keeper_track_buffer(Device *d, id<MTLBuffer> buf);
void memory_keeper_untrack_buffer(Device *d, id<MTLBuffer> buf);
#endif
uint64_t memory_keeper_locked_bytes(Device *d);

}
