#include "il2cpp_bridge.h"
#include "sr_common.h"

#include <cmath>
#include <cstring>

namespace SignalisDLAA {

namespace {

struct Il2CppObject { void* klass; void* monitor; };
struct Il2CppString { Il2CppObject obj; int32_t len; wchar_t chars[1]; };
struct Il2CppArray { Il2CppObject obj; void* bounds; uintptr_t max_length; void* items[1]; };

struct Vec3 { float x, y, z; };
// Unity Matrix4x4 is column-major: m00,m10,m20,m30, m01,m11,m21,m31, m02,m12,m22,m32, m03,m13,m23,m33
struct Mat4x4 { float m[16]; };

// Convert Unity column-major Mat4x4 to row-major float[16]: r[row*4 + col] = c[col*4 + row]
static void ColToRowMajor(const Mat4x4& c, float r[16]) {
    for (int row = 0; row < 4; ++row)
        for (int col = 0; col < 4; ++col)
            r[row * 4 + col] = c.m[col * 4 + row];
}

static void MatMulRowMajor(const float A[16], const float B[16], float out[16]) {
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k) s += A[r * 4 + k] * B[k * 4 + c];
            out[r * 4 + c] = s;
        }
    }
}

static bool MatInvertRowMajor(const float m[16], float invOut[16]) {
    double inv[16];
    double a[16];
    for (int i = 0; i < 16; ++i) a[i] = (double)m[i];
    inv[0] = a[5]*a[10]*a[15] - a[5]*a[11]*a[14] - a[9]*a[6]*a[15] + a[9]*a[7]*a[14] + a[13]*a[6]*a[11] - a[13]*a[7]*a[10];
    inv[4] = -a[4]*a[10]*a[15] + a[4]*a[11]*a[14] + a[8]*a[6]*a[15] - a[8]*a[7]*a[14] - a[12]*a[6]*a[11] + a[12]*a[7]*a[10];
    inv[8] = a[4]*a[9]*a[15] - a[4]*a[11]*a[13] - a[8]*a[5]*a[15] + a[8]*a[7]*a[13] + a[12]*a[5]*a[11] - a[12]*a[7]*a[9];
    inv[12] = -a[4]*a[9]*a[14] + a[4]*a[10]*a[13] + a[8]*a[5]*a[14] - a[8]*a[6]*a[13] - a[12]*a[5]*a[10] + a[12]*a[6]*a[9];
    inv[1] = -a[1]*a[10]*a[15] + a[1]*a[11]*a[14] + a[9]*a[2]*a[15] - a[9]*a[3]*a[14] - a[13]*a[2]*a[11] + a[13]*a[3]*a[10];
    inv[5] = a[0]*a[10]*a[15] - a[0]*a[11]*a[14] - a[8]*a[2]*a[15] + a[8]*a[3]*a[14] + a[12]*a[2]*a[11] - a[12]*a[3]*a[10];
    inv[9] = -a[0]*a[9]*a[15] + a[0]*a[11]*a[13] + a[8]*a[1]*a[15] - a[8]*a[3]*a[13] - a[12]*a[1]*a[11] + a[12]*a[3]*a[9];
    inv[13] = a[0]*a[9]*a[14] - a[0]*a[10]*a[13] - a[8]*a[1]*a[14] + a[8]*a[2]*a[13] + a[12]*a[1]*a[10] - a[12]*a[2]*a[9];
    inv[2] = a[1]*a[6]*a[15] - a[1]*a[7]*a[14] - a[5]*a[2]*a[15] + a[5]*a[3]*a[14] + a[13]*a[2]*a[7] - a[13]*a[3]*a[6];
    inv[6] = -a[0]*a[6]*a[15] + a[0]*a[7]*a[14] + a[4]*a[2]*a[15] - a[4]*a[3]*a[14] - a[12]*a[2]*a[7] + a[12]*a[3]*a[6];
    inv[10] = a[0]*a[5]*a[15] - a[0]*a[7]*a[13] - a[4]*a[1]*a[15] + a[4]*a[3]*a[13] + a[12]*a[1]*a[7] - a[12]*a[3]*a[5];
    inv[14] = -a[0]*a[5]*a[14] + a[0]*a[6]*a[13] + a[4]*a[1]*a[14] - a[4]*a[2]*a[13] - a[12]*a[1]*a[6] + a[12]*a[2]*a[5];
    inv[3] = -a[1]*a[6]*a[11] + a[1]*a[7]*a[10] + a[5]*a[2]*a[11] - a[5]*a[3]*a[10] - a[9]*a[2]*a[7] + a[9]*a[3]*a[6];
    inv[7] = a[0]*a[6]*a[11] - a[0]*a[7]*a[10] - a[4]*a[2]*a[11] + a[4]*a[3]*a[10] + a[8]*a[2]*a[7] - a[8]*a[3]*a[6];
    inv[11] = -a[0]*a[5]*a[11] + a[0]*a[7]*a[9] + a[4]*a[1]*a[11] - a[4]*a[3]*a[9] - a[8]*a[1]*a[7] + a[8]*a[3]*a[5];
    inv[15] = a[0]*a[5]*a[10] - a[0]*a[6]*a[9] - a[4]*a[1]*a[10] + a[4]*a[2]*a[9] + a[8]*a[1]*a[6] - a[8]*a[2]*a[5];
    double det = a[0]*inv[0] + a[1]*inv[4] + a[2]*inv[8] + a[3]*inv[12];
    if (fabs(det) < 1e-18) return false;
    det = 1.0 / det;
    for (int i = 0; i < 16; ++i) invOut[i] = (float)(inv[i] * det);
    return true;
}

