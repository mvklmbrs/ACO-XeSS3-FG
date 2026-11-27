#include "motion_depth_pass.h"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <iomanip>
#include <sstream>

#include "debug_visualize_cso.h"
#include "logger.h"
#include "motion_depth_decode_cso.h"
#include "motion_depth_decode_raw_cso.h"
#include "post_taa_composite_cso.h"
#include "rcas_sharpen_cso.h"

using Microsoft::WRL::ComPtr;

namespace aco
{
namespace
{
struct alignas(16) MotionDepthConstants
{
    float fullResSize[2];
    float fullResSizeInv[2];
    float zFrontBackValueY;
    uint32_t dilationMode;
    uint32_t invertOutputDepth;
    float defaultFarDeviceDepth;
    float farThreshold;
    float farThresholdPad[3];
    float clipXYZToViewPos[16];
    float viewToWorld[16];
    float worldViewProjPrevFrame[16];
    float projection22;
    float projection23;
    float projection32;
    uint32_t useGpuCameraCbs;
};

static_assert(sizeof(MotionDepthConstants) == 256);

struct alignas(16) DebugVizConstants
{
    uint32_t outputSize[2];
    uint32_t inputSize[2];
    uint32_t mode;
    float mvScalePixels;
    float farThreshold;
    uint32_t depthIsInverted;
};

static_assert(sizeof(DebugVizConstants) == 32);

struct alignas(16) SharpenConstants
{
    uint32_t outputSize[2];
    float sharpness;
    float padding;
};

static_assert(sizeof(SharpenConstants) == 16);

// Minimal CS-only state guard: saves/restores only the exact CS shader, SRV, UAV, and CB slots
// touched by MotionDepthPass / ApplySharpen, avoiding full SwapDeviceContextState round-trips.
class ComputeBindingsGuard
{
public:
    static constexpr UINT kMaxSrvs = 5;
    static constexpr UINT kMaxUavs = 2;
    static constexpr UINT kMaxCbs = 3;

    ComputeBindingsGuard(ID3D11DeviceContext* context, UINT srvCount, UINT uavCount, UINT cbCount)
        : context_(context)
        , srvCount_(std::min(srvCount, kMaxSrvs))
        , uavCount_(std::min(uavCount, kMaxUavs))
        , cbCount_(std::min(cbCount, kMaxCbs))
    {
        if (!context_)
            return;
        context_->CSGetShader(&prevCs_, prevCi_, &prevCiCount_);
        if (srvCount_ > 0)
            context_->CSGetShaderResources(0, srvCount_, prevSrvs_);
        if (uavCount_ > 0)
            context_->CSGetUnorderedAccessViews(0, uavCount_, prevUavs_);
        if (cbCount_ > 0)
            context_->CSGetConstantBuffers(0, cbCount_, prevCbs_);
    }

    ComputeBindingsGuard(const ComputeBindingsGuard&) = delete;
    ComputeBindingsGuard& operator=(const ComputeBindingsGuard&) = delete;

