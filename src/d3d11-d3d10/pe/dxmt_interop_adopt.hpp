#pragma once

#include "winemetal.h"

namespace dxmt {

struct InteropAdoptTextureSlot {
  obj_handle_t handle;
  WMTTextureInfo info;
};

struct InteropAdoptBufferSlot {
  obj_handle_t handle;
  WMTBufferInfo info;
};

InteropAdoptTextureSlot *&tl_adopt_texture_slot();
InteropAdoptBufferSlot *&tl_adopt_buffer_slot();

struct ScopedAdoptTexture {
  InteropAdoptTextureSlot slot;
  InteropAdoptTextureSlot *prev;

  ScopedAdoptTexture(obj_handle_t h, const WMTTextureInfo &inf) : slot{h, inf} {
    prev = tl_adopt_texture_slot();
    tl_adopt_texture_slot() = &slot;
  }
  ~ScopedAdoptTexture() {
    tl_adopt_texture_slot() = prev;
    if (slot.handle) NSObject_release(slot.handle);
  }
};

struct ScopedAdoptBuffer {
  InteropAdoptBufferSlot slot;
  InteropAdoptBufferSlot *prev;

  ScopedAdoptBuffer(obj_handle_t h, const WMTBufferInfo &inf) : slot{h, inf} {
    prev = tl_adopt_buffer_slot();
    tl_adopt_buffer_slot() = &slot;
  }
  ~ScopedAdoptBuffer() {
    tl_adopt_buffer_slot() = prev;
    if (slot.handle) NSObject_release(slot.handle);
  }
};

}
