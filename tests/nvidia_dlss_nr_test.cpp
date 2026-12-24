#include "nvidia_dlss_nr_backend.h"
#include "dlss_nr_config_logic.h"
#include "dlss_nr_ui_logic.h"
#include <limits>

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace edpe;

namespace {

int g_failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

struct MockState {
    uint32_t abiVersion = kDlssNrAbiVersion;
    int32_t queryRc = 0;
    bool rejectWine = true;
    int32_t initRc = 0;
    int32_t allocRc = 0;
    int32_t evalRc = 0;
    int initCalls = 0;
    int allocCalls = 0;
    int evalCalls = 0;
    int releaseCalls = 0;
    int unloadCalls = 0;
    bool lastManualHooking = false;
    uint64_t lastFrameIndex = 0;
    bool lastReset = false;
    DlssNrHookPoint lastHookPoint = DlssNrHookPoint::Render;
    uint32_t lastWidth = 0;
    uint32_t lastHeight = 0;
    uint32_t lastGuideWidth = 0;
    uint32_t lastGuideHeight = 0;
};

MockState g_mock{};
int g_dummyContextToken = 42;
ID3D12Device* const kDummyDevice = reinterpret_cast<ID3D12Device*>(0x1000);
ID3D12CommandQueue* const kDummyQueue = reinterpret_cast<ID3D12CommandQueue*>(0x2000);
ID3D11Texture2D* const kDummyTex1 = reinterpret_cast<ID3D11Texture2D*>(0x3000);
ID3D11Texture2D* const kDummyTex2 = reinterpret_cast<ID3D11Texture2D*>(0x4000);
ID3D11Texture2D* const kDummyTex3 = reinterpret_cast<ID3D11Texture2D*>(0x5000);

uint32_t mockGetAbi() { return g_mock.abiVersion; }

int32_t mockQuerySupported(ID3D12Device* dev, bool isWine) {
    if (!dev) return -1;
    if (isWine && g_mock.rejectWine) return -2;
    return g_mock.queryRc;
}

int32_t mockInitFeature(ID3D12Device*, ID3D12CommandQueue*, bool manualHooking, void** outCtx) {
    ++g_mock.initCalls;
    g_mock.lastManualHooking = manualHooking;
    if (g_mock.initRc != 0) {
        *outCtx = nullptr;
        return g_mock.initRc;
    }
    *outCtx = &g_dummyContextToken;
    return 0;
}

int32_t mockAllocResources(void* ctx, uint32_t w, uint32_t h) {
    ++g_mock.allocCalls;
    g_mock.lastWidth = w;
    g_mock.lastHeight = h;
    if (!ctx) return -1;
    return g_mock.allocRc;
}

int32_t mockEvaluate(void* ctx, const DlssNrEvalDesc* desc) {
    ++g_mock.evalCalls;
    if (!ctx || !desc) return -1;
    g_mock.lastFrameIndex = desc->frameIndex;
    g_mock.lastReset = desc->reset;
    g_mock.lastHookPoint = desc->hookPoint;
    g_mock.lastGuideWidth = desc->effectiveGuideWidth();
    g_mock.lastGuideHeight = desc->effectiveGuideHeight();
    return g_mock.evalRc;
}

void mockReleaseResources(void* ctx) {
    if (ctx) ++g_mock.releaseCalls;
}

void mockUnloadFeature(void* ctx) {
    if (ctx) ++g_mock.unloadCalls;
}

DlssNrOps makeMockOps() {
    DlssNrOps ops{};
    ops.getAbiVersion = &mockGetAbi;
    ops.querySupported = &mockQuerySupported;
    ops.initFeature = &mockInitFeature;
    ops.allocateResources = &mockAllocResources;
    ops.evaluate = &mockEvaluate;
    ops.releaseResources = &mockReleaseResources;
    ops.unloadFeature = &mockUnloadFeature;
    return ops;
}

DlssNrEvalDesc makeValidDesc(uint64_t frameIdx, uint32_t workW, uint32_t workH,
                             uint32_t guideW = 0, uint32_t guideH = 0,
                             DlssNrHookPoint hookPoint = DlssNrHookPoint::Render) {
    const uint32_t gw = guideW != 0 ? guideW : workW;
    const uint32_t gh = guideH != 0 ? guideH : workH;
    DlssNrEvalDesc desc{};
    desc.frameIndex = frameIdx;
    desc.renderWidth = workW;
    desc.renderHeight = workH;
    desc.guideWidth = gw;
    desc.guideHeight = gh;
    desc.hookPoint = hookPoint;
    desc.hasCleanHdrColor = true;
    desc.hasMotionVectors = true;
    desc.hasDepth = true;
    desc.uiLayerIsolated = true;
    desc.gbuffer.packedNormalsTex = kDummyTex1;
    desc.gbuffer.materialTex = kDummyTex2;
    desc.gbuffer.depthTex = kDummyTex3;
    desc.gbuffer.width = gw;
    desc.gbuffer.height = gh;
    desc.gbuffer.frameIndex = frameIdx;
    desc.gbuffer.validForCurrentFrame = true;
    return desc;
}

void testFailOpenWhenDisabledOrMissingDll() {
    NvidiaDlssNrBackend backend;
    DlssNrRuntimeConfig cfg{};
    cfg.enabled = false;
    check(!backend.initialize(kDummyDevice, kDummyQueue, 1920, 1080, cfg),
          "disabled config must fail open");
    check(!backend.isInitialized(), "disabled backend must not be initialized");

    cfg.enabled = true;
    cfg.libraryPath = "/nonexistent/path/nvngx_dlssnr.dll";
    check(!backend.initialize(kDummyDevice, kDummyQueue, 1920, 1080, cfg),
          "missing user-staged DLL must fail open");
    check(std::strlen(backend.unavailableReason()) > 0,
          "missing DLL must populate unavailableReason");

    std::string probedPath;
    std::string probedVersion;
    check(!backend.probeUserStagedLibrary(cfg.libraryPath, &probedPath, &probedVersion),
          "probeUserStagedLibrary must return false for missing DLL");
    check(!probedPath.empty(), "probeUserStagedLibrary must report attempted path");

    check(!backend.initializeWithOps(nullptr, kDummyQueue, 1920, 1080, cfg, makeMockOps()),
          "null D3D12 device must fail open");

    DlssNrOps incomplete = makeMockOps();
    incomplete.evaluate = nullptr;
    check(!backend.initializeWithOps(kDummyDevice, kDummyQueue, 1920, 1080, cfg, incomplete),
          "incomplete ops table must fail open");
}

void testFailOpenOnAbiMismatchAndWine() {
    g_mock = {};
    g_mock.abiVersion = kDlssNrAbiVersion + 99u;

    NvidiaDlssNrBackend backend;
    DlssNrRuntimeConfig cfg{};
    cfg.enabled = true;
    check(!backend.initializeWithOps(kDummyDevice, kDummyQueue, 2560, 1440, cfg, makeMockOps()),
          "ABI mismatch must fail open");
    auto snap = backend.statusSnapshot();
    check(!snap.abiCompatible && snap.detectedAbiVersion == kDlssNrAbiVersion + 99u,
          "ABI mismatch diagnostics should record detected version");

    g_mock = {};
    cfg.isWineOrProton = true;
    check(!backend.initializeWithOps(kDummyDevice, kDummyQueue, 2560, 1440, cfg, makeMockOps()),
          "Wine/Proton without support must fail open");
    check(std::strstr(backend.unavailableReason(), "Wine/Proton") != nullptr,
          "Wine/Proton failure should report clear reason");
}

void testMockHappyPathRenderAndUpscaledHookPoints() {
    g_mock = {};
    NvidiaDlssNrBackend backend;
    DlssNrRuntimeConfig cfg{};
    cfg.enabled = true;
    cfg.useManualHooking = true;
    cfg.hookPoint = DlssNrHookPoint::Render;
    cfg.detailStability = DlssNrDetailStability::Always;

    check(cfg.effectiveDetailStabilityActive(), "DetailStability::Always must be active on Render");
    cfg.detailStability = DlssNrDetailStability::Auto;
    check(!cfg.effectiveDetailStabilityActive(), "DetailStability::Auto must be off on Render");
    cfg.hookPoint = DlssNrHookPoint::Upscaled;
    check(cfg.effectiveDetailStabilityActive(), "DetailStability::Auto must be active on Upscaled");
    cfg.detailStability = DlssNrDetailStability::Off;
    check(!cfg.effectiveDetailStabilityActive(), "DetailStability::Off must be off on Upscaled");

    // 1. Render hook point at 1706x960.
    cfg.hookPoint = DlssNrHookPoint::Render;
    check(backend.initializeWithOps(kDummyDevice, kDummyQueue, 1706, 960, cfg, makeMockOps()),
          "Render hook point initializeWithOps should succeed");
    check(backend.isInitialized(), "backend should be initialized");
    check(g_mock.lastManualHooking, "manual hooking flag must be forwarded");

    // First frame after init must carry reset=true automatically.
    const auto renderDesc = makeValidDesc(10, 1706, 960, 1706, 960, DlssNrHookPoint::Render);
    check(backend.evaluate(renderDesc), "valid Render GBufferFrameInputs should evaluate");
    check(g_mock.evalCalls == 1 && g_mock.lastFrameIndex == 10 && g_mock.lastReset,
          "first frame after init must force reset=true");

    // Second frame should clear reset latch.
    check(backend.evaluate(makeValidDesc(11, 1706, 960, 1706, 960, DlssNrHookPoint::Render)),
          "second Render frame should evaluate");
    check(!g_mock.lastReset, "second frame should have reset=false");

    // Pause/menu stand-down must skip evaluation and arm pendingReset_ for next valid frame.
    auto menuDesc = makeValidDesc(12, 1706, 960);
    menuDesc.pauseOrMenuActive = true;
    check(!backend.evaluate(menuDesc), "pauseOrMenuActive must stand down (fail open)");
    check(g_mock.evalCalls == 2, "pauseOrMenuActive must not invoke ops.evaluate");
    check(backend.evaluate(makeValidDesc(13, 1706, 960)),
          "frame after pause/menu resume should evaluate");
    check(g_mock.lastReset, "frame after pause/menu stand-down must trigger history reset");

    // Stale frameIndex in GBufferFrameInputs must fail open without calling ops.evaluate.
    auto staleDesc = renderDesc;
    staleDesc.gbuffer.frameIndex = 9;
    check(!backend.evaluate(staleDesc), "stale GBuffer frameIndex must fail open");
    check(g_mock.evalCalls == 3, "stale GBuffer must not invoke ops.evaluate");

    // Unisolated UiLayer must fail open (zero HUD contamination invariant).
    auto hudDesc = renderDesc;
    hudDesc.uiLayerIsolated = false;
    check(!backend.evaluate(hudDesc), "non-isolated UiLayer must fail open");
    check(g_mock.evalCalls == 3, "non-isolated UiLayer must not invoke ops.evaluate");

    // Resolution mismatch must fail open.
    auto mismatchDesc = makeValidDesc(14, 1920, 1080);
    check(!backend.evaluate(mismatchDesc), "resolution mismatch must fail open");

    // 2. Resize & switch to Upscaled hook point (2560x1440 work, 1706x960 guide).
    backend.onResize();
    check(!backend.isInitialized(), "onResize must release active feature cleanly");
    check(g_mock.releaseCalls == 1 && g_mock.unloadCalls == 1,
          "onResize must release resources and unload feature once");

    DlssNrRuntimeConfig upCfg = cfg;
    upCfg.hookPoint = DlssNrHookPoint::Upscaled;
    check(cfg.tuningDiffersFrom(upCfg), "tuningDiffersFrom must detect HookPoint change");
    check(backend.initializeWithOps(kDummyDevice, kDummyQueue, 2560, 1440, upCfg, makeMockOps()),
          "Upscaled hook point re-init should succeed");
    check(backend.evaluate(makeValidDesc(15, 2560, 1440, 1706, 960, DlssNrHookPoint::Upscaled)),
          "Upscaled hook point with separate guide resolution should evaluate");
    check(g_mock.lastHookPoint == DlssNrHookPoint::Upscaled &&
              g_mock.lastGuideWidth == 1706 && g_mock.lastGuideHeight == 960 && g_mock.lastReset,
          "Upscaled hook point must forward guide dimensions and reset after resize");

    // Runtime evaluate error latches faulted_ and fails open on subsequent frames.
    g_mock.evalRc = -5;
    check(!backend.evaluate(makeValidDesc(16, 2560, 1440, 1706, 960, DlssNrHookPoint::Upscaled)),
          "evaluate error must return false");
    check(backend.isFaulted(), "evaluate error must latch faulted_");
    check(!backend.evaluate(makeValidDesc(17, 2560, 1440, 1706, 960, DlssNrHookPoint::Upscaled)),
          "faulted backend must fail open");
    check(g_mock.evalCalls == 5, "faulted backend must not invoke ops.evaluate again");

    // clearFaultAndRetry unlatches fault and arms reset.
    g_mock.evalRc = 0;
    backend.clearFaultAndRetry();
    check(!backend.isFaulted(), "clearFaultAndRetry must clear faulted_");
    check(backend.evaluate(makeValidDesc(18, 2560, 1440, 1706, 960, DlssNrHookPoint::Upscaled)),
          "evaluate should succeed after clearFaultAndRetry");
    check(g_mock.lastReset, "first frame after clearFaultAndRetry must reset history");

    const auto snap = backend.statusSnapshot();
    check(snap.evaluatedFrames == 5, "evaluatedFrames should be 5");
    check(snap.skippedInvalidFrames == 4, "skippedInvalidFrames should be 4");

    backend.shutdown();
    check(!backend.isInitialized(), "shutdown should clear initialized_");
    check(g_mock.releaseCalls == 2 && g_mock.unloadCalls == 2,
          "shutdown must release resources and unload feature once without global slShutdown");
}

void testPartialInitCleanup() {
    g_mock = {};
    g_mock.allocRc = -10; // initFeature succeeds, allocateResources fails

    NvidiaDlssNrBackend backend;
    DlssNrRuntimeConfig cfg{};
    cfg.enabled = true;

    check(!backend.initializeWithOps(kDummyDevice, kDummyQueue, 2560, 1440, cfg, makeMockOps()),
          "allocateResources failure must fail open");
    check(!backend.isInitialized(), "partial init failure must leave backend uninitialized");
    check(g_mock.initCalls == 1 && g_mock.allocCalls == 1,
          "init and alloc should each be called once");
    check(g_mock.unloadCalls == 1 && g_mock.releaseCalls == 0,
          "cleanupPartialInit must unload leaked featureContext without double-releasing unallocated resources");

    const auto snap = backend.statusSnapshot();
    check(snap.partialInitCleanups == 1, "partialInitCleanups counter should increment");
}

void testAbandonForProcessExit() {
    g_mock = {};
    NvidiaDlssNrBackend backend;
    DlssNrRuntimeConfig cfg{};
    cfg.enabled = true;

    check(backend.initializeWithOps(kDummyDevice, kDummyQueue, 1920, 1080, cfg, makeMockOps()),
          "init before process exit should succeed");

    backend.abandonForProcessExit();
    check(backend.isProcessExiting(), "abandonForProcessExit must set processExiting_");
    check(!backend.isInitialized(), "abandonForProcessExit must clear initialized_");

    // Subsequent evaluate, shutdown, and destructor must NOT call into ops (Issue #54 protection).
    check(!backend.evaluate(makeValidDesc(1, 1920, 1080)),
          "evaluate after abandonForProcessExit must fail open");
    backend.shutdown();
    check(g_mock.releaseCalls == 0 && g_mock.unloadCalls == 0,
          "abandonForProcessExit must skip blocking teardown callbacks");
}

} // namespace

