#include "xess_fg_controller.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <vector>

#include "logger.h"

namespace aco
{
namespace
{
std::atomic<bool> g_xefgLogDebugAsInfo{false};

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

bool SucceededResult(xefg_swapchain_result_t res)
{
    return static_cast<int>(res) >= 0;
}

xefg_swapchain_logging_level_t MapXefgLogLevel(XeSSSdkLogLevel level)
{
    switch (level)
    {
    case XeSSSdkLogLevel::Warning: return XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING;
    case XeSSSdkLogLevel::Debug: return XEFG_SWAPCHAIN_LOGGING_LEVEL_DEBUG;
    case XeSSSdkLogLevel::Info:
    default: return XEFG_SWAPCHAIN_LOGGING_LEVEL_INFO;
    }
}

void XefgSdkLogCallback(const char* message, xefg_swapchain_logging_level_t level, void*)
{
    if (!IsLogLevelEnabled(LogLevel::Error) || !message || !message[0])
        return;
    LogLevel targetLevel = LogLevel::Debug;
    switch (level)
    {
    case XEFG_SWAPCHAIN_LOGGING_LEVEL_ERROR: targetLevel = LogLevel::Error; break;
    case XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING: targetLevel = LogLevel::Warn; break;
    case XEFG_SWAPCHAIN_LOGGING_LEVEL_INFO: targetLevel = LogLevel::Info; break;
    default:
        targetLevel = g_xefgLogDebugAsInfo.load(std::memory_order_relaxed)
            ? LogLevel::Info
            : LogLevel::Debug;
        break;
    }
    if (!IsLogLevelEnabled(targetLevel))
        return;
    WriteLog(targetLevel, std::string("[libxess_fg] ") + message);
}

xefg_swapchain_ui_mode_t MapSdkUiMode(XeSSFGUiMode mode)
{
    switch (mode)
    {
    case XeSSFGUiMode::None: return XEFG_SWAPCHAIN_UI_MODE_NONE;
    case XeSSFGUiMode::UiTexture: return XEFG_SWAPCHAIN_UI_MODE_BACKBUFFER_UITEXTURE;
    case XeSSFGUiMode::BackBufferHudlessUiTexture:
        return XEFG_SWAPCHAIN_UI_MODE_BACKBUFFER_HUDLESS_UITEXTURE;
    case XeSSFGUiMode::Auto:
    default: return XEFG_SWAPCHAIN_UI_MODE_AUTO;
    }
}

bool ValidateMatrix4x4(const float m[16])
{
    float absSum = 0.0f;
    for (int i = 0; i < 16; ++i)
    {
        if (!std::isfinite(m[i]))
            return false;
        absSum += std::abs(m[i]);
    }
    return absSum > 1e-4f;
}

bool CreateExternalDefaultHeap(
    ID3D12Device* device12,
    uint64_t sizeBytes,
    D3D12_HEAP_FLAGS flags,
    const wchar_t* debugName,
    Microsoft::WRL::ComPtr<ID3D12Heap>& outHeap)
{
    outHeap.Reset();
    if (!device12 || sizeBytes == 0)
        return false;
    D3D12_HEAP_DESC desc{};
    desc.SizeInBytes = sizeBytes;
    desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    desc.Flags = flags;
    desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    desc.Properties.CreationNodeMask = 1;
    desc.Properties.VisibleNodeMask = 1;
    const HRESULT hr = device12->CreateHeap(&desc, IID_PPV_ARGS(&outHeap));
    if (FAILED(hr) || !outHeap)
    {
        outHeap.Reset();
        return false;
    }
    if (debugName)
        outHeap->SetName(debugName);
    return true;
}

bool ApplyHighResidencyPriorityToHeaps(
    ID3D12Device* device12, ID3D12Heap* bufHeap, ID3D12Heap* texHeap)
{
    if (!device12 || !bufHeap || !texHeap)
        return false;
    Microsoft::WRL::ComPtr<ID3D12Device1> dev1;
    if (FAILED(device12->QueryInterface(IID_PPV_ARGS(&dev1))) || !dev1)
        return false;
    ID3D12Pageable* objs[2] = {bufHeap, texHeap};
    const D3D12_RESIDENCY_PRIORITY prios[2] = {
        D3D12_RESIDENCY_PRIORITY_HIGH,
        D3D12_RESIDENCY_PRIORITY_HIGH,
    };
    return SUCCEEDED(dev1->SetResidencyPriority(2, objs, prios));
}

constexpr uint32_t kPsoCacheMagic = 0x41584647u; // "AXFG"
constexpr uint32_t kPsoCacheFormatVersion = 1u;
constexpr uint64_t kMaxPsoCachePayloadBytes = 256ull * 1024ull * 1024ull;

struct PsoCacheFileHeader
{
    uint32_t magic;
    uint32_t formatVersion;
    uint32_t vendorId;
    uint32_t deviceId;
    uint32_t subSysId;
    uint32_t revision;
    uint64_t umdDriverVersion;
    uint16_t sdkMajor;
    uint16_t sdkMinor;
    uint16_t sdkPatch;
    uint16_t reserved0;
    uint32_t initFlags;
    uint32_t reserved1;
    uint64_t payloadBytes;
    uint64_t payloadFnv1a64;
};

uint64_t ComputeFnv1a64(const void* data, size_t size)
{
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint64_t hash = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i)
    {
        hash ^= static_cast<uint64_t>(bytes[i]);
        hash *= 1099511628211ull;
    }
    return hash;
}

bool ReadBinaryFileSafe(const std::wstring& path, std::vector<uint8_t>& outBytes, uint64_t maxBytes)
{
    outBytes.clear();
    if (path.empty())
        return false;
    HANDLE file = CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;

    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(file, &fileSize) ||
        fileSize.QuadPart <= 0 ||
        static_cast<uint64_t>(fileSize.QuadPart) > maxBytes)
    {
        CloseHandle(file);
        return false;
    }

    const size_t total = static_cast<size_t>(fileSize.QuadPart);
    outBytes.resize(total);
    size_t offset = 0;
    while (offset < total)
    {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(total - offset, 1024u * 1024u));
        DWORD readNow = 0;
        if (!ReadFile(file, outBytes.data() + offset, chunk, &readNow, nullptr) || readNow == 0)
        {
            CloseHandle(file);
            outBytes.clear();
            return false;
        }
        offset += readNow;
    }
    CloseHandle(file);
    return offset == total;
}

