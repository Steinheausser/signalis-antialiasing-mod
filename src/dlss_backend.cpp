#include "dlss_backend.h"

#include "ngx/nvsdk_ngx.h"
#include "ngx/nvsdk_ngx_defs.h"
#include "ngx/nvsdk_ngx_params.h"

#include <d3dcompiler.h>
#include <cstdio>
#include <cstring>
#include <string>

using Microsoft::WRL::ComPtr;

namespace SignalisDLAA {

namespace {

using PfnNgxInitExt = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, ID3D11Device*, NVSDK_NGX_Version, const NVSDK_NGX_Parameter*);
using PfnNgxShutdown1 = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D11Device*);
using PfnNgxAllocParams = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
using PfnNgxGetCapParams = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
using PfnNgxDestroyParams = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);
using PfnNgxCreateFeature = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D11DeviceContext*, NVSDK_NGX_Feature, const NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using PfnNgxReleaseFeature = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);
using PfnNgxEvalFeature = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D11DeviceContext*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback);

// Luma-style unsigned generic App ID for NGX
constexpr unsigned long long kAppId = 231313132ULL;

struct NgxProcs {
    PfnNgxInitExt initExt = nullptr;
    PfnNgxShutdown1 shutdown1 = nullptr;
    PfnNgxAllocParams allocParams = nullptr;
    PfnNgxGetCapParams getCapParams = nullptr;
    PfnNgxDestroyParams destroyParams = nullptr;
    PfnNgxCreateFeature createFeature = nullptr;
    PfnNgxReleaseFeature releaseFeature = nullptr;
    PfnNgxEvalFeature evalFeature = nullptr;
};

static NgxProcs g_ngx;

static DXGI_FORMAT TypedFmt(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return f;
    }
}

static DXGI_FORMAT DepthSrvFmt(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    default: return f;
    }
}

static const char* kDlssMvFillHLSL = R"(
cbuffer MvFillCB : register(b0) {
    float4 reprojRow0;
    float4 reprojRow1;
    float4 reprojRow2;
    float4 reprojRow3;
    float4 params;
};
Texture2D<float> srcDepth : register(t0);
Texture2D<float2> srcUnityMV : register(t1);
RWTexture2D<float2> dstMV : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w = (uint)params.x, h = (uint)params.y;
    if (id.x >= w || id.y >= h) return;
    float2 objMV = srcUnityMV.Load(int3(id.xy, 0));
    if (dot(objMV, objMV) > 1e-10) {
        dstMV[id.xy] = objMV * params.zw;
        return;
    }
    float z_hw = srcDepth.Load(int3(id.xy, 0));
    float2 currPx = float2(id.xy) + 0.5;
    float2 currUV = currPx / params.xy;
    float4 currClip = float4(currUV.x * 2.0 - 1.0, currUV.y * 2.0 - 1.0, 1.0 - 2.0 * z_hw, 1.0);
    float4 prevClip = float4(dot(reprojRow0, currClip), dot(reprojRow1, currClip), dot(reprojRow2, currClip), dot(reprojRow3, currClip));
    float invW = (abs(prevClip.w) > 1e-6) ? (1.0 / prevClip.w) : 0.0;
    float2 prevPx = (prevClip.xy * invW * 0.5 + 0.5) * params.xy;
    dstMV[id.xy] = prevPx - currPx;
}
)";

} // namespace

