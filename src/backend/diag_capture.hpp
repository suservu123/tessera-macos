#pragma once

#import <Metal/Metal.h>
#include <cstdint>
#include <string>

namespace d3d12mtl::backend {

struct Device;
struct Queue;
struct SwapChain;

bool diag_enabled();
bool diag_full_enabled();
bool diag_is_recording();
std::string diag_shader_dump_dir();

void diag_on_present_begin(SwapChain *S, Queue *q, id<MTLTexture> shown, uint32_t present_flags);
bool diag_wants_frame_capture(std::string *out_path);
void diag_capture_if_pending(SwapChain *S, Queue *q, id<MTLTexture> src);
void diag_submit_frame_buffer(Device *d, id<MTLSharedEvent> ev, uint64_t done_at, id<MTLBuffer> buf,
                              MTLPixelFormat fmt, uint32_t w, uint32_t h, uint32_t bpr, bool hdr10, std::string path);

int diag_osd_state(float *pulse_out);
bool diag_write_png_rgba8(const std::string &path, const uint8_t *rgba, uint32_t w, uint32_t h, uint32_t bpr);

void peek_arm_dir(const std::string &dir, const std::string &tag, bool write_png);
void nan_scan_arm_dir(const std::string &dir);

}
