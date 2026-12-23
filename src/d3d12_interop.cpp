#include "d3d12_interop.h"
#include "sr_common.h"

#include <d3dcompiler.h>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace SignalisDLAA {

namespace {

// ReShade's IID to unwrap proxied D3D12 device if ReShade hooks D3D12CreateDevice
constexpr GUID IID_ReshadeUnwrappedObject = { 0x7f2c9a11, 0x3b4e, 0x4d6a, { 0x81, 0x2f, 0x5e, 0x9c, 0xd3, 0x7a, 0x1b, 0x42 } };

static const char* kCopyDepthHLSL = R"(
Texture2D<float> srcDepth : register(t0);
RWTexture2D<float> dstDepth : register(u0);
cbuffer DepthCB : register(b0) { float4 params; }; // x = near, y = far, z = 1 if orthographic
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    dstDepth.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    float d = srcDepth.Load(int3(id.xy, 0));
    // FSR expects perspective depth (near / viewZ). Orthographic reversed-Z depth is linear, so convert it.
    if (params.z > 0.5) d = params.x / lerp(params.y, params.x, d);
    dstDepth[id.xy] = d;
}
)";

static const char* kSrgbToLinearHLSL = R"(
Texture2D<float4> srcTex : register(t0);
RWTexture2D<float4> dstTex : register(u0);
float3 SrgbToLin(float3 c) {
    c = max(c, 0.0);
    return (c <= 0.04045) ? (c / 12.92) : pow((c + 0.055) / 1.055, 2.4);
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    dstTex.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    float4 p = srcTex.Load(int3(id.xy, 0));
    dstTex[id.xy] = float4(SrgbToLin(p.rgb), p.a);
}
)";

static const char* kLinearToSrgbHLSL = R"(
Texture2D<float4> srcTex : register(t0);
RWTexture2D<float4> dstTex : register(u0);
float3 LinToSrgb(float3 c) {
    c = max(c, 0.0); // UNORM targets clamp on write; FP16 ones keep HDR highlights
    return (c <= 0.0031308) ? (c * 12.92) : (1.055 * pow(c, 1.0 / 2.4) - 0.055);
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    dstTex.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    float4 p = srcTex.Load(int3(id.xy, 0));
    dstTex[id.xy] = float4(LinToSrgb(p.rgb), saturate(p.a));
}
)";

static const char* kMotionVectorFillHLSL = R"(
cbuffer MvFillCB : register(b0) {
    float4 reprojRow0;
    float4 reprojRow1;
    float4 reprojRow2;
    float4 reprojRow3;
    float4 params; // xy = size, zw = objMvScale (e.g. -w, -h)
};
Texture2D<float> srcDepth : register(t0);
Texture2D<float2> srcUnityMV : register(t1);
RWTexture2D<float2> dstMV : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w = (uint)params.x;
    uint h = (uint)params.y;
    if (id.x >= w || id.y >= h) return;

    float2 objMV = srcUnityMV.Load(int3(id.xy, 0));
    if (dot(objMV, objMV) > 1e-10) {
        dstMV[id.xy] = objMV * params.zw;
        return;
    }

    float z_hw = srcDepth.Load(int3(id.xy, 0));
    float2 currPx = float2(id.xy) + 0.5;
    float2 currUV = currPx / params.xy;
    // MainScreen RenderTexture in Unity DX11 is Y-inverted (v=0 is y_ndc=-1, v=1 is y_ndc=+1).
    // Hardware depth is reversed-Z (1=near -> z_gl=-1, 0=far -> z_gl=+1).
    float4 currClip = float4(currUV.x * 2.0 - 1.0, currUV.y * 2.0 - 1.0, 1.0 - 2.0 * z_hw, 1.0);
    float4 prevClip = float4(
        dot(reprojRow0, currClip),
        dot(reprojRow1, currClip),
        dot(reprojRow2, currClip),
        dot(reprojRow3, currClip)
    );
    float invW = (abs(prevClip.w) > 1e-6) ? (1.0 / prevClip.w) : 0.0;
    float2 prevNDC = prevClip.xy * invW;
    float2 prevUV = prevNDC * 0.5 + 0.5;
    float2 prevPx = prevUV * params.xy;
    dstMV[id.xy] = prevPx - currPx;
}
)";

