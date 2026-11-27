#include "config.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <sstream>
#include <string>
#include <vector>

namespace aco
{
namespace
{
std::wstring ReadIniString(
    const wchar_t* path, const wchar_t* section, const wchar_t* key, const wchar_t* fallback)
{
    std::array<wchar_t, 256> buffer{};
    GetPrivateProfileStringW(
        section, key, fallback, buffer.data(), static_cast<DWORD>(buffer.size()), path);
    return std::wstring(buffer.data());
}

std::wstring ToLower(std::wstring text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(std::towlower(c));
    });
    return text;
}

bool AsciiEqualsIgnoreCase(const char* a, size_t aLen, const char* b)
{
    const size_t bLen = std::strlen(b);
    if (aLen != bLen)
        return false;
    for (size_t i = 0; i < aLen; ++i)
    {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i])))
        {
            return false;
        }
    }
    return true;
}

bool ParseAsciiFloat(const char* text, size_t len, float& outValue)
{
    size_t i = 0;
    while (i < len && (text[i] == ' ' || text[i] == '\t'))
        ++i;
    if (i >= len)
        return false;

    bool neg = false;
    if (text[i] == '-')
    {
        neg = true;
        ++i;
    }
    else if (text[i] == '+')
    {
        ++i;
    }

    bool anyDigit = false;
    double value = 0.0;
    while (i < len && text[i] >= '0' && text[i] <= '9')
    {
        anyDigit = true;
        value = value * 10.0 + static_cast<double>(text[i] - '0');
        ++i;
    }
    if (i < len && text[i] == '.')
    {
        ++i;
        double fracScale = 0.1;
        while (i < len && text[i] >= '0' && text[i] <= '9')
        {
            anyDigit = true;
            value += static_cast<double>(text[i] - '0') * fracScale;
            fracScale *= 0.1;
            ++i;
        }
    }
    if (!anyDigit)
        return false;
    outValue = static_cast<float>(neg ? -value : value);
    return true;
}

float NormalizeGamePixelDensity(float raw)
{
    if (!(raw > 0.0f))
        return 0.0f;
    return std::clamp(raw, 0.50f, 1.00f);
}

std::string FormatPixelDensity5(float density)
{
    const float clamped = std::clamp(density, 0.50f, 1.00f);
    const uint32_t scaled = static_cast<uint32_t>(std::lround(static_cast<double>(clamped) * 100000.0));
    const uint32_t whole = scaled / 100000u;
    const uint32_t frac = scaled % 100000u;
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%u.%05u", whole, frac);
    return std::string(buf);
}

bool ReadFileAllBytes(const std::wstring& path, std::string& outBytes)
{
    outBytes.clear();
    HANDLE file = CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;

    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(file, &fileSize) || fileSize.QuadPart <= 0 || fileSize.QuadPart > 4 * 1024 * 1024)
    {
        CloseHandle(file);
        return false;
    }

    const size_t total = static_cast<size_t>(fileSize.QuadPart);
    outBytes.resize(total);
    size_t offset = 0;
    while (offset < total)
    {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(total - offset, 65536u));
        DWORD readNow = 0;
        if (!ReadFile(file, outBytes.data() + offset, chunk, &readNow, nullptr))
        {
            CloseHandle(file);
            outBytes.clear();
            return false;
        }
        if (readNow == 0)
            break;
        offset += readNow;
    }
    CloseHandle(file);
    outBytes.resize(offset);
    return !outBytes.empty();
}

bool WriteFileAllBytesInPlace(const std::wstring& path, const void* data, size_t size)
{
    HANDLE file = CreateFileW(
        path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;

    const auto* bytes = static_cast<const uint8_t*>(data);
    size_t offset = 0;
    bool ok = true;
    while (offset < size)
    {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(size - offset, 65536u));
        DWORD written = 0;
        if (!WriteFile(file, bytes + offset, chunk, &written, nullptr) || written == 0)
        {
            ok = false;
            break;
        }
        offset += written;
    }
    if (ok)
        ok = (SetEndOfFile(file) != FALSE);
    CloseHandle(file);
    return ok;
}

