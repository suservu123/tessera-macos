RWStructuredBuffer<uint> O : register(u0);
[numthreads(64, 1, 1)]
void cs_main(uint id : SV_DispatchThreadID) {
  half a = (half)(id & 15) * (half)0.5;
  half b = a * (half)2.0 + (half)1.0;
  half4 v = half4(a, b, (half)1, (half)2);
  half d = dot(v, half4(1, 1, 1, 1));
  uint16_t u = (uint16_t)id * (uint16_t)3 + (uint16_t)7;
  O[id * 2 + 0] = (uint)(d * (half)2.0);
  O[id * 2 + 1] = (uint)u;
}
