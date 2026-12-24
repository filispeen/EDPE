#include "jump_debug_trap.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

edpe::JumpFrameSample makeCleanSample(uint64_t frame) {
    edpe::JumpFrameSample s{};
    s.frame = frame;
    s.sceneSeq = frame;
    s.seqDeltaSincePresent = 1;
    s.resizedSinceLastEval = false;
    s.evalReset = false;
    s.fgReset = false;
    s.originReanchor = false;
    s.teleportHold = false;
    s.probeFallback = false;
    s.consecutiveFallbackFrames = 0;
    s.recoveredFromFallback = false;
    s.jitterActive = true;
    s.hasFreshSceneJitter = true;
    s.upstreamInjectedDraws = 12;
    s.cb1Writes = 3;
    s.jitX = 0.25f;
    s.jitY = -0.125f;
    s.prevJitX = -0.25f;
    s.prevJitY = 0.125f;
    s.moveDist = 0.5f;
    s.rotDeg = 0.1f;
    return s;
}

int testClassifyAllSevenBits() {
    // Baseline clean frame must classify as none.
    const auto clean = makeCleanSample(10);
    if (edpe::classifyJumpAnomalies(clean) != edpe::kJumpAnomalyNone) return 10;

    // 1. kOriginReanchorNoReset
    {
        auto s = clean;
        s.originReanchor = true;
        if (edpe::classifyJumpAnomalies(s) != edpe::kOriginReanchorNoReset) return 11;
        s.evalReset = true;
        if (edpe::classifyJumpAnomalies(s) != edpe::kJumpAnomalyNone) return 12;
    }

    // 2. kFallbackFrame (fires even if evalReset == true because fallback itself is tracked)
    {
        auto s = clean;
        s.consecutiveFallbackFrames = 1;
        if (edpe::classifyJumpAnomalies(s) != edpe::kFallbackFrame) return 13;
        s.consecutiveFallbackFrames = 2;
        s.evalReset = true;
        if (edpe::classifyJumpAnomalies(s) != edpe::kFallbackFrame) return 14;
    }

    // 3. kFallbackRecoveryNoReset
    {
        auto s = clean;
        s.recoveredFromFallback = true;
        if (edpe::classifyJumpAnomalies(s) != edpe::kFallbackRecoveryNoReset) return 15;
        s.evalReset = true;
        if (edpe::classifyJumpAnomalies(s) != edpe::kJumpAnomalyNone) return 16;
    }

    // 4. kTeleportHoldNoReset
    {
        auto s = clean;
        s.teleportHold = true;
        if (edpe::classifyJumpAnomalies(s) != edpe::kTeleportHoldNoReset) return 17;
        s.evalReset = true;
        if (edpe::classifyJumpAnomalies(s) != edpe::kJumpAnomalyNone) return 18;
    }

    // 5. kUpstreamJitterBlindSpot
    {
        auto s = clean;
        s.upstreamInjectedDraws = 4;
        s.hasFreshSceneJitter = false;
        if (edpe::classifyJumpAnomalies(s) != edpe::kUpstreamJitterBlindSpot) return 19;
        s.upstreamInjectedDraws = 0;
        if (edpe::classifyJumpAnomalies(s) != edpe::kJumpAnomalyNone) return 20;
    }

    // 6. kMidframeSeqAdvance
    {
        auto s = clean;
        s.seqDeltaSincePresent = 2;
        if (edpe::classifyJumpAnomalies(s) != edpe::kMidframeSeqAdvance) return 21;
        s.seqDeltaSincePresent = 1;
        if (edpe::classifyJumpAnomalies(s) != edpe::kJumpAnomalyNone) return 22;
        s.seqDeltaSincePresent = 0;
        if (edpe::classifyJumpAnomalies(s) != edpe::kJumpAnomalyNone) return 23;
    }

    // 7. kResizeWithoutReset
    {
        auto s = clean;
        s.resizedSinceLastEval = true;
        if (edpe::classifyJumpAnomalies(s) != edpe::kResizeWithoutReset) return 24;
        s.evalReset = true;
        if (edpe::classifyJumpAnomalies(s) != edpe::kJumpAnomalyNone) return 25;
    }

    return 0;
}

