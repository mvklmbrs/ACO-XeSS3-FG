#pragma once

#include <Windows.h>
#include <d3d12.h>

#include <cstdint>
#include <mutex>
#include <string>

#include "config.h"
#include "xell/xell.h"

namespace aco
{
struct XeLLStatus
{
    bool available{};
    bool enabled{};
    bool boost{};
    uint32_t fpsLimit{};
    uint32_t minimumIntervalUs{};
    uint16_t versionMajor{};
    uint16_t versionMinor{};
    uint16_t versionPatch{};
    uint32_t validReports{};
    uint64_t sleepCalls{};
    uint64_t earlyRenderSubmitCalls{};
    float simMs{};
    float renderSubmitMs{};
    float presentMs{};
    float totalLatencyMs{};
    std::string statusText;
};

class XeLLController
{
public:
    XeLLController() = default;
    ~XeLLController();
    XeLLController(const XeLLController&) = delete;
    XeLLController& operator=(const XeLLController&) = delete;

    void SetSearchDirectory(const std::wstring& dir);

    // Dynamically loads libxell.dll and creates an Intel XeLL D3D12 context.
    // Returns false (with a warning log) if libxell.dll is absent or unsupported,
    // allowing D3D12ProxySwapChain to continue cleanly without XeLL.
    bool Initialize(ID3D12Device* device12, const ModConfig& config);

    // Updates XeLL sleep mode parameters. Caller MUST ensure D3D12 GPU idle before calling.
    bool SetSleepMode(bool enabled, bool boost, uint32_t fpsLimit);
    bool SetSleepModeIntervalUs(bool enabled, bool boost, uint32_t minimumIntervalUs, uint32_t displayFpsLimit);

    // Thread-safe early transition called from ExecuteCapturedFrame before MotionDepthPass / XeSS-SR.
    // Closes XELL_SIMULATION_END and opens XELL_RENDERSUBMIT_START at most once per frameId.
    bool OnEarlyRenderSubmitStart();

    // Strict monotonic paired frame markers & sleep (called from D3D12ProxySwapChain::Present).
    // OnBeforeRenderSubmit acts as a fallback on frames without 3D/TAA (e.g. loading screens).
    void OnBeforeRenderSubmit();
    void OnAfterRenderSubmit();
    void OnBeforePresent();
    void OnAfterPresent();
    // Closes any open markers and advances frameId on error exits so the next Present
    // never re-emits XELL_RENDERSUBMIT_START with a duplicate frameId.
    void AbortCurrentFrame();
    // Advances frameId, executes xellSleep(nextFrameId), and emits XELL_SIMULATION_START.
    // Returns QPC ticks spent inside xellSleep.
    int64_t SleepAndBeginNextFrame();

    // Immediately refreshes latency reports via xellGetFramesReports (also refreshed automatically ~every 0.5s).
    bool RefreshFrameReports(bool force = false);

    // Caller MUST ensure D3D12 GPU idle before Shutdown(false).
    void Shutdown(bool processDetaching);

    bool IsAvailable() const { return available_; }
    bool IsEnabled() const { return available_ && enabled_; }
    uint32_t CurrentFrameId() const;
    xell_context_handle_t NativeContext() const { return context_; }
    void WriteStatusTo(XeLLStatus& dst) const;
    XeLLStatus Status() const;

private:
    using XellD3D12CreateContextFn = xell_result_t (*)(ID3D12Device*, xell_context_handle_t*);
    using XellDestroyContextFn = xell_result_t (*)(xell_context_handle_t);
    using XellSetSleepModeFn = xell_result_t (*)(xell_context_handle_t, const xell_sleep_params_t*);
    using XellGetSleepModeFn = xell_result_t (*)(xell_context_handle_t, xell_sleep_params_t*);
    using XellSleepFn = xell_result_t (*)(xell_context_handle_t, uint32_t);
    using XellAddMarkerDataFn = xell_result_t (*)(xell_context_handle_t, uint32_t, xell_latency_marker_type_t);
    using XellGetVersionFn = xell_result_t (*)(xell_version_t*);
    using XellSetLoggingCallbackFn = xell_result_t (*)(
        xell_context_handle_t, xell_logging_level_t, xell_app_log_callback_t);
    using XellGetFramesReportsFn = xell_result_t (*)(xell_context_handle_t, xell_frame_report_t*);

    HMODULE LoadXeLLDll(std::wstring& loadedFrom);
    void EmitMarker(uint32_t frameId, xell_latency_marker_type_t marker);

    std::wstring searchDir_;
    HMODULE module_{};
    XellD3D12CreateContextFn pfnCreateContext_{};
    XellDestroyContextFn pfnDestroyContext_{};
    XellSetSleepModeFn pfnSetSleepMode_{};
    XellGetSleepModeFn pfnGetSleepMode_{};
    XellSleepFn pfnSleep_{};
    XellAddMarkerDataFn pfnAddMarkerData_{};
    XellGetVersionFn pfnGetVersion_{};
    XellSetLoggingCallbackFn pfnSetLoggingCallback_{};
    XellGetFramesReportsFn pfnGetFramesReports_{};

    xell_context_handle_t context_{};
    xell_version_t version_{};
    bool available_{};
    bool enabled_{};
    bool boost_{};
    uint32_t fpsLimit_{};
    uint32_t minimumIntervalUs_{};

    mutable std::mutex markerMutex_;
    uint32_t frameId_{1};
    bool frameClosed_{false};
    bool simStarted_{};
    bool renderSubmitStarted_{};
    bool presentStarted_{};
    uint64_t sleepCalls_{};
    uint64_t earlyRenderSubmitCalls_{};

    double qpcTicksToMs_{};
    int64_t lastReportQueryQpc_{};
    uint32_t validReports_{};
    float simMs_{};
    float renderSubmitMs_{};
    float presentMs_{};
    float totalLatencyMs_{};
    std::string statusText_{"XeLL not initialized"};
};
} // namespace aco
