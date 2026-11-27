#include "proxy_swapchain.h"

#include <dxgi1_5.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <sstream>

#include "logger.h"
#include "taa_hooks.h"

using Microsoft::WRL::ComPtr;

namespace aco
{
namespace
{
using D3D12CreateDeviceFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);

inline int64_t ReadQpcNow()
{
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

DXGI_FORMAT StripSrgbFormat(DXGI_FORMAT fmt)
{
    if (fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    if (fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    return fmt;
}

DXGI_FORMAT TypelessCopyFamily(DXGI_FORMAT fmt)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
        return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    default:
        return fmt;
    }
}

bool AreFormatsCopyCompatible(DXGI_FORMAT a, DXGI_FORMAT b)
{
    if (a == DXGI_FORMAT_UNKNOWN || b == DXGI_FORMAT_UNKNOWN)
        return false;
    return TypelessCopyFamily(a) == TypelessCopyFamily(b);
}

D3D12_RESOURCE_BARRIER MakeTransition(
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

bool CheckFactoryAllowTearing(IUnknown* factoryObj)
{
    if (!factoryObj)
        return false;
    ComPtr<IDXGIFactory5> factory5;
    if (FAILED(factoryObj->QueryInterface(IID_PPV_ARGS(&factory5))) || !factory5)
        return false;
    BOOL supported = FALSE;
    const HRESULT hr = factory5->CheckFeatureSupport(
        DXGI_FEATURE_PRESENT_ALLOW_TEARING, &supported, sizeof(supported));
    return SUCCEEDED(hr) && supported == TRUE;
}

HRESULT SetHighResidencyPriority(
    ID3D12Device* device12, ID3D12Pageable* const* objs, UINT count)
{
    if (!device12 || !objs || count == 0)
        return E_INVALIDARG;
    ComPtr<ID3D12Device1> dev1;
    HRESULT hr = device12->QueryInterface(IID_PPV_ARGS(&dev1));
    if (FAILED(hr) || !dev1)
        return FAILED(hr) ? hr : E_NOINTERFACE;
    std::vector<D3D12_RESIDENCY_PRIORITY> prios(count, D3D12_RESIDENCY_PRIORITY_HIGH);
    return dev1->SetResidencyPriority(count, objs, prios.data());
}

constexpr uint32_t kMenuPauseEnterFrames = 6;
constexpr uint32_t kMenuPauseExitFrames = 10;
constexpr uint32_t kMenuPauseExitHysteresis = 40;
} // namespace

D3D12ProxySwapChain* D3D12ProxySwapChain::Create(
    IDXGIFactory* factory,
    ID3D11Device* device11,
    HWND hwnd,
    const DXGI_SWAP_CHAIN_DESC1& requestedDesc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,
    IDXGIOutput* restrictToOutput,
    const ModConfig& config,
    const std::wstring& dllSearchDir,
    const ProxySwapChainCallbacks& callbacks)
{
    auto* proxy = new (std::nothrow) D3D12ProxySwapChain();
    if (!proxy)
        return nullptr;
    if (!proxy->InitializeInternal(
            factory, device11, hwnd, requestedDesc, fullscreenDesc, restrictToOutput,
            config, dllSearchDir, callbacks))
    {
        proxy->Release();
        return nullptr;
    }
    return proxy;
}

D3D12ProxySwapChain::~D3D12ProxySwapChain()
{
    ShutdownForExit(false);
}

bool D3D12ProxySwapChain::InitializeInternal(
    IDXGIFactory* factory,
    ID3D11Device* device11,
    HWND hwnd,
    const DXGI_SWAP_CHAIN_DESC1& requestedDesc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,
    IDXGIOutput* restrictToOutput,
    const ModConfig& config,
    const std::wstring& dllSearchDir,
    const ProxySwapChainCallbacks& callbacks)
{
    ScopedHookBypass hookBypass;

    if (!factory || !device11 || !hwnd)
    {
        LogWarn("PROXY_SWAPCHAIN_FALLBACK invalid factory/device/hwnd");
        return false;
    }
    if (requestedDesc.SampleDesc.Count > 1)
    {
        LogWarn("PROXY_SWAPCHAIN_FALLBACK MSAA SwapChain unsupported; using native D3D11 SwapChain");
        return false;
    }
    if (fullscreenDesc && fullscreenDesc->Windowed == FALSE)
    {
        LogWarn("PROXY_SWAPCHAIN_FALLBACK exclusive fullscreen creation requested; using native D3D11 SwapChain");
        return false;
    }

    config_ = config;
    callbacks_ = callbacks;
    hwnd_ = hwnd;
    userWantsXeLL_ = config_.xellEnable;

    device11_ = device11;
    if (FAILED(device11_.As(&device11_1_)) || FAILED(device11_.As(&device11_5_)))
    {
        LogWarn("PROXY_SWAPCHAIN_FALLBACK ID3D11Device1/ID3D11Device5 unavailable");
        return false;
    }

    device11_->GetImmediateContext(&immCtx11_);
    if (!immCtx11_ || FAILED(immCtx11_.As(&immCtx4_)) || !immCtx4_)
    {
        LogWarn("PROXY_SWAPCHAIN_FALLBACK ID3D11DeviceContext4 unavailable");
        return false;
    }

    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIAdapter1> adapter1;
    if (FAILED(device11_.As(&dxgiDevice)) ||
        FAILED(dxgiDevice->GetAdapter(&adapter)) ||
        FAILED(adapter.As(&adapter1)))
    {
        LogWarn("PROXY_SWAPCHAIN_FALLBACK failed to resolve DXGI adapter from ID3D11Device");
        return false;
    }

    DXGI_ADAPTER_DESC1 adapterDesc{};
    adapter1->GetDesc1(&adapterDesc);

    // Reserve local VRAM budget softly via IDXGIAdapter3 (<= 70% of AvailableForReservation)
    // to prevent WDDM from paging out active XeSS-SR / XeSS-FG / SwapChain textures on 12 GB Arc GPUs.
    if (config_.proxyReserveVramMb > 0 && SUCCEEDED(adapter.As(&adapter3_)) && adapter3_)
    {
        DXGI_QUERY_VIDEO_MEMORY_INFO memInfo{};
        const HRESULT qHr = adapter3_->QueryVideoMemoryInfo(
            0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memInfo);
        if (SUCCEEDED(qHr))
        {
            const uint64_t requestedBytes =
                static_cast<uint64_t>(config_.proxyReserveVramMb) * 1024ull * 1024ull;
            const uint64_t safeCapBytes = (memInfo.AvailableForReservation * 70ull) / 100ull;
            const uint64_t targetBytes = std::min(requestedBytes, safeCapBytes);
            HRESULT rHr = S_FALSE;
            if (targetBytes > 0)
            {
                rHr = adapter3_->SetVideoMemoryReservation(
                    0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, targetBytes);
                if (SUCCEEDED(rHr))
                    reservedVramBytes_ = targetBytes;
            }
            if (IsLogLevelEnabled(LogLevel::Info))
            {
                std::ostringstream vmsg;
                vmsg << "VRAM_RESERVATION_APPLIED requestedMB=" << config_.proxyReserveVramMb
                     << " reservedMB=" << (reservedVramBytes_ / (1024ull * 1024ull))
                     << " availForResMB=" << (memInfo.AvailableForReservation / (1024ull * 1024ull))
                     << " budgetMB=" << (memInfo.Budget / (1024ull * 1024ull))
                     << " usageMB=" << (memInfo.CurrentUsage / (1024ull * 1024ull))
                     << " hr=" << FormatHResult(rHr);
                LogInfo(vmsg.str());
            }
        }
        else
        {
            LogWarn("VRAM_RESERVATION_SKIPPED QueryVideoMemoryInfo failed hr=" + FormatHResult(qHr));
        }
    }

    d3d12Module_ = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!d3d12Module_)
        d3d12Module_ = LoadLibraryW(L"d3d12.dll");
    if (!d3d12Module_)
    {
        LogWarn("PROXY_SWAPCHAIN_FALLBACK d3d12.dll unavailable");
        return false;
    }

    auto pfnD3D12CreateDevice =
        reinterpret_cast<D3D12CreateDeviceFn>(GetProcAddress(d3d12Module_, "D3D12CreateDevice"));
    if (!pfnD3D12CreateDevice)
    {
        LogWarn("PROXY_SWAPCHAIN_FALLBACK D3D12CreateDevice export missing");
        return false;
    }

    HRESULT hr = pfnD3D12CreateDevice(
        adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device12_));
    if (FAILED(hr))
        hr = pfnD3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device12_));
    if (FAILED(hr) || !device12_)
    {
        LogWarn("PROXY_SWAPCHAIN_FALLBACK D3D12CreateDevice failed hr=" + FormatHResult(hr));
        return false;
    }

    const LUID luid12 = device12_->GetAdapterLuid();
    if (luid12.HighPart != adapterDesc.AdapterLuid.HighPart ||
        luid12.LowPart != adapterDesc.AdapterLuid.LowPart)
    {
        LogWarn("PROXY_SWAPCHAIN_FALLBACK D3D12 device LUID mismatch with D3D11 adapter");
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC qDesc{};
    qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    hr = device12_->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&queue12_));
    if (FAILED(hr) || !queue12_)
    {
        LogWarn("PROXY_SWAPCHAIN_FALLBACK CreateCommandQueue failed hr=" + FormatHResult(hr));
        return false;
    }

    hr = device12_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence12_));
    if (FAILED(hr) || !fence12_)
    {
        LogWarn("PROXY_SWAPCHAIN_FALLBACK CreateFence(SHARED) failed hr=" + FormatHResult(hr));
        return false;
    }

    HANDLE sharedFenceHandle{};
    hr = device12_->CreateSharedHandle(
        fence12_.Get(), nullptr, GENERIC_ALL, nullptr, &sharedFenceHandle);
    if (FAILED(hr) || !sharedFenceHandle)
    {
        LogWarn("PROXY_SWAPCHAIN_FALLBACK CreateSharedHandle(fence) failed hr=" + FormatHResult(hr));
        return false;
    }

    hr = device11_5_->OpenSharedFence(sharedFenceHandle, IID_PPV_ARGS(&fence11_));
    CloseHandle(sharedFenceHandle);
    if (FAILED(hr) || !fence11_)
    {
        LogWarn("PROXY_SWAPCHAIN_FALLBACK OpenSharedFence failed hr=" + FormatHResult(hr));
        return false;
    }

    fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEvent_)
    {
        LogWarn("PROXY_SWAPCHAIN_FALLBACK CreateEventW failed");
        return false;
    }

    for (TransferSlot& slot : transferRing_)
    {
        hr = device12_->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator));
        if (FAILED(hr))
        {
            LogWarn("PROXY_SWAPCHAIN_FALLBACK CreateCommandAllocator failed hr=" + FormatHResult(hr));
            return false;
        }
        hr = device12_->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(), nullptr,
            IID_PPV_ARGS(&slot.list));
        if (FAILED(hr) || FAILED(slot.list->Close()))
        {
            LogWarn("PROXY_SWAPCHAIN_FALLBACK CreateCommandList failed hr=" + FormatHResult(hr));
            return false;
        }
    }

    ComPtr<IDXGIFactory4> factory4;
    if (FAILED(factory->QueryInterface(IID_PPV_ARGS(&factory4))) || !factory4)
    {
        ComPtr<IDXGIFactory4> adapterFactory;
        if (SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(&adapterFactory))))
            factory4 = adapterFactory;
    }
    if (!factory4)
    {
        LogWarn("PROXY_SWAPCHAIN_FALLBACK IDXGIFactory4 unavailable");
        return false;
    }

    allowTearing_ = CheckFactoryAllowTearing(factory4.Get());
    isFullscreen_ = false;

    uint32_t reqW = requestedDesc.Width;
    uint32_t reqH = requestedDesc.Height;
    if (reqW == 0 || reqH == 0)
    {
        RECT rc{};
        if (GetClientRect(hwnd, &rc))
        {
            if (reqW == 0) reqW = static_cast<uint32_t>(std::max<LONG>(1, rc.right - rc.left));
            if (reqH == 0) reqH = static_cast<uint32_t>(std::max<LONG>(1, rc.bottom - rc.top));
        }
    }

    gameFormat_ = (requestedDesc.Format != DXGI_FORMAT_UNKNOWN)
        ? requestedDesc.Format
        : DXGI_FORMAT_R8G8B8A8_UNORM;
    swapChainFormat_ = StripSrgbFormat(gameFormat_);
    bufferCount_ = std::max<uint32_t>(config.proxySwapChainBufferCount, 2u);
    if (requestedDesc.BufferCount > bufferCount_)
        bufferCount_ = std::min<uint32_t>(requestedDesc.BufferCount, 4u);

    auto createNativeD3D12SwapChain = [&](ComPtr<IDXGISwapChain3>& outSc3) -> bool {
        outSc3.Reset();
        DXGI_SWAP_CHAIN_DESC1 scDesc{};
        scDesc.Width = reqW;
        scDesc.Height = reqH;
        scDesc.Format = swapChainFormat_;
        scDesc.Stereo = FALSE;
        scDesc.SampleDesc.Count = 1;
        scDesc.SampleDesc.Quality = 0;
        scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scDesc.BufferCount = bufferCount_;
        scDesc.Scaling = requestedDesc.Scaling;
        scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scDesc.AlphaMode = requestedDesc.AlphaMode;
        scDesc.Flags = requestedDesc.Flags & ~DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE;
        if (allowTearing_)
            scDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

        ComPtr<IDXGISwapChain1> sc1;
        HRESULT scHr = factory4->CreateSwapChainForHwnd(
            queue12_.Get(), hwnd, &scDesc, fullscreenDesc, restrictToOutput, &sc1);
        if (FAILED(scHr) && allowTearing_)
        {
            allowTearing_ = false;
            scDesc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
            scHr = factory4->CreateSwapChainForHwnd(
                queue12_.Get(), hwnd, &scDesc, fullscreenDesc, restrictToOutput, &sc1);
        }
        if (FAILED(scHr) || !sc1 || FAILED(sc1.As(&outSc3)) || !outSc3)
        {
            LogWarn("PROXY_SWAPCHAIN_FALLBACK CreateSwapChainForHwnd(D3D12) failed hr=" + FormatHResult(scHr));
            return false;
        }
        return true;
    };

    if (!createNativeD3D12SwapChain(realSwapChain3_))
        return false;

    // Prevent DXGI's automatic Alt+Enter exclusive-fullscreen transition from breaking Flip-Model / XeSS-FG.
    const HRESULT mwaHr = factory4->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    if (FAILED(mwaHr))
        LogWarn("PROXY_SWAPCHAIN_MWA_FAILED hr=" + FormatHResult(mwaHr));

    DXGI_SWAP_CHAIN_DESC1 actualDesc{};
    if (SUCCEEDED(realSwapChain3_->GetDesc1(&actualDesc)))
    {
        width_ = actualDesc.Width;
        height_ = actualDesc.Height;
        bufferCount_ = actualDesc.BufferCount;
        swapChainFormat_ = actualDesc.Format;
        swapChainFlags_ = actualDesc.Flags;
    }
    else
    {
        width_ = reqW;
        height_ = reqH;
        swapChainFlags_ = 0;
    }

    // 1. Initialize Intel XeLL on the D3D12 device FIRST (required before XeSS-FG).
    if (!dllSearchDir.empty())
    {
        xell_.SetSearchDirectory(dllSearchDir);
        xefg_.SetSearchDirectory(dllSearchDir);
    }
    xell_.Initialize(device12_.Get(), config_);

    // 2. Initialize Intel XeSS-FG by cleanly transferring ownership of realSwapChain3_ (refcount == 1,
    //    realBackBuffers_ is still empty!). First tries high-priority external default heaps; if that
    //    fails, seamlessly retries with SDK internal heaps before falling back to plain D3D12 SwapChain.
    if (xell_.IsAvailable())
    {
        realBackBuffers_.clear();
        ComPtr<IDXGISwapChain3> wrappedSc3;
        bool fgInitOk = xefg_.InitializeFromSwapChain(
            device12_.Get(),
            queue12_.Get(),
            xell_.NativeContext(),
            realSwapChain3_.Detach(),
            width_,
            height_,
            swapChainFormat_,
            config_,
            wrappedSc3,
            /*allowExternalHeaps=*/true,
            adapter.Get());

        if ((!fgInitOk || !wrappedSc3) &&
            xefg_.LastInitUsedExternalHeaps() &&
            createNativeD3D12SwapChain(realSwapChain3_))
        {
            LogWarn("XESS_FG_EXTERNAL_HEAPS_RETRY retrying XeSS-FG init with SDK internal heaps");
            wrappedSc3.Reset();
            fgInitOk = xefg_.InitializeFromSwapChain(
                device12_.Get(),
                queue12_.Get(),
                xell_.NativeContext(),
                realSwapChain3_.Detach(),
                width_,
                height_,
                swapChainFormat_,
                config_,
                wrappedSc3,
                /*allowExternalHeaps=*/false,
                adapter.Get());
        }

        if (fgInitOk && wrappedSc3)
        {
            realSwapChain3_ = wrappedSc3;
            if (SUCCEEDED(realSwapChain3_->GetDesc1(&actualDesc)))
            {
                width_ = actualDesc.Width;
                height_ = actualDesc.Height;
                bufferCount_ = actualDesc.BufferCount;
                swapChainFormat_ = actualDesc.Format;
                swapChainFlags_ = actualDesc.Flags;
            }
        }
        else if (!realSwapChain3_ && !createNativeD3D12SwapChain(realSwapChain3_))
        {
            LogWarn("PROXY_SWAPCHAIN_FALLBACK failed to recreate D3D12 SwapChain after XeSS-FG fallback");
            return false;
        }
    }
    else if (config_.xessFgEnabled)
    {
        LogWarn("XESS_FG_UNAVAILABLE skipped because XeLL context is unavailable");
    }

    // 3. Configure XeLL sleep mode with TargetOutputFps cap when XeSS-FG is enabled.
    ApplyEffectiveXeLLSleepMode();

    // 4. Allocate D3D11 proxy BackBuffer, NT-shared transfer ring, and backbuffer refs on active SwapChain.
    if (!CreateSizeDependentResources())
    {
        LogWarn("PROXY_SWAPCHAIN_FALLBACK failed to allocate proxyBackBuffer11 / transferRing");
        return false;
    }

    fgDirectUavSupported_ = ProbeFgDirectUavSupport();
    fgCaptureNeeded_.store(xefg_.IsUserEnabled(), std::memory_order_release);
    PublishCachedStatuses();

    if (IsLogLevelEnabled(LogLevel::Info))
    {
        std::ostringstream info;
        info << "PROXY_SWAPCHAIN_CREATED adapter=\"" << Utf8FromWide(adapterDesc.Description) << "\""
             << " luid=" << FormatHex(luid12.HighPart, 8) << ':' << FormatHex(luid12.LowPart, 8)
             << " size=" << width_ << 'x' << height_
             << " gameFmt=" << FormatDxgiFormat(gameFormat_)
             << " scFmt=" << FormatDxgiFormat(swapChainFormat_)
             << " buffers=" << bufferCount_
             << " ringSlots=" << kTransferSlotCount
             << " ringFlags=" << FormatHex(static_cast<uint32_t>(transferRing_[0].resourceFlags), 2)
             << " ringCcs=" << (transferRing_[0].resourceFlags == D3D12_RESOURCE_FLAG_NONE ? "NONE(CCS)" : "SIMULT")
             << " tearing=" << (allowTearing_ ? 1 : 0)
             << " xellAvail=" << (xell_.IsAvailable() ? 1 : 0)
             << " xellOn=" << (xell_.IsEnabled() ? 1 : 0)
             << " fgAvail=" << (xefg_.IsAvailable() ? 1 : 0)
             << " fgOn=" << (xefg_.IsUserEnabled() ? 1 : 0)
             << " fgMult=" << xefg_.ActiveMultiplier() << "X"
             << " fgDirectUav=" << (fgDirectUavSupported_ ? 1 : 0);
        LogInfo(info.str());
    }
    return true;
}

