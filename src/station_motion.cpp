#include "station_motion.h"
#include "log.h"
#include "renderdoc_support.h"

#include <cstdio>
#include <cstring>

namespace edpe {

namespace {
bool isStationDiagEnabled() {
    static const bool s_diag = []() {
        wchar_t buf[16]{};
        DWORD len = GetEnvironmentVariableW(L"EDPE_STATION_DIAG", buf, 16);
        if (len == 1 && buf[0] == L'1') return true;
        len = GetEnvironmentVariableW(L"EDPE_MOTION_DIAG", buf, 16);
        return len == 1 && buf[0] == L'1';
    }();
    return s_diag;
}
} // namespace

bool StationMotionTracker::initialize(ID3D11Device* device) {
    if (!device) return false;
    if (device_.Get() == device && buffer_ && srv_) return true;

    srv_.Reset();
    buffer_.Reset();
    device_.Reset();

    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = sizeof(CelestialRecord);
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    desc.StructureByteStride = sizeof(CelestialRecord);
    if (FAILED(device->CreateBuffer(&desc, nullptr, &buffer_))) {
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_UNKNOWN;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    srvDesc.Buffer.FirstElement = 0;
    srvDesc.Buffer.NumElements = 1;
    if (FAILED(device->CreateShaderResourceView(buffer_.Get(), &srvDesc, &srv_))) {
        buffer_.Reset();
        return false;
    }

    SetD3D11DebugName(buffer_.Get(), "EDPE_StationMotionRecord");
    device_ = device;
    return true;
}

void StationMotionTracker::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& lease : leases_) {
        lease.resource = nullptr;
        lease.context = nullptr;
        lease.realPtr = nullptr;
        lease.byteWidth = 0;
        lease.token = 0;
        lease.active = false;
        lease.ramBuffer.clear();
        lease.ramBuffer.shrink_to_fit();
    }
    activeLeaseCount_.store(0, std::memory_order_release);
    prevPoolRes_ = nullptr;
    curPoolRes_ = nullptr;
    curSnapshotFrame_ = ~0ull;
    curPoses_.clear();
    prevPoses_.clear();
    scratchPoses_.clear();
    srv_.Reset();
    buffer_.Reset();
    device_.Reset();
    active_ = false;
    loggedActive_ = false;
    consecutiveValidFrames_ = 0;
    missedValidFrames_ = 0;
    lastInlierCount_ = 0;
    lastRotationDeg_ = 0.0;
    diagFrameCounter_ = 0;
}

void StationMotionTracker::resetHistory() {
    std::lock_guard<std::mutex> lock(mutex_);
    prevPoses_.clear();
    curPoses_.clear();
    scratchPoses_.clear();
    prevPoolRes_ = nullptr;
    curPoolRes_ = nullptr;
    curSnapshotFrame_ = ~0ull;
    active_ = false;
    consecutiveValidFrames_ = 0;
    missedValidFrames_ = 0;
    lastInlierCount_ = 0;
    lastRotationDeg_ = 0.0;
}

void* StationMotionTracker::onMapDiscard(ID3D11Resource* resource,
                                         ID3D11DeviceContext* context,
                                         void* realPtr,
                                         uint32_t byteWidth) {
    if (!resource || !context || !realPtr ||
        byteWidth < kInstancePoolStrideBytes * kMinInstancePoolRecords ||
        byteWidth > kInstancePoolStrideBytes * kMaxInstancePoolRecords) {
        return realPtr;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    // Guard against nested/duplicate active lease on the same resource.
    for (const auto& lease : leases_) {
        if (lease.active && lease.resource == resource) {
            return realPtr;
        }
    }

    BounceLease* freeSlot = nullptr;
    for (auto& lease : leases_) {
        if (!lease.active) {
            freeSlot = &lease;
            break;
        }
    }
    if (!freeSlot) {
        return realPtr;
    }

    if (freeSlot->ramBuffer.size() < byteWidth) {
        freeSlot->ramBuffer.resize(byteWidth, 0u);
    } else {
        // Zero-clear stale bytes from prior pools so unwritten trailing slots are skipped.
        std::memset(freeSlot->ramBuffer.data(), 0, byteWidth);
    }

    freeSlot->resource = resource;
    freeSlot->context = context;
    freeSlot->realPtr = realPtr;
    freeSlot->byteWidth = byteWidth;
    freeSlot->token = nextToken_++;
    freeSlot->active = true;
    activeLeaseCount_.fetch_add(1, std::memory_order_release);
    return freeSlot->ramBuffer.data();
}

bool StationMotionTracker::flushBeforeUnmap(ID3D11Resource* resource,
                                            ID3D11DeviceContext* context,
                                            uint64_t* outLeaseToken) {
    if (outLeaseToken) *outLeaseToken = 0;
    if (!resource || !context) return false;
    if (activeLeaseCount_.load(std::memory_order_acquire) == 0) return false;

    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& lease : leases_) {
        if (lease.active && lease.resource == resource && lease.context == context) {
            if (lease.realPtr && lease.byteWidth > 0 && lease.ramBuffer.size() >= lease.byteWidth) {
                std::memcpy(lease.realPtr, lease.ramBuffer.data(), lease.byteWidth);
            }
            lease.realPtr = nullptr;
            if (outLeaseToken) *outLeaseToken = lease.token;
            return true;
        }
    }
    return false;
}

