Texture2D<float4> XessColor : register(t0);
Texture2D<float4> PostTaaOverlay : register(t1);
RWTexture2D<float4> OutputColor : register(u0);
SamplerState LinearClamp : register(s0);

[numthreads(16, 8, 1)]
void main(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    uint outWidth = 0;
    uint outHeight = 0;
    OutputColor.GetDimensions(outWidth, outHeight);
    if (dispatchThreadId.x >= outWidth || dispatchThreadId.y >= outHeight)
        return;

    const int2 pixel = int2(dispatchThreadId.xy);
    const float4 xess = XessColor.Load(int3(pixel, 0));
    const float2 uv = (float2(pixel) + 0.5) / float2(outWidth, outHeight);
    const float4 ov = PostTaaOverlay.SampleLevel(LinearClamp, uv, 0.0);

    // Exact premultiplied Porter-Duff Over (OutlineParams rendered with SrcBlend=SRC_ALPHA,
    // DestBlend=INV_SRC_ALPHA, SrcBlendAlpha=ONE, DestBlendAlpha=INV_SRC_ALPHA onto transparent black).
    const float3 outRgb = saturate(xess.rgb * (1.0 - ov.a) + ov.rgb);
    OutputColor[pixel] = float4(outRgb, 1.0);
}