bool D3D12ProxySwapChain::CreateSharedTexturePair(
    uint32_t w, uint32_t h, DXGI_FORMAT fmt,
    ComPtr<ID3D12Resource>& out12,
    ComPtr<ID3D11Texture2D>& out11,
    bool allowSimultaneousAccess,
    D3D12_RESOURCE_FLAGS* outFlags,
    bool preferUav,
    bool preferRtv)
{
    out11.Reset();
    out12.Reset();
    if (!device12_ || !device11_1_ || w == 0 || h == 0 || fmt == DXGI_FORMAT_UNKNOWN)
        return false;

    const D3D12_HEAP_PROPERTIES heap{
        D3D12_HEAP_TYPE_DEFAULT,
        D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN,
        1,
        1};

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Alignment = 0;
    desc.Width = w;
    desc.Height = h;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = fmt;
    desc.SampleDesc = {1, 0};
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

    // Candidate flag lists ordered from preferred capability down to guaranteed-compatible fallbacks.
    // - Non-UAV color/MV/Depth slots preserve lossless CCS (D3D12_RESOURCE_FLAG_NONE) when possible.
    // - Direct-UAV FG slots (HUD-less: UAV; UI: UAV + RTV for OSD) try UAV/RTV flags first and
    //   automatically fall back to CopyResource-only shared textures if a driver rejects UAV sharing.
    std::array<D3D12_RESOURCE_FLAGS, 6> candidates{};
    size_t candidateCount = 0;
    auto pushUnique = [&](D3D12_RESOURCE_FLAGS f) {
        for (size_t i = 0; i < candidateCount; ++i)
        {
            if (candidates[i] == f)
                return;
        }
        if (candidateCount < candidates.size())
            candidates[candidateCount++] = f;
    };

    const D3D12_RESOURCE_FLAGS kRt = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const D3D12_RESOURCE_FLAGS kUav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const D3D12_RESOURCE_FLAGS kSim = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;

    if (preferUav)
    {
        if (preferRtv)
        {
            if (allowSimultaneousAccess)
            {
                pushUnique(kRt | kUav | kSim);
                pushUnique(kSim);
                pushUnique(kRt | kSim);
                pushUnique(D3D12_RESOURCE_FLAG_NONE);
            }
            else
            {
                pushUnique(kRt | kUav);
                pushUnique(kRt | kUav | kSim);
                pushUnique(D3D12_RESOURCE_FLAG_NONE);
                pushUnique(kSim);
            }
        }
        else
        {
            if (allowSimultaneousAccess)
            {
                pushUnique(kUav | kSim);
                pushUnique(kRt | kUav | kSim);
                pushUnique(kSim);
                pushUnique(kRt | kSim);
                pushUnique(D3D12_RESOURCE_FLAG_NONE);
            }
            else
            {
                pushUnique(kUav);
                pushUnique(kUav | kSim);
                pushUnique(kRt | kUav | kSim);
                pushUnique(D3D12_RESOURCE_FLAG_NONE);
                pushUnique(kSim);
            }
        }
    }
    else if (allowSimultaneousAccess)
    {
        pushUnique(kSim);
        pushUnique(kRt | kSim);
        pushUnique(kRt | kUav | kSim);
        pushUnique(D3D12_RESOURCE_FLAG_NONE);
    }
    else
    {
        pushUnique(D3D12_RESOURCE_FLAG_NONE);
        pushUnique(kSim);
        pushUnique(kRt | kSim);
        pushUnique(kRt | kUav | kSim);
    }

    for (size_t i = 0; i < candidateCount; ++i)
    {
        const D3D12_RESOURCE_FLAGS flags = candidates[i];
        out11.Reset();
        out12.Reset();
        desc.Flags = flags;

        HRESULT hr = device12_->CreateCommittedResource(
            &heap,
            D3D12_HEAP_FLAG_SHARED,
            &desc,
            D3D12_RESOURCE_STATE_COMMON,
            nullptr,
            IID_PPV_ARGS(&out12));
        if (FAILED(hr) || !out12)
            continue;

        HANDLE sharedHandle{};
        hr = device12_->CreateSharedHandle(
            out12.Get(), nullptr, GENERIC_ALL, nullptr, &sharedHandle);
        if (FAILED(hr) || !sharedHandle)
            continue;

        hr = device11_1_->OpenSharedResource1(sharedHandle, IID_PPV_ARGS(&out11));
        CloseHandle(sharedHandle);
        if (FAILED(hr) || !out11)
            continue;

        if (outFlags)
            *outFlags = flags;
        return true;
    }

    out11.Reset();
    out12.Reset();
    return false;
}

