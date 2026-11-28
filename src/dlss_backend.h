#pragma once

#include "sr_common.h"
#include <wrl/client.h>

struct NVSDK_NGX_Handle;
struct NVSDK_NGX_Parameter;

namespace SignalisDLAA {

// Dynamic NVIDIA NGX DLSS/DLAA backend on DX11 (no static lib required; works seamlessly when _nvngx.dll is present).
class DLSSBackend final : public ISRBackend {
public:
    DLSSBackend() = default;
    ~DLSSBackend() override { Deinit(); }

    const char* Name() const override { return "DLSS (DLAA)"; }
    std::string ProviderVersion() const override { return m_versionStr; }
    bool IsSupported() const override { return m_supported; }

    bool Init(ID3D11Device* device, IDXGIAdapter* adapter, const wchar_t* moduleDir) override;
    void Deinit() override;
    bool UpdateSettings(ID3D11DeviceContext* ctx, const SRSettings& settings) override;
    int GetJitterPhaseCount() const override { return 8; }
    bool Draw(ID3D11DeviceContext* ctx, const SRDrawData& draw) override;

private:
    bool m_supported = false;
    std::string m_versionStr;
    HMODULE m_hNgx = nullptr;
    Microsoft::WRL::ComPtr<ID3D11Device> m_device;
    NVSDK_NGX_Parameter* m_params = nullptr;
    NVSDK_NGX_Handle* m_feature = nullptr;
    SRSettings m_settings = {};

    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_colorInCopy;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_colorOutCopy;
    UINT m_copyW = 0, m_copyH = 0;
    DXGI_FORMAT m_copyFmt = DXGI_FORMAT_UNKNOWN;

    // DX11 MotionVectorFillCS resources so NVIDIA DLSS gets the same 100% hardware-depth camera MVs + Unity object MVs
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_csMvFill;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_cbMvFill;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_filledMv;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_filledMvUav;
    UINT m_mvW = 0, m_mvH = 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_cachedDepthSrc;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_cachedDepthSrv;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_cachedUnityMvSrc;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_cachedUnityMvSrv;
};

} // namespace SignalisDLAA
