#include <Windows.h>
#include <dinput.h>

#include <array>
#include <atomic>
#include <sstream>
#include <string>

#include "config.h"
#include "logger.h"
#include "taa_hooks.h"

namespace
{
constexpr wchar_t kModIniFileName[] = L"ACOdysseyXeSS3.ini";
constexpr wchar_t kModLogFileName[] = L"ACOdysseyXeSS3.log";
constexpr DWORD kInitWaitTimeoutMs = 1500;

HMODULE g_selfInstance{};
std::atomic<bool> g_bootstrapLaunched{false};
std::atomic<HANDLE> g_initReadyEvent{nullptr};
aco::GameIniPatchResult g_earlyIniPatch{};
bool g_earlyIniPatchExecuted{false};

class SystemDInput8Chain
{
public:
    HMODULE GetModule()
    {
        if (HMODULE existing = module_.load(std::memory_order_acquire))
            return existing;

        std::array<wchar_t, MAX_PATH> sysDir{};
        const UINT len = GetSystemDirectoryW(sysDir.data(), static_cast<UINT>(sysDir.size()));
        if (len == 0 || len >= sysDir.size())
            return nullptr;

        std::wstring dllPath;
        dllPath.reserve(len + 16);
        dllPath.assign(sysDir.data(), len);
        dllPath.append(L"\\dinput8.dll");

        HMODULE loaded = LoadLibraryW(dllPath.c_str());
        if (!loaded)
            return nullptr;

        HMODULE expected = nullptr;
        if (module_.compare_exchange_strong(
                expected, loaded, std::memory_order_acq_rel, std::memory_order_acquire))
        {
            return loaded;
        }
        FreeLibrary(loaded);
        return expected;
    }

    template <typename ProcType>
    ProcType Lookup(const char* symbolName)
    {
        HMODULE mod = GetModule();
        return mod ? reinterpret_cast<ProcType>(GetProcAddress(mod, symbolName)) : nullptr;
    }