bool D3D12ProxySwapChain::ProbeFgDirectUavSupport()
{
    if (!device11_ || !device12_ || swapChainFormat_ == DXGI_FORMAT_UNKNOWN)
        return false;

    const bool needSimult = (config_.xessFgResourceValidity != XeSSFGResourceValidity::OnlyNow);
    ComPtr<ID3D12Resource> probe12;
    ComPtr<ID3D11Texture2D> probe11;
    if (!CreateSharedTexturePair(
            16u, 16u, swapChainFormat_, probe12, probe11, needSimult,
            nullptr, /*preferUav=*/true, /*preferRtv=*/true))
    {
        return false;
    }

    D3D11_TEXTURE2D_DESC d11{};
    probe11->GetDesc(&d11);
    if ((d11.BindFlags & (D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET)) !=
        (D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET))
    {
        return false;
    }

    D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.Format = swapChainFormat_;
    uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    uavDesc.Texture2D.MipSlice = 0;
    ComPtr<ID3D11UnorderedAccessView> probeUav;
    if (FAILED(device11_->CreateUnorderedAccessView(probe11.Get(), &uavDesc, &probeUav)) || !probeUav)
        return false;

    ComPtr<ID3D11RenderTargetView> probeRtv;
    if (FAILED(device11_->CreateRenderTargetView(probe11.Get(), nullptr, &probeRtv)) || !probeRtv)
        return false;

    return true;
}

bool D3D12ProxySwapChain::EnsureSlotFgMotionDepth(TransferSlot& slot, uint32_t mvW, uint32_t mvH)
{
    if (mvW == 0 || mvH == 0)
        return false;
    if (slot.mvRes12 && slot.mvTex11 && slot.depthRes12 && slot.depthTex11 &&
        slot.mvWidth == mvW && slot.mvHeight == mvH)
    {
        return true;
    }
    slot.ResetFgMotionDepth();
    const bool needSimult = (config_.xessFgResourceValidity != XeSSFGResourceValidity::OnlyNow);
    if (!CreateSharedTexturePair(mvW, mvH, DXGI_FORMAT_R16G16_FLOAT, slot.mvRes12, slot.mvTex11, needSimult) ||
        !CreateSharedTexturePair(mvW, mvH, DXGI_FORMAT_R32_FLOAT, slot.depthRes12, slot.depthTex11, needSimult))
    {
        slot.ResetFgMotionDepth();
        return false;
    }
    slot.mvWidth = mvW;
    slot.mvHeight = mvH;
    ID3D12Pageable* fgObjs[2] = {slot.mvRes12.Get(), slot.depthRes12.Get()};
    SetHighResidencyPriority(device12_.Get(), fgObjs, 2);
    return true;
}

bool D3D12ProxySwapChain::EnsureSlotFgHudless(
    TransferSlot& slot, uint32_t w, uint32_t h, DXGI_FORMAT fmt)
{
    if (w == 0 || h == 0)
        return false;
    const DXGI_FORMAT targetFmt = (fmt != DXGI_FORMAT_UNKNOWN) ? fmt : swapChainFormat_;
    if (slot.hudlessRes12 && slot.hudlessTex11 &&
        slot.hudlessWidth == w && slot.hudlessHeight == h && slot.hudlessFormat == targetFmt)
    {
        return true;
    }
    slot.ResetFgHudless();
    const bool needSimult = (config_.xessFgResourceValidity != XeSSFGResourceValidity::OnlyNow);
    if (!CreateSharedTexturePair(
            w, h, targetFmt, slot.hudlessRes12, slot.hudlessTex11, needSimult,
            nullptr, /*preferUav=*/true, /*preferRtv=*/false))
    {
        slot.ResetFgHudless();
        return false;
    }

    D3D11_TEXTURE2D_DESC d11{};
    slot.hudlessTex11->GetDesc(&d11);
    if ((d11.BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0)
    {
        D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        uavDesc.Format = targetFmt;
        uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        uavDesc.Texture2D.MipSlice = 0;
        if (SUCCEEDED(device11_->CreateUnorderedAccessView(
                slot.hudlessTex11.Get(), &uavDesc, &slot.hudlessUav11)) &&
            slot.hudlessUav11)
        {
            slot.hudlessDirectUav = true;
        }
    }

    slot.hudlessWidth = w;
    slot.hudlessHeight = h;
    slot.hudlessFormat = targetFmt;
    ID3D12Pageable* hObj[1] = {slot.hudlessRes12.Get()};
    SetHighResidencyPriority(device12_.Get(), hObj, 1);
    return true;
}

bool D3D12ProxySwapChain::EnsureSlotFgUi(TransferSlot& slot, uint32_t uiW, uint32_t uiH, DXGI_FORMAT uiFmt)
{
    if (uiW == 0 || uiH == 0)
        return false;
    const DXGI_FORMAT targetFmt = (uiFmt != DXGI_FORMAT_UNKNOWN) ? uiFmt : swapChainFormat_;
    if (slot.uiRes12 && slot.uiTex11 && slot.uiWidth == uiW && slot.uiHeight == uiH && slot.uiFormat == targetFmt)
        return true;
    slot.ResetFgUi();
    const bool needSimult = (config_.xessFgResourceValidity != XeSSFGResourceValidity::OnlyNow);
    if (!CreateSharedTexturePair(
            uiW, uiH, targetFmt, slot.uiRes12, slot.uiTex11, needSimult,
            nullptr, /*preferUav=*/true, /*preferRtv=*/true))
    {
        slot.ResetFgUi();
        return false;
    }

    D3D11_TEXTURE2D_DESC d11{};
    slot.uiTex11->GetDesc(&d11);
    if ((d11.BindFlags & (D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET)) ==
        (D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET))
    {
        D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        uavDesc.Format = targetFmt;
        uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        uavDesc.Texture2D.MipSlice = 0;
        ComPtr<ID3D11UnorderedAccessView> uav;
        ComPtr<ID3D11RenderTargetView> probeRtv;
        if (SUCCEEDED(device11_->CreateUnorderedAccessView(slot.uiTex11.Get(), &uavDesc, &uav)) &&
            uav &&
            SUCCEEDED(device11_->CreateRenderTargetView(slot.uiTex11.Get(), nullptr, &probeRtv)) &&
            probeRtv)
        {
            slot.uiUav11 = std::move(uav);
            slot.uiDirectUav = true;
            slot.uiSupportsRtv = true;
        }
    }

    slot.uiWidth = uiW;
    slot.uiHeight = uiH;
    slot.uiFormat = targetFmt;
    ID3D12Pageable* uiObj[1] = {slot.uiRes12.Get()};
    SetHighResidencyPriority(device12_.Get(), uiObj, 1);
    return true;
}

bool D3D12ProxySwapChain::CreateSizeDependentResources()
{
    ReleaseSizeDependentResources();
    if (!device11_ || !device12_ || !realSwapChain3_ || width_ == 0 || height_ == 0)
        return false;

    realBackBuffers_.resize(bufferCount_);
    for (uint32_t i = 0; i < bufferCount_; ++i)
    {
        const HRESULT hr = realSwapChain3_->GetBuffer(i, IID_PPV_ARGS(&realBackBuffers_[i]));
        if (FAILED(hr) || !realBackBuffers_[i])
        {
            LogError("ProxySwapChain realSwapChain3->GetBuffer(" + std::to_string(i) +
                     ") failed hr=" + FormatHResult(hr));
            ReleaseSizeDependentResources();
            return false;
        }
    }

    D3D11_TEXTURE2D_DESC bbDesc{};
    bbDesc.Width = width_;
    bbDesc.Height = height_;
    bbDesc.MipLevels = 1;
    bbDesc.ArraySize = 1;
    bbDesc.Format = gameFormat_;
    bbDesc.SampleDesc.Count = 1;
    bbDesc.Usage = D3D11_USAGE_DEFAULT;
    bbDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    HRESULT hr = device11_->CreateTexture2D(&bbDesc, nullptr, &proxyBackBuffer11_);
    if (FAILED(hr) || !proxyBackBuffer11_)
    {
        LogError("ProxySwapChain CreateTexture2D(proxyBackBuffer11) failed hr=" + FormatHResult(hr));
        ReleaseSizeDependentResources();
        return false;
    }

    for (TransferSlot& slot : transferRing_)
    {
        // BackBuffer color transfer slots are always explicitly transitioned COMMON -> COPY_SOURCE -> COMMON;
        // try D3D12_RESOURCE_FLAG_NONE first to preserve GPU CCS memory compression.
        if (!CreateSharedTexturePair(
                width_, height_, swapChainFormat_, slot.res12, slot.tex11,
                /*allowSimultaneousAccess=*/false, &slot.resourceFlags))
        {
            LogError("ProxySwapChain CreateSharedTexturePair(color) failed");
            ReleaseSizeDependentResources();
            return false;
        }
    }

    // NOTE: DXGI-owned SwapChain backbuffers (realBackBuffers_) are residency-managed by DXGI;
    // calling ID3D12Device1::SetResidencyPriority on them violates D3D12 rules (E_INVALIDARG /
    // device removal on Intel Arc). Apply HIGH residency priority ONLY to our committed transferRing_
    // resources (color, MV, Depth, UI) and XeSS-FG external default heaps.
    std::vector<ID3D12Pageable*> highPrioObjs;
    highPrioObjs.reserve(transferRing_.size());
    for (const TransferSlot& slot : transferRing_)
    {
        if (slot.res12)
            highPrioObjs.push_back(slot.res12.Get());
    }
    const HRESULT prioHr = SetHighResidencyPriority(
        device12_.Get(), highPrioObjs.data(), static_cast<UINT>(highPrioObjs.size()));
    if (!residencyPriorityLogged_)
    {
        residencyPriorityLogged_ = true;
        LogInfo("D3D12_RESIDENCY_PRIORITY_HIGH applied=" + std::to_string(SUCCEEDED(prioHr) ? 1 : 0) +
                " resources=" + std::to_string(highPrioObjs.size()) +
                " hr=" + FormatHResult(prioHr));
    }
    return true;
}

void D3D12ProxySwapChain::ReleaseSizeDependentResources()
{
    gammaMatch_.ReleaseSizeDependentResources();
    proxyBackBuffer11_.Reset();
    for (TransferSlot& slot : transferRing_)
        slot.ResetTextures();
    realBackBuffers_.clear();
}

uint64_t D3D12ProxySwapChain::CompletedFence() const
{
    return fence12_ ? fence12_->GetCompletedValue() : 0;
}

bool D3D12ProxySwapChain::WaitForFenceValue(uint64_t targetFence, uint32_t timeoutMs)
{
    if (!fence12_ || targetFence == 0)
        return true;
    uint64_t completed = CompletedFence();
    if (completed == UINT64_MAX)
        return false; // Device removed
    if (completed >= targetFence)
        return true;
    if (!fenceEvent_)
        return false;

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;)
    {
        // Reset before SetEventOnCompletion so a stale signaled event from an earlier timeout
        // can NEVER cause WaitForSingleObject to return prematurely before GPU completion.
        ResetEvent(fenceEvent_);
        const HRESULT hr = fence12_->SetEventOnCompletion(targetFence, fenceEvent_);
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
        const DWORD waitRes = WaitForSingleObject(fenceEvent_, waitMs);

        completed = CompletedFence();
        if (completed == UINT64_MAX)
            return false;
        if (completed >= targetFence)
            return true;
        if (waitRes != WAIT_OBJECT_0)
            return false;
    }
}

