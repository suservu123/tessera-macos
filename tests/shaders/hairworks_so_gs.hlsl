struct VSOut {
  float3 pos : POSITION;
  float3 tan : TANGENT;
};

[maxvertexcount(1)]
void gs_main(point VSOut inp[1], uint pid : SV_PrimitiveID, inout PointStream<VSOut> s) {
  VSOut o = inp[0];
  o.pos.x += (float)pid * 100.0;
  o.tan.z += 1.0;
  s.Append(o);
}