bool DLSSBackend::Init(ID3D11Device* device, IDXGIAdapter* adapter, const wchar_t* moduleDir) {
    Deinit();
    m_device = device;

    // Check adapter vendor — skip unless NVIDIA (0x10DE) or OptiScaler/nvngx is explicitly present next to addon
    DXGI_ADAPTER_DESC ad = {};
    if (adapter) adapter->GetDesc(&ad);

    std::wstring dir = moduleDir ? moduleDir : L"";
    if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') dir += L'\\';

    // Try local nvngx / _nvngx first (supports OptiScaler spoofing), then system driver _nvngx.dll
    m_hNgx = LoadLibraryExW((dir + L"_nvngx.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m_hNgx) m_hNgx = LoadLibraryExW((dir + L"nvngx.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m_hNgx && ad.VendorId == 0x10DE) {
        m_hNgx = LoadLibraryW(L"_nvngx.dll");
    }
    if (!m_hNgx) {
        LogInfo("DLSS: _nvngx.dll not present (adapter Vendor=0x%04X); DLSS backend unavailable", ad.VendorId);
        return false;
    }

    g_ngx.initExt = reinterpret_cast<PfnNgxInitExt>(GetProcAddress(m_hNgx, "NVSDK_NGX_D3D11_Init_Ext"));
    g_ngx.shutdown1 = reinterpret_cast<PfnNgxShutdown1>(GetProcAddress(m_hNgx, "NVSDK_NGX_D3D11_Shutdown1"));
    g_ngx.allocParams = reinterpret_cast<PfnNgxAllocParams>(GetProcAddress(m_hNgx, "NVSDK_NGX_D3D11_AllocateParameters"));
    g_ngx.getCapParams = reinterpret_cast<PfnNgxGetCapParams>(GetProcAddress(m_hNgx, "NVSDK_NGX_D3D11_GetCapabilityParameters"));
    g_ngx.destroyParams = reinterpret_cast<PfnNgxDestroyParams>(GetProcAddress(m_hNgx, "NVSDK_NGX_D3D11_DestroyParameters"));
    g_ngx.createFeature = reinterpret_cast<PfnNgxCreateFeature>(GetProcAddress(m_hNgx, "NVSDK_NGX_D3D11_CreateFeature"));
    g_ngx.releaseFeature = reinterpret_cast<PfnNgxReleaseFeature>(GetProcAddress(m_hNgx, "NVSDK_NGX_D3D11_ReleaseFeature"));
    g_ngx.evalFeature = reinterpret_cast<PfnNgxEvalFeature>(GetProcAddress(m_hNgx, "NVSDK_NGX_D3D11_EvaluateFeature"));

    if (!g_ngx.initExt || !g_ngx.allocParams || !g_ngx.getCapParams || !g_ngx.createFeature || !g_ngx.evalFeature) {
        LogWarn("DLSS: _nvngx.dll missing required D3D11 exports");
        Deinit();
        return false;
    }

    NVSDK_NGX_Result res = g_ngx.initExt(kAppId, dir.c_str(), device, NVSDK_NGX_Version_API, nullptr);
    if (NVSDK_NGX_FAILED(res)) {
        LogWarn("DLSS: NVSDK_NGX_D3D11_Init_Ext failed (0x%08X)", (unsigned)res);
        Deinit();
        return false;
    }

    NVSDK_NGX_Parameter* caps = nullptr;
    res = g_ngx.getCapParams(&caps);
    if (NVSDK_NGX_FAILED(res) || !caps) {
        LogWarn("DLSS: GetCapabilityParameters failed");
        Deinit();
        return false;
    }

    int dlssAvail = 0;
    caps->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &dlssAvail);
    if (g_ngx.destroyParams) g_ngx.destroyParams(caps);

    if (!dlssAvail) {
        LogInfo("DLSS: SuperSampling not available on this GPU/driver");
        Deinit();
        return false;
    }

    // Compile DX11 MotionVectorFillCS for hardware-depth camera MVs
    ComPtr<ID3DBlob> blob, err;
    if (SUCCEEDED(D3DCompile(kDlssMvFillHLSL, strlen(kDlssMvFillHLSL), "DlssMvFillCS", nullptr, nullptr, "main", "cs_5_0", 0, 0, &blob, &err))) {
        device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &m_csMvFill);
    }
    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = 80; cbd.Usage = D3D11_USAGE_DEFAULT; cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    device->CreateBuffer(&cbd, nullptr, &m_cbMvFill);

    m_supported = true;
    m_versionStr = "NGX DLSS/DLAA (DX11)";
    LogInfo("DLSS: initialized successfully (%s)", m_versionStr.c_str());
    return true;
}

void DLSSBackend::Deinit() {
    if (m_feature && g_ngx.releaseFeature) {
        g_ngx.releaseFeature(m_feature);
        m_feature = nullptr;
    }
    if (m_params && g_ngx.destroyParams) {
        g_ngx.destroyParams(m_params);
        m_params = nullptr;
    }
    if (m_supported && g_ngx.shutdown1 && m_device) {
        g_ngx.shutdown1(m_device.Get());
    }
    m_cachedDepthSrv.Reset(); m_cachedDepthSrc.Reset();
    m_cachedUnityMvSrv.Reset(); m_cachedUnityMvSrc.Reset();
    m_filledMvUav.Reset(); m_filledMv.Reset();
    m_cbMvFill.Reset(); m_csMvFill.Reset();
    m_colorInCopy.Reset();
    m_colorOutCopy.Reset();
    m_device.Reset();
    if (m_hNgx) { FreeLibrary(m_hNgx); m_hNgx = nullptr; }
    m_supported = false;
    m_versionStr.clear();
}

