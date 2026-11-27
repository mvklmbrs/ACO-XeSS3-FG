#include "xell_controller.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <iomanip>
#include <sstream>

#include "logger.h"

namespace aco
{
namespace
{
std::atomic<bool> g_xellLogDebugAsInfo{false};

inline int64_t ReadQpcNow()
{
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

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

const char* XellResultName(xell_result_t res)
{
    switch (res)
    {
    case XELL_RESULT_SUCCESS: return "SUCCESS";
    case XELL_RESULT_ERROR_UNSUPPORTED_DEVICE: return "ERROR_UNSUPPORTED_DEVICE";
    case XELL_RESULT_ERROR_UNSUPPORTED_DRIVER: return "ERROR_UNSUPPORTED_DRIVER";
    case XELL_RESULT_ERROR_UNINITIALIZED: return "ERROR_UNINITIALIZED";
    case XELL_RESULT_ERROR_INVALID_ARGUMENT: return "ERROR_INVALID_ARGUMENT";
    case XELL_RESULT_ERROR_DEVICE: return "ERROR_DEVICE";
    case XELL_RESULT_ERROR_NOT_IMPLEMENTED: return "ERROR_NOT_IMPLEMENTED";
    case XELL_RESULT_ERROR_INVALID_CONTEXT: return "ERROR_INVALID_CONTEXT";
    case XELL_RESULT_ERROR_UNSUPPORTED: return "ERROR_UNSUPPORTED";
    case XELL_RESULT_ERROR_UNKNOWN: return "ERROR_UNKNOWN";
    default: return "OTHER";
    }
}

xell_logging_level_t MapXellLogLevel(XeSSSdkLogLevel level)
{
    switch (level)
    {
    case XeSSSdkLogLevel::Warning: return XELL_LOGGING_LEVEL_WARNING;
    case XeSSSdkLogLevel::Debug: return XELL_LOGGING_LEVEL_DEBUG;
    case XeSSSdkLogLevel::Info:
    default: return XELL_LOGGING_LEVEL_INFO;
    }
}

void XeLLSdkLogCallback(const char* message, xell_logging_level_t level)
{
    if (!IsLogLevelEnabled(LogLevel::Error) || !message || !message[0])
        return;
    LogLevel targetLevel = LogLevel::Debug;
    switch (level)
    {
    case XELL_LOGGING_LEVEL_ERROR: targetLevel = LogLevel::Error; break;
    case XELL_LOGGING_LEVEL_WARNING: targetLevel = LogLevel::Warn; break;
    case XELL_LOGGING_LEVEL_INFO: targetLevel = LogLevel::Info; break;
    default:
        targetLevel = g_xellLogDebugAsInfo.load(std::memory_order_relaxed)
            ? LogLevel::Info
            : LogLevel::Debug;
        break;
    }
    if (!IsLogLevelEnabled(targetLevel))
        return;
    WriteLog(targetLevel, std::string("[libxell] ") + message);
}
} // namespace

XeLLController::~XeLLController()
{
    Shutdown(false);
}

void XeLLController::SetSearchDirectory(const std::wstring& dir)
{
    searchDir_ = dir;
}

HMODULE XeLLController::LoadXeLLDll(std::wstring& loadedFrom)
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

    if (!searchDir_.empty())
    {
        std::wstring candidate = searchDir_;
        if (!candidate.empty() && candidate.back() != L'\\' && candidate.back() != L'/')
            candidate += L'\\';
        candidate += L"libxell.dll";
        if (HMODULE mod = tryLoad(candidate, LOAD_WITH_ALTERED_SEARCH_PATH))
            return mod;
    }

    {
        HMODULE selfMod{};
        GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&XeLLSdkLogCallback),
            &selfMod);
        const std::wstring sibling = SiblingPath(selfMod, L"libxell.dll");
        if (HMODULE mod = tryLoad(sibling, LOAD_WITH_ALTERED_SEARCH_PATH))
            return mod;
    }

    return tryLoad(L"libxell.dll", 0);
}

