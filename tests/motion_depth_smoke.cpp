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
#include <sstream>
#include <string>
#include <vector>

#include "camera_math.h"
#include "config.h"
#include "frame_types.h"
#include "logger.h"
#include "motion_depth_pass.h"

using Microsoft::WRL::ComPtr;

namespace
{
float HalfToFloat(uint16_t h)
{
    const uint32_t sign = (static_cast<uint32_t>(h & 0x8000u)) << 16;
    const uint32_t exp = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x03FFu;
    uint32_t bits{};
    if (exp == 0)
    {
        if (mant == 0)
        {
            bits = sign;
        }
        else
        {
            uint32_t m = mant;
            uint32_t e = 127 - 14;
            while ((m & 0x0400u) == 0)
            {
                m <<= 1;
                --e;
            }
            m &= 0x03FFu;
            bits = sign | (e << 23) | (m << 13);
        }
    }
    else if (exp == 31)
    {
        bits = sign | 0x7F800000u | (mant << 13);
    }
    else
    {
        bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
    }
    float out{};
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

// Inverse of DecodePackedMotion in motion_depth_decode.hlsl:
// Takes uvDelta = currentUv - previousUv (which equals -pixelCurrentToPrev / size).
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

std::array<float, 2> CpuFarMotionPixels(
    uint32_t px,
    uint32_t py,
    uint32_t width,
    uint32_t height,
    float zFrontBackValueY,
    const float clipXYZToViewPos[16],
    const float viewToWorld[16],
    const float worldViewProjPrevFrame[16])
{
    auto mulMatVec = [](const float m[16], const double v[4], double out[4]) {
        for (int r = 0; r < 4; ++r)
        {
            out[r] = m[r * 4 + 0] * v[0] + m[r * 4 + 1] * v[1] + m[r * 4 + 2] * v[2] +
                m[r * 4 + 3] * v[3];
        }
    };
    const double curUvX = (static_cast<double>(px) + 0.5) / static_cast<double>(width);
    const double curUvY = (static_cast<double>(py) + 0.5) / static_cast<double>(height);
    const double curClip[4] = {
        curUvX * 2.0 - 1.0,
        curUvY * -2.0 + 1.0,
        static_cast<double>(zFrontBackValueY),
        1.0,
    };
    double viewH[4]{};
    mulMatVec(clipXYZToViewPos, curClip, viewH);
    const double viewPos[4] = {viewH[0] / viewH[3], viewH[1] / viewH[3], viewH[2] / viewH[3], 1.0};
    double worldH[4]{};
    mulMatVec(viewToWorld, viewPos, worldH);
    const double worldPos[4] = {worldH[0], worldH[1], worldH[2], 1.0};
    double prevClip[4]{};
    mulMatVec(worldViewProjPrevFrame, worldPos, prevClip);
    const double prevUvX = (prevClip[0] / prevClip[3]) * 0.5 + 0.5;
    const double prevUvY = (prevClip[1] / prevClip[3]) * -0.5 + 0.5;
    // Pixel-space current -> previous = (prevUv - curUv) * size
    return {
        static_cast<float>((prevUvX - curUvX) * static_cast<double>(width)),
        static_cast<float>((prevUvY - curUvY) * static_cast<double>(height)),
    };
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
        if (FAILED(adapter->GetDesc1(&desc)))
            continue;
        std::cout << "adapter[" << i << "] desc=\"" << aco::Utf8FromWide(desc.Description) << "\""
                  << " vendor=" << aco::FormatHex(desc.VendorId, 4)
                  << " device=" << aco::FormatHex(desc.DeviceId, 4)
                  << " vramMB=" << (desc.DedicatedVideoMemory / (1024ull * 1024ull))
                  << " flags=" << desc.Flags << '\n';
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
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

bool ReadbackTexture(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    ID3D11Texture2D* src,
    UINT rowBytes,
    UINT height,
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
    outBytes.resize(static_cast<size_t>(rowBytes) * height);
    for (UINT y = 0; y < height; ++y)
    {
        std::memcpy(
            outBytes.data() + static_cast<size_t>(y) * rowBytes,
            static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
            rowBytes);
    }
    context->Unmap(staging.Get(), 0);
    return true;
}

void BuildSceneTransforms(
    float zNear,
    float zFar,
    float aspect,
    float clipXYZToViewPos[16],
    float viewToWorld[16],
    float worldViewProjPrevFrame[16],
    float& outP22,
    float& outP23,
    float& outP32)
{
    outP22 = zFar / (zNear - zFar);
    outP23 = -1.0f;
    outP32 = (zNear * zFar) / (zNear - zFar);
    constexpr float fovScaleY = 1.7320508f;
    const float fovScaleX = fovScaleY / aspect;

    const float projDx[16] = {
        fovScaleX, 0.0f,      0.0f,   0.0f,
        0.0f,      fovScaleY, 0.0f,   0.0f,
        0.0f,      0.0f,      outP22, outP23,
        0.0f,      0.0f,      outP32, 0.0f,
    };
    float projCol[16]{};
    aco::TransposeMatrix4x4(projDx, projCol);
    aco::InvertMatrix4x4(projCol, clipXYZToViewPos);

    // Current viewToWorld = identity.
    const float id[16] = {
        1, 0, 0, 0,
        0, 1, 0, 0,
        0, 0, 1, 0,
        0, 0, 0, 1,
    };
    std::copy(id, id + 16, viewToWorld);

    // Previous frame rotated slightly around Y so FarMotion is non-zero in sky.
    const float yaw = 0.015f;
    const float c = std::cos(yaw);
    const float s = std::sin(yaw);
    const float prevViewCol[16] = {
         c,   0.0f, s,    0.0f,
         0.0f, 1.0f, 0.0f, 0.0f,
        -s,   0.0f, c,    0.0f,
         0.0f, 0.0f, 0.0f, 1.0f,
    };
    aco::MultiplyMatrix4x4(projCol, prevViewCol, worldViewProjPrevFrame);
}
} // namespace

int main()
{
    const std::wstring logPath = aco::SiblingPath(nullptr, L"motion_depth_smoke.log");
    aco::InitLogger(logPath, aco::LogLevel::Debug);

    ComPtr<IDXGIAdapter1> adapter = SelectPreferredAdapter();
    D3D_DRIVER_TYPE driverType = adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL level{};
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    HRESULT hr = D3D11CreateDevice(
        adapter.Get(), driverType, nullptr, 0, levels, static_cast<UINT>(std::size(levels)),
        D3D11_SDK_VERSION, &device, &level, &context);
    if (hr == E_INVALIDARG)
    {
        hr = D3D11CreateDevice(
            adapter.Get(), driverType, nullptr, 0, levels + 1, 1,
            D3D11_SDK_VERSION, &device, &level, &context);
    }
    if (FAILED(hr) || !device || !context)
    {
        std::cerr << "FAIL D3D11CreateDevice hr=" << aco::FormatHResult(hr) << '\n';
        return 1;
    }
    std::cout << "selected-feature-level=" << aco::FormatHex(static_cast<uint32_t>(level), 4) << '\n';

    constexpr UINT width = 1280;
    constexpr UINT height = 720;

    std::vector<uint8_t> colorBytes(static_cast<size_t>(width) * height * 4);
    std::vector<uint8_t> motionBytes(static_cast<size_t>(width) * height * 4);
    std::vector<float> depthValues(static_cast<size_t>(width) * height);
    std::vector<uint8_t> outputSentinel(static_cast<size_t>(width) * height * 4);

    // Block A (y < 250): expected MV = (+5.0, -3.0) px (current -> previous) => uvDelta = (-5/W, +3/H)
    // Block B (250 <= y < 500): expected MV = (-12.0, +7.5) px => uvDelta = (+12/W, -7.5/H)
    // Sky (y >= 500): depth = 5000.0 (>= farThreshold ~1200) -> FarMotion branch!
    const auto packedA = EncodePackedMotion(-5.0f / width, +3.0f / height, 255);
    const auto packedB = EncodePackedMotion(+12.0f / width, -7.5f / height, 128);
    const auto packedSky = EncodePackedMotion(0.0f, 0.0f, 0);

    for (UINT y = 0; y < height; ++y)
    {
        for (UINT x = 0; x < width; ++x)
        {
            const size_t idx = static_cast<size_t>(y) * width + x;
            colorBytes[idx * 4 + 0] = static_cast<uint8_t>((x * 255u) / (width - 1));
            colorBytes[idx * 4 + 1] = static_cast<uint8_t>((y * 255u) / (height - 1));
            colorBytes[idx * 4 + 2] = 64;
            colorBytes[idx * 4 + 3] = 255;

            const auto& p = (y < 250) ? packedA : ((y < 500) ? packedB : packedSky);
            std::memcpy(&motionBytes[idx * 4], p.data(), 4);

            if (y < 50)
                depthValues[idx] = 0.2f;
            else if (y < 500)
                depthValues[idx] = 10.0f;
            else
                depthValues[idx] = 5000.0f;

            outputSentinel[idx * 4 + 0] = 17;
            outputSentinel[idx * 4 + 1] = 33;
            outputSentinel[idx * 4 + 2] = 65;
            outputSentinel[idx * 4 + 3] = 255;
        }
    }

    ComPtr<ID3D11Texture2D> colorTex, motionTex, depthTex, outputTex;
    if (!CreateTex2D(device.Get(), width, height, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, colorBytes.data(), width * 4, colorTex) ||
        !CreateTex2D(device.Get(), width, height, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D11_BIND_SHADER_RESOURCE, motionBytes.data(), width * 4, motionTex) ||
        !CreateTex2D(device.Get(), width, height, DXGI_FORMAT_R32_FLOAT,
            D3D11_BIND_SHADER_RESOURCE, depthValues.data(), width * sizeof(float), depthTex) ||
        !CreateTex2D(device.Get(), width, height, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, outputSentinel.data(), width * 4, outputTex))
    {
        std::cerr << "FAIL CreateTex2D\n";
        return 2;
    }

    // Bind sentinel constant buffers to verify ContextStateGuard restores pre-existing D3D11 state.
    D3D11_BUFFER_DESC sentinelCbDesc{};
    sentinelCbDesc.ByteWidth = 16;
    sentinelCbDesc.Usage = D3D11_USAGE_DEFAULT;
    sentinelCbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ComPtr<ID3D11Buffer> sentinelPsCb, sentinelCsCb;
    if (FAILED(device->CreateBuffer(&sentinelCbDesc, nullptr, &sentinelPsCb)) ||
        FAILED(device->CreateBuffer(&sentinelCbDesc, nullptr, &sentinelCsCb)))
    {
        return 3;
    }
    ID3D11Buffer* psBind[] = {sentinelPsCb.Get()};
    ID3D11Buffer* csBind[] = {sentinelCsCb.Get()};
    context->PSSetConstantBuffers(2, 1, psBind);
    context->CSSetConstantBuffers(0, 1, csBind);

    aco::CapturedTaaFrame frame{};
    frame.sequence = 1;
    frame.context = context.Get();
    frame.color = colorTex.Get();
    frame.packedMotion = motionTex.Get();
    frame.linearDepth = depthTex.Get();
    frame.gameOutput = outputTex.Get();
    frame.colorWidth = width;
    frame.colorHeight = height;
    frame.colorFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    frame.mvWidth = width;
    frame.mvHeight = height;
    frame.motionFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    frame.depthWidth = width;
    frame.depthHeight = height;
    frame.depthFormat = DXGI_FORMAT_R32_FLOAT;
    frame.outputWidth = width;
    frame.outputHeight = height;
    frame.outputFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    frame.fullWidth = static_cast<float>(width);
    frame.fullHeight = static_cast<float>(height);
    frame.lowWidth = static_cast<float>(width);
    frame.lowHeight = static_cast<float>(height);
    frame.zFrontBackValueY = 1.0f;

    constexpr float zNear = 0.1f;
    constexpr float zFar = 1200.0f;
    BuildSceneTransforms(
        zNear, zFar, static_cast<float>(width) / static_cast<float>(height),
        frame.clipXYZToViewPos, frame.viewToWorld, frame.worldViewProjPrevFrame,
        frame.projection22, frame.projection23, frame.projection32);
    frame.maxViewDepthParams[0] = 0.0f;
    frame.maxViewDepthParams[1] = frame.projection32;
    frame.maxViewDepthParams[2] = frame.projection23;
    frame.maxViewDepthParams[3] = frame.projection22;

    aco::ModConfig cfg{};
    cfg.motionDilationMode = aco::MotionDilationMode::RawCenter;
    cfg.depthConvention = aco::DepthConventionMode::Auto;

    aco::MotionDepthPass pass;
    aco::CameraMatrices cam{};
    if (!pass.Process(frame, cfg, aco::DebugViewMode::Off, true, &cam))
    {
        std::cerr << "FAIL Process(Off)\n";
        return 4;
    }

    // Verify ContextStateGuard preserved bound constant buffers.
    ComPtr<ID3D11Buffer> checkPsCb, checkCsCb;
    context->PSGetConstantBuffers(2, 1, &checkPsCb);
    context->CSGetConstantBuffers(0, 1, &checkCsCb);
    if (checkPsCb.Get() != sentinelPsCb.Get() || checkCsCb.Get() != sentinelCsCb.Get())
    {
        std::cerr << "FAIL ContextStateGuard did not preserve bound constant buffers\n";
        return 5;
    }

    // Verify DebugViewMode::Off left gameOutput completely untouched.
    std::vector<uint8_t> outReadback;
    if (!ReadbackTexture(device.Get(), context.Get(), outputTex.Get(), width * 4, height, outReadback))
        return 6;
    if (outReadback != outputSentinel)
    {
        std::cerr << "FAIL DebugViewMode::Off modified gameOutput\n";
        return 7;
    }

    // Verify DecodedMotion accuracy on Block A, Block B, and Sky (FarMotion).
    std::vector<uint8_t> mvBytes;
    std::vector<uint8_t> devDepthBytes;
    if (!ReadbackTexture(device.Get(), context.Get(), pass.DecodedMotionTexture(), width * 4, height, mvBytes) ||
        !ReadbackTexture(device.Get(), context.Get(), pass.DeviceDepthTexture(), width * sizeof(float), height, devDepthBytes))
    {
        return 8;
    }

    auto readMv = [&](UINT x, UINT y) -> std::array<float, 2> {
        const size_t off = (static_cast<size_t>(y) * width + x) * 4;
        uint16_t hx{}, hy{};
        std::memcpy(&hx, &mvBytes[off], 2);
        std::memcpy(&hy, &mvBytes[off + 2], 2);
        return {HalfToFloat(hx), HalfToFloat(hy)};
    };
    auto readDepth = [&](UINT x, UINT y) -> float {
        const size_t off = (static_cast<size_t>(y) * width + x) * 4;
        float d{};
        std::memcpy(&d, &devDepthBytes[off], 4);
        return d;
    };

    const auto mvA = readMv(640, 100);
    const auto mvB = readMv(640, 350);
    const auto mvSky = readMv(640, 600);
    const auto expectedSky = CpuFarMotionPixels(
        640, 600, width, height, frame.zFrontBackValueY,
        frame.clipXYZToViewPos, frame.viewToWorld, frame.worldViewProjPrevFrame);

    std::cout << "mvA=(" << mvA[0] << ", " << mvA[1] << ") expected=(5, -3)\n";
    std::cout << "mvB=(" << mvB[0] << ", " << mvB[1] << ") expected=(-12, 7.5)\n";
    std::cout << "mvSky=(" << mvSky[0] << ", " << mvSky[1] << ") expected=("
              << expectedSky[0] << ", " << expectedSky[1] << ")\n";

    if (std::abs(mvA[0] - 5.0f) > 0.1f || std::abs(mvA[1] - (-3.0f)) > 0.1f ||
        std::abs(mvB[0] - (-12.0f)) > 0.15f || std::abs(mvB[1] - 7.5f) > 0.15f ||
        std::abs(mvSky[0] - expectedSky[0]) > 0.15f || std::abs(mvSky[1] - expectedSky[1]) > 0.15f)
    {
        std::cerr << "FAIL decoded motion vector mismatch\n";
        return 9;
    }

    const float dNear = readDepth(640, 25);
    const float dMid = readDepth(640, 200);
    const float dSky = readDepth(640, 600);
    auto expectedDevZ = [&](float d) {
        return std::clamp((frame.projection22 * d - frame.projection32) / (frame.projection23 * d), 0.0f, 1.0f);
    };
    std::cout << "deviceDepth(standard) near=" << dNear << " (exp=" << expectedDevZ(0.2f)
              << ") mid=" << dMid << " (exp=" << expectedDevZ(10.0f)
              << ") sky=" << dSky << " nativeInverted=" << (pass.EffectiveDepthInverted() ? 1 : 0) << '\n';
    if (pass.EffectiveDepthInverted() ||
        std::abs(dNear - expectedDevZ(0.2f)) > 1e-4f ||
        std::abs(dMid - expectedDevZ(10.0f)) > 1e-4f ||
        std::abs(dSky - 1.0f) > 1e-4f)
    {
        std::cerr << "FAIL standard deviceDepth mismatch\n";
        return 10;
    }

    // Verify Forced Inverted mode flips DeviceDepth cleanly.
    cfg.depthConvention = aco::DepthConventionMode::Inverted;
    if (!pass.Process(frame, cfg, aco::DebugViewMode::Off, false))
        return 11;
    if (!ReadbackTexture(device.Get(), context.Get(), pass.DeviceDepthTexture(), width * sizeof(float), height, devDepthBytes))
        return 12;
    const float invNear = readDepth(640, 25);
    const float invSky = readDepth(640, 600);
    std::cout << "deviceDepth(inverted) near=" << invNear << " sky=" << invSky
              << " effectiveInverted=" << (pass.EffectiveDepthInverted() ? 1 : 0) << '\n';
    if (!pass.EffectiveDepthInverted() ||
        std::abs(invNear - (1.0f - expectedDevZ(0.2f))) > 1e-4f ||
        std::abs(invSky - 0.0f) > 1e-4f)
    {
        std::cerr << "FAIL inverted deviceDepth mismatch\n";
        return 13;
    }

    // Test all dilation modes + all debug visualization modes at 1:1.
    cfg.depthConvention = aco::DepthConventionMode::Auto;
    for (uint32_t dil = 0; dil <= 2; ++dil)
    {
        cfg.motionDilationMode = static_cast<aco::MotionDilationMode>(dil);
        if (!pass.Process(frame, cfg, aco::DebugViewMode::Off, false))
            return 14;
    }
    cfg.motionDilationMode = aco::MotionDilationMode::RawCenter;

    for (uint32_t mode = 1; mode < static_cast<uint32_t>(aco::DebugViewMode::Count); ++mode)
    {
        if (!pass.Process(frame, cfg, static_cast<aco::DebugViewMode>(mode), false))
            return 15;
        if (!ReadbackTexture(device.Get(), context.Get(), outputTex.Get(), width * 4, height, outReadback))
            return 16;
        uint8_t minRgb = 255;
        uint8_t maxRgb = 0;
        for (size_t p = 0; p < static_cast<size_t>(width) * height; p += 17)
        {
            for (int c = 0; c < 3; ++c)
            {
                minRgb = std::min(minRgb, outReadback[p * 4 + c]);
                maxRgb = std::max(maxRgb, outReadback[p * 4 + c]);
            }
        }
        std::cout << "debugMode[" << mode << "] (" << aco::DebugViewModeName(static_cast<aco::DebugViewMode>(mode))
                  << ") rgbRange=[" << static_cast<unsigned int>(minRgb) << ", "
                  << static_cast<unsigned int>(maxRgb) << "]\n";
        if (maxRgb <= minRgb)
        {
            std::cerr << "FAIL debug visualization output has zero dynamic range for mode " << mode << '\n';
            return 17;
        }
    }

    // Cross-resolution test: 640x360 MV/Depth/Color -> 1280x720 output (simulates Resolution Modifier < 100%).
    constexpr UINT lowW = 640;
    constexpr UINT lowH = 360;
    std::vector<uint8_t> lowColor(static_cast<size_t>(lowW) * lowH * 4, 180);
    std::vector<uint8_t> lowMotion(static_cast<size_t>(lowW) * lowH * 4);
    std::vector<float> lowDepth(static_cast<size_t>(lowW) * lowH, 5.0f);
    const auto lowPacked = EncodePackedMotion(-4.0f / lowW, +2.0f / lowH, 255);
    for (UINT i = 0; i < lowW * lowH; ++i)
        std::memcpy(&lowMotion[i * 4], lowPacked.data(), 4);

    ComPtr<ID3D11Texture2D> lowColorTex, lowMotionTex, lowDepthTex;
    if (!CreateTex2D(device.Get(), lowW, lowH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE,
            lowColor.data(), lowW * 4, lowColorTex) ||
        !CreateTex2D(device.Get(), lowW, lowH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE,
            lowMotion.data(), lowW * 4, lowMotionTex) ||
        !CreateTex2D(device.Get(), lowW, lowH, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE,
            lowDepth.data(), lowW * sizeof(float), lowDepthTex))
    {
        return 18;
    }

    aco::CapturedTaaFrame crossFrame = frame;
    crossFrame.color = lowColorTex.Get();
    crossFrame.packedMotion = lowMotionTex.Get();
    crossFrame.linearDepth = lowDepthTex.Get();
    crossFrame.colorWidth = lowW;
    crossFrame.colorHeight = lowH;
    crossFrame.mvWidth = lowW;
    crossFrame.mvHeight = lowH;
    crossFrame.depthWidth = lowW;
    crossFrame.depthHeight = lowH;
    crossFrame.lowWidth = static_cast<float>(lowW);
    crossFrame.lowHeight = static_cast<float>(lowH);
    if (!pass.Process(crossFrame, cfg, aco::DebugViewMode::QuadSplit, false))
    {
        std::cerr << "FAIL cross-resolution QuadSplit\n";
        return 19;
    }

    // Verify transient degenerate/zero clipXYZToViewPos frame preserves last valid Reversed-Z polarity!
    {
        aco::MotionDepthPass revPass;
        aco::CapturedTaaFrame revFrame = frame;
        // Reversed-Z projection matrix in clipXYZToViewPos, Standard-Z in cb6 (live AC Odyssey pattern).
        const float revP22 = -zNear / (zNear - zFar);
        const float revP23 = -1.0f;
        const float revP32 = -(zNear * zFar) / (zNear - zFar);
        const float projRevDx[16] = {
            1.368430f, 0.0f,      0.0f,   0.0f,
            0.0f,      2.432765f, 0.0f,   0.0f,
            0.0f,      0.0f,      revP22, revP23,
            0.0f,      0.0f,      revP32, 0.0f,
        };
        float projCol[16]{};
        aco::TransposeMatrix4x4(projRevDx, projCol);
        aco::InvertMatrix4x4(projCol, revFrame.clipXYZToViewPos);
        revFrame.zFrontBackValueY = 0.0f;
        if (!revPass.Process(revFrame, cfg, aco::DebugViewMode::Off, false) ||
            !revPass.EffectiveDepthInverted())
        {
            std::cerr << "FAIL Reversed-Z setup before degenerate hold\n";
            return 20;
        }
        std::fill(std::begin(revFrame.clipXYZToViewPos), std::end(revFrame.clipXYZToViewPos), 0.0f);
        if (!revPass.Process(revFrame, cfg, aco::DebugViewMode::Off, false) ||
            !revPass.EffectiveDepthInverted())
        {
            std::cerr << "FAIL transient degenerate camera flipped EffectiveDepthInverted\n";
            return 21;
        }
        // Verify transient zero cb6.projection23 with valid cb2 or prior fallback does NOT drop frame!
        revFrame.projection23 = 0.0f;
        if (!revPass.Process(revFrame, cfg, aco::DebugViewMode::Off, false) ||
            !revPass.EffectiveDepthInverted())
        {
            std::cerr << "FAIL zero cb6.projection23 dropped frame despite valid prior polarity\n";
            return 22;
        }
        std::cout << "transient-degenerate-camera hold=OK cb6ZeroFallback=OK effectiveInverted=1\n";
    }

    // Verify RCAS sharpen ([numthreads(16,8,1)] + non-multiple-of-16 width) covers full width
    // including right-half contrast step and rightmost tail pixels, without corrupting pure white.
    {
        constexpr UINT sw = 74; // Non-multiple of 16 to exercise partial right-edge thread group!
        constexpr UINT sh = 64;
        std::vector<uint8_t> rcasIn(static_cast<size_t>(sw) * sh * 4, 255);
        for (UINT y = 0; y < sh; ++y)
        {
            for (UINT x = 0; x < sw; ++x)
            {
                const size_t idx = (static_cast<size_t>(y) * sw + x) * 4;
                if (x < 20)
                {
                    rcasIn[idx + 0] = 80;
                    rcasIn[idx + 1] = 80;
                    rcasIn[idx + 2] = 80;
                }
                else if (x < 40)
                {
                    rcasIn[idx + 0] = 200;
                    rcasIn[idx + 1] = 200;
                    rcasIn[idx + 2] = 200;
                }
                else if (x < 58)
                {
                    rcasIn[idx + 0] = 80;
                    rcasIn[idx + 1] = 80;
                    rcasIn[idx + 2] = 80;
                }
                else if (x < 66)
                {
                    rcasIn[idx + 0] = 200;
                    rcasIn[idx + 1] = 200;
                    rcasIn[idx + 2] = 200;
                }
                else
                {
                    // Pure-white right-edge patch covering x = 66..73 (including last pixel sw - 1).
                    rcasIn[idx + 0] = 255;
                    rcasIn[idx + 1] = 255;
                    rcasIn[idx + 2] = 255;
                }
                rcasIn[idx + 3] = 255;
            }
        }
        std::vector<uint8_t> rcasOutSentinel(static_cast<size_t>(sw) * sh * 4);
        for (size_t i = 0; i < static_cast<size_t>(sw) * sh; ++i)
        {
            rcasOutSentinel[i * 4 + 0] = 11;
            rcasOutSentinel[i * 4 + 1] = 22;
            rcasOutSentinel[i * 4 + 2] = 33;
            rcasOutSentinel[i * 4 + 3] = 255;
        }
        ComPtr<ID3D11Texture2D> rcasInTex, rcasOutTex;
        ComPtr<ID3D11ShaderResourceView> rcasInSrv;
        if (!CreateTex2D(device.Get(), sw, sh, DXGI_FORMAT_R8G8B8A8_UNORM,
                D3D11_BIND_SHADER_RESOURCE, rcasIn.data(), sw * 4, rcasInTex) ||
            !CreateTex2D(device.Get(), sw, sh, DXGI_FORMAT_R8G8B8A8_UNORM,
                D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, rcasOutSentinel.data(), sw * 4, rcasOutTex) ||
            FAILED(device->CreateShaderResourceView(rcasInTex.Get(), nullptr, &rcasInSrv)))
        {
            return 23;
        }
        // Verify ComputeBindingsGuard restores pre-existing caller CS SRV & CB bindings after ApplySharpen.
        ComPtr<ID3D11Buffer> sentinelCb;
        D3D11_BUFFER_DESC scbDesc{};
        scbDesc.ByteWidth = 16;
        scbDesc.Usage = D3D11_USAGE_DEFAULT;
        scbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(device->CreateBuffer(&scbDesc, nullptr, &sentinelCb)) || !sentinelCb)
            return 23;
        ID3D11ShaderResourceView* preSrv = rcasInSrv.Get();
        ID3D11Buffer* preCb = sentinelCb.Get();
        context->CSSetShaderResources(0, 1, &preSrv);
        context->CSSetConstantBuffers(0, 1, &preCb);
        if (!pass.ApplySharpen(
                context.Get(), rcasInSrv.Get(), rcasOutTex.Get(), sw, sh, DXGI_FORMAT_R8G8B8A8_UNORM, 0.8f))
        {
            std::cerr << "FAIL ApplySharpen\n";
            return 23;
        }
        ID3D11ShaderResourceView* postSrv{};
        ID3D11Buffer* postCb{};
        context->CSGetShaderResources(0, 1, &postSrv);
        context->CSGetConstantBuffers(0, 1, &postCb);
        const bool csRestoredOk = (postSrv == preSrv && postCb == preCb);
        if (postSrv) postSrv->Release();
        if (postCb) postCb->Release();
        ID3D11ShaderResourceView* nullSrv = nullptr;
        ID3D11Buffer* nullCb = nullptr;
        context->CSSetShaderResources(0, 1, &nullSrv);
        context->CSSetConstantBuffers(0, 1, &nullCb);
        if (!csRestoredOk)
        {
            std::cerr << "FAIL ApplySharpen did not restore caller CS SRV/CB bindings\n";
            return 23;
        }
        std::vector<uint8_t> rcasRb;
        if (!ReadbackTexture(device.Get(), context.Get(), rcasOutTex.Get(), sw * 4, sh, rcasRb))
            return 23;
        auto pxR = [&](UINT x, UINT y) -> uint8_t {
            return rcasRb[(static_cast<size_t>(y) * sw + x) * 4 + 0];
        };
        const size_t tailIdx = (static_cast<size_t>(sh / 2) * sw + (sw - 1)) * 4;
        const uint8_t leftDark = pxR(19, sh / 2);
        const uint8_t leftBright = pxR(20, sh / 2);
        const uint8_t rightDark = pxR(57, sh / 2);
        const uint8_t rightBright = pxR(58, sh / 2);
        if (rcasRb[tailIdx + 0] != 255 || rcasRb[tailIdx + 1] != 255 || rcasRb[tailIdx + 2] != 255)
        {
            std::cerr << "FAIL RCAS corrupted or missed right-edge white tail rgb=("
                      << static_cast<unsigned>(rcasRb[tailIdx + 0]) << ','
                      << static_cast<unsigned>(rcasRb[tailIdx + 1]) << ','
                      << static_cast<unsigned>(rcasRb[tailIdx + 2]) << ")\n";
            return 23;
        }
        if (leftDark >= 80 || leftBright <= 200 || rightDark >= 80 || rightBright <= 200)
        {
            std::cerr << "FAIL RCAS edge sharpening did not run across full 74px width: left=("
                      << +leftDark << ',' << +leftBright << ") right=("
                      << +rightDark << ',' << +rightBright << ")\n";
            return 23;
        }
        std::cout << "rcas-white-patch-74x64=OK leftEdge=(" << +leftDark << ',' << +leftBright
                  << ") rightEdge=(" << +rightDark << ',' << +rightBright
                  << ") tail=(" << +rcasRb[tailIdx + 0] << ',' << +rcasRb[tailIdx + 1] << ',' << +rcasRb[tailIdx + 2] << ")\n";
    }

    // Verify PostTaaOverlayCompositor (AcquireOutlineRedirectTarget + premultiplied Over post_taa_composite.hlsl):
    // transparent (0,0,0,0) preserves 100% of XeSS-SR 1920x1080 scene; opaque & semi-transparent premultiplied
    // outlines composite cleanly over it.
    {
        constexpr UINT kOutW = 1920;
        constexpr UINT kOutH = 1080;
        constexpr UINT kOvW = 1480;
        constexpr UINT kOvH = 832;

        std::vector<uint8_t> xessBytes(static_cast<size_t>(kOutW) * kOutH * 4);
        for (size_t i = 0; i < static_cast<size_t>(kOutW) * kOutH; ++i)
        {
            xessBytes[i * 4 + 0] = 40;
            xessBytes[i * 4 + 1] = 210;
            xessBytes[i * 4 + 2] = 190;
            xessBytes[i * 4 + 3] = 255;
        }

        ComPtr<ID3D11Texture2D> xessTex;
        ComPtr<ID3D11ShaderResourceView> xessSrv;
        if (!CreateTex2D(device.Get(), kOutW, kOutH, DXGI_FORMAT_R8G8B8A8_UNORM,
                D3D11_BIND_SHADER_RESOURCE, xessBytes.data(), kOutW * 4, xessTex) ||
            FAILED(device->CreateShaderResourceView(xessTex.Get(), nullptr, &xessSrv)))
        {
            std::cerr << "FAIL PostTaaOverlayCompositor texture setup\n";
            return 24;
        }

        aco::PostTaaOverlayCompositor compositor;
        ComPtr<ID3D11Texture2D> ovTex;
        ComPtr<ID3D11RenderTargetView> ovRtv;
        ComPtr<ID3D11ShaderResourceView> ovSrv;
        ComPtr<ID3D11BlendState> premulBlend;
        if (!compositor.AcquireOutlineRedirectTarget(
                device.Get(), kOvW, kOvH, ovTex, ovRtv, ovSrv, premulBlend) ||
            !ovTex || !ovRtv || !ovSrv || !premulBlend)
        {
            std::cerr << "FAIL AcquireOutlineRedirectTarget\n";
            return 24;
        }

        // Verify premultiplied Over BlendState (SrcBlendAlpha=ONE, DestBlendAlpha=INV_SRC_ALPHA).
        D3D11_BLEND_DESC bd{};
        premulBlend->GetDesc(&bd);
        if (!bd.RenderTarget[0].BlendEnable ||
            bd.RenderTarget[0].SrcBlend != D3D11_BLEND_SRC_ALPHA ||
            bd.RenderTarget[0].DestBlend != D3D11_BLEND_INV_SRC_ALPHA ||
            bd.RenderTarget[0].SrcBlendAlpha != D3D11_BLEND_ONE ||
            bd.RenderTarget[0].DestBlendAlpha != D3D11_BLEND_INV_SRC_ALPHA)
        {
            std::cerr << "FAIL PostTaaOverlayCompositor premulBlendState mismatch\n";
            return 24;
        }

        constexpr float kClearZero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        context->ClearRenderTargetView(ovRtv.Get(), kClearZero);

        // Paint an opaque white outline patch [600..660, 350..420] and a semi-transparent premultiplied
        // red outline patch [900..960, 350..420] (premul rgb=(128, 20, 10), a=128) onto the 1480x832 target.
        D3D11_BOX whiteBox{600, 350, 0, 660, 420, 1};
        std::vector<uint8_t> whitePatch(60u * 70u * 4u, 255);
        context->UpdateSubresource(ovTex.Get(), 0, &whiteBox, whitePatch.data(), 60u * 4u, 0);

        D3D11_BOX redBox{900, 350, 0, 960, 420, 1};
        std::vector<uint8_t> redPatch(60u * 70u * 4u);
        for (size_t i = 0; i < 60u * 70u; ++i)
        {
            redPatch[i * 4 + 0] = 128;
            redPatch[i * 4 + 1] = 20;
            redPatch[i * 4 + 2] = 10;
            redPatch[i * 4 + 3] = 128;
        }
        context->UpdateSubresource(ovTex.Get(), 0, &redBox, redPatch.data(), 60u * 4u, 0);

        // Execute post_taa_composite.hlsl synchronously on immediateContext (matching ExecuteCapturedFrame).
        ComPtr<ID3D11ShaderResourceView> compSrv;
        ComPtr<ID3D11Texture2D> compTex;
        if (!compositor.Composite(context.Get(), xessSrv.Get(), ovSrv.Get(), kOutW, kOutH, compSrv, compTex) ||
            !compSrv || !compTex)
        {
            std::cerr << "FAIL PostTaaOverlayCompositor::Composite\n";
            return 25;
        }

        std::vector<uint8_t> compRb;
        if (!ReadbackTexture(device.Get(), context.Get(), compTex.Get(), kOutW * 4, kOutH, compRb))
            return 26;

        auto px = [&](UINT x, UINT y) -> std::array<uint8_t, 3> {
            const size_t off = (static_cast<size_t>(y) * kOutW + x) * 4;
            return {compRb[off + 0], compRb[off + 1], compRb[off + 2]};
        };
        const auto bgRgb = px(100, 100);
        const auto whiteRgb = px(817, 500); // center of [600..660, 350..420] scaled to 1920x1080
        const auto redRgb = px(1206, 500);  // center of [900..960, 350..420] scaled to 1920x1080

        // Expected semi-transparent premul Over: scene * (1 - 128/255) + (128, 20, 10) = (148, 125, 105)
        const auto nearVal = [](uint8_t got, int expected) {
            return std::abs(static_cast<int>(got) - expected) <= 2;
        };

        std::cout << "post-taa-composite bg=(" << static_cast<unsigned>(bgRgb[0]) << ','
                  << static_cast<unsigned>(bgRgb[1]) << ',' << static_cast<unsigned>(bgRgb[2]) << ")"
                  << " whiteOutline=(" << static_cast<unsigned>(whiteRgb[0]) << ','
                  << static_cast<unsigned>(whiteRgb[1]) << ',' << static_cast<unsigned>(whiteRgb[2]) << ")"
                  << " semiRedOutline=(" << static_cast<unsigned>(redRgb[0]) << ','
                  << static_cast<unsigned>(redRgb[1]) << ',' << static_cast<unsigned>(redRgb[2]) << ")\n";

        if (bgRgb[0] != 40 || bgRgb[1] != 210 || bgRgb[2] != 190 ||
            whiteRgb[0] != 255 || whiteRgb[1] != 255 || whiteRgb[2] != 255 ||
            !nearVal(redRgb[0], 148) || !nearVal(redRgb[1], 125) || !nearVal(redRgb[2], 105))
        {
            std::cerr << "FAIL PostTaaOverlayCompositor output pixel mismatch\n";
            return 27;
        }
        compositor.Reset();
    }

    std::cout << "motion-depth-smoke PASSED\n";
    aco::ShutdownLogger();
    return 0;
}
