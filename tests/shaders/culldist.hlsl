struct VSOut {
  float4 pos : SV_Position;
  float cull : SV_CullDistance0;
};
VSOut vs_main(uint id : SV_VertexID) {
  const float2 quad[6] = {float2(-1, -1), float2(-1, 1), float2(0, 1), float2(-1, -1), float2(0, 1), float2(0, -1)};
  VSOut o;
  o.pos = float4(quad[id % 6] + float2(id < 6 ? 0 : 1, 0), 0, 1);
  o.cull = id < 6 ? -1 : 1;
  return o;
}
float4 ps_main(VSOut i) : SV_Target0 { return float4(0, 1, 0, 1); }
