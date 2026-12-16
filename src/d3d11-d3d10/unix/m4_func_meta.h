#ifndef D3D11_M4_FUNC_META_H
#define D3D11_M4_FUNC_META_H

#import <Metal/Metal.h>

#ifdef __cplusplus
extern "C" {
#endif

void d3d11_m4_func_meta_tag(id fn, id<MTLLibrary> library, NSString *name, MTLFunctionConstantValues *constants);
MTL4FunctionDescriptor *d3d11_m4_func_meta_copy_desc(id fn);

#ifdef __cplusplus
}
#endif

#endif
