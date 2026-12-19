#pragma once

#include "station_opt_core.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <d3d11.h>
#include <wrl/client.h>
#endif

namespace edpe::vis02 {

// DXGI_FORMAT & D3D11_BIND_FLAG integer constants kept header-portable so
// promotion math, format mapping, and unit tests compile on both Linux (g++) and Windows (MSVC).
inline constexpr uint32_t kDxgiFormatUnknown = 0u;
inline constexpr uint32_t kDxgiFormatR32Typeless = 39u;
inline constexpr uint32_t kDxgiFormatD32Float = 40u;
inline constexpr uint32_t kDxgiFormatR32Float = 41u;
inline constexpr uint32_t kDxgiFormatR24G8Typeless = 44u;
inline constexpr uint32_t kDxgiFormatD24UnormS8Uint = 45u;
inline constexpr uint32_t kDxgiFormatR24UnormX8Typeless = 46u;
inline constexpr uint32_t kDxgiFormatR16TypelessFmt = 53u;
inline constexpr uint32_t kDxgiFormatD16UnormFmt = 55u;
inline constexpr uint32_t kDxgiFormatR16Unorm = 56u;

inline constexpr uint32_t kBindShaderResourceFlag = 0x8u;
inline constexpr uint32_t kBindDepthStencilFlag = 0x40u;

enum class ShadowAtlasPrecisionMode : int {
    Off = 0,
    R24G8 = 1,
    R32 = 2,
};

inline constexpr ShadowAtlasPrecisionMode sanitizeShadowAtlasPrecisionMode(int raw) noexcept {
    switch (raw) {
        case 1: return ShadowAtlasPrecisionMode::R24G8;
        case 2: return ShadowAtlasPrecisionMode::R32;
        default: return ShadowAtlasPrecisionMode::Off;
    }
}

inline constexpr const char* shadowAtlasPrecisionModeName(ShadowAtlasPrecisionMode mode) noexcept {
    switch (mode) {
        case ShadowAtlasPrecisionMode::R24G8: return "R24G8";
        case ShadowAtlasPrecisionMode::R32: return "R32";
        case ShadowAtlasPrecisionMode::Off:
        default: return "Off";
    }
}

struct ShadowAtlasTextureDesc {
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t mipLevels = 0u;
    uint32_t arraySize = 0u;
    uint32_t format = 0u;
    uint32_t sampleCount = 0u;
    uint32_t bindFlags = 0u;
};

// Pure promotion gate for Pass 06 directional sun-shadow atlas textures.
// Strictly requires typeless 16-bit depth (R16_TYPELESS), single-sample, single-mip,
// single-slice, both DEPTH_STENCIL and SHADER_RESOURCE bind flags, and a known
// Cobra directional sun-shadow atlas resolution.
inline constexpr bool shouldPromoteShadowAtlas(
    const ShadowAtlasTextureDesc& desc,
    ShadowAtlasPrecisionMode mode) noexcept {
    if (mode == ShadowAtlasPrecisionMode::Off) {
        return false;
    }
    constexpr uint32_t kRequiredBind = kBindDepthStencilFlag | kBindShaderResourceFlag;
    return desc.format == kDxgiFormatR16TypelessFmt &&
           desc.sampleCount == 1u &&
           desc.mipLevels == 1u &&
           desc.arraySize == 1u &&
           ((desc.bindFlags & kRequiredBind) == kRequiredBind) &&
           edpe::station_opt::isSunShadowAtlasSize(desc.width, desc.height);
}

#ifdef _WIN32
inline bool shouldPromoteShadowAtlas(
    const D3D11_TEXTURE2D_DESC& desc,
    ShadowAtlasPrecisionMode mode) noexcept {
    ShadowAtlasTextureDesc portable{};
    portable.width = desc.Width;
    portable.height = desc.Height;
    portable.mipLevels = desc.MipLevels;
    portable.arraySize = desc.ArraySize;
    portable.format = static_cast<uint32_t>(desc.Format);
    portable.sampleCount = desc.SampleDesc.Count;
    portable.bindFlags = desc.BindFlags;
    return shouldPromoteShadowAtlas(portable, mode);
}
#endif

inline constexpr uint32_t promotedTextureFormat(ShadowAtlasPrecisionMode mode) noexcept {
    switch (mode) {
        case ShadowAtlasPrecisionMode::R24G8: return kDxgiFormatR24G8Typeless;
        case ShadowAtlasPrecisionMode::R32: return kDxgiFormatR32Typeless;
        case ShadowAtlasPrecisionMode::Off:
        default: return kDxgiFormatR16TypelessFmt;
    }
}

inline constexpr uint32_t mapPromotedDsvFormat(
    uint32_t originalFormat,
    ShadowAtlasPrecisionMode mode) noexcept {
    if (mode == ShadowAtlasPrecisionMode::Off) {
        return originalFormat;
    }
    if (originalFormat == kDxgiFormatUnknown ||
        originalFormat == kDxgiFormatD16UnormFmt ||
        originalFormat == kDxgiFormatR16TypelessFmt) {
        return (mode == ShadowAtlasPrecisionMode::R24G8)
                   ? kDxgiFormatD24UnormS8Uint
                   : kDxgiFormatD32Float;
    }
    return originalFormat;
}

inline constexpr uint32_t mapPromotedSrvFormat(
    uint32_t originalFormat,
    ShadowAtlasPrecisionMode mode) noexcept {
    if (mode == ShadowAtlasPrecisionMode::Off) {
        return originalFormat;
    }
    if (originalFormat == kDxgiFormatUnknown ||
        originalFormat == kDxgiFormatR16Unorm ||
        originalFormat == kDxgiFormatR16TypelessFmt) {
        return (mode == ShadowAtlasPrecisionMode::R24G8)
                   ? kDxgiFormatR24UnormX8Typeless
                   : kDxgiFormatR32Float;
    }
    return originalFormat;
}

// Formats accepted as Pass 06 directional sun-shadow DSVs by SunShadowCascadeTracker
// (covers vanilla D16 plus promoted R24G8 / R32 formats).
inline constexpr bool isSunShadowDsvFormat(uint32_t format) noexcept {
    return format == kDxgiFormatR16TypelessFmt ||
           format == kDxgiFormatD16UnormFmt ||
           format == kDxgiFormatR24G8Typeless ||
           format == kDxgiFormatD24UnormS8Uint ||
           format == kDxgiFormatR32Typeless ||
           format == kDxgiFormatD32Float;
}

inline constexpr bool is16BitShadowFormat(uint32_t format) noexcept {
    return format == kDxgiFormatR16TypelessFmt ||
           format == kDxgiFormatD16UnormFmt ||
           format == kDxgiFormatR16Unorm;
}

// D3D11 UNORM depth bias step scales inversely with 2^bits:
// moving from D16_UNORM (2^-16) to D24_UNORM_S8_UINT (2^-24) multiplies integer
// DepthBias by 2^(24 - 16) = 256, clamped to int32_t range.
inline constexpr int32_t scaleDepthBiasForR24G8(int32_t depthBias) noexcept {
    const int64_t scaled = static_cast<int64_t>(depthBias) * 256LL;
    constexpr int64_t kMin = static_cast<int64_t>(std::numeric_limits<int32_t>::min());
    constexpr int64_t kMax = static_cast<int64_t>(std::numeric_limits<int32_t>::max());
    if (scaled < kMin) return std::numeric_limits<int32_t>::min();
    if (scaled > kMax) return std::numeric_limits<int32_t>::max();
    return static_cast<int32_t>(scaled);
}

inline constexpr bool needsCompanionRasterizerState(
    ShadowAtlasPrecisionMode mode,
    int32_t depthBias) noexcept {
    return mode == ShadowAtlasPrecisionMode::R24G8 && depthBias != 0;
}

// Checks whether a CopyResource / CopySubresourceRegion between two textures would
// violate format compatibility because one side is a promoted shadow atlas and the
// other side is a non-promoted 16-bit texture (or mismatched promoted mode).
inline constexpr bool isIncompatibleShadowAtlasCopy(
    ShadowAtlasPrecisionMode dstPromotedMode,
    uint32_t dstFormat,
    ShadowAtlasPrecisionMode srcPromotedMode,
    uint32_t srcFormat) noexcept {
    const bool dstPromoted = (dstPromotedMode != ShadowAtlasPrecisionMode::Off);
    const bool srcPromoted = (srcPromotedMode != ShadowAtlasPrecisionMode::Off);
    if (!dstPromoted && !srcPromoted) {
        return false;
    }
    if (dstPromoted && srcPromoted) {
        return dstPromotedMode != srcPromotedMode;
    }
    const uint32_t otherFormat = dstPromoted ? srcFormat : dstFormat;
    const ShadowAtlasPrecisionMode activeMode = dstPromoted ? dstPromotedMode : srcPromotedMode;
    return is16BitShadowFormat(otherFormat) ||
           otherFormat != promotedTextureFormat(activeMode);
}

// ABA-safe registry of promoted Pass 06 sun-shadow textures and R24G8 companion
// rasterizer states. Never retains ComPtr<ID3D11Texture2D> or ComPtr<ID3D11RasterizerState>
// to the game's original objects; automatic eviction on destruction uses a generation-tagged
// destroy sentinel attached via ID3D11DeviceChild::SetPrivateDataInterface on Windows.
class ShadowAtlasUpgradeRegistry {
private:
    struct PromotedEntry {
        ShadowAtlasPrecisionMode mode = ShadowAtlasPrecisionMode::Off;
        uint64_t generation = 0u;
    };