    ~ComputeBindingsGuard()
    {
        if (!context_)
            return;

        // 1. Unbind our private UAVs first so restoring prevSrvs can never trigger an SRV/UAV hazard.
        if (uavCount_ > 0)
        {
            ID3D11UnorderedAccessView* nullUavs[kMaxUavs]{};
            context_->CSSetUnorderedAccessViews(0, uavCount_, nullUavs, nullptr);
        }
        // 2. Restore caller SRVs, then rebind caller UAVs only if any were actually bound.
        if (srvCount_ > 0)
            context_->CSSetShaderResources(0, srvCount_, prevSrvs_);
        if (uavCount_ > 0)
        {
            bool anyPrevUav = false;
            for (UINT i = 0; i < uavCount_; ++i)
            {
                if (prevUavs_[i])
                {
                    anyPrevUav = true;
                    break;
                }
            }
            if (anyPrevUav)
                context_->CSSetUnorderedAccessViews(0, uavCount_, prevUavs_, nullptr);
        }
        if (cbCount_ > 0)
            context_->CSSetConstantBuffers(0, cbCount_, prevCbs_);
        context_->CSSetShader(prevCs_, prevCi_, prevCiCount_);

        for (UINT i = 0; i < uavCount_; ++i)
        {
            if (prevUavs_[i])
                prevUavs_[i]->Release();
        }
        for (UINT i = 0; i < srvCount_; ++i)
        {
            if (prevSrvs_[i])
                prevSrvs_[i]->Release();
        }
        for (UINT i = 0; i < cbCount_; ++i)
        {
            if (prevCbs_[i])
                prevCbs_[i]->Release();
        }
        if (prevCs_)
            prevCs_->Release();
        for (UINT i = 0; i < prevCiCount_; ++i)
        {
            if (prevCi_[i])
                prevCi_[i]->Release();
        }
    }

private:
    ID3D11DeviceContext* context_{};
    UINT srvCount_{};
    UINT uavCount_{};
    UINT cbCount_{};
    ID3D11ComputeShader* prevCs_{};
    ID3D11ClassInstance* prevCi_[16]{};
    UINT prevCiCount_{16};
    ID3D11ShaderResourceView* prevSrvs_[kMaxSrvs]{};
    ID3D11UnorderedAccessView* prevUavs_[kMaxUavs]{};
    ID3D11Buffer* prevCbs_[kMaxCbs]{};
};

bool AllFinite(const float* values, size_t count)
{
    for (size_t i = 0; i < count; ++i)
    {
        if (!std::isfinite(values[i]))
            return false;
    }
    return true;
}

DXGI_FORMAT InferTypedSrvFormat(DXGI_FORMAT resourceFormat, DXGI_FORMAT viewFormat)
{
    if (viewFormat != DXGI_FORMAT_UNKNOWN)
        return viewFormat;
    switch (resourceFormat)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    default: return resourceFormat;
    }
}

DXGI_FORMAT ChooseDebugOutputFormat(DXGI_FORMAT gameOutputFormat)
{
    switch (gameOutputFormat)
    {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R11G11B10_FLOAT: return DXGI_FORMAT_R11G11B10_FLOAT;
    default: return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
}
} // namespace

void MotionDepthPass::Reset()
{
    debugOutputUav_.Reset();
    debugOutput_.Reset();
    debugOutputFormat_ = DXGI_FORMAT_UNKNOWN;
    deviceDepthSrv_.Reset();
    deviceDepthUav_.Reset();
    deviceDepth_.Reset();
    decodedMotionSrv_.Reset();
    decodedMotionUav_.Reset();
    decodedMotion_.Reset();
    sharpenCB_.Reset();
    debugVizCB_.Reset();
    motionDepthCB_.Reset();
    rcasSharpenCS_.Reset();
    debugVizCS_.Reset();
    motionDepthRawCS_.Reset();
    motionDepthCS_.Reset();
    device_.Reset();
    mvWidth_ = 0;
    mvHeight_ = 0;
    outWidth_ = 0;
    outHeight_ = 0;
    lastSharpenW_ = 0;
    lastSharpenH_ = 0;
    lastSharpenValue_ = -1.0f;
    effectiveDepthInverted_ = true;
    hasValidNativeDepthPolarity_ = false;
    lastValidNativeDepthInverted_ = true;
    lastValidProjP22_ = 0.0f;
    lastValidProjP23_ = -1.0f;
    lastValidProjP32_ = 0.1f;
    degenerateCameraHoldLogCount_ = 0;
    lastCamera_ = {};
}

bool MotionDepthPass::EnsureInitialized(ID3D11Device* device)
{
    if (device_)
    {
        if (device_.Get() != device)
        {
            LogError("D3D11 device changed across frames; refusing cross-device MotionDepthPass");
            return false;
        }
        return true;
    }

    device_ = device;
    const D3D_FEATURE_LEVEL featureLevel = device_->GetFeatureLevel();

    HRESULT hr = device_->CreateComputeShader(
        g_MotionDepthDecodeCS, sizeof(g_MotionDepthDecodeCS), nullptr, &motionDepthCS_);
    if (FAILED(hr) || !motionDepthCS_)
    {
        LogError("CreateComputeShader(motion_depth_decode) failed hr=" + FormatHResult(hr));
        Reset();
        return false;
    }

    hr = device_->CreateComputeShader(
        g_MotionDepthDecodeRawCS, sizeof(g_MotionDepthDecodeRawCS), nullptr, &motionDepthRawCS_);
    if (FAILED(hr) || !motionDepthRawCS_)
    {
        LogError("CreateComputeShader(motion_depth_decode_raw) failed hr=" + FormatHResult(hr));
        Reset();
        return false;
    }

    hr = device_->CreateComputeShader(
        g_DebugVisualizeCS, sizeof(g_DebugVisualizeCS), nullptr, &debugVizCS_);
    if (FAILED(hr) || !debugVizCS_)
    {
        LogError("CreateComputeShader(debug_visualize) failed hr=" + FormatHResult(hr));
        Reset();
        return false;
    }

    hr = device_->CreateComputeShader(
        g_RcasSharpenCS, sizeof(g_RcasSharpenCS), nullptr, &rcasSharpenCS_);
    if (FAILED(hr) || !rcasSharpenCS_)
    {
        LogError("CreateComputeShader(rcas_sharpen) failed hr=" + FormatHResult(hr));
        Reset();
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.Usage = D3D11_USAGE_DEFAULT;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.ByteWidth = sizeof(MotionDepthConstants);
    hr = device_->CreateBuffer(&cbDesc, nullptr, &motionDepthCB_);
    if (FAILED(hr) || !motionDepthCB_)
    {
        LogError("CreateBuffer(MotionDepthConstants) failed hr=" + FormatHResult(hr));
        Reset();
        return false;
    }

    cbDesc.ByteWidth = sizeof(DebugVizConstants);
    hr = device_->CreateBuffer(&cbDesc, nullptr, &debugVizCB_);
    if (FAILED(hr) || !debugVizCB_)
    {
        LogError("CreateBuffer(DebugVizConstants) failed hr=" + FormatHResult(hr));
        Reset();
        return false;
    }

    cbDesc.ByteWidth = sizeof(SharpenConstants);
    hr = device_->CreateBuffer(&cbDesc, nullptr, &sharpenCB_);
    if (FAILED(hr) || !sharpenCB_)
    {
        LogError("CreateBuffer(SharpenConstants) failed hr=" + FormatHResult(hr));
        Reset();
        return false;
    }

    LogInfo("MotionDepthPass initialized featureLevel=" + FormatHex(static_cast<uint32_t>(featureLevel)));
    return true;
}

bool MotionDepthPass::EnsureResources(
    uint32_t mvWidth, uint32_t mvHeight, uint32_t outWidth, uint32_t outHeight)
{
    if (!decodedMotion_ || !deviceDepth_ || mvWidth != mvWidth_ || mvHeight != mvHeight_)
    {
        decodedMotionSrv_.Reset();
        decodedMotionUav_.Reset();
        decodedMotion_.Reset();
        deviceDepthSrv_.Reset();
        deviceDepthUav_.Reset();
        deviceDepth_.Reset();
        mvWidth_ = 0;
        mvHeight_ = 0;

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = mvWidth;
        desc.Height = mvHeight;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R16G16_FLOAT;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

        HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &decodedMotion_);
        if (FAILED(hr))
        {
            LogError("CreateTexture2D(decodedMotion) failed hr=" + FormatHResult(hr));
            return false;
        }
        if (FAILED(hr = device_->CreateUnorderedAccessView(decodedMotion_.Get(), nullptr, &decodedMotionUav_)) ||
            FAILED(hr = device_->CreateShaderResourceView(decodedMotion_.Get(), nullptr, &decodedMotionSrv_)))
        {
            LogError("CreateView(decodedMotion) failed hr=" + FormatHResult(hr));
            return false;
        }

        desc.Format = DXGI_FORMAT_R32_FLOAT;
        hr = device_->CreateTexture2D(&desc, nullptr, &deviceDepth_);
        if (FAILED(hr))
        {
            LogError("CreateTexture2D(deviceDepth) failed hr=" + FormatHResult(hr));
            return false;
        }
        if (FAILED(hr = device_->CreateUnorderedAccessView(deviceDepth_.Get(), nullptr, &deviceDepthUav_)) ||
            FAILED(hr = device_->CreateShaderResourceView(deviceDepth_.Get(), nullptr, &deviceDepthSrv_)))
        {
            LogError("CreateView(deviceDepth) failed hr=" + FormatHResult(hr));
            return false;
        }

        mvWidth_ = mvWidth;
        mvHeight_ = mvHeight;
        LogInfo("Allocated MV/Depth surfaces input=" + std::to_string(mvWidth_) + "x" +
                std::to_string(mvHeight_) + " output=" + std::to_string(outWidth) + "x" +
                std::to_string(outHeight));
    }

    if (outWidth != outWidth_ || outHeight != outHeight_)
    {
        debugOutputUav_.Reset();
        debugOutput_.Reset();
        debugOutputFormat_ = DXGI_FORMAT_UNKNOWN;
        outWidth_ = 0;
        outHeight_ = 0;
    }

    return true;
}

bool MotionDepthPass::EnsureOutputScratch(uint32_t outW, uint32_t outH, DXGI_FORMAT gameOutputFormat)
{
    const DXGI_FORMAT requiredFmt = ChooseDebugOutputFormat(gameOutputFormat);
    if (debugOutput_ && outWidth_ == outW && outHeight_ == outH && debugOutputFormat_ == requiredFmt)
        return true;

    debugOutputUav_.Reset();
    debugOutput_.Reset();
    debugOutputFormat_ = DXGI_FORMAT_UNKNOWN;

    D3D11_TEXTURE2D_DESC debugDesc{};
    debugDesc.Width = outW;
    debugDesc.Height = outH;
    debugDesc.MipLevels = 1;
    debugDesc.ArraySize = 1;
    debugDesc.Format = requiredFmt;
    debugDesc.SampleDesc.Count = 1;
    debugDesc.Usage = D3D11_USAGE_DEFAULT;
    debugDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    HRESULT hr = device_->CreateTexture2D(&debugDesc, nullptr, &debugOutput_);
    if (FAILED(hr) ||
        FAILED(hr = device_->CreateUnorderedAccessView(debugOutput_.Get(), nullptr, &debugOutputUav_)))
    {
        LogError("Output scratch texture/UAV creation failed hr=" + FormatHResult(hr));
        debugOutputUav_.Reset();
        debugOutput_.Reset();
        return false;
    }
    outWidth_ = outW;
    outHeight_ = outH;
    debugOutputFormat_ = requiredFmt;
    return true;
}

bool MotionDepthPass::CreateTextureSrv(
    ID3D11Resource* resource, DXGI_FORMAT viewFormat, ID3D11ShaderResourceView** srvOut)
{
    if (!resource || !srvOut)
        return false;
    *srvOut = nullptr;

    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&tex))) || !tex)
        return false;

    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    const DXGI_FORMAT effectiveViewFormat = InferTypedSrvFormat(desc.Format, viewFormat);
    if (effectiveViewFormat != desc.Format)
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = effectiveViewFormat;
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MostDetailedMip = 0;
        srvDesc.Texture2D.MipLevels = desc.MipLevels ? desc.MipLevels : 1;
        const HRESULT hr = device_->CreateShaderResourceView(resource, &srvDesc, srvOut);
        if (FAILED(hr))
        {
            LogError("CreateShaderResourceView(explicit format=" + FormatDxgiFormat(effectiveViewFormat) +
                     ") failed hr=" + FormatHResult(hr));
            return false;
        }
        return true;
    }

    const HRESULT hr = device_->CreateShaderResourceView(resource, nullptr, srvOut);
    if (FAILED(hr))
    {
        LogError("CreateShaderResourceView(default format=" + FormatDxgiFormat(desc.Format) +
                 ") failed hr=" + FormatHResult(hr));
        return false;
    }
    return true;
}

