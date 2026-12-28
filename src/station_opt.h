#pragma once

#include "station_opt_core.h"
#include "station_opt_gather.h"
#include "station_opt_hooks.h"
#include "station_opt_lockfree.h"
#include "station_opt_pad_core.h"
#include "station_opt_pass.h"

#include <atomic>
#include <cstdint>
#include <vector>

namespace edpe::station_opt {

struct RuntimeSnapshot {
    uint64_t stamp = 0;
    uint32_t rigEpoch = 1;
    bool sealed = false;
    bool fullPass = false;
    bool pendingEngage = false;
    bool hasCamera = false;
    Vec3 cameraPos{};
    WorldBox worldBox{};
    char ownShipPrefix[32]{};
};

struct DebugStatus {
    bool enabled = false;
    bool sunShadowsEnabled = false;
    bool hooksInstalled = false;
    bool sealed = false;
    bool sunSkipped = false;
    bool sunShadowsActive = false;
    ReleaseReason lastReason = ReleaseReason::kNone;
    uintptr_t ownPadAddr = 0;
    uintptr_t shellAddr = 0;
    uint64_t rigVetoes = 0;
    uint64_t producerVetoes = 0;
    uint64_t storeCulls = 0;
    uint64_t shadowDrawsSkipped = 0;
};

struct SyntheticFrameInput {
    uint64_t nowMs = 0;
    bool docked = false;
    bool aboard = false;
    bool statusKnown = true;
    bool mapGuiFocus = false;
    bool hasCamera = false;
    Vec3 cameraPos{};
    bool originShifted = false;
    const PadCandidate* pads = nullptr;
    size_t padCount = 0;
    const ShellCandidate* shells = nullptr;
    size_t shellCount = 0;
    const MechanismSample* mechanisms = nullptr;
    size_t mechanismCount = 0;
    const char* dominantShipPrefix = nullptr;
    uint32_t dominantShipCount = 0;
    uint32_t totalRecords = 100;
    uint64_t sehFaultsTotal = 0;
};

// Pure coordinator core usable both by the live Windows runtime and synthetic CTest runs.
class Coordinator {
public:
    Coordinator();

    void reset() noexcept;

    void setEnabled(bool enabled) noexcept;
    bool isEnabled() const noexcept;

    void setSunShadowsEnabled(bool enabled) noexcept;
    bool isSunShadowsEnabled() const noexcept;
    void emitLog(const char* line) const noexcept { logLine(line); }

    // Steps one Present boundary from gathered/synthetic frame inputs.
    void stepFrame(const SyntheticFrameInput& in);

    // Lock-free reader queries
    bool shouldSkipSunDraw() const noexcept {
        return m_skipSunDraw.load(std::memory_order_acquire);
    }
    bool shouldSkipSunShadowCascade() const noexcept {
        return m_skipSunShadowCascade.load(std::memory_order_acquire);
    }

    const SealState& sealState() const noexcept { return m_seal; }
    const SunState& sunState() const noexcept { return m_sun; }
    const MechanismLatch& mechanismLatch() const noexcept { return m_mechLatch; }
    const HangarWatch& hangarWatch() const noexcept { return m_hangarWatch; }
    const SealRateGuard& rateGuard() const noexcept { return m_rateGuard; }
    const CamHold& camHold() const noexcept { return m_camHold; }
    const WorldBox& worldCell() const noexcept { return m_worldCell; }
    const SehFaultGuard& faultGuard() const noexcept { return m_faultGuard; }
    bool isFaultTripped() const noexcept { return m_faultGuard.tripped; }

    PadTable<>& padTable() noexcept { return m_padTable; }
    SnapshotRing<RuntimeSnapshot, 40, 32>& snapshotRing() noexcept { return m_snapshots; }
    NodeCache<4096, 32>& nodeCache() noexcept { return m_nodeCache; }
    RigPubTable<4096, 32>& rigTable() noexcept { return m_rigTable; }
    PassGather<3, 8192>& passGather() noexcept { return m_gather; }

    uint64_t currentStamp() const noexcept {
        return m_frameStamp.load(std::memory_order_acquire);
    }
    uint64_t advanceStamp() noexcept {
        return m_frameStamp.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    }

    // Registers/updates a rig's observed bounding box on the coordinator thread.
    void recordRigObservation(uintptr_t rigAddr, uintptr_t collectionId, const WorldSphere& sphere, const char* name, bool isProtected = false, bool hasBounds = true);

    // Telemetry counters (relaxed atomic updates from hot paths)
    void addRigVeto() noexcept { m_rigVetoes.fetch_add(1u, std::memory_order_relaxed); }
    void addProducerVeto() noexcept { m_producerVetoes.fetch_add(1u, std::memory_order_relaxed); }
    void addStoreCull() noexcept { m_storeCulls.fetch_add(1u, std::memory_order_relaxed); }
    void noteSunDrawSkipped(bool masked) noexcept {
        if (masked) m_sunMasked.fetch_add(1u, std::memory_order_relaxed);
        else        m_sunNotIssued.fetch_add(1u, std::memory_order_relaxed);
    }
    void noteSunShadowClearOverride(float origDepth, float occludedDepth) noexcept {
        m_shadowClearsOverridden.fetch_add(1u, std::memory_order_relaxed);
        m_lastShadowOrigDepth.store(origDepth, std::memory_order_relaxed);
        m_lastShadowOccludedDepth.store(occludedDepth, std::memory_order_relaxed);
    }
    void noteSunShadowDrawSkipped() noexcept {
        m_shadowDrawsSkipped.fetch_add(1u, std::memory_order_relaxed);
    }
    void noteCallbackSampleNs(uint64_t ns) noexcept {
        m_cbSampleTotalNs.fetch_add(ns, std::memory_order_relaxed);
        m_cbSampleCount.fetch_add(1u, std::memory_order_relaxed);
    }

