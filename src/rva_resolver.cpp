#include "rva_resolver.h"

#include "atomic_file.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string_view>

#ifdef _WIN32
#include "log.h"
#include <windows.h>
#endif

namespace edpe::rva_resolver {

namespace {

std::string_view trimAscii(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.remove_prefix(1u);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1u);
    }
    return s;
}

bool parseU32Token(std::string_view sv, uint32_t* outVal) noexcept {
    if (!outVal) return false;
    sv = trimAscii(sv);
    if (sv.empty()) return false;
    int base = 10;
    if (sv.size() >= 2u && sv[0] == '0' && (sv[1] == 'x' || sv[1] == 'X')) {
        base = 16;
        sv.remove_prefix(2u);
    }
    if (sv.empty() || sv.size() > 16u) return false;
    char buf[24]{};
    std::memcpy(buf, sv.data(), sv.size());
    buf[sv.size()] = '\0';
    char* endPtr = nullptr;
    const unsigned long val = std::strtoul(buf, &endPtr, base);
    if (endPtr != buf + sv.size()) return false;
    *outVal = static_cast<uint32_t>(val);
    return true;
}

bool readAllTextFile(const std::filesystem::path& path, std::string* outText) {
    if (!outText || path.empty()) return false;
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    outText->assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return true;
}

#ifdef _WIN32

std::mutex& cacheFileMutex() noexcept {
    static std::mutex s_mtx;
    return s_mtx;
}

bool isPageReadable(DWORD protect) noexcept {
    if ((protect & PAGE_GUARD) != 0u || (protect & PAGE_NOACCESS) != 0u) return false;
    constexpr DWORD kReadMask =
        PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
        PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (protect & kReadMask) != 0u;
}

bool isPageExecutable(DWORD protect) noexcept {
    if ((protect & PAGE_GUARD) != 0u) return false;
    constexpr DWORD kExecMask =
        PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (protect & kExecMask) != 0u;
}

bool validateSpanVirtualQuery(uintptr_t startAddr, size_t sizeBytes, bool requireExec) noexcept {
    if (startAddr == 0u || sizeBytes == 0u) return false;
    uintptr_t cur = startAddr;
    const uintptr_t end = startAddr + sizeBytes;
    if (end < startAddr) return false;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0u) {
            return false;
        }
        if (mbi.State != MEM_COMMIT || !isPageReadable(mbi.Protect)) {
            return false;
        }
        if (requireExec && !isPageExecutable(mbi.Protect)) {
            return false;
        }
        const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (regionEnd <= cur) return false;
        cur = regionEnd;
    }
    return true;
}

void addReadableRange(PeImageView& view, uint32_t startRva, uint32_t endRva) noexcept {
    if (endRva <= startRva) return;
    // Merge with existing overlapping/adjacent range if possible.
    for (size_t i = 0; i < view.readableRangeCount; ++i) {
        auto& r = view.readableRanges[i];
        if (startRva <= r.endRva && endRva >= r.startRva) {
            r.startRva = (std::min)(r.startRva, startRva);
            r.endRva = (std::max)(r.endRva, endRva);
            return;
        }
    }
    if (view.readableRangeCount < kMaxReadableRanges) {
        view.readableRanges[view.readableRangeCount++] = { startRva, endRva };
    }
}

#endif // _WIN32

} // namespace

// ============================================================================
// Pure Disk Cache Serialization (edpe_rva_cache.ini)
// ============================================================================

