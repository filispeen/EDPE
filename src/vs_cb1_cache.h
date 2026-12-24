#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace edpe {

// Fixed-capacity, zero-allocation generation cache for VS constant buffer slot b1
// descriptor metadata. Guards non-owning ID3D11Buffer* keys with a monotonic
// creation epoch (ABA-safe) and caches the last lookup answer for O(1) hot-path hits.
class VsCb1Cache {
public:
    static constexpr size_t kCapacity = 64u;

    struct Entry {
        uintptr_t key = 0u;
        uint32_t byteWidth = 0u;
        uint32_t usage = 0u;
        bool isScene = false;
        uint64_t createEpoch = 0u;
        uint64_t lastFrameId = 0u;
    };

    uint64_t hitsFast = 0u;
    uint64_t hitsTable = 0u;
    uint64_t misses = 0u;

    bool lookupFast(uintptr_t key, uint64_t bindGen, uint64_t frameId,
                    uint64_t createEpoch, Entry& out) noexcept {
        if (key == 0u) {
            ++misses;
            return false;
        }
        if (last_.valid &&
            last_.key == key &&
            last_.bindGen == bindGen &&
            last_.frameId == frameId &&
            last_.tableGen == tableGen_ &&
            last_.createEpoch == createEpoch) {
            ++hitsFast;
            out.key = last_.key;
            out.byteWidth = last_.byteWidth;
            out.usage = last_.usage;
            out.isScene = last_.isScene;
            out.createEpoch = last_.createEpoch;
            out.lastFrameId = frameId;
            return true;
        }

        for (size_t i = 0u; i < count_; ++i) {
            Entry& entry = entries_[i];
            if (entry.key == key) {
                if (entry.createEpoch != createEpoch) {
                    // Pointer address may have been recycled after resource creation.
                    ++misses;
                    return false;
                }
                ++hitsTable;
                entry.lastFrameId = frameId;
                updateLastAnswer(key, entry.byteWidth, entry.usage, entry.isScene,
                                 bindGen, frameId, createEpoch);
                out = entry;
                return true;
            }
        }

        ++misses;
        return false;
    }

    void insertOrUpdate(uintptr_t key, uint32_t byteWidth, uint32_t usage, bool isScene,
                        uint64_t bindGen, uint64_t frameId, uint64_t createEpoch) noexcept {
        if (key == 0u) {
            return;
        }

        for (size_t i = 0u; i < count_; ++i) {
            if (entries_[i].key == key) {
                entries_[i].byteWidth = byteWidth;
                entries_[i].usage = usage;
                entries_[i].isScene = isScene;
                entries_[i].createEpoch = createEpoch;
                entries_[i].lastFrameId = frameId;
                ++tableGen_;
                updateLastAnswer(key, byteWidth, usage, isScene, bindGen, frameId, createEpoch);
                return;
            }
        }

        size_t slot = 0u;
        if (count_ < kCapacity) {
            slot = count_++;
        } else {
            slot = nextEvict_;
            nextEvict_ = (nextEvict_ + 1u) % kCapacity;
        }

        entries_[slot] = Entry{key, byteWidth, usage, isScene, createEpoch, frameId};
        ++tableGen_;
        updateLastAnswer(key, byteWidth, usage, isScene, bindGen, frameId, createEpoch);
    }

    void invalidateAll() noexcept {
        entries_.fill(Entry{});
        count_ = 0u;
        nextEvict_ = 0u;
        last_.valid = false;
        ++tableGen_;
    }

    void invalidateKey(uintptr_t key) noexcept {
        if (key == 0u) {
            return;
        }
        if (last_.valid && last_.key == key) {
            last_.valid = false;
        }
        for (size_t i = 0u; i < count_; ++i) {
            if (entries_[i].key == key) {
                if (i + 1u < count_) {
                    entries_[i] = entries_[count_ - 1u];
                }
                entries_[count_ - 1u] = Entry{};
                --count_;
                if (nextEvict_ >= count_) {
                    nextEvict_ = 0u;
                }
                ++tableGen_;
                return;
            }
        }
    }

    size_t size() const noexcept { return count_; }
    uint64_t tableGen() const noexcept { return tableGen_; }

    void resetStats() noexcept {
        hitsFast = 0u;
        hitsTable = 0u;
        misses = 0u;
    }

private:
    struct LastAnswer {
        bool valid = false;
        uintptr_t key = 0u;
        uint64_t bindGen = 0u;
        uint64_t frameId = 0u;
        uint64_t tableGen = 0u;
        uint64_t createEpoch = 0u;
        uint32_t byteWidth = 0u;
        uint32_t usage = 0u;
        bool isScene = false;
    };

    void updateLastAnswer(uintptr_t key, uint32_t byteWidth, uint32_t usage, bool isScene,
                          uint64_t bindGen, uint64_t frameId, uint64_t createEpoch) noexcept {
        last_.valid = true;
        last_.key = key;
        last_.bindGen = bindGen;
        last_.frameId = frameId;
        last_.tableGen = tableGen_;
        last_.createEpoch = createEpoch;
        last_.byteWidth = byteWidth;
        last_.usage = usage;
        last_.isScene = isScene;
    }

    std::array<Entry, kCapacity> entries_{};
    size_t count_ = 0u;
    size_t nextEvict_ = 0u;
    uint64_t tableGen_ = 1u;
    LastAnswer last_{};
};

} // namespace edpe