    struct CompanionRsEntry {
        void* companionRs = nullptr;
        uint64_t generation = 0u;
        bool ownsComRef = false;
    };

    struct CoreState {
        mutable std::mutex mutex;
        uint64_t nextGeneration = 0u;
        std::unordered_map<uintptr_t, PromotedEntry> promotedTextures;
        std::unordered_map<uintptr_t, CompanionRsEntry> companionRs;
        std::atomic<size_t> promotedCount{0u};
        std::atomic<size_t> companionRsCount{0u};
        std::atomic<bool> copyMismatchDetected{false};
    };

public:
    static ShadowAtlasUpgradeRegistry& instance() noexcept {
        static ShadowAtlasUpgradeRegistry s_instance;
        return s_instance;
    }

    ShadowAtlasUpgradeRegistry() : state_(std::make_shared<CoreState>()) {}

    ~ShadowAtlasUpgradeRegistry() {
        reset();
    }

    ShadowAtlasUpgradeRegistry(const ShadowAtlasUpgradeRegistry&) = delete;
    ShadowAtlasUpgradeRegistry& operator=(const ShadowAtlasUpgradeRegistry&) = delete;

    // Portable key-level API (used directly by unit tests and wrapped by _WIN32 COM helpers).
    uint64_t registerPromotedTextureKey(uintptr_t texKey, ShadowAtlasPrecisionMode mode) {
        if (texKey == 0u || mode == ShadowAtlasPrecisionMode::Off) {
            return 0u;
        }
        std::lock_guard<std::mutex> lock(state_->mutex);
        const uint64_t gen = ++state_->nextGeneration;
        state_->promotedTextures[texKey] = PromotedEntry{mode, gen};
        state_->promotedCount.store(state_->promotedTextures.size(), std::memory_order_release);
        return gen;
    }

