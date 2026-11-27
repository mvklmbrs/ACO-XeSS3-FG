#pragma once

#include <d3d11.h>
#include <dxgi.h>

#include <cstdint>

namespace aco
{
enum class DebugViewMode : uint32_t
{
    Off = 0,
    MotionVectors = 1,
    DeviceDepth = 2,
    LinearDepth = 3,
    PackedAlphaAndFarMask = 4,
    QuadSplit = 5,
    Count = 6,
};

inline const char* DebugViewModeName(DebugViewMode mode)
{
    switch (mode)
    {
    case DebugViewMode::Off: return "off";
    case DebugViewMode::MotionVectors: return "motion-vectors";
    case DebugViewMode::DeviceDepth: return "device-depth";
    case DebugViewMode::LinearDepth: return "linear-depth";
    case DebugViewMode::PackedAlphaAndFarMask: return "packed-alpha-and-far-mask";
    case DebugViewMode::QuadSplit: return "quad-split";
    default: return "unknown";
    }
}

struct CapturedTaaFrame
{
    uint64_t sequence{};
    ID3D11DeviceContext* context{};

    ID3D11Resource* color{};
    ID3D11Resource* packedMotion{};
    ID3D11Resource* linearDepth{};
    ID3D11Resource* responsiveMask{};
    ID3D11Resource* gameOutput{};

    // Optional pre-bound SRVs from the game's TAA draw (avoids per-frame CreateShaderResourceView).
    ID3D11ShaderResourceView* colorSrv{};
    ID3D11ShaderResourceView* packedMotionSrv{};
    ID3D11ShaderResourceView* linearDepthSrv{};

    // Optional GPU-side copies of game cb2 (PassParams) and cb4 (InstanceParams).
    // hasCpuCameraMatrices controls cb2 (viewToWorld / clipXYZToViewPos / zFrontBackValueY).
    // hasCpuPrevWvp controls cb4 (worldViewProjPrevFrame); cb4 stays GPU-copied after startup probes.
    bool hasCpuCameraMatrices{true};
    bool hasCpuPrevWvp{true};
    ID3D11Buffer* gpuCb2{};
    ID3D11Buffer* gpuCb4{};

    uint32_t colorWidth{};
    uint32_t colorHeight{};
    DXGI_FORMAT colorFormat{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT colorViewFormat{DXGI_FORMAT_UNKNOWN};

    uint32_t mvWidth{};
    uint32_t mvHeight{};
    DXGI_FORMAT motionFormat{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT motionViewFormat{DXGI_FORMAT_UNKNOWN};

    uint32_t depthWidth{};
    uint32_t depthHeight{};
    DXGI_FORMAT depthFormat{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT depthViewFormat{DXGI_FORMAT_UNKNOWN};

    uint32_t responsiveWidth{};
    uint32_t responsiveHeight{};
    DXGI_FORMAT responsiveFormat{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT responsiveViewFormat{DXGI_FORMAT_UNKNOWN};

    uint32_t outputWidth{};
    uint32_t outputHeight{};
    DXGI_FORMAT outputFormat{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT outputViewFormat{DXGI_FORMAT_UNKNOWN};

    float fullWidth{};
    float fullHeight{};
    float lowWidth{};
    float lowHeight{};
    float jitterX{};
    float jitterY{};
    float projection22{};
    float projection23{};
    float projection32{};
    float zFrontBackValueY{};
    float maxViewDepthParams[4]{};
    float clipXYZToViewPos[16]{};
    float viewToWorld[16]{};
    float worldViewProjPrevFrame[16]{};
};
} // namespace aco