bool XeLLController::Initialize(ID3D12Device* device12, const ModConfig& config)
{
    if (available_)
        return true;

    LARGE_INTEGER freq{};
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0)
        qpcTicksToMs_ = 1000.0 / static_cast<double>(freq.QuadPart);

    if (!device12)
    {
        statusText_ = "XeLL init skipped (null D3D12 device)";
        return false;
    }

    std::wstring loadedFrom;
    module_ = LoadXeLLDll(loadedFrom);
    if (!module_)
    {
        statusText_ = "libxell.dll not found";
        LogWarn("XELL_UNAVAILABLE libxell.dll not found (copy libxell.dll next to dinput8.dll / ACOdyssey.exe); continuing ProxySwapChain without XeLL");
        return false;
    }

    const bool requiredOk =
        ResolveSymbol(module_, "xellD3D12CreateContext", pfnCreateContext_) &&
        ResolveSymbol(module_, "xellDestroyContext", pfnDestroyContext_) &&
        ResolveSymbol(module_, "xellSetSleepMode", pfnSetSleepMode_) &&
        ResolveSymbol(module_, "xellSleep", pfnSleep_) &&
        ResolveSymbol(module_, "xellAddMarkerData", pfnAddMarkerData_);

    ResolveSymbol(module_, "xellGetSleepMode", pfnGetSleepMode_);
    ResolveSymbol(module_, "xellGetVersion", pfnGetVersion_);
    ResolveSymbol(module_, "xellSetLoggingCallback", pfnSetLoggingCallback_);
    ResolveSymbol(module_, "xellGetFramesReports", pfnGetFramesReports_);

    if (!requiredOk)
    {
        statusText_ = "libxell.dll missing required exports";
        LogWarn("XELL_UNAVAILABLE libxell.dll is missing required exports; continuing without XeLL");
        Shutdown(false);
        return false;
    }

    version_ = {};
    if (pfnGetVersion_)
        pfnGetVersion_(&version_);

    {
        std::ostringstream msg;
        msg << "XELL_DLL_LOADED path=\"" << Utf8FromWide(loadedFrom) << "\""
            << " version=" << version_.major << '.' << version_.minor << '.' << version_.patch;
        LogInfo(msg.str());
    }

    const xell_result_t createRes = pfnCreateContext_(device12, &context_);
    if (createRes != XELL_RESULT_SUCCESS || !context_)
    {
        statusText_ = std::string("xellD3D12CreateContext failed: ") + XellResultName(createRes);
        LogWarn("XELL_UNAVAILABLE xellD3D12CreateContext failed result=" +
                std::string(XellResultName(createRes)) + " (" +
                std::to_string(static_cast<int>(createRes)) + "); continuing without XeLL");
        Shutdown(false);
        return false;
    }

    g_xellLogDebugAsInfo.store(
        config.xessSrSdkLogLevel == XeSSSdkLogLevel::Debug, std::memory_order_relaxed);
    if (pfnSetLoggingCallback_ && IsLogLevelEnabled(LogLevel::Error))
    {
        pfnSetLoggingCallback_(context_, MapXellLogLevel(config.xessSrSdkLogLevel), XeLLSdkLogCallback);
    }

    {
        std::lock_guard<std::mutex> lock(markerMutex_);
        available_ = true;
        frameId_ = 1;
        frameClosed_ = false;
        simStarted_ = false;
        renderSubmitStarted_ = false;
        presentStarted_ = false;
        sleepCalls_ = 0;
        earlyRenderSubmitCalls_ = 0;
    }
    lastReportQueryQpc_ = 0;
    validReports_ = 0;
    simMs_ = renderSubmitMs_ = presentMs_ = totalLatencyMs_ = 0.0f;

    const bool modeOk = SetSleepMode(config.xellEnable, config.xellBoost, config.xellFpsLimit);

    std::ostringstream initMsg;
    initMsg << "XELL_INITIALIZED version=" << version_.major << '.' << version_.minor << '.' << version_.patch
            << " enabled=" << (enabled_ ? 1 : 0)
            << " boost=" << (boost_ ? 1 : 0)
            << " fpsLimit=" << fpsLimit_
            << " minIntervalUs=" << minimumIntervalUs_
            << " setSleepModeOk=" << (modeOk ? 1 : 0);
    LogInfo(initMsg.str());
    return true;
}