bool FileExistsRegular(const std::wstring& path)
{
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring GetEnvVarSafe(const wchar_t* name)
{
    std::array<wchar_t, 512> stackBuf{};
    DWORD n = GetEnvironmentVariableW(name, stackBuf.data(), static_cast<DWORD>(stackBuf.size()));
    if (n == 0)
        return {};
    if (n < stackBuf.size())
        return std::wstring(stackBuf.data(), n);

    std::wstring dynamicBuf(n, L'\0');
    const DWORD n2 = GetEnvironmentVariableW(name, dynamicBuf.data(), n);
    if (n2 == 0 || n2 >= n)
        return {};
    dynamicBuf.resize(n2);
    return dynamicBuf;
}

std::wstring ExpandEnvTokensSafe(const std::wstring& input, const std::wstring& userProfile)
{
    std::wstring out;
    out.reserve(input.size() + 64);
    size_t pos = 0;
    while (pos < input.size())
    {
        const size_t open = input.find(L'%', pos);
        if (open == std::wstring::npos)
        {
            out.append(input, pos, std::wstring::npos);
            break;
        }
        out.append(input, pos, open - pos);
        const size_t close = input.find(L'%', open + 1);
        if (close == std::wstring::npos)
        {
            out.append(input, open, std::wstring::npos);
            break;
        }
        const std::wstring varName = input.substr(open + 1, close - open - 1);
        if (!varName.empty())
        {
            std::wstring replacement;
            if (ToLower(varName) == L"userprofile" && !userProfile.empty())
                replacement = userProfile;
            else
                replacement = GetEnvVarSafe(varName.c_str());

            if (!replacement.empty())
                out.append(replacement);
            else
                out.append(input, open, close - open + 1);
        }
        else
        {
            out.push_back(L'%');
        }
        pos = close + 1;
    }
    return out;
}

// Loader-lock-safe registry query for redirected Documents folder (e.g. D:\Documents or OneDrive):
// resolves RegOpenKeyExW/RegQueryValueExW/RegCloseKey ONLY from already-loaded modules via
// GetModuleHandleW (never LoadLibrary, zero new static DLL imports).
std::wstring ResolveDocumentsDirFromRegistrySafe(const std::wstring& userProfile)
{
    using RegOpenKeyExWFn = LSTATUS(WINAPI*)(HKEY, LPCWSTR, DWORD, REGSAM, PHKEY);
    using RegQueryValueExWFn = LSTATUS(WINAPI*)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
    using RegCloseKeyFn = LSTATUS(WINAPI*)(HKEY);

    RegOpenKeyExWFn pRegOpenKeyExW = nullptr;
    RegQueryValueExWFn pRegQueryValueExW = nullptr;
    RegCloseKeyFn pRegCloseKey = nullptr;

    constexpr const wchar_t* kRegModules[] = {L"kernel32.dll", L"kernelbase.dll", L"advapi32.dll"};
    for (const wchar_t* modName : kRegModules)
    {
        HMODULE mod = GetModuleHandleW(modName);
        if (!mod)
            continue;
        auto openFn = reinterpret_cast<RegOpenKeyExWFn>(GetProcAddress(mod, "RegOpenKeyExW"));
        auto queryFn = reinterpret_cast<RegQueryValueExWFn>(GetProcAddress(mod, "RegQueryValueExW"));
        auto closeFn = reinterpret_cast<RegCloseKeyFn>(GetProcAddress(mod, "RegCloseKey"));
        if (openFn && queryFn && closeFn)
        {
            pRegOpenKeyExW = openFn;
            pRegQueryValueExW = queryFn;
            pRegCloseKey = closeFn;
            break;
        }
    }
    if (!pRegOpenKeyExW || !pRegQueryValueExW || !pRegCloseKey)
        return {};

    HKEY hKey{};
    if (pRegOpenKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders",
            0,
            KEY_QUERY_VALUE,
            &hKey) != ERROR_SUCCESS ||
        !hKey)
    {
        return {};
    }

    std::array<wchar_t, 512> rawBuf{};
    DWORD type = 0;
    DWORD byteSize = static_cast<DWORD>((rawBuf.size() - 1) * sizeof(wchar_t));
    const LSTATUS status = pRegQueryValueExW(
        hKey, L"Personal", nullptr, &type, reinterpret_cast<LPBYTE>(rawBuf.data()), &byteSize);
    pRegCloseKey(hKey);

    if (status != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || byteSize < sizeof(wchar_t))
        return {};

    size_t wcharCount = byteSize / sizeof(wchar_t);
    if (wcharCount >= rawBuf.size())
        wcharCount = rawBuf.size() - 1;
    rawBuf[wcharCount] = L'\0';
    while (wcharCount > 0 && rawBuf[wcharCount - 1] == L'\0')
        --wcharCount;
    if (wcharCount == 0)
        return {};

    std::wstring resolved(rawBuf.data(), wcharCount);
    if (resolved.find(L'%') != std::wstring::npos)
        resolved = ExpandEnvTokensSafe(resolved, userProfile);
    return resolved;
}

float ReadIniFloat(const wchar_t* path, const wchar_t* section, const wchar_t* key, float fallback)
{
    const std::wstring value = ReadIniString(path, section, key, L"");
    if (value.empty())
        return fallback;
    wchar_t* end{};
    const float parsed = std::wcstof(value.c_str(), &end);
    if (!end || end == value.c_str())
        return fallback;
    return parsed;
}

bool ReadIniBoolWithFallbackKey(
    const wchar_t* path,
    const wchar_t* section,
    const wchar_t* primaryKey,
    const wchar_t* fallbackKey,
    bool defaultValue)
{
    const std::wstring primary = ReadIniString(path, section, primaryKey, L"");
    if (!primary.empty())
        return GetPrivateProfileIntW(section, primaryKey, defaultValue ? 1 : 0, path) != 0;
    if (fallbackKey)
    {
        const std::wstring fallback = ReadIniString(path, section, fallbackKey, L"");
        if (!fallback.empty())
            return GetPrivateProfileIntW(section, fallbackKey, defaultValue ? 1 : 0, path) != 0;
    }
    return defaultValue;
}

uint32_t ReadHotkey(
    const wchar_t* path, const wchar_t* section, const wchar_t* key, uint32_t fallback)
{
    const UINT value = GetPrivateProfileIntW(section, key, fallback, path);
    if (value <= 255)
        return value; // 0 = explicitly disabled, 1..255 = Win32 virtual-key code
    return fallback;
}

LogLevel ParseLogLevel(const std::wstring& value)
{
    const std::wstring lower = ToLower(value);
    if (lower == L"off" || lower == L"none" || lower == L"4")
        return LogLevel::Off;
    if (lower == L"debug" || lower == L"0")
        return LogLevel::Debug;
    if (lower == L"info" || lower == L"1")
        return LogLevel::Info;
    if (lower == L"warn" || lower == L"warning" || lower == L"2")
        return LogLevel::Warn;
    if (lower == L"error" || lower == L"3")
        return LogLevel::Error;
    return LogLevel::Off;
}

DepthConventionMode ParseDepthConvention(const std::wstring& value)
{
    const std::wstring lower = ToLower(value);
    if (lower == L"standard" || lower == L"normal" || lower == L"1")
        return DepthConventionMode::Standard;
    if (lower == L"inverted" || lower == L"reversed" || lower == L"reversed-z" || lower == L"2")
        return DepthConventionMode::Inverted;
    return DepthConventionMode::Auto;
}