static DXGI_FORMAT DepthSrvFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    default:
        return fmt;
    }
}

static DXGI_FORMAT TypedColorFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    default: return fmt;
    }
}

} // namespace

bool D3D12Interop::CompileShaders() {
    auto compile = [&](const char* src, const char* name, ComPtr<ID3D11ComputeShader>& out) -> bool {
        ComPtr<ID3DBlob> blob, err;
        HRESULT hr = D3DCompile(src, strlen(src), name, nullptr, nullptr, "main", "cs_5_0", 0, 0, &blob, &err);
        if (FAILED(hr)) {
            LogError("D3D12Interop: D3DCompile(%s) failed: %s", name, err ? (const char*)err->GetBufferPointer() : "unknown");
            return false;
        }
        hr = m_device11->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &out);
        if (FAILED(hr)) {
            LogError("D3D12Interop: CreateComputeShader(%s) failed: 0x%08X", name, (unsigned)hr);
            return false;
        }
        return true;
    };
    bool ok = compile(kCopyDepthHLSL, "CopyDepthCS", m_csCopyDepth) &&
              compile(kSrgbToLinearHLSL, "SrgbToLinearCS", m_csSrgbToLinear) &&
              compile(kLinearToSrgbHLSL, "LinearToSrgbCS", m_csLinearToSrgb) &&
              compile(kMotionVectorFillHLSL, "MotionVectorFillCS", m_csMotionVectorFill);
    if (!ok) return false;

    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = 80; // 5 x float4
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(m_device11->CreateBuffer(&cbd, nullptr, &m_cbMvFill))) {
        LogError("D3D12Interop: CreateBuffer(MvFillCB) failed");
        return false;
    }
    return true;
}

bool D3D12Interop::Init(ID3D11Device* device11, IDXGIAdapter* adapter) {
    Deinit();
    m_device11 = device11;

    ComPtr<ID3D11Device5> dev11_5;
    if (FAILED(m_device11.As(&dev11_5))) {
        LogError("D3D12Interop: ID3D11Device5 not supported");
        return false;
    }

    m_adapter = adapter;
    if (!m_adapter) {
        ComPtr<IDXGIDevice> dxgiDev;
        if (SUCCEEDED(m_device11.As(&dxgiDev)))
            dxgiDev->GetAdapter(&m_adapter);
    }
    if (!m_adapter || FAILED(m_adapter->GetDesc(&m_adapterDesc))) {
        LogError("D3D12Interop: failed to get DXGI adapter");
        return false;
    }

    HMODULE hD3D12 = LoadLibraryW(L"d3d12.dll");
    auto pD3D12CreateDevice = hD3D12 ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(hD3D12, "D3D12CreateDevice")) : nullptr;
    if (!pD3D12CreateDevice) {
        LogError("D3D12Interop: d3d12.dll not available");
        return false;
    }

    ComPtr<ID3D12Device> dev12Raw;
    HRESULT hr = pD3D12CreateDevice(m_adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev12Raw));
    if (FAILED(hr)) {
        LogError("D3D12Interop: D3D12CreateDevice failed: 0x%08X", (unsigned)hr);
        return false;
    }
    // Unwrap if ReShade wrapped the DX12 device, keeping wrapper alive
    ComPtr<ID3D12Device> unwrapped;
    if (SUCCEEDED(dev12Raw->QueryInterface(IID_ReshadeUnwrappedObject, (void**)&unwrapped)) && unwrapped) {
        m_device12Wrapped = dev12Raw;
        m_device12 = unwrapped;
    } else {
        m_device12 = dev12Raw;
    }

    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    hr = m_device12->CreateCommandQueue(&qd, IID_PPV_ARGS(&m_queue));
    for (auto& a : m_allocators) {
        if (SUCCEEDED(hr))
            hr = m_device12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
    }
    if (SUCCEEDED(hr))
        hr = m_device12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_allocators[0].Get(), nullptr, IID_PPV_ARGS(&m_cmdList));
    if (SUCCEEDED(hr))
        hr = m_cmdList->Close();
    HANDLE hFence = nullptr;
    if (SUCCEEDED(hr))
        hr = m_device12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&m_fence12));
    if (SUCCEEDED(hr))
        hr = m_device12->CreateSharedHandle(m_fence12.Get(), nullptr, GENERIC_ALL, nullptr, &hFence);
    if (SUCCEEDED(hr)) {
        hr = dev11_5->OpenSharedFence(hFence, IID_PPV_ARGS(&m_fence11));
        CloseHandle(hFence);
    }
    if (SUCCEEDED(hr)) {
        m_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!m_fenceEvent) hr = E_FAIL;
    }
    if (FAILED(hr)) {
        LogError("D3D12Interop: failed creating queue/fence (hr=0x%08X)", (unsigned)hr);
        Deinit();
        return false;
    }

    if (!CompileShaders()) {
        Deinit();
        return false;
    }

    LogInfo("D3D12Interop initialized on adapter Vendor=0x%04X Device=0x%04X", m_adapterDesc.VendorId, m_adapterDesc.DeviceId);
    return true;
}

