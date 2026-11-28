#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "ffx_api/ffx_api.h"
#include "ffx_api/ffx_upscale.h"
#include "ffx_api/dx12/ffx_api_dx12.h"

#include <cstdio>
#include <cstdint>
#include <vector>
#include <string>

using Microsoft::WRL::ComPtr;

static void FfxMsg(uint32_t type, const wchar_t* msg) {
    wprintf(L"  [FFX msg type=%u] %ls\n", type, msg ? msg : L"(null)");
}

struct SharedTex {
    ComPtr<ID3D11Texture2D> d11;
    ComPtr<ID3D12Resource> d12;
};

static bool MakeShared(ID3D11Device* dev11, ID3D12Device* dev12, UINT w, UINT h, DXGI_FORMAT fmt, bool uav, SharedTex& out) {
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = fmt; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (uav ? D3D11_BIND_UNORDERED_ACCESS : 0);
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    HRESULT hr = dev11->CreateTexture2D(&td, nullptr, &out.d11);
    if (FAILED(hr)) { printf("CreateTexture2D failed: 0x%08X\n", (unsigned)hr); return false; }
    ComPtr<IDXGIResource> res;
    hr = out.d11.As(&res);
    HANDLE hShared = nullptr;
    if (SUCCEEDED(hr)) hr = res->GetSharedHandle(&hShared);
    if (SUCCEEDED(hr)) hr = dev12->OpenSharedHandle(hShared, IID_PPV_ARGS(&out.d12));
    if (FAILED(hr)) { printf("OpenSharedHandle failed: 0x%08X\n", (unsigned)hr); return false; }
    return true;
}

