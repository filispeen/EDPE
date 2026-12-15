#pragma once

#include "station_opt_core.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

namespace edpe::station_opt {

// ============================================================================
// SnapshotRing: 40-slot immutable snapshot ring with 32 per-thread hazard cells
// and atomic refcount fallback for >32 concurrent threads. Zero locks.
// ============================================================================

template <typename T, size_t kSlots = 40, size_t kMaxThreads = 32>
class SnapshotRing {
public:
    static constexpr uint32_t kInvalidSlot = 0xFFFFFFFFu;

    struct PinGuard {
        const T* ptr = nullptr;
        SnapshotRing* ring = nullptr;
        uint32_t hazardIndex = kInvalidSlot;
        uint32_t fallbackSlot = kInvalidSlot;

        PinGuard() = default;
        ~PinGuard() { release(); }

        PinGuard(const PinGuard&) = delete;
        PinGuard& operator=(const PinGuard&) = delete;

        PinGuard(PinGuard&& other) noexcept
            : ptr(other.ptr),
              ring(other.ring),
              hazardIndex(other.hazardIndex),
              fallbackSlot(other.fallbackSlot) {
            other.ptr = nullptr;
            other.ring = nullptr;
            other.hazardIndex = kInvalidSlot;
            other.fallbackSlot = kInvalidSlot;
        }

        void release() noexcept {
            if (!ring) return;
            if (hazardIndex != kInvalidSlot) {
                ring->m_hazards->cells[hazardIndex].slot.store(kInvalidSlot, std::memory_order_release);
            } else if (fallbackSlot != kInvalidSlot) {
                ring->m_slots[fallbackSlot].fallbackRefs.fetch_sub(1u, std::memory_order_release);
            }
            ptr = nullptr;
            ring = nullptr;
            hazardIndex = kInvalidSlot;
            fallbackSlot = kInvalidSlot;
        }

        const T* get() const noexcept { return ptr; }
        const T& operator*() const noexcept { return *ptr; }
        const T* operator->() const noexcept { return ptr; }
        explicit operator bool() const noexcept { return ptr != nullptr; }
    };

    SnapshotRing() {
        for (size_t i = 0; i < kSlots; ++i) {
            m_slots[i].fallbackRefs.store(0u, std::memory_order_relaxed);
        }
        m_hazards = std::make_shared<HazardTable>();
        m_hazards->instanceId = nextInstanceId();
        for (size_t i = 0; i < kMaxThreads; ++i) {
            m_hazards->cells[i].claimed.store(false, std::memory_order_relaxed);
            m_hazards->cells[i].slot.store(kInvalidSlot, std::memory_order_relaxed);
        }
        m_activeIdx.store(0u, std::memory_order_relaxed);
    }

    // Lock-free thread-local hazard pin. Safe from any number of reader threads.
    PinGuard pinThread() noexcept {
        PinGuard g{};
        g.ring = this;

        const uint32_t hIdx = acquireThreadHazardSlot();
        if (hIdx != kInvalidSlot &&
            m_hazards->cells[hIdx].slot.load(std::memory_order_relaxed) == kInvalidSlot) {
            g.hazardIndex = hIdx;
            for (;;) {
                const uint32_t idx = m_activeIdx.load(std::memory_order_acquire);
                m_hazards->cells[hIdx].slot.store(idx, std::memory_order_seq_cst);
                if (m_activeIdx.load(std::memory_order_seq_cst) == idx) {
                    g.ptr = &m_slots[idx].data;
                    return g;
                }
            }
        }

        // Fallback path for threads beyond kMaxThreads
        for (;;) {
            const uint32_t idx = m_activeIdx.load(std::memory_order_acquire);
            m_slots[idx].fallbackRefs.fetch_add(1u, std::memory_order_seq_cst);
            if (m_activeIdx.load(std::memory_order_seq_cst) == idx) {
                g.fallbackSlot = idx;
                g.ptr = &m_slots[idx].data;
                return g;
            }
            m_slots[idx].fallbackRefs.fetch_sub(1u, std::memory_order_release);
        }
    }