    void unregisterPromotedTextureKey(uintptr_t texKey, uint64_t generation) {
        if (texKey == 0u || generation == 0u) return;
        erasePromoted(*state_, texKey, generation);
    }

    ShadowAtlasPrecisionMode lookupPromotedTextureKey(uintptr_t texKey) const noexcept {
        if (texKey == 0u ||
            state_->promotedCount.load(std::memory_order_acquire) == 0u) {
            return ShadowAtlasPrecisionMode::Off;
        }
        std::lock_guard<std::mutex> lock(state_->mutex);
        auto it = state_->promotedTextures.find(texKey);
        return (it != state_->promotedTextures.end()) ? it->second.mode
                                                      : ShadowAtlasPrecisionMode::Off;
    }

    bool hasPromotedTextures() const noexcept {
        return state_->promotedCount.load(std::memory_order_acquire) > 0u;
    }

    size_t promotedTextureCount() const noexcept {
        return state_->promotedCount.load(std::memory_order_acquire);
    }

    uint64_t registerCompanionRsKey(uintptr_t origRsKey, void* companionRs, bool ownsComRef = false) {
        if (origRsKey == 0u || companionRs == nullptr) {
            return 0u;
        }
        void* replacedCompanion = nullptr;
        bool replacedOwnsComRef = false;
        uint64_t gen = 0u;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            gen = ++state_->nextGeneration;
            auto it = state_->companionRs.find(origRsKey);
            if (it != state_->companionRs.end()) {
                replacedCompanion = it->second.companionRs;
                replacedOwnsComRef = it->second.ownsComRef;
                it->second = CompanionRsEntry{companionRs, gen, ownsComRef};
            } else {
                state_->companionRs.emplace(origRsKey, CompanionRsEntry{companionRs, gen, ownsComRef});
            }
            state_->companionRsCount.store(state_->companionRs.size(), std::memory_order_release);
        }
        releaseCompanionRaw(replacedCompanion, replacedOwnsComRef);
        return gen;
    }

