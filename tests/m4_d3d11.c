/*
 * End-to-end checks of winemetal's Metal 4 backend through the public winemetal API (the same calls D3D11 makes
 * through winemetal.dll's unixcalls). Run with TESSERA_D3D11_METAL4=1 for Metal 4 and TESSERA_D3D11_METAL4=0 for the Metal 3 path;
 * both must pass.
 */
#define WINEMETAL_API
#import <Cocoa/Cocoa.h>
#import <Foundation/Foundation.h>
#import <QuartzCore/CAMetalLayer.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "winemetal.h"
#include "winemetal_metal4.h"

static int g_fail;
#define CHECK(cond, ...)                                                                                               \
  do {                                                                                                                 \
    if (cond) {                                                                                                        \
      printf("ok   : ");                                                                                               \
    } else {                                                                                                           \
      printf("FAIL : ");                                                                                               \
      g_fail++;                                                                                                        \
    }                                                                                                                  \
    printf(__VA_ARGS__);                                                                                               \
    printf("\n");                                                                                                      \
  } while (0)

static obj_handle_t dev, queue;

static obj_handle_t
new_buffer(uint64_t length, void **contents) {
  struct WMTBufferInfo info = {0};
  info.length = length;
  info.options = WMTResourceStorageModeShared;
  obj_handle_t b = MTLDevice_newBuffer(dev, &info);
  if (contents)
    *contents = info.memory.ptr;
  return b;
}

static obj_handle_t
new_texture(unsigned w, unsigned h, enum WMTPixelFormat fmt, uint32_t usage, uint64_t storage) {
  struct WMTTextureInfo t = {0};
  t.pixel_format = fmt;
  t.width = w;
  t.height = h;
  t.depth = 1;
  t.array_length = 1;
  t.type = WMTTextureType2D;
  t.mipmap_level_count = 1;
  t.sample_count = 1;
  t.usage = usage;
  t.options = storage;
  return MTLDevice_newTexture(dev, &t);
}

static void
finish(obj_handle_t cb) {
  MTLCommandBuffer_commit(cb);
  MTLCommandBuffer_waitUntilCompleted(cb);
}

static obj_handle_t
library_from(const char *src) {
  obj_handle_t err = 0;
  obj_handle_t lib = MTLDevice_newLibraryWithSource(dev, src, strlen(src), &err);
  if (!lib && err) {
    char buf[1024] = {0};
    NSString_getCString(NSObject_description(err), buf, sizeof(buf), WMTUTF8StringEncoding);
    printf("shader error: %s\n", buf);
  }
  return lib;
}

static obj_handle_t
compute_pso(obj_handle_t lib, const char *name) {
  struct WMTComputePipelineInfo info = {0};
  info.compute_function = MTLLibrary_newFunction(lib, name);
  obj_handle_t err = 0;
  obj_handle_t pso = MTLDevice_newComputePipelineState(dev, &info, &err);
  return pso;
}

#define LINK(a, b) ((a).next.ptr = &(b))

/* ---------------------------------------------------------------------------------------------------------- */

static void
test_lifecycle(void) {
  int ok = 1;
  for (int i = 0; i < 10; i++) {
    @autoreleasepool {
      obj_handle_t cb = MTLCommandQueue_commandBuffer(queue);
      NSObject_retain(cb);
      finish(cb);
      if (MTLCommandBuffer_status(cb) != WMTCommandBufferStatusCompleted)
        ok = 0;
      NSObject_release(cb);
    }
  }
  CHECK(ok, "10 empty command buffers complete (allocator recycling)");
}

static void
test_blit(void) {
  @autoreleasepool {
    void *src_p, *dst_p, *out_p;
    obj_handle_t src = new_buffer(1024, &src_p), dst = new_buffer(1024, &dst_p), out = new_buffer(1024, &out_p);
    for (int i = 0; i < 1024; i++)
      ((uint8_t *)src_p)[i] = (uint8_t)(i * 7 + 3);
    obj_handle_t tex_a = new_texture(16, 16, WMTPixelFormatRGBA8Unorm, WMTTextureUsageShaderRead, WMTResourceStorageModePrivate);
    obj_handle_t tex_b = new_texture(16, 16, WMTPixelFormatRGBA8Unorm, WMTTextureUsageShaderRead, WMTResourceStorageModePrivate);

    obj_handle_t cb = MTLCommandQueue_commandBuffer(queue);
    NSObject_retain(cb);
    obj_handle_t enc = MTLCommandBuffer_blitCommandEncoder(cb);
    struct wmtcmd_blit_fillbuffer fill = {.type = WMTBlitCommandFillBuffer, .buffer = dst, .offset = 0, .length = 1024, .value = 0x7f};
    struct wmtcmd_blit_copy_from_buffer_to_buffer c0 = {
        .type = WMTBlitCommandCopyFromBufferToBuffer, .src = src, .src_offset = 0, .dst = dst, .dst_offset = 0, .copy_length = 512};
    struct wmtcmd_blit_copy_from_buffer_to_texture c1 = {.type = WMTBlitCommandCopyFromBufferToTexture,
                                                         .src = src,
                                                         .src_offset = 0,
                                                         .bytes_per_row = 64,
                                                         .bytes_per_image = 1024,
                                                         .size = {16, 16, 1},
                                                         .dst = tex_a};
    struct wmtcmd_blit_copy_from_texture_to_texture c2 = {.type = WMTBlitCommandCopyFromTextureToTexture,
                                                          .src = tex_a,
                                                          .src_size = {16, 16, 1},
                                                          .dst = tex_b};
    struct wmtcmd_blit_copy_from_texture_to_buffer c3 = {.type = WMTBlitCommandCopyFromTextureToBuffer,
                                                         .src = tex_b,
                                                         .size = {16, 16, 1},
                                                         .dst = out,
                                                         .offset = 0,
                                                         .bytes_per_row = 64,
                                                         .bytes_per_image = 1024};
    LINK(fill, c0);
    LINK(c0, c1);
    LINK(c1, c2);
    LINK(c2, c3);
    MTLBlitCommandEncoder_encodeCommands(enc, (struct wmtcmd_base *)&fill);
    MTLCommandEncoder_endEncoding(enc);
    finish(cb);

    int bad_buf = 0, bad_tex = 0;
    for (int i = 0; i < 512; i++)
      bad_buf += ((uint8_t *)dst_p)[i] != (uint8_t)(i * 7 + 3);
    for (int i = 512; i < 1024; i++)
      bad_buf += ((uint8_t *)dst_p)[i] != 0x7f;
    for (int i = 0; i < 1024; i++)
      bad_tex += ((uint8_t *)out_p)[i] != (uint8_t)(i * 7 + 3);
    CHECK(bad_buf == 0, "fill + buffer-to-buffer copy (%d wrong bytes)", bad_buf);
    CHECK(bad_tex == 0, "buffer -> texture -> texture -> buffer round trip (%d wrong bytes)", bad_tex);
    NSObject_release(cb);
  }
}

static const char *kComputeSrc =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "struct P { uint scale; uint add; };\n"
    "kernel void k0(device const uint *in [[buffer(0)]], device uint *out [[buffer(1)]], constant P &p [[buffer(2)]],\n"
    "               uint i [[thread_position_in_grid]]) { out[i] = in[i] * p.scale + p.add; }\n"
    "kernel void k1(device const uint *a [[buffer(0)]], device uint *b [[buffer(1)]],\n"
    "               uint i [[thread_position_in_grid]]) { b[i] = a[i] + 1; }\n";