int testRingWrapAroundAndPostDump() {
    edpe::JumpDebugTrap<180> trap(3000);
    std::vector<std::string> lines;
    auto emit = [&](const char* line) { lines.emplace_back(line); };

    // Record 249 clean frames (> 180 capacity -> forces wrap-around).
    for (uint64_t f = 1; f <= 249; ++f) {
        const uint32_t trig = trap.recordFrame(makeCleanSample(f), f * 16, emit);
        if (trig != edpe::kJumpAnomalyNone) return 30;
    }
    if (!lines.empty()) return 31;
    if (trap.size() != 180) return 32;

    // Frame 250 triggers originReanchor without evalReset.
    auto trigSample = makeCleanSample(250);
    trigSample.originReanchor = true;
    const uint32_t trig = trap.recordFrame(trigSample, 250 * 16, emit);
    if (trig != edpe::kOriginReanchorNoReset) return 33;
    if (lines.size() != 6) return 34; // [245..250]
    if (trap.postDumpRemaining() != 2) return 35;

    for (size_t i = 0; i < 6; ++i) {
        const std::string expectedFrame = " f=" + std::to_string(245 + i) + " ";
        if (lines[i].find(expectedFrame) == std::string::npos) return 36;
    }
    if (lines[5].find("TRIG") == std::string::npos) return 37;

    // Verify all required field tokens are present on the trigger line.
    const std::string& tLine = lines[5];
    const char* requiredTokens[] = {
        "[JUMP-TRAP]", "f=250", "seq=250", "dSeq=1", "mask=0x01", "rst=0", "fgRst=0",
        "reanch=1", "fb=0", "rec=0", "hold=0", "upInj=12", "cb1W=3", "freshJ=1",
        "jit=(0.2500,-0.1250)", "pJit=(-0.2500,0.1250)", "mv=0.500", "rot=0.100"
    };
    for (const char* tok : requiredTokens) {
        if (tLine.find(tok) == std::string::npos) {
            std::fprintf(stderr, "Missing token '%s' in: %s\n", tok, tLine.c_str());
            return 38;
        }
    }

    // Frames 251 and 252 must be emitted as POST; frame 253 must emit nothing.
    lines.clear();
    if (trap.recordFrame(makeCleanSample(251), 251 * 16, emit) != edpe::kJumpAnomalyNone) return 39;
    if (lines.size() != 1 || lines[0].find("POST") == std::string::npos ||
        lines[0].find(" f=251 ") == std::string::npos) {
        return 40;
    }

    if (trap.recordFrame(makeCleanSample(252), 252 * 16, emit) != edpe::kJumpAnomalyNone) return 41;
    if (lines.size() != 2 || lines[1].find("POST") == std::string::npos ||
        lines[1].find(" f=252 ") == std::string::npos) {
        return 42;
    }
    if (trap.postDumpRemaining() != 0) return 43;

    if (trap.recordFrame(makeCleanSample(253), 253 * 16, emit) != edpe::kJumpAnomalyNone) return 44;
    if (lines.size() != 2) return 45;

    return 0;
}

int testPerClassCooldown() {
    edpe::JumpDebugTrap<180> trap(3000);
    std::vector<std::string> lines;
    auto emit = [&](const char* line) { lines.emplace_back(line); };

    // First trigger at t=1000ms (kTeleportHoldNoReset).
    auto s1 = makeCleanSample(1);
    s1.teleportHold = true;
    if (trap.recordFrame(s1, 1000, emit) != edpe::kTeleportHoldNoReset) return 50;
    lines.clear();

    // Same class at t=2000ms (< 3000ms cooldown) must NOT re-trigger (only POST dump runs).
    auto s2 = makeCleanSample(2);
    s2.teleportHold = true;
    if (trap.recordFrame(s2, 2000, emit) != edpe::kJumpAnomalyNone) return 51;
    if (lines.size() != 1 || lines[0].find("POST") == std::string::npos) return 52;
    lines.clear();

    // Different class at t=2500ms (kMidframeSeqAdvance) MUST trigger immediately.
    auto s3 = makeCleanSample(3);
    s3.seqDeltaSincePresent = 3;
    if (trap.recordFrame(s3, 2500, emit) != edpe::kMidframeSeqAdvance) return 53;
    if (lines.size() != 3) return 54; // 3 frames recorded so far: [1..3]
    lines.clear();

    // First class at t=4000ms (exactly 3000ms after t=1000ms) MUST trigger again.
    auto s4 = makeCleanSample(4);
    s4.teleportHold = true;
    if (trap.recordFrame(s4, 4000, emit) != edpe::kTeleportHoldNoReset) return 55;
    if (lines.size() != 4) return 56; // [1..4]

    return 0;
}

