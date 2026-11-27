#include "taa_hooks.h"

#include <Windows.h>
#include <bcrypt.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <dxgi1_5.h>
#include <intrin.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <memory>
#include <mutex>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "MinHook.h"
#include "camera_math.h"
#include "cb_read_float_cso.h"
#include "cpu_tweaks.h"
#include "frame_types.h"
#include "logger.h"
#include "motion_depth_pass.h"
#include "osd_overlay.h"
#include "proxy_swapchain.h"
#include "xess_sr_bridge.h"

using Microsoft::WRL::ComPtr;

namespace aco
{
namespace
{
constexpr uint32_t kShaderInfoMagic = 0x58535333; // "XSS3"
constexpr uint32_t kMaxTrackedCbBytes = 1232;
constexpr uint32_t kMaxShadowCbBytes = 2560;
constexpr size_t kCbShardCount = 64;
constexpr size_t kTemporalPsSetSize = 512;
constexpr size_t kUiCompPsSetSize = 128;
constexpr size_t kOutlinePsSetSize = 64;
constexpr size_t kKnownVtableCacheSize = 16;
constexpr size_t kPendingCmdListCacheSize = 16;
constexpr size_t kMaxPerfThreads = 64;
constexpr size_t kTlsLookupCacheSize = 256;
constexpr size_t kTlsSmallCbBytes = 128;
constexpr size_t kTlsCbCacheWays = 4;
constexpr size_t kTlsSmallCbCacheSets = 32;
constexpr size_t kTlsSmallCbCacheSlots = kTlsSmallCbCacheSets * kTlsCbCacheWays; // 128 slots * 128B = 16 KB (cb6)
constexpr size_t kTlsLargeCbCacheSets = 32;
constexpr size_t kTlsLargeCbCacheSlots = kTlsLargeCbCacheSets * kTlsCbCacheWays; // 128 slots * 1232B = ~154 KB (cb2/cb4)
constexpr size_t kMaxNestedMappedCbs = 8;

// Unique private-data GUIDs generated for ACO-XeSS3-FG (UUIDv4).
constexpr GUID kShaderInfoGuid{
    0x8f68d6e7, 0x7e63, 0x40ff, {0xae, 0xa9, 0xe3, 0xef, 0xb9, 0x6a, 0x3e, 0x64}};
constexpr GUID kTrackedCbGuid{
    0x1052861c, 0xc7e6, 0x4166, {0x9e, 0xc3, 0xa4, 0x39, 0x26, 0xcd, 0xf6, 0xbc}};
constexpr GUID kCommandCaptureGuid{
    0xfabc5e66, 0xa520, 0x42c7, {0x9c, 0x05, 0x9e, 0xbc, 0x52, 0x7c, 0x63, 0x97}};
constexpr GUID kOutlineShaderGuid{
    0x7431d1e4, 0xf850, 0x4b01, {0xb4, 0x30, 0x59, 0x10, 0x65, 0xf9, 0x4d, 0x4c}};

namespace TemporalSlotBit
{
constexpr uint32_t Present = 1u << 0;
constexpr uint32_t Color = 1u << 1;
constexpr uint32_t Motion = 1u << 2;
constexpr uint32_t Depth = 1u << 3;
constexpr uint32_t Responsive = 1u << 4;
constexpr uint32_t Accumulation = 1u << 5;
constexpr uint32_t HistoryColor = 1u << 6;
constexpr uint32_t HistoryMisc = 1u << 7;
constexpr uint32_t DitherBlend = 1u << 8;
} // namespace TemporalSlotBit

struct TemporalBindingDescriptor
{
    uint32_t bit;
    std::string_view dxbcSymbol;
    std::string_view shortTag;
};

constexpr std::array<TemporalBindingDescriptor, 8> kTemporalBindingTable{{
    {TemporalSlotBit::Color, "TemporalAA_Color", "color"},
    {TemporalSlotBit::Motion, "TemporalAA_Motion", "motion"},
    {TemporalSlotBit::Depth, "TemporalAA_Depth", "depth"},
    {TemporalSlotBit::Responsive, "TemporalAA_ResponsiveAA", "responsive"},
    {TemporalSlotBit::Accumulation, "TemporalAA_ColorAccumulation", "accum"},
    {TemporalSlotBit::HistoryColor, "TemporalAA_ReprojectedHistoryColor", "historyColor"},
    {TemporalSlotBit::HistoryMisc, "TemporalAA_ReprojectedHistoryMisc", "historyMisc"},
    {TemporalSlotBit::DitherBlend, "TemporalAA_DitherBlendColor", "ditherBlend"},
}};

template <typename Derived>
class RefCountedIUnknown : public IUnknown
{
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** outPtr) override
    {
        if (!outPtr)
            return E_POINTER;
        if (IsEqualIID(iid, IID_IUnknown))
        {
            AddRef();
            *outPtr = static_cast<IUnknown*>(this);
            return S_OK;
        }
        *outPtr = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return refCount_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    bool TryAddRef()
    {
        ULONG cur = refCount_.load(std::memory_order_relaxed);
        while (cur > 0)
        {
            if (refCount_.compare_exchange_weak(
                    cur, cur + 1, std::memory_order_acquire, std::memory_order_relaxed))
            {
                return true;
            }
        }
        return false;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG remaining = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (remaining == 0)
            delete static_cast<Derived*>(this);
        return remaining;
    }

protected:
    RefCountedIUnknown() = default;
    ~RefCountedIUnknown() = default;

private:
    std::atomic<ULONG> refCount_{1};
};

template <typename ComIface>
void ReleaseIfNonNull(ComIface*& ptr) noexcept
{
    if (ptr)
    {
        ptr->Release();
        ptr = nullptr;
    }
}

struct ShaderInfo
{
    uint32_t magic{};
    uint32_t flags{};
    uint32_t shaderIndex{};
    uint32_t reserved{};
    uint64_t bytecodeSize{};
    std::array<uint8_t, 32> sha256{};
};

ModConfig g_config{};
HMODULE g_selfModule{};
std::mutex g_passMutex;
MotionDepthPass g_motionDepthPass;
PostTaaOverlayCompositor g_postTaaCompositor;
XeSSSRBridge g_xessBridge;
std::mutex g_osdMutex;
OsdOverlay g_osdOverlay;
std::mutex g_proxySwapChainMutex;
ComPtr<D3D12ProxySwapChain> g_activeProxySwapChain;
std::atomic<bool> g_proxySwapChainActive{false};
std::wstring g_dllSearchDirOverride;

std::atomic<bool> g_hooksInstalled{};
std::atomic<bool> g_shutdownDone{};
std::atomic<bool> g_processShutdownStarted{};

std::atomic<ID3D11Device*> g_primaryDevice{};
std::atomic<ID3D11DeviceContext*> g_primaryImmediateContext{};
std::atomic<IDXGISwapChain*> g_primarySwapChain{};
std::atomic<bool> g_primaryConfirmedByTaa{};
std::atomic<HWND> g_primaryHwnd{};
std::atomic<uint64_t> g_d3dCreateCallCount{};
std::atomic<uint64_t> g_softwareDevicesIgnored{};
std::atomic<uint64_t> g_secondaryDevicesIgnored{};
std::atomic<uint64_t> g_swapChainCreateCount{};
std::atomic<uint64_t> g_swapChainPresentCount{};
std::atomic<uint32_t> g_lastSwapChainSyncInterval{};
std::atomic<uint64_t> g_mipBiasedSamplerCount{};

std::atomic<uint32_t> g_temporalShaderCount{};
std::atomic<uint64_t> g_temporalPsBoundCount{};
std::atomic<uint64_t> g_temporalDrawSeenCount{};
std::atomic<uint64_t> g_captureSkippedCount{};
std::atomic<uint64_t> g_taaDrawsSkippedCount{};
std::atomic<uint32_t> g_taaDrawLogCount{};
std::atomic<uint64_t> g_captureSequence{};
std::atomic<uint64_t> g_executedCaptureCount{};
std::atomic<uint64_t> g_xessExecutedCount{};
std::atomic<bool> g_resolutionMismatchLogged{};
std::atomic<bool> g_skipGameTaaLogged{};

std::atomic<uint32_t> g_debugViewMode{static_cast<uint32_t>(DebugViewMode::Off)};
std::atomic<bool> g_xessSrEnabled{true};
std::atomic<uint32_t> g_pendingToggleF6Count{0};
std::atomic<uint32_t> g_pendingCycleF7Count{0};
std::atomic<bool> g_xessResetRequested{true};
std::atomic<bool> g_xessRetryRequested{false};
std::atomic<bool> g_xessHealthyForSkip{false};
std::atomic<bool> g_captureActive{true};
std::atomic<bool> g_cpuTrackCb2{true};
std::atomic<bool> g_cpuTrackCb4{true};
std::atomic<bool> g_startupProbesDone{false};
std::atomic<bool> g_xessFgActiveForCapture{false};
std::atomic<bool> g_xessFgMenuPaused{false};
std::atomic<bool> g_xessFgCb2Paused{false};
std::atomic<bool> g_perfTelemetryEnabled{false};
std::atomic<uint32_t> g_invalidJitterWarnCount{0};

// Built-in OSD & live metrics state.
std::atomic<bool> g_showOsd{true};
std::atomic<uint32_t> g_osdInputW{0};
std::atomic<uint32_t> g_osdInputH{0};
std::atomic<uint32_t> g_osdOutputW{0};
std::atomic<uint32_t> g_osdOutputH{0};
std::atomic<uint32_t> g_lastObservedTaaInW{0};
std::atomic<uint32_t> g_lastObservedTaaInH{0};
std::atomic<bool> g_osdXessActive{false};
std::atomic<bool> g_osdXessFailed{false};
std::atomic<const char*> g_osdQualityName{"NativeAA"};
std::atomic<const char*> g_osdBackendTag{"DX12"};
int64_t g_osdFpsWindowStartQpc = 0;
uint32_t g_osdFpsWindowFrames = 0;
uint64_t g_osdPrevTotalOutFrames = 0;
float g_osdSmoothedFps = 0.0f;
float g_osdSmoothedFrameMs = 0.0f;
float g_osdSmoothedOutFps = 0.0f;
float g_osdSmoothedOutFrameMs = 0.0f;

// DX11 SwapChain responsiveness tweaks & BackBuffer probe state.
std::atomic<IDXGISwapChain*> g_flipModelSwapChain{};
std::atomic<bool> g_flipModelAllowTearing{false};
std::atomic<bool> g_swapChainFullscreen{false};
std::atomic<uint32_t> g_backBufferW{0};
std::atomic<uint32_t> g_backBufferH{0};
std::atomic<bool> g_postTaaBackBufferProbeLogged{false};

// True Upscale (UICompositing t86 swap) & Stage 4 UI Layer Capture (t85) state.
std::atomic<bool> g_trueUpscaleActive{false};
std::atomic<bool> g_trueUpscaleFirstSwapLogged{false};
std::atomic<uint32_t> g_uiCompShaderCount{0};
std::atomic<uint64_t> g_uiCompSwapsTotal{0};
uint64_t g_prevUiCompSwaps = 0;
std::atomic<uint64_t> g_uiCapturedCount{0};
std::atomic<bool> g_uiCaptureFirstLogged{false};
std::atomic<bool> g_hudlessCaptureFirstLogged{false};
std::atomic<uint32_t> g_outlineShaderCount{0};
std::atomic<uint64_t> g_outlineDrawsRedirectedCount{0};
std::atomic<uint64_t> g_outlineCompositesExecutedCount{0};
std::atomic<bool> g_outlineRedirectFirstLogged{false};
std::atomic<bool> g_outlineCompositeFirstLogged{false};
std::atomic<uint64_t> g_execCmdListSeq{0};
std::atomic<bool> g_hudlessDisabledByGamma{false};
std::atomic<bool> g_hudlessGammaWarnLogged{false};
std::atomic<float> g_observedUiCompGamma{1.0f};
std::atomic<bool> g_gammaMatchLoggedOnce{false};
std::atomic<float> g_lastLoggedGammaMatch{1.0f};

enum class GammaProbeState : uint8_t
{
    Idle = 0,
    PendingDispatch = 1,
    PendingReadback = 2,
};

struct UiCompGammaProbe
{
    std::mutex mutex;
    ComPtr<ID3D11Buffer> cbCopyBuf;
    ComPtr<ID3D11ComputeShader> readCs;
    ComPtr<ID3D11Buffer> gpuOutBuf;
    ComPtr<ID3D11UnorderedAccessView> gpuOutUav;
    ComPtr<ID3D11Buffer> stagingBuf;
    uint32_t cbByteWidth{0};
    uint64_t drawCount{0};
    uint64_t scheduledExecSeq{0};
    bool scheduledOnDeferred{false};
    GammaProbeState state{GammaProbeState::Idle};
};
UiCompGammaProbe g_uiCompGammaProbe;

bool IsHudlessColorAllowedForFg()
{
    return g_config.xessFgPassHudlessColor &&
           (g_config.xessFgUiMode != XeSSFGUiMode::None) &&
           (!g_config.xessFgAutoGammaBypassHudless ||
            !g_hudlessDisabledByGamma.load(std::memory_order_acquire));
}

void ResetUiCompGammaProbeResources(bool releaseDeviceObjects = false)
{
    std::lock_guard<std::mutex> lock(g_uiCompGammaProbe.mutex);
    g_uiCompGammaProbe.cbCopyBuf.Reset();
    g_uiCompGammaProbe.cbByteWidth = 0;
    g_uiCompGammaProbe.scheduledExecSeq = 0;
    g_uiCompGammaProbe.scheduledOnDeferred = false;
    g_uiCompGammaProbe.state = GammaProbeState::Idle;
    if (releaseDeviceObjects)
    {
        g_uiCompGammaProbe.readCs.Reset();
        g_uiCompGammaProbe.gpuOutUav.Reset();
        g_uiCompGammaProbe.gpuOutBuf.Reset();
        g_uiCompGammaProbe.stagingBuf.Reset();
    }
}

void ScheduleUiCompGammaProbe(ID3D11DeviceContext* ctx)
{
    // Always probe live UICompositing cb6[0].x when XeSS-FG UI/HUD-less tagging is enabled
    // so GammaMatchPass can match HUD-less & premultiplied UI to BackBuffer pow(rgb, cb6[0].x).
    if (!ctx || g_config.xessFgUiMode == XeSSFGUiMode::None)
        return;

    std::lock_guard<std::mutex> lock(g_uiCompGammaProbe.mutex);
    const uint64_t n = ++g_uiCompGammaProbe.drawCount;
    if (g_uiCompGammaProbe.state != GammaProbeState::Idle)
        return;
    if (n > 16 && (n % 60) != 0)
        return;

    ID3D11Buffer* uiCb6{};
    ctx->PSGetConstantBuffers(6, 1, &uiCb6);
    if (!uiCb6)
        return;

    D3D11_BUFFER_DESC cbDesc{};
    uiCb6->GetDesc(&cbDesc);
    if (cbDesc.ByteWidth >= 16u && cbDesc.ByteWidth <= 4096u && (cbDesc.ByteWidth % 16u) == 0u)
    {
        if (!g_uiCompGammaProbe.cbCopyBuf || g_uiCompGammaProbe.cbByteWidth != cbDesc.ByteWidth)
        {
            g_uiCompGammaProbe.cbCopyBuf.Reset();
            g_uiCompGammaProbe.cbByteWidth = 0;
            ComPtr<ID3D11Device> dev;
            ctx->GetDevice(&dev);
            if (dev)
            {
                // D3D11 requires CB->CB CopyResource (staging buffers cannot carry BIND_CONSTANT_BUFFER).
                D3D11_BUFFER_DESC copyDesc{};
                copyDesc.ByteWidth = cbDesc.ByteWidth;
                copyDesc.Usage = D3D11_USAGE_DEFAULT;
                copyDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                if (SUCCEEDED(dev->CreateBuffer(&copyDesc, nullptr, &g_uiCompGammaProbe.cbCopyBuf)) &&
                    g_uiCompGammaProbe.cbCopyBuf)
                {
                    g_uiCompGammaProbe.cbByteWidth = cbDesc.ByteWidth;
                }
            }
        }
        if (g_uiCompGammaProbe.cbCopyBuf)
        {
            ctx->CopyResource(g_uiCompGammaProbe.cbCopyBuf.Get(), uiCb6);
            g_uiCompGammaProbe.scheduledOnDeferred =
                (ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED);
            g_uiCompGammaProbe.scheduledExecSeq =
                g_execCmdListSeq.load(std::memory_order_acquire);
            g_uiCompGammaProbe.state = GammaProbeState::PendingDispatch;
        }
    }
    uiCb6->Release();
}

void PollUiCompGammaProbe(ID3D11DeviceContext* immCtx)
{
    if (!immCtx || g_config.xessFgUiMode == XeSSFGUiMode::None)
        return;

    float gamma = 1.0f;
    bool haveGamma = false;
    {
        std::lock_guard<std::mutex> lock(g_uiCompGammaProbe.mutex);
        if (g_uiCompGammaProbe.state == GammaProbeState::Idle)
            return;

        ScopedHookBypass internalGuard;

        if (g_uiCompGammaProbe.state == GammaProbeState::PendingDispatch)
        {
            if (!g_uiCompGammaProbe.cbCopyBuf)
            {
                g_uiCompGammaProbe.state = GammaProbeState::Idle;
                return;
            }
            if (g_uiCompGammaProbe.scheduledOnDeferred &&
                g_execCmdListSeq.load(std::memory_order_acquire) == g_uiCompGammaProbe.scheduledExecSeq)
            {
                return;
            }

            if (!g_uiCompGammaProbe.readCs || !g_uiCompGammaProbe.gpuOutBuf ||
                !g_uiCompGammaProbe.gpuOutUav || !g_uiCompGammaProbe.stagingBuf)
            {
                ComPtr<ID3D11Device> dev;
                immCtx->GetDevice(&dev);
                if (!dev)
                {
                    g_uiCompGammaProbe.state = GammaProbeState::Idle;
                    return;
                }
                if (!g_uiCompGammaProbe.readCs)
                {
                    dev->CreateComputeShader(
                        g_CbReadFloatCS, sizeof(g_CbReadFloatCS), nullptr, &g_uiCompGammaProbe.readCs);
                }
                if (!g_uiCompGammaProbe.gpuOutBuf)
                {
                    D3D11_BUFFER_DESC outDesc{};
                    outDesc.ByteWidth = 16;
                    outDesc.Usage = D3D11_USAGE_DEFAULT;
                    outDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
                    outDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
                    dev->CreateBuffer(&outDesc, nullptr, &g_uiCompGammaProbe.gpuOutBuf);
                }
                if (g_uiCompGammaProbe.gpuOutBuf && !g_uiCompGammaProbe.gpuOutUav)
                {
                    D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
                    uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
                    uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
                    uavDesc.Buffer.FirstElement = 0;
                    uavDesc.Buffer.NumElements = 4;
                    uavDesc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
                    dev->CreateUnorderedAccessView(
                        g_uiCompGammaProbe.gpuOutBuf.Get(), &uavDesc, &g_uiCompGammaProbe.gpuOutUav);
                }
                if (!g_uiCompGammaProbe.stagingBuf)
                {
                    D3D11_BUFFER_DESC stDesc{};
                    stDesc.ByteWidth = 16;
                    stDesc.Usage = D3D11_USAGE_STAGING;
                    stDesc.BindFlags = 0;
                    stDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    dev->CreateBuffer(&stDesc, nullptr, &g_uiCompGammaProbe.stagingBuf);
                }
                if (!g_uiCompGammaProbe.readCs || !g_uiCompGammaProbe.gpuOutBuf ||
                    !g_uiCompGammaProbe.gpuOutUav || !g_uiCompGammaProbe.stagingBuf)
                {
                    g_uiCompGammaProbe.state = GammaProbeState::Idle;
                    return;
                }
            }

            // Save & restore minimal CS state (1 thread once every 60 frames).
            ID3D11ComputeShader* prevCs{};
            ID3D11ClassInstance* prevInst[16]{};
            UINT prevInstCount = 16;
            immCtx->CSGetShader(&prevCs, prevInst, &prevInstCount);
            ID3D11Buffer* prevCb0{};
            immCtx->CSGetConstantBuffers(0, 1, &prevCb0);
            ID3D11UnorderedAccessView* prevUav0{};
            immCtx->CSGetUnorderedAccessViews(0, 1, &prevUav0);

            ID3D11Buffer* cb0 = g_uiCompGammaProbe.cbCopyBuf.Get();
            ID3D11UnorderedAccessView* uav0 = g_uiCompGammaProbe.gpuOutUav.Get();
            immCtx->CSSetShader(g_uiCompGammaProbe.readCs.Get(), nullptr, 0);
            immCtx->CSSetConstantBuffers(0, 1, &cb0);
            immCtx->CSSetUnorderedAccessViews(0, 1, &uav0, nullptr);
            immCtx->Dispatch(1, 1, 1);

            immCtx->CSSetUnorderedAccessViews(0, 1, &prevUav0, nullptr);
            immCtx->CSSetConstantBuffers(0, 1, &prevCb0);
            immCtx->CSSetShader(prevCs, prevInst, prevInstCount);

            if (prevUav0) prevUav0->Release();
            if (prevCb0) prevCb0->Release();
            if (prevCs) prevCs->Release();
            for (UINT i = 0; i < prevInstCount; ++i)
            {
                if (prevInst[i]) prevInst[i]->Release();
            }

            immCtx->CopyResource(g_uiCompGammaProbe.stagingBuf.Get(), g_uiCompGammaProbe.gpuOutBuf.Get());
            g_uiCompGammaProbe.state = GammaProbeState::PendingReadback;
            return;
        }

        if (g_uiCompGammaProbe.state == GammaProbeState::PendingReadback)
        {
            if (!g_uiCompGammaProbe.stagingBuf)
            {
                g_uiCompGammaProbe.state = GammaProbeState::Idle;
                return;
            }
            D3D11_MAPPED_SUBRESOURCE mapped{};
            const HRESULT hr = immCtx->Map(
                g_uiCompGammaProbe.stagingBuf.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
                return;
            g_uiCompGammaProbe.state = GammaProbeState::Idle;
            if (SUCCEEDED(hr) && mapped.pData)
            {
                std::memcpy(&gamma, mapped.pData, sizeof(gamma));
                haveGamma = true;
                immCtx->Unmap(g_uiCompGammaProbe.stagingBuf.Get(), 0);
            }
        }
    }

    if (!haveGamma || !std::isfinite(gamma) || gamma <= 0.05f || gamma >= 10.0f)
        return;

    g_observedUiCompGamma.store(gamma, std::memory_order_release);

    const bool gammaMatchActive = GammaMatchPass::NeedsGammaMatch(gamma);
    const float prevLogged = g_lastLoggedGammaMatch.load(std::memory_order_relaxed);
    if (!g_gammaMatchLoggedOnce.exchange(true, std::memory_order_relaxed) ||
        std::abs(gamma - prevLogged) > 0.005f)
    {
        g_lastLoggedGammaMatch.store(gamma, std::memory_order_relaxed);
        std::ostringstream info;
        info << std::fixed << std::setprecision(4)
             << "XESS_FG_GAMMA_MATCH active=" << (gammaMatchActive ? 1 : 0)
             << " gamma=" << gamma
             << (gammaMatchActive
                     ? " (matching HUD-less and premul UI to BackBuffer pow(rgb, gamma))"
                     : " (unity gamma; zero-cost bypass)");
        LogInfo(info.str());
    }

    if (!g_config.xessFgAutoGammaBypassHudless)
    {
        g_hudlessDisabledByGamma.store(false, std::memory_order_release);
        return;
    }

    const bool nonUnity = (std::abs(gamma - 1.0f) > 0.01f);
    const bool prevDisabled = g_hudlessDisabledByGamma.exchange(nonUnity, std::memory_order_acq_rel);
    if (nonUnity && !g_hudlessGammaWarnLogged.exchange(true, std::memory_order_relaxed))
    {
        std::ostringstream warn;
        warn << std::fixed << std::setprecision(4)
             << "XESS_FG_HUDLESS_GAMMA_BYPASS gamma=" << gamma
             << " (|gamma - 1.0| > 0.01); disabling XeSS-FG HUD-less color tagging to prevent brightness pulsing";
        LogWarn(warn.str());
    }
    else if (!nonUnity && prevDisabled)
    {
        g_hudlessGammaWarnLogged.store(false, std::memory_order_relaxed);
        std::ostringstream info;
        info << std::fixed << std::setprecision(4)
             << "XESS_FG_HUDLESS_GAMMA_RESTORED gamma=" << gamma
             << "; re-enabling XeSS-FG HUD-less color tagging";
        LogInfo(info.str());
    }
}

struct PublishedFgFrame
{
    std::mutex mutex;
    FgFramePacket packet{};
    uint64_t publishedSeq{0};
    uint64_t lastConsumedSeq{0};
    bool pendingResetHistory{true};
};
PublishedFgFrame g_publishedFg;

struct CapturedUiLayer
{
    std::mutex mutex;
    ComPtr<ID3D11Texture2D> tex11;
    uint32_t width{};
    uint32_t height{};
    DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
    uint64_t captureSeq{0};
    uint64_t lastConsumedSeq{0};
    uint64_t capturedAtPresent{UINT64_MAX};
};
CapturedUiLayer g_capturedUi;
CapturedUiLayer g_capturedHudless;

void ClearPublishedFgFrame(bool requestReset = true)
{
    std::lock_guard<std::mutex> lock(g_publishedFg.mutex);
    g_publishedFg.packet = {};
    if (requestReset)
        g_publishedFg.pendingResetHistory = true;
}

void RequestFgHistoryReset()
{
    std::lock_guard<std::mutex> lock(g_publishedFg.mutex);
    g_publishedFg.pendingResetHistory = true;
}

void ClearCapturedHudlessLayer()
{
    std::lock_guard<std::mutex> lock(g_capturedHudless.mutex);
    g_capturedHudless.tex11.Reset();
    g_capturedHudless.width = 0;
    g_capturedHudless.height = 0;
    g_capturedHudless.format = DXGI_FORMAT_UNKNOWN;
    g_capturedHudless.lastConsumedSeq = g_capturedHudless.captureSeq;
    g_capturedHudless.capturedAtPresent = UINT64_MAX;
}

void ClearCapturedUiLayer(bool releaseGammaProbeDeviceObjects = false)
{
    {
        std::lock_guard<std::mutex> lock(g_capturedUi.mutex);
        g_capturedUi.tex11.Reset();
        g_capturedUi.width = 0;
        g_capturedUi.height = 0;
        g_capturedUi.format = DXGI_FORMAT_UNKNOWN;
        g_capturedUi.lastConsumedSeq = g_capturedUi.captureSeq;
        g_capturedUi.capturedAtPresent = UINT64_MAX;
    }
    ClearCapturedHudlessLayer();
    ResetUiCompGammaProbeResources(releaseGammaProbeDeviceObjects);
}

void NotifyProxyRenderSubmitStart()
{
    if (!g_proxySwapChainActive.load(std::memory_order_acquire))
        return;
    ComPtr<D3D12ProxySwapChain> proxy;
    {
        std::lock_guard<std::mutex> lock(g_proxySwapChainMutex);
        proxy = g_activeProxySwapChain;
    }
    if (proxy)
        proxy->NotifyRenderSubmitStart();
}

DXGI_FORMAT NormalizeUiCaptureFormat(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return fmt;
    }
}

void SyncCb2TrackingFlag()
{
    const bool fgNeedsCb2 =
        g_xessFgActiveForCapture.load(std::memory_order_acquire) &&
        !g_xessFgCb2Paused.load(std::memory_order_acquire);
    const bool needCb2 =
        !g_startupProbesDone.load(std::memory_order_acquire) ||
        g_config.xessSrCpuTrackCameraCb2 ||
        fgNeedsCb2;
    const bool prev = g_cpuTrackCb2.exchange(needCb2, std::memory_order_acq_rel);
    if (prev != needCb2 && g_startupProbesDone.load(std::memory_order_acquire))
    {
        LogInfo(std::string("CB2_CPU_TRACKING ") +
                (needCb2 ? "enabled (XeSS-FG / CpuTrackCameraCb2)" : "disabled (GPU CopyResource ring / menu pause)"));
    }
}

struct PublishedUpscaleTarget
{
    SRWLOCK lock = SRWLOCK_INIT;
    ComPtr<ID3D11ShaderResourceView> srv;
    uint32_t outWidth{};
    uint32_t outHeight{};
};

PublishedUpscaleTarget g_publishedUpscale;

// Atomically publishes upscaled SRV and activates t86 swap ONLY if XeSS-SR is still enabled
// and DebugView is Off, eliminating the race with F6/F7 toggles.
bool PublishUpscaleSrvIfActive(
    ID3D11ShaderResourceView* srv, uint32_t outW, uint32_t outH)
{
    AcquireSRWLockExclusive(&g_publishedUpscale.lock);
    const bool stillActive =
        srv != nullptr &&
        outW > 0 && outH > 0 &&
        g_xessSrEnabled.load(std::memory_order_acquire) &&
        g_debugViewMode.load(std::memory_order_acquire) == static_cast<uint32_t>(DebugViewMode::Off);
    if (stillActive)
    {
        g_publishedUpscale.srv = srv;
        g_publishedUpscale.outWidth = outW;
        g_publishedUpscale.outHeight = outH;
        g_trueUpscaleActive.store(true, std::memory_order_release);
    }
    else
    {
        g_publishedUpscale.srv.Reset();
        g_publishedUpscale.outWidth = 0;
        g_publishedUpscale.outHeight = 0;
        g_trueUpscaleActive.store(false, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_publishedUpscale.lock);
    return stillActive;
}

void ClearPublishedUpscaleSrv()
{
    AcquireSRWLockExclusive(&g_publishedUpscale.lock);
    g_trueUpscaleActive.store(false, std::memory_order_release);
    g_publishedUpscale.srv.Reset();
    g_publishedUpscale.outWidth = 0;
    g_publishedUpscale.outHeight = 0;
    ReleaseSRWLockExclusive(&g_publishedUpscale.lock);
}

bool AcquirePublishedUpscaleSrv(
    ComPtr<ID3D11ShaderResourceView>& outSrv,
    uint32_t& outOutW,
    uint32_t& outOutH)
{
    AcquireSRWLockShared(&g_publishedUpscale.lock);
    outSrv = g_publishedUpscale.srv;
    outOutW = g_publishedUpscale.outWidth;
    outOutH = g_publishedUpscale.outHeight;
    ReleaseSRWLockShared(&g_publishedUpscale.lock);
    return outSrv != nullptr && outOutW > 0 && outOutH > 0;
}

void UpdateCaptureActiveFlag()
{
    const bool xessOn = g_xessSrEnabled.load(std::memory_order_acquire);
    const bool fgOn = g_xessFgActiveForCapture.load(std::memory_order_acquire);
    const bool debugOn =
        (g_debugViewMode.load(std::memory_order_acquire) != static_cast<uint32_t>(DebugViewMode::Off));
    const uint64_t executed = g_executedCaptureCount.load(std::memory_order_relaxed);
    const bool perfOn = g_perfTelemetryEnabled.load(std::memory_order_relaxed);
    const bool needDiag = perfOn &&
        ((executed < g_config.logTaaProbeFrames) || (executed < g_config.logJitterFrames));
    g_captureActive.store(xessOn || fgOn || debugOn || needDiag, std::memory_order_release);
}

// Applies pending F6/F7 hotkey requests synchronously at a single frame boundary so
// deferred draws, ExecuteCapturedFrame, and UICompositing Draw never observe a torn state.
void ApplyPendingHotkeys()
{
    const uint32_t f6Toggles = g_pendingToggleF6Count.exchange(0, std::memory_order_acq_rel);
    if ((f6Toggles & 1u) != 0)
    {
        bool next = false;
        AcquireSRWLockExclusive(&g_publishedUpscale.lock);
        next = !g_xessSrEnabled.load(std::memory_order_relaxed);
        g_xessSrEnabled.store(next, std::memory_order_release);
        g_trueUpscaleActive.store(false, std::memory_order_release);
        g_xessHealthyForSkip.store(false, std::memory_order_release);
        if (!next)
        {
            g_publishedUpscale.srv.Reset();
            g_publishedUpscale.outWidth = 0;
            g_publishedUpscale.outHeight = 0;
        }
        ReleaseSRWLockExclusive(&g_publishedUpscale.lock);

        RequestFgHistoryReset();
        if (next)
        {
            g_xessResetRequested.store(true, std::memory_order_relaxed);
            g_xessRetryRequested.store(true, std::memory_order_relaxed);
        }
        else
        {
            g_osdXessActive.store(false, std::memory_order_relaxed);
            g_osdOutputW.store(g_osdInputW.load(std::memory_order_relaxed), std::memory_order_relaxed);
            g_osdOutputH.store(g_osdInputH.load(std::memory_order_relaxed), std::memory_order_relaxed);
        }
        UpdateCaptureActiveFlag();

        if (IsLogLevelEnabled(LogLevel::Info))
        {
            std::ostringstream msg;
            msg << "HOTKEY_F6 xessSrEnabled=" << (next ? 1 : 0)
                << " (" << (next ? "XeSS-SR" : "Game TAA") << ")"
                << " xessFrames=" << g_xessExecutedCount.load(std::memory_order_relaxed)
                << " taaExecuted=" << g_executedCaptureCount.load(std::memory_order_relaxed);
            LogInfo(msg.str());
            FlushLogger();
        }
    }

    const uint32_t f7Cycles = g_pendingCycleF7Count.exchange(0, std::memory_order_acq_rel);
    if (f7Cycles > 0)
    {
        uint32_t next = 0;
        AcquireSRWLockExclusive(&g_publishedUpscale.lock);
        const uint32_t current = g_debugViewMode.load(std::memory_order_relaxed);
        next = (current + f7Cycles) % static_cast<uint32_t>(DebugViewMode::Count);
        g_debugViewMode.store(next, std::memory_order_release);
        g_trueUpscaleActive.store(false, std::memory_order_release);
        g_xessHealthyForSkip.store(false, std::memory_order_release);
        if (next != static_cast<uint32_t>(DebugViewMode::Off))
        {
            g_publishedUpscale.srv.Reset();
            g_publishedUpscale.outWidth = 0;
            g_publishedUpscale.outHeight = 0;
        }
        ReleaseSRWLockExclusive(&g_publishedUpscale.lock);

        if (next == static_cast<uint32_t>(DebugViewMode::Off))
        {
            g_xessResetRequested.store(true, std::memory_order_relaxed);
            RequestFgHistoryReset();
        }
        else
        {
            g_osdXessActive.store(false, std::memory_order_relaxed);
            ClearPublishedFgFrame(true);
        }
        UpdateCaptureActiveFlag();

        if (IsLogLevelEnabled(LogLevel::Info))
        {
            std::ostringstream msg;
            msg << "HOTKEY_F7 debugViewMode=" << next << " ("
                << DebugViewModeName(static_cast<DebugViewMode>(next)) << ")"
                << " xessSr=" << (g_xessSrEnabled.load(std::memory_order_relaxed) ? 1 : 0)
                << " taaCaptured=" << g_captureSequence.load(std::memory_order_relaxed)
                << " taaExecuted=" << g_executedCaptureCount.load(std::memory_order_relaxed);
            LogInfo(msg.str());
            FlushLogger();
        }
    }
}

// Lock-free filter tables for hot paths.
std::array<std::atomic<uintptr_t>, kTemporalPsSetSize> g_temporalPsPtrs{};
std::atomic<uint32_t> g_temporalPsOverflow{};
std::array<std::atomic<uintptr_t>, kUiCompPsSetSize> g_uiCompPsPtrs{};
std::array<std::atomic<uint32_t>, kUiCompPsSetSize> g_uiCompPsIndices{};
std::atomic<uint32_t> g_uiCompPsOverflow{};
std::array<std::atomic<uintptr_t>, kOutlinePsSetSize> g_outlinePsPtrs{};
std::atomic<uint32_t> g_outlinePsOverflow{};
std::mutex g_uiCompDumpMutex;
std::unordered_set<std::string> g_dumpedUiCompSha256;
std::atomic<uint32_t> g_uiCompUsedLogMask{0};

std::array<std::atomic<void*>, kKnownVtableCacheSize> g_knownContextVtables{};
std::atomic<size_t> g_knownContextVtableCount{};
std::mutex g_vtableCacheMutex;

std::array<std::atomic<ID3D11CommandList*>, kPendingCmdListCacheSize> g_pendingTaaCmdLists{};
std::atomic<uint32_t> g_pendingTaaCmdListCount{};
std::atomic<uint32_t> g_pendingTaaCmdListWriteIdx{};

// Per-thread cache-line-isolated performance counters (zero cross-core atomic contention!).
// Dedicated per-thread slots (0..kMaxPerfThreads-2) are strictly single-writer, single-reader,
// so Add() uses plain relaxed load+store (no x86-64 `lock xadd` pipeline flush). Only the shared
// overflow slot (kMaxPerfThreads-1) uses atomic fetch_add.
struct alignas(64) ThreadPerfSlot
{
    std::atomic<uint64_t> hookSelfTsc{0};
    std::atomic<uint64_t> mapCalls{0};
    std::atomic<uint64_t> mapTrackedHits{0};
    std::atomic<uint64_t> mapHits128{0};
    std::atomic<uint64_t> mapHits512{0};
    std::atomic<uint64_t> mapHits2048{0};
    std::atomic<uint64_t> unmapCalls{0};
    std::atomic<uint64_t> unmapTrackedHits{0};
    std::atomic<uint64_t> psSetShaderCalls{0};
    std::atomic<uint64_t> drawIndirectCalls{0};
    bool sharedOverflow{false};

    inline void Add(std::atomic<uint64_t>& counter, uint64_t value) noexcept
    {
        if (!sharedOverflow)
            counter.store(counter.load(std::memory_order_relaxed) + value, std::memory_order_relaxed);
        else
            counter.fetch_add(value, std::memory_order_relaxed);
    }
};

std::array<ThreadPerfSlot, kMaxPerfThreads>& PerfSlots()
{
    static auto* slots = []() {
        auto* arr = new std::array<ThreadPerfSlot, kMaxPerfThreads>();
        (*arr)[kMaxPerfThreads - 1].sharedOverflow = true;
        return arr;
    }();
    return *slots;
}

std::atomic<size_t> g_perfSlotCount{0};

ThreadPerfSlot* AcquireThreadPerfSlot()
{
    const size_t idx = g_perfSlotCount.fetch_add(1, std::memory_order_relaxed);
    return &PerfSlots()[idx < (kMaxPerfThreads - 1) ? idx : (kMaxPerfThreads - 1)];
}

inline ThreadPerfSlot* CurrentPerfSlot()
{
    thread_local ThreadPerfSlot* slot = AcquireThreadPerfSlot();
    return slot;
}

uint64_t SumDrawIndirectCalls()
{
    uint64_t total = 0;
    const size_t count = std::min<size_t>(
        g_perfSlotCount.load(std::memory_order_acquire), kMaxPerfThreads);
    const auto& slots = PerfSlots();
    for (size_t i = 0; i < count; ++i)
        total += slots[i].drawIndirectCalls.load(std::memory_order_relaxed);
    return total;
}

uint64_t g_prevFgPresentDrawInd = 0;
bool g_prevFgPresentDrawIndInit = false;

CpuTweaks g_cpuTweaks;

// Telemetry window state (protected by g_passMutex).
double g_qpcTicksToMs = 0.0;
int64_t g_perfWindowStartQpc = 0;
uint64_t g_perfWindowStartTsc = 0;
uint64_t g_perfWindowStartFrame = 0;
uint64_t g_prevHookSelfTsc = 0;
uint64_t g_prevMapCalls = 0;
uint64_t g_prevMapHits = 0;
uint64_t g_prevMapHits128 = 0;
uint64_t g_prevMapHits512 = 0;
uint64_t g_prevMapHits2048 = 0;
uint64_t g_prevUnmapCalls = 0;
uint64_t g_prevUnmapHits = 0;
uint64_t g_prevPsSetCalls = 0;
uint64_t g_prevDrawIndCalls = 0;
std::atomic<int64_t> g_perfMotionDepthTicks{0};
std::atomic<int64_t> g_perfXessTicks{0};

// Resolution & camera discontinuity tracking (protected by g_passMutex).
uint32_t g_lastInputW = 0;
uint32_t g_lastInputH = 0;
uint32_t g_lastOutputW = 0;
uint32_t g_lastOutputH = 0;
uint64_t g_lastXessSequence = 0;
int64_t g_lastXessQpc = 0;
bool g_haveLastCamPos = false;
std::array<float, 3> g_lastCamPos{};

// 8-slot GPU constant-buffer copy ring for cb2 (PassParams) & cb4 (InstanceParams).
constexpr size_t kGpuCbRingSize = 8;
struct GpuCbRingSlot
{
    ComPtr<ID3D11Buffer> cb2;
    UINT cb2Bytes{};
    ComPtr<ID3D11Buffer> cb4;
    UINT cb4Bytes{};
};
std::mutex g_gpuCbRingMutex;
std::array<GpuCbRingSlot, kGpuCbRingSize> g_gpuCbRing{};
uint32_t g_gpuCbRingCursor{0};

void ClearGpuCbRing()
{
    std::lock_guard<std::mutex> lock(g_gpuCbRingMutex);
    for (GpuCbRingSlot& slot : g_gpuCbRing)
    {
        slot.cb2.Reset();
        slot.cb2Bytes = 0;
        slot.cb4.Reset();
        slot.cb4Bytes = 0;
    }
    g_gpuCbRingCursor = 0;
}

HANDLE g_stopHotkeyEvent{};
HANDLE g_hotkeyThread{};

// Prevents our own internal COM queries / MotionDepthPass D3D11 calls from re-entering hooks.
thread_local uint32_t g_internalCallDepth = 0;
thread_local uint32_t g_createDeviceDepth = 0;

// Thread-migration-safe lock-free tracker of contexts currently bound to a UICompositing PS.
constexpr size_t kUiCompBoundSlots = 16;
std::array<std::atomic<ID3D11DeviceContext*>, kUiCompBoundSlots> g_uiCompBoundContexts{};
std::array<std::atomic<uint32_t>, kUiCompBoundSlots> g_uiCompBoundShaderIndex{};
std::atomic<uint32_t> g_uiCompBoundCount{0};

inline void SaturatingDecrement(std::atomic<uint32_t>& counter) noexcept
{
    uint32_t cur = counter.load(std::memory_order_relaxed);
    while (cur > 0u)
    {
        if (counter.compare_exchange_weak(
                cur, cur - 1u, std::memory_order_acq_rel, std::memory_order_relaxed))
        {
            return;
        }
    }
}

inline void SetUiCompBound(ID3D11DeviceContext* ctx, uint32_t uiShaderIndex)
{
    if (!ctx)
        return;
    auto* const kClaimingCtx =
        reinterpret_cast<ID3D11DeviceContext*>(static_cast<uintptr_t>(1));
    if (uiShaderIndex == 0)
    {
        if (g_uiCompBoundCount.load(std::memory_order_relaxed) == 0)
            return;
        for (size_t i = 0; i < kUiCompBoundSlots; ++i)
        {
            ID3D11DeviceContext* cur = g_uiCompBoundContexts[i].load(std::memory_order_relaxed);
            if (cur == ctx)
            {
                g_uiCompBoundShaderIndex[i].store(0, std::memory_order_relaxed);
                if (g_uiCompBoundContexts[i].compare_exchange_strong(
                        cur, nullptr, std::memory_order_acq_rel, std::memory_order_relaxed))
                {
                    SaturatingDecrement(g_uiCompBoundCount);
                    return;
                }
            }
        }
        return;
    }
    for (size_t i = 0; i < kUiCompBoundSlots; ++i)
    {
        if (g_uiCompBoundContexts[i].load(std::memory_order_relaxed) == ctx)
        {
            g_uiCompBoundShaderIndex[i].store(uiShaderIndex, std::memory_order_release);
            return;
        }
    }
    for (size_t i = 0; i < kUiCompBoundSlots; ++i)
    {
        ID3D11DeviceContext* expected = nullptr;
        if (g_uiCompBoundContexts[i].compare_exchange_strong(
                expected, kClaimingCtx, std::memory_order_acq_rel, std::memory_order_relaxed))
        {
            // Write shader index BEFORE publishing ctx with release semantics so readers
            // observing ctx never see a stale 0 shader index.
            g_uiCompBoundShaderIndex[i].store(uiShaderIndex, std::memory_order_relaxed);
            g_uiCompBoundContexts[i].store(ctx, std::memory_order_release);
            g_uiCompBoundCount.fetch_add(1, std::memory_order_release);
            return;
        }
    }
}

inline uint32_t GetBoundUiCompShaderIndex(ID3D11DeviceContext* ctx)
{
    if (!ctx || g_uiCompBoundCount.load(std::memory_order_acquire) == 0)
        return 0;
    for (size_t i = 0; i < kUiCompBoundSlots; ++i)
    {
        if (g_uiCompBoundContexts[i].load(std::memory_order_acquire) == ctx)
            return g_uiCompBoundShaderIndex[i].load(std::memory_order_relaxed);
    }
    return 0;
}

inline bool IsUiCompBound(ID3D11DeviceContext* ctx)
{
    return GetBoundUiCompShaderIndex(ctx) != 0;
}

// Thread-migration-safe lock-free tracker of contexts currently bound to an OutlineParams PS.
constexpr size_t kOutlineBoundSlots = 16;
std::array<std::atomic<ID3D11DeviceContext*>, kOutlineBoundSlots> g_outlineBoundContexts{};
std::atomic<uint32_t> g_outlineBoundCount{0};

inline void SetOutlineBound(ID3D11DeviceContext* ctx, bool bound)
{
    if (!ctx)
        return;
    if (!bound)
    {
        if (g_outlineBoundCount.load(std::memory_order_relaxed) == 0)
            return;
        for (size_t i = 0; i < kOutlineBoundSlots; ++i)
        {
            ID3D11DeviceContext* cur = g_outlineBoundContexts[i].load(std::memory_order_relaxed);
            if (cur == ctx)
            {
                if (g_outlineBoundContexts[i].compare_exchange_strong(
                        cur, nullptr, std::memory_order_acq_rel, std::memory_order_relaxed))
                {
                    SaturatingDecrement(g_outlineBoundCount);
                    return;
                }
            }
        }
        return;
    }
    for (size_t i = 0; i < kOutlineBoundSlots; ++i)
    {
        if (g_outlineBoundContexts[i].load(std::memory_order_relaxed) == ctx)
            return;
    }
    for (size_t i = 0; i < kOutlineBoundSlots; ++i)
    {
        ID3D11DeviceContext* expected = nullptr;
        if (g_outlineBoundContexts[i].compare_exchange_strong(
                expected, ctx, std::memory_order_acq_rel, std::memory_order_relaxed))
        {
            g_outlineBoundCount.fetch_add(1, std::memory_order_release);
            return;
        }
    }
}

inline bool IsOutlineBound(ID3D11DeviceContext* ctx)
{
    if (!ctx || g_outlineBoundCount.load(std::memory_order_acquire) == 0)
        return false;
    for (size_t i = 0; i < kOutlineBoundSlots; ++i)
    {
        if (g_outlineBoundContexts[i].load(std::memory_order_acquire) == ctx)
            return true;
    }
    return false;
}

// Thread-migration-safe lock-free tracker of contexts currently bound to a TemporalAA PS.
// Stores a compact 1-based shader index into the append-only g_temporalShaderInfos registry
// using the same kClaimingCtx release/acquire protocol as g_uiCompBoundContexts.
constexpr size_t kTemporalBoundSlots = 16;
constexpr size_t kMaxCachedTemporalShaders = 256;
std::array<ShaderInfo, kMaxCachedTemporalShaders> g_temporalShaderInfos{};
std::array<std::atomic<ID3D11DeviceContext*>, kTemporalBoundSlots> g_temporalBoundContexts{};
std::array<std::atomic<uint32_t>, kTemporalBoundSlots> g_temporalBoundShaderIndex{};
std::atomic<uint32_t> g_temporalBoundCount{0};

inline void SetTemporalBound(ID3D11DeviceContext* ctx, uint32_t temporalShaderIndex)
{
    if (!ctx)
        return;
    auto* const kClaimingCtx =
        reinterpret_cast<ID3D11DeviceContext*>(static_cast<uintptr_t>(1));
    if (temporalShaderIndex == 0)
    {
        if (g_temporalBoundCount.load(std::memory_order_relaxed) == 0)
            return;
        for (size_t i = 0; i < kTemporalBoundSlots; ++i)
        {
            ID3D11DeviceContext* cur = g_temporalBoundContexts[i].load(std::memory_order_relaxed);
            if (cur == ctx)
            {
                g_temporalBoundShaderIndex[i].store(0, std::memory_order_relaxed);
                if (g_temporalBoundContexts[i].compare_exchange_strong(
                        cur, nullptr, std::memory_order_acq_rel, std::memory_order_relaxed))
                {
                    SaturatingDecrement(g_temporalBoundCount);
                    return;
                }
            }
        }
        return;
    }
    for (size_t i = 0; i < kTemporalBoundSlots; ++i)
    {
        if (g_temporalBoundContexts[i].load(std::memory_order_relaxed) == ctx)
        {
            g_temporalBoundShaderIndex[i].store(temporalShaderIndex, std::memory_order_release);
            return;
        }
    }
    for (size_t i = 0; i < kTemporalBoundSlots; ++i)
    {
        ID3D11DeviceContext* expected = nullptr;
        if (g_temporalBoundContexts[i].compare_exchange_strong(
                expected, kClaimingCtx, std::memory_order_acq_rel, std::memory_order_relaxed))
        {
            g_temporalBoundShaderIndex[i].store(temporalShaderIndex, std::memory_order_relaxed);
            g_temporalBoundContexts[i].store(ctx, std::memory_order_release);
            g_temporalBoundCount.fetch_add(1, std::memory_order_release);
            return;
        }
    }
}

inline uint32_t GetBoundTemporalShaderIndex(ID3D11DeviceContext* ctx)
{
    if (!ctx || g_temporalBoundCount.load(std::memory_order_acquire) == 0)
        return 0;
    for (size_t i = 0; i < kTemporalBoundSlots; ++i)
    {
        if (g_temporalBoundContexts[i].load(std::memory_order_acquire) == ctx)
            return g_temporalBoundShaderIndex[i].load(std::memory_order_acquire);
    }
    return 0;
}

inline bool GetBoundTemporalShaderInfo(ID3D11DeviceContext* ctx, ShaderInfo& outInfo)
{
    const uint32_t idx = GetBoundTemporalShaderIndex(ctx);
    if (idx == 0 || idx > kMaxCachedTemporalShaders)
        return false;
    const ShaderInfo& cached = g_temporalShaderInfos[idx - 1];
    if (cached.magic != kShaderInfoMagic)
        return false;
    outInfo = cached;
    return true;
}

inline bool IsJitterValid(float jitterX, float jitterY) noexcept
{
    return std::isfinite(jitterX) && std::isfinite(jitterY) &&
           std::abs(jitterX) <= 0.5f && std::abs(jitterY) <= 0.5f;
}

class ScopedInternalCall
{
public:
    ScopedInternalCall() { ++g_internalCallDepth; }
    ~ScopedInternalCall() { --g_internalCallDepth; }
    ScopedInternalCall(const ScopedInternalCall&) = delete;
    ScopedInternalCall& operator=(const ScopedInternalCall&) = delete;
};

inline int64_t ReadQpc()
{
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

void EnsureQpcFrequency()
{
    if (g_qpcTicksToMs > 0.0)
        return;
    LARGE_INTEGER freq{};
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0)
        g_qpcTicksToMs = 1000.0 / static_cast<double>(freq.QuadPart);
}

struct ScopedCounter
{
    uint32_t& ref;
    explicit ScopedCounter(uint32_t& value) : ref(value) { ++ref; }
    ~ScopedCounter() { --ref; }
    ScopedCounter(const ScopedCounter&) = delete;
    ScopedCounter& operator=(const ScopedCounter&) = delete;
};

// --- Lock-free L1-cached shadow-buffer Constant Buffer tracker ---
// Eliminates ALL reads from Write-Combined (USWC) PCIe GPU memory AND eliminates all
// per-Unmap SRWLOCK/mutex contention across deferred rendering threads.
uint32_t ComputeTrackedCbCopyBytes(UINT byteWidth)
{
    if (byteWidth == 128)
        return 128; // cb6 (TemporalAA_cbuffer)
    if (byteWidth == 256 || byteWidth == 512)
        return 256; // cb4 (InstanceParams_cbuffer: 512 in game, 256 in smoke test)
    if (byteWidth == 2048 || byteWidth == 1232)
        return 1232; // cb2 (PassParams_cbuffer: exact 2048 in game, 1232 in smoke test)
    return 0;
}

// Validates AnvilNext 2.0 TemporalAA_cbuffer layout using cb6[1].xy (FullResSize) and cb6[2].xy (LowResSize)
// so unrelated 128-byte shader CBs (e.g. shadow/post-FX buffers reusing a pooled dynamic CB) cannot pollute cb6.
inline bool LooksLikeTemporalAaCb6Layout(const void* data, uint32_t copyBytes) noexcept
{
    if (!data || copyBytes < kTlsSmallCbBytes)
        return false;
    const auto* b = static_cast<const uint8_t*>(data);
    float fullW = 0.0f, fullH = 0.0f, lowW = 0.0f, lowH = 0.0f;
    std::memcpy(&fullW, b + 16, sizeof(float));
    std::memcpy(&fullH, b + 20, sizeof(float));
    std::memcpy(&lowW, b + 32, sizeof(float));
    std::memcpy(&lowH, b + 36, sizeof(float));
    if (!std::isfinite(fullW) || !std::isfinite(fullH) ||
        !std::isfinite(lowW) || !std::isfinite(lowH))
    {
        return false;
    }
    if (fullW < 64.0f || fullW > 16384.0f || fullH < 64.0f || fullH > 16384.0f)
        return false;
    if (lowW < 32.0f || lowW > fullW + 1.0f || lowH < 32.0f || lowH > fullH + 1.0f)
        return false;
    if (std::abs(fullW - std::round(fullW)) > 0.01f ||
        std::abs(fullH - std::round(fullH)) > 0.01f)
    {
        return false;
    }
    return true;
}

inline bool LooksLikeValidTemporalAaCb6(const void* data, uint32_t copyBytes) noexcept
{
    if (!LooksLikeTemporalAaCb6Layout(data, copyBytes))
        return false;
    const auto* b = static_cast<const uint8_t*>(data);
    float jitterX = 0.0f, jitterY = 0.0f;
    std::memcpy(&jitterX, b + 48, sizeof(float));
    std::memcpy(&jitterY, b + 52, sizeof(float));
    return IsJitterValid(jitterX, jitterY);
}

inline size_t PointerShard(const void* ptr)
{
    const uintptr_t v = reinterpret_cast<uintptr_t>(ptr);
    return ((v >> 4) ^ (v >> 11) ^ (v >> 18)) & (kCbShardCount - 1);
}

inline size_t PointerCacheIdx(const void* ptr)
{
    const uintptr_t v = reinterpret_cast<uintptr_t>(ptr);
    return ((v >> 4) ^ (v >> 12)) & (kTlsLookupCacheSize - 1);
}

class TrackedCbEntry;

struct TrackedCbShard
{
    SRWLOCK lock = SRWLOCK_INIT;
    std::vector<TrackedCbEntry*> entries;
};

std::array<TrackedCbShard, kCbShardCount>& CbShards()
{
    // Intentionally heap-allocated so D3D11 buffer teardown during process exit never hits a destroyed global.
    static auto* shards = new std::array<TrackedCbShard, kCbShardCount>();
    return *shards;
}

std::atomic<uint64_t> g_nextTrackedCbId{1};
// Incremented ONLY when a tracked CB is created or destroyed -> invalidates thread-local lookup caches.
std::atomic<uint64_t> g_cbRegistryVersion{1};
// Monotonic epoch incremented only on valid TemporalAA_cbuffer (cb6) updates (~1/frame) for cross-thread freshness.
std::atomic<uint64_t> g_temporalCb6WriteEpoch{0};
std::atomic<float> g_lastCapturedJitterX{0.0f};
std::atomic<float> g_lastCapturedJitterY{0.0f};

class TrackedCbEntry final : public RefCountedIUnknown<TrackedCbEntry>
{
    friend class RefCountedIUnknown<TrackedCbEntry>;

public:
    TrackedCbEntry(ID3D11Resource* resourceKey, uint32_t fullBytes, uint32_t copyLen)
        : id(g_nextTrackedCbId.fetch_add(1, std::memory_order_relaxed)),
          key(resourceKey),
          fullByteWidth(fullBytes),
          copyBytes(copyLen)
    {
    }

    const uint64_t id;
    ID3D11Resource* const key;
    const uint32_t fullByteWidth;
    const uint32_t copyBytes;
    SRWLOCK dataLock = SRWLOCK_INIT;
    std::atomic<bool> hasData{false};
    uint8_t bytes[kMaxTrackedCbBytes]{};
    // Dedicated cross-thread fallback for verified TemporalAA_cbuffer (cb6) writes:
    // never overwritten by unrelated 128-byte CBs that reuse the same dynamic ID3D11Buffer*.
    std::atomic<bool> hasTemporalCb6{false};
    std::atomic<uint64_t> temporalCb6Epoch{0};
    uint8_t temporalCb6Bytes[kTlsSmallCbBytes]{};

private:
    ~TrackedCbEntry()
    {
        TrackedCbShard& shard = CbShards()[PointerShard(key)];
        AcquireSRWLockExclusive(&shard.lock);
        for (size_t i = 0; i < shard.entries.size(); ++i)
        {
            if (shard.entries[i] == this)
            {
                shard.entries[i] = shard.entries.back();
                shard.entries.pop_back();
                break;
            }
        }
        ReleaseSRWLockExclusive(&shard.lock);
        g_cbRegistryVersion.fetch_add(1, std::memory_order_release);
    }
};

// Direct-mapped thread-local lookup cache: eliminates SRWLOCK & atomic AddRef/Release on Map/Unmap!
struct TlsCbLookupEntry
{
    ID3D11Resource* resource{};
    uint64_t entryId{};
    uint32_t fullByteWidth{};
    uint32_t copyBytes{}; // 0 = confirmed NOT a tracked CB
};

// Compact 4-way set-associative tag set: fits in ONE 64-byte cache line (O(1) lookup without
// striding across snapshot payload arrays).
struct alignas(64) TlsCbTagSet
{
    uint64_t ids[kTlsCbCacheWays]{};
    uint32_t copyBytes[kTlsCbCacheWays]{};
    uint8_t nextVictim{0};
};
static_assert(sizeof(TlsCbTagSet) == 64);

struct MappedShadowSlot
{
    ID3D11Resource* resource{};
    void* realWcPtr{};
    uint64_t entryId{};
    uint32_t fullByteWidth{};
    uint32_t copyBytes{};
    bool isImmediate{};
    bool inUse{};
    alignas(64) uint8_t shadowBuf[kMaxShadowCbBytes]{};
};

struct ThreadCbState
{
    uint64_t registryVersion{0};
    std::array<TlsCbLookupEntry, kTlsLookupCacheSize> lookup{};
    // Split TLS snapshot caches by CB size:
    // - small (128B, cb6): 32 sets x 4 ways = 128 slots (~16 KB). Completely isolated from cb2/cb4!
    // - large (256B/1232B, cb4/cb2): 32 sets x 4 ways = 128 slots (~154 KB).
    std::array<TlsCbTagSet, kTlsSmallCbCacheSets> smallSnapshotTags{};
    std::array<std::array<uint8_t, kTlsSmallCbBytes>, kTlsSmallCbCacheSlots> smallSnapshotPayloads{};
    std::array<TlsCbTagSet, kTlsLargeCbCacheSets> largeSnapshotTags{};
    std::array<std::array<uint8_t, kMaxTrackedCbBytes>, kTlsLargeCbCacheSlots> largeSnapshotPayloads{};
    // Pinned 1-slot per-thread TemporalAA_cbuffer snapshot: protects cb6 even against 128B set collisions.
    uint64_t lastTemporalCb6EntryId{0};
    uint64_t lastTemporalCb6Epoch{0};
    std::array<uint8_t, kTlsSmallCbBytes> lastTemporalCb6Bytes{};
    std::array<MappedShadowSlot, kMaxNestedMappedCbs> mappedSlots{};
};

// Kept outside ThreadCbState so UnmapTag rejects non-tracked Unmaps in a single
// TLS check without calling TlsCb() or touching ThreadCbState's dynamic init guard.
thread_local uint32_t t_activeMappedCount = 0;

inline size_t HashSmallCbEntrySet(uint64_t entryId) noexcept
{
    return static_cast<size_t>((entryId ^ (entryId >> 7)) & (kTlsSmallCbCacheSets - 1));
}

inline size_t HashLargeCbEntrySet(uint64_t entryId) noexcept
{
    return static_cast<size_t>((entryId ^ (entryId >> 7)) & (kTlsLargeCbCacheSets - 1));
}

ThreadCbState& TlsCb()
{
    thread_local ThreadCbState state;
    return state;
}

TrackedCbEntry* FindAndAddRefTrackedCbSlow(ID3D11Resource* resource)
{
    if (!resource)
        return nullptr;
    TrackedCbShard& shard = CbShards()[PointerShard(resource)];
    AcquireSRWLockShared(&shard.lock);
    TrackedCbEntry* found = nullptr;
    for (TrackedCbEntry* candidate : shard.entries)
    {
        if (candidate->key == resource)
        {
            if (candidate->TryAddRef())
                found = candidate;
            break;
        }
    }
    ReleaseSRWLockShared(&shard.lock);
    return found;
}

inline bool LookupTrackedCbFast(
    ThreadCbState& tls,
    ID3D11Resource* resource,
    uint64_t& outEntryId,
    uint32_t& outFullBytes,
    uint32_t& outCopyBytes)
{
    const uint64_t ver = g_cbRegistryVersion.load(std::memory_order_acquire);
    if (tls.registryVersion != ver)
    {
        tls.lookup.fill(TlsCbLookupEntry{});
        tls.registryVersion = ver;
    }

    TlsCbLookupEntry& slot = tls.lookup[PointerCacheIdx(resource)];
    if (slot.resource == resource)
    {
        if (slot.copyBytes == 0)
            return false;
        outEntryId = slot.entryId;
        outFullBytes = slot.fullByteWidth;
        outCopyBytes = slot.copyBytes;
        return true;
    }

    // Cache miss: query shard once and cache both positive and negative results.
    TrackedCbShard& shard = CbShards()[PointerShard(resource)];
    AcquireSRWLockShared(&shard.lock);
    uint64_t foundId = 0;
    uint32_t foundFull = 0;
    uint32_t foundCopy = 0;
    for (TrackedCbEntry* candidate : shard.entries)
    {
        if (candidate->key == resource)
        {
            foundId = candidate->id;
            foundFull = candidate->fullByteWidth;
            foundCopy = candidate->copyBytes;
            break;
        }
    }
    ReleaseSRWLockShared(&shard.lock);

    slot.resource = resource;
    slot.entryId = foundId;
    slot.fullByteWidth = foundFull;
    slot.copyBytes = foundCopy;

    if (foundCopy == 0)
        return false;
    outEntryId = foundId;
    outFullBytes = foundFull;
    outCopyBytes = foundCopy;
    return true;
}

inline void RecordTlsCbSnapshot(
    ThreadCbState& tls, uint64_t entryId, const void* cachedSrcData, uint32_t copyBytes)
{
    if (copyBytes <= kTlsSmallCbBytes)
    {
        const size_t setIdx = HashSmallCbEntrySet(entryId);
        TlsCbTagSet& tagSet = tls.smallSnapshotTags[setIdx];
        size_t way = kTlsCbCacheWays;
        for (size_t w = 0; w < kTlsCbCacheWays; ++w)
        {
            if (tagSet.ids[w] == entryId)
            {
                way = w;
                break;
            }
        }
        if (way == kTlsCbCacheWays)
        {
            way = static_cast<size_t>(tagSet.nextVictim++ & (kTlsCbCacheWays - 1));
            tagSet.ids[way] = entryId;
        }
        tagSet.copyBytes[way] = copyBytes;
        std::memcpy(
            tls.smallSnapshotPayloads[setIdx * kTlsCbCacheWays + way].data(),
            cachedSrcData, copyBytes);

        if (LooksLikeTemporalAaCb6Layout(cachedSrcData, copyBytes))
        {
            tls.lastTemporalCb6EntryId = entryId;
            tls.lastTemporalCb6Epoch = g_temporalCb6WriteEpoch.load(std::memory_order_acquire);
            std::memcpy(tls.lastTemporalCb6Bytes.data(), cachedSrcData, kTlsSmallCbBytes);
        }
        return;
    }

    const size_t setIdx = HashLargeCbEntrySet(entryId);
    TlsCbTagSet& tagSet = tls.largeSnapshotTags[setIdx];
    size_t way = kTlsCbCacheWays;
    for (size_t w = 0; w < kTlsCbCacheWays; ++w)
    {
        if (tagSet.ids[w] == entryId)
        {
            way = w;
            break;
        }
    }
    if (way == kTlsCbCacheWays)
    {
        way = static_cast<size_t>(tagSet.nextVictim++ & (kTlsCbCacheWays - 1));
        tagSet.ids[way] = entryId;
    }
    tagSet.copyBytes[way] = copyBytes;
    std::memcpy(
        tls.largeSnapshotPayloads[setIdx * kTlsCbCacheWays + way].data(),
        cachedSrcData, copyBytes);
}

void RecordSharedEntrySnapshot(ID3D11Resource* resource, const void* cachedSrcData, uint32_t copyBytes)
{
    TrackedCbEntry* entry = FindAndAddRefTrackedCbSlow(resource);
    if (!entry)
        return;
    AcquireSRWLockExclusive(&entry->dataLock);
    std::memcpy(entry->bytes, cachedSrcData, std::min(copyBytes, entry->copyBytes));
    entry->hasData.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&entry->dataLock);
    entry->Release();
}

void RecordSharedTemporalCb6Snapshot(
    ThreadCbState& tls, ID3D11Resource* resource, const void* cachedSrcData)
{
    TrackedCbEntry* entry = FindAndAddRefTrackedCbSlow(resource);
    if (!entry)
        return;
    const uint64_t epoch = g_temporalCb6WriteEpoch.fetch_add(1, std::memory_order_acq_rel) + 1;
    tls.lastTemporalCb6Epoch = epoch;
    AcquireSRWLockExclusive(&entry->dataLock);
    std::memcpy(entry->temporalCb6Bytes, cachedSrcData, kTlsSmallCbBytes);
    entry->temporalCb6Epoch.store(epoch, std::memory_order_release);
    entry->hasTemporalCb6.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&entry->dataLock);
    entry->Release();
}

void RegisterTrackedConstantBuffer(
    ID3D11Buffer* buffer, UINT byteWidth, const void* initialData)
{
    const uint32_t copyBytes = ComputeTrackedCbCopyBytes(byteWidth);
    if (!buffer || copyBytes == 0)
        return;

    ID3D11Resource* resKey = static_cast<ID3D11Resource*>(buffer);
    auto* entry = new (std::nothrow) TrackedCbEntry(resKey, byteWidth, copyBytes);
    if (!entry)
        return;

    if (initialData)
    {
        std::memcpy(entry->bytes, initialData, copyBytes);
        entry->hasData.store(true, std::memory_order_release);
        if (copyBytes == kTlsSmallCbBytes && LooksLikeValidTemporalAaCb6(initialData, copyBytes))
        {
            const uint64_t epoch = g_temporalCb6WriteEpoch.fetch_add(1, std::memory_order_acq_rel) + 1;
            std::memcpy(entry->temporalCb6Bytes, initialData, kTlsSmallCbBytes);
            entry->temporalCb6Epoch.store(epoch, std::memory_order_release);
            entry->hasTemporalCb6.store(true, std::memory_order_release);
        }
    }

    {
        TrackedCbShard& shard = CbShards()[PointerShard(resKey)];
        AcquireSRWLockExclusive(&shard.lock);
        shard.entries.push_back(entry);
        ReleaseSRWLockExclusive(&shard.lock);
    }
    g_cbRegistryVersion.fetch_add(1, std::memory_order_release);

    const HRESULT hr = buffer->SetPrivateDataInterface(kTrackedCbGuid, entry);
    entry->Release();
    (void)hr;
}

bool ReadTrackedConstantBuffer(
    ID3D11Buffer* buffer,
    uint8_t* dstBytes,
    UINT requiredSize,
    UINT& outCopiedSize,
    const char* cbName,
    std::string& reasonOut,
    bool preferTemporalCb6 = false)
{
    outCopiedSize = 0;
    if (!buffer)
    {
        reasonOut = std::string(cbName) + "_unbound";
        return false;
    }

    ID3D11Resource* res = static_cast<ID3D11Resource*>(buffer);
    ThreadCbState& tls = TlsCb();
    uint64_t entryId = 0;
    uint32_t fullBytes = 0;
    uint32_t copyBytes = 0;
    if (!LookupTrackedCbFast(tls, res, entryId, fullBytes, copyBytes))
    {
        D3D11_BUFFER_DESC desc{};
        buffer->GetDesc(&desc);
        reasonOut = std::string(cbName) + "_not_tracked(byteWidth=" + std::to_string(desc.ByteWidth) + ")";
        return false;
    }

    if (copyBytes < requiredSize)
    {
        reasonOut = std::string(cbName) + "_size_too_small(tracked=" + std::to_string(copyBytes) +
            ",req=" + std::to_string(requiredSize) + ")";
        return false;
    }

    // 1. Fast path: split TLS caches by size (128B small cache vs 256B/1232B large cache).
    if (copyBytes <= kTlsSmallCbBytes)
    {
        const uint8_t* tlsHitPtr = nullptr;
        uint32_t tlsHitBytes = 0;
        const size_t setIdx = HashSmallCbEntrySet(entryId);
        const TlsCbTagSet& tagSet = tls.smallSnapshotTags[setIdx];
        for (size_t w = 0; w < kTlsCbCacheWays; ++w)
        {
            if (tagSet.ids[w] == entryId && tagSet.copyBytes[w] >= requiredSize)
            {
                tlsHitPtr = tls.smallSnapshotPayloads[setIdx * kTlsCbCacheWays + w].data();
                tlsHitBytes = tagSet.copyBytes[w];
                break;
            }
        }

        if (!preferTemporalCb6)
        {
            if (tlsHitPtr)
            {
                std::memcpy(dstBytes, tlsHitPtr, tlsHitBytes);
                outCopiedSize = tlsHitBytes;
                return true;
            }
        }
        else
        {
            const bool tlsHitLooksLikeTaa =
                tlsHitPtr && LooksLikeTemporalAaCb6Layout(tlsHitPtr, tlsHitBytes);
            const uint8_t* pinnedTaaPtr =
                (tls.lastTemporalCb6EntryId == entryId && kTlsSmallCbBytes >= requiredSize)
                ? tls.lastTemporalCb6Bytes.data()
                : nullptr;
            const uint8_t* localTaaPtr = tlsHitLooksLikeTaa ? tlsHitPtr : pinnedTaaPtr;
            const uint32_t localTaaBytes = tlsHitLooksLikeTaa ? tlsHitBytes : static_cast<uint32_t>(kTlsSmallCbBytes);

            const uint64_t globalEpoch = g_temporalCb6WriteEpoch.load(std::memory_order_acquire);
            const bool maybeNewerCrossThread =
                (globalEpoch != 0 && tls.lastTemporalCb6Epoch < globalEpoch);

            // Fast zero-lock return when this thread holds the latest TemporalAA_cbuffer snapshot.
            if (localTaaPtr && !maybeNewerCrossThread)
            {
                std::memcpy(dstBytes, localTaaPtr, localTaaBytes);
                outCopiedSize = localTaaBytes;
                return true;
            }

            // Cross-thread fallback: prefer dedicated verified TemporalAA_cbuffer slot on TrackedCbEntry
            // so foreign 128-byte CBs from other worker threads cannot corrupt jitter.
            TrackedCbEntry* entry = FindAndAddRefTrackedCbSlow(res);
            if (entry)
            {
                if (entry->hasTemporalCb6.load(std::memory_order_acquire))
                {
                    const uint64_t sharedEpoch = entry->temporalCb6Epoch.load(std::memory_order_acquire);
                    if (!localTaaPtr || sharedEpoch > tls.lastTemporalCb6Epoch)
                    {
                        AcquireSRWLockShared(&entry->dataLock);
                        std::memcpy(dstBytes, entry->temporalCb6Bytes, kTlsSmallCbBytes);
                        ReleaseSRWLockShared(&entry->dataLock);
                        outCopiedSize = static_cast<UINT>(kTlsSmallCbBytes);
                        entry->Release();
                        return outCopiedSize >= requiredSize;
                    }
                }
                if (localTaaPtr)
                {
                    std::memcpy(dstBytes, localTaaPtr, localTaaBytes);
                    outCopiedSize = localTaaBytes;
                    entry->Release();
                    return true;
                }
                if (tlsHitPtr)
                {
                    std::memcpy(dstBytes, tlsHitPtr, tlsHitBytes);
                    outCopiedSize = tlsHitBytes;
                    entry->Release();
                    return true;
                }
                if (!entry->hasData.load(std::memory_order_acquire))
                {
                    reasonOut = std::string(cbName) + "_no_data_written_yet(byteWidth=" +
                        std::to_string(entry->fullByteWidth) + ")";
                    entry->Release();
                    return false;
                }
                AcquireSRWLockShared(&entry->dataLock);
                std::memcpy(dstBytes, entry->bytes, entry->copyBytes);
                outCopiedSize = entry->copyBytes;
                ReleaseSRWLockShared(&entry->dataLock);
                entry->Release();
                return outCopiedSize >= requiredSize;
            }
            if (localTaaPtr)
            {
                std::memcpy(dstBytes, localTaaPtr, localTaaBytes);
                outCopiedSize = localTaaBytes;
                return true;
            }
            if (tlsHitPtr)
            {
                std::memcpy(dstBytes, tlsHitPtr, tlsHitBytes);
                outCopiedSize = tlsHitBytes;
                return true;
            }
            reasonOut = std::string(cbName) + "_entry_vanished";
            return false;
        }
    }
    else
    {
        const size_t setIdx = HashLargeCbEntrySet(entryId);
        const TlsCbTagSet& tagSet = tls.largeSnapshotTags[setIdx];
        for (size_t w = 0; w < kTlsCbCacheWays; ++w)
        {
            if (tagSet.ids[w] == entryId && tagSet.copyBytes[w] >= requiredSize)
            {
                const uint32_t copied = tagSet.copyBytes[w];
                std::memcpy(dstBytes, tls.largeSnapshotPayloads[setIdx * kTlsCbCacheWays + w].data(), copied);
                outCopiedSize = copied;
                return true;
            }
        }
    }

    // 2. Fallback: cross-thread read (e.g., DEFAULT cb4 updated via UpdateSubresource on immediate context).
    TrackedCbEntry* entry = FindAndAddRefTrackedCbSlow(res);
    if (!entry)
    {
        reasonOut = std::string(cbName) + "_entry_vanished";
        return false;
    }
    if (!entry->hasData.load(std::memory_order_acquire))
    {
        reasonOut = std::string(cbName) + "_no_data_written_yet(byteWidth=" +
            std::to_string(entry->fullByteWidth) + ")";
        entry->Release();
        return false;
    }
    AcquireSRWLockShared(&entry->dataLock);
    std::memcpy(dstBytes, entry->bytes, entry->copyBytes);
    outCopiedSize = entry->copyBytes;
    ReleaseSRWLockShared(&entry->dataLock);
    entry->Release();
    return outCopiedSize >= requiredSize;
}

// --- Fast lock-free TemporalAA pixel shader pointer set ---
inline size_t HashTemporalPs(uintptr_t addr)
{
    return ((addr >> 4) ^ (addr >> 13) ^ (addr >> 22)) & (kTemporalPsSetSize - 1);
}

void RegisterTemporalShaderPointer(ID3D11PixelShader* ps)
{
    if (!ps)
        return;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ps);
    const size_t start = HashTemporalPs(addr);
    for (size_t i = 0; i < kTemporalPsSetSize; ++i)
    {
        const size_t idx = (start + i) & (kTemporalPsSetSize - 1);
        uintptr_t expected = 0;
        if (g_temporalPsPtrs[idx].compare_exchange_strong(
                expected, addr, std::memory_order_release, std::memory_order_relaxed) ||
            expected == addr)
        {
            return;
        }
    }
    g_temporalPsOverflow.fetch_add(1, std::memory_order_relaxed);
}

