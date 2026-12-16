ByteAddressBuffer Bins : register(t0);
RWByteAddressBuffer Counts : register(u0);

[numthreads(64, 1, 1)]
void cs_main(uint tid : SV_GroupIndex, uint3 gid : SV_GroupID) {
  const uint base = (gid.x * 64 + tid) * 4;
  uint bins[4];
  uint mask = 0;
  [unroll] for (uint k = 0; k < 4; k++) {
    bins[k] = Bins.Load((base + k) * 4);
    if (bins[k] != 0xffffu) mask |= 1u << k;
  }
  if (WaveActiveAnyTrue(mask != 0)) {
    do {
      if (mask != 0) {
        const uint b = WaveReadLaneFirst(bins[firstbitlow(mask)]);
        uint m = (bins[0] == b ? 1u : 0u) | (bins[1] == b ? 2u : 0u) | (bins[2] == b ? 4u : 0u) | (bins[3] == b ? 8u : 0u);
        m &= mask;
        mask ^= m;
        if (m != 0) {
          const uint c = WaveActiveSum(countbits(m));
          if (WaveIsFirstLane()) Counts.InterlockedAdd(b * 4, c);
        }
      }
    } while (WaveActiveAnyTrue(mask != 0));
  }
}