bool D3D12ProxySwapChain::WaitForGpuIdleLocked(uint32_t timeoutMs)
{
    // Signal a FRESH fence on queue12_ so ALL post-Present GPU workloads (including libxess_fg.dll's
    // asynchronous interpolation compute & paced presents) are completely drained before any state
    // change (xefgSwapChainSetEnabled / SetNumInterpolatedFrames / xellSetSleepMode / Resize / Exit).
    if (queue12_ && fence12_)
    {
        const uint64_t flushFence = ++nextFence_;
        if (SUCCEEDED(queue12_->Signal(fence12_.Get(), flushFence)))
        {
            lastSubmittedFence_ = flushFence;
            return WaitForFenceValue(flushFence, timeoutMs);
        }
    }
    return WaitForFenceValue(lastSubmittedFence_, timeoutMs);
}

bool D3D12ProxySwapChain::WaitForGpuIdle(uint32_t timeoutMs)
{
    std::lock_guard<std::mutex> lock(mutex_);
    return WaitForGpuIdleLocked(timeoutMs);
}

void D3D12ProxySwapChain::ApplyEffectiveXeLLSleepModeFor(bool fgEffectivelyActive, uint32_t fgMult)
{
    if (!xell_.IsAvailable())
        return;

    if (fgEffectivelyActive)
    {
        // Empirically verified on Intel Arc A730M (libxell.dll 1.3.2 + libxess_fg.dll 1.3.1):
        // xellSetSleepMode(minimumIntervalUs) caps BASE (application-rendered) frame rate, NOT
        // post-FG output frame rate (6944 us produced 143.8 base FPS / 287.6 out FPS).
        // Scale by active multiplier so output FPS targets TargetOutputFps cleanly:
        //   2X -> 13888 us (72 base -> 144 out)
        //   3X -> 20833 us (48 base -> 144 out)
        //   4X -> 27777 us (36 base -> 144 out)
        const uint32_t mult = std::max<uint32_t>(1u, fgMult);
        const uint32_t targetOutFps = config_.xessFgTargetOutputFps;
        const uint32_t minUs = (targetOutFps > 0)
            ? static_cast<uint32_t>((1000000ull * mult) / targetOutFps)
            : ((config_.xellFpsLimit > 0) ? (1000000u / config_.xellFpsLimit) : 0u);
        const uint32_t displayCap = (targetOutFps > 0) ? targetOutFps : config_.xellFpsLimit;
        xell_.SetSleepModeIntervalUs(true, config_.xellBoost, minUs, displayCap);
    }
    else if (xefg_.IsAvailable() && xefg_.IsUserEnabled() && (fgMenuPaused_ || isFullscreen_))
    {
        // World Map / Menu auto-pause or exclusive fullscreen: keep XeLL low-latency ON (as required
        // while FG context is live) while lifting the base FPS cap to xellFpsLimit (0 = uncapped).
        xell_.SetSleepMode(true, config_.xellBoost, config_.xellFpsLimit);
    }
    else
    {
        xell_.SetSleepMode(userWantsXeLL_, config_.xellBoost, config_.xellFpsLimit);
    }
}

void D3D12ProxySwapChain::ApplyEffectiveXeLLSleepMode()
{
    const bool fgEffectivelyActive =
        xefg_.IsAvailable() && xefg_.IsUserEnabled() && !fgMenuPaused_ && !isFullscreen_;
    ApplyEffectiveXeLLSleepModeFor(fgEffectivelyActive, xefg_.ActiveMultiplier());
}

void D3D12ProxySwapChain::UpdateMenuAutoPause(const FgFramePacket& fgFrame)
{
    const uint32_t thresh = config_.xessFgAutoPauseMenuDrawThreshold;
    if (thresh == 0 || !xefg_.IsAvailable() || !xefg_.IsUserEnabled())
    {
        if (fgMenuPaused_ || fgCb2Paused_)
        {
            const bool wasPaused = fgMenuPaused_;
            fgMenuPaused_ = false;
            fgCb2Paused_ = false;
            if (wasPaused)
                xefg_.SetMenuPaused(false);
            if (callbacks_.onMenuPauseChanged)
                callbacks_.onMenuPauseChanged(false, false);
        }
        menuLowDrawStreak_ = 0;
        menuHighDrawStreak_ = 0;
        return;
    }

    if (!fgFrame.hasDrawIndirectCount)
        return;

    const uint32_t drawInd = fgFrame.drawIndirectCount;
    const uint32_t exitThresh = thresh + kMenuPauseExitHysteresis;

    if (!fgMenuPaused_)
    {
        menuHighDrawStreak_ = 0;
        if (drawInd < thresh)
        {
            ++menuLowDrawStreak_;
            if (menuLowDrawStreak_ >= kMenuPauseEnterFrames)
            {
                // Safe pause order: drain queue12 -> xefgSwapChainSetEnabled(0) -> lift XeLL cap.
                WaitForGpuIdleLocked(5000);
                fgMenuPaused_ = true;
                fgCb2Paused_ = true;
                menuLowDrawStreak_ = 0;
                xefg_.SetMenuPaused(true);
                ApplyEffectiveXeLLSleepMode();
                PublishCachedStatuses();
                if (callbacks_.onMenuPauseChanged)
                    callbacks_.onMenuPauseChanged(true, true);

                if (IsLogLevelEnabled(LogLevel::Info))
                {
                    std::ostringstream msg;
                    msg << "XESS_FG_MENU_PAUSE active=1 drawInd=" << drawInd
                        << " thresh=" << thresh
                        << " mult=" << xefg_.ActiveMultiplier() << "X"
                        << " xellMinUs=" << xell_.Status().minimumIntervalUs
                        << " frame=" << frameIndex_;
                    LogInfo(msg.str());
                    FlushLogger();
                }
            }
        }
        else
        {
            menuLowDrawStreak_ = 0;
        }
    }
    else
    {
        menuLowDrawStreak_ = 0;
        if (drawInd >= exitThresh)
        {
            if (fgCb2Paused_)
            {
                // 1st high-draw frame while exiting MENU_PAUSE: re-enable CPU cb2 tracking immediately
                // so fresh camera matrices are already warm well before exit hysteresis completes.
                fgCb2Paused_ = false;
                menuHighDrawStreak_ = 1;
                if (callbacks_.onMenuPauseChanged)
                    callbacks_.onMenuPauseChanged(true, false);
            }
            else if (fgFrame.valid3dFrame)
            {
                ++menuHighDrawStreak_;
                if (menuHighDrawStreak_ >= kMenuPauseExitFrames)
                {
                    // Safe resume order: drain queue12 -> restore XeLL base-FPS cap FIRST -> unpause FG (resetHistory=1).
                    WaitForGpuIdleLocked(5000);
                    fgMenuPaused_ = false;
                    fgCb2Paused_ = false;
                    menuHighDrawStreak_ = 0;
                    ApplyEffectiveXeLLSleepMode();
                    xefg_.SetMenuPaused(false);
                    PublishCachedStatuses();
                    if (callbacks_.onMenuPauseChanged)
                        callbacks_.onMenuPauseChanged(false, false);

                    if (IsLogLevelEnabled(LogLevel::Info))
                    {
                        std::ostringstream msg;
                        msg << "XESS_FG_MENU_PAUSE active=0 drawInd=" << drawInd
                            << " exitThresh=" << exitThresh
                            << " mult=" << xefg_.ActiveMultiplier() << "X"
                            << " xellMinUs=" << xell_.Status().minimumIntervalUs
                            << " frame=" << frameIndex_;
                        LogInfo(msg.str());
                        FlushLogger();
                    }
                }
            }
            else
            {
                menuHighDrawStreak_ = 0;
            }
        }
        else
        {
            menuHighDrawStreak_ = 0;
            if (!fgCb2Paused_)
            {
                fgCb2Paused_ = true;
                if (callbacks_.onMenuPauseChanged)
                    callbacks_.onMenuPauseChanged(true, true);
            }
        }
    }
}

void D3D12ProxySwapChain::PublishCachedStatuses()
{
    std::lock_guard<std::mutex> lock(statusMutex_);
    xell_.WriteStatusTo(cachedXellStatus_);
    xefg_.WriteStatusTo(cachedFgStatus_);
}

void D3D12ProxySwapChain::RequestToggleXeLL()
{
    pendingXeLLToggleCount_.fetch_add(1, std::memory_order_release);
}

void D3D12ProxySwapChain::RequestCycleXeSSFG()
{
    pendingXeSSFGCycleCount_.fetch_add(1, std::memory_order_release);
}

bool D3D12ProxySwapChain::NotifyRenderSubmitStart()
{
    // Lock-free with respect to ProxySwapChain::mutex_ (XeLLController uses its own markerMutex_
    // which is never held across xellSleep), so ExecuteCapturedFrame can call this from any thread.
    return xell_.OnEarlyRenderSubmitStart();
}

