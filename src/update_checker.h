#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace edpe {

enum class DistributionSource : uint8_t {
    GitHub = 0,
    NexusMods = 1
};

enum class UpdateCheckStatus : uint8_t {
    Idle = 0,
    Disabled,
    Checking,
    UpToDate,
    UpdateAvailable,
    Failed
};

struct SemVer {
    int major = 0;
    int minor = 0;
    int patch = 0;
    std::string prerelease;
    bool valid = false;
};

// Pure testable parsing and URL helpers.
SemVer parseSemVer(std::string_view text);
bool isNewerVersion(std::string_view currentVersion, std::string_view latestVersion);
std::string extractTagFromLocationHeader(std::string_view location);
std::string extractJsonStringField(std::string_view json, std::string_view fieldName);
const char* distributionSourceLabel(DistributionSource source);
std::string buildDownloadUrl(DistributionSource source, std::string_view latestTag);

// Pure testable state machine driving the startup notification lifecycle:
// - Waits for depth discovery OR 15s fallback after launch before showing.
// - Once visible, auto-dismisses after 7s (with smooth fade-in / fade-out).
// - Pressing the configured update hotkey (default F1) while visible dismisses and requests opening the download URL.
class UpdateNotificationState {
public:
    static constexpr double kFallbackDelaySec = 15.0;
    static constexpr double kVisibleDurationSec = 7.0;
    static constexpr double kFadeInSec = 0.25;
    static constexpr double kFadeOutSec = 0.35;

    enum class Phase : uint8_t {
        Idle = 0,
        Pending,
        Visible,
        Dismissed
    };

    void init(double launchTimeSec);
    void onUpdateAvailable(std::string currentVer,
                           std::string latestVer,
                           DistributionSource source,
                           std::string downloadUrl);
    void showPreviewNow(double nowSec,
                        std::string currentVer,
                        std::string latestVer,
                        DistributionSource source,
                        std::string downloadUrl);
    void tick(double nowSec, bool depthFound);
    bool triggerOpenAction();

    Phase phase() const { return phase_; }
    bool isPending() const { return phase_ == Phase::Pending; }
    bool isVisible() const { return phase_ == Phase::Visible; }
    float remainingSeconds(double nowSec) const;
    float remainingFraction(double nowSec) const;
    float fadeAlpha(double nowSec) const;

    const std::string& currentVersion() const { return currentVersion_; }
    const std::string& latestVersion() const { return latestVersion_; }
    DistributionSource source() const { return source_; }
    const std::string& downloadUrl() const { return downloadUrl_; }

private:
    Phase phase_ = Phase::Idle;
    double launchTimeSec_ = 0.0;
    double shownAtSec_ = 0.0;
    std::string currentVersion_;
    std::string latestVersion_;
    DistributionSource source_ = DistributionSource::GitHub;
    std::string downloadUrl_;
};

class UpdateChecker {
public:
    struct PopupSnapshot {
        bool visible = false;
        std::string currentVersion;
        std::string latestVersion;
        DistributionSource source = DistributionSource::GitHub;
        std::string downloadUrl;
        float remainingFraction = 0.0f;
        float remainingSeconds = 0.0f;
        float fadeAlpha = 1.0f;
    };

    static UpdateChecker& instance();

    void start();
    void requestStop() noexcept;
    void shutdown(bool waitForThread);

    bool needsDepthCheck() const noexcept {
        return pendingDisplay_.load(std::memory_order_relaxed);
    }
    void tickOnPresent(bool depthFound);
    bool isPopupVisible() const noexcept {
        return popupVisible_.load(std::memory_order_acquire);
    }

    bool handleF1KeyDown();
    bool consumePendingOpenUrl(std::string& outUrl);
    PopupSnapshot getPopupSnapshot() const;
    void triggerPreviewPopup(DistributionSource source);

    UpdateCheckStatus status() const {
        return status_.load(std::memory_order_acquire);
    }
    const char* statusText() const;
    std::string latestVersion() const;
    std::string downloadUrl() const;
    DistributionSource distributionSource() const;

private:
    UpdateChecker();
    ~UpdateChecker();

    UpdateChecker(const UpdateChecker&) = delete;
    UpdateChecker& operator=(const UpdateChecker&) = delete;

    void workerLoop();
    double elapsedSecLocked() const;

    mutable std::mutex mutex_;
    std::thread worker_;
    bool started_ = false;
    std::atomic<bool> stopRequested_{false};
    std::atomic<UpdateCheckStatus> status_{UpdateCheckStatus::Idle};
    std::atomic<bool> pendingDisplay_{false};
    std::atomic<bool> popupVisible_{false};
    std::atomic<bool> needsTick_{false};
    std::atomic<bool> hasPendingOpenUrl_{false};

    std::chrono::steady_clock::time_point launchTime_{};
    DistributionSource source_ = DistributionSource::GitHub;
    std::string latestVersion_;
    std::string downloadUrl_;
    std::string pendingOpenUrl_;
    UpdateNotificationState state_{};
};

} // namespace edpe