bool WriteBinaryFileAtomic(const std::wstring& path, const void* data, size_t size)
{
    if (path.empty() || !data || size == 0)
        return false;
    const std::wstring tmpPath = path + L".tmp";
    HANDLE file = CreateFileW(
        tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;

    const auto* bytes = static_cast<const uint8_t*>(data);
    size_t offset = 0;
    bool ok = true;
    while (offset < size)
    {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(size - offset, 1024u * 1024u));
        DWORD written = 0;
        if (!WriteFile(file, bytes + offset, chunk, &written, nullptr) || written == 0)
        {
            ok = false;
            break;
        }
        offset += written;
    }
    CloseHandle(file);
    if (!ok)
    {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    if (!MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}

std::wstring BuildTempPsoCachePath()
{
    std::array<wchar_t, 512> tempDir{};
    const DWORD n = GetTempPathW(static_cast<DWORD>(tempDir.size()), tempDir.data());
    if (n == 0 || n >= tempDir.size())
        return {};
    std::wstring path(tempDir.data(), n);
    if (!path.empty() && path.back() != L'\\' && path.back() != L'/')
        path += L'\\';
    path += L"ACOdysseyXeSS3_xefg_pso.cache";
    return path;
}
} // namespace

const char* XeSSFGController::ResultName(xefg_swapchain_result_t res)
{
    switch (res)
    {
    case XEFG_SWAPCHAIN_RESULT_SUCCESS: return "SUCCESS";
    case XEFG_SWAPCHAIN_RESULT_WARNING_OLD_DRIVER: return "WARNING_OLD_DRIVER";
    case XEFG_SWAPCHAIN_RESULT_WARNING_TOO_FEW_FRAMES: return "WARNING_TOO_FEW_FRAMES";
    case XEFG_SWAPCHAIN_RESULT_WARNING_FRAMES_ID_MISMATCH: return "WARNING_FRAMES_ID_MISMATCH";
    case XEFG_SWAPCHAIN_RESULT_WARNING_MISSING_PRESENT_STATUS: return "WARNING_MISSING_PRESENT_STATUS";
    case XEFG_SWAPCHAIN_RESULT_WARNING_RESOURCE_SIZES_MISMATCH: return "WARNING_RESOURCE_SIZES_MISMATCH";
    case XEFG_SWAPCHAIN_RESULT_ERROR_UNSUPPORTED_DEVICE: return "ERROR_UNSUPPORTED_DEVICE";
    case XEFG_SWAPCHAIN_RESULT_ERROR_UNSUPPORTED_DRIVER: return "ERROR_UNSUPPORTED_DRIVER";
    case XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED: return "ERROR_UNINITIALIZED";
    case XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT: return "ERROR_INVALID_ARGUMENT";
    case XEFG_SWAPCHAIN_RESULT_ERROR_DEVICE_OUT_OF_MEMORY: return "ERROR_DEVICE_OUT_OF_MEMORY";
    case XEFG_SWAPCHAIN_RESULT_ERROR_DEVICE: return "ERROR_DEVICE";
    case XEFG_SWAPCHAIN_RESULT_ERROR_NOT_IMPLEMENTED: return "ERROR_NOT_IMPLEMENTED";
    case XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_CONTEXT: return "ERROR_INVALID_CONTEXT";
    case XEFG_SWAPCHAIN_RESULT_ERROR_OPERATION_IN_PROGRESS: return "ERROR_OPERATION_IN_PROGRESS";
    case XEFG_SWAPCHAIN_RESULT_ERROR_UNSUPPORTED: return "ERROR_UNSUPPORTED";
    case XEFG_SWAPCHAIN_RESULT_ERROR_CANT_LOAD_LIBRARY: return "ERROR_CANT_LOAD_LIBRARY";
    case XEFG_SWAPCHAIN_RESULT_ERROR_MISMATCH_INPUT_RESOURCES: return "ERROR_MISMATCH_INPUT_RESOURCES";
    case XEFG_SWAPCHAIN_RESULT_ERROR_INCORRECT_OUTPUT_RESOURCES: return "ERROR_INCORRECT_OUTPUT_RESOURCES";
    case XEFG_SWAPCHAIN_RESULT_ERROR_INCORRECT_INPUT_RESOURCES: return "ERROR_INCORRECT_INPUT_RESOURCES";
    case XEFG_SWAPCHAIN_RESULT_ERROR_LATENCY_REDUCTION_UNSUPPORTED: return "ERROR_LATENCY_REDUCTION_UNSUPPORTED";
    case XEFG_SWAPCHAIN_RESULT_ERROR_LATENCY_REDUCTION_FUNCTION_MISSING: return "ERROR_LATENCY_REDUCTION_FUNCTION_MISSING";
    case XEFG_SWAPCHAIN_RESULT_ERROR_HRESULT_FAILURE: return "ERROR_HRESULT_FAILURE";
    case XEFG_SWAPCHAIN_RESULT_ERROR_DXGI_INVALID_CALL: return "ERROR_DXGI_INVALID_CALL";
    case XEFG_SWAPCHAIN_RESULT_ERROR_POINTER_STILL_IN_USE: return "ERROR_POINTER_STILL_IN_USE";
    case XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_DESCRIPTOR_HEAP: return "ERROR_INVALID_DESCRIPTOR_HEAP";
    case XEFG_SWAPCHAIN_RESULT_ERROR_WRONG_CALL_ORDER: return "ERROR_WRONG_CALL_ORDER";
    case XEFG_SWAPCHAIN_RESULT_ERROR_UNKNOWN: return "ERROR_UNKNOWN";
    default: return "OTHER";
    }
}

XeSSFGController::~XeSSFGController()
{
    Shutdown(false);
}

void XeSSFGController::SetSearchDirectory(const std::wstring& dir)
{
    searchDir_ = dir;
}

HMODULE XeSSFGController::LoadXeSSFgDll(std::wstring& loadedFrom)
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
        candidate += L"libxess_fg.dll";
        if (HMODULE mod = tryLoad(candidate, LOAD_WITH_ALTERED_SEARCH_PATH))
            return mod;
    }

    {
        HMODULE selfMod{};
        GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&XefgSdkLogCallback),
            &selfMod);
        const std::wstring sibling = SiblingPath(selfMod, L"libxess_fg.dll");
        if (HMODULE mod = tryLoad(sibling, LOAD_WITH_ALTERED_SEARCH_PATH))
            return mod;
    }

    return tryLoad(L"libxess_fg.dll", 0);
}

void XeSSFGController::LoadOrCreatePipelineLibrary(
    ID3D12Device* device12, IDXGIAdapter* adapter, uint32_t initFlags)
{
    pipelineLibrary_.Reset();
    psoBlobStorage_.clear();
    psoBlobStorage_.shrink_to_fit();
    psoCacheKey_ = {};
    psoCachePrimaryPath_.clear();
    psoCacheFallbackPath_.clear();
    psoCacheActivePath_.clear();
    psoLoadedBytes_ = 0;
    psoCurrentBytes_ = 0;
    psoCacheHit_ = false;
    psoCacheSaved_ = false;

    if (!device12)
        return;

    Microsoft::WRL::ComPtr<ID3D12Device1> dev1;
    if (FAILED(device12->QueryInterface(IID_PPV_ARGS(&dev1))) || !dev1)
        return;

    psoCacheKey_.sdkMajor = version_.major;
    psoCacheKey_.sdkMinor = version_.minor;
    psoCacheKey_.sdkPatch = version_.patch;
    psoCacheKey_.initFlags = initFlags;

    if (adapter)
    {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter1;
        if (SUCCEEDED(adapter->QueryInterface(IID_PPV_ARGS(&adapter1))) && adapter1)
        {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter1->GetDesc1(&desc)))
            {
                psoCacheKey_.vendorId = desc.VendorId;
                psoCacheKey_.deviceId = desc.DeviceId;
                psoCacheKey_.subSysId = desc.SubSysId;
                psoCacheKey_.revision = desc.Revision;
            }
        }
        LARGE_INTEGER umdVer{};
        if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umdVer)))
            psoCacheKey_.umdDriverVersion = static_cast<uint64_t>(umdVer.QuadPart);
    }

    {
        HMODULE selfMod{};
        GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&XefgSdkLogCallback),
            &selfMod);
        psoCachePrimaryPath_ = SiblingPath(selfMod, L"xefg_pso.cache");
        psoCacheFallbackPath_ = BuildTempPsoCachePath();
    }

    auto tryLoadCacheFile = [&](const std::wstring& path) -> bool {
        if (path.empty())
            return false;
        std::vector<uint8_t> raw;
        if (!ReadBinaryFileSafe(path, raw, sizeof(PsoCacheFileHeader) + kMaxPsoCachePayloadBytes))
            return false;
        if (raw.size() <= sizeof(PsoCacheFileHeader))
        {
            LogWarn("XESS_FG_PSO_CACHE_IGNORED path=\"" + Utf8FromWide(path) + "\" reason=truncated");
            return false;
        }
        PsoCacheFileHeader hdr{};
        std::memcpy(&hdr, raw.data(), sizeof(hdr));
        const uint64_t actualPayloadBytes = static_cast<uint64_t>(raw.size() - sizeof(PsoCacheFileHeader));
        if (hdr.magic != kPsoCacheMagic ||
            hdr.formatVersion != kPsoCacheFormatVersion ||
            hdr.payloadBytes != actualPayloadBytes)
        {
            LogWarn("XESS_FG_PSO_CACHE_IGNORED path=\"" + Utf8FromWide(path) + "\" reason=header_invalid");
            return false;
        }
        if (hdr.vendorId != psoCacheKey_.vendorId ||
            hdr.deviceId != psoCacheKey_.deviceId ||
            hdr.subSysId != psoCacheKey_.subSysId ||
            hdr.revision != psoCacheKey_.revision ||
            hdr.umdDriverVersion != psoCacheKey_.umdDriverVersion ||
            hdr.sdkMajor != psoCacheKey_.sdkMajor ||
            hdr.sdkMinor != psoCacheKey_.sdkMinor ||
            hdr.sdkPatch != psoCacheKey_.sdkPatch ||
            hdr.initFlags != psoCacheKey_.initFlags)
        {
            LogWarn("XESS_FG_PSO_CACHE_INVALIDATED path=\"" + Utf8FromWide(path) +
                    "\" reason=driver_or_sdk_or_flags_changed; rebuilding");
            return false;
        }
        const uint8_t* payload = raw.data() + sizeof(PsoCacheFileHeader);
        if (ComputeFnv1a64(payload, static_cast<size_t>(actualPayloadBytes)) != hdr.payloadFnv1a64)
        {
            LogWarn("XESS_FG_PSO_CACHE_INVALIDATED path=\"" + Utf8FromWide(path) +
                    "\" reason=checksum_mismatch; rebuilding");
            return false;
        }

        // Copy payload into member storage BEFORE CreatePipelineLibrary so the exact pointer
        // stays allocated and immutable for the entire lifetime of pipelineLibrary_ (D3D12 spec).
        psoBlobStorage_.assign(payload, payload + static_cast<size_t>(actualPayloadBytes));

        Microsoft::WRL::ComPtr<ID3D12PipelineLibrary> loadedLib;
        const HRESULT hr = dev1->CreatePipelineLibrary(
            psoBlobStorage_.data(), static_cast<SIZE_T>(psoBlobStorage_.size()), IID_PPV_ARGS(&loadedLib));
        if (FAILED(hr) || !loadedLib)
        {
            loadedLib.Reset();
            psoBlobStorage_.clear();
            psoBlobStorage_.shrink_to_fit();
            LogWarn("XESS_FG_PSO_CACHE_INVALIDATED path=\"" + Utf8FromWide(path) +
                    "\" hr=" + FormatHResult(hr) + "; recreating empty pipeline library");
            return false;
        }

        pipelineLibrary_ = std::move(loadedLib);
        psoLoadedBytes_ = actualPayloadBytes;
        psoCurrentBytes_ = static_cast<uint64_t>(pipelineLibrary_->GetSerializedSize());
        psoCacheActivePath_ = path;
        psoCacheHit_ = true;

        std::ostringstream msg;
        msg << std::fixed << std::setprecision(1)
            << "XESS_FG_PSO_CACHE_LOADED path=\"" << Utf8FromWide(path) << "\""
            << " bytes=" << actualPayloadBytes
            << " kb=" << (static_cast<double>(actualPayloadBytes) / 1024.0);
        LogInfo(msg.str());
        return true;
    };

    if (!tryLoadCacheFile(psoCachePrimaryPath_))
    {
        if (psoCacheFallbackPath_ != psoCachePrimaryPath_)
            (void)tryLoadCacheFile(psoCacheFallbackPath_);
    }

    if (!pipelineLibrary_)
    {
        const HRESULT hr = dev1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&pipelineLibrary_));
        if (FAILED(hr) || !pipelineLibrary_)
        {
            pipelineLibrary_.Reset();
            LogWarn("XESS_FG_PSO_LIBRARY_UNAVAILABLE CreatePipelineLibrary(empty) failed hr=" +
                    FormatHResult(hr) + "; continuing without disk pipeline cache");
        }
    }
}