void D3D12ProxySwapChain::SetXeSSFGUiCompositionImmediate(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!xefg_.IsAvailable())
        return;
    WaitForGpuIdleLocked(5000);
    xefg_.SetUiCompositionConfigured(enabled);
    PublishCachedStatuses();
    LogInfo(std::string("XESS_FG_UI_COMPOSITION configured=") + (enabled ? "1" : "0"));
}

void D3D12ProxySwapChain::SetXeLLEnabledImmediate(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!xell_.IsAvailable())
        return;
    userWantsXeLL_ = enabled;
    WaitForGpuIdleLocked(5000);
    ApplyEffectiveXeLLSleepMode();
    PublishCachedStatuses();
    if (IsLogLevelEnabled(LogLevel::Info))
    {
        LogInfo(std::string("HOTKEY_XELL enabled=") + (xell_.IsEnabled() ? "1" : "0") +
                " boost=" + (config_.xellBoost ? "1" : "0") +
                " fpsLimit=" + std::to_string(xell_.Status().fpsLimit) +
                " minIntervalUs=" + std::to_string(xell_.Status().minimumIntervalUs));
    }
}

void D3D12ProxySwapChain::SetXeSSFGModeImmediate(bool enabled, uint32_t multiplier)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!xefg_.IsAvailable())
        return;

    // Drain ALL post-Present libxess_fg GPU work on queue12_ before changing FG or XeLL state.
    WaitForGpuIdleLocked(5000);
    if (!enabled)
    {
        // Turning OFF: disable FG FIRST -> then lift XeLL FPS cap.
        fgMenuPaused_ = false;
        fgCb2Paused_ = false;
        menuLowDrawStreak_ = 0;
        menuHighDrawStreak_ = 0;
        xefg_.SetMode(false, multiplier);
        ApplyEffectiveXeLLSleepMode();
        if (callbacks_.onMenuPauseChanged)
            callbacks_.onMenuPauseChanged(false, false);
    }
    else
    {
        // Turning ON / switching multiplier: set XeLL sleep mode FIRST -> then apply FG mode.
        const uint32_t clampedMult = std::clamp<uint32_t>(
            multiplier, 2u, std::min<uint32_t>(4u, std::max<uint32_t>(2u, xefg_.MaxSupportedMultiplier())));
        ApplyEffectiveXeLLSleepModeFor(!fgMenuPaused_ && !isFullscreen_, clampedMult);
        xefg_.SetMode(true, clampedMult);
        if (xefg_.ActiveMultiplier() != clampedMult)
            ApplyEffectiveXeLLSleepMode();
    }

    fgCaptureNeeded_.store(xefg_.IsUserEnabled(), std::memory_order_release);
    PublishCachedStatuses();
    if (callbacks_.onFgStateChanged)
        callbacks_.onFgStateChanged(xefg_.IsUserEnabled(), xefg_.ActiveMultiplier());

    if (IsLogLevelEnabled(LogLevel::Info))
    {
        const XeSSFGStatus st = xefg_.Status();
        std::ostringstream msg;
        msg << "HOTKEY_F8 xessFg=" << (st.enabled ? "on" : "off")
            << " mult=" << st.multiplier
            << " menuPaused=" << (st.menuPaused ? 1 : 0)
            << " targetFps=" << ((st.enabled && !st.menuPaused) ? config_.xessFgTargetOutputFps : config_.xellFpsLimit)
            << " xellMinUs=" << xell_.Status().minimumIntervalUs;
        LogInfo(msg.str());
    }
}

void D3D12ProxySwapChain::ApplyPendingXeSSFGChange()
{
    const uint32_t presses = pendingXeSSFGCycleCount_.exchange(0, std::memory_order_acq_rel);
    if (presses == 0 || !xefg_.IsAvailable())
        return;

    // Coalesce ALL accumulated F8 presses into a SINGLE target state (at most ONE SDK transition per frame).
    const bool prevEnabled = xefg_.IsUserEnabled();
    const uint32_t prevMult = xefg_.ActiveMultiplier();
    bool targetEnabled = false;
    uint32_t targetMult = 2u;
    xefg_.ComputeCycledMode(presses, targetEnabled, targetMult);

    if (targetEnabled == prevEnabled && (!targetEnabled || targetMult == prevMult))
    {
        if (IsLogLevelEnabled(LogLevel::Info))
        {
            LogInfo("HOTKEY_F8 coalesced presses=" + std::to_string(presses) +
                    " result=unchanged (" + (prevEnabled ? (std::to_string(prevMult) + "X") : std::string("off")) +
                    ") frame=" + std::to_string(frameIndex_));
            FlushLogger();
        }
        return;
    }

    WaitForGpuIdleLocked(5000);
    if (!targetEnabled)
    {
        // Turning OFF: drain queue12 -> xefgSwapChainSetEnabled(0) -> lift XeLL cap.
        fgMenuPaused_ = false;
        fgCb2Paused_ = false;
        menuLowDrawStreak_ = 0;
        menuHighDrawStreak_ = 0;
        xefg_.SetMode(false, targetMult);
        ApplyEffectiveXeLLSleepMode();
        if (callbacks_.onMenuPauseChanged)
            callbacks_.onMenuPauseChanged(false, false);
    }
    else
    {
        // Turning ON / changing multiplier: drain queue12 -> set XeLL cap FIRST -> apply FG mode once.
        ApplyEffectiveXeLLSleepModeFor(!fgMenuPaused_ && !isFullscreen_, targetMult);
        xefg_.SetMode(true, targetMult);
        if (xefg_.ActiveMultiplier() != targetMult)
            ApplyEffectiveXeLLSleepMode();
    }

    fgCaptureNeeded_.store(xefg_.IsUserEnabled(), std::memory_order_release);
    PublishCachedStatuses();
    if (callbacks_.onFgStateChanged)
        callbacks_.onFgStateChanged(xefg_.IsUserEnabled(), xefg_.ActiveMultiplier());

    if (IsLogLevelEnabled(LogLevel::Info))
    {
        const XeSSFGStatus st = xefg_.Status();
        std::ostringstream msg;
        msg << "HOTKEY_F8 presses=" << presses
            << " xessFg=" << (st.enabled ? "on" : "off")
            << " mult=" << st.multiplier
            << " menuPaused=" << (st.menuPaused ? 1 : 0)
            << " targetFps=" << ((st.enabled && !st.menuPaused) ? config_.xessFgTargetOutputFps : config_.xellFpsLimit)
            << " xellMinUs=" << xell_.Status().minimumIntervalUs
            << " frame=" << frameIndex_;
        LogInfo(msg.str());
        FlushLogger();
    }
}

void D3D12ProxySwapChain::ApplyPendingXeLLToggle()
{
    const uint32_t toggles = pendingXeLLToggleCount_.exchange(0, std::memory_order_acq_rel);
    if ((toggles & 1u) == 0 || !xell_.IsAvailable())
        return;

    if (xefg_.IsAvailable() && xefg_.IsUserEnabled())
    {
        if (IsLogLevelEnabled(LogLevel::Info))
        {
            LogInfo("HOTKEY_XELL kept ON because Intel XeSS-FG requires active XeLL (turn off XeSS-FG with F8 first)");
            FlushLogger();
        }
        return;
    }

    userWantsXeLL_ = !xell_.IsEnabled();
    WaitForGpuIdleLocked(5000);
    ApplyEffectiveXeLLSleepMode();
    PublishCachedStatuses();

    if (IsLogLevelEnabled(LogLevel::Info))
    {
        std::ostringstream msg;
        msg << "HOTKEY_XELL enabled=" << (xell_.IsEnabled() ? 1 : 0)
            << " boost=" << (config_.xellBoost ? 1 : 0)
            << " fpsLimit=" << xell_.Status().fpsLimit
            << " frame=" << frameIndex_;
        LogInfo(msg.str());
        FlushLogger();
    }
}

bool D3D12ProxySwapChain::RefreshXeLLReportsNow()
{
    std::lock_guard<std::mutex> lock(mutex_);
    const bool ok = xell_.RefreshFrameReports(true);
    PublishCachedStatuses();
    return ok;
}

XeLLStatus D3D12ProxySwapChain::GetXeLLStatus() const
{
    std::lock_guard<std::mutex> lock(statusMutex_);
    return cachedXellStatus_;
}

XeSSFGStatus D3D12ProxySwapChain::GetXeSSFGStatus() const
{
    std::lock_guard<std::mutex> lock(statusMutex_);
    return cachedFgStatus_;
}

ProxyOsdMetrics D3D12ProxySwapChain::GetOsdMetrics() const
{
    std::lock_guard<std::mutex> lock(statusMutex_);
    ProxyOsdMetrics out{};
    out.xellAvailable = cachedXellStatus_.available;
    out.xellEnabled = cachedXellStatus_.enabled;
    out.xellLatencyMs = cachedXellStatus_.totalLatencyMs;
    out.fgAvailable = cachedFgStatus_.available;
    out.fgEnabled = cachedFgStatus_.enabled;
    out.fgMenuPaused = cachedFgStatus_.menuPaused;
    out.fgActive = cachedFgStatus_.activelyGenerating;
    out.fgMultiplier = cachedFgStatus_.multiplier;
    out.fgTargetOutputFps = cachedFgStatus_.targetOutputFps;
    out.totalOutputFramesPresented = cachedFgStatus_.totalOutputFramesPresented;
    return out;
}

ProxySwapChainPerf D3D12ProxySwapChain::ConsumePerf()
{
    std::lock_guard<std::mutex> lock(perfMutex_);
    ProxySwapChainPerf out = perf_;
    perf_ = {};
    return out;
}

