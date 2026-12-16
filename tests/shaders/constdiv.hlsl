StructuredBuffer<uint> in_div : register(t0);
RWStructuredBuffer<uint4> out_res : register(u0);

[numthreads(64, 1, 1)]
void cs_main(uint3 tid : SV_DispatchThreadID) {
  uint d = in_div[tid.x];
  int sd = (int)d;
  uint uq = 0xfffffffeu / d;
  uint ur = 0xfffffffeu % d;
  int sq = (-2) / sd;
  int sr = (-2) % sd;
  out_res[tid.x] = uint4(uq, ur, asuint(sq), asuint(sr));
}
