#include "logger.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <iomanip>
#include <mutex>
#include <sstream>

namespace aco
{
namespace
{
std::mutex g_logMutex;
HANDLE g_logFile = INVALID_HANDLE_VALUE;
std::atomic<bool> g_logFileOpen{false};
std::atomic<uint32_t> g_minLevel{static_cast<uint32_t>(LogLevel::Off)};

const char* LevelTag(LogLevel level)
{
    switch (level)
    {
    case LogLevel::Debug: return "DEBUG";
    case LogLevel::Info: return "INFO";
    case LogLevel::Warn: return "WARN";
    case LogLevel::Error: return "ERROR";
    default: return "LOG";
    }
}
} // namespace

std::wstring GetModuleDirectory(HMODULE module)
{
    std::array<wchar_t, 1024> stackPath{};
    DWORD count = GetModuleFileNameW(module, stackPath.data(), static_cast<DWORD>(stackPath.size()));
    std::wstring result;
    if (count > 0 && count < stackPath.size())
    {
        result.assign(stackPath.data(), count);
    }
    else if (count >= stackPath.size())
    {
        std::wstring dynPath(4096, L'\0');
        while (dynPath.size() <= 32768)
        {
            count = GetModuleFileNameW(module, dynPath.data(), static_cast<DWORD>(dynPath.size()));
            if (count == 0)
                return L".";
            if (count < dynPath.size())
            {
                result.assign(dynPath.data(), count);
                break;
            }
            if (dynPath.size() >= 32768)
                return L".";
            dynPath.resize(dynPath.size() * 2);
        }
    }
    if (result.empty())
        return L".";
    const size_t slash = result.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : result.substr(0, slash);
}

std::wstring SiblingPath(HMODULE module, const wchar_t* filename)
{
    return GetModuleDirectory(module) + L"\\" + (filename ? filename : L"");
}

void InitLogger(const std::wstring& logPath, LogLevel minLevel)
{
    g_minLevel.store(static_cast<uint32_t>(minLevel), std::memory_order_release);
    if (minLevel == LogLevel::Off)
    {
        if (g_logFileOpen.load(std::memory_order_acquire))
        {
            std::lock_guard<std::mutex> lock(g_logMutex);
            if (g_logFile != INVALID_HANDLE_VALUE)
            {
                CloseHandle(g_logFile);
                g_logFile = INVALID_HANDLE_VALUE;
            }
            g_logFileOpen.store(false, std::memory_order_release);
        }
        return;
    }

    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logFile != INVALID_HANDLE_VALUE)
    {
        CloseHandle(g_logFile);
        g_logFile = INVALID_HANDLE_VALUE;
        g_logFileOpen.store(false, std::memory_order_release);
    }
    g_logFile = CreateFileW(
        logPath.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    g_logFileOpen.store(g_logFile != INVALID_HANDLE_VALUE, std::memory_order_release);
}

void SetLogLevel(LogLevel minLevel)
{
    g_minLevel.store(static_cast<uint32_t>(minLevel), std::memory_order_release);
}

bool IsLogLevelEnabled(LogLevel level)
{
    if (level == LogLevel::Off)
        return false;
    const uint32_t minLvl = g_minLevel.load(std::memory_order_relaxed);
    return minLvl < static_cast<uint32_t>(LogLevel::Off) &&
           static_cast<uint32_t>(level) >= minLvl;
}

void FlushLogger()
{
    if (!g_logFileOpen.load(std::memory_order_relaxed) || !IsLogLevelEnabled(LogLevel::Error))
        return;
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logFile != INVALID_HANDLE_VALUE)
        FlushFileBuffers(g_logFile);
}

void ShutdownLogger(bool processDetaching)
{
    if (!g_logFileOpen.load(std::memory_order_acquire))
        return;
    if (processDetaching)
    {
        // Under DLL_PROCESS_DETACH loader lock, another terminated thread may have held g_logMutex.
        // Mark closed lock-free and let the OS close the handle cleanly on process teardown.
        g_logFileOpen.store(false, std::memory_order_release);
        g_minLevel.store(static_cast<uint32_t>(LogLevel::Off), std::memory_order_release);
        return;
    }
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logFile != INVALID_HANDLE_VALUE)
    {
        FlushFileBuffers(g_logFile);
        CloseHandle(g_logFile);
        g_logFile = INVALID_HANDLE_VALUE;
    }
    g_logFileOpen.store(false, std::memory_order_release);
}

void WriteLog(LogLevel level, const std::string& message)
{
    if (!IsLogLevelEnabled(level) || !g_logFileOpen.load(std::memory_order_relaxed))
        return;

    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logFile == INVALID_HANDLE_VALUE)
        return;

    SYSTEMTIME time{};
    GetLocalTime(&time);
    std::ostringstream line;
    line << std::setfill('0') << '[' << std::setw(2) << time.wHour << ':' << std::setw(2)
         << time.wMinute << ':' << std::setw(2) << time.wSecond << '.' << std::setw(3)
         << time.wMilliseconds << "][" << LevelTag(level) << "][tid=" << GetCurrentThreadId()
         << "] " << message << "\r\n";
    const std::string text = line.str();
    DWORD written{};
    WriteFile(g_logFile, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    if (level >= LogLevel::Warn)
        FlushFileBuffers(g_logFile);
}