MotionDilationMode ParseMotionDilation(uint32_t raw)
{
    if (raw == 1)
        return MotionDilationMode::Nearest3x3;
    if (raw == 2)
        return MotionDilationMode::OdysseyTaa;
    return MotionDilationMode::RawCenter;
}

XeSSQualityMode ParseXeSSQualityMode(const std::wstring& value)
{
    const std::wstring lower = ToLower(value);
    if (lower == L"nativeaa" || lower == L"native_aa" || lower == L"aa" || lower == L"dlaa" ||
        lower == L"106")
    {
        return XeSSQualityMode::NativeAA;
    }
    if (lower == L"ultraqualityplus" || lower == L"ultra_quality_plus" || lower == L"uq+" ||
        lower == L"105")
    {
        return XeSSQualityMode::UltraQualityPlus;
    }
    if (lower == L"ultraquality" || lower == L"ultra_quality" || lower == L"uq" || lower == L"104")
        return XeSSQualityMode::UltraQuality;
    if (lower == L"quality" || lower == L"103")
        return XeSSQualityMode::Quality;
    if (lower == L"balanced" || lower == L"102")
        return XeSSQualityMode::Balanced;
    if (lower == L"performance" || lower == L"101")
        return XeSSQualityMode::Performance;
    if (lower == L"ultraperformance" || lower == L"ultra_performance" || lower == L"100")
        return XeSSQualityMode::UltraPerformance;
    return XeSSQualityMode::Auto;
}

XeSSBackendMode ParseXeSSBackendMode(const std::wstring& value)
{
    const std::wstring lower = ToLower(value);
    if (lower == L"d3d11" || lower == L"dx11" || lower == L"1")
        return XeSSBackendMode::D3D11;
    if (lower == L"d3d12" || lower == L"dx12" || lower == L"2")
        return XeSSBackendMode::D3D12;
    return XeSSBackendMode::Auto;
}

XeSSSdkLogLevel ParseXeSSSdkLogLevel(const std::wstring& value)
{
    const std::wstring lower = ToLower(value);
    if (lower == L"debug" || lower == L"0")
        return XeSSSdkLogLevel::Debug;
    if (lower == L"warn" || lower == L"warning" || lower == L"2")
        return XeSSSdkLogLevel::Warning;
    return XeSSSdkLogLevel::Info;
}

CpuAffinityMode ParseCpuAffinityMode(const std::wstring& value)
{
    const std::wstring lower = ToLower(value);
    if (lower == L"off" || lower == L"none" || lower == L"0")
        return CpuAffinityMode::Off;
    if (lower == L"process-pcores" || lower == L"process_pcores" || lower == L"process" || lower == L"2")
        return CpuAffinityMode::ProcessPCores;
    return CpuAffinityMode::RenderPCores;
}

ProcessPriorityMode ParseProcessPriorityMode(const std::wstring& value)
{
    const std::wstring lower = ToLower(value);
    if (lower == L"normal" || lower == L"0")
        return ProcessPriorityMode::Normal;
    if (lower == L"high" || lower == L"2")
        return ProcessPriorityMode::High;
    return ProcessPriorityMode::AboveNormal;
}

XeSSFGUiMode ParseXeSSFGUiMode(const std::wstring& value)
{
    const std::wstring lower = ToLower(value);
    if (lower == L"none" || lower == L"off" || lower == L"2")
        return XeSSFGUiMode::None;
    if (lower == L"ui_texture" || lower == L"uitexture" || lower == L"ui" || lower == L"1")
        return XeSSFGUiMode::UiTexture;
    if (lower == L"backbuffer_hudless_uitexture" || lower == L"bb_hudless_ui" || lower == L"3")
        return XeSSFGUiMode::BackBufferHudlessUiTexture;
    return XeSSFGUiMode::Auto;
}

XeSSFGDebugFeature ParseXeSSFGDebugFeature(const std::wstring& value)
{
    const std::wstring lower = ToLower(value);
    if (lower == L"show_only_interp" || lower == L"show_only_interpolation" || lower == L"only_interp" || lower == L"1")
        return XeSSFGDebugFeature::ShowOnlyInterp;
    if (lower == L"tag_interp" || lower == L"tag_interpolated" || lower == L"tag_interpolated_frames" || lower == L"tag" || lower == L"2")
        return XeSSFGDebugFeature::TagInterp;
    return XeSSFGDebugFeature::None;
}

XeSSFGResourceValidity ParseXeSSFGResourceValidity(const std::wstring& value)
{
    const std::wstring lower = ToLower(value);
    if (lower == L"only_now" || lower == L"onlynow" || lower == L"rv_only_now" || lower == L"1")
        return XeSSFGResourceValidity::OnlyNow;
    return XeSSFGResourceValidity::UntilNextPresent;
}

