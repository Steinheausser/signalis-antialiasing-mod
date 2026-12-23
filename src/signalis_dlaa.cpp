#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#define IMGUI_DISABLE_INCLUDE_IMCONFIG_H
#define ImTextureID ImU64
#include "imgui.h"
#include "reshade.hpp"

#include "sr_common.h"
#include "fsr4_backend.h"
#include "dlss_backend.h"
#include "il2cpp_bridge.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace SignalisDLAA {

// ---- Logging ----
static std::mutex g_logMtx;
static FILE* g_testLog = nullptr;

static void WriteLog(reshade::log::level lvl, const char* prefix, const char* fmt, va_list ap) {
    char buf[1024];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    std::string full = std::string("[SIGNALIS-DLAA] ") + prefix + buf;
    reshade::log::message(lvl, full.c_str());
    std::lock_guard<std::mutex> lk(g_logMtx);
    if (g_testLog) {
        fprintf(g_testLog, "%s\n", full.c_str());
        fflush(g_testLog);
    }
}

void LogInfo(const char* fmt, ...) { va_list ap; va_start(ap, fmt); WriteLog(reshade::log::level::info, "", fmt, ap); va_end(ap); }
void LogWarn(const char* fmt, ...) { va_list ap; va_start(ap, fmt); WriteLog(reshade::log::level::warning, "WARN: ", fmt, ap); va_end(ap); }
void LogError(const char* fmt, ...) { va_list ap; va_start(ap, fmt); WriteLog(reshade::log::level::error, "ERROR: ", fmt, ap); va_end(ap); }

