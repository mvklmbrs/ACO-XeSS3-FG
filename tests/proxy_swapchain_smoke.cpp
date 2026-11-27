#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

#include "config.h"
#include "logger.h"
#include "osd_overlay.h"
#include "proxy_swapchain.h"

using Microsoft::WRL::ComPtr;

namespace
{
ComPtr<IDXGIAdapter1> SelectPreferredIntelAdapter()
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

LRESULT CALLBACK DummyWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    return DefWindowProcW(hwnd, msg, wp, lp);
}

HWND CreateTestWindow(UINT w, UINT h)
{
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DummyWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"AcoProxySwapChainSmokeWindow";
    RegisterClassExW(&wc);

    RECT rc{0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_NOACTIVATE, wc.lpszClassName, L"ACO ProxySwapChain Smoke", WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
        nullptr, nullptr, wc.hInstance, nullptr);
    if (hwnd)
    {
        // Window must be visible (not occluded) so DXGI does not return DXGI_STATUS_OCCLUDED
        // during multi-frame XeSS-FG interpolated presents.
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        UpdateWindow(hwnd);
    }
    return hwnd;
}

void PumpWindowMessages(HWND hwnd)
{
    MSG msg{};
    while (PeekMessageW(&msg, hwnd, 0, 0, PM_REMOVE))
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

uint16_t FloatToHalf(float value)
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    int32_t exp = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = bits & 0x007FFFFFu;
    if (exp <= 0)
        return static_cast<uint16_t>(sign);
    if (exp >= 31)
        return static_cast<uint16_t>(sign | 0x7C00u);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

bool CreateFgMotionDepthTextures(
    ID3D11Device* device,
    UINT mvW,
    UINT mvH,
    ComPtr<ID3D11Texture2D>& outMv,
    ComPtr<ID3D11Texture2D>& outDepth)
{
    // R16G16_FLOAT motion vectors in low-res pixel space (smooth camera pan: -2.0, +0.5 px)
    std::vector<uint16_t> mvData(static_cast<size_t>(mvW) * mvH * 2);
    const uint16_t hMvX = FloatToHalf(-2.0f);
    const uint16_t hMvY = FloatToHalf(0.5f);
    for (size_t i = 0; i < static_cast<size_t>(mvW) * mvH; ++i)
    {
        mvData[i * 2 + 0] = hMvX;
        mvData[i * 2 + 1] = hMvY;
    }

    D3D11_TEXTURE2D_DESC mvDesc{};
    mvDesc.Width = mvW;
    mvDesc.Height = mvH;
    mvDesc.MipLevels = 1;
    mvDesc.ArraySize = 1;
    mvDesc.Format = DXGI_FORMAT_R16G16_FLOAT;
    mvDesc.SampleDesc.Count = 1;
    mvDesc.Usage = D3D11_USAGE_DEFAULT;
    mvDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA mvInit{mvData.data(), mvW * 4, 0};
    if (FAILED(device->CreateTexture2D(&mvDesc, &mvInit, &outMv)))
        return false;

    // R32_FLOAT Reversed-Z device depth (1.0 near -> 0.0 far)
    std::vector<float> depthData(static_cast<size_t>(mvW) * mvH);
    for (UINT y = 0; y < mvH; ++y)
    {
        const float d = (y < mvH / 4) ? 0.0001f : (0.05f + 0.4f * (static_cast<float>(y) / static_cast<float>(mvH)));
        for (UINT x = 0; x < mvW; ++x)
            depthData[static_cast<size_t>(y) * mvW + x] = d;
    }

    D3D11_TEXTURE2D_DESC dDesc{};
    dDesc.Width = mvW;
    dDesc.Height = mvH;
    dDesc.MipLevels = 1;
    dDesc.ArraySize = 1;
    dDesc.Format = DXGI_FORMAT_R32_FLOAT;
    dDesc.SampleDesc.Count = 1;
    dDesc.Usage = D3D11_USAGE_DEFAULT;
    dDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA dInit{depthData.data(), mvW * sizeof(float), 0};
    return SUCCEEDED(device->CreateTexture2D(&dDesc, &dInit, &outDepth));
}

bool CreateFgUiTexture(
    ID3D11Device* device,
    UINT w,
    UINT h,
    ComPtr<ID3D11Texture2D>& outUi)
{
    std::vector<uint8_t> uiBytes(static_cast<size_t>(w) * h * 4, 0);
    // Premultiplied alpha HUD badge in top-right corner
    const UINT x0 = (w > 180) ? (w - 160) : 0;
    const UINT x1 = (w > 40) ? (w - 20) : w;
    for (UINT y = 20; y < std::min(h, 80u); ++y)
    {
        for (UINT x = x0; x < x1; ++x)
        {
            const size_t idx = (static_cast<size_t>(y) * w + x) * 4;
            uiBytes[idx + 0] = 220;
            uiBytes[idx + 1] = 230;
            uiBytes[idx + 2] = 255;
            uiBytes[idx + 3] = 240;
        }
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{uiBytes.data(), w * 4, 0};
    return SUCCEEDED(device->CreateTexture2D(&td, &init, &outUi));
}

bool CreateFgHudlessTexture(
    ID3D11Device* device,
    UINT w,
    UINT h,
    ComPtr<ID3D11Texture2D>& outHudless)
{
    std::vector<uint8_t> bytes(static_cast<size_t>(w) * h * 4, 0);
    for (UINT y = 0; y < h; ++y)
    {
        const uint8_t g = static_cast<uint8_t>((y * 200u) / std::max(1u, h));
        for (UINT x = 0; x < w; ++x)
        {
            const size_t idx = (static_cast<size_t>(y) * w + x) * 4;
            bytes[idx + 0] = static_cast<uint8_t>((x * 180u) / std::max(1u, w));
            bytes[idx + 1] = g;
            bytes[idx + 2] = 110;
            bytes[idx + 3] = 255;
        }
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{bytes.data(), w * 4, 0};
    return SUCCEEDED(device->CreateTexture2D(&td, &init, &outHudless));
}

void BuildReversedZViewProj(float aspect, float camOffsetX, float outView[16], float outProj[16])
{
    // Row-major DirectXMath view matrix (simple lateral translation)
    const float view[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        -camOffsetX, 0.0f, 0.0f, 1.0f,
    };
    std::memcpy(outView, view, sizeof(view));

    constexpr float zNear = 0.1f;
    constexpr float zFar = 1200.0f;
    const float revP22 = -zNear / (zNear - zFar);
    const float revP23 = -1.0f;
    const float revP32 = -(zNear * zFar) / (zNear - zFar);
    constexpr float fovScaleY = 2.432765f;
    const float fovScaleX = fovScaleY / aspect;
    const float proj[16] = {
        fovScaleX, 0.0f,      0.0f,   0.0f,
        0.0f,      fovScaleY, 0.0f,   0.0f,
        0.0f,      0.0f,      revP22, revP23,
        0.0f,      0.0f,      revP32, 0.0f,
    };
    std::memcpy(outProj, proj, sizeof(proj));
}
} // namespace

int main()
{
    const std::wstring logPath = aco::SiblingPath(nullptr, L"proxy_swapchain_smoke.log");
    const std::wstring testPsoCachePath = aco::SiblingPath(nullptr, L"xefg_pso.cache");
    DeleteFileW(testPsoCachePath.c_str());
    aco::InitLogger(logPath, aco::LogLevel::Info);

    ComPtr<IDXGIAdapter1> adapter = SelectPreferredIntelAdapter();
    if (!adapter)
    {
        std::cerr << "FAIL no hardware DXGI adapter found\n";
        return 1;
    }
    DXGI_ADAPTER_DESC1 adesc{};
    adapter->GetDesc1(&adesc);
    std::cout << "adapter=\"" << aco::Utf8FromWide(adesc.Description) << "\""
              << " vendor=" << aco::FormatHex(adesc.VendorId, 4)
              << " vramMB=" << (adesc.DedicatedVideoMemory / (1024ull * 1024ull)) << '\n';

    HWND hwnd = CreateTestWindow(1280, 720);
    if (!hwnd)
    {
        std::cerr << "FAIL CreateTestWindow\n";
        return 2;
    }
    PumpWindowMessages(hwnd);

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL fl{};
    ComPtr<ID3D11Device> device11;
    ComPtr<ID3D11DeviceContext> immCtx;
    HRESULT hr = D3D11CreateDevice(
        adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
        levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
        &device11, &fl, &immCtx);
    if (FAILED(hr) || !device11 || !immCtx)
    {
        std::cerr << "FAIL D3D11CreateDevice hr=" << aco::FormatHResult(hr) << '\n';
        DestroyWindow(hwnd);
        return 3;
    }

    ComPtr<IDXGIFactory4> factory4;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory4))) || !factory4)
    {
        std::cerr << "FAIL CreateDXGIFactory1\n";
        DestroyWindow(hwnd);
        return 4;
    }

    // Create 77.1% low-res MV & Depth for 1280x720 (986x554) and 1920x1080 (1480x832) + HUD-less + UI textures.
    UINT curMvW = 986;
    UINT curMvH = 554;
    ComPtr<ID3D11Texture2D> fgMvTex11;
    ComPtr<ID3D11Texture2D> fgDepthTex11;
    ComPtr<ID3D11Texture2D> fgHudlessTex11;
    ComPtr<ID3D11Texture2D> fgUiTex11;
    if (!CreateFgMotionDepthTextures(device11.Get(), curMvW, curMvH, fgMvTex11, fgDepthTex11) ||
        !CreateFgHudlessTexture(device11.Get(), 1280, 720, fgHudlessTex11) ||
        !CreateFgUiTexture(device11.Get(), 1280, 720, fgUiTex11))
    {
        std::cerr << "FAIL create FG MV/Depth/HUD-less/UI textures\n";
        DestroyWindow(hwnd);
        return 4;
    }

    aco::ModConfig cfg{};
    cfg.proxySwapChainEnable = true;
    cfg.proxySwapChainBufferCount = 3;
    cfg.proxyReserveVramMb = 6144;
    cfg.xellEnable = true;
    cfg.xellBoost = true;
    cfg.xellFpsLimit = 0;
    cfg.xessFgEnabled = true;
    cfg.xessFgMultiplier = 3;
    cfg.xessFgTargetOutputFps = 144;
    cfg.xessFgUiMode = aco::XeSSFGUiMode::Auto;
    cfg.xessFgUiComposition = false; // Intel default: UI Interpolation with HUD-less + UI inputs
    cfg.xessFgDebugFeature = aco::XeSSFGDebugFeature::None;
    cfg.xessFgAutoPauseMenuDrawThreshold = 180;
    cfg.xessSrSdkLogLevel = aco::XeSSSdkLogLevel::Info;

    aco::OsdOverlay osd;
    aco::D3D12ProxySwapChain* rawProxy = nullptr;
    uint32_t observedResizeW = 0;
    uint32_t observedResizeH = 0;
    uint32_t fgStateNotifyCount = 0;
    bool observedMenuPaused = false;
    bool observedCb2Paused = false;
    bool feedValid3dFrame = true;
    bool mockUiFreshThisFrame = true;
    float mockUiCompGamma = 1.0f;
    uint32_t mockDrawIndCount = 650;
    uint64_t fgPacketSeq = 0;
    uint32_t curUiW = 1280;
    uint32_t curUiH = 720;

    aco::ProxySwapChainCallbacks cbs{};
    cbs.onAcquireFgFrame = [&]() -> aco::FgFramePacket {
        aco::FgFramePacket pkt{};
        pkt.drawIndirectCount = mockDrawIndCount;
        pkt.hasDrawIndirectCount = true;
        if (!feedValid3dFrame)
            return pkt;
        ++fgPacketSeq;
        pkt.valid3dFrame = true;
        pkt.taaSequence = fgPacketSeq;
        pkt.decodedMotion11 = fgMvTex11;
        pkt.deviceDepth11 = fgDepthTex11;
        pkt.hudlessColor11 = fgHudlessTex11;
        pkt.uiTex11 = fgUiTex11;
        pkt.mvWidth = curMvW;
        pkt.mvHeight = curMvH;
        pkt.hudlessWidth = curUiW;
        pkt.hudlessHeight = curUiH;
        pkt.uiWidth = curUiW;
        pkt.uiHeight = curUiH;
        pkt.uiFreshThisFrame = mockUiFreshThisFrame;
        pkt.uiCompGamma = mockUiCompGamma;
        pkt.depthInverted = true;
        pkt.jitterX = ((fgPacketSeq & 1u) ? 0.125f : -0.125f);
        pkt.jitterY = ((fgPacketSeq & 2u) ? -0.166667f : 0.166667f);
        const float aspect = (curUiH > 0) ? (static_cast<float>(curUiW) / static_cast<float>(curUiH)) : (16.0f / 9.0f);
        BuildReversedZViewProj(aspect, static_cast<float>(fgPacketSeq) * 0.05f, pkt.viewMatrix, pkt.projectionMatrix);
        pkt.resetHistory = (fgPacketSeq == 1);
        return pkt;
    };
    cbs.onBeforePresent = [&](ID3D11DeviceContext* ctx, ID3D11Texture2D* bb11, ID3D11Texture2D* optionalUiTex11) {
        aco::OsdSnapshot snap{};
        snap.xessEnabled = true;
        snap.xessActive = true;
        snap.qualityName = "UltraQualityPlus";
        snap.backendTag = "DX11";
        snap.proxyActive = true;
        if (rawProxy)
        {
            const aco::ProxyOsdMetrics pm = rawProxy->GetOsdMetrics();
            snap.xellAvailable = pm.xellAvailable;
            snap.xellEnabled = pm.xellEnabled;
            snap.xellLatencyMs = pm.xellLatencyMs;
            snap.fgAvailable = pm.fgAvailable;
            snap.fgEnabled = pm.fgEnabled;
            snap.fgMenuPaused = pm.fgMenuPaused;
            snap.fgActive = pm.fgActive;
            snap.fgMultiplier = pm.fgMultiplier;
            snap.fgTargetOutputFps = pm.fgTargetOutputFps;
        }
        snap.fps = 48.0f;
        snap.frameMs = 20.8f;
        snap.outFps = 144.0f;
        snap.outFrameMs = 6.94f;
        snap.inputWidth = curMvW;
        snap.inputHeight = curMvH;
        snap.outputWidth = rawProxy ? rawProxy->Width() : 1280;
        snap.outputHeight = rawProxy ? rawProxy->Height() : 720;
        osd.RenderToTextures(ctx, bb11, optionalUiTex11, snap, 2);
    };
    cbs.onBeforeResizeBuffers = [&]() {
        osd.OnBeforeResizeBuffers();
    };
    cbs.onAfterResizeBuffers = [&](uint32_t w, uint32_t h) {
        observedResizeW = w;
        observedResizeH = h;
    };
    cbs.onFgStateChanged = [&](bool /*enabled*/, uint32_t /*mult*/) {
        ++fgStateNotifyCount;
    };
    cbs.onMenuPauseChanged = [&](bool menuPaused, bool pauseCb2Tracking) {
        observedMenuPaused = menuPaused;
        observedCb2Paused = pauseCb2Tracking;
    };

    DXGI_SWAP_CHAIN_DESC1 scDesc{};
    scDesc.Width = 1280;
    scDesc.Height = 720;
    scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scDesc.SampleDesc.Count = 1;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = 2;
    scDesc.Scaling = DXGI_SCALING_STRETCH;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    ComPtr<aco::D3D12ProxySwapChain> proxy;
    proxy.Attach(aco::D3D12ProxySwapChain::Create(
        factory4.Get(), device11.Get(), hwnd, scDesc, nullptr, nullptr, cfg, XESS_SDK_BIN_DIR, cbs));
    if (!proxy)
    {
        std::cerr << "FAIL D3D12ProxySwapChain::Create returned nullptr\n";
        DestroyWindow(hwnd);
        return 5;
    }
    rawProxy = proxy.Get();

    // 1. Verify COM QI + GetDevice == D3D11Device + Stage 4 accessors
    ComPtr<IDXGISwapChain3> qiSc3;
    if (FAILED(proxy->QueryInterface(IID_PPV_ARGS(&qiSc3))) || qiSc3.Get() != proxy.Get())
    {
        std::cerr << "FAIL QueryInterface(IDXGISwapChain3)\n";
        return 6;
    }
    ComPtr<ID3D11Device> gotDev11;
    if (FAILED(proxy->GetDevice(IID_PPV_ARGS(&gotDev11))) || gotDev11.Get() != device11.Get())
    {
        std::cerr << "FAIL GetDevice did not return original ID3D11Device\n";
        return 7;
    }
    if (!proxy->D3D12Device() || !proxy->D3D12CommandQueue() || !proxy->RealSwapChain())
    {
        std::cerr << "FAIL Stage 4 D3D12 accessors returned null\n";
        return 8;
    }

    auto acquireBackBufferRtv = [&](UINT expectW, UINT expectH,
                                    ComPtr<ID3D11Texture2D>& outTex,
                                    ComPtr<ID3D11RenderTargetView>& outRtv) -> bool {
        outRtv.Reset();
        outTex.Reset();
        if (!rawProxy || FAILED(rawProxy->GetBuffer(0, IID_PPV_ARGS(&outTex))) || !outTex)
            return false;
        D3D11_TEXTURE2D_DESC td{};
        outTex->GetDesc(&td);
        if (td.Width != expectW || td.Height != expectH)
            return false;
        return SUCCEEDED(device11->CreateRenderTargetView(outTex.Get(), nullptr, &outRtv)) && outRtv != nullptr;
    };

    ComPtr<ID3D11Texture2D> bbTex;
    ComPtr<ID3D11RenderTargetView> bbRtv;
    if (!acquireBackBufferRtv(1280, 720, bbTex, bbRtv))
    {
        std::cerr << "FAIL GetBuffer(0)/CreateRenderTargetView at 1280x720\n";
        return 9;
    }

    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    const double qpcToMs = (freq.QuadPart > 0) ? (1000.0 / static_cast<double>(freq.QuadPart)) : 0.0;
    auto readQpc = []() -> int64_t {
        LARGE_INTEGER li{};
        QueryPerformanceCounter(&li);
        return li.QuadPart;
    };

    // --- Phase 1: XeSS-FG 3X + TargetOutputFps=144 + UI texture at 1280x720 (30 base presents) ---
    // Measure steady-state frames 5..29 to empirically verify XeLL+XeSS-FG 144 FPS output pacing!
    (void)proxy->ConsumePerf();
    int64_t p1SteadyStartQpc = 0;
    uint64_t p1SteadyStartOut = 0;
    HRESULT lastPresentHr = S_OK;
    for (int f = 0; f < 30; ++f)
    {
        if (f == 5)
        {
            p1SteadyStartQpc = readQpc();
            p1SteadyStartOut = proxy->GetXeSSFGStatus().totalOutputFramesPresented;
        }
        const float clear[4] = {0.1f + 0.02f * (f % 10), 0.25f, 0.45f, 1.0f};
        // Simulate ExecuteCapturedFrame calling NotifyRenderSubmitStart() once per 3D frame
        // (second call in the same frame must be a safe no-op!).
        proxy->NotifyRenderSubmitStart();
        proxy->NotifyRenderSubmitStart();
        immCtx->ClearRenderTargetView(bbRtv.Get(), clear);
        PumpWindowMessages(hwnd);
        hr = proxy->Present(0, 0);
        lastPresentHr = hr;
        if (FAILED(hr))
        {
            std::cerr << "FAIL Present(1280x720) frame=" << f << " hr=" << aco::FormatHResult(hr) << '\n';
            return 10;
        }
    }
    const int64_t p1SteadyEndQpc = readQpc();
    std::cout << "debug_presentHr=" << aco::FormatHResult(lastPresentHr)
              << " winVisible=" << (IsWindowVisible(hwnd) ? 1 : 0) << '\n';
    proxy->RefreshXeLLReportsNow();
    const aco::ProxySwapChainPerf perf720 = proxy->ConsumePerf();
    const aco::XeLLStatus xellAfter30 = proxy->GetXeLLStatus();
    const aco::XeSSFGStatus fgAfter30 = proxy->GetXeSSFGStatus();
    const double p1SteadyMs = static_cast<double>(p1SteadyEndQpc - p1SteadyStartQpc) * qpcToMs;
    const double p1SteadyBaseFps = (p1SteadyMs > 0.0) ? (25.0 * 1000.0 / p1SteadyMs) : 0.0;
    const uint64_t p1SteadyOutFrames =
        (fgAfter30.totalOutputFramesPresented >= p1SteadyStartOut)
            ? (fgAfter30.totalOutputFramesPresented - p1SteadyStartOut)
            : 25;
    const double p1SteadyOutFps = (p1SteadyMs > 0.0) ? (static_cast<double>(p1SteadyOutFrames) * 1000.0 / p1SteadyMs) : 0.0;

    std::cout << std::fixed << std::setprecision(2)
              << "phase1_fg3x_1280x720_30f presents=" << perf720.presents
              << " vsync=" << (proxy->LastSyncInterval() != 0u ? 1 : 0)
              << " fgOutTotal=" << perf720.fgOutputFrames
              << " fgUiTagged=" << perf720.fgUiTagged << '/' << perf720.fgActiveFrames
              << " fgHudlessTagged=" << perf720.fgHudlessTagged
              << " fgDirectUav=" << (proxy->IsFgDirectUavSupported() ? 1 : 0)
              << " steady25Ms=" << p1SteadyMs
              << " steadyBaseFps=" << p1SteadyBaseFps
              << " steadyOutFps=" << p1SteadyOutFps
              << " xell(avail=" << (xellAfter30.available ? 1 : 0)
              << ",on=" << (xellAfter30.enabled ? 1 : 0)
              << ",ver=" << xellAfter30.versionMajor << '.' << xellAfter30.versionMinor << '.' << xellAfter30.versionPatch
              << ",minUs=" << xellAfter30.minimumIntervalUs
              << ",earlySub=" << xellAfter30.earlyRenderSubmitCalls
              << ",latMs=" << xellAfter30.totalLatencyMs << ")"
              << " fg(avail=" << (fgAfter30.available ? 1 : 0)
              << ",ver=" << fgAfter30.versionMajor << '.' << fgAfter30.versionMinor << '.' << fgAfter30.versionPatch
              << ",on=" << (fgAfter30.enabled ? 1 : 0)
              << ",mult=" << fgAfter30.multiplier << "X"
              << ",maxMult=" << fgAfter30.maxSupportedMultiplier << "X"
              << ",lastPresented=" << fgAfter30.lastFramesPresented
              << ",res=" << fgAfter30.lastFrameGenResultName
              << ",rvZeroCopy=" << (fgAfter30.zeroCopyValidityActive ? 1 : 0)
              << ",hudless=" << (fgAfter30.lastFrameUsedHudless ? 1 : 0)
              << ",ui=" << (fgAfter30.lastFrameUsedUi ? 1 : 0)
              << ",uiComp=" << (fgAfter30.uiCompositionEnabled ? 1 : 0)
              << ",extHeaps=" << (fgAfter30.externalHeapsActive ? 1 : 0)
              << "(hp=" << (fgAfter30.externalHeapsHighPriority ? 1 : 0)
              << ",MB=" << (static_cast<double>(fgAfter30.externalHeapBytes) / (1024.0 * 1024.0)) << ")"
              << ",sceneThresh=" << fgAfter30.sceneChangeThreshold
              << ",passHudless=" << (fgAfter30.passHudlessColor ? 1 : 0)
              << ",psoCache(lib=" << (fgAfter30.pipelineLibraryActive ? 1 : 0)
              << ",hit=" << (fgAfter30.pipelineCacheHit ? 1 : 0)
              << ",saved=" << (fgAfter30.pipelineCacheSaved ? 1 : 0)
              << ",kb=" << (static_cast<double>(fgAfter30.pipelineCacheBytes) / 1024.0)
              << ",buildMs=" << fgAfter30.pipelineBuildMs << "))\n";

    if (proxy->LastSyncInterval() != 0u)
    {
        std::cerr << "FAIL Phase 1 expected LastSyncInterval()==0 after Present(0,0), got "
                  << proxy->LastSyncInterval() << '\n';
        return 10;
    }

    const bool presentOccluded = (lastPresentHr == DXGI_STATUS_OCCLUDED);
    auto expectedPresentedFor = [&](uint32_t mult) -> uint32_t {
        // When DXGI returns DXGI_STATUS_OCCLUDED (e.g. locked screen / occluded desktop),
        // libxess_fg logs one occluded-present warning and reports framesPresented = mult - 1.
        // On a visible display (S_OK), framesPresented == mult.
        return presentOccluded ? std::max<uint32_t>(1u, mult - 1u) : mult;
    };

    aco::XeSSFGStatus fg4xProbe{};
    aco::XeSSFGStatus fg3xProbe{};
    if (fgAfter30.available)
    {
        // Also probe 4X and 3X explicitly to prove exact monotonic scaling (4X = 3X + 1 = 2X + 2).
        proxy->SetXeSSFGModeImmediate(true, 4);
        for (int f = 0; f < 8; ++f)
        {
            const float clear[4] = {0.1f, 0.2f + 0.02f * f, 0.4f, 1.0f};
            immCtx->ClearRenderTargetView(bbRtv.Get(), clear);
            PumpWindowMessages(hwnd);
            proxy->Present(0, 0);
        }
        fg4xProbe = proxy->GetXeSSFGStatus();
        std::cout << "probe_4x mult=" << fg4xProbe.multiplier
                  << " lastPresented=" << fg4xProbe.lastFramesPresented
                  << " res=" << fg4xProbe.lastFrameGenResultName << '\n';
        proxy->SetXeSSFGModeImmediate(true, 3);
        for (int f = 0; f < 8; ++f)
        {
            const float clear[4] = {0.1f, 0.2f + 0.02f * f, 0.4f, 1.0f};
            immCtx->ClearRenderTargetView(bbRtv.Get(), clear);
            PumpWindowMessages(hwnd);
            proxy->Present(0, 0);
        }
        fg3xProbe = proxy->GetXeSSFGStatus();
        std::cout << "probe_3x mult=" << fg3xProbe.multiplier
                  << " lastPresented=" << fg3xProbe.lastFramesPresented
                  << " res=" << fg3xProbe.lastFrameGenResultName << '\n';

        const bool basePacingOk = (p1SteadyBaseFps >= 43.0 && p1SteadyBaseFps <= 53.0);
        if (!fgAfter30.enabled || fgAfter30.multiplier != 3 ||
            fgAfter30.lastFramesPresented != expectedPresentedFor(3) ||
            fg4xProbe.lastFramesPresented != expectedPresentedFor(4) ||
            fg3xProbe.lastFramesPresented != expectedPresentedFor(3) ||
            !basePacingOk ||
            fgAfter30.totalOutputFramesPresented <= fgAfter30.totalBasePresents ||
            !fgAfter30.zeroCopyValidityActive ||
            !fgAfter30.lastFrameUsedHudless ||
            !fgAfter30.lastFrameUsedUi ||
            perf720.fgActiveFrames != 30 ||
            perf720.fgUiTagged != 30 ||
            perf720.fgHudlessTagged != 30 ||
            perf720.fgGammaMatchedFrames != 0 ||
            perf720.fgDirectUavFrames != 0 ||
            fgAfter30.uiCompositionEnabled ||
            xellAfter30.earlyRenderSubmitCalls < 25 ||
            fgAfter30.lastFrameGenResult < 0)
        {
            std::cerr << "FAIL Phase 1 XeSS-FG 3X verification failed (mult=" << fgAfter30.multiplier
                      << " lastPresented=" << fgAfter30.lastFramesPresented
                      << " expected=" << expectedPresentedFor(3)
                      << " baseFps=" << p1SteadyBaseFps
                      << " res=" << fgAfter30.lastFrameGenResultName
                      << " ui=" << (fgAfter30.lastFrameUsedUi ? 1 : 0) << ")\n";
            return 10;
        }
    }

    // --- Phase 2: ResizeBuffers(3, 1920, 1080) with active XeSS-FG 3X -> 25 presents ---
    bbRtv.Reset();
    bbTex.Reset();
    hr = proxy->ResizeBuffers(3, 1920, 1080, DXGI_FORMAT_R8G8B8A8_UNORM, 0);
    if (FAILED(hr) || observedResizeW != 1920 || observedResizeH != 1080)
    {
        std::cerr << "FAIL ResizeBuffers(1920x1080) hr=" << aco::FormatHResult(hr)
                  << " observed=" << observedResizeW << 'x' << observedResizeH << '\n';
        return 11;
    }
    curMvW = 1480;
    curMvH = 832;
    if (!acquireBackBufferRtv(1920, 1080, bbTex, bbRtv) ||
        !CreateFgMotionDepthTextures(device11.Get(), curMvW, curMvH, fgMvTex11, fgDepthTex11) ||
        !CreateFgHudlessTexture(device11.Get(), 1920, 1080, fgHudlessTex11) ||
        !CreateFgUiTexture(device11.Get(), 1920, 1080, fgUiTex11))
    {
        std::cerr << "FAIL GetBuffer(0)/MV/HUD-less/UI recreate after resize to 1920x1080\n";
        return 12;
    }
    curUiW = 1920;
    curUiH = 1080;

    int64_t p2SteadyStartQpc = 0;
    uint64_t p2SteadyStartOut = 0;
    for (int f = 0; f < 25; ++f)
    {
        if (f == 5)
        {
            p2SteadyStartQpc = readQpc();
            p2SteadyStartOut = proxy->GetXeSSFGStatus().totalOutputFramesPresented;
        }
        const float clear[4] = {0.2f, 0.4f, 0.15f + 0.03f * (f % 10), 1.0f};
        immCtx->ClearRenderTargetView(bbRtv.Get(), clear);
        hr = proxy->Present(0, 0);
        if (FAILED(hr))
        {
            std::cerr << "FAIL Present(1920x1080) frame=" << f << " hr=" << aco::FormatHResult(hr) << '\n';
            return 13;
        }
    }
    const int64_t p2SteadyEndQpc = readQpc();
    const aco::ProxySwapChainPerf perf1080 = proxy->ConsumePerf();
    const aco::XeSSFGStatus fgAfter1080 = proxy->GetXeSSFGStatus();
    const double p2SteadyMs = static_cast<double>(p2SteadyEndQpc - p2SteadyStartQpc) * qpcToMs;
    const double p2SteadyBaseFps = (p2SteadyMs > 0.0) ? (20.0 * 1000.0 / p2SteadyMs) : 0.0;
    const uint64_t p2SteadyOutFrames =
        (fgAfter1080.totalOutputFramesPresented >= p2SteadyStartOut)
            ? (fgAfter1080.totalOutputFramesPresented - p2SteadyStartOut)
            : 20;
    const double p2SteadyOutFps = (p2SteadyMs > 0.0) ? (static_cast<double>(p2SteadyOutFrames) * 1000.0 / p2SteadyMs) : 0.0;

    std::cout << "phase2_resize_fg3x_1920x1080_25f presents=" << perf1080.presents
              << " fgOutTotal=" << perf1080.fgOutputFrames
              << " steady20Ms=" << p2SteadyMs
              << " steadyBaseFps=" << p2SteadyBaseFps
              << " steadyOutFps=" << p2SteadyOutFps
              << " lastPresented=" << fgAfter1080.lastFramesPresented
              << " res=" << fgAfter1080.lastFrameGenResultName
              << " ui=" << (fgAfter1080.lastFrameUsedUi ? 1 : 0) << '\n';

    if (fgAfter1080.available &&
        (fgAfter1080.lastFramesPresented != expectedPresentedFor(3) ||
         fgAfter1080.lastFrameGenResult < 0 ||
         !fgAfter1080.lastFrameUsedUi ||
         p2SteadyBaseFps < 43.0 || p2SteadyBaseFps > 53.0))
    {
        std::cerr << "FAIL Phase 2 XeSS-FG 3X after ResizeBuffers failed!\n";
        return 13;
    }

    // --- Phase 3: Live 3X -> 2X -> OFF -> XeLL toggle -> 3X transitions ---
    proxy->SetXeSSFGModeImmediate(true, 2);
    for (int f = 0; f < 15; ++f)
    {
        const float clear[4] = {0.25f, 0.35f, 0.2f + 0.02f * (f % 8), 1.0f};
        immCtx->ClearRenderTargetView(bbRtv.Get(), clear);
        if (FAILED(proxy->Present(0, 0)))
        {
            std::cerr << "FAIL Present during FG 2X\n";
            return 14;
        }
    }
    const aco::XeSSFGStatus fg2x = proxy->GetXeSSFGStatus();

    proxy->SetXeSSFGModeImmediate(false, 2);
    for (int f = 0; f < 6; ++f)
    {
        const float clear[4] = {0.3f, 0.15f, 0.35f, 1.0f};
        immCtx->ClearRenderTargetView(bbRtv.Get(), clear);
        if (FAILED(proxy->Present(0, 0)))
        {
            std::cerr << "FAIL Present during FG OFF\n";
            return 14;
        }
    }
    const aco::XeSSFGStatus fgOff = proxy->GetXeSSFGStatus();

    // Test XeLL OFF -> ON while FG is OFF
    proxy->RequestToggleXeLL();
    for (int f = 0; f < 5; ++f)
    {
        const float clear[4] = {0.3f, 0.2f, 0.35f, 1.0f};
        immCtx->ClearRenderTargetView(bbRtv.Get(), clear);
        if (FAILED(proxy->Present(0, 0)))
            return 15;
    }
    const aco::XeLLStatus xellOff = proxy->GetXeLLStatus();

    proxy->RequestToggleXeLL();
    for (int f = 0; f < 5; ++f)
    {
        const float clear[4] = {0.15f, 0.35f, 0.3f, 1.0f};
        immCtx->ClearRenderTargetView(bbRtv.Get(), clear);
        if (FAILED(proxy->Present(0, 0)))
            return 16;
    }
    const aco::XeLLStatus xellOnAgain = proxy->GetXeLLStatus();

    // Switch back OFF -> 3X
    proxy->SetXeSSFGModeImmediate(true, 3);
    for (int f = 0; f < 10; ++f)
    {
        const float clear[4] = {0.18f, 0.42f, 0.28f, 1.0f};
        immCtx->ClearRenderTargetView(bbRtv.Get(), clear);
        if (FAILED(proxy->Present(0, 0)))
            return 17;
    }
    const aco::XeSSFGStatus fg3xAgain = proxy->GetXeSSFGStatus();

    // --- Phase 4: Non-3D menu/loading standby (valid3dFrame=false) -> 3D resume ---
    feedValid3dFrame = false;
    for (int f = 0; f < 5; ++f)
    {
        const float clear[4] = {0.05f, 0.05f, 0.08f, 1.0f};
        immCtx->ClearRenderTargetView(bbRtv.Get(), clear);
        if (FAILED(proxy->Present(0, 0)))
            return 18;
    }
    const aco::XeSSFGStatus fgStandby = proxy->GetXeSSFGStatus();

    feedValid3dFrame = true;
    for (int f = 0; f < 8; ++f)
    {
        const float clear[4] = {0.22f, 0.38f, 0.48f, 1.0f};
        immCtx->ClearRenderTargetView(bbRtv.Get(), clear);
        if (FAILED(proxy->Present(0, 0)))
            return 19;
    }
    const aco::XeSSFGStatus fgResumed = proxy->GetXeSSFGStatus();

    std::cout << "phase3_transitions fg2x(mult=" << fg2x.multiplier << ",pres=" << fg2x.lastFramesPresented << ")"
              << " fgOff(en=" << (fgOff.enabled ? 1 : 0) << ",pres=" << fgOff.lastFramesPresented << ")"
              << " xell(off=" << (xellOff.enabled ? 1 : 0) << ",on=" << (xellOnAgain.enabled ? 1 : 0) << ")"
              << " fg3xAgain(mult=" << fg3xAgain.multiplier << ",pres=" << fg3xAgain.lastFramesPresented << ")"
              << " standby(pres=" << fgStandby.lastFramesPresented << ",res=" << fgStandby.lastFrameGenResultName << ")"
              << " resumed(pres=" << fgResumed.lastFramesPresented << ",res=" << fgResumed.lastFrameGenResultName << ")"
              << " fgStateNotifies=" << fgStateNotifyCount << '\n';

    if (xellOff.available && xellOff.enabled)
    {
        std::cerr << "FAIL XeLL did not toggle OFF\n";
        return 15;
    }
    if (xellOnAgain.available && !xellOnAgain.enabled)
    {
        std::cerr << "FAIL XeLL did not toggle back ON\n";
        return 17;
    }
    if (fg2x.available)
    {
        if (fg2x.multiplier != 2 || fg2x.lastFramesPresented != expectedPresentedFor(2) ||
            fgOff.enabled || fgOff.lastFramesPresented != 1 ||
            fg3xAgain.multiplier != 3 || fg3xAgain.lastFramesPresented != expectedPresentedFor(3) ||
            fg4xProbe.lastFramesPresented != fg3xProbe.lastFramesPresented + 1 ||
            fg3xProbe.lastFramesPresented != fg2x.lastFramesPresented + 1 ||
            fgStandby.lastFramesPresented != 1 || fgStandby.lastFrameGenResult < 0 ||
            fgResumed.lastFramesPresented != expectedPresentedFor(3) || fgResumed.lastFrameGenResult < 0 ||
            fgStateNotifyCount < 5)
        {
            std::cerr << "FAIL Phase 3/4 XeSS-FG live toggle or standby/resume verification failed!\n";
            return 19;
        }
    }

    // --- Phase 5: Rapid 4X -> OFF -> 2X -> 3X -> 4X -> OFF Stress + 4x F8 Coalescing Test ---
    if (fgAfter30.available)
    {
        auto presentOnceTimedMs = [&](float r, float g, float b) -> double {
            const float clear[4] = {r, g, b, 1.0f};
            immCtx->ClearRenderTargetView(bbRtv.Get(), clear);
            PumpWindowMessages(hwnd);
            const int64_t t0 = readQpc();
            const HRESULT pHr = proxy->Present(0, 0);
            const int64_t t1 = readQpc();
            if (FAILED(pHr))
                return -1.0;
            return static_cast<double>(t1 - t0) * qpcToMs;
        };

        mockDrawIndCount = 650;
        feedValid3dFrame = true;

        // 5a. Warm up 4X, then switch 4X -> OFF via F8 and verify EVERY post-OFF Present returns < 50 ms!
        proxy->SetXeSSFGModeImmediate(true, 4);
        for (int f = 0; f < 6; ++f)
        {
            if (presentOnceTimedMs(0.15f, 0.25f + 0.02f * f, 0.45f) < 0.0)
                return 20;
        }
        proxy->RequestCycleXeSSFG(); // 4X -> OFF applied at end of next Present
        const double transition4xToOffMs = presentOnceTimedMs(0.2f, 0.2f, 0.2f);
        if (transition4xToOffMs < 0.0 || proxy->GetXeSSFGStatus().enabled)
        {
            std::cerr << "FAIL Phase 5a 4X -> OFF via F8 did not turn OFF (ms=" << transition4xToOffMs << ")\n";
            return 20;
        }
        double maxPostOffPresentMs = 0.0;
        for (int f = 0; f < 5; ++f)
        {
            const double ms = presentOnceTimedMs(0.3f, 0.15f, 0.25f);
            if (ms < 0.0)
                return 20;
            maxPostOffPresentMs = std::max(maxPostOffPresentMs, ms);
        }

        // 5b. Coalesce 3 rapid F8 presses in 1 frame: OFF -> 2X -> 3X -> 4X in AT MOST 1 SDK transition!
        const uint32_t interpBefore3 = proxy->GetXeSSFGStatus().sdkNumInterpCallCount;
        const uint32_t notifyBefore3 = fgStateNotifyCount;
        proxy->RequestCycleXeSSFG();
        proxy->RequestCycleXeSSFG();
        proxy->RequestCycleXeSSFG();
        if (presentOnceTimedMs(0.1f, 0.3f, 0.4f) < 0.0)
            return 21;
        const aco::XeSSFGStatus after3Presses = proxy->GetXeSSFGStatus();
        const uint32_t interpDelta3 = after3Presses.sdkNumInterpCallCount - interpBefore3;
        const uint32_t notifyDelta3 = fgStateNotifyCount - notifyBefore3;

        // 5c. Coalesce 4 rapid F8 presses in 1 frame from 4X: full ring wrap-around (4X -> 4X = ZERO SDK calls!).
        const uint32_t interpBefore4 = after3Presses.sdkNumInterpCallCount;
        const uint32_t notifyBefore4 = fgStateNotifyCount;
        proxy->RequestCycleXeSSFG();
        proxy->RequestCycleXeSSFG();
        proxy->RequestCycleXeSSFG();
        proxy->RequestCycleXeSSFG();
        if (presentOnceTimedMs(0.15f, 0.35f, 0.45f) < 0.0)
            return 21;
        const aco::XeSSFGStatus after4Presses = proxy->GetXeSSFGStatus();
        const uint32_t interpDelta4 = after4Presses.sdkNumInterpCallCount - interpBefore4;
        const uint32_t notifyDelta4 = fgStateNotifyCount - notifyBefore4;

        // 5d. Rapid stress sequence: 4X -> OFF -> 2X -> 3X -> 4X -> OFF
        struct Step { bool en; uint32_t mult; };
        const Step stressSteps[] = {
            {true, 4}, {false, 4}, {true, 2}, {true, 3}, {true, 4}, {false, 4}
        };
        double maxStressOffPresentMs = 0.0;
        for (const Step& st : stressSteps)
        {
            proxy->SetXeSSFGModeImmediate(st.en, st.mult);
            for (int f = 0; f < 4; ++f)
            {
                const double ms = presentOnceTimedMs(0.2f, 0.25f, 0.3f + 0.05f * f);
                if (ms < 0.0)
                {
                    std::cerr << "FAIL Phase 5d Present failed in stress step en=" << st.en << " mult=" << st.mult << '\n';
                    return 22;
                }
                if (!st.en)
                    maxStressOffPresentMs = std::max(maxStressOffPresentMs, ms);
            }
        }
        const aco::XeSSFGStatus afterStress = proxy->GetXeSSFGStatus();

        std::cout << "phase5_rapid_stress_coalesce trans4xOffMs=" << transition4xToOffMs
                  << " maxPostOffMs=" << maxPostOffPresentMs
                  << " maxStressOffMs=" << maxStressOffPresentMs
                  << " f8x3(en=" << (after3Presses.enabled ? 1 : 0) << ",mult=" << after3Presses.multiplier
                  << ",interpDelta=" << interpDelta3 << ",notifyDelta=" << notifyDelta3 << ")"
                  << " f8x4(en=" << (after4Presses.enabled ? 1 : 0) << ",mult=" << after4Presses.multiplier
                  << ",interpDelta=" << interpDelta4 << ",notifyDelta=" << notifyDelta4 << ")"
                  << " finalRes=" << afterStress.lastFrameGenResultName << '\n';

        if (maxPostOffPresentMs >= 50.0 || maxStressOffPresentMs >= 50.0 ||
            !after3Presses.enabled || after3Presses.multiplier != 4 || interpDelta3 > 1 || notifyDelta3 != 1 ||
            !after4Presses.enabled || after4Presses.multiplier != 4 || interpDelta4 != 0 || notifyDelta4 != 0 ||
            afterStress.enabled || afterStress.lastFrameGenResult < 0)
        {
            std::cerr << "FAIL Phase 5 rapid 4X->OFF stress or F8 coalescing check failed!\n";
            return 22;
        }

        // --- Phase 6: World Map / Menu Auto-Pause Hysteresis (AutoPauseMenuDrawThreshold=180) ---
        mockDrawIndCount = 600;
        proxy->SetXeSSFGModeImmediate(true, 4);
        for (int f = 0; f < 8; ++f)
        {
            if (presentOnceTimedMs(0.15f, 0.3f, 0.4f) < 0.0)
                return 23;
        }
        const aco::XeSSFGStatus p6BeforeMap = proxy->GetXeSSFGStatus();
        const aco::XeLLStatus xellBeforeMap = proxy->GetXeLLStatus();

        // Feed 5 consecutive low-draw frames (< 180): MUST NOT pause yet (hysteresis = 6 frames).
        mockDrawIndCount = 110;
        for (int f = 0; f < 5; ++f)
        {
            if (presentOnceTimedMs(0.35f, 0.3f, 0.2f) < 0.0)
                return 23;
        }
        const aco::XeSSFGStatus p6At5Low = proxy->GetXeSSFGStatus();

        // 6th consecutive low-draw frame: MUST enter menuPause, pause cb2+UI, AND lift XeLL cap (minUs == 0)!
        if (presentOnceTimedMs(0.35f, 0.3f, 0.2f) < 0.0)
            return 23;
        const aco::XeSSFGStatus p6At6Low = proxy->GetXeSSFGStatus();
        const aco::XeLLStatus xellOnMap = proxy->GetXeLLStatus();
        const bool p6Cb2PausedAtEnter = observedCb2Paused;
        const bool p6UiPausedAtEnter = observedMenuPaused;

        // Simulate a brief menu-tab switch spike (drawInd=340 for 4 frames, then back to 135):
        // Frame 1 of spike wakes cb2 early while staying in MENU_PAUSE; dropping back to 135 re-pauses cb2!
        mockDrawIndCount = 340;
        if (presentOnceTimedMs(0.36f, 0.31f, 0.21f) < 0.0)
            return 23;
        const bool p6Cb2PausedOnSpike1 = observedCb2Paused;
        for (int f = 1; f < 4; ++f)
        {
            if (presentOnceTimedMs(0.36f, 0.31f, 0.21f) < 0.0)
                return 23;
        }
        const aco::XeSSFGStatus p6AfterTabSpike = proxy->GetXeSSFGStatus();
        mockDrawIndCount = 135;
        for (int f = 0; f < 2; ++f)
        {
            if (presentOnceTimedMs(0.36f, 0.31f, 0.21f) < 0.0)
                return 23;
        }
        const bool p6Cb2RepausedAfterSpike = observedCb2Paused;

        // Return to 3D (drawInd=500 >= 220): frame 1 wakes cb2 early (even if valid3dFrame was false!),
        // frames 1..9 MUST stay in MENU_PAUSE (exit hysteresis = 10 frames).
        mockDrawIndCount = 500;
        feedValid3dFrame = false; // Simulate cb2 being paused on 1st exit frame!
        if (presentOnceTimedMs(0.2f, 0.4f, 0.3f) < 0.0)
            return 24;
        const bool p6Cb2PausedOnExit1 = observedCb2Paused;
        feedValid3dFrame = true; // Next frames have fresh CPU cb2 matrices again.
        for (int f = 1; f < 9; ++f)
        {
            if (presentOnceTimedMs(0.2f, 0.4f, 0.3f) < 0.0)
                return 24;
        }
        const aco::XeSSFGStatus p6At9High = proxy->GetXeSSFGStatus();

        // 10th consecutive high-draw frame: MUST exit menuPause AND restore XeLL 4X cap (27777 us)!
        if (presentOnceTimedMs(0.2f, 0.4f, 0.3f) < 0.0)
            return 24;
        const aco::XeSSFGStatus p6At10High = proxy->GetXeSSFGStatus();
        const aco::XeLLStatus xellBackIn3d = proxy->GetXeLLStatus();
        const bool p6MenuPausedAtExit = observedMenuPaused;
        const bool p6Cb2PausedAtExit = observedCb2Paused;

        // Present 6 more 3D frames -> FG 4X seamlessly generating again with resetHistory!
        for (int f = 0; f < 6; ++f)
        {
            if (presentOnceTimedMs(0.2f, 0.42f, 0.35f) < 0.0)
                return 24;
        }
        const aco::XeSSFGStatus p6Resumed3d = proxy->GetXeSSFGStatus();

        std::cout << "phase6_menu_autopause before(paused=" << (p6BeforeMap.menuPaused ? 1 : 0)
                  << ",minUs=" << xellBeforeMap.minimumIntervalUs << ",pres=" << p6BeforeMap.lastFramesPresented << ")"
                  << " low5(paused=" << (p6At5Low.menuPaused ? 1 : 0) << ")"
                  << " low6(paused=" << (p6At6Low.menuPaused ? 1 : 0)
                  << ",cb2P=" << (p6Cb2PausedAtEnter ? 1 : 0)
                  << ",uiP=" << (p6UiPausedAtEnter ? 1 : 0)
                  << ",minUs=" << xellOnMap.minimumIntervalUs << ",pres=" << p6At6Low.lastFramesPresented << ")"
                  << " tabSpike(paused=" << (p6AfterTabSpike.menuPaused ? 1 : 0)
                  << ",cb2Wake1=" << (!p6Cb2PausedOnSpike1 ? 1 : 0)
                  << ",cb2Repause=" << (p6Cb2RepausedAfterSpike ? 1 : 0) << ")"
                  << " high1(cb2Wake=" << (!p6Cb2PausedOnExit1 ? 1 : 0) << ")"
                  << " high9(paused=" << (p6At9High.menuPaused ? 1 : 0) << ")"
                  << " high10(paused=" << (p6At10High.menuPaused ? 1 : 0)
                  << ",minUs=" << xellBackIn3d.minimumIntervalUs << ")"
                  << " resumed3d(pres=" << p6Resumed3d.lastFramesPresented
                  << ",res=" << p6Resumed3d.lastFrameGenResultName << ")\n";

        if (p6BeforeMap.menuPaused || xellBeforeMap.minimumIntervalUs != 27777u ||
            p6At5Low.menuPaused ||
            !p6At6Low.menuPaused || !p6At6Low.enabled || p6At6Low.lastFramesPresented != 1 || xellOnMap.minimumIntervalUs != 0u ||
            !p6Cb2PausedAtEnter || !p6UiPausedAtEnter ||
            p6Cb2PausedOnSpike1 || !p6AfterTabSpike.menuPaused || !p6Cb2RepausedAfterSpike ||
            p6Cb2PausedOnExit1 ||
            !p6At9High.menuPaused ||
            p6At10High.menuPaused || p6MenuPausedAtExit || p6Cb2PausedAtExit || xellBackIn3d.minimumIntervalUs != 27777u ||
            p6Resumed3d.lastFramesPresented != expectedPresentedFor(4) || p6Resumed3d.lastFrameGenResult < 0)
        {
            std::cerr << "FAIL Phase 6 World Map / Menu auto-pause hysteresis verification failed!\n";
            return 24;
        }

        // --- Phase 7: HUD-less + UI (RV_UNTIL_NEXT_PRESENT) + GammaMatch(0.7353) with UiComposition=1/0 + Early XeLL ---
        (void)proxy->ConsumePerf();
        mockUiCompGamma = 0.7353f;
        proxy->SetXeSSFGUiCompositionImmediate(true);
        const uint64_t earlyBeforeP7 = proxy->GetXeLLStatus().earlyRenderSubmitCalls;
        for (int f = 0; f < 8; ++f)
        {
            proxy->NotifyRenderSubmitStart();
            proxy->NotifyRenderSubmitStart(); // Idempotent within the same frame
            if (presentOnceTimedMs(0.18f, 0.35f + 0.02f * f, 0.42f) < 0.0)
                return 25;
        }
        const aco::XeSSFGStatus p7UiCompOn = proxy->GetXeSSFGStatus();
        const aco::XeLLStatus p7Xell = proxy->GetXeLLStatus();

        proxy->SetXeSSFGUiCompositionImmediate(false);
        for (int f = 0; f < 6; ++f)
        {
            proxy->NotifyRenderSubmitStart();
            if (presentOnceTimedMs(0.22f, 0.30f, 0.46f) < 0.0)
                return 25;
        }
        mockUiCompGamma = 1.0f;
        const aco::XeSSFGStatus p7UiCompOff = proxy->GetXeSSFGStatus();
        const aco::XeLLStatus p7XellFinal = proxy->GetXeLLStatus();
        const aco::ProxySwapChainPerf p7Perf = proxy->ConsumePerf();
        const uint64_t earlyDeltaP7 = p7XellFinal.earlyRenderSubmitCalls - earlyBeforeP7;

        std::cout << "phase7_hudless_uicomp_gammamatch_earlyxell uiComp1(cfg=" << (p7UiCompOn.uiCompositionConfigured ? 1 : 0)
                  << ",active=" << (p7UiCompOn.uiCompositionEnabled ? 1 : 0)
                  << ",hudless=" << (p7UiCompOn.lastFrameUsedHudless ? 1 : 0)
                  << ",ui=" << (p7UiCompOn.lastFrameUsedUi ? 1 : 0)
                  << ",pres=" << p7UiCompOn.lastFramesPresented
                  << ",res=" << p7UiCompOn.lastFrameGenResultName << ")"
                  << " uiComp0(cfg=" << (p7UiCompOff.uiCompositionConfigured ? 1 : 0)
                  << ",active=" << (p7UiCompOff.uiCompositionEnabled ? 1 : 0)
                  << ",hudless=" << (p7UiCompOff.lastFrameUsedHudless ? 1 : 0)
                  << ",ui=" << (p7UiCompOff.lastFrameUsedUi ? 1 : 0)
                  << ",pres=" << p7UiCompOff.lastFramesPresented
                  << ",res=" << p7UiCompOff.lastFrameGenResultName << ")"
                  << " gammaMatched=" << p7Perf.fgGammaMatchedFrames << '/' << p7Perf.fgActiveFrames
                  << " directUav=" << p7Perf.fgDirectUavFrames << '/' << p7Perf.fgActiveFrames
                  << " directUavSupported=" << (proxy->IsFgDirectUavSupported() ? 1 : 0)
                  << " earlySubDelta=" << earlyDeltaP7
                  << " xellSubMs=" << p7Xell.renderSubmitMs << '\n';

        const bool expectDirectUav = (adesc.VendorId == 0x8086) || proxy->IsFgDirectUavSupported();
        if (!p7UiCompOn.uiCompositionConfigured || !p7UiCompOn.uiCompositionEnabled ||
            !p7UiCompOn.lastFrameUsedHudless || !p7UiCompOn.lastFrameUsedUi ||
            p7UiCompOn.lastFramesPresented != expectedPresentedFor(4) || p7UiCompOn.lastFrameGenResult < 0 ||
            p7UiCompOff.uiCompositionConfigured || p7UiCompOff.uiCompositionEnabled ||
            !p7UiCompOff.lastFrameUsedHudless || !p7UiCompOff.lastFrameUsedUi ||
            p7UiCompOff.lastFramesPresented != expectedPresentedFor(4) || p7UiCompOff.lastFrameGenResult < 0 ||
            p7Perf.fgActiveFrames != 14 ||
            p7Perf.fgUiTagged != 14 ||
            p7Perf.fgHudlessTagged != 14 ||
            p7Perf.fgGammaMatchedFrames != 14 ||
            (expectDirectUav && (!proxy->IsFgDirectUavSupported() || p7Perf.fgDirectUavFrames != 14)) ||
            earlyDeltaP7 != 14)
        {
            std::cerr << "FAIL Phase 7 HUD-less + UI Composition=0/1 + GammaMatch(0.7353)/DirectUAV or early XeLL verification failed!\n";
            return 25;
        }
    }

    // Clean teardown of first proxy (also ensures PSO cache is flushed to disk).
    bbRtv.Reset();
    bbTex.Reset();
    qiSc3.Reset();
    rawProxy = nullptr;
    proxy->WaitForGpuIdle(10000);
    proxy.Reset();

    // --- Phase 8: Warm Disk ID3D12PipelineLibrary Reload + ResourceValidity=only_now + Stale UI Guard ---
    if (fgAfter30.available)
    {
        aco::ModConfig cfg2 = cfg;
        cfg2.xessFgPassHudlessColor = false;
        cfg2.xessFgResourceValidity = aco::XeSSFGResourceValidity::OnlyNow;
        cfg2.xessFgSceneChangeThreshold = 0.55f;
        cfg2.xessFgMultiplier = 3;

        curMvW = 986;
        curMvH = 554;
        curUiW = 1280;
        curUiH = 720;
        if (!CreateFgMotionDepthTextures(device11.Get(), curMvW, curMvH, fgMvTex11, fgDepthTex11) ||
            !CreateFgHudlessTexture(device11.Get(), curUiW, curUiH, fgHudlessTex11) ||
            !CreateFgUiTexture(device11.Get(), curUiW, curUiH, fgUiTex11))
        {
            std::cerr << "FAIL Phase 8 recreate 720p FG textures\n";
            return 26;
        }

        ComPtr<aco::D3D12ProxySwapChain> proxy2;
        proxy2.Attach(aco::D3D12ProxySwapChain::Create(
            factory4.Get(), device11.Get(), hwnd, scDesc, nullptr, nullptr, cfg2, XESS_SDK_BIN_DIR, cbs));
        if (!proxy2)
        {
            std::cerr << "FAIL Phase 8 D3D12ProxySwapChain::Create\n";
            return 26;
        }
        rawProxy = proxy2.Get();

        ComPtr<ID3D11Texture2D> bbTex2;
        ComPtr<ID3D11RenderTargetView> bbRtv2;
        if (!acquireBackBufferRtv(1280, 720, bbTex2, bbRtv2))
        {
            std::cerr << "FAIL Phase 8 acquireBackBufferRtv\n";
            return 26;
        }
        mockDrawIndCount = 650;
        feedValid3dFrame = true;

        // First verify stale t85 (uiFreshThisFrame=false) is NEVER tagged in PresentImpl!
        mockUiFreshThisFrame = false;
        for (int f = 0; f < 3; ++f)
        {
            const float clear[4] = {0.12f, 0.24f, 0.36f, 1.0f};
            proxy2->NotifyRenderSubmitStart();
            immCtx->ClearRenderTargetView(bbRtv2.Get(), clear);
            PumpWindowMessages(hwnd);
            if (FAILED(proxy2->Present(0, 0)))
            {
                std::cerr << "FAIL Phase 8 stale-UI Present frame=" << f << '\n';
                return 26;
            }
        }
        const aco::XeSSFGStatus p8StaleUi = proxy2->GetXeSSFGStatus();

        // Now feed fresh current-frame t85 with ResourceValidity=only_now!
        mockUiFreshThisFrame = true;
        for (int f = 0; f < 8; ++f)
        {
            const float clear[4] = {0.14f, 0.28f + 0.02f * f, 0.42f, 1.0f};
            proxy2->NotifyRenderSubmitStart();
            immCtx->ClearRenderTargetView(bbRtv2.Get(), clear);
            PumpWindowMessages(hwnd);
            if (FAILED(proxy2->Present(0, 0)))
            {
                std::cerr << "FAIL Phase 8 Present frame=" << f << '\n';
                return 26;
            }
        }
        const aco::XeSSFGStatus p8 = proxy2->GetXeSSFGStatus();
        const aco::ProxySwapChainPerf p8Perf = proxy2->ConsumePerf();

        // Verify LogLevel=off skips ProxySwapChain QPC/perfMutex_ updates while GetOsdMetrics() stays live!
        const uint64_t osdOutBeforeOff = proxy2->GetOsdMetrics().totalOutputFramesPresented;
        aco::SetLogLevel(aco::LogLevel::Off);
        for (int f = 0; f < 3; ++f)
        {
            const float clear[4] = {0.16f, 0.30f, 0.44f, 1.0f};
            proxy2->NotifyRenderSubmitStart();
            immCtx->ClearRenderTargetView(bbRtv2.Get(), clear);
            PumpWindowMessages(hwnd);
            if (FAILED(proxy2->Present(0, 0)))
            {
                aco::SetLogLevel(aco::LogLevel::Info);
                std::cerr << "FAIL Phase 8 LogLevel=off Present frame=" << f << '\n';
                return 26;
            }
        }
        const aco::ProxySwapChainPerf p8OffPerf = proxy2->ConsumePerf();
        const aco::ProxyOsdMetrics p8OffOsd = proxy2->GetOsdMetrics();
        aco::SetLogLevel(aco::LogLevel::Info);

        std::cout << "phase8_pso_cache_rv_onlynow_freshui psoCache(lib=" << (p8.pipelineLibraryActive ? 1 : 0)
                  << ",hit=" << (p8.pipelineCacheHit ? 1 : 0)
                  << ",kb=" << (static_cast<double>(p8.pipelineCacheBytes) / 1024.0)
                  << ",coldBuildMs=" << fgAfter30.pipelineBuildMs
                  << ",warmBuildMs=" << p8.pipelineBuildMs << ")"
                  << " rv=" << aco::XeSSFGResourceValidityName(p8.resourceValidity)
                  << "(zeroCopy=" << (p8.zeroCopyValidityActive ? 1 : 0) << ")"
                  << " passHudless=" << (p8.passHudlessColor ? 1 : 0)
                  << " usedHudless=" << (p8.lastFrameUsedHudless ? 1 : 0)
                  << " staleUsedUi=" << (p8StaleUi.lastFrameUsedUi ? 1 : 0)
                  << " freshUsedUi=" << (p8.lastFrameUsedUi ? 1 : 0)
                  << " fgUiTagged=" << p8Perf.fgUiTagged << '/' << p8Perf.fgActiveFrames
                  << " fgHudlessTagged=" << p8Perf.fgHudlessTagged
                  << " logOffPerfPresents=" << p8OffPerf.presents
                  << " logOffOsdOutDelta=" << (p8OffOsd.totalOutputFramesPresented - osdOutBeforeOff)
                  << " sceneThresh=" << p8.sceneChangeThreshold
                  << " pres=" << p8.lastFramesPresented
                  << " res=" << p8.lastFrameGenResultName << '\n';

        bbRtv2.Reset();
        bbTex2.Reset();
        rawProxy = nullptr;
        proxy2->WaitForGpuIdle(10000);
        proxy2.Reset();

        const bool expectCacheHit = (fgAfter30.pipelineLibraryActive && fgAfter30.pipelineCacheBytes > 0);
        if ((expectCacheHit && !p8.pipelineCacheHit) ||
            p8.resourceValidity != aco::XeSSFGResourceValidity::OnlyNow ||
            p8.zeroCopyValidityActive ||
            p8.passHudlessColor ||
            p8.lastFrameUsedHudless ||
            p8StaleUi.lastFrameUsedUi ||
            !p8.lastFrameUsedUi ||
            p8Perf.fgActiveFrames != 11 ||
            p8Perf.fgUiTagged != 8 ||
            p8Perf.fgHudlessTagged != 0 ||
            p8OffPerf.presents != 0 ||
            p8OffOsd.totalOutputFramesPresented <= osdOutBeforeOff ||
            std::abs(p8.sceneChangeThreshold - 0.55f) > 1e-4f ||
            p8.lastFramesPresented != expectedPresentedFor(3) ||
            p8.lastFrameGenResult < 0)
        {
            std::cerr << "FAIL Phase 8 PSO cache / RV_ONLY_NOW / stale-UI guard verification failed!\n";
            return 26;
        }
    }

    fgHudlessTex11.Reset();
    fgUiTex11.Reset();
    fgDepthTex11.Reset();
    fgMvTex11.Reset();
    osd.Reset();
    DestroyWindow(hwnd);
    DeleteFileW(testPsoCachePath.c_str());

    std::cout << "proxy-swapchain-smoke PASSED\n";
    aco::ShutdownLogger();
    return 0;
}