bool XeLLController::SetSleepMode(bool enabled, bool boost, uint32_t fpsLimit)
{
    const uint32_t minUs = (fpsLimit > 0) ? (1000000u / fpsLimit) : 0u;
    return SetSleepModeIntervalUs(enabled, boost, minUs, fpsLimit);
}

bool XeLLController::SetSleepModeIntervalUs(
    bool enabled, bool boost, uint32_t minimumIntervalUs, uint32_t displayFpsLimit)
{
    if (!available_ || !context_ || !pfnSetSleepMode_)
        return false;

    xell_sleep_params_t params{};
    params.minimumIntervalUs = enabled ? minimumIntervalUs : 0u;
    params.bLowLatencyMode = enabled ? 1u : 0u;
    params.bLowLatencyBoost = (enabled && boost) ? 1u : 0u;
    params.reserved = 0u;

    const xell_result_t res = pfnSetSleepMode_(context_, &params);
    if (res != XELL_RESULT_SUCCESS)
    {
        LogWarn(std::string("xellSetSleepMode failed result=") + XellResultName(res) +
                " (" + std::to_string(static_cast<int>(res)) + ")");
        return false;
    }

    enabled_ = enabled;
    boost_ = boost;
    fpsLimit_ = displayFpsLimit;
    minimumIntervalUs_ = params.minimumIntervalUs;
    statusText_ = enabled_ ? "XeLL active" : "XeLL pass-through (OFF)";
    return true;
}

void XeLLController::EmitMarker(uint32_t frameId, xell_latency_marker_type_t marker)
{
    if (!available_ || !context_ || !pfnAddMarkerData_)
        return;
    (void)pfnAddMarkerData_(context_, frameId, marker);
}

uint32_t XeLLController::CurrentFrameId() const
{
    std::lock_guard<std::mutex> lock(markerMutex_);
    return frameId_;
}

bool XeLLController::OnEarlyRenderSubmitStart()
{
    std::lock_guard<std::mutex> lock(markerMutex_);
    if (!available_ || !context_ || frameClosed_ || renderSubmitStarted_ || presentStarted_)
        return false;

    if (!simStarted_)
    {
        EmitMarker(frameId_, XELL_SIMULATION_START);
        EmitMarker(frameId_, XELL_SIMULATION_END);
    }
    else
    {
        EmitMarker(frameId_, XELL_SIMULATION_END);
        simStarted_ = false;
    }
    EmitMarker(frameId_, XELL_RENDERSUBMIT_START);
    renderSubmitStarted_ = true;
    ++earlyRenderSubmitCalls_;
    return true;
}

void XeLLController::OnBeforeRenderSubmit()
{
    std::lock_guard<std::mutex> lock(markerMutex_);
    if (!available_ || !context_ || frameClosed_)
        return;
    if (renderSubmitStarted_)
        return; // Already opened earlier in this frame via NotifyRenderSubmitStart().

    if (!simStarted_)
    {
        EmitMarker(frameId_, XELL_SIMULATION_START);
        EmitMarker(frameId_, XELL_SIMULATION_END);
    }
    else
    {
        EmitMarker(frameId_, XELL_SIMULATION_END);
        simStarted_ = false;
    }
    EmitMarker(frameId_, XELL_RENDERSUBMIT_START);
    renderSubmitStarted_ = true;
}

void XeLLController::OnAfterRenderSubmit()
{
    std::lock_guard<std::mutex> lock(markerMutex_);
    if (!available_ || !context_)
        return;
    if (renderSubmitStarted_)
    {
        EmitMarker(frameId_, XELL_RENDERSUBMIT_END);
        renderSubmitStarted_ = false;
    }
}

void XeLLController::OnBeforePresent()
{
    std::lock_guard<std::mutex> lock(markerMutex_);
    if (!available_ || !context_ || frameClosed_)
        return;
    EmitMarker(frameId_, XELL_PRESENT_START);
    presentStarted_ = true;
}

void XeLLController::OnAfterPresent()
{
    {
        std::lock_guard<std::mutex> lock(markerMutex_);
        if (!available_ || !context_)
            return;
        if (presentStarted_)
        {
            EmitMarker(frameId_, XELL_PRESENT_END);
            presentStarted_ = false;
        }
        frameClosed_ = true;
    }
    RefreshFrameReports(false);
}