    void unregisterCompanionRsKey(uintptr_t origRsKey, uint64_t generation) {
        if (origRsKey == 0u || generation == 0u) return;
        eraseCompanionRs(*state_, origRsKey, generation);
    }

    void* lookupCompanionRsKeyRaw(uintptr_t origRsKey) const noexcept {
        if (origRsKey == 0u ||
            state_->companionRsCount.load(std::memory_order_acquire) == 0u) {
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(state_->mutex);
        auto it = state_->companionRs.find(origRsKey);
        return (it != state_->companionRs.end()) ? it->second.companionRs : nullptr;
    }

    bool hasCompanionRs() const noexcept {
        return state_->companionRsCount.load(std::memory_order_acquire) > 0u;
    }

    size_t companionRsCount() const noexcept {
        return state_->companionRsCount.load(std::memory_order_acquire);
    }

    bool markCopyMismatchOnce() noexcept {
        return !state_->copyMismatchDetected.exchange(true, std::memory_order_acq_rel);
    }

    bool copyMismatchDetected() const noexcept {
        return state_->copyMismatchDetected.load(std::memory_order_acquire);
    }

    void reset() {
        std::vector<std::pair<void*, bool>> toRelease;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->promotedTextures.clear();
            state_->promotedCount.store(0u, std::memory_order_release);
            toRelease.reserve(state_->companionRs.size());
            for (const auto& kv : state_->companionRs) {
                if (kv.second.companionRs && kv.second.ownsComRef) {
                    toRelease.emplace_back(kv.second.companionRs, true);
                }
            }
            state_->companionRs.clear();
            state_->companionRsCount.store(0u, std::memory_order_release);
            state_->copyMismatchDetected.store(false, std::memory_order_release);
        }
        for (const auto& item : toRelease) {
            releaseCompanionRaw(item.first, item.second);
        }
    }

    // Portable RAII sentinel for unit tests on Linux/Windows simulating D3D11
    // SetPrivateDataInterface destruction callbacks without COM dependencies.
    class PortableTextureSentinel {
    public:
        PortableTextureSentinel() = default;

        ~PortableTextureSentinel() {
            fire();
        }

        PortableTextureSentinel(const PortableTextureSentinel&) = delete;
        PortableTextureSentinel& operator=(const PortableTextureSentinel&) = delete;