bool DLSSBackend::UpdateSettings(ID3D11DeviceContext* ctx, const SRSettings& settings) {
    if (!m_supported || !ctx || settings.renderWidth == 0 || settings.renderHeight == 0)
        return false;
    if (m_feature && m_settings == settings)
        return true;

    if (m_feature && g_ngx.releaseFeature) {
        g_ngx.releaseFeature(m_feature);
        m_feature = nullptr;
    }
    if (m_params && g_ngx.destroyParams) {
        g_ngx.destroyParams(m_params);
        m_params = nullptr;
    }

    if (NVSDK_NGX_FAILED(g_ngx.allocParams(&m_params)) || !m_params)
        return false;

    int flags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes
              | (settings.invertedDepth ? NVSDK_NGX_DLSS_Feature_Flags_DepthInverted : 0)
              | (settings.mvsJittered ? NVSDK_NGX_DLSS_Feature_Flags_MVJittered : 0)
              | (settings.autoExposure ? NVSDK_NGX_DLSS_Feature_Flags_AutoExposure : 0)
              | (settings.hdr ? NVSDK_NGX_DLSS_Feature_Flags_IsHDR : 0);

    m_params->Set(NVSDK_NGX_Parameter_Width, settings.renderWidth);
    m_params->Set(NVSDK_NGX_Parameter_Height, settings.renderHeight);
    m_params->Set(NVSDK_NGX_Parameter_OutWidth, settings.outputWidth);
    m_params->Set(NVSDK_NGX_Parameter_OutHeight, settings.outputHeight);
    m_params->Set(NVSDK_NGX_Parameter_PerfQualityValue, (int)NVSDK_NGX_PerfQuality_Value_DLAA);
    m_params->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, flags);
    m_params->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
    m_params->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
    m_params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, (unsigned int)settings.dlssPreset);

    NVSDK_NGX_Result res = g_ngx.createFeature(ctx, NVSDK_NGX_Feature_SuperSampling, m_params, &m_feature);
    if (NVSDK_NGX_FAILED(res) || !m_feature) {
        LogError("DLSS: CreateFeature(%ux%u -> %ux%u) failed (0x%08X)",
            settings.renderWidth, settings.renderHeight, settings.outputWidth, settings.outputHeight, (unsigned)res);
        return false;
    }

    m_settings = settings;
    LogInfo("DLSS: created DLAA feature %ux%u -> %ux%u HDR=%d preset=%d",
        settings.renderWidth, settings.renderHeight, settings.outputWidth, settings.outputHeight,
        (int)settings.hdr, settings.dlssPreset);
    return true;
}