inline bool IsPossibleTemporalShaderFast(ID3D11PixelShader* ps)
{
    if (g_temporalPsOverflow.load(std::memory_order_relaxed) != 0)
        return true;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ps);
    const size_t start = HashTemporalPs(addr);
    for (size_t i = 0; i < kTemporalPsSetSize; ++i)
    {
        const uintptr_t val =
            g_temporalPsPtrs[(start + i) & (kTemporalPsSetSize - 1)].load(std::memory_order_relaxed);
        if (val == 0)
            return false;
        if (val == addr)
            return true;
    }
    return false;
}

// --- Fast lock-free UICompositing pixel shader pointer set ---
inline size_t HashUiCompPs(uintptr_t addr)
{
    return ((addr >> 4) ^ (addr >> 13) ^ (addr >> 21)) & (kUiCompPsSetSize - 1);
}

void RegisterUiCompShaderPointer(ID3D11PixelShader* ps, uint32_t uiIndex)
{
    if (!ps)
        return;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ps);
    const size_t start = HashUiCompPs(addr);
    for (size_t i = 0; i < kUiCompPsSetSize; ++i)
    {
        const size_t idx = (start + i) & (kUiCompPsSetSize - 1);
        uintptr_t expected = 0;
        if (g_uiCompPsPtrs[idx].compare_exchange_strong(
                expected, addr, std::memory_order_release, std::memory_order_relaxed) ||
            expected == addr)
        {
            g_uiCompPsIndices[idx].store(uiIndex > 0 ? uiIndex : 1u, std::memory_order_release);
            return;
        }
    }
    g_uiCompPsOverflow.fetch_add(1, std::memory_order_relaxed);
}

