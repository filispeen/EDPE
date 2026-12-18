#include "nvidia_dlss_nr_backend.h"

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

int32_t mockAllocResources(void* ctx, uint32_t, uint32_t) {
    ++g_mock.allocCalls;
    if (!ctx) return -1;
    return g_mock.allocRc;
}

int32_t mockEvaluate(void* ctx, const DlssNrEvalDesc* desc) {
    ++g_mock.evalCalls;
    if (!ctx || !desc) return -1;
    g_mock.lastFrameIndex = desc->frameIndex;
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

DlssNrEvalDesc makeValidDesc(uint64_t frameIdx, uint32_t w, uint32_t h) {
    DlssNrEvalDesc desc{};
    desc.frameIndex = frameIdx;
    desc.renderWidth = w;
    desc.renderHeight = h;
    desc.hasCleanHdrColor = true;
    desc.hasMotionVectors = true;
    desc.hasDepth = true;
    desc.uiLayerIsolated = true;
    desc.gbuffer.packedNormalsTex = kDummyTex1;
    desc.gbuffer.materialTex = kDummyTex2;
    desc.gbuffer.depthTex = kDummyTex3;
    desc.gbuffer.width = w;
    desc.gbuffer.height = h;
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
    cfg.libraryPath = "/nonexistent/path/sl.dlss_nr.dll";
    check(!backend.initialize(kDummyDevice, kDummyQueue, 1920, 1080, cfg),
          "missing user-staged DLL must fail open");
    check(std::strlen(backend.unavailableReason()) > 0,
          "missing DLL must populate unavailableReason");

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

void testMockHappyPathAndInvalidGBufferRejection() {
    g_mock = {};
    NvidiaDlssNrBackend backend;
    DlssNrRuntimeConfig cfg{};
    cfg.enabled = true;
    cfg.useManualHooking = true;

    check(backend.initializeWithOps(kDummyDevice, kDummyQueue, 2560, 1440, cfg, makeMockOps()),
          "mock happy path initializeWithOps should succeed");
    check(backend.isInitialized(), "backend should be initialized");
    check(g_mock.lastManualHooking, "manual hooking flag must be forwarded");

    // Valid frame evaluates cleanly.
    const auto validDesc = makeValidDesc(10, 2560, 1440);
    check(backend.evaluate(validDesc), "valid GBufferFrameInputs should evaluate");
    check(g_mock.evalCalls == 1 && g_mock.lastFrameIndex == 10,
          "evaluate should invoke ops.evaluate once with frame 10");

    // Stale frameIndex in GBufferFrameInputs must fail open without calling ops.evaluate.
    auto staleDesc = validDesc;
    staleDesc.gbuffer.frameIndex = 9;
    check(!backend.evaluate(staleDesc), "stale GBuffer frameIndex must fail open");
    check(g_mock.evalCalls == 1, "stale GBuffer must not invoke ops.evaluate");

    // Unisolated UiLayer must fail open (zero HUD contamination invariant).
    auto hudDesc = validDesc;
    hudDesc.uiLayerIsolated = false;
    check(!backend.evaluate(hudDesc), "non-isolated UiLayer must fail open");
    check(g_mock.evalCalls == 1, "non-isolated UiLayer must not invoke ops.evaluate");

    // Resolution mismatch must fail open.
    auto mismatchDesc = makeValidDesc(11, 1920, 1080);
    check(!backend.evaluate(mismatchDesc), "resolution mismatch must fail open");

    const auto snap = backend.statusSnapshot();
    check(snap.evaluatedFrames == 1, "evaluatedFrames should be 1");
    check(snap.skippedInvalidFrames == 3, "skippedInvalidFrames should be 3");

    // Runtime evaluate error latches faulted_ and fails open on subsequent frames.
    g_mock.evalRc = -5;
    check(!backend.evaluate(makeValidDesc(12, 2560, 1440)), "evaluate error must return false");
    check(backend.isFaulted(), "evaluate error must latch faulted_");
    check(!backend.evaluate(makeValidDesc(13, 2560, 1440)), "faulted backend must fail open");
    check(g_mock.evalCalls == 2, "faulted backend must not invoke ops.evaluate again");

    backend.shutdown();
    check(!backend.isInitialized(), "shutdown should clear initialized_");
    check(g_mock.releaseCalls == 1 && g_mock.unloadCalls == 1,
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

int main() {
    testFailOpenWhenDisabledOrMissingDll();
    testFailOpenOnAbiMismatchAndWine();
    testMockHappyPathAndInvalidGBufferRejection();
    testPartialInitCleanup();
    testAbandonForProcessExit();

    if (g_failures > 0) {
        std::fprintf(stderr, "nvidia_dlss_nr_test: %d failure(s)\n", g_failures);
        return EXIT_FAILURE;
    }
    std::printf("nvidia_dlss_nr_test: ALL PASS\n");
    return EXIT_SUCCESS;
}
