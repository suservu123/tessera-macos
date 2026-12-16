RWStructuredBuffer<uint4> o : register(u0);

[WaveSize(32)]
[numthreads(32, 1, 1)]
void cs_main(uint i : SV_GroupIndex) {
  uint lane = WaveGetLaneIndex();
  uint v = WaveReadLaneAt(i * 10 + 7, (lane + 1) & 31);
  uint w = WaveReadLaneAt(asuint(float(i) * 0.5f), lane ^ 5);
  o[i] = uint4(lane, v, w, WaveGetLaneCount());
}
