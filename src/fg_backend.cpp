#include "fg_backend.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>

namespace edpe {

namespace {

bool isFiniteMatrix(const float* m, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (!std::isfinite(m[i])) return false;
    }
    return true;
}

void mulMat4RowMajorDouble(const double (&a)[16], const double (&b)[16], double (&out)[16]) {
    double tmp[16]{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            double sum = 0.0;
            for (int k = 0; k < 4; ++k) {
                sum += a[r * 4 + k] * b[k * 4 + c];
            }
            tmp[r * 4 + c] = sum;
        }
    }
    std::copy_n(tmp, 16, out);
}

void buildProjAndInvProjDouble(const CameraProjection& cam, double (&viewToClip)[16], double (&clipToView)[16]) {
    // Row-vector infinite reversed-Z +Z forward:
    // [x y z 1] * P = [x*sx, y*sy, depthB, z] -> after /w (= z): (x*sx/z, y*sy/z, depthB/z)
    std::fill_n(viewToClip, 16, 0.0);
    viewToClip[0] = static_cast<double>(cam.scaleX);
    viewToClip[5] = static_cast<double>(cam.scaleY);
    viewToClip[11] = 1.0;                            // w_clip = z_view
    viewToClip[14] = static_cast<double>(cam.depthB); // z_clip = depthB

    // Inverse: [nx, ny, nz, 1] * invP = [nx/sx, ny/sy, 1, nz/depthB] -> after /w (= nz/depthB):
    // view = [nx*depthB/(sx*nz), ny*depthB/(sy*nz), depthB/nz]
    std::fill_n(clipToView, 16, 0.0);
    clipToView[0] = 1.0 / static_cast<double>(cam.scaleX);
    clipToView[5] = 1.0 / static_cast<double>(cam.scaleY);
    clipToView[11] = 1.0 / static_cast<double>(cam.depthB);
    clipToView[14] = 1.0;
}

class StubUnavailableFgBackend : public IFrameGenerationBackend {
public:
    StubUnavailableFgBackend(FrameGenerationBackend type, const wchar_t* label, const wchar_t* reason)
        : type_(type), label_(label), reason_(reason) {}

    FrameGenerationBackend backendType() const override { return type_; }
    const wchar_t* name() const override { return label_; }
    bool isAvailable() const override { return false; }
    const wchar_t* unavailableReason() const override { return reason_; }
    uint32_t maxFramesToGenerate() const override { return 0; }
    bool isDynamicMfgSupported() const override { return false; }
    bool initialize(D3D12ProxyPresenter* /*presenter*/) override { return false; }
    void shutdown() override {}
    bool evaluate(ID3D12GraphicsCommandList* /*cmdList*/,
                  const FrameGenerationInputs& /*inputs*/,
                  bool /*enabled*/,
                  uint32_t /*requestedExtraFrames*/,
                  uint32_t* outGeneratedFrames) override {
        if (outGeneratedFrames) *outGeneratedFrames = 0;
        return false;
    }
    void resetHistory() override {}

private:
    FrameGenerationBackend type_;
    const wchar_t* label_;
    const wchar_t* reason_;
};

} // namespace

bool FrameGenerationInputs::isValid(const wchar_t** outReason) const {
    if (!renderWidth || !renderHeight || !outputWidth || !outputHeight) {
        if (outReason) *outReason = L"FG dimensions must be non-zero";
        return false;
    }
    if (renderWidth > outputWidth || renderHeight > outputHeight) {
        if (outReason) *outReason = L"FG render dimensions exceed output dimensions";
        return false;
    }
    if (!hudlessColor && !packedUiColorAndAlpha && !finalBackbuffer) {
        if (outReason) *outReason = L"FG color/UI resource missing";
        return false;
    }
    if (!depth) {
        if (outReason) *outReason = L"FG depth resource missing";
        return false;
    }
    if (!motionVectors) {
        if (outReason) *outReason = L"FG motionVectors resource missing";
        return false;
    }
    if (!std::isfinite(jitterX) || !std::isfinite(jitterY)) {
        if (outReason) *outReason = L"FG jitter must be finite";
        return false;
    }
    if (!std::isfinite(frameTimeMs) || frameTimeMs < 0.0f) {
        if (outReason) *outReason = L"FG frameTimeMs must be non-negative and finite";
        return false;
    }
    if (frameIndex == 0) {
        if (outReason) *outReason = L"FG frameIndex must be >= 1";
        return false;
    }
    if (!(cameraNow.depthB > 0.0f && cameraNow.scaleX > 0.0f && cameraNow.scaleY > 0.0f) ||
        !(cameraPrevious.depthB > 0.0f && cameraPrevious.scaleX > 0.0f && cameraPrevious.scaleY > 0.0f) ||
        !isFiniteMatrix(cameraNow.worldFromView, 12) ||
        !isFiniteMatrix(cameraPrevious.worldFromView, 12)) {
        if (outReason) *outReason = L"FG camera state invalid";
        return false;
    }
    return true;
}

