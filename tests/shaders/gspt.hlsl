struct VSOut { float4 pos : SV_Position; float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2;
               float4 t3 : TEXCOORD3; float4 t4 : TEXCOORD4; float4 t5 : TEXCOORD5; };
struct GSOut { float4 pos : SV_Position; float4 t0 : TEXCOORD0; uint4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2;
               float4 t3 : TEXCOORD3; float4 t4 : TEXCOORD4; float4 t5 : TEXCOORD5; float3 t6 : TEXCOORD6;
               float3 t7 : TEXCOORD7; float3 t8 : TEXCOORD8; float4 t10 : TEXCOORD10; float3 t13 : TEXCOORD13; };

VSOut vs_main(uint id : SV_VertexID) {
  VSOut o;
  o.pos = float4(((id % 64) + 0.5) / 32 - 1, 1 - ((id / 64) + 0.5) / 32, 0, 1);
  o.t0 = o.t1 = o.t2 = o.t3 = o.t4 = o.t5 = float4(1, 0, 1, 1);
  return o;
}

[maxvertexcount(8)]
void gs_main(point VSOut v[1], inout TriangleStream<GSOut> s) {
  const float h = 1.0 / 64;
  for (uint k = 0; k < 4; k++) {
    GSOut o;
    o.pos = v[0].pos + float4(k & 1 ? h : -h, k & 2 ? -h : h, 0, 0);
    o.t0 = v[0].t0 * v[0].t1 * v[0].t2 * v[0].t3 * v[0].t4 * v[0].t5;
    o.t1 = k;
    o.t2 = o.t3 = o.t4 = o.t5 = o.t10 = o.t0;
    o.t6 = o.t7 = o.t8 = o.t13 = o.t0.xyz;
    s.Append(o);
  }
}

float4 ps_main(GSOut i) : SV_Target0 { return i.t0 * i.t5 * float4(i.t13, 1); }
