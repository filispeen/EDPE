#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

#ifdef _WIN32
#include <d3d11.h>
#include <wrl/client.h>
#endif

namespace edpe {

struct CbUploadGlobalCounters {
    uint64_t uploads = 0u;
    uint64_t skips = 0u;
    uint64_t mapFailures = 0u;
};

// Lightweight global atomic counters across all CbUploadCache<T> instances (zero contention).
class CbUploadGlobalStats {
public:
    static CbUploadGlobalStats& instance() noexcept {
        static CbUploadGlobalStats s_inst;
        return s_inst;
    }

    void setEnabled(bool enabled) noexcept { enabled_.store(enabled, std::memory_order_relaxed); }
    bool isEnabled() const noexcept { return enabled_.load(std::memory_order_relaxed); }

    void recordUpload() noexcept {
        if (enabled_.load(std::memory_order_relaxed)) {
            uploads_.fetch_add(1u, std::memory_order_relaxed);
        }
    }
    void recordSkip() noexcept {
        if (enabled_.load(std::memory_order_relaxed)) {
            skips_.fetch_add(1u, std::memory_order_relaxed);
        }
    }
    void recordMapFailure() noexcept {
        if (enabled_.load(std::memory_order_relaxed)) {
            mapFailures_.fetch_add(1u, std::memory_order_relaxed);
        }
    }

    CbUploadGlobalCounters snapshot() const noexcept {
        return CbUploadGlobalCounters{
            uploads_.load(std::memory_order_relaxed),
            skips_.load(std::memory_order_relaxed),
            mapFailures_.load(std::memory_order_relaxed),
        };
    }

    void reset() noexcept {
        uploads_.store(0u, std::memory_order_relaxed);
        skips_.store(0u, std::memory_order_relaxed);
        mapFailures_.store(0u, std::memory_order_relaxed);
    }

private:
    std::atomic<bool> enabled_{false};
    std::atomic<uint64_t> uploads_{0u};
    std::atomic<uint64_t> skips_{0u};
    std::atomic<uint64_t> mapFailures_{0u};
};

#ifdef _WIN32

// Fixed-size inline dirty-checked constant-buffer uploader (zero heap allocations on hot path).
// Uses ComPtr retention for lastBuffer_/lastDevice_ so pointer reuse (ABA) cannot cause stale hits.
// On Map failure, lastBytes_ is NOT modified and valid_ is cleared so the next call retries.
template <typename T>
class CbUploadCache {
    static_assert(std::is_trivially_copyable_v<T>, "CbUploadCache requires a trivially copyable type");
    static_assert(sizeof(T) > 0 && sizeof(T) <= 512, "CbUploadCache is intended for small CBs (<= 512 bytes)");

public:
    bool upload(ID3D11DeviceContext* context,
                ID3D11Buffer* buffer,
                const T& data,
                bool enableCache = true) noexcept {
        if (!context || !buffer) {
            return false;
        }
        if (enableCache && valid_ && buffer == lastBuffer_.Get() &&
            std::memcmp(lastBytes_, &data, sizeof(T)) == 0) {
            ++skips_;
            CbUploadGlobalStats::instance().recordSkip();
            return true;
        }

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData) {
            valid_ = false;
            lastBuffer_.Reset();
            lastDevice_.Reset();
            ++mapFailures_;
            CbUploadGlobalStats::instance().recordMapFailure();
            return false;
        }

        std::memcpy(mapped.pData, &data, sizeof(T));
        context->Unmap(buffer, 0);
        ++uploads_;
        CbUploadGlobalStats::instance().recordUpload();

        if (enableCache) {
            std::memcpy(lastBytes_, &data, sizeof(T));
            if (buffer != lastBuffer_.Get()) {
                lastBuffer_ = buffer;
                lastDevice_.Reset();
                buffer->GetDevice(&lastDevice_);
            }
            valid_ = true;
        } else {
            valid_ = false;
            lastBuffer_.Reset();
            lastDevice_.Reset();
        }
        return true;
    }

    void invalidate() noexcept {
        valid_ = false;
        lastBuffer_.Reset();
        lastDevice_.Reset();
        std::memset(lastBytes_, 0, sizeof(lastBytes_));
    }

    bool isValid() const noexcept { return valid_; }
    uint64_t uploadCount() const noexcept { return uploads_; }
    uint64_t skipCount() const noexcept { return skips_; }
    uint64_t mapFailureCount() const noexcept { return mapFailures_; }

    void resetStats() noexcept {
        uploads_ = 0;
        skips_ = 0;
        mapFailures_ = 0;
    }

private:
    alignas(T) uint8_t lastBytes_[sizeof(T)]{};
    bool valid_ = false;
    Microsoft::WRL::ComPtr<ID3D11Buffer> lastBuffer_;
    Microsoft::WRL::ComPtr<ID3D11Device> lastDevice_;
    uint64_t uploads_ = 0;
    uint64_t skips_ = 0;
    uint64_t mapFailures_ = 0;
};

#endif // _WIN32

} // namespace edpe
