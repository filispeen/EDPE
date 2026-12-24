#pragma once

#include "station_opt_core.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace edpe::station_opt {

// ============================================================================
// PassGate: Full-pass cadence and informative-pass filtering.
// Full pass runs every 4th stamp when sealed, every 8th when unsealed,
// and every stamp when engage is pending.
// ============================================================================

struct PassGate {
    static bool shouldRunFullPass(uint64_t stamp, bool sealed, bool pendingEngage) noexcept {
        if (pendingEngage) return true;
        if (sealed) return (stamp % 4u) == 0u;
        return (stamp % 8u) == 0u;
    }

    static bool isInformativePass(bool ready, bool overflowed, uint32_t totalRecords) noexcept {
        return ready && !overflowed && totalRecords > 0u;
    }
};

// ============================================================================
// SeenWindow: Holds pads and shells across 2 informative passes so single-pass
// occlusion or empty passes never flicker own-pad / shell state.
// ============================================================================

template <typename Item, size_t kMaxItems = 32>
class SeenWindow {
public:
    static constexpr uint32_t kHoldPasses = 2;

    void clear() noexcept {
        m_count = 0;
        m_passSeq = 0;
    }

    void beginInformativePass() noexcept {
        ++m_passSeq;
    }

    void record(uintptr_t addr, const Item& item) noexcept {
        if (addr == 0) return;
        for (size_t i = 0; i < m_count; ++i) {
            if (m_entries[i].addr == addr) {
                m_entries[i].item = item;
                m_entries[i].lastSeenPass = m_passSeq;
                return;
            }
        }
        if (m_count < kMaxItems) {
            m_entries[m_count].addr = addr;
            m_entries[m_count].item = item;
            m_entries[m_count].lastSeenPass = m_passSeq;
            ++m_count;
            return;
        }
        // Evict oldest entry
        size_t oldest = 0;
        for (size_t i = 1; i < m_count; ++i) {
            if (m_entries[i].lastSeenPass < m_entries[oldest].lastSeenPass) {
                oldest = i;
            }
        }
        m_entries[oldest].addr = addr;
        m_entries[oldest].item = item;
        m_entries[oldest].lastSeenPass = m_passSeq;
    }

    void expireOld() noexcept {
        size_t keep = 0;
        for (size_t i = 0; i < m_count; ++i) {
            if (m_passSeq >= m_entries[i].lastSeenPass &&
                (m_passSeq - m_entries[i].lastSeenPass) < kHoldPasses) {
                if (keep != i) m_entries[keep] = m_entries[i];
                ++keep;
            }
        }
        m_count = keep;
    }

    size_t collect(Item* out, size_t maxOut) const noexcept {
        const size_t n = (m_count < maxOut) ? m_count : maxOut;
        for (size_t i = 0; i < n; ++i) {
            out[i] = m_entries[i].item;
        }
        return n;
    }

    size_t size() const noexcept { return m_count; }

private:
    struct Entry {
        uintptr_t addr = 0;
        Item item{};
        uint64_t lastSeenPass = 0;
    };

    std::array<Entry, kMaxItems> m_entries{};
    size_t m_count = 0;
    uint64_t m_passSeq = 0;
};

// ============================================================================
// CamHold: Holds last known valid camera position for up to 30 passes.
// ============================================================================

struct CamHold {
    static constexpr uint32_t kMaxHoldPasses = 30;

    Vec3 pos{};
    bool valid = false;
    uint32_t stalePasses = 0;

    void reset() noexcept {
        pos = {};
        valid = false;
        stalePasses = 0;
    }

    void update(bool hasFreshCam, const Vec3& freshPos) noexcept {
        if (hasFreshCam && isFinite(freshPos)) {
            pos = freshPos;
            valid = true;
            stalePasses = 0;
            return;
        }
        if (valid) {
            ++stalePasses;
            if (stalePasses > kMaxHoldPasses) {
                valid = false;
            }
        }
    }
};

// Deduplicates gathered per-frame pad/shell/mechanism arrays by node address so
// repeated draw/traversal records for one node cannot evict other unique nodes.
inline void upsertPadCandidate(
    PadCandidate* pads,
    size_t& padCount,
    size_t maxPads,
    const PadCandidate& cand) noexcept {
    if (!pads || maxPads == 0u || !cand.valid || cand.addr == 0u) return;
    for (size_t i = 0; i < padCount; ++i) {
        if (pads[i].addr == cand.addr) {
            pads[i] = cand;
            return;
        }
    }
    if (padCount < maxPads) {
        pads[padCount++] = cand;
    }
}

inline void upsertShellCandidate(
    ShellCandidate* shells,
    size_t& shellCount,
    size_t maxShells,
    const ShellCandidate& cand) noexcept {
    if (!shells || maxShells == 0u || !cand.valid || cand.addr == 0u) return;
    for (size_t i = 0; i < shellCount; ++i) {
        if (shells[i].addr == cand.addr) {
            shells[i] = cand;
            return;
        }
    }
    if (shellCount < maxShells) {
        shells[shellCount++] = cand;
    }
}

inline void upsertMechanismSample(
    MechanismSample* mechs,
    size_t& mechCount,
    size_t maxMechs,
    const MechanismSample& sample) noexcept {
    if (!mechs || maxMechs == 0u || !sample.valid || sample.addr == 0u) return;
    for (size_t i = 0; i < mechCount; ++i) {
        if (mechs[i].addr == sample.addr) {
            mechs[i] = sample;
            return;
        }
    }
    if (mechCount < maxMechs) {
        mechs[mechCount++] = sample;
    }
}

} // namespace edpe::station_opt