    void ClearOnProcessDetach() { module_.store(nullptr, std::memory_order_release); }

private:
    std::atomic<HMODULE> module_{nullptr};
};

SystemDInput8Chain g_systemDInput8;

DWORD WINAPI BootstrapModWorker(LPVOID)
{
    struct ReadyEventGuard
    {
        ~ReadyEventGuard()
        {
            if (HANDLE ev = g_initReadyEvent.load(std::memory_order_acquire))
                SetEvent(ev);
        }
    } signalOnExit;

    const std::wstring iniPath = aco::SiblingPath(g_selfInstance, kModIniFileName);
    const std::wstring logPath = aco::SiblingPath(g_selfInstance, kModLogFileName);
    const aco::ModConfig config = aco::LoadModConfig(iniPath);

    aco::InitLogger(logPath, config.logLevel);
    if (aco::IsLogLevelEnabled(aco::LogLevel::Info))
    {
        std::ostringstream banner;
        banner << "ACOdysseyXeSS3 Stage 4 initializing"
               << " ini=\"" << aco::Utf8FromWide(iniPath) << "\""
               << " enable=" << (config.enable ? 1 : 0)
               << " xessSR=" << (config.xessSrEnabledByDefault ? 1 : 0)
               << " backend=" << aco::XeSSBackendModeName(config.xessSrBackend)
               << " trueUpscale=" << (config.xessSrEnableTrueUpscale ? 1 : 0)
               << " quality=" << aco::XeSSQualityModeName(config.xessSrQuality)
               << " responsiveMask=" << (config.xessSrUseResponsiveMask ? 1 : 0)
               << " maxRespMask=" << config.xessSrMaxResponsiveMaskValue
               << " skipGameTaa=" << (config.xessSrSkipGameTaa ? 1 : 0)
               << " preserveOverlays=" << (config.xessSrPreservePostTaaOverlays ? 1 : 0)
               << " cpuCb2=" << (config.xessSrCpuTrackCameraCb2 ? 1 : 0)
               << " sdkLog=" << aco::XeSSSdkLogLevelName(config.xessSrSdkLogLevel)
               << " d3d12ComputeQ=" << (config.xessSrD3D12ComputeQueue ? 1 : 0)
               << " sharpness=" << config.xessSrSharpness
               << " mipBias=" << (config.xessSrMipBiasAuto ? "auto(" : "")
               << config.xessSrMipBias << (config.xessSrMipBiasAuto ? ")" : "")
               << " gamePixelDensity=" << config.xessSrGamePixelDensity
               << " cpuTweaks=" << (config.cpuTweaksEnable ? 1 : 0)
               << " cpuAffinity=" << aco::CpuAffinityModeName(config.cpuAffinityMode)
               << " cpuPwrThrot=" << (config.cpuDisablePowerThrottling ? 1 : 0)
               << " cpuTimerUs=" << config.cpuTimerResolutionUs
               << " cpuPrio=" << aco::ProcessPriorityModeName(config.cpuProcessPriority)
               << " cpuMmcss=" << (config.cpuEnableMmcss ? 1 : 0)
               << " proxySC=" << (config.proxySwapChainEnable ? 1 : 0)
               << " proxyBufs=" << config.proxySwapChainBufferCount
               << " xell=" << (config.xellEnable ? 1 : 0)
               << " xellBoost=" << (config.xellBoost ? 1 : 0)
               << " xellFpsLimit=" << config.xellFpsLimit
               << " xessFG=" << (config.xessFgEnabled ? 1 : 0)
               << " fgMult=" << config.xessFgMultiplier
               << " fgTargetFps=" << config.xessFgTargetOutputFps
               << " fgUiMode=" << aco::XeSSFGUiModeName(config.xessFgUiMode)
               << " fgHudless=" << (config.xessFgPassHudlessColor ? 1 : 0)
               << " fgAutoGammaBypass=" << (config.xessFgAutoGammaBypassHudless ? 1 : 0)
               << " fgUiComp=" << (config.xessFgUiComposition ? 1 : 0)
               << " fgRv=" << aco::XeSSFGResourceValidityName(config.xessFgResourceValidity)
               << " fgSceneThresh=" << config.xessFgSceneChangeThreshold
               << " fgDebug=" << aco::XeSSFGDebugFeatureName(config.xessFgDebugFeature)
               << " fgMenuDrawThresh=" << config.xessFgAutoPauseMenuDrawThreshold
               << " dxbcRefl=" << (config.enableDxbcReflection ? 1 : 0)
               << " dumpUiComp=" << (config.dumpUiCompShaders ? 1 : 0)
               << " alphaProbe=" << (config.enableMotionAlphaProbe ? 1 : 0)
               << " reserveVramMB=" << config.proxyReserveVramMb
               << " minWsMB=" << config.cpuMinWorkingSetMb
               << " osd=" << (config.overlayShowOsd ? 1 : 0)
               << " osdScale=" << config.overlayScale
               << " maxFrameLatency=" << config.tweakMaxFrameLatency
               << " forceFlip=" << (config.tweakForceFlipModel ? 1 : 0)
               << " dilation=" << aco::MotionDilationName(config.motionDilationMode)
               << " depthConvention=" << aco::DepthConventionName(config.depthConvention)
               << " mvVizScale=" << config.debugMvScalePixels
               << " probeFrames=" << config.logTaaProbeFrames
               << " jitterFrames=" << config.logJitterFrames;
        aco::LogInfo(banner.str());
    }

    if (config.enable && config.xessSrGamePixelDensity > 0.0f)
    {
        if (!g_earlyIniPatchExecuted)
        {
            g_earlyIniPatch = aco::ApplyGamePixelDensityPatch(config.xessSrGamePixelDensity);
            g_earlyIniPatchExecuted = true;
        }
        aco::LogGamePixelDensityPatchResult(g_earlyIniPatch, config.xessSrGamePixelDensity);
    }

    aco::InstallRuntimeHooks(g_selfInstance, config);
    return 0;
}

void EnsureBootstrapLaunched()
{
    bool alreadyStarted = false;
    if (!g_bootstrapLaunched.compare_exchange_strong(alreadyStarted, true))
        return;

    HANDLE readyEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (readyEv)
        g_initReadyEvent.store(readyEv, std::memory_order_release);

    HANDLE worker = CreateThread(nullptr, 0, BootstrapModWorker, nullptr, 0, nullptr);
    if (worker)
    {
        CloseHandle(worker);
        return;
    }
    if (readyEv)
        SetEvent(readyEv);
}
} // namespace