bool D3D12Interop::WaitForFence(UINT64 value) {
    if (!m_fence12 || value == 0) return true;
    const ULONGLONG deadline = GetTickCount64() + 2000;
    while (m_fence12->GetCompletedValue() < value) {
        if (FAILED(m_device12->GetDeviceRemovedReason())) return true;
        ULONGLONG now = GetTickCount64();
        if (now >= deadline || FAILED(m_fence12->SetEventOnCompletion(value, m_fenceEvent))) {
            if (m_errCount++ < 10)
                LogError("D3D12Interop: fence wait timeout (want=%llu done=%llu)", (unsigned long long)value, (unsigned long long)m_fence12->GetCompletedValue());
            return false;
        }
        WaitForSingleObject(m_fenceEvent, (DWORD)(deadline - now));
    }
    return true;
}

bool D3D12Interop::WaitForIdle() {
    return !m_poisoned && WaitForFence(m_fenceVal);
}

void D3D12Interop::Deinit() {
    WaitForIdle();
    if (m_fenceEvent) { CloseHandle(m_fenceEvent); m_fenceEvent = nullptr; }
    m_cachedDepthSrv.Reset();
    m_cachedDepthSrc.Reset();
    m_cachedUnityMvSrv.Reset();
    m_cachedUnityMvSrc.Reset();
    m_tmpColorInSrv.Reset();
    m_tmpColorIn.Reset();
    m_tmpColorOutUav.Reset();
    m_tmpColorOut.Reset();
    m_cbMvFill.Reset();
    m_csMotionVectorFill.Reset();
    m_csCopyDepth.Reset();
    m_csSrgbToLinear.Reset();
    m_csLinearToSrgb.Reset();
    m_fence11.Reset();
    m_fence12.Reset();
    m_cmdList.Reset();
    for (auto& a : m_allocators) a.Reset();
    m_queue.Reset();
    m_device12.Reset();
    m_device12Wrapped.Reset();
    m_adapter.Reset();
    m_device11.Reset();
    m_fenceVal = 0;
    m_poisoned = false;
}

bool D3D12Interop::EnsureSharedTexture(SharedTexture& tex, UINT w, UINT h, DXGI_FORMAT fmt, bool uav) {
    if (tex.d11 && tex.width == w && tex.height == h && tex.format == fmt && (tex.uav11 != nullptr) == uav)
        return true;

    if (!WaitForIdle()) return false;
    tex = {};

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = fmt; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (uav ? D3D11_BIND_UNORDERED_ACCESS : 0);
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;

    HRESULT hr = m_device11->CreateTexture2D(&td, nullptr, &tex.d11);
    ComPtr<IDXGIResource> dxgiRes;
    HANDLE hShared = nullptr;
    if (SUCCEEDED(hr)) hr = tex.d11.As(&dxgiRes);
    if (SUCCEEDED(hr)) hr = dxgiRes->GetSharedHandle(&hShared);
    if (SUCCEEDED(hr)) hr = m_device12->OpenSharedHandle(hShared, IID_PPV_ARGS(&tex.d12));
    if (SUCCEEDED(hr)) hr = m_device11->CreateShaderResourceView(tex.d11.Get(), nullptr, &tex.srv11);
    if (SUCCEEDED(hr) && uav) hr = m_device11->CreateUnorderedAccessView(tex.d11.Get(), nullptr, &tex.uav11);

    if (FAILED(hr)) {
        if (m_errCount++ < 10)
            LogError("D3D12Interop: EnsureSharedTexture(%ux%u fmt=%d uav=%d) failed hr=0x%08X", w, h, (int)fmt, (int)uav, (unsigned)hr);
        tex = {};
        return false;
    }
    tex.width = w; tex.height = h; tex.format = fmt;
    return true;
}