std::string serializeRvaCache(const RvaCacheData& cache) {
    std::string out;
    out.reserve(512u);
    char line[128]{};

    out += "[Executable]\r\n";
    std::snprintf(line, sizeof(line), "SchemaVersion=%u\r\n", cache.schemaVersion);
    out += line;
    std::snprintf(line, sizeof(line), "TimeDateStamp=0x%08X\r\n", cache.identity.timeDateStamp);
    out += line;
    std::snprintf(line, sizeof(line), "SizeOfImage=0x%08X\r\n", cache.identity.sizeOfImage);
    out += line;

    if (cache.hasCobraCamera && cache.viewConstRefreshRva != 0u) {
        out += "\r\n[CobraCamera]\r\n";
        std::snprintf(line, sizeof(line), "ViewConstRefresh=0x%08X\r\n", cache.viewConstRefreshRva);
        out += line;
        std::snprintf(line, sizeof(line), "CameraInR8=%u\r\n", cache.cameraInR8 ? 1u : 0u);
        out += line;
    }

    if (cache.hasStationOpt && cache.stationOpt.allNonZero()) {
        out += "\r\n[StationOpt]\r\n";
        std::snprintf(line, sizeof(line), "AdmissionStore=0x%08X\r\n", cache.stationOpt.admissionStore);
        out += line;
        std::snprintf(line, sizeof(line), "RigVeto=0x%08X\r\n", cache.stationOpt.rigVeto);
        out += line;
        std::snprintf(line, sizeof(line), "ProducerB0=0x%08X\r\n", cache.stationOpt.producerB[0]);
        out += line;
        std::snprintf(line, sizeof(line), "ProducerB1=0x%08X\r\n", cache.stationOpt.producerB[1]);
        out += line;
        std::snprintf(line, sizeof(line), "PadReader0=0x%08X\r\n", cache.stationOpt.padReader[0]);
        out += line;
        std::snprintf(line, sizeof(line), "PadReader1=0x%08X\r\n", cache.stationOpt.padReader[1]);
        out += line;
        std::snprintf(line, sizeof(line), "PadReader2=0x%08X\r\n", cache.stationOpt.padReader[2]);
        out += line;
        std::snprintf(line, sizeof(line), "PadReader3=0x%08X\r\n", cache.stationOpt.padReader[3]);
        out += line;
    }

    if (cache.hasRenderScale && cache.renderScale.allNonZero()) {
        out += "\r\n[RenderScale]\r\n";
        std::snprintf(line, sizeof(line), "RenderFrame=0x%08X\r\n", cache.renderScale.renderFrame);
        out += line;
        std::snprintf(line, sizeof(line), "RebuildRenderTargets=0x%08X\r\n", cache.renderScale.rebuildRenderTargets);
        out += line;
    }

    return out;
}

