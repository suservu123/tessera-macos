cbuffer C : register(b0) { float4 c0; float4 c1; };
struct Out { float4 t0 : SV_Target0; float4 t1 : SV_Target1; };
float4 vs_main(uint id : SV_VertexID) : SV_Position {
  float2 uv = float2((id << 1) & 2, id & 2);
  return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
Out ps_main() {
  Out o;
  o.t0 = c0;
  o.t1 = c1;
  return o;
}
