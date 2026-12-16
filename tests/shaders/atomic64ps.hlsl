RWTexture2D<uint64_t> V : register(u0);

uint hash(uint x) {
  x ^= x >> 16; x *= 0x7feb352d; x ^= x >> 15; x *= 0x846ca68b; x ^= x >> 16;
  return x;
}
struct VSOut { float4 pos : SV_Position; nointerpolation uint inst : INST; };
VSOut vs_main(uint id : SV_VertexID, uint inst : SV_InstanceID) {
  VSOut o;
  float2 uv = float2((id << 1) & 2, id & 2);
  o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
  o.inst = inst;
  return o;
}
void ps_main(VSOut i) {
  uint2 p = uint2(i.pos.xy);
  uint depth = hash(i.inst * 131u + p.x * 7u + p.y * 977u) % 20u + 1u;
  uint64_t v = ((uint64_t)depth << 32) | (uint64_t)(i.inst + 1u);
  InterlockedMax(V[p], v);
}
