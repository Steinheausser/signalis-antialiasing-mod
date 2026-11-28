#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <wrl/client.h>

#include "reshade.hpp"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <atomic>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;

static std::mutex g_logMtx;
static FILE* g_logFile = nullptr;
static std::atomic<uint64_t> g_frameCount{ 0 };
static std::atomic<bool> g_stopHelper{ false };
static bool g_probeEnabled = false;
static bool g_testEnableMVs = false;
static uint64_t g_maxFrames = 240;
static std::string g_outDir = "C:\\Users\\tanak\\source\\repos\\signalis-dlaa\\captures";

static void Log(const char* fmt, ...) {
    std::lock_guard<std::mutex> lk(g_logMtx);
    if (!g_logFile) {
        std::string p = g_outDir + "\\probe.log";
        g_logFile = fopen(p.c_str(), "w");
    }
    if (!g_logFile) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_logFile, fmt, ap);
    va_end(ap);
    fprintf(g_logFile, "\n");
    fflush(g_logFile);
}

// ---- Off-screen & Mute Guard Thread ----
static void MuteOurProcessAudio() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))))
        return;
    ComPtr<IMMDevice> device;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)))
        return;
    ComPtr<IAudioSessionManager2> mgr;
    if (FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)&mgr)))
        return;
    ComPtr<IAudioSessionEnumerator> sessions;
    if (FAILED(mgr->GetSessionEnumerator(&sessions)))
        return;
    int count = 0;
    sessions->GetCount(&count);
    DWORD pid = GetCurrentProcessId();
    for (int i = 0; i < count; ++i) {
        ComPtr<IAudioSessionControl> ctrl;
        if (FAILED(sessions->GetSession(i, &ctrl))) continue;
        ComPtr<IAudioSessionControl2> ctrl2;
        if (FAILED(ctrl.As(&ctrl2))) continue;
        DWORD spid = 0;
        if (SUCCEEDED(ctrl2->GetProcessId(&spid)) && spid == pid) {
            ComPtr<ISimpleAudioVolume> vol;
            if (SUCCEEDED(ctrl.As(&vol))) {
                vol->SetMute(TRUE, nullptr);
                vol->SetMasterVolume(0.0f, nullptr);
            }
        }
    }
}

static BOOL CALLBACK HideOurWindowsProc(HWND hwnd, LPARAM lParam) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == (DWORD)lParam) {
        LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        LONG_PTR desiredEx = (ex | WS_EX_NOACTIVATE | WS_EX_LAYERED) & ~WS_EX_TOOLWINDOW;
        if (ex != desiredEx) {
            SetWindowLongPtrW(hwnd, GWL_EXSTYLE, desiredEx);
            SetLayeredWindowAttributes(hwnd, 0, 0, LWA_ALPHA);
        }
        RECT rc = {};
        GetWindowRect(hwnd, &rc);
        if (rc.left > -10000 || rc.top > -10000) {
            SetWindowPos(hwnd, HWND_BOTTOM, -16000, -16000, 0, 0,
                SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOSENDCHANGING);
        }
    }
    return TRUE;
}

static void HelperThread() {
    DWORD pid = GetCurrentProcessId();
    while (!g_stopHelper.load()) {
        EnumWindows(HideOurWindowsProc, (LPARAM)pid);
        MuteOurProcessAudio();
        Sleep(10);
    }
}

// ---- Simple FNV-1a 32-bit hash for shader bytecode ----
static uint32_t HashBytes(const void* data, size_t size) {
    uint32_t h = 2166136261u;
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < size; ++i) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

static std::mutex g_shaderMtx;
static std::unordered_map<uint64_t, uint32_t> g_shaderHash;
static std::unordered_map<uint64_t, size_t> g_shaderSize;

