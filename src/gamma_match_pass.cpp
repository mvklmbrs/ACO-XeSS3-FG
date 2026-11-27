#include "gamma_match_pass.h"

#include "gamma_match_cso.h"
#include "gamma_match_pair_cso.h"

#include <cstring>

namespace aco
{
namespace
{
struct alignas(16) GammaMatchConstants
{
    float gamma;
    uint32_t mode;
    uint32_t width;
    uint32_t height;
};
static_assert(sizeof(GammaMatchConstants) == 16);

DXGI_FORMAT NormalizeUnormViewFormat(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return fmt;
    }
}
} // namespace

bool GammaMatchPass::EnsureShaders(ID3D11Device* device)
{
    if (!device)
        return false;
    if (device_.Get() != device)
    {
        Reset();
        device_ = device;
    }
    if (!cs_)
    {
        const HRESULT hr = device->CreateComputeShader(
            g_GammaMatchCS, sizeof(g_GammaMatchCS), nullptr, &cs_);
        if (FAILED(hr) || !cs_)
            return false;
    }
    if (!pairCs_)
    {
        (void)device->CreateComputeShader(
            g_GammaMatchPairCS, sizeof(g_GammaMatchPairCS), nullptr, &pairCs_);
    }
    return true;
}

bool GammaMatchPass::PrepareSlot(
    ID3D11Device* device,
    Slot& slot,
    ID3D11Texture2D* srcTex,
    DXGI_FORMAT preferredOutputFormat,
    bool needRtvBind,
    bool hasExternalTarget)
{
    if (!device || !srcTex)
        return false;

    size_t foundIdx = Slot::kSrvCacheSize;
    for (size_t i = 0; i < Slot::kSrvCacheSize; ++i)
    {
        if (slot.srcCache[i].tex.Get() == srcTex && slot.srcCache[i].srv)
        {
            foundIdx = i;
            break;
        }
    }

    if (foundIdx == Slot::kSrvCacheSize)
    {
        D3D11_TEXTURE2D_DESC srcDesc{};
        srcTex->GetDesc(&srcDesc);
        if (srcDesc.Width == 0 || srcDesc.Height == 0 ||
            srcDesc.SampleDesc.Count > 1 ||
            (srcDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0)
        {
            return false;
        }

        const DXGI_FORMAT srvFmt = NormalizeUnormViewFormat(srcDesc.Format);
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> newSrv;
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = srvFmt;
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MostDetailedMip = 0;
        srvDesc.Texture2D.MipLevels = 1;
        if (FAILED(device->CreateShaderResourceView(srcTex, &srvDesc, &newSrv)) || !newSrv)
            return false;

        // Prefer an empty cache slot; otherwise round-robin evict so two alternating sources
        // (e.g. XeSS-SR output vs outline-composited texture) both stay resident with 0 SRV churn.
        size_t dstIdx = slot.nextEvictIdx % Slot::kSrvCacheSize;
        for (size_t i = 0; i < Slot::kSrvCacheSize; ++i)
        {
            if (!slot.srcCache[i].srv)
            {
                dstIdx = i;
                break;
            }
        }
        Slot::CachedSrc& dst = slot.srcCache[dstIdx];
        dst.tex = srcTex;
        dst.srv = std::move(newSrv);
        dst.width = srcDesc.Width;
        dst.height = srcDesc.Height;
        dst.srcFormat = srcDesc.Format;
        dst.srvFormat = srvFmt;
        slot.nextEvictIdx = (dstIdx + 1u) % Slot::kSrvCacheSize;
        foundIdx = dstIdx;
    }

    slot.activeSrcIdx = foundIdx;
    const Slot::CachedSrc& activeSrc = slot.srcCache[foundIdx];
    slot.width = activeSrc.width;
    slot.height = activeSrc.height;

    if (!hasExternalTarget)
    {
        const DXGI_FORMAT outputFormat = NormalizeUnormViewFormat(
            preferredOutputFormat != DXGI_FORMAT_UNKNOWN ? preferredOutputFormat : activeSrc.srcFormat);

        if (!slot.outTex || !slot.outUav ||
            slot.outTexWidth != activeSrc.width ||
            slot.outTexHeight != activeSrc.height ||
            slot.outFormat != outputFormat ||
            slot.hasRtvBind != needRtvBind)
        {
            slot.outUav.Reset();
            slot.outTex.Reset();
            slot.outTexWidth = 0;
            slot.outTexHeight = 0;
            slot.outFormat = DXGI_FORMAT_UNKNOWN;
            slot.hasRtvBind = false;

            D3D11_TEXTURE2D_DESC td{};
            td.Width = activeSrc.width;
            td.Height = activeSrc.height;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = outputFormat;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE |
                           (needRtvBind ? D3D11_BIND_RENDER_TARGET : 0u);
            if (FAILED(device->CreateTexture2D(&td, nullptr, &slot.outTex)) || !slot.outTex)
                return false;

            D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
            uavDesc.Format = outputFormat;
            uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            uavDesc.Texture2D.MipSlice = 0;
            if (FAILED(device->CreateUnorderedAccessView(slot.outTex.Get(), &uavDesc, &slot.outUav)) ||
                !slot.outUav)
            {
                slot.outTex.Reset();
                return false;
            }

            slot.outTexWidth = activeSrc.width;
            slot.outTexHeight = activeSrc.height;
            slot.outFormat = outputFormat;
            slot.hasRtvBind = needRtvBind;
        }
    }

    if (!slot.cb)
    {
        D3D11_BUFFER_DESC cbDesc{};
        cbDesc.ByteWidth = sizeof(GammaMatchConstants);
        cbDesc.Usage = D3D11_USAGE_DEFAULT;
        cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(device->CreateBuffer(&cbDesc, nullptr, &slot.cb)) || !slot.cb)
            return false;
        slot.lastGamma = -1.0f;
        slot.lastMode = UINT32_MAX;
        slot.lastCbWidth = 0;
        slot.lastCbHeight = 0;
    }

    return true;
}

