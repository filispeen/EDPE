#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#ifdef _WIN32
#include <d3d11.h>
#include <wrl/client.h>
#endif

namespace edpe {

#ifdef _WIN32

struct TransientPoolStats {
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t overlapAllocs = 0;
    uint64_t evictions = 0;
    uint64_t totalCreated = 0;
    size_t pooledCount = 0;
    size_t activeLeases = 0;
};

// Thread-safe refcounted pool for strictly non-overlapping transient scratch textures.
// Never returns an in-use slot (allocates a distinct texture on overlap).
// All unleased COM resources are released immediately on reset(), device change, or idle eviction.
class TransientSurfacePool {
public:
    static constexpr size_t kMaxPooledSlots = 32;
    static constexpr uint32_t kDefaultMaxIdleFrames = 120u;

    struct SurfaceKey {
        UINT width = 0;
        UINT height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        UINT bindFlags = 0;

        bool operator==(const SurfaceKey& rhs) const noexcept = default;
    };

    struct SurfaceSlot {
        SurfaceKey key{};
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
        bool inUse = false;
        uint32_t idleFrames = 0;
    };

    class Lease {
    public:
        Lease() noexcept = default;
        ~Lease() noexcept { release(); }

        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;

        Lease(Lease&& other) noexcept
            : pool_(other.pool_),
              poolEpoch_(other.poolEpoch_),
              slot_(std::move(other.slot_)),
              pooled_(other.pooled_) {
            other.pool_ = nullptr;
            other.poolEpoch_ = 0;
            other.pooled_ = false;
        }

        Lease& operator=(Lease&& other) noexcept {
            if (this != &other) {
                release();
                pool_ = other.pool_;
                poolEpoch_ = other.poolEpoch_;
                slot_ = std::move(other.slot_);
                pooled_ = other.pooled_;
                other.pool_ = nullptr;
                other.poolEpoch_ = 0;
                other.pooled_ = false;
            }
            return *this;
        }

        bool valid() const noexcept { return slot_ != nullptr && slot_->texture != nullptr; }
        explicit operator bool() const noexcept { return valid(); }

        ID3D11Texture2D* texture() const noexcept { return slot_ ? slot_->texture.Get() : nullptr; }
        ID3D11RenderTargetView* rtv() const noexcept { return slot_ ? slot_->rtv.Get() : nullptr; }
        ID3D11ShaderResourceView* srv() const noexcept { return slot_ ? slot_->srv.Get() : nullptr; }
        ID3D11UnorderedAccessView* uav() const noexcept { return slot_ ? slot_->uav.Get() : nullptr; }
        SurfaceKey key() const noexcept { return slot_ ? slot_->key : SurfaceKey{}; }

        void release() noexcept {
            if (!slot_) {
                return;
            }
            if (pool_) {
                pool_->releaseSlot(poolEpoch_, slot_, pooled_);
            }
            slot_.reset();
            pool_ = nullptr;
            poolEpoch_ = 0;
            pooled_ = false;
        }

    private:
        friend class TransientSurfacePool;

        Lease(TransientSurfacePool* pool, uint64_t poolEpoch, std::shared_ptr<SurfaceSlot> slot, bool pooled) noexcept
            : pool_(pool), poolEpoch_(poolEpoch), slot_(std::move(slot)), pooled_(pooled) {}

        TransientSurfacePool* pool_ = nullptr;
        uint64_t poolEpoch_ = 0;
        std::shared_ptr<SurfaceSlot> slot_;
        bool pooled_ = false;
    };

    static TransientSurfacePool& instance() {
        static TransientSurfacePool s_pool;
        return s_pool;
    }

    Lease acquire(ID3D11Device* device,
                  UINT width,
                  UINT height,
                  DXGI_FORMAT format,
                  UINT bindFlags,
                  const char* debugName = nullptr) {
        if (!device || width == 0 || height == 0 || format == DXGI_FORMAT_UNKNOWN || bindFlags == 0) {
            return {};
        }

        const SurfaceKey key{width, height, format, bindFlags};
        bool enabledSnapshot = false;
        uint64_t epochSnapshot = 0;
        bool hadMatchingInUse = false;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (device_.Get() != device) {
                resetLocked();
                device_ = device;
            }
            enabledSnapshot = enabled_;
            epochSnapshot = epoch_;
            if (enabledSnapshot) {
                for (auto& slot : slots_) {
                    if (slot && slot->key == key) {
                        if (!slot->inUse) {
                            slot->inUse = true;
                            slot->idleFrames = 0;
                            ++hits_;
                            ++activeLeases_;
                            return Lease(this, epochSnapshot, slot, true);
                        }
                        hadMatchingInUse = true;
                    }
                }
            }
        }

        // Create texture and views outside the lock to avoid holding mutex across driver calls.
        auto newSlot = std::make_shared<SurfaceSlot>();
        newSlot->key = key;

        D3D11_TEXTURE2D_DESC td{};
        td.Width = width;
        td.Height = height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = format;
        td.SampleDesc.Count = 1;
        td.SampleDesc.Quality = 0;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = bindFlags;

        if (FAILED(device->CreateTexture2D(&td, nullptr, &newSlot->texture)) || !newSlot->texture) {
            return {};
        }

