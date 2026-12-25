#pragma once

#include "station_opt_core.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace edpe::station_opt {

enum class GatherEventKind : uint8_t {
    kNone = 0,
    kPad = 1,
    kShell = 2,
    kMechanism = 3,
    kHangarDetail = 4,
    kShipSample = 5,
    kRigAssoc = 6,
    kRenderCtx = 7,
};

struct GatherEvent {
    GatherEventKind kind = GatherEventKind::kNone;
    PadSize padSize = PadSize::kNone;
    char padSuffix = '\0';
    bool rigProtected = false;
    bool rigHasBounds = false;
    uintptr_t addr = 0;
    uintptr_t auxAddr = 0; // e.g., rigAddr or renderCtx or collectionId
    Vec3 pos{};
    Vec3 auxVec{}; // e.g., halfExtents or forward axis
    Basis3 basis{};
    float radius = 0.0f;
    uint32_t threadTag = 0;
    char name[32]{};
};

// ============================================================================
// PassGather: 3-pass lock-free ring keyed by frameStamp with active-writer
// counting. A pass is consumed on Present only when activeWriters == 0.
// ============================================================================

template <size_t kNumPasses = 3, size_t kMaxEvents = 2048>
class PassGather {
public:
    static_assert(kNumPasses >= 2, "PassGather requires at least 2 pass slots");

    struct PassSlot {
        std::atomic<uint64_t> stamp{0u};
        std::atomic<uint32_t> activeWriters{0u};
        std::atomic<uint32_t> writeCursor{0u};
        std::atomic<uint32_t> recordCount{0u};
        std::atomic<bool> overflowed{false};
        std::atomic<bool> closed{true};
        std::array<GatherEvent, kMaxEvents> events{};
    };

    PassGather() {
        for (size_t i = 0; i < kNumPasses; ++i) {
            m_slots[i].stamp.store(0u, std::memory_order_relaxed);
            m_slots[i].activeWriters.store(0u, std::memory_order_relaxed);
            m_slots[i].writeCursor.store(0u, std::memory_order_relaxed);
            m_slots[i].recordCount.store(0u, std::memory_order_relaxed);
            m_slots[i].overflowed.store(false, std::memory_order_relaxed);
            m_slots[i].closed.store(true, std::memory_order_relaxed);
        }
    }

    // Opens a fresh pass slot for `newStamp` on Present boundary.
    // Returns false if the target slot still has active writers.
    bool openPass(uint64_t newStamp) noexcept {
        PassSlot& slot = m_slots[newStamp % kNumPasses];
        slot.closed.store(true, std::memory_order_seq_cst);
        if (slot.activeWriters.load(std::memory_order_seq_cst) != 0u) {
            return false;
        }
        slot.writeCursor.store(0u, std::memory_order_relaxed);
        slot.recordCount.store(0u, std::memory_order_relaxed);
        slot.overflowed.store(false, std::memory_order_relaxed);
        slot.stamp.store(newStamp, std::memory_order_release);
        slot.closed.store(false, std::memory_order_release);
        return true;
    }

    struct WriteScope {
        PassSlot* slot = nullptr;
        uint64_t stamp = 0;

        WriteScope() = default;
        ~WriteScope() { end(); }
        WriteScope(const WriteScope&) = delete;
        WriteScope& operator=(const WriteScope&) = delete;

        WriteScope(WriteScope&& other) noexcept : slot(other.slot), stamp(other.stamp) {
            other.slot = nullptr;
            other.stamp = 0;
        }

        void end() noexcept {
            if (slot) {
                slot->activeWriters.fetch_sub(1u, std::memory_order_release);
                slot = nullptr;
            }
        }

        explicit operator bool() const noexcept { return slot != nullptr; }

        void noteRecord() noexcept {
            if (slot) slot->recordCount.fetch_add(1u, std::memory_order_relaxed);
        }

        bool push(const GatherEvent& ev) noexcept {
            if (!slot) return false;
            const uint32_t idx = slot->writeCursor.fetch_add(1u, std::memory_order_relaxed);
            if (idx >= kMaxEvents) {
                slot->overflowed.store(true, std::memory_order_release);
                return false;
            }
            slot->events[idx] = ev;
            return true;
        }

        // Best-effort push for high-volume non-critical events (ship samples, non-protected rigs).
        // Stops before the reserved priority headroom without marking the pass overflowed.
        bool pushBestEffort(const GatherEvent& ev) noexcept {
            if (!slot) return false;
            constexpr uint32_t kReserve = (kMaxEvents > 512u) ? 512u : (kMaxEvents / 4u);
            constexpr uint32_t kSoftCap = static_cast<uint32_t>(kMaxEvents) - kReserve;
            if (slot->writeCursor.load(std::memory_order_relaxed) >= kSoftCap) {
                return false;
            }
            const uint32_t idx = slot->writeCursor.fetch_add(1u, std::memory_order_relaxed);
            if (idx >= kMaxEvents) {
                slot->overflowed.store(true, std::memory_order_release);
                return false;
            }
            slot->events[idx] = ev;
            return true;
        }

        bool isOverflowed() const noexcept {
            return slot ? slot->overflowed.load(std::memory_order_acquire) : true;
        }
    };

    // Lock-free writer entry for a given frameStamp.
    WriteScope beginWrite(uint64_t stamp) noexcept {
        WriteScope ws{};
        PassSlot& slot = m_slots[stamp % kNumPasses];
        if (slot.closed.load(std::memory_order_acquire)) return ws;
        if (slot.stamp.load(std::memory_order_acquire) != stamp) return ws;

        slot.activeWriters.fetch_add(1u, std::memory_order_seq_cst);
        if (slot.closed.load(std::memory_order_seq_cst) ||
            slot.stamp.load(std::memory_order_seq_cst) != stamp) {
            slot.activeWriters.fetch_sub(1u, std::memory_order_release);
            return ws;
        }
        ws.slot = &slot;
        ws.stamp = stamp;
        return ws;
    }

    struct ConsumedPass {
        bool ready = false;
        bool overflowed = false;
        uint64_t stamp = 0;
        uint32_t totalRecords = 0;
        const GatherEvent* events = nullptr;
        size_t eventCount = 0;
    };

    // Closes `stamp` and returns its immutable view ONLY if activeWriters == 0.
    ConsumedPass closeAndConsume(uint64_t stamp) noexcept {
        ConsumedPass out{};
        PassSlot& slot = m_slots[stamp % kNumPasses];
        if (slot.stamp.load(std::memory_order_acquire) != stamp) {
            return out;
        }
        slot.closed.store(true, std::memory_order_seq_cst);
        if (slot.activeWriters.load(std::memory_order_seq_cst) != 0u) {
            return out; // Still active writers — skip safely without corrupting state
        }
        const uint32_t rawCursor = slot.writeCursor.load(std::memory_order_acquire);
        out.ready = true;
        out.overflowed = slot.overflowed.load(std::memory_order_acquire) || (rawCursor > kMaxEvents);
        out.stamp = stamp;
        out.totalRecords = slot.recordCount.load(std::memory_order_acquire);
        out.events = slot.events.data();
        out.eventCount = (rawCursor > kMaxEvents) ? kMaxEvents : static_cast<size_t>(rawCursor);
        return out;
    }

private:
    std::array<PassSlot, kNumPasses> m_slots{};
};

} // namespace edpe::station_opt
