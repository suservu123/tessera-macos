#pragma once

#include <Metal/Metal.h>
#include <cstdint>

namespace d3d12mtl::backend {

enum class MsaaPosMode : uint8_t {
  Standard = 0,
  Centered = 1,
  Standard8Lo = 2,
  Standard8Hi = 3,
};

void msaa_apply_sample_positions(id<MTLDevice> dev, MTL4RenderPassDescriptor *pass,
                                 NSUInteger sample_count, MsaaPosMode mode);

}