namespace {

constexpr const char* kCfgSection = "signalis-dlaa";
constexpr UINT WM_SIGNALIS_DLAA_TICK = WM_APP + 0x55;
constexpr UINT WM_SIGNALIS_DLAA_LOADSCENE = WM_APP + 0x56;

// ---- User Configuration ----
struct Config {
    bool enabled = true;
    BackendType backend = BackendType::Auto;
    bool linearizeLdr = true;     // Linearize R8G8B8A8 UNORM -> FP16 HDR for physically accurate FSR4/DLSS
    float sharpness = -0.05f;     // < 0 = off (preserves crisp pixel art without ringing)
    float jitterScale = 1.0f;
    int dlssPreset = 0;           // 0 = Default, 5 = E, 10 = J, 11 = K
    // Empirical calibration signs (MainScreen RT is Y-inverted in DX11; MotionVectorFillCS outputs exact pixels prevPx-currPx!)
    float projJitterSignX = -1.0f; // Unity m02 shift sign
    float projJitterSignY = -1.0f; // Unity m12 shift sign (Y-inverted RenderTexture)
    float dispatchJitterSignX = 1.0f;
    float dispatchJitterSignY = 1.0f;
    float mvSignX = 1.0f;          // MotionVectorFillCS already outputs (prevPx - currPx) -> scale = +1
    float mvSignY = 1.0f;          // MotionVectorFillCS already outputs (prevPx - currPx) -> scale = +1
    int jitterLagFrames = 0;
    bool hdrTargets = true;       // Promote the 8-bit/UNORM scene chain to FP16 (needs a restart)
    float hdrBoost = 12.0f;       // Peak highlight gain on the 3D scene, 1 = off
    float hdrBoostStart = 0.55f;  // Gamma-encoded brightness where the boost begins
};

static Config g_cfg;
static HMODULE g_hModule = nullptr;
static std::wstring g_moduleDir;

// ---- Per-Device Backends (avoids Unity's secondary video D3D11 device colliding with the main render device!) ----
struct HdrBoost {
    ComPtr<ID3D11ComputeShader> cs, csCover; ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11Texture2D> cover; ComPtr<ID3D11UnorderedAccessView> coverUav;
    ComPtr<ID3D11Texture2D> in, out; ComPtr<ID3D11ShaderResourceView> srv; ComPtr<ID3D11UnorderedAccessView> uav;
    ComPtr<ID3D11Texture2D> pre; ComPtr<ID3D11ShaderResourceView> preSrv;
    ID3D11Texture2D* preScene = nullptr; // scene that `pre` was copied from this frame, identity only
    UINT w = 0, h = 0; bool failed = false; uint64_t runs = 0;
};

struct __declspec(uuid("A41B6F91-7C34-4B7E-9A15-5E8C31C0D4A2")) DeviceState {
    HdrBoost hdr;
    ID3D11Texture2D* hdrScene = nullptr; // identity only, valid within a frame
    UINT hdrDepthW = 0, hdrDepthH = 0;
    std::mutex mtx;
    bool initialized = false;
    ID3D11Device* d3dDev = nullptr;
    std::unique_ptr<FSRBackend> fsr4;
    std::unique_ptr<FSRBackend> fsr3;
    std::unique_ptr<DLSSBackend> dlss;
};

static DeviceState* g_primaryDeviceState = nullptr;

static void EnsureBackendsInit(DeviceState& ds, ID3D11Device* d3dDev) {
    if (ds.initialized) return;
    ds.d3dDev = d3dDev;
    ComPtr<IDXGIDevice> dxgiDev;
    ComPtr<IDXGIAdapter> adapter;
    if (SUCCEEDED(d3dDev->QueryInterface(IID_PPV_ARGS(&dxgiDev))))
        dxgiDev->GetAdapter(&adapter);

    ds.fsr4 = std::make_unique<FSRBackend>(true);
    ds.fsr4->Init(d3dDev, adapter.Get(), g_moduleDir.c_str());

    ds.fsr3 = std::make_unique<FSRBackend>(false);
    ds.fsr3->Init(d3dDev, adapter.Get(), g_moduleDir.c_str());

    ds.dlss = std::make_unique<DLSSBackend>();
    ds.dlss->Init(d3dDev, adapter.Get(), g_moduleDir.c_str());

    ds.initialized = true;
    g_primaryDeviceState = &ds;
    LogInfo("Backends ready on D3D11 device %p: FSR4=%d (%s), DLSS=%d (%s), FSR3=%d (%s)",
        d3dDev,
        (int)ds.fsr4->IsSupported(), ds.fsr4->ProviderVersion().c_str(),
        (int)ds.dlss->IsSupported(), ds.dlss->ProviderVersion().c_str(),
        (int)ds.fsr3->IsSupported(), ds.fsr3->ProviderVersion().c_str());
}

// ---- Main-Thread / Render-Thread Sync ----
static IL2CPPBridge g_il2cpp;
static HWND g_gameHwnd = nullptr;
static WNDPROC g_origWndProc = nullptr;
static std::mutex g_camMtx;
static CameraFrameInfo g_camHistory[4] = {};
static uint64_t g_camHistoryCount = 0;

// ---- Per-Frame DX11 Tracking ----
struct FrameTracker {
    ID3D11Texture2D* lastSceneColor = nullptr;
    ID3D11Texture2D* lastSceneDepth = nullptr;
    ID3D11Texture2D* pendingColor = nullptr;
    ID3D11Texture2D* pendingDepth = nullptr;
    ID3D11Texture2D* pendingMV = nullptr;
    UINT pendingW = 0;
    UINT pendingH = 0;
    bool dlaaPending = false;
    bool dlaaRanThisFrame = false;
    uint64_t totalDlaaFrames = 0;
    std::chrono::steady_clock::time_point lastPresentTime = std::chrono::steady_clock::now();
    float lastFrameMs = 16.666f;
    std::string activeBackendName = "None";
    std::string activeProviderVer;
    std::string activeCameraName;
    uint32_t activeW = 0, activeH = 0;
};
static FrameTracker g_ft;

// ---- Env-gated automated off-screen test state ----
struct TestState {
    bool active = false;
    std::string sceneName;
    std::string captureDir = "C:\\Users\\tanak\\source\\repos\\signalis-dlaa\\captures";
    std::string tag = "run";
    uint64_t frame = 0;
    uint64_t maxFrames = 320;
    bool moveCamera = false;
    bool dumpBeforeAfter = false;
    bool computeRms = false;
    std::vector<uint8_t> prevOutputRgb;
    std::vector<uint8_t> currOutputRgb;
    std::vector<uint8_t> prevBeforeRgb;
    double beforeRmsSum = 0.0;
    int beforeRmsCount = 0;
    double rmsSum = 0.0;
    int rmsCount = 0;
    bool savedBefore = false;
    bool savedAfter = false;
    bool savedSwapchain = false;
    bool savedMV = false;
    bool savedDepth = false;
    bool printedMvStats = false;
    bool printedDepthStats = false;
};
static TestState g_test;

// ---- Helpers ----
static ISRBackend* SelectBackend(DeviceState* ds) {
    if (!ds || !ds->initialized || !g_cfg.enabled || g_cfg.backend == BackendType::Off) return nullptr;
    auto pick = [](ISRBackend* b) -> ISRBackend* { return (b && b->IsSupported()) ? b : nullptr; };
    switch (g_cfg.backend) {
    case BackendType::FSR4: return pick(ds->fsr4.get());
    case BackendType::DLSS: return pick(ds->dlss.get());
    case BackendType::FSR3: return pick(ds->fsr3.get());
    case BackendType::Auto:
    default:
        if (auto* b = pick(ds->fsr4.get())) return b;
        if (auto* b = pick(ds->dlss.get())) return b;
        if (auto* b = pick(ds->fsr3.get())) return b;
        return nullptr;
    }
}

static void LoadConfig(reshade::api::effect_runtime* rt) {
    reshade::get_config_value(rt, kCfgSection, "Enabled", g_cfg.enabled);
    int b = (int)g_cfg.backend;
    reshade::get_config_value(rt, kCfgSection, "Backend", b);
    g_cfg.backend = (BackendType)std::clamp(b, 0, 4);
    reshade::get_config_value(rt, kCfgSection, "LinearizeLDR", g_cfg.linearizeLdr);
    reshade::get_config_value(rt, kCfgSection, "Sharpness", g_cfg.sharpness);
    reshade::get_config_value(rt, kCfgSection, "JitterScale", g_cfg.jitterScale);
    reshade::get_config_value(rt, kCfgSection, "DLSSPreset", g_cfg.dlssPreset);
    reshade::get_config_value(rt, kCfgSection, "HDRTargets", g_cfg.hdrTargets);
    reshade::get_config_value(rt, kCfgSection, "HDRBoost", g_cfg.hdrBoost);
    reshade::get_config_value(rt, kCfgSection, "HDRBoostStart", g_cfg.hdrBoostStart);
}

static void SaveConfig(reshade::api::effect_runtime* rt) {
    reshade::set_config_value(rt, kCfgSection, "Enabled", g_cfg.enabled);
    reshade::set_config_value(rt, kCfgSection, "Backend", (int)g_cfg.backend);
    reshade::set_config_value(rt, kCfgSection, "LinearizeLDR", g_cfg.linearizeLdr);
    reshade::set_config_value(rt, kCfgSection, "Sharpness", g_cfg.sharpness);
    reshade::set_config_value(rt, kCfgSection, "JitterScale", g_cfg.jitterScale);
    reshade::set_config_value(rt, kCfgSection, "DLSSPreset", g_cfg.dlssPreset);
    reshade::set_config_value(rt, kCfgSection, "HDRTargets", g_cfg.hdrTargets);
    reshade::set_config_value(rt, kCfgSection, "HDRBoost", g_cfg.hdrBoost);
    reshade::set_config_value(rt, kCfgSection, "HDRBoostStart", g_cfg.hdrBoostStart);
}

static float HalfToFloat(uint16_t h) {
    uint32_t s = (h & 0x8000u) << 16;
    uint32_t e = (h >> 10) & 0x1Fu;
    uint32_t m = h & 0x3FFu;
    uint32_t out;
    if (e == 0) {
        if (m == 0) out = s;
        else { e = 1; while ((m & 0x400u) == 0) { m <<= 1; e--; } m &= 0x3FFu; out = s | ((e + 112) << 23) | (m << 13); }
    } else if (e == 31) out = s | 0x7F800000u | (m << 13);
    else out = s | ((e + 112) << 23) | (m << 13);
    float f; memcpy(&f, &out, 4); return f;
}

static bool ReadbackRGB(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, std::vector<uint8_t>& outRgb, UINT& outW, UINT& outH) {
    D3D11_TEXTURE2D_DESC d = {};
    tex->GetDesc(&d);
    if (d.SampleDesc.Count > 1 || d.Width == 0 || d.Height == 0) return false;
    D3D11_TEXTURE2D_DESC sd = d;
    sd.MipLevels = 1; sd.ArraySize = 1; sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> stg;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, &stg))) return false;
    ctx->CopySubresourceRegion(stg.Get(), 0, 0, 0, 0, tex, 0, nullptr);
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (FAILED(ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;

    outW = d.Width; outH = d.Height;
    outRgb.resize(d.Width * d.Height * 3);
    for (UINT y = 0; y < d.Height; ++y) {
        const uint8_t* row = (const uint8_t*)m.pData + y * m.RowPitch;
        for (UINT x = 0; x < d.Width; ++x) {
            uint8_t* dst = &outRgb[(y * d.Width + x) * 3];
            if (d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || d.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS) {
                dst[0] = row[x * 4 + 0]; dst[1] = row[x * 4 + 1]; dst[2] = row[x * 4 + 2];
            } else if (d.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
                uint32_t v = *(const uint32_t*)(row + x * 4);
                dst[0] = (uint8_t)(((v >> 0) & 0x3FF) * 255 / 1023);
                dst[1] = (uint8_t)(((v >> 10) & 0x3FF) * 255 / 1023);
                dst[2] = (uint8_t)(((v >> 20) & 0x3FF) * 255 / 1023);
            } else if (d.Format == DXGI_FORMAT_R16G16_TYPELESS || d.Format == DXGI_FORMAT_R16G16_FLOAT) {
                const uint16_t* p = (const uint16_t*)(row + x * 4);
                float vx = HalfToFloat(p[0]) * 40.0f + 0.5f;
                float vy = HalfToFloat(p[1]) * 40.0f + 0.5f;
                dst[0] = (uint8_t)(std::clamp(vx, 0.0f, 1.0f) * 255.0f);
                dst[1] = (uint8_t)(std::clamp(vy, 0.0f, 1.0f) * 255.0f);
                dst[2] = 128;
            } else if (d.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS) {
                // Scene target promoted to FP16 (upgrade.inl): still gamma-encoded, 1.0 = paper white
                const uint16_t* p = (const uint16_t*)(row + x * 8);
                for (int c = 0; c < 3; ++c) dst[c] = (uint8_t)(std::clamp(HalfToFloat(p[c]), 0.0f, 1.0f) * 255.0f + 0.5f);
            } else if (d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                const uint16_t* p = (const uint16_t*)(row + x * 8);
                auto to8 = [](float f) -> uint8_t {
                    f = std::clamp(f, 0.0f, 1.0f);
                    return (uint8_t)(powf(f, 1.0f / 2.2f) * 255.0f + 0.5f);
                };
                dst[0] = to8(HalfToFloat(p[0])); dst[1] = to8(HalfToFloat(p[1])); dst[2] = to8(HalfToFloat(p[2]));
            }
        }
    }
    ctx->Unmap(stg.Get(), 0);
    return true;
}

static void InspectDepthStats(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* depthTex, const std::string& pngPath) {
    D3D11_TEXTURE2D_DESC d = {};
    depthTex->GetDesc(&d);
    D3D11_TEXTURE2D_DESC sd = d;
    sd.MipLevels = 1; sd.ArraySize = 1; sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> stg;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, &stg))) return;
    ctx->CopySubresourceRegion(stg.Get(), 0, 0, 0, 0, depthTex, 0, nullptr);
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (FAILED(ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &m))) return;

    float minD = 1e9f, maxD = -1e9f;
    double sumD = 0;
    int nonZero = 0, nonOne = 0, total = (int)(d.Width * d.Height);
    std::vector<uint8_t> rgb(d.Width * d.Height * 3, 0);
    // R32G8X24_TYPELESS is 8 bytes/pixel (float32 depth + uint8 stencil + 3 pad)
    int bpp = (d.Format == DXGI_FORMAT_R32G8X24_TYPELESS || d.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) ? 8 : 4;
    for (UINT y = 0; y < d.Height; ++y) {
        const uint8_t* row = (const uint8_t*)m.pData + y * m.RowPitch;
        for (UINT x = 0; x < d.Width; ++x) {
            float z = 0.0f;
            if (bpp == 8 || d.Format == DXGI_FORMAT_R32_TYPELESS || d.Format == DXGI_FORMAT_D32_FLOAT || d.Format == DXGI_FORMAT_R32_FLOAT) {
                z = *(const float*)(row + x * bpp);
            } else {
                uint32_t v = *(const uint32_t*)(row + x * 4);
                z = (float)(v & 0xFFFFFF) / 16777215.0f;
            }
            if (z < minD) minD = z;
            if (z > maxD) maxD = z;
            sumD += z;
            if (z > 1e-6f) nonZero++;
            if (z < 0.999999f) nonOne++;
            uint8_t g = (uint8_t)(std::clamp(powf(std::max(0.0f, z), 0.35f), 0.0f, 1.0f) * 255.0f);
            uint8_t* dst = &rgb[(y * d.Width + x) * 3];
            dst[0] = dst[1] = dst[2] = g;
        }
    }
    ctx->Unmap(stg.Get(), 0);
    stbi_write_png(pngPath.c_str(), (int)d.Width, (int)d.Height, 3, rgb.data(), (int)(d.Width * 3));
    LogInfo("TEST DEPTH stats (%ux%u fmt=%d): min=%.6f max=%.6f mean=%.6f nonZero=%d/%d nonOne=%d/%d",
        d.Width, d.Height, (int)d.Format, minD, maxD, total ? sumD / total : 0.0, nonZero, total, nonOne, total);
}

