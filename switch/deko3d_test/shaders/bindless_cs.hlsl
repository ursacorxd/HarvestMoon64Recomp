// Bindless: array de texturas con indice no uniforme, igual que gTextures en RasterPS.
// spirv_cross_dksh lo convierte en handles (base + indice) | (sampler << 20).
[[vk::binding(0, 0)]] RWStructuredBuffer<float4> Output : register(u0);
[[vk::binding(1, 0)]] SamplerState gNearest : register(s1);
[[vk::binding(2, 0)]] SamplerState gLinear : register(s2);
[[vk::binding(0, 1)]] Texture2D<float4> gTextures[8] : register(t0, space1);

// Hilo 2*i lee la textura i con nearest (centro del texel 1); hilo 2*i+1 con linear (entre ambos texels)
[numthreads(8, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID) {
    uint textureIndex = id.x >> 1;
    Texture2D<float4> texture = gTextures[NonUniformResourceIndex(textureIndex)];
    if ((id.x & 1) == 0) {
        Output[id.x] = texture.SampleLevel(gNearest, float2(0.75, 0.5), 0);
    }
    else {
        Output[id.x] = texture.SampleLevel(gLinear, float2(0.5, 0.5), 0);
    }
}