int testManualDump120Frames() {
    edpe::JumpDebugTrap<> trap(3000);
    static_assert(edpe::JumpDebugTrap<>::capacity() == 480, "Default ring buffer should hold 480 frames");
    static_assert(edpe::JumpDebugTrap<>::kDefaultManualWindow == 360, "Default manual dump window should be 360 frames");
    std::vector<std::string> lines;
    auto emit = [&](const char* line) { lines.emplace_back(line); };

    // Empty buffer edge case.
    if (trap.triggerManualDump(100, emit) != 0) return 60;
    if (lines.size() != 1 || lines[0].find("[JUMP-TRAP MANUAL]") == std::string::npos) return 61;
    lines.clear();

    // Record 420 clean frames with distinct peak moveDist at frame 180 and peak rotDeg at frame 395.
    for (uint64_t f = 1; f <= 420; ++f) {
        auto s = makeCleanSample(f);
        s.moveDist = 0.2f;
        s.rotDeg = 0.1f;
        if (f == 180) s.moveDist = 42.5f;
        if (f == 395) s.rotDeg = 17.25f;
        if (trap.recordFrame(s, f * 8, emit) != edpe::kJumpAnomalyNone) return 62;
    }
    if (!lines.empty()) return 63;

    const size_t dumped = trap.triggerManualDump(420 * 8, emit);
    if (dumped != 360) return 64;
    if (lines.size() != 361) return 65; // 1 header + 360 frame lines

    // Header must summarize range 61..420 and both peaks.
    if (lines[0].find("[JUMP-TRAP MANUAL]") == std::string::npos) return 66;
    if (lines[0].find("range=61..420") == std::string::npos) return 67;
    if (lines[0].find("peakMv=42.500@f180") == std::string::npos) return 68;
    if (lines[0].find("peakRot=17.250@f395") == std::string::npos) return 69;

    // Verify chronological order 61..420 and peak annotations.
    for (size_t i = 0; i < 360; ++i) {
        const uint64_t expectedFrame = 61 + i;
        const std::string token = " f=" + std::to_string(expectedFrame) + " ";
        if (lines[1 + i].find(token) == std::string::npos) return 70;
    }
    if (lines[1 + (180 - 61)].find("<PEAK_MV>") == std::string::npos) return 71;
    if (lines[1 + (395 - 61)].find("<PEAK_ROT>") == std::string::npos) return 72;
    if (lines[360].find("MANUAL") == std::string::npos) return 73;

    // Verify smaller-capacity instantiation safely clamps manual dump window to Capacity.
    edpe::JumpDebugTrap<120> smallTrap(3000);
    lines.clear();
    for (uint64_t f = 1; f <= 150; ++f) {
        if (smallTrap.recordFrame(makeCleanSample(f), f * 8, emit) != edpe::kJumpAnomalyNone) return 74;
    }
    if (smallTrap.triggerManualDump(150 * 8, emit) != 120) return 75;
    if (lines.size() != 121 || lines[0].find("range=31..150") == std::string::npos) return 76;

    return 0;
}

} // namespace

int main() {
    if (const int rc = testClassifyAllSevenBits(); rc != 0) {
        std::fprintf(stderr, "testClassifyAllSevenBits failed (%d)\n", rc);
        return rc;
    }
    if (const int rc = testRingWrapAroundAndPostDump(); rc != 0) {
        std::fprintf(stderr, "testRingWrapAroundAndPostDump failed (%d)\n", rc);
        return rc;
    }
    if (const int rc = testPerClassCooldown(); rc != 0) {
        std::fprintf(stderr, "testPerClassCooldown failed (%d)\n", rc);
        return rc;
    }
    if (const int rc = testManualDump120Frames(); rc != 0) {
        std::fprintf(stderr, "testManualDump120Frames failed (%d)\n", rc);
        return rc;
    }
    std::printf("jump_debug_trap_test: all checks passed\n");
    return 0;
}
