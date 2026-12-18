#pragma once

#include <cstdint>

namespace d3d12mtl::backend {

struct Device;

enum class PsoQosTier : uint8_t {
  Burst = 0,
  Utility = 1,
  Background = 2,
};

PsoQosTier pso_qos_current_tier();
void pso_qos_apply_worker(PsoQosTier *last_applied);
void pso_qos_note_present(Device *d, double now_s);
void pso_qos_note_enqueue(Device *d, uint32_t in_flight);
void pso_qos_note_gpu_busy(double gpu_busy_pct);
unsigned pso_qos_ecore_limit();
bool pso_qos_ecore_housekeeping_enabled();
void pso_qos_pin_ecore(const char *thread_name);
void pso_qos_set_wake_callback(void (*cb)());

}
