#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace d3d12mtl::backend {

bool dxil_patch_view_instancing(const void *code, size_t size, uint32_t view_id, uint32_t vp_offset, uint32_t rt_offset,
                                bool is_raster_feeder, std::vector<uint8_t> *out, bool *out_modified,
                                bool *out_writes_vpi, bool *out_writes_rtai, std::string &err);

}
