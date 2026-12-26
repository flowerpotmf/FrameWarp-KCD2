#pragma once
// Thin wrapper around NVIDIA Reflex 2 Frame Warp ("Latewarp"), called directly through NGX on D3D12.
// Adapted from chasmlol/reflex2-framewarp-reshade (MIT).
//
// Frame Warp ships as nvngx_latewarp.dll and is NGX feature id 15 (NVSDK_NGX_Feature_Reserved15).
// Matrices are 16 floats, row-major, row-vector convention:
//   clip = worldPos * WorldToView * ViewToClip
#include <d3d12.h>
#include <cstdint>
#include <string>

struct NVSDK_NGX_Parameter;
struct NVSDK_NGX_Handle;

struct WarpInputs {
    // Inputs must be in NON_PIXEL_SHADER_RESOURCE, output in UNORDERED_ACCESS.
    ID3D12Resource* colour = nullptr;       // scene picture to warp (HUD-less if backbuffer+uiColorAlpha supplied)
    ID3D12Resource* depth = nullptr;        // device depth (R32_FLOAT or R16_UNORM)
    ID3D12Resource* output = nullptr;       // warped result (same format as colour/backbuffer)
    // Optional, both or neither: full presented picture (with HUD) and HUD coverage in alpha channel (.a).
    // Latewarp leaves HUD pixels stationary:
    //   out = backbuffer(here) + (colour(warped_from) - colour(here)) * (1 - ui.alpha(here))
    ID3D12Resource* backbuffer = nullptr;
    ID3D12Resource* uiColorAlpha = nullptr;
    // Optional: red > 0 marks a pixel Latewarp leaves stationary (viewmodel/arms/weapon).
    ID3D12Resource* noWarpMask = nullptr;
    uint32_t maskWidth = 0, maskHeight = 0;
    uint32_t width = 0, height = 0;
    uint32_t depthWidth = 0, depthHeight = 0;
    bool depthInverted = true;
    // "rendered" = camera the picture was drawn with, "target" = camera to warp to.
    const float* renderedWorldToView = nullptr;
    const float* renderedViewToClip = nullptr;
    const float* targetWorldToView = nullptr;
    const float* targetViewToClip = nullptr;
    // Optional 128-byte GPU upload buffer (Latewarp.MatrixBuffer) read at GPU warp time.
    ID3D12Resource* matrixBuffer = nullptr;
};

class Latewarp {
public:
    bool init(ID3D12Device* device, const std::wstring& featureDir, const std::wstring& logDir);
    bool evaluate(ID3D12GraphicsCommandList* list, const WarpInputs& in);
    void releaseFeature();  // caller must ensure GPU is idle
    // 32 floats of Latewarp.MatrixBuffer: [0..15] M = target clip -> rendered clip, [16..31] inverse(M).
    static void buildMatrixBuffer(float out[32], const float* targetWorldToView, const float* targetViewToClip,
                                  const float* renderedWorldToView, const float* renderedViewToClip);

    bool ready() const { return supported_; }
    bool tried() const { return tried_; }
    const std::string& status() const { return status_; }
    uint32_t lastResult() const { return lastResult_; }

private:
    bool check(uint32_t result, const char* what);
    ID3D12Device* device_ = nullptr;
    NVSDK_NGX_Parameter* params_ = nullptr;
    NVSDK_NGX_Handle* feature_ = nullptr;
    uint32_t width_ = 0, height_ = 0, frameId_ = 0, lastResult_ = 0;
    bool tried_ = false, supported_ = false;
    float mats_[4][16] = {};
    std::string status_ = "not initialised";
};

void logf(const char* fmt, ...);
