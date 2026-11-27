cbuffer UICompositingParameters_cbuffer : register(b6)
{
    float4 GammaParams;
};

Texture2D<float4> UICompositingParameters_texture0 : register(t85);
Texture2D<float4> UICompositingParameters_texture1 : register(t86);
SamplerState LinearClamp : register(s2);

float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    float4 scene = UICompositingParameters_texture1.Sample(LinearClamp, uv);
    float4 ui    = UICompositingParameters_texture0.Sample(LinearClamp, uv);
    float3 blended = scene.rgb * (1.0f - ui.a) + ui.rgb;
    float gamma = max(GammaParams.x, 0.01f);
    return float4(pow(abs(blended), gamma), scene.a * (1.0f - ui.a) + ui.a);
}
