struct VSIn {
  float2 pos : POSITION;
  uint value : TEXCOORD0;
};
struct VSOut {
  float4 pos : SV_Position;
  nointerpolation uint value : TEXCOORD0;
};
VSOut vs_main(VSIn i) {
  VSOut o;
  o.pos = float4(i.pos, 0, 1);
  o.value = i.value;
  return o;
}
uint ps_main(VSOut i) : SV_Target0 { return i.value; }