void D3D12ProxySwapChain::ShutdownForExit(bool processDetaching)
{
    if (processDetaching)
    {
        xefg_.Shutdown(true);
        xell_.Shutdown(true);
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (shutdownDone_)
        return;
    shutdownDone_ = true;

    ScopedHookBypass hookBypass;
    WaitForGpuIdleLocked(10000);

    // Strict XeSS-FG + XeLL shutdown order (per XeSS-FG Developer Guide):
    // 1. Release all backbuffers, gamma-match pass resources, and transfer ring references.
    ReleaseSizeDependentResources();
    gammaMatch_.Reset();
    for (TransferSlot& slot : transferRing_)
        slot.ResetAll();

    // 2. Release wrapped IDXGISwapChain3 BEFORE xefgSwapChainDestroy so refcount reaches 0.
    realSwapChain3_.Reset();

    // 3. Destroy XeSS-FG BEFORE XeLL (XeSS-FG holds a reference to XeLL).
    xefg_.Shutdown(false);

    // 4. Destroy XeLL AFTER XeSS-FG, BEFORE D3D12 device.
    xell_.Shutdown(false);

    if (adapter3_ && reservedVramBytes_ > 0)
    {
        adapter3_->SetVideoMemoryReservation(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, 0);
        reservedVramBytes_ = 0;
    }
    adapter3_.Reset();

    if (fenceEvent_)
    {
        CloseHandle(fenceEvent_);
        fenceEvent_ = nullptr;
    }

    fence11_.Reset();
    fence12_.Reset();
    queue12_.Reset();
    device12_.Reset();
    immCtx4_.Reset();
    immCtx11_.Reset();
    device11_5_.Reset();
    device11_1_.Reset();
    device11_.Reset();

    if (d3d12Module_)
    {
        FreeLibrary(d3d12Module_);
        d3d12Module_ = nullptr;
    }
}

// --- IUnknown ---
HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::QueryInterface(REFIID riid, void** ppvObject)
{
    if (!ppvObject)
        return E_POINTER;
    *ppvObject = nullptr;
    if (riid == __uuidof(IUnknown) ||
        riid == __uuidof(IDXGIObject) ||
        riid == __uuidof(IDXGIDeviceSubObject) ||
        riid == __uuidof(IDXGISwapChain) ||
        riid == __uuidof(IDXGISwapChain1) ||
        riid == __uuidof(IDXGISwapChain2) ||
        riid == __uuidof(IDXGISwapChain3))
    {
        *ppvObject = static_cast<IDXGISwapChain3*>(this);
        AddRef();
        return S_OK;
    }
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE D3D12ProxySwapChain::AddRef()
{
    return refs_.fetch_add(1, std::memory_order_relaxed) + 1;
}

ULONG STDMETHODCALLTYPE D3D12ProxySwapChain::Release()
{
    const ULONG next = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (next == 0)
        delete this;
    return next;
}

// --- IDXGIObject ---
HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::SetPrivateData(
    REFGUID Name, UINT DataSize, const void* pData)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->SetPrivateData(Name, DataSize, pData) : E_FAIL;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::SetPrivateDataInterface(
    REFGUID Name, const IUnknown* pUnknown)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->SetPrivateDataInterface(Name, pUnknown) : E_FAIL;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::GetPrivateData(
    REFGUID Name, UINT* pDataSize, void* pData)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->GetPrivateData(Name, pDataSize, pData) : E_FAIL;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::GetParent(REFIID riid, void** ppParent)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->GetParent(riid, ppParent) : E_FAIL;
}

// --- IDXGIDeviceSubObject ---
HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::GetDevice(REFIID riid, void** ppDevice)
{
    if (!ppDevice)
        return E_POINTER;
    *ppDevice = nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!device11_)
        return E_FAIL;
    return device11_->QueryInterface(riid, ppDevice);
}