using fn_domain_get = void* (*)();
using fn_thread_attach = void* (*)(void*);
using fn_domain_asm_open = void* (*)(void*, const char*);
using fn_asm_get_image = void* (*)(void*);
using fn_class_from_name = void* (*)(void*, const char*, const char*);
using fn_class_get_method = void* (*)(void*, const char*, int);
using fn_class_get_methods = void* (*)(void*, void**);
using fn_method_get_name = const char* (*)(void*);
using fn_method_get_pcnt = uint32_t (*)(void*);
using fn_method_get_param = void* (*)(void*, uint32_t);
using fn_type_get_name = char* (*)(void*);
using fn_runtime_invoke = Il2CppObject* (*)(void*, void*, void**, void**);
using fn_object_unbox = void* (*)(Il2CppObject*);
using fn_string_new = void* (*)(const char*);

static fn_domain_get p_domain_get = nullptr;
static fn_thread_attach p_thread_attach = nullptr;
static fn_domain_asm_open p_asm_open = nullptr;
static fn_asm_get_image p_asm_image = nullptr;
static fn_class_from_name p_class_from_name = nullptr;
static fn_class_get_method p_get_method = nullptr;
static fn_class_get_methods p_get_methods = nullptr;
static fn_method_get_name p_method_name = nullptr;
static fn_method_get_pcnt p_method_pcnt = nullptr;
static fn_method_get_param p_method_param = nullptr;
static fn_type_get_name p_type_name = nullptr;
static fn_runtime_invoke p_invoke = nullptr;
static fn_object_unbox p_unbox = nullptr;
static fn_string_new p_string_new = nullptr;

static std::string ReadIl2CppStr(Il2CppObject* o) {
    if (!o) return {};
    auto* s = reinterpret_cast<Il2CppString*>(o);
    std::string r;
    if (s->len > 0 && s->len < 256) {
        r.reserve((size_t)s->len);
        for (int i = 0; i < s->len; ++i)
            r.push_back(s->chars[i] < 128 ? (char)s->chars[i] : '?');
    }
    return r;
}

template<typename T>
static bool InvokeUnbox(void* method, void* inst, T& out) {
    if (!method || !p_invoke || !p_unbox) return false;
    void* exc = nullptr;
    Il2CppObject* o = p_invoke(method, inst, nullptr, &exc);
    if (!o || exc) return false;
    out = *reinterpret_cast<T*>(p_unbox(o));
    return true;
}

} // namespace

