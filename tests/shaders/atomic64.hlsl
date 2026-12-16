RWTexture2D<uint64_t> V : register(u0);

uint hash(uint x) {
  x ^= x >> 16; x *= 0x7feb352d; x ^= x >> 15; x *= 0x846ca68b; x ^= x >> 16;
  return x;
}

[numthreads(64, 1, 1)]
void cs_main(uint3 id : SV_DispatchThreadID) {
  uint px = id.x % 16, py = (id.x / 16) % 8;
  uint depth = hash(id.x) % 50u + 1u;
  uint64_t v = ((uint64_t)depth << 32) | (uint64_t)(id.x + 1u);
  InterlockedMax(V[uint2(px, py)], v);
}