    DebugStatus debugStatus(bool hooksInstalled) const noexcept;

    // Optional log sink for Windows runtime (nullptr in unit tests).
    using LogFn = void (*)(const char* utf8Line);
    void setLogSink(LogFn fn) noexcept { m_logSink = fn; }

private:
    void logLine(const char* line) const noexcept;
    void republishRigs(const WorldBox& box, bool sealed);
    void maybeEmit30sSummary(uint64_t nowMs);

    std::atomic<bool> m_enabled{false};
    std::atomic<bool> m_sunShadowsEnabled{true};
    std::atomic<bool> m_skipSunDraw{false};
    std::atomic<bool> m_skipSunShadowCascade{false};
    std::atomic<uint64_t> m_frameStamp{1u};

    PadTable<> m_padTable{};
    SnapshotRing<RuntimeSnapshot, 40, 32> m_snapshots{};
    NodeCache<4096, 32> m_nodeCache{};
    RigPubTable<4096, 32> m_rigTable{};
    PassGather<3, 8192> m_gather{};

    GameTrack m_gameTrack{};
    StickyPadState m_stickyPad{};
    HangarWatch m_hangarWatch{};
    ShellMotion m_shellMotion{};
    MechanismLatch m_mechLatch{};
    ShipWatch m_shipWatch{};
    SealRateGuard m_rateGuard{};
    SehFaultGuard m_faultGuard{};
    SealState m_seal{};
    SunState m_sun{};
    CamHold m_camHold{};
    SeenWindow<PadCandidate, 32> m_seenPads{};
    SeenWindow<ShellCandidate, 32> m_seenShells{};

    LocalBox m_localCell{};
    WorldBox m_worldCell{};
    WorldTransform m_lastShellXform{};
    uintptr_t m_activeShellAddr = 0;
    uintptr_t m_cellPadAddr = 0;
    Vec3 m_cellPadLocalPos{};
    uint32_t m_padMissingStreak = 0;
    uint32_t m_waitingStableTicks = 0;
    bool m_loggedWaiting = false;
    bool m_loggedRateLimited = false;
    bool m_prevSettingOn = false;

    std::vector<RigCoordinatorEntry> m_rigs;
    std::vector<RigPubTable<4096, 32>::PubRecord> m_rigPubScratch;

    // Summary window metrics
    uint64_t m_summaryStartMs = 0;
    uint64_t m_windowFrames = 0;
    uint64_t m_windowSealedFrames = 0;
    bool m_windowSawDockedOrSealed = false;

    std::atomic<uint64_t> m_rigVetoes{0u};
    std::atomic<uint64_t> m_producerVetoes{0u};
    std::atomic<uint64_t> m_storeCulls{0u};
    std::atomic<uint64_t> m_sunNotIssued{0u};
    std::atomic<uint64_t> m_sunMasked{0u};
    std::atomic<uint64_t> m_shadowDrawsSkipped{0u};
    std::atomic<uint64_t> m_shadowClearsOverridden{0u};
    std::atomic<float> m_lastShadowOrigDepth{0.0f};
    std::atomic<float> m_lastShadowOccludedDepth{0.0f};
    std::atomic<uint64_t> m_cbSampleTotalNs{0u};
    std::atomic<uint64_t> m_cbSampleCount{0u};

    uint64_t m_prevRigVetoes = 0;
    uint64_t m_prevProducerVetoes = 0;
    uint64_t m_prevStoreCulls = 0;
    uint64_t m_prevSunNotIssued = 0;
    uint64_t m_prevSunMasked = 0;
    uint64_t m_prevShadowDrawsSkipped = 0;
    uint64_t m_prevShadowClearsOverridden = 0;

    LogFn m_logSink = nullptr;
};

// ============================================================================
// Global Subsystem API
// ============================================================================

void initialize(bool enabled, bool sunShadowsEnabled) noexcept;
void shutdown() noexcept;
void setEnabled(bool enabled) noexcept;
bool isEnabled() noexcept;
void setSunShadowsEnabled(bool enabled) noexcept;
bool isSunShadowsEnabled() noexcept;

void onPresentBoundary() noexcept;
bool shouldSkipSunDraw() noexcept;
bool shouldSkipSunShadowCascade() noexcept;

void noteSunDrawSkipped(bool masked) noexcept;
void noteSunShadowClearOverride(float origDepth, float occludedDepth) noexcept;
void noteSunShadowDrawSkipped() noexcept;
DebugStatus getDebugStatus() noexcept;

// Lightweight read-only concourse diagnostic census (1s burst while docked & on foot).
bool isConcourseDiagActive() noexcept;
void noteConcourseShadowClear(bool isSunShadow) noexcept;
void noteConcourseDraw(uint8_t dsvKind) noexcept; // 0=other, 1=sunShadow, 2=localShadow

} // namespace edpe::station_opt
