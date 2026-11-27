#pragma once

#include <Windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "config.h"
#include "gamma_match_pass.h"
#include "xell_controller.h"
#include "xess_fg_controller.h"

namespace aco
{
struct ProxyOsdMetrics
{
    bool xellAvailable{};
    bool xellEnabled{};
    float xellLatencyMs{};
    bool fgAvailable{};
    bool fgEnabled{};
    bool fgMenuPaused{};
    bool fgActive{};
    uint32_t fgMultiplier{1};
    uint32_t fgTargetOutputFps{};
    uint64_t totalOutputFramesPresented{};
};

struct ProxySwapChainPerf
{
    int64_t waitSlotTicks{};
    int64_t copyTicks{};
    int64_t sig11Ticks{};
    int64_t d12Ticks{};
    int64_t presentTicks{};
    int64_t xellSleepTicks{};
    uint64_t presents{};
    uint64_t fgOutputFrames{};
    uint64_t fgActiveFrames{};
    uint64_t fgUiTagged{};
    uint64_t fgHudlessTagged{};
    uint64_t fgGammaMatchedFrames{};
    uint64_t fgDirectUavFrames{};
};

struct ProxySwapChainCallbacks
{
    // Returns latest TAA Motion/Depth/UI/Camera packet for XeSS-FG (called before onBeforePresent).
    std::function<FgFramePacket()> onAcquireFgFrame;
    // Renders OSD onto backBuffer11 and optionally onto captured uiTex11 (when FG UI composition is active).
    std::function<void(ID3D11DeviceContext* immCtx, ID3D11Texture2D* backBuffer11, ID3D11Texture2D* optionalUiTex11)> onBeforePresent;
    std::function<void()> onAfterPresent;
    std::function<void()> onBeforeResizeBuffers;
    std::function<void(uint32_t width, uint32_t height)> onAfterResizeBuffers;
    // Notified on frame boundary when XeSS-FG enabled/multiplier changes (so TAA hooks can toggle cb2 CPU tracking).
    std::function<void(bool fgEnabled, uint32_t multiplier)> onFgStateChanged;
    // Notified when World Map / Menu auto-pause state changes:
    // pauseCb2Tracking pauses CPU cb2 tracking (resumes early on 1st exit frame); t85 UI capture stays active.
    std::function<void(bool menuPaused, bool pauseCb2Tracking)> onMenuPauseChanged;
};

// COM proxy implementing IDXGISwapChain3..IDXGISwapChain on top of a D3D12 Flip-Discard SwapChain.
// Presents D3D11 game rendering via a 3-slot NT-shared transfer ring (color + MV + Depth + UI)
// with ZERO mid-frame D3D11<->D3D12 syncs, integrates Intel XeLL + Intel XeSS-FG (2X/3X/4X).
class D3D12ProxySwapChain final : public IDXGISwapChain3
{
public:
    static constexpr size_t kTransferSlotCount = 3;

    static D3D12ProxySwapChain* Create(
        IDXGIFactory* factory,
        ID3D11Device* device11,
        HWND hwnd,
        const DXGI_SWAP_CHAIN_DESC1& requestedDesc,
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,
        IDXGIOutput* restrictToOutput,
        const ModConfig& config,
        const std::wstring& dllSearchDir,
        const ProxySwapChainCallbacks& callbacks);

