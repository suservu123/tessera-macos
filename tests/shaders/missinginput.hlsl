struct VSIn {
  float2 pos : POSITION;
  float4 col : COLOR0;
  uint4 idx : BLENDINDICES0;
};
struct VSOut {
  float4 pos : SV_Position;
  float4 col : COLOR0;
};
VSOut vs_main(VSIn i) {
  VSOut o;
  o.pos = float4(i.pos, 0, 1);

  o.col = float4(0.5, 0.5, 0.5, 1) + i.col + float4(i.idx) * 0.125;
  return o;
}
float4 ps_main(VSOut i) : SV_Target0 { return i.col; }