bool computeFgCameraMatrices(const CameraProjection& now,
                             const CameraProjection& previous,
                             FgCameraMatrices* outMatrices) {
    if (!outMatrices) return false;
    if (!(now.depthB > 0.0f && now.scaleX > 0.0f && now.scaleY > 0.0f) ||
        !(previous.depthB > 0.0f && previous.scaleX > 0.0f && previous.scaleY > 0.0f) ||
        !isFiniteMatrix(now.worldFromView, 12) ||
        !isFiniteMatrix(previous.worldFromView, 12)) {
        return false;
    }

    double nowProj[16]{}, nowInvProj[16]{};
    double prevProj[16]{}, prevInvProj[16]{};
    buildProjAndInvProjDouble(now, nowProj, nowInvProj);
    buildProjAndInvProjDouble(previous, prevProj, prevInvProj);

    // Compose relative view transforms in double precision using relative camera
    // displacement d = t_now - t_prev to prevent float32 cancellation at large world coords.
    const float* nw = now.worldFromView;
    const float* pw = previous.worldFromView;
    const double dx = static_cast<double>(nw[3]) - static_cast<double>(pw[3]);
    const double dy = static_cast<double>(nw[7]) - static_cast<double>(pw[7]);
    const double dz = static_cast<double>(nw[11]) - static_cast<double>(pw[11]);

    double vNowToPrev[16]{};
    double vPrevToNow[16]{};
    for (int r = 0; r < 3; ++r) {
        const double nr0 = static_cast<double>(nw[r]);
        const double nr1 = static_cast<double>(nw[r + 4]);
        const double nr2 = static_cast<double>(nw[r + 8]);
        for (int c = 0; c < 3; ++c) {
            const double pc0 = static_cast<double>(pw[c]);
            const double pc1 = static_cast<double>(pw[c + 4]);
            const double pc2 = static_cast<double>(pw[c + 8]);
            const double rot = nr0 * pc0 + nr1 * pc1 + nr2 * pc2;
            vNowToPrev[r * 4 + c] = rot;
            vPrevToNow[c * 4 + r] = rot;
        }
    }
    for (int c = 0; c < 3; ++c) {
        vNowToPrev[12 + c] = dx * static_cast<double>(pw[c]) +
                             dy * static_cast<double>(pw[c + 4]) +
                             dz * static_cast<double>(pw[c + 8]);
        vPrevToNow[12 + c] = -(dx * static_cast<double>(nw[c]) +
                               dy * static_cast<double>(nw[c + 4]) +
                               dz * static_cast<double>(nw[c + 8]));
    }
    vNowToPrev[15] = 1.0;
    vPrevToNow[15] = 1.0;

    // clipNow -> viewNow -> viewPrev -> clipPrev
    double t1[16]{}, clipToPrevClipD[16]{}, prevClipToClipD[16]{};
    mulMat4RowMajorDouble(nowInvProj, vNowToPrev, t1);
    mulMat4RowMajorDouble(t1, prevProj, clipToPrevClipD);

    // clipPrev -> viewPrev -> viewNow -> clipNow
    mulMat4RowMajorDouble(prevInvProj, vPrevToNow, t1);
    mulMat4RowMajorDouble(t1, nowProj, prevClipToClipD);

    for (int i = 0; i < 16; ++i) {
        outMatrices->viewToClip[i] = static_cast<float>(nowProj[i]);
        outMatrices->clipToView[i] = static_cast<float>(nowInvProj[i]);
        outMatrices->clipToPrevClip[i] = static_cast<float>(clipToPrevClipD[i]);
        outMatrices->prevClipToClip[i] = static_cast<float>(prevClipToClipD[i]);
    }
    if (!isFiniteMatrix(outMatrices->viewToClip, 16) ||
        !isFiniteMatrix(outMatrices->clipToView, 16) ||
        !isFiniteMatrix(outMatrices->clipToPrevClip, 16) ||
        !isFiniteMatrix(outMatrices->prevClipToClip, 16)) {
        return false;
    }

    outMatrices->position = cameraPosition(now);
    outMatrices->right = cameraRight(now);
    outMatrices->up = cameraUp(now);
    outMatrices->forward = cameraForward(now);
    outMatrices->verticalFovRad = 2.0f * std::atan(1.0f / now.scaleY);
    outMatrices->aspectRatio = now.scaleY / now.scaleX;
    outMatrices->nearPlane = now.depthB;
    return true;
}

