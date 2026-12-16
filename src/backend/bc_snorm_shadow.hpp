#pragma once

#include "backend.hpp"

namespace d3d12mtl::backend {

bool bc_snorm_shadow_any_dirty(Device *d);
bool bc_snorm_shadow_create(Device *d, id<MTLTexture> src, MTLPixelFormat view_fmt, MTLTextureType eff_type,
                            uint32_t level_start, uint32_t level_count, uint32_t slice_start, uint32_t slice_count,
                            bool use_swizzle, MTLTextureSwizzleChannels sw_ch,
                            d3dmtl_handle *out_view, uint64_t *out_resource_id);
void bc_snorm_shadow_mark_src_written(Device *d, id<MTLTexture> src);
bool bc_snorm_shadow_sync(Device *d, id<MTL4CommandBuffer> cb, id<MTL4ArgumentTable> aux_args);

}
