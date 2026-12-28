#include "station_opt.h"
#ifdef _WIN32
#include "config.h"
#include "station_opt_draw_mask.h"
#include <filesystem>
#endif
#include "station_opt_core.h"
#include "station_opt_gather.h"
#include "station_opt_lockfree.h"
#include "station_opt_pad_core.h"
#include "station_opt_hooks.h"
#include "station_opt_pass.h"
#include "temporal_math.h"

#include <atomic>
#include <memory>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <thread>
#include <string>
#include <vector>

using namespace edpe::station_opt;

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!(cond)) {                                                           \
            ++g_failures;                                                        \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                        \
    } while (0)

SealInput makeReadyInput(uint64_t nowMs) {
    SealInput in{};
    in.settingOn = true;
    in.docked = true;
    in.aboard = true;
    in.padInHangar = true;
    in.padR1 = 1;
    in.hasOwnPad = true;
    in.cameraInBay = true;
    in.cameraOutsideDist = 0.0f;
    in.validCell = true;
    in.nowMs = nowMs;
    return in;
}

void engageSeal(SealState& st, uint64_t& nowMs) {
    for (uint32_t i = 0; i < SealState::kCamEnterFrames; ++i) {
        nowMs += 16;
        sealStep(st, makeReadyInput(nowMs));
    }
}

void testSealStateMachineAndPriority() {
    SealState st{};
    uint64_t now = 1000;
    for (uint32_t i = 0; i < SealState::kCamEnterFrames - 1; ++i) {
        now += 16;
        sealStep(st, makeReadyInput(now));
        CHECK(!st.sealed);
    }
    now += 16;
    sealStep(st, makeReadyInput(now));
    CHECK(st.sealed);
    CHECK(st.enteredSealThisStep);
    CHECK(st.shouldBumpRigEpoch);

    // Priority check: all release conditions simultaneously -> kSettingOff wins
    {
        SealState p = st;
        SealInput in = makeReadyInput(now + 16);
        in.settingOn = false;
        in.docked = false;
        in.aboard = false;
        in.originShifted = true;
        in.padInHangar = false;
        in.hangarChanged = true;
        in.padMissingStreak = 5;
        in.mechanismMoved = true;
        in.padMoved = true;
        sealStep(p, in);
        CHECK(!p.sealed);
        CHECK(p.lastReleaseReason == ReleaseReason::kSettingOff);
    }

    // kUndocked > kOnFoot
    {
        SealState p = st;
        SealInput in = makeReadyInput(now + 16);
        in.docked = false;
        in.aboard = false;
        in.originShifted = true;
        sealStep(p, in);
        CHECK(!p.sealed);
        CHECK(p.lastReleaseReason == ReleaseReason::kUndocked);
    }

    // kOnFoot > kOriginShift, and prevents re-seal in lift/concourse
    {
        SealState p = st;
        SealInput in = makeReadyInput(now + 16);
        in.aboard = false;
        in.originShifted = true;
        sealStep(p, in);
        CHECK(!p.sealed);
        CHECK(p.lastReleaseReason == ReleaseReason::kOnFoot);

        for (int i = 0; i < 20; ++i) {
            in = makeReadyInput(now + 100 + static_cast<uint64_t>(i) * 16);
            in.aboard = false;
            sealStep(p, in);
            CHECK(!p.sealed);
        }
    }

    // kOriginShift > kPadLeftHangar, sets 2500 ms shiftHold, NOT bypassed by r1 edge!
    {
        SealState p = st;
        uint64_t t = now + 100;
        SealInput in = makeReadyInput(t);
        in.originShifted = true;
        in.padInHangar = false;
        sealStep(p, in);
        CHECK(!p.sealed);
        CHECK(p.lastReleaseReason == ReleaseReason::kOriginShift);
        CHECK(p.shiftHold);
        CHECK(p.shouldBumpRigEpoch);

        // Toggle r1: 1 -> 0 -> 1 inside 2500 ms window -> MUST NOT bypass shiftHold
        t += 100;
        in = makeReadyInput(t);
        in.padInHangar = false;
        in.padR1 = 0;
        sealStep(p, in);
        for (int i = 0; i < 20; ++i) {
            t += 50; // total elapsed < 2500 ms
            sealStep(p, makeReadyInput(t));
            CHECK(!p.sealed);
        }
        // After 2500 ms expires, 10 frames re-seal cleanly
        t = now + 100 + SealState::kOriginShiftHoldMs + 16;
        engageSeal(p, t);
        CHECK(p.sealed);
    }

    // kPadMoved sets kPadMovedHoldMs (1500 ms) hold to suppress disembark/elevator chatter
    {
        SealState p = st;
        uint64_t t = now + 100;
        SealInput in = makeReadyInput(t);
        in.padMoved = true;
        sealStep(p, in);
        CHECK(!p.sealed);
        CHECK(p.lastReleaseReason == ReleaseReason::kPadMoved);
        CHECK(p.shiftHold);

        for (int i = 0; i < 15; ++i) {
            t += 50; // total elapsed < 1500 ms
            sealStep(p, makeReadyInput(t));
            CHECK(!p.sealed);
        }
        t = now + 100 + SealState::kPadMovedHoldMs + 16;
        engageSeal(p, t);
        CHECK(p.sealed);
    }

    // kPadMissing after 3 consecutive informative passes
    {
        SealState p = st;
        SealInput in = makeReadyInput(now + 16);
        in.padMissingStreak = 2;
        sealStep(p, in);
        CHECK(p.sealed);
        in.padMissingStreak = 3;
        in.nowMs += 16;
        sealStep(p, in);
        CHECK(!p.sealed);
        CHECK(p.lastReleaseReason == ReleaseReason::kPadMissing);
    }

    // kMechanismMoved: re-seal allowed either by 30-frame return OR by r1: 1->0->1 edge
    {
        SealState p = st;
        uint64_t t = now + 100;
        SealInput in = makeReadyInput(t);
        in.mechanismMoved = true;
        sealStep(p, in);
        CHECK(!p.sealed);
        CHECK(p.lastReleaseReason == ReleaseReason::kMechanismMoved);
        CHECK(p.waitingMechReturn);

        // Path A: r1 edge 1 -> 0 -> 1 clears waitingMechReturn
        t += 16;
        in = makeReadyInput(t);
        in.padInHangar = false;
        in.padR1 = 0;
        sealStep(p, in);
        engageSeal(p, t);
        CHECK(p.sealed);

        // Path B: 30 frames of mechanismsReturned at r1 == 1
        t += 16;
        in = makeReadyInput(t);
        in.mechanismMoved = true;
        sealStep(p, in);
        CHECK(!p.sealed);
        for (uint32_t i = 0; i < SealState::kMechReturnFrames; ++i) {
            t += 16;
            in = makeReadyInput(t);
            in.mechanismsReturned = true;
            sealStep(p, in);
        }
        CHECK(!p.waitingMechReturn);
        engageSeal(p, t);
        CHECK(p.sealed);
    }

    // kCameraLeft: >2 m outside for 10 consecutive frames
    {
        SealState p = st;
        uint64_t t = now + 100;
        for (uint32_t i = 0; i < SealState::kCamLeaveFrames - 1; ++i) {
            t += 16;
            SealInput in = makeReadyInput(t);
            in.cameraInBay = false;
            in.cameraOutsideDist = 2.5f;
            sealStep(p, in);
            CHECK(p.sealed);
        }
        t += 16;
        SealInput in = makeReadyInput(t);
        in.cameraInBay = false;
        in.cameraOutsideDist = 2.5f;
        sealStep(p, in);
        CHECK(!p.sealed);
        CHECK(p.lastReleaseReason == ReleaseReason::kCameraLeft);
    }
}

void testSealRateGuardAndHangarWatch() {
    SealRateGuard guard{};
    for (int i = 0; i < 6; ++i) {
        CHECK(guard.recordAttempt(10000 + static_cast<uint64_t>(i) * 5000));
    }
    CHECK(!guard.recordAttempt(45000));
    CHECK(guard.blocked);
    // Still blocked while 6 attempts remain inside the 60 s window
    CHECK(!guard.recordAttempt(55000));
    CHECK(guard.blocked);
    // Automatically unblocks once timestamps age past kWindowMs
    CHECK(guard.recordAttempt(10000 + SealRateGuard::kWindowMs + 1));
    CHECK(!guard.blocked);
    // Explicit reset clears blocked state immediately even inside the window
    for (int i = 0; i < 6; ++i) {
        guard.recordAttempt(200000 + static_cast<uint64_t>(i) * 1000);
    }
    CHECK(!guard.recordAttempt(206500));
    CHECK(guard.blocked);
    guard.reset();
    CHECK(!guard.blocked);
    CHECK(guard.recordAttempt(206500));

    HangarWatch hw{};
    // Time out after 300 frames with r1 == 0 (on surface / arrival)
    for (uint32_t i = 0; i < HangarWatch::kTimeoutFrames; ++i) {
        hw.step(true, 0, true, 0);
    }
    CHECK(hw.state == HangarWatchState::kTimedOut);
    // r1 transitions 0 -> 1: MUST rearm!
    hw.step(true, 1, true, 0);
    CHECK(hw.rearmedThisStep);
    CHECK(hw.state == HangarWatchState::kSearching);
    // Matching shell locks
    hw.step(true, 1, true, 0xABCD0000u);
    CHECK(hw.state == HangarWatchState::kLocked);
    CHECK(hw.lockedShellAddr == 0xABCD0000u);
}

void testSunAndSunShadowDecisions() {
    SunState sun{};
    // Outpost surface r0 == 0 does NOT disable sun
    sunStep(sun, true, true, 0, true);
    CHECK(!sun.sunSkipped);
    // Inside hangar r0 == 1 or r0 == 3 disables sun
    sunStep(sun, true, true, 1, true);
    CHECK(sun.sunSkipped);
    CHECK(sun.changedThisStep);
    sunStep(sun, true, true, 3, true);
    CHECK(sun.sunSkipped);
    CHECK(!sun.changedThisStep);
    // Stale reader restores sun
    sunStep(sun, true, true, 1, false);
    CHECK(!sun.sunSkipped);
    // Setting off restores sun
    sunStep(sun, false, true, 1, true);
    CHECK(!sun.sunSkipped);

    // isSunShadowAtlasSize: matches 2/3/4-cascade horizontal D16 atlases, rejects square/other RTs
    CHECK(isSunShadowAtlasSize(1024, 512));
    CHECK(isSunShadowAtlasSize(1536, 512));
    CHECK(isSunShadowAtlasSize(2048, 512));
    CHECK(isSunShadowAtlasSize(2048, 1024));
    CHECK(isSunShadowAtlasSize(3072, 1024));
    CHECK(isSunShadowAtlasSize(4096, 1024));
    CHECK(isSunShadowAtlasSize(4096, 2048));
    CHECK(isSunShadowAtlasSize(6144, 2048));
    CHECK(isSunShadowAtlasSize(8192, 2048));
    CHECK(!isSunShadowAtlasSize(256, 256));
    CHECK(!isSunShadowAtlasSize(512, 512));
    CHECK(!isSunShadowAtlasSize(1024, 1024));
    CHECK(isSunShadowAtlasSize(2048, 2048));
    CHECK(isSunShadowAtlasSize(3072, 3072));
    CHECK(isSunShadowAtlasSize(4096, 4096));
    CHECK(isSunShadowAtlasSize(3072, 2048));
    CHECK(isSunShadowAtlasSize(6144, 4096));
    CHECK(!isSunShadowAtlasSize(1440, 960));
    CHECK(!isSunShadowAtlasSize(2160, 1440));
    CHECK(!isSunShadowAtlasSize(3000, 2000));
    CHECK(!isSunShadowAtlasSize(1536, 1024));
    CHECK(!isSunShadowAtlasSize(4096, 6144));
    CHECK(!isSunShadowAtlasSize(2560, 1440));
    CHECK(!isSunShadowAtlasSize(3072, 2645));
    CHECK(!isSunShadowAtlasSize(512, 1024));
    CHECK(!isSunShadowAtlasSize(0, 0));

    // isLocalShadowD16Size & ConcoursePrefixCensus
    CHECK(isLocalShadowD16Size(256, 256));
    CHECK(isLocalShadowD16Size(512, 512));
    CHECK(isLocalShadowD16Size(1024, 1024));
    CHECK(!isLocalShadowD16Size(3072, 1024));
    CHECK(!isLocalShadowD16Size(2048, 1024));
    {
        char pref[24]{};
        extractNodePrefix2("PS_Ext_Single_Gen_Box_1_1_1", pref, sizeof(pref));
        CHECK(std::strcmp(pref, "PS_Ext") == 0);
        extractNodePrefix2("Concourse_Bar_Table", pref, sizeof(pref));
        CHECK(std::strcmp(pref, "Concourse_Bar") == 0);
        extractNodePrefix2("SingleToken", pref, sizeof(pref));
        CHECK(std::strcmp(pref, "SingleToken") == 0);

        ConcoursePrefixCensus census{};
        census.record("PS_Ext_A");
        census.record("PS_Ext_B");
        census.record("Concourse_Bar_1");
        CHECK(census.totalRecords.load() == 3u);
        CHECK(census.overflow.load() == 0u);
    }

    // sunShadowClearDecision: fail-closed inversion
    auto d0 = sunShadowClearDecision(true, true, true, true, 0.0f);
    CHECK(d0.shouldSkip && std::fabs(d0.occludedDepth - 1.0f) < 1e-6f);

    auto d1 = sunShadowClearDecision(true, true, true, true, 1.0f);
    CHECK(d1.shouldSkip && std::fabs(d1.occludedDepth - 0.0f) < 1e-6f);

    auto dMid = sunShadowClearDecision(true, true, true, true, 0.5f);
    CHECK(!dMid.shouldSkip);

    auto dNan = sunShadowClearDecision(true, true, true, true, std::numeric_limits<float>::quiet_NaN());
    CHECK(!dNan.shouldSkip);

    auto dNoClear = sunShadowClearDecision(true, true, true, false, 0.0f);
    CHECK(!dNoClear.shouldSkip);

    auto dUnsealed = sunShadowClearDecision(false, true, true, true, 0.0f);
    CHECK(!dUnsealed.shouldSkip);

    auto dSunOn = sunShadowClearDecision(true, false, true, true, 0.0f);
    CHECK(!dSunOn.shouldSkip);

    auto dOptOff = sunShadowClearDecision(true, true, false, true, 0.0f);
    CHECK(!dOptOff.shouldSkip);
}

