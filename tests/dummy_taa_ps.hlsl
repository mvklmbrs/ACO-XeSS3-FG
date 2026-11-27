Texture2D<float4> TemporalAA_Color : register(t85);
Texture2D<float4> TemporalAA_Motion : register(t86);
Texture2D<float> TemporalAA_Depth : register(t87);
Texture2D<float> TemporalAA_ResponsiveAA : register(t88);
Texture2D<float4> TemporalAA_ColorAccumulation : register(t89);

cbuffer PassParams_cbuffer : register(b2)
{
    float4 PassData[77]; // 77 * 16 = 1232 bytes
};

cbuffer InstanceParams_cbuffer : register(b4)
{
    float4 InstanceData[16]; // 16 * 16 = 256 bytes
};

cbuffer TemporalAA_cbuffer : register(b6)
{
    float4 TemporalData[8]; // 8 * 16 = 128 bytes
};

float4 main(float4 pos : SV_Position) : SV_Target0
{
    const int3 p = int3(int2(pos.xy), 0);
    const float3 col = TemporalAA_Color.Load(p).rgb;
    const float3 mv = TemporalAA_Motion.Load(p).xyz;
    const float d = TemporalAA_Depth.Load(p);
    const float resp = TemporalAA_ResponsiveAA.Load(p);
    const float3 acc = TemporalAA_ColorAccumulation.Load(p).rgb;
    const float tweak = saturate((PassData[0].x + InstanceData[0].x + TemporalData[0].x) * 1e-6);
    return float4(saturate(lerp(col, acc, 0.5) + mv * 0.01 + d * 0.001 + resp * 0.001 + tweak), 1.0);
}
