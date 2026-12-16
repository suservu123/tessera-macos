Texture2D<float4> t0 : register(t0);
Buffer<float4> b1 : register(t1);
ByteAddressBuffer r2 : register(t2);
TextureCube<float4> c3 : register(t3);
Texture3D<float4> v4 : register(t4);
StructuredBuffer<uint> s5 : register(t5);
RWTexture2D<float4> u0 : register(u0);
RWBuffer<uint> u1 : register(u1);
RWStructuredBuffer<uint> o : register(u2);
SamplerState sm : register(s0);

[numthreads(1, 1, 1)]
void cs_main() {
  o[0] = asuint(t0.Load(int3(1, 1, 0)).x);
  o[1] = asuint(b1.Load(3).x);
  o[2] = r2.Load(8);
  o[3] = asuint(c3.SampleLevel(sm, float3(1, 0, 0), 0).x);
  o[4] = asuint(v4.Load(int4(1, 1, 1, 0)).x);
  o[5] = s5[2];
  o[6] = asuint(u0[uint2(1, 1)].x);
  o[7] = u1[3];
  u0[uint2(1, 1)] = float4(1, 1, 1, 1);
  u1[3] = 7;
  o[8] = 0x1234;
}