void MotionDepthPass::LogMotionAlphaStats(
    ID3D11DeviceContext* context, ID3D11Resource* packedMotion, uint32_t width, uint32_t height, uint64_t sequence)
{
    if (!context || !packedMotion || !width || !height)
        return;

    ComPtr<ID3D11Texture2D> srcTex;
    if (FAILED(packedMotion->QueryInterface(IID_PPV_ARGS(&srcTex))) || !srcTex)
        return;

    D3D11_TEXTURE2D_DESC desc{};
    srcTex->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM &&
        desc.Format != DXGI_FORMAT_R8G8B8A8_TYPELESS &&
        desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
        desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM)
    {
        LogWarn("MOTION_ALPHA_PROBE skipped unsupported format=" + FormatDxgiFormat(desc.Format));
        return;
    }

    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;

    ComPtr<ID3D11Texture2D> staging;
    HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &staging);
    if (FAILED(hr) || !staging)
    {
        LogWarn("MOTION_ALPHA_PROBE CreateTexture2D(staging) failed hr=" + FormatHResult(hr));
        return;
    }

    context->CopyResource(staging.Get(), packedMotion);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr) || !mapped.pData)
    {
        LogWarn("MOTION_ALPHA_PROBE Map failed hr=" + FormatHResult(hr));
        return;
    }

    std::array<uint64_t, 256> histogram{};
    uint64_t sampledCount = 0;
    uint64_t sumAlpha = 0;
    uint8_t minAlpha = 255;
    uint8_t maxAlpha = 0;

    constexpr uint32_t kStride = 4;
    for (uint32_t y = 0; y < height; y += kStride)
    {
        const auto* row = static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
        for (uint32_t x = 0; x < width; x += kStride)
        {
            const uint8_t a = row[x * 4 + 3];
            minAlpha = std::min(minAlpha, a);
            maxAlpha = std::max(maxAlpha, a);
            sumAlpha += a;
            ++histogram[a];
            ++sampledCount;
        }
    }
    context->Unmap(staging.Get(), 0);

    if (sampledCount == 0)
        return;

    uint32_t uniqueCount = 0;
    for (uint64_t count : histogram)
    {
        if (count > 0)
            ++uniqueCount;
    }
    const double mean = static_cast<double>(sumAlpha) / static_cast<double>(sampledCount);
    const double zeroPct = 100.0 * static_cast<double>(histogram[0]) / static_cast<double>(sampledCount);
    const double fullPct = 100.0 * static_cast<double>(histogram[255]) / static_cast<double>(sampledCount);
    const uint64_t midCount = sampledCount - histogram[0] - histogram[255];
    const double midPct = 100.0 * static_cast<double>(midCount) / static_cast<double>(sampledCount);

    std::ostringstream out;
    out << std::fixed << std::setprecision(2)
        << "MOTION_ALPHA_PROBE sequence=" << sequence
        << " sampled=" << sampledCount
        << " min=" << static_cast<unsigned int>(minAlpha)
        << " max=" << static_cast<unsigned int>(maxAlpha)
        << " mean=" << mean
        << " unique=" << uniqueCount
        << " zeroPct=" << zeroPct << "%"
        << " fullPct=" << fullPct << "%"
        << " midPct=" << midPct << "%";
    LogInfo(out.str());
}

