// Clean-room HLSL compute shader for AnvilNext 2.0 packed motion vector & Reversed-Z depth decode.
// Produces XeSS-SR / XeSS-FG pixel-space motion (previousPos - currentPos) and normalized device depth.

Texture2D<float4> g_PackedMvTex : register(t0);
Texture2D<float> g_LinearZTex : register(t1);
RWTexture2D<float2> g_OutMotionPx : register(u0);
RWTexture2D<float> g_OutDeviceZ : register(u1);

cbuffer DecodeParamsCb : register(b0)
{
    float2 g_RenderDims;
    float2 g_InvRenderDims;
    float g_FarPlaneZ;
    uint g_FilterMode;         // 0 = raw center, 1 = 3x3 nearest-depth, 2 = native 3x3 + 2px divergence
    uint g_InvertOutputZ;
    float g_SkyFallbackDeviceZ;
    float g_SkyLinearThreshold;
    float3 g_ReservedPad;
    row_major float4x4 g_ClipToView;
    row_major float4x4 g_ViewToWorld;
    row_major float4x4 g_PrevWorldViewProj;
    float g_ProjM22;
    float g_ProjM23;
    float g_ProjM32;
    uint g_GpuCameraCbMask;    // bit 0: use b1 (cb2 PassParams), bit 1: use b2 (cb4 InstanceParams)
};

// Direct GPU bindings of game constant buffers when CPU cb2/cb4 mirroring is bypassed.
cbuffer AnvilPassParamsCb : register(b1)
{
    row_major float4x4 g_LiveViewToWorld : packoffset(c5);
    float g_LiveFarPlaneZ : packoffset(c53.y);
    row_major float4x4 g_LiveClipToView : packoffset(c68);
};

cbuffer AnvilInstanceParamsCb : register(b2)
{
    row_major float4x4 g_LivePrevWorldViewProj : packoffset(c12);
};

// Flat 10x10 LDS stencil covering an 8x8 thread group plus a 1-pixel border.
groupshared float gs_TileLinearZ[100];

static const uint kTileStride = 10u;
static const float kRcp12BitMax = 2.0 / 4095.0;
static const float kAnvilMvScale = 0.2;
static const float kMinHomogeneousW = 1e-8;
static const float kNativeDisagreementSqPx = 4.0;

int2 ClampToBounds(int2 coord, int2 maxCoord)
{
    return min(max(coord, int2(0, 0)), maxCoord);
}

// Decodes AnvilNext 2.0 R8G8B8 12-bit/channel motion encoding into UV delta (currentUv - previousUv):
//   X12 = (R << 4) | (G >> 4),  Y12 = ((G & 0xF) << 8) | B,  delta = sign(u) * 0.2 * u^4.
float2 UnpackAnvilMotionUv(int2 coord)
{
    const float3 rgb = saturate(g_PackedMvTex.Load(int3(coord, 0)).rgb);
    const uint3 q8 = (uint3)(mad(rgb, 255.0, 0.5));
    const uint x12 = (q8.r << 4u) | (q8.g >> 4u);
    const uint y12 = ((q8.g & 0xFu) << 8u) | q8.b;

    const float2 signedUnit = clamp(mad(float2(x12, y12), kRcp12BitMax, -1.0), -1.0, 1.0);
    const float2 sq = signedUnit * signedUnit;
    return sign(signedUnit) * (kAnvilMvScale * sq * sq);
}

// Reprojects sky / far-plane pixels analytically through current -> world -> previous clip space.
float2 ReprojectSkyUvDelta(float2 uv)
{
    const bool fromGpuPass = (g_GpuCameraCbMask & 1u) != 0u;
    const bool fromGpuInst = (g_GpuCameraCbMask & 2u) != 0u;

    const float farZ = fromGpuPass ? g_LiveFarPlaneZ : g_FarPlaneZ;
    const float4x4 clipToView = fromGpuPass ? g_LiveClipToView : g_ClipToView;
    const float4x4 viewToWorld = fromGpuPass ? g_LiveViewToWorld : g_ViewToWorld;
    const float4x4 prevWvp = fromGpuInst ? g_LivePrevWorldViewProj : g_PrevWorldViewProj;

    const float2 ndc = mad(uv, float2(2.0, -2.0), float2(-1.0, 1.0));
    const float4 viewH = mul(clipToView, float4(ndc, farZ, 1.0));
    if (abs(viewH.w) < kMinHomogeneousW)
        return float2(0.0, 0.0);

    const float4 worldPos = float4(mul(viewToWorld, float4(viewH.xyz / viewH.w, 1.0)).xyz, 1.0);
    const float4 prevClip = mul(prevWvp, worldPos);
    if (abs(prevClip.w) < kMinHomogeneousW)
        return float2(0.0, 0.0);

    const float2 prevUv = mad(prevClip.xy / prevClip.w, float2(0.5, -0.5), float2(0.5, 0.5));
    return uv - prevUv;
}

