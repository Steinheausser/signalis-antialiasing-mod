#pragma once

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>

namespace SignalisDLAA {

class D3D12Interop {
public:
    static constexpr size_t kAllocatorCount = 4;

    struct SharedTexture {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> d11;
        Microsoft::WRL::ComPtr<ID3D12Resource> d12;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav11;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv11;
        UINT width = 0;
        UINT height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    };

    bool Init(ID3D11Device* device11, IDXGIAdapter* adapter);
    void Deinit();
    bool WaitForIdle();

    bool EnsureSharedTexture(SharedTexture& tex, UINT w, UINT h, DXGI_FORMAT fmt, bool uav);

    // Copies DX11 depth texture (R32G8X24_TYPELESS / R24G8_TYPELESS / R32_TYPELESS) into R32_FLOAT shared texture.
    bool CopyDepthToShared(ID3D11DeviceContext* ctx11, ID3D11Texture2D* depthSrc, SharedTexture& dstDepth,
                           bool ortho = false, float nearPlane = 0.0f, float farPlane = 1.0f);

    // Luma-style camera motion vector fill from hardware depth + reprojMat, preserving non-zero Unity per-object MVs.
    // Writes exact pixel-space MVs (prevPx - currPx) into dstMV (R16G16_FLOAT).
    bool FillMotionVectors(ID3D11DeviceContext* ctx11, ID3D11Texture2D* depthSrc, ID3D11Texture2D* unityMvSrc,
                           SharedTexture& dstMV, const float reprojMatRowMajor[16], float objMvSignX, float objMvSignY);

    // Copies color into shared texture, optionally linearizing sRGB UNORM -> FP16.
    bool CopyColorToShared(ID3D11DeviceContext* ctx11, ID3D11Texture2D* colorSrc, SharedTexture& dstColor, bool linearizeSrgb);

    // Copies output shared texture back into DX11 color texture, optionally encoding Linear FP16 -> sRGB UNORM.
    bool CopyOutputFromShared(ID3D11DeviceContext* ctx11, SharedTexture& srcOutput, ID3D11Texture2D* colorDst, bool encodeSrgb);

    ID3D12GraphicsCommandList* BeginCommandList(ID3D11DeviceContext* ctx11);
    bool ExecuteCommandList(ID3D11DeviceContext* ctx11);

    ID3D12Device* Device12() const { return m_device12.Get(); }
    const DXGI_ADAPTER_DESC& AdapterDesc() const { return m_adapterDesc; }
    bool IsPoisoned() const { return m_poisoned; }

private:
    bool CompileShaders();
    bool WaitForFence(UINT64 value);

    Microsoft::WRL::ComPtr<ID3D11Device> m_device11;
    Microsoft::WRL::ComPtr<IDXGIAdapter> m_adapter;
    DXGI_ADAPTER_DESC m_adapterDesc = {};

    Microsoft::WRL::ComPtr<ID3D12Device> m_device12;
    Microsoft::WRL::ComPtr<ID3D12Device> m_device12Wrapped; // Kept alive if ReShade wrapped DX12 device
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> m_queue;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> m_allocators[kAllocatorCount];
    UINT64 m_allocatorFences[kAllocatorCount] = {};
    size_t m_allocatorIdx = 0;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> m_cmdList;

    Microsoft::WRL::ComPtr<ID3D12Fence> m_fence12;
    Microsoft::WRL::ComPtr<ID3D11Fence> m_fence11;
    UINT64 m_fenceVal = 0;
    HANDLE m_fenceEvent = nullptr;

    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_csCopyDepth;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_csSrgbToLinear;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_csLinearToSrgb;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_csMotionVectorFill;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_cbMvFill;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_cachedUnityMvSrc;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_cachedUnityMvSrv;

    // Staging intermediate textures for CopyColor/CopyOutput when colorSrc/colorDst lack SRV/UAV flags
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_tmpColorIn;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_tmpColorInSrv;
    UINT m_tmpInW = 0, m_tmpInH = 0;
    DXGI_FORMAT m_tmpInFmt = DXGI_FORMAT_UNKNOWN;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_tmpColorOut;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_tmpColorOutUav;
    UINT m_tmpOutW = 0, m_tmpOutH = 0;
    DXGI_FORMAT m_tmpOutFmt = DXGI_FORMAT_UNKNOWN;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_cachedDepthSrc;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_cachedDepthSrv;

    bool m_poisoned = false;
    uint32_t m_errCount = 0;
};

} // namespace SignalisDLAA