bool D3D12Interop::CopyDepthToShared(ID3D11DeviceContext* ctx11, ID3D11Texture2D* depthSrc, SharedTexture& dstDepth,
                                     bool ortho, float nearPlane, float farPlane) {
    D3D11_TEXTURE2D_DESC dd = {};
    depthSrc->GetDesc(&dd);
    if (!EnsureSharedTexture(dstDepth, dd.Width, dd.Height, DXGI_FORMAT_R32_FLOAT, true))
        return false;

    if (m_cachedDepthSrc.Get() != depthSrc || !m_cachedDepthSrv) {
        m_cachedDepthSrv.Reset();
        m_cachedDepthSrc = depthSrc;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = DepthSrvFormat(dd.Format);
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        HRESULT hr = m_device11->CreateShaderResourceView(depthSrc, &sd, &m_cachedDepthSrv);
        if (FAILED(hr)) {
            if (m_errCount++ < 10)
                LogError("D3D12Interop: depth SRV failed (fmt=%d->%d) hr=0x%08X", (int)dd.Format, (int)sd.Format, (unsigned)hr);
            m_cachedDepthSrc.Reset();
            return false;
        }
    }

    ID3D11ShaderResourceView* srv = m_cachedDepthSrv.Get();
    ID3D11UnorderedAccessView* uav = dstDepth.uav11.Get();
    ctx11->OMSetRenderTargets(0, nullptr, nullptr);
    float cb[20] = { nearPlane, farPlane, ortho ? 1.0f : 0.0f }; // shares the motion vector fill's buffer
    ctx11->UpdateSubresource(m_cbMvFill.Get(), 0, nullptr, cb, 0, 0);
    ctx11->CSSetConstantBuffers(0, 1, m_cbMvFill.GetAddressOf());
    ctx11->CSSetShader(m_csCopyDepth.Get(), nullptr, 0);
    ctx11->CSSetShaderResources(0, 1, &srv);
    ctx11->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    ctx11->Dispatch((dd.Width + 7) / 8, (dd.Height + 7) / 8, 1);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ID3D11UnorderedAccessView* nullUav = nullptr;
    ctx11->CSSetShaderResources(0, 1, &nullSrv);
    ctx11->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
    return true;
}

