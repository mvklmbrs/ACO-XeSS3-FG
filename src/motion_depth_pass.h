#pragma once

#include <d3d11.h>
#include <d3d11_1.h>
#include <wrl/client.h>

#include <cstdint>
#include <mutex>
#include <vector>

#include "camera_math.h"
#include "config.h"
#include "frame_types.h"

namespace aco
{
struct ResolvedDepthProjection
{
    bool valid{};
    bool sourceDepthInverted{true};
    bool effectiveDepthInverted{true};
    bool invertOutputDepth{};
    float projP22{};
    float projP23{-1.0f};
    float projP32{0.1f};
    CameraMatrices camera{};
};

class MotionDepthPass
{
public:
    MotionDepthPass() = default;
    ~MotionDepthPass() = default;
    MotionDepthPass(const MotionDepthPass&) = delete;
    MotionDepthPass& operator=(const MotionDepthPass&) = delete;

    // Resolves depth polarity and projection parameters for the upcoming frame.
    // Call before XeSSSRBridge::PrepareDirectTargets so XeSS uses the current frame's polarity.
    ResolvedDepthProjection ResolveDepthPolarity(
        const CapturedTaaFrame& frame,
        const ModConfig& config);

    bool Process(
        const CapturedTaaFrame& frame,
        const ModConfig& config,
        DebugViewMode debugMode,
        bool probeMotionAlpha,
        CameraMatrices* outCamera = nullptr,
        ID3D11UnorderedAccessView* externalMotionUav = nullptr,
        ID3D11UnorderedAccessView* externalDepthUav = nullptr,
        const ResolvedDepthProjection* preResolved = nullptr);

    // Optional post-XeSS RCAS sharpen pass.
    // When externalOutUav is provided, writes directly into externalOutUav with zero CopyResource.
    bool ApplySharpen(
        ID3D11DeviceContext* context,
        ID3D11ShaderResourceView* inputSrv,
        ID3D11Resource* gameOutput,
        uint32_t outWidth,
        uint32_t outHeight,
        DXGI_FORMAT outputFormat,
        float sharpness,
        ID3D11UnorderedAccessView* externalOutUav = nullptr);

    void Reset();

    ID3D11Texture2D* DecodedMotionTexture() const { return decodedMotion_.Get(); }
    ID3D11Texture2D* DeviceDepthTexture() const { return deviceDepth_.Get(); }
    ID3D11Texture2D* DebugOutputTexture() const { return debugOutput_.Get(); }
    bool EffectiveDepthInverted() const { return effectiveDepthInverted_; }
    bool HasValidNativeDepthPolarity() const { return hasValidNativeDepthPolarity_; }
    const CameraMatrices& LastCameraMatrices() const { return lastCamera_; }

private:
    bool EnsureInitialized(ID3D11Device* device);
    bool EnsureResources(uint32_t mvWidth, uint32_t mvHeight, uint32_t outWidth, uint32_t outHeight);
    bool EnsureOutputScratch(uint32_t outW, uint32_t outH, DXGI_FORMAT gameOutputFormat);
    void LogMotionAlphaStats(
        ID3D11DeviceContext* context, ID3D11Resource* packedMotion, uint32_t width, uint32_t height, uint64_t sequence);
    bool CreateTextureSrv(ID3D11Resource* resource, DXGI_FORMAT viewFormat, ID3D11ShaderResourceView** srvOut);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;

    Microsoft::WRL::ComPtr<ID3D11ComputeShader> motionDepthCS_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> motionDepthRawCS_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> debugVizCS_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> rcasSharpenCS_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> motionDepthCB_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> debugVizCB_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> sharpenCB_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> decodedMotion_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> decodedMotionUav_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> decodedMotionSrv_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> deviceDepth_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> deviceDepthUav_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> deviceDepthSrv_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> debugOutput_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> debugOutputUav_;
    DXGI_FORMAT debugOutputFormat_{DXGI_FORMAT_UNKNOWN};

    uint32_t mvWidth_{};
    uint32_t mvHeight_{};
    uint32_t outWidth_{};
    uint32_t outHeight_{};
    uint32_t lastSharpenW_{};
    uint32_t lastSharpenH_{};
    float lastSharpenValue_{-1.0f};
    bool effectiveDepthInverted_{true};
    bool hasValidNativeDepthPolarity_{false};
    bool lastValidNativeDepthInverted_{true};
    float lastValidProjP22_{0.0f};
    float lastValidProjP23_{-1.0f};
    float lastValidProjP32_{0.1f};
    uint32_t degenerateCameraHoldLogCount_{0};
    CameraMatrices lastCamera_{};
};

// Clean OutlineParams redirect & premultiplied-alpha post-TAA overlay compositor:
// 1. Provides a dedicated R8G8B8A8_UNORM redirect target + premultiplied Over BlendState
//    (SrcBlend=SRC_ALPHA, DestBlend=INV_SRC_ALPHA, SrcBlendAlpha=ONE, DestBlendAlpha=INV_SRC_ALPHA)
//    so OutlineParams draws inside cmdList_TAA render cleanly onto transparent black.
// 2. Synchronously composites the premultiplied overlay over XeSS-SR output (True Upscale & NativeAA)
//    on immediateContext inside ExecuteCapturedFrame using post_taa_composite.hlsl ([numthreads(16,8,1)]).
class PostTaaOverlayCompositor
{
public:
    PostTaaOverlayCompositor() = default;
    ~PostTaaOverlayCompositor() = default;
    PostTaaOverlayCompositor(const PostTaaOverlayCompositor&) = delete;
    PostTaaOverlayCompositor& operator=(const PostTaaOverlayCompositor&) = delete;

    bool AcquireOutlineRedirectTarget(
        ID3D11Device* device,
        uint32_t width,
        uint32_t height,
        Microsoft::WRL::ComPtr<ID3D11Texture2D>& outTex,
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView>& outRtv,
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& outSrv,
        Microsoft::WRL::ComPtr<ID3D11BlendState>& outPremulBlend);

    bool Composite(
        ID3D11DeviceContext* context,
        ID3D11ShaderResourceView* xessSrv,
        ID3D11ShaderResourceView* overlaySrv,
        uint32_t outWidth,
        uint32_t outHeight,
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& outCompositeSrv,
        Microsoft::WRL::ComPtr<ID3D11Texture2D>& outCompositeTex);

    void OnBeforeResizeBuffers();
    void Reset();

private:
    bool EnsurePipelineLocked(ID3D11Device* device);
    bool EnsureOutputLocked(ID3D11Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format);
    bool EnsureOutlineRedirectLocked(ID3D11Device* device, uint32_t width, uint32_t height);

    std::mutex mutex_;
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> compositeCS_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> linearClampSampler_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> premulBlendState_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> outlineTex_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> outlineRtv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> outlineSrv_;
    uint32_t outlineWidth_{0};
    uint32_t outlineHeight_{0};
    Microsoft::WRL::ComPtr<ID3D11Texture2D> compositeTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> compositeSrv_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> compositeUav_;
    uint32_t outputWidth_{0};
    uint32_t outputHeight_{0};
    DXGI_FORMAT outputFormat_{DXGI_FORMAT_UNKNOWN};
};
} // namespace aco
