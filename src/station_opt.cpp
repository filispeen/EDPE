#include "station_opt.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

#ifdef _WIN32
#include "cobra_camera_inject.h"
#include "log.h"
#include <windows.h>
#endif

namespace edpe::station_opt {

namespace {

uint64_t steadyNowMs() noexcept {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

uint64_t steadyNowNs() noexcept {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}

// ============================================================================
// Global Singleton Instance & Hot-Path Per-Record Callbacks (ZERO LOCKS!)
// ============================================================================

Coordinator& globalCoordinator() noexcept {
    static Coordinator s_coord;
    return s_coord;
}

std::atomic<bool> g_initialized{false};

// Thread-local counters flushed once per pass / sampled 1-in-32 for timing.
struct ThreadHotState {
    uint32_t sampleCounter = 0;
    uint64_t lastRigAssocStamp = 0;
    uint32_t threadTag = 0;
};

std::atomic<uint32_t> g_nextThreadTag{1u};

ThreadHotState& threadHot() noexcept {
    thread_local ThreadHotState tls{};
    if (tls.threadTag == 0u) {
        tls.threadTag = g_nextThreadTag.fetch_add(1u, std::memory_order_relaxed);
    }
    return tls;
}

// Reads node name + world sphere under isolated SEH helpers (fail-open on unreadable).
bool readNodeCached(
    NodeCache<4096, 32>& cache,
    uintptr_t nodeAddr,
    uint32_t generation,
    NodeCacheEntry& outEntry) noexcept {
    if (nodeAddr == 0) return false;
    uintptr_t textPtr = 0;
    // Cobra node name pointer at node+0x00 (verified on Elite build 337337: *(node+0x00)="SA_Station_01_Apex")
    if (!sehReadPtr(nodeAddr + kNodeNameOffset, textPtr, SehFaultSite::kNodeTextPtr) || !isValidUserPtr(textPtr)) {
        return false;
    }
    uint64_t head[2]{0u, 0u};
    if (!sehReadBytes(textPtr, head, sizeof(head), SehFaultSite::kNodeTextHead)) {
        return false;
    }
    if (cache.lookup(nodeAddr, textPtr, head[0], head[1], outEntry)) {
        return true;
    }

    char nameBuf[64]{};
    if (!sehReadCString(textPtr, nameBuf, sizeof(nameBuf), SehFaultSite::kNodeTextStr)) {
        return false;
    }
    outEntry = {};
    std::memcpy(outEntry.name, nameBuf, sizeof(outEntry.name));
    outEntry.name[63] = '\0';
    PadSize psz = PadSize::kNone;
    outEntry.nodeClass = classifyNodeName(outEntry.name, &psz);
    outEntry.padSize = psz;
    outEntry.padSuffix = parsePadSuffix(outEntry.name);
    outEntry.isMechanism = (outEntry.nodeClass == NodeClass::kMechanism);
    outEntry.isHangarDetail = (outEntry.nodeClass == NodeClass::kHangarDetail);
    outEntry.isShipCandidate = !isExcludedFromShipPrefix(outEntry.name);
    outEntry.generation = generation;
    outEntry.textPtr = textPtr;
    outEntry.textHead0 = head[0];
    outEntry.textHead1 = head[1];
    cache.upsert(nodeAddr, outEntry);
    return true;
}

bool readRecordSphereSeh(
    uintptr_t recordAddr,
    uintptr_t nodeAddr,
    WorldSphere& outSphere,
    Basis3* outBasis = nullptr) noexcept {
    // Path 1 (renderable leaf): *(node+0x08) -> meshDesc, localSphere at meshDesc+0x20,
    // localXform at *(record+0x190) (4x4 matrix + parentMatPtr at +0x50).
    uintptr_t meshDesc = 0u;
    if (isValidUserPtr(nodeAddr) &&
        sehReadPtr(nodeAddr + kNodeMeshDescOffset, meshDesc, SehFaultSite::kRecordSphere) &&
        isValidUserPtr(meshDesc)) {
        float localSphere[4]{};
        uintptr_t localXformPtr = 0u;
        if (sehReadBytes(meshDesc + kMeshDescLocalSphereOff, localSphere, sizeof(localSphere),
                         SehFaultSite::kRecordSphere) &&
            sehReadPtr(recordAddr + kRecordLocalXformOffset, localXformPtr,
                       SehFaultSite::kRecordSphere) &&
            isValidUserPtr(localXformPtr)) {
            uint8_t localBlock[kLocalXformParentPtrOff + sizeof(uintptr_t)]{};
            if (sehReadBytes(localXformPtr, localBlock, sizeof(localBlock),
                             SehFaultSite::kRecordSphere)) {
                uintptr_t parentMatPtr = 0u;
                std::memcpy(&parentMatPtr, localBlock + kLocalXformParentPtrOff, sizeof(parentMatPtr));
                float localMat[16]{};
                std::memcpy(localMat, localBlock, sizeof(localMat));
                float parentMat[16]{};
                if (isValidUserPtr(parentMatPtr) &&
                    sehReadBytes(parentMatPtr, parentMat, sizeof(parentMat),
                                 SehFaultSite::kRecordSphere)) {
                    if (composeCobraWorldSphere(localMat, parentMat, localSphere, outSphere, outBasis)) {
                        return true;
                    }
                }
            }
        }
    }

    // Path 2 (group/container node): when childCount (+0x2B0) or auxChildCount (+0x290) != 0,
    // world center lives at record+0x240 and world radius at record+0x280.
    uint64_t childCount = 0u;
    uint64_t auxChildCount = 0u;
    if (sehReadBytes(recordAddr + kRecordChildCountOff, &childCount, sizeof(childCount),
                     SehFaultSite::kRecordSphere) &&
        sehReadBytes(recordAddr + kRecordAuxChildCountOff, &auxChildCount, sizeof(auxChildCount),
                     SehFaultSite::kRecordSphere) &&
        (childCount != 0u || auxChildCount != 0u)) {
        Vec3 center{};
        float radius = 0.0f;
        if (sehReadVec3(recordAddr + kRecordGroupCenterOffset, center, SehFaultSite::kRecordSphere) &&
            sehReadBytes(recordAddr + kRecordGroupRadiusOffset, &radius, sizeof(radius),
                         SehFaultSite::kRecordSphere)) {
            const WorldSphere s{center, radius};
            if (isPlausibleSphere(s)) {
                outSphere = s;
                if (outBasis) {
                    *outBasis = {{1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}};
                }
                return true;
            }
        }
    }
    return false;
}

bool isPrintableAsciiName(const char* s, size_t minLen) noexcept {
    if (!s) return false;
    size_t len = 0;
    bool hasAlpha = false;
    while (len < 31 && s[len] != '\0') {
        const unsigned char c = static_cast<unsigned char>(s[len]);
        if (c < 0x20u || c > 0x7Eu) return false;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) hasAlpha = true;
        ++len;
    }
    return len >= minLen && s[len] == '\0' && hasAlpha;
}

bool readLiveRenderCtxCamSeh(uintptr_t renderCtx, Vec3& outCam) noexcept {
    if (!isValidUserPtr(renderCtx)) return false;
    uintptr_t ctxPtr = 0u;
    if (!sehReadPtr(renderCtx + kTraversalRenderCtxOff, ctxPtr, SehFaultSite::kRenderCtxCam) ||
        !isValidUserPtr(ctxPtr)) {
        return false;
    }
    Vec3 c{};
    if (!sehReadVec3(ctxPtr + kRenderCtxView0OriginOff, c, SehFaultSite::kRenderCtxCam) ||
        !isPlausibleWorldCoord(c)) {
        return false;
    }
    outCam = c;
    return true;
}

void formatOneShotNodeProbe(const StoreProbeSample& probe, char* outBuf, size_t outCap) noexcept {
    if (!outBuf || outCap == 0) return;
    outBuf[0] = '\0';
    if (!probe.valid) return;

    size_t pos = 0;
    auto advance = [&](int n) noexcept {
        if (n > 0) {
            const size_t adv = static_cast<size_t>(n);
            pos = (pos + adv < outCap) ? (pos + adv) : (outCap - 1);
        }
    };

    advance(std::snprintf(outBuf + pos, outCap - pos, "%s", "EDPE [StationOpt]: probe-layout"));
    if (pos + 1 < outCap && isValidUserPtr(probe.node)) {
        uintptr_t namePtr = 0u;
        char nbuf[32]{};
        if (sehReadPtr(probe.node + kNodeNameOffset, namePtr, SehFaultSite::kNodeTextPtr) &&
            isValidUserPtr(namePtr) &&
            sehReadCString(namePtr, nbuf, sizeof(nbuf), SehFaultSite::kNodeTextStr) &&
            isPrintableAsciiName(nbuf, 2)) {
            advance(std::snprintf(outBuf + pos, outCap - pos, " name=\"%s\"", nbuf));
        }
    }
    if (pos + 1 < outCap) {
        advance(std::snprintf(outBuf + pos, outCap - pos, " ctx=0x%llX",
                              static_cast<unsigned long long>(probe.renderCtxPtr)));
    }
    if (pos + 1 < outCap && probe.hasLiveCam) {
        advance(std::snprintf(outBuf + pos, outCap - pos, " cam=(%.1f,%.1f,%.1f)",
                              static_cast<double>(probe.liveCam.x),
                              static_cast<double>(probe.liveCam.y),
                              static_cast<double>(probe.liveCam.z)));
    }
    if (pos + 1 < outCap && isValidUserPtr(probe.a5) && isValidUserPtr(probe.node)) {
        WorldSphere sp{};
        if (readRecordSphereSeh(probe.a5, probe.node, sp)) {
            advance(std::snprintf(outBuf + pos, outCap - pos, " sp=(%.1f,%.1f,%.1f,r=%.1f)",
                                  static_cast<double>(sp.center.x),
                                  static_cast<double>(sp.center.y),
                                  static_cast<double>(sp.center.z),
                                  static_cast<double>(sp.radius)));
        } else {
            advance(std::snprintf(outBuf + pos, outCap - pos, "%s", " sp=none"));
        }
    }
}

// Lightweight read-only concourse diagnostic census (1s burst while docked & on foot).
struct ConcourseDiagState {
    std::atomic<bool> active{false};
    std::atomic<uint64_t> sunShadowClears{0u};
    std::atomic<uint64_t> sunShadowDraws{0u};
    std::atomic<uint64_t> localShadowClears{0u};
    std::atomic<uint64_t> localShadowDraws{0u};
    std::atomic<uint64_t> totalDraws{0u};
    ConcoursePrefixCensus prefixCensus{};

