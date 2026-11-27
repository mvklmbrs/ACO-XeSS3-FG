#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <thread>
#include <vector>

#include "camera_math.h"
#include "config.h"
#include "cpu_tweaks.h"
#include "dummy_taa_ps_cso.h"
#include "dummy_uicomp_ps_cso.h"
#include "frame_types.h"
#include "gamma_match_pass.h"
#include "logger.h"
#include "osd_overlay.h"
#include "taa_hooks.h"

using Microsoft::WRL::ComPtr;

namespace
{
std::array<uint8_t, 4> EncodePackedMotion(float uvDeltaX, float uvDeltaY, uint8_t alpha)
{
    auto encodeAxis = [](float uvDelta) -> uint16_t {
        const float mag = std::min(std::abs(uvDelta) / 0.2f, 1.0f);
        const float encAbs = std::pow(mag, 0.25f);
        const float enc = std::clamp((uvDelta < 0.0f ? -1.0f : 1.0f) * encAbs, -1.0f, 1.0f);
        const int q = static_cast<int>(std::lround((enc + 1.0f) * 4095.0f * 0.5f));
        return static_cast<uint16_t>(std::clamp(q, 0, 4095));
    };
    const uint16_t px = encodeAxis(uvDeltaX);
    const uint16_t py = encodeAxis(uvDeltaY);
    const uint8_t r = static_cast<uint8_t>(px >> 4);
    const uint8_t g = static_cast<uint8_t>(((px & 0x0Fu) << 4) | ((py >> 8) & 0x0Fu));
    const uint8_t b = static_cast<uint8_t>(py & 0xFFu);
    return {r, g, b, alpha};
}

ComPtr<IDXGIAdapter1> SelectPreferredAdapter()
{
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        return nullptr;

    ComPtr<IDXGIAdapter1> bestIntel;
    SIZE_T bestIntelVram = 0;
    ComPtr<IDXGIAdapter1> firstHardware;
    for (UINT i = 0;; ++i)
    {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND)
            break;
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
            continue;
        if (!firstHardware)
            firstHardware = adapter;
        if (desc.VendorId == 0x8086 && desc.DedicatedVideoMemory >= bestIntelVram)
        {
            bestIntelVram = desc.DedicatedVideoMemory;
            bestIntel = adapter;
        }
    }
    return bestIntel ? bestIntel : firstHardware;
}

bool CreateTex2D(
    ID3D11Device* device, UINT w, UINT h, DXGI_FORMAT fmt, UINT bindFlags,
    const void* initData, UINT rowPitch, ComPtr<ID3D11Texture2D>& out)
{
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = w;
    desc.Height = h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = fmt;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = bindFlags;
    D3D11_SUBRESOURCE_DATA init{initData, rowPitch, 0};
    return SUCCEEDED(device->CreateTexture2D(&desc, initData ? &init : nullptr, &out));
}

bool CreateDynamicCb(ID3D11Device* device, UINT byteWidth, ComPtr<ID3D11Buffer>& out)
{
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = byteWidth;
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    return SUCCEEDED(device->CreateBuffer(&desc, nullptr, &out));
}

bool CreateDefaultCb(ID3D11Device* device, UINT byteWidth, ComPtr<ID3D11Buffer>& out)
{
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = byteWidth;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    return SUCCEEDED(device->CreateBuffer(&desc, nullptr, &out));
}

void BuildTestConstants(
    UINT width, UINT height,
    std::vector<uint8_t>& cb2,
    std::vector<uint8_t>& cb4,
    std::vector<uint8_t>& cb6)
{
    cb2.assign(1232, 0);
    cb4.assign(256, 0);
    cb6.assign(128, 0);

    constexpr float zNear = 0.1f;
    constexpr float zFar = 1200.0f;
    constexpr float p22 = zFar / (zNear - zFar);
    constexpr float p23 = -1.0f;
    constexpr float p32 = (zNear * zFar) / (zNear - zFar);
    constexpr float fovScaleY = 1.7320508f;
    const float fovScaleX = fovScaleY / (static_cast<float>(width) / static_cast<float>(height));

    const float projDx[16] = {
        fovScaleX, 0.0f, 0.0f, 0.0f,
        0.0f, fovScaleY, 0.0f, 0.0f,
        0.0f, 0.0f, p22, p23,
        0.0f, 0.0f, p32, 0.0f,
    };
    float projCol[16]{};
    aco::TransposeMatrix4x4(projDx, projCol);
    float clipToView[16]{};
    aco::InvertMatrix4x4(projCol, clipToView);

    const float identity[16] = {
        1, 0, 0, 0,
        0, 1, 0, 0,
        0, 0, 1, 0,
        0, 0, 0, 1,
    };

    auto writeFloat = [](std::vector<uint8_t>& buf, size_t offset, float val) {
        std::memcpy(buf.data() + offset, &val, sizeof(val));
    };

    // cb2: viewToWorld at +80, zFrontBackValueY at +852, clipXYZToViewPos at +1088
    std::memcpy(cb2.data() + 80, identity, sizeof(identity));
    writeFloat(cb2, 852, 1.0f);
    std::memcpy(cb2.data() + 1088, clipToView, sizeof(clipToView));

    // cb4: worldViewProjPrevFrame at +192
    std::memcpy(cb4.data() + 192, projCol, sizeof(projCol));

    // cb6: full/low dims, jitter, maxViewDepthParams (+112), P32/P23/P22 (+116/+120/+124)
    writeFloat(cb6, 16, static_cast<float>(width));
    writeFloat(cb6, 20, static_cast<float>(height));
    writeFloat(cb6, 32, static_cast<float>(width));
    writeFloat(cb6, 36, static_cast<float>(height));
    writeFloat(cb6, 48, 0.25f);
    writeFloat(cb6, 52, -0.375f);
    writeFloat(cb6, 112, 0.0f);
    writeFloat(cb6, 116, p32);
    writeFloat(cb6, 120, p23);
    writeFloat(cb6, 124, p22);
}

ComPtr<ID3D11VertexShader> CompileVertexShaderFromSource(
    ID3D11Device* device, const char* src, size_t len)
{
    HMODULE compiler = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!compiler)
        compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!compiler)
        return nullptr;

    using D3DCompileFn = HRESULT(WINAPI*)(
        LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
        LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    auto compileFn = reinterpret_cast<D3DCompileFn>(GetProcAddress(compiler, "D3DCompile"));
    if (!compileFn)
        return nullptr;

    ComPtr<ID3DBlob> vsBlob;
    if (FAILED(compileFn(src, len, nullptr, nullptr, nullptr,
            "main", "vs_5_0", 0, 0, &vsBlob, nullptr)) ||
        !vsBlob)
    {
        return nullptr;
    }

    ComPtr<ID3D11VertexShader> vs;
    if (FAILED(device->CreateVertexShader(
            vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs)))
    {
        return nullptr;
    }
    return vs;
}

ComPtr<ID3D11VertexShader> CompileFullscreenTriangleVs(ID3D11Device* device)
{
    constexpr char kVsSrc[] =
        "float4 main(uint id : SV_VertexID) : SV_Position {\n"
        "  float2 uv = float2((id << 1) & 2, id & 2);\n"
        "  return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
        "}\n";
    return CompileVertexShaderFromSource(device, kVsSrc, sizeof(kVsSrc) - 1);
}

bool RunPixelDensityIniPatchCheck()
{
    std::array<wchar_t, MAX_PATH> tempDir{};
    const DWORD n = GetTempPathW(static_cast<DWORD>(tempDir.size()), tempDir.data());
    if (!n || n >= tempDir.size())
    {
        std::cerr << "FAIL [PixelDensityIni] GetTempPathW\n";
        return false;
    }

    const DWORD pid = GetCurrentProcessId();
    const std::wstring gameIniPath =
        std::wstring(tempDir.data(), n) + L"aco_smoke_ACOdyssey_" + std::to_wstring(pid) + L".ini";
    const std::wstring modIniPath =
        std::wstring(tempDir.data(), n) + L"aco_smoke_Mod_" + std::to_wstring(pid) + L".ini";

    const std::string originalIni =
        "[Startup]\r\n"
        "StickyKeys=0\r\n"
        "[Graphics]\r\n"
        "FullscreenWidth=1920\r\n"
        "FullscreenHeight=1080\r\n"
        "PixelDensity=1.00000\r\n"
        "AntiAliasing=3\r\n";

    auto writeText = [](const std::wstring& path, const std::string& content) -> bool {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return false;
        DWORD written = 0;
        const BOOL ok = WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
        CloseHandle(h);
        return ok != FALSE && written == content.size();
    };
    auto readText = [](const std::wstring& path, std::string& out) -> bool {
        out.clear();
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return false;
        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0)
        {
            CloseHandle(h);
            return false;
        }
        out.resize(static_cast<size_t>(sz.QuadPart));
        DWORD readNow = 0;
        const BOOL ok = ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &readNow, nullptr);
        CloseHandle(h);
        return ok != FALSE && readNow == out.size();
    };

    if (!writeText(gameIniPath, originalIni))
    {
        std::cerr << "FAIL [PixelDensityIni] write temp game INI\n";
        return false;
    }

    const aco::GameIniPatchResult r1 = aco::PatchGameIniPixelDensityFile(gameIniPath, 0.771f);
    aco::LogGamePixelDensityPatchResult(r1, 0.771f);

    std::string afterFirst;
    const bool readOk = readText(gameIniPath, afterFirst);
    const std::string expectedIni =
        "[Startup]\r\n"
        "StickyKeys=0\r\n"
        "[Graphics]\r\n"
        "FullscreenWidth=1920\r\n"
        "FullscreenHeight=1080\r\n"
        "PixelDensity=0.77100\r\n"
        "AntiAliasing=3\r\n";

    // Second pass must detect alreadyMatched and NOT rewrite.
    const aco::GameIniPatchResult r2 = aco::PatchGameIniPixelDensityFile(gameIniPath, 0.771f);

    // Also test loader-lock-safe mod INI reader.
    const std::string modIni =
        "[General]\r\n"
        "Enable=1\r\n"
        "[XeSSSR]\r\n"
        "GamePixelDensity=0.771\r\n";
    bool earlyEnabled = false;
    float earlyDensity = 0.0f;
    const bool modWritten = writeText(modIniPath, modIni);
    const bool earlyReadOk = modWritten && aco::ReadModIniEarlyPixelDensitySafe(modIniPath, earlyEnabled, earlyDensity);

    DeleteFileW(gameIniPath.c_str());
    DeleteFileW(modIniPath.c_str());

    std::cout << "check[PixelDensityIni] r1(mod=" << (r1.modified ? 1 : 0)
              << ",old=" << r1.oldValue << ",new=" << r1.newValue << ")"
              << " r2(mod=" << (r2.modified ? 1 : 0) << ",same=" << (r2.alreadyMatched ? 1 : 0) << ")"
              << " exactBytes=" << ((readOk && afterFirst == expectedIni) ? 1 : 0)
              << " earlyRead(ok=" << (earlyReadOk ? 1 : 0) << ",en=" << (earlyEnabled ? 1 : 0)
              << ",dens=" << earlyDensity << ")\n";

    return r1.fileFound && r1.keyFound && r1.modified && !r1.alreadyMatched &&
        r1.oldValue == "1.00000" && r1.newValue == "0.77100" &&
        readOk && afterFirst == expectedIni &&
        r2.fileFound && r2.keyFound && !r2.modified && r2.alreadyMatched &&
        earlyReadOk && earlyEnabled && std::abs(earlyDensity - 0.771f) < 1e-4f;
}

bool RunCpuTweaksSmokeCheck(const aco::ModConfig& cfg)
{
    aco::CpuTweaks tweaks;
    tweaks.Initialize(cfg);
    tweaks.ApplyToRenderThread(true); // Simulate Present thread (P-core + ThreadPowerThrottling + MMCSS Games:HIGH)

    std::thread worker([&]() {
        tweaks.ApplyToRenderThread(false); // Simulate TAA ExecuteCommandList worker thread
    });
    worker.join();

    const aco::CpuTweaksStatus activeSt = tweaks.Status();
    tweaks.Shutdown(false);
    const aco::CpuTweaksStatus afterShutdown = tweaks.Status();

    std::cout << "check[CpuTweaks] hybrid=" << (activeSt.hybridCpu ? 1 : 0)
              << " pCores=" << activeSt.pCoreLogicalCount
              << " eCores=" << activeSt.eCoreLogicalCount
              << " totalLogical=" << activeSt.totalLogicalCount
              << " pinnedThreads=" << activeSt.renderThreadsPinned
              << " procPwrThrotOff=" << (activeSt.processPowerThrottlingDisabled ? 1 : 0)
              << " threadPwrThrotOff=" << activeSt.renderThreadsPowerThrottlingDisabled
              << " timerActive=" << (activeSt.timerResolutionActive ? 1 : 0)
              << " timerUs=" << activeSt.actualTimerResolutionUs
              << "(" << activeSt.timerBackend << ")"
              << " prioApplied=" << (activeSt.priorityApplied ? 1 : 0)
              << " mmcssActive=" << (activeSt.mmcssActive ? 1 : 0)
              << " wsState=" << activeSt.workingSetState
              << "(applied=" << (activeSt.workingSetApplied ? 1 : 0)
              << ",minMB=" << activeSt.appliedMinWorkingSetMb
              << ",ramMB=" << activeSt.totalPhysicalRamMb << ")"
              << " shutdownClean="
              << ((!afterShutdown.initialized && !afterShutdown.timerResolutionActive && !afterShutdown.mmcssActive) ? 1 : 0)
              << '\n';

    if (!activeSt.enabled || !activeSt.initialized || activeSt.totalLogicalCount == 0)
        return false;
    if (activeSt.hybridCpu && activeSt.renderThreadsPinned < 2)
        return false;
    if (afterShutdown.initialized || afterShutdown.timerResolutionActive || afterShutdown.mmcssActive)
        return false;
    return true;
}

bool RunLogLevelOffCheck()
{
    const std::wstring tempIni = aco::SiblingPath(nullptr, L"hook_resilience_loglevel_test.ini");
    const std::wstring offLogPath = aco::SiblingPath(nullptr, L"hook_resilience_must_not_exist.log");
    const std::wstring infoLogPath = aco::SiblingPath(nullptr, L"hook_resilience_info_probe.log");
    DeleteFileW(tempIni.c_str());
    DeleteFileW(offLogPath.c_str());
    DeleteFileW(infoLogPath.c_str());

    auto writeIniAndLoad = [&](const char* value, aco::LogLevel expected) -> bool {
        {
            std::ofstream out(tempIni, std::ios::binary | std::ios::trunc);
            if (!out.is_open())
                return false;
            out << "[General]\r\nEnable=1\r\nLogLevel=" << value << "\r\n";
        }
        const aco::ModConfig parsed = aco::LoadModConfig(tempIni);
        DeleteFileW(tempIni.c_str());
        return parsed.logLevel == expected;
    };

    if (!writeIniAndLoad("off", aco::LogLevel::Off) ||
        !writeIniAndLoad("none", aco::LogLevel::Off) ||
        !writeIniAndLoad("info", aco::LogLevel::Info) ||
        !writeIniAndLoad("warning", aco::LogLevel::Warn) ||
        !writeIniAndLoad("error", aco::LogLevel::Error) ||
        !writeIniAndLoad("debug", aco::LogLevel::Debug))
    {
        std::cerr << "FAIL [LogLevel] INI parsing mismatch\n";
        return false;
    }

    // 1. LogLevel=Off must NEVER create or open a log file on disk.
    aco::InitLogger(offLogPath, aco::LogLevel::Off);
    const bool anyEnabledWhenOff =
        aco::IsLogLevelEnabled(aco::LogLevel::Debug) ||
        aco::IsLogLevelEnabled(aco::LogLevel::Info) ||
        aco::IsLogLevelEnabled(aco::LogLevel::Warn) ||
        aco::IsLogLevelEnabled(aco::LogLevel::Error) ||
        aco::IsLogLevelEnabled(aco::LogLevel::Off);
    aco::LogError("SHOULD_NOT_CREATE_FILE_ERROR");
    aco::LogWarn("SHOULD_NOT_CREATE_FILE_WARN");
    aco::LogInfo("SHOULD_NOT_CREATE_FILE_INFO");
    aco::LogDebug("SHOULD_NOT_CREATE_FILE_DEBUG");
    aco::FlushLogger();
    aco::ShutdownLogger();

    const DWORD offAttrs = GetFileAttributesW(offLogPath.c_str());
    if (anyEnabledWhenOff || offAttrs != INVALID_FILE_ATTRIBUTES)
    {
        DeleteFileW(offLogPath.c_str());
        std::cerr << "FAIL [LogLevel=Off] created file or reported enabled (anyEnabled="
                  << anyEnabledWhenOff << " attrs=" << offAttrs << ")\n";
        return false;
    }

    // 2. Explicit LogLevel=Info must create and write the log file normally.
    aco::InitLogger(infoLogPath, aco::LogLevel::Info);
    const bool infoOk =
        aco::IsLogLevelEnabled(aco::LogLevel::Info) &&
        aco::IsLogLevelEnabled(aco::LogLevel::Warn) &&
        aco::IsLogLevelEnabled(aco::LogLevel::Error) &&
        !aco::IsLogLevelEnabled(aco::LogLevel::Debug);
    aco::LogInfo("LOG_LEVEL_INFO_SMOKE_PROBE");
    aco::FlushLogger();
    aco::ShutdownLogger();

    bool foundProbe = false;
    {
        std::ifstream in(infoLogPath, std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        foundProbe = (content.find("LOG_LEVEL_INFO_SMOKE_PROBE") != std::string::npos);
    }
    DeleteFileW(infoLogPath.c_str());

    std::cout << "check[LogLevelOff] noFileWhenOff=1 infoWriteOk=" << (infoOk && foundProbe ? 1 : 0) << '\n';
    return infoOk && foundProbe;
}
} // namespace

