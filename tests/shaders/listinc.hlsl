cbuffer P : register(b0) { uint k; uint n; };
RWStructuredBuffer<uint> src : register(u0);
RWStructuredBuffer<uint> dst : register(u1);

[numthreads(64, 1, 1)]
void cs_main(uint i : SV_DispatchThreadID) {
  uint v = src[n - 1 - i];
  for (uint j = 0; j < 16; j++) v = v * 3u + k + j;
  dst[i] = v;
}