int main() {
    printf("=== Headless FSR 4 DX11->DX12 Interop Probe ===\n");

    // Pick discrete AMD/NVIDIA adapter
    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        printf("CreateDXGIFactory1 failed\n"); return 1;
    }
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 desc = {};
        adapter->GetDesc1(&desc);
        if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            wprintf(L"Selected Adapter: %ls (Vendor=0x%04X Device=0x%04X VRAM=%llu MB)\n",
                desc.Description, desc.VendorId, desc.DeviceId, (unsigned long long)(desc.DedicatedVideoMemory >> 20));
            break;
        }
        adapter.Reset();
    }
    if (!adapter) { printf("No hardware adapter found\n"); return 1; }

    // Create DX11 device
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
    ComPtr<ID3D11Device> dev11;
    ComPtr<ID3D11DeviceContext> ctx11;
    HRESULT hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev11, nullptr, &ctx11);
    if (FAILED(hr)) { printf("D3D11CreateDevice failed: 0x%08X\n", (unsigned)hr); return 1; }

    ComPtr<ID3D11Device5> dev11_5;
    ComPtr<ID3D11DeviceContext4> ctx11_4;
    if (FAILED(dev11.As(&dev11_5)) || FAILED(ctx11.As(&ctx11_4))) {
        printf("ID3D11Device5/Context4 not available\n"); return 1;
    }

    // Create DX12 device on same adapter
    ComPtr<ID3D12Device> dev12;
    hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev12));
    if (FAILED(hr)) { printf("D3D12CreateDevice failed: 0x%08X\n", (unsigned)hr); return 1; }

    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmd12;
    ComPtr<ID3D12Fence> fence12;
    ComPtr<ID3D11Fence> fence11;
    if (FAILED(dev12->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) ||
        FAILED(dev12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(dev12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cmd12))) ||
        FAILED(cmd12->Close()) ||
        FAILED(dev12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence12)))) {
        printf("DX12 init failed\n"); return 1;
    }
    HANDLE hFence = nullptr;
    if (FAILED(dev12->CreateSharedHandle(fence12.Get(), nullptr, GENERIC_ALL, nullptr, &hFence))) {
        printf("CreateSharedHandle(fence) failed\n"); return 1;
    }
    hr = dev11_5->OpenSharedFence(hFence, IID_PPV_ARGS(&fence11));
    CloseHandle(hFence);
    if (FAILED(hr)) { printf("OpenSharedFence failed: 0x%08X\n", (unsigned)hr); return 1; }
    HANDLE hEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    // Load FFX DLLs from exe directory
    HMODULE hUpscaler = LoadLibraryW(L"amd_fidelityfx_upscaler_dx12.dll");
    HMODULE hLoader = LoadLibraryW(L"amd_fidelityfx_loader_dx12.dll");
    if (!hUpscaler || !hLoader) {
        printf("Failed to load FFX DLLs (upscaler=%p loader=%p err=%lu)\n", hUpscaler, hLoader, GetLastError());
        return 1;
    }
    auto pCreate = (PfnFfxCreateContext)GetProcAddress(hLoader, "ffxCreateContext");
    auto pDestroy = (PfnFfxDestroyContext)GetProcAddress(hLoader, "ffxDestroyContext");
    auto pQuery = (PfnFfxQuery)GetProcAddress(hLoader, "ffxQuery");
    auto pDispatch = (PfnFfxDispatch)GetProcAddress(hLoader, "ffxDispatch");

    // Query available versions
    uint64_t vcount = 0;
    ffxQueryDescGetVersions vdesc = {};
    vdesc.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    vdesc.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    vdesc.device = dev12.Get();
    vdesc.outputCount = &vcount;
    ffxReturnCode_t rc = pQuery(nullptr, &vdesc.header);
    printf("ffxQuery(GET_VERSIONS) rc=%u count=%llu\n", rc, (unsigned long long)vcount);
    std::vector<uint64_t> vids(vcount);
    std::vector<const char*> vnames(vcount);
    if (vcount > 0) {
        vdesc.versionIds = vids.data();
        vdesc.versionNames = vnames.data();
        pQuery(nullptr, &vdesc.header);
        for (uint64_t i = 0; i < vcount; ++i) {
            printf("  Version[%llu]: id=0x%llx name=%s\n", (unsigned long long)i, (unsigned long long)vids[i], vnames[i] ? vnames[i] : "(null)");
        }
    }

    // Test resolutions: 320x180, 640x360, 1280x720, 1920x1080 (all 1:1 Native AA / DLAA)
    UINT testRes[][2] = { {320, 180}, {640, 360}, {1280, 720}, {1920, 1080} };
    UINT64 fenceVal = 0;

    for (auto& r : testRes) {
        UINT w = r[0], h = r[1];
        printf("\n--- Testing Native AA (DLAA) %ux%u -> %ux%u ---\n", w, h, w, h);

        ffxCreateContextDescUpscale cdesc = {};
        cdesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        cdesc.maxRenderSize = { w, h };
        cdesc.maxUpscaleSize = { w, h };
        cdesc.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_DEPTH_INFINITE;
        cdesc.fpMessage = FfxMsg;

        ffxCreateBackendDX12Desc bdesc = {};
        bdesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        bdesc.device = dev12.Get();
        cdesc.header.pNext = &bdesc.header;

        ffxContext ffxCtx = nullptr;
        rc = pCreate(&ffxCtx, &cdesc.header, nullptr);
        if (rc != FFX_API_RETURN_OK) {
            printf("  ffxCreateContext FAILED rc=%u\n", rc);
            continue;
        }
        ffxQueryGetProviderVersion pv = {};
        pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        pQuery(&ffxCtx, &pv.header);

        int32_t phases = 0;
        ffxQueryDescUpscaleGetJitterPhaseCount jp = {};
        jp.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
        jp.renderWidth = w; jp.displayWidth = w; jp.pOutPhaseCount = &phases;
        pQuery(&ffxCtx, &jp.header);

        printf("  Created OK! Provider=%s (id=0x%llx) JitterPhases=%d\n",
            pv.versionName ? pv.versionName : "(null)", (unsigned long long)pv.versionId, phases);

        SharedTex color, depth, mv, output;
        if (!MakeShared(dev11.Get(), dev12.Get(), w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, false, color) ||
            !MakeShared(dev11.Get(), dev12.Get(), w, h, DXGI_FORMAT_R32_FLOAT, false, depth) ||
            !MakeShared(dev11.Get(), dev12.Get(), w, h, DXGI_FORMAT_R16G16_FLOAT, false, mv) ||
            !MakeShared(dev11.Get(), dev12.Get(), w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, true, output)) {
            pDestroy(&ffxCtx, nullptr);
            continue;
        }

        // Fill color with simple pattern via UpdateSubresource (half-float 0x3C00 = 1.0)
        std::vector<uint16_t> colorData(w * h * 4, 0x3C00);
        std::vector<float> depthData(w * h, 0.5f);
        std::vector<uint16_t> mvData(w * h * 2, 0);
        ctx11->UpdateSubresource(color.d11.Get(), 0, nullptr, colorData.data(), w * 8, 0);
        ctx11->UpdateSubresource(depth.d11.Get(), 0, nullptr, depthData.data(), w * 4, 0);
        ctx11->UpdateSubresource(mv.d11.Get(), 0, nullptr, mvData.data(), w * 4, 0);

        // Sync DX11 -> DX12
        ctx11_4->Signal(fence11.Get(), ++fenceVal);
        ctx11->Flush();

        alloc->Reset();
        cmd12->Reset(alloc.Get(), nullptr);

        D3D12_RESOURCE_BARRIER b[4] = {};
        ID3D12Resource* resArr[4] = { color.d12.Get(), depth.d12.Get(), mv.d12.Get(), output.d12.Get() };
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
        dd.commandList = cmd12.Get();
        dd.color = ffxApiGetResourceDX12(color.d12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
        dd.depth = ffxApiGetResourceDX12(depth.d12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
        dd.motionVectors = ffxApiGetResourceDX12(mv.d12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
        dd.output = ffxApiGetResourceDX12(output.d12.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
        dd.jitterOffset = { 0.0f, 0.0f };
        dd.motionVectorScale = { -(float)w, -(float)h };
        dd.renderSize = { w, h };
        dd.upscaleSize = { w, h };
        dd.enableSharpening = false;
        dd.frameTimeDelta = 16.666f;
        dd.preExposure = 1.0f;
        dd.reset = true;
        dd.cameraNear = 1000.0f;
        dd.cameraFar = 0.1f;
        dd.cameraFovAngleVertical = 1.0f;
        dd.viewSpaceToMetersFactor = 1.0f;

        rc = pDispatch(&ffxCtx, &dd.header);
        printf("  ffxDispatch rc=%u\n", rc);

        for (int i = 0; i < 4; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
        cmd12->ResourceBarrier(4, b);
        cmd12->Close();

        queue->Wait(fence12.Get(), fenceVal);
        ID3D12CommandList* lists[] = { cmd12.Get() };
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence12.Get(), ++fenceVal);
        ctx11_4->Wait(fence11.Get(), fenceVal);

        // Wait on CPU to inspect result
        fence12->SetEventOnCompletion(fenceVal, hEvt);
        WaitForSingleObject(hEvt, 3000);

        // Readback one pixel from output
        D3D11_TEXTURE2D_DESC sd = {};
        sd.Width = w; sd.Height = h; sd.MipLevels = 1; sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        dev11->CreateTexture2D(&sd, nullptr, &staging);
        ctx11->CopyResource(staging.Get(), output.d11.Get());
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        if (SUCCEEDED(ctx11->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            const uint16_t* p = (const uint16_t*)((const uint8_t*)mapped.pData + (h/2) * mapped.RowPitch + (w/2) * 8);
            printf("  Center pixel (f16 hex): R=0x%04X G=0x%04X B=0x%04X A=0x%04X (expected ~0x3C00=1.0)\n", p[0], p[1], p[2], p[3]);
            ctx11->Unmap(staging.Get(), 0);
        }

        pDestroy(&ffxCtx, nullptr);
    }

    CloseHandle(hEvt);
    printf("\n=== Probe complete ===\n");
    return 0;
}
