cbuffer C : register(b0) { float4 color; float segs; float half_w; float pad0; float pad1; };
Buffer<float3> guides : register(t0);

struct EmptyVS {};
struct CP { float4 pos : POS; };
struct DSOut { float4 pos : POSITION; };
struct GSOut { float4 pos : SV_Position; };

EmptyVS vs_main(uint vid : SV_VertexID) {
  EmptyVS o;
  return o;
}

struct PC { float edges[2] : SV_TessFactor; };
PC pc_iso(InputPatch<EmptyVS, 1> p) {
  PC o;
  o.edges[0] = 1.0;
  o.edges[1] = segs;
  return o;
}

[domain("isoline")] [partitioning("integer")] [outputtopology("line")] [outputcontrolpoints(2)]
[patchconstantfunc("pc_iso")]
CP hs_main(InputPatch<EmptyVS, 1> p, uint cid : SV_OutputControlPointID, uint pid : SV_PrimitiveID) {
  CP o;
  float3 g = guides[pid * 2 + cid];
  o.pos = float4(g.xy, 0, 1);
  return o;
}

[domain("isoline")]
DSOut ds_main(PC pc, float2 uv : SV_DomainLocation, const OutputPatch<CP, 2> p) {
  DSOut o;
  o.pos = lerp(p[0].pos, p[1].pos, uv.x);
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
