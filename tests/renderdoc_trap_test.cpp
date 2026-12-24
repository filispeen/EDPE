#include "renderdoc_trap.h"
#include "renderdoc_app.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

static_assert(offsetof(edpe::RenderDocApi160Prefix, TriggerMultiFrameCapture) ==
                  offsetof(RENDERDOC_API_1_6_0, TriggerMultiFrameCapture),
              "RenderDocApi160Prefix::TriggerMultiFrameCapture offset must match RENDERDOC_API_1_6_0");
static_assert(edpe::kRenderDocApiVersion160 == static_cast<int>(eRENDERDOC_API_Version_1_6_0),
              "kRenderDocApiVersion160 must match eRENDERDOC_API_Version_1_6_0");

namespace {

int testUnavailableFailOpen() {
    // 1. Empty TriggerFn simulates missing renderdoc.dll.
    {
        edpe::RenderDocTrap trap(edpe::RenderDocTrap::TriggerFn{});
        if (!trap.isUnavailable()) return 10;
        if (trap.requestCapture(2, 1000, 0x01u) != edpe::RenderDocTrap::Status::Unavailable) {
            return 11;
        }
    }

    // 2. Default constructor without renderdoc.dll loaded in test process must fail open once.
    {
        edpe::RenderDocTrap trap;
        if (trap.isBound()) return 12;
        const auto st1 = trap.requestCapture(2, 1000, 0x01u);
        if (st1 != edpe::RenderDocTrap::Status::Unavailable) return 13;
        if (!trap.isBound() || !trap.isUnavailable()) return 14;
        const auto st2 = trap.requestCapture(2, 20000, 0x01u);
        if (st2 != edpe::RenderDocTrap::Status::Unavailable) return 15;
    }

    return 0;
}

int testTriggerAndCooldown() {
    std::vector<uint32_t> calls;
    edpe::RenderDocTrap trap([&](uint32_t frames) { calls.push_back(frames); }, 15000);

    // First call at t=1000ms triggers 2-frame capture.
    if (trap.requestCapture(2, 1000, 0x01u) != edpe::RenderDocTrap::Status::Triggered) return 20;
    if (calls.size() != 1 || calls[0] != 2u) return 21;
    if (trap.lastCapturedFrames() != 2u || trap.lastAnomalyMask() != 0x01u) return 22;

    // Repeated call at t=15999ms (< 15000ms elapsed) returns CooldownActive without invoking trigger.
    if (trap.requestCapture(2, 15999, 0x02u) != edpe::RenderDocTrap::Status::CooldownActive) {
        return 23;
    }
    if (calls.size() != 1) return 24;

    // Call at t=16000ms (exactly 15000ms elapsed) triggers again.
    if (trap.requestCapture(2, 16000, 0x04u) != edpe::RenderDocTrap::Status::Triggered) return 25;
    if (calls.size() != 2 || calls[1] != 2u) return 26;
    if (trap.lastAnomalyMask() != 0x04u) return 27;

    // Monotonicity guard: timestamp earlier than lastCaptureMs_ stays in cooldown.
    if (trap.requestCapture(2, 5000, 0x08u) != edpe::RenderDocTrap::Status::CooldownActive) {
        return 28;
    }
    if (calls.size() != 2) return 29;

    return 0;
}

int testNumFramesClamping() {
    std::vector<uint32_t> calls;
    edpe::RenderDocTrap trap([&](uint32_t frames) { calls.push_back(frames); }, 100);

    if (trap.requestCapture(0, 100, 0x01u) != edpe::RenderDocTrap::Status::Triggered) return 30;
    if (trap.requestCapture(10, 250, 0x01u) != edpe::RenderDocTrap::Status::Triggered) return 31;
    if (trap.requestCapture(2, 400, 0x01u) != edpe::RenderDocTrap::Status::Triggered) return 32;

    if (calls.size() != 3) return 33;
    if (calls[0] != 1u) return 34; // 0 -> 1
    if (calls[1] != 3u) return 35; // 10 -> 3
    if (calls[2] != 2u) return 36; // 2 -> 2

    return 0;
}

} // namespace

int main() {
    if (const int rc = testUnavailableFailOpen(); rc != 0) {
        std::fprintf(stderr, "testUnavailableFailOpen failed (%d)\n", rc);
        return rc;
    }
    if (const int rc = testTriggerAndCooldown(); rc != 0) {
        std::fprintf(stderr, "testTriggerAndCooldown failed (%d)\n", rc);
        return rc;
    }
    if (const int rc = testNumFramesClamping(); rc != 0) {
        std::fprintf(stderr, "testNumFramesClamping failed (%d)\n", rc);
        return rc;
    }
    std::printf("renderdoc_trap_test: all checks passed\n");
    return 0;
}
