#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <d3d11_1.h>
#include <wrl/client.h>
#include <mutex>
#endif

namespace edpe {

// Content-based identity for a first-person viewmodel draw call.
// Masks out the volatile per-frame pool slot byte (0x00FF0000) from signature
// so draws match reliably across frames without RVA hooks.
struct WeaponDrawIdentity {
    uint32_t boneBase = 0;
    uint32_t signature = 0;
    uint32_t indexCount = 0;
    uint32_t instanceCount = 1;
    uint32_t objectKey = 0;
};

inline constexpr uint32_t kWeaponSignatureMask = 0xFF00FFFFu;
inline constexpr uint32_t kWeaponStencilBit = 0x10u;
inline constexpr uint32_t kCockpitStencilBit = 0x80u;
inline constexpr uint32_t kDynamicViewmodelStencilMask = kWeaponStencilBit | kCockpitStencilBit;
inline constexpr float kDefaultWorldNearM = 0.025f;
inline constexpr float kDefaultWeaponNearM = 0.0675f;
inline constexpr uint32_t kWeaponSoPoolBytes = 64u * 1024u * 1024u; // 64 MiB bounded pool (viewmodel + crowded concourse skinned NPCs)
inline constexpr uint32_t kWeaponMaxSoVerticesPerDraw = 250000u;
inline constexpr uint32_t kSkinnedNpcMaxInstancesPerDraw = 32u;

enum class VsMotionClass : uint8_t {
    None = 0,
    SkinnedNpc = 1,
    ShipSeed = 2,
    ExcludedWorldT33T38 = 3,
    KnownSkinnedNpc = 4,
};

// Matches DXBC header digest against 4 little-endian or byte-swapped words for
// known parked/flying ship hull & panel vertex shaders (Cobra Mk IV on-foot captures):
//   - VS 28587: cf00d00b-2929e894-5a14bf8a-4c37bb03 (rigid ship hull)
//   - VS 27257: cff3798d-931c1d6d-838339a9-08edcfa5 (ship wings/fins/hatches)
inline bool isShipSeedDxbc(const uint8_t* bytecode, size_t size) noexcept {
    if (!bytecode || size < 20u || std::memcmp(bytecode, "DXBC", 4) != 0) {
        return false;
    }
    uint32_t d[4]{};
    std::memcpy(d, bytecode + 4, sizeof(d));
    auto swap32 = [](uint32_t v) noexcept -> uint32_t {
        return ((v & 0x000000FFu) << 24) |
               ((v & 0x0000FF00u) << 8) |
               ((v & 0x00FF0000u) >> 8) |
               ((v & 0xFF000000u) >> 24);
    };
    auto matches = [&](uint32_t h0, uint32_t h1, uint32_t h2, uint32_t h3) noexcept -> bool {
        if (d[0] == h0 && d[1] == h1 && d[2] == h2 && d[3] == h3) return true;
        return d[0] == swap32(h0) && d[1] == swap32(h1) &&
               d[2] == swap32(h2) && d[3] == swap32(h3);
    };
    return matches(0xcf00d00bu, 0x2929e894u, 0x5a14bf8au, 0x4c37bb03u) ||
           matches(0xcff3798du, 0x931c1d6du, 0x838339a9u, 0x08edcfa5u);
}

// Known skinned character/NPC vertex shader FNV-1a hashes (EdpeShaderHash: <=4.4 & 4.5+ build 337337).
inline bool isSkinnedNpcVertexShader(uint64_t vsHash) noexcept {
    switch (vsHash) {
        case 0x61AE8EB05FDC18DDull: case 0xFABC4C3582ECC7D8ull: // Skinned NPC body / gear (G-buffer)
        case 0x7B0DC42D383F694Cull: case 0xB959D660CFF69FDFull: // Skinned NPC body / suit (G-buffer)
        case 0x114AF608F86D9ED8ull: case 0x9431170286419DBAull: // Skinned NPC body / suit (G-buffer)
        case 0xD99AFDC250D19A3Full: case 0x3A1F9455F5460BC6ull: // Skinned NPC face / body (G-buffer)
        case 0x8B589D25B2A0ADDCull: case 0x67AE6A496923EFE7ull: // Skinned / rigid NPC attachments
        case 0xA6A39338C06E03A1ull: case 0x2046C2F60892FFB1ull: // Skinned NPC hair (forward pass)
        case 0x01DA82F8D0EA0C99ull: case 0xBE0937494FCBFB31ull: // Skinned suit / helmet / headset / collar
        case 0x33A5025C48FC8259ull: case 0xDB14AF2F2F33D220ull: // Skinned NPC eyes (forward pass)
        case 0x617C6E44A034E0C2ull: case 0xF5096E66B0E96BB4ull: // Skinned NPC face / skin subsurface
        case 0xA8E4D93B8B294505ull: case 0x4F35E78BB85BEEF8ull: // Skinned NPC forward pass
        case 0x6D2158CFE759A3BEull: case 0x6E0FF482B7C2FCE6ull: // Skinned NPC G-buffer variant
        case 0xA4A19FAF8D08E1D6ull: case 0xF7D1124819FB0569ull: // Skinned NPC body / cloth variant
        case 0xB43A856E285815E3ull: case 0x212A6C03B44A14F0ull: // Skinned NPC cloth / gear variant
        case 0xF512712C40D93C12ull: case 0x546345D9FD8EFEC5ull: // Skinned NPC variant
        case 0x989E043933A369ABull: case 0x73947D5C6720B7D4ull: // Skinned material CB0[4..7] variant
        case 0x174E8D76363BE337ull: case 0xE4CC5ED18EE4BDCFull: // Animated character / equipment mesh
            return true;
        default:
            return false;
    }
}

// Known static/rigid world & station vertex shaders that must not be auto-classified as skinned NPCs.
inline bool isExcludedStaticWorldVertexShader(uint64_t vsHash) noexcept {
    switch (vsHash) {
        case 0xEB5234DB6ADB491Dull: case 0x2778CA603B194DB9ull:
        case 0x5B4D8E894EEDA8B4ull: case 0x28D1B2FD91879AA8ull:
        case 0xBBE58E40FE88EC80ull: case 0x4B621C3D293A069Cull:
        case 0xDE545DC8EE4FBB87ull: case 0x01BC4D64051EFDEFull:
        case 0x2684F02B9B0BB0DEull: case 0xA0857BBD1D4191AAull:
        case 0xAACFDCF2FB9AD809ull: case 0xB2652AC486875E77ull:
        case 0x66DE2CADB1F4AE6Bull: case 0xA89938EF767C26BEull:
        case 0x436193B352A2897Eull: case 0x6879A569958A0AB7ull:
        case 0x889A5279E68F0672ull: case 0xE2DA11C67C3A1DE1ull:
        case 0xBFE51414CC3024B4ull: case 0x1393C4A69E90B3F7ull:
        case 0xF516BF0201303B87ull: case 0xA084ED9D2DBAC4CEull: // Depth-only prepass
        case 0x318693134643131Aull: case 0x432C0E037063CB72ull: // Hair depth-only prepass
            return true;
        default:
            return false;
    }
}

// Computes Stream-Output vertex storage required for an indexed draw.
// D3D11 Stream-Output expands TRIANGLESTRIP to a TRIANGLELIST with up to (indexCount - 2) * 3 vertices.
inline uint32_t computeWeaponSoVertexCapacity(bool isTriangleStrip, uint32_t indexCount) noexcept {
    if (indexCount < 3u) return 0u;
    if (!isTriangleStrip) {
        return (indexCount <= kWeaponMaxSoVerticesPerDraw) ? indexCount : 0u;
    }
    const uint64_t expanded = static_cast<uint64_t>(indexCount - 2u) * 3ull;
    return (expanded <= kWeaponMaxSoVerticesPerDraw) ? static_cast<uint32_t>(expanded) : 0u;
}

inline bool sameWeaponIdentity(const WeaponDrawIdentity& a, const WeaponDrawIdentity& b) {
    return a.boneBase == b.boneBase &&
           (a.signature & kWeaponSignatureMask) == (b.signature & kWeaponSignatureMask) &&
           a.indexCount == b.indexCount &&
           a.instanceCount == b.instanceCount &&
           a.objectKey == b.objectKey;
}

// Computes a stable per-draw objectKey from the bounced vb0 -> t33 instance index table.
// Returns 0 when vb0T33Indices is unavailable, out of bounds, or maps a single instance to UINT32_MAX.
inline uint32_t computeWeaponObjectKey(const uint32_t* vb0T33Indices,
                                       size_t vb0T33Count,
                                       uint32_t startInstance,
                                       uint32_t instanceCount) noexcept {
    if (!vb0T33Indices || instanceCount == 0u) return 0u;
    const size_t start = static_cast<size_t>(startInstance);
    const size_t count = static_cast<size_t>(instanceCount);
    if (start > vb0T33Count || count > vb0T33Count - start) {
        return 0u;
    }
    if (instanceCount == 1u) {
        const uint32_t t33Idx = vb0T33Indices[start];
        return (t33Idx != UINT32_MAX) ? (t33Idx + 1u) : 0u;
    }
    uint32_t h = 2166136261u;
    for (uint32_t k = 0u; k < instanceCount; ++k) {
        const uint32_t v = vb0T33Indices[start + static_cast<size_t>(k)];
        h ^= v;
        h *= 16777619u;
        h ^= (h >> 16);
    }
    return h ? h : 1u;
}

// Rescales reversed-Z weapon depth from weaponNear (0.0675 m) into worldNear (0.025 m) scale.
inline float computeCanonicalWeaponDepth(float rawDepth, float worldNear = kDefaultWorldNearM,
                                         float weaponNear = kDefaultWeaponNearM) {
    if (!std::isfinite(rawDepth) || rawDepth <= 0.0f) return 0.0f;
    if (!(worldNear > 0.0f) || !(weaponNear > 0.0f)) return std::clamp(rawDepth, 0.0f, 1.0f);
    return std::clamp(rawDepth * (worldNear / weaponNear), 0.0f, 1.0f);
}

// Strips jitter phase delta from jittered viewmodel motion: mv + (jitterNow - jitterPrev).
inline void unjitterWeaponMotion(float& mvX, float& mvY,
                                 float jitterNowX, float jitterNowY,
                                 float jitterPrevX, float jitterPrevY,
                                 bool viewmodelJittered) {
    if (viewmodelJittered) {
        mvX += (jitterNowX - jitterPrevX);
        mvY += (jitterNowY - jitterPrevY);
    }
    if (!std::isfinite(mvX) || !std::isfinite(mvY)) {
        mvX = 0.0f;
        mvY = 0.0f;
    } else {
        mvX = std::clamp(mvX, -65504.0f, 65504.0f);
        mvY = std::clamp(mvY, -65504.0f, 65504.0f);
    }
}

// Per-channel jitter stripping inputs for WeaponMotionTracker::resolve.
// Viewmodel draws and world skinned NPC/ship draws can have independent jitter states
// (e.g. when an on-foot ADS/hip-fire viewmodel sub-pass is unjittered while the world is jittered).
struct WeaponResolveJitter {
    float nowX = 0.0f;
    float nowY = 0.0f;
    float prevX = 0.0f;
    float prevY = 0.0f;
    bool apply = false;
};

// Computes effective jitter phase delta inputs for WeaponMotionTracker::resolve.
// Only frames whose projection actually received subpixel jitter contribute to
// +(jitterNow - jitterPrev) unjittering in the resolve shader.
inline WeaponResolveJitter makeWeaponResolveJitter(float jitterNowX, float jitterNowY,
                                                   float jitterPrevX, float jitterPrevY,
                                                   bool curJittered, bool prevJittered) noexcept {
    WeaponResolveJitter out{};
    out.nowX = (curJittered && std::isfinite(jitterNowX)) ? jitterNowX : 0.0f;
    out.nowY = (curJittered && std::isfinite(jitterNowY)) ? jitterNowY : 0.0f;
    out.prevX = (prevJittered && std::isfinite(jitterPrevX)) ? jitterPrevX : 0.0f;
    out.prevY = (prevJittered && std::isfinite(jitterPrevY)) ? jitterPrevY : 0.0f;
    out.apply = (out.nowX != 0.0f || out.nowY != 0.0f ||
                 out.prevX != 0.0f || out.prevY != 0.0f);
    return out;
}

// Non-owning immediate-context shadow hint passed from D3D11 state hooks to skip COM getters.
struct WeaponCaptureShadowHint {
    bool hasVs = false;
    void* vs = nullptr; // non-owning ID3D11VertexShader*; valid only while bound on immediate context
    bool hasDs = false;
    bool dsNonNull = false;
    uint32_t stencilRef = 0u;
    uint8_t dsFlags = 0u; // bit0=valid, bit1=depthOk, bit2=stencilWrites, bit3=weaponMask, bit4=dynMask
    bool hasPs = false;
    void* ps = nullptr; // non-owning ID3D11PixelShader*; never dereference, null-check only
    bool hasBs = false;
    void* bs = nullptr; // non-owning ID3D11BlendState*; valid only while bound on immediate context
    uint32_t bsSampleMask = 0xFFFFFFFFu;
    bool bsOpaque = true;
    bool hasOm = false;
    bool rtv0NonNull = false;
    const void* dsv = nullptr; // comparison-only against expectedDsv; never dereference
};

struct WeaponCaptureFastGate {
    bool reconstructionActive = false;
    bool fgMotionNeeded = false;
    bool isEvaluatingUpscaler = false;
    bool upscaleEvaluatedThisFrame = false;
    bool sceneDepthBound = false;
    bool hasSceneDepthTex = false;
    uint32_t indexCount = 0u;
    uint32_t instanceCount = 1u;
    bool hasShadow = false;
    const void* expectedDsv = nullptr;
    WeaponCaptureShadowHint shadow{};
};

inline bool shouldSkipWeaponCaptureFast(const WeaponCaptureFastGate& g) noexcept {
    if (!g.reconstructionActive && !g.fgMotionNeeded) return true;
    if (g.isEvaluatingUpscaler || g.upscaleEvaluatedThisFrame) return true;
    if (!g.sceneDepthBound || !g.hasSceneDepthTex) return true;
    if (g.indexCount < 3u || g.indexCount > kWeaponMaxSoVerticesPerDraw) return true;
    if (g.instanceCount == 0u || g.instanceCount > kSkinnedNpcMaxInstancesPerDraw) return true;
    if (g.hasShadow) {
        const auto& s = g.shadow;
        if (s.hasOm && (!s.rtv0NonNull || !s.dsv || (g.expectedDsv && s.dsv != g.expectedDsv))) {
            return true;
        }
        if (s.hasPs && s.ps == nullptr) return true;
        if (s.hasBs && (s.bsSampleMask == 0u || !s.bsOpaque)) return true;
        if (s.hasVs && s.vs == nullptr) return true;
        if (s.hasDs && s.dsNonNull && (s.dsFlags & 0x01u) != 0u && (s.dsFlags & 0x02u) == 0u) {
            return true;
        }
    }
    return false;
}

struct ShipPoolEntry {
    float pos[3]{0.0f, 0.0f, 0.0f};
    float dynRadius = 0.0f;
};

struct TrackedShipSphere {
    float pos[3]{0.0f, 0.0f, 0.0f};
    float radius = 0.0f;
};

struct WeaponCapturedDraw {
    WeaponDrawIdentity identity{};
    uint32_t vertexOffsetBytes = 0;
    uint32_t vertexCount = 0;
    bool isSkinnedNpc = false;
    bool isKnownSkinnedNpc = false;
};

struct WeaponMatchedPair {
    uint32_t curOffset = 0;
    uint32_t prevOffset = 0;
    uint32_t vertexCount = 0;
    bool isSkinnedNpc = false;
    bool isKnownSkinnedNpc = false;
};

struct WeaponDrawMetaData {
    uint32_t curBaseVert = 0;
    uint32_t prevBaseVert = 0;
    float nearDenom = 0.0f;
    float coverageTag = 1.0f;
    float jitterDeltaX = 0.0f;
    float jitterDeltaY = 0.0f;
    float stripJitter = 0.0f;
    float pad0 = 0.0f;
};
static_assert(sizeof(WeaponDrawMetaData) == 32u, "WeaponDrawMetaData must be 32 bytes");

inline uint64_t weaponHashMix64(uint64_t h, uint64_t v) noexcept {
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    return h;
}

inline uint64_t weaponHashFinalize64(uint64_t x) noexcept {
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBull;
    x ^= x >> 31;
    return x;
}

inline uint8_t makeWeaponDrawFlags(bool isSkinnedNpc, bool isKnownSkinnedNpc) noexcept {
    const uint8_t npcBit = isSkinnedNpc ? 1u : 0u;
    const uint8_t knownBit = (isSkinnedNpc && isKnownSkinnedNpc) ? 2u : 0u;
    return static_cast<uint8_t>(npcBit | knownBit);
}

inline size_t weaponNextPow2(size_t n) noexcept {
    size_t p = 1u;
    while (p < n) {
        p <<= 1u;
    }
    return p;
}

// Per-frame O(1) amortized ordinal counter for duplicate WeaponDrawIdentity captures.
// Uses generation stamping so beginFrame() resets in O(1) without clearing or reallocating.
class WeaponCaptureOrdinalTable {
public:
    struct Key {
        uint32_t boneBase = 0;
        uint32_t maskedSignature = 0;
        uint32_t indexCount = 0;
        uint32_t objectKey = 0;
        uint8_t flags = 0;

