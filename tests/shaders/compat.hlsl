#define RS "RootConstants(num32BitConstants=4, b0)"

cbuffer Tint : register(b0) { float4 tint; };

struct VSOut { float4 pos : SV_Position; };

[RootSignature(RS)]
VSOut vs_main(uint vid : SV_VertexID) {
  float2 uv = float2((vid << 1) & 2, vid & 2);
  VSOut o;
  o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
  return o;
}

[RootSignature(RS)]
float4 ps_main(VSOut i) : SV_Target0 { return tint; }
