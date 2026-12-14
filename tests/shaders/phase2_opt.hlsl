// Phase 2 core verification compute shader:
// Exercises power-of-2 float fdiv, constant float fdiv, power-of-2 udiv/urem,
// MUL-03 constant dividend (0xfffffffe / d), and indirect multi-dispatch atomic increment.
StructuredBuffer<uint> in_vals : register(t0);
RWStructuredBuffer<uint4> out_res : register(u0);
RWByteAddressBuffer counter_buf : register(u1);

[numthreads(64, 1, 1)]
void cs_main(uint3 tid : SV_DispatchThreadID) {
  uint i = tid.x;
  uint raw = in_vals[i];
  float fv = (float)(raw + 1u);
  float f_pow2 = fv / 8.0f;
  float f_c3 = fv / 3.0f;
  uint u_div = raw / 16u;
  uint u_rem = raw % 16u;
  uint mul03 = 0xfffffffeu / max(1u, raw);
  out_res[i] = uint4(asuint(f_pow2), asuint(f_c3), (u_div << 16) | (u_rem & 0xffffu), mul03);
  uint prev;
  counter_buf.InterlockedAdd(0, 1u, prev);
}
