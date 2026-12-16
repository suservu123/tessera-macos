Buffer<uint> tb : register(t0);
ByteAddressBuffer rb : register(t1);
StructuredBuffer<uint> sb : register(t2);
RWBuffer<uint> utb : register(u0);
RWStructuredBuffer<uint> o : register(u1);

[numthreads(1, 1, 1)]
void cs_main() {
  o[0] = tb[2];
  o[1] = tb[10];
  o[2] = rb.Load(40);
  o[3] = sb[12];
  utb[12] = 0xdead;
  utb[1] = 0xbeef;
}
