AppendStructuredBuffer<uint2> outp : register(u0);
RWStructuredBuffer<uint> cnt : register(u1);

[numthreads(64, 1, 1)]
void cs_main(uint i : SV_DispatchThreadID) {
  if (i % 3 == 0) outp.Append(uint2(i, i * 7u));
  if (i % 5 == 0) {
    uint k = cnt.IncrementCounter();
    cnt[k] = i;
  }
}
