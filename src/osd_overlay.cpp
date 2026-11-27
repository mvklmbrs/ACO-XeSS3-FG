#include "osd_overlay.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

#include "logger.h"
#include "osd_overlay_ps_cso.h"
#include "osd_overlay_vs_cso.h"

using Microsoft::WRL::ComPtr;

namespace aco
{
namespace
{
constexpr size_t kMaxLineChars = 48;
constexpr size_t kMaxLines = 4;

struct alignas(16) OsdConstants
{
    uint32_t panelOrigin[2];
    uint32_t panelSize[2];
    uint32_t backBufferSize[2];
    uint32_t scale;
    uint32_t lineCount;
    float lineColors[4][4];
    uint32_t packedChars[48]; // 192 bytes = 4 * 48 ASCII bytes
};

static_assert(sizeof(OsdConstants) == 288);

class OsdStateGuard
{
public:
    OsdStateGuard(ID3D11DeviceContext1* ctx, ID3DDeviceContextState* isolated)
        : ctx_(ctx)
    {
        if (ctx_ && isolated)
            ctx_->SwapDeviceContextState(isolated, savedState_.GetAddressOf());
    }

    ~OsdStateGuard()
    {
        if (ctx_ && savedState_)
        {
            ComPtr<ID3DDeviceContextState> discarded;
            ctx_->SwapDeviceContextState(savedState_.Get(), discarded.GetAddressOf());
        }
    }

    OsdStateGuard(const OsdStateGuard&) = delete;
    OsdStateGuard& operator=(const OsdStateGuard&) = delete;

    bool IsSwapped() const { return savedState_ != nullptr; }

private:
    ID3D11DeviceContext1* ctx_{};
    ComPtr<ID3DDeviceContextState> savedState_;
};

DXGI_FORMAT InferRtvFormat(DXGI_FORMAT resourceFmt)
{
    switch (resourceFmt)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return resourceFmt;
    }
}

void PackLine(OsdConstants& cb, size_t lineIdx, const char* text)
{
    if (lineIdx >= kMaxLines || !text)
        return;
    const size_t len = std::min<size_t>(std::strlen(text), kMaxLineChars);
    for (size_t i = 0; i < kMaxLineChars; ++i)
    {
        const uint8_t ch = (i < len) ? static_cast<uint8_t>(text[i]) : static_cast<uint8_t>(' ');
        const size_t byteIdx = lineIdx * kMaxLineChars + i;
        cb.packedChars[byteIdx >> 2] |= (static_cast<uint32_t>(ch) << ((byteIdx & 3u) * 8u));
    }
}
} // namespace

void OsdOverlay::OnBeforeResizeBuffers()
{
    primarySlot_.Reset();
    secondarySlot_.Reset();
}

void OsdOverlay::Reset()
{
    primarySlot_.Reset();
    secondarySlot_.Reset();
    hasLastCb_ = false;
    depthStencilState_.Reset();
    rasterizerState_.Reset();
    blendState_.Reset();
    constantBuffer_.Reset();
    ps_.Reset();
    vs_.Reset();
    isolatedState_.Reset();
    context1_.Reset();
    cachedContextRaw_ = nullptr;
    device_.Reset();
}

