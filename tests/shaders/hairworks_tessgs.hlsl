cbuffer C : register(b0) { float4 color; float segs; float half_w; float pad0; float pad1; };
Buffer<float3> offsets : register(t0);

struct VSIn { float2 pos : POSITION; };
struct CP { float4 pos : POS; };
struct DSOut { float4 pos : POSITION; };
struct GSOut { float4 pos : SV_Position; };

CP vs_main(VSIn i) {
  CP o;
  o.pos = float4(i.pos, 0, 1);
  return o;
}

struct PC { float edges[2] : SV_TessFactor; };
PC pc_iso(InputPatch<CP, 2> p) {
  PC o;
  o.edges[0] = 1.0;
  o.edges[1] = segs;
  return o;
}

[domain("isoline")] [partitioning("integer")] [outputtopology("line")] [outputcontrolpoints(2)]
[patchconstantfunc("pc_iso")]
CP hs_main(InputPatch<CP, 2> p, uint i : SV_OutputControlPointID) { return p[i]; }

[domain("isoline")]
DSOut ds_main(PC pc, float2 uv : SV_DomainLocation, const OutputPatch<CP, 2> p) {
  DSOut o;
  float3 off = offsets[0];
  o.pos = lerp(p[0].pos, p[1].pos, uv.x) + float4(off.xy, 0, 0);
  return o;
}

[maxvertexcount(4)]
void gs_main(line DSOut inp[2], inout TriangleStream<GSOut> tri) {
  float2 p0 = inp[0].pos.xy;
  float2 p1 = inp[1].pos.xy;
  float2 dir = normalize(p1 - p0);
  float2 n = float2(-dir.y, dir.x) * half_w;
  GSOut v;
  v.pos = float4(p0 - n, 0, 1); tri.Append(v);
  v.pos = float4(p0 + n, 0, 1); tri.Append(v);
  v.pos = float4(p1 - n, 0, 1); tri.Append(v);
  v.pos = float4(p1 + n, 0, 1); tri.Append(v);
  tri.RestartStrip();
}

float4 ps_main(GSOut i) : SV_Target0 { return color; }