inline uint32_t LookupUiCompShaderIndexFast(ID3D11PixelShader* ps)
{
    if (!ps || g_uiCompShaderCount.load(std::memory_order_relaxed) == 0)
        return 0;
    if (g_uiCompPsOverflow.load(std::memory_order_relaxed) != 0)
        return UINT32_MAX;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ps);
    const size_t start = HashUiCompPs(addr);
    for (size_t i = 0; i < kUiCompPsSetSize; ++i)
    {
        const size_t slot = (start + i) & (kUiCompPsSetSize - 1);
        const uintptr_t val = g_uiCompPsPtrs[slot].load(std::memory_order_relaxed);
        if (val == 0)
            return 0;
        if (val == addr)
        {
            const uint32_t idx = g_uiCompPsIndices[slot].load(std::memory_order_acquire);
            return idx > 0 ? idx : 1u;
        }
    }
    return 0;
}

// --- Fast lock-free OutlineParams pixel shader pointer set ---
inline size_t HashOutlinePs(uintptr_t addr)
{
    return ((addr >> 4) ^ (addr >> 13) ^ (addr >> 21)) & (kOutlinePsSetSize - 1);
}

void RegisterOutlineShaderPointer(ID3D11PixelShader* ps)
{
    if (!ps)
        return;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ps);
    const size_t start = HashOutlinePs(addr);
    for (size_t i = 0; i < kOutlinePsSetSize; ++i)
    {
        const size_t idx = (start + i) & (kOutlinePsSetSize - 1);
        uintptr_t expected = 0;
        if (g_outlinePsPtrs[idx].compare_exchange_strong(
                expected, addr, std::memory_order_release, std::memory_order_relaxed) ||
            expected == addr)
        {
            return;
        }
    }
    g_outlinePsOverflow.fetch_add(1, std::memory_order_relaxed);
}

inline bool IsOutlineShaderFast(ID3D11PixelShader* ps)
{
    if (!ps || g_outlineShaderCount.load(std::memory_order_relaxed) == 0)
        return false;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ps);
    const size_t start = HashOutlinePs(addr);
    for (size_t i = 0; i < kOutlinePsSetSize; ++i)
    {
        const uintptr_t val =
            g_outlinePsPtrs[(start + i) & (kOutlinePsSetSize - 1)].load(std::memory_order_relaxed);
        if (val == 0)
            break;
        if (val == addr)
            return true;
    }
    if (g_outlinePsOverflow.load(std::memory_order_relaxed) != 0)
    {
        ScopedInternalCall internalGuard;
        uint32_t marker = 0;
        UINT sz = sizeof(marker);
        if (SUCCEEDED(ps->GetPrivateData(kOutlineShaderGuid, &sz, &marker)) &&
            sz == sizeof(marker) && marker == 1u)
        {
            return true;
        }
    }
    return false;
}

// --- Fast active TAA command list filter (ring fallback prevents slot-0 starvation) ---
void RegisterPendingTaaCommandList(ID3D11CommandList* cmdList)
{
    if (!cmdList)
        return;
    for (auto& slot : g_pendingTaaCmdLists)
    {
        ID3D11CommandList* expected = nullptr;
        if (slot.compare_exchange_strong(expected, cmdList, std::memory_order_release, std::memory_order_relaxed))
        {
            g_pendingTaaCmdListCount.fetch_add(1, std::memory_order_release);
            return;
        }
    }
    const uint32_t ringSlot =
        g_pendingTaaCmdListWriteIdx.fetch_add(1, std::memory_order_relaxed) & (kPendingCmdListCacheSize - 1);
    ID3D11CommandList* prev =
        g_pendingTaaCmdLists[ringSlot].exchange(cmdList, std::memory_order_acq_rel);
    if (prev == nullptr)
        g_pendingTaaCmdListCount.fetch_add(1, std::memory_order_release);
}

inline bool ConsumePendingTaaCommandList(ID3D11CommandList* cmdList)
{
    if (!cmdList || g_pendingTaaCmdListCount.load(std::memory_order_acquire) == 0)
        return false;
    for (auto& slot : g_pendingTaaCmdLists)
    {
        ID3D11CommandList* cur = slot.load(std::memory_order_acquire);
        if (cur == cmdList)
        {
            if (slot.compare_exchange_strong(cur, nullptr, std::memory_order_acq_rel, std::memory_order_relaxed))
            {
                SaturatingDecrement(g_pendingTaaCmdListCount);
                return true;
            }
        }
    }
    return false;
}

std::string DescribeAddressModule(void* addr, bool* isGameExeOut = nullptr)
{
    if (isGameExeOut)
        *isGameExeOut = false;
    if (!addr)
        return "null";

    HMODULE mod{};
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<LPCWSTR>(addr),
            &mod) ||
        !mod)
    {
        return "unknown@" + FormatHex(reinterpret_cast<uintptr_t>(addr), 16);
    }

    if (isGameExeOut)
    {
        HMODULE exeMod = GetModuleHandleW(nullptr);
        *isGameExeOut = (exeMod != nullptr && mod == exeMod);
    }

    std::array<wchar_t, MAX_PATH> path{};
    const DWORD len = GetModuleFileNameW(mod, path.data(), static_cast<DWORD>(path.size()));
    std::wstring name = (len && len < path.size()) ? std::wstring(path.data(), len) : L"?";
    const size_t slash = name.find_last_of(L"\\/");
    if (slash != std::wstring::npos)
        name = name.substr(slash + 1);

    const uintptr_t rva = reinterpret_cast<uintptr_t>(addr) - reinterpret_cast<uintptr_t>(mod);
    return Utf8FromWide(name) + "+" + FormatHex(rva);
}

const char* DriverTypeName(D3D_DRIVER_TYPE type)
{
    switch (type)
    {
    case D3D_DRIVER_TYPE_UNKNOWN: return "UNKNOWN";
    case D3D_DRIVER_TYPE_HARDWARE: return "HARDWARE";
    case D3D_DRIVER_TYPE_REFERENCE: return "REFERENCE";
    case D3D_DRIVER_TYPE_NULL: return "NULL";
    case D3D_DRIVER_TYPE_SOFTWARE: return "SOFTWARE";
    case D3D_DRIVER_TYPE_WARP: return "WARP";
    default: return "OTHER";
    }
}

bool IsSoftwareDriverType(D3D_DRIVER_TYPE type)
{
    return type == D3D_DRIVER_TYPE_WARP || type == D3D_DRIVER_TYPE_REFERENCE ||
        type == D3D_DRIVER_TYPE_NULL || type == D3D_DRIVER_TYPE_SOFTWARE;
}

bool IsOwnedBySelfModule(void* target)
{
    if (!g_selfModule || !target)
        return false;
    HMODULE mod{};
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<LPCWSTR>(target),
            &mod))
    {
        return mod == g_selfModule;
    }
    return false;
}

bool IsExecutableAddress(void* target)
{
    MEMORY_BASIC_INFORMATION mbi{};
    if (!target || !VirtualQuery(target, &mbi, sizeof(mbi)))
        return false;
    constexpr DWORD kExecMask =
        PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (mbi.State == MEM_COMMIT) && ((mbi.Protect & kExecMask) != 0);
}

// Overlay-proof multi-slot MinHook detour pool with zero hot-path overhead:
// originals_ is constant-initialized inline static (no MSVC _Init_thread_header guard on every call).
template <typename Tag, typename Fn, size_t MaxSlots = 8>
class MultiDetour;

template <typename Tag, typename Ret, typename... Args, size_t MaxSlots>
class MultiDetour<Tag, Ret(STDMETHODCALLTYPE*)(Args...), MaxSlots>
{
public:
    using Fn = Ret(STDMETHODCALLTYPE*)(Args...);

    static bool EnsureDetoured(void* target, const char* name, size_t slotIndex)
    {
        return Instance().EnsureImpl(target, name, slotIndex);
    }

    static void DisableAll()
    {
        Instance().DisableAllImpl();
    }

private:
    inline static std::array<std::atomic<Fn>, MaxSlots> s_originals_{};

    static MultiDetour& Instance()
    {
        static MultiDetour instance;
        return instance;
    }

    template <size_t Idx>
    static Ret STDMETHODCALLTYPE Thunk(Args... args)
    {
        Fn orig = s_originals_[Idx].load(std::memory_order_relaxed);
        return Tag::Handle(orig, args...);
    }

    template <size_t... Is>
    static std::array<void*, MaxSlots> BuildThunkArray(std::index_sequence<Is...>)
    {
        return {reinterpret_cast<void*>(&Thunk<Is>)...};
    }

    static const std::array<void*, MaxSlots>& Thunks()
    {
        static const std::array<void*, MaxSlots> table =
            BuildThunkArray(std::make_index_sequence<MaxSlots>{});
        return table;
    }

    bool ContainsTargetFast(void* target) const
    {
        const size_t n = count_.load(std::memory_order_acquire);
        for (size_t i = 0; i < n; ++i)
        {
            if (targets_[i].load(std::memory_order_relaxed) == target)
                return true;
        }
        const auto& thunks = Thunks();
        for (void* thunk : thunks)
        {
            if (thunk == target)
                return true;
        }
        return false;
    }

    bool EnsureImpl(void* target, const char* name, size_t slotIndex)
    {
        if (!target)
            return false;
        if (ContainsTargetFast(target))
            return true;

        std::lock_guard<std::mutex> lock(mutex_);
        if (ContainsTargetFast(target))
            return true;

        for (void* skipped : skipped_)
        {
            if (skipped == target)
                return false;
        }

        if (IsOwnedBySelfModule(target) || !IsExecutableAddress(target))
        {
            skipped_.push_back(target);
            LogWarn(std::string("DETOUR_SKIPPED method=") + name + " slot=" +
                    std::to_string(slotIndex) + " reason=non-exec-or-self target=" +
                    DescribeAddressModule(target));
            return false;
        }

        const size_t idx = count_.load(std::memory_order_relaxed);
        if (idx >= MaxSlots)
        {
            skipped_.push_back(target);
            LogWarn(std::string("DETOUR_SKIPPED method=") + name + " slot=" +
                    std::to_string(slotIndex) + " reason=pool-exhausted target=" +
                    DescribeAddressModule(target));
            return false;
        }

        void* thunk = Thunks()[idx];
        Fn orig{};
        const MH_STATUS createStatus =
            MH_CreateHook(target, thunk, reinterpret_cast<void**>(&orig));
        if (createStatus == MH_ERROR_ALREADY_CREATED)
        {
            skipped_.push_back(target);
            LogWarn(std::string("DETOUR_ALREADY_HOOKED method=") + name + " slot=" +
                    std::to_string(slotIndex) + " target=" + DescribeAddressModule(target));
            return false;
        }
        if (createStatus != MH_OK || !orig)
        {
            skipped_.push_back(target);
            LogError(std::string("DETOUR_CREATE_FAILED method=") + name + " slot=" +
                     std::to_string(slotIndex) + " status=" +
                     std::to_string(static_cast<int>(createStatus)) + " target=" +
                     DescribeAddressModule(target));
            return false;
        }

        s_originals_[idx].store(orig, std::memory_order_release);
        targets_[idx].store(target, std::memory_order_release);
        count_.store(idx + 1, std::memory_order_release);

        const MH_STATUS enableStatus = MH_EnableHook(target);
        if (enableStatus != MH_OK)
        {
            LogError(std::string("DETOUR_ENABLE_FAILED method=") + name + " slot=" +
                     std::to_string(slotIndex) + " status=" +
                     std::to_string(static_cast<int>(enableStatus)));
            return false;
        }

        std::ostringstream line;
        line << "DETOUR_ENABLED method=" << name << " slot=" << slotIndex << " pool=" << idx
             << " target=" << DescribeAddressModule(target)
             << " trampoline=" << reinterpret_cast<void*>(orig);
        LogInfo(line.str());
        return true;
    }

    void DisableAllImpl()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const size_t n = count_.load(std::memory_order_acquire);
        for (size_t i = 0; i < n; ++i)
        {
            void* target = targets_[i].load(std::memory_order_relaxed);
            if (target)
                MH_DisableHook(target);
        }
    }

    std::mutex mutex_;
    std::array<std::atomic<void*>, MaxSlots> targets_{};
    std::atomic<size_t> count_{};
    std::vector<void*> skipped_;
};

// --- Hook method signatures (minimal hot-path set: Draw for UICompositing swap + DrawInstancedIndirect for TAA) ---
using CreateBufferFn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D11Device*, const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**);
using CreatePixelShaderFn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
using CreateSamplerStateFn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D11Device*, const D3D11_SAMPLER_DESC*, ID3D11SamplerState**);
using CreateDeferredContextFn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D11Device*, UINT, ID3D11DeviceContext**);
using GetImmediateContextFn = void(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11DeviceContext**);
using GetImmediateContext1Fn = void(STDMETHODCALLTYPE*)(ID3D11Device1*, ID3D11DeviceContext1**);
using CreateDeferredContext1Fn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D11Device1*, UINT, ID3D11DeviceContext1**);

using PSSetShaderFn = void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*, ID3D11PixelShader*, ID3D11ClassInstance* const*, UINT);
using DrawFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
using UnmapFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
using DrawInstancedIndirectFn = void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*, ID3D11Buffer*, UINT);
using UpdateSubresourceFn = void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);
using ExecuteCommandListFn = void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
using ClearStateFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*);
using FinishCommandListFn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*, BOOL, ID3D11CommandList**);

using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using CreateSwapChainForHwndFn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using SetFullscreenStateFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL, IDXGIOutput*);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

const char* SwapEffectName(DXGI_SWAP_EFFECT effect)
{
    switch (effect)
    {
    case DXGI_SWAP_EFFECT_DISCARD: return "DISCARD";
    case DXGI_SWAP_EFFECT_SEQUENTIAL: return "SEQUENTIAL";
    case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL: return "FLIP_SEQUENTIAL";
    case DXGI_SWAP_EFFECT_FLIP_DISCARD: return "FLIP_DISCARD";
    default: return "UNKNOWN";
    }
}

DXGI_FORMAT StripSrgbForFlipModel(DXGI_FORMAT fmt)
{
    if (fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    if (fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    return fmt;
}

bool QueryFactoryAllowTearing(IUnknown* factoryObj)
{
    if (!factoryObj)
        return false;
    ComPtr<IDXGIFactory5> factory5;
    if (FAILED(factoryObj->QueryInterface(IID_PPV_ARGS(&factory5))) || !factory5)
        return false;
    BOOL allowTearing = FALSE;
    const HRESULT hr = factory5->CheckFeatureSupport(
        DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing));
    return SUCCEEDED(hr) && allowTearing == TRUE;
}

using ExitProcessFn = decltype(&::ExitProcess);
using D3D11CreateDeviceFn = PFN_D3D11_CREATE_DEVICE;
using D3D11CreateDeviceAndSwapChainFn = PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN;

using D3DReflectFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, REFIID, void**);
using D3DDisassembleFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, UINT, LPCSTR, ID3DBlob**);

ExitProcessFn g_realExitProcess{};
D3D11CreateDeviceFn g_realD3D11CreateDevice{};
D3D11CreateDeviceAndSwapChainFn g_realD3D11CreateDeviceAndSwapChain{};

std::mutex g_d3dCompilerMutex;
HMODULE g_d3dCompiler{};
D3DReflectFn g_d3dReflect{};
D3DDisassembleFn g_d3dDisassemble{};
bool g_d3dCompilerTried{};

void EnsureD3DCompilerLoaded()
{
    std::lock_guard<std::mutex> lock(g_d3dCompilerMutex);
    if (g_d3dCompilerTried)
        return;
    g_d3dCompilerTried = true;
    g_d3dCompiler = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!g_d3dCompiler)
        g_d3dCompiler = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!g_d3dCompiler)
    {
        LogWarn("d3dcompiler_47.dll unavailable; DXBC reflection probe disabled");
        return;
    }
    g_d3dReflect = reinterpret_cast<D3DReflectFn>(GetProcAddress(g_d3dCompiler, "D3DReflect"));
    g_d3dDisassemble = reinterpret_cast<D3DDisassembleFn>(GetProcAddress(g_d3dCompiler, "D3DDisassemble"));
}

struct BCryptSha256Scope
{
    BCRYPT_ALG_HANDLE alg{};
    BCRYPT_HASH_HANDLE hash{};

    ~BCryptSha256Scope()
    {
        if (hash)
            BCryptDestroyHash(hash);
        if (alg)
            BCryptCloseAlgorithmProvider(alg, 0);
    }
};

bool ComputeSha256Digest(std::span<const uint8_t> payload, std::array<uint8_t, 32>& outDigest)
{
    BCryptSha256Scope ctx;
    if (BCryptOpenAlgorithmProvider(&ctx.alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
        return false;

    DWORD hashObjBytes = 0;
    DWORD cbWritten = 0;
    if (BCryptGetProperty(
            ctx.alg, BCRYPT_OBJECT_LENGTH,
            reinterpret_cast<PUCHAR>(&hashObjBytes), sizeof(hashObjBytes), &cbWritten, 0) < 0)
    {
        return false;
    }

    std::vector<uint8_t> hashObjStorage(hashObjBytes);
    if (BCryptCreateHash(
            ctx.alg, &ctx.hash, hashObjStorage.data(), hashObjBytes, nullptr, 0, 0) < 0)
    {
        return false;
    }

    constexpr size_t kMaxChunkBytes = 32u * 1024u * 1024u;
    size_t offset = 0;
    while (offset < payload.size())
    {
        const size_t step = std::min(payload.size() - offset, kMaxChunkBytes);
        auto* chunkPtr = const_cast<PUCHAR>(payload.data() + offset);
        if (BCryptHashData(ctx.hash, chunkPtr, static_cast<ULONG>(step), 0) < 0)
            return false;
        offset += step;
    }

    return BCryptFinishHash(
               ctx.hash, outDigest.data(), static_cast<ULONG>(outDigest.size()), 0) >= 0;
}

bool ByteBufferContains(std::span<const uint8_t> haystack, std::string_view needle)
{
    if (needle.empty() || haystack.size() < needle.size())
        return false;
    const std::string_view view(reinterpret_cast<const char*>(haystack.data()), haystack.size());
    return view.find(needle) != std::string_view::npos;
}

uint32_t ClassifyTemporalShader(const void* bytecode, size_t size)
{
    const std::span<const uint8_t> blob(static_cast<const uint8_t*>(bytecode), size);
    if (!ByteBufferContains(blob, "TemporalAA_"))
        return 0;

    uint32_t mask = TemporalSlotBit::Present;
    for (const auto& entry : kTemporalBindingTable)
    {
        if (ByteBufferContains(blob, entry.dxbcSymbol))
            mask |= entry.bit;
    }
    return mask;
}

bool DetectUiCompositingShader(const void* bytecode, size_t size)
{
    const std::span<const uint8_t> blob(static_cast<const uint8_t*>(bytecode), size);
    if (!ByteBufferContains(blob, "UICompositingParameters_texture0") ||
        !ByteBufferContains(blob, "UICompositingParameters_texture1"))
    {
        return false;
    }

    EnsureD3DCompilerLoaded();
    if (!g_d3dReflect)
        return true;

    ComPtr<ID3D11ShaderReflection> reflection;
    if (FAILED(g_d3dReflect(
            bytecode, size, __uuidof(ID3D11ShaderReflection),
            reinterpret_cast<void**>(reflection.GetAddressOf()))) ||
        !reflection)
    {
        return true;
    }

    D3D11_SHADER_DESC sdesc{};
    if (FAILED(reflection->GetDesc(&sdesc)))
        return true;

    bool hasTex0At85 = false;
    bool hasTex1At86 = false;
    for (UINT i = 0; i < sdesc.BoundResources; ++i)
    {
        D3D11_SHADER_INPUT_BIND_DESC bdesc{};
        if (FAILED(reflection->GetResourceBindingDesc(i, &bdesc)) || !bdesc.Name)
            continue;
        if (bdesc.Type == D3D_SIT_TEXTURE && bdesc.BindPoint == 85 &&
            std::strcmp(bdesc.Name, "UICompositingParameters_texture0") == 0)
        {
            hasTex0At85 = true;
        }
        else if (bdesc.Type == D3D_SIT_TEXTURE && bdesc.BindPoint == 86 &&
                 std::strcmp(bdesc.Name, "UICompositingParameters_texture1") == 0)
        {
            hasTex1At86 = true;
        }
    }
    return hasTex0At85 && hasTex1At86;
}

bool DetectOutlineShader(const void* bytecode, size_t size)
{
    const std::span<const uint8_t> blob(static_cast<const uint8_t*>(bytecode), size);
    return ByteBufferContains(blob, "OutlineParams_DepthSource") &&
           ByteBufferContains(blob, "OutlineParams_cbuffer");
}

std::string FormatTemporalFlags(uint32_t mask)
{
    std::string text;
    for (const auto& entry : kTemporalBindingTable)
    {
        if ((mask & entry.bit) == 0)
            continue;
        if (!text.empty())
            text.push_back(',');
        text.append(entry.shortTag);
    }
    return text;
}

bool DoesDxbcLineReadAlphaFromT86(const std::string& line)
{
    const size_t firstNonWs = line.find_first_not_of(" \t");
    if (firstNonWs == std::string::npos)
        return false;
    if (line.compare(firstNonWs, 4, "dcl_") == 0 ||
        line.compare(firstNonWs, 2, "//") == 0 ||
        line.compare(firstNonWs, 7, "resinfo") == 0)
    {
        return false;
    }

    const size_t t86Pos = line.find("t86");
    if (t86Pos == std::string::npos)
        return false;

    std::string srcSwizzle = "xyzw";
    if (t86Pos + 3 < line.size() && line[t86Pos + 3] == '.')
    {
        srcSwizzle.clear();
        for (size_t i = t86Pos + 4; i < line.size() && srcSwizzle.size() < 4; ++i)
        {
            const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(line[i])));
            if (c == 'x' || c == 'y' || c == 'z' || c == 'w' ||
                c == 'r' || c == 'g' || c == 'b' || c == 'a')
            {
                srcSwizzle.push_back(c);
            }
            else
            {
                break;
            }
        }
        if (srcSwizzle.empty())
            srcSwizzle = "xyzw";
    }

    std::array<bool, 4> destMask{true, true, true, true};
    size_t commaAfterDest = std::string::npos;
    {
        int parenDepth = 0;
        int bracketDepth = 0;
        for (size_t i = firstNonWs; i < line.size(); ++i)
        {
            const char ch = line[i];
            if (ch == '(') ++parenDepth;
            else if (ch == ')' && parenDepth > 0) --parenDepth;
            else if (ch == '[') ++bracketDepth;
            else if (ch == ']' && bracketDepth > 0) --bracketDepth;
            else if (ch == ',' && parenDepth == 0 && bracketDepth == 0)
            {
                commaAfterDest = i;
                break;
            }
        }
    }
    if (commaAfterDest != std::string::npos)
    {
        size_t destEnd = commaAfterDest;
        while (destEnd > firstNonWs && (line[destEnd - 1] == ' ' || line[destEnd - 1] == '\t'))
            --destEnd;
        size_t destStart = destEnd;
        while (destStart > firstNonWs && line[destStart - 1] != ' ' && line[destStart - 1] != '\t' &&
               line[destStart - 1] != ')')
        {
            --destStart;
        }
        const std::string destOp = line.substr(destStart, destEnd - destStart);
        const size_t dot = destOp.find('.');
        if (dot != std::string::npos)
        {
            destMask = {false, false, false, false};
            for (size_t i = dot + 1; i < destOp.size(); ++i)
            {
                const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(destOp[i])));
                if (c == 'x' || c == 'r') destMask[0] = true;
                else if (c == 'y' || c == 'g') destMask[1] = true;
                else if (c == 'z' || c == 'b') destMask[2] = true;
                else if (c == 'w' || c == 'a') destMask[3] = true;
            }
        }
    }

    if (srcSwizzle.size() == 1)
        return (srcSwizzle[0] == 'w' || srcSwizzle[0] == 'a');

    for (size_t lane = 0; lane < 4 && lane < srcSwizzle.size(); ++lane)
    {
        if (destMask[lane] && (srcSwizzle[lane] == 'w' || srcSwizzle[lane] == 'a'))
            return true;
    }
    return false;
}

void ProbeDxbcReflectionAndMotionAlpha(const void* bytecode, size_t size, uint32_t shaderIndex)
{
    EnsureD3DCompilerLoaded();
    if (g_d3dReflect)
    {
        ComPtr<ID3D11ShaderReflection> reflection;
        const HRESULT hr = g_d3dReflect(
            bytecode, size, __uuidof(ID3D11ShaderReflection),
            reinterpret_cast<void**>(reflection.GetAddressOf()));
        if (SUCCEEDED(hr) && reflection)
        {
            D3D11_SHADER_DESC shaderDesc{};
            if (SUCCEEDED(reflection->GetDesc(&shaderDesc)))
            {
                std::ostringstream report;
                report << "DXBC_REFLECTION shaderIndex=" << shaderIndex
                       << " boundResources=" << shaderDesc.BoundResources
                       << " constantBuffers=" << shaderDesc.ConstantBuffers;
                for (UINT i = 0; i < shaderDesc.BoundResources; ++i)
                {
                    D3D11_SHADER_INPUT_BIND_DESC bindDesc{};
                    if (FAILED(reflection->GetResourceBindingDesc(i, &bindDesc)))
                        continue;
                    if (bindDesc.Type == D3D_SIT_SAMPLER)
                        continue;
                    report << "\n  bind[" << i << "] name=" << (bindDesc.Name ? bindDesc.Name : "?")
                           << " type=" << static_cast<unsigned int>(bindDesc.Type)
                           << " slot=" << bindDesc.BindPoint
                           << " count=" << bindDesc.BindCount
                           << " dim=" << static_cast<unsigned int>(bindDesc.Dimension)
                           << " ret=" << static_cast<unsigned int>(bindDesc.ReturnType);
                }
                LogInfo(report.str());
            }
        }
    }

    if (g_d3dDisassemble)
    {
        ComPtr<ID3DBlob> disasm;
        if (SUCCEEDED(g_d3dDisassemble(bytecode, size, 0, nullptr, &disasm)) &&
            disasm && disasm->GetBufferPointer())
        {
            const std::string asmText(
                static_cast<const char*>(disasm->GetBufferPointer()), disasm->GetBufferSize());
            std::istringstream stream(asmText);
            std::string line;
            std::vector<std::string> t86Lines;
            bool t86ReadSeen = false;
            bool t86AlphaUsed = false;
            while (std::getline(stream, line))
            {
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                const bool hasT86 = line.find("t86") != std::string::npos;
                const bool isTemporalDecl =
                    line.find("dcl_resource") != std::string::npos &&
                    (line.find("t85") != std::string::npos || line.find("t86") != std::string::npos ||
                     line.find("t87") != std::string::npos || line.find("t88") != std::string::npos ||
                     line.find("t89") != std::string::npos || line.find("t90") != std::string::npos);
                if (!hasT86 && !isTemporalDecl)
                    continue;
                if (hasT86 && line.find("dcl_") == std::string::npos &&
                    line.find("//") == std::string::npos)
                {
                    t86ReadSeen = true;
                    if (DoesDxbcLineReadAlphaFromT86(line))
                        t86AlphaUsed = true;
                }
                if (t86Lines.size() < 24)
                    t86Lines.push_back(line);
            }

            std::ostringstream out;
            out << "DXBC_T86_PROBE shaderIndex=" << shaderIndex
                << " t86ReadSeen=" << (t86ReadSeen ? 1 : 0)
                << " t86AlphaUsed=" << (t86AlphaUsed ? 1 : 0);
            for (const auto& entry : t86Lines)
                out << "\n  " << entry;
            LogInfo(out.str());
        }
    }
}

void DumpUiCompShaderDxbc(
    const void* bytecode, size_t size, uint32_t uiIndex, const std::string& shaHex)
{
    if (!bytecode || size == 0)
        return;

    {
        std::lock_guard<std::mutex> lock(g_uiCompDumpMutex);
        if (!g_dumpedUiCompSha256.insert(shaHex).second)
        {
            std::ostringstream dup;
            dup << "UI_COMP_SHADER_DUMP index=" << uiIndex
                << " sha256=" << shaHex
                << " duplicate=1 (same bytecode already dumped)";
            LogInfo(dup.str());
            return;
        }
    }

    EnsureD3DCompilerLoaded();

    if (g_d3dReflect)
    {
        ComPtr<ID3D11ShaderReflection> reflection;
        const HRESULT hr = g_d3dReflect(
            bytecode, size, __uuidof(ID3D11ShaderReflection),
            reinterpret_cast<void**>(reflection.GetAddressOf()));
        if (SUCCEEDED(hr) && reflection)
        {
            D3D11_SHADER_DESC shaderDesc{};
            if (SUCCEEDED(reflection->GetDesc(&shaderDesc)))
            {
                std::ostringstream report;
                report << "UI_COMP_SHADER_REFLECTION index=" << uiIndex
                       << " sha256=" << shaHex
                       << " boundResources=" << shaderDesc.BoundResources
                       << " constantBuffers=" << shaderDesc.ConstantBuffers;
                for (UINT i = 0; i < shaderDesc.BoundResources; ++i)
                {
                    D3D11_SHADER_INPUT_BIND_DESC bindDesc{};
                    if (FAILED(reflection->GetResourceBindingDesc(i, &bindDesc)))
                        continue;
                    report << "\n  bind[" << i << "] name=" << (bindDesc.Name ? bindDesc.Name : "?")
                           << " type=" << static_cast<unsigned int>(bindDesc.Type)
                           << " slot=" << bindDesc.BindPoint
                           << " count=" << bindDesc.BindCount
                           << " dim=" << static_cast<unsigned int>(bindDesc.Dimension)
                           << " ret=" << static_cast<unsigned int>(bindDesc.ReturnType);
                }
                for (UINT cbIdx = 0; cbIdx < shaderDesc.ConstantBuffers; ++cbIdx)
                {
                    ID3D11ShaderReflectionConstantBuffer* cb = reflection->GetConstantBufferByIndex(cbIdx);
                    if (!cb)
                        continue;
                    D3D11_SHADER_BUFFER_DESC cbDesc{};
                    if (FAILED(cb->GetDesc(&cbDesc)))
                        continue;
                    report << "\n  cb[" << cbIdx << "] name=" << (cbDesc.Name ? cbDesc.Name : "?")
                           << " size=" << cbDesc.Size
                           << " vars=" << cbDesc.Variables;
                    for (UINT vIdx = 0; vIdx < cbDesc.Variables; ++vIdx)
                    {
                        ID3D11ShaderReflectionVariable* var = cb->GetVariableByIndex(vIdx);
                        if (!var)
                            continue;
                        D3D11_SHADER_VARIABLE_DESC vDesc{};
                        if (FAILED(var->GetDesc(&vDesc)))
                            continue;
                        report << "\n    var[" << vIdx << "] name=" << (vDesc.Name ? vDesc.Name : "?")
                               << " offset=" << vDesc.StartOffset
                               << " size=" << vDesc.Size;
                        if (ID3D11ShaderReflectionType* vType = var->GetType())
                        {
                            D3D11_SHADER_TYPE_DESC tDesc{};
                            if (SUCCEEDED(vType->GetDesc(&tDesc)))
                            {
                                report << " type=" << (tDesc.Name ? tDesc.Name : "?")
                                       << " (" << tDesc.Rows << 'x' << tDesc.Columns
                                       << ",elems=" << tDesc.Elements << ')';
                            }
                        }
                    }
                }
                LogInfo(report.str());
            }
        }
    }

    if (g_d3dDisassemble)
    {
        ComPtr<ID3DBlob> disasm;
        const HRESULT hr = g_d3dDisassemble(bytecode, size, 0, nullptr, &disasm);
        if (SUCCEEDED(hr) && disasm && disasm->GetBufferPointer() && disasm->GetBufferSize() > 0)
        {
            std::string asmText(
                static_cast<const char*>(disasm->GetBufferPointer()), disasm->GetBufferSize());
            // Normalize CRLF -> LF and trim trailing NUL/whitespace for compact log output.
            asmText.erase(std::remove(asmText.begin(), asmText.end(), '\r'), asmText.end());
            while (!asmText.empty() && (asmText.back() == '\0' || asmText.back() == '\n' || asmText.back() == ' '))
                asmText.pop_back();

            std::ostringstream out;
            out << "UI_COMP_SHADER_DISASM index=" << uiIndex
                << " sha256=" << shaHex
                << " bytes=" << size << "\n"
                << asmText;
            LogInfo(out.str());
        }
        else
        {
            LogWarn("UI_COMP_SHADER_DISASM_FAILED index=" + std::to_string(uiIndex) +
                    " hr=" + FormatHResult(hr));
        }
    }
    else
    {
        LogWarn("UI_COMP_SHADER_DISASM_UNAVAILABLE d3dcompiler_47.dll D3DDisassemble not loaded");
    }
    FlushLogger();
}

bool QueryTexture2DExtent(
    ID3D11Resource* res, UINT& outW, UINT& outH, DXGI_FORMAT* outFmt = nullptr)
{
    outW = 0;
    outH = 0;
    if (outFmt)
        *outFmt = DXGI_FORMAT_UNKNOWN;
    if (!res)
        return false;

    ComPtr<ID3D11Texture2D> tex2d;
    if (FAILED(res->QueryInterface(IID_PPV_ARGS(tex2d.GetAddressOf()))) || !tex2d)
        return false;

    D3D11_TEXTURE2D_DESC td{};
    tex2d->GetDesc(&td);
    outW = td.Width;
    outH = td.Height;
    if (outFmt)
        *outFmt = td.Format;
    return outW > 0 && outH > 0;
}

std::string FormatResourceSummary(ID3D11Resource* res)
{
    if (!res)
        return "null";

    std::ostringstream ss;
    ss << "res=" << res;
    D3D11_RESOURCE_DIMENSION kind = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    res->GetType(&kind);
    switch (kind)
    {
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
    {
        ComPtr<ID3D11Texture2D> tex2d;
        if (SUCCEEDED(res->QueryInterface(IID_PPV_ARGS(tex2d.GetAddressOf()))) && tex2d)
        {
            D3D11_TEXTURE2D_DESC td{};
            tex2d->GetDesc(&td);
            ss << " tex2d=" << td.Width << 'x' << td.Height
               << " mips=" << td.MipLevels
               << " array=" << td.ArraySize
               << " samples=" << td.SampleDesc.Count
               << " format=" << FormatDxgiFormat(td.Format)
               << " bind=0x" << std::hex << td.BindFlags << std::dec;
        }
        break;
    }
    case D3D11_RESOURCE_DIMENSION_BUFFER:
    {
        ComPtr<ID3D11Buffer> buf;
        if (SUCCEEDED(res->QueryInterface(IID_PPV_ARGS(buf.GetAddressOf()))) && buf)
        {
            D3D11_BUFFER_DESC bd{};
            buf->GetDesc(&bd);
            ss << " buffer=" << bd.ByteWidth
               << " usage=" << bd.Usage
               << " bind=0x" << std::hex << bd.BindFlags
               << " cpu=0x" << bd.CPUAccessFlags << std::dec;
        }
        break;
    }
    default:
        ss << " dimension=" << static_cast<unsigned int>(kind);
        break;
    }
    return ss.str();
}

std::string FormatSrvSummary(ID3D11ShaderResourceView* srv)
{
    if (!srv)
        return "null";
    D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
    srv->GetDesc(&vd);
    ComPtr<ID3D11Resource> res;
    srv->GetResource(res.GetAddressOf());
    std::ostringstream ss;
    ss << "srv=" << srv << " viewFormat=" << FormatDxgiFormat(vd.Format) << ' '
       << FormatResourceSummary(res.Get());
    return ss.str();
}

std::string FormatRtvSummary(ID3D11RenderTargetView* rtv)
{
    if (!rtv)
        return "null";
    D3D11_RENDER_TARGET_VIEW_DESC vd{};
    rtv->GetDesc(&vd);
    ComPtr<ID3D11Resource> res;
    rtv->GetResource(res.GetAddressOf());
    std::ostringstream ss;
    ss << "rtv=" << rtv << " viewFormat=" << FormatDxgiFormat(vd.Format) << ' '
       << FormatResourceSummary(res.Get());
    return ss.str();
}

class FrameCapture final : public RefCountedIUnknown<FrameCapture>
{
    friend class RefCountedIUnknown<FrameCapture>;

public:
    static constexpr uint32_t Magic = 0x58464333; // "XFC3"

    FrameCapture() = default;
    FrameCapture(const FrameCapture&) = delete;
    FrameCapture& operator=(const FrameCapture&) = delete;

    uint32_t magic{Magic};
    uint64_t sequence{};
    ID3D11Resource* color{};
    ID3D11Resource* motion{};
    ID3D11Resource* depth{};
    ID3D11Resource* responsiveMask{};
    ID3D11Resource* gameOutput{};

    ID3D11ShaderResourceView* colorSrv{};
    ID3D11ShaderResourceView* motionSrv{};
    ID3D11ShaderResourceView* depthSrv{};

    bool hasCpuCameraMatrices{true};
    bool hasCpuPrevWvp{true};
    bool allowSkipGameTaa{false};
    bool hasOutlineOverlay{false};
    ID3D11Buffer* gpuCb2{};
    ID3D11Buffer* gpuCb4{};
    ComPtr<ID3D11Texture2D> outlineOverlayTex;
    ComPtr<ID3D11RenderTargetView> outlineOverlayRtv;
    ComPtr<ID3D11ShaderResourceView> outlineOverlaySrv;
    uint32_t outlineOverlayWidth{};
    uint32_t outlineOverlayHeight{};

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

    float fullWidth{0.0f}, fullHeight{0.0f};
    float lowWidth{0.0f}, lowHeight{0.0f};
    float jitterX{0.0f}, jitterY{0.0f};
    float projection22{0.0f}, projection23{0.0f}, projection32{0.0f};
    float zFrontBackValueY{0.0f};
    std::array<float, 4> maxViewDepthParams{};
    std::array<float, 16> clipXYZToViewPos{};
    std::array<float, 16> viewToWorld{};
    std::array<float, 16> worldViewProjPrevFrame{};

private:
    ~FrameCapture()
    {
        ReleaseIfNonNull(gpuCb2);
        ReleaseIfNonNull(gpuCb4);
        ReleaseIfNonNull(colorSrv);
        ReleaseIfNonNull(motionSrv);
        ReleaseIfNonNull(depthSrv);
        ReleaseIfNonNull(color);
        ReleaseIfNonNull(motion);
        ReleaseIfNonNull(depth);
        ReleaseIfNonNull(responsiveMask);
        ReleaseIfNonNull(gameOutput);
    }
};