static void
test_compute(void) {
  @autoreleasepool {
    obj_handle_t lib = library_from(kComputeSrc);
    obj_handle_t k0 = compute_pso(lib, "k0"), k1 = compute_pso(lib, "k1");
    CHECK(lib && k0 && k1, "compute pipelines created");
    if (!(lib && k0 && k1))
      return;
    void *in_p, *out_p, *out2_p, *out3_p, *args_p;
    obj_handle_t in = new_buffer(4096, &in_p), out = new_buffer(4096, &out_p), out2 = new_buffer(4096, &out2_p),
                 out3 = new_buffer(4096, &out3_p), args = new_buffer(64, &args_p);
    for (uint32_t i = 0; i < 1024; i++)
      ((uint32_t *)in_p)[i] = i;
    ((uint32_t *)args_p)[0] = 4; /* threadgroups x */
    ((uint32_t *)args_p)[1] = 1;
    ((uint32_t *)args_p)[2] = 1;
    uint32_t params[2] = {3, 5};

    obj_handle_t cb = MTLCommandQueue_commandBuffer(queue);
    NSObject_retain(cb);
    obj_handle_t enc = MTLCommandBuffer_computeCommandEncoder(cb, false);
    struct wmtcmd_compute_setpso s0 = {.type = WMTComputeCommandSetPSO, .pso = k0, .threadgroup_size = {256, 1, 1}};
    struct wmtcmd_compute_setbuffer b0 = {.type = WMTComputeCommandSetBuffer, .buffer = in, .offset = 0, .index = 0};
    struct wmtcmd_compute_setbuffer b1 = {.type = WMTComputeCommandSetBuffer, .buffer = out, .offset = 0, .index = 1};
    struct wmtcmd_compute_setbytes by = {.type = WMTComputeCommandSetBytes, .length = sizeof(params), .index = 2};
    by.bytes.ptr = params;
    struct wmtcmd_compute_dispatch d0 = {.type = WMTComputeCommandDispatch, .size = {4, 1, 1}};
    struct wmtcmd_compute_memory_barrier mb = {.type = WMTComputeCommandMemoryBarrier, .scope = WMTBarrierScopeBuffers};
    struct wmtcmd_compute_setpso s1 = {.type = WMTComputeCommandSetPSO, .pso = k1, .threadgroup_size = {256, 1, 1}};
    struct wmtcmd_compute_setbuffer b2 = {.type = WMTComputeCommandSetBuffer, .buffer = out, .offset = 0, .index = 0};
    struct wmtcmd_compute_setbuffer b3 = {.type = WMTComputeCommandSetBuffer, .buffer = out2, .offset = 0, .index = 1};
    struct wmtcmd_compute_dispatch_indirect di = {.type = WMTComputeCommandDispatchIndirect, .indirect_args_buffer = args, .indirect_args_offset = 0};
    /* second pass: the buffer offset path, writing at +256 bytes of out3 */
    struct wmtcmd_compute_setbuffer b4 = {.type = WMTComputeCommandSetBuffer, .buffer = out3, .offset = 0, .index = 1};
    struct wmtcmd_compute_setbufferoffset bo = {.type = WMTComputeCommandSetBufferOffset, .offset = 256, .index = 1};
    struct wmtcmd_compute_dispatch_indirect di2 = {.type = WMTComputeCommandDispatchIndirect, .indirect_args_buffer = args, .indirect_args_offset = 0};
    ((uint32_t *)args_p)[0] = 1;
    LINK(s0, b0);
    LINK(b0, b1);
    LINK(b1, by);
    LINK(by, d0);
    LINK(d0, mb);
    LINK(mb, s1);
    LINK(s1, b2);
    LINK(b2, b3);
    LINK(b3, di);
    LINK(di, b4);
    LINK(b4, bo);
    LINK(bo, di2);
    MTLComputeCommandEncoder_encodeCommands(enc, (struct wmtcmd_base *)&s0);
    MTLCommandEncoder_endEncoding(enc);
    finish(cb);

    int bad0 = 0, bad1 = 0, bad2 = 0;
    for (uint32_t i = 0; i < 1024; i++)
      bad0 += ((uint32_t *)out_p)[i] != i * 3 + 5;
    /* indirect dispatch ran 1 threadgroup of 256: only the first 256 elements of out2 */
    for (uint32_t i = 0; i < 256; i++)
      bad1 += ((uint32_t *)out2_p)[i] != i * 3 + 6;
    /* b4 at index 1 + offset 256 bytes = element 64 */
    for (uint32_t i = 0; i < 256; i++)
      bad2 += ((uint32_t *)out3_p)[64 + i] != i * 3 + 6;
    CHECK(bad0 == 0, "dispatch with SetBytes / SetBuffer (%d wrong)", bad0);
    CHECK(bad1 == 0, "memory barrier + indirect dispatch (%d wrong)", bad1);
    CHECK(bad2 == 0, "SetBufferOffset (%d wrong)", bad2);
    NSObject_release(cb);
  }
}

static const char *kRenderSrc =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "struct VOut { float4 pos [[position]]; };\n"
    "vertex VOut vs(uint vid [[vertex_id]], device const float2 *pos [[buffer(0)]]) {\n"
    "  VOut o; o.pos = float4(pos[vid], 0, 1); return o; }\n"
    "fragment float4 fs(VOut in [[stage_in]], constant float4 &color [[buffer(0)]]) { return color; }\n";

static void
test_render(void) {
  @autoreleasepool {
    obj_handle_t lib = library_from(kRenderSrc);
    struct WMTRenderPipelineInfo pi;
    memset(&pi, 0, sizeof(pi));
    pi.colors[0].pixel_format = WMTPixelFormatRGBA8Unorm;
    pi.colors[0].write_mask = 0xf;
    pi.rasterization_enabled = true;
    pi.raster_sample_count = 1;
    pi.vertex_function = MTLLibrary_newFunction(lib, "vs");
    pi.fragment_function = MTLLibrary_newFunction(lib, "fs");
    pi.input_primitive_topology = WMTPrimitiveTopologyClassTriangle;
    pi.max_tessellation_factor = 16;
    obj_handle_t err = 0;
    obj_handle_t pso = MTLDevice_newRenderPipelineState(dev, &pi, &err);
    CHECK(pso != 0, "render pipeline created");
    if (!pso)
      return;

    float verts[6] = {-1, -1, 3, -1, -1, 3}; /* one triangle covering the target */
    void *vp, *ip, *dap, *diap, *out_p;
    obj_handle_t vb = new_buffer(256, &vp);
    memcpy(vp, verts, sizeof(verts));
    obj_handle_t ib = new_buffer(256, &ip);
    uint16_t idx[3] = {0, 1, 2};
    memcpy(ip, idx, sizeof(idx));
    obj_handle_t da = new_buffer(256, &dap); /* MTLDrawPrimitivesIndirectArguments */
    uint32_t dargs[4] = {3, 1, 0, 0};
    memcpy(dap, dargs, sizeof(dargs));
    obj_handle_t dia = new_buffer(256, &diap); /* MTLDrawIndexedPrimitivesIndirectArguments */
    uint32_t diargs[5] = {3, 1, 0, 0, 0};
    memcpy(diap, diargs, sizeof(diargs));
    obj_handle_t out = new_buffer(16 * 16 * 4, &out_p);
    obj_handle_t target = new_texture(16, 16, WMTPixelFormatRGBA8Unorm, WMTTextureUsageRenderTarget | WMTTextureUsageShaderRead,
                                      WMTResourceStorageModePrivate);

    struct WMTRenderPassInfo rp;
    memset(&rp, 0, sizeof(rp));
    rp.colors[0].texture = target;
    rp.colors[0].load_action = WMTLoadActionClear;
    rp.colors[0].store_action = WMTStoreActionStore;
    rp.colors[0].clear_color = (struct WMTClearColor){0, 0, 0, 1};
    rp.default_raster_sample_count = 1;
    rp.render_target_width = 16;
    rp.render_target_height = 16;
    rp.render_target_array_length = 1;

    obj_handle_t cb = MTLCommandQueue_commandBuffer(queue);
    NSObject_retain(cb);
    obj_handle_t enc = MTLCommandBuffer_renderCommandEncoder(cb, &rp);

    float colors[4][4] = {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}, {1, 1, 0, 1}};
    struct WMTViewport vpt = {0, 0, 16, 16, 0, 1};
    struct wmtcmd_render_setviewport sv = {.type = WMTRenderCommandSetViewport, .viewport = vpt};
    struct wmtcmd_render_setpso sp = {.type = WMTRenderCommandSetPSO, .pso = pso};
    struct wmtcmd_render_setbuffer svb = {.type = WMTRenderCommandSetVertexBuffer, .buffer = vb, .offset = 0, .index = 0};
    struct wmtcmd_base *head = (struct wmtcmd_base *)&sv;
    LINK(sv, sp);
    LINK(sp, svb);
    struct wmtcmd_base *tail = (struct wmtcmd_base *)&svb;

    struct wmtcmd_render_setscissorrect sc[4];
    struct wmtcmd_render_setbytes fb[4];
    struct wmtcmd_render_draw d0 = {.type = WMTRenderCommandDraw, .primitive_type = WMTPrimitiveTypeTriangle, .vertex_start = 0, .vertex_count = 3, .instance_count = 1};
    struct wmtcmd_render_draw_indexed d1 = {.type = WMTRenderCommandDrawIndexed, .primitive_type = WMTPrimitiveTypeTriangle, .index_type = WMTIndexTypeUInt16, .index_count = 3, .index_buffer = ib, .index_buffer_offset = 0, .instance_count = 1};
    struct wmtcmd_render_draw_indirect d2 = {.type = WMTRenderCommandDrawIndirect, .primitive_type = WMTPrimitiveTypeTriangle, .indirect_args_buffer = da, .indirect_args_offset = 0};
    struct wmtcmd_render_draw_indexed_indirect d3 = {.type = WMTRenderCommandDrawIndexedIndirect, .primitive_type = WMTPrimitiveTypeTriangle, .index_type = WMTIndexTypeUInt16, .index_buffer = ib, .index_buffer_offset = 0, .indirect_args_buffer = dia, .indirect_args_offset = 0};
    struct wmtcmd_base *draws[4] = {(struct wmtcmd_base *)&d0, (struct wmtcmd_base *)&d1, (struct wmtcmd_base *)&d2, (struct wmtcmd_base *)&d3};
    for (int i = 0; i < 4; i++) {
      sc[i] = (struct wmtcmd_render_setscissorrect){.type = WMTRenderCommandSetScissorRect, .scissor_rect = {0, (uint64_t)(i * 4), 16, 4}};
      fb[i] = (struct wmtcmd_render_setbytes){.type = WMTRenderCommandSetFragmentBytes, .length = 16, .index = 0};
      fb[i].bytes.ptr = colors[i];
      tail->next.ptr = &sc[i];
      sc[i].next.ptr = &fb[i];
      fb[i].next.ptr = draws[i];
      tail = draws[i];
    }
    MTLRenderCommandEncoder_encodeCommands(enc, head);
    MTLCommandEncoder_endEncoding(enc);

    obj_handle_t blit = MTLCommandBuffer_blitCommandEncoder(cb);
    struct wmtcmd_blit_copy_from_texture_to_buffer rb = {.type = WMTBlitCommandCopyFromTextureToBuffer, .src = target, .size = {16, 16, 1}, .dst = out, .bytes_per_row = 64, .bytes_per_image = 1024};
    MTLBlitCommandEncoder_encodeCommands(blit, (struct wmtcmd_base *)&rb);
    MTLCommandEncoder_endEncoding(blit);
    finish(cb);

    const char *names[4] = {"Draw", "DrawIndexed", "DrawIndirect", "DrawIndexedIndirect"};
    for (int i = 0; i < 4; i++) {
      uint8_t *px = (uint8_t *)out_p + ((i * 4 + 1) * 16 + 8) * 4;
      int want[4];
      for (int c = 0; c < 4; c++)
        want[c] = (int)(colors[i][c] * 255);
      int ok = px[0] == want[0] && px[1] == want[1] && px[2] == want[2] && px[3] == want[3];
      CHECK(ok, "%s strip: pixel %u,%u,%u,%u (want %d,%d,%d,%d)", names[i], px[0], px[1], px[2], px[3], want[0], want[1], want[2], want[3]);
    }
    NSObject_release(cb);
  }
}