bool parseRvaCache(
    const std::string& text,
    const PeIdentity& expectedIdentity,
    RvaCacheData* outCache) noexcept {
    if (!outCache || !expectedIdentity.valid() || text.empty()) return false;
    *outCache = {};

    enum class Section : uint8_t { kNone, kExecutable, kCobraCamera, kStationOpt, kRenderScale };
    Section sec = Section::kNone;

    bool hasSchema = false;
    bool hasStamp = false;
    bool hasSize = false;
    uint32_t schema = 0u;
    PeIdentity parsedId{};
    uint32_t cobraRva = 0u;
    bool hasCobraRva = false;
    uint32_t camInR8 = 1u;
    StationOptRvaSet station{};
    uint32_t stationMask = 0u;
    RenderScaleRvaSet renderScale{};
    uint32_t renderScaleMask = 0u;

    size_t pos = 0u;
    while (pos < text.size()) {
        const size_t eol = text.find('\n', pos);
        const size_t lineLen = (eol == std::string::npos) ? (text.size() - pos) : (eol - pos);
        std::string_view line = trimAscii(std::string_view(text.data() + pos, lineLen));
        pos = (eol == std::string::npos) ? text.size() : (eol + 1u);

        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
            const std::string_view name = trimAscii(line.substr(1u, line.size() - 2u));
            if (name == "Executable") {
                sec = Section::kExecutable;
            } else if (name == "CobraCamera") {
                sec = Section::kCobraCamera;
            } else if (name == "StationOpt") {
                sec = Section::kStationOpt;
            } else if (name == "RenderScale") {
                sec = Section::kRenderScale;
            } else {
                sec = Section::kNone;
            }
            continue;
        }

        const size_t eq = line.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view key = trimAscii(line.substr(0u, eq));
        const std::string_view val = trimAscii(line.substr(eq + 1u));
        uint32_t num = 0u;

        if (sec == Section::kExecutable) {
            if (key == "SchemaVersion" && parseU32Token(val, &num)) {
                schema = num;
                hasSchema = true;
            } else if (key == "TimeDateStamp" && parseU32Token(val, &num)) {
                parsedId.timeDateStamp = num;
                hasStamp = true;
            } else if (key == "SizeOfImage" && parseU32Token(val, &num)) {
                parsedId.sizeOfImage = num;
                hasSize = true;
            }
        } else if (sec == Section::kCobraCamera) {
            if (key == "ViewConstRefresh" && parseU32Token(val, &num)) {
                cobraRva = num;
                hasCobraRva = (num != 0u);
            } else if (key == "CameraInR8" && parseU32Token(val, &num)) {
                camInR8 = (num != 0u) ? 1u : 0u;
            }
        } else if (sec == Section::kStationOpt) {
            if (!parseU32Token(val, &num) || num == 0u) continue;
            if (key == "AdmissionStore")  { station.admissionStore = num; stationMask |= (1u << 0); }
            else if (key == "RigVeto")    { station.rigVeto = num;        stationMask |= (1u << 1); }
            else if (key == "ProducerB0") { station.producerB[0] = num;   stationMask |= (1u << 2); }
            else if (key == "ProducerB1") { station.producerB[1] = num;   stationMask |= (1u << 3); }
            else if (key == "PadReader0") { station.padReader[0] = num;   stationMask |= (1u << 4); }
            else if (key == "PadReader1") { station.padReader[1] = num;   stationMask |= (1u << 5); }
            else if (key == "PadReader2") { station.padReader[2] = num;   stationMask |= (1u << 6); }
            else if (key == "PadReader3") { station.padReader[3] = num;   stationMask |= (1u << 7); }
        } else if (sec == Section::kRenderScale) {
            if (!parseU32Token(val, &num) || num == 0u) continue;
            if (key == "RenderFrame")               { renderScale.renderFrame = num;          renderScaleMask |= (1u << 0); }
            else if (key == "RebuildRenderTargets") { renderScale.rebuildRenderTargets = num; renderScaleMask |= (1u << 1); }
        }
    }

    if (!hasSchema || !hasStamp || !hasSize) return false;
    if (schema != kCacheSchemaVersion) return false;
    if (parsedId != expectedIdentity) return false;

    RvaCacheData res{};
    res.schemaVersion = schema;
    res.identity = parsedId;
    if (hasCobraRva) {
        res.hasCobraCamera = true;
        res.viewConstRefreshRva = cobraRva;
        res.cameraInR8 = (camInR8 != 0u);
    }
    if (stationMask == 0xFFu && station.allNonZero()) {
        res.hasStationOpt = true;
        res.stationOpt = station;
    }
    if (renderScaleMask == 0x03u && renderScale.allNonZero()) {
        res.hasRenderScale = true;
        res.renderScale = renderScale;
    }
    *outCache = res;
    return true;
}

// ============================================================================
// Runtime Win32 PE View & Atomic Cache File Access
// ============================================================================

#ifdef _WIN32

