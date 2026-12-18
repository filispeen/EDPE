#include "sampler_bias_manager.h"
#include "config.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace edpe {

namespace {
thread_local bool t_creatingInternalVariant = false;

struct ScopedInternalVariantFlag {
    bool prev;
    ScopedInternalVariantFlag() noexcept : prev(t_creatingInternalVariant) {
        t_creatingInternalVariant = true;
    }
    ~ScopedInternalVariantFlag() noexcept {
        t_creatingInternalVariant = prev;
    }
};
} // namespace

bool SamplerBiasManager::isCreatingInternalVariant() noexcept {
    return t_creatingInternalVariant;
}

SamplerBiasManager& SamplerBiasManager::instance() {
    // Heap-allocate intentionally so shutdown never releases D3D11 COM objects under LoaderLock.
    static auto* s_instance = new SamplerBiasManager();
    return *s_instance;
}

bool SamplerBiasManager::isEligibleDesc(const D3D11_SAMPLER_DESC& desc) {
    const bool isComparison = D3D11_DECODE_IS_COMPARISON_FILTER(desc.Filter);
    const bool isLinearMip = (D3D11_DECODE_MIP_FILTER(desc.Filter) == D3D11_FILTER_TYPE_LINEAR) ||
                             D3D11_DECODE_IS_ANISOTROPIC_FILTER(desc.Filter);
    const bool hasMipmaps = desc.MaxLOD > 0.5f;
    return !isComparison && isLinearMip && hasMipmaps;
}

float SamplerBiasManager::computeLiveMipLodBias(
    int backend, int mode, uint32_t renderWidth, uint32_t outputWidth, float userOffset) {
    if (backend == 0) return 0.0f;

    const float ratio = (renderWidth > 0 && outputWidth > 0)
        ? (static_cast<float>(renderWidth) / static_cast<float>(outputWidth))
        : Config::getTargetSsaaMultiplier(backend, mode);
    const float cleanOffset = std::isfinite(userOffset) ? std::clamp(userOffset, -2.0f, 2.0f) : 0.0f;
    if (backend == 3 && (ratio <= 0.0f || ratio >= 0.99f)) {
        // Native TAA (1.0x) must keep MipLODBias safe (>= -0.25) to avoid grazing-angle mip aliasing.
        return std::clamp(cleanOffset, -0.25f, 2.0f);
    }
    const float baseBias = (ratio > 0.0f && ratio < 1.0f) ? std::log2(ratio) : 0.0f;
    return std::clamp(baseBias + cleanOffset, -3.0f, 2.0f);
}

int SamplerBiasManager::quantizeBias(float bias) {
    const float clean = std::isfinite(bias) ? std::clamp(bias, -3.0f, 2.0f) : 0.0f;
    return static_cast<int>(std::lround(clean * 100.0f));
}

uint64_t SamplerBiasManager::makeVariantKey(int biasQ, bool forceAniso16x, bool nativeBiasGuard) {
    if (biasQ == 0 && !forceAniso16x && !nativeBiasGuard) {
        return 0ull;
    }
    const uint64_t biasedQ = static_cast<uint64_t>(static_cast<int64_t>(biasQ) + 100000ll);
    return (biasedQ << 2) | (forceAniso16x ? 1ull : 0ull) | (nativeBiasGuard ? 2ull : 0ull);
}

void SamplerBiasManager::setOriginalCreateSampler(CreateSamplerFn fn) {
    origCreateSampler_.store(fn, std::memory_order_release);
}

void SamplerBiasManager::registerSampler(
    ID3D11Device* device, const D3D11_SAMPLER_DESC& origDesc, ID3D11SamplerState* origSampler) {
    if (t_creatingInternalVariant || !device || !origSampler || !isEligibleDesc(origDesc)) return;

    std::lock_guard<std::mutex> lock(mutex_);
    const uint32_t n = count_.load(std::memory_order_relaxed);
    uint32_t slot = hashPtr(origSampler);
    uint32_t insertSlot = kHashTableSize;
    for (uint32_t probe = 0; probe < kHashTableSize; ++probe) {
        ID3D11SamplerState* k = hashTable_[slot].key.load(std::memory_order_relaxed);
        if (!k) {
            insertSlot = slot;
            break;
        }
        if (k == origSampler) {
            const uint32_t i = hashTable_[slot].index.load(std::memory_order_relaxed);
            if (i < n && (entries_[i].device != device ||
                std::memcmp(&entries_[i].origDesc, &origDesc, sizeof(D3D11_SAMPLER_DESC)) != 0)) {
                entries_[i].activeKey.store(0ull, std::memory_order_release);
                entries_[i].activeSampler.store(nullptr, std::memory_order_release);
                entries_[i].variants.clear();
                entries_[i].device = device;
                entries_[i].origDesc = origDesc;
            }
            return;
        }
        slot = (slot + 1u) & kHashMask;
    }

    if (n >= kMaxTrackedSamplers || insertSlot >= kHashTableSize) return;

    Entry& e = entries_[n];
    e.origSampler = origSampler;
    e.device = device;
    e.origDesc = origDesc;
    e.activeKey.store(0ull, std::memory_order_relaxed);
    e.activeSampler.store(nullptr, std::memory_order_relaxed);
    e.variants.clear();
    hashTable_[insertSlot].index.store(n, std::memory_order_relaxed);
    hashTable_[insertSlot].key.store(origSampler, std::memory_order_release);
    count_.store(n + 1, std::memory_order_release);
}