void testGeometryAndMechanismLatch() {
    // pickOwnPadSticky: tie-break A vs B within 60 m, 29 vs 30 absent frames
    PadCandidate cands[2]{};
    cands[0] = {0x2000, {10.0f, 0.0f, 0.0f}, PadSize::kLarge, 'B', true};
    cands[1] = {0x3000, {11.0f, 0.0f, 0.0f}, PadSize::kLarge, 'A', true};
    // Within 5 m distance, lateral dist diff is 1.0 m -> test exact lateral tie with A vs B
    cands[0].pos = {0.0f, 10.0f, 0.0f};
    cands[1].pos = {0.0f, 12.0f, 0.0f};
    StickyPadState sticky{};
    int idx = pickOwnPadSticky(sticky, cands, 2, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
    CHECK(idx == 1); // 'A' beats 'B' within 60 m on lateral tie
    CHECK(sticky.stickyAddr == 0x3000);

    // Absent for 29 frames -> does not replace
    PadCandidate onlyB[1] = {cands[0]};
    for (int i = 0; i < 29; ++i) {
        idx = pickOwnPadSticky(sticky, onlyB, 1, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
        CHECK(idx == -1);
        CHECK(sticky.stickyAddr == 0x3000);
    }
    // 30th absent frame -> replaces with B
    idx = pickOwnPadSticky(sticky, onlyB, 1, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
    CHECK(idx == 0);
    CHECK(sticky.stickyAddr == 0x2000);

    // pickShell excludes Gate/Ramp/Skirt
    CHECK(isShellName("HangerLarge_01"));
    CHECK(!isShellName("HangerLarge_Gate"));
    CHECK(!isShellName("HangerLarge_Ramp"));
    CHECK(!isShellName("HangerLarge_Skirt"));
    CHECK(!isMechanismName("TurboLift_01"));
    CHECK(isMechanismName("HangarLift_Main"));

    // keepNamedCell: kReach for Fleet Carrier DoorA0..DoorA3 whose center is outside
    // box, even when camera is inside its bounding sphere
    WorldTransform shellXf{};
    shellXf.pos = {0.0f, 0.0f, 0.0f};
    shellXf.basis = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    shellXf.valid = true;
    LocalBox local = localizeCell(shellXf, {0.0f, 0.0f, 0.0f}, {20.0f, 15.0f, 20.0f}, PadSize::kSmall);
    CHECK(local.valid);
    // Small floor is 85 m -> half 42.5 + 10 m margin = 52.5 m
    CHECK(std::fabs(local.halfExtents.x - 52.5f) < 1e-3f);
    WorldBox wbox = worldizeCell(shellXf, local);
    CHECK(wbox.valid);

    WorldSphere doorSphere{{60.0f, 0.0f, 0.0f}, 12.0f}; // center outside 52.5, sphere reaches 48.0
    CHECK(keepNamedCell(wbox, doorSphere, NodeClass::kOther, false) == KeepWhy::kReach);

    WorldSphere farSphere{{200.0f, 0.0f, 0.0f}, 10.0f};
    CHECK(keepNamedCell(wbox, farSphere, NodeClass::kOther, false) == KeepWhy::kCull);
    CHECK(keepNamedCell(wbox, farSphere, NodeClass::kOther, true) == KeepWhy::kOwnShip);
    CHECK(keepNamedCell(wbox, farSphere, NodeClass::kHangarDetail, false) == KeepWhy::kHangarDetail);

    // MechanismLatch: 60-pass arming, 50.85 m commonFrameShift rebase does NOT release,
    // real 3 m Lift move or 89 deg ramp rotation DOES release.
    MechanismLatch latch{};
    MechanismSample mechs[2]{};
    mechs[0] = {0x101, {0.0f, -5.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, true};
    mechs[1] = {0x102, {10.0f, 0.0f, 5.0f}, {0.0f, 0.0f, 1.0f}, true};
    latch.latchAtSeal(shellXf, mechs, 2);

    // During first 59 passes, even a move shouldn't trigger release (unarmed)
    for (int i = 0; i < 59; ++i) {
        auto ev = latch.evaluate(shellXf, mechs, 2);
        CHECK(!ev.moved);
        CHECK(!latch.armed);
    }
    auto armEv = latch.evaluate(shellXf, mechs, 2);
    CHECK(armEv.justArmed);
    CHECK(latch.armed);

    // 50.85 m floating-origin rebase of shell + both mechanisms -> NO release
    WorldTransform rebasedShell = shellXf;
    const Vec3 rebaseDelta{50.85f, 0.0f, 0.0f};
    rebasedShell.pos = shellXf.pos + rebaseDelta;
    MechanismSample rebasedMechs[2] = {mechs[0], mechs[1]};
    rebasedMechs[0].worldPos = mechs[0].worldPos + rebaseDelta;
    rebasedMechs[1].worldPos = mechs[1].worldPos + rebaseDelta;
    auto rebaseEv = latch.evaluate(rebasedShell, rebasedMechs, 2);
    CHECK(rebaseEv.rebaseDetected);
    CHECK(!rebaseEv.moved);

    // Real 3 m Lift movement -> triggers release!
    MechanismSample movedLift[2] = {rebasedMechs[0], rebasedMechs[1]};
    movedLift[0].worldPos.y += 3.0f;
    auto liftEv = latch.evaluate(rebasedShell, movedLift, 2);
    CHECK(liftEv.moved);

    // Real 89 deg ramp rotation -> triggers release!
    MechanismSample rotatedRamp[2] = {rebasedMechs[0], rebasedMechs[1]};
    const float rad89 = 89.0f * 3.14159265f / 180.0f;
    rotatedRamp[1].worldFwd = {std::sin(rad89), 0.0f, std::cos(rad89)};
    auto rotEv = latch.evaluate(rebasedShell, rotatedRamp, 2);
    CHECK(rotEv.moved);
}

void testRigPubTableAndReassociate() {
    RigCoordinatorEntry entry{};
    entry.rigAddr = 0x5000;
    entry.collectionId = 0xAAA;
    entry.verdict = RigVerdict::kOutside;
    entry.hasBounds = true;
    std::strcpy(entry.savedName, "StationExterior_Tower");

    rigReassociate(entry, 0xBBB);
    CHECK(entry.collectionId == 0xBBB);
    CHECK(entry.verdict == RigVerdict::kUnknown);
    CHECK(!entry.hasBounds);
    CHECK(entry.savedName[0] == '\0');

    RigPubTable<256, 32> tbl{};
    const uint32_t ep = tbl.currentEpoch();
    RigPubTable<256, 32>::PubRecord rec{0x7000, RigVerdict::kOutside, ep};
    tbl.publish(&rec, 1);

    // 15 vetoes before republish
    for (int i = 0; i < 15; ++i) {
        CHECK(tbl.queryAndStep(0x7000) == decltype(tbl)::LookupResult::kVeto);
    }
    // Republish with same epoch -> vetoStreak must carry over!
    tbl.publish(&rec, 1);
    for (int i = 15; i < 30; ++i) {
        CHECK(tbl.queryAndStep(0x7000) == decltype(tbl)::LookupResult::kVeto);
    }
    // 31st call -> kRefreshPass!
    CHECK(tbl.queryAndStep(0x7000) == decltype(tbl)::LookupResult::kRefreshPass);
    // Next call resumes veto
    CHECK(tbl.queryAndStep(0x7000) == decltype(tbl)::LookupResult::kVeto);

    // Bump epoch -> stale
    tbl.bumpRigEpoch();
    CHECK(tbl.queryAndStep(0x7000) == decltype(tbl)::LookupResult::kStaleEpoch);
}

void testPadTableAndGameTrack() {
    PadTable<64, 16> pt{};
    PadOwnerFields f{0x11, 0x22, 0x33, 0x44, true};
    CHECK(pt.recordReader(0x9000, 0, 1, 5000, f));
    CHECK(pt.recordReader(0x9000, 1, 1, 5100, f));

    GameTrack gt{};
    auto q = gt.update(pt, true, 5500);
    CHECK(q.hasOwnPad);
    CHECK(q.padObj == 0x9000);
    CHECK(q.r0 == 1 && q.r0Fresh);
    CHECK(q.r1 == 1 && q.r1Fresh && q.padInHangar);

    // Stale after >1000 ms
    auto stale = gt.update(pt, true, 7000);
    CHECK(stale.hasOwnPad);
    CHECK(!stale.r0Fresh);
    CHECK(!stale.r1Fresh);
    CHECK(!stale.padInHangar);
}

void testNodeCacheSeqlockStress() {
    NodeCache<256, 32> cache{};
    const uintptr_t node = 0xDEADBEEF0000ull;
    const uintptr_t tPtr = 0x12345678ull;

    const char* nameA = "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"; // 63 chars
    const char* nameB = "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB"; // 63 chars
    uint64_t headA0 = 0, headA1 = 0, headB0 = 0, headB1 = 0;
    std::memcpy(&headA0, nameA, 8);
    std::memcpy(&headA1, nameA + 8, 8);
    std::memcpy(&headB0, nameB, 8);
    std::memcpy(&headB1, nameB + 8, 8);

    std::atomic<bool> stop{false};
    std::atomic<int> readyReaders{0};
    std::atomic<int> tornReads{0};
    std::atomic<uint64_t> validReads{0};

    std::vector<std::thread> readers;
    for (int r = 0; r < 4; ++r) {
        readers.emplace_back([&]() {
            readyReaders.fetch_add(1, std::memory_order_release);
            NodeCacheEntry out{};
            while (!stop.load(std::memory_order_acquire)) {
                if (cache.lookup(node, tPtr, headA0, headA1, out)) {
                    if (std::strcmp(out.name, nameA) != 0 || out.nodeClass != NodeClass::kPad) {
                        tornReads.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        validReads.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                if (cache.lookup(node, tPtr, headB0, headB1, out)) {
                    if (std::strcmp(out.name, nameB) != 0 || out.nodeClass != NodeClass::kShell) {
                        tornReads.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        validReads.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        });
    }

    while (readyReaders.load(std::memory_order_acquire) < 4) {
        std::this_thread::yield();
    }
    auto writerFn = [&](bool isA) {
        NodeCacheEntry e{};
        std::strcpy(e.name, isA ? nameA : nameB);
        e.nodeClass = isA ? NodeClass::kPad : NodeClass::kShell;
        e.textPtr = tPtr;
        e.textHead0 = isA ? headA0 : headB0;
        e.textHead1 = isA ? headA1 : headB1;
        for (int i = 0; i < 8000; ++i) {
            cache.upsert(node, e);
        }
    };
    std::thread w1(writerFn, true);
    std::thread w2(writerFn, false);

    w1.join();
    w2.join();
    stop.store(true, std::memory_order_release);
    for (auto& t : readers) t.join();

    CHECK(tornReads.load() == 0);
    CHECK(validReads.load() > 0);
}

void testSnapshotRingAndPassGatherStress() {
    struct Snap {
        uint64_t seq = 0;
        uint64_t checksum = 0;
    };
    SnapshotRing<Snap, 40, 32> ring{};
    ring.publish({1, 0x10001});

    std::atomic<bool> stop{false};
    std::atomic<int> badSnaps{0};

    std::vector<std::thread> readers;
    for (int i = 0; i < 6; ++i) {
        readers.emplace_back([&]() {
            while (!stop.load(std::memory_order_acquire)) {
                auto pin = ring.pinThread();
                if (!pin || pin->checksum != (pin->seq ^ 0x10000ull)) {
                    badSnaps.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    for (uint64_t s = 2; s <= 5000; ++s) {
        ring.publish({s, s ^ 0x10000ull});
    }
    stop.store(true, std::memory_order_release);
    for (auto& t : readers) t.join();
    CHECK(badSnaps.load() == 0);

    // PassGather concurrent writers + clean closeAndConsume
    auto gatherOwner = std::make_unique<PassGather<3, 512>>();
    auto& gather = *gatherOwner;
    CHECK(gather.openPass(1));
    std::vector<std::thread> writers;
    for (int t = 0; t < 4; ++t) {
        writers.emplace_back([&, t]() {
            for (int k = 0; k < 50; ++k) {
                auto ws = gather.beginWrite(1);
                if (ws) {
                    ws.noteRecord();
                    GatherEvent ev{};
                    ev.kind = GatherEventKind::kPad;
                    ev.addr = static_cast<uintptr_t>(t * 1000 + k + 1);
                    ws.push(ev);
                }
            }
        });
    }
    for (auto& w : writers) w.join();
    auto consumed = gather.closeAndConsume(1);
    CHECK(consumed.ready);
    CHECK(!consumed.overflowed);
    CHECK(consumed.eventCount == 200);
    CHECK(consumed.totalRecords == 200);
}

void testPassGateSeenWindowCamHold() {
    CHECK(PassGate::shouldRunFullPass(4, true, false));
    CHECK(!PassGate::shouldRunFullPass(5, true, false));
    CHECK(PassGate::shouldRunFullPass(8, false, false));
    CHECK(!PassGate::shouldRunFullPass(4, false, false));
    CHECK(PassGate::shouldRunFullPass(5, false, true));

    SeenWindow<PadCandidate, 8> sw{};
    sw.beginInformativePass();
    sw.record(0x1, {0x1, {1, 2, 3}, PadSize::kLarge, 'A', true});
    sw.expireOld();
    CHECK(sw.size() == 1);
    // Still held on 2nd informative pass without being re-seen
    sw.beginInformativePass();
    sw.expireOld();
    CHECK(sw.size() == 1);
    // Expired on 3rd informative pass
    sw.beginInformativePass();
    sw.expireOld();
    CHECK(sw.size() == 0);

    CamHold ch{};
    ch.update(true, {1.0f, 2.0f, 3.0f});
    CHECK(ch.valid);
    for (uint32_t i = 0; i < CamHold::kMaxHoldPasses; ++i) {
        ch.update(false, {});
        CHECK(ch.valid);
    }
    ch.update(false, {});
    CHECK(!ch.valid);
}


void testStatusJsonParserAndInstallGates() {
    // 1. Docked + InMainShip (Flags = 1 | (1<<24) = 16777217)
    {
        const auto f = edpe::parseEliteStatusJsonFlags(
            R"({"Flags":16777217,"Flags2":0,"GuiFocus":0})");
        CHECK(f.valid);
        CHECK(f.known);
        CHECK(f.docked);
        CHECK(f.aboard);
        CHECK(!f.onFoot);
        CHECK(f.flags == 16777217u);
    }
    // 2. On foot in hangar (Flags = 1, Flags2 = 0x0009)
    {
        const auto f = edpe::parseEliteStatusJsonFlags(
            R"({"Flags":1,"Flags2":9,"GuiFocus":0})");
        CHECK(f.valid);
        CHECK(f.known);
        CHECK(f.docked);
        CHECK(!f.aboard);
        CHECK(f.onFoot);
    }
    // 3. Concourse / Social space (Flags = 1, Flags2 = 0x0011)
    {
        const auto f = edpe::parseEliteStatusJsonFlags(
            R"({"Flags":1,"Flags2":17})");
        CHECK(f.known);
        CHECK(!f.aboard);
        CHECK(f.onFoot);
    }
    // 4. Multicrew (Flags = 1, Flags2 = 4) and Taxi (Flags = 1, Flags2 = 2)
    {
        const auto mc = edpe::parseEliteStatusJsonFlags(R"({"Flags":1,"Flags2":4})");
        CHECK(mc.known && mc.aboard && !mc.onFoot);
        const auto tx = edpe::parseEliteStatusJsonFlags(R"({"Flags":1,"Flags2":2})");
        CHECK(tx.known && tx.aboard && !tx.onFoot);
    }
    // 5. Main menu (Flags = 0) -> valid=true, known=false, aboard=false
    {
        const auto menu = edpe::parseEliteStatusJsonFlags(R"({"Flags":0,"Flags2":0})");
        CHECK(menu.valid);
        CHECK(!menu.known);
        CHECK(!menu.aboard);
    }
    // 6. Malformed / broken JSON
    {
        const auto bad = edpe::parseEliteStatusJsonFlags("{broken_json");
        CHECK(!bad.valid);
        CHECK(!bad.known);
        CHECK(!bad.aboard);
    }

    // 7. StoreInstall verification gate
    std::vector<uint8_t> fnBuf(kStoreMinVerifySpan + 16, 0x90u);
    std::memcpy(fnBuf.data(), kStoreProloguePin.data(), kStoreProloguePin.size());
    // Witness 0 (+0x29): mov r10, [rsp+0x48]
    fnBuf[kStoreWitnessArg5Off + 0] = 0x4Cu;
    fnBuf[kStoreWitnessArg5Off + 1] = 0x8Bu;
    // Witness 1 (+0x5D): mov rax, [rcx+0x18]
    fnBuf[kStoreWitnessNode18Off + 0] = 0x48u;
    fnBuf[kStoreWitnessNode18Off + 1] = 0x8Bu;
    fnBuf[kStoreWitnessNode18Off + 2] = 0x41u;
    fnBuf[kStoreWitnessNode18Off + 3] = 0x18u;
    // Witness 2 (+0x5C7): mov byte ptr [rbx+0x234], 1
    fnBuf[kStoreWitnessAdmitted234Off + 2] = 0x34u;
    fnBuf[kStoreWitnessAdmitted234Off + 3] = 0x02u;
    fnBuf[kStoreWitnessAdmitted234Off + 4] = 0x00u;
    fnBuf[kStoreWitnessAdmitted234Off + 5] = 0x00u;
    // Witness 3 (+0x5DD): mov dword ptr [rbx+0x208], eax
    fnBuf[kStoreWitnessViewMask208Off + 2] = 0x08u;
    fnBuf[kStoreWitnessViewMask208Off + 3] = 0x02u;
    fnBuf[kStoreWitnessViewMask208Off + 4] = 0x00u;
    fnBuf[kStoreWitnessViewMask208Off + 5] = 0x00u;

    auto okRes = verifyStoreInstall(fnBuf.data(), fnBuf.size());
    CHECK(okRes.verdict == HookInstallVerdict::kOk);
    CHECK(okRes.failedWitnessMask == 0u);

    // Unreadable / truncated
    CHECK(verifyStoreInstall(nullptr, 1000).verdict == HookInstallVerdict::kUnreadable);
    CHECK(verifyStoreInstall(fnBuf.data(), 64).verdict == HookInstallVerdict::kUnreadable);

    // Prologue mismatch
    auto badPro = fnBuf;
    badPro[0] = 0xCCu;
    CHECK(verifyStoreInstall(badPro.data(), badPro.size()).verdict == HookInstallVerdict::kPrologueMismatch);

    // Missing witness 2 (admitted +0x234)
    auto badW2 = fnBuf;
    badW2[kStoreWitnessAdmitted234Off + 2] = 0x99u;
    auto w2Res = verifyStoreInstall(badW2.data(), badW2.size());
    CHECK(w2Res.verdict == HookInstallVerdict::kWitnessMismatch);
    CHECK((w2Res.failedWitnessMask & (1u << 2)) != 0u);

    // Missing witness 3 (viewMask +0x208)
    auto badW3 = fnBuf;
    badW3[kStoreWitnessViewMask208Off + 2] = 0x99u;
    auto w3Res = verifyStoreInstall(badW3.data(), badW3.size());
    CHECK(w3Res.verdict == HookInstallVerdict::kWitnessMismatch);
    CHECK((w3Res.failedWitnessMask & (1u << 3)) != 0u);

    // 8. PadInstall verification gate
    CHECK(verifyPadInstall(kPadProloguePin.data(), kPadProloguePin.size()) == HookInstallVerdict::kOk);
    CHECK(verifyPadInstall(nullptr, 6) == HookInstallVerdict::kUnreadable);
    CHECK(verifyPadInstall(kPadProloguePin.data(), 4) == HookInstallVerdict::kUnreadable);
    auto badPad = kPadProloguePin;
    badPad[5] = 0x28u;
    CHECK(verifyPadInstall(badPad.data(), badPad.size()) == HookInstallVerdict::kPrologueMismatch);
}


void testCoordinatorFullLifecycle() {
    auto coordOwner = std::make_unique<Coordinator>();
    Coordinator& coord = *coordOwner;
    coord.setEnabled(true);
    coord.setSunShadowsEnabled(true);

    const uintptr_t kPadObj = 0x10001000ull;
    const uintptr_t kPadNode = 0x20001000ull;
    const uintptr_t kShellNode = 0x20002000ull;
    const uintptr_t kLiftNode = 0x20003000ull;
    const uintptr_t kFarRig = 0x30001000ull;

    PadCandidate pad{kPadNode, {0.0f, 0.0f, 0.0f}, PadSize::kLarge, 'A', true};
    ShellCandidate shell{};
    shell.addr = kShellNode;
    shell.xform = {{0.0f, 0.0f, 0.0f}, {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}, true};
    shell.rawHalfExtents = {40.0f, 25.0f, 60.0f};
    shell.size = PadSize::kLarge;
    shell.valid = true;

    MechanismSample lift{kLiftNode, {0.0f, -2.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, true};

    uint64_t t = 10000;
    auto pushPadReaders = [&](int r0, int r1) {
        PadOwnerFields f{};
        coord.padTable().recordReader(kPadObj, 0, r0, t, f);
        coord.padTable().recordReader(kPadObj, 1, r1, t, f);
    };

    auto makeFrame = [&](bool docked, bool aboard, bool originShift, const MechanismSample& m) {
        SyntheticFrameInput in{};
        in.nowMs = t;
        in.docked = docked;
        in.aboard = aboard;
        in.statusKnown = true;
        in.hasCamera = true;
        in.cameraPos = {0.0f, 2.0f, 0.0f};
        in.originShifted = originShift;
        in.pads = &pad;
        in.padCount = 1;
        in.shells = &shell;
        in.shellCount = 1;
        in.mechanisms = &m;
        in.mechanismCount = 1;
        in.totalRecords = 150;
        return in;
    };

    // 1. Dock on surface (r0=0, r1=0): not sealed, sun stays ON
    for (int i = 0; i < 5; ++i) {
        t += 16;
        pushPadReaders(0, 0);
        coord.stepFrame(makeFrame(true, true, false, lift));
    }
    CHECK(!coord.sealState().sealed);
    CHECK(!coord.shouldSkipSunDraw());
    CHECK(!coord.shouldSkipSunShadowCascade());

    // Register a far exterior rig
    coord.recordRigObservation(kFarRig, 0x999, {{500.0f, 0.0f, 0.0f}, 10.0f}, "ExteriorTower");

    // 2. Descent into hangar (r0=1, r1=1): sun turns OFF, 10 frames engage seal
    const uint32_t epochBeforeSeal = coord.rigTable().currentEpoch();
    for (uint32_t i = 0; i < SealState::kCamEnterFrames; ++i) {
        t += 16;
        pushPadReaders(1, 1);
        coord.stepFrame(makeFrame(true, true, false, lift));
    }
    CHECK(coord.sealState().sealed);
    CHECK(coord.shouldSkipSunDraw());
    CHECK(coord.shouldSkipSunShadowCascade());
    CHECK(coord.rigTable().currentEpoch() > epochBeforeSeal);
    using RigRes = RigPubTable<4096, 32>::LookupResult;
    CHECK(coord.rigTable().queryAndStep(kFarRig) == RigRes::kVeto);

    // 3. 60 stationary passes arm mechanism release
    for (uint32_t i = 0; i < MechanismLatch::kArmAfterStationaryPasses; ++i) {
        t += 16;
        pushPadReaders(1, 1);
        coord.stepFrame(makeFrame(true, true, false, lift));
    }
    CHECK(coord.mechanismLatch().armed);
    CHECK(coord.sealState().sealed);

    // 4. Disembark: origin shift + on-foot -> immediate release + shiftHold + epoch bump
    const uint32_t epochBeforeShift = coord.rigTable().currentEpoch();
    t += 16;
    pushPadReaders(1, 1);
    coord.stepFrame(makeFrame(true, true, true, lift)); // origin shift fires first while aboard
    CHECK(!coord.sealState().sealed);
    CHECK(coord.sealState().lastReleaseReason == ReleaseReason::kOriginShift);
    CHECK(coord.sealState().shiftHold);
    CHECK(coord.rigTable().currentEpoch() > epochBeforeShift);
    CHECK(!coord.shouldSkipSunShadowCascade());

    // On-foot while in concourse/hangar
    for (int i = 0; i < 15; ++i) {
        t += 100;
        pushPadReaders(1, 1);
        coord.stepFrame(makeFrame(true, false, false, lift));
        CHECK(!coord.sealState().sealed);
    }

    // 5. Boarding back into ship: shiftHold still active until 2500 ms elapsed, then re-seals
    t += 2000;
    const uint32_t epochBeforeReseal = coord.rigTable().currentEpoch();
    for (uint32_t i = 0; i < SealState::kCamEnterFrames; ++i) {
        t += 16;
        pushPadReaders(1, 1);
        coord.stepFrame(makeFrame(true, true, false, lift));
    }
    CHECK(coord.sealState().sealed);
    CHECK(coord.rigTable().currentEpoch() > epochBeforeReseal);

    // 6. Arm mechanism release again, then launch (Lift moves +3 m -> kMechanismMoved)
    for (uint32_t i = 0; i < MechanismLatch::kArmAfterStationaryPasses; ++i) {
        t += 16;
        pushPadReaders(1, 1);
        coord.stepFrame(makeFrame(true, true, false, lift));
    }
    CHECK(coord.mechanismLatch().armed);

    MechanismSample movedLift = lift;
    movedLift.worldPos.y += 3.0f;
    t += 16;
    pushPadReaders(1, 1);
    coord.stepFrame(makeFrame(true, true, false, movedLift));
    CHECK(!coord.sealState().sealed);
    CHECK(coord.sealState().lastReleaseReason == ReleaseReason::kMechanismMoved);

    // 7. Undock -> sun returns ON, state resets cleanly
    t += 16;
    coord.stepFrame(makeFrame(false, true, false, movedLift));
    CHECK(!coord.sealState().sealed);
    CHECK(!coord.shouldSkipSunDraw());
    CHECK(!coord.shouldSkipSunShadowCascade());
}


#ifdef _WIN32
void testD3D11WriteMaskAndSunShadowWarp() {
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    const HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
        &fl, 1, D3D11_SDK_VERSION,
        dev.GetAddressOf(), nullptr, ctx.GetAddressOf());
    if (FAILED(hr) || !dev || !ctx) {
        return; // Skip only if WARP is unavailable in environment
    }

    // 1. DrawWriteMaskGuard: zero-write OM state inside scope + exact 1:1 restore on exit
    D3D11_BLEND_DESC customBlendDesc{};
    customBlendDesc.RenderTarget[0].BlendEnable = TRUE;
    customBlendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    customBlendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    customBlendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    customBlendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    customBlendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    customBlendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    customBlendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    Microsoft::WRL::ComPtr<ID3D11BlendState> customBlend;
    CHECK(SUCCEEDED(dev->CreateBlendState(&customBlendDesc, customBlend.GetAddressOf())));

    D3D11_DEPTH_STENCIL_DESC customDsDesc{};
    customDsDesc.DepthEnable = TRUE;
    customDsDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    customDsDesc.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> customDs;
    CHECK(SUCCEEDED(dev->CreateDepthStencilState(&customDsDesc, customDs.GetAddressOf())));

    const FLOAT factor[4]{0.25f, 0.5f, 0.75f, 1.0f};
    const UINT sampleMask = 0x55AA55AAu;
    const UINT stencilRef = 7u;
    ctx->OMSetBlendState(customBlend.Get(), factor, sampleMask);
    ctx->OMSetDepthStencilState(customDs.Get(), stencilRef);

    DrawWriteMaskCache maskCache;
    {
        DrawWriteMaskGuard guard(ctx.Get(), maskCache, true);
        CHECK(guard.isActive());

        Microsoft::WRL::ComPtr<ID3D11BlendState> activeBlend;
        FLOAT activeFactor[4]{};
        UINT activeSampleMask = 0;
        ctx->OMGetBlendState(activeBlend.GetAddressOf(), activeFactor, &activeSampleMask);
        CHECK(activeBlend != nullptr);
        if (activeBlend) {
            D3D11_BLEND_DESC d{};
            activeBlend->GetDesc(&d);
            for (UINT i = 0; i < 8; ++i) {
                CHECK(d.RenderTarget[i].RenderTargetWriteMask == 0);
            }
        }

        Microsoft::WRL::ComPtr<ID3D11DepthStencilState> activeDs;
        UINT activeStencil = 0;
        ctx->OMGetDepthStencilState(activeDs.GetAddressOf(), &activeStencil);
        CHECK(activeDs != nullptr);
        if (activeDs) {
            D3D11_DEPTH_STENCIL_DESC d{};
            activeDs->GetDesc(&d);
            // D3D11 canonicalizes DepthWriteMask/StencilWriteMask to defaults when
            // DepthEnable/StencilEnable are FALSE; both flags FALSE guarantees zero writes.
            CHECK(activeDs.Get() != customDs.Get());
            CHECK(d.DepthEnable == FALSE);
            CHECK(d.StencilEnable == FALSE);
        }
    }

    // Verify exact 1:1 restoration
    Microsoft::WRL::ComPtr<ID3D11BlendState> restoredBlend;
    FLOAT restoredFactor[4]{};
    UINT restoredSampleMask = 0;
    ctx->OMGetBlendState(restoredBlend.GetAddressOf(), restoredFactor, &restoredSampleMask);
    CHECK(restoredBlend.Get() == customBlend.Get());
    CHECK(restoredSampleMask == sampleMask);
    CHECK(std::fabs(restoredFactor[0] - 0.25f) < 1e-5f);
    CHECK(std::fabs(restoredFactor[2] - 0.75f) < 1e-5f);

    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> restoredDs;
    UINT restoredStencil = 0;
    ctx->OMGetDepthStencilState(restoredDs.GetAddressOf(), &restoredStencil);
    CHECK(restoredDs.Get() == customDs.Get());
    CHECK(restoredStencil == stencilRef);
    maskCache.reset();

    // 2. SunShadowCascadeTracker: 2048x1024 R16_TYPELESS / D16_UNORM clear override & readback
    D3D11_TEXTURE2D_DESC texDesc{};
    texDesc.Width = 2048;
    texDesc.Height = 1024;
    texDesc.MipLevels = 1;
    texDesc.ArraySize = 1;
    texDesc.Format = DXGI_FORMAT_R16_TYPELESS;
    texDesc.SampleDesc.Count = 1;
    texDesc.Usage = D3D11_USAGE_DEFAULT;
    texDesc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> shadowTex;
    CHECK(SUCCEEDED(dev->CreateTexture2D(&texDesc, nullptr, shadowTex.GetAddressOf())));

    D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
    dsvDesc.Format = DXGI_FORMAT_D16_UNORM;
    dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> shadowDsv;
    CHECK(SUCCEEDED(dev->CreateDepthStencilView(shadowTex.Get(), &dsvDesc, shadowDsv.GetAddressOf())));

    D3D11_TEXTURE2D_DESC stgDesc = texDesc;
    stgDesc.Usage = D3D11_USAGE_STAGING;
    stgDesc.BindFlags = 0;
    stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    CHECK(SUCCEEDED(dev->CreateTexture2D(&stgDesc, nullptr, staging.GetAddressOf())));

    auto readTexel0 = [&]() -> uint16_t {
        ctx->CopyResource(staging.Get(), shadowTex.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 0xBEEFu;
        const uint16_t v = *reinterpret_cast<const uint16_t*>(mapped.pData);
        ctx->Unmap(staging.Get(), 0);
        return v;
    };

    SunShadowCascadeTracker tracker;
    ctx->OMSetRenderTargets(0, nullptr, shadowDsv.Get());

    // Sealed + sunSkipped: reverse-Z clear 0.0f -> overridden to 1.0f (65535)
    const auto ov1 = tracker.onClearDepthStencilView(shadowDsv.Get(), D3D11_CLEAR_DEPTH, 0.0f, true);
    CHECK(ov1.overrideDepth);
    CHECK(std::fabs(ov1.occludedDepth - 1.0f) < 1e-5f);
    ctx->ClearDepthStencilView(shadowDsv.Get(), D3D11_CLEAR_DEPTH, ov1.occludedDepth, 0);
    CHECK(tracker.shouldSkipShadowDraw(ctx.Get(), true));
    CHECK(readTexel0() == 65535u);

    // Next frame disabled: passthrough 0.0f (0)
    tracker.onPresentBoundary();
    const auto ov2 = tracker.onClearDepthStencilView(shadowDsv.Get(), D3D11_CLEAR_DEPTH, 0.0f, false);
    CHECK(!ov2.overrideDepth);
    ctx->ClearDepthStencilView(shadowDsv.Get(), D3D11_CLEAR_DEPTH, 0.0f, 0);
    CHECK(!tracker.shouldSkipShadowDraw(ctx.Get(), false));
    CHECK(readTexel0() == 0u);

    // 3. Config serialization / deserialization round-trip for [Optimizations]
    {
        namespace fs = std::filesystem;
        const fs::path tmpIni = fs::temp_directory_path() / L"edpe_station_opt_cfg_test.ini";
        std::error_code ec;
        fs::remove(tmpIni, ec);

        // Defaults on missing file
        edpe::Config cfgDef{};
        cfgDef.loadFrom(tmpIni.wstring());
        CHECK(cfgDef.optimizedStationsEnabled == true);
        CHECK(cfgDef.optimizedStationSunShadowsEnabled == true);

        // Save explicit 0 / 0 and reload
        cfgDef.optimizedStationsEnabled = false;
        cfgDef.optimizedStationSunShadowsEnabled = false;
        CHECK(cfgDef.saveTo(tmpIni.wstring()));

        edpe::Config cfgReload{};
        cfgReload.loadFrom(tmpIni.wstring());
        CHECK(cfgReload.optimizedStationsEnabled == false);
        CHECK(cfgReload.optimizedStationSunShadowsEnabled == false);

        // Save 1 / 0 and reload
        cfgReload.optimizedStationsEnabled = true;
        cfgReload.optimizedStationSunShadowsEnabled = false;
        CHECK(cfgReload.saveTo(tmpIni.wstring()));

        edpe::Config cfgReload2{};
        cfgReload2.loadFrom(tmpIni.wstring());
        CHECK(cfgReload2.optimizedStationsEnabled == true);
        CHECK(cfgReload2.optimizedStationSunShadowsEnabled == false);

        fs::remove(tmpIni, ec);
    }
}
#endif


void testHookGatePolicyAndSehFaultGuard() {
    // 1. Canonical user-mode address guard
    CHECK(!isValidUserPtr(0u));
    CHECK(!isValidUserPtr(0xFFFFu));
    CHECK(isValidUserPtr(0x10000u));
    CHECK(isValidUserPtr(0x0000000140000000ull));
    CHECK(isValidUserPtr(0x00007FFFFFFFFFFFull));
    CHECK(!isValidUserPtr(0x0000800000000000ull));
    CHECK(!isValidUserPtr(0x3F8000003F800000ull)); // packed floats must be rejected before SEH
    CHECK(!isValidUserPtr(0xFFFFFFFFFFFFFFFFull));

    // 2. Hook gate policy: zero per-record overhead in space, on planets, menus, or on foot
    {
        const auto off = computeHookGatePlan(false, true, true, true, true, false);
        CHECK(!off.storeGate && !off.rigVetoGate && !off.producerBGate && !off.padGate);

        const auto spaceOrPlanet = computeHookGatePlan(true, true, false, true, false, false);
        CHECK(!spaceOrPlanet.storeGate && !spaceOrPlanet.rigVetoGate &&
              !spaceOrPlanet.producerBGate && !spaceOrPlanet.padGate);

        const auto onFoot = computeHookGatePlan(true, true, true, false, false, false);
        CHECK(!onFoot.storeGate && !onFoot.rigVetoGate && !onFoot.producerBGate && onFoot.padGate);

        const auto dockedUnsealed = computeHookGatePlan(true, true, true, true, false, false);
        CHECK(dockedUnsealed.storeGate && !dockedUnsealed.rigVetoGate &&
              !dockedUnsealed.producerBGate && dockedUnsealed.padGate);

        const auto dockedSealed = computeHookGatePlan(true, true, true, true, true, false);
        CHECK(dockedSealed.storeGate && dockedSealed.rigVetoGate &&
              dockedSealed.producerBGate && dockedSealed.padGate);

        const auto faultStandDown = computeHookGatePlan(true, true, true, true, true, true);
        CHECK(!faultStandDown.storeGate && !faultStandDown.rigVetoGate &&
              !faultStandDown.producerBGate && faultStandDown.padGate);
    }

    // 3. SehFaultGuard unit & Coordinator stand-down integration
    {
        SehFaultGuard g{};
        CHECK(!g.update(0u, 1000u));
        CHECK(!g.update(10u, 1100u));
        CHECK(!g.tripped);
        // Single-step spike >= 128 trips immediately
        CHECK(g.update(150u, 1116u));
        CHECK(g.tripped);
        CHECK(g.trippedThisStep);
        CHECK(g.update(150u, 1132u));
        CHECK(!g.trippedThisStep);

        // Windowed accumulation >= 256 within 1000ms trips
        g.reset();
        CHECK(!g.update(0u, 2000u));
        CHECK(!g.update(100u, 2200u));
        CHECK(!g.update(200u, 2400u));
        CHECK(g.update(260u, 2600u));
        CHECK(g.tripped && g.trippedThisStep);
    }

    {
        auto coord = std::make_unique<Coordinator>();
        static std::vector<std::string> logs;
        logs.clear();
        coord->setLogSink([](const char* line) {
            if (line) logs.emplace_back(line);
        });
        coord->setEnabled(true);

        SyntheticFrameInput in{};
        in.statusKnown = true;
        in.docked = true;
        in.aboard = true;
        in.nowMs = 1000u;
        in.sehFaultsTotal = 0u;
        coord->stepFrame(in);
        CHECK(!coord->isFaultTripped());

        in.nowMs = 1016u;
        in.sehFaultsTotal = 500u; // fault storm
        coord->stepFrame(in);
        CHECK(coord->isFaultTripped());
        bool sawStandDown = false;
        for (const auto& l : logs) {
            if (l.find("stand-down (SEH fault storm") != std::string::npos) {
                sawStandDown = true;
            }
        }
        CHECK(sawStandDown);

        // Re-enabling after toggle off resets fault guard
        coord->setEnabled(false);
        in.nowMs = 1032u;
        coord->stepFrame(in);
        coord->setEnabled(true);
        in.nowMs = 1048u;
        coord->stepFrame(in);
        CHECK(!coord->isFaultTripped());
    }
}

void testPadReaderRetNormalization() {
    // Live Elite build 337337 returned 953266433 (0x38D1B501) in EAX for bool AL=1.
    CHECK(normalizePadReaderRet(953266433) == 1);
    CHECK(normalizePadReaderRet(0x38D1B500) == 0);
    CHECK(normalizePadReaderRet(0x00000001) == 1);
    CHECK(normalizePadReaderRet(0x00000000) == 0);
    CHECK(normalizePadReaderRet(0x12345602) == 2);

    PadTable<> table{};
    PadOwnerFields fields{};
    table.recordReader(0xABCD0000u, 0, normalizePadReaderRet(0x7F000001), 1000u, fields);
    table.recordReader(0xABCD0000u, 1, normalizePadReaderRet(953266433), 1010u, fields);

    GameTrack gt{};
    const auto q = gt.update(table, true, 1020u);
    CHECK(q.hasOwnPad);
    CHECK(q.r0 == 1);
    CHECK(q.r1 == 1);
    CHECK(q.r1Fresh);
    CHECK(q.padInHangar);

    // Coordinate & sphere plausibility bounds (reject bit-pattern garbage like 3.63e35)
    CHECK(isPlausibleWorldCoord({12.5f, -4.0f, 180.0f}));
    CHECK(!isPlausibleWorldCoord({3.638e35f, 0.0f, 0.0f}));
    CHECK(!isPlausibleWorldCoord({-2.498e15f, 0.0f, 0.0f}));
    CHECK(isPlausibleSphere({{10.0f, 20.0f, 30.0f}, 45.0f}));
    CHECK(!isPlausibleSphere({{3.638e35f, 0.0f, 0.0f}, 0.0f}));
    CHECK(!isPlausibleSphere({{0.0f, 0.0f, 0.0f}, -1.0f}));
}


void testCobraWorldSphereAndWaitingAboardGuard() {
    // 1. Identity local & parent matrices + local sphere offset
    const float ident[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
    };
    const float localSp1[4] = {1.0f, 2.0f, 3.0f, 15.0f};
    WorldSphere sp1{};
    Basis3 b1{};
    CHECK(composeCobraWorldSphere(ident, ident, localSp1, sp1, &b1));
    CHECK(std::fabs(sp1.center.x - 1.0f) < 1e-4f);
    CHECK(std::fabs(sp1.center.y - 2.0f) < 1e-4f);
    CHECK(std::fabs(sp1.center.z - 3.0f) < 1e-4f);
    CHECK(std::fabs(sp1.radius - 15.0f) < 1e-4f);
    CHECK(isValidBasis(b1));

    // 2. Rotated parent (90 deg around Y: row0=(0,0,-1), row1=(0,1,0), row2=(1,0,0), t=(100,20,30))
    //    and translated local (t=(10,0,0)), local sphere at (0,5,2,r=4).
    //    World point = (10,5,2) * R_parent + (100,20,30) = (2 + 100, 5 + 20, -10 + 30) = (102, 25, 20)
    const float localMat[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        10.0f, 0.0f, 0.0f, 1.0f,
    };
    const float parentMat[16] = {
        0.0f, 0.0f, -1.0f, 0.0f,
        0.0f, 1.0f,  0.0f, 0.0f,
        1.0f, 0.0f,  0.0f, 0.0f,
        100.0f, 20.0f, 30.0f, 1.0f,
    };
    const float localSp2[4] = {0.0f, 5.0f, 2.0f, 4.0f};
    WorldSphere sp2{};
    Basis3 b2{};
    CHECK(composeCobraWorldSphere(localMat, parentMat, localSp2, sp2, &b2));
    CHECK(std::fabs(sp2.center.x - 102.0f) < 1e-4f);
    CHECK(std::fabs(sp2.center.y - 25.0f) < 1e-4f);
    CHECK(std::fabs(sp2.center.z - 20.0f) < 1e-4f);
    CHECK(std::fabs(sp2.radius - 4.0f) < 1e-4f);
    CHECK(isValidBasis(b2));
    CHECK(std::fabs(b2.right.z - (-1.0f)) < 1e-4f);
    CHECK(std::fabs(b2.fwd.x - 1.0f) < 1e-4f);

    // 3. Uniform 2x scale scales radius and normalizes basis
    const float scaledMat[16] = {
        2.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 2.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 2.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
    };
    WorldSphere sp3{};
    Basis3 b3{};
    CHECK(composeCobraWorldSphere(scaledMat, ident, localSp1, sp3, &b3));
    CHECK(std::fabs(sp3.center.x - 2.0f) < 1e-4f);
    CHECK(std::fabs(sp3.radius - 30.0f) < 1e-4f);
    CHECK(isValidBasis(b3));

    // 4. Degenerate zero matrix or implausible coordinates rejected
    const float zeroMat[16]{};
    WorldSphere spBad{};
    CHECK(!composeCobraWorldSphere(zeroMat, ident, localSp1, spBad));
    const float hugeSp[4] = {1.0e9f, 0.0f, 0.0f, 5.0f};
    CHECK(!composeCobraWorldSphere(ident, ident, hugeSp, spBad));

    // 5. Waiting diagnostic must NOT fire while docked on foot (aboard == false),
    //    and MUST fire once docked aboard ship if still unsealed.
    static std::vector<std::string> s_waitLogs;
    s_waitLogs.clear();
    auto coord = std::make_unique<Coordinator>();
    coord->setEnabled(true);
    coord->setLogSink([](const char* s) { s_waitLogs.emplace_back(s); });
    for (int i = 0; i < 12; ++i) {
        SyntheticFrameInput in{};
        in.nowMs = 1000u + static_cast<uint64_t>(i) * 16u;
        in.statusKnown = true;
        in.docked = true;
        in.aboard = false; // on foot in concourse
        coord->stepFrame(in);
    }
    bool sawWaitingOnFoot = false;
    for (const auto& l : s_waitLogs) {
        if (l.find("waiting") != std::string::npos) sawWaitingOnFoot = true;
    }
    CHECK(!sawWaitingOnFoot);

    for (int i = 0; i < 10; ++i) {
        SyntheticFrameInput in{};
        in.nowMs = 2000u + static_cast<uint64_t>(i) * 16u;
        in.statusKnown = true;
        in.docked = true;
        in.aboard = true; // boarded ship
        coord->stepFrame(in);
    }
    bool sawWaitingAboard = false;
    for (const auto& l : s_waitLogs) {
        if (l.find("waiting") != std::string::npos) sawWaitingAboard = true;
    }
    CHECK(sawWaitingAboard);
}

void testRigVetoProtectionAndRedockReset() {
    auto coord = std::make_unique<Coordinator>();
    coord->setEnabled(true);
    coord->setSunShadowsEnabled(true);

    constexpr uintptr_t kPadObj = 0x910000;
    constexpr uintptr_t kSharedRig = 0x920001;
    constexpr uintptr_t kProtectedRig = 0x920002;
    constexpr uintptr_t kFarRig = 0x920003;

    PadCandidate pad{0xA100, {0.0f, 0.0f, 0.0f}, PadSize::kMedium, 'A', true};
    ShellCandidate shell{0xB100, {{0.0f, 0.0f, 0.0f}, {}, true}, {40.0f, 20.0f, 40.0f}, PadSize::kMedium, false, true};

    uint64_t t = 50000;
    auto pushR = [&](int r0, int r1) {
        PadOwnerFields f{};
        coord->padTable().recordReader(kPadObj, 0, r0, t, f);
        coord->padTable().recordReader(kPadObj, 1, r1, t, f);
    };
    auto makeIn = [&](bool docked, bool aboard, bool originShifted) {
        SyntheticFrameInput in{};
        in.nowMs = t;
        in.statusKnown = true;
        in.docked = docked;
        in.aboard = aboard;
        in.hasCamera = true;
        in.cameraPos = {0.0f, 3.0f, 0.0f};
        in.originShifted = originShifted;
        in.pads = &pad;
        in.padCount = 1;
        in.shells = &shell;
        in.shellCount = 1;
        in.totalRecords = 150;
        return in;
    };

    // 1. Shared rig receives an interior node then an exterior node with collectionId=0:
    //    union bounds must span both -> kMixed (never kOutside).
    coord->recordRigObservation(kSharedRig, 0, {{0.0f, 2.0f, 0.0f}, 5.0f}, "BayWall", false);
    coord->recordRigObservation(kSharedRig, 0, {{500.0f, 0.0f, 0.0f}, 5.0f}, "ExtTurret", false);
    // 2. Protected rig (pad/shell/mechanism/ownShip) must NEVER be vetoed even if far.
    coord->recordRigObservation(kProtectedRig, 0, {{500.0f, 0.0f, 0.0f}, 5.0f}, "LandingPad_M", true);
    // 3. Truly exterior rig with no protected nodes IS vetoed when sealed.
    coord->recordRigObservation(kFarRig, 0, {{500.0f, 0.0f, 0.0f}, 5.0f}, "ExtTower", false);

    for (uint32_t i = 0; i < SealState::kCamEnterFrames; ++i) {
        t += 16;
        pushR(1, 1);
        coord->stepFrame(makeIn(true, true, false));
    }
    CHECK(coord->sealState().sealed);

    using RigRes = RigPubTable<4096, 32>::LookupResult;
    CHECK(coord->rigTable().queryAndStep(kSharedRig) == RigRes::kAllow);
    CHECK(coord->rigTable().queryAndStep(kProtectedRig) == RigRes::kAllow);
    CHECK(coord->rigTable().queryAndStep(kFarRig) == RigRes::kVeto);

    // 4. Undock -> clears stale m_rigs so kFarRig from 1st hangar is NOT vetoed on 2nd docking.
    t += 16;
    coord->stepFrame(makeIn(false, true, false));
    CHECK(!coord->sealState().sealed);

    // 5. Redock into a new hangar and re-seal without re-observing kFarRig:
    for (uint32_t i = 0; i < SealState::kCamEnterFrames; ++i) {
        t += 16;
        pushR(1, 1);
        coord->stepFrame(makeIn(true, true, false));
    }
    CHECK(coord->sealState().sealed);
    CHECK(coord->rigTable().queryAndStep(kFarRig) == RigRes::kMiss);
}

void testConcourseSunShadowCascadeSkip() {
    auto coord = std::make_unique<Coordinator>();
    coord->setEnabled(true);
    coord->setSunShadowsEnabled(true);

    constexpr uintptr_t kPadObj = 0x930000;
    uint64_t t = 10000;
    auto pushR = [&](int r0, int r1) {
        PadOwnerFields f{};
        coord->padTable().recordReader(kPadObj, 0, r0, t, f);
        coord->padTable().recordReader(kPadObj, 1, r1, t, f);
    };
    auto step = [&](bool docked, bool aboard, bool originShifted) {
        SyntheticFrameInput in{};
        in.nowMs = t;
        in.statusKnown = true;
        in.docked = docked;
        in.aboard = aboard;
        in.originShifted = originShifted;
        in.totalRecords = 100;
        coord->stepFrame(in);
    };

    // 1. On foot in station concourse with sun off (r0=1) and no shiftHold -> skip shadow cascade
    t += 16;
    pushR(1, 1);
    step(true, false, false);
    CHECK(!coord->sealState().sealed);
    CHECK(coord->shouldSkipSunDraw());
    CHECK(coord->shouldSkipSunShadowCascade());

    // 2. Origin shift on foot -> shiftHold pauses shadow cascade skip until 2500 ms elapse
    t += 16;
    pushR(1, 1);
    step(true, false, true);
    CHECK(coord->sealState().shiftHold);
    CHECK(!coord->shouldSkipSunShadowCascade());

    t += 2600;
    pushR(1, 1);
    step(true, false, false);
    CHECK(!coord->sealState().shiftHold);
    CHECK(coord->shouldSkipSunShadowCascade());

    // 3. On foot on outpost surface (r0=0, sun ON) -> must NOT skip shadow cascade
    t += 16;
    pushR(0, 0);
    step(true, false, false);
    CHECK(!coord->shouldSkipSunDraw());
    CHECK(!coord->shouldSkipSunShadowCascade());

    // 4. Seated in ship, unsealed, even with r0=1 -> must NOT skip shadow cascade until sealed
    t += 16;
    pushR(1, 1);
    step(true, true, false);
    CHECK(!coord->sealState().sealed);
    CHECK(coord->shouldSkipSunDraw());
    CHECK(!coord->shouldSkipSunShadowCascade());

    // 5. Shadow optimization setting OFF -> must NOT skip in concourse
    coord->setSunShadowsEnabled(false);
    t += 16;
    pushR(1, 1);
    step(true, false, false);
    CHECK(!coord->shouldSkipSunShadowCascade());

    // 6. PassGather flood resilience: best-effort ship/rig events must never overflow
    //    or drop priority pad/shell events on busy stations (>2048 recs/frame).
    auto pg = std::make_unique<PassGather<3, 1024>>();
    CHECK(pg->openPass(7u));
    {
        auto ws = pg->beginWrite(7u);
        CHECK(static_cast<bool>(ws));
        for (int i = 0; i < 3000; ++i) {
            ws.noteRecord();
            GatherEvent ev{};
            ev.kind = GatherEventKind::kShipSample;
            ws.pushBestEffort(ev);
        }
        GatherEvent padEv{};
        padEv.kind = GatherEventKind::kPad;
        padEv.addr = 0xDEAD01;
        CHECK(ws.push(padEv));
    }
    const auto consumed = pg->closeAndConsume(7u);
    CHECK(consumed.ready);
    CHECK(!consumed.overflowed);
    CHECK(consumed.totalRecords == 3000u);
    bool foundPad = false;
    for (size_t i = 0; i < consumed.eventCount; ++i) {
        if (consumed.events[i].kind == GatherEventKind::kPad && consumed.events[i].addr == 0xDEAD01) {
            foundPad = true;
            break;
        }
    }
    CHECK(foundPad);
}


std::vector<std::string> g_stage2CapturedLogs;
void stage2LogSink(const char* line) {
    if (line) g_stage2CapturedLogs.emplace_back(line);
}

void testStage2OwnPadGateCooldownRateRecoveryAndDedup() {
    // 1. canEngage MUST be false when hasOwnPad == false even if validCell && cameraInBay
    {
        SealState st{};
        uint64_t t = 1000;
        for (int i = 0; i < 20; ++i) {
            t += 16;
            SealInput in = makeReadyInput(t);
            in.hasOwnPad = false;
            sealStep(st, in);
            CHECK(!st.sealed);
        }
        CHECK(st.camInStreak == 0);
    }

    // 2. kPadMissing sets kPadMissingHoldMs cooldown (shiftHold)
    {
        SealState st{};
        uint64_t t = 1000;
        engageSeal(st, t);
        CHECK(st.sealed);

        t += 16;
        SealInput in = makeReadyInput(t);
        in.hasOwnPad = false;
        in.padMissingStreak = SealState::kPadMissingLimit;
        sealStep(st, in);
        CHECK(!st.sealed);
        CHECK(st.lastReleaseReason == ReleaseReason::kPadMissing);
        CHECK(st.shiftHold);

        // Cannot re-seal during kPadMissingHoldMs even if ownPad returns
        const uint64_t releaseT = t;
        for (int i = 0; i < 20; ++i) {
            t += 50; // total 1000 ms < 1500 ms
            sealStep(st, makeReadyInput(t));
            CHECK(!st.sealed);
        }
        // After kPadMissingHoldMs elapses, seals cleanly
        t = releaseT + SealState::kPadMissingHoldMs + 16;
        engageSeal(st, t);
        CHECK(st.sealed);
    }

    // 3. Descent pads=9 -> pads=3 where old surface stickyAddr vanishes:
    //    kPadMissing resets stickyPad, re-picks hangar pad, honors cooldown, seals stably.
    {
        auto coord = std::make_unique<Coordinator>();
        coord->setEnabled(true);
        constexpr uintptr_t kPadObj = 0x710000;
        uint64_t t = 50000;

        auto pushR = [&](int r0, int r1) {
            PadOwnerFields f{};
            coord->padTable().recordReader(kPadObj, 0, r0, t, f);
            coord->padTable().recordReader(kPadObj, 1, r1, t, f);
        };

        PadCandidate surfacePads[9]{};
        for (size_t i = 0; i < 9; ++i) {
            surfacePads[i] = {0x10000u + i * 0x100u, {static_cast<float>(i) * 40.0f, 0.0f, 0.0f},
                              PadSize::kLarge, 'A', true};
        }
        ShellCandidate shells[3]{};
        for (size_t i = 0; i < 3; ++i) {
            shells[i] = {0x20000u + i * 0x100u, {{static_cast<float>(i) * 120.0f, 0.0f, 0.0f}, {}, true},
                         {75.0f, 35.0f, 75.0f}, PadSize::kLarge, false, true};
        }

        // Engage while surface pad 0x10000 is visible
        for (uint32_t i = 0; i < SealState::kCamEnterFrames; ++i) {
            t += 16;
            pushR(1, 1);
            SyntheticFrameInput in{};
            in.nowMs = t;
            in.docked = true;
            in.aboard = true;
            in.hasCamera = true;
            in.cameraPos = {0.0f, 2.0f, 0.0f};
            in.pads = surfacePads;
            in.padCount = 9;
            in.shells = shells;
            in.shellCount = 3;
            in.totalRecords = 1500;
            coord->stepFrame(in);
        }
        CHECK(coord->sealState().sealed);
        CHECK(coord->debugStatus(true).ownPadAddr == 0x10000u);

        // Surface pad 0x10000 disappears, only 3 hangar pads remain (closest is 0x30000)
        PadCandidate hangarPads[3]{
            {0x30000u, {0.0f, 0.0f, 0.0f}, PadSize::kLarge, 'A', true},
            {0x30100u, {80.0f, 0.0f, 0.0f}, PadSize::kLarge, 'A', true},
            {0x30200u, {160.0f, 0.0f, 0.0f}, PadSize::kLarge, 'A', true},
        };
        ShellCandidate hangarShell[1]{shells[0]};

        // SeenWindow holds old pad for 1 pass, then 3 informative passes trigger kPadMissing
        bool releasedPadMissing = false;
        for (int i = 0; i < 6; ++i) {
            t += 16;
            pushR(1, 1);
            SyntheticFrameInput in{};
            in.nowMs = t;
            in.docked = true;
            in.aboard = true;
            in.hasCamera = true;
            in.cameraPos = {0.0f, 2.0f, 0.0f};
            in.pads = hangarPads;
            in.padCount = 3;
            in.shells = hangarShell;
            in.shellCount = 1;
            in.totalRecords = 1500;
            coord->stepFrame(in);
            if (coord->sealState().releasedThisStep &&
                coord->sealState().lastReleaseReason == ReleaseReason::kPadMissing) {
                releasedPadMissing = true;
                break;
            }
        }
        CHECK(releasedPadMissing);
        CHECK(!coord->sealState().sealed);
        CHECK(coord->sealState().shiftHold);
        // Sticky pad was cleared so next step immediately re-locks onto hangar pad 0x30000
        CHECK(coord->debugStatus(true).ownPadAddr == 0u);

        t += 16;
        pushR(1, 1);
        {
            SyntheticFrameInput in{};
            in.nowMs = t;
            in.docked = true;
            in.aboard = true;
            in.hasCamera = true;
            in.cameraPos = {0.0f, 2.0f, 0.0f};
            in.pads = hangarPads;
            in.padCount = 3;
            in.shells = hangarShell;
            in.shellCount = 1;
            in.totalRecords = 1500;
            coord->stepFrame(in);
        }
        CHECK(coord->debugStatus(true).ownPadAddr == 0x30000u);
        CHECK(!coord->sealState().sealed); // Still in cooldown

        // Advance past kPadMissingHoldMs and re-seal stably
        t += SealState::kPadMissingHoldMs + 32;
        for (uint32_t i = 0; i < SealState::kCamEnterFrames + 15; ++i) {
            t += 16;
            pushR(1, 1);
            SyntheticFrameInput in{};
            in.nowMs = t;
            in.docked = true;
            in.aboard = true;
            in.hasCamera = true;
            in.cameraPos = {0.0f, 2.0f, 0.0f};
            in.pads = hangarPads;
            in.padCount = 3;
            in.shells = hangarShell;
            in.shellCount = 1;
            in.totalRecords = 1500;
            coord->stepFrame(in);
        }
        CHECK(coord->sealState().sealed);
        CHECK(coord->debugStatus(true).ownPadAddr == 0x30000u);
    }

    // 4. Coordinator 6 releases in 60 s -> 7th blocked & logged once -> recovers after kWindowMs
    {
        g_stage2CapturedLogs.clear();
        auto coord = std::make_unique<Coordinator>();
        coord->setEnabled(true);
        coord->setLogSink(&stage2LogSink);

        constexpr uintptr_t kPadObj = 0x720000;
        uint64_t t = 100000;
        PadCandidate pad{0x40000u, {0.0f, 0.0f, 0.0f}, PadSize::kLarge, 'A', true};
        ShellCandidate shell{0x50000u, {{0.0f, 0.0f, 0.0f}, {}, true}, {75.0f, 35.0f, 75.0f},
                             PadSize::kLarge, false, true};

        auto stepWith = [&](int r1, bool padPresent) {
            PadOwnerFields f{};
            coord->padTable().recordReader(kPadObj, 0, 1, t, f);
            coord->padTable().recordReader(kPadObj, 1, r1, t, f);
            SyntheticFrameInput in{};
            in.nowMs = t;
            in.docked = true;
            in.aboard = true;
            in.hasCamera = true;
            in.cameraPos = {0.0f, 2.0f, 0.0f};
            in.pads = padPresent ? &pad : nullptr;
            in.padCount = padPresent ? 1u : 0u;
            in.shells = &shell;
            in.shellCount = 1u;
            in.totalRecords = 200;
            coord->stepFrame(in);
        };

        // 6 full seal + release (r1=0) cycles within ~2 s
        for (int cycle = 0; cycle < 6; ++cycle) {
            for (uint32_t i = 0; i < SealState::kCamEnterFrames; ++i) {
                t += 16;
                stepWith(1, true);
            }
            CHECK(coord->sealState().sealed);
            t += 16;
            stepWith(0, true);
            CHECK(!coord->sealState().sealed);
        }

        // 7th seal attempt within 60 s MUST be blocked and log once
        for (uint32_t i = 0; i < SealState::kCamEnterFrames + 10; ++i) {
            t += 16;
            stepWith(1, true);
            CHECK(!coord->sealState().sealed);
        }
        CHECK(coord->rateGuard().blocked);
        int rlLogs = 0;
        for (const auto& line : g_stage2CapturedLogs) {
            if (line == "EDPE [StationOpt]: guard: seal rate-limited") ++rlLogs;
        }
        CHECK(rlLogs == 1);

        // Advance past kWindowMs -> recovers and seals cleanly
        t += SealRateGuard::kWindowMs + 1000;
        for (uint32_t i = 0; i < SealState::kCamEnterFrames; ++i) {
            t += 16;
            stepWith(1, true);
        }
        CHECK(!coord->rateGuard().blocked);
        CHECK(coord->sealState().sealed);
    }

    // 5. Deduplication: >32 repeated kPad / kShell events for one addr do not evict a 2nd unique addr
    {
        PadCandidate pads[32]{};
        size_t padCount = 0;
        for (int i = 0; i < 64; ++i) {
            upsertPadCandidate(
                pads, padCount, 32u,
                {0xAA01u, {static_cast<float>(i), 0.0f, 0.0f}, PadSize::kLarge, 'A', true});
        }
        upsertPadCandidate(pads, padCount, 32u, {0xAA02u, {5.0f, 6.0f, 7.0f}, PadSize::kLarge, 'B', true});
        CHECK(padCount == 2u);
        CHECK(pads[0].addr == 0xAA01u);
        CHECK(std::fabs(pads[0].pos.x - 63.0f) < 1e-3f);
        CHECK(pads[1].addr == 0xAA02u);

        ShellCandidate shells[32]{};
        size_t shellCount = 0;
        for (int i = 0; i < 40; ++i) {
            upsertShellCandidate(
                shells, shellCount, 32u,
                {0xBB01u, {{static_cast<float>(i), 0.0f, 0.0f}, {}, true}, {75.0f, 35.0f, 75.0f},
                 PadSize::kLarge, false, true});
        }
        upsertShellCandidate(
            shells, shellCount, 32u,
            {0xBB02u, {{10.0f, 0.0f, 0.0f}, {}, true}, {75.0f, 35.0f, 75.0f},
             PadSize::kLarge, false, true});
        CHECK(shellCount == 2u);
        CHECK(shells[0].addr == 0xBB01u);
        CHECK(shells[1].addr == 0xBB02u);

        MechanismSample mechs[MechanismLatch::kMaxSlots]{};
        size_t mechCount = 0;
        for (int i = 0; i < 32; ++i) {
            upsertMechanismSample(
                mechs, mechCount, MechanismLatch::kMaxSlots,
                {0xCC01u, {static_cast<float>(i), 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, true});
        }
        upsertMechanismSample(
            mechs, mechCount, MechanismLatch::kMaxSlots,
            {0xCC02u, {1.0f, 2.0f, 3.0f}, {0.0f, 0.0f, 1.0f}, true});
        CHECK(mechCount == 2u);
        CHECK(mechs[0].addr == 0xCC01u);
        CHECK(mechs[1].addr == 0xCC02u);
    }
}


std::vector<std::string> g_stage3CapturedLogs;
void stage3LogSink(const char* line) {
    if (line) g_stage3CapturedLogs.emplace_back(line);
}

void testStage3WorldCellRefreshCockpitProtectionAndIssue60Timeline() {
    // 1. m_localCell / m_worldCell refreshes on r1: 0 -> 1 elevator descent
    {
        auto coord = std::make_unique<Coordinator>();
        coord->setEnabled(true);
        constexpr uintptr_t kPadObj = 0x810000;
        uint64_t t = 10000;

        auto pushR = [&](int r0, int r1) {
            PadOwnerFields f{};
            coord->padTable().recordReader(kPadObj, 0, r0, t, f);
            coord->padTable().recordReader(kPadObj, 1, r1, t, f);
        };

        ShellCandidate shell{0x820000u, {{0.0f, 0.0f, 0.0f}, {}, true}, {75.0f, 15.0f, 75.0f},
                             PadSize::kLarge, false, true};
        PadCandidate padSurface{0x830000u, {0.0f, 20.0f, 0.0f}, PadSize::kLarge, 'A', true};

        // Surface (r1 = 0): cell anchored around surface y = 20
        for (int i = 0; i < 5; ++i) {
            t += 16;
            pushR(1, 0);
            SyntheticFrameInput in{};
            in.nowMs = t;
            in.docked = true;
            in.aboard = true;
            in.hasCamera = true;
            in.cameraPos = {0.0f, 23.0f, 0.0f};
            in.pads = &padSurface;
            in.padCount = 1;
            in.shells = &shell;
            in.shellCount = 1;
            in.totalRecords = 400;
            coord->stepFrame(in);
        }
        CHECK(!coord->sealState().sealed);
        CHECK(coord->worldCell().valid);
        CHECK(std::fabs(coord->worldCell().center.y - 20.0f) < 0.5f);

        // Descend into hangar (r1: 0 -> 1, pad descends to y = -25 in same shell)
        PadCandidate padHangar{0x830000u, {0.0f, -25.0f, 0.0f}, PadSize::kLarge, 'A', true};
        for (uint32_t i = 0; i < SealState::kCamEnterFrames; ++i) {
            t += 16;
            pushR(1, 1);
            SyntheticFrameInput in{};
            in.nowMs = t;
            in.docked = true;
            in.aboard = true;
            in.hasCamera = true;
            in.cameraPos = {0.0f, -22.0f, 0.0f};
            in.pads = &padHangar;
            in.padCount = 1;
            in.shells = &shell;
            in.shellCount = 1;
            in.totalRecords = 400;
            coord->stepFrame(in);
        }
        CHECK(coord->sealState().sealed);
        CHECK(std::fabs(coord->worldCell().center.y - (-25.0f)) < 0.5f);
    }

    // 2. Cockpit / near-camera geometry & rigVeto protection (even without ownShipPrefix)
    {
        CHECK(isNearCamera(true, {0.0f, -22.0f, 0.0f}, {{2.0f, -21.0f, 3.0f}, 2.0f}));
        CHECK(!isNearCamera(true, {0.0f, -22.0f, 0.0f}, {{200.0f, 0.0f, 0.0f}, 5.0f}));
        CHECK(!isNearCamera(false, {0.0f, -22.0f, 0.0f}, {{0.0f, -22.0f, 0.0f}, 1.0f}));

        auto coord = std::make_unique<Coordinator>();
        coord->setEnabled(true);
        constexpr uintptr_t kPadObj = 0x840000;
        constexpr uintptr_t kCockpitRig = 0x850001;
        constexpr uintptr_t kFarRig = 0x850002;
        uint64_t t = 20000;

        PadCandidate pad{0x860000u, {0.0f, 0.0f, 0.0f}, PadSize::kLarge, 'A', true};
        ShellCandidate shell{0x870000u, {{0.0f, 0.0f, 0.0f}, {}, true}, {75.0f, 15.0f, 75.0f},
                             PadSize::kLarge, false, true};

        // Cockpit rig sits near camera (even near edge of box), isProtected=false, no ShipWatch prefix
        coord->recordRigObservation(kCockpitRig, 0, {{0.0f, 24.0f, 1.0f}, 1.5f}, "Cockpit_Canopy", false);
        // Far exterior rig well outside box and camera
        coord->recordRigObservation(kFarRig, 0, {{500.0f, 0.0f, 0.0f}, 5.0f}, "Station_Spire", false);

        auto stepRig = [&](int r1, const Vec3& cam) {
            PadOwnerFields f{};
            coord->padTable().recordReader(kPadObj, 0, 1, t, f);
            coord->padTable().recordReader(kPadObj, 1, r1, t, f);
            SyntheticFrameInput in{};
            in.nowMs = t;
            in.docked = true;
            in.aboard = true;
            in.hasCamera = true;
            in.cameraPos = cam;
            in.pads = &pad;
            in.padCount = 1;
            in.shells = &shell;
            in.shellCount = 1;
            in.totalRecords = 300;
            coord->stepFrame(in);
        };

        for (uint32_t i = 0; i < SealState::kCamEnterFrames; ++i) {
            t += 16;
            stepRig(1, {0.0f, 22.0f, 0.0f});
        }
        CHECK(coord->sealState().sealed);
        using RigRes = RigPubTable<4096, 32>::LookupResult;
        // Cockpit rig near camera MUST NOT be vetoed even if near/past box Y boundary
        CHECK(coord->rigTable().queryAndStep(kCockpitRig) == RigRes::kAllow);
        CHECK(coord->rigTable().queryAndStep(kFarRig) == RigRes::kVeto);

        // Release -> re-seal cycle: cockpit rig remains protected
        t += 16;
        stepRig(0, {0.0f, 22.0f, 0.0f});
        CHECK(!coord->sealState().sealed);
        CHECK(coord->rigTable().queryAndStep(kCockpitRig) != RigRes::kVeto);

        for (uint32_t i = 0; i < SealState::kCamEnterFrames; ++i) {
            t += 16;
            stepRig(1, {0.0f, 22.0f, 0.0f});
        }
        CHECK(coord->sealState().sealed);
        CHECK(coord->rigTable().queryAndStep(kCockpitRig) == RigRes::kAllow);
        CHECK(coord->rigTable().queryAndStep(kFarRig) == RigRes::kVeto);
    }

    // 3. Full Issue #60 timeline simulation:
    //    Surface (pads=9, shells=3, r1=0) -> descent (r1=1, pads=3, shells=1, old surface pad gone)
    //    -> stable seal in hangar with ZERO pad_missing loops & informative waiting log.
    {
        g_stage3CapturedLogs.clear();
        auto coord = std::make_unique<Coordinator>();
        coord->setEnabled(true);
        coord->setSunShadowsEnabled(true);
        coord->setLogSink(&stage3LogSink);

        constexpr uintptr_t kPadObj = 0x880000;
        uint64_t t = 100000;
        auto pushR = [&](int r0, int r1) {
            PadOwnerFields f{};
            coord->padTable().recordReader(kPadObj, 0, r0, t, f);
            coord->padTable().recordReader(kPadObj, 1, r1, t, f);
        };

        PadCandidate surfacePads[9]{};
        for (size_t i = 0; i < 9; ++i) {
            surfacePads[i] = {0x90000u + i * 0x100u, {static_cast<float>(i) * 45.0f, 20.0f, 0.0f},
                              PadSize::kLarge, 'A', true};
        }
        ShellCandidate surfaceShells[3]{
            {0x95000u, {{0.0f, 0.0f, 0.0f}, {}, true}, {75.0f, 30.0f, 75.0f}, PadSize::kLarge, false, true},
            {0x95100u, {{180.0f, 0.0f, 0.0f}, {}, true}, {75.0f, 30.0f, 75.0f}, PadSize::kLarge, false, true},
            {0x95200u, {{360.0f, 0.0f, 0.0f}, {}, true}, {75.0f, 30.0f, 75.0f}, PadSize::kLarge, false, true},
        };

        // Phase A: On surface (r1=0, pads=9, shells=3) for 30 frames
        for (int i = 0; i < 30; ++i) {
            t += 8;
            pushR(1, 0);
            SyntheticFrameInput in{};
            in.nowMs = t;
            in.docked = true;
            in.aboard = true;
            in.hasCamera = true;
            in.cameraPos = {0.0f, 24.0f, 0.0f};
            in.pads = surfacePads;
            in.padCount = 9;
            in.shells = surfaceShells;
            in.shellCount = 3;
            in.totalRecords = 1556;
            coord->stepFrame(in);
        }
        CHECK(!coord->sealState().sealed);
        CHECK(coord->debugStatus(true).ownPadAddr == 0x90000u);

        // Phase B: Descent into hangar (r1=1, pads=3, shells=1, surface pad 0x90000 disappears)
        PadCandidate hangarPads[3]{
            {0x9A000u, {0.0f, -25.0f, 0.0f}, PadSize::kLarge, 'A', true},
            {0x9A100u, {90.0f, -25.0f, 0.0f}, PadSize::kLarge, 'A', true},
            {0x9A200u, {180.0f, -25.0f, 0.0f}, PadSize::kLarge, 'A', true},
        };
        ShellCandidate hangarShell[1]{surfaceShells[0]};

        int padMissingReleases = 0;
        int sealCount = 0;
        for (int i = 0; i < 200; ++i) {
            t += 8;
            pushR(1, 1);
            SyntheticFrameInput in{};
            in.nowMs = t;
            in.docked = true;
            in.aboard = true;
            in.hasCamera = true;
            in.cameraPos = {0.0f, -21.0f, 0.0f};
            in.pads = hangarPads;
            in.padCount = 3;
            in.shells = hangarShell;
            in.shellCount = 1;
            in.totalRecords = 1556;
            coord->stepFrame(in);
            if (coord->sealState().enteredSealThisStep) ++sealCount;
            if (coord->sealState().releasedThisStep &&
                coord->sealState().lastReleaseReason == ReleaseReason::kPadMissing) {
                ++padMissingReleases;
            }
        }

        CHECK(coord->sealState().sealed);
        CHECK(padMissingReleases == 0);
        CHECK(sealCount == 1);
        CHECK(!coord->rateGuard().blocked);
        CHECK(coord->debugStatus(true).ownPadAddr == 0x9A000u);
        CHECK(std::fabs(coord->worldCell().center.y - (-25.0f)) < 0.5f);

        // Verify diagnostic waiting log included the compact flags
        bool sawDiagFlags = false;
        for (const auto& line : g_stage3CapturedLogs) {
            if (line.find("waiting (") != std::string::npos &&
                line.find("own=") != std::string::npos &&
                line.find("cell=") != std::string::npos &&
                line.find("inBay=") != std::string::npos &&
                line.find("rl=") != std::string::npos &&
                line.find("hold=") != std::string::npos) {
                sawDiagFlags = true;
            }
        }
        CHECK(sawDiagFlags);
    }
}

void testRigObservationWithoutBoundsNeverVetoes() {
    // Regression: cbRigVeto miss registration pushes kRigAssoc with rigHasBounds=false
    // and zero-initialized (0,0,0,r=0). When world origin (0,0,0) lies outside the hangar
    // cell and camera-near radius (e.g. rotating station hangar), presence-only rig entries
    // MUST stay RigVerdict::kUnknown (LookupResult::kAllow) and never veto the player's ship
    // or own landing pad rig.
    auto coord = std::make_unique<Coordinator>();
    coord->setEnabled(true);

    constexpr uintptr_t kPadObj = 0x9B0000;
    constexpr uintptr_t kShipOrPadRig = 0x9C0001;
    constexpr uintptr_t kFarRig = 0x9C0002;
    uint64_t t = 50000;

    // Hangar centered far from world origin (0,0,0)
    PadCandidate pad{0x9D0000u, {300.0f, -25.0f, 300.0f}, PadSize::kLarge, 'A', true};
    ShellCandidate shell{0x9E0000u, {{300.0f, -25.0f, 300.0f}, {}, true}, {75.0f, 20.0f, 75.0f},
                         PadSize::kLarge, false, true};

    // Presence-only registration from cbRigVeto (default {0,0,0}, r=0, hasBounds=false)
    coord->recordRigObservation(kShipOrPadRig, 0, {{0.0f, 0.0f, 0.0f}, 0.0f}, "", false, false);
    // Real far exterior rig with observed bounds
    coord->recordRigObservation(kFarRig, 0, {{900.0f, 0.0f, 900.0f}, 8.0f}, "Station_Exterior", false, true);

    for (uint32_t i = 0; i < SealState::kCamEnterFrames; ++i) {
        t += 16;
        PadOwnerFields f{};
        coord->padTable().recordReader(kPadObj, 0, 1, t, f);
        coord->padTable().recordReader(kPadObj, 1, 1, t, f);
        SyntheticFrameInput in{};
        in.nowMs = t;
        in.docked = true;
        in.aboard = true;
        in.hasCamera = true;
        in.cameraPos = {300.0f, -21.0f, 300.0f};
        in.pads = &pad;
        in.padCount = 1;
        in.shells = &shell;
        in.shellCount = 1;
        in.totalRecords = 400;
        coord->stepFrame(in);
    }

    CHECK(coord->sealState().sealed);
    using RigRes = RigPubTable<4096, 32>::LookupResult;
    // Presence-only rig MUST stay allowed (kUnknown -> kAllow), never vetoed
    CHECK(coord->rigTable().queryAndStep(kShipOrPadRig) == RigRes::kAllow);
    // Real far exterior rig is still vetoed
    CHECK(coord->rigTable().queryAndStep(kFarRig) == RigRes::kVeto);

    // Subsequent presence-only observation on an already-bounded far rig does not corrupt its bounds
    coord->recordRigObservation(kFarRig, 0, {{0.0f, 0.0f, 0.0f}, 0.0f}, "", false, false);
    // Subsequent real exterior bounds on the previously bounds-less rig DO allow vetoing it
    coord->recordRigObservation(kShipOrPadRig, 0, {{950.0f, 0.0f, 950.0f}, 5.0f}, "FarRig", false, true);
    t += 16;
    {
        PadOwnerFields f{};
        coord->padTable().recordReader(kPadObj, 0, 1, t, f);
        coord->padTable().recordReader(kPadObj, 1, 1, t, f);
        SyntheticFrameInput in{};
        in.nowMs = t;
        in.docked = true;
        in.aboard = true;
        in.hasCamera = true;
        in.cameraPos = {300.0f, -21.0f, 300.0f};
        in.pads = &pad;
        in.padCount = 1;
        in.shells = &shell;
        in.shellCount = 1;
        in.totalRecords = 400;
        coord->stepFrame(in);
    }
    CHECK(coord->rigTable().queryAndStep(kFarRig) == RigRes::kVeto);
    CHECK(coord->rigTable().queryAndStep(kShipOrPadRig) == RigRes::kVeto);
}

void testMapGuiFocusBypass() {
    // 1. Enum name
    CHECK(std::strcmp(releaseReasonName(ReleaseReason::kMapOpen), "map_open") == 0);

    // 2. Release priority: kSettingOff > kUndocked > kMapOpen > kOnFoot > kOriginShift
    {
        SealState st{};
        st.sealed = true;
        SealInput in{};
        in.settingOn = true;
        in.docked = true;
        in.aboard = false;
        in.mapGuiFocus = true;
        in.originShifted = true;
        in.padInHangar = true;
        in.hasOwnPad = true;
        in.validCell = true;
        in.cameraInBay = true;
        in.nowMs = 1000;
        sealStep(st, in);
        CHECK(!st.sealed);
        CHECK(st.lastReleaseReason == ReleaseReason::kMapOpen);
        CHECK(!st.shiftHold);
        CHECK(!st.waitingMechReturn);

        // kUndocked beats kMapOpen
        st.sealed = true;
        in.docked = false;
        sealStep(st, in);
        CHECK(st.lastReleaseReason == ReleaseReason::kUndocked);

        // kSettingOff beats kUndocked and kMapOpen
        st.sealed = true;
        in.settingOn = false;
        sealStep(st, in);
        CHECK(st.lastReleaseReason == ReleaseReason::kSettingOff);
    }

    // 3. computeHookGatePlan closes store/rig/producer gates when mapGuiFocus is active
    {
        const auto pOpen = computeHookGatePlan(true, true, true, true, true, false, true);
        CHECK(!pOpen.storeGate);
        CHECK(!pOpen.rigVetoGate);
        CHECK(!pOpen.producerBGate);
        CHECK(pOpen.padGate);

        const auto pClosed = computeHookGatePlan(true, true, true, true, true, false, false);
        CHECK(pClosed.storeGate);
        CHECK(pClosed.rigVetoGate);
        CHECK(pClosed.producerBGate);
        CHECK(pClosed.padGate);

        const auto pOff = computeHookGatePlan(false, true, true, true, true, false, true);
        CHECK(!pOff.storeGate && !pOff.rigVetoGate && !pOff.producerBGate && !pOff.padGate);
    }

    // 4. Coordinator transition: sealed -> mapGuiFocus=true -> mapGuiFocus=false (clean re-seal)
    {
        auto coord = std::make_unique<Coordinator>();
        coord->setEnabled(true);
        coord->setSunShadowsEnabled(true);

        constexpr uintptr_t kPadObj = 0xAA1000;
        uint64_t t = 10000;
        PadCandidate pad{0xAA2000u, {100.0f, 0.0f, 100.0f}, PadSize::kLarge, 'A', true};
        ShellCandidate shell{0xAA3000u, {{100.0f, 0.0f, 100.0f}, {}, true}, {75.0f, 20.0f, 75.0f},
                             PadSize::kLarge, false, true};

        auto step = [&](bool aboard, bool mapOpen) {
            t += 16;
            PadOwnerFields f{};
            coord->padTable().recordReader(kPadObj, 0, 1, t, f);
            coord->padTable().recordReader(kPadObj, 1, 1, t, f);
            SyntheticFrameInput in{};
            in.nowMs = t;
            in.docked = true;
            in.aboard = aboard;
            in.mapGuiFocus = mapOpen;
            in.hasCamera = true;
            in.cameraPos = {100.0f, 4.0f, 100.0f};
            in.pads = &pad;
            in.padCount = 1;
            in.shells = &shell;
            in.shellCount = 1;
            in.totalRecords = 200;
            coord->stepFrame(in);
        };

        for (uint32_t i = 0; i < SealState::kCamEnterFrames; ++i) {
            step(true, false);
        }
        CHECK(coord->sealState().sealed);
        CHECK(coord->shouldSkipSunDraw());
        CHECK(coord->shouldSkipSunShadowCascade());

        // Open System/Galaxy Map: immediate kMapOpen release, sun & shadow skip off, gates closed
        step(true, true);
        CHECK(!coord->sealState().sealed);
        CHECK(coord->sealState().lastReleaseReason == ReleaseReason::kMapOpen);
        CHECK(!coord->sunState().sunSkipped);
        CHECK(!coord->shouldSkipSunDraw());
        CHECK(!coord->shouldSkipSunShadowCascade());
        CHECK(!coord->sealState().waitingMechReturn);
        CHECK(!coord->sealState().shiftHold);
        CHECK(!coord->rateGuard().blocked);

        const auto gMap = computeHookGatePlan(true, true, true, true, coord->sealState().sealed, false, true);
        CHECK(!gMap.storeGate && !gMap.rigVetoGate && !gMap.producerBGate);

        // Stay in map mode for several frames (also test originShifted while map open doesn't latch shiftHold)
        for (uint32_t i = 0; i < 3; ++i) {
            t += 16;
            PadOwnerFields f{};
            coord->padTable().recordReader(kPadObj, 0, 1, t, f);
            coord->padTable().recordReader(kPadObj, 1, 1, t, f);
            SyntheticFrameInput in{};
            in.nowMs = t;
            in.docked = true;
            in.aboard = true;
            in.mapGuiFocus = true;
            in.originShifted = true;
            in.hasCamera = true;
            in.cameraPos = {100.0f, 4.0f, 100.0f};
            in.pads = &pad;
            in.padCount = 1;
            in.shells = &shell;
            in.shellCount = 1;
            in.totalRecords = 200;
            coord->stepFrame(in);
        }
        CHECK(!coord->sealState().sealed);
        CHECK(!coord->sealState().shiftHold);
        CHECK(!coord->shouldSkipSunDraw());
        CHECK(!coord->shouldSkipSunShadowCascade());

        // Close System/Galaxy Map: re-seals cleanly with no stuck waitingMechReturn or rateLimited
        for (uint32_t i = 0; i < SealState::kCamEnterFrames; ++i) {
            step(true, false);
        }
        CHECK(coord->sealState().sealed);
        CHECK(!coord->sealState().waitingMechReturn);
        CHECK(!coord->rateGuard().blocked);
        CHECK(coord->shouldSkipSunDraw());
        CHECK(coord->shouldSkipSunShadowCascade());

        // 5. On-foot Concourse with map open disables sun shadow cascade skip; closing restores it
        step(false, false);
        CHECK(!coord->sealState().sealed);
        CHECK(coord->shouldSkipSunDraw());
        CHECK(coord->shouldSkipSunShadowCascade());

        step(false, true);
        CHECK(!coord->shouldSkipSunDraw());
        CHECK(!coord->shouldSkipSunShadowCascade());

        step(false, false);
        CHECK(coord->shouldSkipSunDraw());
        CHECK(coord->shouldSkipSunShadowCascade());
    }
}

} // namespace

int main() {
    testSealStateMachineAndPriority();
    testSealRateGuardAndHangarWatch();
    testSunAndSunShadowDecisions();
    testGeometryAndMechanismLatch();
    testRigPubTableAndReassociate();
    testPadTableAndGameTrack();
    testNodeCacheSeqlockStress();
    testSnapshotRingAndPassGatherStress();
    testPassGateSeenWindowCamHold();
    testStatusJsonParserAndInstallGates();
    testCoordinatorFullLifecycle();
    testHookGatePolicyAndSehFaultGuard();
    testPadReaderRetNormalization();
    testCobraWorldSphereAndWaitingAboardGuard();
    testRigVetoProtectionAndRedockReset();
    testConcourseSunShadowCascadeSkip();
    testStage2OwnPadGateCooldownRateRecoveryAndDedup();
    testStage3WorldCellRefreshCockpitProtectionAndIssue60Timeline();
    testRigObservationWithoutBoundsNeverVetoes();
    testMapGuiFocusBypass();
#ifdef _WIN32
    testD3D11WriteMaskAndSunShadowWarp();
#endif

    std::printf("station_opt_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