ResolvedDepthProjection MotionDepthPass::ResolveDepthPolarity(
    const CapturedTaaFrame& frame,
    const ModConfig& config)
{
    ResolvedDepthProjection out{};
    if (!AllFinite(frame.maxViewDepthParams, std::size(frame.maxViewDepthParams)))
    {
        LogError("Invalid non-finite maxViewDepthParams");
        return out;
    }

    bool sourceInverted = lastValidNativeDepthInverted_;
    bool targetNativeInverted = lastValidNativeDepthInverted_;
    float projP22 = frame.projection22;
    float projP23 = frame.projection23;
    float projP32 = frame.projection32;

    const bool cb6ProjValid =
        std::isfinite(frame.projection22) &&
        std::isfinite(frame.projection23) &&
        std::isfinite(frame.projection32) &&
        std::abs(frame.projection23) >= 1e-8f;

    if (frame.hasCpuCameraMatrices)
    {
        const bool prevWvpFinite = !frame.hasCpuPrevWvp ||
            AllFinite(frame.worldViewProjPrevFrame, std::size(frame.worldViewProjPrevFrame));
        const bool cb6Finite =
            std::isfinite(frame.projection22) &&
            std::isfinite(frame.projection23) &&
            std::isfinite(frame.projection32);
        if (!cb6Finite ||
            !std::isfinite(frame.zFrontBackValueY) ||
            !AllFinite(frame.clipXYZToViewPos, std::size(frame.clipXYZToViewPos)) ||
            !AllFinite(frame.viewToWorld, std::size(frame.viewToWorld)) ||
            !prevWvpFinite)
        {
            LogError("Invalid non-finite projection or motion reconstruction constants");
            return out;
        }
        if (!frame.hasCpuPrevWvp && !frame.gpuCb4)
        {
            LogError("Split CPU cb2 / GPU cb4 mode missing gpuCb4");
            return out;
        }

        // ExtractCameraMatrices reconstructs the authoritative projection matrix from cb2
        // (clipXYZToViewPos) and only uses cb6 P22/P23/P32 for diagnostic residual checks.
        // Do not reject a frame solely because cb6.projection23 is transiently 0.
        const float safeCb6P22 = cb6ProjValid ? frame.projection22 : lastValidProjP22_;
        const float safeCb6P23 = cb6ProjValid ? frame.projection23 : lastValidProjP23_;
        const float safeCb6P32 = cb6ProjValid ? frame.projection32 : lastValidProjP32_;
        lastCamera_ = ExtractCameraMatrices(
            frame.viewToWorld,
            frame.clipXYZToViewPos,
            safeCb6P22,
            safeCb6P23,
            safeCb6P32);
        out.camera = lastCamera_;

        // Always project DeviceDepth using the authoritative projectionMatrix reconstructed from
        // clipXYZToViewPos (Reversed-Z in live AC Odyssey) so DeviceDepth, xefg_projMatrix_dx,
        // and XESS_INIT_FLAG_INVERTED_DEPTH / XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH match.
        // On transient transition/fade frames where clipXYZToViewPos is degenerate/zero, preserve
        // the last valid depth polarity so XeSS-SR never performs a spurious re-initialization.
        if (lastCamera_.valid)
        {
            sourceInverted = lastCamera_.nativeDepthInverted;
            targetNativeInverted = lastCamera_.nativeDepthInverted;
            projP22 = lastCamera_.projP22;
            projP23 = lastCamera_.projP23;
            projP32 = lastCamera_.projP32;
            hasValidNativeDepthPolarity_ = true;
            lastValidNativeDepthInverted_ = targetNativeInverted;
            lastValidProjP22_ = projP22;
            lastValidProjP23_ = projP23;
            lastValidProjP32_ = projP32;
        }
        else if (hasValidNativeDepthPolarity_)
        {
            sourceInverted = lastValidNativeDepthInverted_;
            targetNativeInverted = lastValidNativeDepthInverted_;
            projP22 = lastValidProjP22_;
            projP23 = lastValidProjP23_;
            projP32 = lastValidProjP32_;
            if (degenerateCameraHoldLogCount_ < 8)
            {
                ++degenerateCameraHoldLogCount_;
                LogInfo("TRANSIENT_DEGENERATE_CAMERA_HELD seq=" + std::to_string(frame.sequence) +
                        " preservedDepthInverted=" + (targetNativeInverted ? "1" : "0"));
            }
        }
        else if (!cb6ProjValid)
        {
            LogError("Invalid zero cb6.projection23 with no valid cb2 or prior projection fallback");
            return out;
        }
        else
        {
            const float dNear = std::clamp(
                (frame.projection22 * 0.2f - frame.projection32) / (frame.projection23 * 0.2f), 0.0f, 1.0f);
            const float dFar = std::clamp(
                (frame.projection22 * 500.0f - frame.projection32) / (frame.projection23 * 500.0f), 0.0f, 1.0f);
            sourceInverted = (dNear > dFar);
            targetNativeInverted = sourceInverted;
        }
    }
    else
    {
        // GPU-copied cb2/cb4 mode: FarMotion reads cb2/cb4 directly on the GPU, while DeviceDepth
        // uses fresh per-frame cb6 P22/P23/P32 and preserves the authoritative startup depth polarity
        // via the exact algebraic identity revDepth == 1.0 - stdDepth when cb6 polarity differs.
        if (!frame.gpuCb2 || !frame.gpuCb4)
        {
            LogError("GPU camera CB mode missing gpuCb2 or gpuCb4");
            return out;
        }
        if (cb6ProjValid)
        {
            const float dNear = std::clamp(
                (frame.projection22 * 0.2f - frame.projection32) / (frame.projection23 * 0.2f), 0.0f, 1.0f);
            const float dFar = std::clamp(
                (frame.projection22 * 500.0f - frame.projection32) / (frame.projection23 * 500.0f), 0.0f, 1.0f);
            sourceInverted = (dNear > dFar);
            targetNativeInverted = hasValidNativeDepthPolarity_ ? lastValidNativeDepthInverted_ : sourceInverted;
            projP22 = frame.projection22;
            projP23 = frame.projection23;
            projP32 = frame.projection32;
        }
        else if (hasValidNativeDepthPolarity_)
        {
            sourceInverted = lastValidNativeDepthInverted_;
            targetNativeInverted = lastValidNativeDepthInverted_;
            projP22 = lastValidProjP22_;
            projP23 = lastValidProjP23_;
            projP32 = lastValidProjP32_;
        }
        else
        {
            LogError("Invalid non-finite cb6 projection constants in GPU camera CB mode");
            return out;
        }
        out.camera = {};
    }

    if (config.depthConvention == DepthConventionMode::Auto)
        out.effectiveDepthInverted = targetNativeInverted;
    else if (config.depthConvention == DepthConventionMode::Standard)
        out.effectiveDepthInverted = false;
    else
        out.effectiveDepthInverted = true;

    out.sourceDepthInverted = sourceInverted;
    out.invertOutputDepth = (out.effectiveDepthInverted != out.sourceDepthInverted);
    out.projP22 = projP22;
    out.projP23 = projP23;
    out.projP32 = projP32;
    out.valid = true;

    effectiveDepthInverted_ = out.effectiveDepthInverted;
    return out;
}