static std::string FmtStr(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return "R16G16B16A16_TL";
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "R16G16B16A16_F";
    case DXGI_FORMAT_R16G16B16A16_UNORM: return "R16G16B16A16_UN";
    case DXGI_FORMAT_R11G11B10_FLOAT: return "R11G11B10_F";
    case DXGI_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UN";
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "R8G8B8A8_SRGB";
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return "R8G8B8A8_TL";
    case DXGI_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UN";
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return "B8G8R8A8_TL";
    case DXGI_FORMAT_R10G10B10A2_UNORM: return "R10G10B10A2_UN";
    case DXGI_FORMAT_R16G16_TYPELESS: return "R16G16_TL";
    case DXGI_FORMAT_R16G16_FLOAT: return "R16G16_F";
    case DXGI_FORMAT_R32G32_FLOAT: return "R32G32_F";
    case DXGI_FORMAT_R32_FLOAT: return "R32_F";
    case DXGI_FORMAT_R32_TYPELESS: return "R32_TL";
    case DXGI_FORMAT_D32_FLOAT: return "D32_F";
    case DXGI_FORMAT_R24G8_TYPELESS: return "R24G8_TL";
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return "D24S8";
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return "R24X8";
    case DXGI_FORMAT_R32G8X24_TYPELESS: return "R32G8X24_TL";
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return "D32S8X24";
    case DXGI_FORMAT_BC7_UNORM: return "BC7";
    case DXGI_FORMAT_BC3_UNORM: return "BC3";
    case DXGI_FORMAT_BC1_UNORM: return "BC1";
    default: { char b[32]; snprintf(b, sizeof(b), "FMT_%d", (int)f); return b; }
    }
}
#define FmtName(f) FmtStr(f).c_str()

static float HalfToFloat(uint16_t h) {
    uint32_t s = (h & 0x8000u) << 16;
    uint32_t e = (h >> 10) & 0x1Fu;
    uint32_t m = h & 0x3FFu;
    uint32_t out;
    if (e == 0) {
        if (m == 0) out = s;
        else {
            e = 1;
            while ((m & 0x400u) == 0) { m <<= 1; e--; }
            m &= 0x3FFu;
            out = s | ((e + 112) << 23) | (m << 13);
        }
    } else if (e == 31) {
        out = s | 0x7F800000u | (m << 13);
    } else {
        out = s | ((e + 112) << 23) | (m << 13);
    }
    float f;
    memcpy(&f, &out, 4);
    return f;
}

static uint8_t TonemapByte(float v) {
    if (!std::isfinite(v) || v < 0.0f) v = 0.0f;
    // Simple Reinhard + sRGB for quick visual inspection
    v = v / (1.0f + v);
    v = powf(v, 1.0f / 2.2f);
    int iv = (int)(v * 255.0f + 0.5f);
    if (iv < 0) iv = 0; if (iv > 255) iv = 255;
    return (uint8_t)iv;
}

static void SaveTexturePNG(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, const std::string& path) {
    if (!dev || !ctx || !tex) return;
    D3D11_TEXTURE2D_DESC d = {};
    tex->GetDesc(&d);
    if (d.SampleDesc.Count > 1 || d.Width == 0 || d.Height == 0) return;
    D3D11_TEXTURE2D_DESC sd = d;
    sd.MipLevels = 1; sd.ArraySize = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, &staging))) return;
    ctx->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, tex, 0, nullptr);
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return;

    std::vector<uint8_t> rgb(d.Width * d.Height * 3, 0);
    for (UINT y = 0; y < d.Height; ++y) {
        const uint8_t* row = (const uint8_t*)m.pData + y * m.RowPitch;
        for (UINT x = 0; x < d.Width; ++x) {
            uint8_t* dst = &rgb[(y * d.Width + x) * 3];
            if (d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                const uint16_t* p = (const uint16_t*)(row + x * 8);
                dst[0] = TonemapByte(HalfToFloat(p[0]));
                dst[1] = TonemapByte(HalfToFloat(p[1]));
                dst[2] = TonemapByte(HalfToFloat(p[2]));
            } else if (d.Format == DXGI_FORMAT_R16G16B16A16_UNORM || d.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS) {
                const uint16_t* p = (const uint16_t*)(row + x * 8);
                dst[0] = (uint8_t)(p[0] >> 8);
                dst[1] = (uint8_t)(p[1] >> 8);
                dst[2] = (uint8_t)(p[2] >> 8);
            } else if (d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || d.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS) {
                const uint8_t* p = row + x * 4;
                dst[0] = p[0]; dst[1] = p[1]; dst[2] = p[2];
            } else if (d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
                const uint8_t* p = row + x * 4;
                dst[0] = p[2]; dst[1] = p[1]; dst[2] = p[0];
            } else if (d.Format == DXGI_FORMAT_R16G16_FLOAT) {
                const uint16_t* p = (const uint16_t*)(row + x * 4);
                float vx = HalfToFloat(p[0]) * 50.0f + 0.5f;
                float vy = HalfToFloat(p[1]) * 50.0f + 0.5f;
                dst[0] = (uint8_t)(std::max(0.0f, std::min(1.0f, vx)) * 255.0f);
                dst[1] = (uint8_t)(std::max(0.0f, std::min(1.0f, vy)) * 255.0f);
                dst[2] = 128;
            } else if (d.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
                uint32_t v = *(const uint32_t*)(row + x * 4);
                dst[0] = (uint8_t)(((v >> 0) & 0x3FF) * 255 / 1023);
                dst[1] = (uint8_t)(((v >> 10) & 0x3FF) * 255 / 1023);
                dst[2] = (uint8_t)(((v >> 20) & 0x3FF) * 255 / 1023);
            }
        }
    }
    ctx->Unmap(staging.Get(), 0);
    stbi_write_png(path.c_str(), (int)d.Width, (int)d.Height, 3, rgb.data(), (int)(d.Width * 3));
    Log("Saved PNG: %s (%ux%u fmt=%s[%d])", path.c_str(), d.Width, d.Height, FmtName(d.Format), (int)d.Format);
}