void testConfigSanitizationAndClamping() {
    // Default values must be strictly opt-in (Enabled=0) and Render hook point.
    DlssNrConfigValues def{};
    const auto cleanDef = sanitizeDlssNrConfig(def);
    check(!cleanDef.enabled, "default [NeuralRendering] Enabled must be false");
    check(cleanDef.hookPoint == 0, "default HookPoint must be 0 (Render)");
    check(cleanDef.detailStability == 1, "default DetailStability must be 1 (Auto)");
    check(cleanDef.style == 0 && cleanDef.preset == 0, "default Style/Preset must be 0");
    check(cleanDef.intensity == 1.0f && cleanDef.localStructure == 1.0f && cleanDef.localTone == 1.0f,
          "default float tuning values must be 1.0");

    // Out-of-range and NaN/Inf values must clamp or reset safely.
    DlssNrConfigValues bad{};
    bad.enabled = true;
    bad.hookPoint = 99;
    bad.detailStability = -5;
    bad.style = 7;
    bad.preset = 42;
    bad.intensity = std::numeric_limits<float>::quiet_NaN();
    bad.localStructure = 9.5f;
    bad.localTone = -2.0f;
    const auto rt = buildDlssNrRuntimeConfig(bad, "C:\\Games\\nvngx_dlssnr.dll", true);
    check(rt.enabled && rt.isWineOrProton, "enabled and isWineOrProton must propagate");
    check(rt.hookPoint == DlssNrHookPoint::Render, "invalid HookPoint must fall back to Render");
    check(rt.detailStability == DlssNrDetailStability::Auto, "invalid DetailStability must fall back to Auto");
    check(rt.style == DlssNrStyle::Default && rt.preset == 0u, "invalid Style/Preset must fall back to 0");
    check(rt.intensity == 1.0f, "NaN Intensity must fall back to 1.0");
    check(rt.localStructureStrength == 2.0f, "LocalStructure > 2.0 must clamp to 2.0");
    check(rt.localToneStrength == 0.0f, "LocalTone < 0.0 must clamp to 0.0");
    check(rt.passes == 1u, "Passes must remain clamped to 1");
}