        bool operator==(const Key& o) const noexcept {
            return boneBase == o.boneBase &&
                   maskedSignature == o.maskedSignature &&
                   indexCount == o.indexCount &&
                   objectKey == o.objectKey &&
                   flags == o.flags;
        }
    };

    static Key makeKey(const WeaponDrawIdentity& id, bool isSkinnedNpc, bool isKnownSkinnedNpc) noexcept {
        return Key{
            id.boneBase,
            id.signature & kWeaponSignatureMask,
            id.indexCount,
            id.objectKey,
            makeWeaponDrawFlags(isSkinnedNpc, isKnownSkinnedNpc)
        };
    }

    static size_t hashKey(const Key& k) noexcept {
        uint64_t h = 0x243F6A8885A308D3ull;
        h = weaponHashMix64(h, k.boneBase);
        h = weaponHashMix64(h, k.maskedSignature);
        h = weaponHashMix64(h, k.indexCount);
        h = weaponHashMix64(h, k.objectKey);
        h = weaponHashMix64(h, k.flags);
        return static_cast<size_t>(weaponHashFinalize64(h));
    }

    void reset() noexcept {
        used_ = 0u;
        ++gen_;
        if (gen_ == 0u) {
            gen_ = 1u;
            for (auto& s : table_) {
                s.gen = 0u;
            }
        }
    }

