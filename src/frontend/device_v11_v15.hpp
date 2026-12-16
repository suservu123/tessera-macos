#pragma once

#include "frontend.hpp"
#include <cstddef>
#include <cstdint>
#include <vector>

namespace d3d12mtl {

enum class RdatRsLookup { Ok, NotFound, Ambiguous, Invalid };

RdatRsLookup extract_rootsig_from_rdat(const uint8_t *blob, size_t size, const wchar_t *subobject_name,
                                       const uint8_t **out_rts0, size_t *out_size);
std::vector<uint8_t> wrap_rts0_in_dxbc(const uint8_t *rts0, size_t rts0_size);
void unregister_all_trim_callbacks(Device *dev);

}