void GammaMatchPass::UpdateSlotCb(
    ID3D11DeviceContext* ctx,
    Slot& slot,
    float gamma,
    uint32_t mode)
{
    if (slot.lastGamma == gamma &&
        slot.lastMode == mode &&
        slot.lastCbWidth == slot.width &&
        slot.lastCbHeight == slot.height)
    {
        return;
    }

    const GammaMatchConstants constants{
        gamma,
        mode,
        slot.width,
        slot.height,
    };
    ctx->UpdateSubresource(slot.cb.Get(), 0, nullptr, &constants, 0, 0);
    slot.lastGamma = gamma;
    slot.lastMode = mode;
    slot.lastCbWidth = slot.width;
    slot.lastCbHeight = slot.height;
}

bool GammaMatchPass::ApplyPair(
    ID3D11Device* device,
    ID3D11DeviceContext* ctx,
    ID3D11Texture2D* hudlessSrcTex,
    ID3D11Texture2D* uiSrcTex,
    float gamma,
    DXGI_FORMAT preferredOutputFormat,
    ID3D11Texture2D*& outHudlessTex,
    ID3D11Texture2D*& outUiTex,
    ID3D11UnorderedAccessView* externalHudlessUav,
    ID3D11Texture2D* externalHudlessTex,
    ID3D11UnorderedAccessView* externalUiUav,
    ID3D11Texture2D* externalUiTex)
{
    outHudlessTex = hudlessSrcTex;
    outUiTex = uiSrcTex;
    if (!ctx || (!hudlessSrcTex && !uiSrcTex) || !NeedsGammaMatch(gamma))
        return false;

    Microsoft::WRL::ComPtr<ID3D11Device> ownedDev;
    ID3D11Device* dev = device;
    if (!dev)
    {
        ctx->GetDevice(&ownedDev);
        dev = ownedDev.Get();
    }
    if (!dev || !EnsureShaders(dev))
        return false;

    const bool useExtHudless = (externalHudlessUav != nullptr && externalHudlessTex != nullptr);
    const bool useExtUi = (externalUiUav != nullptr && externalUiTex != nullptr);

    const bool hudlessReady = hudlessSrcTex &&
        PrepareSlot(dev, hudlessSlot_, hudlessSrcTex, preferredOutputFormat, /*needRtvBind=*/false, useExtHudless);
    const bool uiReady = uiSrcTex &&
        PrepareSlot(dev, uiSlot_, uiSrcTex, preferredOutputFormat, /*needRtvBind=*/true, useExtUi);
    if (!hudlessReady && !uiReady)
        return false;

    ID3D11UnorderedAccessView* hudlessUav = useExtHudless ? externalHudlessUav : hudlessSlot_.outUav.Get();
    ID3D11Texture2D* hudlessTargetTex = useExtHudless ? externalHudlessTex : hudlessSlot_.outTex.Get();
    ID3D11UnorderedAccessView* uiUav = useExtUi ? externalUiUav : uiSlot_.outUav.Get();
    ID3D11Texture2D* uiTargetTex = useExtUi ? externalUiTex : uiSlot_.outTex.Get();

    const bool useFusedPair =
        hudlessReady && uiReady && pairCs_ &&
        hudlessSlot_.width == uiSlot_.width &&
        hudlessSlot_.height == uiSlot_.height;

    if (useFusedPair)
    {
        UpdateSlotCb(ctx, hudlessSlot_, gamma, 0u);
    }
    else
    {
        if (hudlessReady)
            UpdateSlotCb(ctx, hudlessSlot_, gamma, 0u);
        if (uiReady)
            UpdateSlotCb(ctx, uiSlot_, gamma, 1u);
    }

    // Save minimal CS pipeline state ONCE for the entire pair (1 or 2 slots).
    const UINT slotCount = useFusedPair ? 2u : 1u;
    ID3D11ComputeShader* prevCs{};
    ID3D11ClassInstance* prevInst[16]{};
    UINT prevInstCount = 16;
    ctx->CSGetShader(&prevCs, prevInst, &prevInstCount);
    ID3D11Buffer* prevCb0{};
    ctx->CSGetConstantBuffers(0, 1, &prevCb0);
    ID3D11ShaderResourceView* prevSrvs[2]{};
    ctx->CSGetShaderResources(0, slotCount, prevSrvs);
    ID3D11UnorderedAccessView* prevUavs[2]{};
    ctx->CSGetUnorderedAccessViews(0, slotCount, prevUavs);

    if (useFusedPair)
    {
        ID3D11Buffer* cb0 = hudlessSlot_.cb.Get();
        ID3D11ShaderResourceView* srvs[2] = {
            hudlessSlot_.ActiveSrv(),
            uiSlot_.ActiveSrv(),
        };
        ID3D11UnorderedAccessView* uavs[2] = {
            hudlessUav,
            uiUav,
        };
        ctx->CSSetShader(pairCs_.Get(), nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, &cb0);
        ctx->CSSetShaderResources(0, 2, srvs);
        ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
        ctx->Dispatch((hudlessSlot_.width + 15u) / 16u, (hudlessSlot_.height + 7u) / 8u, 1u);

        outHudlessTex = hudlessTargetTex;
        outUiTex = uiTargetTex;
    }
    else
    {
        ctx->CSSetShader(cs_.Get(), nullptr, 0);
        if (hudlessReady)
        {
            ID3D11Buffer* cb0 = hudlessSlot_.cb.Get();
            ID3D11ShaderResourceView* srv0 = hudlessSlot_.ActiveSrv();
            ID3D11UnorderedAccessView* uav0 = hudlessUav;
            ctx->CSSetConstantBuffers(0, 1, &cb0);
            ctx->CSSetShaderResources(0, 1, &srv0);
            ctx->CSSetUnorderedAccessViews(0, 1, &uav0, nullptr);
            ctx->Dispatch((hudlessSlot_.width + 15u) / 16u, (hudlessSlot_.height + 7u) / 8u, 1u);
            outHudlessTex = hudlessTargetTex;
        }
        if (uiReady)
        {
            ID3D11Buffer* cb0 = uiSlot_.cb.Get();
            ID3D11ShaderResourceView* srv0 = uiSlot_.ActiveSrv();
            ID3D11UnorderedAccessView* uav0 = uiUav;
            ctx->CSSetConstantBuffers(0, 1, &cb0);
            ctx->CSSetShaderResources(0, 1, &srv0);
            ctx->CSSetUnorderedAccessViews(0, 1, &uav0, nullptr);
            ctx->Dispatch((uiSlot_.width + 15u) / 16u, (uiSlot_.height + 7u) / 8u, 1u);
            outUiTex = uiTargetTex;
        }
    }

    // Restoring prevUavs directly unbinds our private outUav(s) cleanly before restoring SRVs.
    ctx->CSSetUnorderedAccessViews(0, slotCount, prevUavs, nullptr);
    ctx->CSSetShaderResources(0, slotCount, prevSrvs);
    ctx->CSSetConstantBuffers(0, 1, &prevCb0);
    ctx->CSSetShader(prevCs, prevInst, prevInstCount);

    for (UINT i = 0; i < slotCount; ++i)
    {
        if (prevUavs[i]) prevUavs[i]->Release();
        if (prevSrvs[i]) prevSrvs[i]->Release();
    }
    if (prevCb0) prevCb0->Release();
    if (prevCs) prevCs->Release();
    for (UINT i = 0; i < prevInstCount; ++i)
    {
        if (prevInst[i]) prevInst[i]->Release();
    }
    return true;
}

ID3D11Texture2D* GammaMatchPass::Apply(
    ID3D11DeviceContext* ctx,
    ID3D11Texture2D* srcTex,
    float gamma,
    bool isUiPremul,
    DXGI_FORMAT preferredOutputFormat,
    bool* outDispatched)
{
    ID3D11Texture2D* outHudless = nullptr;
    ID3D11Texture2D* outUi = nullptr;
    const bool dispatched = ApplyPair(
        nullptr,
        ctx,
        isUiPremul ? nullptr : srcTex,
        isUiPremul ? srcTex : nullptr,
        gamma,
        preferredOutputFormat,
        outHudless,
        outUi);
    if (outDispatched)
        *outDispatched = dispatched;
    return isUiPremul ? outUi : outHudless;
}

void GammaMatchPass::ReleaseSizeDependentResources()
{
    hudlessSlot_.ReleaseTextures();
    uiSlot_.ReleaseTextures();
}

void GammaMatchPass::Reset()
{
    hudlessSlot_.ResetAll();
    uiSlot_.ResetAll();
    pairCs_.Reset();
    cs_.Reset();
    device_.Reset();
}
} // namespace aco
