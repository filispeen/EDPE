#include "update_checker.h"
#include "config.h"
#include "log.h"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <limits>
#include <vector>

namespace edpe {

namespace {

constexpr const char* kNexusDownloadUrl = "https://www.nexusmods.com/elitedangerous/mods/15?tab=files";
constexpr const char* kGitHubLatestUrl = "https://github.com/filispeen/EDPE/releases/latest";
constexpr const char* kGitHubTagPrefix = "https://github.com/filispeen/EDPE/releases/tag/";

std::string_view trimAscii(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
        sv.remove_suffix(1);
    }
    return sv;
}

bool parseNonNegativeInt(std::string_view s, int& outVal) {
    if (s.empty()) return false;
    int val = 0;
    for (char ch : s) {
        if (ch < '0' || ch > '9') return false;
        const int digit = ch - '0';
        if (val > ((std::numeric_limits<int>::max)() - digit) / 10) {
            return false;
        }
        val = val * 10 + digit;
    }
    outVal = val;
    return true;
}

bool isAllDigits(std::string_view s) {
    if (s.empty()) return false;
    for (char ch : s) {
        if (ch < '0' || ch > '9') return false;
    }
    return true;
}

int compareNumericStrings(std::string_view a, std::string_view b) {
    while (a.size() > 1 && a.front() == '0') a.remove_prefix(1);
    while (b.size() > 1 && b.front() == '0') b.remove_prefix(1);
    if (a.size() != b.size()) return (a.size() < b.size()) ? -1 : 1;
    if (a == b) return 0;
    return (a < b) ? -1 : 1;
}

std::vector<std::string_view> splitDot(std::string_view s) {
    std::vector<std::string_view> parts;
    size_t pos = 0;
    while (pos <= s.size()) {
        const size_t dot = s.find('.', pos);
        if (dot == std::string_view::npos) {
            parts.push_back(s.substr(pos));
            break;
        }
        parts.push_back(s.substr(pos, dot - pos));
        pos = dot + 1;
    }
    return parts;
}

int comparePrerelease(std::string_view curPre, std::string_view latPre) {
    if (curPre.empty() && latPre.empty()) return 0;
    if (curPre.empty()) return 1;  // cur is stable -> higher than prerelease
    if (latPre.empty()) return -1; // lat is stable -> higher than prerelease

    const auto curParts = splitDot(curPre);
    const auto latParts = splitDot(latPre);
    const size_t n = (std::min)(curParts.size(), latParts.size());
    for (size_t i = 0; i < n; ++i) {
        const std::string_view a = curParts[i];
        const std::string_view b = latParts[i];
        if (a == b) continue;
        const bool aNum = isAllDigits(a);
        const bool bNum = isAllDigits(b);
        if (aNum && bNum) {
            const int cmp = compareNumericStrings(a, b);
            if (cmp != 0) return cmp;
        } else if (aNum != bNum) {
            // SemVer 2.0.0: numeric identifiers always have lower precedence than non-numeric.
            return aNum ? -1 : 1;
        } else {
            return (a < b) ? -1 : 1;
        }
    }
    if (curParts.size() == latParts.size()) return 0;
    return (curParts.size() < latParts.size()) ? -1 : 1;
}

bool isValidTagToken(std::string_view tag) {
    if (tag.empty()) return false;
    for (unsigned char ch : tag) {
        const bool ok = (ch >= 'A' && ch <= 'Z') ||
                        (ch >= 'a' && ch <= 'z') ||
                        (ch >= '0' && ch <= '9') ||
                        ch == '.' || ch == '_' || ch == '+' || ch == '-';
        if (!ok) return false;
    }
    return true;
}

bool parseJsonStringLiteral(std::string_view json, size_t openQuotePos, std::string& outStr, size_t& outEndPos) {
    if (openQuotePos >= json.size() || json[openQuotePos] != '"') return false;
    outStr.clear();
    size_t i = openQuotePos + 1;
    while (i < json.size()) {
        const char ch = json[i];
        if (ch == '"') {
            outEndPos = i + 1;
            return true;
        }
        if (ch == '\\') {
            if (i + 1 >= json.size()) return false;
            const char esc = json[i + 1];
            switch (esc) {
            case '"':  outStr.push_back('"'); break;
            case '\\': outStr.push_back('\\'); break;
            case '/':  outStr.push_back('/'); break;
            case 'b':  outStr.push_back('\b'); break;
            case 'f':  outStr.push_back('\f'); break;
            case 'n':  outStr.push_back('\n'); break;
            case 'r':  outStr.push_back('\r'); break;
            case 't':  outStr.push_back('\t'); break;
            default:   outStr.push_back(esc); break;
            }
            i += 2;
        } else {
            outStr.push_back(ch);
            ++i;
        }
    }
    return false;
}

struct ScopedWinHttpHandle {
    HINTERNET handle = nullptr;
    ScopedWinHttpHandle() = default;
    explicit ScopedWinHttpHandle(HINTERNET h) : handle(h) {}
    ~ScopedWinHttpHandle() { reset(); }
    ScopedWinHttpHandle(const ScopedWinHttpHandle&) = delete;
    ScopedWinHttpHandle& operator=(const ScopedWinHttpHandle&) = delete;
    void reset(HINTERNET h = nullptr) {
        if (handle) {
            WinHttpCloseHandle(handle);
        }
        handle = h;
    }
    explicit operator bool() const { return handle != nullptr; }
};

std::string wideToUtf8(const wchar_t* wstr, int len = -1) {
    if (!wstr || !wstr[0]) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wstr, len, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, len, out.data(), needed, nullptr, nullptr);
    if (!out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

std::wstring utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

std::string fetchLatestTagViaRedirect(HINTERNET hSession, const std::atomic<bool>& stopRequested) {
    if (stopRequested.load(std::memory_order_acquire)) return {};

    ScopedWinHttpHandle hConnect(WinHttpConnect(hSession, L"github.com", INTERNET_DEFAULT_HTTPS_PORT, 0));
    if (!hConnect) return {};

    ScopedWinHttpHandle hRequest(WinHttpOpenRequest(
        hConnect.handle, L"HEAD", L"/filispeen/EDPE/releases/latest",
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    if (!hRequest) return {};

    DWORD disableRedirects = WINHTTP_DISABLE_REDIRECTS;
    WinHttpSetOption(hRequest.handle, WINHTTP_OPTION_DISABLE_FEATURE,
                     &disableRedirects, sizeof(disableRedirects));

    if (stopRequested.load(std::memory_order_acquire)) return {};
    if (!WinHttpSendRequest(hRequest.handle, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        return {};
    }
    if (!WinHttpReceiveResponse(hRequest.handle, nullptr)) {
        return {};
    }

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    if (!WinHttpQueryHeaders(hRequest.handle,
                             WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX,
                             &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX)) {
        return {};
    }
    if (statusCode != 301 && statusCode != 302 && statusCode != 303 &&
        statusCode != 307 && statusCode != 308) {
        return {};
    }

    DWORD locBytes = 0;
    WinHttpQueryHeaders(hRequest.handle, WINHTTP_QUERY_LOCATION,
                        WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &locBytes, WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || locBytes < sizeof(wchar_t)) {
        return {};
    }

    std::wstring locWide(locBytes / sizeof(wchar_t), L'\0');
    if (!WinHttpQueryHeaders(hRequest.handle, WINHTTP_QUERY_LOCATION,
                             WINHTTP_HEADER_NAME_BY_INDEX,
                             locWide.data(), &locBytes, WINHTTP_NO_HEADER_INDEX)) {
        return {};
    }
    const std::string locUtf8 = wideToUtf8(locWide.c_str());
    return extractTagFromLocationHeader(locUtf8);
}

std::string fetchLatestTagViaApi(HINTERNET hSession, const std::atomic<bool>& stopRequested) {
    if (stopRequested.load(std::memory_order_acquire)) return {};

    ScopedWinHttpHandle hConnect(WinHttpConnect(hSession, L"api.github.com", INTERNET_DEFAULT_HTTPS_PORT, 0));
    if (!hConnect) return {};

    ScopedWinHttpHandle hRequest(WinHttpOpenRequest(
        hConnect.handle, L"GET", L"/repos/filispeen/EDPE/releases/latest",
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    if (!hRequest) return {};

    constexpr wchar_t kHeaders[] = L"Accept: application/vnd.github+json\r\n";
    if (stopRequested.load(std::memory_order_acquire)) return {};
    if (!WinHttpSendRequest(hRequest.handle, kHeaders, static_cast<DWORD>(-1L),
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        return {};
    }
    if (!WinHttpReceiveResponse(hRequest.handle, nullptr)) {
        return {};
    }

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    if (!WinHttpQueryHeaders(hRequest.handle,
                             WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX,
                             &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX) ||
        statusCode != 200) {
        return {};
    }

    std::string body;
    constexpr size_t kMaxBodyBytes = 65536;
    while (!stopRequested.load(std::memory_order_acquire) && body.size() < kMaxBodyBytes) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hRequest.handle, &avail) || avail == 0) {
            break;
        }
        const size_t toRead = (std::min)(static_cast<size_t>(avail), kMaxBodyBytes - body.size());
        const size_t oldSize = body.size();
        body.resize(oldSize + toRead);
        DWORD readBytes = 0;
        if (!WinHttpReadData(hRequest.handle, body.data() + oldSize, static_cast<DWORD>(toRead), &readBytes) ||
            readBytes == 0) {
            body.resize(oldSize);
            break;
        }
        body.resize(oldSize + readBytes);
    }

    return extractJsonStringField(body, "tag_name");
}

} // namespace

SemVer parseSemVer(std::string_view text) {
    text = trimAscii(text);
    if (text.empty()) return {};

    if (text.front() == 'v' || text.front() == 'V') {
        text.remove_prefix(1);
    }
    if (text.empty()) return {};

    const size_t plusPos = text.find('+');
    if (plusPos != std::string_view::npos) {
        text = text.substr(0, plusPos);
    }
    if (text.empty()) return {};

    std::string_view core = text;
    std::string_view prerelease;
    const size_t dashPos = text.find('-');
    if (dashPos != std::string_view::npos) {
        core = text.substr(0, dashPos);
        prerelease = text.substr(dashPos + 1);
        if (prerelease.empty()) return {};
    }

    const auto parts = splitDot(core);
    if (parts.size() < 2 || parts.size() > 3) return {};

    SemVer out{};
    if (!parseNonNegativeInt(parts[0], out.major)) return {};
    if (!parseNonNegativeInt(parts[1], out.minor)) return {};
    if (parts.size() == 3) {
        if (!parseNonNegativeInt(parts[2], out.patch)) return {};
    } else {
        out.patch = 0;
    }

    if (!prerelease.empty()) {
        const auto preParts = splitDot(prerelease);
        for (const auto& p : preParts) {
            if (p.empty()) return {};
        }
        out.prerelease.assign(prerelease);
    }
    out.valid = true;
    return out;
}

bool isNewerVersion(std::string_view currentVersion, std::string_view latestVersion) {
    const SemVer cur = parseSemVer(currentVersion);
    const SemVer lat = parseSemVer(latestVersion);
    if (!cur.valid || !lat.valid) return false;

    if (lat.major != cur.major) return lat.major > cur.major;
    if (lat.minor != cur.minor) return lat.minor > cur.minor;
    if (lat.patch != cur.patch) return lat.patch > cur.patch;
    return comparePrerelease(cur.prerelease, lat.prerelease) < 0;
}

std::string extractTagFromLocationHeader(std::string_view location) {
    constexpr std::string_view kMarker = "/releases/tag/";
    const size_t pos = location.find(kMarker);
    if (pos == std::string_view::npos) return {};
    std::string_view rest = location.substr(pos + kMarker.size());
    size_t end = 0;
    while (end < rest.size()) {
        const unsigned char ch = static_cast<unsigned char>(rest[end]);
        if (ch == '/' || ch == '?' || ch == '#' || std::isspace(ch)) {
            break;
        }
        ++end;
    }
    return std::string(rest.substr(0, end));
}

std::string extractJsonStringField(std::string_view json, std::string_view fieldName) {
    if (fieldName.empty()) return {};
    size_t i = 0;
    while (i < json.size()) {
        if (json[i] != '"') {
            ++i;
            continue;
        }
        std::string key;
        size_t nextPos = 0;
        if (!parseJsonStringLiteral(json, i, key, nextPos)) {
            return {};
        }
        i = nextPos;
        size_t j = i;
        while (j < json.size() && std::isspace(static_cast<unsigned char>(json[j]))) {
            ++j;
        }
        if (j < json.size() && json[j] == ':') {
            ++j;
            while (j < json.size() && std::isspace(static_cast<unsigned char>(json[j]))) {
                ++j;
            }
            if (key == fieldName && j < json.size() && json[j] == '"') {
                std::string value;
                size_t valEnd = 0;
                if (parseJsonStringLiteral(json, j, value, valEnd)) {
                    return value;
                }
                return {};
            }
        }
    }
    return {};
}

const char* distributionSourceLabel(DistributionSource source) {
    return (source == DistributionSource::NexusMods) ? "Nexus Mods" : "GitHub";
}

std::string buildDownloadUrl(DistributionSource source, std::string_view latestTag) {
    if (source == DistributionSource::NexusMods) {
        return kNexusDownloadUrl;
    }
    if (isValidTagToken(latestTag)) {
        return std::string(kGitHubTagPrefix) + std::string(latestTag);
    }
    return kGitHubLatestUrl;
}

void UpdateNotificationState::init(double launchTimeSec) {
    phase_ = Phase::Idle;
    launchTimeSec_ = launchTimeSec;
    shownAtSec_ = 0.0;
    currentVersion_.clear();
    latestVersion_.clear();
    source_ = DistributionSource::GitHub;
    downloadUrl_.clear();
}

void UpdateNotificationState::onUpdateAvailable(std::string currentVer,
                                                std::string latestVer,
                                                DistributionSource source,
                                                std::string downloadUrl) {
    if (phase_ != Phase::Idle) return;
    currentVersion_ = std::move(currentVer);
    latestVersion_ = std::move(latestVer);
    source_ = source;
    downloadUrl_ = std::move(downloadUrl);
    phase_ = Phase::Pending;
}

void UpdateNotificationState::showPreviewNow(double nowSec,
                                             std::string currentVer,
                                             std::string latestVer,
                                             DistributionSource source,
                                             std::string downloadUrl) {
    currentVersion_ = std::move(currentVer);
    latestVersion_ = std::move(latestVer);
    source_ = source;
    downloadUrl_ = std::move(downloadUrl);
    shownAtSec_ = nowSec;
    phase_ = Phase::Visible;
}

void UpdateNotificationState::tick(double nowSec, bool depthFound) {
    if (phase_ == Phase::Pending) {
        if (depthFound || (nowSec - launchTimeSec_ >= kFallbackDelaySec)) {
            phase_ = Phase::Visible;
            shownAtSec_ = nowSec;
        }
    }
    if (phase_ == Phase::Visible) {
        if ((nowSec - shownAtSec_) >= kVisibleDurationSec) {
            phase_ = Phase::Dismissed;
        }
    }
}

bool UpdateNotificationState::triggerOpenAction() {
    if (phase_ != Phase::Visible) return false;
    phase_ = Phase::Dismissed;
    return true;
}

float UpdateNotificationState::remainingSeconds(double nowSec) const {
    if (phase_ != Phase::Visible) return 0.0f;
    const double rem = kVisibleDurationSec - (nowSec - shownAtSec_);
    return std::clamp(static_cast<float>(rem), 0.0f, static_cast<float>(kVisibleDurationSec));
}

float UpdateNotificationState::remainingFraction(double nowSec) const {
    if (phase_ != Phase::Visible) return 0.0f;
    return std::clamp(remainingSeconds(nowSec) / static_cast<float>(kVisibleDurationSec), 0.0f, 1.0f);
}

float UpdateNotificationState::fadeAlpha(double nowSec) const {
    if (phase_ != Phase::Visible) return 0.0f;
    const double elapsed = nowSec - shownAtSec_;
    const double rem = kVisibleDurationSec - elapsed;
    if (elapsed < 0.0 || rem <= 0.0) return 0.0f;
    const float inA = (kFadeInSec > 0.0) ? std::clamp(static_cast<float>(elapsed / kFadeInSec), 0.0f, 1.0f) : 1.0f;
    const float outA = (kFadeOutSec > 0.0) ? std::clamp(static_cast<float>(rem / kFadeOutSec), 0.0f, 1.0f) : 1.0f;
    return (std::min)(inA, outA);
}

UpdateChecker& UpdateChecker::instance() {
    static UpdateChecker s_instance;
    return s_instance;
}

UpdateChecker::UpdateChecker()
    : launchTime_(std::chrono::steady_clock::now()) {}

UpdateChecker::~UpdateChecker() {
    shutdown(false);
}

double UpdateChecker::elapsedSecLocked() const {
    const auto now = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(now - launchTime_).count();
}

void UpdateChecker::start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_) return;
    started_ = true;
    stopRequested_.store(false, std::memory_order_release);
    launchTime_ = std::chrono::steady_clock::now();
    state_.init(0.0);

    const auto& cfg = Config::instance();
    source_ = cfg.distributionNexus ? DistributionSource::NexusMods : DistributionSource::GitHub;

    char envBuf[128]{};
    const DWORD envLen = GetEnvironmentVariableA("EDPE_TEST_UPDATE_VERSION", envBuf, sizeof(envBuf));
    if (envLen > 0 && envLen < sizeof(envBuf)) {
        const std::string testTag(envBuf, envLen);
        latestVersion_ = testTag;
        downloadUrl_ = buildDownloadUrl(source_, testTag);
        status_.store(UpdateCheckStatus::UpdateAvailable, std::memory_order_release);
        state_.onUpdateAvailable(kVersion ? kVersion : "dev", testTag, source_, downloadUrl_);
        pendingDisplay_.store(true, std::memory_order_release);
        needsTick_.store(true, std::memory_order_release);
        const std::wstring msg = L"EDPE: update test override active (" + utf8ToWide(testTag) +
                                 L" via " + utf8ToWide(distributionSourceLabel(source_)) + L")";
        EdpeLog(msg.c_str());
        return;
    }

    if (!cfg.checkForUpdates) {
        status_.store(UpdateCheckStatus::Disabled, std::memory_order_release);
        return;
    }

    if (!parseSemVer(kVersion ? kVersion : "").valid) {
        status_.store(UpdateCheckStatus::UpToDate, std::memory_order_release);
        EdpeLog(L"EDPE: update check skipped for dev build");
        return;
    }

    status_.store(UpdateCheckStatus::Checking, std::memory_order_release);
    worker_ = std::thread(&UpdateChecker::workerLoop, this);
}

void UpdateChecker::requestStop() noexcept {
    stopRequested_.store(true, std::memory_order_release);
}

void UpdateChecker::shutdown(bool waitForThread) {
    stopRequested_.store(true, std::memory_order_release);
    if (waitForThread && worker_.joinable()) {
        worker_.join();
    } else if (worker_.joinable()) {
        worker_.detach();
    }
}

void UpdateChecker::workerLoop() {
    ScopedWinHttpHandle hSession(WinHttpOpen(
        L"EDPE-UpdateChecker/1.0",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0));
    if (!hSession) {
        hSession.reset(WinHttpOpen(
            L"EDPE-UpdateChecker/1.0",
            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0));
    }

    std::string latestTag;
    if (hSession) {
        WinHttpSetTimeouts(hSession.handle, 4000, 4000, 4000, 4000);
        latestTag = fetchLatestTagViaRedirect(hSession.handle, stopRequested_);
        if (!parseSemVer(latestTag).valid && !stopRequested_.load(std::memory_order_acquire)) {
            latestTag = fetchLatestTagViaApi(hSession.handle, stopRequested_);
        }
    }

    if (stopRequested_.load(std::memory_order_acquire)) {
        return;
    }

    if (!parseSemVer(latestTag).valid) {
        status_.store(UpdateCheckStatus::Failed, std::memory_order_release);
        EdpeLog(L"EDPE: update check failed (could not fetch latest release tag)");
        return;
    }

    const char* curVer = kVersion ? kVersion : "";
    if (isNewerVersion(curVer, latestTag)) {
        std::string url;
        DistributionSource src = DistributionSource::GitHub;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            src = source_;
            url = buildDownloadUrl(src, latestTag);
            latestVersion_ = latestTag;
            downloadUrl_ = url;
            state_.onUpdateAvailable(curVer, latestTag, src, url);
            pendingDisplay_.store(state_.isPending(), std::memory_order_release);
            needsTick_.store(state_.isPending() || state_.isVisible(), std::memory_order_release);
        }
        status_.store(UpdateCheckStatus::UpdateAvailable, std::memory_order_release);
        const std::wstring msg = L"EDPE: update available (" + utf8ToWide(curVer) +
                                 L" -> " + utf8ToWide(latestTag) + L", source: " +
                                 utf8ToWide(distributionSourceLabel(src)) + L")";
        EdpeLog(msg.c_str());
    } else {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            latestVersion_ = latestTag;
        }
        status_.store(UpdateCheckStatus::UpToDate, std::memory_order_release);
        const std::wstring msg = L"EDPE: up to date (current: " + utf8ToWide(curVer) +
                                 L", latest: " + utf8ToWide(latestTag) + L")";
        EdpeLog(msg.c_str());
    }
}

