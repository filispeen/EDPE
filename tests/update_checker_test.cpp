#include "update_checker.h"
#include "config.h"

#include <cassert>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

bool approxEq(float a, float b, float eps = 1e-4f) {
    return std::fabs(a - b) <= eps;
}

void testSemVerParsingAndComparison() {
    using namespace edpe;

    {
        const SemVer v = parseSemVer("v0.8.4");
        assert(v.valid);
        assert(v.major == 0 && v.minor == 8 && v.patch == 4);
        assert(v.prerelease.empty());
    }
    {
        const SemVer v = parseSemVer("  V1.23  ");
        assert(v.valid);
        assert(v.major == 1 && v.minor == 23 && v.patch == 0);
    }
    {
        const SemVer v = parseSemVer("v0.8.4-rc2+issue42.abc1234");
        assert(v.valid);
        assert(v.major == 0 && v.minor == 8 && v.patch == 4);
        assert(v.prerelease == "rc2");
    }
    {
        assert(!parseSemVer("dev").valid);
        assert(!parseSemVer("").valid);
        assert(!parseSemVer("v").valid);
        assert(!parseSemVer("1").valid);
        assert(!parseSemVer("1.2.3.4").valid);
        assert(!parseSemVer("1.-2.3").valid);
        assert(!parseSemVer("v0.8.4-").valid);
        assert(!parseSemVer("v0.8..4").valid);
    }

    // Upgrades & equal/downgrade
    assert(isNewerVersion("v0.8.4", "v0.8.5"));
    assert(isNewerVersion("v0.8.4", "v0.9.0"));
    assert(isNewerVersion("v0.8.4", "v1.0.0"));
    assert(isNewerVersion("v0.4.9", "v0.4.10"));
    assert(isNewerVersion("0.8.4+dev.abc", "v0.8.5"));
    assert(!isNewerVersion("v0.8.4", "v0.8.4"));
    assert(!isNewerVersion("v0.8.4", "0.8.4+dev.abc"));
    assert(!isNewerVersion("v0.8.5", "v0.8.4"));

    // Prerelease precedence (SemVer 2.0.0)
    assert(isNewerVersion("v0.8.0-rc1", "v0.8.0"));
    assert(!isNewerVersion("v0.8.0", "v0.8.0-rc1"));
    assert(isNewerVersion("v0.8.0-beta", "v0.8.0-rc1"));
    assert(isNewerVersion("v0.8.0-rc1", "v0.8.0-rc2"));
    assert(isNewerVersion("v0.8.0-rc.2", "v0.8.0-rc.10"));
    assert(isNewerVersion("v0.8.0-1", "v0.8.0-alpha"));
    assert(!isNewerVersion("v0.8.0-alpha", "v0.8.0-1"));
    assert(isNewerVersion("v0.8.0-rc1", "v0.8.0-rc1.1"));

    // Non-semver current ("dev") never reports update
    assert(!isNewerVersion("dev", "v0.8.5"));
    assert(!isNewerVersion("v0.8.4", "dev"));
}

void testRedirectAndJsonExtraction() {
    using namespace edpe;

    assert(extractTagFromLocationHeader("https://github.com/filispeen/EDPE/releases/tag/v0.8.5") == "v0.8.5");
    assert(extractTagFromLocationHeader("/filispeen/EDPE/releases/tag/v0.9.0-rc1?foo=bar#top") == "v0.9.0-rc1");
    assert(extractTagFromLocationHeader("https://github.com/filispeen/EDPE/releases/tag/v1.0.0\r\n") == "v1.0.0");
    assert(extractTagFromLocationHeader("https://github.com/filispeen/EDPE/releases/latest").empty());

    const std::string json =
        R"({"url":"https://api.github.com","body":"mentions \"tag_name\":\"fake\"","tag_name":"v0.8.5","name":"EDPE v0.8.5"})";
    assert(extractJsonStringField(json, "tag_name") == "v0.8.5");
    assert(extractJsonStringField(json, "name") == "EDPE v0.8.5");
    assert(extractJsonStringField(json, "missing").empty());
}

void testDownloadUrlAndLabels() {
    using namespace edpe;

    assert(std::string(distributionSourceLabel(DistributionSource::GitHub)) == "GitHub");
    assert(std::string(distributionSourceLabel(DistributionSource::NexusMods)) == "Nexus Mods");

    assert(buildDownloadUrl(DistributionSource::NexusMods, "v0.8.5") ==
           "https://www.nexusmods.com/elitedangerous/mods/15?tab=files");
    assert(buildDownloadUrl(DistributionSource::GitHub, "v0.8.5") ==
           "https://github.com/filispeen/EDPE/releases/tag/v0.8.5");
    assert(buildDownloadUrl(DistributionSource::GitHub, "") ==
           "https://github.com/filispeen/EDPE/releases/latest");
    assert(buildDownloadUrl(DistributionSource::GitHub, "v0.8.5/../../bad") ==
           "https://github.com/filispeen/EDPE/releases/latest");
}

