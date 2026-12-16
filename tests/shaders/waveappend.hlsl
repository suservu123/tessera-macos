struct Request { uint a, b, c; };
RWStructuredBuffer<Request> o : register(u0);

cbuffer P : register(b0) { uint frame; uint max_records; };

uint hash32(uint x) {
  x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
  return x;
}

void append(uint tid, uint k) {
  uint index;
  const uint add = WaveActiveCountBits(true);
  if (WaveIsFirstLane()) InterlockedAdd(o[0].a, add, index);
  index = WaveReadLaneFirst(index) + WavePrefixCountBits(true);
  if (index < max_records - 1) {
    Request r;
    r.a = tid;
    r.b = tid * 8u + k;
    r.c = hash32(tid ^ (k << 24));
    o[index + 1] = r;
  }
}

[numthreads(64, 1, 1)]
void cs_main(uint tid : SV_DispatchThreadID) {
  uint h = hash32(tid + frame * 0x9e3779b9u);
  uint n = h % 4;
  for (uint k = 0; k < n; k++) {
    if ((hash32(h + k) & 7u) == 0u) continue;
    append(tid, k);
  }
}