// ---- Minimal IL2CPP camera inspector ----
struct Il2CppObject { void* klass; void* monitor; };
struct Il2CppString { Il2CppObject obj; int32_t len; wchar_t chars[1]; };
struct Il2CppArray { Il2CppObject obj; void* bounds; uintptr_t max_length; void* items[1]; };

static void InspectUnityCameras(bool enableMVs) {
    HMODULE ga = GetModuleHandleW(L"GameAssembly.dll");
    if (!ga) { Log("IL2CPP: GameAssembly.dll not loaded yet"); return; }

    using fn_domain_get = void* (*)();
    using fn_thread_attach = void* (*)(void*);
    using fn_domain_asm_open = void* (*)(void*, const char*);
    using fn_asm_get_image = void* (*)(void*);
    using fn_class_from_name = void* (*)(void*, const char*, const char*);
    using fn_class_get_method = void* (*)(void*, const char*, int);
    using fn_runtime_invoke = Il2CppObject* (*)(void*, void*, void**, void**);
    using fn_object_unbox = void* (*)(Il2CppObject*);

    auto domain_get = (fn_domain_get)GetProcAddress(ga, "il2cpp_domain_get");
    auto thread_attach = (fn_thread_attach)GetProcAddress(ga, "il2cpp_thread_attach");
    auto asm_open = (fn_domain_asm_open)GetProcAddress(ga, "il2cpp_domain_assembly_open");
    auto asm_image = (fn_asm_get_image)GetProcAddress(ga, "il2cpp_assembly_get_image");
    auto class_from_name = (fn_class_from_name)GetProcAddress(ga, "il2cpp_class_from_name");
    auto get_method = (fn_class_get_method)GetProcAddress(ga, "il2cpp_class_get_method_from_name");
    auto invoke = (fn_runtime_invoke)GetProcAddress(ga, "il2cpp_runtime_invoke");
    auto unbox = (fn_object_unbox)GetProcAddress(ga, "il2cpp_object_unbox");

    if (!domain_get || !thread_attach || !asm_open || !asm_image || !class_from_name || !get_method || !invoke || !unbox) {
        Log("IL2CPP: missing exports");
        return;
    }

    void* domain = domain_get();
    if (!domain) return;
    thread_attach(domain);

    void* coreAsm = asm_open(domain, "UnityEngine.CoreModule");
    if (!coreAsm) { Log("IL2CPP: UnityEngine.CoreModule not found"); return; }
    void* coreImg = asm_image(coreAsm);

    void* camCls = class_from_name(coreImg, "UnityEngine", "Camera");
    void* objCls = class_from_name(coreImg, "UnityEngine", "Object");
    void* rtCls = class_from_name(coreImg, "UnityEngine", "RenderTexture");
    void* texCls = class_from_name(coreImg, "UnityEngine", "Texture");
    void* sceneMgrCls = class_from_name(coreImg, "UnityEngine.SceneManagement", "SceneManager");

    if (!camCls) { Log("IL2CPP: Camera class not found"); return; }

    auto m_getAllCams = get_method(camCls, "get_allCameras", 0);
    auto m_getName = get_method(objCls, "get_name", 0);
    auto m_getPW = get_method(camCls, "get_pixelWidth", 0);
    auto m_getPH = get_method(camCls, "get_pixelHeight", 0);
    auto m_getOrtho = get_method(camCls, "get_orthographic", 0);
    auto m_getOrthoSz = get_method(camCls, "get_orthographicSize", 0);
    auto m_getFov = get_method(camCls, "get_fieldOfView", 0);
    auto m_getNear = get_method(camCls, "get_nearClipPlane", 0);
    auto m_getFar = get_method(camCls, "get_farClipPlane", 0);
    auto m_getHDR = get_method(camCls, "get_allowHDR", 0);
    auto m_getMSAA = get_method(camCls, "get_allowMSAA", 0);
    auto m_getDTM = get_method(camCls, "get_depthTextureMode", 0);
    auto m_setDTM = get_method(camCls, "set_depthTextureMode", 1);
    auto m_getDepth = get_method(camCls, "get_depth", 0);
    auto m_getTarget = get_method(camCls, "get_targetTexture", 0);
    auto m_getActualRP = get_method(camCls, "get_actualRenderingPath", 0);
    auto m_texW = get_method(texCls, "get_width", 0);
    auto m_texH = get_method(texCls, "get_height", 0);
    auto m_rtFmt = get_method(rtCls, "get_format", 0);
    auto m_rtAA = get_method(rtCls, "get_antiAliasing", 0);

    auto readStr = [&](Il2CppObject* o) -> std::string {
        if (!o) return "(null)";
        Il2CppString* s = (Il2CppString*)o;
        std::string r;
        for (int i = 0; i < s->len && i < 128; ++i) r.push_back((char)(s->chars[i] < 128 ? s->chars[i] : '?'));
        return r;
    };

    auto unboxInt = [&](void* m, void* inst, int def = -1) -> int {
        if (!m) return def;
        void* e = nullptr;
        Il2CppObject* o = invoke(m, inst, nullptr, &e);
        if (!o || e) return def;
        return *(int*)unbox(o);
    };
    auto unboxBool = [&](void* m, void* inst, bool def = false) -> bool {
        if (!m) return def;
        void* e = nullptr;
        Il2CppObject* o = invoke(m, inst, nullptr, &e);
        if (!o || e) return def;
        return *(bool*)unbox(o);
    };
    auto unboxFloat = [&](void* m, void* inst, float def = -1.f) -> float {
        if (!m) return def;
        void* e = nullptr;
        Il2CppObject* o = invoke(m, inst, nullptr, &e);
        if (!o || e) return def;
        return *(float*)unbox(o);
    };

    static bool loadedScene = false;
    if (!loadedScene && sceneMgrCls) {
        loadedScene = true;
        char sbuf[128] = {};
        if (GetEnvironmentVariableA("SIGNALIS_PROBE_SCENE", sbuf, sizeof(sbuf)) > 0 && sbuf[0]) {
            using fn_get_methods = void* (*)(void*, void**);
            using fn_method_name = const char* (*)(void*);
            using fn_method_pcnt = uint32_t (*)(void*);
            using fn_method_param = void* (*)(void*, uint32_t);
            using fn_type_name = char* (*)(void*);
            using fn_str_new = void* (*)(const char*);
            auto get_methods = (fn_get_methods)GetProcAddress(ga, "il2cpp_class_get_methods");
            auto method_name = (fn_method_name)GetProcAddress(ga, "il2cpp_method_get_name");
            auto method_pcnt = (fn_method_pcnt)GetProcAddress(ga, "il2cpp_method_get_param_count");
            auto method_param = (fn_method_param)GetProcAddress(ga, "il2cpp_method_get_param");
            auto type_name = (fn_type_name)GetProcAddress(ga, "il2cpp_type_get_name");
            auto str_new = (fn_str_new)GetProcAddress(ga, "il2cpp_string_new");
            void* iter = nullptr;
            void* mLoadStr = nullptr;
            while (void* m = get_methods(sceneMgrCls, &iter)) {
                if (strcmp(method_name(m), "LoadScene") == 0 && method_pcnt(m) == 1) {
                    char* tn = type_name(method_param(m, 0));
                    if (tn && strcmp(tn, "System.String") == 0) { mLoadStr = m; break; }
                }
            }
            if (mLoadStr && str_new) {
                void* sObj = str_new(sbuf);
                void* args[1] = { sObj };
                void* e = nullptr;
                invoke(mLoadStr, nullptr, args, &e);
                Log("=== Requested SceneManager.LoadScene('%s') exc=%p ===", sbuf, e);
            }
        }
    }

    // Also get component list helper
    void* compCls = class_from_name(coreImg, "UnityEngine", "Component");
    void* goCls = class_from_name(coreImg, "UnityEngine", "GameObject");
    void* sysTypeCls = nullptr;
    auto m_getGO = compCls ? get_method(compCls, "get_gameObject", 0) : nullptr;
    using fn_obj_cls = void* (*)(void*);
    using fn_cls_name = const char* (*)(void*);
    auto obj_cls = (fn_obj_cls)GetProcAddress(ga, "il2cpp_object_get_class");
    auto cls_name = (fn_cls_name)GetProcAddress(ga, "il2cpp_class_get_name");
    auto m_getComps = goCls ? get_method(goCls, "GetComponents", 1) : nullptr;
    using fn_type_get_obj = void* (*)(void*);
    using fn_cls_type = void* (*)(void*);
    auto type_get_obj = (fn_type_get_obj)GetProcAddress(ga, "il2cpp_type_get_object");
    auto cls_type = (fn_cls_type)GetProcAddress(ga, "il2cpp_class_get_type");
    void* compSysType = (compCls && type_get_obj && cls_type) ? type_get_obj(cls_type(compCls)) : nullptr;

    void* exc = nullptr;
    auto* arrObj = (Il2CppArray*)invoke(m_getAllCams, nullptr, nullptr, &exc);
    if (!arrObj || exc) { Log("IL2CPP: get_allCameras failed (exc=%p, tid=%lu)", exc, GetCurrentThreadId()); return; }

    Log("=== Unity Active Cameras (count=%zu, frame=%llu, tid=%lu) ===", (size_t)arrObj->max_length, (unsigned long long)g_frameCount.load(), GetCurrentThreadId());
    for (uintptr_t i = 0; i < arrObj->max_length && i < 32; ++i) {
        void* cam = arrObj->items[i];
        if (!cam) continue;
        exc = nullptr;
        std::string name = readStr(invoke(m_getName, cam, nullptr, &exc));
        if (exc) { Log("  Cam[%zu]: exception reading name (wrong thread?)", (size_t)i); continue; }
        int pw = unboxInt(m_getPW, cam);
        int ph = unboxInt(m_getPH, cam);
        bool ortho = unboxBool(m_getOrtho, cam);
        float orthoSz = unboxFloat(m_getOrthoSz, cam);
        float fov = unboxFloat(m_getFov, cam);
        float zNear = unboxFloat(m_getNear, cam);
        float zFar = unboxFloat(m_getFar, cam);
        bool hdr = unboxBool(m_getHDR, cam);
        bool msaa = unboxBool(m_getMSAA, cam);
        int dtm = unboxInt(m_getDTM, cam);
        float depth = unboxFloat(m_getDepth, cam);
        int rp = unboxInt(m_getActualRP, cam);

        exc = nullptr;
        Il2CppObject* rt = m_getTarget ? invoke(m_getTarget, cam, nullptr, &exc) : nullptr;
        std::string rtInfo = "Backbuffer";
        if (rt && !exc) {
            std::string rtName = readStr(invoke(m_getName, rt, nullptr, &exc));
            int rtw = unboxInt(m_texW, rt);
            int rth = unboxInt(m_texH, rt);
            int rtf = unboxInt(m_rtFmt, rt);
            int rtaa = unboxInt(m_rtAA, rt);
            char buf[256];
            snprintf(buf, sizeof(buf), "RT('%s' %dx%d unityFmt=%d aa=%d)", rtName.c_str(), rtw, rth, rtf, rtaa);
            rtInfo = buf;
        }

        Log("  Cam[%zu] '%s': %dx%d depth=%.1f ortho=%d(sz=%.2f) fov=%.1f near=%.3f far=%.1f HDR=%d MSAA=%d RP=%d DTM=%d Target=%s",
            (size_t)i, name.c_str(), pw, ph, depth, (int)ortho, orthoSz, fov, zNear, zFar, (int)hdr, (int)msaa, rp, dtm, rtInfo.c_str());

        if (m_getGO && m_getComps && compSysType && obj_cls && cls_name) {
            exc = nullptr;
            void* go = invoke(m_getGO, cam, nullptr, &exc);
            if (go && !exc) {
                void* args[1] = { compSysType };
                auto* comps = (Il2CppArray*)invoke(m_getComps, go, args, &exc);
                if (comps && !exc) {
                    std::string clist;
                    for (uintptr_t c = 0; c < comps->max_length && c < 32; ++c) {
                        if (!comps->items[c]) continue;
                        if (!clist.empty()) clist += ", ";
                        clist += cls_name(obj_cls(comps->items[c]));
                    }
                    Log("    Components: [%s]", clist.c_str());
                }
            }
        }

        if (enableMVs && m_setDTM && (dtm & 5) != 5) {
            int newDtm = dtm | 5;
            void* args[1] = { &newDtm };
            exc = nullptr;
            invoke(m_setDTM, cam, args, &exc);
            Log("    -> Enabled Depth|MotionVectors (DTM %d -> %d, exc=%p)", dtm, newDtm, exc);
        }
    }
}