bool OsdOverlay::EnsureInitialized(ID3D11Device* device, ID3D11DeviceContext* context)
{
    if (device_)
    {
        if (device_.Get() != device)
            return false;
        if (context != cachedContextRaw_ || !context1_)
        {
            ComPtr<ID3D11DeviceContext1> ctx1;
            if (!context || FAILED(context->QueryInterface(IID_PPV_ARGS(&ctx1))) || !ctx1)
                return false;
            context1_ = std::move(ctx1);
            cachedContextRaw_ = context;
        }
        return true;
    }

    device_ = device;
    if (FAILED(context->QueryInterface(IID_PPV_ARGS(&context1_))) || !context1_)
    {
        Reset();
        return false;
    }

    ComPtr<ID3D11Device1> device1;
    if (FAILED(device_->QueryInterface(IID_PPV_ARGS(&device1))) || !device1)
    {
        Reset();
        return false;
    }

    const D3D_FEATURE_LEVEL fl = device_->GetFeatureLevel();
    const UINT flags = (device_->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED)
        ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED
        : 0;
    D3D_FEATURE_LEVEL chosen{};
    if (FAILED(device1->CreateDeviceContextState(
            flags, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), &chosen, &isolatedState_)) ||
        !isolatedState_)
    {
        Reset();
        return false;
    }

    if (FAILED(device_->CreateVertexShader(g_OsdOverlayVS, sizeof(g_OsdOverlayVS), nullptr, &vs_)) ||
        FAILED(device_->CreatePixelShader(g_OsdOverlayPS, sizeof(g_OsdOverlayPS), nullptr, &ps_)))
    {
        LogWarn("OsdOverlay shader creation failed; OSD disabled");
        Reset();
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = sizeof(OsdConstants);
    cbDesc.Usage = D3D11_USAGE_DEFAULT;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(device_->CreateBuffer(&cbDesc, nullptr, &constantBuffer_)))
    {
        Reset();
        return false;
    }

    D3D11_BLEND_DESC blendDesc{};
    blendDesc.RenderTarget[0].BlendEnable = TRUE;
    blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device_->CreateBlendState(&blendDesc, &blendState_)))
    {
        Reset();
        return false;
    }

    D3D11_RASTERIZER_DESC rsDesc{};
    rsDesc.FillMode = D3D11_FILL_SOLID;
    rsDesc.CullMode = D3D11_CULL_NONE;
    rsDesc.DepthClipEnable = FALSE;
    if (FAILED(device_->CreateRasterizerState(&rsDesc, &rasterizerState_)))
    {
        Reset();
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC dsDesc{};
    dsDesc.DepthEnable = FALSE;
    dsDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    if (FAILED(device_->CreateDepthStencilState(&dsDesc, &depthStencilState_)))
    {
        Reset();
        return false;
    }

    cachedContextRaw_ = context;
    return true;
}

ID3D11RenderTargetView* OsdOverlay::GetOrCreateRtv(
    CachedRtv& slot, ID3D11Texture2D* texture, uint32_t& outW, uint32_t& outH)
{
    if (!texture || !device_)
        return nullptr;

    if (slot.texture.Get() == texture && slot.rtv)
    {
        outW = slot.width;
        outH = slot.height;
        return slot.rtv.Get();
    }

    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.Width == 0 || desc.Height == 0 || !(desc.BindFlags & D3D11_BIND_RENDER_TARGET))
        return nullptr;

    const DXGI_FORMAT rtvFmt = InferRtvFormat(desc.Format);
    ComPtr<ID3D11RenderTargetView> rtv;
    HRESULT hr = E_FAIL;
    if (rtvFmt != desc.Format)
    {
        D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
        rtvDesc.Format = rtvFmt;
        rtvDesc.ViewDimension = (desc.SampleDesc.Count > 1)
            ? D3D11_RTV_DIMENSION_TEXTURE2DMS
            : D3D11_RTV_DIMENSION_TEXTURE2D;
        hr = device_->CreateRenderTargetView(texture, &rtvDesc, &rtv);
    }
    else
    {
        hr = device_->CreateRenderTargetView(texture, nullptr, &rtv);
    }
    if (FAILED(hr) || !rtv)
        return nullptr;

    slot.texture = texture;
    slot.rtv = std::move(rtv);
    slot.width = desc.Width;
    slot.height = desc.Height;
    outW = desc.Width;
    outH = desc.Height;
    return slot.rtv.Get();
}

bool OsdOverlay::RenderToSwapChain(
    ID3D11DeviceContext* immediateContext,
    IDXGISwapChain* swapChain,
    const OsdSnapshot& state,
    uint32_t scale)
{
    if (!immediateContext || !swapChain)
        return false;

    ComPtr<ID3D11Texture2D> backBuffer;
    if (FAILED(swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) || !backBuffer)
        return false;

    return RenderToTexture(immediateContext, backBuffer.Get(), state, scale);
}

