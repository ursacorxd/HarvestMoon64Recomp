// Division entera con divisor no constante: uam la emula con punto flotante y avisa de
// posible perdida de precision. La CPU compara cada resultado.
// Inputs: x = a, y = b (uint); z = a, w = b (int, como bits)
[[vk::binding(0, 0)]] StructuredBuffer<uint4> Inputs : register(t0);
// Results: x = a / b, y = a % b (uint); z = a / b, w = a % b (int, como bits)
[[vk::binding(1, 0)]] RWStructuredBuffer<uint4> Results : register(u1);

[numthreads(64, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID) {
    uint4 v = Inputs[id.x];
    int ia = asint(v.z);
    int ib = asint(v.w);
    Results[id.x] = uint4(v.x / v.y, v.x % v.y, asuint(ia / ib), asuint(ia % ib));
}