bool IL2CPPBridge::Init() {
    if (m_ready) return true;
    m_ga = GetModuleHandleW(L"GameAssembly.dll");
    if (!m_ga) return false;

    p_domain_get = (fn_domain_get)GetProcAddress(m_ga, "il2cpp_domain_get");
    p_thread_attach = (fn_thread_attach)GetProcAddress(m_ga, "il2cpp_thread_attach");
    p_asm_open = (fn_domain_asm_open)GetProcAddress(m_ga, "il2cpp_domain_assembly_open");
    p_asm_image = (fn_asm_get_image)GetProcAddress(m_ga, "il2cpp_assembly_get_image");
    p_class_from_name = (fn_class_from_name)GetProcAddress(m_ga, "il2cpp_class_from_name");
    p_get_method = (fn_class_get_method)GetProcAddress(m_ga, "il2cpp_class_get_method_from_name");
    p_get_methods = (fn_class_get_methods)GetProcAddress(m_ga, "il2cpp_class_get_methods");
    p_method_name = (fn_method_get_name)GetProcAddress(m_ga, "il2cpp_method_get_name");
    p_method_pcnt = (fn_method_get_pcnt)GetProcAddress(m_ga, "il2cpp_method_get_param_count");
    p_method_param = (fn_method_get_param)GetProcAddress(m_ga, "il2cpp_method_get_param");
    p_type_name = (fn_type_get_name)GetProcAddress(m_ga, "il2cpp_type_get_name");
    p_invoke = (fn_runtime_invoke)GetProcAddress(m_ga, "il2cpp_runtime_invoke");
    p_unbox = (fn_object_unbox)GetProcAddress(m_ga, "il2cpp_object_unbox");
    p_string_new = (fn_string_new)GetProcAddress(m_ga, "il2cpp_string_new");

    if (!p_domain_get || !p_thread_attach || !p_asm_open || !p_asm_image ||
        !p_class_from_name || !p_get_method || !p_invoke || !p_unbox) {
        LogError("IL2CPPBridge: missing required IL2CPP exports");
        return false;
    }

    m_domain = p_domain_get();
    if (!m_domain) return false;
    p_thread_attach(m_domain);

    return ResolveMethods();
}

bool IL2CPPBridge::ResolveMethods() {
    void* coreAsm = p_asm_open(m_domain, "UnityEngine.CoreModule");
    if (!coreAsm) return false;
    m_coreImg = p_asm_image(coreAsm);
    if (!m_coreImg) return false;

    void* camCls = p_class_from_name(m_coreImg, "UnityEngine", "Camera");
    void* objCls = p_class_from_name(m_coreImg, "UnityEngine", "Object");
    void* compCls = p_class_from_name(m_coreImg, "UnityEngine", "Component");
    void* tfCls = p_class_from_name(m_coreImg, "UnityEngine", "Transform");
    void* smCls = p_class_from_name(m_coreImg, "UnityEngine.SceneManagement", "SceneManager");

    if (!camCls || !objCls || !compCls || !tfCls) {
        LogError("IL2CPPBridge: failed to resolve UnityEngine core classes");
        return false;
    }

    m_getAllCameras = p_get_method(camCls, "get_allCameras", 0);
    m_objGetName = p_get_method(objCls, "get_name", 0);
    m_camGetPW = p_get_method(camCls, "get_pixelWidth", 0);
    m_camGetPH = p_get_method(camCls, "get_pixelHeight", 0);
    m_camGetOrtho = p_get_method(camCls, "get_orthographic", 0);
    m_camGetFov = p_get_method(camCls, "get_fieldOfView", 0);
    m_camGetNear = p_get_method(camCls, "get_nearClipPlane", 0);
    m_camGetFar = p_get_method(camCls, "get_farClipPlane", 0);
    m_camGetDTM = p_get_method(camCls, "get_depthTextureMode", 0);
    m_camSetDTM = p_get_method(camCls, "set_depthTextureMode", 1);
    m_camGetTarget = p_get_method(camCls, "get_targetTexture", 0);
    m_camGetProj = p_get_method(camCls, "get_projectionMatrix", 0);
    m_camSetProj = p_get_method(camCls, "set_projectionMatrix", 1);
    m_camResetProj = p_get_method(camCls, "ResetProjectionMatrix", 0);
    m_camSetNonJitteredProj = p_get_method(camCls, "set_nonJitteredProjectionMatrix", 1);
    m_camSetJitterTrans = p_get_method(camCls, "set_useJitteredProjectionMatrixForTransparentRendering", 1);
    m_camGetWorldToCam = p_get_method(camCls, "get_worldToCameraMatrix", 0);
    m_compGetTransform = p_get_method(compCls, "get_transform", 0);
    m_tfGetPos = p_get_method(tfCls, "get_position", 0);
    m_tfSetPos = p_get_method(tfCls, "set_position", 1);
    m_tfGetFwd = p_get_method(tfCls, "get_forward", 0);

    if (smCls && p_get_methods && p_method_name && p_method_pcnt && p_method_param && p_type_name) {
        void* iter = nullptr;
        while (void* m = p_get_methods(smCls, &iter)) {
            if (strcmp(p_method_name(m), "LoadScene") == 0 && p_method_pcnt(m) == 1) {
                char* tn = p_type_name(p_method_param(m, 0));
                if (tn && strcmp(tn, "System.String") == 0) {
                    m_sceneLoadStr = m;
                    break;
                }
            }
        }
    }

    if (!m_getAllCameras || !m_camGetProj || !m_camSetProj || !m_camResetProj || !m_camSetNonJitteredProj) {
        LogError("IL2CPPBridge: missing essential Camera projection methods");
        return false;
    }

    m_ready = true;
    LogInfo("IL2CPPBridge initialized (Camera projection + MV methods resolved)");
    return true;
}