static void InspectMVStats(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* mvTex) {
    D3D11_TEXTURE2D_DESC d = {};
    mvTex->GetDesc(&d);
    D3D11_TEXTURE2D_DESC sd = d;
    sd.MipLevels = 1; sd.ArraySize = 1; sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> stg;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, &stg))) return;
    ctx->CopySubresourceRegion(stg.Get(), 0, 0, 0, 0, mvTex, 0, nullptr);
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (FAILED(ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &m))) return;

    double sumX = 0, sumY = 0;
    float minX = 1e9f, maxX = -1e9f, minY = 1e9f, maxY = -1e9f;
    int nonZero = 0;
    // Sample central 50% region (avoids black bars at top/bottom)
    UINT x0 = d.Width / 4, x1 = d.Width * 3 / 4;
    UINT y0 = d.Height / 4, y1 = d.Height * 3 / 4;
    int cnt = 0;
    for (UINT y = y0; y < y1; ++y) {
        const uint8_t* row = (const uint8_t*)m.pData + y * m.RowPitch;
        for (UINT x = x0; x < x1; ++x) {
            const uint16_t* p = (const uint16_t*)(row + x * 4);
            float vx = HalfToFloat(p[0]);
            float vy = HalfToFloat(p[1]);
            if (std::isfinite(vx) && std::isfinite(vy)) {
                sumX += vx; sumY += vy;
                minX = std::min(minX, vx); maxX = std::max(maxX, vx);
                minY = std::min(minY, vy); maxY = std::max(maxY, vy);
                if (fabsf(vx) > 1e-6f || fabsf(vy) > 1e-6f) nonZero++;
                cnt++;
            }
        }
    }
    ctx->Unmap(stg.Get(), 0);
    LogInfo("TEST MV stats (center %d px): mean=(%.6f, %.6f) rangeX=[%.6f, %.6f] rangeY=[%.6f, %.6f] nonZero=%d",
        cnt, cnt ? sumX / cnt : 0.0, cnt ? sumY / cnt : 0.0, minX, maxX, minY, maxY, nonZero);
}