bool PatchUtf16LePixelDensity(
    const std::wstring& gameIniPath,
    const std::string& rawBytes,
    const std::string& formatted,
    GameIniPatchResult& result)
{
    const size_t charCount = rawBytes.size() / 2;
    std::vector<uint16_t> chars(charCount);
    std::memcpy(chars.data(), rawBytes.data(), charCount * sizeof(uint16_t));

    size_t pos = 1; // Skip 0xFEFF BOM
    while (pos < charCount)
    {
        size_t lineStart = pos;
        size_t lineEnd = lineStart;
        while (lineEnd < charCount && chars[lineEnd] != L'\r' && chars[lineEnd] != L'\n')
            ++lineEnd;
        size_t nextPos = lineEnd;
        if (nextPos < charCount && chars[nextPos] == L'\r')
            ++nextPos;
        if (nextPos < charCount && chars[nextPos] == L'\n')
            ++nextPos;

        size_t p = lineStart;
        while (p < lineEnd && (chars[p] == L' ' || chars[p] == L'\t'))
            ++p;
        if (p < lineEnd && chars[p] != L';' && chars[p] != L'#' && chars[p] != L'[')
        {
            size_t eq = p;
            while (eq < lineEnd && chars[eq] != L'=')
                ++eq;
            if (eq < lineEnd)
            {
                size_t keyEnd = eq;
                while (keyEnd > p && (chars[keyEnd - 1] == L' ' || chars[keyEnd - 1] == L'\t'))
                    --keyEnd;
                constexpr const char kTargetKey[] = "PixelDensity";
                const size_t targetKeyLen = sizeof(kTargetKey) - 1;
                bool keyMatch = (keyEnd - p == targetKeyLen);
                for (size_t i = 0; keyMatch && i < targetKeyLen; ++i)
                {
                    const uint16_t ch = chars[p + i];
                    if (ch > 0x7Fu ||
                        std::tolower(static_cast<unsigned char>(ch)) !=
                            std::tolower(static_cast<unsigned char>(kTargetKey[i])))
                    {
                        keyMatch = false;
                    }
                }
                if (keyMatch)
                {
                    result.keyFound = true;
                    size_t valStart = eq + 1;
                    while (valStart < lineEnd && (chars[valStart] == L' ' || chars[valStart] == L'\t'))
                        ++valStart;
                    size_t commentPos = valStart;
                    while (commentPos < lineEnd && chars[commentPos] != L';' && chars[commentPos] != L'#')
                        ++commentPos;
                    size_t valEnd = commentPos;
                    while (valEnd > valStart && (chars[valEnd - 1] == L' ' || chars[valEnd - 1] == L'\t'))
                        --valEnd;

                    result.oldValue.clear();
                    for (size_t i = valStart; i < valEnd; ++i)
                        result.oldValue.push_back(chars[i] < 0x80u ? static_cast<char>(chars[i]) : '?');
                    result.newValue = formatted;

                    if (result.oldValue == formatted)
                    {
                        result.alreadyMatched = true;
                        result.modified = false;
                        return true;
                    }

                    std::vector<uint16_t> updated;
                    updated.reserve(charCount - (valEnd - valStart) + formatted.size());
                    updated.insert(updated.end(), chars.begin(), chars.begin() + static_cast<ptrdiff_t>(valStart));
                    for (char c : formatted)
                        updated.push_back(static_cast<uint16_t>(static_cast<unsigned char>(c)));
                    updated.insert(updated.end(), chars.begin() + static_cast<ptrdiff_t>(valEnd), chars.end());
                    result.modified = WriteFileAllBytesInPlace(
                        gameIniPath, updated.data(), updated.size() * sizeof(uint16_t));
                    return result.modified;
                }
            }
        }
        pos = nextPos;
    }
    return false;
}
} // namespace

float ResolveAutoMipBias(float gamePixelDensity)
{
    if (!std::isfinite(gamePixelDensity) || gamePixelDensity <= 0.0f || gamePixelDensity >= 0.9999f)
        return 0.0f;
    return std::clamp(std::log2(gamePixelDensity), -4.0f, 0.0f);
}