        PortableTextureSentinel(PortableTextureSentinel&& other) noexcept
            : state_(std::move(other.state_)), key_(other.key_), gen_(other.gen_) {
            other.key_ = 0u;
            other.gen_ = 0u;
        }

        PortableTextureSentinel& operator=(PortableTextureSentinel&& other) noexcept {
            if (this != &other) {
                fire();
                state_ = std::move(other.state_);
                key_ = other.key_;
                gen_ = other.gen_;
                other.key_ = 0u;
                other.gen_ = 0u;
            }
            return *this;
        }

        void fire() noexcept {
            if (key_ != 0u && gen_ != 0u) {
                if (auto s = state_.lock()) {
                    erasePromoted(*s, key_, gen_);
                }
                key_ = 0u;
                gen_ = 0u;
            }
        }

    private:
        friend class ShadowAtlasUpgradeRegistry;
        std::weak_ptr<CoreState> state_;
        uintptr_t key_ = 0u;
        uint64_t gen_ = 0u;
    };

    PortableTextureSentinel registerPromotedTextureWithSentinel(
        uintptr_t texKey,
        ShadowAtlasPrecisionMode mode) {
        PortableTextureSentinel s;
        const uint64_t gen = registerPromotedTextureKey(texKey, mode);
        if (gen != 0u) {
            s.state_ = state_;
            s.key_ = texKey;
            s.gen_ = gen;
        }
        return s;
    }

#ifdef _WIN32
    // Unique GUIDs for SetPrivateDataInterface destroy sentinels.
    static constexpr GUID kPromotedTexSentinelGuid = {
        0x7a4e91c2u, 0x3b84u, 0x4d1au,
        {0x9fu, 0x12u, 0x5cu, 0x88u, 0x41u, 0x0eu, 0x6bu, 0x3du}
    };
    static constexpr GUID kCompanionRsSentinelGuid = {
        0x8b5fa2d3u, 0x4c95u, 0x4e2bu,
        {0xa0u, 0x23u, 0x6du, 0x99u, 0x52u, 0x1fu, 0x7cu, 0x4eu}
    };

    void registerPromotedTexture(ID3D11Texture2D* tex, ShadowAtlasPrecisionMode mode) {
        if (!tex || mode == ShadowAtlasPrecisionMode::Off) return;
        const uintptr_t key = reinterpret_cast<uintptr_t>(static_cast<ID3D11Resource*>(tex));
        const uint64_t gen = registerPromotedTextureKey(key, mode);
        if (gen == 0u) return;
        auto* sentinel = new (std::nothrow) ComDestroySentinel(state_, key, gen, /*isRs=*/false);
        if (!sentinel) {
            unregisterPromotedTextureKey(key, gen);
            return;
        }
        const HRESULT hr = tex->SetPrivateDataInterface(kPromotedTexSentinelGuid, sentinel);
        sentinel->Release();
        if (FAILED(hr)) {
            unregisterPromotedTextureKey(key, gen);
        }
    }

    ShadowAtlasPrecisionMode lookupPromotedResource(ID3D11Resource* resource) const noexcept {
        if (!resource) return ShadowAtlasPrecisionMode::Off;
        return lookupPromotedTextureKey(reinterpret_cast<uintptr_t>(resource));
    }

    // Takes ownership of 1 reference on companionRs (calls AddRef internally).
    void registerCompanionRs(ID3D11RasterizerState* origRs, ID3D11RasterizerState* companionRs) {
        if (!origRs || !companionRs) return;
        companionRs->AddRef();
        const uintptr_t key = reinterpret_cast<uintptr_t>(origRs);
        const uint64_t gen = registerCompanionRsKey(key, static_cast<void*>(companionRs), /*ownsComRef=*/true);
        if (gen == 0u) {
            companionRs->Release();
            return;
        }
        auto* sentinel = new (std::nothrow) ComDestroySentinel(state_, key, gen, /*isRs=*/true);
        if (!sentinel) {
            unregisterCompanionRsKey(key, gen);
            return;
        }
        const HRESULT hr = origRs->SetPrivateDataInterface(kCompanionRsSentinelGuid, sentinel);
        sentinel->Release();
        if (FAILED(hr)) {
            unregisterCompanionRsKey(key, gen);
        }
    }