void StationMotionTracker::extractAfterUnmap(
    uint64_t leaseToken, uint64_t frame, bool extractStationPoses,
    void (*onRawSnapshot)(void* user, ID3D11Resource* res, const uint8_t* data, size_t bytes),
    void* user) {
    if (leaseToken == 0) return;

    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& lease : leases_) {
        if (lease.active && lease.token == leaseToken) {
            if (onRawSnapshot && lease.byteWidth > 0 && lease.ramBuffer.size() >= lease.byteWidth) {
                onRawSnapshot(user, lease.resource, lease.ramBuffer.data(), lease.byteWidth);
            }
            if (extractStationPoses) {
                scratchPoses_.clear();
                extractRigidInstancePoses(lease.ramBuffer.data(), lease.byteWidth, scratchPoses_);

                // Track the largest active 336-byte pool written this frame without
                // wiping prevPoses_ on earlier smaller secondary pools; cross-pool
                // matching is prevented at solve time via (curPoolRes_ == prevPoolRes_).
                const bool isNewFrame = (curSnapshotFrame_ != frame);
                const bool isLarger = scratchPoses_.size() > curPoses_.size();
                const bool prefersPrevPool =
                    (scratchPoses_.size() == curPoses_.size() &&
                     prevPoolRes_ != nullptr &&
                     lease.resource == prevPoolRes_);
                if (isNewFrame || isLarger || prefersPrevPool) {
                    curPoolRes_ = lease.resource;
                    curSnapshotFrame_ = frame;
                    curPoses_.swap(scratchPoses_);
                }
            }

            lease.resource = nullptr;
            lease.context = nullptr;
            lease.byteWidth = 0;
            lease.token = 0;
            lease.active = false;
            activeLeaseCount_.fetch_sub(1, std::memory_order_release);
            return;
        }
    }
}

bool StationMotionTracker::solveAndUpload(ID3D11DeviceContext* context,
                                          ID3D11Device* device,
                                          const CameraProjection& camNow,
                                          const CameraProjection& camPrev,
                                          uint32_t width,
                                          uint32_t height,
                                          bool reset) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool wasActive = active_;
    active_ = false;
    lastInlierCount_ = 0;
    lastRotationDeg_ = 0.0;

    auto maybeLogDiag = [&](const StationMotionSolution& s) {
        if (!isStationDiagEnabled()) return;
        const bool stateChanged = (active_ != wasActive);
        const uint64_t frameIdx = diagFrameCounter_++;
        if (stateChanged || (frameIdx % 60ull) == 0ull) {
            wchar_t msg[256]{};
            swprintf_s(msg,
                L"EDPE: StationMotion diag (active=%u inliers=%u rotDeg=%.4f rmsM=%.4f kabsch=%u maxPxDelta=%.3f)",
                active_ ? 1u : 0u,
                s.inlierCount,
                s.rotationDeg,
                s.rmsErrorM,
                s.usedKabsch ? 1u : 0u,
                s.maxPxDelta);
            EdpeLog(msg);
        }
    };

    StationMotionSolution sol{};
    if (reset) {
        consecutiveValidFrames_ = 0;
        missedValidFrames_ = 0;
        prevPoses_ = std::move(curPoses_);
        prevPoolRes_ = curPoolRes_;
        curPoses_.clear();
        curPoolRes_ = nullptr;
        maybeLogDiag(sol);
        return false;
    }

    if (curPoses_.empty()) {
        if (++missedValidFrames_ > 2u) {
            consecutiveValidFrames_ = 0;
        }
        maybeLogDiag(sol);
        return false;
    }

    if (!prevPoses_.empty() && prevPoolRes_ != nullptr && curPoolRes_ == prevPoolRes_) {
        sol = solveRotatingStation(prevPoses_, curPoses_, camNow, camPrev, width, height, &solverScratch_);
    }

    prevPoses_ = std::move(curPoses_);
    prevPoolRes_ = curPoolRes_;
    curPoses_.clear();
    curPoolRes_ = nullptr;

    if (!sol.valid || !context || !device) {
        if (!context || !device || ++missedValidFrames_ > 2u) {
            consecutiveValidFrames_ = 0;
        }
        maybeLogDiag(sol);
        return false;
    }
    missedValidFrames_ = 0;
    if (++consecutiveValidFrames_ < kMinStationConsecutiveFrames) {
        maybeLogDiag(sol);
        return false;
    }
    if (!initialize(device) || !buffer_ || !srv_) {
        maybeLogDiag(sol);
        return false;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(context->Map(buffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) && mapped.pData) {
        std::memcpy(mapped.pData, &sol.record, sizeof(sol.record));
        context->Unmap(buffer_.Get(), 0);
    }
    active_ = true;
    lastInlierCount_ = sol.inlierCount;
    lastRotationDeg_ = sol.rotationDeg;

    if (!loggedActive_) {
        loggedActive_ = true;
        wchar_t msg[224]{};
        swprintf_s(msg, L"EDPE: StationMotion active (inliers=%u rotDeg=%.4f rmsM=%.4f kabsch=%u)",
            sol.inlierCount, sol.rotationDeg, sol.rmsErrorM, sol.usedKabsch ? 1u : 0u);
        EdpeLog(msg);
    }
    maybeLogDiag(sol);
    return true;
}

void StationMotionTracker::commitFrameWithoutSolve(bool reset) {
    std::lock_guard<std::mutex> lock(mutex_);
    active_ = false;
    consecutiveValidFrames_ = 0;
    missedValidFrames_ = 0;
    lastInlierCount_ = 0;
    lastRotationDeg_ = 0.0;
    if (reset) {
        prevPoses_.clear();
        curPoses_.clear();
        prevPoolRes_ = nullptr;
        curPoolRes_ = nullptr;
        curSnapshotFrame_ = ~0ull;
    } else if (!curPoses_.empty()) {
        prevPoses_ = std::move(curPoses_);
        prevPoolRes_ = curPoolRes_;
        curPoses_.clear();
        curPoolRes_ = nullptr;
    }
}

} // namespace edpe