void testNotificationStateMachine() {
    using namespace edpe;

    // 1. Early depth trigger before 15s + 7s auto-dismiss
    {
        UpdateNotificationState st;
        st.init(10.0);
        assert(st.phase() == UpdateNotificationState::Phase::Idle);
        st.onUpdateAvailable("v0.8.4", "v0.8.5", DistributionSource::GitHub,
                             "https://github.com/filispeen/EDPE/releases/tag/v0.8.5");
        assert(st.isPending());

        st.tick(12.0, false);
        assert(st.isPending());

        st.tick(14.0, true); // Depth discovered at +4s
        assert(st.isVisible());
        assert(approxEq(st.fadeAlpha(14.0), 0.0f));
        assert(approxEq(st.fadeAlpha(14.25), 1.0f));
        assert(approxEq(st.remainingSeconds(14.0), 7.0f));
        assert(approxEq(st.remainingFraction(17.5), 0.5f));
        assert(st.fadeAlpha(20.9) > 0.0f && st.fadeAlpha(20.9) < 1.0f);

        st.tick(20.99, true);
        assert(st.isVisible());
        st.tick(21.0, true); // 14.0 + 7.0
        assert(st.phase() == UpdateNotificationState::Phase::Dismissed);
        assert(!st.isVisible());
        assert(!st.triggerOpenAction());
    }

    // 2. 15s fallback trigger when depth is not found + F1 open action
    {
        UpdateNotificationState st;
        st.init(0.0);
        st.onUpdateAvailable("v0.8.4", "v0.8.5", DistributionSource::NexusMods,
                             "https://www.nexusmods.com/elitedangerous/mods/15?tab=files");
        assert(!st.triggerOpenAction()); // Cannot trigger before visible

        st.tick(14.9, false);
        assert(st.isPending());

        st.tick(15.0, false); // 15s fallback
        assert(st.isVisible());
        assert(st.source() == DistributionSource::NexusMods);

        st.tick(17.0, false);
        assert(st.isVisible());
        assert(st.triggerOpenAction());
        assert(st.phase() == UpdateNotificationState::Phase::Dismissed);
        assert(!st.triggerOpenAction());
    }

    // 3. Late update discovery (>15s after launch) shows immediately on next tick
    {
        UpdateNotificationState st;
        st.init(0.0);
        st.tick(16.0, false);
        assert(st.phase() == UpdateNotificationState::Phase::Idle);

        st.onUpdateAvailable("v0.8.4", "v0.8.5", DistributionSource::GitHub,
                             "https://github.com/filispeen/EDPE/releases/tag/v0.8.5");
        assert(st.isPending());
        st.tick(16.1, false);
        assert(st.isVisible());
        st.tick(23.1, false);
        assert(st.phase() == UpdateNotificationState::Phase::Dismissed);
    }
}

void testConfigRoundTrip() {
    const std::filesystem::path tmpPath =
        std::filesystem::temp_directory_path() / "edpe_update_config_test.ini";
    std::error_code ec;
    std::filesystem::remove(tmpPath, ec);

    {
        std::ofstream out(tmpPath, std::ios::binary);
        out << "[Update]\r\nCheckForUpdates=0\r\nNexus=1\r\n";
    }
    edpe::Config cfg;
    cfg.loadFrom(tmpPath.wstring());
    assert(cfg.checkForUpdates == false);
    assert(cfg.distributionNexus == true);

    cfg.checkForUpdates = true;
    cfg.distributionNexus = false;
    assert(cfg.saveTo(tmpPath.wstring()));

    edpe::Config cfg2;
    cfg2.loadFrom(tmpPath.wstring());
    assert(cfg2.checkForUpdates == true);
    assert(cfg2.distributionNexus == false);

    // [General] Nexus=1 fallback when [Update] Nexus is absent
    {
        std::ofstream out(tmpPath, std::ios::binary);
        out << "[General]\r\nNexus=1\r\n";
    }
    edpe::Config cfg3;
    cfg3.loadFrom(tmpPath.wstring());
    assert(cfg3.checkForUpdates == true);
    assert(cfg3.distributionNexus == true);

    std::filesystem::remove(tmpPath, ec);
}

} // namespace

int main() {
    testSemVerParsingAndComparison();
    testRedirectAndJsonExtraction();
    testDownloadUrlAndLabels();
    testNotificationStateMachine();
    testConfigRoundTrip();
    return 0;
}
