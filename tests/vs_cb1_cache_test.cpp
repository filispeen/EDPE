#include "context_state_shadow.h"
#include "vs_cb1_cache.h"

#include <cstdint>
#include <iostream>

#define EXPECT_TRUE(cond)                                                                \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "FAIL at line " << __LINE__ << ": condition false: " #cond "\n";\
            return 1;                                                                    \
        }                                                                                \
    } while (0)

#define EXPECT_FALSE(cond) EXPECT_TRUE(!(cond))

int main() {
    // 1. Fast-path O(1) hit: 5000 lookups with identical (key, bindGen, frameId, epoch)
    //    -> 1 miss on initial lookup, then 4999 hitsFast after insertOrUpdate.
    {
        edpe::VsCb1Cache cache{};
        const uintptr_t key = 0x10002000ull;
        const uint64_t bindGen = 7u;
        const uint64_t frameId = 42u;
        const uint64_t epoch = 3u;
        edpe::VsCb1Cache::Entry entry{};

        EXPECT_FALSE(cache.lookupFast(key, bindGen, frameId, epoch, entry));
        EXPECT_TRUE(cache.misses == 1u);
        cache.insertOrUpdate(key, 5376u, 2u, true, bindGen, frameId, epoch);

        for (int i = 0; i < 4999; ++i) {
            edpe::VsCb1Cache::Entry out{};
            EXPECT_TRUE(cache.lookupFast(key, bindGen, frameId, epoch, out));
            EXPECT_TRUE(out.key == key);
            EXPECT_TRUE(out.byteWidth == 5376u);
            EXPECT_TRUE(out.usage == 2u);
            EXPECT_TRUE(out.isScene);
            EXPECT_TRUE(out.createEpoch == epoch);
            EXPECT_TRUE(out.lastFrameId == frameId);
        }
        EXPECT_TRUE(cache.hitsFast == 4999u);
        EXPECT_TRUE(cache.hitsTable == 0u);
        EXPECT_TRUE(cache.misses == 1u);
    }

    // 2. bindGen or frameId change with same key -> hitsTable (no GetDesc needed) and refreshes LastAnswer.
    {
        edpe::VsCb1Cache cache{};
        const uintptr_t key = 0x20003000ull;
        const uint64_t epoch = 5u;
        edpe::VsCb1Cache::Entry out{};

        cache.insertOrUpdate(key, 5120u, 2u, true, 1u, 10u, epoch);

        // New bindGen -> table hit, then subsequent call with same bindGen -> fast hit.
        EXPECT_TRUE(cache.lookupFast(key, 2u, 10u, epoch, out));
        EXPECT_TRUE(cache.hitsTable == 1u);
        EXPECT_TRUE(cache.hitsFast == 0u);
        EXPECT_TRUE(out.byteWidth == 5120u && out.isScene);

        EXPECT_TRUE(cache.lookupFast(key, 2u, 10u, epoch, out));
        EXPECT_TRUE(cache.hitsFast == 1u);

        // New frameId -> table hit, updates lastFrameId, then subsequent call -> fast hit.
        EXPECT_TRUE(cache.lookupFast(key, 2u, 11u, epoch, out));
        EXPECT_TRUE(cache.hitsTable == 2u);
        EXPECT_TRUE(out.lastFrameId == 11u);

        EXPECT_TRUE(cache.lookupFast(key, 2u, 11u, epoch, out));
        EXPECT_TRUE(cache.hitsFast == 2u);
        EXPECT_TRUE(cache.misses == 0u);
    }

    // 3. ABA protection: changing createEpoch invalidates the stale entry for the same address.
    {
        edpe::VsCb1Cache cache{};
        const uintptr_t key = 0x30004000ull;
        edpe::VsCb1Cache::Entry out{};

        cache.insertOrUpdate(key, 5376u, 2u, true, 1u, 100u, 10u);
        EXPECT_TRUE(cache.lookupFast(key, 1u, 100u, 10u, out));
        EXPECT_TRUE(out.isScene);

        // Same pointer address, newer createEpoch -> guaranteed miss.
        EXPECT_FALSE(cache.lookupFast(key, 1u, 100u, 11u, out));
        EXPECT_TRUE(cache.misses == 1u);

        // Re-inserting with new metadata and epoch updates the slot in place.
        cache.insertOrUpdate(key, 256u, 0u, false, 2u, 100u, 11u);
        EXPECT_TRUE(cache.size() == 1u);
        EXPECT_TRUE(cache.lookupFast(key, 2u, 100u, 11u, out));
        EXPECT_TRUE(out.byteWidth == 256u);
        EXPECT_FALSE(out.isScene);
        EXPECT_TRUE(out.createEpoch == 11u);
    }

    // 4. Eviction when inserting > 64 distinct buffers: bounded capacity, 64 most recent retained.
    {
        edpe::VsCb1Cache cache{};
        const uint64_t epoch = 1u;
        constexpr size_t kTotal = 80u;
        for (size_t i = 0u; i < kTotal; ++i) {
            const uintptr_t key = 0x40000000ull + static_cast<uintptr_t>(i * 0x100u);
            cache.insertOrUpdate(key, static_cast<uint32_t>(256u + i * 16u), 2u, (i % 2u == 0u),
                                 static_cast<uint64_t>(i + 1u), 1u, epoch);
        }
        EXPECT_TRUE(cache.size() == edpe::VsCb1Cache::kCapacity);

        // Oldest 16 entries [0..15] were evicted.
        for (size_t i = 0u; i < kTotal - edpe::VsCb1Cache::kCapacity; ++i) {
            const uintptr_t key = 0x40000000ull + static_cast<uintptr_t>(i * 0x100u);
            edpe::VsCb1Cache::Entry out{};
            EXPECT_FALSE(cache.lookupFast(key, static_cast<uint64_t>(i + 1u), 1u, epoch, out));
        }

        // Most recent 64 entries [16..79] remain in cache.
        for (size_t i = kTotal - edpe::VsCb1Cache::kCapacity; i < kTotal; ++i) {
            const uintptr_t key = 0x40000000ull + static_cast<uintptr_t>(i * 0x100u);
            edpe::VsCb1Cache::Entry out{};
            EXPECT_TRUE(cache.lookupFast(key, static_cast<uint64_t>(i + 1u), 1u, epoch, out));
            EXPECT_TRUE(out.byteWidth == static_cast<uint32_t>(256u + i * 16u));
            EXPECT_TRUE(out.isScene == (i % 2u == 0u));
        }

        // invalidateKey removes only the targeted entry; invalidateAll clears everything.
        const uintptr_t targetKey = 0x40000000ull + static_cast<uintptr_t>(70u * 0x100u);
        cache.invalidateKey(targetKey);
        EXPECT_TRUE(cache.size() == edpe::VsCb1Cache::kCapacity - 1u);
        edpe::VsCb1Cache::Entry out{};
        EXPECT_FALSE(cache.lookupFast(targetKey, 71u, 1u, epoch, out));

        cache.invalidateAll();
        EXPECT_TRUE(cache.size() == 0u);
        const uintptr_t survivorKey = 0x40000000ull + static_cast<uintptr_t>(79u * 0x100u);
        EXPECT_FALSE(cache.lookupFast(survivorKey, 80u, 1u, epoch, out));
    }

    // 5. ContextShadowState::onVSSetConstantBuffers coverage & invalidation.
    {
        edpe::ContextShadowState shadow{};
        auto* buf0 = reinterpret_cast<ID3D11Buffer*>(0x50000000ull);
        auto* buf1 = reinterpret_cast<ID3D11Buffer*>(0x50001000ull);
        auto* buf2 = reinterpret_cast<ID3D11Buffer*>(0x50002000ull);

        EXPECT_FALSE(shadow.vsCb1Valid);
        EXPECT_TRUE(shadow.vsCb1 == nullptr);
        EXPECT_TRUE(shadow.vsCb1BindGen == 0u);

        // Range (0, 2) covers slot 1 -> updates vsCb1 and increments vsCb1BindGen.
        ID3D11Buffer* pair01[2] = {buf0, buf1};
        shadow.onVSSetConstantBuffers(0u, 2u, pair01);
        EXPECT_TRUE(shadow.vsCb1Valid);
        EXPECT_TRUE(shadow.vsCb1 == buf1);
        EXPECT_TRUE(shadow.vsCb1BindGen == 1u);

        // Rebinding the same buffer does not increment vsCb1BindGen.
        shadow.onVSSetConstantBuffers(1u, 1u, &buf1);
        EXPECT_TRUE(shadow.vsCb1Valid);
        EXPECT_TRUE(shadow.vsCb1 == buf1);
        EXPECT_TRUE(shadow.vsCb1BindGen == 1u);

        // Range (2, 4) does not cover slot 1 -> leaves vsCb1 and vsCb1BindGen untouched.
        ID3D11Buffer* range25[4] = {buf2, buf2, buf2, buf2};
        shadow.onVSSetConstantBuffers(2u, 4u, range25);
        EXPECT_TRUE(shadow.vsCb1Valid);
        EXPECT_TRUE(shadow.vsCb1 == buf1);
        EXPECT_TRUE(shadow.vsCb1BindGen == 1u);

        // Range (0, 1) covers only slot 0 -> leaves slot 1 untouched.
        shadow.onVSSetConstantBuffers(0u, 1u, &buf2);
        EXPECT_TRUE(shadow.vsCb1 == buf1);
        EXPECT_TRUE(shadow.vsCb1BindGen == 1u);

        // Unbinding via nullptr sets vsCb1 = nullptr with vsCb1Valid = true and bumps vsCb1BindGen.
        shadow.onVSSetConstantBuffers(1u, 1u, nullptr);
        EXPECT_TRUE(shadow.vsCb1Valid);
        EXPECT_TRUE(shadow.vsCb1 == nullptr);
        EXPECT_TRUE(shadow.vsCb1BindGen == 2u);

        // Rebinding nullptr does not bump vsCb1BindGen.
        ID3D11Buffer* nullBuf = nullptr;
        shadow.onVSSetConstantBuffers(1u, 1u, &nullBuf);
        EXPECT_TRUE(shadow.vsCb1Valid);
        EXPECT_TRUE(shadow.vsCb1 == nullptr);
        EXPECT_TRUE(shadow.vsCb1BindGen == 2u);

        // invalidateVsCb1 resets vsCb1Valid to false.
        shadow.onVSSetConstantBuffers(1u, 1u, &buf2);
        EXPECT_TRUE(shadow.vsCb1Valid);
        EXPECT_TRUE(shadow.vsCb1 == buf2);
        EXPECT_TRUE(shadow.vsCb1BindGen == 3u);

        shadow.invalidateVsCb1();
        EXPECT_FALSE(shadow.vsCb1Valid);
        EXPECT_TRUE(shadow.vsCb1 == nullptr);

        // onClearState also invalidates vsCb1.
        shadow.onVSSetConstantBuffers(1u, 1u, &buf2);
        EXPECT_TRUE(shadow.vsCb1Valid);
        shadow.onClearState();
        EXPECT_FALSE(shadow.vsCb1Valid);
        EXPECT_TRUE(shadow.vsCb1 == nullptr);
    }

    std::cout << "All vs_cb1_cache checks passed successfully\n";
    return 0;
}