void* IL2CPPBridge::FindActive3DCamera(std::string& outName, int& outW, int& outH, float& outFovDeg, float& outNear, float& outFar, bool& outOrtho) {
    void* exc = nullptr;
    auto* arr = reinterpret_cast<Il2CppArray*>(p_invoke(m_getAllCameras, nullptr, nullptr, &exc));
    if (!arr || exc) return nullptr;

    void* bestCam = nullptr;
    for (uintptr_t i = 0; i < arr->max_length && i < 32; ++i) {
        void* cam = arr->items[i];
        if (!cam) continue;

        bool ortho = true;
        if (!InvokeUnbox(m_camGetOrtho, cam, ortho)) continue;
        if (ortho) {
            // The normal gameplay camera is orthographic. The game itself asks for a depth texture on it,
            // and on none of the 2D/menu/overlay cameras. A perspective camera, if there is one, wins.
            int dtm = 0;
            if (bestCam || !InvokeUnbox(m_camGetDTM, cam, dtm) || !(dtm & 1)) continue;
        }

        // Check targetTexture == "MainScreen" (SIGNALIS's 3D low-res target, e.g. 640x360)
        exc = nullptr;
        Il2CppObject* rt = p_invoke(m_camGetTarget, cam, nullptr, &exc);
        if (!rt || exc) continue;

        exc = nullptr;
        std::string rtName = ReadIl2CppStr(p_invoke(m_objGetName, rt, nullptr, &exc));
        if (rtName != "MainScreen") continue;

        int pw = 0, ph = 0;
        float fov = 37.0f, zn = 0.3f, zf = 50.0f;
        InvokeUnbox(m_camGetPW, cam, pw);
        InvokeUnbox(m_camGetPH, cam, ph);
        InvokeUnbox(m_camGetFov, cam, fov);
        InvokeUnbox(m_camGetNear, cam, zn);
        InvokeUnbox(m_camGetFar, cam, zf);
        if (pw < 64 || ph < 64) continue;

        exc = nullptr;
        outName = ReadIl2CppStr(p_invoke(m_objGetName, cam, nullptr, &exc));
        outW = pw; outH = ph; outFovDeg = fov; outNear = zn; outFar = zf; outOrtho = ortho;
        bestCam = cam;
        if (!ortho) break;
    }
    return bestCam;
}

