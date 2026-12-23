#pragma once

#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>

namespace edpe {

namespace detail {

inline wchar_t toAsciiLowerW(wchar_t ch) noexcept {
    if (ch >= L'A' && ch <= L'Z') {
        return static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return ch;
}

inline bool equalsAsciiIgnoreCaseW(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (toAsciiLowerW(a[i]) != toAsciiLowerW(b[i])) return false;
    }
    return true;
}

inline bool parseUnsignedDecimalW(std::wstring_view segment, unsigned& outValue) noexcept {
    if (segment.empty()) return false;
    uint64_t value = 0;
    constexpr uint64_t kMaxUnsigned = static_cast<uint64_t>((std::numeric_limits<unsigned>::max)());
    for (const wchar_t ch : segment) {
        if (ch < L'0' || ch > L'9') return false;
        value = value * 10u + static_cast<uint64_t>(ch - L'0');
        if (value > kMaxUnsigned) return false;
    }
    outValue = static_cast<unsigned>(value);
    return true;
}

} // namespace detail

// Parses an Elite Dangerous custom graphics config filename into (major, minor):
//   - Custom.fxcfg                 -> (0, 0)
//   - Custom.<major>.fxcfg         -> (major, 0)
//   - Custom.<major>.<minor>.fxcfg -> (major, minor)
// Matching is case-insensitive on the "Custom." prefix and ".fxcfg" suffix.
// Rejects non-ASCII digits, empty segments, extra dot segments, overflow > UINT_MAX,
// and backup/temporary suffixes such as ".bak" or ".tmp".
inline bool parseCustomFxcfgVersion(std::wstring_view filename,
                                    unsigned& major,
                                    unsigned& minor) noexcept {
    major = 0u;
    minor = 0u;

    constexpr std::wstring_view kUnversioned = L"custom.fxcfg";
    if (detail::equalsAsciiIgnoreCaseW(filename, kUnversioned)) {
        return true;
    }

    constexpr std::wstring_view kPrefix = L"custom.";
    constexpr std::wstring_view kSuffix = L".fxcfg";
    if (filename.size() <= kPrefix.size() + kSuffix.size()) {
        return false;
    }
    if (!detail::equalsAsciiIgnoreCaseW(filename.substr(0, kPrefix.size()), kPrefix)) {
        return false;
    }
    if (!detail::equalsAsciiIgnoreCaseW(filename.substr(filename.size() - kSuffix.size()), kSuffix)) {
        return false;
    }

    const std::wstring_view ver =
        filename.substr(kPrefix.size(), filename.size() - kPrefix.size() - kSuffix.size());
    const size_t dot = ver.find(L'.');
    if (dot == std::wstring_view::npos) {
        unsigned parsedMajor = 0u;
        if (!detail::parseUnsignedDecimalW(ver, parsedMajor)) {
            return false;
        }
        major = parsedMajor;
        minor = 0u;
        return true;
    }

    // Reject more than two numeric segments (e.g. Custom.4.5.1.fxcfg).
    if (ver.find(L'.', dot + 1) != std::wstring_view::npos) {
        return false;
    }

    unsigned parsedMajor = 0u;
    unsigned parsedMinor = 0u;
    if (!detail::parseUnsignedDecimalW(ver.substr(0, dot), parsedMajor) ||
        !detail::parseUnsignedDecimalW(ver.substr(dot + 1), parsedMinor)) {
        return false;
    }
    major = parsedMajor;
    minor = parsedMinor;
    return true;
}

// Scans gfxDir for valid regular Custom.*.fxcfg files and selects the one with the
// highest numeric (major, minor) pair, breaking ties by newest last_write_time.
// Never throws; returns an empty path if gfxDir is missing or contains no valid files.
inline std::filesystem::path findLatestCustomFxcfg(const std::filesystem::path& gfxDir) {
    std::error_code ec;
    if (gfxDir.empty() ||
        !std::filesystem::exists(gfxDir, ec) || ec ||
        !std::filesystem::is_directory(gfxDir, ec) || ec) {
        return {};
    }

    std::filesystem::path bestPath;
    unsigned bestMajor = 0u;
    unsigned bestMinor = 0u;
    std::filesystem::file_time_type bestWriteTime{};
    bool hasBest = false;
    bool hasBestWriteTime = false;

    for (std::filesystem::directory_iterator it(gfxDir, ec), end;
         !ec && it != end;
         it.increment(ec)) {
        const auto& entry = *it;
        std::error_code fileEc;
        if (!entry.is_regular_file(fileEc) || fileEc) {
            continue;
        }

        unsigned major = 0u;
        unsigned minor = 0u;
        const std::wstring filename = entry.path().filename().wstring();
        if (!parseCustomFxcfgVersion(filename, major, minor)) {
            continue;
        }

        std::error_code timeEc;
        const auto writeTime = entry.last_write_time(timeEc);
        const bool haveTime = !timeEc;

        bool take = false;
        if (!hasBest) {
            take = true;
        } else if (major > bestMajor || (major == bestMajor && minor > bestMinor)) {
            take = true;
        } else if (major == bestMajor && minor == bestMinor) {
            if (haveTime && (!hasBestWriteTime || writeTime > bestWriteTime)) {
                take = true;
            }
        }

        if (take) {
            bestPath = entry.path();
            bestMajor = major;
            bestMinor = minor;
            bestWriteTime = writeTime;
            hasBest = true;
            hasBestWriteTime = haveTime;
        }
    }

    return bestPath;
}

} // namespace edpe
