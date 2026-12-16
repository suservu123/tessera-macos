cbuffer C : register(b0) { float4 color; float factor; };

struct VSIn { float2 pos : POSITION; };
struct CP { float4 pos : POS; };
struct DSOut { float4 pos : SV_Position; };

CP vs_main(VSIn i) {
  CP o;
  o.pos = float4(i.pos, 0, 1);
  return o;
}

struct PC3 { float edges[3] : SV_TessFactor; float inside : SV_InsideTessFactor; };
PC3 pc3(InputPatch<CP, 3> p) {
  PC3 o;
  o.edges[0] = o.edges[1] = o.edges[2] = factor;
  o.inside = factor;
  return o;
}
[domain("tri")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(3)]
[patchconstantfunc("pc3")]
CP hs_main(InputPatch<CP, 3> p, uint i : SV_OutputControlPointID) { return p[i]; }

[domain("tri")]
DSOut ds_main(PC3 pc, float3 uvw : SV_DomainLocation, const OutputPatch<CP, 3> p) {
  DSOut o;
  o.pos = p[0].pos * uvw.x + p[1].pos * uvw.y + p[2].pos * uvw.z;
  return o;
}

struct PC4 { float edges[4] : SV_TessFactor; float inside[2] : SV_InsideTessFactor; };
PC4 pc1(InputPatch<CP, 1> p) {
  PC4 o;
  o.edges[0] = o.edges[1] = o.edges[2] = o.edges[3] = factor;
  o.inside[0] = o.inside[1] = factor;
  return o;
}
[domain("quad")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(1)]
[patchconstantfunc("pc1")]
CP hs1_main(InputPatch<CP, 1> p, uint i : SV_OutputControlPointID) { return p[0]; }

[domain("quad")]
DSOut ds1_main(PC4 pc, float2 uv : SV_DomainLocation, const OutputPatch<CP, 1> p) {
  DSOut o;
  o.pos = float4(p[0].pos.xy + (uv * 2 - 1) * 0.5, 0, 1);
  return o;
}

float4 ps_main(DSOut i) : SV_Target0 { return color; }