static void
test_sync(void) {
  @autoreleasepool {
    obj_handle_t lib = library_from(kComputeSrc);
    obj_handle_t k1 = compute_pso(lib, "k1");
    void *a_p, *b_p, *c_p;
    obj_handle_t a = new_buffer(4096, &a_p), b = new_buffer(4096, &b_p), c = new_buffer(4096, &c_p);
    memset(a_p, 0, 4096);
    memset(b_p, 0, 4096);
    memset(c_p, 0, 4096);
    obj_handle_t ev = MTLDevice_newSharedEvent(dev);

    /* cb2 waits for event 1, then reads b (written by cb1) */
    obj_handle_t cb1 = MTLCommandQueue_commandBuffer(queue);
    NSObject_retain(cb1);
    obj_handle_t queue2 = MTLDevice_newCommandQueue(dev, 16);
    obj_handle_t cb2 = MTLCommandQueue_commandBuffer(queue2);
    NSObject_retain(cb2);

    MTLCommandBuffer_encodeWaitForEvent(cb2, ev, 1);
    obj_handle_t e2 = MTLCommandBuffer_computeCommandEncoder(cb2, false);
    struct wmtcmd_compute_setpso s = {.type = WMTComputeCommandSetPSO, .pso = k1, .threadgroup_size = {64, 1, 1}};
    struct wmtcmd_compute_setbuffer sb0 = {.type = WMTComputeCommandSetBuffer, .buffer = b, .index = 0};
    struct wmtcmd_compute_setbuffer sb1 = {.type = WMTComputeCommandSetBuffer, .buffer = c, .index = 1};
    struct wmtcmd_compute_dispatch d = {.type = WMTComputeCommandDispatch, .size = {1, 1, 1}};
    LINK(s, sb0);
    LINK(sb0, sb1);
    LINK(sb1, d);
    MTLComputeCommandEncoder_encodeCommands(e2, (struct wmtcmd_base *)&s);
    MTLCommandEncoder_endEncoding(e2);
    MTLCommandBuffer_commit(cb2); /* committed first: it must wait */

    obj_handle_t e1 = MTLCommandBuffer_computeCommandEncoder(cb1, false);
    struct wmtcmd_compute_setbuffer p0 = {.type = WMTComputeCommandSetBuffer, .buffer = a, .index = 0};
    struct wmtcmd_compute_setbuffer p1 = {.type = WMTComputeCommandSetBuffer, .buffer = b, .index = 1};
    struct wmtcmd_compute_setpso ps = {.type = WMTComputeCommandSetPSO, .pso = k1, .threadgroup_size = {64, 1, 1}};
    LINK(ps, p0);
    LINK(p0, p1);
    LINK(p1, d);
    d.next.ptr = NULL;
    MTLComputeCommandEncoder_encodeCommands(e1, (struct wmtcmd_base *)&ps);
    MTLCommandEncoder_endEncoding(e1);
    MTLCommandBuffer_encodeSignalEvent(cb1, ev, 1);
    usleep(50000);
    int c_before = ((uint32_t *)c_p)[0];
    MTLCommandBuffer_commit(cb1);
    MTLCommandBuffer_waitUntilCompleted(cb2);
    MTLCommandBuffer_waitUntilCompleted(cb1);
    CHECK(c_before == 0, "command buffer waiting on an event did not run before it was signalled");
    int bad = 0;
    for (int i = 0; i < 64; i++)
      bad += ((uint32_t *)c_p)[i] != 2; /* a=0 -> b=1 -> c=2 */
    CHECK(bad == 0, "event ordering across command buffers: b = a + 1, c = b + 1 (%d wrong)", bad);
    CHECK(MTLSharedEvent_signaledValue(ev) >= 1, "shared event signalled");

    /* fence between a compute pass and a later compute pass of the same command buffer */
    obj_handle_t fence = MTLDevice_newFence(dev);
    obj_handle_t cb3 = MTLCommandQueue_commandBuffer(queue);
    NSObject_retain(cb3);
    memset(b_p, 0, 4096);
    obj_handle_t f1 = MTLCommandBuffer_computeCommandEncoder(cb3, false);
    struct wmtcmd_compute_fence_op up = {.type = WMTComputeCommandUpdateFence, .fence = fence};
    LINK(ps, p0);
    LINK(p0, p1);
    LINK(p1, d);
    d.next.ptr = &up;
    up.next.ptr = NULL;
    MTLComputeCommandEncoder_encodeCommands(f1, (struct wmtcmd_base *)&ps);
    MTLCommandEncoder_endEncoding(f1);
    obj_handle_t f2 = MTLCommandBuffer_computeCommandEncoder(cb3, false);
    struct wmtcmd_compute_fence_op wt = {.type = WMTComputeCommandWaitForFence, .fence = fence};
    struct wmtcmd_compute_setbuffer q0 = {.type = WMTComputeCommandSetBuffer, .buffer = b, .index = 0};
    struct wmtcmd_compute_setbuffer q1 = {.type = WMTComputeCommandSetBuffer, .buffer = c, .index = 1};
    memset(c_p, 0, 4096);
    struct wmtcmd_compute_dispatch d2 = {.type = WMTComputeCommandDispatch, .size = {1, 1, 1}};
    LINK(wt, s);
    LINK(s, q0);
    LINK(q0, q1);
    LINK(q1, d2);
    MTLComputeCommandEncoder_encodeCommands(f2, (struct wmtcmd_base *)&wt);
    MTLCommandEncoder_endEncoding(f2);
    finish(cb3);
    bad = 0;
    for (int i = 0; i < 64; i++)
      bad += ((uint32_t *)c_p)[i] != 2;
    CHECK(bad == 0, "fence between two compute passes (%d wrong)", bad);
    NSObject_release(cb1);
    NSObject_release(cb2);
    NSObject_release(cb3);
    NSObject_release(queue2);
  }
}

