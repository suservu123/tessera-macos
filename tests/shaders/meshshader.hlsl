#define W 64.0
#define H 4.0
cbuffer C : register(b0) { uint row; };
struct V { float4 pos : SV_Position; nointerpolation uint value : VALUE; };
struct Payload { uint base; uint magic; };

float4 ndc(float x, float y) { return float4(x / W * 2 - 1, 1 - y / H * 2, 0, 1); }

#define EMIT(col, val)                                                                             \
  SetMeshOutputCounts(4, 2);                                                                       \
  v[0].pos = ndc(col, row); v[1].pos = ndc(col + 1, row);                                          \
  v[2].pos = ndc(col, row + 1); v[3].pos = ndc(col + 1, row + 1);                                  \
  for (uint k = 0; k < 4; k++) v[k].value = val;                                                   \
  tri[0] = uint3(0, 1, 2); tri[1] = uint3(1, 3, 2);

[numthreads(1, 1, 1)] [outputtopology("triangle")]
void ms_main(uint3 g : SV_GroupID, out vertices V v[4], out indices uint3 tri[2]) {
  uint col = g.x + g.y * 4 + g.z * 8;
  EMIT(col, (row + 1) * 1000 + col)
}

groupshared Payload P;
[numthreads(4, 1, 1)]
void as_main(uint3 g : SV_GroupID, uint t : SV_GroupIndex) {
  if (t == 0) P.base = g.x * 4;
  if (t == 1) P.magic = 0xABC;
  GroupMemoryBarrierWithGroupSync();
  DispatchMesh(4, 1, 1, P);
}

[numthreads(1, 1, 1)] [outputtopology("triangle")]
void ms1_main(uint3 g : SV_GroupID, in payload Payload p, out vertices V v[4], out indices uint3 tri[2]) {
  uint col = p.base + g.x;
  EMIT(col, p.magic == 0xABC ? (row + 1) * 1000 + col : 9999)
}

uint ps_main(V i) : SV_Target0 { return i.value; }