    void clear() noexcept {
        table_.clear();
        used_ = 0u;
        gen_ = 1u;
    }

    uint32_t peekNextOrdinal(const Key& key) const noexcept {
        if (table_.empty()) return 1u;
        const size_t mask = table_.size() - 1u;
        size_t idx = hashKey(key) & mask;
        for (size_t probes = 0u; probes <= mask; ++probes) {
            const Slot& s = table_[idx];
            if (s.gen != gen_) return 1u;
            if (s.key == key) return s.count + 1u;
            idx = (idx + 1u) & mask;
        }
        return 1u;
    }

    void record(const Key& key) {
        if (table_.empty() || (used_ + 1u) * 2u > table_.size()) {
            rehash(table_.empty() ? 64u : table_.size() * 2u);
        }
        const size_t mask = table_.size() - 1u;
        size_t idx = hashKey(key) & mask;
        while (true) {
            Slot& s = table_[idx];
            if (s.gen != gen_) {
                s.key = key;
                s.count = 1u;
                s.gen = gen_;
                ++used_;
                return;
            }
            if (s.key == key) {
                ++s.count;
                return;
            }
            idx = (idx + 1u) & mask;
        }
    }

private:
    struct Slot {
        Key key{};
        uint32_t count = 0u;
        uint32_t gen = 0u;
    };