// ---- Main-Thread WndProc Hook ----
static LRESULT CALLBACK SubclassWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_SIGNALIS_DLAA_TICK) {
        ISRBackend* active = SelectBackend(g_primaryDeviceState);
        int phases = active ? active->GetJitterPhaseCount() : 8;
        bool wantDlaa = g_cfg.enabled && g_cfg.backend != BackendType::Off;

        if (g_test.active && g_test.moveCamera && g_test.frame >= 240 && g_test.frame <= 300) {
            // Smooth +X and +Y camera pan to empirically verify motion vector signs & temporal stability in motion!
            g_il2cpp.ApplyTestCameraMotion(0.012f, 0.004f, 0.0f);
        }

        CameraFrameInfo ci = g_il2cpp.UpdateMainThread(wantDlaa, phases, g_cfg.jitterScale, g_cfg.projJitterSignX, g_cfg.projJitterSignY);
        {
            std::lock_guard<std::mutex> lk(g_camMtx);
            g_camHistory[g_camHistoryCount & 3] = ci;
            g_camHistoryCount++;
        }
        return 0;
    }
    if (msg == WM_SIGNALIS_DLAA_LOADSCENE) {
        if (!g_test.sceneName.empty()) {
            g_il2cpp.RequestLoadScene(g_test.sceneName.c_str());
        }
        return 0;
    }
    return CallWindowProcW(g_origWndProc, hwnd, msg, wParam, lParam);
}

// ---- DX11 State Backup & Restore ----
struct D3D11StateGuard {
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    ID3D11ComputeShader* cs = nullptr;
    ID3D11Buffer* csCbs[2] = {};
    ID3D11ShaderResourceView* csSrvs[4] = {};
    ID3D11UnorderedAccessView* csUavs[4] = {};
    ID3D11ShaderResourceView* psSrvs[8] = {};

    explicit D3D11StateGuard(ID3D11DeviceContext* c) : ctx(c) {
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
        ctx->CSGetShader(&cs, nullptr, nullptr);
        ctx->CSGetConstantBuffers(0, 2, csCbs);
        ctx->CSGetShaderResources(0, 4, csSrvs);
        ctx->CSGetUnorderedAccessViews(0, 4, csUavs);
        ctx->PSGetShaderResources(0, 8, psSrvs);
    }

    ~D3D11StateGuard() {
        ID3D11ShaderResourceView* nullSrvs[4] = {};
        ID3D11UnorderedAccessView* nullUavs[4] = {};
        ctx->CSSetShaderResources(0, 4, nullSrvs);
        ctx->CSSetUnorderedAccessViews(0, 4, nullUavs, nullptr);
        ctx->CSSetShader(cs, nullptr, 0);
        ctx->CSSetConstantBuffers(0, 2, csCbs);
        ctx->CSSetShaderResources(0, 4, csSrvs);
        ctx->CSSetUnorderedAccessViews(0, 4, csUavs, nullptr);
        ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
        ctx->PSSetShaderResources(0, 8, psSrvs);

        for (auto*& p : rtvs) if (p) { p->Release(); p = nullptr; }
        if (dsv) { dsv->Release(); dsv = nullptr; }
        if (cs) { cs->Release(); cs = nullptr; }
        for (auto*& p : csCbs) if (p) { p->Release(); p = nullptr; }
        for (auto*& p : csSrvs) if (p) { p->Release(); p = nullptr; }
        for (auto*& p : csUavs) if (p) { p->Release(); p = nullptr; }
        for (auto*& p : psSrvs) if (p) { p->Release(); p = nullptr; }
    }
};

static void SaveSceneBeforeAA(DeviceState& ds, ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex);

