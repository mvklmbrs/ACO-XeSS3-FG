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
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

#include "camera_math.h"
#include "config.h"
#include "frame_types.h"
#include "logger.h"
#include "motion_depth_pass.h"
#include "osd_overlay.h"
#include "xess_sr_bridge.h"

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

bool CreateTex2D(
    ID3D11Device* device,
    UINT w,
    UINT h,
    DXGI_FORMAT fmt,
    UINT bindFlags,
    const void* initData,
    UINT rowPitch,
    ComPtr<ID3D11Texture2D>& out)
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

bool ReadbackRgba8(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    ID3D11Texture2D* src,
    UINT w,
    UINT h,
    std::vector<uint8_t>& outBytes)
{
    D3D11_TEXTURE2D_DESC desc{};
    src->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging)))
        return false;
    context->CopyResource(staging.Get(), src);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
        return false;
    outBytes.resize(static_cast<size_t>(w) * h * 4);
    for (UINT y = 0; y < h; ++y)
    {
        std::memcpy(
            outBytes.data() + static_cast<size_t>(y) * w * 4,
            static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
            static_cast<size_t>(w) * 4);
    }
    context->Unmap(staging.Get(), 0);
    return true;
}

void BuildLiveOdysseyReversedZTransforms(
    float aspect,
    float clipXYZToViewPos[16],
    float viewToWorld[16],
    float worldViewProjPrevFrame[16],
    float& cb6P22,
    float& cb6P23,
    float& cb6P32)
{
    constexpr float zNear = 0.1f;
    constexpr float zFar = 1200.0f;
    // Live AC Odyssey: cb2 clipXYZToViewPos is Reversed-Z, cb6 holds Standard-Z P22/P23/P32.
    const float revP22 = -zNear / (zNear - zFar);
    const float revP23 = -1.0f;
    const float revP32 = -(zNear * zFar) / (zNear - zFar);
    cb6P22 = zFar / (zNear - zFar);
    cb6P23 = -1.0f;
    cb6P32 = (zNear * zFar) / (zNear - zFar);

    constexpr float fovScaleY = 2.432765f;
    const float fovScaleX = fovScaleY / aspect;
    const float projRevDx[16] = {
        fovScaleX, 0.0f,      0.0f,   0.0f,
        0.0f,      fovScaleY, 0.0f,   0.0f,
        0.0f,      0.0f,      revP22, revP23,
        0.0f,      0.0f,      revP32, 0.0f,
    };
    float projCol[16]{};
    aco::TransposeMatrix4x4(projRevDx, projCol);
    aco::InvertMatrix4x4(projCol, clipXYZToViewPos);

    const float id[16] = {
        1, 0, 0, 0,
        0, 1, 0, 0,
        0, 0, 1, 0,
        0, 0, 0, 1,
    };
    std::copy(id, id + 16, viewToWorld);
    std::copy(projCol, projCol + 16, worldViewProjPrevFrame);
}

