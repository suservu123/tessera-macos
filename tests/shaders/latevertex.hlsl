RWStructuredBuffer<float4> pos_out : register(u0);
StructuredBuffer<float4> pos_in : register(t0);
cbuffer C : register(b0) { uint iterations; uint last; };

[numthreads(64, 1, 1)] void cs_main(uint id : SV_DispatchThreadID) {
  float x = id * 1e-6f;
  for (uint i = 0; i < iterations; i++) x = frac(x * 1.0001f + 0.37f);
  if (id >= last - 2 && id <= last) {
    id = last - id;
    float2 uv = float2((id << 1) & 2, id & 2);
    pos_out[id] = float4(uv * float2(2, -2) + float2(-1, 1), x * 1e-9f, 1);
  }
}

float4 vs_main(uint id : SV_VertexID) : SV_Position { return pos_in[id]; }
float4 ps_main() : SV_Target0 { return float4(0, 1, 0, 1); }
