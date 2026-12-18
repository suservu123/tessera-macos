#pragma once

#include <cstdint>

@class NSError;

namespace d3d12mtl::backend {

struct Device;
struct Queue;

bool gpu_guard_tripped();
void gpu_guard_register_queue(Queue *q);
void gpu_guard_unregister_queue(Queue *q);
void gpu_guard_note_commit(Queue *q, uint64_t commit_id, uint64_t submit_id);
void gpu_guard_note_complete(Queue *q, uint64_t commit_id, NSError *err);
uint32_t gpu_guard_dispatch_clamp_limit();
bool gpu_guard_check_dispatch_limit(uint32_t x, uint32_t y, uint32_t z, const char *pso_name);
uint64_t gpu_guard_phys_footprint_bytes();
bool gpu_guard_exceeds_footprint_cap(Device *d, uint64_t add_bytes);
void gpu_guard_check_wired_before_commit(Device *d);
bool gpu_guard_shader_is_refused(uint64_t hash);
void gpu_guard_shader_record_refused(uint64_t hash, const char *stage_tag, const char *reason);
void gpu_guard_write_exit_reason(const char *kind, int exit_code, const char *detail);

}
