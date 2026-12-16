#import "m4_func_meta.h"
#import <objc/runtime.h>
#include <os/lock.h>

@interface D3D11M4FunctionMeta : NSObject {
@public
  id<MTLLibrary> library;
  NSString *name;
  MTLFunctionConstantValues *constants;
}
@end

@implementation D3D11M4FunctionMeta
- (void)dealloc {
  [library release];
  [name release];
  [constants release];
  [super dealloc];
}
@end

static os_unfair_lock g_fn_meta_lock = OS_UNFAIR_LOCK_INIT;
static char g_fn_meta_key;

void
d3d11_m4_func_meta_tag(id fn, id<MTLLibrary> library, NSString *name, MTLFunctionConstantValues *constants) {
  if (!fn || !library)
    return;
  D3D11M4FunctionMeta *m = [[D3D11M4FunctionMeta alloc] init];
  m->library = [library retain];
  m->name = [name copy];
  m->constants = [constants copy];
  os_unfair_lock_lock(&g_fn_meta_lock);
  objc_setAssociatedObject(fn, &g_fn_meta_key, m, OBJC_ASSOCIATION_RETAIN);
  os_unfair_lock_unlock(&g_fn_meta_lock);
  [m release];
}

MTL4FunctionDescriptor *
d3d11_m4_func_meta_copy_desc(id fn) {
  if (!fn)
    return nil;
  os_unfair_lock_lock(&g_fn_meta_lock);
  D3D11M4FunctionMeta *m = [objc_getAssociatedObject(fn, &g_fn_meta_key) retain];
  os_unfair_lock_unlock(&g_fn_meta_lock);
  if (!m)
    return nil;
  MTL4LibraryFunctionDescriptor *lf = [[MTL4LibraryFunctionDescriptor alloc] init];
  lf.library = m->library;
  lf.name = m->name;
  if (!m->constants) {
    [m release];
    return lf;
  }
  MTL4SpecializedFunctionDescriptor *sf = [[MTL4SpecializedFunctionDescriptor alloc] init];
  sf.functionDescriptor = lf;
  sf.constantValues = m->constants;
  [lf release];
  [m release];
  return sf;
}
