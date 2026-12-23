#pragma once

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>
#include <cstdint>
#include <string>

namespace SignalisDLAA {

enum class BackendType : int {
    Auto = 0,
    FSR4 = 1,
    DLSS = 2,
    FSR3 = 3,
    Off  = 4
};

struct SRSettings {
    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
    uint32_t outputWidth = 0;
    uint32_t outputHeight = 0;
    bool hdr = true;
    bool invertedDepth = true;
    bool autoExposure = true;
    bool mvsJittered = false;
    float mvScaleX = -640.0f;
    float mvScaleY = 360.0f;
    int dlssPreset = 0; // 0 = Default, 5 = E, 10 = J, 11 = K

    bool operator==(const SRSettings& o) const {
        return renderWidth == o.renderWidth &&
               renderHeight == o.renderHeight &&
               outputWidth == o.outputWidth &&
               outputHeight == o.outputHeight &&
               hdr == o.hdr &&
               invertedDepth == o.invertedDepth &&
               autoExposure == o.autoExposure &&
               mvsJittered == o.mvsJittered &&
               dlssPreset == o.dlssPreset;
    }
    bool operator!=(const SRSettings& o) const { return !(*this == o); }
};

struct SRDrawData {
    ID3D11Texture2D* colorIn = nullptr;
    ID3D11Texture2D* colorOut = nullptr;
    ID3D11Texture2D* depth = nullptr;
    ID3D11Texture2D* motionVectors = nullptr;
    float jitterX = 0.0f;
    float jitterY = 0.0f;
    float mvScaleX = -640.0f;
    float mvScaleY = 360.0f;
    float fovVertRad = 0.64577f; // ~37 deg
    float nearPlane = 0.3f;
    float farPlane = 50.0f;
    bool ortho = false;
    float frameTimeMs = 16.666f;
    float sharpness = -1.0f; // < 0 disables sharpening
    bool reset = false;
    // Row-major 4x4 reprojection matrix: prevClip = reprojMat * currClip (for Luma-style camera MV fill from hardware depth)
    bool hasReprojMat = false;
    float reprojMat[16] = {
        1,0,0,0,
        0,1,0,0,
        0,0,1,0,
        0,0,0,1
    };
};

class ISRBackend {
public:
    virtual ~ISRBackend() = default;
    virtual const char* Name() const = 0;
    virtual std::string ProviderVersion() const = 0;
    virtual bool IsSupported() const = 0;
    virtual bool Init(ID3D11Device* device, IDXGIAdapter* adapter, const wchar_t* moduleDir) = 0;
    virtual void Deinit() = 0;
    virtual bool UpdateSettings(ID3D11DeviceContext* ctx, const SRSettings& settings) = 0;
    virtual int GetJitterPhaseCount() const = 0;
    virtual bool Draw(ID3D11DeviceContext* ctx, const SRDrawData& draw) = 0;
    virtual ID3D11Texture2D* DebugGetFilledMV() const { return nullptr; }
};

inline float Halton(uint32_t index, uint32_t base) {
    float f = 1.0f;
    float r = 0.0f;
    while (index > 0) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(index % base);
        index /= base;
    }
    return r;
}

void LogInfo(const char* fmt, ...);
void LogWarn(const char* fmt, ...);
void LogError(const char* fmt, ...);

} // namespace SignalisDLAA