// Thread-migration-safe fixed-capacity tables for active deferred TAA captures (0 heap allocs
// in hot hooks, ComPtr ownership prevents leaks or UAF across deferred worker migration).
constexpr size_t kPendingCaptureSlots = 16;
struct PendingFrameCaptureSlot
{
    ID3D11DeviceContext* ctx{};
    ComPtr<FrameCapture> capture;
};
std::mutex g_pendingCapturesMutex;
std::array<PendingFrameCaptureSlot, kPendingCaptureSlots> g_pendingFrameCaptures{};
std::atomic<uint32_t> g_pendingCaptureCount{0};
std::array<ID3D11DeviceContext*, kPendingCaptureSlots> g_pendingOffTaaContexts{};
std::atomic<uint32_t> g_pendingOffTaaCount{0};

ComPtr<FrameCapture> FindPendingCapture(ID3D11DeviceContext* ctx)
{
    if (!ctx || g_pendingCaptureCount.load(std::memory_order_acquire) == 0)
        return nullptr;
    std::lock_guard<std::mutex> lock(g_pendingCapturesMutex);
    for (const PendingFrameCaptureSlot& slot : g_pendingFrameCaptures)
    {
        if (slot.ctx == ctx && slot.capture)
            return slot.capture;
    }
    return nullptr;
}

void EmplacePendingCapture(ID3D11DeviceContext* ctx, const ComPtr<FrameCapture>& capture)
{
    if (!ctx || !capture)
        return;
    std::lock_guard<std::mutex> lock(g_pendingCapturesMutex);
    size_t emptyIdx = kPendingCaptureSlots;
    for (size_t i = 0; i < kPendingCaptureSlots; ++i)
    {
        if (g_pendingFrameCaptures[i].ctx == ctx)
        {
            g_pendingFrameCaptures[i].capture = capture;
            return;
        }
        if (g_pendingFrameCaptures[i].ctx == nullptr && emptyIdx == kPendingCaptureSlots)
            emptyIdx = i;
    }
    const size_t targetIdx = (emptyIdx < kPendingCaptureSlots) ? emptyIdx : 0u;
    const bool wasEmpty = (g_pendingFrameCaptures[targetIdx].ctx == nullptr);
    g_pendingFrameCaptures[targetIdx].ctx = ctx;
    g_pendingFrameCaptures[targetIdx].capture = capture;
    if (wasEmpty)
        g_pendingCaptureCount.fetch_add(1, std::memory_order_release);
}

ComPtr<FrameCapture> TakePendingCapture(ID3D11DeviceContext* ctx)
{
    if (!ctx || g_pendingCaptureCount.load(std::memory_order_acquire) == 0)
        return nullptr;
    std::lock_guard<std::mutex> lock(g_pendingCapturesMutex);
    for (PendingFrameCaptureSlot& slot : g_pendingFrameCaptures)
    {
        if (slot.ctx == ctx)
        {
            ComPtr<FrameCapture> out = std::move(slot.capture);
            slot.ctx = nullptr;
            slot.capture.Reset();
            SaturatingDecrement(g_pendingCaptureCount);
            return out;
        }
    }
    return nullptr;
}

bool TryMarkPendingOffTaaContext(ID3D11DeviceContext* ctx)
{
    if (!ctx)
        return false;
    std::lock_guard<std::mutex> lock(g_pendingCapturesMutex);
    size_t emptyIdx = kPendingCaptureSlots;
    for (size_t i = 0; i < kPendingCaptureSlots; ++i)
    {
        if (g_pendingOffTaaContexts[i] == ctx)
            return false; // Already marked for this unfinished command list.
        if (g_pendingOffTaaContexts[i] == nullptr && emptyIdx == kPendingCaptureSlots)
            emptyIdx = i;
    }
    if (emptyIdx < kPendingCaptureSlots)
    {
        g_pendingOffTaaContexts[emptyIdx] = ctx;
        g_pendingOffTaaCount.fetch_add(1, std::memory_order_release);
    }
    return true;
}

void ClearPendingOffTaaContext(ID3D11DeviceContext* ctx)
{
    if (!ctx || g_pendingOffTaaCount.load(std::memory_order_acquire) == 0)
        return;
    std::lock_guard<std::mutex> lock(g_pendingCapturesMutex);
    for (ID3D11DeviceContext*& slot : g_pendingOffTaaContexts)
    {
        if (slot == ctx)
        {
            slot = nullptr;
            SaturatingDecrement(g_pendingOffTaaCount);
            return;
        }
    }
}

void ClearAllPendingCaptures()
{
    std::lock_guard<std::mutex> lock(g_pendingCapturesMutex);
    for (PendingFrameCaptureSlot& slot : g_pendingFrameCaptures)
    {
        slot.ctx = nullptr;
        slot.capture.Reset();
    }
    g_pendingCaptureCount.store(0, std::memory_order_release);
    g_pendingOffTaaContexts.fill(nullptr);
    g_pendingOffTaaCount.store(0, std::memory_order_release);
}

bool IsPrimaryOrPreConfirm(ID3D11Device* device)
{
    if (!device)
        return false;
    ID3D11Device* primary = g_primaryDevice.load(std::memory_order_acquire);
    if (!primary)
        return true;
    return device == primary || !g_primaryConfirmedByTaa.load(std::memory_order_acquire);
}

bool IsPrimaryContext(ID3D11DeviceContext* context)
{
    if (!context)
        return false;
    ID3D11Device* primary = g_primaryDevice.load(std::memory_order_acquire);
    if (!primary)
        return true;
    ScopedInternalCall internalGuard;
    ID3D11Device* owner{};
    context->GetDevice(&owner);
    if (!owner)
        return false;
    owner->Release();
    return owner == primary || !g_primaryConfirmedByTaa.load(std::memory_order_acquire);
}

bool CopyCameraCbsOnGpu(
    ID3D11DeviceContext* context,
    ID3D11Buffer* boundCb2,
    bool copyCb2,
    ID3D11Buffer* boundCb4,
    bool copyCb4,
    ID3D11Buffer*& outGpuCb2,
    ID3D11Buffer*& outGpuCb4,
    std::string& skipReason)
{
    outGpuCb2 = nullptr;
    outGpuCb4 = nullptr;
    if (!copyCb2 && !copyCb4)
        return true;
    if (!context)
    {
        skipReason = "gpu_cb_ctx_null";
        return false;
    }
    if (copyCb2 && !boundCb2)
    {
        skipReason = "cb2_unbound";
        return false;
    }
    if (copyCb4 && !boundCb4)
    {
        skipReason = "cb4_unbound";
        return false;
    }

    D3D11_BUFFER_DESC d2{};
    D3D11_BUFFER_DESC d4{};
    if (copyCb2)
    {
        boundCb2->GetDesc(&d2);
        if (d2.ByteWidth < 1232)
        {
            skipReason = "gpu_cb2_size_too_small(" + std::to_string(d2.ByteWidth) + ")";
            return false;
        }
    }
    if (copyCb4)
    {
        boundCb4->GetDesc(&d4);
        if (d4.ByteWidth < 256)
        {
            skipReason = "gpu_cb4_size_too_small(" + std::to_string(d4.ByteWidth) + ")";
            return false;
        }
    }

    ComPtr<ID3D11Device> dev;
    context->GetDevice(&dev);
    if (!dev)
    {
        skipReason = "gpu_cb_device_null";
        return false;
    }

    ComPtr<ID3D11Buffer> dstCb2;
    ComPtr<ID3D11Buffer> dstCb4;
    {
        std::lock_guard<std::mutex> lock(g_gpuCbRingMutex);
        GpuCbRingSlot& slot = g_gpuCbRing[g_gpuCbRingCursor++ & (kGpuCbRingSize - 1)];

        auto ensureBuf = [&](ComPtr<ID3D11Buffer>& buf, UINT& curBytes, UINT targetBytes) -> bool {
            if (buf && curBytes == targetBytes)
                return true;
            buf.Reset();
            curBytes = 0;
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = targetBytes;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            if (FAILED(dev->CreateBuffer(&desc, nullptr, &buf)) || !buf)
                return false;
            curBytes = targetBytes;
            return true;
        };

        if (copyCb2 && !ensureBuf(slot.cb2, slot.cb2Bytes, d2.ByteWidth))
        {
            skipReason = "gpu_cb2_ring_alloc_failed";
            return false;
        }
        if (copyCb4 && !ensureBuf(slot.cb4, slot.cb4Bytes, d4.ByteWidth))
        {
            skipReason = "gpu_cb4_ring_alloc_failed";
            return false;
        }
        if (copyCb2) dstCb2 = slot.cb2;
        if (copyCb4) dstCb4 = slot.cb4;
    }

    if (copyCb2)
    {
        context->CopyResource(dstCb2.Get(), boundCb2);
        outGpuCb2 = dstCb2.Detach();
    }
    if (copyCb4)
    {
        context->CopyResource(dstCb4.Get(), boundCb4);
        outGpuCb4 = dstCb4.Detach();
    }
    return true;
}

FrameCapture* CaptureCurrentFrame(ID3D11DeviceContext* context, std::string& skipReason)
{
    ScopedInternalCall internalGuard;
    std::array<ID3D11ShaderResourceView*, 4> views{};
    context->PSGetShaderResources(85, static_cast<UINT>(views.size()), views.data());
    std::array<ID3D11Resource*, 4> resources{};
    std::array<DXGI_FORMAT, 4> viewFormats{
        DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
    for (size_t i = 0; i < views.size(); ++i)
    {
        if (views[i])
        {
            D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            views[i]->GetDesc(&srvDesc);
            viewFormats[i] = srvDesc.Format;
            views[i]->GetResource(&resources[i]);
        }
    }
    if (views[3])
    {
        views[3]->Release();
        views[3] = nullptr;
    }

    ComPtr<ID3D11RenderTargetView> outRtv;
    context->OMGetRenderTargets(1, outRtv.GetAddressOf(), nullptr);
    ID3D11Resource* output{};
    DXGI_FORMAT outputViewFormat = DXGI_FORMAT_UNKNOWN;
    if (outRtv)
    {
        D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
        outRtv->GetDesc(&rtvDesc);
        outputViewFormat = rtvDesc.Format;
        outRtv->GetResource(&output);
    }

    auto releaseAll = [&]() {
        for (auto*& v : views)
            ReleaseIfNonNull(v);
        for (auto*& r : resources)
            ReleaseIfNonNull(r);
        ReleaseIfNonNull(output);
    };

    UINT colorW{}, colorH{}, mvW{}, mvH{}, depthW{}, depthH{}, respW{}, respH{}, outW{}, outH{};
    DXGI_FORMAT colorFmt{}, mvFmt{}, depthFmt{}, respFmt{}, outFmt{};
    if (!QueryTexture2DExtent(resources[0], colorW, colorH, &colorFmt))
    {
        skipReason = "t85_color_missing";
        releaseAll();
        return nullptr;
    }
    if (!QueryTexture2DExtent(resources[1], mvW, mvH, &mvFmt))
    {
        skipReason = "t86_motion_missing";
        releaseAll();
        return nullptr;
    }
    if (!QueryTexture2DExtent(resources[2], depthW, depthH, &depthFmt))
    {
        skipReason = "t87_depth_missing";
        releaseAll();
        return nullptr;
    }
    if (!QueryTexture2DExtent(output, outW, outH, &outFmt))
    {
        skipReason = "rtv0_output_missing";
        releaseAll();
        return nullptr;
    }
    if (mvW != depthW || mvH != depthH)
    {
        skipReason = "mv_depth_size_mismatch(mv=" + std::to_string(mvW) + "x" +
            std::to_string(mvH) + ",depth=" + std::to_string(depthW) + "x" +
            std::to_string(depthH) + ")";
        releaseAll();
        return nullptr;
    }

    if (resources[3])
    {
        if (!QueryTexture2DExtent(resources[3], respW, respH, &respFmt) || respW != mvW || respH != mvH)
        {
            ReleaseIfNonNull(resources[3]);
            respW = 0;
            respH = 0;
            respFmt = DXGI_FORMAT_UNKNOWN;
        }
    }

    if ((colorW != mvW || colorH != mvH || outW != mvW || outH != mvH) &&
        !g_resolutionMismatchLogged.exchange(true, std::memory_order_relaxed))
    {
        std::ostringstream notice;
        notice << "TAA_RESOLUTION_DIFFERENCE detected color=" << colorW << 'x' << colorH
               << " mv=" << mvW << 'x' << mvH << " depth=" << depthW << 'x' << depthH
               << " output=" << outW << 'x' << outH;
        LogWarn(notice.str());
    }

    constexpr UINT kFirstCbSlot = 2;
    std::array<ID3D11Buffer*, 5> boundCbs{};
    context->PSGetConstantBuffers(kFirstCbSlot, static_cast<UINT>(boundCbs.size()), boundCbs.data());

    alignas(16) uint8_t passConstants[kMaxTrackedCbBytes]{};
    alignas(16) uint8_t instanceConstants[kMaxTrackedCbBytes]{};
    alignas(16) uint8_t temporalConstants[kMaxTrackedCbBytes]{};
    UINT passRead{}, instRead{}, tempRead{};
    ID3D11Buffer* gpuCb2{};
    ID3D11Buffer* gpuCb4{};

    const bool wantCpuCb2 = g_cpuTrackCb2.load(std::memory_order_acquire);
    const bool wantCpuCb4 = g_cpuTrackCb4.load(std::memory_order_acquire);
    const bool probesDone = g_startupProbesDone.load(std::memory_order_acquire);
    bool hasCpuCb2 = false;
    bool hasCpuCb4 = false;
    bool needGpuCb2 = !wantCpuCb2;
    bool needGpuCb4 = !wantCpuCb4;

    bool haveConstants = ReadTrackedConstantBuffer(
        boundCbs[4], temporalConstants, 128, tempRead, "cb6", skipReason, /*preferTemporalCb6=*/true);
    if (haveConstants)
    {
        if (wantCpuCb2)
        {
            std::string cb2Reason;
            if (ReadTrackedConstantBuffer(boundCbs[0], passConstants, 1232, passRead, "cb2", cb2Reason))
            {
                hasCpuCb2 = true;
            }
            else if (probesDone)
            {
                // Graceful fallback to GPU cb2 for a single transition frame right after F8 enables FG.
                needGpuCb2 = true;
            }
            else
            {
                skipReason = cb2Reason;
                haveConstants = false;
            }
        }
        if (haveConstants && wantCpuCb4)
        {
            std::string cb4Reason;
            if (ReadTrackedConstantBuffer(boundCbs[2], instanceConstants, 256, instRead, "cb4", cb4Reason))
            {
                hasCpuCb4 = true;
            }
            else if (probesDone)
            {
                needGpuCb4 = true;
            }
            else
            {
                skipReason = cb4Reason;
                haveConstants = false;
            }
        }
        if (haveConstants && (needGpuCb2 || needGpuCb4))
        {
            haveConstants = CopyCameraCbsOnGpu(
                context, boundCbs[0], needGpuCb2,
                boundCbs[2], needGpuCb4,
                gpuCb2, gpuCb4, skipReason);
        }
    }
    for (auto*& cb : boundCbs)
        ReleaseIfNonNull(cb);
    if (!haveConstants)
    {
        ReleaseIfNonNull(gpuCb2);
        ReleaseIfNonNull(gpuCb4);
        releaseAll();
        return nullptr;
    }

    auto loadF32 = [](const uint8_t* raw, size_t byteOff) noexcept {
        float out = 0.0f;
        std::memcpy(&out, raw + byteOff, sizeof(float));
        return out;
    };

    auto* capture = new (std::nothrow) FrameCapture();
    if (!capture)
    {
        skipReason = "alloc_failed";
        ReleaseIfNonNull(gpuCb2);
        ReleaseIfNonNull(gpuCb4);
        releaseAll();
        return nullptr;
    }

    capture->sequence = g_captureSequence.fetch_add(1) + 1;
    capture->color = resources[0];
    capture->motion = resources[1];
    capture->depth = resources[2];
    capture->responsiveMask = resources[3];
    capture->gameOutput = output;

    capture->colorSrv = views[0];
    capture->motionSrv = views[1];
    capture->depthSrv = views[2];
    capture->hasCpuCameraMatrices = hasCpuCb2;
    capture->hasCpuPrevWvp = hasCpuCb4;
    capture->gpuCb2 = gpuCb2;
    capture->gpuCb4 = gpuCb4;

    capture->colorWidth = colorW;
    capture->colorHeight = colorH;
    capture->colorFormat = colorFmt;
    capture->colorViewFormat = viewFormats[0];

    capture->mvWidth = mvW;
    capture->mvHeight = mvH;
    capture->motionFormat = mvFmt;
    capture->motionViewFormat = viewFormats[1];

    capture->depthWidth = depthW;
    capture->depthHeight = depthH;
    capture->depthFormat = depthFmt;
    capture->depthViewFormat = viewFormats[2];

    capture->responsiveWidth = respW;
    capture->responsiveHeight = respH;
    capture->responsiveFormat = respFmt;
    capture->responsiveViewFormat = viewFormats[3];

    capture->outputWidth = outW;
    capture->outputHeight = outH;
    capture->outputFormat = outFmt;
    capture->outputViewFormat = outputViewFormat;

    // Extract AnvilNext 2.0 TemporalAA cb6 layout (resolution, jitter, projection scalars).
    capture->fullWidth = loadF32(temporalConstants, 16);
    capture->fullHeight = loadF32(temporalConstants, 20);
    capture->lowWidth = loadF32(temporalConstants, 32);
    capture->lowHeight = loadF32(temporalConstants, 36);
    capture->jitterX = loadF32(temporalConstants, 48);
    capture->jitterY = loadF32(temporalConstants, 52);
    g_lastCapturedJitterX.store(capture->jitterX, std::memory_order_relaxed);
    g_lastCapturedJitterY.store(capture->jitterY, std::memory_order_relaxed);
    capture->projection32 = loadF32(temporalConstants, 116);
    capture->projection23 = loadF32(temporalConstants, 120);
    capture->projection22 = loadF32(temporalConstants, 124);
    std::memcpy(capture->maxViewDepthParams.data(), temporalConstants + 112,
        sizeof(capture->maxViewDepthParams));
    if (hasCpuCb2)
    {
        capture->zFrontBackValueY = loadF32(passConstants, 852);
        std::memcpy(capture->clipXYZToViewPos.data(), passConstants + 1088,
            sizeof(capture->clipXYZToViewPos));
        std::memcpy(capture->viewToWorld.data(), passConstants + 80,
            sizeof(capture->viewToWorld));
    }
    if (hasCpuCb4)
    {
        std::memcpy(capture->worldViewProjPrevFrame.data(), instanceConstants + 192,
            sizeof(capture->worldViewProjPrevFrame));
    }
    return capture;
}

void ProbeTaaDraw(ID3D11DeviceContext* context, const char* method, const std::string& arguments)
{
    if (!g_perfTelemetryEnabled.load(std::memory_order_relaxed))
        return;
    ShaderInfo shader{};
    if (!GetBoundTemporalShaderInfo(context, shader))
        return;
    const uint32_t sequence = g_taaDrawLogCount.fetch_add(1);
    if (sequence >= g_config.logTaaProbeFrames)
        return;

    ScopedInternalCall internalGuard;
    std::ostringstream report;
    report << "TAA_DRAW_PROBE seq=" << (sequence + 1) << " ctx=" << context
           << " type=" << (context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE ? "immediate" : "deferred")
           << " method=" << method << ' ' << arguments
           << " shaderIndex=" << shader.shaderIndex
           << " sha256=" << FormatHexBytes(shader.sha256.data(), shader.sha256.size())
           << " flags=" << FormatTemporalFlags(shader.flags);

    constexpr UINT kMaxVps = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    UINT vpCount = kMaxVps;
    D3D11_VIEWPORT vps[kMaxVps]{};
    context->RSGetViewports(&vpCount, vps);
    for (UINT idx = 0; idx < vpCount; ++idx)
    {
        const D3D11_VIEWPORT& vp = vps[idx];
        if (idx > 0 && vp.Width == 0.0f && vp.Height == 0.0f)
            continue;
        report << "\n  viewport[" << idx << "]=" << vp.TopLeftX << ',' << vp.TopLeftY
               << ' ' << vp.Width << 'x' << vp.Height << " depth=" << vp.MinDepth << ".." << vp.MaxDepth;
    }

    ID3D11RenderTargetView* boundRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ComPtr<ID3D11DepthStencilView> boundDsv;
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, boundRtvs, boundDsv.GetAddressOf());
    std::string rtv0Summary = "null";
    for (UINT idx = 0; idx < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++idx)
    {
        if (!boundRtvs[idx])
            continue;
        const std::string desc = FormatRtvSummary(boundRtvs[idx]);
        report << "\n  rtv[" << idx << "] " << desc;
        if (idx == 0)
            rtv0Summary = desc;
        ReleaseIfNonNull(boundRtvs[idx]);
    }
    if (boundDsv)
    {
        ComPtr<ID3D11Resource> dsvRes;
        boundDsv->GetResource(dsvRes.GetAddressOf());
        report << "\n  dsv=" << boundDsv.Get() << ' ' << FormatResourceSummary(dsvRes.Get());
    }

    constexpr UINT kSrvStart = 80;
    constexpr UINT kSrvSpan = 21;
    ID3D11ShaderResourceView* boundSrvs[kSrvSpan]{};
    context->PSGetShaderResources(kSrvStart, kSrvSpan, boundSrvs);
    std::string t85Summary = "null";
    std::string t86Summary = "null";
    std::string t87Summary = "null";
    std::string t88Summary = "null";
    std::ostringstream extraSrvs;
    for (UINT idx = 0; idx < kSrvSpan; ++idx)
    {
        if (!boundSrvs[idx])
            continue;
        const UINT slot = kSrvStart + idx;
        const std::string desc = FormatSrvSummary(boundSrvs[idx]);
        report << "\n  srv[t" << slot << "] " << desc;
        if (slot == 85) t85Summary = desc;
        else if (slot == 86) t86Summary = desc;
        else if (slot == 87) t87Summary = desc;
        else if (slot == 88) t88Summary = desc;
        else extraSrvs << " t" << slot;
        ReleaseIfNonNull(boundSrvs[idx]);
    }

    constexpr UINT kCbSpan = 8;
    ID3D11Buffer* boundPsCbs[kCbSpan]{};
    context->PSGetConstantBuffers(0, kCbSpan, boundPsCbs);
    float cb6FullW{}, cb6FullH{}, cb6LowW{}, cb6LowH{};
    bool haveCb6Dims = false;
    for (UINT i = 0; i < kCbSpan; ++i)
    {
        ID3D11Buffer* buffer = boundPsCbs[i];
        if (!buffer)
            continue;
        D3D11_BUFFER_DESC cbDesc{};
        buffer->GetDesc(&cbDesc);
        report << "\n  cb[" << i << "] buffer=" << buffer << " bytes=" << cbDesc.ByteWidth
               << " usage=" << cbDesc.Usage << " cpu=0x" << std::hex << cbDesc.CPUAccessFlags << std::dec;
        if (i == 6 && cbDesc.ByteWidth)
        {
            alignas(16) uint8_t captured[kMaxTrackedCbBytes]{};
            UINT capturedSize = 0;
            std::string dummyReason;
            if (ReadTrackedConstantBuffer(buffer, captured, 64, capturedSize, "cb6", dummyReason))
            {
                auto readF = [&](size_t off) {
                    float v{};
                    std::memcpy(&v, captured + off, sizeof(float));
                    return v;
                };
                cb6FullW = readF(16);
                cb6FullH = readF(20);
                cb6LowW = readF(32);
                cb6LowH = readF(36);
                haveCb6Dims = true;

                const size_t floatCount = std::min<size_t>(capturedSize / sizeof(float), 32);
                report << " capturedFloats=";
                for (size_t f = 0; f < floatCount; ++f)
                {
                    const float val = readF(f * sizeof(float));
                    if (f) report << ',';
                    if (std::isfinite(val)) report << std::setprecision(8) << val;
                    else report << "nonfinite";
                }
            }
            else
            {
                report << " capturedFloats=" << dummyReason;
            }
        }
        buffer->Release();
    }
    LogInfo(report.str());

    std::ostringstream summary;
    summary << "TAA_RESOURCES_SUMMARY seq=" << (sequence + 1)
            << "\n  t85_Color:        " << t85Summary
            << "\n  t86_Motion:       " << t86Summary
            << "\n  t87_Depth:        " << t87Summary
            << "\n  t88_ResponsiveAA: " << t88Summary
            << "\n  rtv0_Out:         " << rtv0Summary
            << "\n  otherSrvs(t80..t100):" << (extraSrvs.str().empty() ? " none" : extraSrvs.str());
    if (haveCb6Dims)
    {
        summary << "\n  cb6_Full=" << cb6FullW << 'x' << cb6FullH
                << " cb6_Low=" << cb6LowW << 'x' << cb6LowH;
    }
    LogInfo(summary.str());
}

void LogFrameDiagnostics(
    uint64_t executedFrame,
    const FrameCapture& capture,
    const CameraMatrices& camera,
    bool effectiveDepthInverted)
{
    if (!g_perfTelemetryEnabled.load(std::memory_order_relaxed))
        return;
    if (executedFrame <= g_config.logJitterFrames)
    {
        std::ostringstream jLine;
        jLine << std::fixed << std::setprecision(6)
              << "JITTER_SAMPLE frame=" << executedFrame
              << " seq=" << capture.sequence
              << " cb6Jitter=(" << capture.jitterX << ", " << capture.jitterY << ")"
              << " projJitter=(" << camera.rawProjJitterX << ", " << camera.rawProjJitterY << ")"
              << " full=" << capture.fullWidth << 'x' << capture.fullHeight
              << " low=" << capture.lowWidth << 'x' << capture.lowHeight
              << " color=" << capture.colorWidth << 'x' << capture.colorHeight
              << " mv=" << capture.mvWidth << 'x' << capture.mvHeight
              << " out=" << capture.outputWidth << 'x' << capture.outputHeight;
        LogInfo(jLine.str());
    }

    if (executedFrame <= g_config.logTaaProbeFrames)
    {
        const float farThreshold = ComputeFarThreshold(capture.maxViewDepthParams.data());
        std::ostringstream dLine;
        dLine << std::fixed << std::setprecision(7)
              << "CAMERA_PROBE frame=" << executedFrame
              << " seq=" << capture.sequence
              << " cb6P=(" << capture.projection22 << ", " << capture.projection23 << ", " << capture.projection32 << ")"
              << " projP=(" << camera.projP22 << ", " << camera.projP23 << ", " << camera.projP32 << ")"
              << " cb6Flipped=" << (camera.cb6DepthPolarityFlipped ? 1 : 0)
              << " zFrontBackValueY=" << capture.zFrontBackValueY
              << " farThreshold=" << farThreshold
              << " sampleDepth(0.2m)=" << camera.sampleDepthNear
              << " sampleDepth(500m)=" << camera.sampleDepthFar
              << " nativeDepthInverted=" << (camera.nativeDepthInverted ? 1 : 0)
              << " effectiveDepthInverted=" << (effectiveDepthInverted ? 1 : 0)
              << " projResidual=" << std::scientific << camera.projectionResidual << std::fixed
              << "\n  " << FormatMatrix4x4("viewToWorld_cb2", capture.viewToWorld.data())
              << "\n  " << FormatMatrix4x4("clipXYZToViewPos_cb2", capture.clipXYZToViewPos.data())
              << "\n  " << FormatMatrix4x4("worldViewProjPrev_cb4", capture.worldViewProjPrevFrame.data())
              << "\n  " << FormatMatrix4x4("xefg_viewMatrix_dx", camera.viewMatrix)
              << "\n  " << FormatMatrix4x4("xefg_projMatrix_dx", camera.projectionMatrix);
        LogInfo(dLine.str());
    }
}

void DetourContextMethods(ID3D11DeviceContext* context);

inline void EnsureContextDetouredFast(ID3D11DeviceContext* context)
{
    if (!context)
        return;
    void* vtbl = *reinterpret_cast<void**>(context);
    const size_t n = g_knownContextVtableCount.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; ++i)
    {
        if (g_knownContextVtables[i].load(std::memory_order_relaxed) == vtbl)
            return;
    }

    if (!IsPrimaryContext(context))
        return;

    ScopedInternalCall internalGuard;
    DetourContextMethods(context);

    std::lock_guard<std::mutex> lock(g_vtableCacheMutex);
    const size_t cur = g_knownContextVtableCount.load(std::memory_order_relaxed);
    for (size_t i = 0; i < cur; ++i)
    {
        if (g_knownContextVtables[i].load(std::memory_order_relaxed) == vtbl)
            return;
    }
    if (cur < kKnownVtableCacheSize)
    {
        g_knownContextVtables[cur].store(vtbl, std::memory_order_release);
        g_knownContextVtableCount.store(cur + 1, std::memory_order_release);
    }
}

void MaybeLogTelemetry(
    uint64_t executedFrame,
    DebugViewMode debugMode,
    bool xessActive,
    uint32_t inW,
    uint32_t inH,
    uint32_t outW,
    uint32_t outH)
{
    if (!g_perfTelemetryEnabled.load(std::memory_order_relaxed))
        return;

    EnsureQpcFrequency();
    const int64_t nowQpc = ReadQpc();
    const uint64_t nowTsc = __rdtsc();

    auto sumPerfSlots = [](uint64_t& hookTsc, uint64_t& mapC, uint64_t& mapH,
                           uint64_t& map128, uint64_t& map512, uint64_t& map2048,
                           uint64_t& unmapC, uint64_t& unmapH, uint64_t& psC, uint64_t& drawIndC) {
        hookTsc = mapC = mapH = map128 = map512 = map2048 = unmapC = unmapH = psC = drawIndC = 0;
        const size_t count = std::min<size_t>(
            g_perfSlotCount.load(std::memory_order_acquire), kMaxPerfThreads);
        const auto& slots = PerfSlots();
        for (size_t i = 0; i < count; ++i)
        {
            hookTsc += slots[i].hookSelfTsc.load(std::memory_order_relaxed);
            mapC += slots[i].mapCalls.load(std::memory_order_relaxed);
            mapH += slots[i].mapTrackedHits.load(std::memory_order_relaxed);
            map128 += slots[i].mapHits128.load(std::memory_order_relaxed);
            map512 += slots[i].mapHits512.load(std::memory_order_relaxed);
            map2048 += slots[i].mapHits2048.load(std::memory_order_relaxed);
            unmapC += slots[i].unmapCalls.load(std::memory_order_relaxed);
            unmapH += slots[i].unmapTrackedHits.load(std::memory_order_relaxed);
            psC += slots[i].psSetShaderCalls.load(std::memory_order_relaxed);
            drawIndC += slots[i].drawIndirectCalls.load(std::memory_order_relaxed);
        }
    };

    if (g_perfWindowStartQpc == 0)
    {
        g_perfWindowStartQpc = nowQpc;
        g_perfWindowStartTsc = nowTsc;
        g_perfWindowStartFrame = executedFrame;
        sumPerfSlots(g_prevHookSelfTsc, g_prevMapCalls, g_prevMapHits,
                     g_prevMapHits128, g_prevMapHits512, g_prevMapHits2048,
                     g_prevUnmapCalls, g_prevUnmapHits, g_prevPsSetCalls, g_prevDrawIndCalls);
        return;
    }
    if (executedFrame % 300 != 0)
        return;

    const uint64_t framesDelta = executedFrame - g_perfWindowStartFrame;
    if (framesDelta == 0)
        return;

    const double elapsedMs = static_cast<double>(nowQpc - g_perfWindowStartQpc) * g_qpcTicksToMs;
    const uint64_t elapsedTsc = (nowTsc > g_perfWindowStartTsc) ? (nowTsc - g_perfWindowStartTsc) : 1;
    const double tscToMs = (elapsedMs > 0.0) ? (elapsedMs / static_cast<double>(elapsedTsc)) : 0.0;

    uint64_t curHookTsc{}, curMapC{}, curMapH{}, curMap128{}, curMap512{}, curMap2048{};
    uint64_t curUnmapC{}, curUnmapH{}, curPsC{}, curDrawIndC{};
    sumPerfSlots(curHookTsc, curMapC, curMapH, curMap128, curMap512, curMap2048,
                 curUnmapC, curUnmapH, curPsC, curDrawIndC);

    const uint64_t deltaHookTsc = curHookTsc - g_prevHookSelfTsc;
    const uint64_t deltaMap = curMapC - g_prevMapCalls;
    const uint64_t deltaMapHits = curMapH - g_prevMapHits;
    const uint64_t deltaMap128 = curMap128 - g_prevMapHits128;
    const uint64_t deltaMap512 = curMap512 - g_prevMapHits512;
    const uint64_t deltaMap2048 = curMap2048 - g_prevMapHits2048;
    const uint64_t deltaUnmap = curUnmapC - g_prevUnmapCalls;
    const uint64_t deltaUnmapHits = curUnmapH - g_prevUnmapHits;
    const uint64_t deltaPs = curPsC - g_prevPsSetCalls;
    const uint64_t deltaDrawInd = curDrawIndC - g_prevDrawIndCalls;

    const int64_t mdTicks = g_perfMotionDepthTicks.exchange(0, std::memory_order_relaxed);
    const int64_t xessTicks = g_perfXessTicks.exchange(0, std::memory_order_relaxed);
    const XeSSPerfBreakdown xb = g_xessBridge.ConsumePerfBreakdown();
    const XeSSBridgeStatus xStatus = g_xessBridge.Status();
    const uint64_t curUiSwaps = g_uiCompSwapsTotal.load(std::memory_order_relaxed);
    const uint64_t deltaUiSwaps = curUiSwaps - g_prevUiCompSwaps;
    g_prevUiCompSwaps = curUiSwaps;

    const double avgFrameMs = elapsedMs / static_cast<double>(framesDelta);
    const double avgFps = (elapsedMs > 0.0) ? (static_cast<double>(framesDelta) * 1000.0 / elapsedMs) : 0.0;
    const double hookSelfMs = (static_cast<double>(deltaHookTsc) * tscToMs) / static_cast<double>(framesDelta);
    const double mdCpuMs = (static_cast<double>(mdTicks) * g_qpcTicksToMs) / static_cast<double>(framesDelta);
    const double xessCpuMs = (static_cast<double>(xessTicks) * g_qpcTicksToMs) / static_cast<double>(framesDelta);

    const char* modeLabel = (debugMode != DebugViewMode::Off)
        ? DebugViewModeName(debugMode)
        : (xessActive ? ((inW < outW || inH < outH) ? "xess-sr-upscale" : "xess-sr") : "game-taa-off");

    std::ostringstream line;
    line << std::fixed << std::setprecision(2)
         << "PERF_TELEMETRY frames=" << g_perfWindowStartFrame << ".." << executedFrame
         << " avgFps=" << avgFps
         << " frameMs=" << avgFrameMs
         << " hookSelfMs=" << hookSelfMs
         << " motionDepthCpuMs=" << mdCpuMs
         << " xessCpuMs=" << xessCpuMs;
    if (xessActive || xb.busyDrops > 0 || xb.copyTicks > 0 || xb.recordTicks > 0 ||
        xb.sig11Ticks > 0 || xb.d12Ticks > 0 || xb.wait11Ticks > 0)
    {
        const double xCopyMs = (static_cast<double>(xb.copyTicks) * g_qpcTicksToMs) / static_cast<double>(framesDelta);
        const double xRecMs = (static_cast<double>(xb.recordTicks) * g_qpcTicksToMs) / static_cast<double>(framesDelta);
        const double xSig11Ms = (static_cast<double>(xb.sig11Ticks) * g_qpcTicksToMs) / static_cast<double>(framesDelta);
        const double xD12Ms = (static_cast<double>(xb.d12Ticks) * g_qpcTicksToMs) / static_cast<double>(framesDelta);
        const double xWait11Ms = (static_cast<double>(xb.wait11Ticks) * g_qpcTicksToMs) / static_cast<double>(framesDelta);
        const double xSlotWaitMs = (static_cast<double>(xb.waitTicks) * g_qpcTicksToMs) / static_cast<double>(framesDelta);
        line << " xess[" << (xStatus.activeBackendName ? xStatus.activeBackendName : "none")
             << "](copy=" << xCopyMs << ",rec=" << xRecMs
             << ",sig11=" << xSig11Ms << ",d12=" << xD12Ms
             << ",wait11=" << xWait11Ms << ",slotWait=" << xSlotWaitMs
             << ",busy=" << xb.busyDrops << ")";
    }
    line << " uiSwaps=" << deltaUiSwaps;
    uint32_t lastSyncInterval = g_lastSwapChainSyncInterval.load(std::memory_order_relaxed);
    if (g_proxySwapChainActive.load(std::memory_order_acquire))
    {
        ComPtr<D3D12ProxySwapChain> proxy;
        {
            std::lock_guard<std::mutex> pLock(g_proxySwapChainMutex);
            proxy = g_activeProxySwapChain;
        }
        if (proxy)
        {
            lastSyncInterval = proxy->LastSyncInterval();
            const ProxySwapChainPerf pp = proxy->ConsumePerf();
            const XeLLStatus xs = proxy->GetXeLLStatus();
            const XeSSFGStatus fs = proxy->GetXeSSFGStatus();
            const double pDiv = static_cast<double>(std::max<uint64_t>(1, pp.presents));
            const double fgOutFps = (elapsedMs > 0.0 && pp.fgOutputFrames > 0)
                ? (static_cast<double>(pp.fgOutputFrames) * 1000.0 / elapsedMs)
                : avgFps;
            std::string fgLabel;
            if (!fs.available)
                fgLabel = "na";
            else if (!fs.enabled)
                fgLabel = "off";
            else
            {
                fgLabel = (fs.multiplier >= 2 && fs.multiplier <= 4)
                    ? (std::to_string(fs.multiplier) + "x")
                    : std::string("on");
                if (fs.menuPaused)
                    fgLabel += "(menu)";
            }
            line << " proxy(copy=" << (static_cast<double>(pp.copyTicks) * g_qpcTicksToMs / pDiv)
                 << ",sig11=" << (static_cast<double>(pp.sig11Ticks) * g_qpcTicksToMs / pDiv)
                 << ",d12=" << (static_cast<double>(pp.d12Ticks) * g_qpcTicksToMs / pDiv)
                 << ",present=" << (static_cast<double>(pp.presentTicks) * g_qpcTicksToMs / pDiv)
                 << ",xellSleep=" << (static_cast<double>(pp.xellSleepTicks) * g_qpcTicksToMs / pDiv)
                 << ")"
                 << " vsync=" << (lastSyncInterval != 0u ? 1 : 0)
                 << " xell=" << (!xs.available ? "na" : (xs.enabled ? "on" : "off"))
                 << " xellLatMs=" << xs.totalLatencyMs
                 << " fg=" << fgLabel
                 << " fgOutFps=" << fgOutFps
                 << " fgPresStatus=" << (fs.lastFrameGenResultName ? fs.lastFrameGenResultName : "NONE")
                 << " fgUi=" << (fs.lastFrameUsedUi ? 1 : 0)
                 << " fgUiTagged=" << pp.fgUiTagged << '/' << pp.fgActiveFrames;
        }
        else
        {
            line << " vsync=" << (lastSyncInterval != 0u ? 1 : 0);
        }
    }
    else
    {
        line << " vsync=" << (lastSyncInterval != 0u ? 1 : 0);
    }
    line << " calls300(map=" << deltaMap
         << ",cbHit=" << deltaMapHits << "(128=" << deltaMap128
         << ",512=" << deltaMap512 << ",2048=" << deltaMap2048 << ")"
         << ",unmap=" << deltaUnmap << ",unmapHit=" << deltaUnmapHits
         << ",ps=" << deltaPs << ",drawInd=" << deltaDrawInd << ")"
         << " mode=" << modeLabel
         << " in=" << inW << 'x' << inH
         << " out=" << outW << 'x' << outH;
    LogInfo(line.str());

    g_perfWindowStartQpc = nowQpc;
    g_perfWindowStartTsc = nowTsc;
    g_perfWindowStartFrame = executedFrame;
    g_prevHookSelfTsc = curHookTsc;
    g_prevMapCalls = curMapC;
    g_prevMapHits = curMapH;
    g_prevMapHits128 = curMap128;
    g_prevMapHits512 = curMap512;
    g_prevMapHits2048 = curMap2048;
    g_prevUnmapCalls = curUnmapC;
    g_prevUnmapHits = curUnmapH;
    g_prevPsSetCalls = curPsC;
    g_prevDrawIndCalls = curDrawIndC;
}