bool OsdOverlay::RenderToTexture(
    ID3D11DeviceContext* immediateContext,
    ID3D11Texture2D* targetTex,
    const OsdSnapshot& state,
    uint32_t scale)
{
    return RenderToTextures(immediateContext, targetTex, nullptr, state, scale);
}

bool OsdOverlay::RenderToTextures(
    ID3D11DeviceContext* immediateContext,
    ID3D11Texture2D* primaryTex,
    ID3D11Texture2D* secondaryTex,
    const OsdSnapshot& state,
    uint32_t scale)
{
    if (!immediateContext || !primaryTex)
        return false;

    if (!device_ || immediateContext != cachedContextRaw_)
    {
        ComPtr<ID3D11Device> dev;
        immediateContext->GetDevice(&dev);
        if (!dev || !EnsureInitialized(dev.Get(), immediateContext))
            return false;
        cachedContextRaw_ = immediateContext;
    }

    uint32_t bbW = 0;
    uint32_t bbH = 0;
    ID3D11RenderTargetView* rtvPrimary = GetOrCreateRtv(primarySlot_, primaryTex, bbW, bbH);
    if (!rtvPrimary || bbW < 128 || bbH < 64)
        return false;

    uint32_t secW = 0;
    uint32_t secH = 0;
    ID3D11RenderTargetView* rtvSecondary = nullptr;
    if (secondaryTex && secondaryTex != primaryTex)
    {
        rtvSecondary = GetOrCreateRtv(secondarySlot_, secondaryTex, secW, secH);
        if (rtvSecondary && (secW < 128 || secH < 64))
            rtvSecondary = nullptr;
    }
    else
    {
        secondarySlot_.Reset();
    }

    const uint32_t s = std::clamp(scale, 1u, 3u);

    char line0[64]{};
    char line1[64]{};
    char line2[64]{};
    char line3[64]{};

    if (state.debugMode != DebugViewMode::Off)
    {
        std::snprintf(line0, sizeof(line0), "F7 DEBUG: %s", DebugViewModeName(state.debugMode));
    }
    else if (state.xessEnabled)
    {
        if (state.xessFailed)
        {
            std::snprintf(line0, sizeof(line0), "XeSS-SR: FALLBACK (Game TAA)");
        }
        else
        {
            const char* backend = (state.backendTag && state.backendTag[0]) ? state.backendTag : "DX12";
            const char* qual = (state.qualityName && state.qualityName[0]) ? state.qualityName : "Auto";
            std::snprintf(line0, sizeof(line0), "XeSS-SR [%s]: ON (%s)", backend, qual);
        }
    }
    else
    {
        std::snprintf(line0, sizeof(line0), "XeSS-SR: OFF (Game TAA)");
    }

    if (state.proxyActive)
    {
        char fgPart[32]{};
        if (!state.fgAvailable)
            std::snprintf(fgPart, sizeof(fgPart), "XeSS-FG: N/A");
        else if (!state.fgEnabled)
            std::snprintf(fgPart, sizeof(fgPart), "XeSS-FG: OFF");
        else if (state.fgMenuPaused)
            std::snprintf(fgPart, sizeof(fgPart), "XeSS-FG: %uX (MENU PAUSE)", state.fgMultiplier);
        else if (state.fgTargetOutputFps > 0)
            std::snprintf(fgPart, sizeof(fgPart), "XeSS-FG: %uX (%u cap)", state.fgMultiplier, state.fgTargetOutputFps);
        else
            std::snprintf(fgPart, sizeof(fgPart), "XeSS-FG: %uX", state.fgMultiplier);

        char xellPart[32]{};
        if (!state.xellAvailable)
            std::snprintf(xellPart, sizeof(xellPart), "XeLL: N/A");
        else if (state.xellEnabled && state.xellLatencyMs > 0.05f)
            std::snprintf(xellPart, sizeof(xellPart), "XeLL: ON (%.1f ms)", state.xellLatencyMs);
        else if (state.xellEnabled)
            std::snprintf(xellPart, sizeof(xellPart), "XeLL: ON");
        else
            std::snprintf(xellPart, sizeof(xellPart), "XeLL: OFF");

        std::snprintf(line1, sizeof(line1), "%s | %s", fgPart, xellPart);
    }
    else
    {
        std::snprintf(line1, sizeof(line1), "Proxy: Native DX11 | XeLL: OFF");
    }

    if (state.fgAvailable && state.fgEnabled && state.fgActive && state.outFps > state.fps * 1.15f)
    {
        const float outMs = (state.outFrameMs > 0.01f)
            ? state.outFrameMs
            : (state.outFps > 0.01f ? (1000.0f / state.outFps) : 0.0f);
        std::snprintf(line2, sizeof(line2), "FPS: %.1f out / %.1f base (%.1f ms)",
            state.outFps, state.fps, outMs);
    }
    else
    {
        std::snprintf(line2, sizeof(line2), "FPS: %.1f  (%.1f ms)", state.fps, state.frameMs);
    }

    if (state.inputWidth > 0 && state.outputWidth > 0)
    {
        std::snprintf(line3, sizeof(line3), "RES: %ux%u -> %ux%u",
            state.inputWidth, state.inputHeight, state.outputWidth, state.outputHeight);
    }
    else
    {
        std::snprintf(line3, sizeof(line3), "RES: %ux%u (waiting TAA)", bbW, bbH);
    }

    const size_t maxChars = std::min<size_t>(
        kMaxLineChars,
        std::max({std::strlen(line0), std::strlen(line1), std::strlen(line2), std::strlen(line3)}));
    const uint32_t panelW = static_cast<uint32_t>(12u * s + maxChars * 6u * s);
    const uint32_t panelH = static_cast<uint32_t>(10u * s + kMaxLines * 9u * s);

    OsdConstants cb{};
    cb.panelOrigin[0] = 16;
    cb.panelOrigin[1] = 16;
    cb.panelSize[0] = std::min(panelW, bbW > 32 ? bbW - 32 : bbW);
    cb.panelSize[1] = std::min(panelH, bbH > 32 ? bbH - 32 : bbH);
    cb.backBufferSize[0] = bbW;
    cb.backBufferSize[1] = bbH;
    cb.scale = s;
    cb.lineCount = static_cast<uint32_t>(kMaxLines);

    // Line 0 color: green (XeSS ON), cyan (F7 Debug), amber (OFF / Fallback).
    if (state.debugMode != DebugViewMode::Off)
    {
        cb.lineColors[0][0] = 0.35f; cb.lineColors[0][1] = 0.88f; cb.lineColors[0][2] = 1.00f; cb.lineColors[0][3] = 1.0f;
    }
    else if (state.xessEnabled && !state.xessFailed)
    {
        cb.lineColors[0][0] = 0.32f; cb.lineColors[0][1] = 0.96f; cb.lineColors[0][2] = 0.44f; cb.lineColors[0][3] = 1.0f;
    }
    else
    {
        cb.lineColors[0][0] = 0.96f; cb.lineColors[0][1] = 0.78f; cb.lineColors[0][2] = 0.30f; cb.lineColors[0][3] = 1.0f;
    }
    // Line 1 color: bright emerald when XeSS-FG is actively generating, amber on MENU PAUSE, teal when armed, slate otherwise.
    if (state.proxyActive && state.fgAvailable && state.fgEnabled && state.fgMenuPaused)
    {
        cb.lineColors[1][0] = 0.98f; cb.lineColors[1][1] = 0.80f; cb.lineColors[1][2] = 0.34f; cb.lineColors[1][3] = 1.0f;
    }
    else if (state.proxyActive && state.fgAvailable && state.fgEnabled && state.fgActive)
    {
        cb.lineColors[1][0] = 0.28f; cb.lineColors[1][1] = 0.96f; cb.lineColors[1][2] = 0.72f; cb.lineColors[1][3] = 1.0f;
    }
    else if (state.proxyActive &&
             ((state.fgAvailable && state.fgEnabled) || (state.xellAvailable && state.xellEnabled)))
    {
        cb.lineColors[1][0] = 0.38f; cb.lineColors[1][1] = 0.92f; cb.lineColors[1][2] = 0.84f; cb.lineColors[1][3] = 1.0f;
    }
    else
    {
        cb.lineColors[1][0] = 0.68f; cb.lineColors[1][1] = 0.74f; cb.lineColors[1][2] = 0.82f; cb.lineColors[1][3] = 1.0f;
    }
    // Line 2 color: crisp white for FPS / frameMs.
    cb.lineColors[2][0] = 0.95f; cb.lineColors[2][1] = 0.96f; cb.lineColors[2][2] = 0.98f; cb.lineColors[2][3] = 1.0f;
    // Line 3 color: cool light blue-gray for resolution.
    cb.lineColors[3][0] = 0.76f; cb.lineColors[3][1] = 0.85f; cb.lineColors[3][2] = 0.95f; cb.lineColors[3][3] = 1.0f;

    PackLine(cb, 0, line0);
    PackLine(cb, 1, line1);
    PackLine(cb, 2, line2);
    PackLine(cb, 3, line3);

    OsdStateGuard guard(context1_.Get(), isolatedState_.Get());
    if (!guard.IsSwapped())
        return false;

    auto uploadCbIfDirty = [&](const OsdConstants& curCb) {
        static_assert(sizeof(OsdConstants) == sizeof(lastCbBytes_));
        if (!hasLastCb_ || std::memcmp(lastCbBytes_.data(), &curCb, sizeof(curCb)) != 0)
        {
            context1_->UpdateSubresource(constantBuffer_.Get(), 0, nullptr, &curCb, 0, 0);
            std::memcpy(lastCbBytes_.data(), &curCb, sizeof(curCb));
            hasLastCb_ = true;
        }
    };
    uploadCbIfDirty(cb);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<float>(bbW);
    vp.Height = static_cast<float>(bbH);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    ID3D11Buffer* cbs[] = {constantBuffer_.Get()};
    const float blendFactor[4] = {0, 0, 0, 0};

    context1_->OMSetBlendState(blendState_.Get(), blendFactor, 0xFFFFFFFFu);
    context1_->OMSetDepthStencilState(depthStencilState_.Get(), 0);
    context1_->RSSetState(rasterizerState_.Get());
    context1_->RSSetViewports(1, &vp);
    context1_->IASetInputLayout(nullptr);
    context1_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context1_->VSSetShader(vs_.Get(), nullptr, 0);
    context1_->VSSetConstantBuffers(0, 1, cbs);
    context1_->PSSetShader(ps_.Get(), nullptr, 0);
    context1_->PSSetConstantBuffers(0, 1, cbs);

    context1_->OMSetRenderTargets(1, &rtvPrimary, nullptr);
    context1_->Draw(4, 0);

    if (rtvSecondary)
    {
        if (secW != bbW || secH != bbH)
        {
            OsdConstants secCb = cb;
            secCb.panelSize[0] = std::min(panelW, secW > 32 ? secW - 32 : secW);
            secCb.panelSize[1] = std::min(panelH, secH > 32 ? secH - 32 : secH);
            secCb.backBufferSize[0] = secW;
            secCb.backBufferSize[1] = secH;
            uploadCbIfDirty(secCb);
            vp.Width = static_cast<float>(secW);
            vp.Height = static_cast<float>(secH);
            context1_->RSSetViewports(1, &vp);
        }
        context1_->OMSetRenderTargets(1, &rtvSecondary, nullptr);
        context1_->Draw(4, 0);
    }

    ID3D11RenderTargetView* nullRtv = nullptr;
    context1_->OMSetRenderTargets(1, &nullRtv, nullptr);
    return true;
}
} // namespace aco