    // Single-writer publish (called on Present boundary). Returns true on success.
    bool publish(const T& next) noexcept {
        const uint32_t cur = m_activeIdx.load(std::memory_order_relaxed);
        for (size_t step = 1; step < kSlots; ++step) {
            const uint32_t cand = static_cast<uint32_t>((cur + step) % kSlots);
            if (!isSlotPinned(cand)) {
                m_slots[cand].data = next;
                m_activeIdx.store(cand, std::memory_order_seq_cst);
                return true;
            }
        }
        return false;
    }

    const T& latestUnsafe() const noexcept {
        return m_slots[m_activeIdx.load(std::memory_order_acquire)].data;
    }

private:
    struct alignas(64) Slot {
        T data{};
        std::atomic<uint32_t> fallbackRefs{0u};
    };

    struct alignas(64) HazardCell {
        std::atomic<bool> claimed{false};
        std::atomic<uint32_t> slot{kInvalidSlot};
    };

    struct HazardTable {
        uint64_t instanceId = 0;
        std::array<HazardCell, kMaxThreads> cells{};
    };

    static uint64_t nextInstanceId() noexcept {
        static std::atomic<uint64_t> s_id{1u};
        return s_id.fetch_add(1u, std::memory_order_relaxed);
    }

    bool isSlotPinned(uint32_t idx) const noexcept {
        if (m_slots[idx].fallbackRefs.load(std::memory_order_seq_cst) != 0u) {
            return true;
        }
        for (size_t i = 0; i < kMaxThreads; ++i) {
            if (m_hazards->cells[i].slot.load(std::memory_order_seq_cst) == idx) {
                return true;
            }
        }
        return false;
    }

    uint32_t acquireThreadHazardSlot() noexcept {
        struct ThreadReg {
            uint64_t instanceId = 0;
            std::weak_ptr<HazardTable> tableWeak{};
            uint32_t slot = kInvalidSlot;
            ~ThreadReg() {
                if (slot != kInvalidSlot) {
                    if (auto tbl = tableWeak.lock()) {
                        tbl->cells[slot].slot.store(kInvalidSlot, std::memory_order_release);
                        tbl->cells[slot].claimed.store(false, std::memory_order_release);
                    }
                }
            }
        };
        thread_local ThreadReg tls;
        if (tls.instanceId == m_hazards->instanceId && tls.slot != kInvalidSlot) {
            return tls.slot;
        }
        if (tls.instanceId != 0 && !tls.tableWeak.expired()) {
            // Another live SnapshotRing owns this thread's TLS cell; use fallback refcount.
            return kInvalidSlot;
        }
        for (uint32_t i = 0; i < kMaxThreads; ++i) {
            bool expected = false;
            if (m_hazards->cells[i].claimed.compare_exchange_strong(
                    expected, true, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                tls.instanceId = m_hazards->instanceId;
                tls.tableWeak = m_hazards;
                tls.slot = i;
                return i;
            }
        }
        return kInvalidSlot;
    }

    std::array<Slot, kSlots> m_slots{};
    std::shared_ptr<HazardTable> m_hazards{};
    std::atomic<uint32_t> m_activeIdx{0u};
};

// ============================================================================
// NodeCache: Lock-free bounded-probe (32 steps) cache with per-slot seqlock
// for 63-char names (8x atomic<uint64_t>), flags, generation, and node reuse validator.
// ============================================================================

struct NodeCacheEntry {
    char name[64]{};
    NodeClass nodeClass = NodeClass::kUnknown;
    PadSize padSize = PadSize::kNone;
    char padSuffix = '\0';
    bool isMechanism = false;
    bool isHangarDetail = false;
    bool isShipCandidate = false;
    uint32_t generation = 0;
    uintptr_t textPtr = 0;
    uint64_t textHead0 = 0;
    uint64_t textHead1 = 0;
};

template <size_t kCapacity = 4096, size_t kMaxProbe = 32>
class NodeCache {
public:
    static_assert((kCapacity & (kCapacity - 1)) == 0, "kCapacity must be power of two");