void SamplerBiasManager::refreshActiveVariantKey() noexcept {
    const uint64_t key = makeVariantKey(
        targetBiasQ_.load(std::memory_order_relaxed),
        forceAniso16x_.load(std::memory_order_relaxed),
        nativeTaaBiasGuard_.load(std::memory_order_relaxed));
    activeVariantKey_.store(key, std::memory_order_release);
}

void SamplerBiasManager::setTargetBias(float bias) {
    const float clean = std::isfinite(bias) ? std::clamp(bias, -3.0f, 2.0f) : 0.0f;
    const int q = quantizeBias(clean);
    targetBiasFloat_.store(static_cast<float>(q) * 0.01f, std::memory_order_relaxed);
    targetBiasQ_.store(q, std::memory_order_release);
    refreshActiveVariantKey();
}

float SamplerBiasManager::getTargetBias() const {
    return targetBiasFloat_.load(std::memory_order_relaxed);
}

int SamplerBiasManager::getTargetBiasQ() const {
    return targetBiasQ_.load(std::memory_order_acquire);
}

void SamplerBiasManager::setForceAniso16x(bool enable) {
    forceAniso16x_.store(enable, std::memory_order_release);
    refreshActiveVariantKey();
}

bool SamplerBiasManager::getForceAniso16x() const {
    return forceAniso16x_.load(std::memory_order_acquire);
}

void SamplerBiasManager::setNativeTaaBiasGuard(bool enable) {
    nativeTaaBiasGuard_.store(enable, std::memory_order_release);
    refreshActiveVariantKey();
}

bool SamplerBiasManager::getNativeTaaBiasGuard() const {
    return nativeTaaBiasGuard_.load(std::memory_order_acquire);
}

ID3D11SamplerState* SamplerBiasManager::getOrCreateVariantLocked(
    uint32_t entryIdx, int biasQ, bool forceAniso16x, bool nativeBiasGuard) {
    const uint64_t key = makeVariantKey(biasQ, forceAniso16x, nativeBiasGuard);
    if (entryIdx >= kMaxTrackedSamplers || key == 0ull) return nullptr;

    std::unique_lock<std::mutex> lock(mutex_);
    if (entryIdx >= count_.load(std::memory_order_relaxed)) return nullptr;

    Entry& entry = entries_[entryIdx];
    if (entry.activeKey.load(std::memory_order_relaxed) == key) {
        if (ID3D11SamplerState* cur = entry.activeSampler.load(std::memory_order_relaxed)) {
            return cur;
        }
    }

    auto it = entry.variants.find(key);
    if (it != entry.variants.end()) {
        ID3D11SamplerState* cached = it->second ? it->second.Get() : entry.origSampler;
        entry.activeSampler.store(cached, std::memory_order_release);
        entry.activeKey.store(key, std::memory_order_release);
        return cached;
    }

    const CreateSamplerFn createFn = origCreateSampler_.load(std::memory_order_acquire);
    ID3D11Device* const targetDevice = entry.device;
    if (!targetDevice || !createFn) return nullptr;

    D3D11_SAMPLER_DESC modDesc = entry.origDesc;
    if (forceAniso16x &&
        (modDesc.Filter == D3D11_FILTER_MIN_MAG_MIP_LINEAR ||
         modDesc.Filter == D3D11_FILTER_ANISOTROPIC) &&
        modDesc.MaxLOD > modDesc.MinLOD) {
        modDesc.Filter = D3D11_FILTER_ANISOTROPIC;
        modDesc.MaxAnisotropy = 16u;
    }

    if (nativeBiasGuard) {
        const float safeBase = std::max(entry.origDesc.MipLODBias, 0.0f);
        modDesc.MipLODBias = std::clamp(
            safeBase + static_cast<float>(biasQ) * 0.01f, -0.25f, 15.99f);
    } else {
        modDesc.MipLODBias = std::clamp(
            entry.origDesc.MipLODBias + static_cast<float>(biasQ) * 0.01f, -15.99f, 15.99f);
    }

    if (std::memcmp(&modDesc, &entry.origDesc, sizeof(D3D11_SAMPLER_DESC)) == 0) {
        entry.variants.emplace(key, Microsoft::WRL::ComPtr<ID3D11SamplerState>{});
        entry.activeSampler.store(entry.origSampler, std::memory_order_release);
        entry.activeKey.store(key, std::memory_order_release);
        return entry.origSampler;
    }

    // Release mutex_ and mark thread-local reentrancy before calling CreateSamplerState:
    // wrappers like EDHM/3Dmigoto HackerDevice forward CreateSamplerState to the underlying
    // System32 ID3D11Device, which re-enters observedCreateSamplerState -> registerSampler.
    lock.unlock();
    ID3D11SamplerState* createdRaw = nullptr;
    HRESULT createHr = E_FAIL;
    {
        ScopedInternalVariantFlag creatingGuard;
        createHr = createFn(targetDevice, &modDesc, &createdRaw);
    }
    if (FAILED(createHr) || !createdRaw) {
        return nullptr;
    }

    Microsoft::WRL::ComPtr<ID3D11SamplerState> holder;
    holder.Attach(createdRaw);

    lock.lock();
    if (entryIdx >= count_.load(std::memory_order_relaxed) || entries_[entryIdx].device != targetDevice) {
        return nullptr;
    }
    Entry& lockedEntry = entries_[entryIdx];
    auto existingIt = lockedEntry.variants.find(key);
    if (existingIt != lockedEntry.variants.end() && existingIt->second) {
        ID3D11SamplerState* cached = existingIt->second.Get();
        lockedEntry.activeSampler.store(cached, std::memory_order_release);
        lockedEntry.activeKey.store(key, std::memory_order_release);
        return cached;
    }
    lockedEntry.variants.emplace(key, holder);
    lockedEntry.activeSampler.store(holder.Get(), std::memory_order_release);
    lockedEntry.activeKey.store(key, std::memory_order_release);
    return holder.Get();
}

