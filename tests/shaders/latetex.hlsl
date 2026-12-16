cbuffer C : register(b0) { uint iterations; };
Texture2D<float4> pos_tex : register(t0);

float4 vs_main(uint id : SV_VertexID) : SV_Position { return pos_tex.Load(int3(id, 0, 0)); }
float4 ps_main(float4 p : SV_Position) : SV_Target0 {
  float x = p.x * 1e-6f;
  for (uint i = 0; i < iterations; i++) x = frac(x * 1.0001f + 0.37f);
  uint id = (uint)p.x;
  float2 uv = float2((id << 1) & 2, id & 2);
  return float4(uv * float2(2, -2) + float2(-1, 1), x * 1e-9f, 1);
}