    void rehash(size_t newCap) {
        std::vector<Slot> old = std::move(table_);
        const uint32_t oldGen = gen_;
        table_.assign(weaponNextPow2(newCap < 64u ? 64u : newCap), Slot{});
        gen_ = 1u;
        used_ = 0u;
        const size_t mask = table_.size() - 1u;
        for (const auto& entry : old) {
            if (entry.gen != oldGen) continue;
            size_t idx = hashKey(entry.key) & mask;
            while (table_[idx].gen == gen_) {
                idx = (idx + 1u) & mask;
            }
            table_[idx] = Slot{entry.key, entry.count, gen_};
            ++used_;
        }
    }

    std::vector<Slot> table_;
    size_t used_ = 0u;
    uint32_t gen_ = 1u;
};

// O(N) hash-indexed FIFO draw matcher with reusable scratch buffers (zero steady-state heap allocs).
// Preserves exact FIFO pairing order for duplicate identities and applies kWeaponSignatureMask
// so results are 100% identical to linear scanning with sameWeaponIdentity().
class WeaponDrawMatcher {
public:
    struct ResolveKey {
        uint32_t boneBase = 0;
        uint32_t maskedSignature = 0;
        uint32_t indexCount = 0;
        uint32_t instanceCount = 0;
        uint32_t objectKey = 0;
        uint32_t vertexCount = 0;
        uint8_t flags = 0;

