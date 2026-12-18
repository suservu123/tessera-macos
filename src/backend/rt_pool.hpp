#pragma once

#import <Metal/Metal.h>
#include <cstdint>

namespace d3d12mtl::backend {

struct Device;

id<MTLTexture> rt_pool_acquire(Device *d, MTLTextureDescriptor *td);
bool rt_pool_recycle(Device *d, id<MTLTexture> tex);
void rt_pool_drain(Device *d, bool sync_release = false);
void rt_pool_shutdown_device(Device *d);

}