void UpdateChecker::tickOnPresent(bool depthFound) {
    if (!needsTick_.load(std::memory_order_acquire)) return;

    bool becameVisible = false;
    std::string latestVer;
    DistributionSource src = DistributionSource::GitHub;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool wasVisible = state_.isVisible();
        const double nowSec = elapsedSecLocked();
        state_.tick(nowSec, depthFound);
        const bool isVis = state_.isVisible();
        const bool isPend = state_.isPending();
        pendingDisplay_.store(isPend, std::memory_order_release);
        popupVisible_.store(isVis, std::memory_order_release);
        needsTick_.store(isPend || isVis, std::memory_order_release);
        if (!wasVisible && isVis) {
            becameVisible = true;
            latestVer = state_.latestVersion();
            src = state_.source();
        }
    }
    if (becameVisible) {
        const std::wstring msg = L"EDPE: showing update notification for " + utf8ToWide(latestVer) +
                                 L" (" + utf8ToWide(distributionSourceLabel(src)) +
                                 (depthFound ? L", triggered by depth)" : L", triggered by 15s timer)");
        EdpeLog(msg.c_str());
    }
}

bool UpdateChecker::handleF1KeyDown() {
    if (!popupVisible_.load(std::memory_order_acquire)) return false;

    std::lock_guard<std::mutex> lock(mutex_);
    if (!state_.triggerOpenAction()) return false;

    pendingOpenUrl_ = state_.downloadUrl();
    hasPendingOpenUrl_.store(!pendingOpenUrl_.empty(), std::memory_order_release);
    pendingDisplay_.store(false, std::memory_order_release);
    popupVisible_.store(false, std::memory_order_release);
    needsTick_.store(false, std::memory_order_release);
    return true;
}

