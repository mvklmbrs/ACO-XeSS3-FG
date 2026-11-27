#pragma once

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdint>

namespace aco
{
// Lightweight D3D11 compute pass that brings pre-gamma HUD-less color and premultiplied UI (t85)
// into the exact post-gamma BackBuffer color space of AC Odyssey UICompositing index=7:
//   o0.rgb = pow(abs(r0.rgb), cb6[0].x)
// Zero-cost bypass when |gamma - 1.0| <= 0.005 (returns srcTex directly with zero GPU work).
class GammaMatchPass
{
public:
    static constexpr float kBypassEpsilon = 0.005f;

    static bool NeedsGammaMatch(float gamma)
    {
        return std::isfinite(gamma) &&
               gamma > 0.05f &&
               gamma < 10.0f &&
               std::abs(gamma - 1.0f) > kBypassEpsilon;
    }

    GammaMatchPass() = default;
    ~GammaMatchPass() = default;
    GammaMatchPass(const GammaMatchPass&) = delete;
    GammaMatchPass& operator=(const GammaMatchPass&) = delete;

    // Applies gamma matching on ctx (expected to be the D3D11 immediate context right before Present).
    // Returns the gamma-matched texture when dispatched, or srcTex on zero-cost bypass / fallback.
    // For isUiPremul == true, the output texture includes D3D11_BIND_RENDER_TARGET so OSD can render onto it.
    ID3D11Texture2D* Apply(
        ID3D11DeviceContext* ctx,
        ID3D11Texture2D* srcTex,
        float gamma,
        bool isUiPremul,
        DXGI_FORMAT preferredOutputFormat = DXGI_FORMAT_UNKNOWN,
        bool* outDispatched = nullptr);

    // Applies gamma matching for HUD-less color and/or premultiplied UI inside a SINGLE CS state
    // save/restore. When both inputs are present with matching dimensions, dispatches a single
    // fused compute pass (1 Dispatch instead of 2).
    // When externalHudlessUav/Tex or externalUiUav/Tex are provided, writes directly into those
    // UAVs without allocating internal output buffers (zero extra CopyResource).
    // Returns true if at least one pass was dispatched.
    bool ApplyPair(
        ID3D11Device* device,
        ID3D11DeviceContext* ctx,
        ID3D11Texture2D* hudlessSrcTex,
        ID3D11Texture2D* uiSrcTex,
        float gamma,
        DXGI_FORMAT preferredOutputFormat,
        ID3D11Texture2D*& outHudlessTex,
        ID3D11Texture2D*& outUiTex,
        ID3D11UnorderedAccessView* externalHudlessUav = nullptr,
        ID3D11Texture2D* externalHudlessTex = nullptr,
        ID3D11UnorderedAccessView* externalUiUav = nullptr,
        ID3D11Texture2D* externalUiTex = nullptr);

    void ReleaseSizeDependentResources();
    void Reset();

private:
    struct Slot
    {
        static constexpr size_t kSrvCacheSize = 2;

        struct CachedSrc
        {
            Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
            uint32_t width{};
            uint32_t height{};
            DXGI_FORMAT srcFormat{DXGI_FORMAT_UNKNOWN};
            DXGI_FORMAT srvFormat{DXGI_FORMAT_UNKNOWN};

            void Reset()
            {
                srv.Reset();
                tex.Reset();
                width = 0;
                height = 0;
                srcFormat = DXGI_FORMAT_UNKNOWN;
                srvFormat = DXGI_FORMAT_UNKNOWN;
            }
        };

        CachedSrc srcCache[kSrvCacheSize]{};
        size_t activeSrcIdx{0};
        size_t nextEvictIdx{0};

        ID3D11ShaderResourceView* ActiveSrv() const { return srcCache[activeSrcIdx].srv.Get(); }

        Microsoft::WRL::ComPtr<ID3D11Texture2D> outTex;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> outUav;
        uint32_t outTexWidth{};
        uint32_t outTexHeight{};
        uint32_t width{};
        uint32_t height{};
        DXGI_FORMAT outFormat{DXGI_FORMAT_UNKNOWN};
        bool hasRtvBind{false};

        Microsoft::WRL::ComPtr<ID3D11Buffer> cb;
        float lastGamma{-1.0f};
        uint32_t lastMode{UINT32_MAX};
        uint32_t lastCbWidth{};
        uint32_t lastCbHeight{};

        void ReleaseTextures()
        {
            for (CachedSrc& entry : srcCache)
                entry.Reset();
            activeSrcIdx = 0;
            nextEvictIdx = 0;
            outUav.Reset();
            outTex.Reset();
            outTexWidth = 0;
            outTexHeight = 0;
            width = 0;
            height = 0;
            outFormat = DXGI_FORMAT_UNKNOWN;
            hasRtvBind = false;
            lastGamma = -1.0f;
            lastMode = UINT32_MAX;
            lastCbWidth = 0;
            lastCbHeight = 0;
        }

        void ResetAll()
        {
            ReleaseTextures();
            cb.Reset();
        }
    };

    bool EnsureShaders(ID3D11Device* device);
    bool PrepareSlot(
        ID3D11Device* device,
        Slot& slot,
        ID3D11Texture2D* srcTex,
        DXGI_FORMAT preferredOutputFormat,
        bool needRtvBind,
        bool hasExternalTarget);
    void UpdateSlotCb(
        ID3D11DeviceContext* ctx,
        Slot& slot,
        float gamma,
        uint32_t mode);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> cs_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> pairCs_;
    Slot hudlessSlot_{};
    Slot uiSlot_{};
};
} // namespace aco