ModConfig LoadModConfig(const std::wstring& iniPath)
{
    ModConfig cfg{};
    const wchar_t* path = iniPath.c_str();

    cfg.enable = GetPrivateProfileIntW(L"General", L"Enable", 1, path) != 0;
    cfg.logLevel = ParseLogLevel(ReadIniString(path, L"General", L"LogLevel", L"off"));
    cfg.logTaaProbeFrames = std::clamp<uint32_t>(
        GetPrivateProfileIntW(L"General", L"LogTaaProbeFrames", 3, path), 0u, 64u);
    cfg.logJitterFrames = std::clamp<uint32_t>(
        GetPrivateProfileIntW(L"General", L"LogJitterFrames", 16, path), 0u, 128u);
    cfg.enableDxbcReflection =
        GetPrivateProfileIntW(L"General", L"EnableDxbcReflection", 0, path) != 0;
    cfg.dumpUiCompShaders =
        GetPrivateProfileIntW(L"General", L"DumpUiCompShaders", 0, path) != 0;
    cfg.enableMotionAlphaProbe =
        GetPrivateProfileIntW(L"General", L"EnableMotionAlphaProbe", 0, path) != 0;

    cfg.hotkeyToggleXeSSSR = ReadHotkey(path, L"Hotkeys", L"ToggleXeSSSR", VK_F6);
    cfg.hotkeyCycleDebugView = ReadHotkey(path, L"Hotkeys", L"CycleDebugView", 0);
    cfg.hotkeyToggleXeSSFG = ReadHotkey(path, L"Hotkeys", L"ToggleXeSSFG", VK_F8);
    cfg.hotkeyToggleXeLL = ReadHotkey(path, L"Hotkeys", L"ToggleXeLL", VK_F11);

    cfg.motionDilationMode = ParseMotionDilation(
        GetPrivateProfileIntW(L"MotionDepth", L"MotionDilationMode", 0, path));
    cfg.depthConvention = ParseDepthConvention(
        ReadIniString(path, L"MotionDepth", L"DepthConvention", L"auto"));
    cfg.debugMvScalePixels = std::clamp(
        ReadIniFloat(path, L"MotionDepth", L"DebugMvScalePixels", 16.0f), 0.5f, 256.0f);

    cfg.xessSrEnabledByDefault = ReadIniBoolWithFallbackKey(
        path, L"XeSSSR", L"EnabledByDefault", L"Enable", true);
    cfg.xessSrEnableTrueUpscale =
        GetPrivateProfileIntW(L"XeSSSR", L"EnableTrueUpscale", 1, path) != 0;
    cfg.xessSrBackend = ParseXeSSBackendMode(
        ReadIniString(path, L"XeSSSR", L"Backend", L"auto"));

    std::wstring qualityStr = ReadIniString(path, L"XeSSSR", L"QualitySetting", L"");
    if (qualityStr.empty())
        qualityStr = ReadIniString(path, L"XeSSSR", L"Quality", L"Auto");
    cfg.xessSrQuality = ParseXeSSQualityMode(qualityStr);

    cfg.xessSrUseResponsiveMask =
        GetPrivateProfileIntW(L"XeSSSR", L"UseResponsiveMask", 1, path) != 0;
    cfg.xessSrMaxResponsiveMaskValue = std::clamp(
        ReadIniFloat(path, L"XeSSSR", L"MaxResponsiveMaskValue", 0.8f), 0.0f, 1.0f);
    cfg.xessSrSkipGameTaa =
        GetPrivateProfileIntW(L"XeSSSR", L"SkipGameTaa", 1, path) != 0;
    cfg.xessSrPreservePostTaaOverlays =
        GetPrivateProfileIntW(L"XeSSSR", L"PreservePostTaaOverlays", 1, path) != 0;
    cfg.xessSrCpuTrackCameraCb2 =
        GetPrivateProfileIntW(L"XeSSSR", L"CpuTrackCameraCb2", 0, path) != 0;
    cfg.xessSrSdkLogLevel = ParseXeSSSdkLogLevel(
        ReadIniString(path, L"XeSSSR", L"SdkLogLevel", L"warning"));
    cfg.xessSrD3D12ComputeQueue =
        GetPrivateProfileIntW(L"XeSSSR", L"D3D12ComputeQueue", 0, path) != 0;
    cfg.xessSrSharpness = std::clamp(
        ReadIniFloat(path, L"XeSSSR", L"Sharpness", 0.0f), 0.0f, 1.0f);
    cfg.xessSrGamePixelDensity = NormalizeGamePixelDensity(
        ReadIniFloat(path, L"XeSSSR", L"GamePixelDensity", 0.771f));
    {
        const std::wstring mipBiasStr = ReadIniString(path, L"XeSSSR", L"MipBias", L"auto");
        const std::wstring mipLower = ToLower(mipBiasStr);
        if (mipLower.empty() || mipLower == L"auto")
        {
            cfg.xessSrMipBiasAuto = true;
            cfg.xessSrMipBias = ResolveAutoMipBias(cfg.xessSrGamePixelDensity);
        }
        else
        {
            wchar_t* end{};
            const float parsed = std::wcstof(mipBiasStr.c_str(), &end);
            if (end && end != mipBiasStr.c_str() && std::isfinite(parsed))
            {
                cfg.xessSrMipBiasAuto = false;
                cfg.xessSrMipBias = std::clamp(parsed, -4.0f, 4.0f);
            }
            else
            {
                cfg.xessSrMipBiasAuto = true;
                cfg.xessSrMipBias = ResolveAutoMipBias(cfg.xessSrGamePixelDensity);
            }
        }
    }
    cfg.xessSrJitterScaleX = std::clamp(
        ReadIniFloat(path, L"XeSSSR", L"JitterScaleX", 1.0f), -2.0f, 2.0f);
    cfg.xessSrJitterScaleY = std::clamp(
        ReadIniFloat(path, L"XeSSSR", L"JitterScaleY", 1.0f), -2.0f, 2.0f);

    cfg.overlayShowOsd = GetPrivateProfileIntW(L"Overlay", L"ShowOsd", 1, path) != 0;
    cfg.hotkeyToggleOsd = ReadHotkey(path, L"Overlay", L"ToggleOsd", VK_F10);
    cfg.overlayScale = std::clamp<uint32_t>(
        GetPrivateProfileIntW(L"Overlay", L"Scale", 2, path), 1u, 3u);

    cfg.tweakMaxFrameLatency = std::clamp<uint32_t>(
        GetPrivateProfileIntW(L"Tweaks", L"MaxFrameLatency", 1, path), 0u, 3u);
    cfg.tweakForceFlipModel =
        GetPrivateProfileIntW(L"Tweaks", L"ForceFlipModel", 1, path) != 0;

    cfg.cpuTweaksEnable =
        GetPrivateProfileIntW(L"CpuTweaks", L"Enable", 1, path) != 0;
    cfg.cpuAffinityMode = ParseCpuAffinityMode(
        ReadIniString(path, L"CpuTweaks", L"CpuAffinityMode", L"render-pcores"));
    cfg.cpuDisablePowerThrottling =
        GetPrivateProfileIntW(L"CpuTweaks", L"DisablePowerThrottling", 1, path) != 0;
    {
        const UINT rawTimer = GetPrivateProfileIntW(L"CpuTweaks", L"TimerResolutionUs", 500, path);
        cfg.cpuTimerResolutionUs = (rawTimer == 0u) ? 0u : std::clamp<uint32_t>(rawTimer, 500u, 1000u);
    }
    cfg.cpuProcessPriority = ParseProcessPriorityMode(
        ReadIniString(path, L"CpuTweaks", L"ProcessPriority", L"above_normal"));
    cfg.cpuEnableMmcss =
        GetPrivateProfileIntW(L"CpuTweaks", L"EnableMmcss", 1, path) != 0;
    {
        const UINT rawWsMb = GetPrivateProfileIntW(L"CpuTweaks", L"MinWorkingSetMB", 8192, path);
        cfg.cpuMinWorkingSetMb = (rawWsMb == 0u) ? 0u : std::clamp<uint32_t>(rawWsMb, 256u, 65536u);
    }

    cfg.proxySwapChainEnable =
        GetPrivateProfileIntW(L"ProxySwapChain", L"Enable", 1, path) != 0;
    cfg.proxySwapChainBufferCount = std::clamp<uint32_t>(
        GetPrivateProfileIntW(L"ProxySwapChain", L"BufferCount", 3, path), 2u, 4u);
    {
        const UINT rawVramMb = GetPrivateProfileIntW(L"ProxySwapChain", L"ReserveVramMB", 6144, path);
        cfg.proxyReserveVramMb = (rawVramMb == 0u) ? 0u : std::clamp<uint32_t>(rawVramMb, 256u, 32768u);
    }

    cfg.xellEnable = GetPrivateProfileIntW(L"XeLL", L"Enable", 1, path) != 0;
    cfg.xellBoost = GetPrivateProfileIntW(L"XeLL", L"Boost", 1, path) != 0;
    cfg.xellFpsLimit = std::clamp<uint32_t>(
        GetPrivateProfileIntW(L"XeLL", L"FpsLimit", 0, path), 0u, 1000u);

    cfg.xessFgEnabled = GetPrivateProfileIntW(L"XeSSFG", L"Enable", 1, path) != 0;
    cfg.xessFgMultiplier = std::clamp<uint32_t>(
        GetPrivateProfileIntW(L"XeSSFG", L"Multiplier", 2, path), 2u, 4u);
    {
        const UINT rawTarget = GetPrivateProfileIntW(L"XeSSFG", L"TargetOutputFps", 0, path);
        cfg.xessFgTargetOutputFps = (rawTarget == 0u) ? 0u : std::clamp<uint32_t>(rawTarget, 30u, 500u);
    }
    cfg.xessFgUiMode = ParseXeSSFGUiMode(
        ReadIniString(path, L"XeSSFG", L"UiMode", L"auto"));
    cfg.xessFgPassHudlessColor =
        GetPrivateProfileIntW(L"XeSSFG", L"PassHudlessColor", 1, path) != 0;
    cfg.xessFgAutoGammaBypassHudless =
        GetPrivateProfileIntW(L"XeSSFG", L"AutoGammaBypassHudless", 0, path) != 0;
    cfg.xessFgUiComposition =
        GetPrivateProfileIntW(L"XeSSFG", L"UiComposition", 1, path) != 0;
    cfg.xessFgResourceValidity = ParseXeSSFGResourceValidity(
        ReadIniString(path, L"XeSSFG", L"ResourceValidity", L"until_next_present"));
    cfg.xessFgSceneChangeThreshold = std::clamp(
        ReadIniFloat(path, L"XeSSFG", L"SceneChangeThreshold", 0.7f), 0.0f, 1.0f);
    cfg.xessFgDebugFeature = ParseXeSSFGDebugFeature(
        ReadIniString(path, L"XeSSFG", L"DebugFeature", L"none"));
    {
        const UINT rawMenuThresh =
            GetPrivateProfileIntW(L"XeSSFG", L"AutoPauseMenuDrawThreshold", 230, path);
        cfg.xessFgAutoPauseMenuDrawThreshold =
            (rawMenuThresh == 0u) ? 0u : std::clamp<uint32_t>(rawMenuThresh, 10u, 5000u);
    }
    return cfg;
}