static HWND g_gameHwnd = nullptr;
static WNDPROC g_origWndProc = nullptr;
static constexpr UINT WM_PROBE_INSPECT = WM_APP + 0x42;

static LRESULT CALLBACK ProbeWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_PROBE_INSPECT) {
        InspectUnityCameras(wParam != 0);
        return 0;
    }
    return CallWindowProcW(g_origWndProc, hwnd, msg, wParam, lParam);
}

// ---- Per-frame DX11 draw tracking ----
struct CmdState {
    uint32_t psHash = 0;
    uint32_t vsHash = 0;
    ID3D11Texture2D* rtv0 = nullptr;
    ID3D11Texture2D* dsv = nullptr;
    uint32_t drawIdx = 0;
};
static CmdState g_cmd;
static uint64_t g_traceFrame1 = 220;
static uint64_t g_traceFrame2 = 270; // after loading target 3D scene & enabling MVs!
static bool g_savedMainScreen = false;
static bool g_savedSwapchain = false;
static bool g_savedMV = false;
static ID3D11Texture2D* g_lastMainScreen640 = nullptr;

static void OnInitPipeline(reshade::api::device*, reshade::api::pipeline_layout, uint32_t subobject_count, const reshade::api::pipeline_subobject* subobjects, reshade::api::pipeline pipeline) {
    for (uint32_t i = 0; i < subobject_count; ++i) {
        if (subobjects[i].type == reshade::api::pipeline_subobject_type::pixel_shader ||
            subobjects[i].type == reshade::api::pipeline_subobject_type::vertex_shader) {
            auto* sd = static_cast<const reshade::api::shader_desc*>(subobjects[i].data);
            if (sd && sd->code && sd->code_size > 0) {
                std::lock_guard<std::mutex> lk(g_shaderMtx);
                g_shaderHash[pipeline.handle] = HashBytes(sd->code, sd->code_size);
                g_shaderSize[pipeline.handle] = sd->code_size;
            }
        }
    }
}

