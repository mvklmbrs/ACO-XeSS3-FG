Texture2D<float4> InputColor : register(t0);
RWTexture2D<float4> OutputColor : register(u0);

cbuffer SharpenConstants : register(b0)
{
    uint2 OutputSize;
    float Sharpness;
    float Padding;
};

float Luma(float3 c)
{
    return dot(c, float3(0.299, 0.587, 0.114));
}

[numthreads(16, 8, 1)]
void main(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    if (dispatchThreadId.x >= OutputSize.x || dispatchThreadId.y >= OutputSize.y)
        return;

    const int2 p = int2(dispatchThreadId.xy);
    const int2 maxP = int2((int)OutputSize.x - 1, (int)OutputSize.y - 1);

    const float4 centerSample = InputColor.Load(int3(p, 0));
    const float3 e = centerSample.rgb;
    const float3 b = InputColor.Load(int3(clamp(p + int2(0, -1), int2(0, 0), maxP), 0)).rgb;
    const float3 d = InputColor.Load(int3(clamp(p + int2(-1, 0), int2(0, 0), maxP), 0)).rgb;
    const float3 f = InputColor.Load(int3(clamp(p + int2(1, 0), int2(0, 0), maxP), 0)).rgb;
    const float3 h = InputColor.Load(int3(clamp(p + int2(0, 1), int2(0, 0), maxP), 0)).rgb;

    const float lB = Luma(b);
    const float lD = Luma(d);
    const float lE = Luma(e);
    const float lF = Luma(f);
    const float lH = Luma(h);

    const float mnL = min(min(min(lB, lD), min(lF, lH)), lE);
    const float mxL = max(max(max(lB, lD), max(lF, lH)), lE);

    const float hitMin = mnL / max(4.0 * mxL, 1e-5);
    const float hitMax = (1.0 - mxL) / min(4.0 * mnL - 4.0, -1e-5);
    const float lobe = max(-hitMin, hitMax);

    // Clamp sharpening lobe to RCAS safe range [-0.1875, 0.0], scaled by user Sharpness [0..1].
    const float w = clamp(lobe, -0.1875, 0.0) * saturate(Sharpness);
    const float3 result = saturate((e + w * (b + d + f + h)) / max(1.0 + 4.0 * w, 1e-5));
    OutputColor[p] = float4(result, centerSample.a);
}
