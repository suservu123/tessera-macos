#include "dxmt_interop_adopt.hpp"

namespace dxmt {

InteropAdoptTextureSlot *&tl_adopt_texture_slot() {
  static thread_local InteropAdoptTextureSlot *slot = nullptr;
  return slot;
}

static inline obj_handle_t dxmt_new_texture_or_adopt(obj_handle_t dev, struct WMTTextureInfo *info) {
  if (auto *s = tl_adopt_texture_slot(); s && s->handle) {
    obj_handle_t h = s->handle;
    s->handle = 0;
    if (info) {
      info->gpu_resource_id = s->info.gpu_resource_id;
      info->mach_port = 0;
    }
    return h;
  }
  return MTLDevice_newTexture(dev, info);
}

}

#define MTLDevice_newTexture dxmt::dxmt_new_texture_or_adopt
#include "dxmt_texture.cpp"
#undef MTLDevice_newTexture
