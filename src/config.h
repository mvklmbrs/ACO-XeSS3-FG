#pragma once

#include <Windows.h>

#include <cstdint>
#include <string>

#include "logger.h"

namespace aco
{
enum class DepthConventionMode : uint32_t
{
    Auto = 0,
    Standard = 1,
    Inverted = 2,
};

enum class MotionDilationMode : uint32_t
{
    RawCenter = 0,
    Nearest3x3 = 1,
    OdysseyTaa = 2,
};

enum class XeSSQualityMode : uint32_t
{
    Auto = 0,
    NativeAA = 1,
    UltraQualityPlus = 2,
    UltraQuality = 3,
    Quality = 4,
    Balanced = 5,
    Performance = 6,
    UltraPerformance = 7,
};

enum class XeSSBackendMode : uint32_t
{
    Auto = 0,
    D3D11 = 1,
    D3D12 = 2,
};

enum class XeSSSdkLogLevel : uint32_t
{
    Warning = 0,
    Info = 1,
    Debug = 2,
};

enum class CpuAffinityMode : uint32_t
{
    Off = 0,
    RenderPCores = 1,
    ProcessPCores = 2,
};

enum class ProcessPriorityMode : uint32_t
{
    Normal = 0,
    AboveNormal = 1,
    High = 2,
};

enum class XeSSFGUiMode : uint32_t
{
    Auto = 0,
    UiTexture = 1,
    None = 2,
    BackBufferHudlessUiTexture = 3,
};

enum class XeSSFGDebugFeature : uint32_t
{
    None = 0,
    ShowOnlyInterp = 1,
    TagInterp = 2,
};

enum class XeSSFGResourceValidity : uint32_t
{
    UntilNextPresent = 0,
    OnlyNow = 1,
};

struct GameIniPatchResult
{
    bool attempted{false};
    bool fileFound{false};
    bool keyFound{false};
    bool modified{false};
    bool alreadyMatched{false};
    std::wstring resolvedPath;
    std::string oldValue;
    std::string newValue;
};

struct ModConfig
{
    bool enable{true};
    LogLevel logLevel{LogLevel::Off};
    uint32_t logTaaProbeFrames{3};
    uint32_t logJitterFrames{16};
    bool enableDxbcReflection{false};
    bool dumpUiCompShaders{false};
    bool enableMotionAlphaProbe{false};

    uint32_t hotkeyToggleXeSSSR{VK_F6};
    uint32_t hotkeyCycleDebugView{0}; // 0 = disabled, 118 = VK_F7 for diagnostics
    uint32_t hotkeyToggleXeSSFG{VK_F8};
    uint32_t hotkeyToggleXeLL{VK_F11};

    MotionDilationMode motionDilationMode{MotionDilationMode::RawCenter};
    DepthConventionMode depthConvention{DepthConventionMode::Auto};
    float debugMvScalePixels{16.0f};

    // Stage 2: Intel XeSS-SR (native D3D11 or D3D11->D3D12 bridge)
    bool xessSrEnabledByDefault{true};
    bool xessSrEnableTrueUpscale{true};
    XeSSBackendMode xessSrBackend{XeSSBackendMode::Auto};
    XeSSQualityMode xessSrQuality{XeSSQualityMode::Auto};
    bool xessSrUseResponsiveMask{true};
    float xessSrMaxResponsiveMaskValue{0.8f}; // [0.0..1.0] -> xessSetMaxResponsiveMaskValue
    bool xessSrSkipGameTaa{true};
    bool xessSrPreservePostTaaOverlays{true}; // Redirect OutlineParams PS + premultiplied Over composite (True Upscale & NativeAA)
    bool xessSrCpuTrackCameraCb2{false};
    XeSSSdkLogLevel xessSrSdkLogLevel{XeSSSdkLogLevel::Warning};
    bool xessSrD3D12ComputeQueue{false};
    float xessSrSharpness{0.0f};
    bool xessSrMipBiasAuto{true};
    float xessSrMipBias{-0.375197f}; // Auto = log2(GamePixelDensity) (~ -0.3752 for 0.771, 0.0 for 1.00)
    float xessSrGamePixelDensity{0.771f}; // 0 = untouched; [0.50..1.00], 0.771 => 1480x832 (>= 1477x831 UQ+ min)
    float xessSrJitterScaleX{1.0f};
    float xessSrJitterScaleY{1.0f};

    // Built-in lightweight OSD overlay ([Overlay])
    bool overlayShowOsd{true};
    uint32_t hotkeyToggleOsd{VK_F10};
    uint32_t overlayScale{2};

