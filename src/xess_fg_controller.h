#pragma once

#include <Windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

#include "config.h"
#include "xell/xell.h"
#include "xess_fg/xefg_swapchain.h"
#include "xess_fg/xefg_swapchain_d3d12.h"
#include "xess_fg/xefg_swapchain_debug.h"

namespace aco
{
struct FgFramePacket
{
    bool valid3dFrame{false};
    uint64_t taaSequence{0};

    Microsoft::WRL::ComPtr<ID3D11Texture2D> decodedMotion11; // R16G16_FLOAT, mvWidth x mvHeight
    Microsoft::WRL::ComPtr<ID3D11Texture2D> deviceDepth11;   // R32_FLOAT, mvWidth x mvHeight
    Microsoft::WRL::ComPtr<ID3D11Texture2D> hudlessColor11;  // BackBuffer format, clean 3D scene without UI/OSD
    Microsoft::WRL::ComPtr<ID3D11Texture2D> uiTex11;         // BackBuffer format, uiWidth x uiHeight (optional)

    uint32_t mvWidth{0};
    uint32_t mvHeight{0};
    uint32_t hudlessWidth{0};
    uint32_t hudlessHeight{0};
    DXGI_FORMAT hudlessFormat{DXGI_FORMAT_UNKNOWN};
    uint32_t uiWidth{0};
    uint32_t uiHeight{0};
    DXGI_FORMAT uiFormat{DXGI_FORMAT_UNKNOWN};
    bool uiFreshThisFrame{false}; // True ONLY when uiTex11 was freshly captured during the current frame
    float uiCompGamma{1.0f};      // Observed UICompositing cb6[0].x (BackBuffer pow(rgb, gamma); 1.0 = bypass)

    bool depthInverted{true};
    float jitterX{0.0f};
    float jitterY{0.0f};
    float viewMatrix[16]{};       // Row-major DirectXMath, unjittered
    float projectionMatrix[16]{}; // Row-major DirectXMath, unjittered
    bool resetHistory{false};

    // Per-frame DrawInstancedIndirect count for World Map / Menu auto-pause hysteresis.
    uint32_t drawIndirectCount{0};
    bool hasDrawIndirectCount{false};
};

struct XeSSFGStatus
{
    bool available{false};
    bool initialized{false};
    bool enabled{false};            // User/runtime setting (OFF vs 2X/3X/4X)
    bool menuPaused{false};         // Temporarily paused on World Map / Menus (XeLL cap lifted)
    bool activelyGenerating{false}; // Last present produced >1 frames
    uint32_t multiplier{1};         // 1 (OFF), 2, 3, or 4
    uint32_t maxSupportedMultiplier{1};
    uint32_t targetOutputFps{0};
    uint32_t lastFramesPresented{1};
    int32_t lastFrameGenResult{0};
    const char* lastFrameGenResultName{"NONE"};
    bool uiCompositionConfigured{false};
    bool uiCompositionEnabled{false};
    bool passHudlessColor{true};
    float sceneChangeThreshold{0.7f};
    bool lastFrameUsedHudless{false};
    bool lastFrameUsedUi{false};
    XeSSFGResourceValidity resourceValidity{XeSSFGResourceValidity::UntilNextPresent};
    bool zeroCopyValidityActive{true}; // true = RV_UNTIL_NEXT_PRESENT, false = RV_ONLY_NOW
    XeSSFGDebugFeature debugFeature{XeSSFGDebugFeature::None};
    bool debugFeatureApplied{false};
    bool externalHeapsActive{false};
    bool externalHeapsHighPriority{false};
    uint64_t externalHeapBytes{0};
    bool pipelineLibraryActive{false};
    bool pipelineCacheHit{false};
    bool pipelineCacheSaved{false};
    uint64_t pipelineCacheBytes{0};
    double pipelineBuildMs{0.0};
    uint32_t sdkNumInterpCallCount{0};
    uint16_t versionMajor{0};
    uint16_t versionMinor{0};
    uint16_t versionPatch{0};
    uint64_t totalBasePresents{0};
    uint64_t totalOutputFramesPresented{0};
    std::string statusText;
};

class XeSSFGController
{
public:
    XeSSFGController() = default;
    ~XeSSFGController();
    XeSSFGController(const XeSSFGController&) = delete;
    XeSSFGController& operator=(const XeSSFGController&) = delete;

    void SetSearchDirectory(const std::wstring& dir);