// ---- Execute Super Resolution DLAA ----
static void RunDLAA(DeviceState& ds, ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    std::lock_guard<std::mutex> srLk(ds.mtx);
    EnsureBackendsInit(ds, dev);
    ISRBackend* backend = SelectBackend(&ds);
    if (!backend) return;

    CameraFrameInfo ci = {};
    {
        std::lock_guard<std::mutex> lk(g_camMtx);
        if (g_camHistoryCount == 0) return;
        uint64_t idx = (g_camHistoryCount - 1 >= (uint64_t)g_cfg.jitterLagFrames)
            ? (g_camHistoryCount - 1 - (uint64_t)g_cfg.jitterLagFrames)
            : (g_camHistoryCount - 1);
        ci = g_camHistory[idx & 3];
    }
    if (!ci.valid) return;

    ID3D11Texture2D* colorTex = g_ft.pendingColor;
    ID3D11Texture2D* depthTex = g_ft.pendingDepth;
    ID3D11Texture2D* mvTex = g_ft.pendingMV;
    if (!colorTex || !depthTex || !mvTex) return;

    D3D11_TEXTURE2D_DESC cd = {};
    colorTex->GetDesc(&cd);
    if (cd.SampleDesc.Count > 1 || cd.Width != g_ft.pendingW || cd.Height != g_ft.pendingH) return;

    D3D11StateGuard guard(ctx);

    // Unbind PS SRVs & RTVs/DSV cleanly before running CS / CopyResource / FSR4 / DLSS
    ID3D11ShaderResourceView* nullPsSrvs[8] = {};
    ctx->PSSetShaderResources(0, 8, nullPsSrvs);
    ctx->OMSetRenderTargets(0, nullptr, nullptr);

    if (g_test.active && g_test.computeRms && g_test.frame >= 260 && g_test.frame <= 285) {
        std::vector<uint8_t> brgb; UINT w = 0, h = 0;
        if (ReadbackRGB(dev, ctx, colorTex, brgb, w, h)) {
            if (g_test.prevBeforeRgb.size() == brgb.size()) {
                double sq = 0.0;
                for (size_t i = 0; i < brgb.size(); ++i) {
                    double diff = (double)brgb[i] - (double)g_test.prevBeforeRgb[i];
                    sq += diff * diff;
                }
                g_test.beforeRmsSum += sqrt(sq / (double)brgb.size());
                g_test.beforeRmsCount++;
            }
            g_test.prevBeforeRgb = std::move(brgb);
        }
    }
    if (g_test.active && !g_test.printedDepthStats && g_test.frame == 275) {
        InspectDepthStats(dev, ctx, depthTex, g_test.captureDir + "\\" + g_test.tag + "_depth_640x360.png");
        g_test.printedDepthStats = true;
    }
    if (g_test.active && g_test.dumpBeforeAfter && !g_test.savedBefore && g_test.frame == 280) {
        std::vector<uint8_t> rgb; UINT w = 0, h = 0;
        if (ReadbackRGB(dev, ctx, colorTex, rgb, w, h)) {
            std::string p = g_test.captureDir + "\\" + g_test.tag + "_before_640x360.png";
            stbi_write_png(p.c_str(), (int)w, (int)h, 3, rgb.data(), (int)(w * 3));
            g_test.savedBefore = true;
            LogInfo("TEST saved %s", p.c_str());
        }
    }

    bool isFloat = (cd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || cd.Format == DXGI_FORMAT_R11G11B10_FLOAT || cd.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS);
    SRSettings s = {};
    s.renderWidth = cd.Width;
    s.renderHeight = cd.Height;
    s.outputWidth = cd.Width;   // 1:1 Native AA (DLAA) -> preserves exact 640x360 pixel grid!
    s.outputHeight = cd.Height;
    s.hdr = isFloat || g_cfg.linearizeLdr;
    s.invertedDepth = true;     // Unity DX11 uses reversed-Z (1.0 near, 0.0 far)
    s.autoExposure = true;
    s.mvsJittered = false;      // Unity Internal-MotionVectors uses nonJitteredProjectionMatrix
    s.dlssPreset = g_cfg.dlssPreset;

    if (!backend->UpdateSettings(ctx, s)) return;

    SRDrawData dd = {};
    dd.colorIn = colorTex;
    dd.colorOut = colorTex;
    dd.depth = depthTex;
    dd.motionVectors = mvTex;
    dd.jitterX = ci.jitterX * g_cfg.dispatchJitterSignX;
    dd.jitterY = ci.jitterY * g_cfg.dispatchJitterSignY;
    dd.mvScaleX = (float)cd.Width * g_cfg.mvSignX;
    dd.mvScaleY = (float)cd.Height * g_cfg.mvSignY;
    dd.fovVertRad = ci.fovVertRad;
    dd.nearPlane = ci.nearPlane;
    dd.farPlane = ci.farPlane;
    dd.ortho = ci.ortho;
    dd.frameTimeMs = g_ft.lastFrameMs;
    dd.sharpness = g_cfg.sharpness;
    dd.reset = ci.reset;
    dd.hasReprojMat = ci.hasReprojMat;
    memcpy(dd.reprojMat, ci.reprojMat, sizeof(dd.reprojMat));

    SaveSceneBeforeAA(ds, dev, ctx, colorTex);
    if (backend->Draw(ctx, dd)) {
        g_ft.dlaaRanThisFrame = true;
        g_ft.totalDlaaFrames++;
        g_ft.activeBackendName = backend->Name();
        g_ft.activeProviderVer = backend->ProviderVersion();
        g_ft.activeCameraName = ci.cameraName;
        g_ft.activeW = cd.Width;
        g_ft.activeH = cd.Height;

        if (g_test.active && !g_test.printedMvStats && g_test.frame == 275) {
            if (auto* fmv = backend->DebugGetFilledMV()) {
                LogInfo("TEST Inspecting FILLED MV texture (hardware depth reprojection + Unity object MVs):");
                InspectMVStats(dev, ctx, fmv);
            }
            g_test.printedMvStats = true;
        }
        if (g_test.active && g_test.dumpBeforeAfter && !g_test.savedMV && g_test.frame == 280) {
            if (auto* fmv = backend->DebugGetFilledMV()) {
                std::vector<uint8_t> rgb; UINT w = 0, h = 0;
                if (ReadbackRGB(dev, ctx, fmv, rgb, w, h)) {
                    std::string p = g_test.captureDir + "\\" + g_test.tag + "_filled_mv_640x360.png";
                    stbi_write_png(p.c_str(), (int)w, (int)h, 3, rgb.data(), (int)(w * 3));
                    g_test.savedMV = true;
                }
            }
        }
        if (g_test.active && g_test.computeRms && g_test.frame >= 260 && g_test.frame <= 285) {
            UINT w = 0, h = 0;
            if (ReadbackRGB(dev, ctx, colorTex, g_test.currOutputRgb, w, h)) {
                if (g_test.prevOutputRgb.size() == g_test.currOutputRgb.size()) {
                    double sq = 0.0;
                    for (size_t i = 0; i < g_test.currOutputRgb.size(); ++i) {
                        double diff = (double)g_test.currOutputRgb[i] - (double)g_test.prevOutputRgb[i];
                        sq += diff * diff;
                    }
                    double rms = sqrt(sq / (double)g_test.currOutputRgb.size());
                    g_test.rmsSum += rms;
                    g_test.rmsCount++;
                }
                g_test.prevOutputRgb = g_test.currOutputRgb;
            }
        }
        if (g_test.active && g_test.dumpBeforeAfter && !g_test.savedAfter && g_test.frame == 280) {
            std::vector<uint8_t> rgb; UINT w = 0, h = 0;
            if (ReadbackRGB(dev, ctx, colorTex, rgb, w, h)) {
                std::string p = g_test.captureDir + "\\" + g_test.tag + "_after_640x360.png";
                stbi_write_png(p.c_str(), (int)w, (int)h, 3, rgb.data(), (int)(w * 3));
                g_test.savedAfter = true;
                LogInfo("TEST saved %s", p.c_str());
            }
        }
    }
}

// ---- ReShade Event Callbacks ----
static void OnInitDevice(reshade::api::device* device) {
    if (device->get_api() != reshade::api::device_api::d3d11) return;
    device->create_private_data<DeviceState>();
}

static void OnDestroyDevice(reshade::api::device* device) {
    if (device->get_api() != reshade::api::device_api::d3d11) return;
    if (auto* ds = device->get_private_data<DeviceState>()) {
        std::lock_guard<std::mutex> lk(ds->mtx);
        if (g_primaryDeviceState == ds) g_primaryDeviceState = nullptr;
        if (ds->fsr4) { ds->fsr4->Deinit(); ds->fsr4.reset(); }
        if (ds->fsr3) { ds->fsr3->Deinit(); ds->fsr3.reset(); }
        if (ds->dlss) { ds->dlss->Deinit(); ds->dlss.reset(); }
        ds->initialized = false;
    }
    device->destroy_private_data<DeviceState>();
}

