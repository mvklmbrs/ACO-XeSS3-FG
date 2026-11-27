#pragma once

#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <string>

#include "frame_types.h"

namespace aco
{
struct OsdSnapshot
{
    bool xessEnabled{};
    bool xessActive{};
    bool xessFailed{};
    const char* qualityName{"NativeAA"};
    const char* backendTag{"DX12"};
    bool proxyActive{};
    bool xellAvailable{};
    bool xellEnabled{};
    float xellLatencyMs{};
    bool fgAvailable{};
    bool fgEnabled{};
    bool fgMenuPaused{};
    bool fgActive{};
    uint32_t fgMultiplier{1};
    uint32_t fgTargetOutputFps{0};
    DebugViewMode debugMode{DebugViewMode::Off};
    float fps{};
    float frameMs{};
    float outFps{};
    float outFrameMs{};
    uint32_t inputWidth{};
    uint32_t inputHeight{};
    uint32_t outputWidth{};
    uint32_t outputHeight{};
};

class OsdOverlay
{
public:
    OsdOverlay() = default;
    ~OsdOverlay() = default;
    OsdOverlay(const OsdOverlay&) = delete;
    OsdOverlay& operator=(const OsdOverlay&) = delete;

    // Renders the OSD directly into the SwapChain BackBuffer (called inside Present).
    bool RenderToSwapChain(
        ID3D11DeviceContext* immediateContext,
        IDXGISwapChain* swapChain,
        const OsdSnapshot& state,
        uint32_t scale);

    // Renders the OSD directly into any RTV-bindable 2D texture (used by GPU smoke tests).
    bool RenderToTexture(
        ID3D11DeviceContext* immediateContext,
        ID3D11Texture2D* targetTex,
        const OsdSnapshot& state,
        uint32_t scale);

    // Renders the OSD into 1 or 2 RTV-bindable 2D textures inside a SINGLE SwapDeviceContextState
    // with one constant-buffer format + dirty-check before UpdateSubresource.
    bool RenderToTextures(
        ID3D11DeviceContext* immediateContext,
        ID3D11Texture2D* primaryTex,
        ID3D11Texture2D* secondaryTex,
        const OsdSnapshot& state,
        uint32_t scale);

    // Must be called BEFORE IDXGISwapChain::ResizeBuffers to release cached BackBuffer RTVs.
    void OnBeforeResizeBuffers();

    void Reset();

private:
    struct CachedRtv
    {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
        uint32_t width{};
        uint32_t height{};

        void Reset()
        {
            rtv.Reset();
            texture.Reset();
            width = 0;
            height = 0;
        }
    };

    bool EnsureInitialized(ID3D11Device* device, ID3D11DeviceContext* context);
    ID3D11RenderTargetView* GetOrCreateRtv(
        CachedRtv& slot, ID3D11Texture2D* texture, uint32_t& outW, uint32_t& outH);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context1_;
    ID3D11DeviceContext* cachedContextRaw_{};
    Microsoft::WRL::ComPtr<ID3DDeviceContextState> isolatedState_;

    Microsoft::WRL::ComPtr<ID3D11VertexShader> vs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> ps_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constantBuffer_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> blendState_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizerState_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depthStencilState_;

    CachedRtv primarySlot_{};
    CachedRtv secondarySlot_{};
    std::array<uint8_t, 288> lastCbBytes_{};
    bool hasLastCb_{false};
};
} // namespace aco
