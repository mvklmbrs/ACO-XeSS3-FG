#pragma once

#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <cstdint>
#include <memory>
#include <string>

#include "config.h"

namespace aco
{
class MotionDepthPass;

struct XeSSFrameInput
{
    ID3D11DeviceContext* context{};
    ID3D11Resource* colorTexture{};
    ID3D11Texture2D* decodedMotionTexture{};
    ID3D11Texture2D* deviceDepthTexture{};
    ID3D11Resource* responsiveMaskTexture{}; // Optional (t88)
    ID3D11Resource* gameOutputTexture{};

    uint32_t inputWidth{};
    uint32_t inputHeight{};
    uint32_t outputWidth{};
    uint32_t outputHeight{};
    DXGI_FORMAT colorFormat{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT outputFormat{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT responsiveFormat{DXGI_FORMAT_UNKNOWN};

    float jitterX{};
    float jitterY{};
    bool depthInverted{true};
    bool resetHistory{};
    bool motionDepthWrittenDirectly{}; // true when MotionDepthPass wrote directly into bridge UAVs
    bool skipCopyToGameOutput{};       // true in True Upscale mode (output read directly via OutputShaderResourceView)
    bool allowWaitOnBusySlot{}; // false in live game (zero CPU stall), true in tight-loop tests

    MotionDepthPass* sharpenPass{}; // Optional, used only when config.xessSrSharpness > 0
};

struct XeSSPerfBreakdown
{
    int64_t waitTicks{};
    int64_t copyTicks{};
    int64_t recordTicks{};
    int64_t sig11Ticks{};
    int64_t d12Ticks{};
    int64_t wait11Ticks{};
    uint64_t busyDrops{};
};

struct XeSSBridgeOsdStatus
{
    bool failureLatched{};
    const char* activeQualityName{"NativeAA"};
    const char* activeBackendShortTag{"DX12"};
};

struct XeSSBridgeStatus
{
    bool initialized{};
    bool failureLatched{};
    uint64_t executedFrames{};
    uint64_t lastSubmittedFence{};
    uint32_t inputWidth{};
    uint32_t inputHeight{};
    uint32_t outputWidth{};
    uint32_t outputHeight{};
    int32_t activeQualitySetting{};
    uint32_t activeInitFlags{};
    float activeMaxResponsiveMaskValue{0.8f};
    const char* activeQualityName{"NativeAA"};
    const char* activeBackendName{"none"};
    const char* activeBackendShortTag{"DX12"};
    std::string statusText;
};

class XeSSSRBridge
{
public:
    XeSSSRBridge();
    ~XeSSSRBridge();
    XeSSSRBridge(const XeSSSRBridge&) = delete;
    XeSSSRBridge& operator=(const XeSSSRBridge&) = delete;

    void SetSearchDirectory(const std::wstring& dir);

    // Ensures D3D12/XeSS resources match the upcoming frame and returns D3D11 UAVs for
    // sharedMotion and sharedDepth so MotionDepthPass can write directly with zero CopyResource.
    bool PrepareDirectTargets(
        const XeSSFrameInput& input,
        const ModConfig& config,
        ID3D11UnorderedAccessView** outMotionUav,
        ID3D11UnorderedAccessView** outDepthUav);

    // Executes one frame through D3D11 -> D3D12 -> XeSS-SR -> D3D11.
    bool Execute(const XeSSFrameInput& input, const ModConfig& config);

    // Returns the full-res D3D11 SRV of the latest XeSS-SR output (either sharedOutput.srv11 directly
    // or sharpenedOutputSrv when RCAS sharpness > 0 in True Upscale mode).
    ID3D11ShaderResourceView* OutputShaderResourceView() const;

    // Returns the full-res D3D11 Texture2D backing the latest XeSS-SR output without COM GetResource/GetDesc.
    ID3D11Texture2D* OutputTexture(
        uint32_t* outWidth = nullptr,
        uint32_t* outHeight = nullptr,
        DXGI_FORMAT* outFormat = nullptr) const;

    // Queries xessGetOptimalInputResolution on the initialized XeSS context.
    bool QueryOptimalInputResolution(
        uint32_t outputWidth,
        uint32_t outputHeight,
        int32_t qualitySetting,
        uint32_t& outOptimalW,
        uint32_t& outOptimalH,
        uint32_t& outMinW,
        uint32_t& outMinH,
        uint32_t& outMaxW,
        uint32_t& outMaxH) const;

    XeSSPerfBreakdown ConsumePerfBreakdown();

    void RequestHistoryReset();
    void ClearFailureLatchForRetry();
    bool WaitForGpuIdle(uint32_t timeoutMs = 10000);
    void Shutdown(bool processDetaching);

    XeSSBridgeStatus Status() const;
    XeSSBridgeOsdStatus OsdStatus() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace aco
