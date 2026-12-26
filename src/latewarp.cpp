#include <DirectXMath.h>
#include "latewarp.h"
#include <nvsdk_ngx.h>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>

namespace {
// NVIDIA's public sample application id; NGX accepts it for local development.
constexpr unsigned long long kAppId = 231313132ull;
constexpr NVSDK_NGX_Feature kLatewarpFeature = NVSDK_NGX_Feature_Reserved15;  // 15

void setSubrect(NVSDK_NGX_Parameter* p, const char* key, uint32_t w, uint32_t h) {
    char name[128];
    snprintf(name, sizeof(name), "%s.Subrect.Base.X", key); p->Set(name, 0u);
    snprintf(name, sizeof(name), "%s.Subrect.Base.Y", key); p->Set(name, 0u);
    snprintf(name, sizeof(name), "%s.Subrect.Width", key);  p->Set(name, w);
    snprintf(name, sizeof(name), "%s.Subrect.Height", key); p->Set(name, h);
}
void NVSDK_CONV ngxLogCallback(const char* message, NVSDK_NGX_Logging_Level level, NVSDK_NGX_Feature source) {
    if (!message || !message[0]) return;
    if (level >= NVSDK_NGX_LOGGING_LEVEL_ON || source == kLatewarpFeature) {
        logf("Frame Warp KCD2: [NGX f=%d] %s", static_cast<int>(source), message);
    }
}
}  // namespace

bool Latewarp::check(uint32_t result, const char* what) {
    lastResult_ = result;
    if (NVSDK_NGX_SUCCEED(static_cast<NVSDK_NGX_Result>(result))) return true;
    char buf[160];
    snprintf(buf, sizeof(buf), "%s failed: 0x%08X", what, result);
    status_ = buf;
    logf("Frame Warp KCD2: NGX: %s", buf);
    return false;
}

bool Latewarp::init(ID3D12Device* device, const std::wstring& featureDir, const std::wstring& logDir) {
    if (tried_) return supported_;
    tried_ = true;
    device_ = device;

    const std::filesystem::path baseDir(featureDir);
    const std::filesystem::path slRuntimeDir = baseDir / L"KCD2FrameGeneration" / L"runtime";
    const std::filesystem::path sharedDir = baseDir.parent_path() / L"Win64Shared";

    std::vector<std::wstring> searchDirs;
    auto addDir = [&](const std::filesystem::path& dir) {
        std::error_code ec;
        if (std::filesystem::is_directory(dir, ec)) {
            searchDirs.push_back(dir.wstring());
        }
    };
    addDir(slRuntimeDir);
    addDir(sharedDir);
    addDir(baseDir);

    bool foundDll = false;
    for (const auto& dir : searchDirs) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(std::filesystem::path(dir) / L"nvngx_latewarp.dll", ec)) {
            foundDll = true;
            break;
        }
    }
    if (!foundDll) {
        status_ = "nvngx_latewarp.dll not found in KCD2FrameGeneration\\runtime, Win64Shared, or game folder";
        logf("Frame Warp KCD2: %s", status_.c_str());
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(logDir, ec);

    std::vector<const wchar_t*> pathPtrs;
    pathPtrs.reserve(searchDirs.size());
    for (const auto& s : searchDirs) pathPtrs.push_back(s.c_str());

    NVSDK_NGX_FeatureCommonInfo common{};
    common.PathListInfo.Path = pathPtrs.data();
    common.PathListInfo.Length = static_cast<unsigned int>(pathPtrs.size());
    common.LoggingInfo.LoggingCallback = &ngxLogCallback;
    common.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;

    // Never shut down NGX from here: KCD2 and KCD2FrameGeneration share NGX on this device.
    if (!check(NVSDK_NGX_D3D12_Init(kAppId, logDir.c_str(), device, &common, NVSDK_NGX_Version_API), "NGX init")) return false;
    if (!check(NVSDK_NGX_D3D12_AllocateParameters(&params_), "allocate parameters")) return false;

    NVSDK_NGX_Parameter* caps = nullptr;
    if (NVSDK_NGX_SUCCEED(NVSDK_NGX_D3D12_GetCapabilityParameters(&caps)) && caps) {
        int avail = -1, needsDriver = -1;
        caps->Get("Latewarp.Available", &avail);
        caps->Get("Latewarp.NeedsUpdatedDriver", &needsDriver);
        logf("Frame Warp KCD2: NGX capability query: Latewarp.Available=%d, NeedsUpdatedDriver=%d", avail, needsDriver);
    }

    supported_ = true;
    status_ = "ready";
    logf("Frame Warp KCD2: NGX initialised for the add-on");
    return true;
}

