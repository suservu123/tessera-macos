#include "dxmt_interop_adopt.hpp"

namespace dxmt {

InteropAdoptBufferSlot *&tl_adopt_buffer_slot() {
  static thread_local InteropAdoptBufferSlot *slot = nullptr;
  return slot;
}

static inline obj_handle_t dxmt_new_buffer_or_adopt(obj_handle_t dev, struct WMTBufferInfo *info) {
  if (auto *s = tl_adopt_buffer_slot(); s && s->handle) {
    obj_handle_t h = s->handle;
    s->handle = 0;
    if (info) {
      info->length = s->info.length;
      info->options = s->info.options;
      info->memory = s->info.memory;
      info->gpu_address = s->info.gpu_address;
    }
    return h;
  }
  return MTLDevice_newBuffer(dev, info);
}

}

#define MTLDevice_newBuffer dxmt::dxmt_new_buffer_or_adopt
#include "dxmt_buffer.cpp"
#undef MTLDevice_newBuffer