bool ExecuteCapturedFrame(
    ID3D11DeviceContext* immediateContext, const FrameCapture& capture, BOOL restoreContextState, const char* pathLabel)
{
    if (!g_config.enable || g_processShutdownStarted.load(std::memory_order_acquire))
        return false;

    // Pin TAA ExecuteCommandList / immediate execution threads to P-cores & disable thread PowerThrottling.
    g_cpuTweaks.ApplyToRenderThread(false);

    const uint64_t executedFrame = g_executedCaptureCount.fetch_add(1) + 1;
    const auto debugMode = static_cast<DebugViewMode>(g_debugViewMode.load(std::memory_order_acquire));
    const bool xessRequested = g_xessSrEnabled.load(std::memory_order_acquire);
    const bool perfOn = g_perfTelemetryEnabled.load(std::memory_order_relaxed);

    if (perfOn && executedFrame <= g_config.logTaaProbeFrames)
    {
        std::ostringstream line;
        line << "TAA_COMMAND_EXECUTED frame=" << executedFrame << " seq=" << capture.sequence
             << " path=" << pathLabel << " immediateCtx=" << immediateContext
             << " colorSize=" << capture.colorWidth << 'x' << capture.colorHeight
             << " mvSize=" << capture.mvWidth << 'x' << capture.mvHeight
             << " outSize=" << capture.outputWidth << 'x' << capture.outputHeight
             << " restoreState=" << (restoreContextState ? 1 : 0);
        LogInfo(line.str());
    }

    ScopedInternalCall internalGuard;
    std::lock_guard<std::mutex> passLock(g_passMutex);
    if (g_processShutdownStarted.load(std::memory_order_acquire))
        return false;

    if (capture.mvWidth != g_lastInputW || capture.mvHeight != g_lastInputH ||
        capture.outputWidth != g_lastOutputW || capture.outputHeight != g_lastOutputH)
    {
        if (g_lastInputW != 0 && IsLogLevelEnabled(LogLevel::Info))
        {
            std::ostringstream resLine;
            resLine << "TAA_RESOLUTION_CHANGED frame=" << executedFrame
                    << " input=" << capture.mvWidth << 'x' << capture.mvHeight
                    << " color=" << capture.colorWidth << 'x' << capture.colorHeight
                    << " depth=" << capture.depthWidth << 'x' << capture.depthHeight
                    << " output=" << capture.outputWidth << 'x' << capture.outputHeight
                    << " cbFull=" << capture.fullWidth << 'x' << capture.fullHeight
                    << " cbLow=" << capture.lowWidth << 'x' << capture.lowHeight
                    << " prevIn=" << g_lastInputW << 'x' << g_lastInputH
                    << " prevOut=" << g_lastOutputW << 'x' << g_lastOutputH;
            LogInfo(resLine.str());
        }
        g_lastInputW = capture.mvWidth;
        g_lastInputH = capture.mvHeight;
        g_lastOutputW = capture.outputWidth;
        g_lastOutputH = capture.outputHeight;
        g_xessResetRequested.store(true, std::memory_order_relaxed);
        RequestFgHistoryReset();
    }
    g_lastObservedTaaInW.store(capture.mvWidth, std::memory_order_relaxed);
    g_lastObservedTaaInH.store(capture.mvHeight, std::memory_order_relaxed);

    const uint32_t bbW = g_backBufferW.load(std::memory_order_relaxed);
    const uint32_t bbH = g_backBufferH.load(std::memory_order_relaxed);

    // Notify Intel XeLL early (once per 3D frame before MotionDepthPass / XeSS-SR) so the GPU
    // submission phase accurately covers MotionDepthPass + XeSS-SR + UICompositing + Present transfer.
    NotifyProxyRenderSubmitStart();

    const bool needProbeAlpha = perfOn && g_config.enableMotionAlphaProbe && executedFrame <= g_config.logTaaProbeFrames;
    const bool needDiagnostics = perfOn &&
        ((executedFrame <= g_config.logTaaProbeFrames) || (executedFrame <= g_config.logJitterFrames));
    const bool runDebugView = (debugMode != DebugViewMode::Off);
    const bool runXeSS = (!runDebugView && xessRequested);
    const bool needFgData = (!runDebugView && g_xessFgActiveForCapture.load(std::memory_order_acquire));
    const bool wantTrueUpscale = runXeSS && g_config.xessSrEnableTrueUpscale &&
        bbW > 0 && bbH > 0 && (capture.mvWidth < bbW || capture.mvHeight < bbH);
    const uint32_t targetOutW = wantTrueUpscale ? bbW : capture.outputWidth;
    const uint32_t targetOutH = wantTrueUpscale ? bbH : capture.outputHeight;

    g_osdInputW.store(capture.mvWidth, std::memory_order_relaxed);
    g_osdInputH.store(capture.mvHeight, std::memory_order_relaxed);
    g_osdOutputW.store(targetOutW, std::memory_order_relaxed);
    g_osdOutputH.store(targetOutH, std::memory_order_relaxed);

    if (!wantTrueUpscale)
        ClearPublishedUpscaleSrv();

    if (!runDebugView && !runXeSS && !needProbeAlpha && !needFgData)
    {
        ClearPublishedUpscaleSrv();
        ClearPublishedFgFrame(true);
        g_xessHealthyForSkip.store(false, std::memory_order_relaxed);
        g_osdXessActive.store(false, std::memory_order_relaxed);
        if (needDiagnostics && capture.hasCpuCameraMatrices)
        {
            const CameraMatrices cam = ExtractCameraMatrices(
                capture.viewToWorld.data(),
                capture.clipXYZToViewPos.data(),
                capture.projection22,
                capture.projection23,
                capture.projection32);
            const bool effInv = (g_config.depthConvention == DepthConventionMode::Auto)
                ? (cam.valid ? cam.nativeDepthInverted : g_motionDepthPass.EffectiveDepthInverted())
                : (g_config.depthConvention == DepthConventionMode::Inverted);
            LogFrameDiagnostics(executedFrame, capture, cam, effInv);
        }
        if (perfOn)
        {
            MaybeLogTelemetry(
                executedFrame, debugMode, false,
                capture.mvWidth, capture.mvHeight, capture.outputWidth, capture.outputHeight);
        }
        UpdateCaptureActiveFlag();
        return false;
    }

    CapturedTaaFrame frame{};
    frame.sequence = capture.sequence;
    frame.context = immediateContext;
    frame.color = capture.color;
    frame.packedMotion = capture.motion;
    frame.linearDepth = capture.depth;
    frame.responsiveMask = capture.responsiveMask;
    frame.gameOutput = capture.gameOutput;
    frame.colorSrv = capture.colorSrv;
    frame.packedMotionSrv = capture.motionSrv;
    frame.linearDepthSrv = capture.depthSrv;
    frame.hasCpuCameraMatrices = capture.hasCpuCameraMatrices;
    frame.hasCpuPrevWvp = capture.hasCpuPrevWvp;
    frame.gpuCb2 = capture.gpuCb2;
    frame.gpuCb4 = capture.gpuCb4;
    frame.colorWidth = capture.colorWidth;
    frame.colorHeight = capture.colorHeight;
    frame.colorFormat = capture.colorFormat;
    frame.colorViewFormat = capture.colorViewFormat;
    frame.mvWidth = capture.mvWidth;
    frame.mvHeight = capture.mvHeight;
    frame.motionFormat = capture.motionFormat;
    frame.motionViewFormat = capture.motionViewFormat;
    frame.depthWidth = capture.depthWidth;
    frame.depthHeight = capture.depthHeight;
    frame.depthFormat = capture.depthFormat;
    frame.depthViewFormat = capture.depthViewFormat;
    frame.responsiveWidth = capture.responsiveWidth;
    frame.responsiveHeight = capture.responsiveHeight;
    frame.responsiveFormat = capture.responsiveFormat;
    frame.responsiveViewFormat = capture.responsiveViewFormat;
    frame.outputWidth = capture.outputWidth;
    frame.outputHeight = capture.outputHeight;
    frame.outputFormat = capture.outputFormat;
    frame.outputViewFormat = capture.outputViewFormat;
    frame.fullWidth = capture.fullWidth;
    frame.fullHeight = capture.fullHeight;
    frame.lowWidth = capture.lowWidth;
    frame.lowHeight = capture.lowHeight;
    frame.jitterX = capture.jitterX;
    frame.jitterY = capture.jitterY;
    frame.projection22 = capture.projection22;
    frame.projection23 = capture.projection23;
    frame.projection32 = capture.projection32;
    frame.zFrontBackValueY = capture.zFrontBackValueY;
    std::copy(capture.maxViewDepthParams.begin(), capture.maxViewDepthParams.end(), frame.maxViewDepthParams);
    if (capture.hasCpuCameraMatrices)
    {
        std::copy(capture.clipXYZToViewPos.begin(), capture.clipXYZToViewPos.end(), frame.clipXYZToViewPos);
        std::copy(capture.viewToWorld.begin(), capture.viewToWorld.end(), frame.viewToWorld);
    }
    if (capture.hasCpuPrevWvp)
    {
        std::copy(capture.worldViewProjPrevFrame.begin(), capture.worldViewProjPrevFrame.end(), frame.worldViewProjPrevFrame);
    }

    // Resolve current frame's depth polarity BEFORE PrepareDirectTargets so XeSS never uses stale polarity.
    const ResolvedDepthProjection resolvedDepth = g_motionDepthPass.ResolveDepthPolarity(frame, g_config);

    // Validate jitter strictly before passing to XeSS-SR / XeSS-FG (prevents SDK ERROR_INVALID_ARGUMENT).
    const bool jitterValid = IsJitterValid(capture.jitterX, capture.jitterY);
    if (!jitterValid && (runXeSS || needFgData))
    {
        const uint32_t w = g_invalidJitterWarnCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (w <= 10)
        {
            std::ostringstream warn;
            warn << "TAA_INVALID_JITTER frame=" << executedFrame
                 << " jitter=(" << capture.jitterX << ", " << capture.jitterY
                 << "); skipping temporal frame and resetting history";
            LogWarn(warn.str());
        }
        g_xessResetRequested.store(true, std::memory_order_relaxed);
        RequestFgHistoryReset();
    }

    // Unified discontinuity / camera teleport (>50m) / frame-gap (>500ms) detection for SR & FG.
    bool discontinuityReset = false;
    int64_t nowQpc = 0;
    if ((runXeSS || needFgData) && resolvedDepth.valid)
    {
        EnsureQpcFrequency();
        nowQpc = ReadQpc();
        if (g_lastXessQpc != 0)
        {
            const double gapMs = static_cast<double>(nowQpc - g_lastXessQpc) * g_qpcTicksToMs;
            if (gapMs > 500.0)
                discontinuityReset = true;
        }
        if (g_lastXessSequence != 0 && capture.sequence != g_lastXessSequence + 1)
            discontinuityReset = true;

        if (capture.hasCpuCameraMatrices)
        {
            const std::array<float, 3> curCamPos{
                capture.viewToWorld[3], capture.viewToWorld[7], capture.viewToWorld[11]};
            if (g_haveLastCamPos)
            {
                const float dx = curCamPos[0] - g_lastCamPos[0];
                const float dy = curCamPos[1] - g_lastCamPos[1];
                const float dz = curCamPos[2] - g_lastCamPos[2];
                if (dx * dx + dy * dy + dz * dz > 2500.0f)
                    discontinuityReset = true;
            }
            g_lastCamPos = curCamPos;
            g_haveLastCamPos = true;
        }
    }

    const bool wantOutlineComposite =
        g_config.xessSrPreservePostTaaOverlays &&
        capture.hasOutlineOverlay &&
        capture.outlineOverlaySrv != nullptr;

    XeSSFrameInput xessIn{};
    ID3D11UnorderedAccessView* extMotionUav = nullptr;
    ID3D11UnorderedAccessView* extDepthUav = nullptr;

    if (runXeSS && resolvedDepth.valid && jitterValid)
    {
        if (g_xessRetryRequested.exchange(false, std::memory_order_relaxed))
            g_xessBridge.ClearFailureLatchForRetry();

        const bool resetHistoryPreview =
            g_xessResetRequested.load(std::memory_order_relaxed) || discontinuityReset;

        xessIn.context = immediateContext;
        xessIn.colorTexture = capture.color;
        xessIn.responsiveMaskTexture = capture.responsiveMask;
        xessIn.gameOutputTexture = capture.gameOutput;
        xessIn.inputWidth = capture.mvWidth;
        xessIn.inputHeight = capture.mvHeight;
        xessIn.outputWidth = targetOutW;
        xessIn.outputHeight = targetOutH;
        xessIn.colorFormat = capture.colorFormat;
        xessIn.outputFormat = capture.outputFormat;
        xessIn.responsiveFormat = capture.responsiveFormat;
        xessIn.jitterX = capture.jitterX;
        xessIn.jitterY = capture.jitterY;
        xessIn.depthInverted = resolvedDepth.effectiveDepthInverted;
        xessIn.resetHistory = resetHistoryPreview;
        xessIn.skipCopyToGameOutput = (wantTrueUpscale || wantOutlineComposite);
        xessIn.allowWaitOnBusySlot = false;
        xessIn.sharpenPass = (g_config.xessSrSharpness > 0.0f) ? &g_motionDepthPass : nullptr;

        // When XeSS-FG is inactive, allow D3D12 SR backend direct UAV writing; when FG is active,
        // keep MotionDepthPass writing to its native D3D11 textures so both native DX11 SR and
        // ProxySwapChain's single batched end-of-frame FG transfer read them directly.
        if (!needFgData)
        {
            const int64_t prepStart = perfOn ? ReadQpc() : 0;
            if (g_xessBridge.PrepareDirectTargets(xessIn, g_config, &extMotionUav, &extDepthUav) &&
                extMotionUav && extDepthUav)
            {
                xessIn.motionDepthWrittenDirectly = true;
            }
            else
            {
                extMotionUav = nullptr;
                extDepthUav = nullptr;
                xessIn.motionDepthWrittenDirectly = false;
            }
            if (perfOn)
                g_perfXessTicks.fetch_add(ReadQpc() - prepStart, std::memory_order_relaxed);
        }
    }

    CameraMatrices camera{};
    const int64_t mdStart = perfOn ? ReadQpc() : 0;
    const bool mdOk = resolvedDepth.valid && g_motionDepthPass.Process(
        frame, g_config, debugMode, needProbeAlpha, &camera, extMotionUav, extDepthUav, &resolvedDepth);
    if (perfOn)
        g_perfMotionDepthTicks.fetch_add(ReadQpc() - mdStart, std::memory_order_relaxed);

    if (mdOk && needDiagnostics)
        LogFrameDiagnostics(executedFrame, capture, camera, resolvedDepth.effectiveDepthInverted);

    bool xessRanOk = false;
    uint32_t reportedOutW = capture.outputWidth;
    uint32_t reportedOutH = capture.outputHeight;
    ComPtr<ID3D11Texture2D> compositedHudlessTex;
    uint32_t compositedHudlessW = 0;
    uint32_t compositedHudlessH = 0;
    DXGI_FORMAT compositedHudlessFmt = DXGI_FORMAT_UNKNOWN;
    if (mdOk && runXeSS && jitterValid)
    {
        xessIn.decodedMotionTexture = g_motionDepthPass.DecodedMotionTexture();
        xessIn.deviceDepthTexture = g_motionDepthPass.DeviceDepthTexture();
        xessIn.depthInverted = resolvedDepth.effectiveDepthInverted;
        // Consume g_xessResetRequested ONLY when XeSS-SR actually runs (never lost if !mdOk).
        xessIn.resetHistory =
            g_xessResetRequested.exchange(false, std::memory_order_relaxed) || discontinuityReset;

        const int64_t xessStart = perfOn ? ReadQpc() : 0;
        xessRanOk = g_xessBridge.Execute(xessIn, g_config);
        if (perfOn)
            g_perfXessTicks.fetch_add(ReadQpc() - xessStart, std::memory_order_relaxed);

        const XeSSBridgeOsdStatus st = g_xessBridge.OsdStatus();
        g_osdXessFailed.store(st.failureLatched, std::memory_order_relaxed);
        g_osdQualityName.store(st.activeQualityName ? st.activeQualityName : "NativeAA", std::memory_order_relaxed);
        g_osdBackendTag.store(st.activeBackendShortTag ? st.activeBackendShortTag : "DX12", std::memory_order_relaxed);

        if (xessRanOk)
        {
            g_xessExecutedCount.fetch_add(1, std::memory_order_relaxed);
            g_osdXessActive.store(true, std::memory_order_relaxed);

            ID3D11ShaderResourceView* rawXessSrv = g_xessBridge.OutputShaderResourceView();
            ComPtr<ID3D11ShaderResourceView> finalOutSrv = rawXessSrv;
            ComPtr<ID3D11Texture2D> compTex;
            bool outlineComposited = false;
            if (wantOutlineComposite && rawXessSrv)
            {
                ComPtr<ID3D11ShaderResourceView> compSrv;
                if (g_postTaaCompositor.Composite(
                        immediateContext,
                        rawXessSrv,
                        capture.outlineOverlaySrv.Get(),
                        targetOutW,
                        targetOutH,
                        compSrv,
                        compTex) &&
                    compSrv && compTex)
                {
                    finalOutSrv = compSrv;
                    outlineComposited = true;
                    g_outlineCompositesExecutedCount.fetch_add(1, std::memory_order_relaxed);
                    D3D11_TEXTURE2D_DESC compDesc{};
                    compTex->GetDesc(&compDesc);
                    compositedHudlessTex = compTex;
                    compositedHudlessW = targetOutW;
                    compositedHudlessH = targetOutH;
                    compositedHudlessFmt = compDesc.Format;
                    if (!g_outlineCompositeFirstLogged.exchange(true, std::memory_order_relaxed) &&
                        IsLogLevelEnabled(LogLevel::Info))
                    {
                        std::ostringstream msg;
                        msg << "OUTLINE_COMPOSITE_ACTIVE mode="
                            << (wantTrueUpscale ? "true_upscale" : "native_aa")
                            << " overlay=" << capture.outlineOverlayWidth << 'x' << capture.outlineOverlayHeight
                            << " out=" << targetOutW << 'x' << targetOutH
                            << " fmt=" << FormatDxgiFormat(compDesc.Format);
                        LogInfo(msg.str());
                    }
                }
            }

            if (wantTrueUpscale)
            {
                if (PublishUpscaleSrvIfActive(finalOutSrv.Get(), targetOutW, targetOutH))
                {
                    g_xessHealthyForSkip.store(true, std::memory_order_release);
                    reportedOutW = targetOutW;
                    reportedOutH = targetOutH;
                }
                else
                {
                    g_xessHealthyForSkip.store(false, std::memory_order_release);
                }
            }
            else
            {
                ClearPublishedUpscaleSrv();
                if (wantOutlineComposite && capture.gameOutput)
                {
                    ID3D11Texture2D* copySrc = outlineComposited
                        ? compTex.Get()
                        : g_xessBridge.OutputTexture();
                    if (copySrc)
                        immediateContext->CopyResource(capture.gameOutput, copySrc);
                }
                g_xessHealthyForSkip.store(true, std::memory_order_release);
            }
        }
        else
        {
            ClearPublishedUpscaleSrv();
            g_xessHealthyForSkip.store(false, std::memory_order_release);
            g_osdXessActive.store(false, std::memory_order_relaxed);
            g_osdOutputW.store(capture.outputWidth, std::memory_order_relaxed);
            g_osdOutputH.store(capture.outputHeight, std::memory_order_relaxed);
        }
    }
    else
    {
        ClearPublishedUpscaleSrv();
        g_xessHealthyForSkip.store(false, std::memory_order_release);
        g_osdXessActive.store(false, std::memory_order_relaxed);
        g_osdOutputW.store(capture.outputWidth, std::memory_order_relaxed);
        g_osdOutputH.store(capture.outputHeight, std::memory_order_relaxed);
    }

    // Safe visual fallback if XeSS-SR was requested but did not execute (busy slot, !mdOk, !jitterValid,
    // or runtime error): restore valid color into gameOutput if game TAA draws were skipped, and
    // re-composite redirected OutlineParams overlay onto gameOutput so outlines never vanish.
    if (runXeSS && !xessRanOk && capture.gameOutput)
    {
        if (capture.allowSkipGameTaa &&
            capture.color &&
            capture.color != capture.gameOutput &&
            capture.colorWidth == capture.outputWidth &&
            capture.colorHeight == capture.outputHeight)
        {
            immediateContext->CopyResource(capture.gameOutput, capture.color);
        }

        if (wantOutlineComposite && capture.outputWidth > 0 && capture.outputHeight > 0)
        {
            ComPtr<ID3D11ShaderResourceView> fallbackBaseSrv;
            if (capture.allowSkipGameTaa &&
                capture.colorSrv &&
                capture.colorWidth == capture.outputWidth &&
                capture.colorHeight == capture.outputHeight &&
                capture.colorFormat == capture.outputFormat)
            {
                fallbackBaseSrv = capture.colorSrv;
            }
            else
            {
                ComPtr<ID3D11Device> dev;
                immediateContext->GetDevice(&dev);
                if (dev)
                {
                    DXGI_FORMAT srvFmt = capture.outputViewFormat;
                    if (srvFmt == DXGI_FORMAT_UNKNOWN)
                        srvFmt = NormalizeUiCaptureFormat(capture.outputFormat);
                    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
                    srvDesc.Format = srvFmt;
                    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                    srvDesc.Texture2D.MostDetailedMip = 0;
                    srvDesc.Texture2D.MipLevels = 1;
                    (void)dev->CreateShaderResourceView(
                        capture.gameOutput,
                        srvFmt != DXGI_FORMAT_UNKNOWN ? &srvDesc : nullptr,
                        &fallbackBaseSrv);
                }
            }

            if (fallbackBaseSrv)
            {
                ComPtr<ID3D11ShaderResourceView> compSrv;
                ComPtr<ID3D11Texture2D> compTex;
                if (g_postTaaCompositor.Composite(
                        immediateContext,
                        fallbackBaseSrv.Get(),
                        capture.outlineOverlaySrv.Get(),
                        capture.outputWidth,
                        capture.outputHeight,
                        compSrv,
                        compTex) &&
                    compTex)
                {
                    immediateContext->CopyResource(capture.gameOutput, compTex.Get());
                    g_outlineCompositesExecutedCount.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }

    // Publish latest Motion/Depth/HUD-less/Camera packet for Stage 4 XeSS-FG (works even when F6=OFF!).
    // With ProxySwapChain active, PollUiCompGammaProbe runs exclusively in onBeforePresent once all
    // deferred command lists finish; keep a fallback poll here only for headless/non-proxy paths.
    if (!g_proxySwapChainActive.load(std::memory_order_acquire))
        PollUiCompGammaProbe(immediateContext);
    bool fgPublishedOk = false;
    if (needFgData)
    {
        ID3D11Texture2D* mvTex = g_motionDepthPass.DecodedMotionTexture();
        ID3D11Texture2D* depthTex = g_motionDepthPass.DeviceDepthTexture();
        ComPtr<ID3D11Texture2D> hudlessTex;
        uint32_t hudlessW = 0;
        uint32_t hudlessH = 0;
        DXGI_FORMAT hudlessFmt = DXGI_FORMAT_UNKNOWN;
        if (xessRanOk && IsHudlessColorAllowedForFg())
        {
            uint32_t outW = 0;
            uint32_t outH = 0;
            DXGI_FORMAT outFmt = DXGI_FORMAT_UNKNOWN;
            ID3D11Texture2D* candidateTex = nullptr;
            if (compositedHudlessTex && compositedHudlessW > 0 && compositedHudlessH > 0)
            {
                candidateTex = compositedHudlessTex.Get();
                outW = compositedHudlessW;
                outH = compositedHudlessH;
                outFmt = compositedHudlessFmt;
            }
            else
            {
                candidateTex = g_xessBridge.OutputTexture(&outW, &outH, &outFmt);
            }
            if (candidateTex && outW > 0 && outH > 0 &&
                ((bbW == 0 && bbH == 0) || (outW == bbW && outH == bbH)))
            {
                hudlessTex = candidateTex;
                hudlessW = outW;
                hudlessH = outH;
                hudlessFmt = outFmt;
                if (!g_hudlessCaptureFirstLogged.exchange(true, std::memory_order_relaxed))
                {
                    std::ostringstream msg;
                    msg << "XESS_FG_HUDLESS_CAPTURED source=xess_sr size="
                        << outW << 'x' << outH
                        << " fmt=" << FormatDxgiFormat(outFmt);
                    LogInfo(msg.str());
                }
            }
        }
        if (mdOk && jitterValid && capture.hasCpuCameraMatrices && camera.valid && mvTex && depthTex)
        {
            std::lock_guard<std::mutex> fgLock(g_publishedFg.mutex);
            g_publishedFg.packet.valid3dFrame = true;
            g_publishedFg.packet.taaSequence = capture.sequence;
            g_publishedFg.packet.decodedMotion11 = mvTex;
            g_publishedFg.packet.deviceDepth11 = depthTex;
            g_publishedFg.packet.hudlessColor11 = hudlessTex;
            g_publishedFg.packet.uiTex11.Reset();
            g_publishedFg.packet.mvWidth = capture.mvWidth;
            g_publishedFg.packet.mvHeight = capture.mvHeight;
            g_publishedFg.packet.hudlessWidth = hudlessW;
            g_publishedFg.packet.hudlessHeight = hudlessH;
            g_publishedFg.packet.hudlessFormat = hudlessFmt;
            g_publishedFg.packet.uiWidth = 0;
            g_publishedFg.packet.uiHeight = 0;
            g_publishedFg.packet.uiFormat = DXGI_FORMAT_UNKNOWN;
            g_publishedFg.packet.depthInverted = resolvedDepth.effectiveDepthInverted;
            g_publishedFg.packet.jitterX = capture.jitterX;
            g_publishedFg.packet.jitterY = capture.jitterY;
            std::memcpy(g_publishedFg.packet.viewMatrix, camera.viewMatrix, sizeof(camera.viewMatrix));
            std::memcpy(g_publishedFg.packet.projectionMatrix, camera.projectionMatrix, sizeof(camera.projectionMatrix));
            g_publishedFg.packet.resetHistory = (discontinuityReset || g_publishedFg.pendingResetHistory);
            g_publishedFg.pendingResetHistory = false;
            g_publishedFg.publishedSeq = capture.sequence;
            fgPublishedOk = true;
        }
        else
        {
            ClearPublishedFgFrame(true);
        }
    }
    else
    {
        ClearPublishedFgFrame(true);
    }

    if (xessRanOk || fgPublishedOk)
    {
        g_lastXessSequence = capture.sequence;
        g_lastXessQpc = nowQpc;
    }

    // After startup probes complete, disable CPU Map/Unmap shadow tracking for cb4(512B) FOREVER,
    // and track cb2(2048B) on CPU ONLY when XeSS-FG is active or CpuTrackCameraCb2=1.
    // All 128B CBs (cb6) remain tracked unconditionally (g_cb6Whitelist removed).
    const uint64_t probeFramesRequired = perfOn
        ? std::max<uint64_t>(g_config.logTaaProbeFrames, 3u)
        : 1u;
    if (executedFrame >= probeFramesRequired &&
        g_motionDepthPass.HasValidNativeDepthPolarity() &&
        !g_startupProbesDone.exchange(true, std::memory_order_acq_rel))
    {
        g_cpuTrackCb4.store(false, std::memory_order_release);
        SyncCb2TrackingFlag();
        if (perfOn)
        {
            LogInfo("GPU_CAMERA_CB_ACTIVE disabled CPU Map/Unmap shadow tracking for cb4(512B) after frame=" +
                    std::to_string(executedFrame) + "; cb2(2048B) cpuTrack=" +
                    (g_cpuTrackCb2.load(std::memory_order_relaxed) ? "1 (XeSS-FG/config)" : "0 (GPU CopyResource)"));
        }
    }

    if (executedFrame <= 3)
        EnsureContextDetouredFast(immediateContext);

    if (perfOn)
    {
        MaybeLogTelemetry(
            executedFrame, debugMode, xessRanOk,
            capture.mvWidth, capture.mvHeight, reportedOutW, reportedOutH);
    }
    UpdateCaptureActiveFlag();
    return xessRanOk;
}

void LogCaptureSkipped(const char* ctxType, ID3D11DeviceContext* context, const std::string& reason)
{
    const uint64_t skipCount = g_captureSkippedCount.fetch_add(1) + 1;
    if (skipCount <= 10)
    {
        std::ostringstream line;
        line << "CAPTURE_SKIPPED count=" << skipCount << " ctx=" << context
             << " type=" << ctxType << " reason=" << reason;
        LogWarn(line.str());
    }
}

template <typename InvokeFn>
void OnTemporalDrawCall(
    ID3D11DeviceContext* context, const char* method, const char* argLabel, UINT argValue, InvokeFn&& invokeOriginal)
{
    ShaderInfo info{};
    if (!GetBoundTemporalShaderInfo(context, info))
    {
        invokeOriginal();
        return;
    }

    const bool perfOn = g_perfTelemetryEnabled.load(std::memory_order_relaxed);
    const uint64_t t0 = perfOn ? __rdtsc() : 0;
    constexpr uint32_t required =
        TemporalSlotBit::Color | TemporalSlotBit::Motion |
        TemporalSlotBit::Depth | TemporalSlotBit::Accumulation;
    const bool matchesRequired = (info.flags & required) == required;
    const bool isDeferred = (context->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED);
    const char* ctxType = isDeferred ? "deferred" : "immediate";

    // Ultra-fast idle bypass when F6=Off, F7=Off, and startup probes are complete:
    // skip all CB reads and FrameCapture allocations while keeping telemetry and OSD resolution fresh.
    if (!g_captureActive.load(std::memory_order_acquire))
    {
        if (matchesRequired)
        {
            const bool countThisFrame = !isDeferred || TryMarkPendingOffTaaContext(context);
            if (countThisFrame)
            {
                NotifyProxyRenderSubmitStart();
                const uint64_t execFrame = g_executedCaptureCount.fetch_add(1) + 1;
                g_osdXessActive.store(false, std::memory_order_relaxed);
                g_xessHealthyForSkip.store(false, std::memory_order_relaxed);

                // Refresh live TAA resolution every 30 frames (or if unset) so OSD & telemetry
                // reflect Resolution Modifier changes even when XeSS-SR is OFF.
                if ((execFrame % 30) == 1 || g_osdInputW.load(std::memory_order_relaxed) == 0)
                {
                    ScopedInternalCall internalGuard;
                    ID3D11RenderTargetView* rtv0{};
                    context->OMGetRenderTargets(1, &rtv0, nullptr);
                    if (rtv0)
                    {
                        ID3D11Resource* rtvRes{};
                        rtv0->GetResource(&rtvRes);
                        UINT curW = 0, curH = 0;
                        if (QueryTexture2DExtent(rtvRes, curW, curH))
                        {
                            g_osdInputW.store(curW, std::memory_order_relaxed);
                            g_osdInputH.store(curH, std::memory_order_relaxed);
                            g_osdOutputW.store(curW, std::memory_order_relaxed);
                            g_osdOutputH.store(curH, std::memory_order_relaxed);
                            g_lastObservedTaaInW.store(curW, std::memory_order_relaxed);
                            g_lastObservedTaaInH.store(curH, std::memory_order_relaxed);
                            std::lock_guard<std::mutex> passLock(g_passMutex);
                            g_lastInputW = curW;
                            g_lastInputH = curH;
                            g_lastOutputW = curW;
                            g_lastOutputH = curH;
                        }
                        if (rtvRes)
                            rtvRes->Release();
                        rtv0->Release();
                    }
                }

                if (perfOn && (execFrame % 300) == 0)
                {
                    std::lock_guard<std::mutex> passLock(g_passMutex);
                    MaybeLogTelemetry(
                        execFrame, DebugViewMode::Off, false,
                        g_lastInputW, g_lastInputH, g_lastOutputW, g_lastOutputH);
                }
            }
        }
        if (perfOn)
        {
            ThreadPerfSlot* perf = CurrentPerfSlot();
            perf->Add(perf->hookSelfTsc, __rdtsc() - t0);
        }
        invokeOriginal();
        return;
    }

    const uint64_t drawCount = g_temporalDrawSeenCount.fetch_add(1) + 1;
    if (perfOn && drawCount <= 10)
    {
        std::ostringstream line;
        line << "TEMPORAL_DRAW_SEEN count=" << drawCount << " ctx=" << context
             << " type=" << ctxType << " method=" << method;
        if (argLabel && argLabel[0])
            line << ' ' << argLabel << '=' << argValue;
        line << " shaderIndex=" << info.shaderIndex << " flags=" << FormatTemporalFlags(info.flags)
             << " matchRequired=" << (matchesRequired ? 1 : 0);
        LogInfo(line.str());
    }

    if (perfOn && g_taaDrawLogCount.load(std::memory_order_relaxed) < g_config.logTaaProbeFrames)
    {
        const std::string argText =
            (argLabel && argLabel[0]) ? (std::string(argLabel) + "=" + std::to_string(argValue)) : "";
        ProbeTaaDraw(context, method, argText);
    }

    const bool skipGameTaaBase =
        g_config.xessSrSkipGameTaa &&
        g_xessSrEnabled.load(std::memory_order_acquire) &&
        (g_debugViewMode.load(std::memory_order_acquire) == static_cast<uint32_t>(DebugViewMode::Off)) &&
        g_xessHealthyForSkip.load(std::memory_order_acquire);

    auto computeFrameSkipAllowed = [&](const FrameCapture* cap) -> bool {
        if (!skipGameTaaBase || !cap)
            return false;
        if (!IsJitterValid(cap->jitterX, cap->jitterY))
            return false; // Keep game TAA when jitter is non-finite or out of [-0.5, 0.5].
        const uint32_t prevInW = g_lastObservedTaaInW.load(std::memory_order_relaxed);
        const uint32_t prevInH = g_lastObservedTaaInH.load(std::memory_order_relaxed);
        if (cap->mvWidth != prevInW || cap->mvHeight != prevInH)
            return false; // Keep game TAA for 1 frame on 100% <-> 80% resolution transition.
        const uint32_t bbW = g_backBufferW.load(std::memory_order_relaxed);
        const uint32_t bbH = g_backBufferH.load(std::memory_order_relaxed);
        const bool expectTrueUpscale =
            g_config.xessSrEnableTrueUpscale && bbW > 0 && bbH > 0 &&
            (cap->mvWidth < bbW || cap->mvHeight < bbH);
        if (expectTrueUpscale && !g_trueUpscaleActive.load(std::memory_order_acquire))
            return false; // Wait until fresh upscaled frame is published before skipping game TAA.
        return true;
    };

    if (!matchesRequired)
    {
        if (isDeferred && skipGameTaaBase)
        {
            ComPtr<FrameCapture> pendingCap = FindPendingCapture(context);
            if (pendingCap && pendingCap->allowSkipGameTaa)
            {
                g_taaDrawsSkippedCount.fetch_add(1, std::memory_order_relaxed);
                if (perfOn)
                {
                    ThreadPerfSlot* perf = CurrentPerfSlot();
                    perf->Add(perf->hookSelfTsc, __rdtsc() - t0);
                }
                return;
            }
        }
        LogCaptureSkipped(ctxType, context, "missing_required_flags(" + FormatTemporalFlags(info.flags) + ")");
        if (perfOn)
        {
            ThreadPerfSlot* perf = CurrentPerfSlot();
            perf->Add(perf->hookSelfTsc, __rdtsc() - t0);
        }
        invokeOriginal();
        return;
    }

    if (isDeferred)
    {
        ComPtr<FrameCapture> pendingCap = FindPendingCapture(context);
        if (!pendingCap)
        {
            std::string skipReason;
            ComPtr<FrameCapture> capture;
            capture.Attach(CaptureCurrentFrame(context, skipReason));
            if (capture)
            {
                capture->allowSkipGameTaa = computeFrameSkipAllowed(capture.Get());
                EmplacePendingCapture(context, capture);
                if (perfOn && capture->sequence <= g_config.logTaaProbeFrames)
                {
                    std::ostringstream line;
                    line << "TAA_COMMAND_CAPTURED seq=" << capture->sequence << " path=deferred ctx=" << context
                         << " color=" << capture->colorWidth << 'x' << capture->colorHeight
                         << " mv=" << capture->mvWidth << 'x' << capture->mvHeight
                         << " out=" << capture->outputWidth << 'x' << capture->outputHeight
                         << " cbFull=" << capture->fullWidth << 'x' << capture->fullHeight
                         << " cbLow=" << capture->lowWidth << 'x' << capture->lowHeight
                         << " jitter=(" << capture->jitterX << ',' << capture->jitterY << ')';
                    LogInfo(line.str());
                }
                pendingCap = std::move(capture);
            }
            else
            {
                LogCaptureSkipped(ctxType, context, skipReason);
            }
        }

        const bool skipThisDraw = skipGameTaaBase && pendingCap && pendingCap->allowSkipGameTaa;
        if (perfOn)
        {
            ThreadPerfSlot* perf = CurrentPerfSlot();
            perf->Add(perf->hookSelfTsc, __rdtsc() - t0);
        }
        if (skipThisDraw)
        {
            g_taaDrawsSkippedCount.fetch_add(1, std::memory_order_relaxed);
            if (!g_skipGameTaaLogged.exchange(true, std::memory_order_relaxed))
                LogInfo("SKIP_GAME_TAA_ACTIVE skipping original TemporalAA tile draws while XeSS-SR is active");
        }
        else
        {
            invokeOriginal();
        }
    }
    else
    {
        std::string skipReason;
        ComPtr<FrameCapture> capture;
        capture.Attach(CaptureCurrentFrame(context, skipReason));
        if (capture)
        {
            capture->allowSkipGameTaa = computeFrameSkipAllowed(capture.Get());
            if (perfOn && capture->sequence <= g_config.logTaaProbeFrames)
            {
                std::ostringstream line;
                line << "TAA_COMMAND_CAPTURED seq=" << capture->sequence << " path=immediate ctx=" << context
                     << " color=" << capture->colorWidth << 'x' << capture->colorHeight
                     << " mv=" << capture->mvWidth << 'x' << capture->mvHeight
                     << " out=" << capture->outputWidth << 'x' << capture->outputHeight
                     << " cbFull=" << capture->fullWidth << 'x' << capture->fullHeight
                     << " cbLow=" << capture->lowWidth << 'x' << capture->lowHeight
                     << " jitter=(" << capture->jitterX << ',' << capture->jitterY << ')';
                LogInfo(line.str());
            }
        }
        else
        {
            LogCaptureSkipped(ctxType, context, skipReason);
        }
        if (perfOn)
        {
            ThreadPerfSlot* perf = CurrentPerfSlot();
            perf->Add(perf->hookSelfTsc, __rdtsc() - t0);
        }

        if (capture && capture->allowSkipGameTaa)
        {
            const bool xessOk = ExecuteCapturedFrame(context, *capture.Get(), TRUE, "immediate");
            if (xessOk)
            {
                g_taaDrawsSkippedCount.fetch_add(1, std::memory_order_relaxed);
                if (!g_skipGameTaaLogged.exchange(true, std::memory_order_relaxed))
                    LogInfo("SKIP_GAME_TAA_ACTIVE skipping original TemporalAA draws (immediate) while XeSS-SR is active");
            }
            else
            {
                invokeOriginal();
            }
        }
        else
        {
            invokeOriginal();
            if (capture)
                ExecuteCapturedFrame(context, *capture.Get(), TRUE, "immediate");
        }
    }
}

// --- Detour handler tags ---
struct CreateBufferTag
{
    static HRESULT Handle(
        CreateBufferFn orig, ID3D11Device* self, const D3D11_BUFFER_DESC* desc,
        const D3D11_SUBRESOURCE_DATA* initialData, ID3D11Buffer** output)
    {
        if (g_internalCallDepth > 0 || g_processShutdownStarted.load(std::memory_order_relaxed) ||
            !desc || !(desc->BindFlags & D3D11_BIND_CONSTANT_BUFFER))
            return orig(self, desc, initialData, output);

        const uint32_t copyBytes = ComputeTrackedCbCopyBytes(desc->ByteWidth);
        if (copyBytes == 0 ||
            (copyBytes == 256 && !g_cpuTrackCb4.load(std::memory_order_relaxed)))
        {
            return orig(self, desc, initialData, output);
        }

        thread_local uint32_t depth = 0;
        const bool outer = (depth == 0);
        ScopedCounter guard(depth);
        const HRESULT result = orig(self, desc, initialData, output);
        if (outer && SUCCEEDED(result) && output && *output && IsPrimaryOrPreConfirm(self))
        {
            ScopedInternalCall internalGuard;
            RegisterTrackedConstantBuffer(
                *output, desc->ByteWidth, initialData ? initialData->pSysMem : nullptr);
        }
        return result;
    }
};

struct CreateSamplerStateTag
{
    static HRESULT Handle(
        CreateSamplerStateFn orig, ID3D11Device* self,
        const D3D11_SAMPLER_DESC* desc, ID3D11SamplerState** output)
    {
        if (g_internalCallDepth > 0 || g_processShutdownStarted.load(std::memory_order_relaxed) ||
            !desc || g_config.xessSrMipBias == 0.0f || !IsPrimaryOrPreConfirm(self))
        {
            return orig(self, desc, output);
        }

        const bool is3dTextureFilter =
            (desc->Filter == D3D11_FILTER_ANISOTROPIC ||
             desc->Filter == D3D11_FILTER_MIN_MAG_MIP_LINEAR);
        if (is3dTextureFilter && desc->MaxLOD > desc->MinLOD && desc->MaxLOD > 0.0f)
        {
            D3D11_SAMPLER_DESC adjusted = *desc;
            adjusted.MipLODBias = std::clamp(
                desc->MipLODBias + g_config.xessSrMipBias, -16.0f, 15.99f);
            const uint64_t biased = g_mipBiasedSamplerCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (biased == 1)
            {
                std::ostringstream msg;
                msg << "SAMPLER_MIP_BIAS_ACTIVE delta=" << g_config.xessSrMipBias
                    << " filter=0x" << std::hex << static_cast<unsigned>(desc->Filter) << std::dec
                    << " firstOrigBias=" << desc->MipLODBias << " adjusted=" << adjusted.MipLODBias;
                LogInfo(msg.str());
            }
            return orig(self, &adjusted, output);
        }
        return orig(self, desc, output);
    }
};

struct CreatePixelShaderTag
{
    static HRESULT Handle(
        CreatePixelShaderFn orig, ID3D11Device* self, const void* bytecode,
        SIZE_T bytecodeLength, ID3D11ClassLinkage* linkage, ID3D11PixelShader** output)
    {
        if (g_processShutdownStarted.load(std::memory_order_relaxed))
            return orig(self, bytecode, bytecodeLength, linkage, output);
        thread_local uint32_t depth = 0;
        const bool outer = (depth == 0 && g_internalCallDepth == 0);
        ScopedCounter guard(depth);
        const HRESULT result = orig(self, bytecode, bytecodeLength, linkage, output);
        if (outer && SUCCEEDED(result) && output && *output && bytecode && bytecodeLength &&
            IsPrimaryOrPreConfirm(self))
        {
            const uint32_t flags = ClassifyTemporalShader(bytecode, bytecodeLength);
            if (flags)
            {
                if (g_primaryDevice.load(std::memory_order_acquire) != self ||
                    !g_primaryConfirmedByTaa.load(std::memory_order_acquire))
                {
                    g_primaryDevice.store(self, std::memory_order_release);
                    const bool firstConfirm =
                        !g_primaryConfirmedByTaa.exchange(true, std::memory_order_acq_rel);
                    if (firstConfirm)
                    {
                        LogInfo("PRIMARY_GAME_DEVICE_CONFIRMED device=" +
                                FormatHex(reinterpret_cast<uintptr_t>(self), 16) +
                                " reason=TemporalAA_shader");
                        ScopedInternalCall internalGuard;
                        ID3D11DeviceContext* immCtx{};
                        self->GetImmediateContext(&immCtx);
                        if (immCtx)
                        {
                            g_primaryImmediateContext.store(immCtx, std::memory_order_release);
                            EnsureContextDetouredFast(immCtx);
                            immCtx->Release();
                        }
                    }
                }

                ShaderInfo info{};
                info.magic = kShaderInfoMagic;
                info.flags = flags;
                info.bytecodeSize = bytecodeLength;
                const bool logInfoEnabled = IsLogLevelEnabled(LogLevel::Info);
                if (logInfoEnabled)
                    ComputeSha256Digest({static_cast<const uint8_t*>(bytecode), bytecodeLength}, info.sha256);

                const uint32_t index = g_temporalShaderCount.fetch_add(1) + 1;
                info.shaderIndex = index;
                if (index >= 1 && index <= kMaxCachedTemporalShaders)
                    g_temporalShaderInfos[index - 1] = info;
                {
                    ScopedInternalCall internalGuard;
                    (*output)->SetPrivateData(kShaderInfoGuid, sizeof(info), &info);
                }
                RegisterTemporalShaderPointer(*output);

                if (logInfoEnabled)
                {
                    std::ostringstream line;
                    line << "TEMPORAL_SHADER_CREATED index=" << index << " ps=" << *output
                         << " bytes=" << bytecodeLength
                         << " sha256=" << FormatHexBytes(info.sha256.data(), info.sha256.size())
                         << " flags=" << FormatTemporalFlags(flags);
                    LogInfo(line.str());

                    if (g_config.enableDxbcReflection && index <= 16)
                        ProbeDxbcReflectionAndMotionAlpha(bytecode, bytecodeLength, index);
                }
            }
            else if (DetectUiCompositingShader(bytecode, bytecodeLength))
            {
                const uint32_t uiIndex = g_uiCompShaderCount.fetch_add(1) + 1;
                RegisterUiCompShaderPointer(*output, uiIndex);
                if (IsLogLevelEnabled(LogLevel::Info))
                {
                    std::array<uint8_t, 32> digest{};
                    ComputeSha256Digest({static_cast<const uint8_t*>(bytecode), bytecodeLength}, digest);
                    const std::string shaHex = FormatHexBytes(digest.data(), digest.size());
                    std::ostringstream line;
                    line << "UI_COMP_SHADER_CREATED index=" << uiIndex << " ps=" << *output
                         << " bytes=" << bytecodeLength
                         << " sha256=" << shaHex
                         << " t85=UICompositingParameters_texture0 t86=UICompositingParameters_texture1";
                    LogInfo(line.str());

                    if ((g_config.dumpUiCompShaders || g_config.enableDxbcReflection) && uiIndex <= 16)
                        DumpUiCompShaderDxbc(bytecode, bytecodeLength, uiIndex, shaHex);
                }
            }
            else if (DetectOutlineShader(bytecode, bytecodeLength))
            {
                const uint32_t outlineIdx = g_outlineShaderCount.fetch_add(1) + 1;
                {
                    ScopedInternalCall internalGuard;
                    const uint32_t marker = 1u;
                    (*output)->SetPrivateData(kOutlineShaderGuid, sizeof(marker), &marker);
                }
                RegisterOutlineShaderPointer(*output);
                if (IsLogLevelEnabled(LogLevel::Info))
                {
                    std::array<uint8_t, 32> digest{};
                    ComputeSha256Digest({static_cast<const uint8_t*>(bytecode), bytecodeLength}, digest);
                    const std::string shaHex = FormatHexBytes(digest.data(), digest.size());
                    std::ostringstream line;
                    line << "OUTLINE_SHADER_CREATED index=" << outlineIdx << " ps=" << *output
                         << " bytes=" << bytecodeLength
                         << " sha256=" << shaHex
                         << " symbols=OutlineParams_DepthSource+OutlineParams_cbuffer";
                    LogInfo(line.str());
                }
            }
        }
        return result;
    }
};

struct CreateDeferredContextTag
{
    static HRESULT Handle(
        CreateDeferredContextFn orig, ID3D11Device* self, UINT flags, ID3D11DeviceContext** output)
    {
        thread_local uint32_t depth = 0;
        const bool outer = (depth == 0 && g_internalCallDepth == 0);
        ScopedCounter guard(depth);
        const HRESULT result = orig(self, flags, output);
        if (outer && SUCCEEDED(result) && output && *output && IsPrimaryOrPreConfirm(self))
        {
            ScopedInternalCall internalGuard;
            EnsureContextDetouredFast(*output);
        }
        return result;
    }
};

struct GetImmediateContextTag
{
    static void Handle(
        GetImmediateContextFn orig, ID3D11Device* self, ID3D11DeviceContext** output)
    {
        thread_local uint32_t depth = 0;
        const bool outer = (depth == 0 && g_internalCallDepth == 0);
        ScopedCounter guard(depth);
        orig(self, output);
        if (outer && output && *output && IsPrimaryOrPreConfirm(self))
        {
            g_primaryImmediateContext.store(*output, std::memory_order_release);
            ScopedInternalCall internalGuard;
            EnsureContextDetouredFast(*output);
        }
    }
};

struct GetImmediateContext1Tag
{
    static void Handle(
        GetImmediateContext1Fn orig, ID3D11Device1* self, ID3D11DeviceContext1** output)
    {
        thread_local uint32_t depth = 0;
        const bool outer = (depth == 0 && g_internalCallDepth == 0);
        ScopedCounter guard(depth);
        orig(self, output);
        if (outer && output && *output && IsPrimaryOrPreConfirm(self))
        {
            g_primaryImmediateContext.store(*output, std::memory_order_release);
            ScopedInternalCall internalGuard;
            EnsureContextDetouredFast(*output);
        }
    }
};

struct CreateDeferredContext1Tag
{
    static HRESULT Handle(
        CreateDeferredContext1Fn orig, ID3D11Device1* self, UINT flags, ID3D11DeviceContext1** output)
    {
        thread_local uint32_t depth = 0;
        const bool outer = (depth == 0 && g_internalCallDepth == 0);
        ScopedCounter guard(depth);
        const HRESULT result = orig(self, flags, output);
        if (outer && SUCCEEDED(result) && output && *output && IsPrimaryOrPreConfirm(self))
        {
            ScopedInternalCall internalGuard;
            EnsureContextDetouredFast(*output);
        }
        return result;
    }
};

struct PSSetShaderTag
{
    static void Handle(
        PSSetShaderFn orig, ID3D11DeviceContext* self, ID3D11PixelShader* shader,
        ID3D11ClassInstance* const* classInstances, UINT classInstanceCount)
    {
        orig(self, shader, classInstances, classInstanceCount);

        if (g_internalCallDepth > 0 || !self || g_processShutdownStarted.load(std::memory_order_relaxed))
            return;

        if (g_temporalShaderCount.load(std::memory_order_relaxed) == 0 &&
            g_uiCompShaderCount.load(std::memory_order_relaxed) == 0 &&
            g_outlineShaderCount.load(std::memory_order_relaxed) == 0)
        {
            return;
        }

        const bool perfOn = g_perfTelemetryEnabled.load(std::memory_order_relaxed);
        ThreadPerfSlot* perf = nullptr;
        if (perfOn)
        {
            perf = CurrentPerfSlot();
            perf->Add(perf->psSetShaderCalls, 1);
        }

        if (shader)
        {
            const uint32_t uiIdx = LookupUiCompShaderIndexFast(shader);
            if (uiIdx != 0)
            {
                SetUiCompBound(self, uiIdx);
                SetOutlineBound(self, false);
                SetTemporalBound(self, 0);
                return;
            }
            if (IsOutlineShaderFast(shader))
            {
                SetUiCompBound(self, 0);
                SetOutlineBound(self, true);
                SetTemporalBound(self, 0);
                return;
            }
        }
        SetUiCompBound(self, 0);
        SetOutlineBound(self, false);

        if (!shader || g_temporalShaderCount.load(std::memory_order_relaxed) == 0 ||
            !IsPossibleTemporalShaderFast(shader))
        {
            SetTemporalBound(self, 0);
            return;
        }

        const uint64_t t0 = perfOn ? __rdtsc() : 0;
        ShaderInfo info{};
        UINT size = sizeof(info);
        HRESULT hr = E_FAIL;
        {
            ScopedInternalCall internalGuard;
            hr = shader->GetPrivateData(kShaderInfoGuid, &size, &info);
        }
        if (SUCCEEDED(hr) && size == sizeof(info) && info.magic == kShaderInfoMagic &&
            info.shaderIndex >= 1 && info.shaderIndex <= kMaxCachedTemporalShaders)
        {
            SetTemporalBound(self, info.shaderIndex);
            const uint64_t boundCount = g_temporalPsBoundCount.fetch_add(1) + 1;
            if (perfOn && boundCount <= 10)
            {
                ScopedInternalCall internalGuard;
                std::ostringstream line;
                line << "TEMPORAL_PS_BOUND count=" << boundCount << " ctx=" << self
                     << " type=" << (self->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE ? "immediate" : "deferred")
                     << " shaderIndex=" << info.shaderIndex
                     << " flags=" << FormatTemporalFlags(info.flags)
                     << " sha256=" << FormatHexBytes(info.sha256.data(), info.sha256.size());
                LogInfo(line.str());
            }
        }
        else
        {
            SetTemporalBound(self, 0);
        }
        if (perf)
            perf->Add(perf->hookSelfTsc, __rdtsc() - t0);
    }
};

inline bool IsSameD3DResource(ID3D11Resource* a, ID3D11Resource* b)
{
    if (!a || !b)
        return false;
    if (a == b)
        return true;
    ComPtr<IUnknown> ua;
    ComPtr<IUnknown> ub;
    if (SUCCEEDED(a->QueryInterface(IID_PPV_ARGS(&ua))) &&
        SUCCEEDED(b->QueryInterface(IID_PPV_ARGS(&ub))))
    {
        return ua.Get() == ub.Get();
    }
    return false;
}

struct DrawTag
{
    static void Handle(
        DrawFn orig, ID3D11DeviceContext* self, UINT vertexCount, UINT startVertexLocation)
    {
        // Reject 99.9%+ of non-fullscreen Draw calls in 2 register checks before touching any atomics.
        if ((vertexCount != 4 && vertexCount != 3) ||
            g_internalCallDepth > 0 ||
            g_processShutdownStarted.load(std::memory_order_relaxed) ||
            (g_uiCompBoundCount.load(std::memory_order_relaxed) == 0 &&
             g_outlineBoundCount.load(std::memory_order_relaxed) == 0))
        {
            orig(self, vertexCount, startVertexLocation);
            return;
        }

        // Redirect post-TAA OutlineParams enemy/animal wall-hack overlay draws inside cmdList_TAA
        // onto a clean transparent R8G8B8A8_UNORM target with premultiplied Over blending so
        // ExecuteCapturedFrame can composite them cleanly onto XeSS-SR output (True Upscale & NativeAA).
        if (IsOutlineBound(self))
        {
            const bool debugOff =
                (g_debugViewMode.load(std::memory_order_acquire) == static_cast<uint32_t>(DebugViewMode::Off));
            const bool wantRedirect =
                g_config.xessSrPreservePostTaaOverlays &&
                debugOff &&
                g_xessSrEnabled.load(std::memory_order_acquire) &&
                !g_osdXessFailed.load(std::memory_order_relaxed);
            if (!wantRedirect)
            {
                orig(self, vertexCount, startVertexLocation);
                return;
            }

            ComPtr<FrameCapture> capture = FindPendingCapture(self);
            if (!capture || !capture->gameOutput ||
                capture->outputWidth == 0 || capture->outputHeight == 0 ||
                !IsJitterValid(capture->jitterX, capture->jitterY))
            {
                orig(self, vertexCount, startVertexLocation);
                return;
            }
            const bool perfOn = g_perfTelemetryEnabled.load(std::memory_order_relaxed);
            const uint64_t t0 = perfOn ? __rdtsc() : 0;
            ThreadPerfSlot* perf = perfOn ? CurrentPerfSlot() : nullptr;

            ID3D11RenderTargetView* savedRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
            ID3D11DepthStencilView* savedDsv = nullptr;
            ID3D11BlendState* savedBlend = nullptr;
            FLOAT savedBlendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            UINT savedSampleMask = 0xFFFFFFFFu;
            bool redirected = false;
            {
                ScopedInternalCall internalGuard;
                self->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRtvs, &savedDsv);
                if (savedRtvs[0])
                {
                    ID3D11Resource* rtv0Res = nullptr;
                    savedRtvs[0]->GetResource(&rtv0Res);
                    const bool matchesGameOut = IsSameD3DResource(rtv0Res, capture->gameOutput);
                    if (rtv0Res)
                        rtv0Res->Release();

                    if (matchesGameOut)
                    {
                        ComPtr<ID3D11Device> dev;
                        self->GetDevice(&dev);
                        ComPtr<ID3D11Texture2D> ovTex;
                        ComPtr<ID3D11RenderTargetView> ovRtv;
                        ComPtr<ID3D11ShaderResourceView> ovSrv;
                        ComPtr<ID3D11BlendState> premulBlend;
                        if (dev &&
                            g_postTaaCompositor.AcquireOutlineRedirectTarget(
                                dev.Get(), capture->outputWidth, capture->outputHeight,
                                ovTex, ovRtv, ovSrv, premulBlend) &&
                            premulBlend)
                        {
                            if (!capture->hasOutlineOverlay)
                            {
                                constexpr float kClearZero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                                self->ClearRenderTargetView(ovRtv.Get(), kClearZero);
                                capture->outlineOverlayTex = std::move(ovTex);
                                capture->outlineOverlayRtv = std::move(ovRtv);
                                capture->outlineOverlaySrv = std::move(ovSrv);
                                capture->outlineOverlayWidth = capture->outputWidth;
                                capture->outlineOverlayHeight = capture->outputHeight;
                                capture->hasOutlineOverlay = true;
                            }
                            if (capture->outlineOverlayRtv)
                            {
                                self->OMGetBlendState(&savedBlend, savedBlendFactor, &savedSampleMask);
                                ID3D11RenderTargetView* redirectRtv = capture->outlineOverlayRtv.Get();
                                self->OMSetRenderTargets(1, &redirectRtv, savedDsv);
                                self->OMSetBlendState(premulBlend.Get(), savedBlendFactor, savedSampleMask);
                                redirected = true;
                            }
                        }
                    }
                }
            }

            if (perf)
                perf->Add(perf->hookSelfTsc, __rdtsc() - t0);
            orig(self, vertexCount, startVertexLocation);

            {
                ScopedInternalCall internalGuard;
                if (redirected)
                {
                    self->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRtvs, savedDsv);
                    self->OMSetBlendState(savedBlend, savedBlendFactor, savedSampleMask);
                    g_outlineDrawsRedirectedCount.fetch_add(1, std::memory_order_relaxed);
                    if (!g_outlineRedirectFirstLogged.exchange(true, std::memory_order_relaxed) &&
                        IsLogLevelEnabled(LogLevel::Info))
                    {
                        std::ostringstream msg;
                        msg << "OUTLINE_REDIRECT_ACTIVE ctx=" << self
                            << " type=" << (self->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE ? "immediate" : "deferred")
                            << " draw=(" << vertexCount << ',' << startVertexLocation << ')'
                            << " target=" << capture->outlineOverlayWidth << 'x' << capture->outlineOverlayHeight;
                        LogInfo(msg.str());
                    }
                }
                if (savedBlend)
                    savedBlend->Release();
                if (savedDsv)
                    savedDsv->Release();
                for (auto* rtv : savedRtvs)
                {
                    if (rtv)
                        rtv->Release();
                }
            }
            return;
        }

        const uint32_t boundUiIndex = GetBoundUiCompShaderIndex(self);
        if (boundUiIndex == 0)
        {
            orig(self, vertexCount, startVertexLocation);
            return;
        }

        const bool debugOff =
            (g_debugViewMode.load(std::memory_order_acquire) == static_cast<uint32_t>(DebugViewMode::Off));
        const bool wantUpscaleSwap =
            debugOff &&
            g_trueUpscaleActive.load(std::memory_order_acquire) &&
            g_xessSrEnabled.load(std::memory_order_acquire);
        const bool wantUiCaptureForFg =
            debugOff &&
            g_xessFgActiveForCapture.load(std::memory_order_acquire) &&
            (g_config.xessFgUiMode != XeSSFGUiMode::None);

        if (!wantUpscaleSwap && !wantUiCaptureForFg)
        {
            orig(self, vertexCount, startVertexLocation);
            return;
        }

        const bool perfOn = g_perfTelemetryEnabled.load(std::memory_order_relaxed);
        const uint64_t t0 = perfOn ? __rdtsc() : 0;
        ThreadPerfSlot* perf = perfOn ? CurrentPerfSlot() : nullptr;

        ComPtr<ID3D11ShaderResourceView> swapSrv;
        uint32_t pubOutW = 0, pubOutH = 0;
        const bool haveSwapSrv =
            wantUpscaleSwap && AcquirePublishedUpscaleSrv(swapSrv, pubOutW, pubOutH);

        ID3D11RenderTargetView* rtv0{};
        ID3D11ShaderResourceView* origT85{};
        ID3D11ShaderResourceView* origT86{};
        bool shouldSwap = false;
        UINT rtvW = 0, rtvH = 0, t85W = 0, t85H = 0, t86W = 0, t86H = 0;
        DXGI_FORMAT rtvFmt = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT t85Fmt = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT t86Fmt = DXGI_FORMAT_UNKNOWN;
        {
            ScopedInternalCall internalGuard;
            self->OMGetRenderTargets(1, &rtv0, nullptr);
            if (rtv0)
            {
                ID3D11Resource* rtvRes{};
                rtv0->GetResource(&rtvRes);
                QueryTexture2DExtent(rtvRes, rtvW, rtvH, &rtvFmt);
                if (rtvRes)
                    rtvRes->Release();
            }

            // Stage 4: capture clean premultiplied UI layer (t85) via GPU CopyResource right before
            // UICompositing Draw so XeSS-FG can compose HUD cleanly without ghosting or double-blending.
            if (wantUiCaptureForFg && rtvW > 0 && rtvH > 0)
            {
                ScheduleUiCompGammaProbe(self);
                const uint32_t bbW = g_backBufferW.load(std::memory_order_relaxed);
                const uint32_t bbH = g_backBufferH.load(std::memory_order_relaxed);
                if ((bbW == 0 && bbH == 0) || (rtvW == bbW && rtvH == bbH))
                {
                    self->PSGetShaderResources(85, 1, &origT85);
                    if (origT85)
                    {
                        ID3D11Resource* t85Res{};
                        origT85->GetResource(&t85Res);
                        if (QueryTexture2DExtent(t85Res, t85W, t85H, &t85Fmt) &&
                            t85W == rtvW && t85H == rtvH)
                        {
                            const DXGI_FORMAT copyFmt = NormalizeUiCaptureFormat(t85Fmt);
                            ComPtr<ID3D11Texture2D> uiDst;
                            {
                                std::lock_guard<std::mutex> uiLock(g_capturedUi.mutex);
                                if (!g_capturedUi.tex11 ||
                                    g_capturedUi.width != t85W ||
                                    g_capturedUi.height != t85H ||
                                    g_capturedUi.format != copyFmt)
                                {
                                    g_capturedUi.tex11.Reset();
                                    g_capturedUi.width = 0;
                                    g_capturedUi.height = 0;
                                    g_capturedUi.format = DXGI_FORMAT_UNKNOWN;

                                    ComPtr<ID3D11Device> dev;
                                    self->GetDevice(&dev);
                                    if (dev)
                                    {
                                        D3D11_TEXTURE2D_DESC td{};
                                        td.Width = t85W;
                                        td.Height = t85H;
                                        td.MipLevels = 1;
                                        td.ArraySize = 1;
                                        td.Format = copyFmt;
                                        td.SampleDesc.Count = 1;
                                        td.Usage = D3D11_USAGE_DEFAULT;
                                        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                                        if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &g_capturedUi.tex11)) &&
                                            g_capturedUi.tex11)
                                        {
                                            g_capturedUi.width = t85W;
                                            g_capturedUi.height = t85H;
                                            g_capturedUi.format = copyFmt;
                                        }
                                    }
                                }
                                uiDst = g_capturedUi.tex11;
                            }

                            if (uiDst)
                            {
                                self->CopyResource(uiDst.Get(), t85Res);
                                {
                                    std::lock_guard<std::mutex> uiLock(g_capturedUi.mutex);
                                    g_capturedUi.capturedAtPresent =
                                        g_swapChainPresentCount.load(std::memory_order_acquire);
                                    ++g_capturedUi.captureSeq;
                                }
                                g_uiCapturedCount.fetch_add(1, std::memory_order_relaxed);
                                if (!g_uiCaptureFirstLogged.exchange(true, std::memory_order_relaxed))
                                {
                                    std::ostringstream msg;
                                    msg << "XESS_FG_UI_CAPTURED ctx=" << self
                                        << " type=" << (self->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE ? "immediate" : "deferred")
                                        << " t85=" << t85W << 'x' << t85H
                                        << " srcFmt=" << FormatDxgiFormat(t85Fmt)
                                        << " copyFmt=" << FormatDxgiFormat(copyFmt);
                                    LogInfo(msg.str());
                                }
                            }
                        }
                        if (t85Res)
                            t85Res->Release();
                    }
                }
            }

            if ((haveSwapSrv && rtvW == pubOutW && rtvH == pubOutH) ||
                (wantUiCaptureForFg && rtvW > 0 && rtvH > 0))
            {
                self->PSGetShaderResources(86, 1, &origT86);
                if (origT86)
                {
                    ID3D11Resource* t86Res{};
                    origT86->GetResource(&t86Res);
                    const bool t86Valid = QueryTexture2DExtent(t86Res, t86W, t86H, &t86Fmt);
                    if (haveSwapSrv && rtvW == pubOutW && rtvH == pubOutH &&
                        t86Valid && t86W > 0 && t86H > 0 && (t86W < pubOutW || t86H < pubOutH))
                    {
                        shouldSwap = true;
                    }
                    // Fallback HUD-less capture from t86 when XeSS-SR is OFF (F6) and native 100% t86 == BackBuffer.
                    if (wantUiCaptureForFg && IsHudlessColorAllowedForFg() && !shouldSwap && !haveSwapSrv &&
                        t86Valid && t86W == rtvW && t86H == rtvH)
                    {
                        const uint32_t bbW = g_backBufferW.load(std::memory_order_relaxed);
                        const uint32_t bbH = g_backBufferH.load(std::memory_order_relaxed);
                        if ((bbW == 0 && bbH == 0) || (rtvW == bbW && rtvH == bbH))
                        {
                            const DXGI_FORMAT copyFmt = NormalizeUiCaptureFormat(t86Fmt);
                            ComPtr<ID3D11Texture2D> hudlessDst;
                            {
                                std::lock_guard<std::mutex> hLock(g_capturedHudless.mutex);
                                if (!g_capturedHudless.tex11 ||
                                    g_capturedHudless.width != t86W ||
                                    g_capturedHudless.height != t86H ||
                                    g_capturedHudless.format != copyFmt)
                                {
                                    g_capturedHudless.tex11.Reset();
                                    g_capturedHudless.width = 0;
                                    g_capturedHudless.height = 0;
                                    g_capturedHudless.format = DXGI_FORMAT_UNKNOWN;

                                    ComPtr<ID3D11Device> dev;
                                    self->GetDevice(&dev);
                                    if (dev)
                                    {
                                        D3D11_TEXTURE2D_DESC td{};
                                        td.Width = t86W;
                                        td.Height = t86H;
                                        td.MipLevels = 1;
                                        td.ArraySize = 1;
                                        td.Format = copyFmt;
                                        td.SampleDesc.Count = 1;
                                        td.Usage = D3D11_USAGE_DEFAULT;
                                        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                                        if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &g_capturedHudless.tex11)) &&
                                            g_capturedHudless.tex11)
                                        {
                                            g_capturedHudless.width = t86W;
                                            g_capturedHudless.height = t86H;
                                            g_capturedHudless.format = copyFmt;
                                        }
                                    }
                                }
                                hudlessDst = g_capturedHudless.tex11;
                            }
                            if (hudlessDst)
                            {
                                self->CopyResource(hudlessDst.Get(), t86Res);
                                {
                                    std::lock_guard<std::mutex> hLock(g_capturedHudless.mutex);
                                    g_capturedHudless.capturedAtPresent =
                                        g_swapChainPresentCount.load(std::memory_order_acquire);
                                    ++g_capturedHudless.captureSeq;
                                }
                                if (!g_hudlessCaptureFirstLogged.exchange(true, std::memory_order_relaxed))
                                {
                                    std::ostringstream msg;
                                    msg << "XESS_FG_HUDLESS_CAPTURED source=t86 size="
                                        << t86W << 'x' << t86H
                                        << " srcFmt=" << FormatDxgiFormat(t86Fmt)
                                        << " copyFmt=" << FormatDxgiFormat(copyFmt);
                                    LogInfo(msg.str());
                                }
                            }
                        }
                    }
                    if (t86Res)
                        t86Res->Release();
                }
            }
        }

        if (shouldSwap)
        {
            {
                ScopedInternalCall internalGuard;
                ID3D11ShaderResourceView* bindSwap = swapSrv.Get();
                self->PSSetShaderResources(86, 1, &bindSwap);
            }
            if (perf)
                perf->Add(perf->hookSelfTsc, __rdtsc() - t0);

            orig(self, vertexCount, startVertexLocation);

            {
                ScopedInternalCall internalGuard;
                self->PSSetShaderResources(86, 1, &origT86);
            }
            g_uiCompSwapsTotal.fetch_add(1, std::memory_order_relaxed);
            if (!g_trueUpscaleFirstSwapLogged.exchange(true, std::memory_order_relaxed))
            {
                ScopedInternalCall internalGuard;
                std::ostringstream msg;
                msg << "TRUE_UPSCALE_UICOMP_SWAPPED ctx=" << self
                    << " type=" << (self->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE ? "immediate" : "deferred")
                    << " draw=(" << vertexCount << ',' << startVertexLocation << ')'
                    << " origT86=" << t86W << 'x' << t86H
                    << " xessSrv=" << pubOutW << 'x' << pubOutH
                    << " rtv0=" << rtvW << 'x' << rtvH
                    << " quality=" << (g_osdQualityName.load(std::memory_order_relaxed) ? g_osdQualityName.load(std::memory_order_relaxed) : "?");
                LogInfo(msg.str());
            }
        }
        else
        {
            if (perf)
                perf->Add(perf->hookSelfTsc, __rdtsc() - t0);
            orig(self, vertexCount, startVertexLocation);
        }

        if (perfOn && (g_config.dumpUiCompShaders || g_config.enableDxbcReflection) &&
            boundUiIndex >= 1 && boundUiIndex <= 31)
        {
            const uint32_t bit = 1u << boundUiIndex;
            if ((g_uiCompUsedLogMask.load(std::memory_order_relaxed) & bit) == 0 &&
                (g_uiCompUsedLogMask.fetch_or(bit, std::memory_order_acq_rel) & bit) == 0)
            {
                std::ostringstream msg;
                msg << "UI_COMP_SHADER_USED index=" << boundUiIndex
                    << " ctx=" << self
                    << " type=" << (self->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE ? "immediate" : "deferred")
                    << " draw=(" << vertexCount << ',' << startVertexLocation << ')'
                    << " rtv=" << rtvW << 'x' << rtvH << '(' << FormatDxgiFormat(rtvFmt) << ')'
                    << " t85=" << t85W << 'x' << t85H << '(' << FormatDxgiFormat(t85Fmt) << ')'
                    << " t86=" << t86W << 'x' << t86H << '(' << FormatDxgiFormat(t86Fmt) << ')'
                    << " swapped=" << (shouldSwap ? 1 : 0);
                LogInfo(msg.str());
                FlushLogger();
            }
        }

        if (origT85)
            origT85->Release();
        if (origT86)
            origT86->Release();
        if (rtv0)
            rtv0->Release();
    }
};

