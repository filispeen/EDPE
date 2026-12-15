#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace edpe::station_opt {

// ============================================================================
// PadTable & GameTrack: Lock-free 64-object bounded-probe table for Cobra
// docking-state readers (r0..r3) + own-pad tracker.
// ============================================================================

// Cobra's r0..r3 docking-state readers return a 1-byte bool/enum in AL (upper
// 24 bits of EAX may contain caller/scratch garbage, e.g. 0x38D1B501 for true).
// Keep the raw return value for the game caller and mask to AL for state logic.
inline constexpr int normalizePadReaderRet(int rawRet) noexcept {
    return rawRet & 0xFF;
}

struct PadStateSnapshot {
    uintptr_t padObj = 0;
    int r0 = -1;
    int r1 = -1;
    int r2 = -1;
    int r3 = -1;
    uint64_t r0Ms = 0;
    uint64_t r1Ms = 0;
    uint64_t r2Ms = 0;
    uint64_t r3Ms = 0;
    uint32_t state3C8 = 0;
    uint32_t owner10 = 0;
    uint32_t owner2C = 0;
    uint8_t owner2F = 0;
    bool valid = false;
};

struct PadOwnerFields {
    uint32_t state3C8 = 0;
    uint32_t owner10 = 0;
    uint32_t owner2C = 0;
    uint8_t owner2F = 0;
    bool hasFields = false;
};

template <size_t kCapacity = 64, size_t kMaxProbe = 16>
class PadTable {
public:
    static_assert((kCapacity & (kCapacity - 1)) == 0, "kCapacity must be power of two");

    PadTable() { clear(); }

    void clear() noexcept {
        for (size_t i = 0; i < kCapacity; ++i) {
            m_slots[i].padObj.store(0u, std::memory_order_relaxed);
            m_slots[i].seq.store(0u, std::memory_order_relaxed);
            m_slots[i].r0.store(-1, std::memory_order_relaxed);
            m_slots[i].r1.store(-1, std::memory_order_relaxed);
            m_slots[i].r2.store(-1, std::memory_order_relaxed);
            m_slots[i].r3.store(-1, std::memory_order_relaxed);
            m_slots[i].r0Ms.store(0u, std::memory_order_relaxed);
            m_slots[i].r1Ms.store(0u, std::memory_order_relaxed);
            m_slots[i].r2Ms.store(0u, std::memory_order_relaxed);
            m_slots[i].r3Ms.store(0u, std::memory_order_relaxed);
            m_slots[i].state3C8.store(0u, std::memory_order_relaxed);
            m_slots[i].owner10.store(0u, std::memory_order_relaxed);
            m_slots[i].owner2C.store(0u, std::memory_order_relaxed);
            m_slots[i].owner2F.store(0u, std::memory_order_relaxed);
        }
        m_lastR0Seq.store(0u, std::memory_order_relaxed);
        m_lastR0Pad.store(0u, std::memory_order_relaxed);
        m_lastR0Ms.store(0u, std::memory_order_relaxed);
    }

