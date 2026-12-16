RWTexture2D<float4> o : register(u0);

[numthreads(8, 8, 1)]
void cs_main(uint2 id : SV_DispatchThreadID) { o[id] = float4(1.0, 0.5, 0.25, 1.0); }