bool MotionDepthPass::Process(
    const CapturedTaaFrame& frame,
    const ModConfig& config,
    DebugViewMode debugMode,
    bool probeMotionAlpha,
    CameraMatrices* outCamera,
    ID3D11UnorderedAccessView* externalMotionUav,
    ID3D11UnorderedAccessView* externalDepthUav,
    const ResolvedDepthProjection* preResolved)
{
    if (!frame.context || !frame.packedMotion || !frame.linearDepth ||
        frame.mvWidth == 0 || frame.mvHeight == 0 ||
        frame.mvWidth != frame.depthWidth || frame.mvHeight != frame.depthHeight)
    {
        LogError("Invalid CapturedTaaFrame geometry or null MV/Depth resource");
        return false;
    }

    const ResolvedDepthProjection resolved =
        (preResolved && preResolved->valid)
            ? *preResolved
            : ResolveDepthPolarity(frame, config);
    if (!resolved.valid)
        return false;

    if (outCamera)
        *outCamera = resolved.camera;
    effectiveDepthInverted_ = resolved.effectiveDepthInverted;

    ID3D11DeviceContext* ctx = frame.context;
    if (!device_)
    {
        ComPtr<ID3D11Device> frameDevice;
        ctx->GetDevice(&frameDevice);
        if (!frameDevice || !EnsureInitialized(frameDevice.Get()))
            return false;
    }

    const uint32_t outW = frame.outputWidth ? frame.outputWidth : frame.mvWidth;
    const uint32_t outH = frame.outputHeight ? frame.outputHeight : frame.mvHeight;
    const bool useExternalTargets =
        (externalMotionUav != nullptr && externalDepthUav != nullptr && debugMode == DebugViewMode::Off);
    if (!useExternalTargets)
    {
        if (!EnsureResources(frame.mvWidth, frame.mvHeight, outW, outH))
            return false;
    }
    else
    {
        mvWidth_ = frame.mvWidth;
        mvHeight_ = frame.mvHeight;
    }

    if (probeMotionAlpha)
        LogMotionAlphaStats(ctx, frame.packedMotion, frame.mvWidth, frame.mvHeight, frame.sequence);

    // Prefer already-bound SRVs from the game's TAA pass to avoid per-frame CreateShaderResourceView.
    ComPtr<ID3D11ShaderResourceView> ownedPackedMotionSrv;
    ComPtr<ID3D11ShaderResourceView> ownedLinearDepthSrv;
    ID3D11ShaderResourceView* packedMotionSrv = frame.packedMotionSrv;
    ID3D11ShaderResourceView* linearDepthSrv = frame.linearDepthSrv;
    if (!packedMotionSrv)
    {
        if (!CreateTextureSrv(frame.packedMotion, frame.motionViewFormat, &ownedPackedMotionSrv))
            return false;
        packedMotionSrv = ownedPackedMotionSrv.Get();
    }
    if (!linearDepthSrv)
    {
        if (!CreateTextureSrv(frame.linearDepth, frame.depthViewFormat, &ownedLinearDepthSrv))
            return false;
        linearDepthSrv = ownedLinearDepthSrv.Get();
    }

    const bool useGpuCb2 = (!frame.hasCpuCameraMatrices && frame.gpuCb2 != nullptr);
    const bool useGpuCb4 = (!frame.hasCpuPrevWvp && frame.gpuCb4 != nullptr);
    const uint32_t gpuCbMask = (useGpuCb2 ? 1u : 0u) | (useGpuCb4 ? 2u : 0u);
    const float farThreshold = ComputeFarThreshold(frame.maxViewDepthParams);

    MotionDepthConstants mdCb{};
    mdCb.fullResSize[0] = static_cast<float>(mvWidth_);
    mdCb.fullResSize[1] = static_cast<float>(mvHeight_);
    mdCb.fullResSizeInv[0] = 1.0f / static_cast<float>(mvWidth_);
    mdCb.fullResSizeInv[1] = 1.0f / static_cast<float>(mvHeight_);
    mdCb.zFrontBackValueY = frame.zFrontBackValueY;
    mdCb.dilationMode = static_cast<uint32_t>(config.motionDilationMode);
    mdCb.invertOutputDepth = resolved.invertOutputDepth ? 1u : 0u;
    mdCb.defaultFarDeviceDepth = resolved.sourceDepthInverted ? 0.0f : 1.0f;
    mdCb.farThreshold = farThreshold;
    if (!useGpuCb2)
    {
        std::copy_n(frame.clipXYZToViewPos, 16, mdCb.clipXYZToViewPos);
        std::copy_n(frame.viewToWorld, 16, mdCb.viewToWorld);
    }
    if (!useGpuCb4)
    {
        std::copy_n(frame.worldViewProjPrevFrame, 16, mdCb.worldViewProjPrevFrame);
    }
    mdCb.projection22 = resolved.projP22;
    mdCb.projection23 = resolved.projP23;
    mdCb.projection32 = resolved.projP32;
    mdCb.useGpuCameraCbs = gpuCbMask;
    ctx->UpdateSubresource(motionDepthCB_.Get(), 0, nullptr, &mdCb, 0, 0);

    const bool runDebugViz = (debugMode != DebugViewMode::Off && frame.gameOutput != nullptr);
    ComPtr<ID3D11ShaderResourceView> ownedColorSrv;
    ID3D11ShaderResourceView* colorSrv = nullptr;
    if (runDebugViz)
    {
        if (!EnsureOutputScratch(outW, outH, frame.outputFormat))
            return false;

        colorSrv = frame.colorSrv;
        if (!colorSrv)
        {
            if (frame.color && CreateTextureSrv(frame.color, frame.colorViewFormat, &ownedColorSrv))
                colorSrv = ownedColorSrv.Get();
            else
                colorSrv = packedMotionSrv;
        }

        DebugVizConstants vizCb{};
        vizCb.outputSize[0] = outWidth_;
        vizCb.outputSize[1] = outHeight_;
        vizCb.inputSize[0] = mvWidth_;
        vizCb.inputSize[1] = mvHeight_;
        vizCb.mode = static_cast<uint32_t>(debugMode);
        vizCb.mvScalePixels = config.debugMvScalePixels;
        vizCb.farThreshold = farThreshold;
        vizCb.depthIsInverted = effectiveDepthInverted_ ? 1u : 0u;
        ctx->UpdateSubresource(debugVizCB_.Get(), 0, nullptr, &vizCb, 0, 0);
    }

    const UINT cbCount = (gpuCbMask != 0u) ? 3u : 1u;
    const UINT srvCount = runDebugViz ? 5u : 2u;
    {
        ComputeBindingsGuard csGuard(ctx, srvCount, 2u, cbCount);

        ID3D11ShaderResourceView* mdSrvs[] = {packedMotionSrv, linearDepthSrv};
        ID3D11UnorderedAccessView* mdUavs[] = {
            useExternalTargets ? externalMotionUav : decodedMotionUav_.Get(),
            useExternalTargets ? externalDepthUav : deviceDepthUav_.Get(),
        };
        ID3D11Buffer* mdCbs[3] = {
            motionDepthCB_.Get(),
            useGpuCb2 ? frame.gpuCb2 : nullptr,
            useGpuCb4 ? frame.gpuCb4 : nullptr,
        };
        const bool useRawFastPath = (config.motionDilationMode == MotionDilationMode::RawCenter);
        ctx->CSSetShader(
            useRawFastPath ? motionDepthRawCS_.Get() : motionDepthCS_.Get(), nullptr, 0);
        ctx->CSSetShaderResources(0, 2, mdSrvs);
        ctx->CSSetUnorderedAccessViews(0, 2, mdUavs, nullptr);
        ctx->CSSetConstantBuffers(0, cbCount, mdCbs);
        if (useRawFastPath)
            ctx->Dispatch((mvWidth_ + 15) / 16, (mvHeight_ + 7) / 8, 1);
        else
            ctx->Dispatch((mvWidth_ + 7) / 8, (mvHeight_ + 7) / 8, 1);

        if (runDebugViz)
        {
            // Unbind decodedMotion/deviceDepth UAVs before binding their SRVs in debugVizCS_.
            ID3D11UnorderedAccessView* nullUavs[2] = {nullptr, nullptr};
            ctx->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);

            ID3D11ShaderResourceView* vizSrvs[] = {
                colorSrv,
                decodedMotionSrv_.Get(),
                deviceDepthSrv_.Get(),
                linearDepthSrv,
                packedMotionSrv,
            };
            ID3D11UnorderedAccessView* vizUavs[] = {debugOutputUav_.Get()};
            ID3D11Buffer* vizCbs[] = {debugVizCB_.Get()};
            ctx->CSSetShader(debugVizCS_.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, static_cast<UINT>(std::size(vizSrvs)), vizSrvs);
            ctx->CSSetUnorderedAccessViews(0, 1, vizUavs, nullptr);
            ctx->CSSetConstantBuffers(0, 1, vizCbs);
            ctx->Dispatch((outWidth_ + 7) / 8, (outHeight_ + 7) / 8, 1);
        }
    }

    if (runDebugViz)
        ctx->CopyResource(frame.gameOutput, debugOutput_.Get());

    return true;
}