FrameGenerationManager::FrameGenerationManager() {
    backends_[static_cast<size_t>(FrameGenerationBackend::Off)] =
        std::make_unique<NullFrameGenBackend>();
    backends_[static_cast<size_t>(FrameGenerationBackend::AmdFsrFg)] =
        std::make_unique<StubUnavailableFgBackend>(
            FrameGenerationBackend::AmdFsrFg,
            L"AMD FSR Frame Generation",
            L"FidelityFX FG SDK (amd_fidelityfx_framegeneration.dll) not staged yet (Phase 14)");
    backends_[static_cast<size_t>(FrameGenerationBackend::NvidiaDlssG)] =
        std::make_unique<StubUnavailableFgBackend>(
            FrameGenerationBackend::NvidiaDlssG,
            L"NVIDIA DLSS Frame Generation",
            L"NVIDIA Streamline SDK (sl.interposer.dll / sl.dlss_g.dll) not staged yet (Phase 15)");
}

void FrameGenerationManager::registerBackend(std::unique_ptr<IFrameGenerationBackend> backend) {
    if (!backend) return;
    const size_t idx = static_cast<size_t>(backend->backendType());
    if (idx < std::size(backends_)) {
        if (selected_ == backend->backendType() && backends_[idx]) {
            backends_[idx]->shutdown();
        }
        backends_[idx] = std::move(backend);
    }
}

bool FrameGenerationManager::selectBackend(FrameGenerationBackend backend, D3D12ProxyPresenter* presenter) {
    const size_t nextIdx = static_cast<size_t>(backend);
    if (nextIdx >= std::size(backends_) || !backends_[nextIdx]) {
        selected_ = FrameGenerationBackend::Off;
        return false;
    }
    if (selected_ != backend) {
        const size_t curIdx = static_cast<size_t>(selected_);
        if (curIdx < std::size(backends_) && backends_[curIdx]) {
            backends_[curIdx]->shutdown();
        }
    }
    if (backend == FrameGenerationBackend::Off) {
        selected_ = FrameGenerationBackend::Off;
        hasLastFrameIndex_ = false;
        return true;
    }
    if (D3D12ProxyPresenter::isCrossApiPresentBlockedByRenderDoc()) {
        std::swprintf(diagnostics_.statusMessage, 256,
                      L"Blocked under Windows RenderDoc (cross-API shared handles unsupported)");
        selected_ = FrameGenerationBackend::Off;
        return false;
    }
    if (!backends_[nextIdx]->isAvailable() || !presenter || !backends_[nextIdx]->initialize(presenter)) {
        std::swprintf(diagnostics_.statusMessage, 256, L"%ls",
                      backends_[nextIdx]->unavailableReason());
        selected_ = FrameGenerationBackend::Off;
        return false;
    }
    selected_ = backend;
    hasLastFrameIndex_ = false;
    return true;
}

void FrameGenerationManager::shutdown() {
    for (auto& b : backends_) {
        if (b) b->shutdown();
    }
    selected_ = FrameGenerationBackend::Off;
    hasLastFrameIndex_ = false;
}