    // Dynamically loads libxess_fg.dll, creates the XeSS-FG context, connects XeLL,
    // wraps the D3D12 application swap chain (taking ownership; caller MUST pass refcount==1),
    // and returns the XeSS-FG wrapped IDXGISwapChain3 in outWrappedSwapChain.
    // On failure, returns false and cleans up its context so caller can cleanly fall back.
    bool InitializeFromSwapChain(
        ID3D12Device* device12,
        ID3D12CommandQueue* queue12,
        xell_context_handle_t xellContext,
        IDXGISwapChain* appSwapChainOwnershipTransfer,
        uint32_t width,
        uint32_t height,
        DXGI_FORMAT format,
        const ModConfig& config,
        Microsoft::WRL::ComPtr<IDXGISwapChain3>& outWrappedSwapChain,
        bool allowExternalHeaps = true,
        IDXGIAdapter* adapter = nullptr);

    // Runtime configuration changes (caller MUST drain D3D12 queue12 with a fresh fence first!).
    bool SetUserEnabled(bool enabled);
    bool SetMultiplier(uint32_t multiplier); // 2, 3, or 4 (skips redundant SDK call if unchanged)
    bool SetMode(bool enabled, uint32_t multiplier);
    // Collapses N accumulated F8 presses into a single target mode across [OFF, 2X, 3X, ..., maxMult].
    void ComputeCycledMode(uint32_t presses, bool& outEnabled, uint32_t& outMultiplier) const;
    // Cycles OFF -> 2X -> 3X -> 4X -> OFF (bounded by maxSupportedMultiplier_).
    void CycleMode();
    // Temporarily pauses/resumes FG on World Map / Menus without recompiling or changing multiplier.
    void SetMenuPaused(bool paused);
    // Disables SDK cleanly after caller drained queue12 (for non-3D/loading transition frames).
    void DisableSdkForStandby();
    // Runtime toggle for UI Composition (0 = UI Interpolation default, 1 = UI Composition enabled).
    void SetUiCompositionConfigured(bool enabled);

    void OnFullscreenTransition(bool enteringFullscreen);
    bool PrepareExternalHeapsForResize(
        ID3D12Device* device12, uint32_t newWidth, uint32_t newHeight, DXGI_FORMAT newFormat);
    void CommitExternalHeapsAfterResize(bool resizeSucceeded);
    void OnAfterResizeBuffers();
    void RequestHistoryReset() { resetHistoryPending_ = true; }

    // Tags MV, Depth, optional HUD-less Color, and optional UI using either:
    // - RV_UNTIL_NEXT_PRESENT + NON_PIXEL_SHADER_RESOURCE (tagCmdList = nullptr, zero-copy default), or
    // - RV_ONLY_NOW + COPY_SOURCE (open recording tagCmdList, SDK records internal copies).
    bool PrepareFrameForPresent(
        ID3D12GraphicsCommandList* tagCmdList,
        uint32_t frameId,
        ID3D12Resource* mvRes12,
        uint32_t mvWidth,
        uint32_t mvHeight,
        ID3D12Resource* depthRes12,
        ID3D12Resource* hudlessRes12,
        ID3D12Resource* uiRes12,
        uint32_t backBufferWidth,
        uint32_t backBufferHeight,
        const FgFramePacket& packet);

    // Queries xefgSwapChainGetLastPresentStatus after Present.
    void OnAfterPresent();

    // Caller MUST release all wrapped SwapChain & BackBuffer references AND wait GPU idle first,
    // and MUST call this BEFORE destroying XeLLContext!
    void Shutdown(bool processDetaching);

    bool IsAvailable() const { return available_; }
    bool IsUserEnabled() const { return available_ && userEnabled_; }
    bool IsSdkEnabled() const { return available_ && sdkEnabled_; }
    bool IsMenuPaused() const { return available_ && userEnabled_ && menuPaused_; }
    bool UsesExternalHeaps() const { return externalHeapsActive_; }
    bool LastInitUsedExternalHeaps() const { return lastInitUsedExternalHeaps_; }
    uint32_t ActiveMultiplier() const { return (available_ && userEnabled_) ? multiplier_ : 1u; }
    uint32_t MaxSupportedMultiplier() const { return maxSupportedMultiplier_; }
    uint32_t LastFramesPresented() const { return lastFramesPresented_; }
    bool LastFrameUsedHudless() const { return lastFrameUsedHudless_; }
    bool LastFrameUsedUi() const { return lastFrameUsedUi_; }
    XeSSFGUiMode ConfiguredUiMode() const { return uiMode_; }
    void WriteStatusTo(XeSSFGStatus& dst) const;
    XeSSFGStatus Status() const;