    uint64_t onFootSinceMs = 0u;
    uint64_t nextBurstMs = 0u;
    uint32_t framesLeft = 0u;
    uint32_t framesCaptured = 0u;

    void resetCounters() noexcept {
        sunShadowClears.store(0u, std::memory_order_relaxed);
        sunShadowDraws.store(0u, std::memory_order_relaxed);
        localShadowClears.store(0u, std::memory_order_relaxed);
        localShadowDraws.store(0u, std::memory_order_relaxed);
        totalDraws.store(0u, std::memory_order_relaxed);
        prefixCensus.reset();
        framesCaptured = 0u;
    }

    void emitSummary(const Coordinator& coord) const noexcept {
        char line1[256]{};
        std::snprintf(
            line1, sizeof(line1),
            "EDPE [ConcourseDiag] %uf: recs=%llu overflow=%llu totalDraws=%llu "
            "sunShadow(clears=%llu draws=%llu) localShadow(clears=%llu draws=%llu)",
            framesCaptured,
            static_cast<unsigned long long>(prefixCensus.totalRecords.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(prefixCensus.overflow.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(totalDraws.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(sunShadowClears.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(sunShadowDraws.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(localShadowClears.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(localShadowDraws.load(std::memory_order_relaxed)));
        coord.emitLog(line1);

        struct Entry { const char* name; uint64_t count; };
        Entry items[ConcoursePrefixCensus::kSlots]{};
        size_t n = 0u;
        for (size_t i = 0u; i < ConcoursePrefixCensus::kSlots; ++i) {
            if (prefixCensus.slots[i].state.load(std::memory_order_acquire) == 2u) {
                items[n++] = {
                    prefixCensus.slots[i].prefix,
                    prefixCensus.slots[i].count.load(std::memory_order_relaxed)
                };
            }
        }
        // Simple selection sort for top 16
        const size_t topK = (n < 16u) ? n : 16u;
        for (size_t i = 0u; i < topK; ++i) {
            size_t best = i;
            for (size_t j = i + 1u; j < n; ++j) {
                if (items[j].count > items[best].count) best = j;
            }
            if (best != i) {
                const Entry tmp = items[i];
                items[i] = items[best];
                items[best] = tmp;
            }
        }
        char line2[768]{};
        size_t pos = static_cast<size_t>(std::snprintf(line2, sizeof(line2), "EDPE [ConcourseDiag] top:"));
        for (size_t i = 0u; i < topK && pos + 32u < sizeof(line2); ++i) {
            const int w = std::snprintf(
                line2 + pos, sizeof(line2) - pos, " %s=%llu",
                items[i].name, static_cast<unsigned long long>(items[i].count));
            if (w <= 0) break;
            pos += static_cast<size_t>(w);
        }
        coord.emitLog(line2);
    }
};

ConcourseDiagState g_concourseDiag{};

// Per-record callback: ZERO locks, ZERO heap allocs.
bool cbAfterStore(uintptr_t renderCtx, uintptr_t record, uintptr_t node, uintptr_t currentRig) {
    auto& coord = globalCoordinator();
    auto& tls = threadHot();
    const bool sampleTime = ((++tls.sampleCounter) & 31u) == 0u;
    const uint64_t t0 = sampleTime ? steadyNowNs() : 0u;

    auto snap = coord.snapshotRing().pinThread();
    if (!snap) return false;

    const uint64_t stamp = snap->stamp;
    auto ws = coord.passGather().beginWrite(stamp);
    if (ws) {
        ws.noteRecord();
    }

    NodeCacheEntry nce{};
    const bool haveNode = readNodeCached(coord.nodeCache(), node, static_cast<uint32_t>(stamp), nce);
    if (!haveNode) {
        if (sampleTime) coord.noteCallbackSampleNs(steadyNowNs() - t0);
        return false; // Fail-open: unreadable record is ALWAYS kept
    }

    if (!snap->sealed && g_concourseDiag.active.load(std::memory_order_relaxed)) {
        g_concourseDiag.prefixCensus.record(nce.name);
        if (sampleTime) coord.noteCallbackSampleNs(steadyNowNs() - t0);
        return false; // Read-only concourse census: never cull on foot
    }

    const bool isSpecial = (nce.nodeClass == NodeClass::kPad ||
                            nce.nodeClass == NodeClass::kShell ||
                            nce.nodeClass == NodeClass::kMechanism ||
                            nce.nodeClass == NodeClass::kHangarDetail);

    // Capture live view-0 camera origin periodically while renderCtx (stack ptr) is live.
    if (ws && renderCtx != 0 && (tls.sampleCounter & 63u) == 0u) {
        Vec3 liveCam{};
        if (readLiveRenderCtxCamSeh(renderCtx, liveCam)) {
            GatherEvent ev{};
            ev.kind = GatherEventKind::kRenderCtx;
            ev.pos = liveCam;
            ev.threadTag = tls.threadTag;
            ws.push(ev);
        }
    }

    // Non-full pass while unsealed: skip world-coord reads for non-special records.
    if (!snap->sealed && !snap->fullPass && !isSpecial) {
        if (sampleTime) coord.noteCallbackSampleNs(steadyNowNs() - t0);
        return false;
    }

    WorldSphere sphere{};
    Basis3 basis{};
    const bool needBasis = (nce.nodeClass == NodeClass::kShell || nce.nodeClass == NodeClass::kMechanism);
    if (!readRecordSphereSeh(record, node, sphere, needBasis ? &basis : nullptr)) {
        if (sampleTime) coord.noteCallbackSampleNs(steadyNowNs() - t0);
        return false; // Fail-open
    }

    const bool nearCam = isNearCamera(snap->hasCamera, snap->cameraPos, sphere);

    if (ws) {
        if (nce.nodeClass == NodeClass::kPad) {
            GatherEvent ev{};
            ev.kind = GatherEventKind::kPad;
            ev.padSize = nce.padSize;
            ev.padSuffix = nce.padSuffix;
            ev.addr = node;
            ev.pos = sphere.center;
            ev.radius = sphere.radius;
            ev.threadTag = tls.threadTag;
            ws.push(ev);
        } else if (nce.nodeClass == NodeClass::kShell) {
            GatherEvent ev{};
            ev.kind = GatherEventKind::kShell;
            ev.padSize = nce.padSize;
            ev.addr = node;
            ev.pos = sphere.center;
            ev.auxVec = {sphere.radius, sphere.radius * 0.5f, sphere.radius};
            ev.basis = basis;
            ev.radius = sphere.radius;
            ev.threadTag = tls.threadTag;
            ws.push(ev);
        } else if (nce.nodeClass == NodeClass::kMechanism) {
            GatherEvent ev{};
            ev.kind = GatherEventKind::kMechanism;
            ev.addr = node;
            ev.pos = sphere.center;
            ev.auxVec = basis.fwd;
            ev.threadTag = tls.threadTag;
            ws.push(ev);
        } else if (snap->fullPass && nce.isShipCandidate) {
            GatherEvent ev{};
            ev.kind = GatherEventKind::kShipSample;
            ev.addr = node;
            ev.pos = sphere.center;
            ev.threadTag = tls.threadTag;
            extractShipPrefix(nce.name, ev.name, sizeof(ev.name));
            if (ev.name[0] != '\0') {
                ws.pushBestEffort(ev);
            }
        }
        bool isOwnShipForRig = false;
        if (snap->ownShipPrefix[0] != '\0' && nce.isShipCandidate) {
            const size_t plen = std::strlen(snap->ownShipPrefix);
            isOwnShipForRig = (std::strncmp(nce.name, snap->ownShipPrefix, plen) == 0) &&
                              (nce.name[plen] == '_' || nce.name[plen] == '\0');
        }
        const bool isProtectedNode = isSpecial || isOwnShipForRig || nearCam;
        if (currentRig != 0 && (snap->fullPass || isProtectedNode)) {
            GatherEvent ev{};
            ev.kind = GatherEventKind::kRigAssoc;
            ev.addr = currentRig;
            ev.auxAddr = 0; // Do not pass per-node address as rig collectionId
            ev.rigProtected = isProtectedNode;
            ev.rigHasBounds = true;
            ev.pos = sphere.center;
            ev.radius = sphere.radius;
            ev.threadTag = tls.threadTag;
            if (isProtectedNode) {
                ws.push(ev);
            } else {
                ws.pushBestEffort(ev);
            }
        }
    }

    bool shouldCull = false;
    if (snap->sealed && snap->worldBox.valid && (!ws || !ws.isOverflowed())) {
        bool isOwnShip = false;
        if (snap->ownShipPrefix[0] != '\0' && nce.isShipCandidate) {
            const size_t plen = std::strlen(snap->ownShipPrefix);
            isOwnShip = (std::strncmp(nce.name, snap->ownShipPrefix, plen) == 0) &&
                        (nce.name[plen] == '_' || nce.name[plen] == '\0');
        }
        if (!nearCam) {
            const KeepWhy why = keepNamedCell(snap->worldBox, sphere, nce.nodeClass, isOwnShip);
            if (why == KeepWhy::kCull) {
                shouldCull = true;
                coord.addStoreCull();
            }
        }
    }

    if (sampleTime) coord.noteCallbackSampleNs(steadyNowNs() - t0);
    return shouldCull;
}

// Per-rig callback: ZERO locks, ZERO heap allocs.
bool cbRigVeto(uintptr_t rig, uintptr_t /*poseCtx*/) {
    auto& coord = globalCoordinator();
    const auto res = coord.rigTable().queryAndStep(rig);
    if (res == RigPubTable<4096, 32>::LookupResult::kVeto) {
        coord.addRigVeto();
        return true;
    }
    if (res == RigPubTable<4096, 32>::LookupResult::kMiss ||
        res == RigPubTable<4096, 32>::LookupResult::kStaleEpoch) {
        auto& tls = threadHot();
        const uint64_t stamp = coord.currentStamp();
        if (tls.lastRigAssocStamp != stamp) {
            tls.lastRigAssocStamp = stamp;
            if (auto ws = coord.passGather().beginWrite(stamp)) {
                GatherEvent ev{};
                ev.kind = GatherEventKind::kRigAssoc;
                ev.addr = rig;
                ev.rigHasBounds = false; // Presence-only: fail-open (kUnknown) until cbAfterStore observes real bounds
                ev.threadTag = tls.threadTag;
                ws.pushBestEffort(ev);
            }
        }
    }
    return false;
}

// Direct Producer-B callback: ZERO locks, ZERO heap allocs.
bool cbProducerBVeto(uintptr_t record, uintptr_t /*owner*/) {
    auto& coord = globalCoordinator();
    auto snap = coord.snapshotRing().pinThread();
    if (!snap || !snap->sealed || !snap->worldBox.valid) {
        return false;
    }
    uintptr_t node = 0;
    if (!sehReadPtr(record + kRecordNodeOffset, node, SehFaultSite::kStoreNode) || !isValidUserPtr(node)) {
        return false; // Fail-open
    }
    NodeCacheEntry nce{};
    if (!readNodeCached(coord.nodeCache(), node, static_cast<uint32_t>(snap->stamp), nce)) {
        return false; // Fail-open
    }
    WorldSphere sphere{};
    if (!readRecordSphereSeh(record, node, sphere)) {
        return false; // Fail-open
    }
    bool isOwnShip = false;
    if (snap->ownShipPrefix[0] != '\0' && nce.isShipCandidate) {
        const size_t plen = std::strlen(snap->ownShipPrefix);
        isOwnShip = (std::strncmp(nce.name, snap->ownShipPrefix, plen) == 0) &&
                    (nce.name[plen] == '_' || nce.name[plen] == '\0');
    }
    if (isNearCamera(snap->hasCamera, snap->cameraPos, sphere)) {
        return false;
    }
    if (keepNamedCell(snap->worldBox, sphere, nce.nodeClass, isOwnShip) == KeepWhy::kCull) {
        coord.addProducerVeto();
        return true;
    }
    return false;
}

void cbPadReader(uintptr_t padObj, int readerIdx, int retCode, const PadOwnerFields& fields) {
    globalCoordinator().padTable().recordReader(padObj, readerIdx, retCode, steadyNowMs(), fields);
}

#ifdef _WIN32
void winLogSink(const char* utf8Line) {
    if (!utf8Line || !*utf8Line) return;
    wchar_t wbuf[1024]{};
    const int n = MultiByteToWideChar(
        CP_UTF8, 0, utf8Line, -1, wbuf, static_cast<int>(sizeof(wbuf) / sizeof(wbuf[0])));
    if (n > 1) {
        EdpeLog(wbuf);
    } else {
        EdpeLogWriteRaw(utf8Line);
        EdpeLogWriteRaw("\r\n");
    }
}
#endif

} // namespace

// ============================================================================
// Coordinator Implementation
// ============================================================================

Coordinator::Coordinator() {
    m_rigs.reserve(256);
    m_rigPubScratch.reserve(256);
    RuntimeSnapshot initSnap{};
    initSnap.stamp = 1u;
    initSnap.rigEpoch = m_rigTable.currentEpoch();
    m_snapshots.publish(initSnap);
    m_gather.openPass(1u);
}

void Coordinator::reset() noexcept {
    m_gameTrack.reset();
    m_stickyPad = {};
    m_hangarWatch.reset();
    m_shellMotion.reset();
    m_mechLatch.reset();
    m_shipWatch.reset();
    m_rateGuard.reset();
    m_faultGuard.reset();
    m_seal = {};
    m_sun = {};
    m_camHold.reset();
    m_seenPads.clear();
    m_seenShells.clear();
    m_localCell = {};
    m_worldCell = {};
    m_lastShellXform = {};
    m_activeShellAddr = 0;
    m_cellPadAddr = 0;
    m_cellPadLocalPos = {};
    m_padMissingStreak = 0;
    m_waitingStableTicks = 0;
    m_loggedWaiting = false;
    m_loggedRateLimited = false;
    m_skipSunDraw.store(false, std::memory_order_release);
    m_skipSunShadowCascade.store(false, std::memory_order_release);
    m_rigs.clear();
}

void Coordinator::setEnabled(bool enabled) noexcept {
    m_enabled.store(enabled, std::memory_order_release);
}

bool Coordinator::isEnabled() const noexcept {
    return m_enabled.load(std::memory_order_acquire);
}

void Coordinator::setSunShadowsEnabled(bool enabled) noexcept {
    m_sunShadowsEnabled.store(enabled, std::memory_order_release);
}

bool Coordinator::isSunShadowsEnabled() const noexcept {
    return m_sunShadowsEnabled.load(std::memory_order_acquire);
}

void Coordinator::logLine(const char* line) const noexcept {
    if (m_logSink && line && *line) {
        m_logSink(line);
    }
}

void Coordinator::recordRigObservation(
    uintptr_t rigAddr, uintptr_t collectionId, const WorldSphere& sphere, const char* name,
    bool isProtected, bool hasBounds) {
    if (rigAddr == 0) return;
    const bool validSphere = hasBounds && isFinite(sphere.center) && std::isfinite(sphere.radius);
    if (hasBounds && !validSphere) return;
    RigCoordinatorEntry* found = nullptr;
    for (auto& r : m_rigs) {
        if (r.rigAddr == rigAddr) {
            found = &r;
            break;
        }
    }
    if (!found) {
        if (m_rigs.size() >= 1024u) return;
        RigCoordinatorEntry e{};
        e.rigAddr = rigAddr;
        e.collectionId = collectionId;
        m_rigs.push_back(e);
        found = &m_rigs.back();
    } else if (collectionId != 0 && found->collectionId != collectionId) {
        rigReassociate(*found, collectionId);
    }
    if (isProtected) {
        found->hasProtectedNode = true;
    }

    if (validSphere) {
        const float r = std::max(0.0f, sphere.radius);
        const Vec3 bMin{sphere.center.x - r, sphere.center.y - r, sphere.center.z - r};
        const Vec3 bMax{sphere.center.x + r, sphere.center.y + r, sphere.center.z + r};
        if (!found->hasBounds) {
            found->boundsMin = bMin;
            found->boundsMax = bMax;
            found->hasBounds = true;
        } else {
            found->boundsMin.x = std::min(found->boundsMin.x, bMin.x);
            found->boundsMin.y = std::min(found->boundsMin.y, bMin.y);
            found->boundsMin.z = std::min(found->boundsMin.z, bMin.z);
            found->boundsMax.x = std::max(found->boundsMax.x, bMax.x);
            found->boundsMax.y = std::max(found->boundsMax.y, bMax.y);
            found->boundsMax.z = std::max(found->boundsMax.z, bMax.z);
        }
    }
    if (name && *name && found->savedName[0] == '\0') {
        const size_t n = std::min(std::strlen(name), sizeof(found->savedName) - 1);
        std::memcpy(found->savedName, name, n);
        found->savedName[n] = '\0';
    }
}

void Coordinator::republishRigs(const WorldBox& box, bool sealed) {
    m_rigPubScratch.clear();
    const uint32_t epoch = m_rigTable.currentEpoch();
    for (auto& r : m_rigs) {
        if (r.hasProtectedNode) {
            r.verdict = RigVerdict::kMixed;
        } else if (!sealed || !box.valid || !r.hasBounds) {
            r.verdict = RigVerdict::kUnknown;
        } else {
            const Vec3 center = (r.boundsMin + r.boundsMax) * 0.5f;
            const float radius = length(r.boundsMax - r.boundsMin) * 0.5f;
            const WorldSphere rigSphere{center, radius};
            if (isNearCamera(m_camHold.valid, m_camHold.pos, rigSphere)) {
                r.verdict = RigVerdict::kMixed;
            } else {
                const KeepWhy why = keepNamedCell(box, rigSphere, NodeClass::kOther, false);
                r.verdict = (why == KeepWhy::kCull) ? RigVerdict::kOutside : RigVerdict::kMixed;
            }
        }
        r.epoch = epoch;
        m_rigPubScratch.push_back({r.rigAddr, r.verdict, epoch});
    }
    m_rigTable.publish(m_rigPubScratch.data(), m_rigPubScratch.size());
}

void Coordinator::stepFrame(const SyntheticFrameInput& in) {
    const bool settingOn = m_enabled.load(std::memory_order_acquire);
    const bool shadowOptOn = m_sunShadowsEnabled.load(std::memory_order_acquire);
    const bool docked = in.statusKnown && in.docked;
    const bool aboard = in.statusKnown && in.aboard;

    if (settingOn != m_prevSettingOn) {
        m_rateGuard.reset();
        if (settingOn) {
            m_faultGuard.reset();
        }
        m_prevSettingOn = settingOn;
    }

    const bool faultTripped = m_faultGuard.update(in.sehFaultsTotal, in.nowMs);
    if (m_faultGuard.trippedThisStep) {
        const auto probe = getStoreProbeSample();
        char buf[384]{};
        std::snprintf(
            buf, sizeof(buf),
            "EDPE [StationOpt]: stand-down (SEH fault storm: delta=%llu total=%llu "
            "sites[storeNode=%llu textPtr=%llu textHead=%llu textStr=%llu sphere=%llu padOwner=%llu cam=%llu] "
            "probe[v=%d a1=0x%llX a2=0x%llX a3=0x%llX a4=0x%llX a5=0x%llX node=0x%llX])",
            static_cast<unsigned long long>(m_faultGuard.lastDelta),
            static_cast<unsigned long long>(in.sehFaultsTotal),
            static_cast<unsigned long long>(getSehFaultSiteCount(SehFaultSite::kStoreNode)),
            static_cast<unsigned long long>(getSehFaultSiteCount(SehFaultSite::kNodeTextPtr)),
            static_cast<unsigned long long>(getSehFaultSiteCount(SehFaultSite::kNodeTextHead)),
            static_cast<unsigned long long>(getSehFaultSiteCount(SehFaultSite::kNodeTextStr)),
            static_cast<unsigned long long>(getSehFaultSiteCount(SehFaultSite::kRecordSphere)),
            static_cast<unsigned long long>(getSehFaultSiteCount(SehFaultSite::kPadOwner)),
            static_cast<unsigned long long>(getSehFaultSiteCount(SehFaultSite::kRenderCtxCam)),
            probe.valid ? 1 : 0,
            static_cast<unsigned long long>(probe.a1),
            static_cast<unsigned long long>(probe.a2),
            static_cast<unsigned long long>(probe.a3),
            static_cast<unsigned long long>(probe.a4),
            static_cast<unsigned long long>(probe.a5),
            static_cast<unsigned long long>(probe.node));
        logLine(buf);
    }
    const bool sealSettingOn = settingOn && !faultTripped;

    m_camHold.update(in.hasCamera, in.cameraPos);

    // 1. Update GameTrack from PadTable (r0..r3 docking-state readers)
    const OwnPadQuery padQ = m_gameTrack.update(m_padTable, docked, in.nowMs);

    // 2. Update SeenWindow for pads & shells on informative passes
    const bool informative = (in.totalRecords > 0u);
    if (informative) {
        m_seenPads.beginInformativePass();
        for (size_t i = 0; i < in.padCount; ++i) {
            if (in.pads && in.pads[i].valid) {
                m_seenPads.record(in.pads[i].addr, in.pads[i]);
            }
        }
        m_seenPads.expireOld();

        m_seenShells.beginInformativePass();
        for (size_t i = 0; i < in.shellCount; ++i) {
            if (in.shells && in.shells[i].valid) {
                m_seenShells.record(in.shells[i].addr, in.shells[i]);
            }
        }
        m_seenShells.expireOld();
    }

    PadCandidate mergedPads[32]{};
    const size_t mergedPadCount = m_seenPads.collect(mergedPads, 32);
    ShellCandidate mergedShells[32]{};
    const size_t mergedShellCount = m_seenShells.collect(mergedShells, 32);

    const Vec3 refPos = m_camHold.valid ? m_camHold.pos : Vec3{};
    const Vec3 upAxis = m_lastShellXform.valid ? m_lastShellXform.basis.up : Vec3{0.0f, 1.0f, 0.0f};

    int ownPadIdx = -1;
    if (docked) {
        ownPadIdx = pickOwnPadSticky(m_stickyPad, mergedPads, mergedPadCount, refPos, upAxis);
    } else {
        m_stickyPad = {};
        m_rateGuard.reset();
    }

    if (informative && m_seal.sealed) {
        if (ownPadIdx < 0) {
            ++m_padMissingStreak;
        } else {
            m_padMissingStreak = 0;
        }
    } else if (!m_seal.sealed) {
        m_padMissingStreak = 0;
    }

    // 3. Select matching shell and update HangarWatch (with kRearm on r1: 0 -> 1)
    int shellIdx = -1;
    if (ownPadIdx >= 0) {
        shellIdx = pickShell(mergedShells, mergedShellCount,
                             mergedPads[ownPadIdx].pos, mergedPads[ownPadIdx].size);
    }
    const uintptr_t matchedShellAddr = (shellIdx >= 0) ? mergedShells[shellIdx].addr : 0u;
    m_hangarWatch.step(docked, padQ.r1, padQ.r1Fresh, matchedShellAddr);

    bool hangarChanged = false;
    if (matchedShellAddr != 0u && m_activeShellAddr != 0u && matchedShellAddr != m_activeShellAddr) {
        hangarChanged = true;
        m_rateGuard.reset();
    }
    if (shellIdx >= 0) {
        m_activeShellAddr = matchedShellAddr;
        m_lastShellXform = mergedShells[shellIdx].xform;
        const uintptr_t curPadAddr = mergedPads[ownPadIdx].addr;
        const Vec3 dPad = mergedPads[ownPadIdx].pos - mergedShells[shellIdx].xform.pos;
        const Vec3 padLocalPos{
            dot(dPad, mergedShells[shellIdx].xform.basis.right),
            dot(dPad, mergedShells[shellIdx].xform.basis.up),
            dot(dPad, mergedShells[shellIdx].xform.basis.fwd),
        };
        const bool padChanged = (curPadAddr != m_cellPadAddr);
        const bool padShiftedWhileUnsealed =
            !m_seal.sealed && m_localCell.valid && isFinite(padLocalPos) &&
            length(padLocalPos - m_cellPadLocalPos) > 1.0f;
        if (!m_localCell.valid || hangarChanged || padChanged ||
            m_hangarWatch.rearmedThisStep || padShiftedWhileUnsealed) {
            m_localCell = localizeCell(
                mergedShells[shellIdx].xform,
                mergedPads[ownPadIdx].pos,
                mergedShells[shellIdx].rawHalfExtents,
                mergedPads[ownPadIdx].size);
            if (m_localCell.valid) {
                m_cellPadAddr = curPadAddr;
                m_cellPadLocalPos = padLocalPos;
            }
        }
        m_worldCell = worldizeCell(mergedShells[shellIdx].xform, m_localCell);
    } else if (!docked) {
        m_activeShellAddr = 0;
        m_cellPadAddr = 0;
        m_cellPadLocalPos = {};
        m_localCell = {};
        m_worldCell = {};
        m_lastShellXform = {};
    }

    // 4. ShipWatch (10 full passes for ship-prefix change)
    if (in.dominantShipPrefix && in.dominantShipPrefix[0] != '\0') {
        m_shipWatch.commitFullPass(in.dominantShipPrefix, in.dominantShipCount);
    }

    // 5. ShellMotion & MechanismLatch
    bool padMoved = false;
    if (informative && m_seal.sealed && m_lastShellXform.valid && ownPadIdx >= 0) {
        padMoved = m_shellMotion.update(m_lastShellXform, mergedPads[ownPadIdx].pos, false);
    }

    MechanismLatch::EvalResult mechEval{};
    if (m_lastShellXform.valid && in.mechanisms && in.mechanismCount > 0 && informative) {
        mechEval = m_mechLatch.evaluate(m_lastShellXform, in.mechanisms, in.mechanismCount);
        if (mechEval.justArmed) {
            logLine("EDPE [StationOpt]: mechanism release armed");
        }
    }

    // 6. Camera inside bay check
    bool cameraInBay = false;
    float camOutDist = 0.0f;
    if (m_worldCell.valid && m_camHold.valid) {
        cameraInBay = isPointInsideBox(m_worldCell, m_camHold.pos);
        camOutDist = cameraInBay ? 0.0f : distanceOutsideBox(m_worldCell, m_camHold.pos);
    }

    // 7. Seal state machine step
    m_rateGuard.refresh(in.nowMs);
    if (!m_rateGuard.blocked) {
        m_loggedRateLimited = false;
    }

    SealInput sIn{};
    sIn.settingOn = sealSettingOn;
    sIn.docked = docked;
    sIn.aboard = aboard;
    sIn.mapGuiFocus = in.mapGuiFocus;
    sIn.padInHangar = padQ.padInHangar;
    sIn.padR1 = padQ.r1Fresh ? padQ.r1 : -1;
    sIn.hasOwnPad = (ownPadIdx >= 0);
    sIn.cameraInBay = cameraInBay;
    sIn.cameraOutsideDist = camOutDist;
    sIn.validCell = m_worldCell.valid && (m_seal.sealed || informative);
    sIn.mechanismMoved = mechEval.moved;
    sIn.mechanismsReturned = mechEval.allReturned;
    sIn.padMoved = padMoved;
    sIn.hangarChanged = hangarChanged;
    sIn.originShifted = in.originShifted;
    sIn.padMissingStreak = m_padMissingStreak;
    sIn.rateLimited = m_rateGuard.blocked;
    sIn.nowMs = in.nowMs;

    const bool wasSealed = m_seal.sealed;
    if (!wasSealed && sealSettingOn && docked && aboard && !in.mapGuiFocus && padQ.padInHangar &&
        sIn.hasOwnPad && sIn.validCell &&
        !in.originShifted && !hangarChanged && !mechEval.moved && !padMoved &&
        m_padMissingStreak == 0 &&
        cameraInBay && m_seal.camInStreak + 1u == SealState::kCamEnterFrames &&
        !m_seal.shiftHold && !m_seal.waitingMechReturn && !m_rateGuard.blocked) {
        if (!m_rateGuard.recordAttempt(in.nowMs)) {
            sIn.rateLimited = true;
            if (!m_loggedRateLimited) {
                m_loggedRateLimited = true;
                logLine("EDPE [StationOpt]: guard: seal rate-limited");
            }
        }
    }

    sealStep(m_seal, sIn);

    if (in.originShifted && wasSealed) {
        logLine("EDPE [StationOpt]: origin shift");
    }
    const bool clearStaleRigs =
        !docked ||
        hangarChanged ||
        in.originShifted ||
        (m_seal.releasedThisStep && m_seal.lastReleaseReason == ReleaseReason::kPadMissing);
    if (clearStaleRigs && !m_rigs.empty()) {
        m_rigs.clear();
        m_rigTable.bumpRigEpoch();
    } else if (m_seal.shouldBumpRigEpoch) {
        m_rigTable.bumpRigEpoch();
    }
    if (m_seal.enteredSealThisStep) {
        m_loggedWaiting = false;
        m_waitingStableTicks = 0;
        if (m_lastShellXform.valid && ownPadIdx >= 0) {
            m_shellMotion.update(m_lastShellXform, mergedPads[ownPadIdx].pos, true);
        }
        if (m_lastShellXform.valid && in.mechanisms && in.mechanismCount > 0) {
            m_mechLatch.latchAtSeal(m_lastShellXform, in.mechanisms, in.mechanismCount);
        } else {
            m_mechLatch.reset();
        }
        logLine("EDPE [StationOpt]: sealed");
    } else if (m_seal.releasedThisStep) {
        m_shellMotion.reset();
        if (m_seal.lastReleaseReason == ReleaseReason::kPadMissing) {
            m_stickyPad = {};
            m_cellPadAddr = 0;
            logLine("EDPE [StationOpt]: guard: own pad missing");
        }
        char buf[128]{};
        std::snprintf(buf, sizeof(buf), "EDPE [StationOpt]: released (%s)",
                      releaseReasonName(m_seal.lastReleaseReason));
        logLine(buf);
    } else if (!m_seal.sealed && docked && aboard && !in.mapGuiFocus && sealSettingOn) {
        ++m_waitingStableTicks;
        if (m_waitingStableTicks == 8u && !m_loggedWaiting) {
            m_loggedWaiting = true;
            const auto probe = getStoreProbeSample();
            char wbuf[384]{};
            std::snprintf(
                wbuf, sizeof(wbuf),
                "EDPE [StationOpt]: waiting (pads=%zu shells=%zu cam=%d r1=%d fresh=%d recs=%u "
                "own=%d cell=%d inBay=%d rl=%d hold=%d "
                "probe[v=%d a1=0x%llX a2=0x%llX a3=0x%llX a4=0x%llX a5=0x%llX node=0x%llX])",
                mergedPadCount,
                mergedShellCount,
                m_camHold.valid ? 1 : 0,
                padQ.r1,
                padQ.r1Fresh ? 1 : 0,
                static_cast<unsigned>(in.totalRecords),
                (ownPadIdx >= 0) ? 1 : 0,
                m_worldCell.valid ? 1 : 0,
                cameraInBay ? 1 : 0,
                m_rateGuard.blocked ? 1 : 0,
                m_seal.shiftHold ? 1 : 0,
                probe.valid ? 1 : 0,
                static_cast<unsigned long long>(probe.a1),
                static_cast<unsigned long long>(probe.a2),
                static_cast<unsigned long long>(probe.a3),
                static_cast<unsigned long long>(probe.a4),
                static_cast<unsigned long long>(probe.a5),
                static_cast<unsigned long long>(probe.node));
            logLine(wbuf);
            if (probe.valid) {
                char pbuf[384]{};
                formatOneShotNodeProbe(probe, pbuf, sizeof(pbuf));
                if (pbuf[0] != '\0') {
                    logLine(pbuf);
                }
            }
        }
    } else {
        m_waitingStableTicks = 0;
        m_loggedWaiting = false;
    }

    // 8. Sun & SunShadow state machine
    sunStep(m_sun, settingOn, docked, padQ.r0, padQ.r0Fresh, in.mapGuiFocus);
    if (m_sun.changedThisStep) {
        logLine(m_sun.sunSkipped ? "EDPE [StationOpt]: sun off" : "EDPE [StationOpt]: sun on");
    }

    m_skipSunDraw.store(m_sun.sunSkipped, std::memory_order_release);
    // Skip D16 sun shadow cascade while sealed in hangar OR on foot in a sun-off
    // station concourse (outside floating-origin shiftHold). Never skips while
    // seated in an unsealed ship (elevator/launch/surface), on outpost surface (r0=0),
    // or while System/Galaxy Map / Orrery / FSS GuiFocus is active.
    const bool allowShadowSkip =
        m_sun.sunSkipped && shadowOptOn && !in.mapGuiFocus &&
        (m_seal.sealed || (docked && !aboard && !m_seal.shiftHold));
    m_skipSunShadowCascade.store(allowShadowSkip, std::memory_order_release);

    // 9. Republish rig verdicts and immutable RuntimeSnapshot
    republishRigs(m_worldCell, m_seal.sealed);

    const uint64_t nextStamp = advanceStamp();
    const bool pendingEngage = !m_seal.sealed && sealSettingOn && docked && aboard && !in.mapGuiFocus && padQ.padInHangar;
    RuntimeSnapshot nextSnap{};
    nextSnap.stamp = nextStamp;
    nextSnap.rigEpoch = m_rigTable.currentEpoch();
    nextSnap.sealed = m_seal.sealed;
    nextSnap.fullPass = PassGate::shouldRunFullPass(nextStamp, m_seal.sealed, pendingEngage);
    nextSnap.pendingEngage = pendingEngage;
    nextSnap.hasCamera = m_camHold.valid;
    nextSnap.cameraPos = m_camHold.pos;
    nextSnap.worldBox = m_worldCell;
    std::memcpy(nextSnap.ownShipPrefix, m_shipWatch.confirmedPrefix, sizeof(nextSnap.ownShipPrefix));
    m_snapshots.publish(nextSnap);

    // 10. 30-second diagnostic summary
    ++m_windowFrames;
    if (m_seal.sealed) ++m_windowSealedFrames;
    if (docked || m_seal.sealed) m_windowSawDockedOrSealed = true;
    maybeEmit30sSummary(in.nowMs);
}

void Coordinator::maybeEmit30sSummary(uint64_t nowMs) {
    if (m_summaryStartMs == 0) {
        m_summaryStartMs = nowMs;
        return;
    }
    if (nowMs < m_summaryStartMs || (nowMs - m_summaryStartMs) < 30000u) {
        return;
    }
    if (m_windowSawDockedOrSealed && m_windowFrames > 0) {
        const uint64_t curRig = m_rigVetoes.load(std::memory_order_relaxed);
        const uint64_t curProd = m_producerVetoes.load(std::memory_order_relaxed);
        const uint64_t curCull = m_storeCulls.load(std::memory_order_relaxed);
        const uint64_t curSunNot = m_sunNotIssued.load(std::memory_order_relaxed);
        const uint64_t curSunMask = m_sunMasked.load(std::memory_order_relaxed);
        const uint64_t curShSkip = m_shadowDrawsSkipped.load(std::memory_order_relaxed);
        const uint64_t curShClr = m_shadowClearsOverridden.load(std::memory_order_relaxed);
        const uint64_t cbCnt = m_cbSampleCount.load(std::memory_order_relaxed);
        const uint64_t cbAvgNs = cbCnt ? (m_cbSampleTotalNs.load(std::memory_order_relaxed) / cbCnt) : 0u;
        const double sealedPct = 100.0 * static_cast<double>(m_windowSealedFrames) /
                                 static_cast<double>(m_windowFrames);
        char line[384]{};
        std::snprintf(
            line, sizeof(line),
            "EDPE [StationOpt] 30s: sealed=%.1f%% rigVeto=%llu prodVeto=%llu cull=%llu "
            "sun(notIssued=%llu masked=%llu) shadow(skipped=%llu clears=%llu %.1f->%.1f) "
            "faults=%llu cbAvg=%lluns",
            sealedPct,
            static_cast<unsigned long long>(curRig - m_prevRigVetoes),
            static_cast<unsigned long long>(curProd - m_prevProducerVetoes),
            static_cast<unsigned long long>(curCull - m_prevStoreCulls),
            static_cast<unsigned long long>(curSunNot - m_prevSunNotIssued),
            static_cast<unsigned long long>(curSunMask - m_prevSunMasked),
            static_cast<unsigned long long>(curShSkip - m_prevShadowDrawsSkipped),
            static_cast<unsigned long long>(curShClr - m_prevShadowClearsOverridden),
            static_cast<double>(m_lastShadowOrigDepth.load(std::memory_order_relaxed)),
            static_cast<double>(m_lastShadowOccludedDepth.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(getSehFaultCount()),
            static_cast<unsigned long long>(cbAvgNs));
        logLine(line);

        m_prevRigVetoes = curRig;
        m_prevProducerVetoes = curProd;
        m_prevStoreCulls = curCull;
        m_prevSunNotIssued = curSunNot;
        m_prevSunMasked = curSunMask;
        m_prevShadowDrawsSkipped = curShSkip;
        m_prevShadowClearsOverridden = curShClr;
    }
    m_summaryStartMs = nowMs;
    m_windowFrames = 0;
    m_windowSealedFrames = 0;
    m_windowSawDockedOrSealed = false;
}

DebugStatus Coordinator::debugStatus(bool hooksInstalled) const noexcept {
    DebugStatus s{};
    s.enabled = m_enabled.load(std::memory_order_acquire);
    s.sunShadowsEnabled = m_sunShadowsEnabled.load(std::memory_order_acquire);
    s.hooksInstalled = hooksInstalled;
    s.sealed = m_seal.sealed;
    s.sunSkipped = m_sun.sunSkipped;
    s.sunShadowsActive = m_skipSunShadowCascade.load(std::memory_order_acquire);
    s.lastReason = m_seal.lastReleaseReason;
    s.ownPadAddr = m_stickyPad.stickyAddr;
    s.shellAddr = m_activeShellAddr;
    s.rigVetoes = m_rigVetoes.load(std::memory_order_relaxed);
    s.producerVetoes = m_producerVetoes.load(std::memory_order_relaxed);
    s.storeCulls = m_storeCulls.load(std::memory_order_relaxed);
    s.shadowDrawsSkipped = m_shadowDrawsSkipped.load(std::memory_order_relaxed);
    return s;
}

// ============================================================================
// Public Subsystem Functions
// ============================================================================

void initialize(bool enabled, bool sunShadowsEnabled) noexcept {
    auto& coord = globalCoordinator();
    coord.setEnabled(enabled);
    coord.setSunShadowsEnabled(sunShadowsEnabled);
#ifdef _WIN32
    coord.setLogSink(&winLogSink);
#endif
    if (g_initialized.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    HookCallbacks cb{};
    cb.afterStore = &cbAfterStore;
    cb.rigVeto = &cbRigVeto;
    cb.producerBVeto = &cbProducerBVeto;
    cb.padReader = &cbPadReader;
    if (installHooks(cb)) {
        // Keep store/rig/producer gates closed at startup until Status.json confirms docked & aboard.
        setPadGate(enabled);
        setStoreGate(false);
        setRigVetoGate(false);
        setProducerBGate(false);
    }
}

void shutdown() noexcept {
    setStoreGate(false);
    setRigVetoGate(false);
    setProducerBGate(false);
    setPadGate(false);
    uninstallHooks();
    globalCoordinator().reset();
    g_initialized.store(false, std::memory_order_release);
}

void setEnabled(bool enabled) noexcept {
    globalCoordinator().setEnabled(enabled);
    if (areHooksInstalled() && !enabled) {
        setStoreGate(false);
        setRigVetoGate(false);
        setProducerBGate(false);
        setPadGate(false);
    }
}

bool isEnabled() noexcept {
    return globalCoordinator().isEnabled();
}

void setSunShadowsEnabled(bool enabled) noexcept {
    globalCoordinator().setSunShadowsEnabled(enabled);
}

bool isSunShadowsEnabled() noexcept {
    return globalCoordinator().isSunShadowsEnabled();
}

void onPresentBoundary() noexcept {
    if (!g_initialized.load(std::memory_order_acquire)) return;
    auto& coord = globalCoordinator();
    const uint64_t stamp = coord.currentStamp();
    auto consumed = coord.passGather().closeAndConsume(stamp);

    SyntheticFrameInput in{};
    in.nowMs = steadyNowMs();
    in.sehFaultsTotal = getSehFaultCount();
#ifdef _WIN32
    const auto status = edpe::cobra_camera::getStationStatusSnapshot();
    in.docked = status.docked;
    in.aboard = status.aboard;
    in.statusKnown = status.known;
    in.mapGuiFocus = status.mapGuiFocus;
#endif

    PadCandidate pads[32]{};
    size_t padCount = 0;
    ShellCandidate shells[32]{};
    size_t shellCount = 0;
    MechanismSample mechs[MechanismLatch::kMaxSlots]{};
    size_t mechCount = 0;

    // Track most active renderCtx thread's live-captured camera origin
    bool hasBestCam = false;
    Vec3 bestCamOrigin{};
    uint32_t bestThreadHits = 0;
    struct ThreadHit { uint32_t tag; uint32_t hits; Vec3 cam; };
    ThreadHit hits[16]{};
    size_t hitCount = 0;

    ShipWatch::Candidate shipCands[ShipWatch::kMaxCandidates]{};
    size_t shipCandCount = 0;

    if (consumed.ready && !consumed.overflowed) {
        in.totalRecords = consumed.totalRecords;
        for (size_t i = 0; i < consumed.eventCount; ++i) {
            const GatherEvent& ev = consumed.events[i];
            switch (ev.kind) {
                case GatherEventKind::kPad:
                    upsertPadCandidate(
                        pads, padCount, 32u,
                        {ev.addr, ev.pos, ev.padSize, ev.padSuffix, true});
                    break;
                case GatherEventKind::kShell:
                    upsertShellCandidate(
                        shells, shellCount, 32u,
                        {ev.addr, {ev.pos, ev.basis, true}, ev.auxVec, ev.padSize, false, true});
                    break;
                case GatherEventKind::kMechanism:
                    upsertMechanismSample(
                        mechs, mechCount, MechanismLatch::kMaxSlots,
                        {ev.addr, ev.pos, ev.auxVec, true});
                    break;
                case GatherEventKind::kShipSample:
                    if (ev.name[0] != '\0' &&
                        (!coord.camHold().valid ||
                         length(ev.pos - coord.camHold().pos) <= ShipWatch::kMaxDistMeters)) {
                        bool matched = false;
                        for (size_t s = 0; s < shipCandCount; ++s) {
                            if (std::strcmp(shipCands[s].prefix, ev.name) == 0) {
                                ++shipCands[s].count;
                                matched = true;
                                break;
                            }
                        }
                        if (!matched && shipCandCount < ShipWatch::kMaxCandidates) {
                            std::memcpy(shipCands[shipCandCount].prefix, ev.name,
                                        sizeof(shipCands[shipCandCount].prefix));
                            shipCands[shipCandCount].count = 1u;
                            ++shipCandCount;
                        }
                    }
                    break;
                case GatherEventKind::kRigAssoc:
                    coord.recordRigObservation(ev.addr, ev.auxAddr, {ev.pos, ev.radius}, ev.name, ev.rigProtected, ev.rigHasBounds);
                    break;
                case GatherEventKind::kRenderCtx:
                    if (isPlausibleWorldCoord(ev.pos)) {
                        bool found = false;
                        for (size_t h = 0; h < hitCount; ++h) {
                            if (hits[h].tag == ev.threadTag) {
                                ++hits[h].hits;
                                hits[h].cam = ev.pos;
                                if (hits[h].hits > bestThreadHits) {
                                    bestThreadHits = hits[h].hits;
                                    bestCamOrigin = ev.pos;
                                    hasBestCam = true;
                                }
                                found = true;
                                break;
                            }
                        }
                        if (!found && hitCount < 16u) {
                            hits[hitCount++] = {ev.threadTag, 1u, ev.pos};
                            if (1u > bestThreadHits) {
                                bestThreadHits = 1u;
                                bestCamOrigin = ev.pos;
                                hasBestCam = true;
                            }
                        }
                    }
                    break;
                default:
                    break;
            }
        }
    } else {
        in.totalRecords = 0u;
    }

    if (hasBestCam) {
        in.hasCamera = true;
        in.cameraPos = bestCamOrigin;
        if (coord.camHold().valid && length(bestCamOrigin - coord.camHold().pos) > 20.0f) {
            in.originShifted = true;
        }
    }

    // Pick dominant ship prefix
    const char* domShip = nullptr;
    uint32_t domCount = 0;
    for (size_t s = 0; s < shipCandCount; ++s) {
        if (shipCands[s].count > domCount) {
            domCount = shipCands[s].count;
            domShip = shipCands[s].prefix;
        }
    }

    in.pads = pads;
    in.padCount = padCount;
    in.shells = shells;
    in.shellCount = shellCount;
    in.mechanisms = mechs;
    in.mechanismCount = mechCount;
    in.dominantShipPrefix = domShip;
    in.dominantShipCount = domCount;

    coord.stepFrame(in);

    // Open next pass slot for incoming worker threads
    coord.passGather().openPass(coord.currentStamp());

    // Manage 60-frame read-only concourse diagnostic burst when docked & on foot
    bool concourseBurstGate = false;
    const bool inConcourse = in.statusKnown && in.docked && !in.aboard && !in.mapGuiFocus &&
                             coord.isEnabled() && !coord.isFaultTripped();
    if (inConcourse) {
        if (g_concourseDiag.onFootSinceMs == 0u) {
            g_concourseDiag.onFootSinceMs = in.nowMs;
            g_concourseDiag.nextBurstMs = in.nowMs + 3000u;
        }
        if (g_concourseDiag.framesLeft > 0u) {
            ++g_concourseDiag.framesCaptured;
            --g_concourseDiag.framesLeft;
            if (g_concourseDiag.framesLeft == 0u) {
                g_concourseDiag.active.store(false, std::memory_order_release);
                g_concourseDiag.emitSummary(coord);
                g_concourseDiag.nextBurstMs = in.nowMs + 30000u;
            } else {
                concourseBurstGate = true;
            }
        } else if (in.nowMs >= g_concourseDiag.nextBurstMs) {
            g_concourseDiag.resetCounters();
            g_concourseDiag.framesLeft = 60u;
            g_concourseDiag.active.store(true, std::memory_order_release);
            concourseBurstGate = true;
        }
    } else {
        if (g_concourseDiag.active.load(std::memory_order_relaxed)) {
            g_concourseDiag.active.store(false, std::memory_order_release);
        }
        g_concourseDiag.onFootSinceMs = 0u;
        g_concourseDiag.nextBurstMs = 0u;
        g_concourseDiag.framesLeft = 0u;
    }

    // Synchronize hot-path hook gates with docked/aboard/sealed/fault state
    if (areHooksInstalled()) {
        const auto plan = computeHookGatePlan(
            coord.isEnabled(),
            in.statusKnown,
            in.docked,
            in.aboard,
            coord.sealState().sealed,
            coord.isFaultTripped(),
            in.mapGuiFocus);
        setStoreGate(plan.storeGate || concourseBurstGate);
        setRigVetoGate(plan.rigVetoGate);
        setProducerBGate(plan.producerBGate);
        setPadGate(plan.padGate);
    }
}

bool shouldSkipSunDraw() noexcept {
    return globalCoordinator().shouldSkipSunDraw();
}

bool shouldSkipSunShadowCascade() noexcept {
    return globalCoordinator().shouldSkipSunShadowCascade();
}

void noteSunDrawSkipped(bool masked) noexcept {
    globalCoordinator().noteSunDrawSkipped(masked);
}

void noteSunShadowClearOverride(float origDepth, float occludedDepth) noexcept {
    globalCoordinator().noteSunShadowClearOverride(origDepth, occludedDepth);
}

void noteSunShadowDrawSkipped() noexcept {
    globalCoordinator().noteSunShadowDrawSkipped();
}

DebugStatus getDebugStatus() noexcept {
    return globalCoordinator().debugStatus(areHooksInstalled());
}

bool isConcourseDiagActive() noexcept {
    return g_concourseDiag.active.load(std::memory_order_relaxed);
}

void noteConcourseShadowClear(bool isSunShadow) noexcept {
    if (isSunShadow) {
        g_concourseDiag.sunShadowClears.fetch_add(1u, std::memory_order_relaxed);
    } else {
        g_concourseDiag.localShadowClears.fetch_add(1u, std::memory_order_relaxed);
    }
}

void noteConcourseDraw(uint8_t dsvKind) noexcept {
    g_concourseDiag.totalDraws.fetch_add(1u, std::memory_order_relaxed);
    if (dsvKind == 1u) {
        g_concourseDiag.sunShadowDraws.fetch_add(1u, std::memory_order_relaxed);
    } else if (dsvKind == 2u) {
        g_concourseDiag.localShadowDraws.fetch_add(1u, std::memory_order_relaxed);
    }
}

} // namespace edpe::station_opt