void XeSSFGController::SavePipelineLibraryCacheIfNeeded()
{
    if (!pipelineLibrary_)
        return;

    const SIZE_T serializedSize = pipelineLibrary_->GetSerializedSize();
    psoCurrentBytes_ = static_cast<uint64_t>(serializedSize);
    if (serializedSize == 0 || static_cast<uint64_t>(serializedSize) > kMaxPsoCachePayloadBytes)
        return;
    if ((psoCacheHit_ || psoCacheSaved_) && static_cast<uint64_t>(serializedSize) <= psoLoadedBytes_)
        return;

    std::vector<uint8_t> fileBuf(sizeof(PsoCacheFileHeader) + serializedSize);
    uint8_t* payload = fileBuf.data() + sizeof(PsoCacheFileHeader);
    const HRESULT hr = pipelineLibrary_->Serialize(payload, serializedSize);
    if (FAILED(hr))
    {
        LogWarn("XESS_FG_PSO_CACHE_SAVE_FAILED Serialize hr=" + FormatHResult(hr));
        return;
    }

    PsoCacheFileHeader hdr{};
    hdr.magic = kPsoCacheMagic;
    hdr.formatVersion = kPsoCacheFormatVersion;
    hdr.vendorId = psoCacheKey_.vendorId;
    hdr.deviceId = psoCacheKey_.deviceId;
    hdr.subSysId = psoCacheKey_.subSysId;
    hdr.revision = psoCacheKey_.revision;
    hdr.umdDriverVersion = psoCacheKey_.umdDriverVersion;
    hdr.sdkMajor = psoCacheKey_.sdkMajor;
    hdr.sdkMinor = psoCacheKey_.sdkMinor;
    hdr.sdkPatch = psoCacheKey_.sdkPatch;
    hdr.initFlags = psoCacheKey_.initFlags;
    hdr.payloadBytes = static_cast<uint64_t>(serializedSize);
    hdr.payloadFnv1a64 = ComputeFnv1a64(payload, serializedSize);
    std::memcpy(fileBuf.data(), &hdr, sizeof(hdr));

    std::wstring savedPath;
    if (!psoCachePrimaryPath_.empty() &&
        WriteBinaryFileAtomic(psoCachePrimaryPath_, fileBuf.data(), fileBuf.size()))
    {
        savedPath = psoCachePrimaryPath_;
    }
    else if (!psoCacheFallbackPath_.empty() &&
             psoCacheFallbackPath_ != psoCachePrimaryPath_ &&
             WriteBinaryFileAtomic(psoCacheFallbackPath_, fileBuf.data(), fileBuf.size()))
    {
        savedPath = psoCacheFallbackPath_;
    }

    if (!savedPath.empty())
    {
        psoLoadedBytes_ = static_cast<uint64_t>(serializedSize);
        psoCurrentBytes_ = psoLoadedBytes_;
        psoCacheActivePath_ = savedPath;
        psoCacheSaved_ = true;
        std::ostringstream msg;
        msg << std::fixed << std::setprecision(1)
            << "XESS_FG_PSO_CACHE_SAVED path=\"" << Utf8FromWide(savedPath) << "\""
            << " bytes=" << serializedSize
            << " kb=" << (static_cast<double>(serializedSize) / 1024.0);
        LogInfo(msg.str());
    }
    else
    {
        LogWarn("XESS_FG_PSO_CACHE_SAVE_FAILED unable to write primary or temp cache path");
    }
}

void XeSSFGController::ApplySceneChangeThreshold(float threshold)
{
    const float clamped = std::clamp(threshold, 0.0f, 1.0f);
    sceneChangeThreshold_ = clamped;
    if (!context_ || !pfnSetSceneChangeThreshold_)
        return;
    const xefg_swapchain_result_t res = pfnSetSceneChangeThreshold_(context_, clamped);
    if (!SucceededResult(res))
    {
        LogWarn("XESS_FG_SCENE_CHANGE_THRESHOLD_FAILED threshold=" + std::to_string(clamped) +
                " result=" + std::string(ResultName(res)) +
                " (" + std::to_string(static_cast<int>(res)) + ")");
    }
}