    static constexpr uint32_t kFlagMechanism    = 1u << 0;
    static constexpr uint32_t kFlagHangarDetail = 1u << 1;
    static constexpr uint32_t kFlagShipCand     = 1u << 2;

    NodeCache() { clear(); }

    void clear() noexcept {
        for (size_t i = 0; i < kCapacity; ++i) {
            m_slots[i].nodeAddr.store(0u, std::memory_order_relaxed);
            m_slots[i].seq.store(0u, std::memory_order_relaxed);
        }
    }

    // Lock-free read under seqlock. Validates nodeAddr, textPtr, and first 16 bytes of text
    // to detect Cobra node reuse without false hits. Returns false on miss or contention.
    bool lookup(
        uintptr_t nodeAddr,
        uintptr_t textPtr,
        uint64_t textHead0,
        uint64_t textHead1,
        NodeCacheEntry& out) const noexcept {
        if (nodeAddr == 0) return false;
        const size_t start = hashAddr(nodeAddr) & (kCapacity - 1);
        for (size_t p = 0; p < kMaxProbe; ++p) {
            const Slot& slot = m_slots[(start + p) & (kCapacity - 1)];
            const uintptr_t key = slot.nodeAddr.load(std::memory_order_acquire);
            if (key == 0) return false;
            if (key != nodeAddr) continue;

            for (int attempt = 0; attempt < 4; ++attempt) {
                const uint32_t s1 = slot.seq.load(std::memory_order_acquire);
                if (s1 & 1u) continue; // write in progress

                uint64_t words[8]{};
                for (size_t w = 0; w < 8; ++w) {
                    words[w] = slot.nameWords[w].load(std::memory_order_relaxed);
                }
                const uint32_t meta = slot.meta.load(std::memory_order_relaxed);
                const uint32_t gen = slot.generation.load(std::memory_order_relaxed);
                const uintptr_t tPtr = slot.textPtr.load(std::memory_order_relaxed);
                const uint64_t h0 = slot.textHead[0].load(std::memory_order_relaxed);
                const uint64_t h1 = slot.textHead[1].load(std::memory_order_relaxed);

                std::atomic_thread_fence(std::memory_order_acquire);
                const uint32_t s2 = slot.seq.load(std::memory_order_relaxed);
                if (s1 == s2 && s1 != 0u) {
                    if (tPtr != textPtr || h0 != textHead0 || h1 != textHead1) {
                        return false; // Node was reused for different string
                    }
                    std::memcpy(out.name, words, sizeof(out.name));
                    out.name[63] = '\0';
                    unpackMeta(meta, out);
                    out.generation = gen;
                    out.textPtr = tPtr;
                    out.textHead0 = h0;
                    out.textHead1 = h1;
                    return true;
                }
            }
            return false;
        }
        return false;
    }