bool ReadModIniEarlyPixelDensitySafe(
    const std::wstring& modIniPath, bool& outModEnabled, float& outDensity)
{
    outModEnabled = true;
    outDensity = 0.771f;

    std::string bytes;
    if (!ReadFileAllBytes(modIniPath, bytes))
        return false;

    size_t pos = 0;
    if (bytes.size() >= 3 &&
        static_cast<uint8_t>(bytes[0]) == 0xEF &&
        static_cast<uint8_t>(bytes[1]) == 0xBB &&
        static_cast<uint8_t>(bytes[2]) == 0xBF)
    {
        pos = 3;
    }

    enum class Section : uint8_t { Other, General, XeSSSR };
    Section section = Section::Other;

    while (pos < bytes.size())
    {
        const size_t lineStart = pos;
        size_t lineEnd = lineStart;
        while (lineEnd < bytes.size() && bytes[lineEnd] != '\r' && bytes[lineEnd] != '\n')
            ++lineEnd;
        pos = lineEnd;
        if (pos < bytes.size() && bytes[pos] == '\r')
            ++pos;
        if (pos < bytes.size() && bytes[pos] == '\n')
            ++pos;

        size_t p = lineStart;
        while (p < lineEnd && (bytes[p] == ' ' || bytes[p] == '\t'))
            ++p;
        if (p >= lineEnd || bytes[p] == ';' || bytes[p] == '#')
            continue;

        if (bytes[p] == '[')
        {
            size_t close = p + 1;
            while (close < lineEnd && bytes[close] != ']')
                ++close;
            if (close < lineEnd)
            {
                const char* secPtr = bytes.data() + p + 1;
                const size_t secLen = close - (p + 1);
                if (AsciiEqualsIgnoreCase(secPtr, secLen, "General"))
                    section = Section::General;
                else if (AsciiEqualsIgnoreCase(secPtr, secLen, "XeSSSR"))
                    section = Section::XeSSSR;
                else
                    section = Section::Other;
            }
            continue;
        }

        if (section == Section::Other)
            continue;

        size_t eq = p;
        while (eq < lineEnd && bytes[eq] != '=')
            ++eq;
        if (eq >= lineEnd)
            continue;

        size_t keyEnd = eq;
        while (keyEnd > p && (bytes[keyEnd - 1] == ' ' || bytes[keyEnd - 1] == '\t'))
            --keyEnd;

        size_t valStart = eq + 1;
        while (valStart < lineEnd && (bytes[valStart] == ' ' || bytes[valStart] == '\t'))
            ++valStart;
        size_t valEnd = valStart;
        while (valEnd < lineEnd && bytes[valEnd] != ';' && bytes[valEnd] != '#')
            ++valEnd;
        while (valEnd > valStart && (bytes[valEnd - 1] == ' ' || bytes[valEnd - 1] == '\t'))
            --valEnd;

        if (section == Section::General &&
            AsciiEqualsIgnoreCase(bytes.data() + p, keyEnd - p, "Enable"))
        {
            float v = 1.0f;
            if (ParseAsciiFloat(bytes.data() + valStart, valEnd - valStart, v))
                outModEnabled = (v != 0.0f);
        }
        else if (section == Section::XeSSSR &&
                 AsciiEqualsIgnoreCase(bytes.data() + p, keyEnd - p, "GamePixelDensity"))
        {
            float v = 0.771f;
            if (ParseAsciiFloat(bytes.data() + valStart, valEnd - valStart, v))
                outDensity = NormalizeGamePixelDensity(v);
        }
    }
    return true;
}