static void OnBindPipeline(reshade::api::command_list*, reshade::api::pipeline_stage stages, reshade::api::pipeline pipeline) {
    std::lock_guard<std::mutex> lk(g_shaderMtx);
    auto it = g_shaderHash.find(pipeline.handle);
    uint32_t h = (it != g_shaderHash.end()) ? it->second : 0;
    if ((stages & reshade::api::pipeline_stage::pixel_shader) == reshade::api::pipeline_stage::pixel_shader) g_cmd.psHash = h;
    if ((stages & reshade::api::pipeline_stage::vertex_shader) == reshade::api::pipeline_stage::vertex_shader) g_cmd.vsHash = h;
}

static void OnBindRTVs(reshade::api::command_list* cmd_list, uint32_t count, const reshade::api::resource_view* rtvs, reshade::api::resource_view dsv) {
    uint64_t f = g_frameCount.load();
    if (f != g_traceFrame1 && f != g_traceFrame2) return;
    auto* dev = cmd_list->get_device();
    g_cmd.rtv0 = nullptr;
    g_cmd.dsv = nullptr;
    if (count > 0 && rtvs[0].handle) {
        auto r = dev->get_resource_from_view(rtvs[0]);
        if (r.handle) g_cmd.rtv0 = (ID3D11Texture2D*)r.handle;
    }
    if (dsv.handle) {
        auto r = dev->get_resource_from_view(dsv);
        if (r.handle) g_cmd.dsv = (ID3D11Texture2D*)r.handle;
    }
}