/* the centre pixel of a 64x64 -> 128x128 spatial upscale of a flat 0xc0 image */
static int
spatial_scale_once(obj_handle_t scaler, int use_fence) {
  int result = -1;
  @autoreleasepool {
    void *in_p, *out_p;
    obj_handle_t in = new_buffer(64 * 64 * 4, &in_p), out = new_buffer(128 * 128 * 4, &out_p);
    memset(in_p, 0xc0, 64 * 64 * 4);
    memset(out_p, 0, 128 * 128 * 4);
    obj_handle_t color = new_texture(64, 64, WMTPixelFormatRGBA8Unorm, WMTTextureUsageShaderRead, WMTResourceStorageModePrivate);
    obj_handle_t dst = new_texture(128, 128, WMTPixelFormatRGBA8Unorm, WMTTextureUsageShaderRead | WMTTextureUsageShaderWrite | WMTTextureUsageRenderTarget, WMTResourceStorageModePrivate);
    obj_handle_t fence = use_fence ? MTLDevice_newFence(dev) : 0;
    obj_handle_t cb = MTLCommandQueue_commandBuffer(queue);
    NSObject_retain(cb);
    obj_handle_t up = MTLCommandBuffer_blitCommandEncoder(cb);
    struct wmtcmd_blit_copy_from_buffer_to_texture c1 = {.type = WMTBlitCommandCopyFromBufferToTexture, .src = in, .bytes_per_row = 256, .bytes_per_image = 64 * 256, .size = {64, 64, 1}, .dst = color};
    struct wmtcmd_blit_fence_op ufence = {.type = WMTBlitCommandUpdateFence, .fence = fence};
    if (use_fence)
      LINK(c1, ufence);
    MTLBlitCommandEncoder_encodeCommands(up, (struct wmtcmd_base *)&c1);
    MTLCommandEncoder_endEncoding(up);
    MTLCommandBuffer_encodeSpatialScale(cb, scaler, color, dst, fence);
    obj_handle_t rd = MTLCommandBuffer_blitCommandEncoder(cb);
    struct wmtcmd_blit_fence_op wfence = {.type = WMTBlitCommandWaitForFence, .fence = fence};
    struct wmtcmd_blit_copy_from_texture_to_buffer c2 = {.type = WMTBlitCommandCopyFromTextureToBuffer, .src = dst, .size = {128, 128, 1}, .dst = out, .bytes_per_row = 512, .bytes_per_image = 128 * 512};
    if (use_fence)
      LINK(wfence, c2);
    MTLBlitCommandEncoder_encodeCommands(rd, use_fence ? (struct wmtcmd_base *)&wfence : (struct wmtcmd_base *)&c2);
    MTLCommandEncoder_endEncoding(rd);
    finish(cb);
    result = ((uint8_t *)out_p)[(64 * 128 + 64) * 4];
    CHECK(MTLCommandBuffer_status(cb) == WMTCommandBufferStatusCompleted, "scaler command buffer completed");
    NSObject_release(cb);
  }
  return result;
}

static void
test_spatial_scaler(void) {
  @autoreleasepool {
    if (!MTLDevice_supportsFXSpatialScaler(dev)) {
      printf("skip : MetalFX spatial scaler not supported\n");
      return;
    }
    struct WMTFXSpatialScalerInfo info = {WMTPixelFormatRGBA8Unorm, WMTPixelFormatRGBA8Unorm, 64, 64, 128, 128};
    obj_handle_t scaler = MTLDevice_newSpatialScaler(dev, &info);
    CHECK(scaler != 0, "spatial scaler created");
    if (!scaler)
      return;
    int bad_fence = 0, bad_nofence = 0;
    for (int i = 0; i < 6; i++) {
      bad_fence += spatial_scale_once(scaler, 1) != 192;
      bad_nofence += spatial_scale_once(scaler, 0) != 192;
    }
    CHECK(bad_fence == 0, "MetalFX spatial upscale with an MTLFence, 6 runs (%d wrong centre pixels)", bad_fence);
    CHECK(bad_nofence == 0, "MetalFX spatial upscale without a fence, 6 runs (%d wrong centre pixels)", bad_nofence);
  }
}

static const char *kSpecSrc =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "constant uint K [[function_constant(0)]];\n"
    "kernel void kc(device uint *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = K + i; }\n";

static obj_handle_t
spec_function(obj_handle_t lib, uint32_t k) {
  struct WMTFunctionConstant c = {0};
  c.data.ptr = &k;
  c.type = WMTDataTypeUInt;
  c.index = 0;
  obj_handle_t err = 0;
  return MTLLibrary_newFunctionWithConstants(lib, "kc", &c, 1, &err);
}

static obj_handle_t
spec_pso(obj_handle_t fn, obj_handle_t serialize_to, obj_handle_t *lookup, int fail_on_miss) {
  struct WMTComputePipelineInfo info = {0};
  info.compute_function = fn;
  info.binary_archive_for_serialization = serialize_to;
  if (lookup) {
    info.binary_archives_for_lookup.ptr = lookup;
    info.num_binary_archives_for_lookup = 1;
  }
  info.fail_on_binary_archive_miss = fail_on_miss;
  obj_handle_t err = 0;
  return MTLDevice_newComputePipelineState(dev, &info, &err);
}

static int
run_spec(obj_handle_t pso) {
  void *o_p;
  obj_handle_t o = new_buffer(4096, &o_p);
  memset(o_p, 0, 4096);
  obj_handle_t cb = MTLCommandQueue_commandBuffer(queue);
  NSObject_retain(cb);
  obj_handle_t e = MTLCommandBuffer_computeCommandEncoder(cb, false);
  struct wmtcmd_compute_setpso sp = {.type = WMTComputeCommandSetPSO, .pso = pso, .threadgroup_size = {64, 1, 1}};
  struct wmtcmd_compute_setbuffer sb = {.type = WMTComputeCommandSetBuffer, .buffer = o, .index = 0};
  struct wmtcmd_compute_dispatch d = {.type = WMTComputeCommandDispatch, .size = {1, 1, 1}};
  LINK(sp, sb);
  LINK(sb, d);
  MTLComputeCommandEncoder_encodeCommands(e, (struct wmtcmd_base *)&sp);
  MTLCommandEncoder_endEncoding(e);
  finish(cb);
  NSObject_release(cb);
  return ((uint32_t *)o_p)[0];
}

static void
test_pso_and_archive(void) {
  @autoreleasepool {
    obj_handle_t lib = library_from(kSpecSrc);
    obj_handle_t f42 = spec_function(lib, 42), f43 = spec_function(lib, 43);
    obj_handle_t pso = spec_pso(f42, 0, NULL, 0);
    CHECK(pso != 0, "specialized compute pipeline created (function constant K = 42)");
    if (pso)
      CHECK(run_spec(pso) == 42, "specialized kernel computed K + i = 42 for thread 0");

    /* record into an archive, write it, open it again */
    const char *path = "/tmp/d3d11_m4_test_archive.mtlar";
    remove(path);
    obj_handle_t err = 0;
    obj_handle_t ar = MTLDevice_newBinaryArchive(dev, NULL, &err);
    CHECK(ar != 0, "binary archive created");
    if (!ar)
      return;
    obj_handle_t rec = spec_pso(f42, ar, NULL, 0);
    CHECK(rec != 0, "pipeline compiled while recording into the archive");
    err = 0;
    MTLBinaryArchive_serialize(ar, path, &err);
    CHECK(!err, "archive serialized");
    obj_handle_t ar2 = MTLDevice_newBinaryArchive(dev, path, &err);
    CHECK(ar2 != 0, "archive opened from disk");
    if (ar2) {
      obj_handle_t hit = spec_pso(f42, 0, &ar2, 1);
      CHECK(hit != 0, "pipeline found in the archive (fail on miss)");
      if (hit)
        CHECK(run_spec(hit) == 42, "pipeline from the archive runs");
      obj_handle_t miss = spec_pso(f43, 0, &ar2, 1);
      CHECK(miss == 0, "pipeline missing from the archive is refused (fail on miss)");
      obj_handle_t built = spec_pso(f43, 0, &ar2, 0);
      CHECK(built != 0 && run_spec(built) == 43, "missing pipeline is compiled when a miss is allowed");
    }
    remove(path);

    /* a logic operation cannot be a Metal 4 pipeline property: it must still produce a pipeline */
    obj_handle_t rlib = library_from("#include <metal_stdlib>\nusing namespace metal;\n"
                                     "vertex float4 vs(uint v [[vertex_id]]) { return float4(0, 0, 0, 1); }\n"
                                     "fragment float4 fs() { return float4(1, 0, 0, 1); }\n");
    struct WMTRenderPipelineInfo pi;
    memset(&pi, 0, sizeof(pi));
    pi.colors[0].pixel_format = WMTPixelFormatRGBA8Unorm;
    pi.colors[0].write_mask = 0xf;
    pi.rasterization_enabled = true;
    pi.raster_sample_count = 1;
    pi.vertex_function = MTLLibrary_newFunction(rlib, "vs");
    pi.fragment_function = MTLLibrary_newFunction(rlib, "fs");
    pi.input_primitive_topology = WMTPrimitiveTopologyClassTriangle;
    pi.max_tessellation_factor = 16;
    pi.logic_operation_enabled = true;
    pi.logic_operation = WMTLogicOperationCopy;
    err = 0;
    CHECK(MTLDevice_newRenderPipelineState(dev, &pi, &err) != 0, "render pipeline with a logic operation still builds");
  }
}

static const char *kChainSrc =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "kernel void inc(device const uint *a [[buffer(0)]], device uint *b [[buffer(1)]], uint i [[thread_position_in_grid]]) { b[i] = a[i] + 1; }\n";

static obj_handle_t
new_untracked_buffer(uint64_t length, void **contents) {
  struct WMTBufferInfo info = {0};
  info.length = length;
  info.options = WMTResourceStorageModeShared | WMTResourceHazardTrackingModeUntracked;
  obj_handle_t b = MTLDevice_newBuffer(dev, &info);
  if (contents)
    *contents = info.memory.ptr;
  return b;
}

