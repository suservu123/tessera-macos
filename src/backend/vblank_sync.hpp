#pragma once

#include <cstdint>

namespace d3d12mtl::backend {

uint32_t vblank_wait_next(uint32_t timeout_ms);
double vblank_refresh_hz();
void vblank_shutdown();

}
