RWTexture3D<float4> o : register(u0);

[numthreads(4, 4, 4)]
void cs_main(uint3 id : SV_DispatchThreadID) { o[id] = float4(id.x / 7.0, id.y / 7.0, id.z / 7.0, 1); }
