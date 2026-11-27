#include "xess_sr_bridge.h"

#include <Windows.h>
#include <d3d11_1.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

#include "logger.h"
#include "motion_depth_pass.h"
#include "xess/xess.h"
#include "xess/xess_d3d11.h"
#include "xess/xess_d3d12.h"

using Microsoft::WRL::ComPtr;

namespace aco
{
namespace
{
// Deep 8-slot command allocator ring ensures zero allocator exhaustion even under deep GPU queues.
constexpr size_t kCommandSlotCount = 8;

std::atomic<bool> g_sdkLogDebugAsInfo{false};

inline int64_t ReadQpcNow()
{
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

using D3D12CreateDeviceFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);

using XessGetVersionFn = xess_result_t (*)(xess_version_t*);
using XessGetIntelXeFXVersionFn = xess_result_t (*)(xess_context_handle_t, xess_version_t*);
using XessGetPropertiesFn = xess_result_t (*)(xess_context_handle_t, const xess_2d_t*, xess_properties_t*);
using XessD3D12CreateContextFn = xess_result_t (*)(ID3D12Device*, xess_context_handle_t*);
using XessD3D12InitFn = xess_result_t (*)(xess_context_handle_t, const xess_d3d12_init_params_t*);
using XessD3D12ExecuteFn = xess_result_t (*)(
    xess_context_handle_t, ID3D12GraphicsCommandList*, const xess_d3d12_execute_params_t*);
using XessD3D11CreateContextFn = xess_result_t (*)(ID3D11Device*, xess_context_handle_t*);
using XessD3D11InitFn = xess_result_t (*)(xess_context_handle_t, const xess_d3d11_init_params_t*);
using XessD3D11ExecuteFn = xess_result_t (*)(xess_context_handle_t, const xess_d3d11_execute_params_t*);
using XessDestroyContextFn = xess_result_t (*)(xess_context_handle_t);
using XessIsOptimalDriverFn = xess_result_t (*)(xess_context_handle_t);
using XessSetLoggingCallbackFn = xess_result_t (*)(
    xess_context_handle_t, xess_logging_level_t, xess_app_log_callback_t);
using XessSetJitterScaleFn = xess_result_t (*)(xess_context_handle_t, float, float);
using XessSetVelocityScaleFn = xess_result_t (*)(xess_context_handle_t, float, float);
using XessSetMaxResponsiveMaskValueFn = xess_result_t (*)(xess_context_handle_t, float);
using XessGetOptimalInputResolutionFn = xess_result_t (*)(
    xess_context_handle_t, const xess_2d_t*, xess_quality_settings_t,
    xess_2d_t*, xess_2d_t*, xess_2d_t*);

enum class ActiveBackend : uint32_t
{
    None = 0,
    D3D11 = 1,
    D3D12 = 2,
};

template <typename Fn>
bool ResolveSymbol(HMODULE mod, const char* name, Fn& out)
{
    const FARPROC proc = GetProcAddress(mod, name);
    if (!proc)
    {
        out = nullptr;
        return false;
    }
    static_assert(sizeof(proc) == sizeof(out));
    std::memcpy(&out, &proc, sizeof(proc));
    return true;
}

const char* XessResultName(xess_result_t res)
{
    switch (res)
    {
    case XESS_RESULT_SUCCESS: return "SUCCESS";
    case XESS_RESULT_WARNING_NONEXISTING_FOLDER: return "WARNING_NONEXISTING_FOLDER";
    case XESS_RESULT_WARNING_OLD_DRIVER: return "WARNING_OLD_DRIVER";
    case XESS_RESULT_ERROR_UNSUPPORTED_DEVICE: return "ERROR_UNSUPPORTED_DEVICE";
    case XESS_RESULT_ERROR_UNSUPPORTED_DRIVER: return "ERROR_UNSUPPORTED_DRIVER";
    case XESS_RESULT_ERROR_UNINITIALIZED: return "ERROR_UNINITIALIZED";
    case XESS_RESULT_ERROR_INVALID_ARGUMENT: return "ERROR_INVALID_ARGUMENT";
    case XESS_RESULT_ERROR_DEVICE_OUT_OF_MEMORY: return "ERROR_DEVICE_OUT_OF_MEMORY";
    case XESS_RESULT_ERROR_DEVICE: return "ERROR_DEVICE";
    case XESS_RESULT_ERROR_NOT_IMPLEMENTED: return "ERROR_NOT_IMPLEMENTED";
    case XESS_RESULT_ERROR_INVALID_CONTEXT: return "ERROR_INVALID_CONTEXT";
    case XESS_RESULT_ERROR_OPERATION_IN_PROGRESS: return "ERROR_OPERATION_IN_PROGRESS";
    case XESS_RESULT_ERROR_UNSUPPORTED: return "ERROR_UNSUPPORTED";
    case XESS_RESULT_ERROR_CANT_LOAD_LIBRARY: return "ERROR_CANT_LOAD_LIBRARY";
    case XESS_RESULT_ERROR_WRONG_CALL_ORDER: return "ERROR_WRONG_CALL_ORDER";
    case XESS_RESULT_ERROR_UNKNOWN: return "ERROR_UNKNOWN";
    default: return "OTHER";
    }
}

const char* XessQualityName(xess_quality_settings_t q)
{
    switch (q)
    {
    case XESS_QUALITY_SETTING_ULTRA_PERFORMANCE: return "UltraPerformance";
    case XESS_QUALITY_SETTING_PERFORMANCE: return "Performance";
    case XESS_QUALITY_SETTING_BALANCED: return "Balanced";
    case XESS_QUALITY_SETTING_QUALITY: return "Quality";
    case XESS_QUALITY_SETTING_ULTRA_QUALITY: return "UltraQuality";
    case XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS: return "UltraQualityPlus";
    case XESS_QUALITY_SETTING_AA: return "NativeAA";
    default: return "Unknown";
    }
}

std::string FormatXessFlags(uint32_t flags)
{
    if (flags == 0)
        return "NONE";
    std::ostringstream out;
    auto add = [&](const char* name) {
        if (out.tellp() > 0)
            out << '|';
        out << name;
    };
    if (flags & XESS_INIT_FLAG_HIGH_RES_MV) add("HIGH_RES_MV");
    if (flags & XESS_INIT_FLAG_INVERTED_DEPTH) add("INVERTED_DEPTH");
    if (flags & XESS_INIT_FLAG_EXPOSURE_SCALE_TEXTURE) add("EXPOSURE_TEX");
    if (flags & XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK) add("RESPONSIVE_MASK");
    if (flags & XESS_INIT_FLAG_USE_NDC_VELOCITY) add("NDC_VEL");
    if (flags & XESS_INIT_FLAG_EXTERNAL_DESCRIPTOR_HEAP) add("EXT_HEAP");
    if (flags & XESS_INIT_FLAG_LDR_INPUT_COLOR) add("LDR_COLOR");
    if (flags & XESS_INIT_FLAG_JITTERED_MV) add("JITTERED_MV");
    if (flags & XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE) add("AUTOEXPOSURE");
    return out.str();
}

xess_logging_level_t MapSdkLogLevel(XeSSSdkLogLevel level)
{
    switch (level)
    {
    case XeSSSdkLogLevel::Warning: return XESS_LOGGING_LEVEL_WARNING;
    case XeSSSdkLogLevel::Debug: return XESS_LOGGING_LEVEL_DEBUG;
    case XeSSSdkLogLevel::Info:
    default: return XESS_LOGGING_LEVEL_INFO;
    }
}

void XeSSSdkLogCallback(const char* message, xess_logging_level_t level)
{
    if (!IsLogLevelEnabled(LogLevel::Error) || !message || !message[0])
        return;
    LogLevel targetLevel = LogLevel::Debug;
    switch (level)
    {
    case XESS_LOGGING_LEVEL_ERROR: targetLevel = LogLevel::Error; break;
    case XESS_LOGGING_LEVEL_WARNING: targetLevel = LogLevel::Warn; break;
    case XESS_LOGGING_LEVEL_INFO: targetLevel = LogLevel::Info; break;
    default:
        targetLevel = g_sdkLogDebugAsInfo.load(std::memory_order_relaxed)
            ? LogLevel::Info
            : LogLevel::Debug;
        break;
    }
    if (!IsLogLevelEnabled(targetLevel))
        return;
    WriteLog(targetLevel, std::string("[libxess] ") + message);
}

bool IsTypelessFormat(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        return true;
    default:
        return false;
    }
}

DXGI_FORMAT NormalizeSharedColorFormat(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R11G11B10_FLOAT:
        return DXGI_FORMAT_R11G11B10_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    default:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
}

bool IsLdrColorFormat(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return true;
    default:
        return false;
    }
}

xess_quality_settings_t MapConfiguredQuality(
    XeSSQualityMode mode, uint32_t inW, uint32_t inH, uint32_t outW, uint32_t outH)
{
    switch (mode)
    {
    case XeSSQualityMode::NativeAA: return XESS_QUALITY_SETTING_AA;
    case XeSSQualityMode::UltraQualityPlus: return XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS;
    case XeSSQualityMode::UltraQuality: return XESS_QUALITY_SETTING_ULTRA_QUALITY;
    case XeSSQualityMode::Quality: return XESS_QUALITY_SETTING_QUALITY;
    case XeSSQualityMode::Balanced: return XESS_QUALITY_SETTING_BALANCED;
    case XeSSQualityMode::Performance: return XESS_QUALITY_SETTING_PERFORMANCE;
    case XeSSQualityMode::UltraPerformance: return XESS_QUALITY_SETTING_ULTRA_PERFORMANCE;
    case XeSSQualityMode::Auto:
    default:
    {
        if (inW >= outW && inH >= outH)
            return XESS_QUALITY_SETTING_AA;
        const float scaleX = static_cast<float>(outW) / static_cast<float>(std::max(1u, inW));
        const float scaleY = static_cast<float>(outH) / static_cast<float>(std::max(1u, inH));
        const float scale = std::max(scaleX, scaleY);
        if (scale <= 1.02f) return XESS_QUALITY_SETTING_AA;
        if (scale <= 1.32f) return XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS;
        if (scale <= 1.52f) return XESS_QUALITY_SETTING_ULTRA_QUALITY;
        if (scale <= 1.72f) return XESS_QUALITY_SETTING_QUALITY;
        if (scale <= 2.02f) return XESS_QUALITY_SETTING_BALANCED;
        if (scale <= 2.32f) return XESS_QUALITY_SETTING_PERFORMANCE;
        return XESS_QUALITY_SETTING_ULTRA_PERFORMANCE;
    }
    }
}

D3D12_RESOURCE_BARRIER MakeTransitionBarrier(
    ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

D3D12_RESOURCE_BARRIER MakeUavBarrier(ID3D12Resource* res)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = res;
    return b;
}

class Dx11ContextStateGuard
{
public:
    Dx11ContextStateGuard(ID3D11DeviceContext1* ctx, ID3DDeviceContextState* isolated)
        : ctx_(ctx)
    {
        if (ctx_ && isolated)
            ctx_->SwapDeviceContextState(isolated, savedState_.GetAddressOf());
    }

    Dx11ContextStateGuard(const Dx11ContextStateGuard&) = delete;
    Dx11ContextStateGuard& operator=(const Dx11ContextStateGuard&) = delete;

    ~Dx11ContextStateGuard()
    {
        if (ctx_ && savedState_)
        {
            ComPtr<ID3DDeviceContextState> discarded;
            ctx_->SwapDeviceContextState(savedState_.Get(), discarded.GetAddressOf());
        }
    }

    bool IsSwapped() const { return savedState_ != nullptr; }

private:
    ID3D11DeviceContext1* ctx_{};
    ComPtr<ID3DDeviceContextState> savedState_;
};

void ClearDx11ComputeBindings(ID3D11DeviceContext1* ctx)
{
    if (!ctx)
        return;
    std::array<ID3D11ShaderResourceView*, 16> nullSrvs{};
    std::array<ID3D11UnorderedAccessView*, 8> nullUavs{};
    std::array<ID3D11Buffer*, 8> nullCbs{};
    ctx->CSSetShaderResources(0, static_cast<UINT>(nullSrvs.size()), nullSrvs.data());
    ctx->CSSetUnorderedAccessViews(0, static_cast<UINT>(nullUavs.size()), nullUavs.data(), nullptr);
    ctx->CSSetConstantBuffers(0, static_cast<UINT>(nullCbs.size()), nullCbs.data());
    ctx->CSSetShader(nullptr, nullptr, 0);
}

bool ResourceSupportsDirectDx11Srv(ID3D11Resource* resource)
{
    if (!resource)
        return false;
    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&tex))) || !tex)
        return false;
    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    return !IsTypelessFormat(desc.Format) &&
           desc.SampleDesc.Count <= 1 &&
           ((desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0);
}
} // namespace

