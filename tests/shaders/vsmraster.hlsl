RWTexture2DArray<uint> Pool : register(u0);
Texture2D<float4> Mask : register(t0);
StructuredBuffer<float4> Views : register(t1);
SamplerState S : register(s0);

struct VSOut {
  float2 zw : TEXCOORD0;
  noperspective float2 uv : TEXCOORD3;
  nointerpolation uint4 meta : TEXCOORD1;
  nointerpolation int4 rect : TEXCOORD2;
  float4 pos : SV_Position;
  float clip : SV_ClipDistance0;
};

float2 base_of(uint inst) { return float2(1001 + (inst % 4) * 3700, 901 + (inst / 4) * 3900); }

VSOut vs_main(uint vid : SV_VertexID, uint inst : SV_InstanceID) {
  VSOut o;

  const float2 c[6] = {float2(0, 0), float2(1, 0), float2(0, 1), float2(1, 0), float2(1, 1), float2(0, 1)};
  float2 org = base_of(inst);
  float2 win = floor(org / 128) * 128;
  float2 p = org + 4 + (c[vid] - 0.5) * 12000;
  float w = 1.0 + 0.25 * vid;

  float depth = 0.05 + 0.03 * inst + 2e-5 * (p.x - org.x - 4) + 1e-5 * (p.y - org.y - 4);
  float2 ndc = (p - win) / 256.0 - 1.0;
  const float s = Views[inst == 6 ? 100 : 1].x;
  o.pos = float4(ndc.x * w, -ndc.y * w, 0.5 * w, w) * s;

  precise float tile = 1.0e5 + (float)inst, view_tile = -(1.0e5 + (float)(inst * 3u) / 3.0);
  precise float lwc = tile + view_tile;
  o.zw = float2((lwc + depth) * w, w) * s;
  o.meta = uint4(0, 1u << 23, inst, 0);
  o.rect = int4(-(int2)(org - win), 8, 8);
  o.uv = (float2((inst % 8) * 8, (inst / 8) * 8) + p - org) / 64.0;
  o.clip = (inst == 5) ? (p.x - (org.x + 4)) * w : 1.0;
  return o;
}

struct PSIn {
  float2 zw : TEXCOORD0;
  noperspective float2 uv : TEXCOORD3;
  nointerpolation uint4 meta : TEXCOORD1;
  nointerpolation int4 rect : TEXCOORD2;
  float4 pos : SV_Position;
};

void ps_main(PSIn i) {
  int2 v = (int2)i.pos.xy + i.rect.xy;
  if (any(v < 0) || any(v >= i.rect.zw)) return;
  uint page = i.meta.z;
  uint3 a = uint3((page % 8) * 8 + v.x, (page / 8) * 8 + v.y, i.meta.y >> 23);
  uint d = asuint(saturate(i.zw.x / i.zw.y));
  uint vis = Pool[a] < d;
  if ((vis | QuadReadAcrossX(vis) | QuadReadAcrossY(vis) | QuadReadAcrossDiagonal(vis)) == 0) return;
  if (Mask.SampleBias(S, i.uv, 0).a < 0.333) return;
  InterlockedMax(Pool[a], d);
}
