RWTexture2D<uint64_t> V : register(u0);

uint hash32(uint x) {
  x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
  return x;
}

[numthreads(8, 8, 1)]
void cs_main(uint3 tid : SV_DispatchThreadID) {
  if (tid.x >= 64 || tid.y >= 32) return;
  if (((tid.x / 8) + (tid.y / 8)) & 1u) {

    uint64_t v = ((uint64_t)asuint(0.75f) << 32) | 0xBEEFu;
    InterlockedMax(V[tid.xy], v);
  }
}

struct VSOut { float4 pos : SV_Position; nointerpolation uint inst : INST; };

VSOut vs_main(uint id : SV_VertexID, uint inst : SV_InstanceID) {
  VSOut o;
  float2 uv = float2((id << 1) & 2, id & 2);
  uint level = hash32(inst * 0x9E3779B1u ^ 7u) % 20u;
  o.pos = float4(uv * float2(2, -2) + float2(-1, 1), (float)(level + 1u) * 0.015625f, 1);
  o.inst = inst;
  return o;
}

void ps_main(VSOut i) {
  uint64_t v = ((uint64_t)asuint(i.pos.z) << 32) | (uint64_t)(i.inst + 1u);
  InterlockedMax(V[uint2(i.pos.xy)], v);
}