struct XeSSSRBridge::Impl
{
    struct SharedTexture
    {
        uint32_t width{};
        uint32_t height{};
        DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
        D3D12_RESOURCE_FLAGS resourceFlags{D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> resource12;
        ComPtr<ID3D11Texture2D> texture11;
        ComPtr<ID3D11ShaderResourceView> srv11;
        ComPtr<ID3D11UnorderedAccessView> uav11;

        void Reset()
        {
            uav11.Reset();
            srv11.Reset();
            texture11.Reset();
            resource12.Reset();
            width = 0;
            height = 0;
            format = DXGI_FORMAT_UNKNOWN;
            resourceFlags = D3D12_RESOURCE_FLAG_NONE;
        }
    };

    struct CommandSlot
    {
        uint64_t doneFence{};
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
    };

    std::wstring searchDir;
    ActiveBackend activeBackend{ActiveBackend::None};

    // Common XeSS function pointers (resolved from libxess_dx11.dll or libxess.dll).
    XessGetVersionFn pfnGetVersion{};
    XessGetIntelXeFXVersionFn pfnGetXeFXVersion{};
    XessGetPropertiesFn pfnGetProperties{};
    XessDestroyContextFn pfnDestroyContext{};
    XessIsOptimalDriverFn pfnIsOptimalDriver{};
    XessSetLoggingCallbackFn pfnSetLoggingCallback{};
    XessSetJitterScaleFn pfnSetJitterScale{};
    XessSetVelocityScaleFn pfnSetVelocityScale{};
    XessSetMaxResponsiveMaskValueFn pfnSetMaxResponsiveMaskValue{};
    XessGetOptimalInputResolutionFn pfnGetOptimalInputResolution{};

    // Native D3D11 backend state.
    HMODULE xessDx11Module{};
    XessD3D11CreateContextFn pfnDx11CreateContext{};
    XessD3D11InitFn pfnDx11Init{};
    XessD3D11ExecuteFn pfnDx11Execute{};
    ComPtr<ID3DDeviceContextState> dx11IsolatedState;
    ComPtr<ID3D11DeviceContext1> cachedContext1;
    ID3D11DeviceContext* cachedContext1Raw{};
    ComPtr<ID3D11Texture2D> dx11OutputTex;
    ComPtr<ID3D11ShaderResourceView> dx11OutputSrv;
    ComPtr<ID3D11UnorderedAccessView> dx11OutputUav;
    uint32_t dx11OutputW{};
    uint32_t dx11OutputH{};
    DXGI_FORMAT dx11OutputFmt{DXGI_FORMAT_UNKNOWN};
    // Optional typed copy fallback ONLY if game color/responsive texture is *_TYPELESS.
    ComPtr<ID3D11Texture2D> dx11ColorFallbackTex;
    uint32_t dx11ColorFallbackW{};
    uint32_t dx11ColorFallbackH{};
    DXGI_FORMAT dx11ColorFallbackFmt{DXGI_FORMAT_UNKNOWN};
    ComPtr<ID3D11Texture2D> dx11ResponsiveFallbackTex;
    uint32_t dx11ResponsiveFallbackW{};
    uint32_t dx11ResponsiveFallbackH{};
    bool loggedDx11ColorPath{};

    // D3D12 interop backend state.
    HMODULE d3d12Module{};
    D3D12CreateDeviceFn pfnD3D12CreateDevice{};
    HMODULE xessD3D12Module{};
    XessD3D12CreateContextFn pfnD3D12CreateContext{};
    XessD3D12InitFn pfnD3D12Init{};
    XessD3D12ExecuteFn pfnD3D12Execute{};

    ComPtr<ID3D11Device> device11;
    ComPtr<ID3D11Device1> device11_1;
    ComPtr<ID3D11Device5> device11_5;
    ComPtr<ID3D11DeviceContext4> cachedContext4;
    ID3D11DeviceContext* cachedContext4Raw{};

    ComPtr<ID3D12Device> device12;
    ComPtr<ID3D12CommandQueue> queue12;
    D3D12_COMMAND_LIST_TYPE queueType12{D3D12_COMMAND_LIST_TYPE_DIRECT};
    ComPtr<ID3D12Fence> fence12;
    ComPtr<ID3D11Fence> fence11;
    HANDLE fenceEvent{};
    std::array<CommandSlot, kCommandSlotCount> slots{};

    ComPtr<ID3D12Heap> tempBufferHeap;
    ComPtr<ID3D12Heap> tempTextureHeap;
    uint64_t tempBufferHeapBytes{};
    uint64_t tempTextureHeapBytes{};
    bool tempHeapsHighPriority{};

    xess_context_handle_t xessContext{};
    bool xessInitialized{};
    bool contextReady{};

    SharedTexture sharedColor;
    SharedTexture sharedMotion;
    SharedTexture sharedDepth;
    SharedTexture sharedResponsive;
    SharedTexture sharedOutput;

    uint32_t activeInputW{};
    uint32_t activeInputH{};
    uint32_t activeOutputW{};
    uint32_t activeOutputH{};
    DXGI_FORMAT activeColorFmt{DXGI_FORMAT_UNKNOWN};
    xess_quality_settings_t activeQuality{XESS_QUALITY_SETTING_AA};
    uint32_t activeInitFlags{};
    float activeJitterScaleX{1.0f};
    float activeJitterScaleY{1.0f};
    float activeMaxResponsiveMaskValue{-1.0f};

    // Cached SelectCompatibleQuality result to avoid per-frame xessGetOptimalInputResolution SDK calls.
    bool cachedQualityValid{false};
    XeSSQualityMode cachedQualityMode{XeSSQualityMode::Auto};
    uint32_t cachedQualityInW{};
    uint32_t cachedQualityInH{};
    uint32_t cachedQualityOutW{};
    uint32_t cachedQualityOutH{};
    xess_quality_settings_t cachedQualityResult{XESS_QUALITY_SETTING_AA};

    static constexpr uint32_t kMaxConsecutiveExecuteErrors = 5;
    uint64_t nextFence{};
    uint64_t lastSubmittedFence{};
    uint64_t executedFrames{};
    uint32_t consecutiveExecuteErrors{};
    bool resetHistoryPending{true};
    bool failureLatched{};
    bool unrecoverableFenceHazard{};
    std::string statusText{"XeSS-SR bridge not initialized"};

    // Dedicated full-res D3D11 output texture used ONLY when True Upscale + RCAS sharpening are both active.
    ComPtr<ID3D11Texture2D> sharpenedOutputTex;
    ComPtr<ID3D11ShaderResourceView> sharpenedOutputSrv;
    ComPtr<ID3D11UnorderedAccessView> sharpenedOutputUav;
    uint32_t sharpenedOutputW{};
    uint32_t sharpenedOutputH{};
    DXGI_FORMAT sharpenedOutputFmt{DXGI_FORMAT_UNKNOWN};
    bool lastOutputWasSharpened{};

    XeSSPerfBreakdown perf{};

    HMODULE LoadDllFromSearchPaths(const wchar_t* dllName, std::wstring& loadedFrom)
    {
        loadedFrom.clear();
        auto tryLoad = [&](const std::wstring& path, DWORD flags) -> HMODULE {
            if (path.empty())
                return nullptr;
            HMODULE mod = LoadLibraryExW(path.c_str(), nullptr, flags);
            if (!mod)
                return nullptr;
            std::array<wchar_t, MAX_PATH> resolved{};
            const DWORD n = GetModuleFileNameW(mod, resolved.data(), static_cast<DWORD>(resolved.size()));
            loadedFrom = (n && n < resolved.size()) ? std::wstring(resolved.data(), n) : path;
            return mod;
        };

        if (!searchDir.empty())
        {
            std::wstring candidate = searchDir;
            if (!candidate.empty() && candidate.back() != L'\\' && candidate.back() != L'/')
                candidate += L'\\';
            candidate += dllName;
            if (HMODULE mod = tryLoad(candidate, LOAD_WITH_ALTERED_SEARCH_PATH))
                return mod;
        }

        {
            HMODULE selfMod{};
            GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&XeSSSdkLogCallback),
                &selfMod);
            const std::wstring sibling = SiblingPath(selfMod, dllName);
            if (HMODULE mod = tryLoad(sibling, LOAD_WITH_ALTERED_SEARCH_PATH))
                return mod;
        }

