Texture2D<float3> t : register(t0);
RWStructuredBuffer<float4> o : register(u0);

[numthreads(8, 8, 1)]
void cs_main(uint2 id : SV_DispatchThreadID) { o[id.y * 8 + id.x] = float4(t.Load(int3(id, 0)), 1); }
