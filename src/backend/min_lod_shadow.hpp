#pragma once
#import <Metal/Metal.h>
#include "backend.hpp"
#include <cstdint>

namespace d3d12mtl::backend {

bool min_lod_shadow_has_any(Device *d);
bool min_lod_shadow_any_dirty(Device *d);
bool min_lod_shadow_create(Device *d, id<MTLTexture> src, MTLPixelFormat view_fmt, MTLTextureType eff_type,
                           uint32_t level_start, uint32_t level_count, uint32_t slice_start, uint32_t slice_count,
                           uint32_t zero_mips, bool use_swizzle, MTLTextureSwizzleChannels sw_ch,
                           d3dmtl_handle *out_view, uint64_t *out_resource_id);
void min_lod_shadow_mark_dirty(Device *d, id<MTLTexture> src);
bool min_lod_shadow_sync(Device *d, id<MTL4CommandBuffer> cb);

}