        bool operator==(const ResolveKey& o) const noexcept {
            return boneBase == o.boneBase &&
                   maskedSignature == o.maskedSignature &&
                   indexCount == o.indexCount &&
                   instanceCount == o.instanceCount &&
                   objectKey == o.objectKey &&
                   vertexCount == o.vertexCount &&
                   flags == o.flags;
        }
    };

    static ResolveKey makeKey(const WeaponCapturedDraw& draw) noexcept {
        return ResolveKey{
            draw.identity.boneBase,
            draw.identity.signature & kWeaponSignatureMask,
            draw.identity.indexCount,
            draw.identity.instanceCount,
            draw.identity.objectKey,
            draw.vertexCount,
            makeWeaponDrawFlags(draw.isSkinnedNpc, draw.isKnownSkinnedNpc)
        };
    }

    static size_t hashKey(const ResolveKey& k) noexcept {
        uint64_t h = 0x9E3779B97F4A7C15ull;
        h = weaponHashMix64(h, k.boneBase);
        h = weaponHashMix64(h, k.maskedSignature);
        h = weaponHashMix64(h, k.indexCount);
        h = weaponHashMix64(h, k.instanceCount);
        h = weaponHashMix64(h, k.objectKey);
        h = weaponHashMix64(h, k.vertexCount);
        h = weaponHashMix64(h, k.flags);
        return static_cast<size_t>(weaponHashFinalize64(h));
    }

    void clear() noexcept {
        table_.clear();
        prevNext_.clear();
        gen_ = 1u;
    }

    void match(const std::vector<WeaponCapturedDraw>& curDraws,
               const std::vector<WeaponCapturedDraw>& prevDraws,
               std::vector<WeaponMatchedPair>& outWeaponPairs,
               std::vector<WeaponMatchedPair>& outNpcPairs) {
        outWeaponPairs.clear();
        outNpcPairs.clear();
        if (curDraws.empty() || prevDraws.empty()) return;

        const size_t minCap = std::max<size_t>(64u, prevDraws.size() * 2u);
        if (table_.size() < minCap) {
            table_.assign(weaponNextPow2(minCap), BucketSlot{});
            gen_ = 1u;
        } else {
            ++gen_;
            if (gen_ == 0u) {
                gen_ = 1u;
                for (auto& s : table_) {
                    s.gen = 0u;
                }
            }
        }

        prevNext_.assign(prevDraws.size(), UINT32_MAX);
        const size_t mask = table_.size() - 1u;
        for (uint32_t j = 0u; j < static_cast<uint32_t>(prevDraws.size()); ++j) {
            const ResolveKey key = makeKey(prevDraws[j]);
            size_t idx = hashKey(key) & mask;
            while (true) {
                BucketSlot& slot = table_[idx];
                if (slot.gen != gen_) {
                    slot.key = key;
                    slot.head = j;
                    slot.tail = j;
                    slot.gen = gen_;
                    break;
                }
                if (slot.key == key) {
                    prevNext_[slot.tail] = j;
                    slot.tail = j;
                    break;
                }
                idx = (idx + 1u) & mask;
            }
        }

        for (const auto& cur : curDraws) {
            const ResolveKey key = makeKey(cur);
            size_t idx = hashKey(key) & mask;
            for (size_t probes = 0u; probes <= mask; ++probes) {
                BucketSlot& slot = table_[idx];
                if (slot.gen != gen_) break;
                if (slot.key == key) {
                    if (slot.head != UINT32_MAX) {
                        const uint32_t j = slot.head;
                        slot.head = prevNext_[j];
                        const WeaponMatchedPair mp{
                            cur.vertexOffsetBytes,
                            prevDraws[j].vertexOffsetBytes,
                            cur.vertexCount,
                            cur.isSkinnedNpc,
                            cur.isKnownSkinnedNpc
                        };
                        if (cur.isSkinnedNpc) {
                            outNpcPairs.push_back(mp);
                        } else {
                            outWeaponPairs.push_back(mp);
                        }
                    }
                    break;
                }
                idx = (idx + 1u) & mask;
            }
        }
    }

private:
    struct BucketSlot {
        ResolveKey key{};
        uint32_t head = UINT32_MAX;
        uint32_t tail = UINT32_MAX;
        uint32_t gen = 0u;
    };