CameraFrameInfo IL2CPPBridge::UpdateMainThread(bool enableDlaa, int jitterPhases, float jitterScale, float jitterSignX, float jitterSignY) {
    CameraFrameInfo info = {};
    if (!m_ready && !Init()) return info;
    p_thread_attach(m_domain);

    std::string camName;
    int w = 0, h = 0;
    float fovDeg = 37.0f, zn = 0.3f, zf = 50.0f;
    bool ortho = false;
    void* cam = FindActive3DCamera(camName, w, h, fovDeg, zn, zf, ortho);
    if (!cam) {
        m_prevCam = nullptr;
        m_hasPrevPose = false;
        return info;
    }

    // Reset projection matrix first so we always start from Unity's clean base projection
    void* exc = nullptr;
    p_invoke(m_camResetProj, cam, nullptr, &exc);

    if (!enableDlaa) {
        m_prevCam = nullptr;
        m_hasPrevPose = false;
        info.valid = false;
        info.width = (uint32_t)w;
        info.height = (uint32_t)h;
        strncpy_s(info.cameraName, camName.c_str(), sizeof(info.cameraName) - 1);
        return info;
    }

    // Enable Depth (1) | MotionVectors (4) ONLY on the 3D MainScreen camera
    int dtm = 0;
    if (InvokeUnbox(m_camGetDTM, cam, dtm) && (dtm & 5) != 5) {
        int newDtm = dtm | 5;
        void* args[1] = { &newDtm };
        exc = nullptr;
        p_invoke(m_camSetDTM, cam, args, &exc);
        LogInfo("Enabled Depth|MotionVectors on 3D camera '%s' (%dx%d, %s)", camName.c_str(), w, h, ortho ? "orthographic" : "perspective");
    }

    // Read base unjittered projection matrix & view matrix to build exact camera reprojection matrix
    Mat4x4 baseProj = {};
    if (!InvokeUnbox(m_camGetProj, cam, baseProj))
        return info;

    if (ortho && fabsf(baseProj.m[5]) > 1e-6f) {
        // The backends want a field of view: use the one that covers the same height at mid depth
        fovDeg = 2.0f * atanf(1.0f / (fabsf(baseProj.m[5]) * 0.5f * (zn + zf))) * (180.0f / 3.14159265358979f);
    }

    // Detect camera switch or large cut/teleport for temporal history reset
    bool needReset = (cam != m_prevCam);
    if (needReset) m_hasPrevVP = false;

    Mat4x4 viewMat = {};
    if (m_camGetWorldToCam && InvokeUnbox(m_camGetWorldToCam, cam, viewMat)) {
        float P_row[16], V_row[16], VP_curr[16];
        ColToRowMajor(baseProj, P_row);
        ColToRowMajor(viewMat, V_row);
        MatMulRowMajor(P_row, V_row, VP_curr);
        if (m_hasPrevVP && !needReset) {
            float invVP[16];
            if (MatInvertRowMajor(VP_curr, invVP)) {
                MatMulRowMajor(m_prevVP, invVP, info.reprojMat);
                info.hasReprojMat = true;
            }
        } else {
            // Identity reprojection on first frame / camera cut
            info.hasReprojMat = true;
        }
        memcpy(m_prevVP, VP_curr, sizeof(m_prevVP));
        m_hasPrevVP = true;
    }
    if (m_compGetTransform && m_tfGetPos && m_tfGetFwd) {
        exc = nullptr;
        void* tf = p_invoke(m_compGetTransform, cam, nullptr, &exc);
        if (tf && !exc) {
            Vec3 pos = {}, fwd = { 0, 0, 1 };
            if (InvokeUnbox(m_tfGetPos, tf, pos) && InvokeUnbox(m_tfGetFwd, tf, fwd)) {
                if (m_hasPrevPose && !needReset) {
                    float dx = pos.x - m_prevPos[0];
                    float dy = pos.y - m_prevPos[1];
                    float dz = pos.z - m_prevPos[2];
                    float distSq = dx * dx + dy * dy + dz * dz;
                    float dot = fwd.x * m_prevFwd[0] + fwd.y * m_prevFwd[1] + fwd.z * m_prevFwd[2];
                    // An orthographic view only jumps when it moves by a good part of the screen height
                    float maxDist = ortho && fabsf(baseProj.m[5]) > 1e-6f ? 0.5f / fabsf(baseProj.m[5]) : 2.0f;
                    if (distSq > maxDist * maxDist || dot < 0.85f) {
                        needReset = true;
                    }
                }
                m_prevPos[0] = pos.x; m_prevPos[1] = pos.y; m_prevPos[2] = pos.z;
                m_prevFwd[0] = fwd.x; m_prevFwd[1] = fwd.y; m_prevFwd[2] = fwd.z;
                m_hasPrevPose = true;
            }
        }
    }
    m_prevCam = cam;

    if (jitterPhases < 2) jitterPhases = 8;
    uint32_t phase = (m_jitterIdx++ % (uint32_t)jitterPhases) + 1;
    // Halton (2, 3) centered in [-0.5, +0.5] pixels
    float jxPx = (Halton(phase, 2) - 0.5f) * jitterScale;
    float jyPx = (Halton(phase, 3) - 0.5f) * jitterScale;

    // Set unjittered projection matrix so Unity's Internal-MotionVectors computes clean unjittered MVs!
    {
        void* args[1] = { &baseProj };
        exc = nullptr;
        p_invoke(m_camSetNonJitteredProj, cam, args, &exc);
    }

    // Apply sub-pixel jitter to projectionMatrix (column-major: m02 = m[8], m12 = m[9])
    // In Unity right-handed perspective, clip.x = m00*x + m02*z, clip.w = -z => ndc.x = ... - m02.
    // Shifting screen pixel by (+jxPx, +jyPx) (where +X=right, +Y=down in DX11) shifts
    // ndc.x by +(2*jxPx/w) => m02 -= (2*jxPx/w),
    // ndc.y by -(2*jyPx/h) => m12 += (2*jyPx/h).
    // We parameterize with jitterSignX/Y for exact empirical calibration.
    Mat4x4 jitProj = baseProj;
    const float ndcJx = jitterSignX * (2.0f * jxPx) / (float)w;
    const float ndcJy = jitterSignY * (2.0f * jyPx) / (float)h;
    if (ortho) {
        // clip.w == 1, so the shift goes into the translation column (m03 = m[12], m13 = m[13]) with the opposite sign
        jitProj.m[12] -= ndcJx;
        jitProj.m[13] -= ndcJy;
    } else {
        jitProj.m[8] += ndcJx;
        jitProj.m[9] += ndcJy;
    }
    {
        void* args[1] = { &jitProj };
        exc = nullptr;
        p_invoke(m_camSetProj, cam, args, &exc);
    }
    if (m_camSetJitterTrans) {
        bool jt = true;
        void* args[1] = { &jt };
        exc = nullptr;
        p_invoke(m_camSetJitterTrans, cam, args, &exc);
    }

    info.valid = true;
    info.width = (uint32_t)w;
    info.height = (uint32_t)h;
    info.fovVertRad = fovDeg * (3.14159265358979f / 180.0f);
    info.nearPlane = zn;
    info.farPlane = zf;
    info.ortho = ortho;
    info.jitterX = jxPx;
    info.jitterY = jyPx;
    info.reset = needReset;
    info.frameSeq = ++m_frameSeq;
    strncpy_s(info.cameraName, camName.c_str(), sizeof(info.cameraName) - 1);
    return info;
}

