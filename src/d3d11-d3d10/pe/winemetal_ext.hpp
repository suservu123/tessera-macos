#pragma once

#include "winemetal.h"

#ifdef __cplusplus
extern "C" {
#endif

__declspec(dllimport) obj_handle_t WMTInteropLookupTexture(obj_handle_t device, const char *name,
                                                           struct WMTTextureInfo *info);
__declspec(dllimport) obj_handle_t WMTInteropLookupBuffer(obj_handle_t device, const char *name,
                                                          struct WMTBufferInfo *info);
__declspec(dllimport) obj_handle_t WMTInteropLookupEvent(const char *name);

#ifdef __cplusplus
}
#endif