    std::vector<BucketSlot> table_;
    std::vector<uint32_t> prevNext_;
    uint32_t gen_ = 1u;
};

#ifdef _WIN32
// Pure D3D11 Stream-Output first-person weapon motion & canonical depth tracker.
// Captures post-VS clip positions for stencil-0x10 depth-writing draws into a bounded
// double-buffered SO pool, matches draws across frames via WeaponDrawIdentity, and
// rasterizes WeaponMotion (R16G16B16A16_FLOAT) for MotionPass consumption.
class WeaponMotionTracker {
public:
    using CapturedDraw = WeaponCapturedDraw;

    bool initialize(ID3D11Device* device);
    void shutdown();

    // Gate check: true when OM depth-stencil state has StencilEnable && (ref & 0x10)
    // && DepthWriteMask == ALL.
    static bool isFirstPersonWeaponState(ID3D11DeviceContext* context);

    // Gate check for opaque visible viewmodel draws writing stencil on the expected scene depth.
    // Rejects translucent, color-masked, depth-disabled, stencil-read-only, and PS-null draws,
    // and when onFoot is true excludes 0x80 parked vehicle/cockpit stencil bits.
    static bool isOpaqueVisibleViewmodelDraw(ID3D11DeviceContext* context,
                                             ID3D11Texture2D* expectedDepthTex,
                                             bool onFoot);

    // Gate check for opaque visible world skinned NPC draws (non-weapon/cockpit stencil).
    static bool isOpaqueVisibleSkinnedNpcDraw(ID3D11DeviceContext* context,
                                              ID3D11Texture2D* expectedDepthTex);

    // Begin a new frame: swap current/previous SO pools and clear draw records.
    void beginFrame(ID3D11DeviceContext* context, UINT width, UINT height,
                    float worldNear = kDefaultWorldNearM,
                    float weaponNear = kDefaultWeaponNearM);

    void setNearPlanes(float worldNearM, float weaponNearM) noexcept {
        if (std::isfinite(worldNearM) && worldNearM > 0.0f) {
            worldNear_ = worldNearM;
        }
        weaponNear_ = (std::isfinite(weaponNearM) && weaponNearM > 0.0f) ? weaponNearM : worldNear_;
    }

    float worldNear() const noexcept { return worldNear_; }
    float weaponNear() const noexcept { return weaponNear_; }

    // Record a captured post-VS draw into the current frame's bounded SO pool.
    // Returns false if the pool budget (24 MiB) is exhausted.
    bool recordCapturedDraw(const WeaponDrawIdentity& identity,
                            uint32_t vertexCount,
                            uint32_t* outByteOffset,
                            bool isSkinnedNpc = false,
                            bool isKnownSkinnedNpc = false);

