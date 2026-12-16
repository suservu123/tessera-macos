#ifndef D3D11_M4_RESIDENCY_BATCH_H
#define D3D11_M4_RESIDENCY_BATCH_H

#import <Metal/Metal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  id *pending_adds;
  size_t pending_adds_n;
  size_t pending_adds_cap;
  uint64_t pending_add_bytes;
  size_t pending_removes_n;
  uint64_t pending_remove_bytes;
  double last_commit_t;
  double burst_tokens;
  double last_refill_t;
  _Atomic uint32_t has_adds;
  BOOL bump_dirty;
} D3D11M4ResBatch;

void d3d11_m4_res_batch_init(D3D11M4ResBatch *b, double now);
void d3d11_m4_res_batch_destroy(D3D11M4ResBatch *b);
bool d3d11_m4_res_batch_stage_add(D3D11M4ResBatch *b, id alloc, uint64_t bytes);
bool d3d11_m4_res_batch_unstage_add(D3D11M4ResBatch *b, id alloc);
void d3d11_m4_res_batch_note_remove(D3D11M4ResBatch *b, uint64_t bytes);
void d3d11_m4_res_batch_note_bump(D3D11M4ResBatch *b);
bool d3d11_m4_res_batch_needs_work(const D3D11M4ResBatch *b);
bool d3d11_m4_res_batch_should_commit(const D3D11M4ResBatch *b, double now, bool force);
void d3d11_m4_res_batch_take_adds(D3D11M4ResBatch *b, id **out_adds, size_t *out_n);
void d3d11_m4_res_batch_mark_committed(D3D11M4ResBatch *b, double now);

#ifdef __cplusplus
}
#endif

#endif