static void TraceDraw(reshade::api::command_list* cmd_list, const char* kind, uint32_t verts) {
    uint64_t f = g_frameCount.load();
    if (f != g_traceFrame1 && f != g_traceFrame2) return;
    uint32_t idx = g_cmd.drawIdx++;
    if (idx > 200) return;

    auto* d3dCtx = (ID3D11DeviceContext*)cmd_list->get_native();
    auto* d3dDev = (ID3D11Device*)cmd_list->get_device()->get_native();

    // Query actual bound RTV0 & DSV directly from D3D11 context
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11DepthStencilView> dsv;
    d3dCtx->OMGetRenderTargets(1, &rtv, &dsv);

    char rtBuf[128] = "NONE";
    char dsBuf[128] = "NONE";
    D3D11_TEXTURE2D_DESC rtd = {};
    ComPtr<ID3D11Texture2D> rtTex;
    if (rtv) {
        ComPtr<ID3D11Resource> res;
        rtv->GetResource(&res);
        if (res && SUCCEEDED(res.As(&rtTex))) {
            rtTex->GetDesc(&rtd);
            D3D11_RENDER_TARGET_VIEW_DESC vd = {};
            rtv->GetDesc(&vd);
            snprintf(rtBuf, sizeof(rtBuf), "%ux%u %s(view=%s) msaa=%u ptr=%p",
                rtd.Width, rtd.Height, FmtName(rtd.Format), FmtName(vd.Format), rtd.SampleDesc.Count, rtTex.Get());
        }
    }
    if (dsv) {
        ComPtr<ID3D11Resource> res;
        dsv->GetResource(&res);
        ComPtr<ID3D11Texture2D> dsTex;
        if (res && SUCCEEDED(res.As(&dsTex))) {
            D3D11_TEXTURE2D_DESC dsd = {};
            dsTex->GetDesc(&dsd);
            snprintf(dsBuf, sizeof(dsBuf), "%ux%u %s msaa=%u ptr=%p",
                dsd.Width, dsd.Height, FmtName(dsd.Format), dsd.SampleDesc.Count, dsTex.Get());
        }
    }

    // Check first 4 PS SRVs
    ID3D11ShaderResourceView* srvs[4] = {};
    d3dCtx->PSGetShaderResources(0, 4, srvs);
    std::string srvStr;
    for (int i = 0; i < 4; ++i) {
        if (!srvs[i]) continue;
        ComPtr<ID3D11Resource> sres;
        srvs[i]->GetResource(&sres);
        ComPtr<ID3D11Texture2D> stex;
        if (sres && SUCCEEDED(sres.As(&stex))) {
            D3D11_TEXTURE2D_DESC sd = {};
            stex->GetDesc(&sd);
            char sb[96];
            snprintf(sb, sizeof(sb), "t%d=%ux%u:%s ", i, sd.Width, sd.Height, FmtName(sd.Format));
            srvStr += sb;
        }
        srvs[i]->Release();
    }

    Log("[F%llu #%03u] %s(v=%u) VS=%08X PS=%08X | RT=[%s] DS=[%s] | %s",
        (unsigned long long)f, idx, kind, verts, g_cmd.vsHash, g_cmd.psHash, rtBuf, dsBuf, srvStr.c_str());

    // Capture interesting RTs on frame g_traceFrame2
    if (f == g_traceFrame2 && rtTex) {
        if (!g_savedMV && (rtd.Format == DXGI_FORMAT_R16G16_FLOAT || rtd.Format == DXGI_FORMAT_R16G16_TYPELESS) && rtd.Width >= 300) {
            g_savedMV = true;
            SaveTexturePNG(d3dDev, d3dCtx, rtTex.Get(), g_outDir + "\\probe_3d_mv.png");
        }
        if (rtd.Width == 640 && rtd.Height == 360 && (rtd.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS || rtd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || rtd.Format == DXGI_FORMAT_R16G16B16A16_UNORM)) {
            g_lastMainScreen640 = rtTex.Get();
        }
    }
}