void IL2CPPBridge::RequestLoadScene(const char* sceneName) {
    if (!m_ready && !Init()) return;
    if (!m_sceneLoadStr || !p_string_new || !sceneName) return;
    p_thread_attach(m_domain);
    void* s = p_string_new(sceneName);
    void* args[1] = { s };
    void* exc = nullptr;
    p_invoke(m_sceneLoadStr, nullptr, args, &exc);
    LogInfo("IL2CPPBridge: LoadScene('%s') exc=%p", sceneName, exc);
}

void IL2CPPBridge::ApplyTestCameraMotion(float dx, float dy, float dz) {
    if (!m_ready || !m_compGetTransform || !m_tfGetPos || !m_tfSetPos) return;
    p_thread_attach(m_domain);
    std::string camName;
    int w = 0, h = 0;
    float fov = 0, zn = 0, zf = 0;
    bool ortho = false;
    void* cam = FindActive3DCamera(camName, w, h, fov, zn, zf, ortho);
    if (!cam) return;
    void* exc = nullptr;
    void* tf = p_invoke(m_compGetTransform, cam, nullptr, &exc);
    if (!tf || exc) return;
    Vec3 pos = {};
    if (!InvokeUnbox(m_tfGetPos, tf, pos)) return;
    pos.x += dx; pos.y += dy; pos.z += dz;
    void* args[1] = { &pos };
    p_invoke(m_tfSetPos, tf, args, &exc);
}

} // namespace SignalisDLAA
