Texture2D<float4> t : register(t0);
struct VSOut {
  float4 pos : SV_Position;
  nointerpolation float4 c : COLOR;
};
VSOut vs_main(uint vid : SV_VertexID) {
  float2 uv = float2((vid << 1) & 2, vid & 2);
  VSOut o;
  o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
  o.c = t.Load(int3(700, 700, 0));
  return o;
}
float4 ps_main(VSOut i) : SV_Target0 { return i.c; }
