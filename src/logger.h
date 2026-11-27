#pragma once

#include <Windows.h>
#include <dxgi.h>

#include <cstdint>
#include <string>

namespace aco
{
enum class LogLevel : uint32_t
{
    Debug = 0,
    Info = 1,
    Warn = 2,
    Error = 3,
    Off = 4,
};

std::wstring GetModuleDirectory(HMODULE module);
std::wstring SiblingPath(HMODULE module, const wchar_t* filename);

void InitLogger(const std::wstring& logPath, LogLevel minLevel = LogLevel::Off);
void SetLogLevel(LogLevel minLevel);
bool IsLogLevelEnabled(LogLevel level);
void FlushLogger();
void ShutdownLogger(bool processDetaching = false);

void WriteLog(LogLevel level, const std::string& message);

inline void LogDebug(const std::string& message)
{
    if (IsLogLevelEnabled(LogLevel::Debug))
        WriteLog(LogLevel::Debug, message);
}
inline void LogInfo(const std::string& message)
{
    if (IsLogLevelEnabled(LogLevel::Info))
        WriteLog(LogLevel::Info, message);
}
inline void LogWarn(const std::string& message)
{
    if (IsLogLevelEnabled(LogLevel::Warn))
        WriteLog(LogLevel::Warn, message);
}
inline void LogError(const std::string& message)
{
    if (IsLogLevelEnabled(LogLevel::Error))
        WriteLog(LogLevel::Error, message);
}

std::string Utf8FromWide(const std::wstring& text);
std::wstring WideFromUtf8(const std::string& text);
std::string FormatHex(uint64_t value, int width = 0);
std::string FormatHexBytes(const uint8_t* bytes, size_t size);
std::string FormatHResult(HRESULT hr);
const char* DxgiFormatName(DXGI_FORMAT format);
std::string FormatDxgiFormat(DXGI_FORMAT format);
std::string FormatMatrix4x4(const char* name, const float m[16]);
} // namespace aco