bool RunScenario(
    const char* name,
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    aco::MotionDepthPass& mdPass,
    aco::XeSSSRBridge& bridge,
    const aco::ModConfig& config,
    UINT inW,
    UINT inH,
    UINT outW,
    UINT outH,
    UINT frames,
    uint64_t& seqCounter)
{
    std::vector<uint8_t> colorBytes(static_cast<size_t>(inW) * inH * 4);
    std::vector<uint8_t> motionBytes(static_cast<size_t>(inW) * inH * 4);
    std::vector<float> depthValues(static_cast<size_t>(inW) * inH);
    std::vector<uint8_t> respBytes(static_cast<size_t>(inW) * inH, 0);
    std::vector<uint8_t> outputSentinel(static_cast<size_t>(outW) * outH * 4, 0);

    const auto packedStatic = EncodePackedMotion(0.0f, 0.0f, 0);
    const auto packedMoving = EncodePackedMotion(-3.0f / static_cast<float>(inW), +1.5f / static_cast<float>(inH), 0);

    for (UINT y = 0; y < inH; ++y)
    {
        for (UINT x = 0; x < inW; ++x)
        {
            const size_t idx = static_cast<size_t>(y) * inW + x;
            const bool checker = ((x / 16) + (y / 16)) % 2 == 0;
            const bool centerObj = (x > inW / 3 && x < (inW * 2) / 3 && y > inH / 3 && y < (inH * 2) / 3);
            colorBytes[idx * 4 + 0] = centerObj ? (checker ? 220 : 140) : static_cast<uint8_t>((x * 200u) / inW + 30);
            colorBytes[idx * 4 + 1] = centerObj ? (checker ? 90 : 180) : static_cast<uint8_t>((y * 180u) / inH + 40);
            colorBytes[idx * 4 + 2] = centerObj ? 210 : (checker ? 160 : 70);
            colorBytes[idx * 4 + 3] = 255;

            const auto& p = centerObj ? packedMoving : packedStatic;
            std::memcpy(&motionBytes[idx * 4], p.data(), 4);
            depthValues[idx] = centerObj ? 3.5f : (y < inH / 5 ? 5000.0f : 25.0f);
            respBytes[idx] = centerObj ? 64 : 0;
        }
    }

    ComPtr<ID3D11Texture2D> colorTex, motionTex, depthTex, respTex, outputTex;
    if (!CreateTex2D(device, inW, inH, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D11_BIND_SHADER_RESOURCE, colorBytes.data(), inW * 4, colorTex) ||
        !CreateTex2D(device, inW, inH, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D11_BIND_SHADER_RESOURCE, motionBytes.data(), inW * 4, motionTex) ||
        !CreateTex2D(device, inW, inH, DXGI_FORMAT_R32_FLOAT,
            D3D11_BIND_SHADER_RESOURCE, depthValues.data(), inW * sizeof(float), depthTex) ||
        !CreateTex2D(device, inW, inH, DXGI_FORMAT_R8_UNORM,
            D3D11_BIND_SHADER_RESOURCE, respBytes.data(), inW, respTex) ||
        !CreateTex2D(device, outW, outH, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, outputSentinel.data(), outW * 4, outputTex))
    {
        std::cerr << "FAIL [" << name << "] CreateTex2D\n";
        return false;
    }

    constexpr std::array<std::array<float, 2>, 8> kOdysseyHalton{{
        {-0.4375f, -0.055556f},
        { 0.0000f,  0.166667f},
        {-0.2500f, -0.166667f},
        { 0.2500f, -0.277778f},
        {-0.3750f,  0.388889f},
        { 0.1250f,  0.055556f},
        {-0.1250f, -0.388889f},
        { 0.3750f,  0.277778f},
    }};

    aco::CapturedTaaFrame frame{};
    frame.context = context;
    frame.color = colorTex.Get();
    frame.packedMotion = motionTex.Get();
    frame.linearDepth = depthTex.Get();
    frame.responsiveMask = respTex.Get();
    frame.gameOutput = outputTex.Get();
    frame.colorWidth = inW;
    frame.colorHeight = inH;
    frame.colorFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    frame.mvWidth = inW;
    frame.mvHeight = inH;
    frame.motionFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    frame.depthWidth = inW;
    frame.depthHeight = inH;
    frame.depthFormat = DXGI_FORMAT_R32_FLOAT;
    frame.responsiveWidth = inW;
    frame.responsiveHeight = inH;
    frame.responsiveFormat = DXGI_FORMAT_R8_UNORM;
    frame.outputWidth = outW;
    frame.outputHeight = outH;
    frame.outputFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    frame.fullWidth = static_cast<float>(outW);
    frame.fullHeight = static_cast<float>(outH);
    frame.lowWidth = static_cast<float>(inW);
    frame.lowHeight = static_cast<float>(inH);
    frame.zFrontBackValueY = 0.0f; // Reversed-Z far plane = 0.0

    BuildLiveOdysseyReversedZTransforms(
        static_cast<float>(outW) / static_cast<float>(outH),
        frame.clipXYZToViewPos, frame.viewToWorld, frame.worldViewProjPrevFrame,
        frame.projection22, frame.projection23, frame.projection32);
    frame.maxViewDepthParams[0] = 0.0f;
    frame.maxViewDepthParams[1] = frame.projection32;
    frame.maxViewDepthParams[2] = frame.projection23;
    frame.maxViewDepthParams[3] = frame.projection22;

    bool usedDirectUav = false;
    (void)bridge.ConsumePerfBreakdown();

    for (UINT f = 0; f < frames; ++f)
    {
        frame.sequence = ++seqCounter;
        frame.jitterX = kOdysseyHalton[f % kOdysseyHalton.size()][0];
        frame.jitterY = kOdysseyHalton[f % kOdysseyHalton.size()][1];

        aco::XeSSFrameInput xIn{};
        xIn.context = context;
        xIn.colorTexture = colorTex.Get();
        xIn.responsiveMaskTexture = respTex.Get();
        xIn.gameOutputTexture = outputTex.Get();
        xIn.inputWidth = inW;
        xIn.inputHeight = inH;
        xIn.outputWidth = outW;
        xIn.outputHeight = outH;
        xIn.colorFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        xIn.outputFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        xIn.responsiveFormat = DXGI_FORMAT_R8_UNORM;
        xIn.jitterX = frame.jitterX;
        xIn.jitterY = frame.jitterY;
        xIn.depthInverted = true;
        xIn.resetHistory = (f == 0);
        xIn.allowWaitOnBusySlot = true;
        xIn.sharpenPass = (config.xessSrSharpness > 0.0f) ? &mdPass : nullptr;

        ID3D11UnorderedAccessView* extMotionUav = nullptr;
        ID3D11UnorderedAccessView* extDepthUav = nullptr;
        if (bridge.PrepareDirectTargets(xIn, config, &extMotionUav, &extDepthUav) &&
            extMotionUav && extDepthUav)
        {
            xIn.motionDepthWrittenDirectly = true;
            usedDirectUav = true;
        }
        else
        {
            extMotionUav = nullptr;
            extDepthUav = nullptr;
            xIn.motionDepthWrittenDirectly = false;
        }

        aco::CameraMatrices cam{};
        if (!mdPass.Process(frame, config, aco::DebugViewMode::Off, false, &cam, extMotionUav, extDepthUav))
        {
            std::cerr << "FAIL [" << name << "] MotionDepthPass::Process frame=" << f << '\n';
            return false;
        }
        if (!mdPass.EffectiveDepthInverted() || cam.projectionResidual > 1e-4f)
        {
            std::cerr << "FAIL [" << name << "] Reversed-Z alignment broken inverted="
                      << mdPass.EffectiveDepthInverted() << " residual=" << cam.projectionResidual << '\n';
            return false;
        }

        xIn.decodedMotionTexture = mdPass.DecodedMotionTexture();
        xIn.deviceDepthTexture = mdPass.DeviceDepthTexture();
        xIn.depthInverted = mdPass.EffectiveDepthInverted();

        if (!bridge.Execute(xIn, config))
        {
            std::cerr << "FAIL [" << name << "] XeSSSRBridge::Execute frame=" << f
                      << " status=" << bridge.Status().statusText << '\n';
            return false;
        }
        const aco::XeSSBridgeOsdStatus osdSt = bridge.OsdStatus();
        const aco::XeSSBridgeStatus fullSt = bridge.Status();
        if (osdSt.failureLatched != fullSt.failureLatched ||
            std::strcmp(osdSt.activeQualityName, fullSt.activeQualityName) != 0 ||
            std::strcmp(osdSt.activeBackendShortTag, fullSt.activeBackendShortTag) != 0)
        {
            std::cerr << "FAIL [" << name << "] OsdStatus() diverged from Status()\n";
            return false;
        }
    }

    const aco::XeSSPerfBreakdown pb = bridge.ConsumePerfBreakdown();
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    const double qpcToMs = (freq.QuadPart > 0) ? (1000.0 / static_cast<double>(freq.QuadPart)) : 0.0;
    const double fDiv = std::max(1.0, static_cast<double>(frames));

    std::vector<uint8_t> readback;
    if (!ReadbackRgba8(device, context, outputTex.Get(), outW, outH, readback))
    {
        std::cerr << "FAIL [" << name << "] ReadbackRgba8\n";
        return false;
    }

    uint8_t minRgb = 255;
    uint8_t maxRgb = 0;
    uint64_t sumR = 0, sumG = 0, sumB = 0;
    uint64_t samples = 0;
    for (size_t p = 0; p < static_cast<size_t>(outW) * outH; p += 13)
    {
        const uint8_t r = readback[p * 4 + 0];
        const uint8_t g = readback[p * 4 + 1];
        const uint8_t b = readback[p * 4 + 2];
        minRgb = std::min({minRgb, r, g, b});
        maxRgb = std::max({maxRgb, r, g, b});
        sumR += r;
        sumG += g;
        sumB += b;
        ++samples;
    }

    const aco::XeSSBridgeStatus st = bridge.Status();
    std::cout << "scenario[" << name << "] backend=" << (st.activeBackendName ? st.activeBackendName : "?")
              << " in=" << inW << 'x' << inH
              << " out=" << outW << 'x' << outH
              << " quality=" << st.activeQualitySetting << '(' << (st.activeQualityName ? st.activeQualityName : "?") << ')'
              << " flags=0x" << std::hex << st.activeInitFlags << std::dec
              << " directUav=" << (usedDirectUav ? 1 : 0)
              << " frames=" << st.executedFrames
              << " perfMs(copy=" << (pb.copyTicks * qpcToMs / fDiv)
              << ",rec=" << (pb.recordTicks * qpcToMs / fDiv)
              << ",sig11=" << (pb.sig11Ticks * qpcToMs / fDiv)
              << ",d12=" << (pb.d12Ticks * qpcToMs / fDiv)
              << ",wait11=" << (pb.wait11Ticks * qpcToMs / fDiv)
              << ",slotWait=" << (pb.waitTicks * qpcToMs / fDiv)
              << ",busy=" << pb.busyDrops << ")"
              << " rgbRange=[" << static_cast<unsigned>(minRgb) << "," << static_cast<unsigned>(maxRgb) << "]"
              << " meanRGB=(" << (sumR / samples) << "," << (sumG / samples) << "," << (sumB / samples) << ")\n";

    if (maxRgb <= minRgb || maxRgb < 100)
    {
        std::cerr << "FAIL [" << name << "] XeSS output appears blank/invalid\n";
        return false;
    }
    return true;
}

