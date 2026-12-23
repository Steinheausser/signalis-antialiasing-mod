#include "fsr4_backend.h"
#include "ffx_api/dx12/ffx_api_dx12.h"

#include <algorithm>
#include <vector>

namespace SignalisDLAA {

namespace {

static void FfxMessageCB(uint32_t type, const wchar_t* msg) {
    char buf[512] = {};
    size_t conv = 0;
    if (msg) wcstombs_s(&conv, buf, sizeof(buf), msg, sizeof(buf) - 1);
    if (type == FFX_API_MESSAGE_TYPE_ERROR)
        LogError("FidelityFX: %s", buf);
    else
        LogWarn("FidelityFX: %s", buf);
}

static bool IsUnormColor(DXGI_FORMAT f) {
    // FP16 scene targets are our own promoted 8-bit ones: still gamma-encoded, only unclipped
    return f == DXGI_FORMAT_R16G16B16A16_TYPELESS || f == DXGI_FORMAT_R16G16B16A16_FLOAT ||
           f == DXGI_FORMAT_R8G8B8A8_UNORM ||
           f == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
           f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
           f == DXGI_FORMAT_B8G8R8A8_UNORM ||
           f == DXGI_FORMAT_B8G8R8A8_TYPELESS;
}

} // namespace

FSRBackend::FSRBackend(bool requireFSR4) : m_requireFSR4(requireFSR4) {}

bool FSRBackend::Init(ID3D11Device* device, IDXGIAdapter* adapter, const wchar_t* moduleDir) {
    Deinit();

    std::wstring dir = moduleDir ? moduleDir : L"";
    if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') dir += L'\\';

    std::wstring upscalerPath = dir + L"amd_fidelityfx_upscaler_dx12.dll";
    std::wstring loaderPath = dir + L"amd_fidelityfx_loader_dx12.dll";

    m_hUpscaler = LoadLibraryExW(upscalerPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m_hUpscaler) m_hUpscaler = LoadLibraryW(L"amd_fidelityfx_upscaler_dx12.dll");
    m_hLoader = LoadLibraryExW(loaderPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m_hLoader) m_hLoader = LoadLibraryW(L"amd_fidelityfx_loader_dx12.dll");

    if (!m_hLoader || !m_hUpscaler) {
        LogWarn("%s: FidelityFX DX12 DLLs not found next to addon", Name());
        Deinit();
        return false;
    }

    m_pCreate = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(m_hLoader, "ffxCreateContext"));
    m_pDestroy = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(m_hLoader, "ffxDestroyContext"));
    m_pQuery = reinterpret_cast<PfnFfxQuery>(GetProcAddress(m_hLoader, "ffxQuery"));
    m_pDispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(m_hLoader, "ffxDispatch"));

    if (!m_pCreate || !m_pDestroy || !m_pQuery || !m_pDispatch) {
        LogError("%s: FidelityFX loader missing exports", Name());
        Deinit();
        return false;
    }

    if (!m_interop.Init(device, adapter)) {
        Deinit();
        return false;
    }

    uint64_t count = 0;
    ffxQueryDescGetVersions qv = {};
    qv.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    qv.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    qv.device = m_interop.Device12();
    qv.outputCount = &count;
    if (m_pQuery(nullptr, &qv.header) != FFX_API_RETURN_OK || count == 0) {
        LogWarn("%s: no FidelityFX upscaler providers reported", Name());
        Deinit();
        return false;
    }

    std::vector<uint64_t> ids(count);
    std::vector<const char*> names(count);
    qv.versionIds = ids.data();
    qv.versionNames = names.data();
    if (m_pQuery(nullptr, &qv.header) != FFX_API_RETURN_OK) {
        Deinit();
        return false;
    }

    char wantMajor = m_requireFSR4 ? '4' : '3';
    for (uint64_t i = 0; i < count; ++i) {
        if (names[i] && names[i][0] == wantMajor && names[i][1] == '.') {
            m_selectedVersionId = ids[i];
            m_providerVersion = names[i];
            break;
        }
    }

    if (m_selectedVersionId == 0) {
        LogInfo("%s: no %c.x provider available on this GPU", Name(), wantMajor);
        Deinit();
        return false;
    }

    m_supported = true;
    LogInfo("%s initialized: provider %s (id=0x%llx)", Name(), m_providerVersion.c_str(), (unsigned long long)m_selectedVersionId);
    return true;
}

