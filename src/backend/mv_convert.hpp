#pragma once

#import <Metal/Metal.h>
#import <Metal/MTL4CommandBuffer.h>
#import <Metal/MTL4ArgumentTable.h>
#include <cstdint>

namespace d3d12mtl::backend {

struct Device;

bool mv_format_needs_conversion(MTLPixelFormat pf);
id<MTLTexture> mv_convert_to_rg16f(Device *d, id<MTL4CommandBuffer> cb,
                                   id<MTLTexture> src, id<MTLFence> wait_fence);

}