bool D3D12Interop::FillMotionVectors(ID3D11DeviceContext* ctx11, ID3D11Texture2D* depthSrc, ID3D11Texture2D* unityMvSrc,
                                     SharedTexture& dstMV, const float reprojMatRowMajor[16], float objMvSignX, float objMvSignY) {
    D3D11_TEXTURE2D_DESC dd = {};
    depthSrc->GetDesc(&dd);
    if (!EnsureSharedTexture(dstMV, dd.Width, dd.Height, DXGI_FORMAT_R16G16_FLOAT, true))
        return false;

    if (m_cachedDepthSrc.Get() != depthSrc || !m_cachedDepthSrv) {
        m_cachedDepthSrv.Reset();
        m_cachedDepthSrc = depthSrc;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = DepthSrvFormat(dd.Format);
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(m_device11->CreateShaderResourceView(depthSrc, &sd, &m_cachedDepthSrv))) {
            m_cachedDepthSrc.Reset();
            return false;
        }
    }

    if (m_cachedUnityMvSrc.Get() != unityMvSrc || !m_cachedUnityMvSrv) {
        m_cachedUnityMvSrv.Reset();
        m_cachedUnityMvSrc = unityMvSrc;
        D3D11_TEXTURE2D_DESC md = {};
        unityMvSrc->GetDesc(&md);
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = (md.Format == DXGI_FORMAT_R16G16_TYPELESS) ? DXGI_FORMAT_R16G16_FLOAT : md.Format;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(m_device11->CreateShaderResourceView(unityMvSrc, &sd, &m_cachedUnityMvSrv))) {
            m_cachedUnityMvSrc.Reset();
            return false;
        }
    }

    struct {
        float reproj[16];
        float w, h, objSx, objSy;
    } cbData;
    memcpy(cbData.reproj, reprojMatRowMajor, sizeof(cbData.reproj));
    cbData.w = (float)dd.Width;
    cbData.h = (float)dd.Height;
    cbData.objSx = (float)dd.Width * objMvSignX;
    cbData.objSy = (float)dd.Height * objMvSignY;
    ctx11->UpdateSubresource(m_cbMvFill.Get(), 0, nullptr, &cbData, 0, 0);

    ID3D11Buffer* cbs[1] = { m_cbMvFill.Get() };
    ID3D11ShaderResourceView* srvs[2] = { m_cachedDepthSrv.Get(), m_cachedUnityMvSrv.Get() };
    ID3D11UnorderedAccessView* uav = dstMV.uav11.Get();
    ctx11->OMSetRenderTargets(0, nullptr, nullptr);
    ctx11->CSSetShader(m_csMotionVectorFill.Get(), nullptr, 0);
    ctx11->CSSetConstantBuffers(0, 1, cbs);
    ctx11->CSSetShaderResources(0, 2, srvs);
    ctx11->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    ctx11->Dispatch((dd.Width + 7) / 8, (dd.Height + 7) / 8, 1);

    ID3D11ShaderResourceView* nullSrvs[2] = {};
    ID3D11UnorderedAccessView* nullUav = nullptr;
    ctx11->CSSetShaderResources(0, 2, nullSrvs);
    ctx11->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
    return true;
}

bool D3D12Interop::CopyColorToShared(ID3D11DeviceContext* ctx11, ID3D11Texture2D* colorSrc, SharedTexture& dstColor, bool linearizeSrgb) {
    D3D11_TEXTURE2D_DESC cd = {};
    colorSrc->GetDesc(&cd);
    DXGI_FORMAT typed = TypedColorFormat(cd.Format);

    if (!linearizeSrgb) {
        if (!EnsureSharedTexture(dstColor, cd.Width, cd.Height, typed, false)) return false;
        ctx11->CopyResource(dstColor.d11.Get(), colorSrc);
        return true;
    }

    // Linearize sRGB UNORM -> R16G16B16A16_FLOAT shared texture
    if (!EnsureSharedTexture(dstColor, cd.Width, cd.Height, DXGI_FORMAT_R16G16B16A16_FLOAT, true))
        return false;

    if (!m_tmpColorIn || m_tmpInW != cd.Width || m_tmpInH != cd.Height || m_tmpInFmt != typed) {
        m_tmpColorIn.Reset(); m_tmpColorInSrv.Reset();
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = cd.Width; td.Height = cd.Height; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = typed; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(m_device11->CreateTexture2D(&td, nullptr, &m_tmpColorIn)) ||
            FAILED(m_device11->CreateShaderResourceView(m_tmpColorIn.Get(), nullptr, &m_tmpColorInSrv))) {
            return false;
        }
        m_tmpInW = cd.Width; m_tmpInH = cd.Height; m_tmpInFmt = typed;
    }

    ctx11->CopyResource(m_tmpColorIn.Get(), colorSrc);
    ID3D11ShaderResourceView* srv = m_tmpColorInSrv.Get();
    ID3D11UnorderedAccessView* uav = dstColor.uav11.Get();
    ctx11->OMSetRenderTargets(0, nullptr, nullptr);
    ctx11->CSSetShader(m_csSrgbToLinear.Get(), nullptr, 0);
    ctx11->CSSetShaderResources(0, 1, &srv);
    ctx11->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    ctx11->Dispatch((cd.Width + 7) / 8, (cd.Height + 7) / 8, 1);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ID3D11UnorderedAccessView* nullUav = nullptr;
    ctx11->CSSetShaderResources(0, 1, &nullSrv);
    ctx11->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
    return true;
}

