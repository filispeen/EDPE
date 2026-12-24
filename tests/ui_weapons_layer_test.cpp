#include "ui_layer.h"

#include <cstdio>
#include <cstdint>

namespace {

int g_failures = 0;

void expect(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

void testWeaponsFireClassifier() {
    using edpe::isWeaponsFireDraw;
    using edpe::isHudLayerDraw;

    // Exact 3 known Cobra weapons-fire / shield-hit pairs must match.
    constexpr uint64_t kLaserVs  = 0x1F17BF54DB6EE407ull;
    constexpr uint64_t kLaserPs  = 0xA75C1DB6562B8CA7ull;
    constexpr uint64_t kMultiVs  = 0x128798F964672DC3ull;
    constexpr uint64_t kMultiPs  = 0xC5DF9CC943476289ull;
    constexpr uint64_t kShieldVs = 0xADDFAD4A6ABE2A97ull;
    constexpr uint64_t kShieldPs = 0xC49F999F7D3C801Dull;

    expect(isWeaponsFireDraw(kLaserVs, kLaserPs), "laser/bolt pair must match");
    expect(isWeaponsFireDraw(kMultiVs, kMultiPs), "multicannon pair must match");
    expect(isWeaponsFireDraw(kShieldVs, kShieldPs), "shield hit pair must match");

    // Partial matches, cross-paired hashes, and zero hashes must NOT match.
    expect(!isWeaponsFireDraw(0ull, 0ull), "zero hashes must not match");
    expect(!isWeaponsFireDraw(kLaserVs, 0ull), "laser VS alone must not match");
    expect(!isWeaponsFireDraw(0ull, kLaserPs), "laser PS alone must not match");
    expect(!isWeaponsFireDraw(kMultiVs, 0ull), "multicannon VS alone must not match");
    expect(!isWeaponsFireDraw(0ull, kMultiPs), "multicannon PS alone must not match");
    expect(!isWeaponsFireDraw(kShieldVs, 0ull), "shield VS alone must not match");
    expect(!isWeaponsFireDraw(0ull, kShieldPs), "shield PS alone must not match");

    // Cross-paired combinations must return false.
    expect(!isWeaponsFireDraw(kLaserVs, kMultiPs), "cross-pair laser VS + multi PS must not match");
    expect(!isWeaponsFireDraw(kLaserVs, kShieldPs), "cross-pair laser VS + shield PS must not match");
    expect(!isWeaponsFireDraw(kMultiVs, kLaserPs), "cross-pair multi VS + laser PS must not match");
    expect(!isWeaponsFireDraw(kMultiVs, kShieldPs), "cross-pair multi VS + shield PS must not match");
    expect(!isWeaponsFireDraw(kShieldVs, kLaserPs), "cross-pair shield VS + laser PS must not match");
    expect(!isWeaponsFireDraw(kShieldVs, kMultiPs), "cross-pair shield VS + multi PS must not match");

    // Mutual exclusivity: none of the 3 weapons pairs may match main HUD interception.
    expect(!isHudLayerDraw(kLaserVs, kLaserPs, true), "laser pair must not enter main HUD layer");
    expect(!isHudLayerDraw(kMultiVs, kMultiPs, true), "multicannon pair must not enter main HUD layer");
    expect(!isHudLayerDraw(kShieldVs, kShieldPs, true), "shield hit pair must not enter main HUD layer");
    expect(!isHudLayerDraw(kLaserVs, kLaserPs, false), "laser pair false on LDR target");

    // Sanity check: known HUD pair still matches isHudLayerDraw on HDR target.
    expect(isHudLayerDraw(0x81216C77F90DEDD6ull, 0x123456789ABCDEF0ull, true),
           "known cockpit HUD VS still matches on HDR target");
    expect(!isHudLayerDraw(0x81216C77F90DEDD6ull, 0x123456789ABCDEF0ull, false),
           "known cockpit HUD VS rejected on non-HDR target");
}

void testLazyClearAndFrameLifecycle() {
    edpe::WeaponsLayerFrameState state;

    // Initial state: clean, no weapons layer.
    expect(!state.dirty, "initial state is not dirty");
    expect(!state.tonemapped, "initial state is not tonemapped");
    expect(!state.hasWeaponsLayer(), "initial hasWeaponsLayer is false");

    // Frame 1: no weapons draws -> remains clean.
    state.beginFrame();
    expect(!state.dirty && !state.hasWeaponsLayer(), "beginFrame keeps empty frame clean");

    // Frame 2: first weapons draw triggers lazy clear; subsequent draws in same frame do not.
    const bool needClear1 = state.markDrawAndNeedsClear();
    expect(needClear1, "first weapons draw must request lazy clear");
    expect(state.dirty, "dirty becomes true after first draw");
    expect(!state.hasWeaponsLayer(), "hasWeaponsLayer stays false until tonemap re-issue");

    const bool needClear2 = state.markDrawAndNeedsClear();
    expect(!needClear2, "second weapons draw in same frame must not re-clear");
    expect(state.dirty, "dirty stays true after second draw");

    // Tonemap re-issue completes -> hasWeaponsLayer becomes true.
    state.markTonemapped();
    expect(state.hasWeaponsLayer(), "hasWeaponsLayer is true after tonemap re-issue");

    // Frame 3: beginFrame resets both dirty and hasWeaponsLayer.
    state.beginFrame();
    expect(!state.dirty, "next beginFrame resets dirty");
    expect(!state.tonemapped, "next beginFrame resets tonemapped");
    expect(!state.hasWeaponsLayer(), "next beginFrame resets hasWeaponsLayer");

    // Marking tonemapped on a clean frame must be a no-op.
    state.markTonemapped();
    expect(!state.hasWeaponsLayer(), "markTonemapped on clean frame does not enable weapons layer");
}

} // namespace

int main() {
    testWeaponsFireClassifier();
    testLazyClearAndFrameLifecycle();
    if (g_failures != 0) {
        std::fprintf(stderr, "ui_weapons_layer_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("ui_weapons_layer_test: ALL PASSED\n");
    return 0;
}
