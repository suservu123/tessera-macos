#ifndef DXIL_PATCH_RS_H
#define DXIL_PATCH_RS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

int dxil_seam_uses_cull_distance(const uint8_t *code, size_t code_len);
int dxil_seam_uses_i64_atomics(const uint8_t *code, size_t code_len);
int dxil_seam_uses_tex_uav(const uint8_t *code, size_t code_len);
int dxil_seam_uses_typed_buffers(const uint8_t *code, size_t code_len);
int dxil_seam_rewrite_cull(const uint8_t *ir, size_t ir_len, uint8_t *out, size_t out_len, size_t *written);
int dxil_seam_rewrite_const_div(const uint8_t *ir, size_t ir_len, uint8_t *out, size_t out_len, size_t *written);
int dxil_seam_rewrite_ps_returns(const uint8_t *ir, size_t ir_len, uint8_t *out, size_t out_len, size_t *written);

int rust_anything_dxil_seam_uses_cull_distance(const uint8_t *code, size_t code_len);
int rust_anything_dxil_seam_uses_i64_atomics(const uint8_t *code, size_t code_len);
int rust_anything_dxil_seam_uses_tex_uav(const uint8_t *code, size_t code_len);
int rust_anything_dxil_seam_uses_typed_buffers(const uint8_t *code, size_t code_len);
int rust_anything_dxil_seam_rewrite_cull(const uint8_t *ir, size_t ir_len, uint8_t *out, size_t out_len, size_t *written);
int rust_anything_dxil_seam_rewrite_const_div(const uint8_t *ir, size_t ir_len, uint8_t *out, size_t out_len, size_t *written);
int rust_anything_dxil_seam_rewrite_ps_returns(const uint8_t *ir, size_t ir_len, uint8_t *out, size_t out_len, size_t *written);

#endif
