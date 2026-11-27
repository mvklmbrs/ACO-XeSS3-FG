// Compile-time verification of COM vtable slot offsets hooked by ACO-XeSS3-FG.
#define D3D11_NO_HELPERS
#define CINTERFACE
#include <cstddef>
#include <cstdio>
#include <d3d11_1.h>
#include <dxgi1_2.h>

namespace
{
consteval std::size_t VtblSlotFromOffset(std::size_t byteOffset)
{
    return byteOffset / sizeof(void*);
}

#define ACO_VERIFY_VTBL_SLOT(VtblType, MethodName, ExpectedIdx)                             \
    static_assert(                                                                          \
        VtblSlotFromOffset(offsetof(VtblType, MethodName)) == (ExpectedIdx),                \
        "Unexpected COM vtable slot for " #VtblType "::" #MethodName)

// ID3D11Device / ID3D11Device1
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceVtbl, CreateBuffer, 3);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceVtbl, CreatePixelShader, 15);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceVtbl, CreateComputeShader, 18);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceVtbl, CreateSamplerState, 23);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceVtbl, CreateDeferredContext, 27);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceVtbl, GetImmediateContext, 40);
ACO_VERIFY_VTBL_SLOT(ID3D11Device1Vtbl, GetImmediateContext1, 43);
ACO_VERIFY_VTBL_SLOT(ID3D11Device1Vtbl, CreateDeferredContext1, 44);

// ID3D11DeviceContext
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceContextVtbl, PSSetShader, 9);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceContextVtbl, DrawIndexed, 12);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceContextVtbl, Draw, 13);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceContextVtbl, Map, 14);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceContextVtbl, Unmap, 15);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceContextVtbl, DrawIndexedInstanced, 20);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceContextVtbl, DrawInstanced, 21);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceContextVtbl, DrawAuto, 38);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceContextVtbl, DrawIndexedInstancedIndirect, 39);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceContextVtbl, DrawInstancedIndirect, 40);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceContextVtbl, Dispatch, 41);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceContextVtbl, DispatchIndirect, 42);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceContextVtbl, CopySubresourceRegion, 46);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceContextVtbl, CopyResource, 47);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceContextVtbl, UpdateSubresource, 48);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceContextVtbl, ResolveSubresource, 57);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceContextVtbl, ExecuteCommandList, 58);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceContextVtbl, ClearState, 110);
ACO_VERIFY_VTBL_SLOT(ID3D11DeviceContextVtbl, FinishCommandList, 114);

// DXGI interfaces
ACO_VERIFY_VTBL_SLOT(IDXGISwapChainVtbl, Present, 8);
ACO_VERIFY_VTBL_SLOT(IDXGISwapChainVtbl, SetFullscreenState, 10);
ACO_VERIFY_VTBL_SLOT(IDXGISwapChainVtbl, ResizeBuffers, 13);
ACO_VERIFY_VTBL_SLOT(IDXGIFactoryVtbl, CreateSwapChain, 10);
ACO_VERIFY_VTBL_SLOT(IDXGIFactory2Vtbl, CreateSwapChainForHwnd, 15);

#undef ACO_VERIFY_VTBL_SLOT
} // namespace

int main()
{
    std::puts("vtable-indices-test: all 31 COM vtable slot assertions passed");
    return 0;
}