bool RunGpuCameraCbAndRawShaderCheck(
    ID3D11Device* device,
    ID3D11DeviceContext* context)
{
    constexpr UINT kW = 320;
    constexpr UINT kH = 180;

    std::vector<uint8_t> colorBytes(static_cast<size_t>(kW) * kH * 4, 128);
    std::vector<uint8_t> motionBytes(static_cast<size_t>(kW) * kH * 4);
    std::vector<float> depthValues(static_cast<size_t>(kW) * kH);
    const auto packedZero = EncodePackedMotion(0.0f, 0.0f, 0);
    for (UINT y = 0; y < kH; ++y)
    {
        for (UINT x = 0; x < kW; ++x)
        {
            const size_t idx = static_cast<size_t>(y) * kW + x;
            std::memcpy(&motionBytes[idx * 4], packedZero.data(), 4);
            // Top third = sky (5000m -> FarMotion), bottom two-thirds = foreground (5m)
            depthValues[idx] = (y < kH / 3) ? 5000.0f : 5.0f;
        }
    }

    ComPtr<ID3D11Texture2D> colorTex, motionTex, depthTex;
    if (!CreateTex2D(device, kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE,
            colorBytes.data(), kW * 4, colorTex) ||
        !CreateTex2D(device, kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE,
            motionBytes.data(), kW * 4, motionTex) ||
        !CreateTex2D(device, kW, kH, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE,
            depthValues.data(), kW * sizeof(float), depthTex))
    {
        std::cerr << "FAIL [GpuCameraCbRaw] CreateTex2D\n";
        return false;
    }

    aco::CapturedTaaFrame cpuFrame{};
    cpuFrame.sequence = 1;
    cpuFrame.context = context;
    cpuFrame.color = colorTex.Get();
    cpuFrame.packedMotion = motionTex.Get();
    cpuFrame.linearDepth = depthTex.Get();
    cpuFrame.colorWidth = kW; cpuFrame.colorHeight = kH;
    cpuFrame.mvWidth = kW; cpuFrame.mvHeight = kH;
    cpuFrame.depthWidth = kW; cpuFrame.depthHeight = kH;
    cpuFrame.outputWidth = kW; cpuFrame.outputHeight = kH;
    cpuFrame.zFrontBackValueY = 0.0f;
    BuildLiveOdysseyReversedZTransforms(
        static_cast<float>(kW) / static_cast<float>(kH),
        cpuFrame.clipXYZToViewPos, cpuFrame.viewToWorld, cpuFrame.worldViewProjPrevFrame,
        cpuFrame.projection22, cpuFrame.projection23, cpuFrame.projection32);
    // Add slight camera yaw/translation in previous WVP so sky FarMotion is clearly non-zero!
    cpuFrame.worldViewProjPrevFrame[3] += 0.25f;
    cpuFrame.maxViewDepthParams[0] = 0.0f;
    cpuFrame.maxViewDepthParams[1] = cpuFrame.projection32;
    cpuFrame.maxViewDepthParams[2] = cpuFrame.projection23;
    cpuFrame.maxViewDepthParams[3] = cpuFrame.projection22;

    // Build GPU constant buffers matching live AC Odyssey sizes (2048B cb2, 512B cb4).
    std::vector<uint8_t> cb2Bytes(2048, 0);
    std::vector<uint8_t> cb4Bytes(512, 0);
    std::memcpy(cb2Bytes.data() + 80, cpuFrame.viewToWorld, sizeof(cpuFrame.viewToWorld));
    std::memcpy(cb2Bytes.data() + 852, &cpuFrame.zFrontBackValueY, sizeof(float));
    std::memcpy(cb2Bytes.data() + 1088, cpuFrame.clipXYZToViewPos, sizeof(cpuFrame.clipXYZToViewPos));
    std::memcpy(cb4Bytes.data() + 192, cpuFrame.worldViewProjPrevFrame, sizeof(cpuFrame.worldViewProjPrevFrame));

    ComPtr<ID3D11Buffer> gpuCb2, gpuCb4;
    D3D11_BUFFER_DESC bd{};
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.ByteWidth = static_cast<UINT>(cb2Bytes.size());
    D3D11_SUBRESOURCE_DATA init2{cb2Bytes.data(), 0, 0};
    if (FAILED(device->CreateBuffer(&bd, &init2, &gpuCb2)))
        return false;
    bd.ByteWidth = static_cast<UINT>(cb4Bytes.size());
    D3D11_SUBRESOURCE_DATA init4{cb4Bytes.data(), 0, 0};
    if (FAILED(device->CreateBuffer(&bd, &init4, &gpuCb4)))
        return false;

    aco::ModConfig cfg{};
    cfg.depthConvention = aco::DepthConventionMode::Auto;
    cfg.motionDilationMode = aco::MotionDilationMode::RawCenter;

    aco::MotionDepthPass pass;
    // Frame 1 (CPU cb2/cb4): establishes nativeDepthInverted=true (Reversed-Z).
    if (!pass.Process(cpuFrame, cfg, aco::DebugViewMode::Off, false))
        return false;

    auto readFloatPixel = [&](ID3D11Texture2D* tex, UINT px, UINT py, float& outVal) -> bool {
        D3D11_TEXTURE2D_DESC td{};
        tex->GetDesc(&td);
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> stage;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &stage)))
            return false;
        context->CopyResource(stage.Get(), tex);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(context->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &m)) || !m.pData)
            return false;
        const auto* ptr = reinterpret_cast<const float*>(
            static_cast<const uint8_t*>(m.pData) + py * m.RowPitch + px * sizeof(float));
        outVal = *ptr;
        context->Unmap(stage.Get(), 0);
        return true;
    };

    float cpuNearDepth = 0.0f, cpuSkyDepth = 0.0f;
    if (!readFloatPixel(pass.DeviceDepthTexture(), kW / 2, (kH * 2) / 3, cpuNearDepth) ||
        !readFloatPixel(pass.DeviceDepthTexture(), kW / 2, kH / 6, cpuSkyDepth))
        return false;

    // Frame 2 (GPU-copied cb2/cb4 + main_raw shader, zero CPU camera matrices):
    aco::CapturedTaaFrame gpuFrame = cpuFrame;
    gpuFrame.sequence = 2;
    gpuFrame.hasCpuCameraMatrices = false;
    gpuFrame.hasCpuPrevWvp = false;
    gpuFrame.gpuCb2 = gpuCb2.Get();
    gpuFrame.gpuCb4 = gpuCb4.Get();
    std::memset(gpuFrame.clipXYZToViewPos, 0, sizeof(gpuFrame.clipXYZToViewPos));
    std::memset(gpuFrame.viewToWorld, 0, sizeof(gpuFrame.viewToWorld));
    std::memset(gpuFrame.worldViewProjPrevFrame, 0, sizeof(gpuFrame.worldViewProjPrevFrame));
    gpuFrame.zFrontBackValueY = 123.0f; // Poison CPU value to prove shader reads GpuZFrontBackValueY!

    const aco::ResolvedDepthProjection resolved = pass.ResolveDepthPolarity(gpuFrame, cfg);
    if (!resolved.valid || !resolved.effectiveDepthInverted || !resolved.invertOutputDepth)
    {
        std::cerr << "FAIL [GpuCameraCbRaw] unexpected polarity resolved valid=" << resolved.valid
                  << " effInv=" << resolved.effectiveDepthInverted
                  << " invertOut=" << resolved.invertOutputDepth << '\n';
        return false;
    }
    if (!pass.Process(gpuFrame, cfg, aco::DebugViewMode::Off, false, nullptr, nullptr, nullptr, &resolved))
        return false;

    float gpuNearDepth = 0.0f, gpuSkyDepth = 0.0f;
    if (!readFloatPixel(pass.DeviceDepthTexture(), kW / 2, (kH * 2) / 3, gpuNearDepth) ||
        !readFloatPixel(pass.DeviceDepthTexture(), kW / 2, kH / 6, gpuSkyDepth))
        return false;

    // Frame 3 (Stage 4 split mode: CPU cb2 + GPU cb4, extracts exact CameraMatrices for XeSS-FG while cb4 stays GPU-only!):
    aco::CapturedTaaFrame splitFrame = cpuFrame;
    splitFrame.sequence = 3;
    splitFrame.hasCpuCameraMatrices = true;
    splitFrame.hasCpuPrevWvp = false;
    splitFrame.gpuCb2 = nullptr;
    splitFrame.gpuCb4 = gpuCb4.Get();
    std::memset(splitFrame.worldViewProjPrevFrame, 0, sizeof(splitFrame.worldViewProjPrevFrame));

    aco::CameraMatrices splitCam{};
    if (!pass.Process(splitFrame, cfg, aco::DebugViewMode::Off, false, &splitCam))
        return false;
    float splitNearDepth = 0.0f, splitSkyDepth = 0.0f;
    if (!readFloatPixel(pass.DeviceDepthTexture(), kW / 2, (kH * 2) / 3, splitNearDepth) ||
        !readFloatPixel(pass.DeviceDepthTexture(), kW / 2, kH / 6, splitSkyDepth))
        return false;

    const float nearDiff = std::abs(gpuNearDepth - cpuNearDepth);
    const float skyDiff = std::abs(gpuSkyDepth - cpuSkyDepth);
    const float splitNearDiff = std::abs(splitNearDepth - cpuNearDepth);
    const float splitSkyDiff = std::abs(splitSkyDepth - cpuSkyDepth);
    std::cout << "scenario[GpuCameraCb_MainRaw_320x180] cpuNear=" << cpuNearDepth
              << " gpuNear=" << gpuNearDepth << " diff=" << nearDiff
              << " cpuSky=" << cpuSkyDepth << " gpuSky=" << gpuSkyDepth << " skyDiff=" << skyDiff
              << " splitCamValid=" << (splitCam.valid ? 1 : 0)
              << " splitDiff=(" << splitNearDiff << "," << splitSkyDiff << ")\n";
    if (nearDiff > 1e-4f || skyDiff > 1e-4f || !(gpuNearDepth > gpuSkyDepth) ||
        !splitCam.valid || splitNearDiff > 1e-4f || splitSkyDiff > 1e-4f)
    {
        std::cerr << "FAIL [GpuCameraCbRaw] depth/camera mismatch between CPU, GPU, and split cb2/cb4 modes\n";
        return false;
    }
    return true;
}