/* compute -> blit -> compute over untracked buffers, ordered only by MTLFences (as D3D11 does): no automatic barrier is needed */
static void
test_untracked_fences(void) {
  @autoreleasepool {
    obj_handle_t lib = library_from(kChainSrc);
    obj_handle_t inc = compute_pso(lib, "inc");
    void *a_p, *b_p, *c_p, *d_p;
    obj_handle_t a = new_untracked_buffer(4096, &a_p), b = new_untracked_buffer(4096, &b_p),
                 c = new_untracked_buffer(4096, &c_p), d = new_untracked_buffer(4096, &d_p);
    for (int i = 0; i < 256; i++)
      ((uint32_t *)a_p)[i] = i;
    memset(b_p, 0, 4096);
    memset(c_p, 0, 4096);
    memset(d_p, 0, 4096);
    obj_handle_t f1 = MTLDevice_newFence(dev), f2 = MTLDevice_newFence(dev);
    uint64_t barriers0, all0, psos0;
    d3d11_m4_get_stats(&barriers0, &all0, &psos0);

    obj_handle_t cb = MTLCommandQueue_commandBuffer(queue);
    NSObject_retain(cb);
    /* pass 1: b = a + 1 */
    obj_handle_t e1 = MTLCommandBuffer_computeCommandEncoder(cb, false);
    struct wmtcmd_compute_setpso sp = {.type = WMTComputeCommandSetPSO, .pso = inc, .threadgroup_size = {256, 1, 1}};
    struct wmtcmd_compute_setbuffer s0 = {.type = WMTComputeCommandSetBuffer, .buffer = a, .index = 0};
    struct wmtcmd_compute_setbuffer s1 = {.type = WMTComputeCommandSetBuffer, .buffer = b, .index = 1};
    struct wmtcmd_compute_dispatch dd = {.type = WMTComputeCommandDispatch, .size = {1, 1, 1}};
    struct wmtcmd_compute_fence_op u1 = {.type = WMTComputeCommandUpdateFence, .fence = f1};
    LINK(sp, s0);
    LINK(s0, s1);
    LINK(s1, dd);
    LINK(dd, u1);
    MTLComputeCommandEncoder_encodeCommands(e1, (struct wmtcmd_base *)&sp);
    MTLCommandEncoder_endEncoding(e1);
    /* pass 2 (blit): c = b */
    obj_handle_t e2 = MTLCommandBuffer_blitCommandEncoder(cb);
    struct wmtcmd_blit_fence_op w1 = {.type = WMTBlitCommandWaitForFence, .fence = f1};
    struct wmtcmd_blit_copy_from_buffer_to_buffer cp = {.type = WMTBlitCommandCopyFromBufferToBuffer, .src = b, .dst = c, .copy_length = 1024};
    struct wmtcmd_blit_fence_op u2 = {.type = WMTBlitCommandUpdateFence, .fence = f2};
    LINK(w1, cp);
    LINK(cp, u2);
    MTLBlitCommandEncoder_encodeCommands(e2, (struct wmtcmd_base *)&w1);
    MTLCommandEncoder_endEncoding(e2);
    /* pass 3: d = c + 1 */
    obj_handle_t e3 = MTLCommandBuffer_computeCommandEncoder(cb, false);
    struct wmtcmd_compute_fence_op w2 = {.type = WMTComputeCommandWaitForFence, .fence = f2};
    struct wmtcmd_compute_setpso sp3 = {.type = WMTComputeCommandSetPSO, .pso = inc, .threadgroup_size = {256, 1, 1}};
    struct wmtcmd_compute_setbuffer t0 = {.type = WMTComputeCommandSetBuffer, .buffer = c, .index = 0};
    struct wmtcmd_compute_setbuffer t1 = {.type = WMTComputeCommandSetBuffer, .buffer = d, .index = 1};
    struct wmtcmd_compute_dispatch d3 = {.type = WMTComputeCommandDispatch, .size = {1, 1, 1}};
    LINK(w2, sp3);
    LINK(sp3, t0);
    LINK(t0, t1);
    LINK(t1, d3);
    MTLComputeCommandEncoder_encodeCommands(e3, (struct wmtcmd_base *)&w2);
    MTLCommandEncoder_endEncoding(e3);
    finish(cb);
    NSObject_release(cb);

    uint64_t barriers1, all1, psos1;
    d3d11_m4_get_stats(&barriers1, &all1, &psos1);
    int bad = 0;
    for (int i = 0; i < 256; i++)
      bad += ((uint32_t *)d_p)[i] != (uint32_t)i + 2;
    CHECK(bad == 0, "compute -> blit -> compute ordered by fences only (%d wrong)", bad);
    if (getenv("TESSERA_D3D11_METAL4") && getenv("TESSERA_D3D11_METAL4")[0] == '0')
      return;
    CHECK(barriers1 == barriers0, "no automatic queue barrier for untracked resources (%llu emitted)", barriers1 - barriers0);
  }
}

/* the same chain over hazard-tracked buffers and no fences: Metal 4 only orders it because the backend tracks hazards */
static void
test_tracked_chain(void) {
  @autoreleasepool {
    obj_handle_t lib = library_from(kChainSrc);
    obj_handle_t inc = compute_pso(lib, "inc");
    void *a_p, *b_p, *c_p, *d_p;
    obj_handle_t a = new_buffer(4096, &a_p), b = new_buffer(4096, &b_p), c = new_buffer(4096, &c_p), d = new_buffer(4096, &d_p);
    for (int i = 0; i < 256; i++)
      ((uint32_t *)a_p)[i] = i;
    memset(b_p, 0, 4096);
    memset(c_p, 0, 4096);
    memset(d_p, 0, 4096);
    uint64_t barriers0, all0, psos0;
    d3d11_m4_get_stats(&barriers0, &all0, &psos0);
    obj_handle_t cb = MTLCommandQueue_commandBuffer(queue);
    NSObject_retain(cb);
    obj_handle_t e1 = MTLCommandBuffer_computeCommandEncoder(cb, false);
    struct wmtcmd_compute_setpso sp = {.type = WMTComputeCommandSetPSO, .pso = inc, .threadgroup_size = {256, 1, 1}};
    struct wmtcmd_compute_setbuffer s0 = {.type = WMTComputeCommandSetBuffer, .buffer = a, .index = 0};
    struct wmtcmd_compute_setbuffer s1 = {.type = WMTComputeCommandSetBuffer, .buffer = b, .index = 1};
    struct wmtcmd_compute_dispatch dd = {.type = WMTComputeCommandDispatch, .size = {1, 1, 1}};
    LINK(sp, s0);
    LINK(s0, s1);
    LINK(s1, dd);
    MTLComputeCommandEncoder_encodeCommands(e1, (struct wmtcmd_base *)&sp);
    MTLCommandEncoder_endEncoding(e1);
    obj_handle_t e2 = MTLCommandBuffer_blitCommandEncoder(cb);
    struct wmtcmd_blit_copy_from_buffer_to_buffer cp = {.type = WMTBlitCommandCopyFromBufferToBuffer, .src = b, .dst = c, .copy_length = 1024};
    MTLBlitCommandEncoder_encodeCommands(e2, (struct wmtcmd_base *)&cp);
    MTLCommandEncoder_endEncoding(e2);
    obj_handle_t e3 = MTLCommandBuffer_computeCommandEncoder(cb, false);
    struct wmtcmd_compute_setpso sp3 = {.type = WMTComputeCommandSetPSO, .pso = inc, .threadgroup_size = {256, 1, 1}};
    struct wmtcmd_compute_setbuffer t0 = {.type = WMTComputeCommandSetBuffer, .buffer = c, .index = 0};
    struct wmtcmd_compute_setbuffer t1 = {.type = WMTComputeCommandSetBuffer, .buffer = d, .index = 1};
    struct wmtcmd_compute_dispatch d3 = {.type = WMTComputeCommandDispatch, .size = {1, 1, 1}};
    LINK(sp3, t0);
    LINK(t0, t1);
    LINK(t1, d3);
    MTLComputeCommandEncoder_encodeCommands(e3, (struct wmtcmd_base *)&sp3);
    MTLCommandEncoder_endEncoding(e3);
    finish(cb);
    NSObject_release(cb);
    uint64_t barriers1, all1, psos1;
    d3d11_m4_get_stats(&barriers1, &all1, &psos1);
    int bad = 0;
    for (int i = 0; i < 256; i++)
      bad += ((uint32_t *)d_p)[i] != (uint32_t)i + 2;
    CHECK(bad == 0, "compute -> blit -> compute over tracked buffers, no fences (%d wrong)", bad);
    if (getenv("TESSERA_D3D11_METAL4") && getenv("TESSERA_D3D11_METAL4")[0] == '0')
      return;
    printf("info : %llu stage-scoped barriers emitted for the tracked chain\n", barriers1 - barriers0);
    CHECK(barriers1 - barriers0 >= 2, "tracked hazards produced barriers (%llu)", barriers1 - barriers0);
  }
}

