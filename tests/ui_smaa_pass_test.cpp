#include "ui_layer.h"
#include "ui_smaa_pass.h"

#include <cmath>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifdef _WIN32
#include <d3dcompiler.h>
#include <wrl/client.h>
#endif

namespace {

int g_failures = 0;

void expect(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

void testTileGridMath() {
    using edpe::computeSmaaTileGrid;

    // Zero dimensions must return 0 tiles.
    {
        const auto g0 = computeSmaaTileGrid(0u, 0u);
        expect(g0.tilesX == 0u && g0.tilesY == 0u && g0.totalTiles == 0u, "0x0 tile grid");
        const auto g1 = computeSmaaTileGrid(1920u, 0u);
        expect(g1.tilesX == 0u && g1.tilesY == 0u && g1.totalTiles == 0u, "1920x0 tile grid");
        const auto g2 = computeSmaaTileGrid(0u, 1080u);
        expect(g2.tilesX == 0u && g2.tilesY == 0u && g2.totalTiles == 0u, "0x1080 tile grid");
    }

    // 1920x1080 -> ceil(1920/32)=60, ceil(1080/8)=135, total=8100
    {
        const auto g = computeSmaaTileGrid(1920u, 1080u);
        expect(g.tilesX == 60u && g.tilesY == 135u && g.totalTiles == 8100u, "1920x1080 tile grid");
    }

    // 2560x1440 -> ceil(2560/32)=80, ceil(1440/8)=180, total=14400
    {
        const auto g = computeSmaaTileGrid(2560u, 1440u);
        expect(g.tilesX == 80u && g.tilesY == 180u && g.totalTiles == 14400u, "2560x1440 tile grid");
    }

    // 3840x2160 -> ceil(3840/32)=120, ceil(2160/8)=270, total=32400
    {
        const auto g = computeSmaaTileGrid(3840u, 2160u);
        expect(g.tilesX == 120u && g.tilesY == 270u && g.totalTiles == 32400u, "3840x2160 tile grid");
    }

    // Non-multiple dimensions: 1366x768 -> ceil(1366/32)=43, ceil(768/8)=96, total=4128
    {
        const auto g = computeSmaaTileGrid(1366u, 768u);
        expect(g.tilesX == 43u && g.tilesY == 96u && g.totalTiles == 4128u, "1366x768 tile grid");
    }

    // Minimum non-zero: 1x1 -> 1x1, total=1
    {
        const auto g = computeSmaaTileGrid(1u, 1u);
        expect(g.tilesX == 1u && g.tilesY == 1u && g.totalTiles == 1u, "1x1 tile grid");
    }
}

void testLifecycleStateMachine() {
    using edpe::UiSmaaLifecycle;
    using edpe::UiSmaaState;

    UiSmaaLifecycle lc;
    expect(lc.state() == UiSmaaState::Uninitialized, "initial state is Uninitialized");
    expect(!lc.shouldAttemptAllocate(0u, 0u), "0x0 never attempts allocation");
    expect(lc.shouldAttemptAllocate(2560u, 1440u), "Uninitialized attempts allocation");

    // Transition: Uninitialized -> Ready
    lc.markReady(2560u, 1440u);
    expect(lc.state() == UiSmaaState::Ready, "state is Ready after markReady");
    expect(lc.isReadyFor(2560u, 1440u), "isReadyFor matches current size");
    expect(!lc.isReadyFor(1920u, 1080u), "isReadyFor false for other size");
    expect(!lc.shouldAttemptAllocate(2560u, 1440u), "Ready does not re-allocate for same size");

    // Same-size resize is a no-op
    lc.onResize(2560u, 1440u);
    expect(lc.state() == UiSmaaState::Ready, "same-size onResize preserves Ready");

    // Allocation failure -> StoodDown (no per-frame retry for same size)
    lc.markStoodDown(2560u, 1440u);
    expect(lc.state() == UiSmaaState::StoodDown, "state is StoodDown after failure");
    expect(!lc.isReadyFor(2560u, 1440u), "StoodDown is not ready");
    expect(!lc.shouldAttemptAllocate(2560u, 1440u), "StoodDown suppresses retry for same size");

    // Same-size resize while StoodDown stays StoodDown
    lc.onResize(2560u, 1440u);
    expect(lc.state() == UiSmaaState::StoodDown, "same-size onResize preserves StoodDown");
    expect(!lc.shouldAttemptAllocate(2560u, 1440u), "still suppresses retry after same-size resize");

    // Different-size resize resets StoodDown and allows a fresh attempt
    lc.onResize(1920u, 1080u);
    expect(lc.state() == UiSmaaState::Uninitialized, "new-size onResize resets StoodDown");
    expect(lc.shouldAttemptAllocate(1920u, 1080u), "new size allows allocation attempt");

    lc.markReady(1920u, 1080u);
    expect(lc.isReadyFor(1920u, 1080u), "ready for resized dimensions");

    // Direct size mismatch in shouldAttemptAllocate also allows re-allocation
    lc.markStoodDown(1920u, 1080u);
    expect(lc.shouldAttemptAllocate(3840u, 2160u), "size change overrides StoodDown");

    // Shutdown/reset clears everything
    lc.reset();
    expect(lc.state() == UiSmaaState::Uninitialized && lc.width() == 0u && lc.height() == 0u,
           "reset restores Uninitialized 0x0");
}

void testCompositeEarlyOutForUiSmaa() {
    using edpe::evaluateUiCompositeEarlyOut;

    const float neutralMult[3] = {1.0f, 1.0f, 1.0f};
    const float blackFloor[3] = {0.02f, 0.02f, 0.02f};
    const float emptyHdr[4] = {0.0f, 0.0f, 0.0f, 1.0f};

    // 1. Outer SMAA-blended HUD pixel: raw tHdrUi is empty (0,0,0,1), tUi has blended RGB (tUi.a is always 1.0 from tonemap).
    // Must NOT early-out when hasUiSmaa=true, MUST early-out when hasUiSmaa=false.
    {
        const float smaaUi[4] = {0.35f, 0.15f, 0.0f, 1.0f};
        const auto withSmaa = evaluateUiCompositeEarlyOut(emptyHdr, smaaUi, blackFloor, neutralMult, true, false);
        expect(!withSmaa.earlyOut, "SMAA outer pixel must not early-out when hasUiSmaa=1");
        expect(std::fabs(withSmaa.transmittance - 1.0f) < 1e-6f, "hasUiSmaa=1 preserves saturate(hdrUi.a) transmittance");
        expect(withSmaa.uiRaw[0] > 0.3f && withSmaa.uiRaw[1] > 0.1f, "hasUiSmaa=1 preserves blended uiRaw");

        const auto withoutSmaa = evaluateUiCompositeEarlyOut(emptyHdr, smaaUi, blackFloor, neutralMult, false, false);
        expect(withoutSmaa.earlyOut, "hasUiSmaa=0 preserves legacy early-out on empty tHdrUi");
        expect(std::fabs(withoutSmaa.transmittance - 1.0f) < 1e-6f, "hasUiSmaa=0 uses saturate(hdrUi.a)");
    }

    // 2. Translucent HUD backdrop (e.g. station menu): hdrUi.a < 1.0 while tUi.a == 1.0 from tonemap reissue.
    // Must NOT early-out and MUST preserve hdrUi.a transmittance in both modes.
    {
        const float backdropHdr[4] = {0.0f, 0.0f, 0.0f, 0.35f};
        const float backdropUi[4] = {blackFloor[0], blackFloor[1], blackFloor[2], 1.0f};
        const auto withSmaa = evaluateUiCompositeEarlyOut(backdropHdr, backdropUi, blackFloor, neutralMult, true, false);
        expect(!withSmaa.earlyOut, "translucent HUD backdrop must not early-out when hasUiSmaa=1");
        expect(std::fabs(withSmaa.transmittance - 0.35f) < 1e-6f, "hasUiSmaa=1 keeps hdrUi.a transmittance (does not overwrite with tUi.a=1)");

        const auto withoutSmaa = evaluateUiCompositeEarlyOut(backdropHdr, backdropUi, blackFloor, neutralMult, false, false);
        expect(!withoutSmaa.earlyOut, "translucent HUD backdrop must not early-out when hasUiSmaa=0");
        expect(std::fabs(withoutSmaa.transmittance - 0.35f) < 1e-6f, "hasUiSmaa=0 keeps hdrUi.a transmittance");
    }

    // 3. Empty pixel with tUi == (blackFloor, 1.0) must early-out in BOTH modes (no background noise).
    {
        const float emptyUi[4] = {blackFloor[0], blackFloor[1], blackFloor[2], 1.0f};
        const auto withSmaa = evaluateUiCompositeEarlyOut(emptyHdr, emptyUi, blackFloor, neutralMult, true, false);
        expect(withSmaa.earlyOut, "empty pixel at blackFloor must early-out when hasUiSmaa=1");
        expect(withSmaa.uiRaw[0] <= 1e-6f && withSmaa.uiRaw[1] <= 1e-6f && withSmaa.uiRaw[2] <= 1e-6f,
               "empty pixel uiRaw is zero after blackFloor subtraction");

        const auto withoutSmaa = evaluateUiCompositeEarlyOut(emptyHdr, emptyUi, blackFloor, neutralMult, false, false);
        expect(withoutSmaa.earlyOut, "empty pixel at blackFloor must early-out when hasUiSmaa=0");
    }

    // 4. debugView bypasses early-out in both modes and preserves hdrUi.a transmittance.
    {
        const float backdropHdr[4] = {0.0f, 0.0f, 0.0f, 0.40f};
        const float smaaUi[4] = {0.35f, 0.15f, 0.0f, 1.0f};
        const auto dbgSmaa = evaluateUiCompositeEarlyOut(backdropHdr, smaaUi, blackFloor, neutralMult, true, true);
        expect(!dbgSmaa.earlyOut, "debugView never early-outs with hasUiSmaa=1");
        expect(std::fabs(dbgSmaa.transmittance - 0.40f) < 1e-6f, "debugView with hasUiSmaa=1 preserves hdrUi.a");

        const auto dbgNoSmaa = evaluateUiCompositeEarlyOut(backdropHdr, smaaUi, blackFloor, neutralMult, false, true);
        expect(!dbgNoSmaa.earlyOut, "debugView never early-outs with hasUiSmaa=0");
        expect(std::fabs(dbgNoSmaa.transmittance - 0.40f) < 1e-6f, "debugView with hasUiSmaa=0 preserves hdrUi.a");
    }
}

#ifdef _WIN32
void testShaderCompilation() {
    auto compileCs = [](const char* src, const char* entry, const char* label) {
        Microsoft::WRL::ComPtr<ID3DBlob> code;
        Microsoft::WRL::ComPtr<ID3DBlob> err;
        const HRESULT hr = D3DCompile(
            src, std::strlen(src), label, nullptr, nullptr,
            entry, "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &code, &err);
        if (FAILED(hr) || !code || code->GetBufferSize() == 0) {
            std::fprintf(stderr, "FAIL: D3DCompile(%s / %s) hr=0x%08X: %s\n",
                         label, entry, static_cast<unsigned>(hr),
                         (err && err->GetBufferPointer())
                             ? static_cast<const char*>(err->GetBufferPointer())
                             : "<no error message>");
            ++g_failures;
        }
    };

    compileCs(edpe::kUiSmaaEdgesCsHlsl, "cs_smaa_edges", "ui_smaa_edges.hlsl");
    compileCs(edpe::kUiSmaaWeightsCsHlsl, "cs_smaa_weights", "ui_smaa_weights.hlsl");
    compileCs(edpe::kUiSmaaBlendCsHlsl, "cs_smaa_blend", "ui_smaa_blend.hlsl");
}
#endif

} // namespace

int main() {
    testTileGridMath();
    testLifecycleStateMachine();
    testCompositeEarlyOutForUiSmaa();
#ifdef _WIN32
    testShaderCompilation();
#endif
    if (g_failures != 0) {
        std::fprintf(stderr, "ui_smaa_pass_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("ui_smaa_pass_test: ALL PASSED\n");
    return 0;
}
