#include "idle_resource_slot.h"
#include "shadow_atlas_probe.h"
#include "stutter_probe.h"
#include "ui_layer.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <cstdio>

using Microsoft::WRL::ComPtr;

namespace {

int fail(int code, const char* msg) {
    std::fprintf(stderr, "idle_vram_release_test FAIL [%d]: %s\n", code, msg);
    return code;
}

// Attached via SetPrivateDataInterface to verify exact COM refcount == 0 destruction.
struct __declspec(uuid("B4E31F82-7A9C-4E53-9A4D-2C6F8E1D3B01")) DestructionProbe : IUnknown {
    std::atomic<ULONG> refs{1};
    bool* destroyedFlag = nullptr;

    explicit DestructionProbe(bool* flag) : destroyedFlag(flag) {}
    ~DestructionProbe() {
        if (destroyedFlag) *destroyedFlag = true;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(DestructionProbe)) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return refs.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = refs.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (r == 0u) delete this;
        return r;
    }
};

void attachProbe(ID3D11Resource* res, bool* destroyedFlag) {
    *destroyedFlag = false;
    auto* probe = new DestructionProbe(destroyedFlag);
    res->SetPrivateDataInterface(__uuidof(DestructionProbe), probe);
    probe->Release(); // Texture now owns the sole reference to the probe.
}

HRESULT failCreateTexture2D(ID3D11Device*,
                            const D3D11_TEXTURE2D_DESC*,
                            const D3D11_SUBRESOURCE_DATA*,
                            ID3D11Texture2D** out) {
    if (out) *out = nullptr;
    return E_OUTOFMEMORY;
}

bool testPureIdleResourceSlot() {
    // Diagnostic threshold (120 frames).
    edpe::IdleResourceSlot diagSlot{edpe::kIdleThresholdDiagnosticFrames};
    for (uint32_t i = 0; i < 119u; ++i) {
        if (diagSlot.tickAndShouldRelease(true)) return false;
    }
    if (diagSlot.idleFrames() != 119u) return false;
    diagSlot.markUsed();
    if (diagSlot.idleFrames() != 0u) return false;
    for (uint32_t i = 0; i < 119u; ++i) {
        if (diagSlot.tickAndShouldRelease(true)) return false;
    }
    if (!diagSlot.tickAndShouldRelease(true)) return false;
    if (diagSlot.idleFrames() != 0u) return false;

    // Non-resident resource must not accumulate idle frames.
    if (diagSlot.tickAndShouldRelease(false)) return false;
    if (diagSlot.idleFrames() != 0u) return false;

    // Map-only threshold (450 frames).
    edpe::IdleResourceSlot mapSlot{edpe::kIdleThresholdMapOnlyFrames};
    for (uint32_t i = 0; i < 449u; ++i) {
        if (mapSlot.tickAndShouldRelease(true)) return false;
    }
    if (!mapSlot.tickAndShouldRelease(true)) return false;

    // Probe integration (120-frame threshold).
    edpe::mem01::StutterProbeAggregator mem01;
    for (uint32_t i = 0; i < 119u; ++i) {
        if (mem01.tickDiagnosticStagingIdle(true)) return false;
    }
    if (!mem01.tickDiagnosticStagingIdle(true)) return false;

    auto& vis02 = edpe::vis02::ShadowAtlasProbeState::instance();
    vis02.reset();
    for (uint32_t i = 0; i < 119u; ++i) {
        if (vis02.tickDiagnosticStagingIdle(true)) return false;
    }
    if (!vis02.tickDiagnosticStagingIdle(true)) return false;
    vis02.reset();
    return true;
}

} // namespace