void XeLLController::AbortCurrentFrame()
{
    std::lock_guard<std::mutex> lock(markerMutex_);
    if (!available_ || !context_)
    {
        frameClosed_ = true;
        return;
    }
    if (presentStarted_)
    {
        EmitMarker(frameId_, XELL_PRESENT_END);
        presentStarted_ = false;
    }
    if (renderSubmitStarted_)
    {
        EmitMarker(frameId_, XELL_RENDERSUBMIT_END);
        renderSubmitStarted_ = false;
    }
    if (simStarted_)
    {
        EmitMarker(frameId_, XELL_SIMULATION_END);
        simStarted_ = false;
    }
    // Keep frameClosed_ == true without advancing frameId_ so no markers are ever emitted
    // for an unslept frameId before the next SleepAndBeginNextFrame() calls xellSleep(nextId).
    frameClosed_ = true;
}

int64_t XeLLController::SleepAndBeginNextFrame()
{
    xell_context_handle_t ctx{};
    XellSleepFn sleepFn{};
    uint32_t nextId = 0;
    {
        std::lock_guard<std::mutex> lock(markerMutex_);
        if (!available_ || !context_ || !pfnSleep_)
            return 0;
        // Keep frameClosed_ == true while pfnSleep_ executes outside markerMutex_ so no worker
        // thread can submit markers for nextId before xellSleep(nextId) returns.
        frameClosed_ = true;
        nextId = frameId_ + 1u;
        if (nextId == 0)
            nextId = 1u;
        ctx = context_;
        sleepFn = pfnSleep_;
    }

    // Per Intel XeLL integration checklist, always invoke xellSleep + markers each frame
    // and control latency reduction strictly through xellSetSleepMode (pass-through when OFF).
    const bool measureTicks = IsLogLevelEnabled(LogLevel::Info);
    const int64_t t0 = measureTicks ? ReadQpcNow() : 0;
    (void)sleepFn(ctx, nextId);
    const int64_t dt = measureTicks ? (ReadQpcNow() - t0) : 0;

    {
        std::lock_guard<std::mutex> lock(markerMutex_);
        if (!available_ || !context_)
            return dt;
        frameId_ = nextId;
        ++sleepCalls_;
        EmitMarker(frameId_, XELL_SIMULATION_START);
        simStarted_ = true;
        renderSubmitStarted_ = false;
        presentStarted_ = false;
        frameClosed_ = false;
    }
    return dt;
}

