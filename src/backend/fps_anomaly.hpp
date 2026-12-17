#pragma once

#include <cstdint>

namespace d3d12mtl::backend {

struct Device;

void fps_anomaly_note_present(Device *d, double now_s);

}
