#ifndef DXIL_PATCH_FFI_H
#define DXIL_PATCH_FFI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct DxilRsBuf {
    uint8_t *ptr;
    size_t len;
    size_t cap;
} DxilRsBuf;

void dxil_rs_buf_free(DxilRsBuf *buf);

bool dxil_rs_uses_cull_distance(const void *code, size_t size);
bool dxil_rs_uses_i64_atomics(const void *code, size_t size);
bool dxil_rs_uses_tex_uav(const void *code, size_t size);
bool dxil_rs_uses_typed_buffers(const void *code, size_t size);

int dxil_rs_rewrite_cull(const char *ir, size_t ir_len, DxilRsBuf *out_ir);
int dxil_rs_rewrite_const_div(const char *ir, size_t ir_len, DxilRsBuf *out_ir);
int dxil_rs_rewrite_ps_returns(const char *ir, size_t ir_len, DxilRsBuf *out_ir);
int dxil_rs_rewrite_vsm_earlyz(const char *ir, size_t ir_len, DxilRsBuf *out_ir);
int dxil_rs_rewrite_typed(const char *ir, size_t ir_len, DxilRsBuf *out_ir, DxilRsBuf *out_err);
int dxil_rs_rewrite_logic(const char *ir, size_t ir_len, const uint32_t *ops8,
                          DxilRsBuf *out_ir, DxilRsBuf *out_err);

#ifdef __cplusplus
}
#endif

#endif