bool XeSSFGController::InitializeFromSwapChain(
    ID3D12Device* device12,
    ID3D12CommandQueue* queue12,
    xell_context_handle_t xellContext,
    IDXGISwapChain* appSwapChainOwnershipTransfer,
    uint32_t width,
    uint32_t height,
    DXGI_FORMAT format,
    const ModConfig& config,
    Microsoft::WRL::ComPtr<IDXGISwapChain3>& outWrappedSwapChain,
    bool allowExternalHeaps,
    IDXGIAdapter* adapter)
{
    outWrappedSwapChain.Reset();
    lastInitUsedExternalHeaps_ = false;
    if (available_)
        return true;

    if (!device12 || !queue12 || !appSwapChainOwnershipTransfer)
    {
        statusText_ = "XeSS-FG init skipped (missing D3D12 device/queue/swapchain)";
        if (appSwapChainOwnershipTransfer)
            appSwapChainOwnershipTransfer->Release();
        return false;
    }
    if (!xellContext)
    {
        statusText_ = "XeSS-FG requires active XeLL context";
        LogWarn("XESS_FG_UNAVAILABLE XeLL context is null; continuing D3D12ProxySwapChain without XeSS-FG");
        appSwapChainOwnershipTransfer->Release();
        return false;
    }

    std::wstring loadedFrom;
    module_ = LoadXeSSFgDll(loadedFrom);
    if (!module_)
    {
        statusText_ = "libxess_fg.dll not found";
        LogWarn("XESS_FG_UNAVAILABLE libxess_fg.dll not found (copy libxess_fg.dll next to dinput8.dll / ACOdyssey.exe); continuing without XeSS-FG");
        appSwapChainOwnershipTransfer->Release();
        return false;
    }

    const bool requiredOk =
        ResolveSymbol(module_, "xefgSwapChainD3D12CreateContext", pfnCreateContext_) &&
        ResolveSymbol(module_, "xefgSwapChainSetLatencyReduction", pfnSetLatencyReduction_) &&
        ResolveSymbol(module_, "xefgSwapChainD3D12InitFromSwapChain", pfnInitFromSwapChain_) &&
        ResolveSymbol(module_, "xefgSwapChainD3D12GetSwapChainPtr", pfnGetSwapChainPtr_) &&
        ResolveSymbol(module_, "xefgSwapChainSetEnabled", pfnSetEnabled_) &&
        ResolveSymbol(module_, "xefgSwapChainTagFrameConstants", pfnTagFrameConstants_) &&
        ResolveSymbol(module_, "xefgSwapChainD3D12TagFrameResource", pfnTagFrameResource_) &&
        ResolveSymbol(module_, "xefgSwapChainSetPresentId", pfnSetPresentId_) &&
        ResolveSymbol(module_, "xefgSwapChainGetLastPresentStatus", pfnGetLastPresentStatus_) &&
        ResolveSymbol(module_, "xefgSwapChainDestroy", pfnDestroy_);

    ResolveSymbol(module_, "xefgSwapChainGetVersion", pfnGetVersion_);
    ResolveSymbol(module_, "xefgSwapChainSetLoggingCallback", pfnSetLoggingCallback_);
    ResolveSymbol(module_, "xefgSwapChainGetProperties", pfnGetProperties_);
    ResolveSymbol(module_, "xefgSwapChainD3D12GetProperties", pfnD3D12GetProperties_);
    ResolveSymbol(module_, "xefgSwapChainD3D12BuildPipelines", pfnD3D12BuildPipelines_);
    ResolveSymbol(module_, "xefgSwapChainGetPipelineBuildStatus", pfnGetPipelineBuildStatus_);
    ResolveSymbol(module_, "xefgSwapChainD3D12GetInitializationParameters", pfnGetInitParams_);
    ResolveSymbol(module_, "xefgSwapChainD3D12UpdateExternalHeapOnResize", pfnUpdateExternalHeapOnResize_);
    ResolveSymbol(module_, "xefgSwapChainSetNumInterpolatedFrames", pfnSetNumInterpolatedFrames_);
    ResolveSymbol(module_, "xefgSwapChainSetSceneChangeThreshold", pfnSetSceneChangeThreshold_);
    ResolveSymbol(module_, "xefgSwapChainSetUiCompositionState", pfnSetUiCompositionState_);
    ResolveSymbol(module_, "xefgSwapChainEnableDebugFeature", pfnEnableDebugFeature_);

    if (!requiredOk)
    {
        statusText_ = "libxess_fg.dll missing required exports";
        LogWarn("XESS_FG_UNAVAILABLE libxess_fg.dll is missing required exports; continuing without XeSS-FG");
        appSwapChainOwnershipTransfer->Release();
        Shutdown(false);
        return false;
    }

    version_ = {};
    if (pfnGetVersion_)
        pfnGetVersion_(&version_);

    {
        std::ostringstream msg;
        msg << "XESS_FG_DLL_LOADED path=\"" << Utf8FromWide(loadedFrom) << "\""
            << " version=" << version_.major << '.' << version_.minor << '.' << version_.patch;
        LogInfo(msg.str());
    }

    const xefg_swapchain_result_t createRes = pfnCreateContext_(device12, &context_);
    if (!SucceededResult(createRes) || !context_)
    {
        statusText_ = std::string("xefgSwapChainD3D12CreateContext failed: ") + ResultName(createRes);
        LogWarn("XESS_FG_UNAVAILABLE xefgSwapChainD3D12CreateContext failed result=" +
                std::string(ResultName(createRes)) + " (" +
                std::to_string(static_cast<int>(createRes)) + "); continuing without XeSS-FG");
        appSwapChainOwnershipTransfer->Release();
        Shutdown(false);
        return false;
    }

    g_xefgLogDebugAsInfo.store(
        config.xessSrSdkLogLevel == XeSSSdkLogLevel::Debug, std::memory_order_relaxed);
    if (pfnSetLoggingCallback_ && IsLogLevelEnabled(LogLevel::Error))
    {
        pfnSetLoggingCallback_(context_, MapXefgLogLevel(config.xessSrSdkLogLevel), XefgSdkLogCallback, nullptr);
    }

    const xefg_swapchain_result_t llRes = pfnSetLatencyReduction_(context_, xellContext);
    if (!SucceededResult(llRes))
    {
        statusText_ = std::string("xefgSwapChainSetLatencyReduction failed: ") + ResultName(llRes);
        LogWarn("XESS_FG_UNAVAILABLE xefgSwapChainSetLatencyReduction failed result=" +
                std::string(ResultName(llRes)) + " (" +
                std::to_string(static_cast<int>(llRes)) + "); continuing without XeSS-FG");
        appSwapChainOwnershipTransfer->Release();
        Shutdown(false);
        return false;
    }

    xefg_swapchain_properties_t preProps{};
    if (pfnGetProperties_)
        (void)pfnGetProperties_(context_, &preProps);

    const uint32_t initFlags =
        (config.depthConvention == DepthConventionMode::Standard)
            ? static_cast<uint32_t>(XEFG_SWAPCHAIN_INIT_FLAG_NONE)
            : static_cast<uint32_t>(XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH);

    LoadOrCreatePipelineLibrary(device12, adapter, initFlags);

    xefg_swapchain_d3d12_init_params_t initParams{};
    initParams.initFlags = initFlags;
    initParams.maxInterpolatedFrames = XEFG_SWAPCHAIN_USE_MAX_SUPPORTED_INTERPOLATED_FRAMES;
    initParams.uiMode = MapSdkUiMode(config.xessFgUiMode);
    initParams.pPipelineLibrary = pipelineLibrary_.Get();

    // Allocate high-priority external DEFAULT heaps for XeSS-FG temp buffers/textures (with automatic
    // fallback to SDK internal heaps if properties query or heap creation fails).
    tempBufferHeap_.Reset();
    tempTextureHeap_.Reset();
    pendingBufferHeap_.Reset();
    pendingTextureHeap_.Reset();
    tempBufferHeapSize_ = 0;
    tempTextureHeapSize_ = 0;
    pendingBufferHeapSize_ = 0;
    pendingTextureHeapSize_ = 0;
    externalHeapsActive_ = false;
    externalHeapsHighPriority_ = false;
    psoBuildMs_ = 0.0;

    xefg_swapchain_properties_t d3d12Props{};
    bool haveD3D12Props = false;
    if (allowExternalHeaps && pfnD3D12GetProperties_ && width > 0 && height > 0)
    {
        const xefg_swapchain_result_t propRes =
            pfnD3D12GetProperties_(context_, &initParams, width, height, format, &d3d12Props);
        if (SucceededResult(propRes))
        {
            haveD3D12Props = true;
            if (d3d12Props.maxSupportedInterpolations > preProps.maxSupportedInterpolations)
                preProps.maxSupportedInterpolations = d3d12Props.maxSupportedInterpolations;
        }
        else
        {
            LogWarn("XESS_FG_EXTERNAL_HEAPS_FALLBACK xefgSwapChainD3D12GetProperties failed result=" +
                    std::string(ResultName(propRes)) + "; using SDK internal heaps");
        }
    }

    // Pre-build XeSS-FG DX12 pipelines with our disk-backed ID3D12PipelineLibrary right before
    // heap allocation and InitFromSwapChain (same pPipelineLibrary & initFlags per Intel spec).
    const auto buildStart = std::chrono::steady_clock::now();
    if (pfnD3D12BuildPipelines_)
    {
        const xefg_swapchain_result_t buildRes =
            pfnD3D12BuildPipelines_(context_, pipelineLibrary_.Get(), 0u, initFlags);
        if (!SucceededResult(buildRes))
        {
            LogWarn("XESS_FG_BUILD_PIPELINES_WARN result=" + std::string(ResultName(buildRes)) +
                    " (" + std::to_string(static_cast<int>(buildRes)) + ")");
        }
    }

    if (haveD3D12Props && d3d12Props.tempBufferHeapSize > 0 && d3d12Props.tempTextureHeapSize > 0)
    {
        Microsoft::WRL::ComPtr<ID3D12Heap> bufHeap;
        Microsoft::WRL::ComPtr<ID3D12Heap> texHeap;
        if (CreateExternalDefaultHeap(
                device12, d3d12Props.tempBufferHeapSize,
                D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS, L"ACO_XeSSFG_TempBufferHeap", bufHeap) &&
            CreateExternalDefaultHeap(
                device12, d3d12Props.tempTextureHeapSize,
                D3D12_HEAP_FLAG_DENY_BUFFERS | D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES,
                L"ACO_XeSSFG_TempTextureHeap", texHeap))
        {
            externalHeapsHighPriority_ =
                ApplyHighResidencyPriorityToHeaps(device12, bufHeap.Get(), texHeap.Get());
            tempBufferHeap_ = std::move(bufHeap);
            tempTextureHeap_ = std::move(texHeap);
            tempBufferHeapSize_ = d3d12Props.tempBufferHeapSize;
            tempTextureHeapSize_ = d3d12Props.tempTextureHeapSize;
            externalHeapsActive_ = true;
            initParams.pTempBufferHeap = tempBufferHeap_.Get();
            initParams.bufferHeapOffset = 0;
            initParams.pTempTextureHeap = tempTextureHeap_.Get();
            initParams.textureHeapOffset = 0;
        }
        else
        {
            LogWarn("XESS_FG_EXTERNAL_HEAPS_FALLBACK CreateHeap failed (bufBytes=" +
                    std::to_string(d3d12Props.tempBufferHeapSize) +
                    ", texBytes=" + std::to_string(d3d12Props.tempTextureHeapSize) +
                    "); using SDK internal heaps");
        }
    }

    initParams.pApplicationSwapChain = appSwapChainOwnershipTransfer; // Ownership transferred to XeSS-FG!
    lastInitUsedExternalHeaps_ = externalHeapsActive_;

    const xefg_swapchain_result_t initRes = pfnInitFromSwapChain_(context_, queue12, &initParams);
    psoBuildMs_ = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - buildStart).count();
    if (!SucceededResult(initRes))
    {
        statusText_ = std::string("xefgSwapChainD3D12InitFromSwapChain failed: ") + ResultName(initRes);
        LogWarn("XESS_FG_UNAVAILABLE xefgSwapChainD3D12InitFromSwapChain failed result=" +
                std::string(ResultName(initRes)) + " (" +
                std::to_string(static_cast<int>(initRes)) + ") extHeaps=" +
                std::to_string(externalHeapsActive_ ? 1 : 0));
        Shutdown(false);
        return false;
    }

    const xefg_swapchain_result_t getPtrRes =
        pfnGetSwapChainPtr_(context_, IID_PPV_ARGS(&outWrappedSwapChain));
    if (!SucceededResult(getPtrRes) || !outWrappedSwapChain)
    {
        statusText_ = std::string("xefgSwapChainD3D12GetSwapChainPtr failed: ") + ResultName(getPtrRes);
        LogWarn("XESS_FG_UNAVAILABLE xefgSwapChainD3D12GetSwapChainPtr failed result=" +
                std::string(ResultName(getPtrRes)));
        Shutdown(false);
        return false;
    }

    uint32_t actualMaxInterp = preProps.maxSupportedInterpolations;
    if (pfnGetInitParams_)
    {
        xefg_swapchain_d3d12_init_params_t appliedParams{};
        if (SucceededResult(pfnGetInitParams_(context_, &appliedParams)) &&
            appliedParams.maxInterpolatedFrames > 0 &&
            appliedParams.maxInterpolatedFrames != XEFG_SWAPCHAIN_USE_MAX_SUPPORTED_INTERPOLATED_FRAMES)
        {
            actualMaxInterp = appliedParams.maxInterpolatedFrames;
        }
    }
    if (actualMaxInterp == 0)
        actualMaxInterp = 1;

    maxInterpolatedFrames_ = actualMaxInterp;
    maxSupportedMultiplier_ = maxInterpolatedFrames_ + 1u;
    uiMode_ = config.xessFgUiMode;
    passHudlessColor_ = config.xessFgPassHudlessColor;
    uiCompositionConfig_ = config.xessFgUiComposition;
    resourceValidity_ = config.xessFgResourceValidity;
    debugFeature_ = config.xessFgDebugFeature;
    debugFeatureApplied_ = false;
    targetOutputFps_ = config.xessFgTargetOutputFps;
    available_ = true;
    initialized_ = true;
    userEnabled_ = config.xessFgEnabled;
    sdkEnabled_ = false;
    menuPaused_ = false;
    pausedForFullscreen_ = false;
    resetHistoryPending_ = true;
    uiCompActive_ = false;
    lastFrameUsedHudless_ = false;
    lastFrameUsedUi_ = false;
    sdkNumInterpolatedFrames_ = 0;
    sdkNumInterpCallCount_ = 0;
    lastFramesPresented_ = 1;
    lastFrameGenResult_ = XEFG_SWAPCHAIN_RESULT_SUCCESS;
    errorWarnCount_ = 0;
    totalBasePresents_ = 0;
    totalOutputFramesPresented_ = 0;

    // Keep XeSS-FG disabled until the first valid 3D TAA frame arrives so menus / startup splash
    // frames never emit ERROR_INCORRECT_INPUT_RESOURCES.
    ApplySdkEnabled(false);
    ApplyUiCompositionState(false);

    // Apply scene-change threshold and requested multiplier (2X/3X/4X) with graceful fallback to 2X.
    ApplySceneChangeThreshold(config.xessFgSceneChangeThreshold);
    SetMultiplier(config.xessFgMultiplier);

    // Persist newly compiled XeSS-FG pipelines to disk immediately after init.
    SavePipelineLibraryCacheIfNeeded();

    // Optional official XeSS-FG debug feature (show_only_interp / tag_interp) for visual verification.
    if (debugFeature_ != XeSSFGDebugFeature::None)
    {
        if (pfnEnableDebugFeature_)
        {
            const xefg_swapchain_debug_feature_t feat =
                (debugFeature_ == XeSSFGDebugFeature::ShowOnlyInterp)
                    ? XEFG_SWAPCHAIN_DEBUG_FEATURE_SHOW_ONLY_INTERPOLATION
                    : XEFG_SWAPCHAIN_DEBUG_FEATURE_TAG_INTERPOLATED_FRAMES;
            const xefg_swapchain_result_t dbgRes = pfnEnableDebugFeature_(context_, feat, 1u, nullptr);
            debugFeatureApplied_ = SucceededResult(dbgRes);
            LogInfo("XESS_FG_DEBUG_FEATURE feature=" + std::string(XeSSFGDebugFeatureName(debugFeature_)) +
                    " result=" + std::string(ResultName(dbgRes)) +
                    " (" + std::to_string(static_cast<int>(dbgRes)) + ")");
        }
        else
        {
            LogWarn("XESS_FG_DEBUG_FEATURE xefgSwapChainEnableDebugFeature export missing in libxess_fg.dll");
        }
    }

    std::ostringstream info;
    info << std::fixed << std::setprecision(1)
         << "XESS_FG_INITIALIZED version=" << version_.major << '.' << version_.minor << '.' << version_.patch
         << " size=" << width << 'x' << height
         << " fmt=" << FormatDxgiFormat(format)
         << " enabled=" << (userEnabled_ ? 1 : 0)
         << " mult=" << multiplier_ << "X"
         << " maxMult=" << maxSupportedMultiplier_ << "X"
         << " (preMaxInterp=" << preProps.maxSupportedInterpolations
         << ",appliedMaxInterp=" << actualMaxInterp << ")"
         << " targetOutFps=" << targetOutputFps_
         << " uiMode=" << XeSSFGUiModeName(uiMode_)
         << " passHudless=" << (passHudlessColor_ ? 1 : 0)
         << " uiComp=" << (uiCompositionConfig_ ? 1 : 0)
         << " sceneThresh=" << std::setprecision(2) << sceneChangeThreshold_ << std::setprecision(1)
         << " rv=" << (resourceValidity_ == XeSSFGResourceValidity::OnlyNow ? "ONLY_NOW" : "UNTIL_NEXT_PRESENT")
         << " psoCache(lib=" << (pipelineLibrary_ ? 1 : 0)
         << ",hit=" << (psoCacheHit_ ? 1 : 0)
         << ",saved=" << (psoCacheSaved_ ? 1 : 0)
         << ",kb=" << (static_cast<double>(psoCurrentBytes_) / 1024.0)
         << ",buildMs=" << psoBuildMs_ << ")"
         << " debug=" << XeSSFGDebugFeatureName(debugFeature_)
         << " extHeaps=" << (externalHeapsActive_ ? 1 : 0);
    if (externalHeapsActive_)
    {
        info << "(bufMB=" << (static_cast<double>(tempBufferHeapSize_) / (1024.0 * 1024.0))
             << ",texMB=" << (static_cast<double>(tempTextureHeapSize_) / (1024.0 * 1024.0))
             << ",highPrio=" << (externalHeapsHighPriority_ ? 1 : 0) << ")";
    }
    info << " flags=0x" << std::hex << initFlags << std::dec;
    LogInfo(info.str());
    UpdateStatusText();
    return true;
}