GameIniPatchResult PatchGameIniPixelDensityFile(const std::wstring& gameIniPath, float targetDensity)
{
    GameIniPatchResult result{};
    const float normalized = NormalizeGamePixelDensity(targetDensity);
    if (normalized <= 0.0f)
        return result;

    result.attempted = true;
    result.resolvedPath = gameIniPath;

    std::string bytes;
    if (!ReadFileAllBytes(gameIniPath, bytes))
        return result;
    result.fileFound = true;

    const std::string formatted = FormatPixelDensity5(normalized);
    if (bytes.size() >= 2 &&
        static_cast<uint8_t>(bytes[0]) == 0xFF &&
        static_cast<uint8_t>(bytes[1]) == 0xFE &&
        (bytes.size() % 2) == 0)
    {
        PatchUtf16LePixelDensity(gameIniPath, bytes, formatted, result);
        return result;
    }

    size_t pos = 0;
    const bool hasUtf8Bom =
        (bytes.size() >= 3 &&
         static_cast<uint8_t>(bytes[0]) == 0xEF &&
         static_cast<uint8_t>(bytes[1]) == 0xBB &&
         static_cast<uint8_t>(bytes[2]) == 0xBF);
    if (hasUtf8Bom)
        pos = 3;

    while (pos < bytes.size())
    {
        const size_t lineStart = pos;
        size_t lineEnd = lineStart;
        while (lineEnd < bytes.size() && bytes[lineEnd] != '\r' && bytes[lineEnd] != '\n')
            ++lineEnd;
        size_t nextPos = lineEnd;
        if (nextPos < bytes.size() && bytes[nextPos] == '\r')
            ++nextPos;
        if (nextPos < bytes.size() && bytes[nextPos] == '\n')
            ++nextPos;

        size_t p = lineStart;
        while (p < lineEnd && (bytes[p] == ' ' || bytes[p] == '\t'))
            ++p;
        if (p < lineEnd && bytes[p] != ';' && bytes[p] != '#' && bytes[p] != '[')
        {
            size_t eq = p;
            while (eq < lineEnd && bytes[eq] != '=')
                ++eq;
            if (eq < lineEnd)
            {
                size_t keyEnd = eq;
                while (keyEnd > p && (bytes[keyEnd - 1] == ' ' || bytes[keyEnd - 1] == '\t'))
                    --keyEnd;
                if (AsciiEqualsIgnoreCase(bytes.data() + p, keyEnd - p, "PixelDensity"))
                {
                    result.keyFound = true;
                    size_t valStart = eq + 1;
                    while (valStart < lineEnd && (bytes[valStart] == ' ' || bytes[valStart] == '\t'))
                        ++valStart;
                    size_t commentPos = valStart;
                    while (commentPos < lineEnd && bytes[commentPos] != ';' && bytes[commentPos] != '#')
                        ++commentPos;
                    size_t valEnd = commentPos;
                    while (valEnd > valStart && (bytes[valEnd - 1] == ' ' || bytes[valEnd - 1] == '\t'))
                        --valEnd;

                    result.oldValue.assign(bytes.data() + valStart, valEnd - valStart);
                    result.newValue = formatted;
                    if (result.oldValue == formatted)
                    {
                        result.alreadyMatched = true;
                        result.modified = false;
                        return result;
                    }

                    std::string updated;
                    updated.reserve(bytes.size() - (valEnd - valStart) + formatted.size());
                    updated.append(bytes.data(), valStart);
                    updated.append(formatted);
                    updated.append(bytes.data() + valEnd, bytes.size() - valEnd);
                    result.modified = WriteFileAllBytesInPlace(gameIniPath, updated.data(), updated.size());
                    return result;
                }
            }
        }
        pos = nextPos;
    }

    return result;
}

GameIniPatchResult ApplyGamePixelDensityPatch(float targetDensity)
{
    GameIniPatchResult result{};
    const float normalized = NormalizeGamePixelDensity(targetDensity);
    if (normalized <= 0.0f)
        return result;

    result.attempted = true;
    const std::wstring userProfile = GetEnvVarSafe(L"USERPROFILE");
    if (!userProfile.empty())
    {
        std::wstring base = userProfile;
        if (base.back() != L'\\' && base.back() != L'/')
            base += L'\\';

        const std::wstring primaryPath = base + L"Documents\\Assassin's Creed Odyssey\\ACOdyssey.ini";
        if (FileExistsRegular(primaryPath))
            return PatchGameIniPixelDensityFile(primaryPath, normalized);

        const std::wstring oneDrivePath = base + L"OneDrive\\Documents\\Assassin's Creed Odyssey\\ACOdyssey.ini";
        if (FileExistsRegular(oneDrivePath))
            return PatchGameIniPixelDensityFile(oneDrivePath, normalized);
    }

    // Fallback: redirected Documents folder from HKCU\...\User Shell Folders\Personal (loader-lock safe).
    std::wstring regDocs = ResolveDocumentsDirFromRegistrySafe(userProfile);
    if (!regDocs.empty())
    {
        if (regDocs.back() != L'\\' && regDocs.back() != L'/')
            regDocs += L'\\';
        const std::wstring regPath = regDocs + L"Assassin's Creed Odyssey\\ACOdyssey.ini";
        if (FileExistsRegular(regPath))
            return PatchGameIniPixelDensityFile(regPath, normalized);
    }
    return result;
}