int main()
{
    if (!RunLogLevelOffCheck())
    {
        std::cerr << "FAIL RunLogLevelOffCheck\n";
        return 1;
    }

    const std::wstring logPath = aco::SiblingPath(nullptr, L"hook_resilience_smoke.log");
    aco::InitLogger(logPath, aco::LogLevel::Debug);

    // 0. Verify updated Stage 4 quality, production logging, XeSS-FG & CpuTweaks defaults on ModConfig.
    aco::ModConfig cfg{};
    const float expectedAutoMip771 = aco::ResolveAutoMipBias(0.771f);
    if (cfg.logLevel != aco::LogLevel::Off ||
        cfg.enableDxbcReflection ||
        cfg.dumpUiCompShaders ||
        cfg.enableMotionAlphaProbe ||
        std::strcmp(aco::XeSSFGUiModeName(aco::XeSSFGUiMode::BackBufferHudlessUiTexture),
                    "backbuffer_hudless_uitexture") != 0 ||
        cfg.xessSrSdkLogLevel != aco::XeSSSdkLogLevel::Warning ||
        !cfg.xessSrUseResponsiveMask ||
        std::abs(cfg.xessSrMaxResponsiveMaskValue - 0.8f) > 1e-4f ||
        !cfg.xessSrPreservePostTaaOverlays ||
        !cfg.xessSrMipBiasAuto ||
        std::abs(cfg.xessSrMipBias - expectedAutoMip771) > 1e-4f ||
        std::abs(aco::ResolveAutoMipBias(1.0f)) > 1e-6f ||
        std::abs(aco::ResolveAutoMipBias(0.0f)) > 1e-6f ||
        std::abs(cfg.xessSrGamePixelDensity - 0.771f) > 1e-4f ||
        !cfg.xessFgEnabled ||
        cfg.xessFgMultiplier != 2u ||
        cfg.xessFgTargetOutputFps != 0u ||
        cfg.xessFgUiMode != aco::XeSSFGUiMode::Auto ||
        !cfg.xessFgPassHudlessColor ||
        cfg.xessFgAutoGammaBypassHudless ||
        cfg.xessFgUiComposition != true ||
        cfg.xessFgResourceValidity != aco::XeSSFGResourceValidity::UntilNextPresent ||
        std::abs(cfg.xessFgSceneChangeThreshold - 0.7f) > 1e-4f ||
        cfg.xessFgDebugFeature != aco::XeSSFGDebugFeature::None ||
        cfg.xessFgAutoPauseMenuDrawThreshold != 230u ||
        cfg.hotkeyCycleDebugView != 0u ||
        cfg.proxyReserveVramMb != 6144u ||
        !cfg.cpuTweaksEnable ||
        cfg.cpuAffinityMode != aco::CpuAffinityMode::RenderPCores ||
        !cfg.cpuDisablePowerThrottling ||
        cfg.cpuTimerResolutionUs != 500u ||
        cfg.cpuProcessPriority != aco::ProcessPriorityMode::AboveNormal ||
        !cfg.cpuEnableMmcss ||
        cfg.cpuMinWorkingSetMb != 8192u)
    {
        std::cerr << "FAIL ModConfig defaults mismatch\n";
        return 1;
    }

    // Also verify LoadModConfig() fallback defaults match ModConfig struct defaults.
    const aco::ModConfig loadedDefaults =
        aco::LoadModConfig(L"C:\\__aco_nonexistent_defaults_probe__.ini");
    if (loadedDefaults.logLevel != aco::LogLevel::Off ||
        loadedDefaults.hotkeyCycleDebugView != 0u ||
        loadedDefaults.xessFgAutoPauseMenuDrawThreshold != 230u ||
        loadedDefaults.xessFgMultiplier != 2u ||
        loadedDefaults.xessFgTargetOutputFps != 0u ||
        loadedDefaults.xessFgUiComposition != true ||
        !loadedDefaults.xessSrPreservePostTaaOverlays ||
        !loadedDefaults.xessFgPassHudlessColor ||
        loadedDefaults.xessFgAutoGammaBypassHudless)
    {
        std::cerr << "FAIL LoadModConfig fallback defaults mismatch\n";
        return 1;
    }

    // 0b. Test PixelDensity INI parser/patcher on temporary copy of ACOdyssey.ini.
    if (!RunPixelDensityIniPatchCheck())
    {
        std::cerr << "FAIL RunPixelDensityIniPatchCheck\n";
        return 1;
    }

    // 0c. Test CpuTweaks init / Present+worker thread attach / clean shutdown on real host CPU.
    if (!RunCpuTweaksSmokeCheck(cfg))
    {
        std::cerr << "FAIL RunCpuTweaksSmokeCheck\n";
        return 1;
    }

    cfg.enable = true;
    cfg.logLevel = aco::LogLevel::Debug;
    cfg.logTaaProbeFrames = 2;
    cfg.logJitterFrames = 2;
    cfg.enableDxbcReflection = true;
    cfg.enableMotionAlphaProbe = true;
    cfg.motionDilationMode = aco::MotionDilationMode::RawCenter;
    cfg.depthConvention = aco::DepthConventionMode::Auto;
    cfg.xessSrUseResponsiveMask = true;
    cfg.xessSrMipBias = -0.38f;

    if (!aco::InstallRuntimeHooks(nullptr, cfg))
    {
        std::cerr << "FAIL InstallRuntimeHooks\n";
        return 1;
    }

    ComPtr<IDXGIAdapter1> adapter = SelectPreferredAdapter();
    D3D_DRIVER_TYPE driverType = adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL selectedLevel{};
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> immCtx;
    HRESULT hr = D3D11CreateDevice(
        adapter.Get(), driverType, nullptr, 0, levels, static_cast<UINT>(std::size(levels)),
        D3D11_SDK_VERSION, &device, &selectedLevel, &immCtx);
    if (hr == E_INVALIDARG)
    {
        hr = D3D11CreateDevice(
            adapter.Get(), driverType, nullptr, 0, levels + 1, 1,
            D3D11_SDK_VERSION, &device, &selectedLevel, &immCtx);
    }
    if (FAILED(hr) || !device || !immCtx)
    {
        std::cerr << "FAIL primary D3D11CreateDevice hr=" << aco::FormatHResult(hr) << '\n';
        return 2;
    }

    ComPtr<ID3D11DeviceContext> defCtx1;
    ComPtr<ID3D11DeviceContext> defCtx2;
    if (FAILED(device->CreateDeferredContext(0, &defCtx1)) ||
        FAILED(device->CreateDeferredContext(0, &defCtx2)))
    {
        std::cerr << "FAIL CreateDeferredContext\n";
        return 3;
    }

    ComPtr<ID3D11PixelShader> taaPs;
    hr = device->CreatePixelShader(g_DummyTaaPS, sizeof(g_DummyTaaPS), nullptr, &taaPs);
    if (FAILED(hr) || !taaPs)
    {
        std::cerr << "FAIL CreatePixelShader(dummy_taa_ps) hr=" << aco::FormatHResult(hr) << '\n';
        return 4;
    }

    // Verify CreateSamplerState MipBias=-0.32 applies ONLY to 3D mipmapped trilinear/anisotropic
    // samplers and NEVER touches shadow comparison or UI/single-mip samplers.
    {
        auto makeSamplerDesc = [](D3D11_FILTER filter, float maxLod, D3D11_COMPARISON_FUNC cmp) {
            D3D11_SAMPLER_DESC d{};
            d.Filter = filter;
            d.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
            d.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
            d.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
            d.MipLODBias = 0.0f;
            d.MaxAnisotropy = 8;
            d.ComparisonFunc = cmp;
            d.MinLOD = 0.0f;
            d.MaxLOD = maxLod;
            return d;
        };

        const D3D11_SAMPLER_DESC d3dAniso =
            makeSamplerDesc(D3D11_FILTER_ANISOTROPIC, D3D11_FLOAT32_MAX, D3D11_COMPARISON_NEVER);
        const D3D11_SAMPLER_DESC dShadow =
            makeSamplerDesc(D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT, D3D11_FLOAT32_MAX, D3D11_COMPARISON_LESS_EQUAL);
        const D3D11_SAMPLER_DESC dUiSingleMip =
            makeSamplerDesc(D3D11_FILTER_MIN_MAG_MIP_LINEAR, 0.0f, D3D11_COMPARISON_NEVER);
        const D3D11_SAMPLER_DESC dUiBilinear =
            makeSamplerDesc(D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT, D3D11_FLOAT32_MAX, D3D11_COMPARISON_NEVER);

        ComPtr<ID3D11SamplerState> s3d, sShadow, sUi0, sUiBilin;
        if (FAILED(device->CreateSamplerState(&d3dAniso, &s3d)) ||
            FAILED(device->CreateSamplerState(&dShadow, &sShadow)) ||
            FAILED(device->CreateSamplerState(&dUiSingleMip, &sUi0)) ||
            FAILED(device->CreateSamplerState(&dUiBilinear, &sUiBilin)))
        {
            std::cerr << "FAIL CreateSamplerState MipBias check\n";
            return 4;
        }
        D3D11_SAMPLER_DESC out3d{}, outShadow{}, outUi0{}, outUiBilin{};
        s3d->GetDesc(&out3d);
        sShadow->GetDesc(&outShadow);
        sUi0->GetDesc(&outUi0);
        sUiBilin->GetDesc(&outUiBilin);
        std::cout << "check[MipBias] aniso3d=" << out3d.MipLODBias
                  << " shadowCmp=" << outShadow.MipLODBias
                  << " uiSingleMip=" << outUi0.MipLODBias
                  << " uiBilinear=" << outUiBilin.MipLODBias << '\n';
        if (std::abs(out3d.MipLODBias - (-0.38f)) > 1e-4f ||
            std::abs(outShadow.MipLODBias) > 1e-4f ||
            std::abs(outUi0.MipLODBias) > 1e-4f ||
            std::abs(outUiBilin.MipLODBias) > 1e-4f)
        {
            std::cerr << "FAIL MipBias sampler filtering violation!\n";
            return 4;
        }
    }

    // Simulate background thread (like tid=12456 in ACOdysseyXeSS3_2.log) spawning both
    // a WARP device and a secondary hardware device while resetting state.
    std::thread rogueThread([&]() {
        ComPtr<ID3D11Device> warpDev;
        ComPtr<ID3D11DeviceContext> warpCtx;
        if (SUCCEEDED(D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels + 1, 1,
                D3D11_SDK_VERSION, &warpDev, nullptr, &warpCtx)) &&
            warpCtx)
        {
            warpCtx->ClearState();
        }

        ComPtr<ID3D11Device> secDev;
        ComPtr<ID3D11DeviceContext> secCtx;
        if (SUCCEEDED(D3D11CreateDevice(
                adapter.Get(), driverType, nullptr, 0, levels + 1, 1,
                D3D11_SDK_VERSION, &secDev, nullptr, &secCtx)) &&
            secCtx)
        {
            secCtx->ClearState();
        }
    });
    rogueThread.join();

    // Verify hooks survive ClearState() on both primary immediate and deferred contexts!
    immCtx->ClearState();
    defCtx1->ClearState();
    defCtx2->ClearState();

    constexpr UINT width = 640;
    constexpr UINT height = 360;
    std::vector<uint8_t> colorBytes(static_cast<size_t>(width) * height * 4, 96);
    std::vector<uint8_t> motionBytes(static_cast<size_t>(width) * height * 4);
    std::vector<float> depthValues(static_cast<size_t>(width) * height, 15.0f);
    std::vector<uint8_t> respValues(static_cast<size_t>(width) * height, 0);
    const auto packed = EncodePackedMotion(-6.0f / width, +4.0f / height, 255);
    for (UINT i = 0; i < width * height; ++i)
        std::memcpy(&motionBytes[i * 4], packed.data(), 4);

    ComPtr<ID3D11Texture2D> colorTex, motionTex, depthTex, respTex, accumTex, outTex;
    if (!CreateTex2D(device.Get(), width, height, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D11_BIND_SHADER_RESOURCE, colorBytes.data(), width * 4, colorTex) ||
        !CreateTex2D(device.Get(), width, height, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D11_BIND_SHADER_RESOURCE, motionBytes.data(), width * 4, motionTex) ||
        !CreateTex2D(device.Get(), width, height, DXGI_FORMAT_R32_FLOAT,
            D3D11_BIND_SHADER_RESOURCE, depthValues.data(), width * sizeof(float), depthTex) ||
        !CreateTex2D(device.Get(), width, height, DXGI_FORMAT_R8_UNORM,
            D3D11_BIND_SHADER_RESOURCE, respValues.data(), width, respTex) ||
        !CreateTex2D(device.Get(), width, height, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D11_BIND_SHADER_RESOURCE, colorBytes.data(), width * 4, accumTex) ||
        !CreateTex2D(device.Get(), width, height, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, nullptr, 0, outTex))
    {
        std::cerr << "FAIL CreateTex2D\n";
        return 5;
    }

    ComPtr<ID3D11ShaderResourceView> srvs[5];
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(device->CreateShaderResourceView(colorTex.Get(), nullptr, &srvs[0])) ||
        FAILED(device->CreateShaderResourceView(motionTex.Get(), nullptr, &srvs[1])) ||
        FAILED(device->CreateShaderResourceView(depthTex.Get(), nullptr, &srvs[2])) ||
        FAILED(device->CreateShaderResourceView(respTex.Get(), nullptr, &srvs[3])) ||
        FAILED(device->CreateShaderResourceView(accumTex.Get(), nullptr, &srvs[4])) ||
        FAILED(device->CreateRenderTargetView(outTex.Get(), nullptr, &rtv)))
    {
        std::cerr << "FAIL CreateView\n";
        return 6;
    }

    ComPtr<ID3D11Buffer> cb2, cb4, cb6;
    if (!CreateDynamicCb(device.Get(), 1232, cb2) ||
        !CreateDefaultCb(device.Get(), 256, cb4) ||
        !CreateDynamicCb(device.Get(), 128, cb6))
    {
        std::cerr << "FAIL CreateCB\n";
        return 7;
    }

    std::vector<uint8_t> cb2Bytes, cb4Bytes, cb6Bytes;
    BuildTestConstants(width, height, cb2Bytes, cb4Bytes, cb6Bytes);

    auto uploadCbMap = [](ID3D11DeviceContext* ctx, ID3D11Buffer* buf, const std::vector<uint8_t>& data) -> bool {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx->Map(buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData)
            return false;
        std::memcpy(mapped.pData, data.data(), data.size());
        ctx->Unmap(buf, 0);
        return true;
    };

    if (!uploadCbMap(defCtx1.Get(), cb2.Get(), cb2Bytes) ||
        !uploadCbMap(defCtx1.Get(), cb6.Get(), cb6Bytes))
    {
        std::cerr << "FAIL Map/Unmap cb2/cb6\n";
        return 8;
    }
    immCtx->UpdateSubresource(cb4.Get(), 0, nullptr, cb4Bytes.data(), 0, 0);

    ComPtr<ID3D11VertexShader> vs = CompileFullscreenTriangleVs(device.Get());
    aco::SetDebugViewModeForTest(aco::DebugViewMode::MotionVectors);

    // Create indirect draw args buffer ({vertexCount=3, instanceCount=1, startVertex=0, startInstance=0})
    // matching AC Odyssey's real TAA DrawInstancedIndirect path.
    const uint32_t indirectArgsData[4] = {3, 1, 0, 0};
    D3D11_BUFFER_DESC indirectDesc{};
    indirectDesc.ByteWidth = sizeof(indirectArgsData);
    indirectDesc.Usage = D3D11_USAGE_DEFAULT;
    indirectDesc.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
    D3D11_SUBRESOURCE_DATA indirectInit{indirectArgsData, 0, 0};
    ComPtr<ID3D11Buffer> indirectArgsBuf;
    if (FAILED(device->CreateBuffer(&indirectDesc, &indirectInit, &indirectArgsBuf)))
    {
        std::cerr << "FAIL CreateBuffer(indirectArgs)\n";
        return 8;
    }

    // Stress-test 2000 rapid Map(WRITE_DISCARD)/Unmap cycles on a 512-byte dynamic CB (like InstanceParams)
    // to verify shadow-buffer redirect has negligible CPU cost and never leaks slots.
    ComPtr<ID3D11Buffer> stressCb512;
    if (!CreateDynamicCb(device.Get(), 512, stressCb512))
        return 8;
    std::vector<uint8_t> stressData(512, 0x3C);
    LARGE_INTEGER qpcFreq{}, qpcT0{}, qpcT1{};
    QueryPerformanceFrequency(&qpcFreq);
    QueryPerformanceCounter(&qpcT0);
    for (int iter = 0; iter < 2000; ++iter)
    {
        if (!uploadCbMap(defCtx1.Get(), stressCb512.Get(), stressData))
            return 8;
    }
    QueryPerformanceCounter(&qpcT1);
    const double stressMs = static_cast<double>(qpcT1.QuadPart - qpcT0.QuadPart) * 1000.0 /
        static_cast<double>(qpcFreq.QuadPart);

    auto bindAndDrawTaa = [&](ID3D11DeviceContext* ctx) {
        D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
        ctx->RSSetViewports(1, &vp);
        ID3D11RenderTargetView* rtvs[] = {rtv.Get()};
        ctx->OMSetRenderTargets(1, rtvs, nullptr);
        if (vs)
            ctx->VSSetShader(vs.Get(), nullptr, 0);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->PSSetShader(taaPs.Get(), nullptr, 0);
        ID3D11ShaderResourceView* psSrvs[] = {
            srvs[0].Get(), srvs[1].Get(), srvs[2].Get(), srvs[3].Get(), srvs[4].Get()};
        ctx->PSSetShaderResources(85, 5, psSrvs);
        ID3D11Buffer* psCbs[] = {cb2.Get(), nullptr, cb4.Get(), nullptr, cb6.Get()};
        ctx->PSSetConstantBuffers(2, 5, psCbs);
        ctx->DrawInstancedIndirect(indirectArgsBuf.Get(), 0);
    };

    // Test A: Deferred command list path -> FinishCommandList -> ExecuteCommandList.
    bindAndDrawTaa(defCtx1.Get());
    ComPtr<ID3D11CommandList> cmdList;
    if (FAILED(defCtx1->FinishCommandList(FALSE, &cmdList)) || !cmdList)
    {
        std::cerr << "FAIL FinishCommandList\n";
        return 9;
    }
    immCtx->ExecuteCommandList(cmdList.Get(), FALSE);

    // ClearState on immediate context + Test B: Immediate TAA path directly.
    immCtx->ClearState();
    if (!uploadCbMap(immCtx.Get(), cb2.Get(), cb2Bytes) ||
        !uploadCbMap(immCtx.Get(), cb6.Get(), cb6Bytes))
    {
        return 10;
    }
    bindAndDrawTaa(immCtx.Get());

    // Readback RTV[0] and verify F7 MotionVectors visualization actually wrote non-zero pixels.
    D3D11_TEXTURE2D_DESC stagingDesc{};
    outTex->GetDesc(&stagingDesc);
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&stagingDesc, nullptr, &staging)))
        return 11;
    immCtx->CopyResource(staging.Get(), outTex.Get());
    D3D11_MAPPED_SUBRESOURCE mappedOut{};
    if (FAILED(immCtx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mappedOut)) || !mappedOut.pData)
        return 12;
    const auto* centerPixel = static_cast<const uint8_t*>(mappedOut.pData) +
        (height / 2) * mappedOut.RowPitch + (width / 2) * 4;
    const uint8_t r = centerPixel[0];
    const uint8_t g = centerPixel[1];
    const uint8_t b = centerPixel[2];
    immCtx->Unmap(staging.Get(), 0);

    // Test C: Bypass mode (F6=Off, F7=Off, after probe/jitter frames) with 3 TAA tile draws in one
    // deferred command list -> must count as EXACTLY +1 executed frame (not 3x via ExecuteCommandList replay!).
    aco::SetDebugViewModeForTest(aco::DebugViewMode::Off);
    aco::SetXeSSSREnabledForTest(false);
    const uint64_t execBeforeOffTest = aco::GetHookRuntimeStats().taaExecutedCount;
    {
        if (!uploadCbMap(defCtx1.Get(), cb2.Get(), cb2Bytes) ||
            !uploadCbMap(defCtx1.Get(), cb6.Get(), cb6Bytes))
        {
            return 10;
        }
        bindAndDrawTaa(defCtx1.Get());
        defCtx1->DrawInstancedIndirect(indirectArgsBuf.Get(), 0);
        defCtx1->DrawInstancedIndirect(indirectArgsBuf.Get(), 0);
        ComPtr<ID3D11CommandList> offCmdList;
        if (FAILED(defCtx1->FinishCommandList(FALSE, &offCmdList)) || !offCmdList)
            return 10;
        immCtx->ExecuteCommandList(offCmdList.Get(), FALSE);
    }
    const uint64_t execAfterOffTest = aco::GetHookRuntimeStats().taaExecutedCount;
    const uint64_t offDelta = execAfterOffTest - execBeforeOffTest;

    // Test D: True Upscale 80% (1536x864 -> 1920x1080, UltraQualityPlus) + UICompositing PS detection
    // and t86 swap in Draw(4, 0) on Intel Arc A730M, verifying both scene upscale and UI compositing on BackBuffer,
    // followed by F7 debug-mode safety check (t86 swap must disable cleanly when F7 != Off).
    uint64_t uiCompSwapsAfterTrueUpscale = 0;
    uint64_t uiCompSwapsAfterF6Off = 0;
    uint64_t uiCompSwapsAfterF6On = 0;
    uint64_t uiCompSwapsAfterF7 = 0;
    std::array<uint8_t, 3> bbSceneCenterRGB{};
    std::array<uint8_t, 3> bbHudCornerRGB{};
    std::array<uint8_t, 3> bbF6OffCenterRGB{};
    std::array<uint8_t, 3> bbF6OnAgainCenterRGB{};
    {
        ComPtr<ID3D11PixelShader> uiCompPs;
        if (FAILED(device->CreatePixelShader(g_DummyUiCompPS, sizeof(g_DummyUiCompPS), nullptr, &uiCompPs)) || !uiCompPs)
        {
            std::cerr << "FAIL [TestD] CreatePixelShader(dummy_uicomp_ps)\n";
            return 14;
        }

        // Fullscreen 4-vertex TriangleStrip VS matching AC Odyssey's UICompositing Draw(4, 0)
        static constexpr const char kQuadVsSrc[] =
            "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
            "VSOut main(uint id : SV_VertexID) {\n"
            "  float2 uv = float2((id & 1u) ? 1.0f : 0.0f, (id & 2u) ? 1.0f : 0.0f);\n"
            "  VSOut o;\n"
            "  o.uv = uv;\n"
            "  o.pos = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);\n"
            "  return o;\n"
            "}\n";
        ComPtr<ID3D11VertexShader> quadVs =
            CompileVertexShaderFromSource(device.Get(), kQuadVsSrc, sizeof(kQuadVsSrc) - 1);
        if (!quadVs)
        {
            std::cerr << "FAIL [TestD] Compile quad VS\n";
            return 14;
        }

        constexpr UINT kInW = 1536, kInH = 864;
        constexpr UINT kOutW = 1920, kOutH = 1080;

        // Scene input (1536x864): distinct bright cyan-green (40, 210, 190) so we can distinguish it cleanly
        // from sentinel solid red (255, 0, 0) left inside taaOut!
        std::vector<uint8_t> sceneColor(static_cast<size_t>(kInW) * kInH * 4);
        std::vector<uint8_t> sceneMotion(static_cast<size_t>(kInW) * kInH * 4);
        std::vector<float> sceneDepth(static_cast<size_t>(kInW) * kInH, 10.0f);
        std::vector<uint8_t> sceneResp(static_cast<size_t>(kInW) * kInH, 32);
        std::vector<uint8_t> sentinelRed(static_cast<size_t>(kInW) * kInH * 4);
        const auto zeroMv = EncodePackedMotion(0.0f, 0.0f, 0);
        for (size_t i = 0; i < static_cast<size_t>(kInW) * kInH; ++i)
        {
            sceneColor[i * 4 + 0] = 40;
            sceneColor[i * 4 + 1] = 210;
            sceneColor[i * 4 + 2] = 190;
            sceneColor[i * 4 + 3] = 255;
            std::memcpy(&sceneMotion[i * 4], zeroMv.data(), 4);
            sentinelRed[i * 4 + 0] = 255;
            sentinelRed[i * 4 + 1] = 0;
            sentinelRed[i * 4 + 2] = 0;
            sentinelRed[i * 4 + 3] = 255;
        }

        // UI texture (1920x1080): transparent everywhere except white HUD badge in top-right [1800..1900, 20..120].
        std::vector<uint8_t> uiBytes(static_cast<size_t>(kOutW) * kOutH * 4, 0);
        for (UINT y = 20; y < 120; ++y)
        {
            for (UINT x = 1800; x < 1900; ++x)
            {
                const size_t idx = (static_cast<size_t>(y) * kOutW + x) * 4;
                uiBytes[idx + 0] = 255;
                uiBytes[idx + 1] = 255;
                uiBytes[idx + 2] = 255;
                uiBytes[idx + 3] = 255;
            }
        }

        ComPtr<ID3D11Texture2D> inColorTex, inMotionTex, inDepthTex, inRespTex, taaOutTex, uiTex, fakeBbTex;
        if (!CreateTex2D(device.Get(), kInW, kInH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE,
                sceneColor.data(), kInW * 4, inColorTex) ||
            !CreateTex2D(device.Get(), kInW, kInH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE,
                sceneMotion.data(), kInW * 4, inMotionTex) ||
            !CreateTex2D(device.Get(), kInW, kInH, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE,
                sceneDepth.data(), kInW * sizeof(float), inDepthTex) ||
            !CreateTex2D(device.Get(), kInW, kInH, DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE,
                sceneResp.data(), kInW, inRespTex) ||
            !CreateTex2D(device.Get(), kInW, kInH, DXGI_FORMAT_R8G8B8A8_UNORM,
                D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                sentinelRed.data(), kInW * 4, taaOutTex) ||
            !CreateTex2D(device.Get(), kOutW, kOutH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE,
                uiBytes.data(), kOutW * 4, uiTex) ||
            !CreateTex2D(device.Get(), kOutW, kOutH, DXGI_FORMAT_R8G8B8A8_UNORM,
                D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                nullptr, 0, fakeBbTex))
        {
            std::cerr << "FAIL [TestD] CreateTex2D\n";
            return 14;
        }

        ComPtr<ID3D11ShaderResourceView> inColorSrv, inMotionSrv, inDepthSrv, inRespSrv, taaOutSrv, uiSrv;
        ComPtr<ID3D11RenderTargetView> taaOutRtv, fakeBbRtv;
        if (FAILED(device->CreateShaderResourceView(inColorTex.Get(), nullptr, &inColorSrv)) ||
            FAILED(device->CreateShaderResourceView(inMotionTex.Get(), nullptr, &inMotionSrv)) ||
            FAILED(device->CreateShaderResourceView(inDepthTex.Get(), nullptr, &inDepthSrv)) ||
            FAILED(device->CreateShaderResourceView(inRespTex.Get(), nullptr, &inRespSrv)) ||
            FAILED(device->CreateShaderResourceView(taaOutTex.Get(), nullptr, &taaOutSrv)) ||
            FAILED(device->CreateShaderResourceView(uiTex.Get(), nullptr, &uiSrv)) ||
            FAILED(device->CreateRenderTargetView(taaOutTex.Get(), nullptr, &taaOutRtv)) ||
            FAILED(device->CreateRenderTargetView(fakeBbTex.Get(), nullptr, &fakeBbRtv)))
        {
            std::cerr << "FAIL [TestD] CreateViews\n";
            return 14;
        }

        D3D11_SAMPLER_DESC sampDesc{};
        sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
        ComPtr<ID3D11SamplerState> linearClamp;
        if (FAILED(device->CreateSamplerState(&sampDesc, &linearClamp)))
            return 14;

        const float gammaData[4] = {1.0f, 0.0f, 0.0f, 0.0f};
        D3D11_BUFFER_DESC gammaCbDesc{};
        gammaCbDesc.ByteWidth = 16;
        gammaCbDesc.Usage = D3D11_USAGE_DEFAULT;
        gammaCbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA gammaInit{gammaData, 0, 0};
        ComPtr<ID3D11Buffer> gammaCb;
        if (FAILED(device->CreateBuffer(&gammaCbDesc, &gammaInit, &gammaCb)))
            return 14;

        std::vector<uint8_t> upCb2, upCb4, upCb6;
        BuildTestConstants(kInW, kInH, upCb2, upCb4, upCb6);
        immCtx->UpdateSubresource(cb4.Get(), 0, nullptr, upCb4.data(), 0, 0);

        aco::SetXeSSSearchDirectoryForTest(XESS_SDK_BIN_DIR);
        aco::SetBackBufferSizeForTest(kOutW, kOutH);
        aco::SetDebugViewModeForTest(aco::DebugViewMode::Off);
        aco::SetXeSSSREnabledForTest(true);

        auto runUpscaleFrameWithCb6 = [&](
            bool restoreSentinelRed, ID3D11Buffer* activeCb6) -> bool {
            if (restoreSentinelRed)
            {
                const float redClear[4] = {1.0f, 0.0f, 0.0f, 1.0f};
                immCtx->ClearRenderTargetView(taaOutRtv.Get(), redClear);
            }
            if (!uploadCbMap(defCtx1.Get(), cb2.Get(), upCb2) ||
                !uploadCbMap(defCtx1.Get(), activeCb6, upCb6))
            {
                return false;
            }
            // 1. Deferred TAA pass (1536x864) with responsive mask (t88) bound
            D3D11_VIEWPORT vpIn{0.0f, 0.0f, static_cast<float>(kInW), static_cast<float>(kInH), 0.0f, 1.0f};
            defCtx1->RSSetViewports(1, &vpIn);
            ID3D11RenderTargetView* taaRtvs[] = {taaOutRtv.Get()};
            defCtx1->OMSetRenderTargets(1, taaRtvs, nullptr);
            if (vs)
                defCtx1->VSSetShader(vs.Get(), nullptr, 0);
            defCtx1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            defCtx1->PSSetShader(taaPs.Get(), nullptr, 0);
            ID3D11ShaderResourceView* taaSrvs[] = {
                inColorSrv.Get(), inMotionSrv.Get(), inDepthSrv.Get(), inRespSrv.Get(), nullptr};
            defCtx1->PSSetShaderResources(85, 5, taaSrvs);
            ID3D11Buffer* taaCbs[] = {cb2.Get(), nullptr, cb4.Get(), nullptr, activeCb6};
            defCtx1->PSSetConstantBuffers(2, 5, taaCbs);
            defCtx1->DrawInstancedIndirect(indirectArgsBuf.Get(), 0);
            ComPtr<ID3D11CommandList> taaCl;
            if (FAILED(defCtx1->FinishCommandList(FALSE, &taaCl)) || !taaCl)
                return false;
            immCtx->ExecuteCommandList(taaCl.Get(), FALSE);

            // 2. Deferred UICompositing pass: Draw(4, 0) into 1920x1080 BackBuffer
            D3D11_VIEWPORT vpOut{0.0f, 0.0f, static_cast<float>(kOutW), static_cast<float>(kOutH), 0.0f, 1.0f};
            defCtx1->RSSetViewports(1, &vpOut);
            ID3D11RenderTargetView* bbRtvs[] = {fakeBbRtv.Get()};
            defCtx1->OMSetRenderTargets(1, bbRtvs, nullptr);
            defCtx1->VSSetShader(quadVs.Get(), nullptr, 0);
            defCtx1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            defCtx1->PSSetShader(uiCompPs.Get(), nullptr, 0);
            ID3D11ShaderResourceView* compSrvs[] = {uiSrv.Get(), taaOutSrv.Get()};
            defCtx1->PSSetShaderResources(85, 2, compSrvs);
            ID3D11SamplerState* compSamps[] = {linearClamp.Get()};
            defCtx1->PSSetSamplers(2, 1, compSamps);
            ID3D11Buffer* compCbs[] = {gammaCb.Get()};
            defCtx1->PSSetConstantBuffers(6, 1, compCbs);
            defCtx1->Draw(4, 0);
            ComPtr<ID3D11CommandList> uiCl;
            if (FAILED(defCtx1->FinishCommandList(FALSE, &uiCl)) || !uiCl)
                return false;
            immCtx->ExecuteCommandList(uiCl.Get(), FALSE);
            return true;
        };
        auto runUpscaleFrame = [&](bool restoreSentinelRed) -> bool {
            return runUpscaleFrameWithCb6(restoreSentinelRed, cb6.Get());
        };

        // Run 4 frames in True Upscale mode (1536x864 -> 1920x1080 UltraQualityPlus + UseResponsiveMask=1)
        // so startup probes complete and GPU cb2/cb4 tracking kicks in!
        for (int f = 0; f < 4; ++f)
        {
            if (!runUpscaleFrame(true))
            {
                std::cerr << "FAIL [TestD] runUpscaleFrame f=" << f << '\n';
                return 14;
            }
        }
        uiCompSwapsAfterTrueUpscale = aco::GetHookRuntimeStats().uiCompSwaps;

        // Part A Item 1: g_cb6Whitelist removed -> brand-new 128B cb6 works on the VERY FIRST frame with 0 drops!
        ComPtr<ID3D11Buffer> cb6Replacement, testCb512, testCb2048;
        if (!CreateDynamicCb(device.Get(), 128, cb6Replacement) ||
            !CreateDynamicCb(device.Get(), 512, testCb512) ||
            !CreateDynamicCb(device.Get(), 2048, testCb2048))
        {
            std::cerr << "FAIL [TestD] create cb6Replacement/testCb512/testCb2048\n";
            return 14;
        }
        const aco::HookRuntimeStats beforeSwapCb6 = aco::GetHookRuntimeStats();
        if (!runUpscaleFrameWithCb6(true, cb6Replacement.Get()))
        {
            std::cerr << "FAIL [TestD] brand-new cb6Replacement frame\n";
            return 14;
        }
        const aco::HookRuntimeStats afterSwapCb6 = aco::GetHookRuntimeStats();
        const uint64_t newCb6XessDelta = afterSwapCb6.xessExecutedCount - beforeSwapCb6.xessExecutedCount;
        std::cout << "check[UnconditionalCb128] newCb6FirstFrameXessDelta=" << newCb6XessDelta
                  << " skipDelta=" << (afterSwapCb6.captureSkippedCount - beforeSwapCb6.captureSkippedCount) << '\n';
        if (newCb6XessDelta != 1 || afterSwapCb6.captureSkippedCount != beforeSwapCb6.captureSkippedCount)
        {
            std::cerr << "FAIL [TestD] brand-new 128B cb6 was not tracked on first frame!\n";
            return 14;
        }

        // Part A Item 3 + exact 2048B/1232B cb2 filter:
        // With FG=OFF after startup probes, BOTH cb2 and cb4 stay off CPU Map/Unmap.
        // With FG=ON, exact 2048B cb2 tracks on CPU while 512B cb4 AND unrelated 1536B CBs stay at 0 hits!
        ComPtr<ID3D11Buffer> testCb1536;
        if (!CreateDynamicCb(device.Get(), 1536, testCb1536))
            return 14;
        std::vector<uint8_t> d512(512, 0x11);
        std::vector<uint8_t> d1536(1536, 0x33);
        std::vector<uint8_t> d2048(2048, 0x22);
        const aco::HookRuntimeStats beforeGpuCbMap = aco::GetHookRuntimeStats();
        for (int iter = 0; iter < 30; ++iter)
        {
            if (!uploadCbMap(defCtx1.Get(), testCb512.Get(), d512) ||
                !uploadCbMap(defCtx1.Get(), testCb1536.Get(), d1536) ||
                !uploadCbMap(defCtx1.Get(), testCb2048.Get(), d2048))
                return 14;
        }
        const aco::HookRuntimeStats afterGpuCbMap = aco::GetHookRuntimeStats();
        const uint64_t fgOffHits512 = afterGpuCbMap.mapHits512Total - beforeGpuCbMap.mapHits512Total;
        const uint64_t fgOffHits2048 = afterGpuCbMap.mapHits2048Total - beforeGpuCbMap.mapHits2048Total;

        // With FG=ON, exact 2048B cb2 re-enables CPU tracking while cb4(512B) & 1536B CB stay at 0 hits!
        aco::SetXeSSFGActiveForTest(true);
        const aco::HookRuntimeStats beforeFgCbMap = aco::GetHookRuntimeStats();
        for (int iter = 0; iter < 20; ++iter)
        {
            if (!uploadCbMap(defCtx1.Get(), testCb512.Get(), d512) ||
                !uploadCbMap(defCtx1.Get(), testCb1536.Get(), d1536) ||
                !uploadCbMap(defCtx1.Get(), testCb2048.Get(), d2048))
                return 14;
        }
        const aco::HookRuntimeStats afterFgCbMap = aco::GetHookRuntimeStats();
        const uint64_t fgOnHits512 = afterFgCbMap.mapHits512Total - beforeFgCbMap.mapHits512Total;
        const uint64_t fgOnHits2048 = afterFgCbMap.mapHits2048Total - beforeFgCbMap.mapHits2048Total;

        // Part A Item 7 + Section 2.3: Clean t85 UI capture + UICompositing cb6[0].x gamma guard while FG=ON.
        const uint64_t uiCapBefore = afterFgCbMap.uiCapturedCount;
        if (!runUpscaleFrame(true) || !runUpscaleFrame(true))
        {
            std::cerr << "FAIL [TestD] FG UI capture frames\n";
            return 14;
        }
        immCtx->Flush();
        const aco::HookRuntimeStats afterUiCap = aco::GetHookRuntimeStats();
        const uint64_t uiCapDelta = afterUiCap.uiCapturedCount - uiCapBefore;

        // Verify default AutoGammaBypassHudless=0 keeps HUD-less enabled even at AC Odyssey's
        // live default gamma (cb6[0].x = 0.7353)!
        auto waitGpuIdle = [&]() {
            D3D11_QUERY_DESC qd{};
            qd.Query = D3D11_QUERY_EVENT;
            ComPtr<ID3D11Query> q;
            if (SUCCEEDED(device->CreateQuery(&qd, &q)) && q)
            {
                immCtx->End(q.Get());
                immCtx->Flush();
                BOOL done = FALSE;
                for (int i = 0; i < 500 && immCtx->GetData(q.Get(), &done, sizeof(done), 0) == S_FALSE; ++i)
                    Sleep(1);
            }
            else
            {
                immCtx->Flush();
                Sleep(20);
            }
        };

        const float odysseyGammaData[4] = {0.7353f, 0.0f, 0.0f, 0.0f};
        immCtx->UpdateSubresource(gammaCb.Get(), 0, nullptr, odysseyGammaData, 0, 0);
        for (int gf = 0; gf < 4; ++gf)
        {
            if (!runUpscaleFrame(true))
                return 14;
            waitGpuIdle();
        }
        const aco::HookRuntimeStats afterOdysseyGamma = aco::GetHookRuntimeStats();
        immCtx->UpdateSubresource(gammaCb.Get(), 0, nullptr, gammaData, 0, 0);
        waitGpuIdle();
        std::cout << "check[AutoGammaBypassOff] odysseyGamma07353(dis="
                  << afterOdysseyGamma.hudlessDisabledByGamma
                  << ",obsGamma=" << afterOdysseyGamma.observedUiCompGamma << ")\n";
        if (afterOdysseyGamma.hudlessDisabledByGamma != 0 ||
            std::abs(afterOdysseyGamma.observedUiCompGamma - 0.7353f) > 0.002f)
        {
            std::cerr << "FAIL [TestD] AutoGammaBypassHudless=0 should read gamma=0.7353 without disabling HUD-less!\n";
            return 14;
        }

        // Verify GammaMatchPass at gamma=1.0 (zero-cost bypass) and gamma=0.7353 (HUD-less + premul UI).
        {
            constexpr UINT kGw = 16;
            constexpr UINT kGh = 8;
            constexpr float kGamma = 0.7353f;

            auto makeTex = [&](const std::vector<uint8_t>& initRgba, ComPtr<ID3D11Texture2D>& outTex) -> bool {
                D3D11_TEXTURE2D_DESC td{};
                td.Width = kGw;
                td.Height = kGh;
                td.MipLevels = 1;
                td.ArraySize = 1;
                td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DEFAULT;
                td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                D3D11_SUBRESOURCE_DATA sd{};
                sd.pSysMem = initRgba.data();
                sd.SysMemPitch = kGw * 4u;
                return SUCCEEDED(device->CreateTexture2D(&td, &sd, &outTex)) && outTex != nullptr;
            };
            auto readBackTex = [&](ID3D11Texture2D* tex, std::vector<uint8_t>& outRgba) -> bool {
                D3D11_TEXTURE2D_DESC stDesc{};
                stDesc.Width = kGw;
                stDesc.Height = kGh;
                stDesc.MipLevels = 1;
                stDesc.ArraySize = 1;
                stDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                stDesc.SampleDesc.Count = 1;
                stDesc.Usage = D3D11_USAGE_STAGING;
                stDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                ComPtr<ID3D11Texture2D> st;
                if (FAILED(device->CreateTexture2D(&stDesc, nullptr, &st)) || !st)
                    return false;
                immCtx->CopyResource(st.Get(), tex);
                waitGpuIdle();
                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (FAILED(immCtx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData)
                    return false;
                outRgba.resize(kGw * kGh * 4u);
                const auto* srcRows = static_cast<const uint8_t*>(mapped.pData);
                for (UINT y = 0; y < kGh; ++y)
                    std::memcpy(outRgba.data() + y * kGw * 4u, srcRows + y * mapped.RowPitch, kGw * 4u);
                immCtx->Unmap(st.Get(), 0);
                return true;
            };

            std::vector<uint8_t> hudlessIn(kGw * kGh * 4u, 0);
            std::vector<uint8_t> uiIn(kGw * kGh * 4u, 0);
            auto setPx = [&](std::vector<uint8_t>& buf, UINT x, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
                const size_t off = x * 4u;
                buf[off + 0] = r;
                buf[off + 1] = g;
                buf[off + 2] = b;
                buf[off + 3] = a;
            };
            // Pixel 0: transparent UI over mid scene
            setPx(hudlessIn, 0, 102, 128, 64, 50);
            setPx(uiIn, 0, 0, 0, 0, 0);
            // Pixel 1: opaque UI (a=255)
            setPx(hudlessIn, 1, 200, 100, 50, 255);
            setPx(uiIn, 1, 128, 64, 192, 255);
            // Pixel 2: semi-transparent premultiplied UI (a=128 ~ 0.502, unpremul ~ (0.5, 0.25, 0.75))
            setPx(hudlessIn, 2, 102, 102, 102, 255);
            setPx(uiIn, 2, 64, 32, 96, 128);
            // Pixel 3: clamped premultiplied UI where rgb > a (a=51, r=80 -> unpremul.r saturates to 1.0)
            setPx(hudlessIn, 3, 0, 255, 16, 128);
            setPx(uiIn, 3, 80, 25, 13, 51);

            ComPtr<ID3D11Texture2D> gmHudlessTex;
            ComPtr<ID3D11Texture2D> gmUiTex;
            if (!makeTex(hudlessIn, gmHudlessTex) || !makeTex(uiIn, gmUiTex))
            {
                std::cerr << "FAIL [TestD] GammaMatchPass create input textures\n";
                return 14;
            }

            aco::GammaMatchPass gammaPass;
            bool bypassDisp = true;
            ID3D11Texture2D* bypassOut = gammaPass.Apply(
                immCtx.Get(), gmHudlessTex.Get(), 1.0f, false, DXGI_FORMAT_R8G8B8A8_UNORM, &bypassDisp);
            bool nearUnityDisp = true;
            ID3D11Texture2D* nearUnityOut = gammaPass.Apply(
                immCtx.Get(), gmUiTex.Get(), 0.996f, true, DXGI_FORMAT_R8G8B8A8_UNORM, &nearUnityDisp);
            if (bypassOut != gmHudlessTex.Get() || bypassDisp ||
                nearUnityOut != gmUiTex.Get() || nearUnityDisp ||
                aco::GammaMatchPass::NeedsGammaMatch(1.0f) ||
                aco::GammaMatchPass::NeedsGammaMatch(0.996f) ||
                !aco::GammaMatchPass::NeedsGammaMatch(kGamma))
            {
                std::cerr << "FAIL [TestD] GammaMatchPass zero-cost bypass check failed!\n";
                return 14;
            }

            bool hudlessDisp = false;
            bool uiDisp = false;
            ID3D11Texture2D* hudlessMatched = gammaPass.Apply(
                immCtx.Get(), gmHudlessTex.Get(), kGamma, false, DXGI_FORMAT_R8G8B8A8_UNORM, &hudlessDisp);
            ID3D11Texture2D* uiMatched = gammaPass.Apply(
                immCtx.Get(), gmUiTex.Get(), kGamma, true, DXGI_FORMAT_R8G8B8A8_UNORM, &uiDisp);
            if (!hudlessDisp || !uiDisp || !hudlessMatched || !uiMatched ||
                hudlessMatched == gmHudlessTex.Get() || uiMatched == gmUiTex.Get())
            {
                std::cerr << "FAIL [TestD] GammaMatchPass dispatch failed at gamma=0.7353!\n";
                return 14;
            }

            D3D11_TEXTURE2D_DESC uiMatchedDesc{};
            uiMatched->GetDesc(&uiMatchedDesc);
            if ((uiMatchedDesc.BindFlags & D3D11_BIND_RENDER_TARGET) == 0)
            {
                std::cerr << "FAIL [TestD] GammaMatchPass UI output missing D3D11_BIND_RENDER_TARGET for OSD!\n";
                return 14;
            }

            std::vector<uint8_t> hudlessOut;
            std::vector<uint8_t> uiOut;
            if (!readBackTex(hudlessMatched, hudlessOut) || !readBackTex(uiMatched, uiOut))
            {
                std::cerr << "FAIL [TestD] GammaMatchPass readback failed!\n";
                return 14;
            }

            auto nearByte = [](uint8_t got, float expected01, int tol = 1) -> bool {
                const int expByte = static_cast<int>(std::lround(std::clamp(expected01, 0.0f, 1.0f) * 255.0f));
                return std::abs(static_cast<int>(got) - expByte) <= tol;
            };
            auto powG = [&](uint8_t v) -> float {
                return std::pow(static_cast<float>(v) / 255.0f, kGamma);
            };

            // Verify HUD-less pixel 0: pow((102, 128, 64)/255, 0.7353), a=1.0
            const bool hudlessOk =
                nearByte(hudlessOut[0], powG(102)) &&
                nearByte(hudlessOut[1], powG(128)) &&
                nearByte(hudlessOut[2], powG(64)) &&
                hudlessOut[3] == 255 &&
                hudlessOut[3 * 4 + 0] == 0 &&
                hudlessOut[3 * 4 + 1] == 255 &&
                nearByte(hudlessOut[3 * 4 + 2], powG(16)) &&
                hudlessOut[3 * 4 + 3] == 255;

            // Verify UI pixel 0 (transparent -> 0), pixel 1 (opaque -> pow), pixel 2 (semi-trans premul), pixel 3 (clamped)
            const float a2 = 128.0f / 255.0f;
            const float a3 = 51.0f / 255.0f;
            const bool uiOk =
                (uiOut[0] == 0 && uiOut[1] == 0 && uiOut[2] == 0 && uiOut[3] == 0) &&
                nearByte(uiOut[1 * 4 + 0], powG(128)) &&
                nearByte(uiOut[1 * 4 + 1], powG(64)) &&
                nearByte(uiOut[1 * 4 + 2], powG(192)) &&
                uiOut[1 * 4 + 3] == 255 &&
                nearByte(uiOut[2 * 4 + 0], std::pow(std::clamp((64.0f / 255.0f) / a2, 0.0f, 1.0f), kGamma) * a2) &&
                nearByte(uiOut[2 * 4 + 1], std::pow(std::clamp((32.0f / 255.0f) / a2, 0.0f, 1.0f), kGamma) * a2) &&
                nearByte(uiOut[2 * 4 + 2], std::pow(std::clamp((96.0f / 255.0f) / a2, 0.0f, 1.0f), kGamma) * a2) &&
                uiOut[2 * 4 + 3] == 128 &&
                nearByte(uiOut[3 * 4 + 0], 1.0f * a3) &&
                nearByte(uiOut[3 * 4 + 1], std::pow(std::clamp((25.0f / 255.0f) / a3, 0.0f, 1.0f), kGamma) * a3) &&
                uiOut[3 * 4 + 3] == 51;

            // End-to-end composite check on semi-transparent pixel 2:
            // Intel formula (UI_out + (1 - a) * HUDLESS_out) vs Odyssey PS index=7 pow(UI_in + (1 - a) * HUDLESS_in, 0.7353)
            const float compGotR = (uiOut[2 * 4 + 0] / 255.0f) + (1.0f - uiOut[2 * 4 + 3] / 255.0f) * (hudlessOut[2 * 4 + 0] / 255.0f);
            const float compRefR = std::pow((64.0f / 255.0f) + (1.0f - a2) * (102.0f / 255.0f), kGamma);
            const bool compOk = (std::abs(compGotR - compRefR) < 0.01f);

            // Also verify fused 1-dispatch ApplyPair matches single-slot Apply byte-for-byte.
            ID3D11Texture2D* pairHudless = nullptr;
            ID3D11Texture2D* pairUi = nullptr;
            const bool pairDispatched = gammaPass.ApplyPair(
                device.Get(), immCtx.Get(), gmHudlessTex.Get(), gmUiTex.Get(),
                kGamma, DXGI_FORMAT_R8G8B8A8_UNORM, pairHudless, pairUi);
            std::vector<uint8_t> pairHudlessOut;
            std::vector<uint8_t> pairUiOut;
            const bool pairOk = pairDispatched && pairHudless && pairUi &&
                pairHudless != gmHudlessTex.Get() && pairUi != gmUiTex.Get() &&
                readBackTex(pairHudless, pairHudlessOut) &&
                readBackTex(pairUi, pairUiOut) &&
                pairHudlessOut == hudlessOut &&
                pairUiOut == uiOut;

            // Verify 2-slot SRV cache handles alternating HUD-less sources cleanly (XeSS output vs outline composite).
            std::vector<uint8_t> gmHudless2(hudlessIn.size(), 0);
            for (size_t i = 0; i + 3 < gmHudless2.size(); i += 4)
            {
                gmHudless2[i + 0] = 200;
                gmHudless2[i + 1] = 40;
                gmHudless2[i + 2] = 150;
                gmHudless2[i + 3] = 255;
            }
            ComPtr<ID3D11Texture2D> gmHudlessTex2;
            ID3D11Texture2D* pairHudless2 = nullptr;
            ID3D11Texture2D* pairUi2 = nullptr;
            ID3D11Texture2D* pairHudlessBack = nullptr;
            ID3D11Texture2D* pairUiBack = nullptr;
            std::vector<uint8_t> pairHudless2Out, pairHudlessBackOut;
            const bool altCacheOk =
                makeTex(gmHudless2, gmHudlessTex2) &&
                gammaPass.ApplyPair(
                    device.Get(), immCtx.Get(), gmHudlessTex2.Get(), gmUiTex.Get(),
                    kGamma, DXGI_FORMAT_R8G8B8A8_UNORM, pairHudless2, pairUi2) &&
                readBackTex(pairHudless2, pairHudless2Out) &&
                nearByte(pairHudless2Out[0], powG(200)) &&
                nearByte(pairHudless2Out[1], powG(40)) &&
                nearByte(pairHudless2Out[2], powG(150)) &&
                gammaPass.ApplyPair(
                    device.Get(), immCtx.Get(), gmHudlessTex.Get(), gmUiTex.Get(),
                    kGamma, DXGI_FORMAT_R8G8B8A8_UNORM, pairHudlessBack, pairUiBack) &&
                readBackTex(pairHudlessBack, pairHudlessBackOut) &&
                pairHudlessBackOut == hudlessOut;

            gammaPass.Reset();
            std::cout << "check[GammaMatch] gamma=0.7353 bypass=1 hudlessOk=" << (hudlessOk ? 1 : 0)
                      << " uiOk=" << (uiOk ? 1 : 0)
                      << " pairFusedOk=" << (pairOk ? 1 : 0)
                      << " altCacheOk=" << (altCacheOk ? 1 : 0)
                      << " compSemiTransErr=" << std::abs(compGotR - compRefR) << '\n';
            if (!hudlessOk || !uiOk || !compOk || !pairOk || !altCacheOk)
            {
                std::cerr << "FAIL [TestD] GammaMatchPass pixel accuracy check failed!\n";
                return 14;
            }
        }

        // Verify F6=OFF + FG=ON still executes TAA capture & UI capture without swapping t86!
        aco::SetXeSSSREnabledForTest(false);
        const uint64_t execBeforeF6OffFgOn = afterOdysseyGamma.taaExecutedCount;
        const uint64_t swapsBeforeF6OffFgOn = afterOdysseyGamma.uiCompSwaps;
        const uint64_t uiCapBeforeF6OffFgOn = afterOdysseyGamma.uiCapturedCount;
        if (!runUpscaleFrame(true))
        {
            std::cerr << "FAIL [TestD] F6=OFF + FG=ON frame\n";
            return 14;
        }
        const aco::HookRuntimeStats afterF6OffFgOn = aco::GetHookRuntimeStats();
        const uint64_t f6OffFgOnExecDelta = afterF6OffFgOn.taaExecutedCount - execBeforeF6OffFgOn;
        const uint64_t f6OffFgOnSwapsDelta = afterF6OffFgOn.uiCompSwaps - swapsBeforeF6OffFgOn;
        const uint64_t f6OffFgOnUiCapDelta = afterF6OffFgOn.uiCapturedCount - uiCapBeforeF6OffFgOn;

        std::cout << "check[SplitCb2Cb4_UiCap] fgOff(cb2=" << afterGpuCbMap.cpuTrackCb2Active
                  << ",cb4=" << afterGpuCbMap.cpuTrackCb4Active
                  << ",h512=" << fgOffHits512 << ",h2048=" << fgOffHits2048 << ")"
                  << " fgOn(cb2=" << afterFgCbMap.cpuTrackCb2Active
                  << ",cb4=" << afterFgCbMap.cpuTrackCb4Active
                  << ",h512=" << fgOnHits512 << ",h2048=" << fgOnHits2048 << ")"
                  << " uiCapDelta=" << uiCapDelta
                  << " f6OffFgOn(exec=" << f6OffFgOnExecDelta
                  << ",swaps=" << f6OffFgOnSwapsDelta
                  << ",uiCap=" << f6OffFgOnUiCapDelta << ")\n";

        if (afterGpuCbMap.cpuTrackCb2Active != 0 || afterGpuCbMap.cpuTrackCb4Active != 0 ||
            fgOffHits512 != 0 || fgOffHits2048 != 0 ||
            afterFgCbMap.cpuTrackCb2Active != 1 || afterFgCbMap.cpuTrackCb4Active != 0 ||
            fgOnHits512 != 0 || fgOnHits2048 != 20 ||
            uiCapDelta != 2 ||
            f6OffFgOnExecDelta != 1 || f6OffFgOnSwapsDelta != 0 || f6OffFgOnUiCapDelta != 1)
        {
            std::cerr << "FAIL [TestD] Split cb2/cb4 or FG UI capture check failed!\n";
            return 14;
        }

        // Restore FG=OFF, F6=ON and run 2 clean True Upscale frames to verify scene & HUD pixels.
        aco::SetXeSSFGActiveForTest(false);
        aco::SetXeSSSREnabledForTest(true);
        if (!runUpscaleFrame(true) || !runUpscaleFrame(true))
            return 14;
        uiCompSwapsAfterTrueUpscale = aco::GetHookRuntimeStats().uiCompSwaps;

        auto readBbPixels = [&](
            std::array<uint8_t, 3>& outCenter,
            std::array<uint8_t, 3>& outHud) -> bool {
            D3D11_TEXTURE2D_DESC bbStageDesc{};
            fakeBbTex->GetDesc(&bbStageDesc);
            bbStageDesc.Usage = D3D11_USAGE_STAGING;
            bbStageDesc.BindFlags = 0;
            bbStageDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> bbStage;
            if (FAILED(device->CreateTexture2D(&bbStageDesc, nullptr, &bbStage)))
                return false;
            immCtx->CopyResource(bbStage.Get(), fakeBbTex.Get());
            D3D11_MAPPED_SUBRESOURCE mappedBb{};
            if (FAILED(immCtx->Map(bbStage.Get(), 0, D3D11_MAP_READ, 0, &mappedBb)) || !mappedBb.pData)
                return false;
            const auto* cPx = static_cast<const uint8_t*>(mappedBb.pData) +
                (kOutH / 2) * mappedBb.RowPitch + (kOutW / 2) * 4;
            outCenter = {cPx[0], cPx[1], cPx[2]};
            const auto* hPx = static_cast<const uint8_t*>(mappedBb.pData) +
                60 * mappedBb.RowPitch + 1850 * 4;
            outHud = {hPx[0], hPx[1], hPx[2]};
            immCtx->Unmap(bbStage.Get(), 0);
            return true;
        };

        if (!readBbPixels(bbSceneCenterRGB, bbHudCornerRGB))
            return 14;

        // Verify F6 toggle OFF -> t86 swap MUST stop immediately (zero stuck frozen frame!)
        // and BackBuffer must show native taaOut (sentinel red / dummy TAA output, NOT cyan-green XeSS!).
        aco::SetXeSSSREnabledForTest(false);
        for (int f = 0; f < 2; ++f)
        {
            if (!runUpscaleFrame(true))
                return 14;
        }
        uiCompSwapsAfterF6Off = aco::GetHookRuntimeStats().uiCompSwaps;
        std::array<uint8_t, 3> dummyHud{};
        if (!readBbPixels(bbF6OffCenterRGB, dummyHud))
            return 14;

        // Verify F6 toggle back ON -> True Upscale resumes cleanly without freeze!
        aco::SetXeSSSREnabledForTest(true);
        for (int f = 0; f < 2; ++f)
        {
            if (!runUpscaleFrame(true))
                return 14;
        }
        uiCompSwapsAfterF6On = aco::GetHookRuntimeStats().uiCompSwaps;
        if (!readBbPixels(bbF6OnAgainCenterRGB, dummyHud))
            return 14;

        // Now verify F7 != Off cleanly disables the t86 swap so debug views work at 80%
        aco::SetDebugViewModeForTest(aco::DebugViewMode::MotionVectors);
        if (!runUpscaleFrame(false))
            return 14;
        uiCompSwapsAfterF7 = aco::GetHookRuntimeStats().uiCompSwaps;

        // Test E: End-to-end OutlineParams wall-hack overlay redirect & premultiplied Over compositing!
        // Verifies:
        // 1. OutlineParams PS detection (OutlineParams_DepthSource + OutlineParams_cbuffer).
        // 2. Game BlendState (SrcBlendAlpha=SRC_ALPHA) overridden to premultiplied Over (SrcBlendAlpha=ONE).
        // 3. True Upscale (1536x864 -> 1920x1080) with TWO stacked OutlineParams draws of different colors
        //    in the SAME cmdList_TAA -> exact Porter-Duff Over RGB on BackBuffer.
        // 4. Subsequent True Upscale frame WITHOUT OutlineParams -> 0 composite dispatches & zero stuck overlay.
        // 5. NativeAA (1536x864 -> 1536x864) with OutlineParams -> exact premultiplied Over directly in taaOutTex.
        aco::SetDebugViewModeForTest(aco::DebugViewMode::Off);
        aco::SetXeSSSREnabledForTest(true);
        {
            HMODULE d3dc = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!d3dc) d3dc = LoadLibraryW(L"d3dcompiler_47.dll");
            using D3DCompileFn = HRESULT(WINAPI*)(
                LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
                LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
            auto compileFn = d3dc ? reinterpret_cast<D3DCompileFn>(GetProcAddress(d3dc, "D3DCompile")) : nullptr;
            if (!compileFn)
            {
                std::cerr << "FAIL [TestE] D3DCompile unavailable\n";
                return 15;
            }

            static constexpr const char kOutlinePsSrc[] =
                "Texture2D<float> OutlineParams_DepthSource : register(t85);\n"
                "cbuffer OutlineParams_cbuffer : register(b6)\n"
                "{\n"
                "    float4 OutlineColor;\n"
                "    float4 OutlinePadding[3];\n"
                "};\n"
                "float4 main(float4 pos : SV_Position) : SV_Target\n"
                "{\n"
                "    float d = OutlineParams_DepthSource.Load(int3(pos.xy, 0));\n"
                "    return (d > 0.5f) ? OutlineColor : float4(0.0f, 0.0f, 0.0f, 0.0f);\n"
                "}\n";
            ComPtr<ID3DBlob> outlineBlob;
            ComPtr<ID3D11PixelShader> outlinePs;
            if (FAILED(compileFn(kOutlinePsSrc, sizeof(kOutlinePsSrc) - 1, nullptr, nullptr, nullptr,
                    "main", "ps_5_0", 0, 0, &outlineBlob, nullptr)) ||
                !outlineBlob ||
                FAILED(device->CreatePixelShader(
                    outlineBlob->GetBufferPointer(), outlineBlob->GetBufferSize(), nullptr, &outlinePs)) ||
                !outlinePs)
            {
                std::cerr << "FAIL [TestE] CreatePixelShader(OutlineParams)\n";
                return 15;
            }

            // Two overlapping 1536x864 depth masks:
            // Mask A: [200..400, 200..400] (orange a=0.5)
            // Mask B: [300..500, 200..400] (white  a=0.6)
            // -> [200..300] Layer1 only, [300..400] Layer1+Layer2 stacked, [400..500] Layer2 only!
            std::vector<float> maskAData(static_cast<size_t>(kInW) * kInH, 0.0f);
            std::vector<float> maskBData(static_cast<size_t>(kInW) * kInH, 0.0f);
            for (UINT y = 200; y < 400; ++y)
            {
                for (UINT x = 200; x < 400; ++x)
                    maskAData[static_cast<size_t>(y) * kInW + x] = 1.0f;
                for (UINT x = 300; x < 500; ++x)
                    maskBData[static_cast<size_t>(y) * kInW + x] = 1.0f;
            }
            ComPtr<ID3D11Texture2D> maskATex, maskBTex;
            ComPtr<ID3D11ShaderResourceView> maskASrv, maskBSrv;
            if (!CreateTex2D(device.Get(), kInW, kInH, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE,
                    maskAData.data(), kInW * sizeof(float), maskATex) ||
                !CreateTex2D(device.Get(), kInW, kInH, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE,
                    maskBData.data(), kInW * sizeof(float), maskBTex) ||
                FAILED(device->CreateShaderResourceView(maskATex.Get(), nullptr, &maskASrv)) ||
                FAILED(device->CreateShaderResourceView(maskBTex.Get(), nullptr, &maskBSrv)))
            {
                std::cerr << "FAIL [TestE] create outline masks\n";
                return 15;
            }

            // Two OutlineParams_cbuffer CBs (64B each): orange a=0.5 and white a=0.6.
            const float colorA[16] = {1.0f, 0.5f, 0.0f, 0.5f};
            const float colorB[16] = {1.0f, 1.0f, 1.0f, 0.6f};
            D3D11_BUFFER_DESC ocbDesc{};
            ocbDesc.ByteWidth = 64;
            ocbDesc.Usage = D3D11_USAGE_DEFAULT;
            ocbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            D3D11_SUBRESOURCE_DATA initA{colorA, 0, 0};
            D3D11_SUBRESOURCE_DATA initB{colorB, 0, 0};
            ComPtr<ID3D11Buffer> ocbA, ocbB;
            if (FAILED(device->CreateBuffer(&ocbDesc, &initA, &ocbA)) ||
                FAILED(device->CreateBuffer(&ocbDesc, &initB, &ocbB)))
            {
                std::cerr << "FAIL [TestE] create outline CBs\n";
                return 15;
            }

            // Game's actual OutlineParams BlendState (SrcBlendAlpha=SRC_ALPHA -> would yield a^2 without hook override!).
            D3D11_BLEND_DESC gameOutlineBd{};
            gameOutlineBd.RenderTarget[0].BlendEnable = TRUE;
            gameOutlineBd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
            gameOutlineBd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
            gameOutlineBd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
            gameOutlineBd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_SRC_ALPHA;
            gameOutlineBd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
            gameOutlineBd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
            gameOutlineBd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
            ComPtr<ID3D11BlendState> gameOutlineBlend;
            if (FAILED(device->CreateBlendState(&gameOutlineBd, &gameOutlineBlend)) || !gameOutlineBlend)
            {
                std::cerr << "FAIL [TestE] create gameOutlineBlend\n";
                return 15;
            }

            auto readTexturePixel = [&](ID3D11Texture2D* tex, UINT pxX, UINT pxY, std::array<uint8_t, 3>& outRgb) -> bool {
                D3D11_TEXTURE2D_DESC sd{};
                tex->GetDesc(&sd);
                sd.Usage = D3D11_USAGE_STAGING;
                sd.BindFlags = 0;
                sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                ComPtr<ID3D11Texture2D> st;
                if (FAILED(device->CreateTexture2D(&sd, nullptr, &st)) || !st)
                    return false;
                immCtx->CopyResource(st.Get(), tex);
                D3D11_MAPPED_SUBRESOURCE m{};
                if (FAILED(immCtx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m)) || !m.pData)
                    return false;
                const auto* p = static_cast<const uint8_t*>(m.pData) + pxY * m.RowPitch + pxX * 4;
                outRgb = {p[0], p[1], p[2]};
                immCtx->Unmap(st.Get(), 0);
                return true;
            };

            auto runTaaWithOutlines = [&](bool drawLayerA, bool drawLayerB, bool runUiComp) -> bool {
                const float redClear[4] = {1.0f, 0.0f, 0.0f, 1.0f};
                immCtx->ClearRenderTargetView(taaOutRtv.Get(), redClear);
                if (!uploadCbMap(defCtx1.Get(), cb2.Get(), upCb2) ||
                    !uploadCbMap(defCtx1.Get(), cb6.Get(), upCb6))
                {
                    return false;
                }
                D3D11_VIEWPORT vpIn{0.0f, 0.0f, static_cast<float>(kInW), static_cast<float>(kInH), 0.0f, 1.0f};
                defCtx1->RSSetViewports(1, &vpIn);
                ID3D11RenderTargetView* taaRtvs[] = {taaOutRtv.Get()};
                defCtx1->OMSetRenderTargets(1, taaRtvs, nullptr);
                if (vs)
                    defCtx1->VSSetShader(vs.Get(), nullptr, 0);
                defCtx1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                defCtx1->PSSetShader(taaPs.Get(), nullptr, 0);
                ID3D11ShaderResourceView* taaSrvs[] = {
                    inColorSrv.Get(), inMotionSrv.Get(), inDepthSrv.Get(), inRespSrv.Get(), nullptr};
                defCtx1->PSSetShaderResources(85, 5, taaSrvs);
                ID3D11Buffer* taaCbs[] = {cb2.Get(), nullptr, cb4.Get(), nullptr, cb6.Get()};
                defCtx1->PSSetConstantBuffers(2, 5, taaCbs);
                defCtx1->DrawInstancedIndirect(indirectArgsBuf.Get(), 0);

                if (drawLayerA || drawLayerB)
                {
                    const float bf[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                    defCtx1->OMSetBlendState(gameOutlineBlend.Get(), bf, 0xFFFFFFFFu);
                    defCtx1->VSSetShader(quadVs.Get(), nullptr, 0);
                    defCtx1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                    defCtx1->PSSetShader(outlinePs.Get(), nullptr, 0);
                    if (drawLayerA)
                    {
                        ID3D11ShaderResourceView* oSrvs[] = {maskASrv.Get()};
                        ID3D11Buffer* oCbs[] = {ocbA.Get()};
                        defCtx1->PSSetShaderResources(85, 1, oSrvs);
                        defCtx1->PSSetConstantBuffers(6, 1, oCbs);
                        defCtx1->Draw(4, 0);
                    }
                    if (drawLayerB)
                    {
                        ID3D11ShaderResourceView* oSrvs[] = {maskBSrv.Get()};
                        ID3D11Buffer* oCbs[] = {ocbB.Get()};
                        defCtx1->PSSetShaderResources(85, 1, oSrvs);
                        defCtx1->PSSetConstantBuffers(6, 1, oCbs);
                        defCtx1->Draw(4, 0);
                    }
                    defCtx1->OMSetBlendState(nullptr, bf, 0xFFFFFFFFu);
                }

                ComPtr<ID3D11CommandList> taaCl;
                if (FAILED(defCtx1->FinishCommandList(FALSE, &taaCl)) || !taaCl)
                    return false;
                immCtx->ExecuteCommandList(taaCl.Get(), FALSE);

                if (runUiComp)
                {
                    D3D11_VIEWPORT vpOut{0.0f, 0.0f, static_cast<float>(kOutW), static_cast<float>(kOutH), 0.0f, 1.0f};
                    defCtx1->RSSetViewports(1, &vpOut);
                    ID3D11RenderTargetView* bbRtvs[] = {fakeBbRtv.Get()};
                    defCtx1->OMSetRenderTargets(1, bbRtvs, nullptr);
                    defCtx1->VSSetShader(quadVs.Get(), nullptr, 0);
                    defCtx1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                    defCtx1->PSSetShader(uiCompPs.Get(), nullptr, 0);
                    ID3D11ShaderResourceView* compSrvs[] = {uiSrv.Get(), taaOutSrv.Get()};
                    defCtx1->PSSetShaderResources(85, 2, compSrvs);
                    ID3D11SamplerState* compSamps[] = {linearClamp.Get()};
                    defCtx1->PSSetSamplers(2, 1, compSamps);
                    ID3D11Buffer* compCbs[] = {gammaCb.Get()};
                    defCtx1->PSSetConstantBuffers(6, 1, compCbs);
                    defCtx1->Draw(4, 0);
                    ComPtr<ID3D11CommandList> uiCl;
                    if (FAILED(defCtx1->FinishCommandList(FALSE, &uiCl)) || !uiCl)
                        return false;
                    immCtx->ExecuteCommandList(uiCl.Get(), FALSE);
                }
                return true;
            };

            // Warm up 1 clean True Upscale frame so XeSS history is settled, then run 2-layer stacked outline frame.
            aco::SetBackBufferSizeForTest(kOutW, kOutH);
            if (!runTaaWithOutlines(false, false, true) ||
                !runTaaWithOutlines(true, true, true))
            {
                std::cerr << "FAIL [TestE] True Upscale 2-layer outline frame\n";
                return 15;
            }

            std::array<uint8_t, 3> tuBg{}, tuLayer1{}, tuStacked{}, tuLayer2{};
            if (!readTexturePixel(fakeBbTex.Get(), 960, 540, tuBg) ||
                !readTexturePixel(fakeBbTex.Get(), 305, 375, tuLayer1) ||
                !readTexturePixel(fakeBbTex.Get(), 437, 375, tuStacked) ||
                !readTexturePixel(fakeBbTex.Get(), 562, 375, tuLayer2))
            {
                std::cerr << "FAIL [TestE] readback True Upscale pixels\n";
                return 15;
            }

            auto expectOver = [](const std::array<uint8_t, 3>& got, float er, float eg, float eb, int tol = 6) {
                return std::abs(static_cast<int>(got[0]) - static_cast<int>(std::lround(er))) <= tol &&
                       std::abs(static_cast<int>(got[1]) - static_cast<int>(std::lround(eg))) <= tol &&
                       std::abs(static_cast<int>(got[2]) - static_cast<int>(std::lround(eb))) <= tol;
            };

            const float l1r = tuBg[0] * 0.5f + 255.0f * 0.5f;
            const float l1g = tuBg[1] * 0.5f + 127.5f * 0.5f;
            const float l1b = tuBg[2] * 0.5f + 0.0f * 0.5f;
            const float str = l1r * 0.4f + 255.0f * 0.6f;
            const float stg = l1g * 0.4f + 255.0f * 0.6f;
            const float stb = l1b * 0.4f + 255.0f * 0.6f;
            const float l2r = tuBg[0] * 0.4f + 255.0f * 0.6f;
            const float l2g = tuBg[1] * 0.4f + 255.0f * 0.6f;
            const float l2b = tuBg[2] * 0.4f + 255.0f * 0.6f;

            const bool tuL1Ok = expectOver(tuLayer1, l1r, l1g, l1b);
            const bool tuStackOk = expectOver(tuStacked, str, stg, stb);
            const bool tuL2Ok = expectOver(tuLayer2, l2r, l2g, l2b);

            const uint64_t compAfterTuOutline = aco::GetHookRuntimeStats().outlineCompositesExecuted;

            // Next True Upscale frame WITHOUT outlines -> 0 composite dispatches AND zero stuck overlay!
            if (!runTaaWithOutlines(false, false, true))
                return 15;
            const uint64_t compAfterTuClear = aco::GetHookRuntimeStats().outlineCompositesExecuted;
            std::array<uint8_t, 3> tuNoStick{};
            if (!readTexturePixel(fakeBbTex.Get(), 437, 375, tuNoStick))
                return 15;
            const bool noStickOk =
                (compAfterTuClear == compAfterTuOutline) &&
                expectOver(tuNoStick, static_cast<float>(tuBg[0]), static_cast<float>(tuBg[1]), static_cast<float>(tuBg[2]), 8);

            // NativeAA (1536x864 -> 1536x864) with OutlineParams -> composites directly into taaOutTex!
            aco::SetBackBufferSizeForTest(kInW, kInH);
            if (!runTaaWithOutlines(true, false, false))
            {
                std::cerr << "FAIL [TestE] NativeAA outline frame\n";
                return 15;
            }
            std::array<uint8_t, 3> naBg{}, naLayer1{};
            if (!readTexturePixel(taaOutTex.Get(), 800, 430, naBg) ||
                !readTexturePixel(taaOutTex.Get(), 250, 300, naLayer1))
            {
                std::cerr << "FAIL [TestE] readback NativeAA pixels\n";
                return 15;
            }
            const bool naBgOk = (naBg[0] < 100 && naBg[1] > 160 && naBg[2] > 140);
            const bool naL1Ok = expectOver(
                naLayer1, naBg[0] * 0.5f + 255.0f * 0.5f, naBg[1] * 0.5f + 127.5f * 0.5f, naBg[2] * 0.5f);

            std::cout << "check[OutlineParams] tuBg=("
                      << static_cast<unsigned>(tuBg[0]) << ',' << static_cast<unsigned>(tuBg[1]) << ',' << static_cast<unsigned>(tuBg[2]) << ")"
                      << " tuL1=(" << static_cast<unsigned>(tuLayer1[0]) << ',' << static_cast<unsigned>(tuLayer1[1]) << ',' << static_cast<unsigned>(tuLayer1[2]) << ")"
                      << " tuStack=(" << static_cast<unsigned>(tuStacked[0]) << ',' << static_cast<unsigned>(tuStacked[1]) << ',' << static_cast<unsigned>(tuStacked[2]) << ")"
                      << " tuL2=(" << static_cast<unsigned>(tuLayer2[0]) << ',' << static_cast<unsigned>(tuLayer2[1]) << ',' << static_cast<unsigned>(tuLayer2[2]) << ")"
                      << " noStick=(" << static_cast<unsigned>(tuNoStick[0]) << ',' << static_cast<unsigned>(tuNoStick[1]) << ',' << static_cast<unsigned>(tuNoStick[2]) << ")"
                      << " naBg=(" << static_cast<unsigned>(naBg[0]) << ',' << static_cast<unsigned>(naBg[1]) << ',' << static_cast<unsigned>(naBg[2]) << ")"
                      << " naL1=(" << static_cast<unsigned>(naLayer1[0]) << ',' << static_cast<unsigned>(naLayer1[1]) << ',' << static_cast<unsigned>(naLayer1[2]) << ")\n";

            if (!tuL1Ok || !tuStackOk || !tuL2Ok || !noStickOk || !naBgOk || !naL1Ok)
            {
                std::cerr << "FAIL [TestE] OutlineParams composite check failed"
                          << " (tuL1=" << tuL1Ok << " tuStack=" << tuStackOk
                          << " tuL2=" << tuL2Ok << " noStick=" << noStickOk
                          << " naBg=" << naBgOk << " naL1=" << naL1Ok << ")\n";
                return 15;
            }

            // Subtest E2 (v1.2 [1.2]): Invalid jitter (|jitterX| > 0.5) MUST NOT skip game TAA
            // and MUST NOT redirect OutlineParams off gameOutput, so both scene and outlines render cleanly.
            {
                const aco::HookRuntimeStats beforeBadJitter = aco::GetHookRuntimeStats();
                std::vector<uint8_t> savedCb6 = upCb6;
                const float badJitterX = 1.5f;
                std::memcpy(upCb6.data() + 48, &badJitterX, sizeof(badJitterX));
                const bool badOk = runTaaWithOutlines(/*drawLayerA=*/true, /*drawLayerB=*/false, /*runUiComp=*/false);
                upCb6 = std::move(savedCb6);
                if (!badOk)
                {
                    std::cerr << "FAIL [TestE2] invalid jitter frame execution failed\n";
                    return 15;
                }
                const aco::HookRuntimeStats afterBadJitter = aco::GetHookRuntimeStats();
                const uint64_t badSkipDelta = afterBadJitter.taaDrawsSkippedCount - beforeBadJitter.taaDrawsSkippedCount;
                const uint64_t badXessDelta = afterBadJitter.xessExecutedCount - beforeBadJitter.xessExecutedCount;
                const uint64_t badOutRedirDelta = afterBadJitter.outlineDrawsRedirected - beforeBadJitter.outlineDrawsRedirected;
                const uint64_t badOutCompDelta = afterBadJitter.outlineCompositesExecuted - beforeBadJitter.outlineCompositesExecuted;

                std::array<uint8_t, 3> bjBg{}, bjOutline{};
                if (!readTexturePixel(taaOutTex.Get(), 800, 430, bjBg) ||
                    !readTexturePixel(taaOutTex.Get(), 250, 300, bjOutline))
                {
                    std::cerr << "FAIL [TestE2] readback invalid jitter pixels\n";
                    return 15;
                }
                // Orange LayerA (1.0, 0.5, 0.0, a=0.5) blended directly onto game TAA output raises R significantly.
                const bool bjOutlineVisible =
                    (static_cast<int>(bjOutline[0]) - static_cast<int>(bjBg[0]) > 40);
                std::cout << "check[InvalidJitterNoSkip] skipDelta=" << badSkipDelta
                          << " xessDelta=" << badXessDelta
                          << " outlineRedirDelta=" << badOutRedirDelta
                          << " outlineCompDelta=" << badOutCompDelta
                          << " bg=(" << +bjBg[0] << ',' << +bjBg[1] << ',' << +bjBg[2] << ")"
                          << " outline=(" << +bjOutline[0] << ',' << +bjOutline[1] << ',' << +bjOutline[2] << ")\n";
                if (badSkipDelta != 0 || badXessDelta != 0 ||
                    badOutRedirDelta != 0 || badOutCompDelta != 0 || !bjOutlineVisible)
                {
                    std::cerr << "FAIL [TestE2] invalid jitter skipped game TAA or redirected outline!\n";
                    return 15;
                }
            }

            // Subtest E3 (v1.2 [1.3]): Deferred context thread-migration test:
            //   Thread 1 binds TemporalAA PS -> Thread 2 runs DrawInstancedIndirect ->
            //   Thread 3 binds OutlineParams PS, draws, and calls FinishCommandList ->
            //   Main thread runs ExecuteCommandList. Verifies global tables work seamlessly across threads!
            {
                const aco::HookRuntimeStats beforeMig = aco::GetHookRuntimeStats();
                ComPtr<ID3D11CommandList> migratedCl;
                bool migUploadOk = true;
                bool migFinishOk = false;

                std::thread t1([&]() {
                    D3D11_VIEWPORT vpIn{0.0f, 0.0f, static_cast<float>(kInW), static_cast<float>(kInH), 0.0f, 1.0f};
                    defCtx1->RSSetViewports(1, &vpIn);
                    ID3D11RenderTargetView* taaRtvs[] = {taaOutRtv.Get()};
                    defCtx1->OMSetRenderTargets(1, taaRtvs, nullptr);
                    if (vs)
                        defCtx1->VSSetShader(vs.Get(), nullptr, 0);
                    defCtx1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    defCtx1->PSSetShader(taaPs.Get(), nullptr, 0);
                });
                t1.join();

                std::thread t2([&]() {
                    if (!uploadCbMap(defCtx1.Get(), cb2.Get(), upCb2) ||
                        !uploadCbMap(defCtx1.Get(), cb6.Get(), upCb6))
                    {
                        migUploadOk = false;
                        return;
                    }
                    ID3D11ShaderResourceView* taaSrvs[] = {
                        inColorSrv.Get(), inMotionSrv.Get(), inDepthSrv.Get(), inRespSrv.Get(), nullptr};
                    defCtx1->PSSetShaderResources(85, 5, taaSrvs);
                    ID3D11Buffer* taaCbs[] = {cb2.Get(), nullptr, cb4.Get(), nullptr, cb6.Get()};
                    defCtx1->PSSetConstantBuffers(2, 5, taaCbs);
                    defCtx1->DrawInstancedIndirect(indirectArgsBuf.Get(), 0);
                });
                t2.join();

                std::thread t3([&]() {
                    const float bf[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                    defCtx1->OMSetBlendState(gameOutlineBlend.Get(), bf, 0xFFFFFFFFu);
                    defCtx1->VSSetShader(quadVs.Get(), nullptr, 0);
                    defCtx1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                    defCtx1->PSSetShader(outlinePs.Get(), nullptr, 0);
                    ID3D11ShaderResourceView* oSrvs[] = {maskASrv.Get()};
                    ID3D11Buffer* oCbs[] = {ocbA.Get()};
                    defCtx1->PSSetShaderResources(85, 1, oSrvs);
                    defCtx1->PSSetConstantBuffers(6, 1, oCbs);
                    defCtx1->Draw(4, 0);
                    defCtx1->OMSetBlendState(nullptr, bf, 0xFFFFFFFFu);
                    migFinishOk = SUCCEEDED(defCtx1->FinishCommandList(FALSE, &migratedCl)) && migratedCl != nullptr;
                });
                t3.join();

                if (!migUploadOk || !migFinishOk)
                {
                    std::cerr << "FAIL [TestE3] cross-thread deferred recording failed\n";
                    return 15;
                }
                immCtx->ExecuteCommandList(migratedCl.Get(), FALSE);

                const aco::HookRuntimeStats afterMig = aco::GetHookRuntimeStats();
                const uint64_t migExecDelta = afterMig.taaExecutedCount - beforeMig.taaExecutedCount;
                const uint64_t migXessDelta = afterMig.xessExecutedCount - beforeMig.xessExecutedCount;
                const uint64_t migOutRedirDelta = afterMig.outlineDrawsRedirected - beforeMig.outlineDrawsRedirected;
                const uint64_t migOutCompDelta = afterMig.outlineCompositesExecuted - beforeMig.outlineCompositesExecuted;
                std::cout << "check[ThreadMigration] execDelta=" << migExecDelta
                          << " xessDelta=" << migXessDelta
                          << " outlineRedirDelta=" << migOutRedirDelta
                          << " outlineCompDelta=" << migOutCompDelta << '\n';
                if (migExecDelta != 1 || migXessDelta != 1 || migOutRedirDelta != 1 || migOutCompDelta != 1)
                {
                    std::cerr << "FAIL [TestE3] cross-thread deferred migration tracking failed!\n";
                    return 15;
                }
            }

            // Subtest E4: TLS CB cache isolation & cross-thread TemporalAA_cbuffer protection (TAA_INVALID_JITTER fix).
            //   1) With XeSS-FG active (CB2_CPU_TRACKING enabled), Map/Unmap 128B cb6 with exact jitter,
            //      poison the shared fallback entry->bytes with a foreign 128B CB (1/1024, 200),
            //      then flood ALL 32 sets x 4+ ways (160 distinct 2048B cb2 buffers) on the same thread.
            //      Verify cb6 is NOT evicted and reads the exact jitter!
            //   2) Cross-thread migration: Thread A writes valid cb6 -> Main thread poisons shared entry->bytes
            //      with foreign 128B CB (1/1024, 200) -> fresh Thread B (empty TLS) executes TAA draw and
            //      recovers exact TemporalAA_cbuffer jitter from the dedicated cross-thread slot!
            {
                aco::SetXeSSFGActiveForTest(true);

                ComPtr<ID3D11Buffer> stressCb6;
                if (!CreateDynamicCb(device.Get(), 128, stressCb6))
                {
                    std::cerr << "FAIL [TestE4] create stressCb6\n";
                    return 15;
                }

                constexpr size_t kFloodCb2Count = 160; // > 32 sets * 4 ways -> guarantees full eviction of shared cache
                std::vector<ComPtr<ID3D11Buffer>> floodCb2s(kFloodCb2Count);
                for (size_t i = 0; i < kFloodCb2Count; ++i)
                {
                    if (!CreateDynamicCb(device.Get(), 2048, floodCb2s[i]))
                    {
                        std::cerr << "FAIL [TestE4] create floodCb2[" << i << "]\n";
                        return 15;
                    }
                }

                std::vector<uint8_t> floodCb2Bytes(2048, 0);
                std::memcpy(floodCb2Bytes.data(), upCb2.data(), std::min(upCb2.size(), floodCb2Bytes.size()));

                // Foreign 128-byte CB mimicking the real live-log culprit: jitter=(0.000976562, 200).
                std::vector<uint8_t> foreignCb128(128, 0);
                {
                    const float foreignJunk = 0.12345f;
                    const float foreignJx = 1.0f / 1024.0f;
                    const float foreignJy = 200.0f;
                    std::memcpy(foreignCb128.data() + 16, &foreignJunk, sizeof(float));
                    std::memcpy(foreignCb128.data() + 20, &foreignJunk, sizeof(float));
                    std::memcpy(foreignCb128.data() + 32, &foreignJunk, sizeof(float));
                    std::memcpy(foreignCb128.data() + 36, &foreignJunk, sizeof(float));
                    std::memcpy(foreignCb128.data() + 48, &foreignJx, sizeof(float));
                    std::memcpy(foreignCb128.data() + 52, &foreignJy, sizeof(float));
                }

                // Part 1: Same-thread cb2 flood must NEVER evict 128B cb6.
                constexpr float kSameThreadJx = -0.1875f;
                constexpr float kSameThreadJy = 0.3125f;
                std::vector<uint8_t> cb6Part1 = upCb6;
                std::memcpy(cb6Part1.data() + 48, &kSameThreadJx, sizeof(float));
                std::memcpy(cb6Part1.data() + 52, &kSameThreadJy, sizeof(float));

                const aco::HookRuntimeStats beforeE4 = aco::GetHookRuntimeStats();
                bool part1Ok = false;
                ComPtr<ID3D11CommandList> part1Cl;
                {
                    // Run Part 1 on a dedicated worker thread so immCtx poison does not touch this worker's TLS.
                    std::thread worker1([&]() {
                        if (!uploadCbMap(defCtx1.Get(), cb2.Get(), upCb2) ||
                            !uploadCbMap(defCtx1.Get(), stressCb6.Get(), cb6Part1))
                        {
                            return;
                        }
                        // Flood 160 distinct 2048B cb2 buffers on the same thread (evicts every way of old shared cache).
                        for (size_t i = 0; i < kFloodCb2Count; ++i)
                        {
                            if (!uploadCbMap(defCtx1.Get(), floodCb2s[i].Get(), floodCb2Bytes))
                                return;
                        }
                        // Poison global entry->bytes from a DIFFERENT OS thread via immediate context
                        // right before TAA draw: must NOT affect worker1's isolated 128B TLS snapshot!
                        bool poisonP1Ok = false;
                        std::thread poisonThread([&]() {
                            poisonP1Ok = uploadCbMap(immCtx.Get(), stressCb6.Get(), foreignCb128);
                        });
                        poisonThread.join();
                        if (!poisonP1Ok)
                            return;

                        D3D11_VIEWPORT vpIn{0.0f, 0.0f, static_cast<float>(kInW), static_cast<float>(kInH), 0.0f, 1.0f};
                        defCtx1->RSSetViewports(1, &vpIn);
                        ID3D11RenderTargetView* taaRtvs[] = {taaOutRtv.Get()};
                        defCtx1->OMSetRenderTargets(1, taaRtvs, nullptr);
                        if (vs)
                            defCtx1->VSSetShader(vs.Get(), nullptr, 0);
                        defCtx1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        defCtx1->PSSetShader(taaPs.Get(), nullptr, 0);
                        ID3D11ShaderResourceView* taaSrvs[] = {
                            inColorSrv.Get(), inMotionSrv.Get(), inDepthSrv.Get(), inRespSrv.Get(), nullptr};
                        defCtx1->PSSetShaderResources(85, 5, taaSrvs);
                        ID3D11Buffer* taaCbs[] = {cb2.Get(), nullptr, cb4.Get(), nullptr, stressCb6.Get()};
                        defCtx1->PSSetConstantBuffers(2, 5, taaCbs);
                        defCtx1->DrawInstancedIndirect(indirectArgsBuf.Get(), 0);
                        part1Ok = SUCCEEDED(defCtx1->FinishCommandList(FALSE, &part1Cl)) && part1Cl != nullptr;
                    });
                    worker1.join();
                }
                if (!part1Ok)
                {
                    std::cerr << "FAIL [TestE4.1] cb2 flood worker recording failed\n";
                    return 15;
                }
                immCtx->ExecuteCommandList(part1Cl.Get(), FALSE);
                const aco::HookRuntimeStats afterE4P1 = aco::GetHookRuntimeStats();
                const uint64_t p1XessDelta = afterE4P1.xessExecutedCount - beforeE4.xessExecutedCount;
                const bool p1JitterMatch =
                    std::abs(afterE4P1.lastCapturedJitterX - kSameThreadJx) < 1e-6f &&
                    std::abs(afterE4P1.lastCapturedJitterY - kSameThreadJy) < 1e-6f;

                // Part 2: Cross-thread cb6 write + foreign 128B poison on entry->bytes + fresh reader thread.
                constexpr float kCrossThreadJx = 0.125f;
                constexpr float kCrossThreadJy = -0.25f;
                std::vector<uint8_t> cb6Part2 = upCb6;
                std::memcpy(cb6Part2.data() + 48, &kCrossThreadJx, sizeof(float));
                std::memcpy(cb6Part2.data() + 52, &kCrossThreadJy, sizeof(float));

                bool writerOk = false;
                std::thread writerThread([&]() {
                    writerOk = uploadCbMap(defCtx1.Get(), stressCb6.Get(), cb6Part2);
                });
                writerThread.join();
                // Poison entry->bytes on immediate context with foreign 128B (1/1024, 200).
                const bool poisonOk = uploadCbMap(immCtx.Get(), stressCb6.Get(), foreignCb128);

                bool readerOk = false;
                ComPtr<ID3D11CommandList> part2Cl;
                std::thread readerThread([&]() {
                    if (!uploadCbMap(defCtx1.Get(), cb2.Get(), upCb2))
                        return;
                    D3D11_VIEWPORT vpIn{0.0f, 0.0f, static_cast<float>(kInW), static_cast<float>(kInH), 0.0f, 1.0f};
                    defCtx1->RSSetViewports(1, &vpIn);
                    ID3D11RenderTargetView* taaRtvs[] = {taaOutRtv.Get()};
                    defCtx1->OMSetRenderTargets(1, taaRtvs, nullptr);
                    if (vs)
                        defCtx1->VSSetShader(vs.Get(), nullptr, 0);
                    defCtx1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    defCtx1->PSSetShader(taaPs.Get(), nullptr, 0);
                    ID3D11ShaderResourceView* taaSrvs[] = {
                        inColorSrv.Get(), inMotionSrv.Get(), inDepthSrv.Get(), inRespSrv.Get(), nullptr};
                    defCtx1->PSSetShaderResources(85, 5, taaSrvs);
                    ID3D11Buffer* taaCbs[] = {cb2.Get(), nullptr, cb4.Get(), nullptr, stressCb6.Get()};
                    defCtx1->PSSetConstantBuffers(2, 5, taaCbs);
                    defCtx1->DrawInstancedIndirect(indirectArgsBuf.Get(), 0);
                    readerOk = SUCCEEDED(defCtx1->FinishCommandList(FALSE, &part2Cl)) && part2Cl != nullptr;
                });
                readerThread.join();

                aco::SetXeSSFGActiveForTest(false);

                if (!writerOk || !poisonOk || !readerOk)
                {
                    std::cerr << "FAIL [TestE4.2] cross-thread cb6 test recording failed\n";
                    return 15;
                }
                immCtx->ExecuteCommandList(part2Cl.Get(), FALSE);
                const aco::HookRuntimeStats afterE4P2 = aco::GetHookRuntimeStats();
                const uint64_t p2XessDelta = afterE4P2.xessExecutedCount - afterE4P1.xessExecutedCount;
                const bool p2JitterMatch =
                    std::abs(afterE4P2.lastCapturedJitterX - kCrossThreadJx) < 1e-6f &&
                    std::abs(afterE4P2.lastCapturedJitterY - kCrossThreadJy) < 1e-6f;

                std::cout << "check[Cb6IsolatedFromCb2Eviction] floodCount=" << kFloodCb2Count
                          << " p1Xess=" << p1XessDelta
                          << " p1Jitter=(" << afterE4P1.lastCapturedJitterX << ',' << afterE4P1.lastCapturedJitterY << ")"
                          << " p2Xess=" << p2XessDelta
                          << " p2Jitter=(" << afterE4P2.lastCapturedJitterX << ',' << afterE4P2.lastCapturedJitterY << ")\n";
                if (p1XessDelta != 1 || !p1JitterMatch || p2XessDelta != 1 || !p2JitterMatch)
                {
                    std::cerr << "FAIL [TestE4] cb6 was evicted by cb2 flood or corrupted by foreign 128B CB!\n";
                    return 15;
                }
            }
        }
    }

    // Test F: LogLevel=off runtime verification:
    //   - hot-path telemetry (mapHits128) is skipped (delta == 0)
    //   - DrawInstancedIndirect counting for AutoPauseMenuDrawThreshold STILL increments
    //   - Built-in OSD renders cleanly while LogLevel=off
    {
        aco::SetLogLevel(aco::LogLevel::Off);
        aco::RefreshTelemetryFlagForTest();

        ComPtr<ID3D11Buffer> testOffCb128;
        D3D11_BUFFER_DESC cbDesc{};
        cbDesc.ByteWidth = 128;
        cbDesc.Usage = D3D11_USAGE_DYNAMIC;
        cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device->CreateBuffer(&cbDesc, nullptr, &testOffCb128)) || !testOffCb128)
        {
            std::cerr << "FAIL [TestF] CreateBuffer 128B\n";
            return 16;
        }

        const uint32_t validArgs[4] = {3u, 1u, 0u, 0u};
        D3D11_BUFFER_DESC argDesc{};
        argDesc.ByteWidth = sizeof(validArgs);
        argDesc.Usage = D3D11_USAGE_DEFAULT;
        argDesc.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
        D3D11_SUBRESOURCE_DATA argInit{};
        argInit.pSysMem = validArgs;
        ComPtr<ID3D11Buffer> testIndirectArgs;
        ComPtr<ID3D11VertexShader> testOffVs = CompileFullscreenTriangleVs(device.Get());
        if (FAILED(device->CreateBuffer(&argDesc, &argInit, &testIndirectArgs)) || !testIndirectArgs || !testOffVs)
        {
            std::cerr << "FAIL [TestF] CreateBuffer DrawIndirectArgs / VS\n";
            aco::ShutdownRuntimeHooks(false);
            return 16;
        }

        const aco::HookRuntimeStats beforeOff = aco::GetHookRuntimeStats();
        const uint64_t drawIndBefore = aco::GetDrawIndirectCountForTest();

        defCtx1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        defCtx1->VSSetShader(testOffVs.Get(), nullptr, 0);
        defCtx1->PSSetShader(nullptr, nullptr, 0);
        for (int i = 0; i < 5; ++i)
        {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(defCtx1->Map(testOffCb128.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData)
            {
                std::cerr << "FAIL [TestF] Map 128B\n";
                aco::ShutdownRuntimeHooks(false);
                return 16;
            }
            std::memset(mapped.pData, 0x2A + i, 128);
            defCtx1->Unmap(testOffCb128.Get(), 0);
            defCtx1->DrawInstancedIndirect(testIndirectArgs.Get(), 0);
        }
        ComPtr<ID3D11CommandList> testOffCl;
        defCtx1->FinishCommandList(FALSE, &testOffCl);
        if (testOffCl)
            immCtx->ExecuteCommandList(testOffCl.Get(), FALSE);

        const aco::HookRuntimeStats afterOff = aco::GetHookRuntimeStats();
        const uint64_t drawIndDelta = aco::GetDrawIndirectCountForTest() - drawIndBefore;
        const uint64_t mapHits128OffDelta = afterOff.mapHits128Total - beforeOff.mapHits128Total;

        // Verify built-in OSD renders cleanly with LogLevel=off.
        constexpr UINT kOsdW = 640;
        constexpr UINT kOsdH = 360;
        D3D11_TEXTURE2D_DESC osdTexDesc{};
        osdTexDesc.Width = kOsdW;
        osdTexDesc.Height = kOsdH;
        osdTexDesc.MipLevels = 1;
        osdTexDesc.ArraySize = 1;
        osdTexDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        osdTexDesc.SampleDesc.Count = 1;
        osdTexDesc.Usage = D3D11_USAGE_DEFAULT;
        osdTexDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> osdTargetTex;
        ComPtr<ID3D11RenderTargetView> osdTargetRtv;
        if (FAILED(device->CreateTexture2D(&osdTexDesc, nullptr, &osdTargetTex)) || !osdTargetTex ||
            FAILED(device->CreateRenderTargetView(osdTargetTex.Get(), nullptr, &osdTargetRtv)) || !osdTargetRtv)
        {
            std::cerr << "FAIL [TestF] Create OSD target texture\n";
            return 16;
        }
        const float kClearBlue[4] = {0.2f, 0.3f, 0.5f, 1.0f};
        immCtx->ClearRenderTargetView(osdTargetRtv.Get(), kClearBlue);

        aco::OsdOverlay osdTest;
        aco::OsdSnapshot snap{};
        snap.xessEnabled = true;
        snap.xessActive = true;
        snap.qualityName = "UltraQualityPlus";
        snap.backendTag = "DX11";
        snap.proxyActive = true;
        snap.xellAvailable = true;
        snap.xellEnabled = true;
        snap.xellLatencyMs = 18.5f;
        snap.fgAvailable = true;
        snap.fgEnabled = true;
        snap.fgActive = true;
        snap.fgMultiplier = 2;
        snap.fps = 50.0f;
        snap.frameMs = 20.0f;
        snap.outFps = 100.0f;
        snap.outFrameMs = 10.0f;
        snap.inputWidth = 1480;
        snap.inputHeight = 832;
        snap.outputWidth = 1920;
        snap.outputHeight = 1080;
        const bool osdOk = [&]() {
            aco::ScopedHookBypass bypass;
            return osdTest.RenderToTexture(immCtx.Get(), osdTargetTex.Get(), snap, 2);
        }();

        D3D11_TEXTURE2D_DESC stgDesc = osdTexDesc;
        stgDesc.Usage = D3D11_USAGE_STAGING;
        stgDesc.BindFlags = 0;
        stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> osdStage;
        uint32_t osdLitPixels = 0;
        uint32_t osdDarkPanelPixels = 0;
        std::array<uint8_t, 4> pxOut{}, pxIn{};
        const HRESULT stgHr = device->CreateTexture2D(&stgDesc, nullptr, &osdStage);
        HRESULT mapHr = E_FAIL;
        if (SUCCEEDED(stgHr) && osdStage)
        {
            immCtx->CopyResource(osdStage.Get(), osdTargetTex.Get());
            immCtx->Flush();
            D3D11_MAPPED_SUBRESOURCE mapped{};
            mapHr = immCtx->Map(osdStage.Get(), 0, D3D11_MAP_READ, 0, &mapped);
            if (SUCCEEDED(mapHr) && mapped.pData)
            {
                const auto* base = static_cast<const uint8_t*>(mapped.pData);
                const uint8_t* pOut = base + static_cast<size_t>(4) * mapped.RowPitch + 4 * 4;
                const uint8_t* pIn = base + static_cast<size_t>(20) * mapped.RowPitch + 20 * 4;
                pxOut = {pOut[0], pOut[1], pOut[2], pOut[3]};
                pxIn = {pIn[0], pIn[1], pIn[2], pIn[3]};
                for (UINT y = 16; y < 120; ++y)
                {
                    const uint8_t* row = base + static_cast<size_t>(y) * mapped.RowPitch;
                    for (UINT x = 16; x < 480; ++x)
                    {
                        const uint8_t r8 = row[x * 4 + 0];
                        const uint8_t g8 = row[x * 4 + 1];
                        const uint8_t b8 = row[x * 4 + 2];
                        if (r8 < 35 && g8 < 45 && b8 < 60)
                            ++osdDarkPanelPixels;
                        if (g8 > 180 || (r8 > 180 && g8 > 180 && b8 > 180))
                            ++osdLitPixels;
                    }
                }
                immCtx->Unmap(osdStage.Get(), 0);
            }
        }
        osdTest.Reset();

        aco::SetLogLevel(aco::LogLevel::Debug);
        aco::RefreshTelemetryFlagForTest();

        std::cout << "check[LogLevelOffRuntime] mapHits128Delta=" << mapHits128OffDelta
                  << " drawIndDelta=" << drawIndDelta
                  << " osdOk=" << (osdOk ? 1 : 0)
                  << " osdDarkPanel=" << osdDarkPanelPixels
                  << " osdLitPixels=" << osdLitPixels
                  << " pxOut=(" << +pxOut[0] << ',' << +pxOut[1] << ',' << +pxOut[2] << ',' << +pxOut[3] << ")"
                  << " pxIn=(" << +pxIn[0] << ',' << +pxIn[1] << ',' << +pxIn[2] << ',' << +pxIn[3] << ")"
                  << " stgHr=" << aco::FormatHResult(stgHr)
                  << " mapHr=" << aco::FormatHResult(mapHr)
                  << " devRemoved=" << aco::FormatHResult(device->GetDeviceRemovedReason()) << '\n';
        if (mapHits128OffDelta != 0 || drawIndDelta < 5 || !osdOk || osdDarkPanelPixels < 500 || osdLitPixels < 100)
        {
            std::cerr << "FAIL [TestF] LogLevel=off runtime check failed\n";
            aco::ShutdownRuntimeHooks(false);
            return 16;
        }
    }

    const aco::HookRuntimeStats stats = aco::GetHookRuntimeStats();
    std::cout << "stats primaryConfirmed=" << stats.primaryDeviceConfirmed
              << " temporalShaders=" << stats.temporalShadersCreated
              << " uiCompShaders=" << stats.uiCompShadersCreated
              << " outlineShaders=" << stats.outlineShadersCreated
              << " outlineDraws=" << stats.outlineDrawsRedirected
              << " outlineComposites=" << stats.outlineCompositesExecuted
              << " psBound=" << stats.temporalPsBoundCount
              << " drawSeen=" << stats.temporalDrawSeenCount
              << " skipped=" << stats.captureSkippedCount
              << " captured=" << stats.taaCapturedCount
              << " executed=" << stats.taaExecutedCount
              << " xessExecuted=" << stats.xessExecutedCount
              << " uiCompSwaps=" << stats.uiCompSwaps
              << " uiSwapsF6OffDelta=" << (uiCompSwapsAfterF6Off - uiCompSwapsAfterTrueUpscale)
              << " uiSwapsF6OnDelta=" << (uiCompSwapsAfterF6On - uiCompSwapsAfterF6Off)
              << " uiSwapsF7Delta=" << (uiCompSwapsAfterF7 - uiCompSwapsAfterF6On)
              << " offMode3DrawDelta=" << offDelta
              << " swIgnored=" << stats.softwareDevicesIgnored
              << " secIgnored=" << stats.secondaryDevicesIgnored
              << " map2000Ms=" << stressMs
              << " mvVizCenterRGB=(" << static_cast<unsigned>(r) << ','
              << static_cast<unsigned>(g) << ',' << static_cast<unsigned>(b) << ")"
              << " bbUpscaleSceneRGB=(" << static_cast<unsigned>(bbSceneCenterRGB[0]) << ','
              << static_cast<unsigned>(bbSceneCenterRGB[1]) << ',' << static_cast<unsigned>(bbSceneCenterRGB[2]) << ")"
              << " bbF6OffRGB=(" << static_cast<unsigned>(bbF6OffCenterRGB[0]) << ','
              << static_cast<unsigned>(bbF6OffCenterRGB[1]) << ',' << static_cast<unsigned>(bbF6OffCenterRGB[2]) << ")"
              << " bbF6OnAgainRGB=(" << static_cast<unsigned>(bbF6OnAgainCenterRGB[0]) << ','
              << static_cast<unsigned>(bbF6OnAgainCenterRGB[1]) << ',' << static_cast<unsigned>(bbF6OnAgainCenterRGB[2]) << ")"
              << " bbUpscaleHudRGB=(" << static_cast<unsigned>(bbHudCornerRGB[0]) << ','
              << static_cast<unsigned>(bbHudCornerRGB[1]) << ',' << static_cast<unsigned>(bbHudCornerRGB[2]) << ")\n";

    aco::ShutdownRuntimeHooks(false);

    const bool upscaleSceneOk =
        (bbSceneCenterRGB[0] < 100 && bbSceneCenterRGB[1] > 160 && bbSceneCenterRGB[2] > 140);
    const bool f6OnAgainOk =
        (bbF6OnAgainCenterRGB[0] < 100 && bbF6OnAgainCenterRGB[1] > 160 && bbF6OnAgainCenterRGB[2] > 140);
    const bool f6OffNoStuckSwap = (uiCompSwapsAfterF6Off == uiCompSwapsAfterTrueUpscale);
    const bool f6OnResumed = (uiCompSwapsAfterF6On > uiCompSwapsAfterF6Off);
    const bool upscaleHudOk =
        (bbHudCornerRGB[0] > 240 && bbHudCornerRGB[1] > 240 && bbHudCornerRGB[2] > 240);

    if (stats.primaryDeviceConfirmed != 1 ||
        stats.temporalShadersCreated < 1 ||
        stats.uiCompShadersCreated < 1 ||
        stats.outlineShadersCreated < 1 ||
        stats.outlineDrawsRedirected != 4 ||
        stats.outlineCompositesExecuted != 3 ||
        stats.temporalPsBoundCount < 2 ||
        stats.temporalDrawSeenCount < 2 ||
        stats.taaCapturedCount < 5 ||
        stats.taaExecutedCount < 6 ||
        stats.xessExecutedCount < 4 ||
        uiCompSwapsAfterTrueUpscale < 2 ||
        !f6OffNoStuckSwap ||
        !f6OnResumed ||
        !f6OnAgainOk ||
        uiCompSwapsAfterF7 != uiCompSwapsAfterF6On ||
        offDelta != 1 ||
        !upscaleSceneOk ||
        !upscaleHudOk ||
        stats.softwareDevicesIgnored < 1 ||
        stats.secondaryDevicesIgnored < 1 ||
        (r == 0 && g == 0 && b == 0))
    {
        std::cerr << "hook-resilience-smoke FAILED (offMode3DrawDelta=" << offDelta
                  << " uiSwaps=" << uiCompSwapsAfterTrueUpscale
                  << " f6OffDelta=" << (uiCompSwapsAfterF6Off - uiCompSwapsAfterTrueUpscale)
                  << " f6OnDelta=" << (uiCompSwapsAfterF6On - uiCompSwapsAfterF6Off)
                  << " f7Delta=" << (uiCompSwapsAfterF7 - uiCompSwapsAfterF6On)
                  << " upscaleSceneOk=" << upscaleSceneOk
                  << " f6OnAgainOk=" << f6OnAgainOk
                  << " upscaleHudOk=" << upscaleHudOk << ")\n";
        return 13;
    }

    std::cout << "hook-resilience-smoke PASSED\n";
    return 0;
}