struct DrawInstancedIndirectTag
{
    static void Handle(
        DrawInstancedIndirectFn orig, ID3D11DeviceContext* self,
        ID3D11Buffer* args, UINT alignedByteOffset)
    {
        if (g_internalCallDepth > 0 || g_processShutdownStarted.load(std::memory_order_relaxed))
        {
            orig(self, args, alignedByteOffset);
            return;
        }
        {
            ThreadPerfSlot* perf = CurrentPerfSlot();
            perf->Add(perf->drawIndirectCalls, 1);
        }
        if (g_temporalBoundCount.load(std::memory_order_acquire) == 0)
        {
            orig(self, args, alignedByteOffset);
            return;
        }
        OnTemporalDrawCall(self, "DrawInstancedIndirect", "argsOffset", alignedByteOffset, [&]() {
            orig(self, args, alignedByteOffset);
        });
    }
};

struct MapTag
{
    static HRESULT Handle(
        MapFn orig, ID3D11DeviceContext* self, ID3D11Resource* resource, UINT subresource,
        D3D11_MAP mapType, UINT mapFlags, D3D11_MAPPED_SUBRESOURCE* mapped)
    {
        const HRESULT result = orig(self, resource, subresource, mapType, mapFlags, mapped);
        if (g_internalCallDepth > 0 ||
            g_processShutdownStarted.load(std::memory_order_relaxed) ||
            !g_captureActive.load(std::memory_order_relaxed) ||
            FAILED(result) || !resource || subresource != 0 ||
            mapType != D3D11_MAP_WRITE_DISCARD || !mapped || !mapped->pData)
        {
            return result;
        }

        const bool perfOn = g_perfTelemetryEnabled.load(std::memory_order_relaxed);
        ThreadPerfSlot* perf = nullptr;
        if (perfOn)
        {
            perf = CurrentPerfSlot();
            perf->Add(perf->mapCalls, 1);
        }

        ThreadCbState& tls = TlsCb();
        uint64_t entryId = 0;
        uint32_t fullBytes = 0;
        uint32_t copyBytes = 0;
        if (!LookupTrackedCbFast(tls, resource, entryId, fullBytes, copyBytes))
            return result;

        // Split cb2(2048B) vs cb4(512B) tracking:
        // - cb6 (128B): ALWAYS tracked (g_cb6Whitelist removed).
        // - cb4 (512B, copyBytes==256): GPU CopyResource forever after startup probes.
        // - cb2 (2048B, copyBytes==1232): CPU-tracked only when XeSS-FG is active or CpuTrackCameraCb2=1.
        if (copyBytes == 256 && !g_cpuTrackCb4.load(std::memory_order_relaxed))
            return result;
        if (copyBytes == 1232 && !g_cpuTrackCb2.load(std::memory_order_relaxed))
            return result;

        const uint64_t t0 = perf ? __rdtsc() : 0;
        if (perf)
        {
            perf->Add(perf->mapTrackedHits, 1);
            if (copyBytes == 128)
                perf->Add(perf->mapHits128, 1);
            else if (copyBytes == 256)
                perf->Add(perf->mapHits512, 1);
            else
                perf->Add(perf->mapHits2048, 1);
        }

        // Redirect mapped->pData to L1-cached thread-local shadow buffer so Unmap NEVER reads
        // Write-Combined (USWC) PCIe GPU memory!
        MappedShadowSlot* chosen = nullptr;
        for (MappedShadowSlot& slot : tls.mappedSlots)
        {
            if (slot.inUse && slot.resource == resource)
            {
                chosen = &slot;
                break;
            }
            if (!slot.inUse && !chosen)
                chosen = &slot;
        }
        if (chosen && fullBytes <= kMaxShadowCbBytes)
        {
            if (!chosen->inUse)
            {
                chosen->inUse = true;
                ++t_activeMappedCount;
            }
            chosen->resource = resource;
            chosen->realWcPtr = mapped->pData;
            chosen->entryId = entryId;
            chosen->fullByteWidth = fullBytes;
            chosen->copyBytes = copyBytes;
            chosen->isImmediate = (self == g_primaryImmediateContext.load(std::memory_order_relaxed));
            mapped->pData = chosen->shadowBuf;
        }
        if (perf)
            perf->Add(perf->hookSelfTsc, __rdtsc() - t0);
        return result;
    }
};

