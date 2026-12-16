#pragma once

#include <cstdint>
#ifdef __OBJC__
#import <Metal/Metal.h>
#endif

namespace d3d12mtl::backend {

struct Device;
struct Pipeline;

void ps_spec_observe_draw(Device *d, Pipeline *p, const uint8_t *root_bytes, uint32_t root_size);
void ps_spec_forget_pipeline(Pipeline *p);
uint64_t ps_spec_stable_hits();

}