    Microsoft::WRL::ComPtr<ID3D11RasterizerState> lookupCompanionRs(
        ID3D11RasterizerState* origRs) const noexcept {
        Microsoft::WRL::ComPtr<ID3D11RasterizerState> out;
        if (!origRs || state_->companionRsCount.load(std::memory_order_acquire) == 0u) {
            return out;
        }
        std::lock_guard<std::mutex> lock(state_->mutex);
        auto it = state_->companionRs.find(reinterpret_cast<uintptr_t>(origRs));
        if (it != state_->companionRs.end() && it->second.companionRs) {
            out = static_cast<ID3D11RasterizerState*>(it->second.companionRs);
        }
        return out;
    }
#endif

private:
    static void releaseCompanionRaw(void* ptr, bool ownsComRef) noexcept {
#ifdef _WIN32
        if (ptr && ownsComRef) {
            static_cast<ID3D11RasterizerState*>(ptr)->Release();
        }
#else
        (void)ptr;
        (void)ownsComRef;
#endif
    }

    static void erasePromoted(CoreState& s, uintptr_t key, uint64_t gen) noexcept {
        std::lock_guard<std::mutex> lock(s.mutex);
        auto it = s.promotedTextures.find(key);
        if (it != s.promotedTextures.end() && it->second.generation == gen) {
            s.promotedTextures.erase(it);
            s.promotedCount.store(s.promotedTextures.size(), std::memory_order_release);
        }
    }

    static void eraseCompanionRs(CoreState& s, uintptr_t key, uint64_t gen) noexcept {
        void* toRelease = nullptr;
        bool ownsComRef = false;
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            auto it = s.companionRs.find(key);
            if (it != s.companionRs.end() && it->second.generation == gen) {
                toRelease = it->second.companionRs;
                ownsComRef = it->second.ownsComRef;
                s.companionRs.erase(it);
                s.companionRsCount.store(s.companionRs.size(), std::memory_order_release);
            }
        }
        releaseCompanionRaw(toRelease, ownsComRef);
    }

#ifdef _WIN32
    // Lightweight COM IUnknown sentinel attached via SetPrivateDataInterface.
    // Fires automatic registry eviction when D3D11 destroys the owning texture/RS.
    class ComDestroySentinel final : public IUnknown {
    public:
        ComDestroySentinel(std::weak_ptr<CoreState> state, uintptr_t key, uint64_t gen, bool isRs)
            : state_(std::move(state)), key_(key), gen_(gen), isRs_(isRs) {}

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
            if (!ppvObject) return E_POINTER;
            if (riid == __uuidof(IUnknown)) {
                *ppvObject = static_cast<IUnknown*>(this);
                AddRef();
                return S_OK;
            }
            *ppvObject = nullptr;
            return E_NOINTERFACE;
        }

        ULONG STDMETHODCALLTYPE AddRef() override {
            return static_cast<ULONG>(refCount_.fetch_add(1u, std::memory_order_relaxed) + 1u);
        }

        ULONG STDMETHODCALLTYPE Release() override {
            const uint32_t remaining = refCount_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
            if (remaining == 0u) {
                if (auto s = state_.lock()) {
                    if (isRs_) {
                        eraseCompanionRs(*s, key_, gen_);
                    } else {
                        erasePromoted(*s, key_, gen_);
                    }
                }
                delete this;
            }
            return static_cast<ULONG>(remaining);
        }

    private:
        std::atomic<uint32_t> refCount_{1u};
        std::weak_ptr<CoreState> state_;
        uintptr_t key_ = 0u;
        uint64_t gen_ = 0u;
        bool isRs_ = false;
    };
#endif

    std::shared_ptr<CoreState> state_;
};

} // namespace edpe::vis02
