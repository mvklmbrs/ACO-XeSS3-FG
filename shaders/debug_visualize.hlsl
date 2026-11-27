Texture2D<float4> ColorTex : register(t0);
Texture2D<float2> DecodedMotion : register(t1);
Texture2D<float> DeviceDepth : register(t2);
Texture2D<float> LinearDepth : register(t3);
Texture2D<float4> PackedMotion : register(t4);
RWTexture2D<float4> DebugOutput : register(u0);

cbuffer DebugVizConstants : register(b0)
{
    uint2 OutputSize;
    uint2 InputSize;
    uint Mode;
    float MvScalePixels;
    float FarThreshold;
    uint DepthIsInverted;
};

int2 MapToSize(float2 uv, uint2 targetSize)
{
    const int2 maxCoord = int2(max(targetSize, uint2(1, 1))) - int2(1, 1);
    return clamp(int2(uv * float2(targetSize)), int2(0, 0), maxCoord);
}

float3 VisualizeMotion(int2 inputPixel)
{
    const float2 mv = DecodedMotion.Load(int3(inputPixel, 0));
    if (any(isnan(mv)) || any(isinf(mv)))
        return float3(1.0, 0.0, 1.0);

    const float scale = max(MvScalePixels, 1e-3);
    const float2 v = clamp(mv / scale, -1.0, 1.0);
    // Dark neutral base for stationary pixels; +X (right) = Red, -X (left) = Cyan,
    // +Y (down) = Green, -Y (up) = Magenta.
    const float3 base = float3(0.05, 0.05, 0.05);
    const float3 posX = float3(1.0, 0.15, 0.10) * max(v.x, 0.0);
    const float3 negX = float3(0.05, 0.85, 1.0) * max(-v.x, 0.0);
    const float3 posY = float3(0.10, 1.0, 0.25) * max(v.y, 0.0);
    const float3 negY = float3(0.90, 0.15, 1.0) * max(-v.y, 0.0);
    return saturate(base + posX + negX + posY + negY);
}

float3 VisualizeDeviceDepth(int2 inputPixel)
{
    const float rawZ = DeviceDepth.Load(int3(inputPixel, 0));
    if (isnan(rawZ) || isinf(rawZ))
        return float3(1.0, 0.0, 1.0);
    if (rawZ < -1e-4 || rawZ > 1.0001)
        return float3(1.0, 0.4, 0.0);

    // Normalize to 0 = near, 1 = far so contrast curve highlights near/mid/far clearly.
    const float standardZ = (DepthIsInverted != 0) ? (1.0 - saturate(rawZ)) : saturate(rawZ);
    const float nearWeight = pow(saturate(1.0 - standardZ), 0.22);
    return float3(nearWeight, nearWeight, nearWeight);
}

float3 VisualizeLinearDepth(int2 inputPixel)
{
    const float d = LinearDepth.Load(int3(inputPixel, 0));
    if (isnan(d) || isinf(d))
        return float3(1.0, 0.0, 1.0);
    if (d <= 0.0)
        return float3(0.9, 0.1, 0.1);
    if (d >= FarThreshold)
        return float3(0.15, 0.45, 1.0);

    const float norm = saturate(log2(1.0 + d) / log2(1.0 + max(FarThreshold, 1.0)));
    const float v = 1.0 - norm;
    return float3(v, v, v);
}

float3 VisualizePackedAlphaAndFar(int2 inputPixel)
{
    const float alpha = saturate(PackedMotion.Load(int3(inputPixel, 0)).a);
    const float d = LinearDepth.Load(int3(inputPixel, 0));
    float3 rgb = float3(alpha, alpha, alpha);
    if (d >= FarThreshold)
        rgb = lerp(rgb, float3(1.0, 0.2, 0.2), 0.35);
    return rgb;
}

[numthreads(8, 8, 1)]
void main(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    if (dispatchThreadId.x >= OutputSize.x || dispatchThreadId.y >= OutputSize.y)
        return;

    const int2 outPixel = int2(dispatchThreadId.xy);
    const float2 uv = (float2(outPixel) + 0.5) / float2(max(OutputSize, uint2(1, 1)));
    const int2 inputPixel = MapToSize(uv, InputSize);

    uint colorWidth = 1;
    uint colorHeight = 1;
    ColorTex.GetDimensions(colorWidth, colorHeight);
    const int2 colorPixel = MapToSize(uv, uint2(colorWidth, colorHeight));

    float3 result = float3(0.0, 0.0, 0.0);
    if (Mode == 1)
    {
        result = VisualizeMotion(inputPixel);
    }
    else if (Mode == 2)
    {
        result = VisualizeDeviceDepth(inputPixel);
    }
    else if (Mode == 3)
    {
        result = VisualizeLinearDepth(inputPixel);
    }
    else if (Mode == 4)
    {
        result = VisualizePackedAlphaAndFar(inputPixel);
    }
    else if (Mode == 5)
    {
        const uint halfX = OutputSize.x / 2;
        const uint halfY = OutputSize.y / 2;
        if (abs((int)outPixel.x - (int)halfX) <= 1 || abs((int)outPixel.y - (int)halfY) <= 1)
        {
            result = float3(0.95, 0.95, 0.95);
        }
        else
        {
            const float2 quadUv = float2(
                frac(uv.x * 2.0),
                frac(uv.y * 2.0));
            const int2 quadInputPixel = MapToSize(quadUv, InputSize);
            const int2 quadColorPixel = MapToSize(quadUv, uint2(colorWidth, colorHeight));
            if (outPixel.y < (int)halfY)
            {
                result = (outPixel.x < (int)halfX)
                    ? ColorTex.Load(int3(quadColorPixel, 0)).rgb
                    : VisualizeMotion(quadInputPixel);
            }
            else
            {
                result = (outPixel.x < (int)halfX)
                    ? VisualizeDeviceDepth(quadInputPixel)
                    : VisualizeLinearDepth(quadInputPixel);
            }
        }
    }
    else
    {
        result = ColorTex.Load(int3(colorPixel, 0)).rgb;
    }

    DebugOutput[outPixel] = float4(saturate(result), 1.0);
}