std::string Utf8FromWide(const std::wstring& text)
{
    if (text.empty())
        return {};
    const int size = WideCharToMultiByte(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0)
        return {};
    std::string result(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size, nullptr, nullptr);
    return result;
}

std::wstring WideFromUtf8(const std::string& text)
{
    if (text.empty())
        return {};
    const int size = MultiByteToWideChar(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (size <= 0)
        return {};
    std::wstring result(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size);
    return result;
}

std::string FormatHex(uint64_t value, int width)
{
    std::ostringstream out;
    out << "0x" << std::hex << std::uppercase;
    if (width > 0)
        out << std::setfill('0') << std::setw(width);
    out << value;
    return out.str();
}

std::string FormatHexBytes(const uint8_t* bytes, size_t size)
{
    std::ostringstream out;
    out << std::hex << std::uppercase << std::setfill('0');
    for (size_t i = 0; i < size; ++i)
        out << std::setw(2) << static_cast<unsigned int>(bytes[i]);
    return out.str();
}

std::string FormatHResult(HRESULT hr)
{
    return FormatHex(static_cast<uint32_t>(hr), 8);
}

const char* DxgiFormatName(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_UNKNOWN: return "UNKNOWN";
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return "R32G32B32A32_TYPELESS";
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return "R32G32B32A32_FLOAT";
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return "R16G16B16A16_TYPELESS";
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "R16G16B16A16_FLOAT";
    case DXGI_FORMAT_R32G32_TYPELESS: return "R32G32_TYPELESS";
    case DXGI_FORMAT_R32G32_FLOAT: return "R32G32_FLOAT";
    case DXGI_FORMAT_R32G8X24_TYPELESS: return "R32G8X24_TYPELESS";
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return "D32_FLOAT_S8X24_UINT";
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return "R32_FLOAT_X8X24_TYPELESS";
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return "R10G10B10A2_TYPELESS";
    case DXGI_FORMAT_R10G10B10A2_UNORM: return "R10G10B10A2_UNORM";
    case DXGI_FORMAT_R11G11B10_FLOAT: return "R11G11B10_FLOAT";
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return "R8G8B8A8_TYPELESS";
    case DXGI_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "R8G8B8A8_UNORM_SRGB";
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return "B8G8R8A8_TYPELESS";
    case DXGI_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return "B8G8R8A8_UNORM_SRGB";
    case DXGI_FORMAT_R16G16_TYPELESS: return "R16G16_TYPELESS";
    case DXGI_FORMAT_R16G16_FLOAT: return "R16G16_FLOAT";
    case DXGI_FORMAT_R16G16_SNORM: return "R16G16_SNORM";
    case DXGI_FORMAT_R16G16_UNORM: return "R16G16_UNORM";
    case DXGI_FORMAT_R32_TYPELESS: return "R32_TYPELESS";
    case DXGI_FORMAT_D32_FLOAT: return "D32_FLOAT";
    case DXGI_FORMAT_R32_FLOAT: return "R32_FLOAT";
    case DXGI_FORMAT_R24G8_TYPELESS: return "R24G8_TYPELESS";
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return "D24_UNORM_S8_UINT";
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return "R24_UNORM_X8_TYPELESS";
    case DXGI_FORMAT_R16_TYPELESS: return "R16_TYPELESS";
    case DXGI_FORMAT_R16_FLOAT: return "R16_FLOAT";
    case DXGI_FORMAT_D16_UNORM: return "D16_UNORM";
    case DXGI_FORMAT_R16_UNORM: return "R16_UNORM";
    case DXGI_FORMAT_R8G8_TYPELESS: return "R8G8_TYPELESS";
    case DXGI_FORMAT_R8G8_UNORM: return "R8G8_UNORM";
    case DXGI_FORMAT_R8_TYPELESS: return "R8_TYPELESS";
    case DXGI_FORMAT_R8_UNORM: return "R8_UNORM";
    default: return nullptr;
    }
}

std::string FormatDxgiFormat(DXGI_FORMAT format)
{
    if (const char* name = DxgiFormatName(format))
        return name;
    return "DXGI_FORMAT(" + std::to_string(static_cast<unsigned int>(format)) + ")";
}

std::string FormatMatrix4x4(const char* name, const float m[16])
{
    std::ostringstream out;
    out << name << "=[";
    out << std::fixed << std::setprecision(6);
    for (int r = 0; r < 4; ++r)
    {
        if (r > 0)
            out << "; ";
        out << m[r * 4 + 0] << ", " << m[r * 4 + 1] << ", " << m[r * 4 + 2] << ", "
            << m[r * 4 + 3];
    }
    out << "]";
    return out.str();
}
} // namespace aco