bool getCurrentExecutablePeView(PeImageView* outView) noexcept {
    if (!outView) return false;
    *outView = {};

    static std::once_flag s_initOnce;
    static bool s_valid = false;
    static PeImageView s_view{};

    std::call_once(s_initOnce, []() {
        HMODULE exeMod = GetModuleHandleW(nullptr);
        if (!exeMod) return;
        const auto* base = reinterpret_cast<const uint8_t*>(exeMod);
        const uintptr_t baseAddr = reinterpret_cast<uintptr_t>(base);

        // Validate DOS header and NT header pointer before reading PE fields.
        if (!validateSpanVirtualQuery(baseAddr, 0x100u, false)) return;
        uint32_t eLfanew = 0u;
        if (!detail::readBufU32(base, 0x100u, 0x3Cu, &eLfanew) || eLfanew < 0x40u) return;
        if (!validateSpanVirtualQuery(baseAddr + eLfanew, 24u + 144u, false)) return;

        uint16_t numSections = 0u;
        uint16_t optHeaderSize = 0u;
        uint32_t sizeOfImage = 0u;
        if (!detail::readBufU16(base, static_cast<size_t>(eLfanew) + 24u, static_cast<uint64_t>(eLfanew) + 6u, &numSections) ||
            !detail::readBufU16(base, static_cast<size_t>(eLfanew) + 24u, static_cast<uint64_t>(eLfanew) + 20u, &optHeaderSize) ||
            !detail::readBufU32(base, static_cast<size_t>(eLfanew) + 24u + 60u, static_cast<uint64_t>(eLfanew) + 24u + 56u, &sizeOfImage)) {
            return;
        }
        if (numSections == 0u || numSections > 96u || optHeaderSize < 144u || sizeOfImage == 0u) return;

        const size_t headerBytes = static_cast<size_t>(eLfanew) + 24u + optHeaderSize +
                                   static_cast<size_t>(numSections) * 40u;
        if (headerBytes > sizeOfImage || !validateSpanVirtualQuery(baseAddr, headerBytes, false)) {
            return;
        }

        PeImageView parsed{};
        if (!parsePeImageView(base, sizeOfImage, &parsed)) return;

        // Validate .text (executable + readable) and .pdata (readable) via VirtualQuery.
        if (!validateSpanVirtualQuery(baseAddr + parsed.textStartRva, parsed.textSize, true)) {
            return;
        }
        const size_t pdataBytes = parsed.pdataCount * sizeof(RuntimeFunctionEntry);
        const uintptr_t pdataAddr = reinterpret_cast<uintptr_t>(parsed.pdata);
        if (!validateSpanVirtualQuery(pdataAddr, pdataBytes, false)) {
            return;
        }

        // Replace permissive buffer range with VirtualQuery-validated readable section ranges
        // so UNWIND_INFO lookups can never touch unmapped gaps or guard pages.
        parsed.readableRanges = {};
        parsed.readableRangeCount = 0u;
        addReadableRange(parsed, parsed.textStartRva, parsed.textEndRva());

        const uint64_t secTableOff = static_cast<uint64_t>(eLfanew) + 24u + optHeaderSize;
        for (uint16_t i = 0; i < numSections; ++i) {
            const uint64_t sOff = secTableOff + static_cast<uint64_t>(i) * 40u;
            uint32_t vSize = 0u;
            uint32_t vAddr = 0u;
            uint32_t chars = 0u;
            if (!detail::readBufU32(base, headerBytes, sOff + 8u, &vSize) ||
                !detail::readBufU32(base, headerBytes, sOff + 12u, &vAddr) ||
                !detail::readBufU32(base, headerBytes, sOff + 36u, &chars)) {
                continue;
            }
            if ((chars & kPeScnMemRead) == 0u || vSize == 0u) continue;
            if (static_cast<uint64_t>(vAddr) >= sizeOfImage) continue;
            const uint32_t clamped = static_cast<uint32_t>(
                (std::min)(static_cast<uint64_t>(vSize), static_cast<uint64_t>(sizeOfImage) - vAddr));
            if (validateSpanVirtualQuery(baseAddr + vAddr, clamped, false)) {
                addReadableRange(parsed, vAddr, vAddr + clamped);
            }
        }

        s_view = parsed;
        s_valid = s_view.valid();

        if (s_valid) {
            wchar_t msg[160]{};
            swprintf_s(msg,
                L"EDPE: RvaResolver PE stamp=0x%08X imageSize=0x%X pdataEntries=%zu",
                s_view.identity.timeDateStamp,
                s_view.identity.sizeOfImage,
                s_view.pdataCount);
            EdpeLog(msg);
        }
    });

    if (!s_valid) return false;
    *outView = s_view;
    return true;
}

std::filesystem::path getDefaultRvaCachePath() {
    wchar_t modulePath[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, modulePath, MAX_PATH);
    if (!len || len >= MAX_PATH) {
        return std::filesystem::path(L"edpe_rva_cache.ini");
    }
    return std::filesystem::path(modulePath).parent_path() / L"edpe_rva_cache.ini";
}

bool loadRvaCacheFile(
    const std::filesystem::path& path,
    const PeIdentity& expectedId,
    RvaCacheData* outCache) {
    if (!outCache) return false;
    std::string text;
    if (!readAllTextFile(path, &text)) return false;
    return parseRvaCache(text, expectedId, outCache);
}