bool MotionDepthPass::ApplySharpen(
    ID3D11DeviceContext* context,
    ID3D11ShaderResourceView* inputSrv,
    ID3D11Resource* gameOutput,
    uint32_t outWidth,
    uint32_t outHeight,
    DXGI_FORMAT outputFormat,
    float sharpness,
    ID3D11UnorderedAccessView* externalOutUav)
{
    if (!context || !inputSrv || (!externalOutUav && !gameOutput) || !outWidth || !outHeight || sharpness <= 0.0f)
        return false;

    if (!device_)
    {
        ComPtr<ID3D11Device> frameDevice;
        context->GetDevice(&frameDevice);
        if (!frameDevice || !EnsureInitialized(frameDevice.Get()))
            return false;
    }
    if (!externalOutUav && !EnsureOutputScratch(outWidth, outHeight, outputFormat))
        return false;

    const float clampedSharpness = std::clamp(sharpness, 0.0f, 1.0f);
    if (lastSharpenW_ != outWidth || lastSharpenH_ != outHeight || lastSharpenValue_ != clampedSharpness)
    {
        SharpenConstants cb{};
        cb.outputSize[0] = outWidth;
        cb.outputSize[1] = outHeight;
        cb.sharpness = clampedSharpness;
        context->UpdateSubresource(sharpenCB_.Get(), 0, nullptr, &cb, 0, 0);
        lastSharpenW_ = outWidth;
        lastSharpenH_ = outHeight;
        lastSharpenValue_ = clampedSharpness;
    }

    {
        ComputeBindingsGuard csGuard(context, 1u, 1u, 1u);
        ID3D11ShaderResourceView* srvs[] = {inputSrv};
        ID3D11UnorderedAccessView* uavs[] = {externalOutUav ? externalOutUav : debugOutputUav_.Get()};
        ID3D11Buffer* cbs[] = {sharpenCB_.Get()};
        context->CSSetShader(rcasSharpenCS_.Get(), nullptr, 0);
        context->CSSetShaderResources(0, 1, srvs);
        context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
        context->CSSetConstantBuffers(0, 1, cbs);
        context->Dispatch((outWidth + 15u) / 16u, (outHeight + 7u) / 8u, 1u);
    }

    if (!externalOutUav)
        context->CopyResource(gameOutput, debugOutput_.Get());
    return true;
}