bool D3D12Interop::CopyOutputFromShared(ID3D11DeviceContext* ctx11, SharedTexture& srcOutput, ID3D11Texture2D* colorDst, bool encodeSrgb) {
    D3D11_TEXTURE2D_DESC cd = {};
    colorDst->GetDesc(&cd);
    DXGI_FORMAT typed = TypedColorFormat(cd.Format);

    if (!encodeSrgb) {
        ctx11->CopyResource(colorDst, srcOutput.d11.Get());
        return true;
    }

    if (!m_tmpColorOut || m_tmpOutW != cd.Width || m_tmpOutH != cd.Height || m_tmpOutFmt != typed) {
        m_tmpColorOut.Reset(); m_tmpColorOutUav.Reset();
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = cd.Width; td.Height = cd.Height; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = typed; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(m_device11->CreateTexture2D(&td, nullptr, &m_tmpColorOut)) ||
            FAILED(m_device11->CreateUnorderedAccessView(m_tmpColorOut.Get(), nullptr, &m_tmpColorOutUav))) {
            return false;
        }
        m_tmpOutW = cd.Width; m_tmpOutH = cd.Height; m_tmpOutFmt = typed;
    }

    ID3D11ShaderResourceView* srv = srcOutput.srv11.Get();
    ID3D11UnorderedAccessView* uav = m_tmpColorOutUav.Get();
    ctx11->OMSetRenderTargets(0, nullptr, nullptr);
    ctx11->CSSetShader(m_csLinearToSrgb.Get(), nullptr, 0);
    ctx11->CSSetShaderResources(0, 1, &srv);
    ctx11->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    ctx11->Dispatch((cd.Width + 7) / 8, (cd.Height + 7) / 8, 1);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ID3D11UnorderedAccessView* nullUav = nullptr;
    ctx11->CSSetShaderResources(0, 1, &nullSrv);
    ctx11->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
    ctx11->CopyResource(colorDst, m_tmpColorOut.Get());
    return true;
}

ID3D12GraphicsCommandList* D3D12Interop::BeginCommandList(ID3D11DeviceContext* ctx11) {
    if (m_poisoned) return nullptr;
    ComPtr<ID3D11DeviceContext4> ctx4;
    HRESULT hr = ctx11->QueryInterface(IID_PPV_ARGS(&ctx4));
    if (SUCCEEDED(hr)) hr = ctx4->Signal(m_fence11.Get(), m_fenceVal + 1);
    if (FAILED(hr)) return nullptr;
    m_fenceVal++;
    ctx11->Flush();

    m_allocatorIdx = (m_allocatorIdx + 1) % kAllocatorCount;
    if (!WaitForFence(m_allocatorFences[m_allocatorIdx])) return nullptr;
    if (FAILED(m_allocators[m_allocatorIdx]->Reset())) return nullptr;
    if (FAILED(m_cmdList->Reset(m_allocators[m_allocatorIdx].Get(), nullptr))) return nullptr;
    return m_cmdList.Get();
}

bool D3D12Interop::ExecuteCommandList(ID3D11DeviceContext* ctx11) {
    UINT64 waitVal = m_fenceVal;
    UINT64 sigVal = waitVal + 1;
    HRESULT hr = m_cmdList->Close();
    if (SUCCEEDED(hr)) hr = m_queue->Wait(m_fence12.Get(), waitVal);
    if (FAILED(hr)) return false;

    ID3D12CommandList* lists[] = { m_cmdList.Get() };
    m_queue->ExecuteCommandLists(1, lists);
    hr = m_queue->Signal(m_fence12.Get(), sigVal);
    ComPtr<ID3D11DeviceContext4> ctx4;
    if (SUCCEEDED(hr)) {
        m_fenceVal = sigVal;
        m_allocatorFences[m_allocatorIdx] = sigVal;
        hr = ctx11->QueryInterface(IID_PPV_ARGS(&ctx4));
    }
    if (SUCCEEDED(hr)) hr = ctx4->Wait(m_fence11.Get(), sigVal);
    if (FAILED(hr)) {
        m_poisoned = true;
        return false;
    }
    return true;
}

} // namespace SignalisDLAA
