#pragma once

#import <Metal/Metal.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*M4PhysxFogUseResFn)(id cb_ctx, id res);

bool m4_physx_fog_enabled(void);
bool m4_physx_fog_should_make_depth_readable(const MTLTextureDescriptor *desc);
void m4_physx_fog_track_depth(id<MTLTexture> depth_tex, MTLStoreAction store_action);
void m4_physx_fog_apply(id<MTLDevice> dev, id<MTL4CommandBuffer> cb, id<MTLTexture> dst,
                        M4PhysxFogUseResFn use_res, id cb_ctx);

#ifdef __cplusplus
}
#endif