bool PostTaaOverlayCompositor::EnsurePipelineLocked(ID3D11Device* device)
{
    if (!device)
        return false;
    if (device_ && device_.Get() != device)
    {
        premulBlendState_.Reset();
        outlineSrv_.Reset();
        outlineRtv_.Reset();
        outlineTex_.Reset();
        outlineWidth_ = 0;
        outlineHeight_ = 0;
        compositeUav_.Reset();
        compositeSrv_.Reset();
        compositeTex_.Reset();
        outputWidth_ = 0;
        outputHeight_ = 0;
        outputFormat_ = DXGI_FORMAT_UNKNOWN;
        linearClampSampler_.Reset();
        compositeCS_.Reset();
        device_.Reset();
    }

    if (device_ && compositeCS_ && linearClampSampler_)
        return true;

    device_ = device;
    if (!compositeCS_)
    {
        const HRESULT hr = device_->CreateComputeShader(
            g_PostTaaCompositeCS, sizeof(g_PostTaaCompositeCS), nullptr, &compositeCS_);
        if (FAILED(hr) || !compositeCS_)
        {
            LogWarn("CreateComputeShader(post_taa_composite) failed hr=" + FormatHResult(hr));
            return false;
        }
    }
    if (!linearClampSampler_)
    {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MinLOD = 0.0f;
        sd.MaxLOD = 0.0f;
        const HRESULT hr = device_->CreateSamplerState(&sd, &linearClampSampler_);
        if (FAILED(hr) || !linearClampSampler_)
        {
            LogWarn("CreateSamplerState(post_taa_composite) failed hr=" + FormatHResult(hr));
            return false;
        }
    }
    return true;
}

bool PostTaaOverlayCompositor::EnsureOutputLocked(
    ID3D11Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format)
{
    if (!device || width == 0 || height == 0)
        return false;
    const DXGI_FORMAT targetFmt = ChooseDebugOutputFormat(format);
    if (compositeTex_ && compositeSrv_ && compositeUav_ &&
        outputWidth_ == width && outputHeight_ == height && outputFormat_ == targetFmt)
    {
        return true;
    }

    compositeUav_.Reset();
    compositeSrv_.Reset();
    compositeTex_.Reset();
    outputWidth_ = 0;
    outputHeight_ = 0;
    outputFormat_ = DXGI_FORMAT_UNKNOWN;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = targetFmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    if (FAILED(device->CreateTexture2D(&td, nullptr, &compositeTex_)) || !compositeTex_)
        return false;
    if (FAILED(device->CreateShaderResourceView(compositeTex_.Get(), nullptr, &compositeSrv_)) || !compositeSrv_)
    {
        compositeTex_.Reset();
        return false;
    }
    if (FAILED(device->CreateUnorderedAccessView(compositeTex_.Get(), nullptr, &compositeUav_)) || !compositeUav_)
    {
        compositeSrv_.Reset();
        compositeTex_.Reset();
        return false;
    }

    outputWidth_ = width;
    outputHeight_ = height;
    outputFormat_ = targetFmt;
    return true;
}

bool PostTaaOverlayCompositor::EnsureOutlineRedirectLocked(
    ID3D11Device* device, uint32_t width, uint32_t height)
{
    if (!device || width == 0 || height == 0)
        return false;
    if (device_ && device_.Get() != device)
    {
        premulBlendState_.Reset();
        outlineSrv_.Reset();
        outlineRtv_.Reset();
        outlineTex_.Reset();
        outlineWidth_ = 0;
        outlineHeight_ = 0;
        compositeUav_.Reset();
        compositeSrv_.Reset();
        compositeTex_.Reset();
        outputWidth_ = 0;
        outputHeight_ = 0;
        outputFormat_ = DXGI_FORMAT_UNKNOWN;
        linearClampSampler_.Reset();
        compositeCS_.Reset();
        device_.Reset();
    }
    if (!device_)
        device_ = device;

    if (!premulBlendState_)
    {
        D3D11_BLEND_DESC bd{};
        bd.AlphaToCoverageEnable = FALSE;
        bd.IndependentBlendEnable = FALSE;
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        const HRESULT hr = device_->CreateBlendState(&bd, &premulBlendState_);
        if (FAILED(hr) || !premulBlendState_)
        {
            LogWarn("CreateBlendState(outline_premul) failed hr=" + FormatHResult(hr));
            return false;
        }
    }

    if (outlineTex_ && outlineRtv_ && outlineSrv_ &&
        outlineWidth_ == width && outlineHeight_ == height)
    {
        return true;
    }

    outlineSrv_.Reset();
    outlineRtv_.Reset();
    outlineTex_.Reset();
    outlineWidth_ = 0;
    outlineHeight_ = 0;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &outlineTex_)) || !outlineTex_)
        return false;
    if (FAILED(device_->CreateRenderTargetView(outlineTex_.Get(), nullptr, &outlineRtv_)) || !outlineRtv_)
    {
        outlineTex_.Reset();
        return false;
    }
    if (FAILED(device_->CreateShaderResourceView(outlineTex_.Get(), nullptr, &outlineSrv_)) || !outlineSrv_)
    {
        outlineRtv_.Reset();
        outlineTex_.Reset();
        return false;
    }

    outlineWidth_ = width;
    outlineHeight_ = height;
    return true;
}