    // --- IUnknown ---
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    // --- IDXGIObject ---
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID Name, UINT DataSize, const void* pData) override;
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown) override;
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData) override;
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** ppParent) override;

    // --- IDXGIDeviceSubObject ---
    // Always returns the game's ID3D11Device / IDXGIDevice (NEVER device12_).
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** ppDevice) override;

    // --- IDXGISwapChain ---
    HRESULT STDMETHODCALLTYPE Present(UINT SyncInterval, UINT Flags) override;
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT Buffer, REFIID riid, void** ppSurface) override;
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL Fullscreen, IDXGIOutput* pTarget) override;
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget) override;
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc) override;
    HRESULT STDMETHODCALLTYPE ResizeBuffers(
        UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags) override;
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* pNewTargetParameters) override;
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** ppOutput) override;
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats) override;
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* pLastPresentCount) override;

    // --- IDXGISwapChain1 ---
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* pDesc) override;
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc) override;
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* pHwnd) override;
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID refiid, void** ppUnk) override;
    HRESULT STDMETHODCALLTYPE Present1(
        UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS* pPresentParameters) override;
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override;
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** ppRestrictToOutput) override;
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* pColor) override;
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* pColor) override;
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION Rotation) override;
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* pRotation) override;

    // --- IDXGISwapChain2 ---
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT Width, UINT Height) override;
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* pWidth, UINT* pHeight) override;
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT MaxLatency) override;
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* pMaxLatency) override;
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override;
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* pMatrix) override;
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* pMatrix) override;

    // --- IDXGISwapChain3 ---
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override;
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(
        DXGI_COLOR_SPACE_TYPE ColorSpace, UINT* pColorSpaceSupport) override;
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace) override;
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(
        UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format,
        UINT SwapChainFlags, const UINT* pCreationNodeMask, IUnknown* const* ppPresentQueue) override;

    // --- Stage 3 / Stage 4 Accessors & Controls ---
    ID3D12Device* D3D12Device() const { return device12_.Get(); }
    ID3D12CommandQueue* D3D12CommandQueue() const { return queue12_.Get(); }
    IDXGISwapChain3* RealSwapChain() const { return realSwapChain3_.Get(); }
    xell_context_handle_t XeLLContext() const { return xell_.NativeContext(); }

    void RequestToggleXeLL();
    void SetXeLLEnabledImmediate(bool enabled);
    // Thread-safe early XeLL marker (called once per 3D frame before MotionDepthPass / XeSS-SR).
    bool NotifyRenderSubmitStart();
    bool RefreshXeLLReportsNow();
    XeLLStatus GetXeLLStatus() const;

    void RequestCycleXeSSFG();
    void SetXeSSFGModeImmediate(bool enabled, uint32_t multiplier);
    void SetXeSSFGUiCompositionImmediate(bool enabled);
    XeSSFGStatus GetXeSSFGStatus() const;
    ProxyOsdMetrics GetOsdMetrics() const;
    bool IsXeSSFGActiveForCapture() const { return fgCaptureNeeded_.load(std::memory_order_acquire); }

    ProxySwapChainPerf ConsumePerf();
    bool WaitForGpuIdle(uint32_t timeoutMs = 10000);
    void ShutdownForExit(bool processDetaching);

    uint32_t Width() const { return width_; }
    uint32_t Height() const { return height_; }
    uint32_t BufferCount() const { return bufferCount_; }
    bool IsTearingAllowed() const { return allowTearing_; }
    bool IsFgDirectUavSupported() const { return fgDirectUavSupported_; }
    uint32_t LastSyncInterval() const { return lastSyncInterval_.load(std::memory_order_relaxed); }

