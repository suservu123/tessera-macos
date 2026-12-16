cbuffer C : register(b0) { float4 slice_color[2]; };

struct VSIn { float2 pos : POSITION; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
struct GSOut {
  float4 pos : SV_Position;
  float4 color : TEXCOORD1;
  nointerpolation uint layer : SV_RenderTargetArrayIndex;
};

VSOut vs_main(VSIn i) {
  VSOut o;
  o.pos = float4(i.pos, 0, 1);
  o.uv = i.uv;
  return o;
}

[maxvertexcount(6)]
void gs_main(triangle VSOut v[3], inout TriangleStream<GSOut> s) {
  for (uint l = 0; l < 2; l++) {
    for (uint k = 0; k < 3; k++) {
      GSOut o;
      o.pos = v[k].pos;
      o.color = slice_color[l] * (v[k].uv.x >= 0 ? 1 : 0);
      o.layer = l;
      s.Append(o);
    }
    s.RestartStrip();
  }
}

float4 ps_main(GSOut i) : SV_Target0 { return i.color; }
