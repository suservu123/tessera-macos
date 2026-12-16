#pragma once
#import <Metal/Metal.h>
#include "backend.hpp"
#include <cstdint>

namespace d3d12mtl::backend {

bool bc_cast_shadow_has_any(Device *d);
bool bc_cast_shadow_any_dirty_in(Device *d);
bool bc_cast_shadow_any_dirty_out(Device *d, id<MTLTexture> src_filter);
bool bc_cast_shadow_needed(id<MTLTexture> src, MTLPixelFormat view_fmt, uint32_t level_start, uint32_t level_count);
bool bc_cast_shadow_create(Device *d, id<MTLTexture> src, MTLPixelFormat view_fmt, MTLTextureType eff_type,
                           uint32_t level_start, uint32_t level_count, uint32_t slice_start, uint32_t slice_count,
                           bool use_swizzle, MTLTextureSwizzleChannels sw_ch,
                           d3dmtl_handle *out_view, uint64_t *out_resource_id);
void bc_cast_shadow_mark_src_written(Device *d, id<MTLTexture> src);
void bc_cast_shadow_mark_uav_written(Device *d);
bool bc_cast_shadow_sync_in(Device *d, id<MTL4CommandBuffer> cb);
bool bc_cast_shadow_sync_out(Device *d, id<MTL4CommandBuffer> cb, id<MTLTexture> src_filter);

}