    // Lock-free update from r0..r3 hook (readerIdx in 0..3).
    bool recordReader(
        uintptr_t padObj,
        int readerIdx,
        int retCode,
        uint64_t nowMs,
        const PadOwnerFields& fields) noexcept {
        if (padObj == 0 || readerIdx < 0 || readerIdx > 3) return false;

        if (readerIdx == 0) {
            uint32_t sVal = m_lastR0Seq.load(std::memory_order_relaxed);
            for (int r = 0; r < 16; ++r) {
                if (sVal & 1u) {
                    sVal = m_lastR0Seq.load(std::memory_order_relaxed);
                    continue;
                }
                if (m_lastR0Seq.compare_exchange_weak(
                        sVal, sVal + 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                    std::atomic_thread_fence(std::memory_order_release);
                    m_lastR0Pad.store(padObj, std::memory_order_relaxed);
                    m_lastR0Ms.store(nowMs, std::memory_order_relaxed);
                    m_lastR0Seq.store(sVal + 2u, std::memory_order_release);
                    break;
                }
            }
        }

        const size_t start = hashAddr(padObj) & (kCapacity - 1);
        for (size_t p = 0; p < kMaxProbe; ++p) {
            Slot& slot = m_slots[(start + p) & (kCapacity - 1)];
            uintptr_t key = slot.padObj.load(std::memory_order_acquire);
            if (key == 0) {
                uintptr_t expected = 0;
                if (slot.padObj.compare_exchange_strong(
                        expected, padObj, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    key = padObj;
                } else {
                    key = expected;
                }
            }
            if (key != padObj) continue;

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

            switch (readerIdx) {
                case 0:
                    slot.r0.store(retCode, std::memory_order_relaxed);
                    slot.r0Ms.store(nowMs, std::memory_order_relaxed);
                    break;
                case 1:
                    slot.r1.store(retCode, std::memory_order_relaxed);
                    slot.r1Ms.store(nowMs, std::memory_order_relaxed);
                    break;
                case 2:
                    slot.r2.store(retCode, std::memory_order_relaxed);
                    slot.r2Ms.store(nowMs, std::memory_order_relaxed);
                    break;
                case 3:
                    slot.r3.store(retCode, std::memory_order_relaxed);
                    slot.r3Ms.store(nowMs, std::memory_order_relaxed);
                    break;
                default:
                    break;
            }
            if (fields.hasFields) {
                slot.state3C8.store(fields.state3C8, std::memory_order_relaxed);
                slot.owner10.store(fields.owner10, std::memory_order_relaxed);
                slot.owner2C.store(fields.owner2C, std::memory_order_relaxed);
                slot.owner2F.store(fields.owner2F, std::memory_order_relaxed);
            }
            slot.seq.store(seqVal + 2u, std::memory_order_release);
            return true;
        }
        return false;
    }

    bool lookup(uintptr_t padObj, PadStateSnapshot& out) const noexcept {
        out = {};
        if (padObj == 0) return false;
        const size_t start = hashAddr(padObj) & (kCapacity - 1);
        for (size_t p = 0; p < kMaxProbe; ++p) {
            const Slot& slot = m_slots[(start + p) & (kCapacity - 1)];
            const uintptr_t key = slot.padObj.load(std::memory_order_acquire);
            if (key == 0) return false;
            if (key != padObj) continue;

            for (int attempt = 0; attempt < 4; ++attempt) {
                const uint32_t s1 = slot.seq.load(std::memory_order_acquire);
                if (s1 & 1u) continue;

                PadStateSnapshot tmp{};
                tmp.padObj = padObj;
                tmp.r0 = slot.r0.load(std::memory_order_relaxed);
                tmp.r1 = slot.r1.load(std::memory_order_relaxed);
                tmp.r2 = slot.r2.load(std::memory_order_relaxed);
                tmp.r3 = slot.r3.load(std::memory_order_relaxed);
                tmp.r0Ms = slot.r0Ms.load(std::memory_order_relaxed);
                tmp.r1Ms = slot.r1Ms.load(std::memory_order_relaxed);
                tmp.r2Ms = slot.r2Ms.load(std::memory_order_relaxed);
                tmp.r3Ms = slot.r3Ms.load(std::memory_order_relaxed);
                tmp.state3C8 = slot.state3C8.load(std::memory_order_relaxed);
                tmp.owner10 = slot.owner10.load(std::memory_order_relaxed);
                tmp.owner2C = slot.owner2C.load(std::memory_order_relaxed);
                tmp.owner2F = slot.owner2F.load(std::memory_order_relaxed);

                std::atomic_thread_fence(std::memory_order_acquire);
                const uint32_t s2 = slot.seq.load(std::memory_order_relaxed);
                if (s1 == s2 && s1 != 0u) {
                    tmp.valid = true;
                    out = tmp;
                    return true;
                }
            }
            return false;
        }
        return false;
    }

    bool readLastR0(uintptr_t& outPad, uint64_t& outMs) const noexcept {
        for (int attempt = 0; attempt < 4; ++attempt) {
            const uint32_t s1 = m_lastR0Seq.load(std::memory_order_acquire);
            if (s1 & 1u) continue;
            const uintptr_t p = m_lastR0Pad.load(std::memory_order_relaxed);
            const uint64_t ms = m_lastR0Ms.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (m_lastR0Seq.load(std::memory_order_relaxed) == s1 && s1 != 0u) {
                outPad = p;
                outMs = ms;
                return true;
            }
        }
        return false;
    }

    uintptr_t lastR0Pad() const noexcept {
        uintptr_t p = 0; uint64_t ms = 0;
        return readLastR0(p, ms) ? p : 0u;
    }

    uint64_t lastR0Ms() const noexcept {
        uintptr_t p = 0; uint64_t ms = 0;
        return readLastR0(p, ms) ? ms : 0u;
    }

private:
    struct Slot {
        std::atomic<uintptr_t> padObj{0u};
        std::atomic<uint32_t> seq{0u};
        std::atomic<int> r0{-1};
        std::atomic<int> r1{-1};
        std::atomic<int> r2{-1};
        std::atomic<int> r3{-1};
        std::atomic<uint64_t> r0Ms{0u};
        std::atomic<uint64_t> r1Ms{0u};
        std::atomic<uint64_t> r2Ms{0u};
        std::atomic<uint64_t> r3Ms{0u};
        std::atomic<uint32_t> state3C8{0u};
        std::atomic<uint32_t> owner10{0u};
        std::atomic<uint32_t> owner2C{0u};
        std::atomic<uint8_t> owner2F{0u};
    };

    static size_t hashAddr(uintptr_t a) noexcept {
        uint64_t x = static_cast<uint64_t>(a);
        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdull;
        x ^= x >> 33;
        return static_cast<size_t>(x);
    }

    std::array<Slot, kCapacity> m_slots{};
    std::atomic<uint32_t> m_lastR0Seq{0u};
    std::atomic<uintptr_t> m_lastR0Pad{0u};
    std::atomic<uint64_t> m_lastR0Ms{0u};
};

// ============================================================================
// GameTrack: Tracks the user's own pad object (most recent pad receiving r0
// in the current docking session) and evaluates freshness within 1000 ms.
// ============================================================================

struct OwnPadQuery {
    bool hasOwnPad = false;
    uintptr_t padObj = 0;
    int r0 = -1;
    bool r0Fresh = false;
    int r1 = -1;
    bool r1Fresh = false;
    bool padInHangar = false;
};

struct GameTrack {
    static constexpr uint64_t kFreshnessMs = 1000;

    uintptr_t ownPadObj = 0;
    bool wasDocked = false;

    void reset() noexcept {
        ownPadObj = 0;
        wasDocked = false;
    }

    OwnPadQuery update(const PadTable<>& table, bool docked, uint64_t nowMs) noexcept {
        OwnPadQuery q{};
        if (!docked) {
            ownPadObj = 0;
            wasDocked = false;
            return q;
        }
        uintptr_t latestR0 = 0;
        uint64_t latestR0Ms = 0;
        if (table.readLastR0(latestR0, latestR0Ms) &&
            latestR0 != 0 && nowMs >= latestR0Ms && (nowMs - latestR0Ms) <= kFreshnessMs) {
            ownPadObj = latestR0;
        }
        wasDocked = true;

        if (ownPadObj == 0) return q;

        PadStateSnapshot snap{};
        if (!table.lookup(ownPadObj, snap) || !snap.valid) return q;

        q.hasOwnPad = true;
        q.padObj = ownPadObj;
        q.r0 = snap.r0;
        q.r0Fresh = (snap.r0 >= 0) && (nowMs >= snap.r0Ms) && ((nowMs - snap.r0Ms) <= kFreshnessMs);
        q.r1 = snap.r1;
        q.r1Fresh = (snap.r1 >= 0) && (nowMs >= snap.r1Ms) && ((nowMs - snap.r1Ms) <= kFreshnessMs);
        q.padInHangar = q.r1Fresh && (q.r1 == 1);
        return q;
    }
};

} // namespace edpe::station_opt