bool XeLLController::RefreshFrameReports(bool force)
{
    if (!available_ || !context_ || !pfnGetFramesReports_)
        return false;

    const int64_t now = ReadQpcNow();
    if (!force && lastReportQueryQpc_ != 0 && qpcTicksToMs_ > 0.0)
    {
        const double elapsedMs = static_cast<double>(now - lastReportQueryQpc_) * qpcTicksToMs_;
        const double minIntervalMs = (validReports_ == 0 && sleepCalls_ >= 4) ? 50.0 : 500.0;
        if (elapsedMs < minIntervalMs)
            return false;
    }
    if (sleepCalls_ < 2 && !force)
        return false;
    lastReportQueryQpc_ = now;

    std::array<xell_frame_report_t, 64> reports{};
    const xell_result_t res = pfnGetFramesReports_(context_, reports.data());
    if (res != XELL_RESULT_SUCCESS)
        return false;

    double sumSim = 0.0;
    double sumSub = 0.0;
    double sumPres = 0.0;
    double sumTot = 0.0;
    uint32_t valid = 0;

    for (const xell_frame_report_t& r : reports)
    {
        if (r.m_frame_id == 0 || r.m_sim_start_ts == 0 || r.m_present_end_ts < r.m_sim_start_ts)
            continue;
        const double totMs = static_cast<double>(r.m_present_end_ts - r.m_sim_start_ts) * 1e-6;
        if (totMs <= 0.0 || totMs > 2000.0)
            continue;
        const double sMs = (r.m_sim_end_ts >= r.m_sim_start_ts)
            ? static_cast<double>(r.m_sim_end_ts - r.m_sim_start_ts) * 1e-6
            : 0.0;
        const double rMs = (r.m_render_submit_end_ts >= r.m_render_submit_start_ts)
            ? static_cast<double>(r.m_render_submit_end_ts - r.m_render_submit_start_ts) * 1e-6
            : 0.0;
        const double pMs = (r.m_present_end_ts >= r.m_present_start_ts)
            ? static_cast<double>(r.m_present_end_ts - r.m_present_start_ts) * 1e-6
            : 0.0;
        sumSim += sMs;
        sumSub += rMs;
        sumPres += pMs;
        sumTot += totMs;
        ++valid;
    }

    if (valid == 0)
        return false;

    const float avgSim = static_cast<float>(sumSim / static_cast<double>(valid));
    const float avgSub = static_cast<float>(sumSub / static_cast<double>(valid));
    const float avgPres = static_cast<float>(sumPres / static_cast<double>(valid));
    const float avgTot = static_cast<float>(sumTot / static_cast<double>(valid));

    if (validReports_ == 0)
    {
        simMs_ = avgSim;
        renderSubmitMs_ = avgSub;
        presentMs_ = avgPres;
        totalLatencyMs_ = avgTot;
    }
    else
    {
        constexpr float kAlpha = 0.35f;
        simMs_ = simMs_ * (1.0f - kAlpha) + avgSim * kAlpha;
        renderSubmitMs_ = renderSubmitMs_ * (1.0f - kAlpha) + avgSub * kAlpha;
        presentMs_ = presentMs_ * (1.0f - kAlpha) + avgPres * kAlpha;
        totalLatencyMs_ = totalLatencyMs_ * (1.0f - kAlpha) + avgTot * kAlpha;
    }
    validReports_ = valid;
    return true;
}

void XeLLController::Shutdown(bool processDetaching)
{
    if (processDetaching)
        return;

    xell_context_handle_t ctxToDestroy{};
    XellDestroyContextFn destroyFn{};
    {
        std::lock_guard<std::mutex> lock(markerMutex_);
        ctxToDestroy = context_;
        destroyFn = pfnDestroyContext_;
        context_ = nullptr;
        available_ = false;
        enabled_ = false;
        frameClosed_ = true;
        simStarted_ = false;
        renderSubmitStarted_ = false;
        presentStarted_ = false;
    }

    if (ctxToDestroy && destroyFn)
    {
        const xell_result_t res = destroyFn(ctxToDestroy);
        LogInfo(std::string("XELL_DESTROY_CONTEXT result=") + XellResultName(res));
    }

    pfnCreateContext_ = nullptr;
    pfnDestroyContext_ = nullptr;
    pfnSetSleepMode_ = nullptr;
    pfnGetSleepMode_ = nullptr;
    pfnSleep_ = nullptr;
    pfnAddMarkerData_ = nullptr;
    pfnGetVersion_ = nullptr;
    pfnSetLoggingCallback_ = nullptr;
    pfnGetFramesReports_ = nullptr;

    if (module_)
    {
        FreeLibrary(module_);
        module_ = nullptr;
    }
}

void XeLLController::WriteStatusTo(XeLLStatus& s) const
{
    s.available = available_;
    s.enabled = available_ && enabled_;
    s.boost = boost_;
    s.fpsLimit = fpsLimit_;
    s.minimumIntervalUs = minimumIntervalUs_;
    s.versionMajor = version_.major;
    s.versionMinor = version_.minor;
    s.versionPatch = version_.patch;
    s.validReports = validReports_;
    {
        std::lock_guard<std::mutex> lock(markerMutex_);
        s.sleepCalls = sleepCalls_;
        s.earlyRenderSubmitCalls = earlyRenderSubmitCalls_;
    }
    s.simMs = simMs_;
    s.renderSubmitMs = renderSubmitMs_;
    s.presentMs = presentMs_;
    s.totalLatencyMs = totalLatencyMs_;
    if (s.statusText != statusText_)
        s.statusText = statusText_;
}

XeLLStatus XeLLController::Status() const
{
    XeLLStatus s{};
    WriteStatusTo(s);
    return s;
}
} // namespace aco