        return tryLoad(dllName, 0);
    }

    void ClearCommonXessExports()
    {
        pfnGetVersion = nullptr;
        pfnGetXeFXVersion = nullptr;
        pfnGetProperties = nullptr;
        pfnDestroyContext = nullptr;
        pfnIsOptimalDriver = nullptr;
        pfnSetLoggingCallback = nullptr;
        pfnSetJitterScale = nullptr;
        pfnSetVelocityScale = nullptr;
        pfnSetMaxResponsiveMaskValue = nullptr;
        pfnGetOptimalInputResolution = nullptr;
    }

    void ApplyMaxResponsiveMaskValue(float requested)
    {
        const float clamped = std::clamp(requested, 0.0f, 1.0f);
        if (pfnSetMaxResponsiveMaskValue && xessContext)
        {
            const xess_result_t res = pfnSetMaxResponsiveMaskValue(xessContext, clamped);
            if (res != XESS_RESULT_SUCCESS)
            {
                LogWarn("xessSetMaxResponsiveMaskValue(" + std::to_string(clamped) +
                        ") result=" + XessResultName(res));
            }
        }
        activeMaxResponsiveMaskValue = clamped;
    }

    bool EnsureSharpenedOutput(uint32_t w, uint32_t h, DXGI_FORMAT fmt)
    {
        if (sharpenedOutputTex && sharpenedOutputSrv && sharpenedOutputUav &&
            sharpenedOutputW == w && sharpenedOutputH == h && sharpenedOutputFmt == fmt)
        {
            return true;
        }
        sharpenedOutputUav.Reset();
        sharpenedOutputSrv.Reset();
        sharpenedOutputTex.Reset();
        sharpenedOutputW = 0;
        sharpenedOutputH = 0;
        sharpenedOutputFmt = DXGI_FORMAT_UNKNOWN;
        if (!device11 || w == 0 || h == 0)
            return false;

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = fmt;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(device11->CreateTexture2D(&desc, nullptr, &sharpenedOutputTex)) || !sharpenedOutputTex)
            return false;
        if (FAILED(device11->CreateShaderResourceView(sharpenedOutputTex.Get(), nullptr, &sharpenedOutputSrv)) ||
            !sharpenedOutputSrv)
        {
            sharpenedOutputTex.Reset();
            return false;
        }
        if (FAILED(device11->CreateUnorderedAccessView(sharpenedOutputTex.Get(), nullptr, &sharpenedOutputUav)) ||
            !sharpenedOutputUav)
        {
            sharpenedOutputSrv.Reset();
            sharpenedOutputTex.Reset();
            return false;
        }
        sharpenedOutputW = w;
        sharpenedOutputH = h;
        sharpenedOutputFmt = fmt;
        return true;
    }

    bool EnsureDx11Output(uint32_t w, uint32_t h, DXGI_FORMAT fmt)
    {
        if (dx11OutputTex && dx11OutputSrv && dx11OutputUav &&
            dx11OutputW == w && dx11OutputH == h && dx11OutputFmt == fmt)
        {
            return true;
        }
        dx11OutputUav.Reset();
        dx11OutputSrv.Reset();
        dx11OutputTex.Reset();
        dx11OutputW = 0;
        dx11OutputH = 0;
        dx11OutputFmt = DXGI_FORMAT_UNKNOWN;
        if (!device11 || w == 0 || h == 0)
            return false;

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = fmt;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(device11->CreateTexture2D(&desc, nullptr, &dx11OutputTex)) || !dx11OutputTex)
            return false;
        if (FAILED(device11->CreateShaderResourceView(dx11OutputTex.Get(), nullptr, &dx11OutputSrv)) ||
            !dx11OutputSrv)
        {
            dx11OutputTex.Reset();
            return false;
        }
        if (FAILED(device11->CreateUnorderedAccessView(dx11OutputTex.Get(), nullptr, &dx11OutputUav)) ||
            !dx11OutputUav)
        {
            dx11OutputSrv.Reset();
            dx11OutputTex.Reset();
            return false;
        }
        dx11OutputW = w;
        dx11OutputH = h;
        dx11OutputFmt = fmt;
        return true;
    }

    bool EnsureDx11ColorFallback(uint32_t w, uint32_t h, DXGI_FORMAT fmt)
    {
        if (dx11ColorFallbackTex && dx11ColorFallbackW == w && dx11ColorFallbackH == h &&
            dx11ColorFallbackFmt == fmt)
        {
            return true;
        }
        dx11ColorFallbackTex.Reset();
        dx11ColorFallbackW = 0;
        dx11ColorFallbackH = 0;
        dx11ColorFallbackFmt = DXGI_FORMAT_UNKNOWN;
        if (!device11 || !w || !h)
            return false;

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = fmt;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device11->CreateTexture2D(&desc, nullptr, &dx11ColorFallbackTex)) || !dx11ColorFallbackTex)
            return false;
        dx11ColorFallbackW = w;
        dx11ColorFallbackH = h;
        dx11ColorFallbackFmt = fmt;
        return true;
    }

    bool EnsureDx11ResponsiveFallback(uint32_t w, uint32_t h)
    {
        if (dx11ResponsiveFallbackTex && dx11ResponsiveFallbackW == w && dx11ResponsiveFallbackH == h)
            return true;
        dx11ResponsiveFallbackTex.Reset();
        dx11ResponsiveFallbackW = 0;
        dx11ResponsiveFallbackH = 0;
        if (!device11 || !w || !h)
            return false;

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device11->CreateTexture2D(&desc, nullptr, &dx11ResponsiveFallbackTex)) ||
            !dx11ResponsiveFallbackTex)
        {
            return false;
        }
        dx11ResponsiveFallbackW = w;
        dx11ResponsiveFallbackH = h;
        return true;
    }

    void FlushDx11GpuSync(ID3D11DeviceContext* ctx)
    {
        if (!device11 || !ctx)
            return;
        D3D11_QUERY_DESC qd{};
        qd.Query = D3D11_QUERY_EVENT;
        ComPtr<ID3D11Query> query;
        if (FAILED(device11->CreateQuery(&qd, &query)) || !query)
        {
            ctx->Flush();
            return;
        }
        ctx->End(query.Get());
        ctx->Flush();
        BOOL done = FALSE;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
        uint32_t spinIter = 0;
        while (ctx->GetData(query.Get(), &done, sizeof(done), 0) == S_FALSE)
        {
            if (std::chrono::steady_clock::now() >= deadline)
                break;
            if (spinIter < 16u)
            {
                ++spinIter;
                Sleep(0);
            }
            else
            {
                Sleep(1);
            }
        }
    }

    void Fail(const std::string& reason, bool fatalHazard = false)
    {
        failureLatched = true;
        if (fatalHazard)
            unrecoverableFenceHazard = true;
        statusText = reason;
        resetHistoryPending = true;
        LogError("XESS_SR_BRIDGE_ERROR: " + reason);
    }

    void RecordExecuteError(const std::string& reason)
    {
        resetHistoryPending = true;
        ++consecutiveExecuteErrors;
        if (consecutiveExecuteErrors >= kMaxConsecutiveExecuteErrors)
        {
            Fail(reason + " (latched after " +
                 std::to_string(consecutiveExecuteErrors) + " consecutive errors)");
            return;
        }
        statusText = reason;
        LogWarn("XESS_SR_TRANSIENT_EXECUTE_ERROR count=" +
                std::to_string(consecutiveExecuteErrors) + "/" +
                std::to_string(kMaxConsecutiveExecuteErrors) +
                " " + reason + "; resetting history and skipping frame");
    }

    uint64_t CompletedFence() const
    {
        return fence12 ? fence12->GetCompletedValue() : 0;
    }

    bool WaitForFenceValue(uint64_t targetFence, uint32_t timeoutMs)
    {
        if (!fence12 || targetFence == 0)
            return true;
        uint64_t completed = CompletedFence();
        if (completed == UINT64_MAX)
            return false; // Device removed
        if (completed >= targetFence)
            return true;
        if (!fenceEvent)
        {
            fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!fenceEvent)
                return false;
        }

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;)
        {
            ResetEvent(fenceEvent);
            const HRESULT hr = fence12->SetEventOnCompletion(targetFence, fenceEvent);
            if (FAILED(hr))
                return false;

            completed = CompletedFence();
            if (completed == UINT64_MAX)
                return false;
            if (completed >= targetFence)
                return true;

            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
                return false;
            const auto remMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            const DWORD waitMs = static_cast<DWORD>(std::max<int64_t>(1, remMs));
            const DWORD waitRes = WaitForSingleObject(fenceEvent, waitMs);

            completed = CompletedFence();
            if (completed == UINT64_MAX)
                return false;
            if (completed >= targetFence)
                return true;
            if (waitRes != WAIT_OBJECT_0)
                return false;
        }
    }

    void ReleaseDx11BackendState(ID3D11DeviceContext* optionalCtx)
    {
        if (activeBackend == ActiveBackend::D3D11)
        {
            if (executedFrames > 0 && optionalCtx)
                FlushDx11GpuSync(optionalCtx);
            if (xessContext && pfnDestroyContext)
            {
                pfnDestroyContext(xessContext);
                xessContext = nullptr;
            }
        }
        xessInitialized = false;
        contextReady = false;
        cachedQualityValid = false;
        activeMaxResponsiveMaskValue = -1.0f;
        if (activeBackend == ActiveBackend::D3D11)
            activeBackend = ActiveBackend::None;

        dx11ResponsiveFallbackTex.Reset();
        dx11ResponsiveFallbackW = 0;
        dx11ResponsiveFallbackH = 0;
        dx11ColorFallbackTex.Reset();
        dx11ColorFallbackW = 0;
        dx11ColorFallbackH = 0;
        dx11ColorFallbackFmt = DXGI_FORMAT_UNKNOWN;
        dx11OutputUav.Reset();
        dx11OutputSrv.Reset();
        dx11OutputTex.Reset();
        dx11OutputW = 0;
        dx11OutputH = 0;
        dx11OutputFmt = DXGI_FORMAT_UNKNOWN;
        dx11IsolatedState.Reset();
        cachedContext1.Reset();
        cachedContext1Raw = nullptr;
        loggedDx11ColorPath = false;

        pfnDx11CreateContext = nullptr;
        pfnDx11Init = nullptr;
        pfnDx11Execute = nullptr;
        ClearCommonXessExports();
        if (xessDx11Module)
        {
            FreeLibrary(xessDx11Module);
            xessDx11Module = nullptr;
        }
    }

    bool TryInitNativeD3D11Context(
        ID3D11Device* d3d11Dev, const ModConfig& config, std::string& outError)
    {
        outError.clear();
        std::wstring loadedFrom;
        xessDx11Module = LoadDllFromSearchPaths(L"libxess_dx11.dll", loadedFrom);
        if (!xessDx11Module)
        {
            outError = "libxess_dx11.dll not found";
            return false;
        }

        const bool requiredOk =
            ResolveSymbol(xessDx11Module, "xessGetVersion", pfnGetVersion) &&
            ResolveSymbol(xessDx11Module, "xessD3D11CreateContext", pfnDx11CreateContext) &&
            ResolveSymbol(xessDx11Module, "xessD3D11Init", pfnDx11Init) &&
            ResolveSymbol(xessDx11Module, "xessD3D11Execute", pfnDx11Execute) &&
            ResolveSymbol(xessDx11Module, "xessDestroyContext", pfnDestroyContext);

        ResolveSymbol(xessDx11Module, "xessGetIntelXeFXVersion", pfnGetXeFXVersion);
        ResolveSymbol(xessDx11Module, "xessIsOptimalDriver", pfnIsOptimalDriver);
        ResolveSymbol(xessDx11Module, "xessSetLoggingCallback", pfnSetLoggingCallback);
        ResolveSymbol(xessDx11Module, "xessSetJitterScale", pfnSetJitterScale);
        ResolveSymbol(xessDx11Module, "xessSetVelocityScale", pfnSetVelocityScale);
        ResolveSymbol(xessDx11Module, "xessSetMaxResponsiveMaskValue", pfnSetMaxResponsiveMaskValue);
        ResolveSymbol(xessDx11Module, "xessGetOptimalInputResolution", pfnGetOptimalInputResolution);

        if (!requiredOk)
        {
            outError = "libxess_dx11.dll is missing required D3D11 exports";
            ReleaseDx11BackendState(nullptr);
            return false;
        }

        device11 = d3d11Dev;
        if (FAILED(device11.As(&device11_1)) || !device11_1)
        {
            outError = "ID3D11Device1 unavailable for native D3D11 XeSS state isolation";
            ReleaseDx11BackendState(nullptr);
            return false;
        }

        const D3D_FEATURE_LEVEL fl = device11->GetFeatureLevel();
        const UINT stateFlags = (device11->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED)
            ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED
            : 0;
        D3D_FEATURE_LEVEL chosen{};
        HRESULT hr = device11_1->CreateDeviceContextState(
            stateFlags, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), &chosen, &dx11IsolatedState);
        if (FAILED(hr) || !dx11IsolatedState)
        {
            outError = "CreateDeviceContextState failed hr=" + FormatHResult(hr);
            ReleaseDx11BackendState(nullptr);
            return false;
        }

        xess_version_t ver{};
        if (pfnGetVersion)
            pfnGetVersion(&ver);
        {
            std::ostringstream msg;
            msg << "XESS_DX11_DLL_LOADED path=\"" << Utf8FromWide(loadedFrom) << "\""
                << " version=" << ver.major << '.' << ver.minor << '.' << ver.patch;
            LogInfo(msg.str());
        }

        const xess_result_t createRes = pfnDx11CreateContext(d3d11Dev, &xessContext);
        if (createRes != XESS_RESULT_SUCCESS || !xessContext)
        {
            outError = std::string("xessD3D11CreateContext failed result=") +
                       XessResultName(createRes) + " (" + std::to_string(static_cast<int>(createRes)) + ")";
            ReleaseDx11BackendState(nullptr);
            return false;
        }

        g_sdkLogDebugAsInfo.store(
            config.xessSrSdkLogLevel == XeSSSdkLogLevel::Debug, std::memory_order_relaxed);
        if (pfnSetLoggingCallback && IsLogLevelEnabled(LogLevel::Error))
        {
            pfnSetLoggingCallback(
                xessContext, MapSdkLogLevel(config.xessSrSdkLogLevel), XeSSSdkLogCallback);
        }

        xess_version_t xefxVer{};
        if (pfnGetXeFXVersion)
            pfnGetXeFXVersion(xessContext, &xefxVer);
        xess_result_t optDriver = XESS_RESULT_SUCCESS;
        if (pfnIsOptimalDriver)
            optDriver = pfnIsOptimalDriver(xessContext);

        std::string adapterName = "unknown";
        uint64_t vramMB = 0;
        LUID adapterLuid{};
        ComPtr<IDXGIDevice> dxgiDevice;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIAdapter1> adapter1;
        if (SUCCEEDED(device11.As(&dxgiDevice)) &&
            SUCCEEDED(dxgiDevice->GetAdapter(&adapter)) &&
            SUCCEEDED(adapter.As(&adapter1)))
        {
            DXGI_ADAPTER_DESC1 desc{};
            adapter1->GetDesc1(&desc);
            adapterName = Utf8FromWide(desc.Description);
            vramMB = desc.DedicatedVideoMemory / (1024ull * 1024ull);
            adapterLuid = desc.AdapterLuid;
        }

        std::ostringstream info;
        info << "XESS_D3D11_NATIVE_INIT adapter=\"" << adapterName << "\""
             << " luid=" << FormatHex(adapterLuid.HighPart, 8) << ':' << FormatHex(adapterLuid.LowPart, 8)
             << " vramMB=" << vramMB
             << " xefx=" << xefxVer.major << '.' << xefxVer.minor << '.' << xefxVer.patch
             << " optimalDriver=" << XessResultName(optDriver)
             << " sdkLog=" << XeSSSdkLogLevelName(config.xessSrSdkLogLevel);
        LogInfo(info.str());

        activeBackend = ActiveBackend::D3D11;
        contextReady = true;
        statusText = "Native D3D11 XeSS context ready";
        return true;
    }

    bool LoadD3D12AndXeSS()
    {
        if (!d3d12Module)
        {
            d3d12Module = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!d3d12Module)
                d3d12Module = LoadLibraryW(L"d3d12.dll");
            if (!d3d12Module || !ResolveSymbol(d3d12Module, "D3D12CreateDevice", pfnD3D12CreateDevice))
            {
                Fail("d3d12.dll / D3D12CreateDevice unavailable");
                return false;
            }
        }

        if (!xessD3D12Module)
        {
            std::wstring loadedFrom;
            xessD3D12Module = LoadDllFromSearchPaths(L"libxess.dll", loadedFrom);
            if (!xessD3D12Module)
            {
                Fail("libxess.dll not found (copy libxess.dll next to dinput8.dll / ACOdyssey.exe)");
                return false;
            }

            const bool requiredOk =
                ResolveSymbol(xessD3D12Module, "xessGetVersion", pfnGetVersion) &&
                ResolveSymbol(xessD3D12Module, "xessD3D12CreateContext", pfnD3D12CreateContext) &&
                ResolveSymbol(xessD3D12Module, "xessD3D12Init", pfnD3D12Init) &&
                ResolveSymbol(xessD3D12Module, "xessD3D12Execute", pfnD3D12Execute) &&
                ResolveSymbol(xessD3D12Module, "xessDestroyContext", pfnDestroyContext);

            ResolveSymbol(xessD3D12Module, "xessGetIntelXeFXVersion", pfnGetXeFXVersion);
            ResolveSymbol(xessD3D12Module, "xessGetProperties", pfnGetProperties);
            ResolveSymbol(xessD3D12Module, "xessIsOptimalDriver", pfnIsOptimalDriver);
            ResolveSymbol(xessD3D12Module, "xessSetLoggingCallback", pfnSetLoggingCallback);
            ResolveSymbol(xessD3D12Module, "xessSetJitterScale", pfnSetJitterScale);
            ResolveSymbol(xessD3D12Module, "xessSetVelocityScale", pfnSetVelocityScale);
            ResolveSymbol(xessD3D12Module, "xessSetMaxResponsiveMaskValue", pfnSetMaxResponsiveMaskValue);
            ResolveSymbol(xessD3D12Module, "xessGetOptimalInputResolution", pfnGetOptimalInputResolution);

            if (!requiredOk)
            {
                FreeLibrary(xessD3D12Module);
                xessD3D12Module = nullptr;
                ClearCommonXessExports();
                Fail("libxess.dll is missing required D3D12 exports");
                return false;
            }

            xess_version_t ver{};
            if (pfnGetVersion)
                pfnGetVersion(&ver);
            std::ostringstream msg;
            msg << "XESS_DLL_LOADED path=\"" << Utf8FromWide(loadedFrom) << "\""
                << " version=" << ver.major << '.' << ver.minor << '.' << ver.patch;
            LogInfo(msg.str());
        }
        return true;
    }

    bool InitD3D12BackendContext(ID3D11Device* d3d11Dev, const ModConfig& config)
    {
        if (!LoadD3D12AndXeSS())
            return false;

        device11 = d3d11Dev;
        if (FAILED(device11.As(&device11_1)) || FAILED(device11.As(&device11_5)))
        {
            Fail("ID3D11Device1 / ID3D11Device5 shared fence interfaces unavailable");
            return false;
        }

        ComPtr<IDXGIDevice> dxgiDevice;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIAdapter1> adapter1;
        if (FAILED(device11.As(&dxgiDevice)) ||
            FAILED(dxgiDevice->GetAdapter(&adapter)) ||
            FAILED(adapter.As(&adapter1)))
        {
            Fail("Failed to resolve DXGI adapter from game ID3D11Device");
            return false;
        }

        DXGI_ADAPTER_DESC1 adapterDesc{};
        adapter1->GetDesc1(&adapterDesc);

        HRESULT hr = pfnD3D12CreateDevice(
            adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device12));
        D3D_FEATURE_LEVEL d3d12Fl = D3D_FEATURE_LEVEL_12_0;
        if (FAILED(hr))
        {
            hr = pfnD3D12CreateDevice(
                adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device12));
            d3d12Fl = D3D_FEATURE_LEVEL_11_0;
        }
        if (FAILED(hr) || !device12)
        {
            Fail("D3D12CreateDevice failed on game adapter hr=" + FormatHResult(hr));
            return false;
        }

        const LUID luid12 = device12->GetAdapterLuid();
        if (luid12.HighPart != adapterDesc.AdapterLuid.HighPart ||
            luid12.LowPart != adapterDesc.AdapterLuid.LowPart)
        {
            Fail("D3D12 device LUID does not match D3D11 adapter LUID");
            return false;
        }

        queueType12 = config.xessSrD3D12ComputeQueue
            ? D3D12_COMMAND_LIST_TYPE_COMPUTE
            : D3D12_COMMAND_LIST_TYPE_DIRECT;
        D3D12_COMMAND_QUEUE_DESC qDesc{};
        qDesc.Type = queueType12;
        qDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        hr = device12->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&queue12));
        if ((FAILED(hr) || !queue12) && queueType12 == D3D12_COMMAND_LIST_TYPE_COMPUTE)
        {
            LogWarn("D3D12 COMPUTE CommandQueue creation failed hr=" + FormatHResult(hr) +
                    "; falling back to DIRECT queue");
            queueType12 = D3D12_COMMAND_LIST_TYPE_DIRECT;
            qDesc.Type = queueType12;
            hr = device12->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&queue12));
        }
        if (FAILED(hr) || !queue12)
        {
            Fail("ID3D12Device::CreateCommandQueue failed hr=" + FormatHResult(hr));
            return false;
        }

        hr = device12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence12));
        if (FAILED(hr) || !fence12)
        {
            Fail("ID3D12Device::CreateFence(SHARED) failed hr=" + FormatHResult(hr));
            return false;
        }

        HANDLE fenceHandle{};
        hr = device12->CreateSharedHandle(fence12.Get(), nullptr, GENERIC_ALL, nullptr, &fenceHandle);
        if (FAILED(hr) || !fenceHandle)
        {
            Fail("ID3D12Device::CreateSharedHandle(fence) failed hr=" + FormatHResult(hr));
            return false;
        }

        hr = device11_5->OpenSharedFence(fenceHandle, IID_PPV_ARGS(&fence11));
        CloseHandle(fenceHandle);
        if (FAILED(hr) || !fence11)
        {
            Fail("ID3D11Device5::OpenSharedFence failed hr=" + FormatHResult(hr));
            return false;
        }

        fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!fenceEvent)
        {
            Fail("CreateEventW(fenceEvent) failed");
            return false;
        }

        for (CommandSlot& slot : slots)
        {
            hr = device12->CreateCommandAllocator(queueType12, IID_PPV_ARGS(&slot.allocator));
            if (FAILED(hr))
            {
                Fail("CreateCommandAllocator failed hr=" + FormatHResult(hr));
                return false;
            }
            hr = device12->CreateCommandList(
                0, queueType12, slot.allocator.Get(), nullptr, IID_PPV_ARGS(&slot.list));
            if (FAILED(hr) || FAILED(slot.list->Close()))
            {
                Fail("CreateCommandList failed hr=" + FormatHResult(hr));
                return false;
            }
        }

        const xess_result_t createRes = pfnD3D12CreateContext(device12.Get(), &xessContext);
        if (createRes != XESS_RESULT_SUCCESS || !xessContext)
        {
            Fail(std::string("xessD3D12CreateContext failed result=") + XessResultName(createRes) +
                 " (" + std::to_string(static_cast<int>(createRes)) + ")");
            return false;
        }

        g_sdkLogDebugAsInfo.store(
            config.xessSrSdkLogLevel == XeSSSdkLogLevel::Debug, std::memory_order_relaxed);
        if (pfnSetLoggingCallback && IsLogLevelEnabled(LogLevel::Error))
        {
            pfnSetLoggingCallback(
                xessContext, MapSdkLogLevel(config.xessSrSdkLogLevel), XeSSSdkLogCallback);
        }

        xess_version_t xefxVer{};
        if (pfnGetXeFXVersion)
            pfnGetXeFXVersion(xessContext, &xefxVer);

        xess_result_t optDriver = XESS_RESULT_SUCCESS;
        if (pfnIsOptimalDriver)
            optDriver = pfnIsOptimalDriver(xessContext);

        std::ostringstream info;
        info << "XESS_D3D12_BRIDGE_INIT adapter=\"" << Utf8FromWide(adapterDesc.Description) << "\""
             << " luid=" << FormatHex(luid12.HighPart, 8) << ':' << FormatHex(luid12.LowPart, 8)
             << " vramMB=" << (adapterDesc.DedicatedVideoMemory / (1024ull * 1024ull))
             << " d3d12FL=" << FormatHex(static_cast<uint32_t>(d3d12Fl), 4)
             << " queue=" << (queueType12 == D3D12_COMMAND_LIST_TYPE_COMPUTE ? "COMPUTE" : "DIRECT")
             << " cmdSlots=" << kCommandSlotCount
             << " xefx=" << xefxVer.major << '.' << xefxVer.minor << '.' << xefxVer.patch
             << " optimalDriver=" << XessResultName(optDriver)
             << " sdkLog=" << XeSSSdkLogLevelName(config.xessSrSdkLogLevel);
        LogInfo(info.str());

        activeBackend = ActiveBackend::D3D12;
        contextReady = true;
        statusText = "D3D12 bridge and XeSS context ready";
        return true;
    }

    bool EnsureDevicesAndContext(ID3D11Device* d3d11Dev, const ModConfig& config)
    {
        if (contextReady)
        {
            if (device11.Get() != d3d11Dev)
            {
                Fail("D3D11 device mismatch in XeSSSRBridge");
                return false;
            }
            return true;
        }

        if (config.xessSrBackend == XeSSBackendMode::D3D11 ||
            config.xessSrBackend == XeSSBackendMode::Auto)
        {
            std::string dx11Err;
            if (TryInitNativeD3D11Context(d3d11Dev, config, dx11Err))
                return true;

            if (config.xessSrBackend == XeSSBackendMode::D3D11)
            {
                Fail("Native D3D11 XeSS backend requested but failed: " + dx11Err);
                return false;
            }
            LogWarn("Native D3D11 XeSS unavailable (" + dx11Err + "); falling back to D3D12 bridge");
        }

        return InitD3D12BackendContext(d3d11Dev, config);
    }

    bool CreateSharedTexture(
        SharedTexture& dst,
        uint32_t width,
        uint32_t height,
        DXGI_FORMAT format,
        bool needUav12,
        bool createSrv11,
        bool createUav11,
        const char* label)
    {
        dst.Reset();

        const D3D12_HEAP_PROPERTIES heap{
            D3D12_HEAP_TYPE_DEFAULT,
            D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN,
            1,
            1};

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Alignment = 0;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc = {1, 0};
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

        // Preserve GPU CCS memory compression by trying minimal resource flags first
        // (no ALLOW_RENDER_TARGET or ALLOW_SIMULTANEOUS_ACCESS unless required by D3D12/OpenSharedResource1).
        std::array<D3D12_RESOURCE_FLAGS, 4> candidateFlags{};
        size_t candidateCount = 0;
        if (needUav12)
        {
            candidateFlags[candidateCount++] = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            candidateFlags[candidateCount++] =
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
            candidateFlags[candidateCount++] =
                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
                D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
        }
        else
        {
            candidateFlags[candidateCount++] = D3D12_RESOURCE_FLAG_NONE;
            candidateFlags[candidateCount++] = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
            candidateFlags[candidateCount++] =
                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
            candidateFlags[candidateCount++] =
                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
                D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
        }

        HRESULT lastHr = E_FAIL;
        const char* lastStep = "CreateCommittedResource";
        for (size_t i = 0; i < candidateCount; ++i)
        {
            dst.Reset();
            desc.Flags = candidateFlags[i];

            lastStep = "CreateCommittedResource";
            lastHr = device12->CreateCommittedResource(
                &heap,
                D3D12_HEAP_FLAG_SHARED,
                &desc,
                D3D12_RESOURCE_STATE_COMMON,
                nullptr,
                IID_PPV_ARGS(&dst.resource12));
            if (FAILED(lastHr) || !dst.resource12)
                continue;

            HANDLE sharedHandle{};
            lastStep = "CreateSharedHandle";
            lastHr = device12->CreateSharedHandle(
                dst.resource12.Get(), nullptr, GENERIC_ALL, nullptr, &sharedHandle);
            if (FAILED(lastHr) || !sharedHandle)
                continue;

            lastStep = "OpenSharedResource1";
            lastHr = device11_1->OpenSharedResource1(sharedHandle, IID_PPV_ARGS(&dst.texture11));
            CloseHandle(sharedHandle);
            if (FAILED(lastHr) || !dst.texture11)
                continue;

            dst.resourceFlags = candidateFlags[i];
            break;
        }

        if (!dst.resource12 || !dst.texture11)
        {
            Fail(std::string("CreateSharedTexture(") + label + " " + FormatDxgiFormat(format) +
                 " " + std::to_string(width) + "x" + std::to_string(height) +
                 " step=" + lastStep + ") failed hr=" + FormatHResult(lastHr));
            dst.Reset();
            return false;
        }

        if (createSrv11)
        {
            const HRESULT hr = device11->CreateShaderResourceView(dst.texture11.Get(), nullptr, &dst.srv11);
            if (FAILED(hr))
            {
                Fail(std::string("CreateShaderResourceView(shared ") + label +
                     ") failed hr=" + FormatHResult(hr));
                dst.Reset();
                return false;
            }
        }

        if (createUav11)
        {
            const HRESULT hr = device11->CreateUnorderedAccessView(dst.texture11.Get(), nullptr, &dst.uav11);
            if (FAILED(hr))
            {
                LogWarn(std::string("CreateUnorderedAccessView(shared ") + label +
                        ") unavailable hr=" + FormatHResult(hr) + "; using CopyResource fallback");
                dst.uav11.Reset();
            }
        }

        dst.width = width;
        dst.height = height;
        dst.format = format;
        return true;
    }

    bool AllocateExternalTempHeaps(uint32_t outW, uint32_t outH)
    {
        tempBufferHeap.Reset();
        tempTextureHeap.Reset();
        tempBufferHeapBytes = 0;
        tempTextureHeapBytes = 0;
        tempHeapsHighPriority = false;

        if (!device12 || !xessContext || !pfnGetProperties)
            return false;

        const xess_2d_t outRes{outW, outH};
        xess_properties_t props{};
        if (pfnGetProperties(xessContext, &outRes, &props) != XESS_RESULT_SUCCESS)
            return false;
        if (props.tempBufferHeapSize == 0 && props.tempTextureHeapSize == 0)
            return false;

        D3D12_FEATURE_DATA_D3D12_OPTIONS opts{};
        const bool tier1 =
            SUCCEEDED(device12->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts))) &&
            opts.ResourceHeapTier == D3D12_RESOURCE_HEAP_TIER_1;

        auto createHeap = [&](uint64_t sizeBytes, D3D12_HEAP_FLAGS tier1Flags, ComPtr<ID3D12Heap>& outHeap) -> bool {
            if (sizeBytes == 0)
                return true;
            D3D12_HEAP_DESC hd{};
            hd.SizeInBytes = sizeBytes;
            hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
            hd.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
            hd.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
            hd.Properties.CreationNodeMask = 1;
            hd.Properties.VisibleNodeMask = 1;
            hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
            hd.Flags = tier1 ? tier1Flags : D3D12_HEAP_FLAG_NONE;
            return SUCCEEDED(device12->CreateHeap(&hd, IID_PPV_ARGS(&outHeap))) && outHeap != nullptr;
        };

        if (!createHeap(props.tempBufferHeapSize, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS, tempBufferHeap) ||
            !createHeap(props.tempTextureHeapSize, D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES, tempTextureHeap))
        {
            tempBufferHeap.Reset();
            tempTextureHeap.Reset();
            return false;
        }

        tempBufferHeapBytes = props.tempBufferHeapSize;
        tempTextureHeapBytes = props.tempTextureHeapSize;

        ComPtr<ID3D12Device1> device12_1;
        if (SUCCEEDED(device12.As(&device12_1)) && device12_1)
        {
            ID3D12Pageable* pageables[2]{};
            D3D12_RESIDENCY_PRIORITY priorities[2]{};
            UINT count = 0;
            if (tempBufferHeap)
            {
                pageables[count] = tempBufferHeap.Get();
                priorities[count] = D3D12_RESIDENCY_PRIORITY_HIGH;
                ++count;
            }
            if (tempTextureHeap)
            {
                pageables[count] = tempTextureHeap.Get();
                priorities[count] = D3D12_RESIDENCY_PRIORITY_HIGH;
                ++count;
            }
            if (count > 0 && SUCCEEDED(device12_1->SetResidencyPriority(count, pageables, priorities)))
                tempHeapsHighPriority = true;
        }
        return true;
    }

    xess_quality_settings_t SelectCompatibleQuality(
        XeSSQualityMode configuredMode,
        uint32_t inW,
        uint32_t inH,
        uint32_t outW,
        uint32_t outH)
    {
        if (cachedQualityValid &&
            cachedQualityMode == configuredMode &&
            cachedQualityInW == inW &&
            cachedQualityInH == inH &&
            cachedQualityOutW == outW &&
            cachedQualityOutH == outH)
        {
            return cachedQualityResult;
        }

        const xess_quality_settings_t preferred =
            MapConfiguredQuality(configuredMode, inW, inH, outW, outH);
        if (!pfnGetOptimalInputResolution || !xessContext)
            return preferred;

        const xess_2d_t outRes{outW, outH};
        auto fits = [&](xess_quality_settings_t q, xess_2d_t& minR, xess_2d_t& maxR) -> bool {
            xess_2d_t opt{};
            if (pfnGetOptimalInputResolution(xessContext, &outRes, q, &opt, &minR, &maxR) != XESS_RESULT_SUCCESS)
                return false;
            return inW >= minR.x && inH >= minR.y && inW <= maxR.x && inH <= maxR.y;
        };

        auto cacheAndReturn = [&](xess_quality_settings_t chosen) -> xess_quality_settings_t {
            cachedQualityValid = true;
            cachedQualityMode = configuredMode;
            cachedQualityInW = inW;
            cachedQualityInH = inH;
            cachedQualityOutW = outW;
            cachedQualityOutH = outH;
            cachedQualityResult = chosen;
            return chosen;
        };

        xess_2d_t prefMin{}, prefMax{};
        if (fits(preferred, prefMin, prefMax))
            return cacheAndReturn(preferred);

        constexpr std::array<xess_quality_settings_t, 7> kOrder{
            XESS_QUALITY_SETTING_AA,
            XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS,
            XESS_QUALITY_SETTING_ULTRA_QUALITY,
            XESS_QUALITY_SETTING_QUALITY,
            XESS_QUALITY_SETTING_BALANCED,
            XESS_QUALITY_SETTING_PERFORMANCE,
            XESS_QUALITY_SETTING_ULTRA_PERFORMANCE,
        };
        for (xess_quality_settings_t candidate : kOrder)
        {
            xess_2d_t cMin{}, cMax{};
            if (fits(candidate, cMin, cMax))
            {
                std::ostringstream warn;
                warn << "XESS_QUALITY_ADJUSTED requested=" << XessQualityName(preferred)
                     << " effective=" << XessQualityName(candidate)
                     << " input=" << inW << 'x' << inH
                     << " output=" << outW << 'x' << outH
                     << " validRange=[" << cMin.x << 'x' << cMin.y << ".." << cMax.x << 'x' << cMax.y << ']';
                LogWarn(warn.str());
                return cacheAndReturn(candidate);
            }
        }
        return cacheAndReturn(preferred);
    }

    bool EnsureReadyForInputD3D11(const XeSSFrameInput& input, const ModConfig& config)
    {
        const DXGI_FORMAT colorFmt = NormalizeSharedColorFormat(input.colorFormat);
        const bool useResponsive = config.xessSrUseResponsiveMask && (input.responsiveMaskTexture != nullptr);
        const xess_quality_settings_t desiredQuality = SelectCompatibleQuality(
            config.xessSrQuality, input.inputWidth, input.inputHeight, input.outputWidth, input.outputHeight);

        uint32_t desiredFlags = XESS_INIT_FLAG_NONE;
        if (IsLdrColorFormat(colorFmt))
            desiredFlags |= XESS_INIT_FLAG_LDR_INPUT_COLOR;
        if (input.depthInverted)
            desiredFlags |= XESS_INIT_FLAG_INVERTED_DEPTH;
        if (useResponsive)
            desiredFlags |= XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK;

        const bool needOutputResize =
            !dx11OutputTex ||
            dx11OutputW != input.outputWidth || dx11OutputH != input.outputHeight ||
            dx11OutputFmt != colorFmt;

        const bool needXessReinit =
            !xessInitialized ||
            activeOutputW != input.outputWidth || activeOutputH != input.outputHeight ||
            activeQuality != desiredQuality ||
            activeInitFlags != desiredFlags;

        if (!needOutputResize && !needXessReinit)
        {
            if (activeInputW != input.inputWidth || activeInputH != input.inputHeight)
            {
                activeInputW = input.inputWidth;
                activeInputH = input.inputHeight;
            }
            if (pfnSetJitterScale &&
                (activeJitterScaleX != config.xessSrJitterScaleX ||
                 activeJitterScaleY != config.xessSrJitterScaleY))
            {
                pfnSetJitterScale(xessContext, config.xessSrJitterScaleX, config.xessSrJitterScaleY);
                activeJitterScaleX = config.xessSrJitterScaleX;
                activeJitterScaleY = config.xessSrJitterScaleY;
            }
            const float desiredMaxResp = std::clamp(config.xessSrMaxResponsiveMaskValue, 0.0f, 1.0f);
            if (std::abs(activeMaxResponsiveMaskValue - desiredMaxResp) > 1e-6f)
                ApplyMaxResponsiveMaskValue(desiredMaxResp);
            return true;
        }

        if (executedFrames > 0)
            FlushDx11GpuSync(input.context);

        if (needOutputResize)
        {
            sharpenedOutputUav.Reset();
            sharpenedOutputSrv.Reset();
            sharpenedOutputTex.Reset();
            sharpenedOutputW = 0;
            sharpenedOutputH = 0;
            sharpenedOutputFmt = DXGI_FORMAT_UNKNOWN;
            lastOutputWasSharpened = false;

            if (!EnsureDx11Output(input.outputWidth, input.outputHeight, colorFmt))
            {
                Fail("EnsureDx11Output failed for native D3D11 XeSS");
                return false;
            }
        }

        if (needXessReinit)
        {
            const auto t0 = std::chrono::steady_clock::now();
            xess_d3d11_init_params_t initParams{};
            initParams.outputResolution.x = input.outputWidth;
            initParams.outputResolution.y = input.outputHeight;
            initParams.qualitySetting = desiredQuality;
            initParams.initFlags = desiredFlags;

            const xess_result_t initRes = pfnDx11Init(xessContext, &initParams);
            const double initMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - t0).count();

            if (initRes != XESS_RESULT_SUCCESS)
            {
                const std::string err =
                    std::string("xessD3D11Init failed result=") + XessResultName(initRes) +
                    " (" + std::to_string(static_cast<int>(initRes)) + ") out=" +
                    std::to_string(input.outputWidth) + "x" + std::to_string(input.outputHeight) +
                    " quality=" + XessQualityName(desiredQuality) +
                    " flags=" + FormatXessFlags(desiredFlags);
                if (config.xessSrBackend == XeSSBackendMode::Auto)
                {
                    LogWarn(err + "; falling back to D3D12 bridge");
                    ComPtr<ID3D11Device> dev = device11;
                    ReleaseDx11BackendState(input.context);
                    if (InitD3D12BackendContext(dev.Get(), config))
                        return EnsureReadyForInputD3D12(input, config);
                    return false;
                }
                Fail(err);
                return false;
            }

            if (pfnSetVelocityScale)
            {
                const xess_result_t vRes = pfnSetVelocityScale(xessContext, 1.0f, 1.0f);
                if (vRes != XESS_RESULT_SUCCESS)
                    LogWarn(std::string("xessSetVelocityScale(1,1) result=") + XessResultName(vRes));
            }
            if (pfnSetJitterScale)
            {
                const xess_result_t jRes = pfnSetJitterScale(
                    xessContext, config.xessSrJitterScaleX, config.xessSrJitterScaleY);
                if (jRes != XESS_RESULT_SUCCESS)
                    LogWarn(std::string("xessSetJitterScale result=") + XessResultName(jRes));
            }
            ApplyMaxResponsiveMaskValue(config.xessSrMaxResponsiveMaskValue);

            xessInitialized = true;
            activeOutputW = input.outputWidth;
            activeOutputH = input.outputHeight;
            activeQuality = desiredQuality;
            activeInitFlags = desiredFlags;
            activeJitterScaleX = config.xessSrJitterScaleX;
            activeJitterScaleY = config.xessSrJitterScaleY;

            std::ostringstream msg;
            msg << std::fixed << std::setprecision(1)
                << "XESS_SR_INITIALIZED backend=d3d11"
                << " input=" << input.inputWidth << 'x' << input.inputHeight
                << " output=" << input.outputWidth << 'x' << input.outputHeight
                << " colorFmt=" << FormatDxgiFormat(colorFmt)
                << " quality=" << XessQualityName(desiredQuality)
                << " flags=" << FormatXessFlags(desiredFlags)
                << " maxRespMask=" << activeMaxResponsiveMaskValue
                << " jitterScale=(" << config.xessSrJitterScaleX << ',' << config.xessSrJitterScaleY << ')'
                << " sharpness=" << config.xessSrSharpness
                << " initMs=" << initMs;
            LogInfo(msg.str());
        }

        activeInputW = input.inputWidth;
        activeInputH = input.inputHeight;
        activeColorFmt = colorFmt;
        if (needXessReinit || needOutputResize)
            resetHistoryPending = true;
        return true;
    }

    bool EnsureReadyForInputD3D12(const XeSSFrameInput& input, const ModConfig& config)
    {
        const DXGI_FORMAT colorFmt = NormalizeSharedColorFormat(input.colorFormat);
        const bool useResponsive = config.xessSrUseResponsiveMask && (input.responsiveMaskTexture != nullptr);
        const xess_quality_settings_t desiredQuality = SelectCompatibleQuality(
            config.xessSrQuality, input.inputWidth, input.inputHeight, input.outputWidth, input.outputHeight);

        uint32_t desiredFlags = XESS_INIT_FLAG_NONE;
        if (IsLdrColorFormat(colorFmt))
            desiredFlags |= XESS_INIT_FLAG_LDR_INPUT_COLOR;
        if (input.depthInverted)
            desiredFlags |= XESS_INIT_FLAG_INVERTED_DEPTH;
        if (useResponsive)
            desiredFlags |= XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK;

        const bool needSharedInputResize =
            !sharedColor.resource12 || !sharedMotion.resource12 || !sharedDepth.resource12 ||
            sharedColor.width != input.inputWidth || sharedColor.height != input.inputHeight ||
            sharedColor.format != colorFmt ||
            (useResponsive && (!sharedResponsive.resource12 ||
                sharedResponsive.width != input.inputWidth || sharedResponsive.height != input.inputHeight));

        const bool needSharedOutputResize =
            !sharedOutput.resource12 ||
            sharedOutput.width != input.outputWidth || sharedOutput.height != input.outputHeight ||
            sharedOutput.format != colorFmt;

        const bool needXessReinit =
            !xessInitialized ||
            activeOutputW != input.outputWidth || activeOutputH != input.outputHeight ||
            activeQuality != desiredQuality ||
            activeInitFlags != desiredFlags;

        if (!needSharedInputResize && !needSharedOutputResize && !needXessReinit)
        {
            if (activeInputW != input.inputWidth || activeInputH != input.inputHeight)
            {
                activeInputW = input.inputWidth;
                activeInputH = input.inputHeight;
            }
            if (pfnSetJitterScale &&
                (activeJitterScaleX != config.xessSrJitterScaleX ||
                 activeJitterScaleY != config.xessSrJitterScaleY))
            {
                pfnSetJitterScale(xessContext, config.xessSrJitterScaleX, config.xessSrJitterScaleY);
                activeJitterScaleX = config.xessSrJitterScaleX;
                activeJitterScaleY = config.xessSrJitterScaleY;
            }
            const float desiredMaxResp = std::clamp(config.xessSrMaxResponsiveMaskValue, 0.0f, 1.0f);
            if (std::abs(activeMaxResponsiveMaskValue - desiredMaxResp) > 1e-6f)
                ApplyMaxResponsiveMaskValue(desiredMaxResp);
            return true;
        }

        const bool perfOn = IsLogLevelEnabled(LogLevel::Info);
        const int64_t tWait0 = perfOn ? ReadQpcNow() : 0;
        if (!WaitForFenceValue(lastSubmittedFence, 10000))
        {
            Fail("Timed out waiting for D3D12 fence before resize/reinit", true);
            return false;
        }
        if (perfOn)
            perf.waitTicks += (ReadQpcNow() - tWait0);

        if (needSharedInputResize)
        {
            sharedColor.Reset();
            sharedMotion.Reset();
            sharedDepth.Reset();
            sharedResponsive.Reset();

            if (!CreateSharedTexture(sharedColor, input.inputWidth, input.inputHeight, colorFmt, false, false, false, "color") ||
                !CreateSharedTexture(sharedMotion, input.inputWidth, input.inputHeight, DXGI_FORMAT_R16G16_FLOAT, true, false, true, "motion") ||
                !CreateSharedTexture(sharedDepth, input.inputWidth, input.inputHeight, DXGI_FORMAT_R32_FLOAT, true, false, true, "depth"))
            {
                return false;
            }

            if (useResponsive)
            {
                if (!CreateSharedTexture(
                        sharedResponsive, input.inputWidth, input.inputHeight,
                        DXGI_FORMAT_R8_UNORM, false, false, false, "responsive"))
                {
                    return false;
                }
            }
        }

        if (needSharedOutputResize)
        {
            sharedOutput.Reset();
            sharpenedOutputUav.Reset();
            sharpenedOutputSrv.Reset();
            sharpenedOutputTex.Reset();
            sharpenedOutputW = 0;
            sharpenedOutputH = 0;
            sharpenedOutputFmt = DXGI_FORMAT_UNKNOWN;
            lastOutputWasSharpened = false;

            if (!CreateSharedTexture(sharedOutput, input.outputWidth, input.outputHeight, colorFmt, true, true, false, "output"))
                return false;
        }

        if (needXessReinit)
        {
            const auto t0 = std::chrono::steady_clock::now();

            const bool usedExternalHeaps = AllocateExternalTempHeaps(input.outputWidth, input.outputHeight);

            xess_d3d12_init_params_t initParams{};
            initParams.outputResolution.x = input.outputWidth;
            initParams.outputResolution.y = input.outputHeight;
            initParams.qualitySetting = desiredQuality;
            initParams.initFlags = desiredFlags;
            initParams.creationNodeMask = 1;
            initParams.visibleNodeMask = 1;
            if (usedExternalHeaps)
            {
                initParams.pTempBufferHeap = tempBufferHeap.Get();
                initParams.bufferHeapOffset = 0;
                initParams.pTempTextureHeap = tempTextureHeap.Get();
                initParams.textureHeapOffset = 0;
            }

            xess_result_t initRes = pfnD3D12Init(xessContext, &initParams);
            bool activeExternalHeaps = usedExternalHeaps;
            if (initRes != XESS_RESULT_SUCCESS && usedExternalHeaps)
            {
                LogWarn(std::string("xessD3D12Init with external temp heaps failed result=") +
                        XessResultName(initRes) + "; retrying with internal XeSS heaps");
                tempBufferHeap.Reset();
                tempTextureHeap.Reset();
                tempBufferHeapBytes = 0;
                tempTextureHeapBytes = 0;
                tempHeapsHighPriority = false;
                activeExternalHeaps = false;
                initParams.pTempBufferHeap = nullptr;
                initParams.pTempTextureHeap = nullptr;
                initRes = pfnD3D12Init(xessContext, &initParams);
            }

            const double initMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - t0).count();

            if (initRes != XESS_RESULT_SUCCESS)
            {
                Fail(std::string("xessD3D12Init failed result=") + XessResultName(initRes) +
                     " (" + std::to_string(static_cast<int>(initRes)) + ") out=" +
                     std::to_string(input.outputWidth) + "x" + std::to_string(input.outputHeight) +
                     " quality=" + XessQualityName(desiredQuality) +
                     " flags=" + FormatXessFlags(desiredFlags));
                return false;
            }

            if (pfnSetVelocityScale)
            {
                const xess_result_t vRes = pfnSetVelocityScale(xessContext, 1.0f, 1.0f);
                if (vRes != XESS_RESULT_SUCCESS)
                    LogWarn(std::string("xessSetVelocityScale(1,1) result=") + XessResultName(vRes));
            }
            if (pfnSetJitterScale)
            {
                const xess_result_t jRes = pfnSetJitterScale(
                    xessContext, config.xessSrJitterScaleX, config.xessSrJitterScaleY);
                if (jRes != XESS_RESULT_SUCCESS)
                    LogWarn(std::string("xessSetJitterScale result=") + XessResultName(jRes));
            }
            ApplyMaxResponsiveMaskValue(config.xessSrMaxResponsiveMaskValue);

            xessInitialized = true;
            activeOutputW = input.outputWidth;
            activeOutputH = input.outputHeight;
            activeQuality = desiredQuality;
            activeInitFlags = desiredFlags;
            activeJitterScaleX = config.xessSrJitterScaleX;
            activeJitterScaleY = config.xessSrJitterScaleY;

            std::ostringstream msg;
            msg << std::fixed << std::setprecision(1)
                << "XESS_SR_INITIALIZED backend=d3d12"
                << " input=" << input.inputWidth << 'x' << input.inputHeight
                << " output=" << input.outputWidth << 'x' << input.outputHeight
                << " colorFmt=" << FormatDxgiFormat(colorFmt)
                << " quality=" << XessQualityName(desiredQuality)
                << " flags=" << FormatXessFlags(desiredFlags)
                << " maxRespMask=" << activeMaxResponsiveMaskValue
                << " directUav=" << ((sharedMotion.uav11 && sharedDepth.uav11) ? 1 : 0)
                << " colorFlags=" << FormatHex(static_cast<uint32_t>(sharedColor.resourceFlags), 2)
                << " outFlags=" << FormatHex(static_cast<uint32_t>(sharedOutput.resourceFlags), 2)
                << " extHeaps=" << (activeExternalHeaps ? 1 : 0);
            if (activeExternalHeaps)
            {
                msg << "(bufMB=" << (static_cast<double>(tempBufferHeapBytes) / (1024.0 * 1024.0))
                    << ",texMB=" << (static_cast<double>(tempTextureHeapBytes) / (1024.0 * 1024.0))
                    << ",prio=" << (tempHeapsHighPriority ? "HIGH" : "DEFAULT") << ')';
            }
            msg << " jitterScale=(" << config.xessSrJitterScaleX << ',' << config.xessSrJitterScaleY << ')'
                << " sharpness=" << config.xessSrSharpness
                << " initMs=" << initMs;
            LogInfo(msg.str());
        }

        activeInputW = input.inputWidth;
        activeInputH = input.inputHeight;
        activeColorFmt = colorFmt;
        if (needXessReinit || needSharedOutputResize)
            resetHistoryPending = true;
        return true;
    }

    bool EnsureReadyForInput(const XeSSFrameInput& input, const ModConfig& config)
    {
        if (failureLatched || unrecoverableFenceHazard)
            return false;
        if (!input.context || input.inputWidth == 0 || input.inputHeight == 0 ||
            input.outputWidth == 0 || input.outputHeight == 0)
        {
            return false;
        }

        if (!contextReady)
        {
            ComPtr<ID3D11Device> d3d11Dev;
            input.context->GetDevice(&d3d11Dev);
            if (!d3d11Dev || !EnsureDevicesAndContext(d3d11Dev.Get(), config))
                return false;
        }

        if (activeBackend == ActiveBackend::D3D11)
            return EnsureReadyForInputD3D11(input, config);
        return EnsureReadyForInputD3D12(input, config);
    }

    bool ExecuteFrameD3D11(const XeSSFrameInput& input, const ModConfig& config)
    {
        if (!input.colorTexture || !input.decodedMotionTexture || !input.deviceDepthTexture ||
            (!input.skipCopyToGameOutput && !input.gameOutputTexture))
        {
            return false;
        }

        if (cachedContext1Raw != input.context || !cachedContext1)
        {
            cachedContext1.Reset();
            cachedContext1Raw = nullptr;
            if (FAILED(input.context->QueryInterface(IID_PPV_ARGS(&cachedContext1))) || !cachedContext1)
            {
                Fail("ID3D11DeviceContext1 unavailable for native D3D11 XeSS state isolation");
                return false;
            }
            cachedContext1Raw = input.context;
        }

        const bool perfOn = IsLogLevelEnabled(LogLevel::Info);
        const int64_t tCopyIn0 = perfOn ? ReadQpcNow() : 0;
        ID3D11Resource* colorRes = input.colorTexture;
        const bool directColorOk = ResourceSupportsDirectDx11Srv(colorRes);
        if (!directColorOk)
        {
            if (!EnsureDx11ColorFallback(input.inputWidth, input.inputHeight, activeColorFmt))
            {
                Fail("EnsureDx11ColorFallback failed");
                return false;
            }
            cachedContext1->CopyResource(dx11ColorFallbackTex.Get(), input.colorTexture);
            colorRes = dx11ColorFallbackTex.Get();
        }
        if (!loggedDx11ColorPath)
        {
            loggedDx11ColorPath = true;
            LogInfo(std::string("XESS_D3D11_COLOR_PATH directZeroCopy=") + (directColorOk ? "1" : "0"));
        }

        const bool useResponsive =
            (activeInitFlags & XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK) != 0 &&
            input.responsiveMaskTexture != nullptr;
        ID3D11Resource* responsiveRes = nullptr;
        if (useResponsive)
        {
            if (ResourceSupportsDirectDx11Srv(input.responsiveMaskTexture))
            {
                responsiveRes = input.responsiveMaskTexture;
            }
            else if (EnsureDx11ResponsiveFallback(input.inputWidth, input.inputHeight))
            {
                cachedContext1->CopyResource(dx11ResponsiveFallbackTex.Get(), input.responsiveMaskTexture);
                responsiveRes = dx11ResponsiveFallbackTex.Get();
            }
        }
        if (perfOn)
            perf.copyTicks += (ReadQpcNow() - tCopyIn0);

        xess_d3d11_execute_params_t execParams{};
        execParams.pColorTexture = colorRes;
        execParams.pVelocityTexture = input.decodedMotionTexture;
        execParams.pDepthTexture = input.deviceDepthTexture;
        execParams.pResponsivePixelMaskTexture = responsiveRes;
        execParams.pOutputTexture = dx11OutputTex.Get();
        execParams.jitterOffsetX = input.jitterX;
        execParams.jitterOffsetY = input.jitterY;
        execParams.exposureScale = 1.0f;
        execParams.resetHistory = (input.resetHistory || resetHistoryPending) ? 1u : 0u;
        execParams.inputWidth = input.inputWidth;
        execParams.inputHeight = input.inputHeight;

        const int64_t tRec0 = perfOn ? ReadQpcNow() : 0;
        xess_result_t execRes = XESS_RESULT_ERROR_UNKNOWN;
        {
            Dx11ContextStateGuard stateGuard(cachedContext1.Get(), dx11IsolatedState.Get());
            if (!stateGuard.IsSwapped())
            {
                Fail("SwapDeviceContextState failed around xessD3D11Execute");
                return false;
            }
            execRes = pfnDx11Execute(xessContext, &execParams);
            ClearDx11ComputeBindings(cachedContext1.Get());
        }
        if (perfOn)
            perf.recordTicks += (ReadQpcNow() - tRec0);

        if (execRes != XESS_RESULT_SUCCESS)
        {
            const std::string err =
                std::string("xessD3D11Execute failed result=") + XessResultName(execRes) +
                " (" + std::to_string(static_cast<int>(execRes)) + ")";
            if (config.xessSrBackend == XeSSBackendMode::Auto && executedFrames == 0 &&
                execRes != XESS_RESULT_ERROR_INVALID_ARGUMENT)
            {
                LogWarn(err + " on first frame; falling back to D3D12 bridge");
                ComPtr<ID3D11Device> dev = device11;
                ReleaseDx11BackendState(input.context);
                if (InitD3D12BackendContext(dev.Get(), config))
                    return ExecuteFrame(input, config);
                return false;
            }
            RecordExecuteError(err);
            return false;
        }

        const int64_t tCopyOut0 = perfOn ? ReadQpcNow() : 0;
        lastOutputWasSharpened = false;
        if (input.skipCopyToGameOutput)
        {
            if (config.xessSrSharpness > 0.0f && input.sharpenPass && dx11OutputSrv &&
                EnsureSharpenedOutput(activeOutputW, activeOutputH, activeColorFmt))
            {
                if (input.sharpenPass->ApplySharpen(
                        input.context,
                        dx11OutputSrv.Get(),
                        nullptr,
                        activeOutputW,
                        activeOutputH,
                        activeColorFmt,
                        config.xessSrSharpness,
                        sharpenedOutputUav.Get()))
                {
                    lastOutputWasSharpened = true;
                }
            }
        }
        else if (config.xessSrSharpness > 0.0f && input.sharpenPass && dx11OutputSrv)
        {
            if (!input.sharpenPass->ApplySharpen(
                    input.context,
                    dx11OutputSrv.Get(),
                    input.gameOutputTexture,
                    activeOutputW,
                    activeOutputH,
                    input.outputFormat,
                    config.xessSrSharpness))
            {
                cachedContext1->CopyResource(input.gameOutputTexture, dx11OutputTex.Get());
            }
        }
        else
        {
            cachedContext1->CopyResource(input.gameOutputTexture, dx11OutputTex.Get());
        }
        if (perfOn)
            perf.copyTicks += (ReadQpcNow() - tCopyOut0);

        if (executedFrames == 0 || consecutiveExecuteErrors > 0)
            statusText = "XeSS-SR active (native D3D11)";
        consecutiveExecuteErrors = 0;
        resetHistoryPending = false;
        ++executedFrames;
        return true;
    }

    bool ExecuteFrameD3D12(const XeSSFrameInput& input, const ModConfig& config)
    {
        if (!input.colorTexture ||
            (!input.skipCopyToGameOutput && !input.gameOutputTexture) ||
            (!input.motionDepthWrittenDirectly && (!input.decodedMotionTexture || !input.deviceDepthTexture)))
        {
            return false;
        }

        if (cachedContext4Raw != input.context || !cachedContext4)
        {
            cachedContext4.Reset();
            cachedContext4Raw = nullptr;
            if (FAILED(input.context->QueryInterface(IID_PPV_ARGS(&cachedContext4))) || !cachedContext4)
            {
                Fail("ID3D11DeviceContext4 unavailable for GPU fence handoff");
                return false;
            }
            cachedContext4Raw = input.context;
        }

        const bool perfOn = IsLogLevelEnabled(LogLevel::Info);
        const int64_t tWait0 = perfOn ? ReadQpcNow() : 0;
        const uint64_t completed = CompletedFence();
        CommandSlot* slot = nullptr;
        CommandSlot* oldestSlot = &slots[0];
        for (CommandSlot& candidate : slots)
        {
            if (candidate.doneFence <= completed)
            {
                slot = &candidate;
                break;
            }
            if (candidate.doneFence < oldestSlot->doneFence)
                oldestSlot = &candidate;
        }

        if (!slot)
        {
            if (input.allowWaitOnBusySlot)
            {
                if (!WaitForFenceValue(oldestSlot->doneFence, 5000))
                {
                    Fail("Timed out waiting for D3D12 command slot");
                    return false;
                }
                slot = oldestSlot;
            }
            else
            {
                ++perf.busyDrops;
                resetHistoryPending = true;
                if (perfOn)
                    perf.waitTicks += (ReadQpcNow() - tWait0);
                return false;
            }
        }
        if (perfOn)
            perf.waitTicks += (ReadQpcNow() - tWait0);

        const bool useResponsive =
            (activeInitFlags & XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK) != 0 &&
            sharedResponsive.resource12 != nullptr &&
            input.responsiveMaskTexture != nullptr;

        const int64_t tCopyIn0 = perfOn ? ReadQpcNow() : 0;
        cachedContext4->CopyResource(sharedColor.texture11.Get(), input.colorTexture);
        if (!input.motionDepthWrittenDirectly)
        {
            cachedContext4->CopyResource(sharedMotion.texture11.Get(), input.decodedMotionTexture);
            cachedContext4->CopyResource(sharedDepth.texture11.Get(), input.deviceDepthTexture);
        }
        if (useResponsive)
            cachedContext4->CopyResource(sharedResponsive.texture11.Get(), input.responsiveMaskTexture);
        if (perfOn)
            perf.copyTicks += (ReadQpcNow() - tCopyIn0);

        const int64_t tRec0 = perfOn ? ReadQpcNow() : 0;
        HRESULT hr = slot->allocator->Reset();
        if (SUCCEEDED(hr))
            hr = slot->list->Reset(slot->allocator.Get(), nullptr);
        if (FAILED(hr))
        {
            Fail("D3D12 command allocator/list reset failed hr=" + FormatHResult(hr));
            return false;
        }

        D3D12_RESOURCE_BARRIER preBarriers[5]{};
        UINT preCount = 0;
        preBarriers[preCount++] = MakeTransitionBarrier(
            sharedColor.resource12.Get(),
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        preBarriers[preCount++] = MakeTransitionBarrier(
            sharedMotion.resource12.Get(),
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        preBarriers[preCount++] = MakeTransitionBarrier(
            sharedDepth.resource12.Get(),
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (useResponsive)
        {
            preBarriers[preCount++] = MakeTransitionBarrier(
                sharedResponsive.resource12.Get(),
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        preBarriers[preCount++] = MakeTransitionBarrier(
            sharedOutput.resource12.Get(),
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        slot->list->ResourceBarrier(preCount, preBarriers);

        xess_d3d12_execute_params_t execParams{};
        execParams.pColorTexture = sharedColor.resource12.Get();
        execParams.pVelocityTexture = sharedMotion.resource12.Get();
        execParams.pDepthTexture = sharedDepth.resource12.Get();
        execParams.pResponsivePixelMaskTexture = useResponsive ? sharedResponsive.resource12.Get() : nullptr;
        execParams.pOutputTexture = sharedOutput.resource12.Get();
        execParams.jitterOffsetX = input.jitterX;
        execParams.jitterOffsetY = input.jitterY;
        execParams.exposureScale = 1.0f;
        execParams.resetHistory = (input.resetHistory || resetHistoryPending) ? 1u : 0u;
        execParams.inputWidth = input.inputWidth;
        execParams.inputHeight = input.inputHeight;

        const xess_result_t execRes = pfnD3D12Execute(xessContext, slot->list.Get(), &execParams);
        if (execRes != XESS_RESULT_SUCCESS)
        {
            slot->list->Close();
            RecordExecuteError(std::string("xessD3D12Execute failed result=") + XessResultName(execRes) +
                               " (" + std::to_string(static_cast<int>(execRes)) + ")");
            return false;
        }

        D3D12_RESOURCE_BARRIER postBarriers[6]{};
        UINT postCount = 0;
        postBarriers[postCount++] = MakeUavBarrier(sharedOutput.resource12.Get());
        postBarriers[postCount++] = MakeTransitionBarrier(
            sharedOutput.resource12.Get(),
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        postBarriers[postCount++] = MakeTransitionBarrier(
            sharedColor.resource12.Get(),
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        postBarriers[postCount++] = MakeTransitionBarrier(
            sharedMotion.resource12.Get(),
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        postBarriers[postCount++] = MakeTransitionBarrier(
            sharedDepth.resource12.Get(),
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        if (useResponsive)
        {
            postBarriers[postCount++] = MakeTransitionBarrier(
                sharedResponsive.resource12.Get(),
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
        slot->list->ResourceBarrier(postCount, postBarriers);

        hr = slot->list->Close();
        if (FAILED(hr))
        {
            Fail("ID3D12GraphicsCommandList::Close failed hr=" + FormatHResult(hr));
            return false;
        }
        if (perfOn)
            perf.recordTicks += (ReadQpcNow() - tRec0);

        const uint64_t readyFence = ++nextFence;
        const uint64_t doneFence = ++nextFence;

        const int64_t tSig0 = perfOn ? ReadQpcNow() : 0;
        hr = cachedContext4->Signal(fence11.Get(), readyFence);
        const int64_t tSig1 = perfOn ? ReadQpcNow() : 0;
        if (perfOn)
            perf.sig11Ticks += (tSig1 - tSig0);
        if (FAILED(hr))
        {
            Fail("D3D11 context Signal(readyFence) failed hr=" + FormatHResult(hr));
            return false;
        }

        hr = queue12->Wait(fence12.Get(), readyFence);
        if (FAILED(hr))
        {
            Fail("D3D12 queue Wait(readyFence) failed hr=" + FormatHResult(hr));
            return false;
        }

        ID3D12CommandList* cmdLists[] = {slot->list.Get()};
        queue12->ExecuteCommandLists(1, cmdLists);

        hr = queue12->Signal(fence12.Get(), doneFence);
        const int64_t tD12End = perfOn ? ReadQpcNow() : 0;
        if (perfOn)
            perf.d12Ticks += (tD12End - tSig1);
        if (FAILED(hr))
        {
            Fail("D3D12 queue Signal(doneFence) failed hr=" + FormatHResult(hr), true);
            return false;
        }

        hr = cachedContext4->Wait(fence11.Get(), doneFence);
        if (perfOn)
            perf.wait11Ticks += (ReadQpcNow() - tD12End);
        if (FAILED(hr))
        {
            Fail("D3D11 context Wait(doneFence) failed hr=" + FormatHResult(hr), true);
            return false;
        }

        const int64_t tCopyOut0 = perfOn ? ReadQpcNow() : 0;
        lastOutputWasSharpened = false;
        if (input.skipCopyToGameOutput)
        {
            if (config.xessSrSharpness > 0.0f && input.sharpenPass && sharedOutput.srv11 &&
                EnsureSharpenedOutput(activeOutputW, activeOutputH, activeColorFmt))
            {
                if (input.sharpenPass->ApplySharpen(
                        input.context,
                        sharedOutput.srv11.Get(),
                        nullptr,
                        activeOutputW,
                        activeOutputH,
                        activeColorFmt,
                        config.xessSrSharpness,
                        sharpenedOutputUav.Get()))
                {
                    lastOutputWasSharpened = true;
                }
            }
        }
        else if (config.xessSrSharpness > 0.0f && input.sharpenPass && sharedOutput.srv11)
        {
            if (!input.sharpenPass->ApplySharpen(
                    input.context,
                    sharedOutput.srv11.Get(),
                    input.gameOutputTexture,
                    activeOutputW,
                    activeOutputH,
                    input.outputFormat,
                    config.xessSrSharpness))
            {
                cachedContext4->CopyResource(input.gameOutputTexture, sharedOutput.texture11.Get());
            }
        }
        else
        {
            cachedContext4->CopyResource(input.gameOutputTexture, sharedOutput.texture11.Get());
        }
        if (perfOn)
            perf.copyTicks += (ReadQpcNow() - tCopyOut0);

        slot->doneFence = doneFence;
        lastSubmittedFence = doneFence;
        if (executedFrames == 0 || consecutiveExecuteErrors > 0)
            statusText = "XeSS-SR active (D3D12 bridge)";
        consecutiveExecuteErrors = 0;
        resetHistoryPending = false;
        ++executedFrames;
        return true;
    }

    bool ExecuteFrame(const XeSSFrameInput& input, const ModConfig& config)
    {
        if (!std::isfinite(input.jitterX) || !std::isfinite(input.jitterY) ||
            std::abs(input.jitterX) > 0.5f || std::abs(input.jitterY) > 0.5f)
        {
            resetHistoryPending = true;
            std::ostringstream warn;
            warn << "XESS_SR_INVALID_JITTER jitter=(" << input.jitterX << ',' << input.jitterY
                 << ") out of [-0.5, 0.5]; resetting history and skipping frame";
            LogWarn(warn.str());
            return false;
        }
        if (!EnsureReadyForInput(input, config))
            return false;
        if (activeBackend == ActiveBackend::D3D11)
            return ExecuteFrameD3D11(input, config);
        return ExecuteFrameD3D12(input, config);
    }

    void Shutdown(bool processDetaching)
    {
        if (processDetaching)
            return;

        if (activeBackend == ActiveBackend::D3D12)
        {
            WaitForFenceValue(lastSubmittedFence, 10000);
        }
        else if (activeBackend == ActiveBackend::D3D11 && device11 && executedFrames > 0)
        {
            ComPtr<ID3D11DeviceContext> immCtx;
            device11->GetImmediateContext(&immCtx);
            FlushDx11GpuSync(immCtx.Get());
        }

        if (xessContext && pfnDestroyContext)
        {
            const xess_result_t res = pfnDestroyContext(xessContext);
            LogInfo(std::string("XESS_DESTROY_CONTEXT result=") + XessResultName(res));
            xessContext = nullptr;
        }
        xessInitialized = false;
        contextReady = false;
        cachedQualityValid = false;
        activeMaxResponsiveMaskValue = -1.0f;
        activeBackend = ActiveBackend::None;

        sharpenedOutputUav.Reset();
        sharpenedOutputSrv.Reset();
        sharpenedOutputTex.Reset();
        sharpenedOutputW = 0;
        sharpenedOutputH = 0;
        sharpenedOutputFmt = DXGI_FORMAT_UNKNOWN;
        lastOutputWasSharpened = false;

        dx11ResponsiveFallbackTex.Reset();
        dx11ResponsiveFallbackW = 0;
        dx11ResponsiveFallbackH = 0;
        dx11ColorFallbackTex.Reset();
        dx11ColorFallbackW = 0;
        dx11ColorFallbackH = 0;
        dx11ColorFallbackFmt = DXGI_FORMAT_UNKNOWN;
        dx11OutputUav.Reset();
        dx11OutputSrv.Reset();
        dx11OutputTex.Reset();
        dx11OutputW = 0;
        dx11OutputH = 0;
        dx11OutputFmt = DXGI_FORMAT_UNKNOWN;
        dx11IsolatedState.Reset();
        cachedContext1.Reset();
        cachedContext1Raw = nullptr;
        loggedDx11ColorPath = false;

        sharedOutput.Reset();
        sharedResponsive.Reset();
        sharedDepth.Reset();
        sharedMotion.Reset();
        sharedColor.Reset();

        tempTextureHeap.Reset();
        tempBufferHeap.Reset();
        tempBufferHeapBytes = 0;
        tempTextureHeapBytes = 0;
        tempHeapsHighPriority = false;

        for (CommandSlot& slot : slots)
        {
            slot.list.Reset();
            slot.allocator.Reset();
            slot.doneFence = 0;
        }

        if (fenceEvent)
        {
            CloseHandle(fenceEvent);
            fenceEvent = nullptr;
        }

        cachedContext4.Reset();
        cachedContext4Raw = nullptr;
        fence11.Reset();
        fence12.Reset();
        queue12.Reset();
        device12.Reset();
        device11_5.Reset();
        device11_1.Reset();
        device11.Reset();

        pfnDx11CreateContext = nullptr;
        pfnDx11Init = nullptr;
        pfnDx11Execute = nullptr;
        pfnD3D12CreateContext = nullptr;
        pfnD3D12Init = nullptr;
        pfnD3D12Execute = nullptr;
        ClearCommonXessExports();

        if (xessDx11Module)
        {
            FreeLibrary(xessDx11Module);
            xessDx11Module = nullptr;
        }
        if (xessD3D12Module)
        {
            FreeLibrary(xessD3D12Module);
            xessD3D12Module = nullptr;
        }
        if (d3d12Module)
        {
            FreeLibrary(d3d12Module);
            d3d12Module = nullptr;
        }
    }
};

XeSSSRBridge::XeSSSRBridge() : impl_(std::make_unique<Impl>()) {}

XeSSSRBridge::~XeSSSRBridge()
{
    if (impl_)
        impl_->Shutdown(false);
}

void XeSSSRBridge::SetSearchDirectory(const std::wstring& dir)
{
    impl_->searchDir = dir;
}

bool XeSSSRBridge::PrepareDirectTargets(
    const XeSSFrameInput& input,
    const ModConfig& config,
    ID3D11UnorderedAccessView** outMotionUav,
    ID3D11UnorderedAccessView** outDepthUav)
{
    if (outMotionUav) *outMotionUav = nullptr;
    if (outDepthUav) *outDepthUav = nullptr;
    if (!impl_->EnsureReadyForInput(input, config))
        return false;
    // Native D3D11 backend consumes MotionDepthPass's native D3D11 decodedMotion/deviceDepth directly (0 copies).
    if (impl_->activeBackend != ActiveBackend::D3D12)
        return false;
    if (!impl_->sharedMotion.uav11 || !impl_->sharedDepth.uav11)
        return false;
    if (outMotionUav) *outMotionUav = impl_->sharedMotion.uav11.Get();
    if (outDepthUav) *outDepthUav = impl_->sharedDepth.uav11.Get();
    return true;
}

bool XeSSSRBridge::Execute(const XeSSFrameInput& input, const ModConfig& config)
{
    return impl_->ExecuteFrame(input, config);
}

ID3D11ShaderResourceView* XeSSSRBridge::OutputShaderResourceView() const
{
    if (impl_->lastOutputWasSharpened && impl_->sharpenedOutputSrv)
        return impl_->sharpenedOutputSrv.Get();
    if (impl_->activeBackend == ActiveBackend::D3D11)
        return impl_->dx11OutputSrv.Get();
    return impl_->sharedOutput.srv11.Get();
}

ID3D11Texture2D* XeSSSRBridge::OutputTexture(
    uint32_t* outWidth,
    uint32_t* outHeight,
    DXGI_FORMAT* outFormat) const
{
    if (outWidth) *outWidth = 0;
    if (outHeight) *outHeight = 0;
    if (outFormat) *outFormat = DXGI_FORMAT_UNKNOWN;

    if (impl_->lastOutputWasSharpened && impl_->sharpenedOutputTex)
    {
        if (outWidth) *outWidth = impl_->sharpenedOutputW;
        if (outHeight) *outHeight = impl_->sharpenedOutputH;
        if (outFormat) *outFormat = impl_->sharpenedOutputFmt;
        return impl_->sharpenedOutputTex.Get();
    }
    if (impl_->activeBackend == ActiveBackend::D3D11)
    {
        if (impl_->dx11OutputTex)
        {
            if (outWidth) *outWidth = impl_->dx11OutputW;
            if (outHeight) *outHeight = impl_->dx11OutputH;
            if (outFormat) *outFormat = impl_->dx11OutputFmt;
        }
        return impl_->dx11OutputTex.Get();
    }
    if (impl_->sharedOutput.texture11)
    {
        if (outWidth) *outWidth = impl_->sharedOutput.width;
        if (outHeight) *outHeight = impl_->sharedOutput.height;
        if (outFormat) *outFormat = impl_->sharedOutput.format;
    }
    return impl_->sharedOutput.texture11.Get();
}

bool XeSSSRBridge::QueryOptimalInputResolution(
    uint32_t outputWidth,
    uint32_t outputHeight,
    int32_t qualitySetting,
    uint32_t& outOptimalW,
    uint32_t& outOptimalH,
    uint32_t& outMinW,
    uint32_t& outMinH,
    uint32_t& outMaxW,
    uint32_t& outMaxH) const
{
    outOptimalW = outOptimalH = outMinW = outMinH = outMaxW = outMaxH = 0;
    if (!impl_->xessContext || !impl_->pfnGetOptimalInputResolution)
        return false;
    const xess_2d_t outRes{outputWidth, outputHeight};
    xess_2d_t opt{}, minR{}, maxR{};
    const xess_result_t res = impl_->pfnGetOptimalInputResolution(
        impl_->xessContext,
        &outRes,
        static_cast<xess_quality_settings_t>(qualitySetting),
        &opt,
        &minR,
        &maxR);
    if (res != XESS_RESULT_SUCCESS)
        return false;
    outOptimalW = opt.x;
    outOptimalH = opt.y;
    outMinW = minR.x;
    outMinH = minR.y;
    outMaxW = maxR.x;
    outMaxH = maxR.y;
    return true;
}

XeSSPerfBreakdown XeSSSRBridge::ConsumePerfBreakdown()
{
    XeSSPerfBreakdown out = impl_->perf;
    impl_->perf = {};
    return out;
}

void XeSSSRBridge::RequestHistoryReset()
{
    impl_->resetHistoryPending = true;
}

void XeSSSRBridge::ClearFailureLatchForRetry()
{
    if (!impl_->unrecoverableFenceHazard)
    {
        impl_->failureLatched = false;
        impl_->consecutiveExecuteErrors = 0;
        impl_->resetHistoryPending = true;
    }
}

bool XeSSSRBridge::WaitForGpuIdle(uint32_t timeoutMs)
{
    if (impl_->activeBackend == ActiveBackend::D3D11)
    {
        if (impl_->device11)
        {
            ComPtr<ID3D11DeviceContext> immCtx;
            impl_->device11->GetImmediateContext(&immCtx);
            impl_->FlushDx11GpuSync(immCtx.Get());
        }
        return true;
    }
    return impl_->WaitForFenceValue(impl_->lastSubmittedFence, timeoutMs);
}

void XeSSSRBridge::Shutdown(bool processDetaching)
{
    impl_->Shutdown(processDetaching);
}

XeSSBridgeStatus XeSSSRBridge::Status() const
{
    XeSSBridgeStatus s{};
    s.initialized = impl_->xessInitialized;
    s.failureLatched = impl_->failureLatched || impl_->unrecoverableFenceHazard;
    s.executedFrames = impl_->executedFrames;
    s.lastSubmittedFence = impl_->lastSubmittedFence;
    s.inputWidth = impl_->activeInputW;
    s.inputHeight = impl_->activeInputH;
    s.outputWidth = impl_->activeOutputW;
    s.outputHeight = impl_->activeOutputH;
    s.activeQualitySetting = static_cast<int32_t>(impl_->activeQuality);
    s.activeInitFlags = impl_->activeInitFlags;
    s.activeMaxResponsiveMaskValue =
        (impl_->activeMaxResponsiveMaskValue >= 0.0f) ? impl_->activeMaxResponsiveMaskValue : 0.8f;
    s.activeQualityName = XessQualityName(impl_->activeQuality);
    if (impl_->activeBackend == ActiveBackend::D3D11)
    {
        s.activeBackendName = "d3d11";
        s.activeBackendShortTag = "DX11";
    }
    else if (impl_->activeBackend == ActiveBackend::D3D12)
    {
        s.activeBackendName = "d3d12";
        s.activeBackendShortTag = "DX12";
    }
    else
    {
        s.activeBackendName = "none";
        s.activeBackendShortTag = "OFF";
    }
    s.statusText = impl_->statusText;
    return s;
}

XeSSBridgeOsdStatus XeSSSRBridge::OsdStatus() const
{
    XeSSBridgeOsdStatus s{};
    s.failureLatched = impl_->failureLatched || impl_->unrecoverableFenceHazard;
    s.activeQualityName = XessQualityName(impl_->activeQuality);
    if (impl_->activeBackend == ActiveBackend::D3D11)
        s.activeBackendShortTag = "DX11";
    else if (impl_->activeBackend == ActiveBackend::D3D12)
        s.activeBackendShortTag = "DX12";
    else
        s.activeBackendShortTag = "OFF";
    return s;
}
} // namespace aco