// --- IDXGISwapChain ---
HRESULT D3D12ProxySwapChain::PresentImpl(
    UINT syncInterval, UINT flags, const DXGI_PRESENT_PARAMETERS* presentParams)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;

    if (!realSwapChain3_)
        return DXGI_ERROR_DEVICE_REMOVED;

    if ((flags & DXGI_PRESENT_TEST) != 0)
    {
        return presentParams
            ? realSwapChain3_->Present1(syncInterval, flags, presentParams)
            : realSwapChain3_->Present(syncInterval, flags);
    }

    if (!proxyBackBuffer11_ || realBackBuffers_.empty())
        return DXGI_ERROR_INVALID_CALL;

    lastSyncInterval_.store(syncInterval, std::memory_order_relaxed);

    // 1. Acquire latest TAA FG frame packet (decodedMotion + deviceDepth + captured UI + CameraMatrices + drawInd).
    FgFramePacket fgFrame{};
    if (callbacks_.onAcquireFgFrame)
        fgFrame = callbacks_.onAcquireFgFrame();

    // 1b. World Map / Menu auto-pause hysteresis (enter after 6 low-draw frames, exit after 10 high-draw frames).
    UpdateMenuAutoPause(fgFrame);

    const bool fgWantThisFrame =
        xefg_.IsAvailable() &&
        xefg_.IsUserEnabled() &&
        !fgMenuPaused_ &&
        !isFullscreen_ &&
        fgFrame.valid3dFrame &&
        fgFrame.decodedMotion11 != nullptr &&
        fgFrame.deviceDepth11 != nullptr &&
        fgFrame.mvWidth > 0 && fgFrame.mvHeight > 0;

    // If transitioning from active SDK interpolation into a non-3D/loading/standby frame, drain
    // queue12_ FIRST so xefgSwapChainSetEnabled(0) never races with in-flight interpolation work.
    if (!fgWantThisFrame && xefg_.IsSdkEnabled())
    {
        WaitForGpuIdleLocked(5000);
        xefg_.DisableSdkForStandby();
        PublishCachedStatuses();
    }

    bool fgWantHudlessThisFrame = false;
    if (fgWantThisFrame &&
        config_.xessFgPassHudlessColor &&
        (config_.xessFgUiMode != XeSSFGUiMode::None) &&
        fgFrame.hudlessColor11 != nullptr &&
        fgFrame.hudlessWidth == width_ &&
        fgFrame.hudlessHeight == height_)
    {
        DXGI_FORMAT hFmt = fgFrame.hudlessFormat;
        if (hFmt == DXGI_FORMAT_UNKNOWN)
        {
            D3D11_TEXTURE2D_DESC hDesc{};
            fgFrame.hudlessColor11->GetDesc(&hDesc);
            hFmt = (hDesc.Width == width_ && hDesc.Height == height_) ? hDesc.Format : DXGI_FORMAT_UNKNOWN;
        }
        fgWantHudlessThisFrame = AreFormatsCopyCompatible(hFmt, swapChainFormat_);
    }

    bool fgWantUiThisFrame = false;
    if (fgWantThisFrame &&
        (config_.xessFgUiMode != XeSSFGUiMode::None) &&
        fgFrame.uiFreshThisFrame &&
        fgFrame.uiTex11 != nullptr &&
        fgFrame.uiWidth == width_ &&
        fgFrame.uiHeight == height_)
    {
        DXGI_FORMAT uFmt = fgFrame.uiFormat;
        if (uFmt == DXGI_FORMAT_UNKNOWN)
        {
            D3D11_TEXTURE2D_DESC uDesc{};
            fgFrame.uiTex11->GetDesc(&uDesc);
            uFmt = (uDesc.Width == width_ && uDesc.Height == height_) ? uDesc.Format : DXGI_FORMAT_UNKNOWN;
        }
        fgWantUiThisFrame = AreFormatsCopyCompatible(uFmt, swapChainFormat_);
    }

    // 2. Acquire transfer ring slot and wait for slot.doneFence STRICTLY BEFORE GammaMatchPass
    //    and OSD rendering so direct-UAV writes into slot.hudlessTex11 / slot.uiTex11 and OSD
    //    rendering onto slot.uiTex11 never race with in-flight D3D12 / XeSS-FG reads.
    const bool perfOn = IsLogLevelEnabled(LogLevel::Info);
    int64_t frameWaitTicks = 0;
    int64_t frameCopyTicks = 0;
    int64_t frameSig11Ticks = 0;
    int64_t frameD12Ticks = 0;
    int64_t framePresentTicks = 0;
    int64_t frameXellSleepTicks = 0;

    const size_t slotIdx = static_cast<size_t>(frameIndex_ % kTransferSlotCount);
    TransferSlot& slot = transferRing_[slotIdx];
    if (slot.doneFence != 0 && CompletedFence() < slot.doneFence)
    {
        const int64_t tWait0 = perfOn ? ReadQpcNow() : 0;
        const bool fenceOk = WaitForFenceValue(slot.doneFence, 5000);
        if (perfOn)
            frameWaitTicks = ReadQpcNow() - tWait0;
        if (!fenceOk)
        {
            const HRESULT removedHr = device12_ ? device12_->GetDeviceRemovedReason() : S_OK;
            LogWarn("PROXY_SWAPCHAIN_FENCE_TIMEOUT slot=" + std::to_string(slotIdx) +
                    " doneFence=" + std::to_string(slot.doneFence) +
                    " completed=" + std::to_string(CompletedFence()) +
                    " deviceRemoved=" + FormatHResult(removedHr) +
                    "; aborting frame to avoid resetting active command allocator");
            xell_.AbortCurrentFrame();
            return FAILED(removedHr) ? removedHr : DXGI_ERROR_WAS_STILL_DRAWING;
        }
    }

    // Lazily allocate/resize this idle slot's NT-shared MV / Depth / HUD-less / UI textures when FG is active.
    bool copyFgMvDepth = false;
    bool copyFgHudless = false;
    bool copyFgUi = false;
    if (fgWantThisFrame)
    {
        copyFgMvDepth = EnsureSlotFgMotionDepth(slot, fgFrame.mvWidth, fgFrame.mvHeight);
        if (copyFgMvDepth && fgWantHudlessThisFrame)
            copyFgHudless = EnsureSlotFgHudless(slot, width_, height_, swapChainFormat_);
        if (copyFgMvDepth && fgWantUiThisFrame)
            copyFgUi = EnsureSlotFgUi(slot, width_, height_, swapChainFormat_);
    }

    // 2b. Match pre-gamma HUD-less color and premultiplied UI (t85) to BackBuffer pow(rgb, cb6[0].x)
    //     color space when |gamma - 1.0| > 0.005 (zero-cost bypass when unity gamma).
    //     Writes directly via UAV into idle NT-shared slot.hudlessTex11 / slot.uiTex11 when supported
    //     (saving two full-screen CopyResource passes + 16 MB VRAM), with automatic fallback to
    //     internal GammaMatchPass buffers + CopyResource if the driver rejected UAV/RTV sharing.
    ID3D11Texture2D* effectiveHudless11 = (copyFgHudless && fgFrame.hudlessColor11)
        ? fgFrame.hudlessColor11.Get()
        : nullptr;
    ID3D11Texture2D* effectiveUi11 = (copyFgUi && fgFrame.uiTex11)
        ? fgFrame.uiTex11.Get()
        : nullptr;
    bool gammaMatchedThisCall = false;
    bool hudlessWrittenDirectly = false;
    bool uiWrittenDirectly = false;
    if (copyFgMvDepth && (effectiveHudless11 || effectiveUi11) &&
        GammaMatchPass::NeedsGammaMatch(fgFrame.uiCompGamma))
    {
        ID3D11UnorderedAccessView* extHudlessUav =
            (effectiveHudless11 && slot.hudlessDirectUav && slot.hudlessUav11)
                ? slot.hudlessUav11.Get()
                : nullptr;
        ID3D11Texture2D* extHudlessTex = extHudlessUav ? slot.hudlessTex11.Get() : nullptr;

        ID3D11UnorderedAccessView* extUiUav =
            (effectiveUi11 && slot.uiDirectUav && slot.uiSupportsRtv && slot.uiUav11)
                ? slot.uiUav11.Get()
                : nullptr;
        ID3D11Texture2D* extUiTex = extUiUav ? slot.uiTex11.Get() : nullptr;

        gammaMatchedThisCall = gammaMatch_.ApplyPair(
            device11_.Get(),
            immCtx11_.Get(),
            effectiveHudless11,
            effectiveUi11,
            fgFrame.uiCompGamma,
            swapChainFormat_,
            effectiveHudless11,
            effectiveUi11,
            extHudlessUav,
            extHudlessTex,
            extUiUav,
            extUiTex);

        hudlessWrittenDirectly = (extHudlessTex != nullptr && effectiveHudless11 == extHudlessTex);
        uiWrittenDirectly = (extUiTex != nullptr && effectiveUi11 == extUiTex);
    }
    const bool directUavThisCall = (hudlessWrittenDirectly || uiWrittenDirectly);

    // 3. Render lightweight OSD onto proxyBackBuffer11 AND onto effectiveUi11 (NEVER onto hudlessColor11).
    //    When uiWrittenDirectly is true, effectiveUi11 IS slot.uiTex11, so OSD renders directly into the
    //    shared slot with zero extra copy.
    if (callbacks_.onBeforePresent)
    {
        callbacks_.onBeforePresent(
            immCtx11_.Get(),
            proxyBackBuffer11_.Get(),
            effectiveUi11);
    }

    // 4. XeLL: fallback RenderSubmitStart ONLY if ExecuteCapturedFrame did not already start it
    //    (e.g. non-3D/loading frames); preserves strict paired monotonic markers with unified frameId.
    xell_.OnBeforeRenderSubmit();
    const uint32_t activeFrameId = xell_.CurrentFrameId();

    // 5. Batched D3D11 -> NT-shared copies (Color + MV + Depth + fallback HUD-less/UI) + ONE Signal(fence11, readyFence).
    //    ZERO mid-frame D3D11<->D3D12 syncs; native DX11 XeSS-SR stays at ~0.06 ms CPU!
    const uint64_t readyFence = ++nextFence_;
    const uint64_t doneFence = ++nextFence_;

    const int64_t tCopy0 = perfOn ? ReadQpcNow() : 0;
    immCtx4_->CopyResource(slot.tex11.Get(), proxyBackBuffer11_.Get());
    if (copyFgMvDepth)
    {
        immCtx4_->CopyResource(slot.mvTex11.Get(), fgFrame.decodedMotion11.Get());
        immCtx4_->CopyResource(slot.depthTex11.Get(), fgFrame.deviceDepth11.Get());
        if (copyFgHudless && effectiveHudless11 && !hudlessWrittenDirectly)
            immCtx4_->CopyResource(slot.hudlessTex11.Get(), effectiveHudless11);
        if (copyFgUi && effectiveUi11 && !uiWrittenDirectly)
            immCtx4_->CopyResource(slot.uiTex11.Get(), effectiveUi11);
    }
    const int64_t tSig0 = perfOn ? ReadQpcNow() : 0;
    if (perfOn)
        frameCopyTicks = tSig0 - tCopy0;

    HRESULT hr = immCtx4_->Signal(fence11_.Get(), readyFence);
    const int64_t tD12Start = perfOn ? ReadQpcNow() : 0;
    if (perfOn)
        frameSig11Ticks = tD12Start - tSig0;
    if (FAILED(hr))
    {
        xell_.AbortCurrentFrame();
        return hr;
    }

    // 6. D3D12: wait for readyFence on GPU, copy Color -> BackBuffer, transition FG inputs to
    //    NON_PIXEL_SHADER_RESOURCE (left in SRV state for zero-copy RV_UNTIL_NEXT_PRESENT reads
    //    during Present; ALLOW_SIMULTANEOUS_ACCESS implicitly decays read-only states back to COMMON).
    const UINT bbIdx = realSwapChain3_->GetCurrentBackBufferIndex();
    if (bbIdx >= realBackBuffers_.size() || !realBackBuffers_[bbIdx])
    {
        xell_.AbortCurrentFrame();
        return DXGI_ERROR_INVALID_CALL;
    }

    hr = slot.allocator->Reset();
    if (SUCCEEDED(hr))
        hr = slot.list->Reset(slot.allocator.Get(), nullptr);
    if (FAILED(hr))
    {
        xell_.AbortCurrentFrame();
        return hr;
    }

    const bool useOnlyNowValidity =
        (config_.xessFgResourceValidity == XeSSFGResourceValidity::OnlyNow);
    const D3D12_RESOURCE_STATES fgTagState = useOnlyNowValidity
        ? D3D12_RESOURCE_STATE_COPY_SOURCE
        : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    ID3D12Resource* bbRes = realBackBuffers_[bbIdx].Get();
    D3D12_RESOURCE_BARRIER preBarriers[6]{};
    UINT preCount = 0;
    preBarriers[preCount++] = MakeTransition(slot.res12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    preBarriers[preCount++] = MakeTransition(bbRes, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
    if (copyFgMvDepth)
    {
        preBarriers[preCount++] = MakeTransition(slot.mvRes12.Get(), D3D12_RESOURCE_STATE_COMMON, fgTagState);
        preBarriers[preCount++] = MakeTransition(slot.depthRes12.Get(), D3D12_RESOURCE_STATE_COMMON, fgTagState);
        if (copyFgHudless)
            preBarriers[preCount++] = MakeTransition(slot.hudlessRes12.Get(), D3D12_RESOURCE_STATE_COMMON, fgTagState);
        if (copyFgUi)
            preBarriers[preCount++] = MakeTransition(slot.uiRes12.Get(), D3D12_RESOURCE_STATE_COMMON, fgTagState);
    }
    slot.list->ResourceBarrier(preCount, preBarriers);
    slot.list->CopyResource(bbRes, slot.res12.Get());

    // In RV_ONLY_NOW mode, XeSS-FG records internal copies directly into our open D3D12 command list.
    bool fgPreparedThisFrame = false;
    if (useOnlyNowValidity && xefg_.IsAvailable())
    {
        fgPreparedThisFrame = xefg_.PrepareFrameForPresent(
            slot.list.Get(),
            activeFrameId,
            copyFgMvDepth ? slot.mvRes12.Get() : nullptr,
            copyFgMvDepth ? slot.mvWidth : 0u,
            copyFgMvDepth ? slot.mvHeight : 0u,
            copyFgMvDepth ? slot.depthRes12.Get() : nullptr,
            copyFgHudless ? slot.hudlessRes12.Get() : nullptr,
            copyFgUi ? slot.uiRes12.Get() : nullptr,
            width_,
            height_,
            fgFrame);
    }

    D3D12_RESOURCE_BARRIER postBarriers[6]{};
    UINT postCount = 0;
    postBarriers[postCount++] = MakeTransition(bbRes, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    postBarriers[postCount++] = MakeTransition(slot.res12.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    if (useOnlyNowValidity && copyFgMvDepth)
    {
        postBarriers[postCount++] = MakeTransition(slot.mvRes12.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        postBarriers[postCount++] = MakeTransition(slot.depthRes12.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        if (copyFgHudless)
            postBarriers[postCount++] = MakeTransition(slot.hudlessRes12.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        if (copyFgUi)
            postBarriers[postCount++] = MakeTransition(slot.uiRes12.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    }
    slot.list->ResourceBarrier(postCount, postBarriers);

    hr = slot.list->Close();
    if (FAILED(hr))
    {
        xell_.AbortCurrentFrame();
        return hr;
    }

    hr = queue12_->Wait(fence12_.Get(), readyFence);
    if (SUCCEEDED(hr))
    {
        ID3D12CommandList* cmdLists[] = {slot.list.Get()};
        queue12_->ExecuteCommandLists(1, cmdLists);
    }
    if (SUCCEEDED(hr) && !useOnlyNowValidity && xefg_.IsAvailable())
    {
        fgPreparedThisFrame = xefg_.PrepareFrameForPresent(
            nullptr,
            activeFrameId,
            copyFgMvDepth ? slot.mvRes12.Get() : nullptr,
            copyFgMvDepth ? slot.mvWidth : 0u,
            copyFgMvDepth ? slot.mvHeight : 0u,
            copyFgMvDepth ? slot.depthRes12.Get() : nullptr,
            copyFgHudless ? slot.hudlessRes12.Get() : nullptr,
            copyFgUi ? slot.uiRes12.Get() : nullptr,
            width_,
            height_,
            fgFrame);
    }
    if (perfOn)
        frameD12Ticks = ReadQpcNow() - tD12Start;

    if (FAILED(hr))
    {
        xell_.AbortCurrentFrame();
        return hr;
    }

    xell_.OnAfterRenderSubmit();

    // 7. Present on real/XeSS-FG wrapped D3D12 SwapChain wrapped in XeLL Present markers.
    UINT effectiveFlags = flags;
    bool addedTearing = false;
    if (allowTearing_ && !isFullscreen_ && syncInterval == 0 &&
        (flags & DXGI_PRESENT_ALLOW_TEARING) == 0)
    {
        effectiveFlags |= DXGI_PRESENT_ALLOW_TEARING;
        addedTearing = true;
    }

    const int64_t tPres0 = perfOn ? ReadQpcNow() : 0;
    xell_.OnBeforePresent();
    hr = presentParams
        ? realSwapChain3_->Present1(syncInterval, effectiveFlags, presentParams)
        : realSwapChain3_->Present(syncInterval, effectiveFlags);
    if (FAILED(hr) && addedTearing)
    {
        BOOL isFs = FALSE;
        const bool gotFs = SUCCEEDED(realSwapChain3_->GetFullscreenState(&isFs, nullptr));
        const bool nowFs = gotFs && (isFs != FALSE);
        if (gotFs)
        {
            if (nowFs != isFullscreen_)
            {
                isFullscreen_ = nowFs;
                if (xefg_.IsAvailable())
                    xefg_.OnFullscreenTransition(isFullscreen_);
                ApplyEffectiveXeLLSleepMode();
                PublishCachedStatuses();
            }
        }
        else
        {
            allowTearing_ = false;
        }
        hr = presentParams
            ? realSwapChain3_->Present1(syncInterval, flags, presentParams)
            : realSwapChain3_->Present(syncInterval, flags);
        if (SUCCEEDED(hr) && gotFs && !nowFs && allowTearing_)
        {
            allowTearing_ = false;
            LogWarn("PROXY_SWAPCHAIN_TEARING_DISABLED Present with ALLOW_TEARING failed in windowed mode; disabling tearing");
        }
    }
    xell_.OnAfterPresent();

    // Signal slot.doneFence AFTER Present so all libxess_fg interpolation compute reads of
    // RV_UNTIL_NEXT_PRESENT resources (MV/Depth/HUD-less/UI) finish before this slot is reused!
    if (SUCCEEDED(queue12_->Signal(fence12_.Get(), doneFence)))
    {
        slot.doneFence = doneFence;
        lastSubmittedFence_ = doneFence;
    }

    if (xefg_.IsAvailable())
        xefg_.OnAfterPresent();
    if (perfOn)
        framePresentTicks = ReadQpcNow() - tPres0;

    const uint32_t presentedThisCall = xefg_.IsAvailable() ? xefg_.LastFramesPresented() : 1u;
    const bool uiTaggedThisCall = fgPreparedThisFrame && xefg_.IsAvailable() && xefg_.LastFrameUsedUi();
    const bool hudlessTaggedThisCall = fgPreparedThisFrame && xefg_.IsAvailable() && xefg_.LastFrameUsedHudless();

    // 8. Apply pending F8 (XeSS-FG), F11 (XeLL), and F6/F7 hotkeys cleanly at frame boundary.
    ApplyPendingXeSSFGChange();
    ApplyPendingXeLLToggle();
    if (callbacks_.onAfterPresent)
        callbacks_.onAfterPresent();

    // 9. XeLL sleep for the upcoming frame and emit XELL_SIMULATION_START.
    frameXellSleepTicks = xell_.SleepAndBeginNextFrame();
    PublishCachedStatuses();

    if (perfOn)
    {
        std::lock_guard<std::mutex> pLock(perfMutex_);
        perf_.waitSlotTicks += frameWaitTicks;
        perf_.copyTicks += frameCopyTicks;
        perf_.sig11Ticks += frameSig11Ticks;
        perf_.d12Ticks += frameD12Ticks;
        perf_.presentTicks += framePresentTicks;
        perf_.xellSleepTicks += frameXellSleepTicks;
        ++perf_.presents;
        perf_.fgOutputFrames += presentedThisCall;
        if (fgPreparedThisFrame)
            ++perf_.fgActiveFrames;
        if (uiTaggedThisCall)
            ++perf_.fgUiTagged;
        if (hudlessTaggedThisCall)
            ++perf_.fgHudlessTagged;
        if (gammaMatchedThisCall)
            ++perf_.fgGammaMatchedFrames;
        if (directUavThisCall)
            ++perf_.fgDirectUavFrames;
    }

    ++frameIndex_;
    return hr;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::Present(UINT SyncInterval, UINT Flags)
{
    return PresentImpl(SyncInterval, Flags, nullptr);
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::GetBuffer(UINT Buffer, REFIID riid, void** ppSurface)
{
    if (!ppSurface)
        return E_POINTER;
    *ppSurface = nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    if (Buffer != 0 || !proxyBackBuffer11_)
        return DXGI_ERROR_INVALID_CALL;
    return proxyBackBuffer11_->QueryInterface(riid, ppSurface);
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::SetFullscreenState(BOOL Fullscreen, IDXGIOutput* pTarget)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    if (!realSwapChain3_)
        return DXGI_ERROR_DEVICE_REMOVED;

    WaitForGpuIdleLocked(10000);
    const bool entering = (Fullscreen != FALSE);
    if (entering && xefg_.IsAvailable())
        xefg_.OnFullscreenTransition(true);

    const HRESULT hr = realSwapChain3_->SetFullscreenState(Fullscreen, pTarget);
    if (SUCCEEDED(hr))
    {
        isFullscreen_ = entering;
        if (!entering && xefg_.IsAvailable())
            xefg_.OnFullscreenTransition(false);
        ApplyEffectiveXeLLSleepMode();
        PublishCachedStatuses();
    }
    else
    {
        // DXGI forbids exclusive fullscreen when ALLOW_TEARING is set; log cleanly and preserve valid state.
        LogWarn("PROXY_SWAPCHAIN_FULLSCREEN_REJECTED fullscreen=" + std::to_string(entering ? 1 : 0) +
                " allowTearing=" + std::to_string(allowTearing_ ? 1 : 0) +
                " hr=" + FormatHResult(hr) + "; preserving current windowed state");
        if (entering && xefg_.IsAvailable() && !isFullscreen_)
            xefg_.OnFullscreenTransition(false);
        ApplyEffectiveXeLLSleepMode();
        PublishCachedStatuses();
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    if (!realSwapChain3_)
        return DXGI_ERROR_DEVICE_REMOVED;
    const HRESULT hr = realSwapChain3_->GetFullscreenState(pFullscreen, ppTarget);
    if (SUCCEEDED(hr) && pFullscreen)
        isFullscreen_ = (*pFullscreen != FALSE);
    return hr;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc)
{
    if (!pDesc)
        return E_POINTER;
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    if (!realSwapChain3_)
        return DXGI_ERROR_DEVICE_REMOVED;
    const HRESULT hr = realSwapChain3_->GetDesc(pDesc);
    if (SUCCEEDED(hr))
        pDesc->BufferDesc.Format = gameFormat_;
    return hr;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::ResizeBuffers(
    UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    if (!realSwapChain3_)
        return DXGI_ERROR_DEVICE_REMOVED;

    if (callbacks_.onBeforeResizeBuffers)
        callbacks_.onBeforeResizeBuffers();

    WaitForGpuIdleLocked(10000);
    ReleaseSizeDependentResources();

    const UINT effCount = (BufferCount == 0)
        ? bufferCount_
        : std::max<UINT>(BufferCount, std::max<UINT>(config_.proxySwapChainBufferCount, 2u));
    const DXGI_FORMAT requestedGameFmt = (NewFormat == DXGI_FORMAT_UNKNOWN) ? gameFormat_ : NewFormat;
    const DXGI_FORMAT effFmt = StripSrgbFormat(requestedGameFmt);
    UINT effFlags = SwapChainFlags & ~DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE;
    if (allowTearing_)
        effFlags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

    uint32_t targetW = Width;
    uint32_t targetH = Height;
    if ((targetW == 0 || targetH == 0) && hwnd_)
    {
        RECT rc{};
        if (GetClientRect(hwnd_, &rc))
        {
            if (targetW == 0) targetW = static_cast<uint32_t>(std::max<LONG>(1, rc.right - rc.left));
            if (targetH == 0) targetH = static_cast<uint32_t>(std::max<LONG>(1, rc.bottom - rc.top));
        }
    }
    if (targetW == 0) targetW = width_;
    if (targetH == 0) targetH = height_;

    if (xefg_.IsAvailable() && xefg_.UsesExternalHeaps())
        xefg_.PrepareExternalHeapsForResize(device12_.Get(), targetW, targetH, effFmt);

    HRESULT hr = realSwapChain3_->ResizeBuffers(effCount, Width, Height, effFmt, effFlags);
    if (FAILED(hr) && allowTearing_)
    {
        LogWarn("PROXY_SWAPCHAIN_RESIZE retrying without ALLOW_TEARING hr=" + FormatHResult(hr));
        effFlags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        hr = realSwapChain3_->ResizeBuffers(effCount, Width, Height, effFmt, effFlags);
        if (SUCCEEDED(hr))
            allowTearing_ = false;
    }
    if (xefg_.IsAvailable() && xefg_.UsesExternalHeaps())
        xefg_.CommitExternalHeapsAfterResize(SUCCEEDED(hr));
    if (FAILED(hr))
    {
        LogError("PROXY_SWAPCHAIN_RESIZE failed hr=" + FormatHResult(hr));
        return hr;
    }

    gameFormat_ = requestedGameFmt;
    DXGI_SWAP_CHAIN_DESC1 actualDesc{};
    if (SUCCEEDED(realSwapChain3_->GetDesc1(&actualDesc)))
    {
        width_ = actualDesc.Width;
        height_ = actualDesc.Height;
        bufferCount_ = actualDesc.BufferCount;
        swapChainFormat_ = actualDesc.Format;
        swapChainFlags_ = actualDesc.Flags;
    }
    else
    {
        if (Width > 0) width_ = Width;
        if (Height > 0) height_ = Height;
        bufferCount_ = effCount;
        swapChainFormat_ = effFmt;
        swapChainFlags_ = effFlags;
    }

    if (!CreateSizeDependentResources())
        return E_OUTOFMEMORY;

    fgDirectUavSupported_ = ProbeFgDirectUavSupport();

    if (xefg_.IsAvailable())
        xefg_.OnAfterResizeBuffers();

    if (callbacks_.onAfterResizeBuffers)
        callbacks_.onAfterResizeBuffers(width_, height_);

    LogInfo("PROXY_SWAPCHAIN_RESIZED size=" + std::to_string(width_) + "x" + std::to_string(height_) +
            " buffers=" + std::to_string(bufferCount_) + " fmt=" + FormatDxgiFormat(swapChainFormat_));
    return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::ResizeTarget(const DXGI_MODE_DESC* pNewTargetParameters)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->ResizeTarget(pNewTargetParameters) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::GetContainingOutput(IDXGIOutput** ppOutput)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->GetContainingOutput(ppOutput) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->GetFrameStatistics(pStats) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::GetLastPresentCount(UINT* pLastPresentCount)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->GetLastPresentCount(pLastPresentCount) : DXGI_ERROR_DEVICE_REMOVED;
}

// --- IDXGISwapChain1 ---
HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::GetDesc1(DXGI_SWAP_CHAIN_DESC1* pDesc)
{
    if (!pDesc)
        return E_POINTER;
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    if (!realSwapChain3_)
        return DXGI_ERROR_DEVICE_REMOVED;
    const HRESULT hr = realSwapChain3_->GetDesc1(pDesc);
    if (SUCCEEDED(hr))
        pDesc->Format = gameFormat_;
    return hr;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->GetFullscreenDesc(pDesc) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::GetHwnd(HWND* pHwnd)
{
    if (!pHwnd)
        return E_POINTER;
    *pHwnd = hwnd_;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::GetCoreWindow(REFIID refiid, void** ppUnk)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->GetCoreWindow(refiid, ppUnk) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::Present1(
    UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS* pPresentParameters)
{
    return PresentImpl(SyncInterval, PresentFlags, pPresentParameters);
}

BOOL STDMETHODCALLTYPE D3D12ProxySwapChain::IsTemporaryMonoSupported()
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->IsTemporaryMonoSupported() : FALSE;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::GetRestrictToOutput(IDXGIOutput** ppRestrictToOutput)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->GetRestrictToOutput(ppRestrictToOutput) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::SetBackgroundColor(const DXGI_RGBA* pColor)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->SetBackgroundColor(pColor) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::GetBackgroundColor(DXGI_RGBA* pColor)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->GetBackgroundColor(pColor) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::SetRotation(DXGI_MODE_ROTATION Rotation)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->SetRotation(Rotation) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::GetRotation(DXGI_MODE_ROTATION* pRotation)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->GetRotation(pRotation) : DXGI_ERROR_DEVICE_REMOVED;
}

// --- IDXGISwapChain2 ---
HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::SetSourceSize(UINT Width, UINT Height)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->SetSourceSize(Width, Height) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::GetSourceSize(UINT* pWidth, UINT* pHeight)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->GetSourceSize(pWidth, pHeight) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::SetMaximumFrameLatency(UINT MaxLatency)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->SetMaximumFrameLatency(MaxLatency) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::GetMaximumFrameLatency(UINT* pMaxLatency)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->GetMaximumFrameLatency(pMaxLatency) : DXGI_ERROR_DEVICE_REMOVED;
}

HANDLE STDMETHODCALLTYPE D3D12ProxySwapChain::GetFrameLatencyWaitableObject()
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->GetFrameLatencyWaitableObject() : nullptr;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::SetMatrixTransform(const DXGI_MATRIX_3X2_F* pMatrix)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->SetMatrixTransform(pMatrix) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::GetMatrixTransform(DXGI_MATRIX_3X2_F* pMatrix)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->GetMatrixTransform(pMatrix) : DXGI_ERROR_DEVICE_REMOVED;
}

// --- IDXGISwapChain3 ---
UINT STDMETHODCALLTYPE D3D12ProxySwapChain::GetCurrentBackBufferIndex()
{
    // The game always renders to proxyBackBuffer11_ (buffer 0).
    return 0;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::CheckColorSpaceSupport(
    DXGI_COLOR_SPACE_TYPE ColorSpace, UINT* pColorSpaceSupport)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_
        ? realSwapChain3_->CheckColorSpaceSupport(ColorSpace, pColorSpaceSupport)
        : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace)
{
    std::lock_guard<std::mutex> lock(mutex_);
    ScopedHookBypass hookBypass;
    return realSwapChain3_ ? realSwapChain3_->SetColorSpace1(ColorSpace) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE D3D12ProxySwapChain::ResizeBuffers1(
    UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format,
    UINT SwapChainFlags, const UINT*, IUnknown* const*)
{
    return ResizeBuffers(BufferCount, Width, Height, Format, SwapChainFlags);
}
} // namespace aco