bool UpdateChecker::consumePendingOpenUrl(std::string& outUrl) {
    if (!hasPendingOpenUrl_.load(std::memory_order_acquire)) return false;

    std::lock_guard<std::mutex> lock(mutex_);
    if (!hasPendingOpenUrl_.load(std::memory_order_relaxed) || pendingOpenUrl_.empty()) {
        hasPendingOpenUrl_.store(false, std::memory_order_release);
        return false;
    }
    outUrl = std::move(pendingOpenUrl_);
    pendingOpenUrl_.clear();
    hasPendingOpenUrl_.store(false, std::memory_order_release);
    return true;
}

UpdateChecker::PopupSnapshot UpdateChecker::getPopupSnapshot() const {
    PopupSnapshot snap;
    if (!popupVisible_.load(std::memory_order_acquire)) return snap;

    std::lock_guard<std::mutex> lock(mutex_);
    if (!state_.isVisible()) return snap;
    const double nowSec = elapsedSecLocked();
    snap.visible = true;
    snap.currentVersion = state_.currentVersion();
    snap.latestVersion = state_.latestVersion();
    snap.source = state_.source();
    snap.downloadUrl = state_.downloadUrl();
    snap.remainingSeconds = state_.remainingSeconds(nowSec);
    snap.remainingFraction = state_.remainingFraction(nowSec);
    snap.fadeAlpha = state_.fadeAlpha(nowSec);
    return snap;
}