void testLiveTuningAndDeactivateFeature() {
    DlssNrRuntimeConfig base{};
    base.enabled = true;
    base.hookPoint = DlssNrHookPoint::Render;
    base.preset = 0;
    base.intensity = 1.0f;
    base.style = DlssNrStyle::Default;
    base.detailStability = DlssNrDetailStability::Always;

    // Live per-frame slider/style changes must NOT trigger feature reinit.
    DlssNrRuntimeConfig live = base;
    live.intensity = 1.45f;
    live.localStructureStrength = 0.75f;
    live.localToneStrength = 1.25f;
    live.style = DlssNrStyle::Cinematic;
    live.detailStability = DlssNrDetailStability::Off;
    check(base.tuningDiffersFrom(live), "slider/style edits must be detected by tuningDiffersFrom");
    check(base.requiresReinitFrom(live), "slider/style edits must trigger Feature 18 rebuild (baked at CreateFeature)");

    // Structural changes (HookPoint, Preset, LibraryPath) MUST trigger reinit.
    DlssNrRuntimeConfig hookChange = base;
    hookChange.hookPoint = DlssNrHookPoint::Upscaled;
    check(base.requiresReinitFrom(hookChange), "HookPoint change must require feature reinit");

    DlssNrRuntimeConfig presetChange = base;
    presetChange.preset = 1u;
    check(base.requiresReinitFrom(presetChange), "Preset change must require feature reinit");

    DlssNrRuntimeConfig pathChange = base;
    pathChange.libraryPath = "custom_nvngx_dlssnr.dll";
    check(base.requiresReinitFrom(pathChange), "LibraryPath change must require feature reinit");

    // deactivateFeature() must release only the active feature without faulting.
    g_mock = {};
    NvidiaDlssNrBackend backend;
    auto* dev = reinterpret_cast<ID3D12Device*>(0x1000);
    auto* queue = reinterpret_cast<ID3D12CommandQueue*>(0x2000);
    check(backend.initializeWithOps(dev, queue, 1280, 720, base, makeMockOps(), "mock"),
          "mock init before deactivateFeature must succeed");
    check(backend.isInitialized(), "backend must be initialized before deactivateFeature");
    backend.deactivateFeature();
    check(!backend.isInitialized(), "deactivateFeature must clear initialized state");
    check(!backend.isFaulted(), "deactivateFeature must not mark backend faulted");
    check(g_mock.releaseCalls == 1 && g_mock.unloadCalls == 1,
          "deactivateFeature must release feature resources and unload feature context once");
}