void XeSSFGController::ApplySdkEnabled(bool enable)
{
    if (!context_ || !pfnSetEnabled_)
        return;
    const xefg_swapchain_result_t res = pfnSetEnabled_(context_, enable ? 1u : 0u);
    if (SucceededResult(res))
        sdkEnabled_ = enable;
    else if (!enable)
        sdkEnabled_ = false;
}

void XeSSFGController::ApplyUiCompositionState(bool enable)
{
    if (!context_ || !pfnSetUiCompositionState_)
    {
        uiCompActive_ = false;
        return;
    }
    const auto state = enable
        ? XEFG_SWAPCHAIN_UI_COMPOSITION_STATE_ENABLED
        : XEFG_SWAPCHAIN_UI_COMPOSITION_STATE_DISABLED;
    const xefg_swapchain_result_t res = pfnSetUiCompositionState_(context_, state);
    if (SucceededResult(res))
        uiCompActive_ = enable;
}

void XeSSFGController::UpdateStatusText()
{
    if (!available_)
        statusText_ = "XeSS-FG unavailable";
    else if (!userEnabled_)
        statusText_ = "XeSS-FG OFF";
    else if (pausedForFullscreen_)
        statusText_ = "XeSS-FG " + std::to_string(multiplier_) + "X (FULLSCREEN)";
    else if (menuPaused_)
        statusText_ = "XeSS-FG " + std::to_string(multiplier_) + "X (MENU PAUSE)";
    else
        statusText_ = "XeSS-FG " + std::to_string(multiplier_) + "X";
}