bool FrameGenerationManager::evaluate(ID3D12GraphicsCommandList* cmdList,
                                      const FrameGenerationInputs& inputs,
                                      bool userEnabled) {
    diagnostics_.didRun = false;
    diagnostics_.backend = selected_;
    diagnostics_.enabled = false;
    diagnostics_.generatedFramesThisCycle = 0;
    diagnostics_.presentedFramesThisCycle = 1;
    diagnostics_.success = false;
    diagnostics_.renderWidth = inputs.renderWidth;
    diagnostics_.renderHeight = inputs.renderHeight;
    diagnostics_.outputWidth = inputs.outputWidth;
    diagnostics_.outputHeight = inputs.outputHeight;
    diagnostics_.frameIndex = inputs.frameIndex;
    diagnostics_.renderedFps = (inputs.frameTimeMs > 0.0f) ? (1000.0f / inputs.frameTimeMs) : 0.0f;
    diagnostics_.presentedFps = diagnostics_.renderedFps;

    auto standDownBackend = [&]() {
        if (selected_ == FrameGenerationBackend::Off) return;
        auto* backend = backends_[static_cast<size_t>(selected_)].get();
        if (backend && backend->isAvailable() && cmdList) {
            FrameGenerationInputs standDownInputs = inputs;
            standDownInputs.isPauseOrMenu = true;
            uint32_t dummyGen = 0;
            backend->evaluate(cmdList, standDownInputs, false, 0, &dummyGen);
        }
    };

    if (!userEnabled || selected_ == FrameGenerationBackend::Off) {
        standDownBackend();
        hasLastFrameIndex_ = false;
        std::swprintf(diagnostics_.statusMessage, 256, L"Off");
        diagnostics_.success = true;
        return true;
    }

    if (D3D12ProxyPresenter::isCrossApiPresentBlockedByRenderDoc()) {
        std::swprintf(diagnostics_.statusMessage, 256,
                      L"Bypassed under Windows RenderDoc");
        return false;
    }

    if (inputs.isPauseOrMenu) {
        standDownBackend();
        hasLastFrameIndex_ = false;
        std::swprintf(diagnostics_.statusMessage, 256, L"Stand down (menu/loading)");
        diagnostics_.success = true;
        return true;
    }

    const wchar_t* reason = nullptr;
    if (!inputs.isValid(&reason)) {
        standDownBackend();
        std::swprintf(diagnostics_.statusMessage, 256, L"Bypassed: %ls",
                      reason ? reason : L"invalid inputs");
        hasLastFrameIndex_ = false;
        return false;
    }

    // FidelityFX & Streamline require monotonic +1 frame IDs; gaps force history reset.
    FrameGenerationInputs sanitized = inputs;
    if (!hasLastFrameIndex_ || inputs.frameIndex != lastFrameIndex_ + 1) {
        sanitized.reset = true;
    }
    lastFrameIndex_ = inputs.frameIndex;
    hasLastFrameIndex_ = true;
    diagnostics_.reset = sanitized.reset;

    auto* backend = backends_[static_cast<size_t>(selected_)].get();
    if (!backend || !backend->isAvailable()) {
        std::swprintf(diagnostics_.statusMessage, 256, L"Unavailable");
        return false;
    }

    uint32_t generated = 0;
    const bool ok = backend->evaluate(cmdList, sanitized, true, requestedExtraFrames_, &generated);
    diagnostics_.didRun = true;
    diagnostics_.success = ok;
    if (!ok) {
        generated = 0;
        std::swprintf(diagnostics_.statusMessage, 256, L"FG backend evaluate failed (fail-open)");
        return false;
    }

    const bool presentsReal = backend->presentsRealFrame();
    const uint32_t presentedPerCycle = (std::max)(1u, (presentsReal ? 1u : 0u) + generated);

    diagnostics_.enabled = true;
    diagnostics_.generatedFramesThisCycle = generated;
    diagnostics_.presentedFramesThisCycle = presentedPerCycle;
    totalGeneratedFrames_ += generated;
    diagnostics_.totalGeneratedFrames = totalGeneratedFrames_;
    diagnostics_.presentedFps = diagnostics_.renderedFps * static_cast<float>(presentedPerCycle);
    std::swprintf(diagnostics_.statusMessage, 256,
                  presentsReal ? L"%ls (%ux)" : L"%ls (%ux interp-only)",
                  backend->name(), presentedPerCycle);
    return true;
}

const IFrameGenerationBackend* FrameGenerationManager::activeBackend() const {
    return getBackend(selected_);
}

IFrameGenerationBackend* FrameGenerationManager::getBackend(FrameGenerationBackend backend) {
    const size_t idx = static_cast<size_t>(backend);
    return (idx < std::size(backends_)) ? backends_[idx].get() : nullptr;
}

const IFrameGenerationBackend* FrameGenerationManager::getBackend(FrameGenerationBackend backend) const {
    const size_t idx = static_cast<size_t>(backend);
    return (idx < std::size(backends_)) ? backends_[idx].get() : nullptr;
}

} // namespace edpe