/* parent released while view + in-flight CB still use it: view must stay resident, then root evicts cleanly once view dies */
static void
test_residency_eviction(void) {
  int m3 = getenv("TESSERA_D3D11_METAL4") && getenv("TESSERA_D3D11_METAL4")[0] == '0';
  @autoreleasepool {
    uint64_t live0, evict0, pend0, trans0;
    d3d11_m4_get_residency_stats(&live0, &evict0, &pend0, &trans0);

    obj_handle_t tex = new_texture(32, 32, WMTPixelFormatRGBA8Unorm,
                                   WMTTextureUsageRenderTarget | WMTTextureUsageShaderRead,
                                   WMTResourceStorageModePrivate);
    struct WMTTextureSwizzleChannels sw = {WMTTextureSwizzleRed, WMTTextureSwizzleGreen,
                                           WMTTextureSwizzleBlue, WMTTextureSwizzleAlpha};
    uint64_t rid = 0;
    obj_handle_t view = MTLTexture_newTextureView(tex, WMTPixelFormatRGBA8Unorm, WMTTextureType2D, 0, 1, 0, 1, sw, &rid);
    void *rb_p = NULL;
    obj_handle_t rb = new_buffer(32 * 32 * 4, &rb_p);
    memset(rb_p, 0, 32 * 32 * 4);

    struct WMTRenderPassInfo rp;
    memset(&rp, 0, sizeof(rp));
    rp.colors[0].texture = tex;
    rp.colors[0].load_action = WMTLoadActionClear;
    rp.colors[0].store_action = WMTStoreActionStore;
    rp.colors[0].clear_color = (struct WMTClearColor){0.0, 1.0, 0.0, 1.0};
    rp.default_raster_sample_count = 1;
    rp.render_target_width = 32;
    rp.render_target_height = 32;
    rp.render_target_array_length = 1;

    obj_handle_t cb1 = MTLCommandQueue_commandBuffer(queue);
    NSObject_retain(cb1);
    obj_handle_t e1 = MTLCommandBuffer_renderCommandEncoder(cb1, &rp);
    MTLCommandEncoder_endEncoding(e1);
    MTLCommandBuffer_commit(cb1);

    /* release parent texture while cb1 is in-flight AND child view is still alive */
    NSObject_release(tex);

    rp.colors[0].texture = view;
    rp.colors[0].clear_color = (struct WMTClearColor){0.0, 0.0, 1.0, 1.0};
    obj_handle_t cb2 = MTLCommandQueue_commandBuffer(queue);
    NSObject_retain(cb2);
    obj_handle_t e2 = MTLCommandBuffer_renderCommandEncoder(cb2, &rp);
    MTLCommandEncoder_endEncoding(e2);
    obj_handle_t be = MTLCommandBuffer_blitCommandEncoder(cb2);
    struct wmtcmd_blit_copy_from_texture_to_buffer cp = {.type = WMTBlitCommandCopyFromTextureToBuffer,
                                                         .src = view,
                                                         .size = {32, 32, 1},
                                                         .dst = rb,
                                                         .offset = 0,
                                                         .bytes_per_row = 32 * 4,
                                                         .bytes_per_image = 32 * 32 * 4};
    MTLBlitCommandEncoder_encodeCommands(be, (struct wmtcmd_base *)&cp);
    MTLCommandEncoder_endEncoding(be);
    finish(cb2);
    MTLCommandBuffer_waitUntilCompleted(cb1);
    NSObject_release(cb1);
    NSObject_release(cb2);

    uint8_t *px = (uint8_t *)rb_p;
    int px_ok = (px[0] == 0 && px[1] == 0 && px[2] == 255 && px[3] == 255);
    CHECK(px_ok, "texture view survives parent release while in-flight (pixel=%u,%u,%u,%u)", px[0], px[1], px[2], px[3]);

    uint64_t live_mid, evict_mid, pend_mid, trans_mid;
    d3d11_m4_get_residency_stats(&live_mid, &evict_mid, &pend_mid, &trans_mid);

    NSObject_release(view);
    NSObject_release(rb);

    /* one follow-up empty CB drains deferred evictions */
    obj_handle_t cb3 = MTLCommandQueue_commandBuffer(queue);
    NSObject_retain(cb3);
    finish(cb3);
    NSObject_release(cb3);

    uint64_t live1, evict1, pend1, trans1;
    d3d11_m4_get_residency_stats(&live1, &evict1, &pend1, &trans1);
    if (!m3) {
      CHECK(trans_mid == trans0, "globally resident render attachments skip transient residency set (%llu created)",
            trans_mid - trans0);
      CHECK(live1 == live0 && evict1 >= evict0 + 2 && pend1 == 0,
            "deferred residency eviction reclaimed parent+buffer (live=%llu->%llu evicted=+%llu pending=%llu)",
            live0, live1, evict1 - evict0, pend1);
    }
  }
}

/* >512 distinct tracked buffers across overlapping CBs: verifies hazard table compaction without permanent ovf latch */
static void
test_hazard_large_working_set(void) {
  int m3 = getenv("TESSERA_D3D11_METAL4") && getenv("TESSERA_D3D11_METAL4")[0] == '0';
  @autoreleasepool {
    obj_handle_t lib = library_from(kChainSrc);
    obj_handle_t inc = compute_pso(lib, "inc");
    uint64_t live0, evict0, pend0, trans0;
    d3d11_m4_get_residency_stats(&live0, &evict0, &pend0, &trans0);

    enum { NBUF = 520 };
    obj_handle_t bufs[NBUF];
    void *ptrs[NBUF];
    for (int i = 0; i < NBUF; i++) {
      bufs[i] = new_buffer(256, &ptrs[i]);
      ((uint32_t *)ptrs[i])[0] = (uint32_t)i;
    }

    int bad = 0;
    for (int i = 0; i + 1 < NBUF; i += 2) {
      obj_handle_t cb = MTLCommandQueue_commandBuffer(queue);
      NSObject_retain(cb);
      obj_handle_t ce = MTLCommandBuffer_computeCommandEncoder(cb, false);
      struct wmtcmd_compute_setpso sp = {.type = WMTComputeCommandSetPSO, .pso = inc, .threadgroup_size = {64, 1, 1}};
      struct wmtcmd_compute_setbuffer b0 = {.type = WMTComputeCommandSetBuffer, .buffer = bufs[i], .index = 0};
      struct wmtcmd_compute_setbuffer b1 = {.type = WMTComputeCommandSetBuffer, .buffer = bufs[i + 1], .index = 1};
      struct wmtcmd_compute_dispatch d = {.type = WMTComputeCommandDispatch, .size = {1, 1, 1}};
      LINK(sp, b0);
      LINK(b0, b1);
      LINK(b1, d);
      MTLComputeCommandEncoder_encodeCommands(ce, (struct wmtcmd_base *)&sp);
      MTLCommandEncoder_endEncoding(ce);
      obj_handle_t be = MTLCommandBuffer_blitCommandEncoder(cb);
      struct wmtcmd_blit_copy_from_buffer_to_buffer cp = {.type = WMTBlitCommandCopyFromBufferToBuffer,
                                                          .src = bufs[i + 1],
                                                          .dst = bufs[i],
                                                          .copy_length = 4};
      MTLBlitCommandEncoder_encodeCommands(be, (struct wmtcmd_base *)&cp);
      MTLCommandEncoder_endEncoding(be);
      finish(cb);
      NSObject_release(cb);
      if (((uint32_t *)ptrs[i])[0] != (uint32_t)i + 1)
        bad++;
    }
    for (int i = 0; i < NBUF; i++)
      NSObject_release(bufs[i]);
    obj_handle_t cb_drain = MTLCommandQueue_commandBuffer(queue);
    NSObject_retain(cb_drain);
    finish(cb_drain);
    NSObject_release(cb_drain);

    uint64_t live1, evict1, pend1, trans1;
    d3d11_m4_get_residency_stats(&live1, &evict1, &pend1, &trans1);
    CHECK(bad == 0, "520 tracked buffers compute->blit chain exact (%d wrong)", bad);
    if (!m3)
      CHECK(live1 == live0 && evict1 >= evict0 + NBUF,
            "all 520 tracked buffers evicted cleanly (live=%llu->%llu evicted=+%llu)", live0, live1, evict1 - evict0);
  }
}

