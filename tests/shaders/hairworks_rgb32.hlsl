Buffer<float3> src_f3 : register(t0);
Buffer<float4> src_f4 : register(t1);
Buffer<uint3> src_u3 : register(t2);
Buffer<float> src_f1 : register(t3);
RWBuffer<float3> dst_f3 : register(u0);
RWStructuredBuffer<float4> out_f4 : register(u1);
RWStructuredBuffer<uint4> out_u4 : register(u2);

[numthreads(8, 1, 1)]
void cs_main(uint tid : SV_DispatchThreadID) {
  float3 a = src_f3[tid];
  float3 a2 = src_f3[tid + 1];
  float4 b = src_f4[tid];
  float4 b2 = src_f4[tid + 1];
  uint3 c = src_u3[tid];
  float s1 = src_f1[tid];
  out_f4[tid] = float4(a, b.w) + float4(b.xyz * 0.0, 0.0);
  out_f4[tid + 8] = b;
  out_f4[tid + 16] = float4(a2, s1);
  out_f4[tid + 24] = b2;
  out_u4[tid] = uint4(c, c.x + c.y + c.z);
  dst_f3[tid] = a * 2.0 + float3(0.5, 1.5, 2.5);
}