int main() {
    if (!testPureIdleResourceSlot()) {
        return fail(1, "pure IdleResourceSlot / probe integration test failed");
    }

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &device, nullptr, &context))) {
        return fail(2, "D3D11CreateDevice(WARP) failed");
    }

    D3D11_TEXTURE2D_DESC rtDesc{};
    rtDesc.Width = 64;
    rtDesc.Height = 64;
    rtDesc.MipLevels = 1;
    rtDesc.ArraySize = 1;
    rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rtDesc.SampleDesc.Count = 1;
    rtDesc.Usage = D3D11_USAGE_DEFAULT;
    rtDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

    ComPtr<ID3D11Texture2D> sceneTex, outTex;
    ComPtr<ID3D11RenderTargetView> sceneRtv, outRtv;
    ComPtr<ID3D11ShaderResourceView> sceneSrv;
    ComPtr<ID3D11UnorderedAccessView> outUav;
    if (FAILED(device->CreateTexture2D(&rtDesc, nullptr, &sceneTex)) ||
        FAILED(device->CreateRenderTargetView(sceneTex.Get(), nullptr, &sceneRtv)) ||
        FAILED(device->CreateShaderResourceView(sceneTex.Get(), nullptr, &sceneSrv)) ||
        FAILED(device->CreateTexture2D(&rtDesc, nullptr, &outTex)) ||
        FAILED(device->CreateRenderTargetView(outTex.Get(), nullptr, &outRtv)) ||
        FAILED(device->CreateUnorderedAccessView(outTex.Get(), nullptr, &outUav))) {
        return fail(3, "failed to create WARP scratch targets");
    }

    D3D11_BLEND_DESC multDesc{};
    multDesc.RenderTarget[0].BlendEnable = TRUE;
    multDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_ZERO;
    multDesc.RenderTarget[0].DestBlend = D3D11_BLEND_SRC_COLOR;
    multDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    multDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
    multDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    multDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    multDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ComPtr<ID3D11BlendState> multBlend;
    if (FAILED(device->CreateBlendState(&multDesc, &multBlend))) {
        return fail(4, "failed to create multiply blend state");
    }

    auto& ui = edpe::UiLayer::instance();
    ui.shutdown();
    edpe::UiLayer::resetFaultBudgetForTests();
    if (!ui.initialize(device.Get())) {
        return fail(5, "UiLayer::initialize failed");
    }
    ui.resize(device.Get(), 64, 64);

    // 1. hdrLayer: alloc -> 299 idle (resident) -> 300th idle (released, refcount==0) -> re-alloc.
    if (!ui.hdrLayerTexture() || !ui.ldrLayerTexture()) {
        return fail(10, "expected hdrLayer & ldrLayer allocated on resize");
    }
    if (ui.multLayerTexture() || ui.weaponsHdrTexture() || ui.weaponsLdrTexture()) {
        return fail(11, "aux layers must be lazily allocated on first use");
    }
    bool hdrDestroyed = false;
    attachProbe(ui.hdrLayerTexture(), &hdrDestroyed);
    for (uint32_t i = 0; i < 299u; ++i) {
        ui.beginFrame(context.Get());
    }
    if (!ui.hdrLayerTexture() || hdrDestroyed) {
        return fail(12, "hdrLayer released prematurely before 300th idle frame");
    }
    ui.beginFrame(context.Get());
    context->ClearState();
    context->Flush();
    if (ui.hdrLayerTexture() != nullptr || !hdrDestroyed) {
        return fail(13, "hdrLayer not released with refcount==0 on 300th idle frame");
    }

    // World-only composite must still succeed while auxiliary layers are released.
    if (!ui.compositeToRtv(context.Get(), sceneSrv.Get(), outRtv.Get(), 64, 64, false, true)) {
        return fail(14, "compositeToRtv failed on world-only frame with released aux layers");
    }
    if (!ui.composite(context.Get(), sceneSrv.Get(), outUav.Get(), 64, 64, false)) {
        return fail(15, "composite(CS) failed on world-only frame with released aux layers");
    }

    // Re-allocation on next HDR draw.
    const float bf[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    context->OMSetRenderTargets(1, sceneRtv.GetAddressOf(), nullptr);
    ui.beginIntercept(context.Get(), 0.0f, 0.0f, 64, 64, true);
    ui.endIntercept(context.Get());
    if (!ui.hdrLayerTexture()) {
        return fail(16, "hdrLayer failed to lazily re-allocate on next draw");
    }

    // 2. weaponsHdr & weaponsLdr lifecycle (300 idle frames).
    ui.beginWeaponsIntercept(context.Get(), 0.0f, 0.0f, 64, 64);
    ui.endWeaponsIntercept(context.Get());
    if (!ui.weaponsHdrTexture()) {
        return fail(20, "weaponsHdr failed to lazily allocate");
    }
    if (!ui.beginWeaponsTonemapReissue(context.Get(), nullptr, nullptr, 0, 0)) {
        return fail(21, "beginWeaponsTonemapReissue failed");
    }
    ui.endWeaponsTonemapReissue(context.Get());
    if (!ui.weaponsLdrTexture()) {
        return fail(22, "weaponsLdr failed to lazily allocate");
    }
    bool weapHdrDestroyed = false;
    bool weapLdrDestroyed = false;
    attachProbe(ui.weaponsHdrTexture(), &weapHdrDestroyed);
    attachProbe(ui.weaponsLdrTexture(), &weapLdrDestroyed);
    for (uint32_t i = 0; i < 299u; ++i) {
        ui.beginFrame(context.Get());
    }
    if (!ui.weaponsHdrTexture() || !ui.weaponsLdrTexture() || weapHdrDestroyed || weapLdrDestroyed) {
        return fail(23, "weapons layers released prematurely before 300th idle frame");
    }
    ui.beginFrame(context.Get());
    context->ClearState();
    context->Flush();
    if (ui.weaponsHdrTexture() != nullptr || ui.weaponsLdrTexture() != nullptr ||
        !weapHdrDestroyed || !weapLdrDestroyed) {
        return fail(24, "weapons layers not released with refcount==0 on 300th idle frame");
    }

    // 3. multLayer lifecycle with markUsed() counter reset.
    context->OMSetRenderTargets(1, sceneRtv.GetAddressOf(), nullptr);
    context->OMSetBlendState(multBlend.Get(), bf, 0xFFFFFFFF);
    ui.beginIntercept(context.Get(), 0.0f, 0.0f, 64, 64, false);
    ui.endIntercept(context.Get());
    if (!ui.multLayerTexture()) {
        return fail(30, "multLayer failed to lazily allocate");
    }
    bool multDestroyed = false;
    attachProbe(ui.multLayerTexture(), &multDestroyed);
    for (uint32_t i = 0; i < 200u; ++i) {
        ui.beginFrame(context.Get());
    }
    // Touch multLayer again at frame 200 -> resets idle counter to 0.
    context->OMSetRenderTargets(1, sceneRtv.GetAddressOf(), nullptr);
    context->OMSetBlendState(multBlend.Get(), bf, 0xFFFFFFFF);
    ui.beginIntercept(context.Get(), 0.0f, 0.0f, 64, 64, false);
    ui.endIntercept(context.Get());
    if (ui.multLayerIdleFrames() != 0u) {
        return fail(31, "multLayer markUsed did not reset idle counter");
    }
    for (uint32_t i = 0; i < 299u; ++i) {
        ui.beginFrame(context.Get());
    }
    if (!ui.multLayerTexture() || multDestroyed) {
        return fail(32, "multLayer released prematurely after markUsed reset");
    }
    ui.beginFrame(context.Get());
    context->ClearState();
    context->Flush();
    if (ui.multLayerTexture() != nullptr || !multDestroyed) {
        return fail(33, "multLayer not released with refcount==0 on 300th idle frame");
    }

    // 4. CreateTexture2D failure injection -> clean fail-open under g_uiLayerFaultBudget.
    // Release hdrLayer first so next HDR draw must call CreateTexture2D.
    for (uint32_t i = 0; i < 300u; ++i) {
        ui.beginFrame(context.Get());
    }
    context->ClearState();
    context->Flush();
    if (ui.hdrLayerTexture() != nullptr) {
        return fail(40, "expected hdrLayer released before OOM injection");
    }

    edpe::UiLayer::resetFaultBudgetForTests();
    ui.setCreateTexture2DHookForTests(&failCreateTexture2D);
    context->OMSetRenderTargets(1, sceneRtv.GetAddressOf(), nullptr);
    ui.beginIntercept(context.Get(), 0.0f, 0.0f, 64, 64, true);
    ui.endIntercept(context.Get());
    ui.beginWeaponsIntercept(context.Get(), 0.0f, 0.0f, 64, 64);
    ui.endWeaponsIntercept(context.Get());
    ui.beginIntercept(context.Get(), 0.0f, 0.0f, 64, 64, true);
    ui.endIntercept(context.Get());
    ui.beginWeaponsIntercept(context.Get(), 0.0f, 0.0f, 64, 64);
    ui.endWeaponsIntercept(context.Get());

    ComPtr<ID3D11RenderTargetView> afterRtv;
    context->OMGetRenderTargets(1, afterRtv.GetAddressOf(), nullptr);
    if (afterRtv.Get() != sceneRtv.Get()) {
        return fail(41, "failed lazy alloc must leave game RTV untouched");
    }
    if (ui.hdrLayerTexture() != nullptr || ui.weaponsHdrTexture() != nullptr) {
        return fail(42, "failed CreateTexture2D must leave layer pointers null");
    }
    if (edpe::UiLayer::faultCountForTests() < 4u || !edpe::UiLayer::isFaultBudgetTrippedForTests()) {
        return fail(43, "expected g_uiLayerFaultBudget to record OOM faults and trip");
    }
    ui.setCreateTexture2DHookForTests(nullptr);
    edpe::UiLayer::resetFaultBudgetForTests();

    // Recovery after clearing failure hook and fault budget.
    ui.beginIntercept(context.Get(), 0.0f, 0.0f, 64, 64, true);
    ui.endIntercept(context.Get());
    if (!ui.hdrLayerTexture()) {
        return fail(44, "hdrLayer did not recover after clearing OOM hook");
    }

    // 5. ResizeBuffers & shutdown() COM cleanup.
    bool oldHdrDestroyed = false;
    bool oldLdrDestroyed = false;
    attachProbe(ui.hdrLayerTexture(), &oldHdrDestroyed);
    if (ui.ldrLayerTexture()) {
        attachProbe(ui.ldrLayerTexture(), &oldLdrDestroyed);
    } else {
        oldLdrDestroyed = true;
    }
    ui.resize(device.Get(), 128, 128);
    context->ClearState();
    context->Flush();
    if (!oldHdrDestroyed || !oldLdrDestroyed) {
        return fail(50, "resize() leaked previous layer COM textures");
    }
    if (ui.hdrLayerIdleFrames() != 0u || ui.ldrLayerIdleFrames() != 0u) {
        return fail(51, "resize() did not reset IdleResourceSlot counters");
    }

    bool finalHdrDestroyed = false;
    bool finalLdrDestroyed = false;
    attachProbe(ui.hdrLayerTexture(), &finalHdrDestroyed);
    attachProbe(ui.ldrLayerTexture(), &finalLdrDestroyed);
    ui.shutdown();
    context->ClearState();
    context->Flush();
    if (!finalHdrDestroyed || !finalLdrDestroyed) {
        return fail(52, "shutdown() leaked UiLayer COM textures");
    }

    std::printf("idle_vram_release_test PASS\n");
    return 0;
}