bool XeSSFGController::SetUserEnabled(bool enabled)
{
    if (!available_ || !context_)
        return false;
    userEnabled_ = enabled;
    if (!userEnabled_)
    {
        menuPaused_ = false;
        ApplySdkEnabled(false);
        ApplyUiCompositionState(false);
        lastFramesPresented_ = 1;
        lastFrameUsedHudless_ = false;
        lastFrameUsedUi_ = false;
    }
    else
    {
        resetHistoryPending_ = true;
    }
    UpdateStatusText();
    return true;
}

bool XeSSFGController::SetMultiplier(uint32_t requestedMult)
{
    if (!available_ || !context_)
        return false;

    const uint32_t clampedReq = std::clamp<uint32_t>(requestedMult, 2u, 4u);
    uint32_t desiredInterp = clampedReq - 1u;
    if (desiredInterp > maxInterpolatedFrames_)
    {
        LogWarn("XESS_FG_MULTIPLIER_FALLBACK requested=" + std::to_string(clampedReq) +
                "X effective=" + std::to_string(maxInterpolatedFrames_ + 1u) +
                "X reason=exceeds_maxSupportedInterpolations");
        desiredInterp = maxInterpolatedFrames_;
    }

    if (sdkNumInterpolatedFrames_ == desiredInterp && multiplier_ == desiredInterp + 1u)
    {
        UpdateStatusText();
        return true;
    }

    if (pfnSetNumInterpolatedFrames_)
    {
        xefg_swapchain_result_t res = pfnSetNumInterpolatedFrames_(context_, desiredInterp);
        ++sdkNumInterpCallCount_;
        LogInfo("XESS_FG_SET_NUM_INTERP requestedInterp=" + std::to_string(desiredInterp) +
                " (" + std::to_string(desiredInterp + 1u) + "X) result=" +
                std::string(ResultName(res)) + " (" + std::to_string(static_cast<int>(res)) + ")");
        if (!SucceededResult(res))
        {
            LogWarn("XESS_FG_MULTIPLIER_FALLBACK requested=" + std::to_string(desiredInterp + 1u) +
                    "X result=" + std::string(ResultName(res)) + " (" +
                    std::to_string(static_cast<int>(res)) + "); falling back to 2X");
            desiredInterp = 1u;
            res = pfnSetNumInterpolatedFrames_(context_, desiredInterp);
            ++sdkNumInterpCallCount_;
            if (!SucceededResult(res))
                return false;
        }
        sdkNumInterpolatedFrames_ = desiredInterp;
        SavePipelineLibraryCacheIfNeeded();
    }
    else
    {
        desiredInterp = 1u;
        sdkNumInterpolatedFrames_ = 1u;
    }

    multiplier_ = desiredInterp + 1u;
    resetHistoryPending_ = true;
    UpdateStatusText();
    return true;
}

bool XeSSFGController::SetMode(bool enabled, uint32_t multiplier)
{
    if (!available_ || !context_)
        return false;
    if (!enabled)
        return SetUserEnabled(false);

    const bool okMult = SetMultiplier(multiplier);
    const bool okEn = SetUserEnabled(true);
    return okMult && okEn;
}

void XeSSFGController::ComputeCycledMode(
    uint32_t presses, bool& outEnabled, uint32_t& outMultiplier) const
{
    const uint32_t maxMult = std::min<uint32_t>(4u, std::max<uint32_t>(2u, maxSupportedMultiplier_));
    const uint32_t curIdx = userEnabled_
        ? std::clamp<uint32_t>(multiplier_ - 1u, 1u, maxMult - 1u)
        : 0u;
    const uint32_t nextIdx = (curIdx + presses) % maxMult;
    if (nextIdx == 0u)
    {
        outEnabled = false;
        outMultiplier = multiplier_;
    }
    else
    {
        outEnabled = true;
        outMultiplier = nextIdx + 1u;
    }
}

void XeSSFGController::CycleMode()
{
    if (!available_)
        return;
    bool targetEnabled = false;
    uint32_t targetMult = 2u;
    ComputeCycledMode(1u, targetEnabled, targetMult);
    SetMode(targetEnabled, targetMult);
}

void XeSSFGController::SetMenuPaused(bool paused)
{
    if (!available_ || !context_)
        return;
    menuPaused_ = paused;
    if (paused)
    {
        ApplySdkEnabled(false);
        ApplyUiCompositionState(false);
        lastFramesPresented_ = 1;
        lastFrameUsedHudless_ = false;
        lastFrameUsedUi_ = false;
    }
    else
    {
        resetHistoryPending_ = true;
    }
    UpdateStatusText();
}

void XeSSFGController::DisableSdkForStandby()
{
    if (!available_ || !context_)
        return;
    if (sdkEnabled_)
        ApplySdkEnabled(false);
    if (uiCompActive_)
        ApplyUiCompositionState(false);
    lastFramesPresented_ = 1;
    lastFrameUsedHudless_ = false;
    lastFrameUsedUi_ = false;
    resetHistoryPending_ = true;
}

void XeSSFGController::SetUiCompositionConfigured(bool enabled)
{
    uiCompositionConfig_ = enabled;
    if (!enabled && uiCompActive_)
        ApplyUiCompositionState(false);
}

void XeSSFGController::OnFullscreenTransition(bool enteringFullscreen)
{
    pausedForFullscreen_ = enteringFullscreen;
    if (enteringFullscreen)
    {
        ApplySdkEnabled(false);
        ApplyUiCompositionState(false);
        lastFramesPresented_ = 1;
        lastFrameUsedHudless_ = false;
        lastFrameUsedUi_ = false;
    }
    resetHistoryPending_ = true;
    UpdateStatusText();
}

bool XeSSFGController::PrepareExternalHeapsForResize(
    ID3D12Device* device12, uint32_t newWidth, uint32_t newHeight, DXGI_FORMAT newFormat)
{
    pendingBufferHeap_.Reset();
    pendingTextureHeap_.Reset();
    pendingBufferHeapSize_ = 0;
    pendingTextureHeapSize_ = 0;
    pendingHeapsHighPriority_ = false;

    if (!available_ || !context_ || !externalHeapsActive_ || !device12 ||
        newWidth == 0 || newHeight == 0 || !pfnD3D12GetProperties_ || !pfnUpdateExternalHeapOnResize_)
    {
        return true;
    }

    xefg_swapchain_properties_t props{};
    const xefg_swapchain_result_t propRes =
        pfnD3D12GetProperties_(context_, nullptr, newWidth, newHeight, newFormat, &props);
    if (!SucceededResult(propRes))
    {
        LogWarn("XESS_FG_RESIZE_HEAP_QUERY_FAILED result=" + std::string(ResultName(propRes)));
        return false;
    }

    if (props.tempBufferHeapSize <= tempBufferHeapSize_ &&
        props.tempTextureHeapSize <= tempTextureHeapSize_)
    {
        return true; // Current high-priority external heaps already cover the resized target.
    }

    const uint64_t nextBufSize = std::max(tempBufferHeapSize_, props.tempBufferHeapSize);
    const uint64_t nextTexSize = std::max(tempTextureHeapSize_, props.tempTextureHeapSize);

    Microsoft::WRL::ComPtr<ID3D12Heap> newBufHeap;
    Microsoft::WRL::ComPtr<ID3D12Heap> newTexHeap;
    if (!CreateExternalDefaultHeap(
            device12, nextBufSize, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS,
            L"ACO_XeSSFG_TempBufferHeap", newBufHeap) ||
        !CreateExternalDefaultHeap(
            device12, nextTexSize,
            D3D12_HEAP_FLAG_DENY_BUFFERS | D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES,
            L"ACO_XeSSFG_TempTextureHeap", newTexHeap))
    {
        LogWarn("XESS_FG_RESIZE_HEAP_ALLOC_FAILED bufBytes=" + std::to_string(nextBufSize) +
                " texBytes=" + std::to_string(nextTexSize));
        return false;
    }

    const bool highPrio = ApplyHighResidencyPriorityToHeaps(device12, newBufHeap.Get(), newTexHeap.Get());
    const xefg_swapchain_result_t updRes = pfnUpdateExternalHeapOnResize_(
        context_, newBufHeap.Get(), 0u, newTexHeap.Get(), 0u);
    if (!SucceededResult(updRes))
    {
        LogWarn("XESS_FG_RESIZE_HEAP_UPDATE_FAILED result=" + std::string(ResultName(updRes)));
        return false;
    }

    pendingBufferHeap_ = std::move(newBufHeap);
    pendingTextureHeap_ = std::move(newTexHeap);
    pendingBufferHeapSize_ = nextBufSize;
    pendingTextureHeapSize_ = nextTexSize;
    pendingHeapsHighPriority_ = highPrio;
    return true;
}