extern "C" HRESULT WINAPI DirectInput8Create(
    HINSTANCE hinst, DWORD dwVersion, REFIID riidltf, LPVOID* ppvOut, LPUNKNOWN punkOuter)
{
    EnsureBootstrapLaunched();
    if (HANDLE readyEv = g_initReadyEvent.load(std::memory_order_acquire))
        WaitForSingleObject(readyEv, kInitWaitTimeoutMs);

    using Proc = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
    if (const auto target = g_systemDInput8.Lookup<Proc>("DirectInput8Create"))
        return target(hinst, dwVersion, riidltf, ppvOut, punkOuter);
    return E_NOINTERFACE;
}

extern "C" HRESULT WINAPI DllCanUnloadNow()
{
    using Proc = HRESULT(WINAPI*)();
    const auto target = g_systemDInput8.Lookup<Proc>("DllCanUnloadNow");
    return target ? target() : S_FALSE;
}

extern "C" HRESULT WINAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv)
{
    using Proc = HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*);
    const auto target = g_systemDInput8.Lookup<Proc>("DllGetClassObject");
    return target ? target(rclsid, riid, ppv) : CLASS_E_CLASSNOTAVAILABLE;
}

extern "C" HRESULT WINAPI DllRegisterServer()
{
    using Proc = HRESULT(WINAPI*)();
    const auto target = g_systemDInput8.Lookup<Proc>("DllRegisterServer");
    return target ? target() : E_NOTIMPL;
}

extern "C" HRESULT WINAPI DllUnregisterServer()
{
    using Proc = HRESULT(WINAPI*)();
    const auto target = g_systemDInput8.Lookup<Proc>("DllUnregisterServer");
    return target ? target() : E_NOTIMPL;
}

extern "C" LPCDIDATAFORMAT WINAPI GetdfDIJoystick()
{
    using Proc = LPCDIDATAFORMAT(WINAPI*)();
    const auto target = g_systemDInput8.Lookup<Proc>("GetdfDIJoystick");
    return target ? target() : nullptr;
}

BOOL WINAPI DllMain(HINSTANCE moduleHandle, DWORD callReason, LPVOID)
{
    switch (callReason)
    {
    case DLL_PROCESS_ATTACH:
    {
        g_selfInstance = moduleHandle;
        // Keep thread attach/detach notifications active so MSVC thread_local destructors
        // (CB caches, MMCSS/render-thread state) run cleanly when game worker threads exit.
        const std::wstring iniPath = aco::SiblingPath(moduleHandle, kModIniFileName);
        bool modEnabled = true;
        float targetDensity = 0.771f;
        aco::ReadModIniEarlyPixelDensitySafe(iniPath, modEnabled, targetDensity);
        if (modEnabled && targetDensity > 0.0f)
        {
            g_earlyIniPatch = aco::ApplyGamePixelDensityPatch(targetDensity);
            g_earlyIniPatchExecuted = true;
        }
        EnsureBootstrapLaunched();
        break;
    }
    case DLL_PROCESS_DETACH:
        aco::ShutdownRuntimeHooks(true);
        g_systemDInput8.ClearOnProcessDetach();
        break;
    default:
        break;
    }
    return TRUE;
}