struct UnmapTag
{
    static void Handle(
        UnmapFn orig, ID3D11DeviceContext* self, ID3D11Resource* resource, UINT subresource)
    {
        if (g_internalCallDepth > 0 || !resource || subresource != 0)
        {
            orig(self, resource, subresource);
            return;
        }

        const bool shuttingDown = g_processShutdownStarted.load(std::memory_order_relaxed);
        if (t_activeMappedCount == 0)
        {
            if (!shuttingDown &&
                g_perfTelemetryEnabled.load(std::memory_order_relaxed) &&
                g_captureActive.load(std::memory_order_relaxed))
            {
                ThreadPerfSlot* perf = CurrentPerfSlot();
                perf->Add(perf->unmapCalls, 1);
            }
            orig(self, resource, subresource);
            return;
        }

        ThreadCbState& tls = TlsCb();
        MappedShadowSlot* matched = nullptr;
        for (MappedShadowSlot& slot : tls.mappedSlots)
        {
            if (slot.inUse && slot.resource == resource)
            {
                matched = &slot;
                break;
            }
        }
        if (!matched)
        {
            if (!shuttingDown &&
                g_perfTelemetryEnabled.load(std::memory_order_relaxed) &&
                g_captureActive.load(std::memory_order_relaxed))
            {
                ThreadPerfSlot* perf = CurrentPerfSlot();
                perf->Add(perf->unmapCalls, 1);
            }
            orig(self, resource, subresource);
            return;
        }

        if (shuttingDown)
        {
            std::memcpy(matched->realWcPtr, matched->shadowBuf, matched->fullByteWidth);
            matched->inUse = false;
            matched->resource = nullptr;
            matched->realWcPtr = nullptr;
            --t_activeMappedCount;
            orig(self, resource, subresource);
            return;
        }

        const bool perfOn = g_perfTelemetryEnabled.load(std::memory_order_relaxed);
        const uint64_t t0 = perfOn ? __rdtsc() : 0;
        ThreadPerfSlot* perf = perfOn ? CurrentPerfSlot() : nullptr;
        if (perf)
        {
            perf->Add(perf->unmapCalls, 1);
            perf->Add(perf->unmapTrackedHits, 1);
        }

        // 1. Sequential write-only burst copy from L1-cached shadow buffer to WC GPU buffer (ZERO WC reads!).
        std::memcpy(matched->realWcPtr, matched->shadowBuf, matched->fullByteWidth);

        // 2. Pure L1-to-L1 copy into thread-local snapshot cache (zero locks, zero atomics!).
        RecordTlsCbSnapshot(tls, matched->entryId, matched->shadowBuf, matched->copyBytes);

        const bool isImmediate = matched->isImmediate;
        const uint32_t copyBytes = matched->copyBytes;
        uint8_t* shadowSrc = matched->shadowBuf;

        // Release slot before orig(Unmap).
        matched->inUse = false;
        matched->resource = nullptr;
        matched->realWcPtr = nullptr;
        --t_activeMappedCount;

        // Only mirror general bytes on the single-threaded immediate context (never contend across deferred threads).
        if (isImmediate)
            RecordSharedEntrySnapshot(resource, shadowSrc, copyBytes);
        // Mirror verified TemporalAA_cbuffer (cb6) separately on ANY context (~1/frame) so cross-thread
        // deferred reads always see the latest valid cb6 even if foreign 128B CBs overwrite entry->bytes.
        if (copyBytes == kTlsSmallCbBytes && LooksLikeValidTemporalAaCb6(shadowSrc, copyBytes))
            RecordSharedTemporalCb6Snapshot(tls, resource, shadowSrc);

        if (perf)
            perf->Add(perf->hookSelfTsc, __rdtsc() - t0);

        // orig(Unmap) runs strictly outside our self-time measurement.
        orig(self, resource, subresource);
    }
};

struct UpdateSubresourceTag
{
    static void Handle(
        UpdateSubresourceFn orig, ID3D11DeviceContext* self, ID3D11Resource* resource,
        UINT destinationSubresource, const D3D11_BOX* destinationBox, const void* sourceData,
        UINT sourceRowPitch, UINT sourceDepthPitch)
    {
        if (g_internalCallDepth > 0 ||
            g_processShutdownStarted.load(std::memory_order_relaxed) ||
            !g_captureActive.load(std::memory_order_relaxed) ||
            !resource || destinationSubresource != 0 ||
            destinationBox != nullptr || !sourceData)
        {
            orig(self, resource, destinationSubresource, destinationBox, sourceData,
                sourceRowPitch, sourceDepthPitch);
            return;
        }

        ThreadCbState& tls = TlsCb();
        uint64_t entryId = 0;
        uint32_t fullBytes = 0;
        uint32_t copyBytes = 0;
        bool tracked = LookupTrackedCbFast(tls, resource, entryId, fullBytes, copyBytes);
        if (tracked && copyBytes == 256 && !g_cpuTrackCb4.load(std::memory_order_relaxed))
            tracked = false;
        if (tracked && copyBytes == 1232 && !g_cpuTrackCb2.load(std::memory_order_relaxed))
            tracked = false;

        orig(self, resource, destinationSubresource, destinationBox, sourceData,
            sourceRowPitch, sourceDepthPitch);

        if (tracked)
        {
            const bool perfOn = g_perfTelemetryEnabled.load(std::memory_order_relaxed);
            const uint64_t t0 = perfOn ? __rdtsc() : 0;
            RecordTlsCbSnapshot(tls, entryId, sourceData, copyBytes);
            // UpdateSubresource on DEFAULT constant buffers may be read by a deferred context;
            // sourceData is normal cached RAM and DEFAULT CB updates are infrequent.
            RecordSharedEntrySnapshot(resource, sourceData, copyBytes);
            if (copyBytes == kTlsSmallCbBytes && LooksLikeValidTemporalAaCb6(sourceData, copyBytes))
                RecordSharedTemporalCb6Snapshot(tls, resource, sourceData);
            if (perfOn)
            {
                ThreadPerfSlot* perf = CurrentPerfSlot();
                perf->Add(perf->hookSelfTsc, __rdtsc() - t0);
            }
        }
    }
};

struct ExecuteCommandListTag
{
    static void Handle(
        ExecuteCommandListFn orig, ID3D11DeviceContext* self,
        ID3D11CommandList* commandList, BOOL restoreContextState)
    {
        if (g_internalCallDepth > 0 || !commandList ||
            g_processShutdownStarted.load(std::memory_order_relaxed))
        {
            orig(self, commandList, restoreContextState);
            return;
        }

        if (!ConsumePendingTaaCommandList(commandList))
        {
            // Suppress hook re-entry during D3D11 software command-list replay
            // (prevents 3x frame counting in game-taa-off mode and duplicate hot-path hits).
            {
                ScopedInternalCall replayGuard;
                orig(self, commandList, restoreContextState);
            }
            g_execCmdListSeq.fetch_add(1, std::memory_order_release);
            return;
        }

        IUnknown* unknown{};
        {
            ScopedInternalCall internalGuard;
            UINT size = sizeof(unknown);
            commandList->GetPrivateData(kCommandCaptureGuid, &size, &unknown);
        }

        if (unknown)
        {
            auto* capture = reinterpret_cast<FrameCapture*>(unknown);
            {
                ScopedInternalCall replayGuard;
                orig(self, commandList, restoreContextState);
            }
            if (capture->magic == FrameCapture::Magic)
                ExecuteCapturedFrame(self, *capture, restoreContextState, "deferred");
            unknown->Release();
        }
        else
        {
            ScopedInternalCall replayGuard;
            orig(self, commandList, restoreContextState);
        }
    }
};

struct ClearStateTag
{
    static void Handle(ClearStateFn orig, ID3D11DeviceContext* self)
    {
        orig(self);
        if (g_internalCallDepth > 0 || !self || g_processShutdownStarted.load(std::memory_order_relaxed))
            return;
        SetTemporalBound(self, 0);
        SetUiCompBound(self, 0);
        SetOutlineBound(self, false);
        EnsureContextDetouredFast(self);
    }
};

struct FinishCommandListTag
{
    static HRESULT Handle(
        FinishCommandListFn orig, ID3D11DeviceContext* self,
        BOOL restoreDeferredContextState, ID3D11CommandList** commandList)
    {
        const HRESULT result = orig(self, restoreDeferredContextState, commandList);
        if (g_internalCallDepth > 0 || !self || g_processShutdownStarted.load(std::memory_order_relaxed))
            return result;

        if (ComPtr<FrameCapture> capture = TakePendingCapture(self))
        {
            if (SUCCEEDED(result) && commandList && *commandList)
            {
                ScopedInternalCall internalGuard;
                const HRESULT attach =
                    (*commandList)->SetPrivateDataInterface(kCommandCaptureGuid, capture.Get());
                if (SUCCEEDED(attach))
                    RegisterPendingTaaCommandList(*commandList);
                if ((g_perfTelemetryEnabled.load(std::memory_order_relaxed) &&
                     capture->sequence <= g_config.logTaaProbeFrames) ||
                    (FAILED(attach) && IsLogLevelEnabled(LogLevel::Info)))
                {
                    std::ostringstream line;
                    line << "TAA_COMMAND_FINISHED seq=" << capture->sequence
                         << " commandList=" << *commandList << " attach=" << FormatHResult(attach);
                    LogInfo(line.str());
                }
            }
        }

        ClearPendingOffTaaContext(self);

        if (!restoreDeferredContextState)
        {
            SetTemporalBound(self, 0);
            SetUiCompBound(self, 0);
            SetOutlineBound(self, false);
        }

        EnsureContextDetouredFast(self);
        return result;
    }
};

void DetourSwapChainMethods(IDXGISwapChain* swapChain);

bool IsPrimarySwapChain(IDXGISwapChain* swapChain)
{
    if (!swapChain)
        return false;
    IDXGISwapChain* primarySc = g_primarySwapChain.load(std::memory_order_acquire);
    if (primarySc)
        return swapChain == primarySc;
    ID3D11Device* primaryDev = g_primaryDevice.load(std::memory_order_acquire);
    if (!primaryDev)
        return true;
    ComPtr<ID3D11Device> scDev;
    if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&scDev))) && scDev)
        return scDev.Get() == primaryDev;
    return false;
}

void MaybeLogPostTaaBackBufferProbe(IDXGISwapChain* swapChain)
{
    if (!IsLogLevelEnabled(LogLevel::Info) ||
        g_postTaaBackBufferProbeLogged.load(std::memory_order_relaxed))
        return;

    const uint32_t inW = g_osdInputW.load(std::memory_order_relaxed);
    const uint32_t inH = g_osdInputH.load(std::memory_order_relaxed);
    if (inW == 0 || inH == 0)
        return;

    const uint32_t bbW = g_backBufferW.load(std::memory_order_relaxed);
    const uint32_t bbH = g_backBufferH.load(std::memory_order_relaxed);
    const bool belowNative =
        (bbW > 0 && bbH > 0 && (inW < bbW || inH < bbH)) ||
        (inW < 1920 || inH < 1080);
    if (!belowNative)
        return;

    if (g_postTaaBackBufferProbeLogged.exchange(true, std::memory_order_acq_rel))
        return;

    ScopedInternalCall internalGuard;
    DXGI_SWAP_CHAIN_DESC scDesc{};
    const bool haveDesc = SUCCEEDED(swapChain->GetDesc(&scDesc));
    ComPtr<ID3D11Texture2D> backBuffer;
    D3D11_TEXTURE2D_DESC bbDesc{};
    const bool haveBb = SUCCEEDED(swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) && backBuffer;
    if (haveBb)
        backBuffer->GetDesc(&bbDesc);

    const uint32_t outW = g_osdOutputW.load(std::memory_order_relaxed);
    const uint32_t outH = g_osdOutputH.load(std::memory_order_relaxed);

    std::ostringstream line;
    line << "POST_TAA_BACKBUFFER_PROBE"
         << " taaIn=" << inW << 'x' << inH
         << " taaOut=" << outW << 'x' << outH;
    if (haveBb)
    {
        line << " backBuffer=" << bbDesc.Width << 'x' << bbDesc.Height
             << " bbFormat=" << FormatDxgiFormat(bbDesc.Format)
             << " bbBind=0x" << std::hex << bbDesc.BindFlags << std::dec;
    }
    if (haveDesc)
    {
        line << " swapEffect=" << SwapEffectName(scDesc.SwapEffect)
             << " buffers=" << scDesc.BufferCount
             << " scFlags=0x" << std::hex << scDesc.Flags << std::dec
             << " windowed=" << (scDesc.Windowed ? 1 : 0);
    }
    LogInfo(line.str());
}

struct PresentTag
{
    static HRESULT Handle(
        PresentFn orig, IDXGISwapChain* self, UINT syncInterval, UINT flags)
    {
        UINT effectiveFlags = flags;
        bool addedAllowTearing = false;

        if (g_internalCallDepth == 0 && !g_processShutdownStarted.load(std::memory_order_acquire))
        {
            const uint64_t count = g_swapChainPresentCount.fetch_add(1, std::memory_order_acq_rel) + 1;
            if (count == 1)
            {
                LogInfo("DXGI_SWAPCHAIN_FIRST_PRESENT swapChain=" +
                        FormatHex(reinterpret_cast<uintptr_t>(self), 16));
            }

            const bool isPrimary = IsPrimarySwapChain(self);
            if ((flags & DXGI_PRESENT_TEST) == 0 && isPrimary)
            {
                g_lastSwapChainSyncInterval.store(syncInterval, std::memory_order_relaxed);
                g_cpuTweaks.ApplyToRenderThread(true);
                EnsureQpcFrequency();
                const int64_t nowQpc = ReadQpc();
                if (g_osdFpsWindowStartQpc == 0)
                {
                    g_osdFpsWindowStartQpc = nowQpc;
                    g_osdFpsWindowFrames = 0;
                }
                ++g_osdFpsWindowFrames;
                const double windowMs = static_cast<double>(nowQpc - g_osdFpsWindowStartQpc) * g_qpcTicksToMs;
                if (windowMs >= 350.0 && g_osdFpsWindowFrames > 0)
                {
                    g_osdSmoothedFrameMs = static_cast<float>(windowMs / static_cast<double>(g_osdFpsWindowFrames));
                    g_osdSmoothedFps = static_cast<float>(static_cast<double>(g_osdFpsWindowFrames) * 1000.0 / windowMs);
                    g_osdFpsWindowStartQpc = nowQpc;
                    g_osdFpsWindowFrames = 0;
                }

                MaybeLogPostTaaBackBufferProbe(self);

                ID3D11Device* primary = g_primaryDevice.load(std::memory_order_acquire);
                if (primary)
                {
                    ScopedInternalCall internalGuard;
                    ID3D11DeviceContext* immCtx{};
                    primary->GetImmediateContext(&immCtx);
                    if (immCtx)
                    {
                        if (count <= 5 || (count % 120) == 0)
                        {
                            g_primaryImmediateContext.store(immCtx, std::memory_order_release);
                            EnsureContextDetouredFast(immCtx);
                        }

                        if (g_showOsd.load(std::memory_order_relaxed))
                        {
                            OsdSnapshot snap{};
                            snap.xessEnabled = g_xessSrEnabled.load(std::memory_order_acquire);
                            snap.xessActive = g_osdXessActive.load(std::memory_order_relaxed);
                            snap.xessFailed = g_osdXessFailed.load(std::memory_order_relaxed);
                            snap.qualityName = g_osdQualityName.load(std::memory_order_relaxed);
                            snap.backendTag = g_osdBackendTag.load(std::memory_order_relaxed);
                            snap.debugMode = static_cast<DebugViewMode>(g_debugViewMode.load(std::memory_order_acquire));
                            snap.fps = g_osdSmoothedFps;
                            snap.frameMs = g_osdSmoothedFrameMs;
                            snap.inputWidth = g_osdInputW.load(std::memory_order_relaxed);
                            snap.inputHeight = g_osdInputH.load(std::memory_order_relaxed);
                            snap.outputWidth = g_osdOutputW.load(std::memory_order_relaxed);
                            snap.outputHeight = g_osdOutputH.load(std::memory_order_relaxed);
                            if (snap.inputWidth == 0 || snap.outputWidth == 0)
                            {
                                const uint32_t bbW = g_backBufferW.load(std::memory_order_relaxed);
                                const uint32_t bbH = g_backBufferH.load(std::memory_order_relaxed);
                                if (snap.inputWidth == 0) { snap.inputWidth = bbW; snap.inputHeight = bbH; }
                                if (snap.outputWidth == 0) { snap.outputWidth = bbW; snap.outputHeight = bbH; }
                            }

                            std::lock_guard<std::mutex> osdLock(g_osdMutex);
                            g_osdOverlay.RenderToSwapChain(immCtx, self, snap, g_config.overlayScale);
                        }
                        immCtx->Release();
                    }
                }
            }
            else if (count <= 5 || (count % 120) == 0)
            {
                ID3D11Device* primary = g_primaryDevice.load(std::memory_order_acquire);
                if (primary)
                {
                    ScopedInternalCall internalGuard;
                    ID3D11DeviceContext* immCtx{};
                    primary->GetImmediateContext(&immCtx);
                    if (immCtx)
                    {
                        g_primaryImmediateContext.store(immCtx, std::memory_order_release);
                        EnsureContextDetouredFast(immCtx);
                        immCtx->Release();
                    }
                }
            }

            if (self == g_flipModelSwapChain.load(std::memory_order_acquire) &&
                g_flipModelAllowTearing.load(std::memory_order_acquire) &&
                syncInterval == 0 &&
                (flags & DXGI_PRESENT_TEST) == 0 &&
                (flags & DXGI_PRESENT_ALLOW_TEARING) == 0 &&
                !g_swapChainFullscreen.load(std::memory_order_acquire))
            {
                effectiveFlags |= DXGI_PRESENT_ALLOW_TEARING;
                addedAllowTearing = true;
            }
        }

        HRESULT hr = orig(self, syncInterval, effectiveFlags);
        if (FAILED(hr) && addedAllowTearing)
        {
            // E.g. Alt+Enter switched to exclusive fullscreen or DWM/MPO rejected ALLOW_TEARING.
            ScopedInternalCall internalGuard;
            BOOL isFs = FALSE;
            const bool gotFs = SUCCEEDED(self->GetFullscreenState(&isFs, nullptr));
            const bool nowFs = gotFs && (isFs != FALSE);
            if (gotFs)
                g_swapChainFullscreen.store(nowFs, std::memory_order_release);
            else
                g_flipModelAllowTearing.store(false, std::memory_order_release);
            hr = orig(self, syncInterval, flags);
            if (SUCCEEDED(hr) && gotFs && !nowFs &&
                g_flipModelAllowTearing.exchange(false, std::memory_order_acq_rel))
            {
                LogWarn("TWEAKS_TEARING_DISABLED Present with ALLOW_TEARING failed in windowed mode; disabling tearing");
            }
        }

        // Apply pending F6/F7 toggles synchronously at frame boundary right after Present completes.
        if (g_internalCallDepth == 0 && (flags & DXGI_PRESENT_TEST) == 0 &&
            !g_processShutdownStarted.load(std::memory_order_acquire) && IsPrimarySwapChain(self))
        {
            ApplyPendingHotkeys();
        }
        return hr;
    }
};

struct SetFullscreenStateTag
{
    static HRESULT Handle(
        SetFullscreenStateFn orig, IDXGISwapChain* self, BOOL fullscreen, IDXGIOutput* target)
    {
        if (g_processShutdownStarted.load(std::memory_order_relaxed))
            return orig(self, fullscreen, target);
        const HRESULT hr = orig(self, fullscreen, target);
        if (SUCCEEDED(hr) && self == g_flipModelSwapChain.load(std::memory_order_acquire))
            g_swapChainFullscreen.store(fullscreen != FALSE, std::memory_order_release);
        return hr;
    }
};

struct ResizeBuffersTag
{
    static HRESULT Handle(
        ResizeBuffersFn orig, IDXGISwapChain* self, UINT bufferCount,
        UINT width, UINT height, DXGI_FORMAT newFormat, UINT swapChainFlags)
    {
        if (g_processShutdownStarted.load(std::memory_order_relaxed))
            return orig(self, bufferCount, width, height, newFormat, swapChainFlags);
        if (g_internalCallDepth == 0)
        {
            ClearPublishedUpscaleSrv();
            ClearPublishedFgFrame(true);
            ClearCapturedUiLayer();
            g_xessHealthyForSkip.store(false, std::memory_order_relaxed);
            g_postTaaCompositor.OnBeforeResizeBuffers();
            std::lock_guard<std::mutex> osdLock(g_osdMutex);
            ScopedInternalCall internalGuard;
            g_osdOverlay.OnBeforeResizeBuffers();
        }

        UINT effCount = bufferCount;
        DXGI_FORMAT effFormat = newFormat;
        UINT effFlags = swapChainFlags;
        const bool isUpgraded =
            (g_internalCallDepth == 0) &&
            (self == g_flipModelSwapChain.load(std::memory_order_acquire));
        if (isUpgraded)
        {
            if (effCount == 1)
                effCount = 2;
            effFormat = StripSrgbForFlipModel(effFormat);
            if (g_flipModelAllowTearing.load(std::memory_order_acquire))
                effFlags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        }

        HRESULT hr = orig(self, effCount, width, height, effFormat, effFlags);
        if (FAILED(hr) && isUpgraded &&
            (effCount != bufferCount || effFormat != newFormat || effFlags != swapChainFlags))
        {
            LogWarn("TWEAKS_RESIZE_FALLBACK hr=" + FormatHResult(hr) + "; retrying original ResizeBuffers args");
            hr = orig(self, bufferCount, width, height, newFormat, swapChainFlags);
            if (SUCCEEDED(hr))
                g_flipModelAllowTearing.store(false, std::memory_order_release);
        }

        if (SUCCEEDED(hr) && g_internalCallDepth == 0 && IsPrimarySwapChain(self))
        {
            if (width > 0 && height > 0)
            {
                g_backBufferW.store(width, std::memory_order_relaxed);
                g_backBufferH.store(height, std::memory_order_relaxed);
            }
            else
            {
                ScopedInternalCall internalGuard;
                DXGI_SWAP_CHAIN_DESC desc{};
                if (SUCCEEDED(self->GetDesc(&desc)))
                {
                    g_backBufferW.store(desc.BufferDesc.Width, std::memory_order_relaxed);
                    g_backBufferH.store(desc.BufferDesc.Height, std::memory_order_relaxed);
                }
            }
        }
        return hr;
    }
};

void OnSwapChainCreated(const char* apiName, IUnknown* devicePtr, IDXGISwapChain* swapChain, HWND hwnd)
{
    if (!swapChain)
        return;
    ScopedInternalCall internalGuard;
    ComPtr<ID3D11Device> scDevice;
    if (devicePtr)
        devicePtr->QueryInterface(IID_PPV_ARGS(&scDevice));

    ID3D11Device* primary = g_primaryDevice.load(std::memory_order_acquire);
    if (primary && scDevice && scDevice.Get() != primary &&
        g_primaryConfirmedByTaa.load(std::memory_order_acquire))
    {
        return;
    }
    g_primarySwapChain.store(swapChain, std::memory_order_release);
    if (hwnd)
        g_primaryHwnd.store(hwnd, std::memory_order_release);

    DXGI_SWAP_CHAIN_DESC desc{};
    if (SUCCEEDED(swapChain->GetDesc(&desc)))
    {
        g_backBufferW.store(desc.BufferDesc.Width, std::memory_order_relaxed);
        g_backBufferH.store(desc.BufferDesc.Height, std::memory_order_relaxed);
        if (swapChain == g_flipModelSwapChain.load(std::memory_order_acquire))
            g_swapChainFullscreen.store(desc.Windowed == FALSE, std::memory_order_release);
    }

    const uint64_t idx = g_swapChainCreateCount.fetch_add(1) + 1;
    if (idx <= 8)
    {
        std::ostringstream line;
        line << "DXGI_SWAPCHAIN_CREATED api=" << apiName
             << " swapChain=" << swapChain
             << " device=" << scDevice.Get()
             << " hwnd=" << (hwnd ? hwnd : desc.OutputWindow)
             << " size=" << desc.BufferDesc.Width << 'x' << desc.BufferDesc.Height
             << " format=" << FormatDxgiFormat(desc.BufferDesc.Format)
             << " swapEffect=" << SwapEffectName(desc.SwapEffect)
             << " buffers=" << desc.BufferCount
             << " flags=0x" << std::hex << desc.Flags << std::dec
             << " windowed=" << (desc.Windowed ? 1 : 0);
        LogInfo(line.str());
    }
    DetourSwapChainMethods(swapChain);
}

void UpdateOsdFpsAndRenderToTexture(
    ID3D11DeviceContext* immCtx,
    ID3D11Texture2D* backBuffer11,
    ID3D11Texture2D* optionalUiTex11,
    bool proxyActive)
{
    ProxyOsdMetrics pm{};
    if (proxyActive)
    {
        ComPtr<D3D12ProxySwapChain> proxy;
        {
            std::lock_guard<std::mutex> pLock(g_proxySwapChainMutex);
            proxy = g_activeProxySwapChain;
        }
        if (proxy)
            pm = proxy->GetOsdMetrics();
    }

    EnsureQpcFrequency();
    const int64_t nowQpc = ReadQpc();
    if (g_osdFpsWindowStartQpc == 0)
    {
        g_osdFpsWindowStartQpc = nowQpc;
        g_osdFpsWindowFrames = 0;
        g_osdPrevTotalOutFrames = pm.totalOutputFramesPresented;
    }
    ++g_osdFpsWindowFrames;
    const double windowMs = static_cast<double>(nowQpc - g_osdFpsWindowStartQpc) * g_qpcTicksToMs;
    if (windowMs >= 350.0 && g_osdFpsWindowFrames > 0)
    {
        g_osdSmoothedFrameMs = static_cast<float>(windowMs / static_cast<double>(g_osdFpsWindowFrames));
        g_osdSmoothedFps = static_cast<float>(static_cast<double>(g_osdFpsWindowFrames) * 1000.0 / windowMs);
        if (pm.fgAvailable && pm.totalOutputFramesPresented >= g_osdPrevTotalOutFrames)
        {
            const uint64_t deltaOut = pm.totalOutputFramesPresented - g_osdPrevTotalOutFrames;
            g_osdPrevTotalOutFrames = pm.totalOutputFramesPresented;
            if (deltaOut > 0)
            {
                g_osdSmoothedOutFps = static_cast<float>(static_cast<double>(deltaOut) * 1000.0 / windowMs);
                g_osdSmoothedOutFrameMs = static_cast<float>(windowMs / static_cast<double>(deltaOut));
            }
            else
            {
                g_osdSmoothedOutFps = g_osdSmoothedFps;
                g_osdSmoothedOutFrameMs = g_osdSmoothedFrameMs;
            }
        }
        else
        {
            g_osdPrevTotalOutFrames = pm.totalOutputFramesPresented;
            g_osdSmoothedOutFps = g_osdSmoothedFps;
            g_osdSmoothedOutFrameMs = g_osdSmoothedFrameMs;
        }
        g_osdFpsWindowStartQpc = nowQpc;
        g_osdFpsWindowFrames = 0;
    }

    if (!immCtx || !backBuffer11 || !g_showOsd.load(std::memory_order_relaxed))
        return;

    OsdSnapshot snap{};
    snap.xessEnabled = g_xessSrEnabled.load(std::memory_order_acquire);
    snap.xessActive = g_osdXessActive.load(std::memory_order_relaxed);
    snap.xessFailed = g_osdXessFailed.load(std::memory_order_relaxed);
    snap.qualityName = g_osdQualityName.load(std::memory_order_relaxed);
    snap.backendTag = g_osdBackendTag.load(std::memory_order_relaxed);
    snap.proxyActive = proxyActive;
    snap.xellAvailable = pm.xellAvailable;
    snap.xellEnabled = pm.xellEnabled;
    snap.xellLatencyMs = pm.xellLatencyMs;
    snap.fgAvailable = pm.fgAvailable;
    snap.fgEnabled = pm.fgEnabled;
    snap.fgMenuPaused = pm.fgMenuPaused;
    snap.fgActive = pm.fgActive;
    snap.fgMultiplier = pm.fgMultiplier;
    snap.fgTargetOutputFps = pm.fgTargetOutputFps;
    snap.debugMode = static_cast<DebugViewMode>(g_debugViewMode.load(std::memory_order_acquire));
    snap.fps = g_osdSmoothedFps;
    snap.frameMs = g_osdSmoothedFrameMs;
    snap.outFps = g_osdSmoothedOutFps;
    snap.outFrameMs = g_osdSmoothedOutFrameMs;
    snap.inputWidth = g_osdInputW.load(std::memory_order_relaxed);
    snap.inputHeight = g_osdInputH.load(std::memory_order_relaxed);
    snap.outputWidth = g_osdOutputW.load(std::memory_order_relaxed);
    snap.outputHeight = g_osdOutputH.load(std::memory_order_relaxed);
    if (snap.inputWidth == 0 || snap.outputWidth == 0)
    {
        const uint32_t bbW = g_backBufferW.load(std::memory_order_relaxed);
        const uint32_t bbH = g_backBufferH.load(std::memory_order_relaxed);
        if (snap.inputWidth == 0) { snap.inputWidth = bbW; snap.inputHeight = bbH; }
        if (snap.outputWidth == 0) { snap.outputWidth = bbW; snap.outputHeight = bbH; }
    }

    std::lock_guard<std::mutex> osdLock(g_osdMutex);
    g_osdOverlay.RenderToTextures(immCtx, backBuffer11, optionalUiTex11, snap, g_config.overlayScale);
}

ProxySwapChainCallbacks MakeProxySwapChainCallbacks()
{
    ProxySwapChainCallbacks cb{};
    cb.onAcquireFgFrame = []() -> FgFramePacket {
        FgFramePacket out{};
        // Lock-free per-frame DrawInstancedIndirect delta from existing per-thread perf slots.
        const uint64_t curDrawInd = SumDrawIndirectCalls();
        uint32_t frameDrawInd = 0;
        bool hasDrawInd = false;
        if (g_prevFgPresentDrawIndInit)
        {
            const uint64_t delta = (curDrawInd >= g_prevFgPresentDrawInd)
                ? (curDrawInd - g_prevFgPresentDrawInd)
                : 0ull;
            frameDrawInd = static_cast<uint32_t>(std::min<uint64_t>(delta, UINT32_MAX));
            hasDrawInd = true;
        }
        g_prevFgPresentDrawInd = curDrawInd;
        g_prevFgPresentDrawIndInit = true;
        out.drawIndirectCount = frameDrawInd;
        out.hasDrawIndirectCount = hasDrawInd;

        const uint64_t curPresentIdx = g_swapChainPresentCount.load(std::memory_order_acquire);
        auto drainCapturedUiLayers = []() {
            {
                std::lock_guard<std::mutex> uiLock(g_capturedUi.mutex);
                g_capturedUi.lastConsumedSeq = g_capturedUi.captureSeq;
            }
            {
                std::lock_guard<std::mutex> hLock(g_capturedHudless.mutex);
                g_capturedHudless.lastConsumedSeq = g_capturedHudless.captureSeq;
            }
        };

        if (g_processShutdownStarted.load(std::memory_order_acquire) ||
            g_debugViewMode.load(std::memory_order_acquire) != static_cast<uint32_t>(DebugViewMode::Off))
        {
            drainCapturedUiLayers();
            return out;
        }
        {
            std::lock_guard<std::mutex> fgLock(g_publishedFg.mutex);
            if (!g_publishedFg.packet.valid3dFrame ||
                g_publishedFg.publishedSeq == 0 ||
                g_publishedFg.publishedSeq == g_publishedFg.lastConsumedSeq)
            {
                // Menu / loading screen / non-3D Present without a fresh TAA frame:
                // disable FG for this Present, drain any UI capture from this frame, and reset history when 3D resumes.
                g_publishedFg.pendingResetHistory = true;
                drainCapturedUiLayers();
                return out;
            }
            g_publishedFg.lastConsumedSeq = g_publishedFg.publishedSeq;
            out = g_publishedFg.packet;
            out.drawIndirectCount = frameDrawInd;
            out.hasDrawIndirectCount = hasDrawInd;
            out.uiFreshThisFrame = false;
            out.uiCompGamma = g_observedUiCompGamma.load(std::memory_order_acquire);
            g_publishedFg.packet.resetHistory = false;
        }
        if (g_config.xessFgUiMode != XeSSFGUiMode::None)
        {
            {
                std::lock_guard<std::mutex> uiLock(g_capturedUi.mutex);
                const bool freshUi =
                    g_capturedUi.tex11 &&
                    g_capturedUi.captureSeq != g_capturedUi.lastConsumedSeq &&
                    g_capturedUi.capturedAtPresent == curPresentIdx;
                g_capturedUi.lastConsumedSeq = g_capturedUi.captureSeq;
                if (freshUi)
                {
                    out.uiTex11 = g_capturedUi.tex11;
                    out.uiWidth = g_capturedUi.width;
                    out.uiHeight = g_capturedUi.height;
                    out.uiFormat = g_capturedUi.format;
                    out.uiFreshThisFrame = true;
                }
            }
            if (!IsHudlessColorAllowedForFg())
            {
                {
                    std::lock_guard<std::mutex> hLock(g_capturedHudless.mutex);
                    g_capturedHudless.lastConsumedSeq = g_capturedHudless.captureSeq;
                }
                out.hudlessColor11.Reset();
                out.hudlessWidth = 0;
                out.hudlessHeight = 0;
                out.hudlessFormat = DXGI_FORMAT_UNKNOWN;
            }
            else
            {
                std::lock_guard<std::mutex> hLock(g_capturedHudless.mutex);
                const bool freshHudless =
                    !out.hudlessColor11 &&
                    g_capturedHudless.tex11 &&
                    g_capturedHudless.captureSeq != g_capturedHudless.lastConsumedSeq &&
                    g_capturedHudless.capturedAtPresent == curPresentIdx;
                g_capturedHudless.lastConsumedSeq = g_capturedHudless.captureSeq;
                if (freshHudless)
                {
                    out.hudlessColor11 = g_capturedHudless.tex11;
                    out.hudlessWidth = g_capturedHudless.width;
                    out.hudlessHeight = g_capturedHudless.height;
                    out.hudlessFormat = g_capturedHudless.format;
                }
            }
        }
        else
        {
            drainCapturedUiLayers();
        }
        return out;
    };
    cb.onBeforePresent = [](
        ID3D11DeviceContext* immCtx,
        ID3D11Texture2D* backBuffer11,
        ID3D11Texture2D* optionalUiTex11) {
        if (g_processShutdownStarted.load(std::memory_order_acquire))
            return;
        g_cpuTweaks.ApplyToRenderThread(true);
        const uint64_t count = g_swapChainPresentCount.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (count == 1)
            LogInfo("DXGI_PROXY_SWAPCHAIN_FIRST_PRESENT");
        if (immCtx && (count <= 5 || (count % 120) == 0))
        {
            g_primaryImmediateContext.store(immCtx, std::memory_order_release);
            EnsureContextDetouredFast(immCtx);
        }
        PollUiCompGammaProbe(immCtx);
        UpdateOsdFpsAndRenderToTexture(immCtx, backBuffer11, optionalUiTex11, true);
    };
    cb.onAfterPresent = []() {
        if (!g_processShutdownStarted.load(std::memory_order_acquire))
            ApplyPendingHotkeys();
    };
    cb.onBeforeResizeBuffers = []() {
        ClearPublishedUpscaleSrv();
        ClearPublishedFgFrame(true);
        ClearCapturedUiLayer();
        g_xessHealthyForSkip.store(false, std::memory_order_relaxed);
        g_postTaaCompositor.OnBeforeResizeBuffers();
        std::lock_guard<std::mutex> osdLock(g_osdMutex);
        g_osdOverlay.OnBeforeResizeBuffers();
    };
    cb.onAfterResizeBuffers = [](uint32_t w, uint32_t h) {
        if (w > 0 && h > 0)
        {
            g_backBufferW.store(w, std::memory_order_relaxed);
            g_backBufferH.store(h, std::memory_order_relaxed);
        }
    };
    cb.onFgStateChanged = [](bool fgEnabled, uint32_t /*multiplier*/) {
        g_xessFgActiveForCapture.store(fgEnabled, std::memory_order_release);
        if (!fgEnabled)
        {
            g_xessFgMenuPaused.store(false, std::memory_order_release);
            g_xessFgCb2Paused.store(false, std::memory_order_release);
            ClearPublishedFgFrame(true);
        }
        else
        {
            RequestFgHistoryReset();
        }
        SyncCb2TrackingFlag();
        UpdateCaptureActiveFlag();
    };
    cb.onMenuPauseChanged = [](bool menuPaused, bool pauseCb2Tracking) {
        // During MENU_PAUSE, pause ONLY CPU cb2 tracking (keep t85 UI capture running so
        // exiting menus/map never misses or lags the current-frame UI texture).
        g_xessFgMenuPaused.store(menuPaused, std::memory_order_release);
        g_xessFgCb2Paused.store(pauseCb2Tracking, std::memory_order_release);
        SyncCb2TrackingFlag();
    };
    return cb;
}

struct CreateSwapChainTag
{
    static HRESULT Handle(
        CreateSwapChainFn orig, IDXGIFactory* self, IUnknown* device,
        DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** swapChain)
    {
        thread_local uint32_t depth = 0;
        const bool outer = (depth == 0 && g_internalCallDepth == 0);
        ScopedCounter guard(depth);

        ComPtr<ID3D11Device> scDev;
        bool isPrimaryWindowedNoMsaa = false;
        if (outer && desc && device && desc->SampleDesc.Count <= 1 && desc->Windowed != FALSE)
        {
            ScopedInternalCall internalGuard;
            if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&scDev))) && scDev &&
                IsPrimaryOrPreConfirm(scDev.Get()))
            {
                isPrimaryWindowedNoMsaa = true;
            }
        }

        if (isPrimaryWindowedNoMsaa && g_config.proxySwapChainEnable && desc->OutputWindow && swapChain)
        {
            DXGI_SWAP_CHAIN_DESC1 reqDesc1{};
            reqDesc1.Width = desc->BufferDesc.Width;
            reqDesc1.Height = desc->BufferDesc.Height;
            reqDesc1.Format = desc->BufferDesc.Format;
            reqDesc1.Stereo = FALSE;
            reqDesc1.SampleDesc = desc->SampleDesc;
            reqDesc1.BufferUsage = desc->BufferUsage;
            reqDesc1.BufferCount = desc->BufferCount;
            reqDesc1.Scaling = DXGI_SCALING_STRETCH;
            reqDesc1.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            reqDesc1.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
            reqDesc1.Flags = desc->Flags;

            D3D12ProxySwapChain* proxy = D3D12ProxySwapChain::Create(
                self, scDev.Get(), desc->OutputWindow, reqDesc1, nullptr, nullptr,
                g_config, g_dllSearchDirOverride, MakeProxySwapChainCallbacks());
            if (proxy)
            {
                {
                    std::lock_guard<std::mutex> pLock(g_proxySwapChainMutex);
                    g_activeProxySwapChain = proxy;
                }
                g_proxySwapChainActive.store(true, std::memory_order_release);
                g_primarySwapChain.store(proxy, std::memory_order_release);
                g_primaryHwnd.store(desc->OutputWindow, std::memory_order_release);
                g_backBufferW.store(proxy->Width(), std::memory_order_relaxed);
                g_backBufferH.store(proxy->Height(), std::memory_order_relaxed);
                g_xessFgActiveForCapture.store(proxy->IsXeSSFGActiveForCapture(), std::memory_order_release);
                SyncCb2TrackingFlag();
                UpdateCaptureActiveFlag();
                *swapChain = proxy; // Transfers initial ref to caller.
                return S_OK;
            }
        }

        const bool canUpgrade = isPrimaryWindowedNoMsaa && g_config.tweakForceFlipModel;

        HRESULT result = E_FAIL;
        if (canUpgrade)
        {
            DXGI_SWAP_CHAIN_DESC modDesc = *desc;
            const DXGI_SWAP_EFFECT origEffect = modDesc.SwapEffect;
            const UINT origBuffers = modDesc.BufferCount;
            modDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            if (modDesc.BufferCount < 2)
                modDesc.BufferCount = 2;
            modDesc.BufferDesc.Format = StripSrgbForFlipModel(modDesc.BufferDesc.Format);

            bool tearingSupported = false;
            {
                ScopedInternalCall internalGuard;
                tearingSupported = QueryFactoryAllowTearing(self);
            }
            if (tearingSupported)
                modDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

            result = orig(self, device, &modDesc, swapChain);
            if (SUCCEEDED(result) && swapChain && *swapChain)
            {
                g_flipModelSwapChain.store(*swapChain, std::memory_order_release);
                g_flipModelAllowTearing.store(tearingSupported, std::memory_order_release);
                g_swapChainFullscreen.store(false, std::memory_order_release);
                std::ostringstream msg;
                msg << "TWEAKS_APPLIED tweak=ForceFlipModel api=CreateSwapChain"
                    << " swapEffect=" << SwapEffectName(modDesc.SwapEffect)
                    << " (orig=" << SwapEffectName(origEffect) << ")"
                    << " buffers=" << modDesc.BufferCount << " (orig=" << origBuffers << ")"
                    << " tearingSupported=" << (tearingSupported ? 1 : 0)
                    << " scFlags=0x" << std::hex << modDesc.Flags << std::dec;
                LogInfo(msg.str());
            }
            else
            {
                LogWarn("TWEAKS_FLIP_FALLBACK api=CreateSwapChain hr=" + FormatHResult(result) +
                        "; retrying with original DXGI_SWAP_CHAIN_DESC");
                result = orig(self, device, desc, swapChain);
            }
        }
        else
        {
            result = orig(self, device, desc, swapChain);
        }

        if (outer && SUCCEEDED(result) && swapChain && *swapChain)
            OnSwapChainCreated("IDXGIFactory::CreateSwapChain", device, *swapChain, desc ? desc->OutputWindow : nullptr);
        return result;
    }
};