void UpdateChecker::triggerPreviewPopup(DistributionSource source) {
    std::lock_guard<std::mutex> lock(mutex_);
    const double nowSec = elapsedSecLocked();
    const std::string url = buildDownloadUrl(source, "v9.9.9");
    state_.showPreviewNow(nowSec, kVersion ? kVersion : "dev", "v9.9.9", source, url);
    pendingDisplay_.store(false, std::memory_order_release);
    popupVisible_.store(true, std::memory_order_release);
    needsTick_.store(true, std::memory_order_release);
}

const char* UpdateChecker::statusText() const {
    switch (status_.load(std::memory_order_acquire)) {
    case UpdateCheckStatus::Idle:            return "Idle";
    case UpdateCheckStatus::Disabled:        return "Disabled";
    case UpdateCheckStatus::Checking:        return "Checking...";
    case UpdateCheckStatus::UpToDate:        return "Up to Date";
    case UpdateCheckStatus::UpdateAvailable: return "Update Available";
    case UpdateCheckStatus::Failed:          return "Check Failed";
    default:                                 return "Unknown";
    }
}

std::string UpdateChecker::latestVersion() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return latestVersion_;
}

std::string UpdateChecker::downloadUrl() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return downloadUrl_;
}

DistributionSource UpdateChecker::distributionSource() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return source_;
}

} // namespace edpe