    static const char* ResultName(xefg_swapchain_result_t res);

private:
    using XefgGetVersionFn = xefg_swapchain_result_t (*)(xefg_swapchain_version_t*);
    using XefgD3D12CreateContextFn = xefg_swapchain_result_t (*)(ID3D12Device*, xefg_swapchain_handle_t*);
    using XefgSetLoggingCallbackFn = xefg_swapchain_result_t (*)(
        xefg_swapchain_handle_t, xefg_swapchain_logging_level_t, xefg_swapchain_app_log_callback_t, void*);
    using XefgSetLatencyReductionFn = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t, void*);
    using XefgGetPropertiesFn = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t, xefg_swapchain_properties_t*);
    using XefgD3D12GetPropertiesFn = xefg_swapchain_result_t (*)(
        xefg_swapchain_handle_t, const xefg_swapchain_d3d12_init_params_t*,
        uint32_t, uint32_t, DXGI_FORMAT, xefg_swapchain_properties_t*);
    using XefgD3D12BuildPipelinesFn = xefg_swapchain_result_t (*)(
        xefg_swapchain_handle_t, ID3D12PipelineLibrary*, uint8_t, uint32_t);
    using XefgGetPipelineBuildStatusFn = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t);
    using XefgD3D12InitFromSwapChainFn = xefg_swapchain_result_t (*)(
        xefg_swapchain_handle_t, ID3D12CommandQueue*, const xefg_swapchain_d3d12_init_params_t*);
    using XefgD3D12GetInitParamsFn = xefg_swapchain_result_t (*)(
        xefg_swapchain_handle_t, xefg_swapchain_d3d12_init_params_t*);
    using XefgD3D12GetSwapChainPtrFn = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t, REFIID, void**);
    using XefgD3D12UpdateExternalHeapOnResizeFn = xefg_swapchain_result_t (*)(
        xefg_swapchain_handle_t, ID3D12Heap*, uint64_t, ID3D12Heap*, uint64_t);
    using XefgSetEnabledFn = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t, uint32_t);
    using XefgSetNumInterpolatedFramesFn = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t, uint32_t);
    using XefgSetSceneChangeThresholdFn = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t, float);
    using XefgSetUiCompositionStateFn = xefg_swapchain_result_t (*)(
        xefg_swapchain_handle_t, xefg_swapchain_ui_composition_state_t);
    using XefgEnableDebugFeatureFn = xefg_swapchain_result_t (*)(
        xefg_swapchain_handle_t, xefg_swapchain_debug_feature_t, uint32_t, void*);
    using XefgTagFrameConstantsFn = xefg_swapchain_result_t (*)(
        xefg_swapchain_handle_t, uint32_t, const xefg_swapchain_frame_constant_data_t*);
    using XefgD3D12TagFrameResourceFn = xefg_swapchain_result_t (*)(
        xefg_swapchain_handle_t, ID3D12CommandList*, uint32_t, const xefg_swapchain_d3d12_resource_data_t*);
    using XefgSetPresentIdFn = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t, uint32_t);
    using XefgGetLastPresentStatusFn = xefg_swapchain_result_t (*)(
        xefg_swapchain_handle_t, xefg_swapchain_present_status_t*);
    using XefgDestroyFn = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t);

    struct PsoCacheKey
    {
        uint32_t vendorId{0};
        uint32_t deviceId{0};
        uint32_t subSysId{0};
        uint32_t revision{0};
        uint64_t umdDriverVersion{0};
        uint16_t sdkMajor{0};
        uint16_t sdkMinor{0};
        uint16_t sdkPatch{0};
        uint32_t initFlags{0};
    };

    HMODULE LoadXeSSFgDll(std::wstring& loadedFrom);
    void LoadOrCreatePipelineLibrary(ID3D12Device* device12, IDXGIAdapter* adapter, uint32_t initFlags);
    void SavePipelineLibraryCacheIfNeeded();
    void ApplySceneChangeThreshold(float threshold);
    void ApplySdkEnabled(bool enable);
    void ApplyUiCompositionState(bool enable);
    void UpdateStatusText();

    std::wstring searchDir_;
    HMODULE module_{};

    XefgGetVersionFn pfnGetVersion_{};
    XefgD3D12CreateContextFn pfnCreateContext_{};
    XefgSetLoggingCallbackFn pfnSetLoggingCallback_{};
    XefgSetLatencyReductionFn pfnSetLatencyReduction_{};
    XefgGetPropertiesFn pfnGetProperties_{};
    XefgD3D12GetPropertiesFn pfnD3D12GetProperties_{};
    XefgD3D12BuildPipelinesFn pfnD3D12BuildPipelines_{};
    XefgGetPipelineBuildStatusFn pfnGetPipelineBuildStatus_{};
    XefgD3D12InitFromSwapChainFn pfnInitFromSwapChain_{};
    XefgD3D12GetInitParamsFn pfnGetInitParams_{};
    XefgD3D12GetSwapChainPtrFn pfnGetSwapChainPtr_{};
    XefgD3D12UpdateExternalHeapOnResizeFn pfnUpdateExternalHeapOnResize_{};
    XefgSetEnabledFn pfnSetEnabled_{};
    XefgSetNumInterpolatedFramesFn pfnSetNumInterpolatedFrames_{};
    XefgSetSceneChangeThresholdFn pfnSetSceneChangeThreshold_{};
    XefgSetUiCompositionStateFn pfnSetUiCompositionState_{};
    XefgEnableDebugFeatureFn pfnEnableDebugFeature_{};
    XefgTagFrameConstantsFn pfnTagFrameConstants_{};
    XefgD3D12TagFrameResourceFn pfnTagFrameResource_{};
    XefgSetPresentIdFn pfnSetPresentId_{};
    XefgGetLastPresentStatusFn pfnGetLastPresentStatus_{};
    XefgDestroyFn pfnDestroy_{};

    xefg_swapchain_handle_t context_{};
    xefg_swapchain_version_t version_{};

    // Disk-cached D3D12 PipelineLibrary shared with BuildPipelines and InitFromSwapChain.
    // D3D12 requires pLibraryBlob (psoBlobStorage_) to remain valid & immutable for the entire
    // lifetime of pipelineLibrary_ (released strictly AFTER pipelineLibrary_.Reset()).
    std::vector<uint8_t> psoBlobStorage_;
    Microsoft::WRL::ComPtr<ID3D12PipelineLibrary> pipelineLibrary_;
    PsoCacheKey psoCacheKey_{};
    std::wstring psoCachePrimaryPath_;
    std::wstring psoCacheFallbackPath_;
    std::wstring psoCacheActivePath_;
    uint64_t psoLoadedBytes_{0};
    uint64_t psoCurrentBytes_{0};
    bool psoCacheHit_{false};
    bool psoCacheSaved_{false};
    double psoBuildMs_{0.0};

    // High-priority external default heaps owned by the app and passed to XeSS-FG (optional, auto-fallback).
    Microsoft::WRL::ComPtr<ID3D12Heap> tempBufferHeap_;
    Microsoft::WRL::ComPtr<ID3D12Heap> tempTextureHeap_;
    Microsoft::WRL::ComPtr<ID3D12Heap> pendingBufferHeap_;
    Microsoft::WRL::ComPtr<ID3D12Heap> pendingTextureHeap_;
    uint64_t tempBufferHeapSize_{0};
    uint64_t tempTextureHeapSize_{0};
    uint64_t pendingBufferHeapSize_{0};
    uint64_t pendingTextureHeapSize_{0};
    bool externalHeapsActive_{false};
    bool externalHeapsHighPriority_{false};
    bool pendingHeapsHighPriority_{false};
    bool lastInitUsedExternalHeaps_{false};

    bool available_{false};
    bool initialized_{false};
    bool userEnabled_{false};
    bool sdkEnabled_{false};
    bool menuPaused_{false};
    bool pausedForFullscreen_{false};
    bool resetHistoryPending_{true};
    bool uiCompositionConfig_{false};
    bool uiCompActive_{false};
    bool passHudlessColor_{true};
    float sceneChangeThreshold_{0.7f};
    bool lastFrameUsedHudless_{false};
    bool lastFrameUsedUi_{false};
    XeSSFGDebugFeature debugFeature_{XeSSFGDebugFeature::None};
    bool debugFeatureApplied_{false};

    uint32_t maxInterpolatedFrames_{1};
    uint32_t maxSupportedMultiplier_{2};
    uint32_t multiplier_{2};
    uint32_t sdkNumInterpolatedFrames_{0};
    uint32_t sdkNumInterpCallCount_{0};
    uint32_t targetOutputFps_{144};
    XeSSFGUiMode uiMode_{XeSSFGUiMode::Auto};
    XeSSFGResourceValidity resourceValidity_{XeSSFGResourceValidity::UntilNextPresent};

    uint32_t lastFramesPresented_{1};
    xefg_swapchain_result_t lastFrameGenResult_{XEFG_SWAPCHAIN_RESULT_SUCCESS};
    uint32_t errorWarnCount_{0};
    uint64_t totalBasePresents_{0};
    uint64_t totalOutputFramesPresented_{0};
    std::string statusText_{"XeSS-FG not initialized"};
};
} // namespace aco