        if (debugName && debugName[0] != '\0') {
            newSlot->texture->SetPrivateData(
                WKPDID_D3DDebugObjectName,
                static_cast<UINT>(std::char_traits<char>::length(debugName)),
                debugName);
        }

        if ((bindFlags & D3D11_BIND_RENDER_TARGET) != 0) {
            D3D11_RENDER_TARGET_VIEW_DESC rd{};
            rd.Format = format;
            rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            rd.Texture2D.MipSlice = 0;
            if (FAILED(device->CreateRenderTargetView(newSlot->texture.Get(), &rd, &newSlot->rtv)) ||
                !newSlot->rtv) {
                return {};
            }
        }

        if ((bindFlags & D3D11_BIND_SHADER_RESOURCE) != 0) {
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = format;
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MostDetailedMip = 0;
            sd.Texture2D.MipLevels = 1;
            if (FAILED(device->CreateShaderResourceView(newSlot->texture.Get(), &sd, &newSlot->srv)) ||
                !newSlot->srv) {
                return {};
            }
        }

        if ((bindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = format;
            ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            ud.Texture2D.MipSlice = 0;
            if (FAILED(device->CreateUnorderedAccessView(newSlot->texture.Get(), &ud, &newSlot->uav)) ||
                !newSlot->uav) {
                return {};
            }
        }

        std::lock_guard<std::mutex> lock(mutex_);
        ++misses_;
        ++totalCreated_;
        if (hadMatchingInUse) {
            ++overlapAllocs_;
        }
        newSlot->inUse = true;
        newSlot->idleFrames = 0;
        ++activeLeases_;

        // If the pool was reset/device changed during creation or is disabled/full,
        // hand back an unpooled lease so its COM objects destroy cleanly on release.
        const bool canPool = enabled_ && epoch_ == epochSnapshot &&
                             device_.Get() == device && slots_.size() < kMaxPooledSlots;
        if (canPool) {
            slots_.push_back(newSlot);
            return Lease(this, epochSnapshot, std::move(newSlot), true);
        }
        return Lease(this, epochSnapshot, std::move(newSlot), false);
    }

    void tickFrame() noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (maxIdleFrames_ == 0 || slots_.empty()) {
            return;
        }
        size_t writeIdx = 0;
        for (size_t i = 0; i < slots_.size(); ++i) {
            auto& slot = slots_[i];
            if (!slot) {
                continue;
            }
            if (!slot->inUse) {
                ++slot->idleFrames;
                if (slot->idleFrames >= maxIdleFrames_) {
                    ++evictions_;
                    slot.reset();
                    continue;
                }
            }
            if (writeIdx != i) {
                slots_[writeIdx] = std::move(slot);
            }
            ++writeIdx;
        }
        slots_.resize(writeIdx);
    }

    void reset() noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        resetLocked();
    }

    void setEnabled(bool enabled) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (enabled_ != enabled) {
            enabled_ = enabled;
            if (!enabled_) {
                resetLocked();
            }
        }
    }

    bool isEnabled() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return enabled_;
    }

    void setMaxIdleFrames(uint32_t frames) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        maxIdleFrames_ = frames;
        for (auto& slot : slots_) {
            if (slot && !slot->inUse && (maxIdleFrames_ == 0 || slot->idleFrames >= maxIdleFrames_)) {
                slot->idleFrames = 0;
            }
        }
    }

    uint32_t maxIdleFrames() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return maxIdleFrames_;
    }

    TransientPoolStats stats() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        TransientPoolStats out{};
        out.hits = hits_;
        out.misses = misses_;
        out.overlapAllocs = overlapAllocs_;
        out.evictions = evictions_;
        out.totalCreated = totalCreated_;
        out.pooledCount = slots_.size();
        out.activeLeases = activeLeases_;
        return out;
    }

    void resetStats() noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        hits_ = 0;
        misses_ = 0;
        overlapAllocs_ = 0;
        evictions_ = 0;
        totalCreated_ = 0;
    }

private:
    void resetLocked() noexcept {
        ++epoch_;
        slots_.clear();
        device_.Reset();
    }

    void releaseSlot(uint64_t leaseEpoch, const std::shared_ptr<SurfaceSlot>& slot, bool pooled) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (activeLeases_ > 0) {
            --activeLeases_;
        }
        if (!pooled || leaseEpoch != epoch_ || !slot) {
            return;
        }
        assert(slot->inUse && "TransientSurfacePool double-release detected");
        if (slot->inUse) {
            slot->inUse = false;
            slot->idleFrames = 0;
        }
    }

    mutable std::mutex mutex_;
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    std::vector<std::shared_ptr<SurfaceSlot>> slots_;
    uint64_t epoch_ = 1;
    bool enabled_ = true;
    uint32_t maxIdleFrames_ = kDefaultMaxIdleFrames;
    uint64_t hits_ = 0;
    uint64_t misses_ = 0;
    uint64_t overlapAllocs_ = 0;
    uint64_t evictions_ = 0;
    uint64_t totalCreated_ = 0;
    size_t activeLeases_ = 0;
};

#endif // _WIN32

} // namespace edpe