float ConvertLinearToDeviceDepth(float linearZ)
{
    float devZ = g_SkyFallbackDeviceZ;
    const float denom = g_ProjM23 * linearZ;
    if (linearZ > 0.0 && abs(denom) > kMinHomogeneousW)
        devZ = mad(g_ProjM22, linearZ, -g_ProjM32) / denom;

    devZ = saturate(devZ);
    return (g_InvertOutputZ != 0u) ? (1.0 - devZ) : devZ;
}

void EmitDecodedOutputs(int2 px, float2 uvDelta, float linearZ)
{
    // Negate and scale UV delta to pixel-space (previousPos - currentPos) expected by XeSS.
    g_OutMotionPx[px] = -uvDelta * g_RenderDims;
    g_OutDeviceZ[px] = ConvertLinearToDeviceDepth(linearZ);
}

// Fast path for g_FilterMode == 0 (raw center pixel): no LDS allocation or group barrier.
[numthreads(16, 8, 1)]
void main_raw(uint3 tid : SV_DispatchThreadID)
{
    uint texW = 0u, texH = 0u;
    g_OutMotionPx.GetDimensions(texW, texH);
    if (tid.x >= texW || tid.y >= texH)
        return;

    const int2 px = int2(tid.xy);
    const float centerZ = g_LinearZTex.Load(int3(px, 0));
    const float2 uv = (float2(px) + 0.5) * g_InvRenderDims;
    const float2 uvDelta = (centerZ >= g_SkyLinearThreshold)
        ? ReprojectSkyUvDelta(uv)
        : UnpackAnvilMotionUv(px);

    EmitDecodedOutputs(px, uvDelta, centerZ);
}

void LoadDepthHaloCell(uint cellIdx, int2 tileOrigin, int2 maxCoord)
{
    const int2 cellOffset = int2((int)(cellIdx % kTileStride), (int)(cellIdx / kTileStride));
    const int2 samplePx = ClampToBounds(tileOrigin + cellOffset, maxCoord);
    gs_TileLinearZ[cellIdx] = g_LinearZTex.Load(int3(samplePx, 0));
}

// Full-featured path supporting g_FilterMode == 0, 1 (3x3 nearest), and 2 (AnvilNext 3x3 + divergence).
[numthreads(8, 8, 1)]
void main(
    uint3 tid : SV_DispatchThreadID,
    uint3 gid : SV_GroupID,
    uint3 gtid : SV_GroupThreadID,
    uint gidx : SV_GroupIndex)
{
    uint texW = 0u, texH = 0u;
    g_OutMotionPx.GetDimensions(texW, texH);
    const int2 maxCoord = int2((int)texW - 1, (int)texH - 1);
    const int2 tileOrigin = int2(gid.xy * 8u) - int2(1, 1);

    // Populate all 100 LDS cells across 64 threads before any edge-group early exit.
    LoadDepthHaloCell(gidx, tileOrigin, maxCoord);
    if (gidx < 36u)
        LoadDepthHaloCell(gidx + 64u, tileOrigin, maxCoord);
    GroupMemoryBarrierWithGroupSync();

    if (tid.x >= texW || tid.y >= texH)
        return;

    const int2 px = int2(tid.xy);
    const uint localX = gtid.x + 1u;
    const uint localY = gtid.y + 1u;
    const float centerZ = gs_TileLinearZ[localY * kTileStride + localX];
    const float2 uv = (float2(px) + 0.5) * g_InvRenderDims;

    float2 uvDelta;
    if (g_FilterMode == 0u)
    {
        uvDelta = (centerZ >= g_SkyLinearThreshold)
            ? ReprojectSkyUvDelta(uv)
            : UnpackAnvilMotionUv(px);
    }
    else
    {
        float bestNearZ = centerZ;
        float bestFarZ = centerZ;
        int2 nearPx = px;
        int2 farPx = px;

        [unroll]
        for (int dy = -1; dy <= 1; ++dy)
        {
            const uint rowBase = (uint)((int)localY + dy) * kTileStride;
            [unroll]
            for (int dx = -1; dx <= 1; ++dx)
            {
                if (dx == 0 && dy == 0)
                    continue;
                const float zNeighbor = gs_TileLinearZ[rowBase + (uint)((int)localX + dx)];
                const int2 candPx = ClampToBounds(px + int2(dx, dy), maxCoord);
                if (zNeighbor < bestNearZ)
                {
                    bestNearZ = zNeighbor;
                    nearPx = candPx;
                }
                if (zNeighbor > bestFarZ)
                {
                    bestFarZ = zNeighbor;
                    farPx = candPx;
                }
            }
        }

        if (bestNearZ >= g_SkyLinearThreshold)
        {
            uvDelta = ReprojectSkyUvDelta(uv);
        }
        else if (g_FilterMode == 1u)
        {
            uvDelta = UnpackAnvilMotionUv(nearPx);
        }
        else
        {
            const float2 mvNear = UnpackAnvilMotionUv(nearPx);
            const float2 mvCenter = UnpackAnvilMotionUv(px);
            const float2 deltaPx = (mvCenter - mvNear) * g_RenderDims;
            uvDelta = (dot(deltaPx, deltaPx) > kNativeDisagreementSqPx)
                ? UnpackAnvilMotionUv(farPx)
                : mvNear;
        }
    }

    EmitDecodedOutputs(px, uvDelta, centerZ);
}