    // Captures a live stencil-0x10 DrawIndexedInstanced call into the current SO pool using a
    // lazily cached D3D11_SO_NO_RASTERIZED_STREAM Geometry Shader (leaves G-buffer untouched).
    using DrawIndexedInstancedFn = void(STDMETHODCALLTYPE*)(
        ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
    using DrawIndexedFn = void(STDMETHODCALLTYPE*)(
        ID3D11DeviceContext*, UINT, UINT, INT);
    bool captureDrawIndexedInstanced(ID3D11DeviceContext* context,
                                     ID3D11Texture2D* expectedDepthTex,
                                     UINT indexCount,
                                     UINT instanceCount,
                                     UINT startIndex,
                                     INT baseVertex,
                                     UINT startInstance,
                                     DrawIndexedInstancedFn origDraw,
                                     bool onFoot = false,
                                     ID3D11DepthStencilView* expectedDsv = nullptr,
                                     const WeaponCaptureShadowHint* shadowHint = nullptr);
    bool captureDrawIndexed(ID3D11DeviceContext* context,
                            ID3D11Texture2D* expectedDepthTex,
                            UINT indexCount,
                            UINT startIndex,
                            INT baseVertex,
                            DrawIndexedFn origDraw,
                            bool onFoot = false,
                            ID3D11DepthStencilView* expectedDsv = nullptr,
                            const WeaponCaptureShadowHint* shadowHint = nullptr);

    void notifyVertexShaderCreated() noexcept {
        vsCacheEpoch_.fetch_add(1u, std::memory_order_release);
    }

    void notifyBlendStateCreated() noexcept {
        bsCacheEpoch_.fetch_add(1u, std::memory_order_release);
    }

    void notifyDepthStencilStateCreated() noexcept {
        dsCacheEpoch_.fetch_add(1u, std::memory_order_release);
    }

    uint8_t lookupDsFlagsCached(ID3D11DepthStencilState* ds);
    bool isBlendStateOpaqueCached(ID3D11BlendState* bs);

    void setVsMotionClassForTest(uint64_t vsHash, VsMotionClass cls) {
        vsClassCache_[vsHash] = cls;
        vsCacheEpoch_.fetch_add(1u, std::memory_order_release);
    }

    // Tracks active ship bounding spheres + bounced vb0/t33 snapshots for attaching
    // ship child draws (cockpit, dorsal fins, headlights, thrusters, landing gear).
    void setCurrentFrame(uint64_t frame) noexcept {
        curFrame_.store(frame, std::memory_order_relaxed);
    }
    bool isShipPoolBounceWanted(uint64_t curFrame) const noexcept {
        const uint64_t last = lastShipSeedFrame_.load(std::memory_order_acquire);
        return last != 0u && curFrame <= last + 120ull;
    }
    ID3D11Resource* observedVb0Resource() const noexcept {
        return observedVb0Res_.load(std::memory_order_acquire);
    }
    uint32_t observedVb0ByteWidth() const noexcept {
        return observedVb0Bytes_.load(std::memory_order_acquire);
    }
    void invalidateObservedVb0(ID3D11Resource* resource) noexcept {
        if (!resource) return;
        ID3D11Resource* expectedVb0 = resource;
        if (observedVb0Res_.compare_exchange_strong(expectedVb0, nullptr, std::memory_order_acq_rel)) {
            observedVb0Bytes_.store(0u, std::memory_order_release);
        }
        ID3D11Resource* expectedT33 = resource;
        observedT33Res_.compare_exchange_strong(expectedT33, nullptr, std::memory_order_acq_rel);
    }
    void* onVb0MapDiscard(ID3D11Resource* resource, ID3D11DeviceContext* context,
                          void* realPtr, uint32_t byteWidth);
    bool flushVb0BeforeUnmap(ID3D11Resource* resource, ID3D11DeviceContext* context);
    void extractVb0AfterUnmap();
    void updateVb0Snapshot(const void* data, size_t byteWidth);
    void updateT33Snapshot(const uint8_t* data, size_t byteWidth, ID3D11Resource* res = nullptr);
    void resetTrackedShips() noexcept;

    // Rasterize all matched current/previous draws into WeaponMotion (R16G16B16A16_FLOAT).
    // When npcJitterOverride is non-null, world/NPC pairs strip jitter using *npcJitterOverride
    // independently of the viewmodel jitter state applied to weaponPairs.
    bool resolve(ID3D11DeviceContext* context,
                 float jitterNowX, float jitterNowY,
                 float jitterPrevX, float jitterPrevY,
                 bool viewmodelJittered,
                 ID3D11ShaderResourceView* sceneDepthSrv = nullptr,
                 const WeaponResolveJitter* npcJitterOverride = nullptr);

    ID3D11Buffer* currentSoBuffer() const { return soBuffers_[curSlot_].Get(); }
    ID3D11ShaderResourceView* weaponMotionSrv() const { return motionSrv_.Get(); }
    ID3D11Texture2D* weaponMotionTexture() const { return motionTex_.Get(); }
    bool hasResolvedMotion() const { return hasResolvedMotion_; }
    uint32_t matchedDrawCount() const { return matchedDraws_; }
    uint32_t matchedNpcDrawCount() const { return matchedNpcDraws_; }
    uint32_t capturedDrawCount() const { return static_cast<uint32_t>(draws_[curSlot_].size()); }
    bool isInitialized() const { return device_ != nullptr; }

private:
    bool ensureTargets(UINT width, UINT height);
    bool ensureDrawMetaCapacity(uint32_t required);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> soBuffers_[2];
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> soSrvs_[2];
    Microsoft::WRL::ComPtr<ID3D11Buffer> zeroSoChunk_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> rasterVs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> rasterPs_;
    Microsoft::WRL::ComPtr<ID3D11InputLayout> rasterInputLayout_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> drawMetaBuf_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> drawMetaSrv_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> drawIndexVb_;
    uint32_t drawMetaCapacity_ = 0u;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depthStencilState_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizerState_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> blendState_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> motionTex_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> motionRtv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> motionSrv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> depthTex_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> depthDsv_;

    static constexpr size_t kVsFrameCacheSize = 1024u;
    static constexpr size_t kStateCacheSize = 64u;
    static constexpr size_t kMaxTrackedShipInstances = 32u;
    static constexpr size_t kMaxTrackedShipSpheres = 16u;
    static constexpr uint32_t kMaxVb0BounceBytes = 4u * 1024u * 1024u;
    using MatchedPair = WeaponMatchedPair;
    struct VsFrameCacheEntry {
        ID3D11VertexShader* vs = nullptr;
        uint64_t hash = 0;
        uint8_t state = 0; // 0=empty, 1=noHash, 2=None, 3=SkinnedNpc, 4=ShipSeed, 5=ExcludedWorldT33T38, 6=KnownSkinnedNpc
    };
    struct DsFrameCacheEntry {
        ID3D11DepthStencilState* ds = nullptr;
        uint8_t flags = 0; // bit0=valid, bit1=depthOk, bit2=stencilWrites, bit3=weaponMask, bit4=dynamicMask
    };
    struct BsFrameCacheEntry {
        ID3D11BlendState* bs = nullptr;
        uint8_t state = 0; // 0=empty, 1=notOpaque, 2=opaque
    };

    bool lookupVsFrameCached(ID3D11VertexShader* vs, uint64_t& outHash, VsMotionClass& outClass);
    bool isOpaqueVisibleViewmodelDrawCached(ID3D11DeviceContext* context,
                                            ID3D11Texture2D* expectedDepthTex,
                                            ID3D11DepthStencilView* expectedDsv,
                                            bool onFoot,
                                            const WeaponCaptureShadowHint* shadowHint = nullptr);
    bool isOpaqueVisibleSkinnedNpcDrawCached(ID3D11DeviceContext* context,
                                             ID3D11Texture2D* expectedDepthTex,
                                             ID3D11DepthStencilView* expectedDsv,
                                             bool rejectDynamicStencil = false,
                                             const WeaponCaptureShadowHint* shadowHint = nullptr);
    VsMotionClass classifyVsCached(ID3D11VertexShader* vs, uint64_t vsHash);
    void recordTrackedShipInstance(uint32_t startInstance) noexcept;
    bool isTrackedShipInstance(uint32_t startInstance) const noexcept;
    void observeShipSeedBuffers(ID3D11DeviceContext* context, uint32_t startInstance, uint32_t instanceCount);
    void recordTrackedShipSphereLocked(const float pos[3], float radius) noexcept;
    void refreshHasTrackedShipsLocked() noexcept {
        const bool active =
            trackedShipInstanceCount_[0] > 0u || trackedShipInstanceCount_[1] > 0u ||
            trackedShipSphereCount_[0] > 0u || trackedShipSphereCount_[1] > 0u;
        hasTrackedShips_.store(active, std::memory_order_release);
    }
    bool isTrackedShipAttachmentDraw(ID3D11DeviceContext* context,
                                     uint32_t startInstance, uint32_t instanceCount) const;
    uint32_t computeObjectKey(uint32_t startInstance, uint32_t instanceCount) const noexcept;
    uint32_t vsFrameCacheLastEpoch_{0u};
    ID3D11GeometryShader* getOrCreateStreamOutGs(ID3D11VertexShader* vs, uint64_t vsHash);
    VsFrameCacheEntry vsFrameCache_[kVsFrameCacheSize]{};
    ID3D11VertexShader* lastVs_ = nullptr;
    uint64_t lastVsHash_ = 0u;
    uint8_t lastVsState_ = 0u;
    DsFrameCacheEntry dsFrameCache_[kStateCacheSize]{};
    BsFrameCacheEntry bsFrameCache_[kStateCacheSize]{};
    uint32_t trackedShipInstances_[2][kMaxTrackedShipInstances]{};
    uint32_t trackedShipInstanceCount_[2]{};
    TrackedShipSphere trackedShipSpheres_[2][kMaxTrackedShipSpheres]{};
    uint32_t trackedShipSphereCount_[2]{};
    struct Vb0BounceLease {
        ID3D11Resource* resource = nullptr;
        ID3D11DeviceContext* context = nullptr;
        void* realPtr = nullptr;
        uint32_t byteWidth = 0u;
        bool active = false;
        bool flushed = false;
        std::vector<uint8_t> ramBuffer;
    };
    mutable std::mutex shipPoolMutex_;
    std::atomic<uint64_t> curFrame_{0u};
    std::atomic<uint64_t> lastShipSeedFrame_{0u};
    std::atomic<ID3D11Resource*> observedVb0Res_{nullptr};
    std::atomic<uint32_t> observedVb0Bytes_{0u};
    std::atomic<ID3D11Resource*> observedT33Res_{nullptr};
    std::atomic<bool> vb0LeaseActive_{false};
    Vb0BounceLease vb0Lease_{};
    std::vector<uint32_t> vb0T33Indices_;
    std::atomic<size_t> vb0T33Count_{0u};
    std::vector<ShipPoolEntry> t33Snapshot_;
    std::atomic<bool> hasTrackedShips_{false};
    std::atomic<uint64_t> vsCacheEpoch_{1u};
    uint64_t seenVsCacheEpoch_ = 0u;
    std::atomic<uint64_t> bsCacheEpoch_{1u};
    uint64_t seenBsCacheEpoch_ = 0u;
    std::atomic<uint64_t> dsCacheEpoch_{1u};
    uint64_t seenDsCacheEpoch_ = 0u;
    std::unordered_map<uint64_t, VsMotionClass> vsClassCache_;
    std::unordered_map<uint64_t, Microsoft::WRL::ComPtr<ID3D11GeometryShader>> soGsCache_;
    std::vector<CapturedDraw> draws_[2];
    WeaponCaptureOrdinalTable captureOrdinals_;
    WeaponDrawMatcher resolveMatcher_;
    std::vector<MatchedPair> resolveWeaponPairs_;
    std::vector<MatchedPair> resolveNpcPairs_;
    std::vector<WeaponDrawMetaData> resolveMetaBatch_;
    std::vector<uint32_t> resolveDrawVerts_;
    uint32_t curSlot_ = 0;
    uint32_t writeCursorBytes_ = 0;
    UINT width_ = 0;
    UINT height_ = 0;
    UINT pendingWidth_ = 0;
    UINT pendingHeight_ = 0;
    float worldNear_ = kDefaultWorldNearM;
    float weaponNear_ = kDefaultWeaponNearM;
    bool hasResolvedMotion_ = false;
    uint32_t matchedDraws_ = 0;
    uint32_t matchedNpcDraws_ = 0;
};
#endif

} // namespace edpe
