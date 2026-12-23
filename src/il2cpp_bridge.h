#pragma once

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>
#include <string>

namespace SignalisDLAA {

struct CameraFrameInfo {
    bool valid = false;
    uint32_t width = 640;
    uint32_t height = 360;
    float fovVertRad = 0.64577f;
    float nearPlane = 0.3f;
    float farPlane = 50.0f;
    bool ortho = false;   // orthographic camera: hardware depth is linear, clip.w == 1
    float jitterX = 0.0f; // in pixels, [-0.5, +0.5]
    float jitterY = 0.0f;
    bool reset = false;
    uint64_t frameSeq = 0;
    char cameraName[64] = {};
    bool hasReprojMat = false;
    float reprojMat[16] = {
        1,0,0,0,
        0,1,0,0,
        0,0,1,0,
        0,0,0,1
    };
};

class IL2CPPBridge {
public:
    bool Init();
    bool IsReady() const { return m_ready; }

    // Must be called on Unity's Main Thread (e.g., from WndProc before PlayerLoop renders).
    // Enables Depth|MotionVectors on the active 3D camera (perspective or orthographic) targeting MainScreen,
    // applies Halton sub-pixel jitter (with unjittered nonJitteredProjectionMatrix),
    // and fills out CameraFrameInfo.
    CameraFrameInfo UpdateMainThread(bool enableDlaa, int jitterPhases, float jitterScale, float jitterSignX, float jitterSignY);

    // Optional off-screen test helpers (only invoked when env vars request automated testing)
    void RequestLoadScene(const char* sceneName);
    void ApplyTestCameraMotion(float dx, float dy, float dz);

private:
    bool ResolveMethods();
    void* FindActive3DCamera(std::string& outName, int& outW, int& outH, float& outFovDeg, float& outNear, float& outFar, bool& outOrtho);

    bool m_ready = false;
    HMODULE m_ga = nullptr;
    void* m_domain = nullptr;
    void* m_coreImg = nullptr;

    // Cached IL2CPP method pointers
    void* m_getAllCameras = nullptr;
    void* m_objGetName = nullptr;
    void* m_camGetPW = nullptr;
    void* m_camGetPH = nullptr;
    void* m_camGetOrtho = nullptr;
    void* m_camGetFov = nullptr;
    void* m_camGetNear = nullptr;
    void* m_camGetFar = nullptr;
    void* m_camGetDTM = nullptr;
    void* m_camSetDTM = nullptr;
    void* m_camGetTarget = nullptr;
    void* m_camGetProj = nullptr;
    void* m_camSetProj = nullptr;
    void* m_camResetProj = nullptr;
    void* m_camSetNonJitteredProj = nullptr;
    void* m_camSetJitterTrans = nullptr;
    void* m_camGetWorldToCam = nullptr;
    void* m_compGetTransform = nullptr;
    void* m_tfGetPos = nullptr;
    void* m_tfSetPos = nullptr;
    void* m_tfGetFwd = nullptr;
    void* m_sceneLoadStr = nullptr;

    void* m_prevCam = nullptr;
    float m_prevPos[3] = { 0, 0, 0 };
    float m_prevFwd[3] = { 0, 0, 1 };
    float m_prevVP[16] = {};
    bool m_hasPrevVP = false;
    bool m_hasPrevPose = false;
    uint32_t m_jitterIdx = 0;
    uint64_t m_frameSeq = 0;
};

} // namespace SignalisDLAA