static void OnInitEffectRuntime(reshade::api::effect_runtime* runtime) {
    LoadConfig(runtime);
    if (auto* dev = runtime->get_device(); dev && dev->get_api() == reshade::api::device_api::d3d11) {
        if (auto* ds = dev->get_private_data<DeviceState>()) {
            std::lock_guard<std::mutex> lk(ds->mtx);
            EnsureBackendsInit(*ds, reinterpret_cast<ID3D11Device*>(dev->get_native()));
        }
    }
}

#include "upgrade.inl"
#include "hdr_boost.inl"
static bool InspectDrawForDLAA(reshade::api::command_list* cmd_list) {
    if (!g_cfg.enabled || g_cfg.backend == BackendType::Off) return false;
    auto* rDev = cmd_list->get_device();
    if (!rDev || rDev->get_api() != reshade::api::device_api::d3d11) return false;
    auto* ds = rDev->get_private_data<DeviceState>();
    if (!ds) return false;

    auto* ctx = reinterpret_cast<ID3D11DeviceContext*>(cmd_list->get_native());
    auto* dev = reinterpret_cast<ID3D11Device*>(rDev->get_native());

    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11DepthStencilView> dsv;
    ctx->OMGetRenderTargets(1, &rtv, &dsv);

    ComPtr<ID3D11Texture2D> rtTex, dsTex;
    D3D11_TEXTURE2D_DESC rtd = {}, dsd = {};
    D3D11_RENDER_TARGET_VIEW_DESC rtvd = {};
    if (rtv) {
        rtv->GetDesc(&rtvd);
        ComPtr<ID3D11Resource> r;
        rtv->GetResource(&r);
        if (r && SUCCEEDED(r.As(&rtTex))) rtTex->GetDesc(&rtd);
    }
    if (dsv) {
        ComPtr<ID3D11Resource> r;
        dsv->GetResource(&r);
        if (r && SUCCEEDED(r.As(&dsTex))) dsTex->GetDesc(&dsd);
    }

    // Step 1: If DLAA is pending and we see the first post-process pass (DSV == null) reading pendingColor as SRV, run DLAA right BEFORE this draw!
    if (g_ft.dlaaPending && !dsTex && g_ft.pendingColor) {
        ID3D11ShaderResourceView* srvs[4] = {};
        ctx->PSGetShaderResources(0, 4, srvs);
        bool readsSceneColor = false;
        for (int i = 0; i < 4; ++i) {
            if (!srvs[i]) continue;
            ComPtr<ID3D11Resource> sr;
            srvs[i]->GetResource(&sr);
            if (sr.Get() == (ID3D11Resource*)g_ft.pendingColor) readsSceneColor = true;
            srvs[i]->Release();
        }
        if (readsSceneColor) {
            g_ft.dlaaPending = false;
            RunDLAA(*ds, dev, ctx);
            return false;
        }
    }

    // Step 2: Detect Unity's Internal-MotionVectors pass (RTV view == R16G16_FLOAT, matching DSV of 3D scene!)
    if (rtTex && dsTex &&
        (rtvd.Format == DXGI_FORMAT_R16G16_FLOAT || rtd.Format == DXGI_FORMAT_R16G16_FLOAT) &&
        rtd.Width == dsd.Width && rtd.Height == dsd.Height && rtd.Width >= 320 && rtd.Height >= 180) {
        // Match against the color RT that just rendered with this exact DSV
        if (g_ft.lastSceneColor && g_ft.lastSceneDepth == dsTex.Get()) {
            g_ft.pendingColor = g_ft.lastSceneColor;
            g_ft.pendingDepth = dsTex.Get();
            g_ft.pendingMV = rtTex.Get();
            g_ft.pendingW = rtd.Width;
            g_ft.pendingH = rtd.Height;
            g_ft.dlaaPending = true;
        }
        return false;
    }

    // Step 3: Track the 3D scene's color RT + DSV pair (color draw with valid matching-size DSV, not R16G16 MV)
    if (rtTex && dsTex &&
        rtd.Width == dsd.Width && rtd.Height == dsd.Height &&
        rtd.Width >= 320 && rtd.Height >= 180 &&
        rtvd.Format != DXGI_FORMAT_R16G16_FLOAT) {
        g_ft.lastSceneColor = rtTex.Get();
        g_ft.lastSceneDepth = dsTex.Get();
    }

    return false;
}

static bool OnDraw(reshade::api::command_list* cmd, uint32_t vn, uint32_t, uint32_t, uint32_t) {
    bool skip = InspectDrawForDLAA(cmd);
    InspectDrawForHdr(cmd);
    return skip;
}

static bool OnDrawIndexed(reshade::api::command_list* cmd, uint32_t vn, uint32_t, uint32_t, int32_t, uint32_t) {
    bool skip = InspectDrawForDLAA(cmd);
    InspectDrawForHdr(cmd);
    return skip;
}