void FSRBackend::DestroyContext() {
    if (m_ctx && m_pDestroy) {
        m_pDestroy(&m_ctx, nullptr);
        m_ctx = nullptr;
    }
}

void FSRBackend::Deinit() {
    m_interop.WaitForIdle();
    DestroyContext();
    m_texColor = {};
    m_texDepth = {};
    m_texMV = {};
    m_texOutput = {};
    m_interop.Deinit();
    if (m_hLoader) { FreeLibrary(m_hLoader); m_hLoader = nullptr; }
    if (m_hUpscaler) { FreeLibrary(m_hUpscaler); m_hUpscaler = nullptr; }
    m_pCreate = nullptr; m_pDestroy = nullptr; m_pQuery = nullptr; m_pDispatch = nullptr;
    m_supported = false;
    m_selectedVersionId = 0;
    m_providerVersion.clear();
}

bool FSRBackend::UpdateSettings(ID3D11DeviceContext*, const SRSettings& settings) {
    if (!m_supported || settings.renderWidth == 0 || settings.renderHeight == 0)
        return false;
    if (m_ctx && m_settings == settings)
        return true;

    if (!m_interop.WaitForIdle()) return false;
    DestroyContext();

    ffxCreateContextDescUpscale cd = {};
    cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    cd.maxRenderSize = { settings.renderWidth, settings.renderHeight };
    cd.maxUpscaleSize = { settings.outputWidth, settings.outputHeight };
    if (settings.hdr) cd.flags |= FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
    if (settings.autoExposure) cd.flags |= FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
    if (settings.invertedDepth) cd.flags |= FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_DEPTH_INFINITE;
    if (settings.mvsJittered) cd.flags |= FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;
    cd.fpMessage = FfxMessageCB;

    ffxCreateBackendDX12Desc bd = {};
    bd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    bd.device = m_interop.Device12();
    cd.header.pNext = &bd.header;

    ffxOverrideVersion ov = {};
    ov.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    ov.versionId = m_selectedVersionId;
    bd.header.pNext = &ov.header;

    ffxReturnCode_t rc = m_pCreate(&m_ctx, &cd.header, nullptr);
    if (rc != FFX_API_RETURN_OK) {
        LogError("%s: ffxCreateContext(%ux%u -> %ux%u) failed rc=%u", Name(),
            settings.renderWidth, settings.renderHeight, settings.outputWidth, settings.outputHeight, rc);
        m_ctx = nullptr;
        return false;
    }

    ffxQueryGetProviderVersion pv = {};
    pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    if (m_pQuery(&m_ctx, &pv.header) == FFX_API_RETURN_OK && pv.versionName) {
        m_providerVersion = pv.versionName;
    }

    int32_t phases = 8;
    ffxQueryDescUpscaleGetJitterPhaseCount jp = {};
    jp.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
    jp.renderWidth = settings.renderWidth;
    jp.displayWidth = settings.outputWidth;
    jp.pOutPhaseCount = &phases;
    if (m_pQuery(&m_ctx, &jp.header) == FFX_API_RETURN_OK && phases > 0) {
        m_phaseCount = phases;
    }

    m_settings = settings;
    LogInfo("%s context created: %ux%u -> %ux%u HDR=%d provider='%s' jitterPhases=%d",
        Name(), settings.renderWidth, settings.renderHeight, settings.outputWidth, settings.outputHeight,
        (int)settings.hdr, m_providerVersion.c_str(), m_phaseCount);
    return true;
}

