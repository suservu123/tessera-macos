cbuffer Params : register(b0) { uint mul; uint add; };
StructuredBuffer<uint> input : register(t0);
RWStructuredBuffer<uint> output : register(u0);
RWStructuredBuffer<uint> direct : register(u1);

[numthreads(64, 1, 1)]
void cs_main(uint id : SV_DispatchThreadID) {
  output[id] = input[id] * mul + add;
  direct[id] = id ^ 0x5a5au;
}