static bool OnDraw(reshade::api::command_list* cmd, uint32_t v, uint32_t, uint32_t, uint32_t) { TraceDraw(cmd, "Draw", v); return false; }
static bool OnDrawIndexed(reshade::api::command_list* cmd, uint32_t idx, uint32_t, uint32_t, int32_t, uint32_t) { TraceDraw(cmd, "DrawIdx", idx); return false; }

static void OnPresent(reshade::api::command_queue*, reshade::api::swapchain* swapchain, const reshade::api::rect*, const reshade::api::rect*, uint32_t, const reshade::api::rect*) {
    uint64_t f = ++g_frameCount;
    g_cmd.drawIdx = 0;

    if (f == 1) {
        auto* sc = (IDXGISwapChain*)swapchain->get_native();
        DXGI_SWAP_CHAIN_DESC desc = {};
        if (sc && SUCCEEDED(sc->GetDesc(&desc))) {
            Log("Swapchain: %ux%u fmt=%s(%d) windowed=%d hwnd=%p",
                desc.BufferDesc.Width, desc.BufferDesc.Height,
                FmtName(desc.BufferDesc.Format), (int)desc.BufferDesc.Format,
                desc.Windowed, desc.OutputWindow);
            g_gameHwnd = desc.OutputWindow;
            if (g_gameHwnd && !g_origWndProc) {
                g_origWndProc = (WNDPROC)SetWindowLongPtrW(g_gameHwnd, GWLP_WNDPROC, (LONG_PTR)ProbeWndProc);
            }
        }
    }
    if (f == 70 && g_gameHwnd) {
        PostMessageW(g_gameHwnd, WM_PROBE_INSPECT, 0, 0);
    }
    if (f == g_traceFrame1 - 5 && g_gameHwnd) {
        PostMessageW(g_gameHwnd, WM_PROBE_INSPECT, 0, 0);
    }
    if (f == g_traceFrame2 - 15 && g_gameHwnd) {
        Log("=== Posting main-thread request to enable Depth | MotionVectors ===");
        PostMessageW(g_gameHwnd, WM_PROBE_INSPECT, g_testEnableMVs ? 1 : 0, 0);
    }
    if (f == g_traceFrame2 && !g_savedSwapchain) {
        g_savedSwapchain = true;
        auto* sc = (IDXGISwapChain*)swapchain->get_native();
        auto* dev = (ID3D11Device*)swapchain->get_device()->get_native();
        ComPtr<ID3D11DeviceContext> ctx;
        dev->GetImmediateContext(&ctx);
        if (g_lastMainScreen640) {
            SaveTexturePNG(dev, ctx.Get(), g_lastMainScreen640, g_outDir + "\\probe_3d_mainscreen.png");
        }
        ComPtr<ID3D11Texture2D> bb;
        if (sc && SUCCEEDED(sc->GetBuffer(0, IID_PPV_ARGS(&bb)))) {
            SaveTexturePNG(dev, ctx.Get(), bb.Get(), g_outDir + "\\probe_3d_swapchain.png");
        }
    }
    if (f >= 290) {
        Log("=== Reached max probe frames (%llu), exiting cleanly ===", (unsigned long long)f);
        g_stopHelper.store(true);
        if (g_logFile) { fflush(g_logFile); fclose(g_logFile); g_logFile = nullptr; }
        TerminateProcess(GetCurrentProcess(), 0);
    }
}