bool RunOsdOverlaySmoke(ID3D11Device* device, ID3D11DeviceContext* context)
{
    constexpr UINT kW = 1280;
    constexpr UINT kH = 720;
    std::vector<uint8_t> bg(static_cast<size_t>(kW) * kH * 4);
    for (size_t i = 0; i < static_cast<size_t>(kW) * kH; ++i)
    {
        bg[i * 4 + 0] = 60;
        bg[i * 4 + 1] = 80;
        bg[i * 4 + 2] = 120;
        bg[i * 4 + 3] = 255;
    }

    ComPtr<ID3D11Texture2D> targetTex;
    if (!CreateTex2D(device, kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, bg.data(), kW * 4, targetTex))
    {
        std::cerr << "FAIL [OsdOverlay] CreateTex2D\n";
        return false;
    }

    aco::OsdOverlay osd;
    aco::OsdSnapshot snap{};
    snap.xessEnabled = true;
    snap.xessActive = true;
    snap.xessFailed = false;
    snap.qualityName = "NativeAA";
    snap.backendTag = "DX11";
    snap.proxyActive = true;
    snap.xellAvailable = true;
    snap.xellEnabled = true;
    snap.xellLatencyMs = 22.4f;
    snap.fgAvailable = true;
    snap.fgEnabled = true;
    snap.fgActive = true;
    snap.fgMultiplier = 3;
    snap.fgTargetOutputFps = 144;
    snap.debugMode = aco::DebugViewMode::Off;
    snap.fps = 48.0f;
    snap.frameMs = 20.8f;
    snap.outFps = 143.8f;
    snap.outFrameMs = 6.95f;
    snap.inputWidth = 1480;
    snap.inputHeight = 832;
    snap.outputWidth = 1920;
    snap.outputHeight = 1080;

    if (!osd.RenderToTexture(context, targetTex.Get(), snap, 2))
    {
        std::cerr << "FAIL [OsdOverlay] RenderToTexture returned false\n";
        return false;
    }

    std::vector<uint8_t> readback;
    if (!ReadbackRgba8(device, context, targetTex.Get(), kW, kH, readback))
    {
        std::cerr << "FAIL [OsdOverlay] ReadbackRgba8\n";
        return false;
    }

    // Check top-left OSD panel region [16..340, 16..90] for darkened panel background AND bright green/white glyphs.
    uint32_t darkPanelPixels = 0;
    uint32_t brightGreenGlyphPixels = 0;
    uint32_t brightWhiteGlyphPixels = 0;
    for (UINT y = 16; y < 112; ++y)
    {
        for (UINT x = 16; x < 380; ++x)
        {
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4;
            const uint8_t r = readback[idx + 0];
            const uint8_t g = readback[idx + 1];
            const uint8_t b = readback[idx + 2];
            if (r < 35 && g < 45 && b < 60)
                ++darkPanelPixels;
            if (g > 200 && g > static_cast<unsigned>(r) + 60)
                ++brightGreenGlyphPixels;
            if (r > 200 && g > 200 && b > 200)
                ++brightWhiteGlyphPixels;
        }
    }

    // Check bottom-right corner outside OSD panel is completely untouched (60, 80, 120).
    const size_t outIdx = (static_cast<size_t>(kH - 10) * kW + (kW - 10)) * 4;
    const bool outsideUntouched =
        readback[outIdx + 0] == 60 && readback[outIdx + 1] == 80 && readback[outIdx + 2] == 120;

    osd.OnBeforeResizeBuffers();
    osd.Reset();

    std::cout << "scenario[OsdOverlay_1280x720] darkPanelPx=" << darkPanelPixels
              << " greenGlyphPx=" << brightGreenGlyphPixels
              << " whiteGlyphPx=" << brightWhiteGlyphPixels
              << " outsideUntouched=" << (outsideUntouched ? 1 : 0) << '\n';

    if (darkPanelPixels < 1000 || brightGreenGlyphPixels < 50 || brightWhiteGlyphPixels < 50 || !outsideUntouched)
    {
        std::cerr << "FAIL [OsdOverlay] unexpected OSD pixel stats\n";
        return false;
    }
    return true;
}
} // namespace