/* encoders follow Metal 3's autoreleased (+0) convention so per-frame pools reclaim encoders and command buffers */
static void
test_encoder_and_cb_lifetime(void) {
  int m3 = getenv("TESSERA_D3D11_METAL4") && getenv("TESSERA_D3D11_METAL4")[0] == '0';
  uint64_t cbs0 = 0, encs0 = 0, cbs1 = 0, encs1 = 0;
  d3d11_m4_get_live_objects(&cbs0, &encs0);
  @autoreleasepool {
    obj_handle_t target = new_texture(32, 32, WMTPixelFormatRGBA8Unorm, WMTTextureUsageRenderTarget,
                                      WMTResourceStorageModePrivate);
    struct WMTRenderPassInfo rp;
    memset(&rp, 0, sizeof(rp));
    rp.colors[0].texture = target;
    rp.colors[0].load_action = WMTLoadActionClear;
    rp.colors[0].store_action = WMTStoreActionStore;
    rp.default_raster_sample_count = 1;
    rp.render_target_width = 32;
    rp.render_target_height = 32;
    rp.render_target_array_length = 1;
    for (int i = 0; i < 30; i++) {
      @autoreleasepool {
        obj_handle_t cb = MTLCommandQueue_commandBuffer(queue);
        NSObject_retain(cb);
        obj_handle_t re = MTLCommandBuffer_renderCommandEncoder(cb, &rp);
        MTLCommandEncoder_endEncoding(re);
        obj_handle_t ce = MTLCommandBuffer_computeCommandEncoder(cb, false);
        MTLCommandEncoder_endEncoding(ce);
        obj_handle_t be = MTLCommandBuffer_blitCommandEncoder(cb);
        MTLCommandEncoder_endEncoding(be);
        finish(cb);
        NSObject_release(cb);
      }
    }
    NSObject_release(target);
  }
  d3d11_m4_get_live_objects(&cbs1, &encs1);
  if (!m3)
    CHECK(cbs1 == cbs0 && encs1 == encs0,
          "autoreleased encoders and command buffers deallocate cleanly (cbs=%llu->%llu encs=%llu->%llu)",
          cbs0, cbs1, encs0, encs1);
}

static void
test_benchmark(void) {
  @autoreleasepool {
    obj_handle_t lib = library_from(kRenderSrc);
    struct WMTRenderPipelineInfo pi;
    memset(&pi, 0, sizeof(pi));
    pi.colors[0].pixel_format = WMTPixelFormatRGBA8Unorm;
    pi.colors[0].write_mask = 0xf;
    pi.rasterization_enabled = true;
    pi.raster_sample_count = 1;
    pi.vertex_function = MTLLibrary_newFunction(lib, "vs");
    pi.fragment_function = MTLLibrary_newFunction(lib, "fs");
    pi.input_primitive_topology = WMTPrimitiveTopologyClassTriangle;
    pi.max_tessellation_factor = 16;
    obj_handle_t err = 0;
    obj_handle_t pso = MTLDevice_newRenderPipelineState(dev, &pi, &err);
    float verts[6] = {-1, -1, 3, -1, -1, 3};
    void *vp;
    obj_handle_t vb = new_buffer(256, &vp);
    memcpy(vp, verts, sizeof(verts));
    obj_handle_t target = new_texture(64, 64, WMTPixelFormatRGBA8Unorm, WMTTextureUsageRenderTarget, WMTResourceStorageModePrivate);
    struct WMTRenderPassInfo rp;
    memset(&rp, 0, sizeof(rp));
    rp.colors[0].texture = target;
    rp.colors[0].load_action = WMTLoadActionClear;
    rp.colors[0].store_action = WMTStoreActionStore;
    rp.default_raster_sample_count = 1;
    rp.render_target_width = 64;
    rp.render_target_height = 64;
    rp.render_target_array_length = 1;

    enum { N = 2000, FRAMES = 20 };
    static struct wmtcmd_render_setbuffer vbs[N];
    static struct wmtcmd_render_setbytes fbs[N];
    static struct wmtcmd_render_draw ds[N];
    float color[4] = {0.2f, 0.4f, 0.6f, 1};
    struct wmtcmd_render_setpso sp = {.type = WMTRenderCommandSetPSO, .pso = pso};
    struct wmtcmd_base *tail = (struct wmtcmd_base *)&sp;
    for (int i = 0; i < N; i++) {
      vbs[i] = (struct wmtcmd_render_setbuffer){.type = WMTRenderCommandSetVertexBuffer, .buffer = vb, .index = 0};
      fbs[i] = (struct wmtcmd_render_setbytes){.type = WMTRenderCommandSetFragmentBytes, .length = 16, .index = 0};
      fbs[i].bytes.ptr = color;
      ds[i] = (struct wmtcmd_render_draw){.type = WMTRenderCommandDraw, .primitive_type = WMTPrimitiveTypeTriangle, .vertex_count = 3, .instance_count = 1};
      tail->next.ptr = &vbs[i];
      vbs[i].next.ptr = &fbs[i];
      fbs[i].next.ptr = &ds[i];
      tail = (struct wmtcmd_base *)&ds[i];
    }

    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    double cpu_ms = 0, wall_ms = 0;
    for (int f = 0; f < FRAMES; f++) {
      @autoreleasepool {
        uint64_t t0 = mach_absolute_time();
        obj_handle_t cb = MTLCommandQueue_commandBuffer(queue);
        NSObject_retain(cb);
        obj_handle_t enc = MTLCommandBuffer_renderCommandEncoder(cb, &rp);
        MTLRenderCommandEncoder_encodeCommands(enc, (struct wmtcmd_base *)&sp);
        MTLCommandEncoder_endEncoding(enc);
        MTLCommandBuffer_commit(cb);
        uint64_t t1 = mach_absolute_time();
        MTLCommandBuffer_waitUntilCompleted(cb);
        uint64_t t2 = mach_absolute_time();
        if (f >= 5) {
          cpu_ms += (double)(t1 - t0) * tb.numer / tb.denom / 1e6;
          wall_ms += (double)(t2 - t0) * tb.numer / tb.denom / 1e6;
        }
        NSObject_release(cb);
      }
    }
    int n = FRAMES - 5;
    printf("bench: %d draws/frame, CPU encode+commit %.3f ms, wall %.3f ms per frame (%s)\n", N, cpu_ms / n, wall_ms / n,
           getenv("TESSERA_D3D11_METAL4") && getenv("TESSERA_D3D11_METAL4")[0] == '0' ? "Metal 3" : "Metal 4");
  }
}

static void
test_post_present(void) {
  @autoreleasepool {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    NSWindow *win = [[NSWindow alloc] initWithContentRect:NSMakeRect(60, 60, 1280, 960)
                                                styleMask:NSWindowStyleMaskTitled
                                                  backing:NSBackingStoreBuffered
                                                    defer:NO];
    win.releasedWhenClosed = NO;
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.bounds = CGRectMake(0, 0, 1280, 960);
    layer.contentsScale = 1.0;
    win.contentView.wantsLayer = YES;
    win.contentView.layer = layer;
    [win orderFront:nil];

    struct WMTLayerProps props = {0};
    props.device = dev;
    props.opaque = true;
    props.framebuffer_only = true; /* winemetal_unix must override to NO when post-chain is active */
    props.contents_scale = 1.0f;
    props.display_sync_enabled = true;
    props.drawable_width = 640;
    props.drawable_height = 480;
    props.pixel_format = WMTPixelFormatBGRA8Unorm;
    MetalLayer_setProps((obj_handle_t)layer, &props);

    int ok = 1;
    for (int f = 0; f < 3; f++) {
      @autoreleasepool {
        obj_handle_t drawable = MetalLayer_nextDrawable((obj_handle_t)layer);
        if (!drawable) { ok = 0; break; }
        id<MTLTexture> dtex = [(id<CAMetalDrawable>)drawable texture];
        struct WMTRenderPassInfo rp;
        memset(&rp, 0, sizeof(rp));
        rp.colors[0].texture = (obj_handle_t)dtex;
        rp.colors[0].load_action = WMTLoadActionClear;
        rp.colors[0].store_action = WMTStoreActionStore;
        rp.colors[0].clear_color = (struct WMTClearColor){0.25, 0.50, 0.75, 1.0};
        rp.default_raster_sample_count = 1;
        rp.render_target_width = 640;
        rp.render_target_height = 480;
        rp.render_target_array_length = 1;

        obj_handle_t cb = MTLCommandQueue_commandBuffer(queue);
        NSObject_retain(cb);
        obj_handle_t enc = MTLCommandBuffer_renderCommandEncoder(cb, &rp);
        MTLCommandEncoder_endEncoding(enc);
        MTLCommandBuffer_presentDrawable(cb, drawable);
        finish(cb);
        if (MTLCommandBuffer_status(cb) != WMTCommandBufferStatusCompleted) ok = 0;
        NSObject_release(cb);
      }
    }
    CHECK(ok && layer.drawableSize.width == 640 && layer.drawableSize.height == 480,
          "d3d11 shared Metal 4 post-chain upscale present (640x480 -> 1280x960, drawableSize restored)");
    [win close];
    [win release];
  }
}