private:
    struct TransferSlot
    {
        // Primary color BackBuffer transfer pair (BackBuffer resolution).
        Microsoft::WRL::ComPtr<ID3D12Resource> res12;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex11;

        // Lazy Stage 4 XeSS-FG NT-shared transfer pairs (copied in the same single Present batch).
        Microsoft::WRL::ComPtr<ID3D12Resource> mvRes12;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> mvTex11;
        Microsoft::WRL::ComPtr<ID3D12Resource> depthRes12;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> depthTex11;
        uint32_t mvWidth{};
        uint32_t mvHeight{};

        Microsoft::WRL::ComPtr<ID3D12Resource> hudlessRes12;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> hudlessTex11;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> hudlessUav11;
        uint32_t hudlessWidth{};
        uint32_t hudlessHeight{};
        DXGI_FORMAT hudlessFormat{DXGI_FORMAT_UNKNOWN};
        bool hudlessDirectUav{false};

        Microsoft::WRL::ComPtr<ID3D12Resource> uiRes12;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> uiTex11;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uiUav11;
        uint32_t uiWidth{};
        uint32_t uiHeight{};
        DXGI_FORMAT uiFormat{DXGI_FORMAT_UNKNOWN};
        bool uiDirectUav{false};
        bool uiSupportsRtv{false};

        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
        uint64_t doneFence{};
        D3D12_RESOURCE_FLAGS resourceFlags{D3D12_RESOURCE_FLAG_NONE};

        void ResetFgMotionDepth()
        {
            mvTex11.Reset();
            mvRes12.Reset();
            depthTex11.Reset();
            depthRes12.Reset();
            mvWidth = 0;
            mvHeight = 0;
        }
        void ResetFgHudless()
        {
            hudlessUav11.Reset();
            hudlessTex11.Reset();
            hudlessRes12.Reset();
            hudlessWidth = 0;
            hudlessHeight = 0;
            hudlessFormat = DXGI_FORMAT_UNKNOWN;
            hudlessDirectUav = false;
        }
        void ResetFgUi()
        {
            uiUav11.Reset();
            uiTex11.Reset();
            uiRes12.Reset();
            uiWidth = 0;
            uiHeight = 0;
            uiFormat = DXGI_FORMAT_UNKNOWN;
            uiDirectUav = false;
            uiSupportsRtv = false;
        }
        void ResetTextures()
        {
            tex11.Reset();
            res12.Reset();
            ResetFgMotionDepth();
            ResetFgHudless();
            ResetFgUi();
            resourceFlags = D3D12_RESOURCE_FLAG_NONE;
        }
        void ResetAll()
        {
            ResetTextures();
            list.Reset();
            allocator.Reset();
            doneFence = 0;
        }
    };

    D3D12ProxySwapChain() = default;
    ~D3D12ProxySwapChain();

    bool InitializeInternal(
        IDXGIFactory* factory,
        ID3D11Device* device11,
        HWND hwnd,
        const DXGI_SWAP_CHAIN_DESC1& requestedDesc,
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,
        IDXGIOutput* restrictToOutput,
        const ModConfig& config,
        const std::wstring& dllSearchDir,
        const ProxySwapChainCallbacks& callbacks);

    bool CreateSizeDependentResources();
    void ReleaseSizeDependentResources();
    bool CreateSharedTexturePair(
        uint32_t w, uint32_t h, DXGI_FORMAT fmt,
        Microsoft::WRL::ComPtr<ID3D12Resource>& out12,
        Microsoft::WRL::ComPtr<ID3D11Texture2D>& out11,
        bool allowSimultaneousAccess,
        D3D12_RESOURCE_FLAGS* outFlags = nullptr,
        bool preferUav = false,
        bool preferRtv = false);
    bool ProbeFgDirectUavSupport();
    bool EnsureSlotFgMotionDepth(TransferSlot& slot, uint32_t mvW, uint32_t mvH);
    bool EnsureSlotFgHudless(TransferSlot& slot, uint32_t w, uint32_t h, DXGI_FORMAT fmt);
    bool EnsureSlotFgUi(TransferSlot& slot, uint32_t uiW, uint32_t uiH, DXGI_FORMAT uiFmt);

    uint64_t CompletedFence() const;
    bool WaitForFenceValue(uint64_t targetFence, uint32_t timeoutMs);
    bool WaitForGpuIdleLocked(uint32_t timeoutMs = 10000);
    void ApplyEffectiveXeLLSleepModeFor(bool fgEffectivelyActive, uint32_t fgMult);
    void ApplyEffectiveXeLLSleepMode();
    void UpdateMenuAutoPause(const FgFramePacket& fgFrame);
    void ApplyPendingXeSSFGChange();
    void ApplyPendingXeLLToggle();
    void PublishCachedStatuses();
    HRESULT PresentImpl(UINT syncInterval, UINT flags, const DXGI_PRESENT_PARAMETERS* presentParams);

    std::atomic<ULONG> refs_{1};
    mutable std::mutex mutex_;
    mutable std::mutex statusMutex_;
    mutable std::mutex perfMutex_;

    HMODULE d3d12Module_{};
    Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter3_;
    uint64_t reservedVramBytes_{0};
    bool residencyPriorityLogged_{false};
    Microsoft::WRL::ComPtr<ID3D11Device> device11_;
    Microsoft::WRL::ComPtr<ID3D11Device1> device11_1_;
    Microsoft::WRL::ComPtr<ID3D11Device5> device11_5_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> immCtx11_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> immCtx4_;

    Microsoft::WRL::ComPtr<ID3D12Device> device12_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue12_;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence12_;
    Microsoft::WRL::ComPtr<ID3D11Fence> fence11_;
    HANDLE fenceEvent_{};

    Microsoft::WRL::ComPtr<IDXGISwapChain3> realSwapChain3_;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> realBackBuffers_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> proxyBackBuffer11_;
    std::array<TransferSlot, kTransferSlotCount> transferRing_{};

    HWND hwnd_{};
    uint32_t width_{};
    uint32_t height_{};
    uint32_t bufferCount_{3};
    DXGI_FORMAT gameFormat_{DXGI_FORMAT_R8G8B8A8_UNORM};
    DXGI_FORMAT swapChainFormat_{DXGI_FORMAT_R8G8B8A8_UNORM};
    UINT swapChainFlags_{};
    bool allowTearing_{};
    bool isFullscreen_{};
    bool fgDirectUavSupported_{false};
    bool userWantsXeLL_{true};
    bool fgMenuPaused_{false};
    bool fgCb2Paused_{false};
    uint32_t menuLowDrawStreak_{0};
    uint32_t menuHighDrawStreak_{0};

    uint64_t nextFence_{};
    uint64_t lastSubmittedFence_{};
    uint64_t frameIndex_{};
    bool shutdownDone_{};

    ModConfig config_{};
    ProxySwapChainCallbacks callbacks_{};
    GammaMatchPass gammaMatch_{};
    XeLLController xell_;
    XeSSFGController xefg_;
    XeLLStatus cachedXellStatus_{};
    XeSSFGStatus cachedFgStatus_{};
    std::atomic<uint32_t> pendingXeLLToggleCount_{0};
    std::atomic<uint32_t> pendingXeSSFGCycleCount_{0};
    std::atomic<bool> fgCaptureNeeded_{false};
    std::atomic<uint32_t> lastSyncInterval_{0};
    ProxySwapChainPerf perf_{};
};
} // namespace aco