bool SamplerBiasManager::remapSamplers(
    UINT numSamplers, ID3D11SamplerState* const* inSamplers, ID3D11SamplerState** outSamplers) {
    const uint64_t key = activeVariantKey_.load(std::memory_order_acquire);
    if (key == 0ull || !inSamplers || !outSamplers || numSamplers == 0) {
        return false;
    }
    const uint32_t n = std::min<uint32_t>(count_.load(std::memory_order_acquire), kMaxTrackedSamplers);
    if (n == 0) {
        return false;
    }

    bool replaced = false;
    for (UINT i = 0; i < numSamplers; ++i) {
        ID3D11SamplerState* const s = inSamplers[i];
        outSamplers[i] = s;
        if (!s) continue;

        uint32_t slot = hashPtr(s);
        for (uint32_t probe = 0; probe < kHashTableSize; ++probe) {
            ID3D11SamplerState* k = hashTable_[slot].key.load(std::memory_order_acquire);
            if (!k) break;
            if (k == s) {
                const uint32_t j = hashTable_[slot].index.load(std::memory_order_relaxed);
                if (j < n) {
                    Entry& entry = entries_[j];
                    ID3D11SamplerState* biased = nullptr;
                    if (entry.activeKey.load(std::memory_order_acquire) == key) {
                        biased = entry.activeSampler.load(std::memory_order_acquire);
                    }
                    if (!biased) {
                        biased = getOrCreateVariantLocked(
                            j,
                            targetBiasQ_.load(std::memory_order_acquire),
                            forceAniso16x_.load(std::memory_order_acquire),
                            nativeTaaBiasGuard_.load(std::memory_order_acquire));
                    }
                    if (biased && biased != s) {
                        outSamplers[i] = biased;
                        replaced = true;
                    }
                }
                break;
            }
            slot = (slot + 1u) & kHashMask;
        }
    }

    if (replaced) {
        remappedCallCount_.fetch_add(1, std::memory_order_relaxed);
    }
    return replaced;
}

uint32_t SamplerBiasManager::trackedCount() const {
    return count_.load(std::memory_order_acquire);
}

uint32_t SamplerBiasManager::remappedCallCount() const {
    return remappedCallCount_.load(std::memory_order_acquire);
}

void SamplerBiasManager::resetForTests() {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint32_t n = std::min<uint32_t>(count_.load(std::memory_order_relaxed), kMaxTrackedSamplers);
    for (uint32_t i = 0; i < n; ++i) {
        entries_[i].activeKey.store(0ull, std::memory_order_relaxed);
        entries_[i].activeSampler.store(nullptr, std::memory_order_relaxed);
        entries_[i].variants.clear();
        entries_[i].origSampler = nullptr;
        entries_[i].device = nullptr;
        entries_[i].origDesc = {};
    }
    for (auto& h : hashTable_) {
        h.key.store(nullptr, std::memory_order_relaxed);
        h.index.store(kEmptySlot, std::memory_order_relaxed);
    }
    count_.store(0, std::memory_order_release);
    targetBiasQ_.store(0, std::memory_order_release);
    targetBiasFloat_.store(0.0f, std::memory_order_relaxed);
    forceAniso16x_.store(false, std::memory_order_release);
    nativeTaaBiasGuard_.store(false, std::memory_order_release);
    activeVariantKey_.store(0ull, std::memory_order_release);
    remappedCallCount_.store(0, std::memory_order_relaxed);
    origCreateSampler_.store(nullptr, std::memory_order_release);
}

} // namespace edpe