bool DLSSBackend::Draw(ID3D11DeviceContext* ctx, const SRDrawData& draw) {
    if (!m_supported || !m_feature || !m_params || !ctx) return false;
    if (!draw.colorIn || !draw.colorOut || !draw.depth || !draw.motionVectors) return false;

    D3D11_TEXTURE2D_DESC cd = {};
    draw.colorIn->GetDesc(&cd);
    DXGI_FORMAT fmt = TypedFmt(cd.Format);

    // Ensure separate typed SRV input & UAV output copies (since colorIn == colorOut in-place)
    if (!m_colorInCopy || m_copyW != cd.Width || m_copyH != cd.Height || m_copyFmt != fmt) {
        m_colorInCopy.Reset();
        m_colorOutCopy.Reset();
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = cd.Width; td.Height = cd.Height; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = fmt; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(m_device->CreateTexture2D(&td, nullptr, &m_colorInCopy))) return false;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(m_device->CreateTexture2D(&td, nullptr, &m_colorOutCopy))) return false;
        m_copyW = cd.Width; m_copyH = cd.Height; m_copyFmt = fmt;
    }

    ctx->CopyResource(m_colorInCopy.Get(), draw.colorIn);

    ID3D11Resource* mvRes = draw.motionVectors;
    float mvScaleX = draw.mvScaleX;
    float mvScaleY = draw.mvScaleY;
    if (draw.hasReprojMat && m_csMvFill && m_cbMvFill) {
        D3D11_TEXTURE2D_DESC dd = {}, md = {};
        draw.depth->GetDesc(&dd);
        draw.motionVectors->GetDesc(&md);
        if (!m_filledMv || m_mvW != dd.Width || m_mvH != dd.Height) {
            m_filledMv.Reset(); m_filledMvUav.Reset();
            D3D11_TEXTURE2D_DESC td = {};
            td.Width = dd.Width; td.Height = dd.Height; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R16G16_FLOAT; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            if (SUCCEEDED(m_device->CreateTexture2D(&td, nullptr, &m_filledMv))) {
                m_device->CreateUnorderedAccessView(m_filledMv.Get(), nullptr, &m_filledMvUav);
                m_mvW = dd.Width; m_mvH = dd.Height;
            }
        }
        if (m_cachedDepthSrc.Get() != draw.depth || !m_cachedDepthSrv) {
            m_cachedDepthSrv.Reset(); m_cachedDepthSrc = draw.depth;
            D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
            sd.Format = DepthSrvFmt(dd.Format); sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1;
            m_device->CreateShaderResourceView(draw.depth, &sd, &m_cachedDepthSrv);
        }
        if (m_cachedUnityMvSrc.Get() != draw.motionVectors || !m_cachedUnityMvSrv) {
            m_cachedUnityMvSrv.Reset(); m_cachedUnityMvSrc = draw.motionVectors;
            D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
            sd.Format = (md.Format == DXGI_FORMAT_R16G16_TYPELESS) ? DXGI_FORMAT_R16G16_FLOAT : md.Format;
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1;
            m_device->CreateShaderResourceView(draw.motionVectors, &sd, &m_cachedUnityMvSrv);
        }
        if (m_filledMv && m_filledMvUav && m_cachedDepthSrv && m_cachedUnityMvSrv) {
            struct { float r[16]; float w, h, sx, sy; } cb;
            memcpy(cb.r, draw.reprojMat, sizeof(cb.r));
            cb.w = (float)dd.Width; cb.h = (float)dd.Height;
            cb.sx = -(float)dd.Width; cb.sy = -(float)dd.Height;
            ctx->UpdateSubresource(m_cbMvFill.Get(), 0, nullptr, &cb, 0, 0);
            ID3D11Buffer* cbs[1] = { m_cbMvFill.Get() };
            ID3D11ShaderResourceView* srvs[2] = { m_cachedDepthSrv.Get(), m_cachedUnityMvSrv.Get() };
            ID3D11UnorderedAccessView* uav = m_filledMvUav.Get();
            ctx->CSSetShader(m_csMvFill.Get(), nullptr, 0);
            ctx->CSSetConstantBuffers(0, 1, cbs);
            ctx->CSSetShaderResources(0, 2, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
            ctx->Dispatch((dd.Width + 7) / 8, (dd.Height + 7) / 8, 1);
            ID3D11ShaderResourceView* nullSrvs[2] = {};
            ID3D11UnorderedAccessView* nullUav = nullptr;
            ctx->CSSetShaderResources(0, 2, nullSrvs);
            ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
            mvRes = m_filledMv.Get();
            mvScaleX = (draw.mvScaleX >= 0.0f) ? 1.0f : -1.0f;
            mvScaleY = (draw.mvScaleY >= 0.0f) ? 1.0f : -1.0f;
        }
    }

    m_params->Set(NVSDK_NGX_Parameter_Color, (ID3D11Resource*)m_colorInCopy.Get());
    m_params->Set(NVSDK_NGX_Parameter_Output, (ID3D11Resource*)m_colorOutCopy.Get());
    m_params->Set(NVSDK_NGX_Parameter_Depth, (ID3D11Resource*)draw.depth);
    m_params->Set(NVSDK_NGX_Parameter_MotionVectors, mvRes);
    m_params->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, draw.jitterX);
    m_params->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, draw.jitterY);
    m_params->Set(NVSDK_NGX_Parameter_MV_Scale_X, mvScaleX);
    m_params->Set(NVSDK_NGX_Parameter_MV_Scale_Y, mvScaleY);
    m_params->Set(NVSDK_NGX_Parameter_Reset, draw.reset ? 1 : 0);
    m_params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, m_settings.renderWidth);
    m_params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, m_settings.renderHeight);
    m_params->Set(NVSDK_NGX_Parameter_Sharpness, draw.sharpness >= 0.0f ? draw.sharpness : 0.0f);
    m_params->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.0f);
    m_params->Set(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, draw.frameTimeMs);

    NVSDK_NGX_Result res = g_ngx.evalFeature(ctx, m_feature, m_params, nullptr);
    if (NVSDK_NGX_FAILED(res)) return false;

    ctx->CopyResource(draw.colorOut, m_colorOutCopy.Get());
    return true;
}

} // namespace SignalisDLAA
