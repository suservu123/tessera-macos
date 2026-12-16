#pragma once

#include "../../include/d3d12mtl_abi.h"
#include "backend.hpp"

namespace d3d12mtl::backend {

uint32_t shared_event_export(Device *d, d3dmtl_shared_event_export *a, id<MTLSharedEvent> ev);
uint32_t shared_event_open(Device *d, d3dmtl_shared_event_open *a, id<MTLSharedEvent> *out_ev);
void shared_event_mark(d3dmtl_handle h, id<MTLSharedEvent> ev);
bool shared_event_is_shared(d3dmtl_handle h);
bool shared_event_is_shared_obj(id<MTLSharedEvent> ev);
void shared_event_on_destroy(d3dmtl_handle h, id<MTLSharedEvent> ev);

uint32_t shared_texture_export(Device *d, d3dmtl_shared_texture_export *a, id<MTLTexture> tex);
uint32_t shared_texture_open(Device *d, d3dmtl_shared_texture_open *a, id<MTLTexture> *out_tex);
void shared_texture_on_destroy(d3dmtl_handle h);

uint32_t on12_export_resource(Device *d, d3dmtl_on12_export_resource *a, id obj);
uint32_t on12_export_fence(Device *d, d3dmtl_on12_export_fence *a, id<MTLSharedEvent> ev);

}