int main()
{
    const std::wstring logPath = aco::SiblingPath(nullptr, L"xess_bridge_smoke.log");
    aco::InitLogger(logPath, aco::LogLevel::Info);

    ComPtr<IDXGIAdapter1> adapter = SelectPreferredIntelAdapter();
    if (!adapter)
    {
        std::cerr << "FAIL no hardware DXGI adapter found\n";
        return 1;
    }
    DXGI_ADAPTER_DESC1 desc{};
    adapter->GetDesc1(&desc);
    std::cout << "adapter=\"" << aco::Utf8FromWide(desc.Description) << "\""
              << " vendor=" << aco::FormatHex(desc.VendorId, 4)
              << " vramMB=" << (desc.DedicatedVideoMemory / (1024ull * 1024ull)) << '\n';

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL fl{};
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    HRESULT hr = D3D11CreateDevice(
        adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
        levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
        &device, &fl, &context);
    if (FAILED(hr) || !device || !context)
    {
        std::cerr << "FAIL D3D11CreateDevice hr=" << aco::FormatHResult(hr) << '\n';
        return 2;
    }

    aco::MotionDepthPass mdPass;
    uint64_t seq = 0;

    // 0. GPU-copied cb2/cb4 + main_raw shader verification
    if (!RunGpuCameraCbAndRawShaderCheck(device.Get(), context.Get()))
        return 3;

    // 1. Native D3D11 backend (libxess_dx11.dll) with Backend=Auto verification:
    //    Uses native D3D11 when Intel driver extension (igdext64.dll) is accessible, or cleanly falls back to D3D12.
    {
        aco::XeSSSRBridge autoBridge;
        autoBridge.SetSearchDirectory(XESS_SDK_BIN_DIR);

        aco::ModConfig autoCfg{};
        autoCfg.depthConvention = aco::DepthConventionMode::Auto;
        autoCfg.motionDilationMode = aco::MotionDilationMode::RawCenter;
        autoCfg.xessSrEnabledByDefault = true;
        autoCfg.xessSrBackend = aco::XeSSBackendMode::Auto;
        autoCfg.xessSrQuality = aco::XeSSQualityMode::Auto;
        autoCfg.xessSrSdkLogLevel = aco::XeSSSdkLogLevel::Info;
        autoCfg.xessSrUseResponsiveMask = true;
        autoCfg.xessSrSharpness = 0.0f;

        if (!RunScenario("AutoBackend_NativeAA_1280x720_30f", device.Get(), context.Get(), mdPass, autoBridge, autoCfg,
                1280, 720, 1280, 720, 30, seq))
            return 4;

        // Exact 77.1% PixelDensity=0.77100 -> 1480x832 -> 1920x1080 MUST select UltraQualityPlus (105) without fallback!
        if (!RunScenario("AutoBackend_Upscale_771pct_1480x832_to_1920x1080", device.Get(), context.Get(), mdPass, autoBridge, autoCfg,
                1480, 832, 1920, 1080, 6, seq))
            return 4;
        if (autoBridge.Status().activeQualitySetting != 105)
        {
            std::cerr << "FAIL [1480x832->1920x1080] expected UltraQualityPlus(105), got "
                      << autoBridge.Status().activeQualitySetting
                      << " (" << autoBridge.Status().activeQualityName << ")\n";
            return 4;
        }

        // Also verify 1478x832 -> 1920x1080 selects UltraQualityPlus (105) without fallback.
        if (!RunScenario("AutoBackend_Upscale_1478x832_to_1920x1080", device.Get(), context.Get(), mdPass, autoBridge, autoCfg,
                1478, 832, 1920, 1080, 4, seq))
            return 4;
        if (autoBridge.Status().activeQualitySetting != 105)
        {
            std::cerr << "FAIL [1478x832->1920x1080] expected UltraQualityPlus(105), got "
                      << autoBridge.Status().activeQualitySetting
                      << " (" << autoBridge.Status().activeQualityName << ")\n";
            return 4;
        }

        if (!RunScenario("AutoBackend_Upscale_80pct_1536x864_to_1920x1080", device.Get(), context.Get(), mdPass, autoBridge, autoCfg,
                1536, 864, 1920, 1080, 6, seq))
            return 4;

        autoCfg.xessSrSharpness = 0.35f;
        autoCfg.xessSrMaxResponsiveMaskValue = 0.65f;
        if (!RunScenario("AutoBackend_Upscale_80pct_RCAS_1536x864_to_1920x1080", device.Get(), context.Get(), mdPass, autoBridge, autoCfg,
                1536, 864, 1920, 1080, 4, seq))
            return 4;
        if (std::abs(autoBridge.Status().activeMaxResponsiveMaskValue - 0.65f) > 1e-4f)
        {
            std::cerr << "FAIL [AutoBackend] activeMaxResponsiveMaskValue mismatch: "
                      << autoBridge.Status().activeMaxResponsiveMaskValue << '\n';
            return 4;
        }

        // Part A Item 2: invalid jitter (NaN / >0.5) must cleanly skip frame WITHOUT latching permanent FALLBACK,
        // and the immediately following valid frame must succeed!
        {
            aco::XeSSFrameInput badJitter{};
            badJitter.context = context.Get();
            badJitter.inputWidth = 1536;
            badJitter.inputHeight = 864;
            badJitter.outputWidth = 1920;
            badJitter.outputHeight = 1080;
            badJitter.jitterX = std::numeric_limits<float>::quiet_NaN();
            badJitter.jitterY = 0.95f;
            const bool r1 = autoBridge.Execute(badJitter, autoCfg);
            badJitter.jitterX = 0.75f;
            badJitter.jitterY = -0.1f;
            const bool r2 = autoBridge.Execute(badJitter, autoCfg);
            const bool latched = autoBridge.Status().failureLatched;
            std::cout << "check[InvalidJitterNonLatch] r1=" << (r1 ? 1 : 0)
                      << " r2=" << (r2 ? 1 : 0)
                      << " failureLatched=" << (latched ? 1 : 0) << '\n';
            if (r1 || r2 || latched)
            {
                std::cerr << "FAIL [InvalidJitterNonLatch] bad jitter should skip without latching FALLBACK\n";
                return 4;
            }
            if (!RunScenario("AutoBackend_RecoveryAfterBadJitter_1536x864_to_1920x1080",
                    device.Get(), context.Get(), mdPass, autoBridge, autoCfg, 1536, 864, 1920, 1080, 2, seq))
                return 4;
        }

        autoBridge.WaitForGpuIdle(10000);
        autoBridge.Shutdown(false);
    }

    // 2. D3D12 bridge backend with external high-priority temp heaps & minimal shared flags
    aco::XeSSSRBridge bridge;
    bridge.SetSearchDirectory(XESS_SDK_BIN_DIR);

    aco::ModConfig cfg{};
    cfg.depthConvention = aco::DepthConventionMode::Auto;
    cfg.motionDilationMode = aco::MotionDilationMode::RawCenter;
    cfg.xessSrEnabledByDefault = true;
    cfg.xessSrBackend = aco::XeSSBackendMode::D3D12;
    cfg.xessSrQuality = aco::XeSSQualityMode::Auto;
    cfg.xessSrSdkLogLevel = aco::XeSSSdkLogLevel::Info;
    cfg.xessSrUseResponsiveMask = false;
    cfg.xessSrSharpness = 0.0f;

    // 2a. NativeAA (100% scale: 1280x720 -> 1280x720, 30 frames continuous no-Flush ring stress)
    if (!RunScenario("D3D12_NativeAA_1280x720_30f", device.Get(), context.Get(), mdPass, bridge, cfg,
            1280, 720, 1280, 720, 30, seq))
        return 5;
    if (std::strcmp(bridge.Status().activeBackendName, "d3d12") != 0)
    {
        std::cerr << "FAIL expected backend=d3d12, got " << bridge.Status().activeBackendName << '\n';
        return 5;
    }

    // 2b. Query xessGetOptimalInputResolution for 1920x1080 across all XeSS presets
    {
        struct PresetInfo { int32_t id; const char* name; };
        constexpr PresetInfo kPresets[] = {
            {106, "NativeAA"},
            {105, "UltraQualityPlus"},
            {104, "UltraQuality"},
            {103, "Quality"},
            {102, "Balanced"},
            {101, "Performance"},
            {100, "UltraPerformance"},
        };
        std::cout << "--- xessGetOptimalInputResolution(output=1920x1080) ---\n";
        for (const auto& p : kPresets)
        {
            uint32_t optW{}, optH{}, minW{}, minH{}, maxW{}, maxH{};
            if (bridge.QueryOptimalInputResolution(1920, 1080, p.id, optW, optH, minW, minH, maxW, maxH))
            {
                const bool fits80 = (1536 >= minW && 864 >= minH && 1536 <= maxW && 864 <= maxH);
                const bool fits771 = (1480 >= minW && 832 >= minH && 1480 <= maxW && 832 <= maxH);
                const bool fits70 = (1344 >= minW && 756 >= minH && 1344 <= maxW && 756 <= maxH);
                std::cout << "  preset[" << p.id << " " << p.name << "] opt=" << optW << 'x' << optH
                          << " min=" << minW << 'x' << minH
                          << " max=" << maxW << 'x' << maxH
                          << " fits1536x864=" << (fits80 ? "YES" : "no")
                          << " fits1480x832=" << (fits771 ? "YES" : "no")
                          << " fits1344x756=" << (fits70 ? "YES" : "no") << '\n';
            }
            else
            {
                std::cout << "  preset[" << p.id << " " << p.name << "] QUERY_FAILED\n";
            }
        }
    }

    // 2c. Real 80% upscale target (1536x864 -> 1920x1080) on Intel Arc A730M
    if (!RunScenario("D3D12_Upscale_80pct_1536x864_to_1920x1080", device.Get(), context.Get(), mdPass, bridge, cfg,
            1536, 864, 1920, 1080, 6, seq))
        return 6;

    // 2d. Dynamic upscale (70% -> 100%: 896x504 -> 1280x720)
    if (!RunScenario("D3D12_Upscale_70pct_896x504_to_1280x720", device.Get(), context.Get(), mdPass, bridge, cfg,
            896, 504, 1280, 720, 4, seq))
        return 7;

    // 2e. Responsive mask (t88) + MaxResponsiveMaskValue + optional RCAS sharpening enabled at 1280x720 -> 1280x720
    cfg.xessSrUseResponsiveMask = true;
    cfg.xessSrMaxResponsiveMaskValue = 0.72f;
    cfg.xessSrSharpness = 0.35f;
    if (!RunScenario("D3D12_ResponsiveMask_RCAS_1280x720", device.Get(), context.Get(), mdPass, bridge, cfg,
            1280, 720, 1280, 720, 4, seq))
        return 8;
    if (std::abs(bridge.Status().activeMaxResponsiveMaskValue - 0.72f) > 1e-4f)
    {
        std::cerr << "FAIL [D3D12] activeMaxResponsiveMaskValue mismatch: "
                  << bridge.Status().activeMaxResponsiveMaskValue << '\n';
        return 8;
    }

    // 3. Built-in 5x7 bitmap font OSD overlay GPU render check
    if (!RunOsdOverlaySmoke(device.Get(), context.Get()))
        return 9;

    if (!bridge.WaitForGpuIdle(10000))
    {
        std::cerr << "FAIL WaitForGpuIdle\n";
        return 10;
    }
    bridge.Shutdown(false);
    mdPass.Reset();

    std::cout << "xess-bridge-smoke PASSED\n";
    aco::ShutdownLogger();
    return 0;
}