bool FSRBackend::Draw(ID3D11DeviceContext* ctx, const SRDrawData& draw) {
    if (!m_supported || !m_ctx || m_interop.IsPoisoned()) return false;
    if (!draw.colorIn || !draw.colorOut || !draw.depth || !draw.motionVectors) return false;

    D3D11_TEXTURE2D_DESC cd = {}, md = {};
    draw.colorIn->GetDesc(&cd);
    draw.motionVectors->GetDesc(&md);

    bool needLinearize = m_settings.hdr && IsUnormColor(cd.Format);
    DXGI_FORMAT outFmt = needLinearize ? DXGI_FORMAT_R16G16B16A16_FLOAT :
        (cd.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS ? DXGI_FORMAT_R8G8B8A8_UNORM :
         cd.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS ? DXGI_FORMAT_R16G16B16A16_FLOAT : cd.Format);

    if (!m_interop.CopyColorToShared(ctx, draw.colorIn, m_texColor, needLinearize)) return false;
    if (!m_interop.CopyDepthToShared(ctx, draw.depth, m_texDepth, draw.ortho, draw.nearPlane, draw.farPlane)) return false;

    float effMvScaleX = draw.mvScaleX;
    float effMvScaleY = draw.mvScaleY;
    if (draw.hasReprojMat) {
        // Reconstruct exact camera MVs from hardware depth + reprojMat, preserving Unity dynamic object MVs!
        // Output is already in pixel space (prevPx - currPx), so motionVectorScale = (1, 1).
        if (!m_interop.FillMotionVectors(ctx, draw.depth, draw.motionVectors, m_texMV, draw.reprojMat, -1.0f, -1.0f))
            return false;
        effMvScaleX = (draw.mvScaleX >= 0.0f) ? 1.0f : -1.0f;
        effMvScaleY = (draw.mvScaleY >= 0.0f) ? 1.0f : -1.0f;
    } else {
        DXGI_FORMAT mvFmt = (md.Format == DXGI_FORMAT_R16G16_TYPELESS) ? DXGI_FORMAT_R16G16_FLOAT : md.Format;
        if (!m_interop.EnsureSharedTexture(m_texMV, md.Width, md.Height, mvFmt, false)) return false;
        ctx->CopyResource(m_texMV.d11.Get(), draw.motionVectors);
    }

    if (!m_interop.EnsureSharedTexture(m_texOutput, m_settings.outputWidth, m_settings.outputHeight, outFmt, true))
        return false;

    ID3D12GraphicsCommandList* cmd12 = m_interop.BeginCommandList(ctx);
    if (!cmd12) return false;

    ID3D12Resource* resArr[4] = { m_texColor.d12.Get(), m_texDepth.d12.Get(), m_texMV.d12.Get(), m_texOutput.d12.Get() };
    D3D12_RESOURCE_BARRIER b[4] = {};
    for (int i = 0; i < 4; ++i) {
        b[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[i].Transition.pResource = resArr[i];
        b[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b[i].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        b[i].Transition.StateAfter = (i == 3) ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }
    cmd12->ResourceBarrier(4, b);

    ffxDispatchDescUpscale dd = {};
    dd.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    dd.commandList = cmd12;
    dd.color = ffxApiGetResourceDX12(m_texColor.d12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    dd.depth = ffxApiGetResourceDX12(m_texDepth.d12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    dd.motionVectors = ffxApiGetResourceDX12(m_texMV.d12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    dd.output = ffxApiGetResourceDX12(m_texOutput.d12.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    dd.jitterOffset = { draw.jitterX, draw.jitterY };
    dd.motionVectorScale = { effMvScaleX, effMvScaleY };
    dd.renderSize = { m_settings.renderWidth, m_settings.renderHeight };
    dd.upscaleSize = { m_settings.outputWidth, m_settings.outputHeight };
    dd.enableSharpening = (draw.sharpness >= 0.0f);
    dd.sharpness = dd.enableSharpening ? std::clamp(draw.sharpness, 0.0f, 1.0f) : 0.0f;
    dd.frameTimeDelta = std::clamp(draw.frameTimeMs, 1.0f, 1000.0f);
    dd.preExposure = 1.0f;
    dd.reset = draw.reset;
    dd.cameraNear = m_settings.invertedDepth ? draw.farPlane : draw.nearPlane;
    dd.cameraFar = m_settings.invertedDepth ? draw.nearPlane : draw.farPlane;
    dd.cameraFovAngleVertical = draw.fovVertRad;
    dd.viewSpaceToMetersFactor = 1.0f;

    ffxReturnCode_t rc = m_pDispatch(&m_ctx, &dd.header);
    if (rc != FFX_API_RETURN_OK && m_errCount++ < 10) {
        LogError("%s: ffxDispatch failed rc=%u", Name(), rc);
    }

    for (int i = 0; i < 4; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
    cmd12->ResourceBarrier(4, b);

    if (!m_interop.ExecuteCommandList(ctx)) {
        if (m_interop.IsPoisoned()) m_supported = false;
        return false;
    }
    if (rc != FFX_API_RETURN_OK) return false;

    return m_interop.CopyOutputFromShared(ctx, m_texOutput, draw.colorOut, needLinearize);
}

} // namespace SignalisDLAA
