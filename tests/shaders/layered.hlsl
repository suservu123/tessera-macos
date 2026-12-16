struct VSOut {
  float4 pos : SV_Position;
  nointerpolation uint layer : SV_RenderTargetArrayIndex;
};

VSOut vs_main(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
  float2 uv = float2((vid << 1) & 2, vid & 2);
  VSOut o;
  o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
  o.layer = iid;
  return o;
}

float4 ps_main(VSOut i) : SV_Target0 { return i.layer == 0 ? float4(1, 0, 0, 1) : float4(0, 1, 0, 1); }