bool saveRvaCacheFile(const std::filesystem::path& path, const RvaCacheData& cache) {
    if (path.empty() || !cache.identity.valid()) return false;
    return edpe::writeFileAtomic(path, serializeRvaCache(cache));
}

bool loadDefaultRvaCache(const PeIdentity& expectedId, RvaCacheData* outCache) {
    std::lock_guard<std::mutex> lock(cacheFileMutex());
    return loadRvaCacheFile(getDefaultRvaCachePath(), expectedId, outCache);
}

bool updateDefaultRvaCacheCobraCamera(const PeIdentity& id, uint32_t rva, bool cameraInR8) {
    if (!id.valid() || rva == 0u) return false;
    std::lock_guard<std::mutex> lock(cacheFileMutex());
    const std::filesystem::path path = getDefaultRvaCachePath();
    RvaCacheData data{};
    if (!loadRvaCacheFile(path, id, &data)) {
        data = {};
        data.schemaVersion = kCacheSchemaVersion;
        data.identity = id;
    }
    if (data.hasCobraCamera && data.viewConstRefreshRva == rva && data.cameraInR8 == cameraInR8) {
        return true;
    }
    data.hasCobraCamera = true;
    data.viewConstRefreshRva = rva;
    data.cameraInR8 = cameraInR8;
    return saveRvaCacheFile(path, data);
}

bool updateDefaultRvaCacheStationOpt(const PeIdentity& id, const StationOptRvaSet& set) {
    if (!id.valid() || !set.allNonZero()) return false;
    std::lock_guard<std::mutex> lock(cacheFileMutex());
    const std::filesystem::path path = getDefaultRvaCachePath();
    RvaCacheData data{};
    if (!loadRvaCacheFile(path, id, &data)) {
        data = {};
        data.schemaVersion = kCacheSchemaVersion;
        data.identity = id;
    }
    if (data.hasStationOpt && data.stationOpt == set) {
        return true;
    }
    data.hasStationOpt = true;
    data.stationOpt = set;
    return saveRvaCacheFile(path, data);
}

bool updateDefaultRvaCacheRenderScale(const PeIdentity& id, const RenderScaleRvaSet& set) {
    if (!id.valid() || !set.allNonZero()) return false;
    std::lock_guard<std::mutex> lock(cacheFileMutex());
    const std::filesystem::path path = getDefaultRvaCachePath();
    RvaCacheData data{};
    if (!loadRvaCacheFile(path, id, &data)) {
        data = {};
        data.schemaVersion = kCacheSchemaVersion;
        data.identity = id;
    }
    if (data.hasRenderScale && data.renderScale == set) {
        return true;
    }
    data.hasRenderScale = true;
    data.renderScale = set;
    return saveRvaCacheFile(path, data);
}

#else // !_WIN32 stubs

bool getCurrentExecutablePeView(PeImageView* outView) noexcept {
    if (outView) *outView = {};
    return false;
}

std::filesystem::path getDefaultRvaCachePath() {
    return {};
}

bool loadRvaCacheFile(
    const std::filesystem::path& path,
    const PeIdentity& expectedId,
    RvaCacheData* outCache) {
    if (!outCache) return false;
    std::string text;
    if (!readAllTextFile(path, &text)) return false;
    return parseRvaCache(text, expectedId, outCache);
}

bool saveRvaCacheFile(const std::filesystem::path&, const RvaCacheData&) {
    return false;
}

bool loadDefaultRvaCache(const PeIdentity&, RvaCacheData*) {
    return false;
}

bool updateDefaultRvaCacheCobraCamera(const PeIdentity&, uint32_t, bool) {
    return false;
}

bool updateDefaultRvaCacheStationOpt(const PeIdentity&, const StationOptRvaSet&) {
    return false;
}

bool updateDefaultRvaCacheRenderScale(const PeIdentity&, const RenderScaleRvaSet&) {
    return false;
}

#endif // _WIN32

} // namespace edpe::rva_resolver