    // Lock-free upsert using per-slot CAS seqlock (safe for concurrent writers).
    // Returns false if probe window is full (overflow = uncached miss).
    bool upsert(uintptr_t nodeAddr, const NodeCacheEntry& entry) noexcept {
        if (nodeAddr == 0) return false;
        const size_t start = hashAddr(nodeAddr) & (kCapacity - 1);
        for (size_t p = 0; p < kMaxProbe; ++p) {
            Slot& slot = m_slots[(start + p) & (kCapacity - 1)];
            uintptr_t key = slot.nodeAddr.load(std::memory_order_acquire);
            if (key == 0) {
                uintptr_t expected = 0;
                if (slot.nodeAddr.compare_exchange_strong(
                        expected, nodeAddr, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    key = nodeAddr;
                } else {
                    key = expected;
                }
            }
            if (key != nodeAddr) continue;

            // Acquire writer odd-version via CAS on seq (bounded retries to stay lock-free).
            uint32_t seqVal = slot.seq.load(std::memory_order_relaxed);
            bool acquired = false;
            for (int r = 0; r < 16; ++r) {
                if (seqVal & 1u) {
                    seqVal = slot.seq.load(std::memory_order_relaxed);
                    continue;
                }
                if (slot.seq.compare_exchange_weak(
                        seqVal, seqVal + 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                    acquired = true;
                    break;
                }
            }
            if (!acquired) return false;
            std::atomic_thread_fence(std::memory_order_release);

            uint64_t words[8]{};
            char cleanName[64]{};
            std::memcpy(cleanName, entry.name, 63);
            cleanName[63] = '\0';
            std::memcpy(words, cleanName, sizeof(words));
            for (size_t w = 0; w < 8; ++w) {
                slot.nameWords[w].store(words[w], std::memory_order_relaxed);
            }
            slot.meta.store(packMeta(entry), std::memory_order_relaxed);
            slot.generation.store(entry.generation, std::memory_order_relaxed);
            slot.textPtr.store(entry.textPtr, std::memory_order_relaxed);
            slot.textHead[0].store(entry.textHead0, std::memory_order_relaxed);
            slot.textHead[1].store(entry.textHead1, std::memory_order_relaxed);

            slot.seq.store(seqVal + 2u, std::memory_order_release);
            return true;
        }
        return false;
    }

private:
    struct Slot {
        std::atomic<uintptr_t> nodeAddr{0u};
        std::atomic<uint32_t> seq{0u};
        std::atomic<uint32_t> meta{0u};
        std::atomic<uint32_t> generation{0u};
        std::atomic<uintptr_t> textPtr{0u};
        std::atomic<uint64_t> textHead[2]{};
        std::atomic<uint64_t> nameWords[8]{};
    };

    static size_t hashAddr(uintptr_t a) noexcept {
        uint64_t x = static_cast<uint64_t>(a);
        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdull;
        x ^= x >> 33;
        x *= 0xc4ceb9fe1a85ec53ull;
        x ^= x >> 33;
        return static_cast<size_t>(x);
    }

    static uint32_t packMeta(const NodeCacheEntry& e) noexcept {
        uint32_t m = static_cast<uint32_t>(e.nodeClass) & 0xFFu;
        m |= (static_cast<uint32_t>(e.padSize) & 0x0Fu) << 8;
        m |= (static_cast<uint32_t>(static_cast<uint8_t>(e.padSuffix)) & 0xFFu) << 12;
        uint32_t flags = 0;
        if (e.isMechanism) flags |= kFlagMechanism;
        if (e.isHangarDetail) flags |= kFlagHangarDetail;
        if (e.isShipCandidate) flags |= kFlagShipCand;
        m |= (flags & 0xFFu) << 20;
        return m;
    }

    static void unpackMeta(uint32_t m, NodeCacheEntry& e) noexcept {
        e.nodeClass = static_cast<NodeClass>(m & 0xFFu);
        e.padSize = static_cast<PadSize>((m >> 8) & 0x0Fu);
        e.padSuffix = static_cast<char>((m >> 12) & 0xFFu);
        const uint32_t flags = (m >> 20) & 0xFFu;
        e.isMechanism = (flags & kFlagMechanism) != 0u;
        e.isHangarDetail = (flags & kFlagHangarDetail) != 0u;
        e.isShipCandidate = (flags & kFlagShipCand) != 0u;
    }

    std::array<Slot, kCapacity> m_slots{};
};

// ============================================================================
// RigPubTable: Double-buffered lock-free rig verdict table with epoch,
// veto-streak carryover (kRigRefreshN = 30), and rigReassociate.
// ============================================================================

enum class RigVerdict : uint8_t {
    kUnknown = 0,
    kMixed = 1,
    kOutside = 2,
};

struct RigCoordinatorEntry {
    uintptr_t rigAddr = 0;
    uintptr_t collectionId = 0;
    RigVerdict verdict = RigVerdict::kUnknown;
    uint32_t epoch = 0;
    bool hasBounds = false;
    bool hasProtectedNode = false;
    Vec3 boundsMin{};
    Vec3 boundsMax{};
    char savedName[64]{};
};

inline void rigReassociate(RigCoordinatorEntry& entry, uintptr_t newCollectionId) noexcept {
    if (entry.collectionId == newCollectionId) return;
    entry.collectionId = newCollectionId;
    entry.verdict = RigVerdict::kUnknown;
    entry.hasBounds = false;
    entry.hasProtectedNode = false;
    entry.boundsMin = {};
    entry.boundsMax = {};
    entry.savedName[0] = '\0';
}

template <size_t kCapacity = 4096, size_t kMaxProbe = 32>
class RigPubTable {
public:
    static_assert((kCapacity & (kCapacity - 1)) == 0, "kCapacity must be power of two");
    static constexpr uint32_t kRigRefreshN = 30;

    enum class LookupResult : uint8_t {
        kMiss = 0,
        kStaleEpoch = 1,
        kAllow = 2,
        kVeto = 3,
        kRefreshPass = 4, // 31st call after 30 vetoes -> let through to refresh bounds
    };

    struct PubRecord {
        uintptr_t rigAddr = 0;
        RigVerdict verdict = RigVerdict::kUnknown;
        uint32_t epoch = 0;
    };

    RigPubTable() {
        clearTable(m_tables[0]);
        clearTable(m_tables[1]);
        m_activeBuf.store(0u, std::memory_order_relaxed);
        m_epoch.store(1u, std::memory_order_relaxed);
    }

    uint32_t currentEpoch() const noexcept {
        return m_epoch.load(std::memory_order_acquire);
    }

    uint32_t bumpRigEpoch() noexcept {
        return m_epoch.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    }

    // Lock-free hot-path query from rigVeto hook (atomic slots + table seqlock = zero UB).
    LookupResult queryAndStep(uintptr_t rigAddr) const noexcept {
        if (rigAddr == 0) return LookupResult::kMiss;
        const uint32_t bufIdx = m_activeBuf.load(std::memory_order_acquire);
        const uint32_t curEpoch = m_epoch.load(std::memory_order_acquire);
        const Table& tbl = m_tables[bufIdx];

        const uint32_t seq1 = tbl.seq.load(std::memory_order_acquire);
        if (seq1 & 1u) return LookupResult::kMiss; // back-buffer rewrite in progress

        const size_t start = hashAddr(rigAddr) & (kCapacity - 1);
        for (size_t p = 0; p < kMaxProbe; ++p) {
            const Slot& s = tbl.slots[(start + p) & (kCapacity - 1)];
            const uintptr_t key = s.rigAddr.load(std::memory_order_relaxed);
            if (key == 0) {
                std::atomic_thread_fence(std::memory_order_acquire);
                return LookupResult::kMiss;
            }
            if (key != rigAddr) continue;

            const uint32_t ep = s.epoch.load(std::memory_order_relaxed);
            const auto v = static_cast<RigVerdict>(s.verdict.load(std::memory_order_relaxed));
            std::atomic_thread_fence(std::memory_order_acquire);
            if (tbl.seq.load(std::memory_order_relaxed) != seq1) {
                return LookupResult::kMiss; // table recycled concurrently; fail-open
            }
            if (ep < curEpoch) return LookupResult::kStaleEpoch;
            if (v != RigVerdict::kOutside) return LookupResult::kAllow;

            const uint32_t prev = s.vetoStreak.fetch_add(1u, std::memory_order_relaxed);
            if ((prev % (kRigRefreshN + 1u)) == kRigRefreshN) {
                return LookupResult::kRefreshPass;
            }
            return LookupResult::kVeto;
        }
        return LookupResult::kMiss;
    }

    // Single-writer publish into back buffer, carrying over vetoStreak for matching
    // (rigAddr, epoch, kOutside) entries, then flipping activeBuf atomically.
    void publish(const PubRecord* records, size_t count) noexcept {
        const uint32_t oldBufIdx = m_activeBuf.load(std::memory_order_relaxed);
        const uint32_t newBufIdx = 1u - oldBufIdx;
        const Table& oldTbl = m_tables[oldBufIdx];
        Table& newTbl = m_tables[newBufIdx];

        const uint32_t sVal = newTbl.seq.load(std::memory_order_relaxed);
        newTbl.seq.store(sVal + 1u, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_release);

        clearTable(newTbl);

        for (size_t i = 0; i < count; ++i) {
            const PubRecord& rec = records[i];
            if (rec.rigAddr == 0) continue;
            const size_t start = hashAddr(rec.rigAddr) & (kCapacity - 1);
            for (size_t p = 0; p < kMaxProbe; ++p) {
                Slot& dst = newTbl.slots[(start + p) & (kCapacity - 1)];
                const uintptr_t curKey = dst.rigAddr.load(std::memory_order_relaxed);
                if (curKey == 0 || curKey == rec.rigAddr) {
                    dst.rigAddr.store(rec.rigAddr, std::memory_order_relaxed);
                    dst.verdict.store(static_cast<uint8_t>(rec.verdict), std::memory_order_relaxed);
                    dst.epoch.store(rec.epoch, std::memory_order_relaxed);
                    uint32_t carried = 0u;
                    if (rec.verdict == RigVerdict::kOutside) {
                        carried = findOldStreak(oldTbl, rec.rigAddr, rec.epoch);
                    }
                    dst.vetoStreak.store(carried, std::memory_order_relaxed);
                    break;
                }
            }
        }
        newTbl.seq.store(sVal + 2u, std::memory_order_release);
        m_activeBuf.store(newBufIdx, std::memory_order_release);
    }

private:
    struct Slot {
        std::atomic<uintptr_t> rigAddr{0u};
        std::atomic<uint8_t> verdict{0u};
        std::atomic<uint32_t> epoch{0u};
        mutable std::atomic<uint32_t> vetoStreak{0u};
    };

    struct Table {
        std::atomic<uint32_t> seq{0u};
        std::array<Slot, kCapacity> slots{};
    };

    static void clearTable(Table& t) noexcept {
        for (size_t i = 0; i < kCapacity; ++i) {
            t.slots[i].rigAddr.store(0u, std::memory_order_relaxed);
            t.slots[i].verdict.store(static_cast<uint8_t>(RigVerdict::kUnknown), std::memory_order_relaxed);
            t.slots[i].epoch.store(0u, std::memory_order_relaxed);
            t.slots[i].vetoStreak.store(0u, std::memory_order_relaxed);
        }
    }

    static uint32_t findOldStreak(const Table& oldTbl, uintptr_t rigAddr, uint32_t epoch) noexcept {
        const size_t start = hashAddr(rigAddr) & (kCapacity - 1);
        for (size_t p = 0; p < kMaxProbe; ++p) {
            const Slot& s = oldTbl.slots[(start + p) & (kCapacity - 1)];
            const uintptr_t key = s.rigAddr.load(std::memory_order_relaxed);
            if (key == 0) return 0u;
            if (key == rigAddr) {
                if (s.epoch.load(std::memory_order_relaxed) == epoch &&
                    static_cast<RigVerdict>(s.verdict.load(std::memory_order_relaxed)) == RigVerdict::kOutside) {
                    return s.vetoStreak.load(std::memory_order_relaxed);
                }
                return 0u;
            }
        }
        return 0u;
    }

    static size_t hashAddr(uintptr_t a) noexcept {
        uint64_t x = static_cast<uint64_t>(a);
        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdull;
        x ^= x >> 33;
        return static_cast<size_t>(x);
    }

    Table m_tables[2]{};
    std::atomic<uint32_t> m_activeBuf{0u};
    std::atomic<uint32_t> m_epoch{1u};
};

} // namespace edpe::station_opt