/* Global device MTLResidencySet skips per-CB cb_residency commits, and lazy bump handles small + >256 KB overflow */
static void
test_client_residency_and_lazy_bump(void) {
  int m3 = getenv("TESSERA_D3D11_METAL4") && getenv("TESSERA_D3D11_METAL4")[0] == '0';
  @autoreleasepool {
    obj_handle_t lib = library_from(kChainSrc);
    obj_handle_t inc = compute_pso(lib, "inc");
    obj_handle_t clib = library_from(kComputeSrc);
    obj_handle_t k0 = compute_pso(clib, "k0");
    void *pa = NULL, *pb = NULL;
    obj_handle_t ba = new_buffer(256, &pa);
    obj_handle_t bb = new_buffer(256, &pb);
    ((uint32_t *)pa)[0] = 41;
    ((uint32_t *)pb)[0] = 0;

    obj_handle_t err = 0;
    obj_handle_t rset = MTLDevice_newResidencySet(dev, 8, &err);
    CHECK(rset != 0 && err == 0, "client MTLResidencySet created");
    obj_handle_t allocs[2] = {ba, bb};
    MTLResidencySet_addAllocations(rset, allocs, 2);
    MTLResidencySet_commit(rset);
    MTLCommandQueue_addResidencySet(queue, rset);

    uint64_t c0 = 0, s0 = 0, c1 = 0, s1 = 0, c2 = 0, s2 = 0, c3 = 0, s3 = 0, c4 = 0, s4 = 0;
    d3d11_m4_get_client_residency_stats(&c0, &s0);

    obj_handle_t cb = MTLCommandQueue_commandBuffer(queue);
    NSObject_retain(cb);
    obj_handle_t ce = MTLCommandBuffer_computeCommandEncoder(cb, false);
    struct wmtcmd_compute_setpso sp = {.type = WMTComputeCommandSetPSO, .pso = inc, .threadgroup_size = {64, 1, 1}};
    struct wmtcmd_compute_setbuffer sb0 = {.type = WMTComputeCommandSetBuffer, .buffer = ba, .index = 0};
    struct wmtcmd_compute_setbuffer sb1 = {.type = WMTComputeCommandSetBuffer, .buffer = bb, .index = 1};
    struct wmtcmd_compute_dispatch d = {.type = WMTComputeCommandDispatch, .size = {1, 1, 1}};
    LINK(sp, sb0);
    LINK(sb0, sb1);
    LINK(sb1, d);
    MTLComputeCommandEncoder_encodeCommands(ce, (struct wmtcmd_base *)&sp);
    MTLCommandEncoder_endEncoding(ce);
    finish(cb);
    NSObject_release(cb);

    d3d11_m4_get_client_residency_stats(&c1, &s1);
    CHECK(((uint32_t *)pb)[0] == 42, "globally resident compute inc: got %u (want 42)", ((uint32_t *)pb)[0]);
    if (!m3)
      CHECK(c1 == c0 && s1 >= s0 + 2,
            "global residency skipped per-CB residency commit (commits=+%llu skips=+%llu)",
            c1 - c0, s1 - s0);

    /* Even after removing from client residency set, device global residency keeps registered buffers resident */
    MTLResidencySet_removeAllocations(rset, allocs, 2);
    MTLResidencySet_commit(rset);
    ((uint32_t *)pa)[0] = 99;
    obj_handle_t cb2 = MTLCommandQueue_commandBuffer(queue);
    NSObject_retain(cb2);
    obj_handle_t ce2 = MTLCommandBuffer_computeCommandEncoder(cb2, false);
    MTLComputeCommandEncoder_encodeCommands(ce2, (struct wmtcmd_base *)&sp);
    MTLCommandEncoder_endEncoding(ce2);
    finish(cb2);
    NSObject_release(cb2);

    d3d11_m4_get_client_residency_stats(&c2, &s2);
    CHECK(((uint32_t *)pb)[0] == 100, "post-client-remove compute inc: got %u (want 100)", ((uint32_t *)pb)[0]);
    if (!m3)
      CHECK(c2 == c1 && s2 >= s1 + 2,
            "global residency remained active after client set remove (commits=+%llu skips=+%llu)",
            c2 - c1, s2 - s1);

    /* Lazy bump small allocation (16B) uses globally resident slot->bump with zero per-CB residency commits */
    ((uint32_t *)pa)[0] = 10;
    ((uint32_t *)pb)[0] = 0;
    uint32_t params_small[4] = {3, 7, 0, 0};
    obj_handle_t cb3 = MTLCommandQueue_commandBuffer(queue);
    NSObject_retain(cb3);
    obj_handle_t ce3 = MTLCommandBuffer_computeCommandEncoder(cb3, false);
    struct wmtcmd_compute_setpso spk = {.type = WMTComputeCommandSetPSO, .pso = k0, .threadgroup_size = {64, 1, 1}};
    struct wmtcmd_compute_setbytes bys = {.type = WMTComputeCommandSetBytes, .length = sizeof(params_small), .index = 2};
    bys.bytes.ptr = params_small;
    LINK(spk, sb0);
    LINK(sb0, sb1);
    LINK(sb1, bys);
    LINK(bys, d);
    MTLComputeCommandEncoder_encodeCommands(ce3, (struct wmtcmd_base *)&spk);
    MTLCommandEncoder_endEncoding(ce3);
    finish(cb3);
    NSObject_release(cb3);

    d3d11_m4_get_client_residency_stats(&c3, &s3);
    CHECK(((uint32_t *)pb)[0] == 37, "lazy bump small SetBytes: got %u (want 37)", ((uint32_t *)pb)[0]);
    if (!m3)
      CHECK(c3 == c2, "lazy slot->bump skipped per-CB residency commit (commits=+%llu)", c3 - c2);

    /* Lazy bump >256 KB overflow (70 x 4096B = 280 KB) allocates transient extra buffer cleanly */
    enum { NOVER = 70 };
    uint32_t big_block[1024];
    memset(big_block, 0, sizeof(big_block));
    big_block[0] = 5;
    big_block[1] = 11;
    struct wmtcmd_compute_setbytes over_cmds[NOVER];
    ((uint32_t *)pa)[0] = 12;
    ((uint32_t *)pb)[0] = 0;
    obj_handle_t cb4 = MTLCommandQueue_commandBuffer(queue);
    NSObject_retain(cb4);
    obj_handle_t ce4 = MTLCommandBuffer_computeCommandEncoder(cb4, false);
    LINK(spk, sb0);
    LINK(sb0, sb1);
    struct wmtcmd_base *tail = (struct wmtcmd_base *)&sb1;
    for (int i = 0; i < NOVER; i++) {
      over_cmds[i] = (struct wmtcmd_compute_setbytes){.type = WMTComputeCommandSetBytes, .length = sizeof(big_block), .index = 2};
      over_cmds[i].bytes.ptr = big_block;
      tail->next.ptr = &over_cmds[i];
      tail = (struct wmtcmd_base *)&over_cmds[i];
    }
    tail->next.ptr = &d;
    MTLComputeCommandEncoder_encodeCommands(ce4, (struct wmtcmd_base *)&spk);
    MTLCommandEncoder_endEncoding(ce4);
    finish(cb4);
    NSObject_release(cb4);

    d3d11_m4_get_client_residency_stats(&c4, &s4);
    CHECK(((uint32_t *)pb)[0] == 71, "lazy bump >256KB overflow SetBytes: got %u (want 71)", ((uint32_t *)pb)[0]);
    if (!m3)
      CHECK(c4 == c3 + 1, "bump overflow transient extra committed via cb_residency (commits=+%llu)", c4 - c3);

    NSObject_release(rset);
    NSObject_release(ba);
    NSObject_release(bb);
  }
}

int
main(void) {
  @autoreleasepool {
    obj_handle_t devices = WMTCopyAllDevices();
    dev = NSArray_object(devices, 0);
    queue = MTLDevice_newCommandQueue(dev, 64);
    const char *mode = getenv("TESSERA_D3D11_METAL4");
    printf("device queue created (TESSERA_D3D11_METAL4=%s)\n", mode ? mode : "unset");
    test_lifecycle();
    test_blit();
    test_compute();
    test_render();
    test_sync();
    test_spatial_scaler();
    test_pso_and_archive();
    test_untracked_fences();
    test_tracked_chain();
    test_residency_eviction();
    test_hazard_large_working_set();
    test_encoder_and_cb_lifetime();
    test_client_residency_and_lazy_bump();
    if (!(mode && mode[0] == '0') && getenv("TESSERA_D3D11_POST") && atoi(getenv("TESSERA_D3D11_POST")) != 0)
      test_post_present();
    test_benchmark();
  }
  uint64_t barriers, all, psos;
  d3d11_m4_get_stats(&barriers, &all, &psos);
  int m3 = getenv("TESSERA_D3D11_METAL4") && getenv("TESSERA_D3D11_METAL4")[0] == '0';
  printf("stats: %llu stage-scoped barriers (%llu with MTLStageAll), %llu Metal 4 pipelines compiled\n", barriers, all, psos);
  if (!m3) {
    CHECK(all == 0, "no MTLStageAll barrier was ever emitted");
    CHECK(psos > 0, "pipelines were compiled by the Metal 4 compiler");
  }
  printf(g_fail ? "FAILED: %d check(s)\n" : "all checks passed\n", g_fail);
  return g_fail ? 1 : 0;
}
