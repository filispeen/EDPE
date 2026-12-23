#include "fxcfg_scanner.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

int fail(int code, const char* msg) {
    std::fprintf(stderr, "fxcfg_scanner_test FAIL [%d]: %s\n", code, msg);
    return code;
}

void touchFile(const std::filesystem::path& path) {
    std::ofstream out(path, std::ios::binary);
    out << "<Graphics/>";
}

} // namespace

int main() {
    using edpe::findLatestCustomFxcfg;
    using edpe::parseCustomFxcfgVersion;

    // 1. Valid filename parsing.
    {
        unsigned major = 99u;
        unsigned minor = 99u;

        if (!parseCustomFxcfgVersion(L"Custom.fxcfg", major, minor) || major != 0u || minor != 0u) {
            return fail(1, "Custom.fxcfg should parse as (0, 0)");
        }
        if (!parseCustomFxcfgVersion(L"Custom.4.fxcfg", major, minor) || major != 4u || minor != 0u) {
            return fail(2, "Custom.4.fxcfg should parse as (4, 0)");
        }
        if (!parseCustomFxcfgVersion(L"Custom.4.4.fxcfg", major, minor) || major != 4u || minor != 4u) {
            return fail(3, "Custom.4.4.fxcfg should parse as (4, 4)");
        }
        if (!parseCustomFxcfgVersion(L"Custom.4.10.fxcfg", major, minor) || major != 4u || minor != 10u) {
            return fail(4, "Custom.4.10.fxcfg should parse as (4, 10)");
        }
        if (!parseCustomFxcfgVersion(L"custom.4.5.FXCFG", major, minor) || major != 4u || minor != 5u) {
            return fail(5, "mixed-case custom.4.5.FXCFG should parse as (4, 5)");
        }
        if (!parseCustomFxcfgVersion(L"CUSTOM.FXCFG", major, minor) || major != 0u || minor != 0u) {
            return fail(6, "uppercase CUSTOM.FXCFG should parse as (0, 0)");
        }
    }

    // 2. Rejected filenames.
    {
        const wchar_t* kRejected[] = {
            L"",
            L"Custom.4.4.fxcfg.bak",
            L"Custom.4.4.fxcfg.tmp",
            L"Custom.4.4.tmp",
            L"Custom.4.4.old.fxcfg",
            L"Custom.abc.fxcfg",
            L"Custom..fxcfg",
            L"Custom.4..fxcfg",
            L"Custom..4.fxcfg",
            L"Custom.4.5.1.fxcfg",
            L"DisplaySettings.xml",
            L"Custom.99999999999999.0.fxcfg",
            L"Custom.4.99999999999999.fxcfg",
            L"Custom.-1.0.fxcfg",
            L"Custom.4. 5.fxcfg",
            L"Other.4.4.fxcfg",
        };
        for (const wchar_t* name : kRejected) {
            unsigned major = 1u;
            unsigned minor = 1u;
            if (parseCustomFxcfgVersion(name, major, minor)) {
                std::fprintf(stderr, "unexpectedly accepted filename\n");
                return fail(10, "invalid filename was accepted");
            }
        }
    }

    // 3. Directory scanning and selection.
    {
        std::error_code ec;
        const std::filesystem::path baseDir =
            std::filesystem::temp_directory_path(ec) / L"edpe_fxcfg_scanner_test_dir";
        if (ec) return fail(20, "failed to resolve temp_directory_path");

        std::filesystem::remove_all(baseDir, ec);

        // Non-existent directory -> empty path without crash.
        if (!findLatestCustomFxcfg(baseDir).empty()) {
            return fail(21, "non-existent directory must return empty path");
        }

        // Empty directory -> empty path.
        std::filesystem::create_directories(baseDir, ec);
        if (ec) return fail(22, "failed to create temp test directory");
        if (!findLatestCustomFxcfg(baseDir).empty()) {
            std::filesystem::remove_all(baseDir, ec);
            return fail(23, "empty directory must return empty path");
        }

        // Subdirectory named Custom.9.9.fxcfg and backup files must be ignored.
        std::filesystem::create_directories(baseDir / L"Custom.9.9.fxcfg", ec);
        touchFile(baseDir / L"Custom.4.4.fxcfg.bak");
        touchFile(baseDir / L"Custom.9.8.fxcfg.tmp");
        touchFile(baseDir / L"DisplaySettings.xml");
        if (!findLatestCustomFxcfg(baseDir).empty()) {
            std::filesystem::remove_all(baseDir, ec);
            return fail(24, "directory containing only subdirs/backups must return empty path");
        }

        // Numeric ordering: 4.10 > 4.4 > 4.0 (not lexicographical).
        touchFile(baseDir / L"Custom.4.0.fxcfg");
        touchFile(baseDir / L"Custom.4.4.fxcfg");
        touchFile(baseDir / L"Custom.4.10.fxcfg");
        const std::filesystem::path picked = findLatestCustomFxcfg(baseDir);
        if (picked.filename() != L"Custom.4.10.fxcfg") {
            std::filesystem::remove_all(baseDir, ec);
            return fail(25, "expected Custom.4.10.fxcfg over Custom.4.4.fxcfg and Custom.4.0.fxcfg");
        }

        // Equal (major, minor) tie-breaker by last_write_time:
        // Custom.5.fxcfg and Custom.5.0.fxcfg both parse as (5, 0).
        const auto p5 = baseDir / L"Custom.5.fxcfg";
        const auto p50 = baseDir / L"Custom.5.0.fxcfg";
        touchFile(p5);
        touchFile(p50);
        const auto now = std::filesystem::file_time_type::clock::now();
        std::filesystem::last_write_time(p5, now - std::chrono::seconds(60), ec);
        std::filesystem::last_write_time(p50, now, ec);
        if (findLatestCustomFxcfg(baseDir).filename() != L"Custom.5.0.fxcfg") {
            std::filesystem::remove_all(baseDir, ec);
            return fail(26, "expected newer Custom.5.0.fxcfg to win (5,0) tie");
        }
        std::filesystem::last_write_time(p5, now + std::chrono::seconds(60), ec);
        if (findLatestCustomFxcfg(baseDir).filename() != L"Custom.5.fxcfg") {
            std::filesystem::remove_all(baseDir, ec);
            return fail(27, "expected newer Custom.5.fxcfg to win (5,0) tie");
        }

        std::filesystem::remove_all(baseDir, ec);
    }

    std::printf("fxcfg_scanner_test PASS\n");
    return 0;
}
