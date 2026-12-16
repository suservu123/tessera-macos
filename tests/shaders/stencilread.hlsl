Texture2D<uint2> t : register(t0);
RWStructuredBuffer<uint> o : register(u0);

[numthreads(1, 1, 1)]
void cs_main() { o[0] = t.Load(int3(2, 2, 0)).g; o[1] = t.Load(int3(2, 2, 0)).r; }
