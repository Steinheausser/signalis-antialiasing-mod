#pragma once

#include "sr_common.h"
#include "d3d12_interop.h"

#include "ffx_api/ffx_api.h"
#include "ffx_api/ffx_upscale.h"

#include <string>

namespace SignalisDLAA {

// Supports both FSR 4 (4.x) and FSR 3.1 (3.x) via AMD FidelityFX API 2.0 DX12 over DX11->DX12 interop.
class FSRBackend final : public ISRBackend {
public:
    explicit FSRBackend(bool requireFSR4);
    ~FSRBackend() override { Deinit(); }

    const char* Name() const override { return m_requireFSR4 ? "FSR 4" : "FSR 3.1"; }
    std::string ProviderVersion() const override { return m_providerVersion; }
    bool IsSupported() const override { return m_supported; }

    bool Init(ID3D11Device* device, IDXGIAdapter* adapter, const wchar_t* moduleDir) override;
    void Deinit() override;
    bool UpdateSettings(ID3D11DeviceContext* ctx, const SRSettings& settings) override;
    int GetJitterPhaseCount() const override { return m_phaseCount; }
    bool Draw(ID3D11DeviceContext* ctx, const SRDrawData& draw) override;
    ID3D11Texture2D* DebugGetFilledMV() const override { return m_texMV.d11.Get(); }

private:
    void DestroyContext();

    bool m_requireFSR4 = true;
    bool m_supported = false;
    uint64_t m_selectedVersionId = 0;
    std::string m_providerVersion;
    int m_phaseCount = 8;

    HMODULE m_hUpscaler = nullptr;
    HMODULE m_hLoader = nullptr;
    PfnFfxCreateContext m_pCreate = nullptr;
    PfnFfxDestroyContext m_pDestroy = nullptr;
    PfnFfxQuery m_pQuery = nullptr;
    PfnFfxDispatch m_pDispatch = nullptr;
    ffxContext m_ctx = nullptr;

    SRSettings m_settings = {};
    D3D12Interop m_interop;
    D3D12Interop::SharedTexture m_texColor;
    D3D12Interop::SharedTexture m_texDepth;
    D3D12Interop::SharedTexture m_texMV;
    D3D12Interop::SharedTexture m_texOutput;
    uint32_t m_errCount = 0;
};

} // namespace SignalisDLAA