bool PostTaaOverlayCompositor::AcquireOutlineRedirectTarget(
    ID3D11Device* device,
    uint32_t width,
    uint32_t height,
    ComPtr<ID3D11Texture2D>& outTex,
    ComPtr<ID3D11RenderTargetView>& outRtv,
    ComPtr<ID3D11ShaderResourceView>& outSrv,
    ComPtr<ID3D11BlendState>& outPremulBlend)
{
    outTex.Reset();
    outRtv.Reset();
    outSrv.Reset();
    outPremulBlend.Reset();
    if (!device || width == 0 || height == 0)
        return false;

    std::lock_guard<std::mutex> lock(mutex_);
    if (!EnsureOutlineRedirectLocked(device, width, height))
        return false;
    outTex = outlineTex_;
    outRtv = outlineRtv_;
    outSrv = outlineSrv_;
    outPremulBlend = premulBlendState_;
    return true;
}

bool PostTaaOverlayCompositor::Composite(
    ID3D11DeviceContext* context,
    ID3D11ShaderResourceView* xessSrv,
    ID3D11ShaderResourceView* overlaySrv,
    uint32_t outWidth,
    uint32_t outHeight,
    ComPtr<ID3D11ShaderResourceView>& outCompositeSrv,
    ComPtr<ID3D11Texture2D>& outCompositeTex)
{
    outCompositeSrv.Reset();
    outCompositeTex.Reset();
    if (!context || !xessSrv || !overlaySrv || outWidth == 0 || outHeight == 0)
        return false;

    ComPtr<ID3D11Device> dev;
    context->GetDevice(&dev);
    if (!dev)
        return false;

    DXGI_FORMAT xessFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        xessSrv->GetDesc(&srvDesc);
        if (srvDesc.Format != DXGI_FORMAT_UNKNOWN)
            xessFmt = srvDesc.Format;
    }

    ComPtr<ID3D11ComputeShader> cs;
    ComPtr<ID3D11SamplerState> samp;
    ComPtr<ID3D11UnorderedAccessView> uav;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11Texture2D> tex;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!EnsurePipelineLocked(dev.Get()) ||
            !EnsureOutputLocked(dev.Get(), outWidth, outHeight, xessFmt))
        {
            return false;
        }
        cs = compositeCS_;
        samp = linearClampSampler_;
        uav = compositeUav_;
        srv = compositeSrv_;
        tex = compositeTex_;
    }

    // Save only the Compute Shader slots we modify (works on BOTH deferred and immediate contexts,
    // unlike SwapDeviceContextState which is immediate-context-only).
    ID3D11ComputeShader* prevCs = nullptr;
    ID3D11ClassInstance* prevCi[8]{};
    UINT prevCiCount = static_cast<UINT>(std::size(prevCi));
    context->CSGetShader(&prevCs, prevCi, &prevCiCount);
    ID3D11ShaderResourceView* prevSrvs[2]{};
    context->CSGetShaderResources(0, 2, prevSrvs);
    ID3D11SamplerState* prevSamps[1]{};
    context->CSGetSamplers(0, 1, prevSamps);
    ID3D11UnorderedAccessView* prevUavs[1]{};
    context->CSGetUnorderedAccessViews(0, 1, prevUavs);

    ID3D11ShaderResourceView* bindSrvs[2] = {xessSrv, overlaySrv};
    ID3D11SamplerState* bindSamps[1] = {samp.Get()};
    ID3D11UnorderedAccessView* bindUavs[1] = {uav.Get()};
    context->CSSetShader(cs.Get(), nullptr, 0);
    context->CSSetShaderResources(0, 2, bindSrvs);
    context->CSSetSamplers(0, 1, bindSamps);
    context->CSSetUnorderedAccessViews(0, 1, bindUavs, nullptr);
    context->Dispatch((outWidth + 15u) / 16u, (outHeight + 7u) / 8u, 1u);

    // Unbind UAV explicitly before restoring (guarantees zero SRV/UAV hazard when PS binds outCompositeSrv).
    ID3D11UnorderedAccessView* nullUav[1] = {nullptr};
    context->CSSetUnorderedAccessViews(0, 1, nullUav, nullptr);

    // Restore previous CS bindings.
    context->CSSetShader(prevCs, prevCi, prevCiCount);
    context->CSSetShaderResources(0, 2, prevSrvs);
    context->CSSetSamplers(0, 1, prevSamps);
    if (prevUavs[0])
        context->CSSetUnorderedAccessViews(0, 1, prevUavs, nullptr);

    if (prevCs) prevCs->Release();
    for (UINT i = 0; i < prevCiCount; ++i)
        if (prevCi[i]) prevCi[i]->Release();
    for (auto* p : prevSrvs)
        if (p) p->Release();
    for (auto* p : prevSamps)
        if (p) p->Release();
    for (auto* p : prevUavs)
        if (p) p->Release();

    outCompositeSrv = std::move(srv);
    outCompositeTex = std::move(tex);
    return true;
}

void PostTaaOverlayCompositor::OnBeforeResizeBuffers()
{
    std::lock_guard<std::mutex> lock(mutex_);
    outlineSrv_.Reset();
    outlineRtv_.Reset();
    outlineTex_.Reset();
    outlineWidth_ = 0;
    outlineHeight_ = 0;
    compositeUav_.Reset();
    compositeSrv_.Reset();
    compositeTex_.Reset();
    outputWidth_ = 0;
    outputHeight_ = 0;
    outputFormat_ = DXGI_FORMAT_UNKNOWN;
}

void PostTaaOverlayCompositor::Reset()
{
    std::lock_guard<std::mutex> lock(mutex_);
    outlineSrv_.Reset();
    outlineRtv_.Reset();
    outlineTex_.Reset();
    outlineWidth_ = 0;
    outlineHeight_ = 0;
    premulBlendState_.Reset();
    compositeUav_.Reset();
    compositeSrv_.Reset();
    compositeTex_.Reset();
    outputWidth_ = 0;
    outputHeight_ = 0;
    outputFormat_ = DXGI_FORMAT_UNKNOWN;
    linearClampSampler_.Reset();
    compositeCS_.Reset();
    device_.Reset();
}
} // namespace aco