struct CreateSwapChainForHwndTag
{
    static HRESULT Handle(
        CreateSwapChainForHwndFn orig, IDXGIFactory2* self, IUnknown* device, HWND hwnd,
        const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,
        IDXGIOutput* restrictToOutput, IDXGISwapChain1** swapChain)
    {
        thread_local uint32_t depth = 0;
        const bool outer = (depth == 0 && g_internalCallDepth == 0);
        ScopedCounter guard(depth);

        const bool windowed = (!fullscreenDesc || fullscreenDesc->Windowed != FALSE);
        ComPtr<ID3D11Device> scDev;
        bool isPrimaryWindowedNoMsaa = false;
        if (outer && desc && device && desc->SampleDesc.Count <= 1 && windowed)
        {
            ScopedInternalCall internalGuard;
            if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&scDev))) && scDev &&
                IsPrimaryOrPreConfirm(scDev.Get()))
            {
                isPrimaryWindowedNoMsaa = true;
            }
        }

        if (isPrimaryWindowedNoMsaa && g_config.proxySwapChainEnable && hwnd && swapChain)
        {
            D3D12ProxySwapChain* proxy = D3D12ProxySwapChain::Create(
                self, scDev.Get(), hwnd, *desc, fullscreenDesc, restrictToOutput,
                g_config, g_dllSearchDirOverride, MakeProxySwapChainCallbacks());
            if (proxy)
            {
                {
                    std::lock_guard<std::mutex> pLock(g_proxySwapChainMutex);
                    g_activeProxySwapChain = proxy;
                }
                g_proxySwapChainActive.store(true, std::memory_order_release);
                g_primarySwapChain.store(proxy, std::memory_order_release);
                g_primaryHwnd.store(hwnd, std::memory_order_release);
                g_backBufferW.store(proxy->Width(), std::memory_order_relaxed);
                g_backBufferH.store(proxy->Height(), std::memory_order_relaxed);
                g_xessFgActiveForCapture.store(proxy->IsXeSSFGActiveForCapture(), std::memory_order_release);
                SyncCb2TrackingFlag();
                UpdateCaptureActiveFlag();
                *swapChain = proxy; // Transfers initial ref to caller.
                return S_OK;
            }
        }

        const bool canUpgrade = isPrimaryWindowedNoMsaa && g_config.tweakForceFlipModel;

        HRESULT result = E_FAIL;
        if (canUpgrade)
        {
            DXGI_SWAP_CHAIN_DESC1 modDesc = *desc;
            const DXGI_SWAP_EFFECT origEffect = modDesc.SwapEffect;
            const UINT origBuffers = modDesc.BufferCount;
            modDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            if (modDesc.BufferCount < 2)
                modDesc.BufferCount = 2;
            modDesc.Format = StripSrgbForFlipModel(modDesc.Format);

            bool tearingSupported = false;
            {
                ScopedInternalCall internalGuard;
                tearingSupported = QueryFactoryAllowTearing(self);
            }
            if (tearingSupported)
                modDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

            result = orig(self, device, hwnd, &modDesc, fullscreenDesc, restrictToOutput, swapChain);
            if (SUCCEEDED(result) && swapChain && *swapChain)
            {
                g_flipModelSwapChain.store(*swapChain, std::memory_order_release);
                g_flipModelAllowTearing.store(tearingSupported, std::memory_order_release);
                g_swapChainFullscreen.store(false, std::memory_order_release);
                std::ostringstream msg;
                msg << "TWEAKS_APPLIED tweak=ForceFlipModel api=CreateSwapChainForHwnd"
                    << " swapEffect=" << SwapEffectName(modDesc.SwapEffect)
                    << " (orig=" << SwapEffectName(origEffect) << ")"
                    << " buffers=" << modDesc.BufferCount << " (orig=" << origBuffers << ")"
                    << " tearingSupported=" << (tearingSupported ? 1 : 0)
                    << " scFlags=0x" << std::hex << modDesc.Flags << std::dec;
                LogInfo(msg.str());
            }
            else
            {
                LogWarn("TWEAKS_FLIP_FALLBACK api=CreateSwapChainForHwnd hr=" + FormatHResult(result) +
                        "; retrying with original DXGI_SWAP_CHAIN_DESC1");
                result = orig(self, device, hwnd, desc, fullscreenDesc, restrictToOutput, swapChain);
            }
        }
        else
        {
            result = orig(self, device, hwnd, desc, fullscreenDesc, restrictToOutput, swapChain);
        }

        if (outer && SUCCEEDED(result) && swapChain && *swapChain)
            OnSwapChainCreated("IDXGIFactory2::CreateSwapChainForHwnd", device, *swapChain, hwnd);
        return result;
    }
};

void DetourDeviceMethods(ID3D11Device* device)
{
    if (!device)
        return;
    void** table = *reinterpret_cast<void***>(device);
    MultiDetour<CreateBufferTag, CreateBufferFn>::EnsureDetoured(table[3], "ID3D11Device::CreateBuffer", 3);
    MultiDetour<CreatePixelShaderTag, CreatePixelShaderFn>::EnsureDetoured(table[15], "ID3D11Device::CreatePixelShader", 15);
    if (g_config.xessSrMipBias != 0.0f)
        MultiDetour<CreateSamplerStateTag, CreateSamplerStateFn>::EnsureDetoured(table[23], "ID3D11Device::CreateSamplerState", 23);
    MultiDetour<CreateDeferredContextTag, CreateDeferredContextFn>::EnsureDetoured(table[27], "ID3D11Device::CreateDeferredContext", 27);
    MultiDetour<GetImmediateContextTag, GetImmediateContextFn>::EnsureDetoured(table[40], "ID3D11Device::GetImmediateContext", 40);

    ComPtr<ID3D11Device1> device1;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device1))) && device1)
    {
        void** table1 = *reinterpret_cast<void***>(device1.Get());
        MultiDetour<GetImmediateContext1Tag, GetImmediateContext1Fn>::EnsureDetoured(table1[43], "ID3D11Device1::GetImmediateContext1", 43);
        MultiDetour<CreateDeferredContext1Tag, CreateDeferredContext1Fn>::EnsureDetoured(table1[44], "ID3D11Device1::CreateDeferredContext1", 44);
    }
}

void DetourContextMethods(ID3D11DeviceContext* context)
{
    if (!context)
        return;
    void** table = *reinterpret_cast<void***>(context);
    // Minimal context hook set:
    // - Draw (slot 13): UICompositing t86 swap + OutlineParams redirect
    // - DrawInstancedIndirect (slot 40): AC Odyssey TemporalAA capture/skip
    MultiDetour<PSSetShaderTag, PSSetShaderFn>::EnsureDetoured(table[9], "ID3D11DeviceContext::PSSetShader", 9);
    MultiDetour<DrawTag, DrawFn>::EnsureDetoured(table[13], "ID3D11DeviceContext::Draw", 13);
    MultiDetour<MapTag, MapFn>::EnsureDetoured(table[14], "ID3D11DeviceContext::Map", 14);
    MultiDetour<UnmapTag, UnmapFn>::EnsureDetoured(table[15], "ID3D11DeviceContext::Unmap", 15);
    MultiDetour<DrawInstancedIndirectTag, DrawInstancedIndirectFn>::EnsureDetoured(table[40], "ID3D11DeviceContext::DrawInstancedIndirect", 40);
    MultiDetour<UpdateSubresourceTag, UpdateSubresourceFn>::EnsureDetoured(table[48], "ID3D11DeviceContext::UpdateSubresource", 48);
    MultiDetour<ExecuteCommandListTag, ExecuteCommandListFn>::EnsureDetoured(table[58], "ID3D11DeviceContext::ExecuteCommandList", 58);
    MultiDetour<ClearStateTag, ClearStateFn>::EnsureDetoured(table[110], "ID3D11DeviceContext::ClearState", 110);
    MultiDetour<FinishCommandListTag, FinishCommandListFn>::EnsureDetoured(table[114], "ID3D11DeviceContext::FinishCommandList", 114);
}

void DetourSwapChainMethods(IDXGISwapChain* swapChain)
{
    if (!swapChain)
        return;
    void** table = *reinterpret_cast<void***>(swapChain);
    MultiDetour<PresentTag, PresentFn>::EnsureDetoured(table[8], "IDXGISwapChain::Present", 8);
    MultiDetour<SetFullscreenStateTag, SetFullscreenStateFn>::EnsureDetoured(table[10], "IDXGISwapChain::SetFullscreenState", 10);
    MultiDetour<ResizeBuffersTag, ResizeBuffersFn>::EnsureDetoured(table[13], "IDXGISwapChain::ResizeBuffers", 13);
}

void DetourFactoryForDevice(ID3D11Device* device)
{
    if (!device)
        return;
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) ||
        FAILED(dxgiDevice->GetAdapter(&adapter)))
    {
        return;
    }
    ComPtr<IDXGIFactory> factory;
    if (SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(&factory))) && factory)
    {
        void** table = *reinterpret_cast<void***>(factory.Get());
        MultiDetour<CreateSwapChainTag, CreateSwapChainFn>::EnsureDetoured(
            table[10], "IDXGIFactory::CreateSwapChain", 10);
    }
    ComPtr<IDXGIFactory2> factory2;
    if (SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(&factory2))) && factory2)
    {
        void** table2 = *reinterpret_cast<void***>(factory2.Get());
        MultiDetour<CreateSwapChainForHwndTag, CreateSwapChainForHwndFn>::EnsureDetoured(
            table2[15], "IDXGIFactory2::CreateSwapChainForHwnd", 15);
    }
}

void OnD3D11DeviceCreated(
    const char* apiName,
    void* returnAddr,
    D3D_DRIVER_TYPE driverType,
    UINT creationFlags,
    const DXGI_SWAP_CHAIN_DESC* swapChainDesc,
    IDXGISwapChain* swapChain,
    ID3D11Device* device,
    ID3D11DeviceContext* immediateContext)
{
    if (!device)
        return;

    ScopedInternalCall internalGuard;

    bool callerIsGameExe = false;
    const std::string callerDesc = DescribeAddressModule(returnAddr, &callerIsGameExe);

    DXGI_ADAPTER_DESC1 adapterDesc{};
    bool haveAdapterDesc = false;
    {
        ComPtr<IDXGIDevice> dxgiDevice;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIAdapter1> adapter1;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) &&
            SUCCEEDED(dxgiDevice->GetAdapter(&adapter)) &&
            SUCCEEDED(adapter.As(&adapter1)) &&
            SUCCEEDED(adapter1->GetDesc1(&adapterDesc)))
        {
            haveAdapterDesc = true;
        }
    }

    const bool isSoftware = IsSoftwareDriverType(driverType) ||
        (haveAdapterDesc && (adapterDesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0);
    const bool hasSwapChain = (swapChain != nullptr);
    const HWND hwnd = swapChainDesc ? swapChainDesc->OutputWindow : nullptr;

    const char* action = "hooked-primary";
    if (isSoftware)
    {
        g_softwareDevicesIgnored.fetch_add(1, std::memory_order_relaxed);
        action = "ignored-software";
    }
    else if (g_primaryConfirmedByTaa.load(std::memory_order_acquire) &&
             device != g_primaryDevice.load(std::memory_order_acquire))
    {
        g_secondaryDevicesIgnored.fetch_add(1, std::memory_order_relaxed);
        action = "ignored-secondary";
    }
    else
    {
        ID3D11Device* curPrimary = g_primaryDevice.load(std::memory_order_acquire);
        if (!curPrimary ||
            (!g_primaryConfirmedByTaa.load(std::memory_order_acquire) && (callerIsGameExe || hasSwapChain)))
        {
            g_primaryDevice.store(device, std::memory_order_release);
            if (hwnd)
                g_primaryHwnd.store(hwnd, std::memory_order_release);
        }
    }

    const uint64_t callCount = g_d3dCreateCallCount.fetch_add(1) + 1;
    if (callCount <= 40 || (callCount % 50) == 0)
    {
        std::ostringstream line;
        line << "D3D11_CREATE#" << callCount
             << " api=" << apiName
             << " caller=" << callerDesc
             << " driver=" << DriverTypeName(driverType)
             << " flags=" << FormatHex(creationFlags)
             << " fl=" << FormatHex(static_cast<uint32_t>(device->GetFeatureLevel()), 4)
             << " device=" << device
             << " swapChain=" << (hasSwapChain ? 1 : 0)
             << " hwnd=" << hwnd;
        if (haveAdapterDesc)
        {
            line << " adapter=\"" << Utf8FromWide(adapterDesc.Description) << "\""
                 << " vendor=" << FormatHex(adapterDesc.VendorId, 4)
                 << " devId=" << FormatHex(adapterDesc.DeviceId, 4)
                 << " luid=" << FormatHex(adapterDesc.AdapterLuid.HighPart, 8) << ':'
                 << FormatHex(adapterDesc.AdapterLuid.LowPart, 8)
                 << " vramMB=" << (adapterDesc.DedicatedVideoMemory / (1024ull * 1024ull));
        }
        line << " action=" << action;
        LogInfo(line.str());
    }

    if (isSoftware || std::strcmp(action, "ignored-secondary") == 0)
        return;

    if (g_config.tweakMaxFrameLatency > 0 && device == g_primaryDevice.load(std::memory_order_acquire))
    {
        ComPtr<IDXGIDevice1> dxgiDevice1;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice1))) && dxgiDevice1)
        {
            const HRESULT latHr = dxgiDevice1->SetMaximumFrameLatency(g_config.tweakMaxFrameLatency);
            LogInfo("TWEAKS_APPLIED tweak=MaxFrameLatency requested=" +
                    std::to_string(g_config.tweakMaxFrameLatency) +
                    " device=" + FormatHex(reinterpret_cast<uintptr_t>(device), 16) +
                    " hr=" + FormatHResult(latHr));
        }
    }

    DetourDeviceMethods(device);

    ID3D11DeviceContext* ctx = immediateContext;
    if (ctx)
        ctx->AddRef();
    else
        device->GetImmediateContext(&ctx);
    if (ctx)
    {
        g_primaryImmediateContext.store(ctx, std::memory_order_release);
        EnsureContextDetouredFast(ctx);
        ctx->Release();
    }

    DetourFactoryForDevice(device);
    if (swapChain)
        OnSwapChainCreated(apiName, device, swapChain, hwnd);
}

HRESULT WINAPI HookD3D11CreateDevice(
    IDXGIAdapter* adapter, D3D_DRIVER_TYPE driverType, HMODULE software, UINT flags,
    const D3D_FEATURE_LEVEL* featureLevels, UINT featureLevelCount, UINT sdkVersion,
    ID3D11Device** device, D3D_FEATURE_LEVEL* featureLevel, ID3D11DeviceContext** immediateContext)
{
    if (!g_realD3D11CreateDevice)
        return E_FAIL;
    void* caller = _ReturnAddress();
    const bool outer = (g_createDeviceDepth == 0);
    ScopedCounter depthGuard(g_createDeviceDepth);
    const HRESULT result = g_realD3D11CreateDevice(
        adapter, driverType, software, flags, featureLevels, featureLevelCount, sdkVersion,
        device, featureLevel, immediateContext);
    if (outer && SUCCEEDED(result) && device && *device)
    {
        OnD3D11DeviceCreated(
            "D3D11CreateDevice", caller, driverType, flags, nullptr, nullptr, *device,
            immediateContext ? *immediateContext : nullptr);
    }
    return result;
}

HRESULT WINAPI HookD3D11CreateDeviceAndSwapChain(
    IDXGIAdapter* adapter, D3D_DRIVER_TYPE driverType, HMODULE software, UINT flags,
    const D3D_FEATURE_LEVEL* featureLevels, UINT featureLevelCount, UINT sdkVersion,
    const DXGI_SWAP_CHAIN_DESC* swapChainDesc, IDXGISwapChain** swapChain,
    ID3D11Device** device, D3D_FEATURE_LEVEL* featureLevel, ID3D11DeviceContext** immediateContext)
{
    if (!g_realD3D11CreateDeviceAndSwapChain)
        return E_FAIL;
    void* caller = _ReturnAddress();
    const bool outer = (g_createDeviceDepth == 0);
    ScopedCounter depthGuard(g_createDeviceDepth);
    const HRESULT result = g_realD3D11CreateDeviceAndSwapChain(
        adapter, driverType, software, flags, featureLevels, featureLevelCount, sdkVersion,
        swapChainDesc, swapChain, device, featureLevel, immediateContext);
    if (outer && SUCCEEDED(result) && device && *device)
    {
        OnD3D11DeviceCreated(
            "D3D11CreateDeviceAndSwapChain", caller, driverType, flags, swapChainDesc,
            swapChain ? *swapChain : nullptr, *device,
            immediateContext ? *immediateContext : nullptr);
    }
    return result;
}

DWORD WINAPI HotkeyPollWorker(void*)
{
    bool f6WasDown = false;
    bool f7WasDown = false;
    bool f8WasDown = false;
    bool osdWasDown = false;
    bool f11WasDown = false;

    auto drainHotkeyLatch = [&]() {
        const uint32_t keys[] = {
            g_config.hotkeyToggleXeSSSR,
            g_config.hotkeyCycleDebugView,
            g_config.hotkeyToggleXeSSFG,
            g_config.hotkeyToggleOsd,
            g_config.hotkeyToggleXeLL,
        };
        for (uint32_t vk : keys)
        {
            if (vk > 0u && vk <= 255u)
                (void)GetAsyncKeyState(static_cast<int>(vk));
        }
        f6WasDown = false;
        f7WasDown = false;
        f8WasDown = false;
        osdWasDown = false;
        f11WasDown = false;
    };

    // Edge detector combining high bit (currently held) + low bit (brief <16 ms tap completed
    // between polls) without double-triggering on held keys or bounce.
    auto pollKeyEdge = [](uint32_t vk, bool& wasDown) -> bool {
        if (vk == 0u || vk > 255u)
            return false;
        const SHORT state = GetAsyncKeyState(static_cast<int>(vk));
        const bool down = (state & 0x8000) != 0;
        const bool pressedSinceLast = (state & 0x0001) != 0;
        const bool triggered = (!wasDown) && (down || pressedSinceLast);
        wasDown = down;
        return triggered;
    };

    drainHotkeyLatch();

    while (WaitForSingleObject(g_stopHotkeyEvent, 16) == WAIT_TIMEOUT)
    {
        if (g_processShutdownStarted.load(std::memory_order_acquire))
            break;

        const HWND fg = GetForegroundWindow();
        DWORD fgPid{};
        if (fg)
            GetWindowThreadProcessId(fg, &fgPid);
        const bool gameOwnsForeground = (fgPid == GetCurrentProcessId());
        if (!gameOwnsForeground)
        {
            drainHotkeyLatch();
            continue;
        }

        if (pollKeyEdge(g_config.hotkeyToggleXeSSSR, f6WasDown))
        {
            // Never mutate live capture/upscale flags mid-frame; defer to Present frame boundary.
            g_pendingToggleF6Count.fetch_add(1, std::memory_order_release);
        }

        if (pollKeyEdge(g_config.hotkeyCycleDebugView, f7WasDown))
        {
            // Defer to Present frame boundary to keep F7 transitions atomic and flicker-free.
            g_pendingCycleF7Count.fetch_add(1, std::memory_order_release);
        }

        if (pollKeyEdge(g_config.hotkeyToggleXeSSFG, f8WasDown))
        {
            if (g_proxySwapChainActive.load(std::memory_order_acquire))
            {
                std::lock_guard<std::mutex> pLock(g_proxySwapChainMutex);
                if (g_activeProxySwapChain)
                    g_activeProxySwapChain->RequestCycleXeSSFG();
            }
            else
            {
                LogInfo("HOTKEY_F8 ignored (ProxySwapChain is inactive)");
                FlushLogger();
            }
        }

        if (pollKeyEdge(g_config.hotkeyToggleOsd, osdWasDown))
        {
            const bool next = !g_showOsd.load(std::memory_order_relaxed);
            g_showOsd.store(next, std::memory_order_relaxed);
            LogInfo("HOTKEY_OSD vk=" + std::to_string(g_config.hotkeyToggleOsd) +
                    " showOsd=" + (next ? "1" : "0"));
            FlushLogger();
        }

        if (pollKeyEdge(g_config.hotkeyToggleXeLL, f11WasDown))
        {
            if (g_proxySwapChainActive.load(std::memory_order_acquire))
            {
                std::lock_guard<std::mutex> pLock(g_proxySwapChainMutex);
                if (g_activeProxySwapChain)
                    g_activeProxySwapChain->RequestToggleXeLL();
            }
            else
            {
                LogInfo("HOTKEY_XELL ignored (ProxySwapChain is inactive)");
                FlushLogger();
            }
        }
    }
    return 0;
}

void ShutdownRuntimeHooksInternal(bool processDetaching, bool fromExitProcess);

void WINAPI HookExitProcess(UINT exitCode)
{
    g_processShutdownStarted.store(true, std::memory_order_release);
    ShutdownRuntimeHooksInternal(/*processDetaching=*/false, /*fromExitProcess=*/true);
    if (g_realExitProcess)
        g_realExitProcess(exitCode);
    TerminateProcess(GetCurrentProcess(), exitCode);
}
} // namespace

bool InstallRuntimeHooks(HMODULE selfModule, const ModConfig& config)
{
    g_selfModule = selfModule;
    g_config = config;
    g_perfTelemetryEnabled.store(IsLogLevelEnabled(LogLevel::Info), std::memory_order_release);
    g_xessSrEnabled.store(config.xessSrEnabledByDefault, std::memory_order_release);
    g_pendingToggleF6Count.store(0, std::memory_order_relaxed);
    g_pendingCycleF7Count.store(0, std::memory_order_relaxed);
    g_cpuTrackCb2.store(true, std::memory_order_release);
    g_cpuTrackCb4.store(true, std::memory_order_release);
    g_startupProbesDone.store(false, std::memory_order_release);
    g_xessFgActiveForCapture.store(false, std::memory_order_release);
    g_invalidJitterWarnCount.store(0, std::memory_order_relaxed);
    g_hudlessDisabledByGamma.store(false, std::memory_order_release);
    g_hudlessGammaWarnLogged.store(false, std::memory_order_relaxed);
    g_observedUiCompGamma.store(1.0f, std::memory_order_release);
    g_gammaMatchLoggedOnce.store(false, std::memory_order_relaxed);
    g_lastLoggedGammaMatch.store(1.0f, std::memory_order_relaxed);
    g_outlineRedirectFirstLogged.store(false, std::memory_order_relaxed);
    g_outlineCompositeFirstLogged.store(false, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> gLock(g_uiCompGammaProbe.mutex);
        g_uiCompGammaProbe.drawCount = 0;
    }
    ClearPublishedFgFrame(true);
    ClearCapturedUiLayer();
    g_showOsd.store(config.overlayShowOsd, std::memory_order_relaxed);
    g_xessResetRequested.store(true, std::memory_order_relaxed);
    UpdateCaptureActiveFlag();
    EnsureQpcFrequency();

    if (!g_config.enable)
    {
        LogInfo("Mod disabled via ACOdysseyXeSS3.ini [General] Enable=0; hooks not installed");
        return true;
    }

    g_cpuTweaks.Initialize(config);

    bool expected = false;
    if (!g_hooksInstalled.compare_exchange_strong(expected, true))
        return true;

    const MH_STATUS mhInit = MH_Initialize();
    if (mhInit != MH_OK && mhInit != MH_ERROR_ALREADY_INITIALIZED)
    {
        LogError("MH_Initialize failed status=" + std::to_string(static_cast<int>(mhInit)));
        return false;
    }

    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    void* exitProcess = kernel32
        ? reinterpret_cast<void*>(GetProcAddress(kernel32, "ExitProcess"))
        : nullptr;
    if (exitProcess)
    {
        const MH_STATUS status = MH_CreateHook(
            exitProcess, reinterpret_cast<void*>(HookExitProcess),
            reinterpret_cast<void**>(&g_realExitProcess));
        if (status != MH_OK && status != MH_ERROR_ALREADY_CREATED)
            LogWarn("ExitProcess hook unavailable status=" + std::to_string(static_cast<int>(status)));
    }

    HMODULE d3d11 = LoadLibraryExW(L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!d3d11)
    {
        LogError("Failed to load system d3d11.dll");
        return false;
    }

    void* createDevice = reinterpret_cast<void*>(GetProcAddress(d3d11, "D3D11CreateDevice"));
    void* createDeviceAndSwapChain =
        reinterpret_cast<void*>(GetProcAddress(d3d11, "D3D11CreateDeviceAndSwapChain"));
    if (!createDevice ||
        MH_CreateHook(createDevice, reinterpret_cast<void*>(HookD3D11CreateDevice),
            reinterpret_cast<void**>(&g_realD3D11CreateDevice)) != MH_OK)
    {
        LogError("Failed to create D3D11CreateDevice hook");
        return false;
    }

    if (createDeviceAndSwapChain &&
        MH_CreateHook(createDeviceAndSwapChain,
            reinterpret_cast<void*>(HookD3D11CreateDeviceAndSwapChain),
            reinterpret_cast<void**>(&g_realD3D11CreateDeviceAndSwapChain)) != MH_OK)
    {
        LogError("Failed to create D3D11CreateDeviceAndSwapChain hook");
        return false;
    }

    if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK)
    {
        LogError("MH_EnableHook(MH_ALL_HOOKS) failed");
        return false;
    }

    g_stopHotkeyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (g_stopHotkeyEvent)
        g_hotkeyThread = CreateThread(nullptr, 0, HotkeyPollWorker, nullptr, 0, nullptr);

    LogInfo("Stage 4 lock-free shadow-redirect D3D11/DXGI/TAA hooks, native DX11 XeSS-SR, ProxySwapChain, XeLL, XeSS-FG, and hotkey poller enabled");
    FlushLogger();
    return true;
}

namespace
{
void ShutdownRuntimeHooksInternal(bool processDetaching, bool fromExitProcess)
{
    // Immediately quiesce all hot hooks BEFORE tearing down any state (never call MH_DisableHook
    // from ExitProcess to avoid deadlocks with RTSS / Steam / Ubisoft overlays).
    g_processShutdownStarted.store(true, std::memory_order_release);
    g_captureActive.store(false, std::memory_order_release);
    g_trueUpscaleActive.store(false, std::memory_order_release);
    g_xessFgActiveForCapture.store(false, std::memory_order_release);
    g_xessFgMenuPaused.store(false, std::memory_order_release);
    g_xessFgCb2Paused.store(false, std::memory_order_release);
    if (g_stopHotkeyEvent)
        SetEvent(g_stopHotkeyEvent);

    if (processDetaching)
    {
        {
            std::lock_guard<std::mutex> pLock(g_proxySwapChainMutex);
            if (g_activeProxySwapChain)
                g_activeProxySwapChain->ShutdownForExit(true);
        }
        g_xessBridge.Shutdown(true);
        g_cpuTweaks.Shutdown(true);
        ShutdownLogger(true);
        return;
    }

    bool expected = false;
    if (!g_shutdownDone.compare_exchange_strong(expected, true))
        return;

    if (g_hotkeyThread)
    {
        WaitForSingleObject(g_hotkeyThread, 500);
        CloseHandle(g_hotkeyThread);
        g_hotkeyThread = nullptr;
    }
    if (g_stopHotkeyEvent)
    {
        CloseHandle(g_stopHotkeyEvent);
        g_stopHotkeyEvent = nullptr;
    }

    // Safe D3D12 / XeSS-FG / XeLL teardown (saves PSO cache, drains queue12 under proxy mutex_).
    {
        ComPtr<D3D12ProxySwapChain> proxy;
        {
            std::lock_guard<std::mutex> pLock(g_proxySwapChainMutex);
            proxy.Swap(g_activeProxySwapChain);
        }
        g_proxySwapChainActive.store(false, std::memory_order_release);
        if (proxy)
            proxy->ShutdownForExit(false);
    }

    // During HookExitProcess, other game worker threads are still alive until OS ExitProcess
    // terminates them; skip releasing global D3D11 COM resources that may still be referenced
    // in-flight, and keep the log file handle open after flushing.
    if (!fromExitProcess)
    {
        ClearAllPendingCaptures();
        ClearPublishedUpscaleSrv();
        ClearPublishedFgFrame(true);
        ClearCapturedUiLayer(/*releaseGammaProbeDeviceObjects=*/true);
        ClearGpuCbRing();

        {
            std::lock_guard<std::mutex> osdLock(g_osdMutex);
            g_osdOverlay.Reset();
        }
        g_postTaaCompositor.Reset();
        {
            std::lock_guard<std::mutex> lock(g_passMutex);
            g_xessBridge.Shutdown(false);
            g_motionDepthPass.Reset();
        }
    }

    if (IsLogLevelEnabled(LogLevel::Info))
    {
        const HookRuntimeStats stats = GetHookRuntimeStats();
        std::ostringstream summary;
        summary << "HOOK_RUNTIME_SUMMARY primaryConfirmed=" << stats.primaryDeviceConfirmed
                << " temporalShaders=" << stats.temporalShadersCreated
                << " uiCompShaders=" << stats.uiCompShadersCreated
                << " outlineShaders=" << stats.outlineShadersCreated
                << " outlineDraws=" << stats.outlineDrawsRedirected
                << " outlineComposites=" << stats.outlineCompositesExecuted
                << " temporalPsBound=" << stats.temporalPsBoundCount
                << " temporalDraws=" << stats.temporalDrawSeenCount
                << " captureSkipped=" << stats.captureSkippedCount
                << " taaDrawsSkipped=" << g_taaDrawsSkippedCount.load(std::memory_order_relaxed)
                << " taaCaptured=" << stats.taaCapturedCount
                << " taaExecuted=" << stats.taaExecutedCount
                << " xessExecuted=" << stats.xessExecutedCount
                << " uiCompSwaps=" << stats.uiCompSwaps
                << " uiCaptured=" << stats.uiCapturedCount
                << " swIgnored=" << stats.softwareDevicesIgnored
                << " secIgnored=" << stats.secondaryDevicesIgnored
                << " presents=" << stats.swapChainPresents
                << " mipBiasedSamplers=" << stats.mipBiasedSamplers
                << " cb2CpuTrack=" << stats.cpuTrackCb2Active
                << " cb4CpuTrack=" << stats.cpuTrackCb4Active
                << " mapHits(128=" << stats.mapHits128Total
                << ",512=" << stats.mapHits512Total
                << ",2048=" << stats.mapHits2048Total << ")";
        LogInfo(summary.str());
    }
    g_cpuTweaks.Shutdown(false);
    if (fromExitProcess)
        FlushLogger();
    else
        ShutdownLogger(false);
}
} // namespace

void ShutdownRuntimeHooks(bool processDetaching)
{
    ShutdownRuntimeHooksInternal(processDetaching, /*fromExitProcess=*/false);
}

HookRuntimeStats GetHookRuntimeStats()
{
    HookRuntimeStats stats{};
    stats.temporalShadersCreated = g_temporalShaderCount.load(std::memory_order_relaxed);
    stats.temporalPsBoundCount = g_temporalPsBoundCount.load(std::memory_order_relaxed);
    stats.temporalDrawSeenCount = g_temporalDrawSeenCount.load(std::memory_order_relaxed);
    stats.captureSkippedCount = g_captureSkippedCount.load(std::memory_order_relaxed);
    stats.taaDrawsSkippedCount = g_taaDrawsSkippedCount.load(std::memory_order_relaxed);
    stats.taaCapturedCount = g_captureSequence.load(std::memory_order_relaxed);
    stats.taaExecutedCount = g_executedCaptureCount.load(std::memory_order_relaxed);
    stats.xessExecutedCount = g_xessExecutedCount.load(std::memory_order_relaxed);
    stats.primaryDeviceConfirmed = g_primaryConfirmedByTaa.load(std::memory_order_relaxed) ? 1u : 0u;
    stats.softwareDevicesIgnored = g_softwareDevicesIgnored.load(std::memory_order_relaxed);
    stats.secondaryDevicesIgnored = g_secondaryDevicesIgnored.load(std::memory_order_relaxed);
    stats.swapChainPresents = g_swapChainPresentCount.load(std::memory_order_relaxed);
    stats.uiCompShadersCreated = g_uiCompShaderCount.load(std::memory_order_relaxed);
    stats.uiCompSwaps = g_uiCompSwapsTotal.load(std::memory_order_relaxed);
    stats.uiCapturedCount = g_uiCapturedCount.load(std::memory_order_relaxed);
    stats.outlineShadersCreated = g_outlineShaderCount.load(std::memory_order_relaxed);
    stats.outlineDrawsRedirected = g_outlineDrawsRedirectedCount.load(std::memory_order_relaxed);
    stats.outlineCompositesExecuted = g_outlineCompositesExecutedCount.load(std::memory_order_relaxed);
    stats.lastCapturedJitterX = g_lastCapturedJitterX.load(std::memory_order_relaxed);
    stats.lastCapturedJitterY = g_lastCapturedJitterY.load(std::memory_order_relaxed);
    stats.mipBiasedSamplers = g_mipBiasedSamplerCount.load(std::memory_order_relaxed);
    stats.cpuTrackCb2Active = g_cpuTrackCb2.load(std::memory_order_relaxed) ? 1u : 0u;
    stats.cpuTrackCb4Active = g_cpuTrackCb4.load(std::memory_order_relaxed) ? 1u : 0u;
    stats.hudlessDisabledByGamma = g_hudlessDisabledByGamma.load(std::memory_order_relaxed) ? 1u : 0u;
    stats.observedUiCompGamma = g_observedUiCompGamma.load(std::memory_order_relaxed);
    const size_t slotCount = std::min<size_t>(g_perfSlotCount.load(std::memory_order_relaxed), kMaxPerfThreads);
    const auto& slots = PerfSlots();
    uint64_t hits128 = 0;
    uint64_t hits512 = 0;
    uint64_t hits2048 = 0;
    for (size_t i = 0; i < slotCount; ++i)
    {
        hits128 += slots[i].mapHits128.load(std::memory_order_relaxed);
        hits512 += slots[i].mapHits512.load(std::memory_order_relaxed);
        hits2048 += slots[i].mapHits2048.load(std::memory_order_relaxed);
    }
    stats.mapHits128Total = hits128;
    stats.mapHits512Total = hits512;
    stats.mapHits2048Total = hits2048;
    return stats;
}

void SetDebugViewModeForTest(DebugViewMode mode)
{
    AcquireSRWLockExclusive(&g_publishedUpscale.lock);
    g_debugViewMode.store(static_cast<uint32_t>(mode), std::memory_order_release);
    if (mode != DebugViewMode::Off)
    {
        g_trueUpscaleActive.store(false, std::memory_order_release);
        g_xessHealthyForSkip.store(false, std::memory_order_release);
        g_publishedUpscale.srv.Reset();
        g_publishedUpscale.outWidth = 0;
        g_publishedUpscale.outHeight = 0;
    }
    ReleaseSRWLockExclusive(&g_publishedUpscale.lock);
    if (mode != DebugViewMode::Off)
        ClearPublishedFgFrame(true);
    UpdateCaptureActiveFlag();
}

void SetXeSSSREnabledForTest(bool enabled)
{
    AcquireSRWLockExclusive(&g_publishedUpscale.lock);
    g_xessSrEnabled.store(enabled, std::memory_order_release);
    g_trueUpscaleActive.store(false, std::memory_order_release);
    g_xessHealthyForSkip.store(false, std::memory_order_release);
    if (!enabled)
    {
        g_publishedUpscale.srv.Reset();
        g_publishedUpscale.outWidth = 0;
        g_publishedUpscale.outHeight = 0;
    }
    ReleaseSRWLockExclusive(&g_publishedUpscale.lock);
    if (enabled)
        g_xessResetRequested.store(true, std::memory_order_relaxed);
    UpdateCaptureActiveFlag();
}

void SetXeSSFGActiveForTest(bool active)
{
    g_xessFgActiveForCapture.store(active, std::memory_order_release);
    if (!active)
        ClearPublishedFgFrame(true);
    else
        RequestFgHistoryReset();
    SyncCb2TrackingFlag();
    UpdateCaptureActiveFlag();
}

void SetXeSSSearchDirectoryForTest(const std::wstring& dir)
{
    g_dllSearchDirOverride = dir;
    std::lock_guard<std::mutex> lock(g_passMutex);
    g_xessBridge.SetSearchDirectory(dir);
}

void SetBackBufferSizeForTest(uint32_t width, uint32_t height)
{
    g_backBufferW.store(width, std::memory_order_relaxed);
    g_backBufferH.store(height, std::memory_order_relaxed);
}

void RefreshTelemetryFlagForTest()
{
    g_perfTelemetryEnabled.store(IsLogLevelEnabled(LogLevel::Info), std::memory_order_release);
    UpdateCaptureActiveFlag();
}

uint64_t GetDrawIndirectCountForTest()
{
    return SumDrawIndirectCalls();
}

void EnterInternalHookScope()
{
    ++g_internalCallDepth;
}

void LeaveInternalHookScope()
{
    if (g_internalCallDepth > 0)
        --g_internalCallDepth;
}
} // namespace aco