extern "C" __declspec(dllexport) const char* NAME = "SIGNALIS Pipeline Probe";
extern "C" __declspec(dllexport) const char* DESCRIPTION = "Off-screen muted diagnostic probe for SIGNALIS render pipeline";

BOOL APIENTRY DllMain(HMODULE hModule, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        char buf[64] = {};
        if (GetEnvironmentVariableA("SIGNALIS_PROBE", buf, sizeof(buf)) > 0 && buf[0] == '1') {
            g_probeEnabled = true;
            g_testEnableMVs = (GetEnvironmentVariableA("SIGNALIS_PROBE_MVS", buf, sizeof(buf)) > 0 && buf[0] == '1');
            if (!reshade::register_addon(hModule))
                return FALSE;
            Log("=== SIGNALIS Probe attached (MVs=%d) ===", (int)g_testEnableMVs);
            std::thread(HelperThread).detach();
            reshade::register_event<reshade::addon_event::init_pipeline>(OnInitPipeline);
            reshade::register_event<reshade::addon_event::bind_pipeline>(OnBindPipeline);
            reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(OnBindRTVs);
            reshade::register_event<reshade::addon_event::draw>(OnDraw);
            reshade::register_event<reshade::addon_event::draw_indexed>(OnDrawIndexed);
            reshade::register_event<reshade::addon_event::present>(OnPresent);
        }
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        if (g_probeEnabled) {
            g_stopHelper.store(true);
            reshade::unregister_addon(hModule);
        }
    }
    return TRUE;
}