static void OnPresent(reshade::api::command_queue*, reshade::api::swapchain* swapchain, const reshade::api::rect*, const reshade::api::rect*, uint32_t, const reshade::api::rect*) {
    auto now = std::chrono::steady_clock::now();
    float dtMs = std::chrono::duration<float, std::milli>(now - g_ft.lastPresentTime).count();
    g_ft.lastPresentTime = now;
    if (dtMs > 0.5f && dtMs < 500.0f) g_ft.lastFrameMs = dtMs;

    // Fallback: if a 3D camera had no OnRenderImage (no DSV==null post pass), still clear pending for next frame
    g_ft.dlaaPending = false;
    g_ft.lastSceneColor = nullptr;
    g_ft.lastSceneDepth = nullptr;
    if (auto* st = swapchain->get_device()->get_private_data<DeviceState>()) { st->hdrScene = nullptr; st->hdr.preScene = nullptr; st->hdrDepthW = st->hdrDepthH = 0; }

    // Hook HWND once for main-thread IL2CPP execution
    if (!g_gameHwnd) {
        auto* sc = reinterpret_cast<IDXGISwapChain*>(swapchain->get_native());
        DXGI_SWAP_CHAIN_DESC desc = {};
        if (sc && SUCCEEDED(sc->GetDesc(&desc)) && desc.OutputWindow) {
            g_gameHwnd = desc.OutputWindow;
            g_origWndProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(g_gameHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(SubclassWndProc)));
            LogInfo("Subclassed game HWND=%p for Unity main-thread camera bridge", g_gameHwnd);
        }
    }

    // Request Unity main thread to update next frame's 3D camera jitter & MotionVectors
    if (g_gameHwnd) {
        PostMessageW(g_gameHwnd, WM_SIGNALIS_DLAA_TICK, 0, 0);
    }

    // Env-gated off-screen test automation
    if (g_test.active) {
        uint64_t f = ++g_test.frame;
        if (f == 70 && !g_test.sceneName.empty() && g_gameHwnd) {
            PostMessageW(g_gameHwnd, WM_SIGNALIS_DLAA_LOADSCENE, 0, 0);
        }
        if (f == 282 && g_test.dumpBeforeAfter && !g_test.savedSwapchain) {
            auto* sc = reinterpret_cast<IDXGISwapChain*>(swapchain->get_native());
            auto* dev = reinterpret_cast<ID3D11Device*>(swapchain->get_device()->get_native());
            ComPtr<ID3D11DeviceContext> ctx;
            dev->GetImmediateContext(&ctx);
            ComPtr<ID3D11Texture2D> bb;
            if (sc && SUCCEEDED(sc->GetBuffer(0, IID_PPV_ARGS(&bb)))) {
                std::vector<uint8_t> rgb; UINT w = 0, h = 0;
                if (ReadbackRGB(dev, ctx.Get(), bb.Get(), rgb, w, h)) {
                    std::string p = g_test.captureDir + "\\" + g_test.tag + "_swapchain.png";
                    stbi_write_png(p.c_str(), (int)w, (int)h, 3, rgb.data(), (int)(w * 3));
                    g_test.savedSwapchain = true;
                    LogInfo("TEST saved swapchain %s (%ux%u)", p.c_str(), w, h);
                }
            }
        }
        if (f >= g_test.maxFrames) {
            double avgRms = g_test.rmsCount > 0 ? (g_test.rmsSum / g_test.rmsCount) : -1.0;
            double avgBeforeRms = g_test.beforeRmsCount > 0 ? (g_test.beforeRmsSum / g_test.beforeRmsCount) : -1.0;
            LogInfo("TEST COMPLETE [%s]: totalDlaaFrames=%llu backend=%s (%s) cam=%s %ux%u beforeRMS=%.4f afterRMS=%.4f (n=%d)",
                g_test.tag.c_str(), (unsigned long long)g_ft.totalDlaaFrames,
                g_ft.activeBackendName.c_str(), g_ft.activeProviderVer.c_str(),
                g_ft.activeCameraName.c_str(), g_ft.activeW, g_ft.activeH, avgBeforeRms, avgRms, g_test.rmsCount);
            if (g_testLog) { fflush(g_testLog); fclose(g_testLog); g_testLog = nullptr; }
            TerminateProcess(GetCurrentProcess(), 0);
        }
    }
}

// ---- ReShade Overlay Settings UI ----
static void OnDrawSettings(reshade::api::effect_runtime* runtime) {
    bool changed = false;

    ImGui::Text("SIGNALIS Native AA (DLAA) - Preserves 360p Pixel Art + RenoDX HDR");
    ImGui::Separator();

    changed |= ImGui::Checkbox("Enable DLAA", &g_cfg.enabled);

    const char* backends[] = { "Auto (FSR 4 -> DLSS -> FSR 3.1)", "FSR 4 (AMD FidelityFX)", "DLSS (NVIDIA NGX)", "FSR 3.1 (FidelityFX)", "Off" };
    int bIdx = (int)g_cfg.backend;
    if (ImGui::Combo("Upscaler Backend", &bIdx, backends, IM_ARRAYSIZE(backends))) {
        g_cfg.backend = (BackendType)bIdx;
        changed = true;
    }

    changed |= ImGui::Checkbox("Linearize LDR to FP16 HDR (Recommended)", &g_cfg.linearizeLdr);
    changed |= ImGui::SliderFloat("Jitter Scale", &g_cfg.jitterScale, 0.0f, 1.5f, "%.2f");
    changed |= ImGui::SliderFloat("RCAS Sharpness (<0 = Off)", &g_cfg.sharpness, -0.05f, 1.0f, "%.2f");

    ImGui::Separator();
    changed |= ImGui::Checkbox("Unclipped HDR scene (restart to apply)", &g_cfg.hdrTargets);
    changed |= ImGui::SliderFloat("HDR Highlight Boost (1 = Off)", &g_cfg.hdrBoost, 1.0f, 20.0f, "%.1f");
    changed |= ImGui::SliderFloat("HDR Boost Start", &g_cfg.hdrBoostStart, 0.2f, 0.9f, "%.2f");

    DeviceState* ds = g_primaryDeviceState;
    if (ds && ds->dlss && ds->dlss->IsSupported()) {
        const char* presets[] = { "Default", "Preset E", "Preset J", "Preset K" };
        int pMap[] = { 0, 5, 10, 11 };
        int cur = 0;
        for (int i = 0; i < 4; ++i) if (g_cfg.dlssPreset == pMap[i]) cur = i;
        if (ImGui::Combo("DLSS Preset", &cur, presets, 4)) {
            g_cfg.dlssPreset = pMap[cur];
            changed = true;
        }
    }

    ImGui::Separator();
    ImGui::Text("Status: %s (%s)", g_ft.activeBackendName.c_str(), g_ft.activeProviderVer.c_str());
    ImGui::Text("3D Camera: %s (%ux%u -> %ux%u Native AA)", g_ft.activeCameraName.c_str(), g_ft.activeW, g_ft.activeH, g_ft.activeW, g_ft.activeH);
    ImGui::Text("DLAA Frames Dispatched: %llu", (unsigned long long)g_ft.totalDlaaFrames);
    ImGui::Text("Available: FSR4=%s | DLSS=%s | FSR3.1=%s",
        (ds && ds->fsr4 && ds->fsr4->IsSupported()) ? "Yes" : "No",
        (ds && ds->dlss && ds->dlss->IsSupported()) ? "Yes" : "No",
        (ds && ds->fsr3 && ds->fsr3->IsSupported()) ? "Yes" : "No");

    if (ImGui::TreeNode("Advanced Calibration")) {
        ImGui::SliderFloat("Proj Jitter Sign X", &g_cfg.projJitterSignX, -1.0f, 1.0f, "%.0f");
        ImGui::SliderFloat("Proj Jitter Sign Y", &g_cfg.projJitterSignY, -1.0f, 1.0f, "%.0f");
        ImGui::SliderFloat("Dispatch Jitter Sign X", &g_cfg.dispatchJitterSignX, -1.0f, 1.0f, "%.0f");
        ImGui::SliderFloat("Dispatch Jitter Sign Y", &g_cfg.dispatchJitterSignY, -1.0f, 1.0f, "%.0f");
        ImGui::SliderFloat("MV Sign X", &g_cfg.mvSignX, -1.0f, 1.0f, "%.0f");
        ImGui::SliderFloat("MV Sign Y", &g_cfg.mvSignY, -1.0f, 1.0f, "%.0f");
        ImGui::SliderInt("Jitter Lag Frames", &g_cfg.jitterLagFrames, 0, 2);
        ImGui::TreePop();
    }

    if (changed) SaveConfig(runtime);
}

