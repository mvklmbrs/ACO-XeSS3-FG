Texture2D<float4> InputTex : register(t0);
Texture2D<float4> InputUiTex : register(t1);
RWTexture2D<float4> OutputTex : register(u0);
RWTexture2D<float4> OutputUiTex : register(u1);

cbuffer GammaMatchParams : register(b0)
{
    float Gamma;
    uint Mode; // 0 = HUD-less color (opaque), 1 = UI texture (premultiplied alpha)
    uint Width;
    uint Height;
};

// HLSL-safe pow that never feeds 0.0 into log2/pow and returns exact 0.0 for <= 0.0 channels.
float3 SafePow3(float3 v, float gamma)
{
    const float3 pos = max(v, 0.0);
    const float3 safeBase = max(pos, 1e-6);
    return (pos > 0.0) ? pow(safeBase, gamma) : float3(0.0, 0.0, 0.0);
}

float4 ConvertHudless(float4 src, float gamma)
{
    // HUD-less color: match AC Odyssey UICompositing index=7 (o0.rgb = pow(|r0.rgb|, cb6[0].x)).
    return float4(saturate(SafePow3(src.rgb, gamma)), 1.0);
}

float4 ConvertPremulUi(float4 src, float gamma)
{
    // Premultiplied-alpha UI layer (t85): unpremultiply -> apply BackBuffer gamma -> re-premultiply.
    const float a = saturate(src.a);
    if (a > 1e-5)
    {
        const float3 unpremul = saturate(src.rgb / a);
        const float3 rgb = SafePow3(unpremul, gamma) * a;
        return float4(saturate(rgb), a);
    }
    return float4(0.0, 0.0, 0.0, 0.0);
}

[numthreads(16, 8, 1)]
void main(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    if (dispatchThreadId.x >= Width || dispatchThreadId.y >= Height)
        return;

    const int2 pixel = int2(dispatchThreadId.xy);
    const float4 src = InputTex.Load(int3(pixel, 0));
    OutputTex[pixel] = (Mode == 0u) ? ConvertHudless(src, Gamma) : ConvertPremulUi(src, Gamma);
}

[numthreads(16, 8, 1)]
void main_pair(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    if (dispatchThreadId.x >= Width || dispatchThreadId.y >= Height)
        return;

    const int2 pixel = int2(dispatchThreadId.xy);
    OutputTex[pixel] = ConvertHudless(InputTex.Load(int3(pixel, 0)), Gamma);
    OutputUiTex[pixel] = ConvertPremulUi(InputUiTex.Load(int3(pixel, 0)), Gamma);
}