    // Proven DX11 responsiveness tweaks ([Tweaks])
    uint32_t tweakMaxFrameLatency{1}; // 0 = untouched, 1..3
    bool tweakForceFlipModel{true};

    // Windows 11 scheduler & hybrid P/E-core CPU tweaks ([CpuTweaks])
    bool cpuTweaksEnable{true};
    CpuAffinityMode cpuAffinityMode{CpuAffinityMode::RenderPCores};
    bool cpuDisablePowerThrottling{true};
    uint32_t cpuTimerResolutionUs{500}; // 0 = untouched; 500..1000 us
    ProcessPriorityMode cpuProcessPriority{ProcessPriorityMode::AboveNormal};
    bool cpuEnableMmcss{true};
    uint32_t cpuMinWorkingSetMb{8192}; // 0 = off; soft min working set hint when RAM >= 32 GB

    // Stage 3: D3D12 Proxy SwapChain ([ProxySwapChain])
    bool proxySwapChainEnable{true};
    uint32_t proxySwapChainBufferCount{3};
    uint32_t proxyReserveVramMb{6144}; // 0 = off; DXGI local VRAM reservation (capped at 70% AvailableForReservation)

    // Stage 3: Intel XeLL ([XeLL])
    bool xellEnable{true};
    bool xellBoost{true};
    uint32_t xellFpsLimit{0}; // 0 = unlimited; >0 => minimumIntervalUs = 1000000 / FpsLimit

    // Stage 4: Intel XeSS-FG / Multi-Frame Generation ([XeSSFG])
    bool xessFgEnabled{true};
    uint32_t xessFgMultiplier{2};           // 2 | 3 | 4 (2X = 1 gen, 3X = 2 gen, 4X = 3 gen)
    uint32_t xessFgTargetOutputFps{0};      // 0 = unlimited; >0 = XeLL output FPS cap (set 5-10% below avg FPS, e.g. 90, if GPU at 99% causes frametime sawtooth)
    XeSSFGUiMode xessFgUiMode{XeSSFGUiMode::Auto};
    bool xessFgPassHudlessColor{true};      // 1 = tag HUD-less color for XeSS-FG
    bool xessFgAutoGammaBypassHudless{false}; // 0 = keep HUD-less at game gamma (0.7353 in AC Odyssey); 1 = bypass if |gamma-1|>0.01
    bool xessFgUiComposition{true};         // 1 = UI Composition enabled (crisp gamma-matched HUD without halos); 0 = UI Interpolation
    XeSSFGResourceValidity xessFgResourceValidity{XeSSFGResourceValidity::UntilNextPresent}; // until_next_present | only_now
    float xessFgSceneChangeThreshold{0.7f}; // [0.0..1.0] -> xefgSwapChainSetSceneChangeThreshold (SDK default 0.7)
    XeSSFGDebugFeature xessFgDebugFeature{XeSSFGDebugFeature::None};
    uint32_t xessFgAutoPauseMenuDrawThreshold{230}; // 0 = off; pause FG & lift XeLL cap when DrawInstancedIndirect/frame < threshold
};

ModConfig LoadModConfig(const std::wstring& iniPath);
float ResolveAutoMipBias(float gamePixelDensity);
// Loader-lock-safe Win32 I/O helpers (no COM/Shell/GetPrivateProfile APIs).
bool ReadModIniEarlyPixelDensitySafe(const std::wstring& modIniPath, bool& outModEnabled, float& outDensity);
GameIniPatchResult PatchGameIniPixelDensityFile(const std::wstring& gameIniPath, float targetDensity);
GameIniPatchResult ApplyGamePixelDensityPatch(float targetDensity);
void LogGamePixelDensityPatchResult(const GameIniPatchResult& result, float requestedDensity);

const char* DepthConventionName(DepthConventionMode mode);
const char* MotionDilationName(MotionDilationMode mode);
const char* XeSSQualityModeName(XeSSQualityMode mode);
const char* XeSSBackendModeName(XeSSBackendMode mode);
const char* XeSSSdkLogLevelName(XeSSSdkLogLevel level);
const char* CpuAffinityModeName(CpuAffinityMode mode);
const char* ProcessPriorityModeName(ProcessPriorityMode mode);
const char* XeSSFGUiModeName(XeSSFGUiMode mode);
const char* XeSSFGDebugFeatureName(XeSSFGDebugFeature feature);
const char* XeSSFGResourceValidityName(XeSSFGResourceValidity mode);
} // namespace aco