void testAvailabilityModelAndCachedState() {
    // 1. Present DLL -> available == true, reason empty.
    const auto availOk = makeDlssNrAvailabilityInfo(
        DlssNrAvailabilityStatus::Available,
        "F:\\Games\\EliteDangerous64\\nvngx_dlssnr.dll",
        "5.0.0.1",
        nullptr);
    check(availOk.available, "Available status must set available == true");
    check(availOk.status == DlssNrAvailabilityStatus::Available, "status must be Available");
    check(availOk.unavailableReason[0] == '\0', "Available status must have empty unavailableReason");
    check(std::strcmp(availOk.detectedDllVersion, "5.0.0.1") == 0, "Available status must preserve DLL version");

    // 2. Missing DLL -> available == false, non-empty reason explicitly naming nvngx_dlssnr.dll.
    const auto availMissing = makeDlssNrAvailabilityInfo(
        DlssNrAvailabilityStatus::MissingDll,
        "F:\\Games\\EliteDangerous64\\nvngx_dlssnr.dll",
        nullptr,
        nullptr);
    check(!availMissing.available, "MissingDll must set available == false");
    check(availMissing.status == DlssNrAvailabilityStatus::MissingDll, "status must be MissingDll");
    check(std::strlen(availMissing.unavailableReason) > 0, "MissingDll must populate unavailableReason");
    check(std::strstr(availMissing.unavailableReason, "nvngx_dlssnr.dll") != nullptr,
          "MissingDll reason must explicitly mention nvngx_dlssnr.dll");

    // 3. Load/init failure -> available == false, reason contains nvngx_dlssnr.dll and failure detail.
    const auto availLoadFail = makeDlssNrAvailabilityInfo(
        DlssNrAvailabilityStatus::LoadOrInitFailed,
        "F:\\Games\\EliteDangerous64\\nvngx_dlssnr.dll",
        "5.0.0.1",
        "LoadLibraryExW failed");
    check(!availLoadFail.available, "LoadOrInitFailed must set available == false");
    check(availLoadFail.status == DlssNrAvailabilityStatus::LoadOrInitFailed, "status must be LoadOrInitFailed");
    check(std::strstr(availLoadFail.unavailableReason, "nvngx_dlssnr.dll") != nullptr,
          "LoadOrInitFailed reason must mention nvngx_dlssnr.dll");
    check(std::strstr(availLoadFail.unavailableReason, "LoadLibraryExW failed") != nullptr,
          "LoadOrInitFailed reason must include failure detail");

    // 4. Unsupported platform (Wine/Proton) -> available == false, reason mentions nvngx_dlssnr.dll and Wine/Proton.
    const auto availWine = makeDlssNrAvailabilityInfo(
        DlssNrAvailabilityStatus::UnsupportedPlatform,
        nullptr, nullptr, "Wine/Proton runtime");
    check(!availWine.available, "UnsupportedPlatform must set available == false");
    check(std::strstr(availWine.unavailableReason, "nvngx_dlssnr.dll") != nullptr,
          "UnsupportedPlatform reason must mention nvngx_dlssnr.dll");
    check(std::strstr(availWine.unavailableReason, "Wine/Proton") != nullptr,
          "UnsupportedPlatform reason must mention Wine/Proton");

    // 5. Cached availability in NvidiaDlssNrBackend: one-time probe + fail-open when INI enables NR without DLL.
    NvidiaDlssNrBackend backend;
    check(!backend.isAvailabilityCached(), "fresh backend must not be cached before first check");
    const auto first = backend.ensureAvailabilityCached("/nonexistent/nvngx_dlssnr.dll", false);
    check(backend.isAvailabilityCached(), "ensureAvailabilityCached must mark cache populated");
    check(!first.available, "missing DLL must cache available == false");
    check(!backend.isLibraryAvailableFast(), "isLibraryAvailableFast must mirror cached availability");
    check(std::strstr(first.unavailableReason, "nvngx_dlssnr.dll") != nullptr,
          "cached missing reason must mention nvngx_dlssnr.dll");

    // INI with Enabled=1 when DLL is missing: executeD3D11Pass fails open safely without mutating config.
    DlssNrConfigValues iniVals{};
    iniVals.enabled = true;
    iniVals.hookPoint = 1;
    iniVals.intensity = 1.35f;
    const DlssNrRuntimeConfig rtCfg = buildDlssNrRuntimeConfig(iniVals, "/nonexistent/nvngx_dlssnr.dll", false);
    DlssNrD3D11PassInputs passIn{};
    ID3D11Texture2D* outTex = kDummyTex1;
    ID3D11ShaderResourceView* outSrv = reinterpret_cast<ID3D11ShaderResourceView*>(0x6000);
    check(!backend.executeD3D11Pass(passIn, rtCfg, &outTex, &outSrv),
          "executeD3D11Pass with Enabled=1 and missing DLL must fail open");
    check(outTex == nullptr && outSrv == nullptr, "failed executeD3D11Pass must clear output pointers");
    check(iniVals.enabled && iniVals.hookPoint == 1 && iniVals.intensity == 1.35f,
          "fail-open must never mutate user INI config values");

    // Deterministic test hook updates cached state cleanly.
    backend.setCachedAvailabilityForTesting(availOk);
    check(backend.isLibraryAvailableFast(), "setCachedAvailabilityForTesting(Available) must set fast flag");
    check(backend.cachedAvailability().unavailableReason[0] == '\0',
          "cached Available state must have empty reason");
}