void Latewarp::releaseFeature() {
    if (feature_) {
        NVSDK_NGX_D3D12_ReleaseFeature(feature_);
        feature_ = nullptr;
    }
    width_ = height_ = 0;
}

void Latewarp::buildMatrixBuffer(float out[32], const float* targetWorldToView, const float* targetViewToClip,
                                 const float* renderedWorldToView, const float* renderedViewToClip) {
    using namespace DirectX;
    // Row-vector math: clip_target * inverse(VP_target) = world; world * VP_rendered = clip in the rendered frame.
    const XMMATRIX vpTarget = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(targetWorldToView)) *
                              XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(targetViewToClip));
    const XMMATRIX vpRendered = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(renderedWorldToView)) *
                                XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(renderedViewToClip));
    const XMMATRIX m = XMMatrixInverse(nullptr, vpTarget) * vpRendered;
    XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out), m);
    XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out + 16), XMMatrixInverse(nullptr, m));
}

bool Latewarp::evaluate(ID3D12GraphicsCommandList* list, const WarpInputs& in) {
    if (!supported_) return false;
    if (!in.colour || !in.depth || !in.output || !in.renderedWorldToView || !in.renderedViewToClip ||
        !in.targetWorldToView || !in.targetViewToClip) {
        status_ = "missing inputs";
        return false;
    }
    NVSDK_NGX_Parameter* p = params_;
    if (!feature_ || width_ != in.width || height_ != in.height) {
        releaseFeature();
        p->Set("Latewarp.Output.Width", in.width);
        p->Set("Latewarp.Output.Height", in.height);
        if (!check(NVSDK_NGX_D3D12_CreateFeature(list, kLatewarpFeature, p, &feature_), "create feature")) {
            feature_ = nullptr;
            supported_ = false;
            return false;
        }
        width_ = in.width;
        height_ = in.height;
        logf("Frame Warp KCD2: NVIDIA Latewarp (NGX 15) created for %ux%u", width_, height_);
    }

    p->Set("Latewarp.Backbuffer", in.uiColorAlpha ? in.backbuffer : nullptr);
    p->Set("Latewarp.HudlessColor", in.colour);
    p->Set("Latewarp.UIColorAlpha", in.backbuffer ? in.uiColorAlpha : nullptr);
    p->Set("Depth", in.depth);
    p->Set("MotionVectors", static_cast<ID3D12Resource*>(nullptr));
    p->Set("Latewarp.NoWarpMask", in.noWarpMask);
    p->Set("Output", in.output);
    setSubrect(p, "Latewarp.HudlessColor", in.width, in.height);
    setSubrect(p, "Latewarp.Depth", in.depthWidth ? in.depthWidth : in.width, in.depthHeight ? in.depthHeight : in.height);
    setSubrect(p, "Latewarp.Output", in.width, in.height);
    setSubrect(p, "Latewarp.Backbuffer", in.width, in.height);
    setSubrect(p, "Latewarp.UIColorAlpha", in.width, in.height);
    setSubrect(p, "Latewarp.NoWarpMask", in.noWarpMask ? in.maskWidth : 0, in.noWarpMask ? in.maskHeight : 0);

    p->Set("Latewarp.MatrixBuffer", static_cast<void*>(in.matrixBuffer));
    memcpy(mats_[0], in.targetWorldToView, sizeof(float) * 16);
    memcpy(mats_[1], in.targetViewToClip, sizeof(float) * 16);
    memcpy(mats_[2], in.renderedWorldToView, sizeof(float) * 16);
    memcpy(mats_[3], in.renderedViewToClip, sizeof(float) * 16);
    p->Set("Latewarp.WorldToViewMatrix", static_cast<void*>(mats_[0]));
    p->Set("Latewarp.ViewToClipMatrix", static_cast<void*>(mats_[1]));
    p->Set("Latewarp.PrevRenderedWorldToViewMatrix", static_cast<void*>(mats_[2]));
    p->Set("Latewarp.PrevRenderedViewToClipMatrix", static_cast<void*>(mats_[3]));

    p->Set("Latewarp.DepthInverted", in.depthInverted ? 1u : 0u);
    p->Set("Latewarp.EvalFlags", 0u);
    p->Set("Latewarp.UsePremultiplyUIAlpha", 0u);
    p->Set("Latewarp.IsRenderedFrame", 0u);
    p->Set("Latewarp.FrameID", ++frameId_);

    if (!check(NVSDK_NGX_D3D12_EvaluateFeature(list, feature_, p, nullptr), "evaluate")) return false;
    status_ = "ok";
    return true;
}