static void InitTestModeFromEnv() {
    char buf[256] = {};
    if (GetEnvironmentVariableA("SIGNALIS_DLAA_TEST", buf, sizeof(buf)) == 0 || buf[0] != '1')
        return;
    g_test.active = true;
    if (GetEnvironmentVariableA("SIGNALIS_DLAA_SCENE", buf, sizeof(buf)) > 0) g_test.sceneName = buf;
    if (GetEnvironmentVariableA("SIGNALIS_DLAA_TAG", buf, sizeof(buf)) > 0) g_test.tag = buf;
    if (GetEnvironmentVariableA("SIGNALIS_DLAA_DUMP", buf, sizeof(buf)) > 0) g_test.dumpBeforeAfter = (buf[0] == '1');
    if (GetEnvironmentVariableA("SIGNALIS_DLAA_RMS", buf, sizeof(buf)) > 0) g_test.computeRms = (buf[0] == '1');
    if (GetEnvironmentVariableA("SIGNALIS_DLAA_MOVE", buf, sizeof(buf)) > 0) g_test.moveCamera = (buf[0] == '1');
    if (GetEnvironmentVariableA("SIGNALIS_DLAA_BACKEND", buf, sizeof(buf)) > 0) g_cfg.backend = (BackendType)atoi(buf);
    if (GetEnvironmentVariableA("SIGNALIS_DLAA_LINEARIZE", buf, sizeof(buf)) > 0) g_cfg.linearizeLdr = (buf[0] == '1');
    if (GetEnvironmentVariableA("SIGNALIS_DLAA_DSX", buf, sizeof(buf)) > 0) g_cfg.dispatchJitterSignX = (float)atof(buf);
    if (GetEnvironmentVariableA("SIGNALIS_DLAA_DSY", buf, sizeof(buf)) > 0) g_cfg.dispatchJitterSignY = (float)atof(buf);
    if (GetEnvironmentVariableA("SIGNALIS_DLAA_MVSX", buf, sizeof(buf)) > 0) g_cfg.mvSignX = (float)atof(buf);
    if (GetEnvironmentVariableA("SIGNALIS_DLAA_MVSY", buf, sizeof(buf)) > 0) g_cfg.mvSignY = (float)atof(buf);
    if (GetEnvironmentVariableA("SIGNALIS_DLAA_LAG", buf, sizeof(buf)) > 0) g_cfg.jitterLagFrames = atoi(buf);

    if (GetEnvironmentVariableA("SIGNALIS_DLAA_FRAMES", buf, sizeof(buf)) > 0) g_test.maxFrames = atoi(buf);
    std::string logPath = g_test.captureDir + "\\" + g_test.tag + ".log";
    fopen_s(&g_testLog, logPath.c_str(), "w");
    LogInfo("TEST MODE ENABLED: tag=%s scene=%s backend=%d lin=%d ds=(%.0f,%.0f) mvs=(%.0f,%.0f) lag=%d move=%d",
        g_test.tag.c_str(), g_test.sceneName.c_str(), (int)g_cfg.backend, (int)g_cfg.linearizeLdr,
        g_cfg.dispatchJitterSignX, g_cfg.dispatchJitterSignY, g_cfg.mvSignX, g_cfg.mvSignY, g_cfg.jitterLagFrames, (int)g_test.moveCamera);
}

} // namespace
} // namespace SignalisDLAA

extern "C" __declspec(dllexport) const char* NAME = "SIGNALIS DLAA (FSR 4 / DLSS)";
extern "C" __declspec(dllexport) const char* DESCRIPTION = "Adds Native AA (FSR 4 / DLSS / FSR 3.1) to SIGNALIS 3D scenes while preserving 360p pixel art and RenoDX HDR.";

BOOL APIENTRY DllMain(HMODULE hModule, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        SignalisDLAA::g_hModule = hModule;

        wchar_t pathBuf[MAX_PATH] = {};
        if (GetModuleFileNameW(hModule, pathBuf, MAX_PATH) > 0) {
            std::wstring p(pathBuf);
            auto pos = p.find_last_of(L"\\/");
            if (pos != std::wstring::npos) SignalisDLAA::g_moduleDir = p.substr(0, pos);
        }

        if (!reshade::register_addon(hModule))
            return FALSE;

        SignalisDLAA::InitTestModeFromEnv();

        reshade::register_event<reshade::addon_event::init_device>(SignalisDLAA::OnInitDevice);
        reshade::register_event<reshade::addon_event::destroy_device>(SignalisDLAA::OnDestroyDevice);
        reshade::register_event<reshade::addon_event::init_effect_runtime>(SignalisDLAA::OnInitEffectRuntime);
        reshade::get_config_value(nullptr, SignalisDLAA::kCfgSection, "HDRTargets", SignalisDLAA::g_cfg.hdrTargets);
        reshade::register_event<reshade::addon_event::create_resource>(SignalisDLAA::U_Create);
        reshade::register_event<reshade::addon_event::init_resource>(SignalisDLAA::U_Init);
        reshade::register_event<reshade::addon_event::destroy_resource>(SignalisDLAA::U_Destroy);
        reshade::register_event<reshade::addon_event::create_resource_view>(SignalisDLAA::U_View);
        reshade::register_event<reshade::addon_event::draw>(SignalisDLAA::OnDraw);
        reshade::register_event<reshade::addon_event::draw_indexed>(SignalisDLAA::OnDrawIndexed);
        reshade::register_event<reshade::addon_event::present>(SignalisDLAA::OnPresent);
        reshade::register_overlay(nullptr, SignalisDLAA::OnDrawSettings);
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        reshade::unregister_overlay(nullptr, SignalisDLAA::OnDrawSettings);
        reshade::unregister_addon(hModule);
    }
    return TRUE;
}
