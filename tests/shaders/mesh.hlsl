cbuffer Frame : register(b0) {
  float4x4 mvp;
  float4 tint;
};

struct VSIn {
  float3 pos : POSITION;
  float4 col : COLOR0;
  float2 offset : TEXCOORD3;
};

struct VSOut {
  float4 pos : SV_Position;
  float4 col : COLOR0;
};

VSOut vs_main(VSIn i) {
  VSOut o;
  o.pos = mul(mvp, float4(i.pos.xy + i.offset, i.pos.z, 1));
  o.col = i.col * tint;
  return o;
}

float4 ps_main(VSOut i) : SV_Target0 { return i.col; }
