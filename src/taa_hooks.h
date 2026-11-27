#pragma once

#include <Windows.h>

#include <cstdint>
#include <string>

#include "config.h"
#include "frame_types.h"

namespace aco
{
struct HookRuntimeStats
{
    uint64_t temporalShadersCreated{};
    uint64_t temporalPsBoundCount{};
    uint64_t temporalDrawSeenCount{};
    uint64_t captureSkippedCount{};
    uint64_t taaDrawsSkippedCount{};
    uint64_t taaCapturedCount{};
    uint64_t taaExecutedCount{};
    uint64_t xessExecutedCount{};
    uint64_t primaryDeviceConfirmed{};
    uint64_t softwareDevicesIgnored{};
    uint64_t secondaryDevicesIgnored{};
    uint64_t swapChainPresents{};
    uint64_t uiCompShadersCreated{};
    uint64_t uiCompSwaps{};
    uint64_t uiCapturedCount{};
    uint64_t mipBiasedSamplers{};
    uint64_t mapHits128Total{};
    uint64_t mapHits512Total{};
    uint64_t mapHits2048Total{};
    uint64_t cpuTrackCb2Active{};
    uint64_t cpuTrackCb4Active{};
    uint64_t hudlessDisabledByGamma{};
    float observedUiCompGamma{1.0f};
    uint64_t outlineShadersCreated{};
    uint64_t outlineDrawsRedirected{};
    uint64_t outlineCompositesExecuted{};
    float lastCapturedJitterX{0.0f};
    float lastCapturedJitterY{0.0f};
};

bool InstallRuntimeHooks(HMODULE selfModule, const ModConfig& config);
void ShutdownRuntimeHooks(bool processDetaching);
HookRuntimeStats GetHookRuntimeStats();
void SetDebugViewModeForTest(DebugViewMode mode);
void SetXeSSSREnabledForTest(bool enabled);
void SetXeSSFGActiveForTest(bool active);
void SetXeSSSearchDirectoryForTest(const std::wstring& dir);
void SetBackBufferSizeForTest(uint32_t width, uint32_t height);
void RefreshTelemetryFlagForTest();
uint64_t GetDrawIndirectCountForTest();

// Thread-local hook bypass scope so internal modules (e.g. D3D12ProxySwapChain)
// never re-enter our MinHook D3D11/DXGI detours.
void EnterInternalHookScope();
void LeaveInternalHookScope();

class ScopedHookBypass
{
public:
    ScopedHookBypass() { EnterInternalHookScope(); }
    ~ScopedHookBypass() { LeaveInternalHookScope(); }
    ScopedHookBypass(const ScopedHookBypass&) = delete;
    ScopedHookBypass& operator=(const ScopedHookBypass&) = delete;
};
} // namespace aco