void XeSSFGController::CommitExternalHeapsAfterResize(bool resizeSucceeded)
{
    if (resizeSucceeded && pendingBufferHeap_ && pendingTextureHeap_)
    {
        tempBufferHeap_ = std::move(pendingBufferHeap_);
        tempTextureHeap_ = std::move(pendingTextureHeap_);
        tempBufferHeapSize_ = pendingBufferHeapSize_;
        tempTextureHeapSize_ = pendingTextureHeapSize_;
        externalHeapsHighPriority_ = pendingHeapsHighPriority_;
        std::ostringstream msg;
        msg << std::fixed << std::setprecision(1)
            << "XESS_FG_EXTERNAL_HEAPS_RESIZED bufMB="
            << (static_cast<double>(tempBufferHeapSize_) / (1024.0 * 1024.0))
            << " texMB=" << (static_cast<double>(tempTextureHeapSize_) / (1024.0 * 1024.0))
            << " highPrio=" << (externalHeapsHighPriority_ ? 1 : 0);
        LogInfo(msg.str());
    }
    pendingBufferHeap_.Reset();
    pendingTextureHeap_.Reset();
    pendingBufferHeapSize_ = 0;
    pendingTextureHeapSize_ = 0;
    pendingHeapsHighPriority_ = false;
}

void XeSSFGController::OnAfterResizeBuffers()
{
    resetHistoryPending_ = true;
}

bool XeSSFGController::PrepareFrameForPresent(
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
    const FgFramePacket& packet)
{
    if (!available_ || !context_)
        return false;

    const bool matricesValid =
        packet.valid3dFrame &&
        ValidateMatrix4x4(packet.viewMatrix) &&
        ValidateMatrix4x4(packet.projectionMatrix);

    const bool useOnlyNow = (resourceValidity_ == XeSSFGResourceValidity::OnlyNow);
    const bool canRunFg =
        userEnabled_ &&
        !menuPaused_ &&
        !pausedForFullscreen_ &&
        matricesValid &&
        mvRes12 != nullptr &&
        depthRes12 != nullptr &&
        (!useOnlyNow || tagCmdList != nullptr) &&
        mvWidth > 0 && mvHeight > 0 &&
        backBufferWidth > 0 && backBufferHeight > 0;

    if (!canRunFg)
    {
        if (sdkEnabled_)
            ApplySdkEnabled(false);
        if (uiCompActive_)
            ApplyUiCompositionState(false);
        lastFrameUsedHudless_ = false;
        lastFrameUsedUi_ = false;
        return false;
    }

    if (!sdkEnabled_)
        ApplySdkEnabled(true);
    if (!sdkEnabled_)
        return false;

    const xefg_swapchain_resource_validity_t sdkValidity = useOnlyNow
        ? XEFG_SWAPCHAIN_RV_ONLY_NOW
        : XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
    const D3D12_RESOURCE_STATES sdkIncomingState = useOnlyNow
        ? D3D12_RESOURCE_STATE_COPY_SOURCE
        : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    ID3D12CommandList* const sdkCmdList = useOnlyNow ? tagCmdList : nullptr;

    // 1. Tag Motion Vectors (low-res pixel space matching mvWidth x mvHeight per XeSS-FG Figure 2).
    xefg_swapchain_d3d12_resource_data_t mvData{};
    mvData.type = XEFG_SWAPCHAIN_RES_MOTION_VECTOR;
    mvData.validity = sdkValidity;
    mvData.resourceBase = {0, 0};
    mvData.resourceSize = {mvWidth, mvHeight};
    mvData.pResource = mvRes12;
    mvData.incomingState = sdkIncomingState;
    const xefg_swapchain_result_t mvRes =
        pfnTagFrameResource_(context_, sdkCmdList, frameId, &mvData);

    // 2. Tag Depth (same resolution as Motion Vectors: mvWidth x mvHeight).
    xefg_swapchain_d3d12_resource_data_t depthData{};
    depthData.type = XEFG_SWAPCHAIN_RES_DEPTH;
    depthData.validity = sdkValidity;
    depthData.resourceBase = {0, 0};
    depthData.resourceSize = {mvWidth, mvHeight};
    depthData.pResource = depthRes12;
    depthData.incomingState = sdkIncomingState;
    const xefg_swapchain_result_t depthRes =
        pfnTagFrameResource_(context_, sdkCmdList, frameId, &depthData);

    // 3. Tag optional HUD-less Color and UI textures (BackBuffer resolution & format).
    //    Per Intel XeSS-FG Developer Guide (UI Handling), tagging BOTH HUD-less and UI improves
    //    quality even with UI Interpolation (UiComposition=0) and eliminates HUD subtraction
    //    when UI Composition is enabled (UiComposition=1).
    bool hudlessTaggedOk = false;
    if (passHudlessColor_ && uiMode_ != XeSSFGUiMode::None && hudlessRes12 != nullptr)
    {
        xefg_swapchain_d3d12_resource_data_t hudlessData{};
        hudlessData.type = XEFG_SWAPCHAIN_RES_HUDLESS_COLOR;
        hudlessData.validity = sdkValidity;
        hudlessData.resourceBase = {0, 0};
        hudlessData.resourceSize = {backBufferWidth, backBufferHeight};
        hudlessData.pResource = hudlessRes12;
        hudlessData.incomingState = sdkIncomingState;
        const xefg_swapchain_result_t hRes =
            pfnTagFrameResource_(context_, sdkCmdList, frameId, &hudlessData);
        hudlessTaggedOk = SucceededResult(hRes);
    }

    bool uiTaggedOk = false;
    if (uiMode_ != XeSSFGUiMode::None && uiRes12 != nullptr)
    {
        xefg_swapchain_d3d12_resource_data_t uiData{};
        uiData.type = XEFG_SWAPCHAIN_RES_UI;
        uiData.validity = sdkValidity;
        uiData.resourceBase = {0, 0};
        uiData.resourceSize = {backBufferWidth, backBufferHeight};
        uiData.pResource = uiRes12;
        uiData.incomingState = sdkIncomingState;
        const xefg_swapchain_result_t uiRes =
            pfnTagFrameResource_(context_, sdkCmdList, frameId, &uiData);
        uiTaggedOk = SucceededResult(uiRes);
    }

    const bool hasRequiredUiCompInputs =
        (uiMode_ == XeSSFGUiMode::UiTexture)
            ? uiTaggedOk
            : ((uiMode_ == XeSSFGUiMode::BackBufferHudlessUiTexture)
                   ? (uiTaggedOk && hudlessTaggedOk)
                   : (uiTaggedOk || hudlessTaggedOk));
    const bool wantUiComp =
        uiCompositionConfig_ && (uiMode_ != XeSSFGUiMode::None) && hasRequiredUiCompInputs;
    if (wantUiComp != uiCompActive_)
        ApplyUiCompositionState(wantUiComp);

    if (!SucceededResult(mvRes) || !SucceededResult(depthRes))
    {
        if (errorWarnCount_ < 8)
        {
            ++errorWarnCount_;
            LogWarn("XESS_FG_TAG_RESOURCE_FAILED mv=" + std::string(ResultName(mvRes)) +
                    " depth=" + std::string(ResultName(depthRes)));
        }
        ApplySdkEnabled(false);
        lastFrameUsedHudless_ = false;
        lastFrameUsedUi_ = false;
        return false;
    }

    // 4. Tag Frame Constants with row-major unjittered viewMatrix / projectionMatrix,
    //    validated jitter in [-0.5, 0.5], and pixel-space low-res MV scale (1.0, 1.0).
    const bool jitterValid =
        std::isfinite(packet.jitterX) && std::isfinite(packet.jitterY) &&
        std::abs(packet.jitterX) <= 0.5f && std::abs(packet.jitterY) <= 0.5f;

    xefg_swapchain_frame_constant_data_t constData{};
    std::memcpy(constData.viewMatrix, packet.viewMatrix, sizeof(constData.viewMatrix));
    std::memcpy(constData.projectionMatrix, packet.projectionMatrix, sizeof(constData.projectionMatrix));
    constData.jitterOffsetX = jitterValid ? packet.jitterX : 0.0f;
    constData.jitterOffsetY = jitterValid ? packet.jitterY : 0.0f;
    // DecodedMotion is written by motion_depth_decode.hlsl in low-res (mvWidth x mvHeight)
    // pixel space (previousPos - currentPos). Per Intel XeSS-FG Developer Guide Figure 2,
    // low-res motion vectors are specified directly in input-grid pixels (scale = 1.0, 1.0)
    // and XeSS-FG internally upsamples them using resourceSize relative to BackBuffer size.
    constData.motionVectorScaleX = 1.0f;
    constData.motionVectorScaleY = 1.0f;
    constData.resetHistory = (packet.resetHistory || resetHistoryPending_ || !jitterValid) ? 1u : 0u;
    // Per Intel XeSS-FG Developer Guide (Frame Constants), frameRenderTime is deprecated and safe
    // to keep at 0.0f (passing sleep-excluded partial render time can skew MSHybrid/fallback pacing).
    constData.frameRenderTime = 0.0f;

    const xefg_swapchain_result_t constRes = pfnTagFrameConstants_(context_, frameId, &constData);
    const xefg_swapchain_result_t pidRes = pfnSetPresentId_(context_, frameId);
    if (!SucceededResult(constRes) || !SucceededResult(pidRes))
    {
        if (errorWarnCount_ < 8)
        {
            ++errorWarnCount_;
            LogWarn("XESS_FG_TAG_CONSTANTS_FAILED const=" + std::string(ResultName(constRes)) +
                    " presentId=" + std::string(ResultName(pidRes)));
        }
        resetHistoryPending_ = true;
        return false;
    }

    resetHistoryPending_ = false;
    lastFrameUsedHudless_ = hudlessTaggedOk;
    lastFrameUsedUi_ = uiTaggedOk;
    return true;
}

