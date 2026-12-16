RaytracingAccelerationStructure g_scene : register(t0);
RWStructuredBuffer<float> g_out : register(u0);

[numthreads(2, 1, 1)]
void cs_main(uint id : SV_DispatchThreadID) {
  RayDesc ray;
  ray.Origin = id == 0 ? float3(0.0, 0.0, -2.0) : float3(10.0, 0.0, -2.0);
  ray.Direction = float3(0.0, 0.0, 1.0);
  ray.TMin = 0.001;
  ray.TMax = 100.0;

  RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
  q.TraceRayInline(g_scene, RAY_FLAG_NONE, 0xFF, ray);
  q.Proceed();

  g_out[id] = (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) ? q.CommittedRayT() : -1.0;
}
