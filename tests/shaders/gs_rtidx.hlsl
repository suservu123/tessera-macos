cbuffer C : register(b0) { float4 slice_color[2]; };

struct VSIn {
  float2 pos : POSITION;
  float2 uv : TEXCOORD0;
  uint iid : SV_InstanceID;
};

struct VSOut {
  float2 uv : TEXCOORD0;
  float4 pos : SV_Position;
  nointerpolation uint slice : TEXCOORD1;
};

struct GSOut {
  float2 uv : TEXCOORD0;
  float4 pos : SV_Position;
  nointerpolation uint slice : SV_RenderTargetArrayIndex;
};

VSOut vs_main(VSIn i) {
  VSOut o;
  o.uv = i.uv;
  o.pos = float4(i.pos, 0, 1);
  o.slice = i.iid;
  return o;
}

[maxvertexcount(3)]
void gs_main(triangle VSOut v[3], inout TriangleStream<GSOut> s) {
  [unroll]
  for (uint k = 0; k < 3; k++) {
    GSOut o;
    o.uv = v[k].uv;
    o.pos = v[k].pos;
    o.slice = v[k].slice;
    s.Append(o);
  }
}

float4 ps_main(GSOut i) : SV_Target0 {
  return slice_color[i.slice] * (i.uv.x >= 0.0f ? 1.0f : 0.0f);
}