void testNeuralRenderingTabGatingAndFallback() {
    // Available DLL -> tab is clickable, disabledTooltip is null, active tab preserved.
    const auto availOk = makeDlssNrAvailabilityInfo(
        DlssNrAvailabilityStatus::Available,
        "F:\\Games\\EliteDangerous64\\nvngx_dlssnr.dll",
        "5.0.0.1",
        nullptr);
    const auto stOk = evaluateDlssNrTabUiState(availOk);
    check(stOk.clickable, "Neural Rendering tab must be clickable when nvngx_dlssnr.dll is available");
    check(stOk.disabledTooltip == nullptr, "Clickable tab must not have a disabled tooltip");
    check(sanitizeActiveTabForNeuralRendering(kUiTabNeuralRendering, stOk.clickable, 0) == kUiTabNeuralRendering,
          "Active Neural Rendering tab must remain selected when available");

    // Missing DLL -> tab is disabled (not clickable), tooltip explains missing nvngx_dlssnr.dll, active tab falls back to 0.
    const auto availMissing = makeDlssNrAvailabilityInfo(
        DlssNrAvailabilityStatus::MissingDll,
        "F:\\Games\\EliteDangerous64\\nvngx_dlssnr.dll",
        nullptr,
        nullptr);
    const auto stMissing = evaluateDlssNrTabUiState(availMissing);
    check(!stMissing.clickable, "Neural Rendering tab must be disabled when nvngx_dlssnr.dll is missing");
    check(stMissing.disabledTooltip != nullptr && std::strstr(stMissing.disabledTooltip, "nvngx_dlssnr.dll") != nullptr,
          "Disabled tab tooltip must explicitly mention nvngx_dlssnr.dll");
    check(sanitizeActiveTabForNeuralRendering(kUiTabNeuralRendering, stMissing.clickable, 0) == 0,
          "Focused/saved Neural Rendering tab must fall back to tab 0 when DLL is missing");
    check(sanitizeActiveTabForNeuralRendering(1, stMissing.clickable, 0) == 1,
          "Other active tabs must remain unaffected when NR DLL is missing");

    // Load/init failure -> tab is disabled, tooltip surfaces load failure + nvngx_dlssnr.dll.
    const auto availFail = makeDlssNrAvailabilityInfo(
        DlssNrAvailabilityStatus::LoadOrInitFailed,
        "F:\\Games\\EliteDangerous64\\nvngx_dlssnr.dll",
        nullptr,
        "LoadLibraryExW failed");
    const auto stFail = evaluateDlssNrTabUiState(availFail);
    check(!stFail.clickable, "Neural Rendering tab must be disabled when DLL fails to load/init");
    check(stFail.disabledTooltip != nullptr &&
              std::strstr(stFail.disabledTooltip, "nvngx_dlssnr.dll") != nullptr &&
              std::strstr(stFail.disabledTooltip, "LoadLibraryExW failed") != nullptr,
          "Load failure tooltip must contain nvngx_dlssnr.dll and failure detail");
    check(sanitizeActiveTabForNeuralRendering(kUiTabNeuralRendering, stFail.clickable, 0) == 0,
          "Active Neural Rendering tab must fall back to tab 0 on load failure");
}