void XeSSFGController::OnAfterPresent()
{
    if (!available_ || !context_ || !pfnGetLastPresentStatus_)
        return;

    xefg_swapchain_present_status_t st{};
    const xefg_swapchain_result_t qRes = pfnGetLastPresentStatus_(context_, &st);
    if (!SucceededResult(qRes))
        return;

    lastFrameGenResult_ = st.frameGenResult;
    lastFramesPresented_ = (st.framesPresented > 0) ? st.framesPresented : 1u;
    ++totalBasePresents_;
    totalOutputFramesPresented_ += lastFramesPresented_;

    if (static_cast<int>(st.frameGenResult) < 0 && errorWarnCount_ < 10)
    {
        ++errorWarnCount_;
        std::ostringstream warn;
        warn << "XESS_FG_PRESENT_STATUS result=" << ResultName(st.frameGenResult)
             << " (" << static_cast<int>(st.frameGenResult) << ")"
             << " framesPresented=" << st.framesPresented
             << " fgEnabled=" << st.isFrameGenEnabled;
        LogWarn(warn.str());
    }
}

void XeSSFGController::Shutdown(bool processDetaching)
{
    if (processDetaching)
        return;

    // Persist any lazily compiled XeSS-FG PSOs before destroying the context & pipeline library.
    if (initialized_ && pipelineLibrary_)
        SavePipelineLibraryCacheIfNeeded();

    if (context_ && pfnDestroy_)
    {
        const xefg_swapchain_result_t res = pfnDestroy_(context_);
        LogInfo(std::string("XESS_FG_DESTROY result=") + ResultName(res) +
                " (" + std::to_string(static_cast<int>(res)) + ")");
        context_ = nullptr;
    }

    pipelineLibrary_.Reset();
    psoBlobStorage_.clear();
    psoBlobStorage_.shrink_to_fit();
    psoLoadedBytes_ = 0;
    psoCurrentBytes_ = 0;
    psoCacheHit_ = false;
    psoCacheSaved_ = false;
    psoBuildMs_ = 0.0;

    pendingBufferHeap_.Reset();
    pendingTextureHeap_.Reset();
    tempBufferHeap_.Reset();
    tempTextureHeap_.Reset();
    pendingBufferHeapSize_ = 0;
    pendingTextureHeapSize_ = 0;
    tempBufferHeapSize_ = 0;
    tempTextureHeapSize_ = 0;
    externalHeapsActive_ = false;
    externalHeapsHighPriority_ = false;

    available_ = false;
    initialized_ = false;
    userEnabled_ = false;
    sdkEnabled_ = false;
    menuPaused_ = false;
    pausedForFullscreen_ = false;
    uiCompActive_ = false;
    lastFrameUsedHudless_ = false;
    lastFrameUsedUi_ = false;
    debugFeatureApplied_ = false;
    sdkNumInterpolatedFrames_ = 0;

    pfnGetVersion_ = nullptr;
    pfnCreateContext_ = nullptr;
    pfnSetLoggingCallback_ = nullptr;
    pfnSetLatencyReduction_ = nullptr;
    pfnGetProperties_ = nullptr;
    pfnD3D12GetProperties_ = nullptr;
    pfnD3D12BuildPipelines_ = nullptr;
    pfnGetPipelineBuildStatus_ = nullptr;
    pfnInitFromSwapChain_ = nullptr;
    pfnGetInitParams_ = nullptr;
    pfnGetSwapChainPtr_ = nullptr;
    pfnUpdateExternalHeapOnResize_ = nullptr;
    pfnSetEnabled_ = nullptr;
    pfnSetNumInterpolatedFrames_ = nullptr;
    pfnSetSceneChangeThreshold_ = nullptr;
    pfnSetUiCompositionState_ = nullptr;
    pfnEnableDebugFeature_ = nullptr;
    pfnTagFrameConstants_ = nullptr;
    pfnTagFrameResource_ = nullptr;
    pfnSetPresentId_ = nullptr;
    pfnGetLastPresentStatus_ = nullptr;
    pfnDestroy_ = nullptr;

    if (module_)
    {
        FreeLibrary(module_);
        module_ = nullptr;
    }
}

void XeSSFGController::WriteStatusTo(XeSSFGStatus& s) const
{
    s.available = available_;
    s.initialized = initialized_;
    s.enabled = available_ && userEnabled_;
    s.menuPaused = available_ && userEnabled_ && menuPaused_;
    s.activelyGenerating = available_ && sdkEnabled_ && !menuPaused_ && !pausedForFullscreen_ && (lastFramesPresented_ > 1u);
    s.multiplier = (available_ && userEnabled_) ? multiplier_ : 1u;
    s.maxSupportedMultiplier = maxSupportedMultiplier_;
    s.targetOutputFps = targetOutputFps_;
    s.lastFramesPresented = lastFramesPresented_;
    s.lastFrameGenResult = static_cast<int32_t>(lastFrameGenResult_);
    s.lastFrameGenResultName = available_ ? ResultName(lastFrameGenResult_) : "NONE";
    s.uiCompositionConfigured = uiCompositionConfig_;
    s.uiCompositionEnabled = uiCompActive_;
    s.passHudlessColor = passHudlessColor_;
    s.sceneChangeThreshold = sceneChangeThreshold_;
    s.lastFrameUsedHudless = lastFrameUsedHudless_;
    s.lastFrameUsedUi = lastFrameUsedUi_;
    s.resourceValidity = resourceValidity_;
    s.zeroCopyValidityActive = (resourceValidity_ == XeSSFGResourceValidity::UntilNextPresent);
    s.debugFeature = debugFeature_;
    s.debugFeatureApplied = debugFeatureApplied_;
    s.externalHeapsActive = externalHeapsActive_;
    s.externalHeapsHighPriority = externalHeapsHighPriority_;
    s.externalHeapBytes = tempBufferHeapSize_ + tempTextureHeapSize_;
    s.pipelineLibraryActive = (pipelineLibrary_ != nullptr);
    s.pipelineCacheHit = psoCacheHit_;
    s.pipelineCacheSaved = psoCacheSaved_;
    s.pipelineCacheBytes = psoCurrentBytes_;
    s.pipelineBuildMs = psoBuildMs_;
    s.sdkNumInterpCallCount = sdkNumInterpCallCount_;
    s.versionMajor = version_.major;
    s.versionMinor = version_.minor;
    s.versionPatch = version_.patch;
    s.totalBasePresents = totalBasePresents_;
    s.totalOutputFramesPresented = totalOutputFramesPresented_;
    if (s.statusText != statusText_)
        s.statusText = statusText_;
}

XeSSFGStatus XeSSFGController::Status() const
{
    XeSSFGStatus s{};
    WriteStatusTo(s);
    return s;
}
} // namespace aco