void LogGamePixelDensityPatchResult(const GameIniPatchResult& result, float requestedDensity)
{
    if (!result.attempted || !(requestedDensity > 0.0f) ||
        (!IsLogLevelEnabled(LogLevel::Info) && !IsLogLevelEnabled(LogLevel::Warn)))
    {
        return;
    }

    if (result.modified || result.alreadyMatched)
    {
        std::ostringstream msg;
        msg << "GAME_INI_PIXEL_DENSITY_APPLIED path=\"" << Utf8FromWide(result.resolvedPath)
            << "\" old=" << result.oldValue
            << " new=" << result.newValue
            << " status=" << (result.modified ? "updated" : "unchanged");
        LogInfo(msg.str());
    }
    else if (!result.fileFound)
    {
        LogInfo("GAME_INI_PIXEL_DENSITY_SKIPPED reason=ini_not_found");
    }
    else if (!result.keyFound)
    {
        LogWarn("GAME_INI_PIXEL_DENSITY_SKIPPED path=\"" + Utf8FromWide(result.resolvedPath) +
                "\" reason=pixel_density_key_not_found");
    }
    else
    {
        LogWarn("GAME_INI_PIXEL_DENSITY_SKIPPED path=\"" + Utf8FromWide(result.resolvedPath) +
                "\" reason=write_failed");
    }
}

const char* DepthConventionName(DepthConventionMode mode)
{
    switch (mode)
    {
    case DepthConventionMode::Auto: return "auto";
    case DepthConventionMode::Standard: return "standard";
    case DepthConventionMode::Inverted: return "inverted";
    default: return "unknown";
    }
}

const char* MotionDilationName(MotionDilationMode mode)
{
    switch (mode)
    {
    case MotionDilationMode::RawCenter: return "raw-center";
    case MotionDilationMode::Nearest3x3: return "3x3-nearest";
    case MotionDilationMode::OdysseyTaa: return "odyssey-taa";
    default: return "unknown";
    }
}

const char* XeSSQualityModeName(XeSSQualityMode mode)
{
    switch (mode)
    {
    case XeSSQualityMode::Auto: return "Auto";
    case XeSSQualityMode::NativeAA: return "NativeAA";
    case XeSSQualityMode::UltraQualityPlus: return "UltraQualityPlus";
    case XeSSQualityMode::UltraQuality: return "UltraQuality";
    case XeSSQualityMode::Quality: return "Quality";
    case XeSSQualityMode::Balanced: return "Balanced";
    case XeSSQualityMode::Performance: return "Performance";
    case XeSSQualityMode::UltraPerformance: return "UltraPerformance";
    default: return "Auto";
    }
}

const char* XeSSBackendModeName(XeSSBackendMode mode)
{
    switch (mode)
    {
    case XeSSBackendMode::Auto: return "auto";
    case XeSSBackendMode::D3D11: return "d3d11";
    case XeSSBackendMode::D3D12: return "d3d12";
    default: return "auto";
    }
}

const char* XeSSSdkLogLevelName(XeSSSdkLogLevel level)
{
    switch (level)
    {
    case XeSSSdkLogLevel::Warning: return "warning";
    case XeSSSdkLogLevel::Info: return "info";
    case XeSSSdkLogLevel::Debug: return "debug";
    default: return "info";
    }
}

const char* CpuAffinityModeName(CpuAffinityMode mode)
{
    switch (mode)
    {
    case CpuAffinityMode::Off: return "off";
    case CpuAffinityMode::RenderPCores: return "render-pcores";
    case CpuAffinityMode::ProcessPCores: return "process-pcores";
    default: return "render-pcores";
    }
}

const char* ProcessPriorityModeName(ProcessPriorityMode mode)
{
    switch (mode)
    {
    case ProcessPriorityMode::Normal: return "normal";
    case ProcessPriorityMode::AboveNormal: return "above_normal";
    case ProcessPriorityMode::High: return "high";
    default: return "above_normal";
    }
}

const char* XeSSFGUiModeName(XeSSFGUiMode mode)
{
    switch (mode)
    {
    case XeSSFGUiMode::Auto: return "auto";
    case XeSSFGUiMode::UiTexture: return "ui_texture";
    case XeSSFGUiMode::None: return "none";
    case XeSSFGUiMode::BackBufferHudlessUiTexture: return "backbuffer_hudless_uitexture";
    default: return "auto";
    }
}

const char* XeSSFGDebugFeatureName(XeSSFGDebugFeature feature)
{
    switch (feature)
    {
    case XeSSFGDebugFeature::ShowOnlyInterp: return "show_only_interp";
    case XeSSFGDebugFeature::TagInterp: return "tag_interp";
    case XeSSFGDebugFeature::None:
    default: return "none";
    }
}

const char* XeSSFGResourceValidityName(XeSSFGResourceValidity mode)
{
    switch (mode)
    {
    case XeSSFGResourceValidity::OnlyNow: return "only_now";
    case XeSSFGResourceValidity::UntilNextPresent:
    default: return "until_next_present";
    }
}
} // namespace aco