void testRepeatedLifecycleAndIniBoundaryClamping() {
    // 1. INI boundary values: +Inf, -Inf, negative ints, and exact endpoints.
    DlssNrConfigValues edge{};
    edge.enabled = false;
    edge.hookPoint = -1;
    edge.detailStability = 3;
    edge.style = -2;
    edge.preset = -1;
    edge.intensity = std::numeric_limits<float>::infinity();
    edge.localStructure = -std::numeric_limits<float>::infinity();
    edge.localTone = 2.0f;
    const auto cleanEdge = sanitizeDlssNrConfig(edge);
    check(cleanEdge.hookPoint == 0, "negative HookPoint must fall back to 0");
    check(cleanEdge.detailStability == 1, "out-of-range DetailStability must fall back to 1 (Auto)");
    check(cleanEdge.style == 0 && cleanEdge.preset == 0, "negative Style/Preset must fall back to 0");
    check(cleanEdge.intensity == 1.0f, "+Inf Intensity must fall back to 1.0");
    check(cleanEdge.localStructure == 1.0f, "-Inf LocalStructure must fall back to 1.0");
    check(cleanEdge.localTone == 2.0f, "exact upper bound LocalTone=2.0 must be preserved");

    // 2. Repeated init -> evaluate -> onResize -> re-init -> shutdown -> shutdown idempotency.
    g_mock = {};
    NvidiaDlssNrBackend backend;
    DlssNrRuntimeConfig cfg{};
    cfg.enabled = true;
    for (int cycle = 0; cycle < 3; ++cycle) {
        const uint32_t w = (cycle % 2 == 0) ? 1920u : 2560u;
        const uint32_t h = (cycle % 2 == 0) ? 1080u : 1440u;
        check(backend.initializeWithOps(kDummyDevice, kDummyQueue, w, h, cfg, makeMockOps()),
              "repeated lifecycle init must succeed");
        check(backend.evaluate(makeValidDesc(static_cast<uint64_t>(100 + cycle), w, h)),
              "repeated lifecycle evaluate must succeed");
        backend.onResize();
        check(!backend.isInitialized(), "onResize must release active feature");
    }
    backend.shutdown();
    backend.shutdown(); // idempotent double shutdown
    check(g_mock.initCalls == 3 && g_mock.allocCalls == 3,
          "repeated lifecycle must init and allocate exactly 3 times");
    check(g_mock.releaseCalls == 3 && g_mock.unloadCalls == 3,
          "repeated lifecycle must release and unload every feature exactly once without leaks");
}

int main() {
    testFailOpenWhenDisabledOrMissingDll();
    testFailOpenOnAbiMismatchAndWine();
    testMockHappyPathRenderAndUpscaledHookPoints();
    testPartialInitCleanup();
    testAbandonForProcessExit();
    testConfigSanitizationAndClamping();
    testLiveTuningAndDeactivateFeature();
    testAvailabilityModelAndCachedState();
    testNeuralRenderingTabGatingAndFallback();
    testRepeatedLifecycleAndIniBoundaryClamping();

    if (g_failures > 0) {
        std::fprintf(stderr, "nvidia_dlss_nr_test: %d failure(s)\n", g_failures);
        return EXIT_FAILURE;
    }
    std::printf("nvidia_dlss_nr_test: ALL PASS\n");
    return EXIT_SUCCESS;
}
