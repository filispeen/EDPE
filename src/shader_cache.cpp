#include "shader_cache.h"

#ifdef _WIN32

#include "atomic_file.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>
#include <windows.h>

namespace edpe {

namespace {

constexpr uint32_t kCacheHeaderMagic = 0x43445045u; // "EPDC"
constexpr uint32_t kCacheHeaderVersion = 1u;
constexpr uint32_t kDxbcMagic = 0x43425844u;        // "DXBC"
constexpr uint32_t kMaxCachedDxbcBytes = 16u * 1024u * 1024u;

struct CacheFileHeader {
    uint32_t magic;
    uint32_t version;
    uint64_t keyLo;
    uint64_t keyHi;
    uint32_t payloadSize;
    uint32_t reserved;
    uint64_t payloadHash;
};
static_assert(sizeof(CacheFileHeader) == 40u, "CacheFileHeader size mismatch");

constexpr uint64_t kFnvOffsetA = 14695981039346656037ull;
constexpr uint64_t kFnvPrimeA  = 1099511628211ull;
constexpr uint64_t kFnvOffsetB = 0x9E3779B97F4A7C15ull;
constexpr uint64_t kFnvPrimeB  = 0xBF58476D1CE4E5B9ull;

inline void hashBytes(ShaderCacheKey& key, const void* data, size_t len) noexcept {
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t a = key.lo;
    uint64_t b = key.hi;
    for (size_t i = 0; i < len; ++i) {
        const uint64_t v = p[i];
        a ^= v;
        a *= kFnvPrimeA;
        b ^= (v + 0x51u);
        b *= kFnvPrimeB;
        b ^= (b >> 27);
    }
    key.lo = a;
    key.hi = b;
}

inline void hashCString(ShaderCacheKey& key, const char* s) noexcept {
    if (!s) {
        const uint8_t nul = 0xFFu;
        hashBytes(key, &nul, 1u);
        return;
    }
    const size_t len = std::strlen(s);
    hashBytes(key, s, len + 1u);
}

inline uint64_t hashPayload64(const void* data, size_t len) noexcept {
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t h = kFnvOffsetA;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= kFnvPrimeA;
    }
    return h;
}

const char* defaultRuntimeTag() {
    static const std::string s_tag = []() -> std::string {
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll) {
            using WineGetVersionFn = const char*(CDECL*)();
            const auto fn = reinterpret_cast<WineGetVersionFn>(
                GetProcAddress(ntdll, "wine_get_version"));
            if (fn) {
                const char* ver = fn();
                return std::string("wine:") + (ver ? ver : "unknown");
            }
        }
        return "native-win32";
    }();
    return s_tag.c_str();
}

bool isDiskCacheDisabled() {
    static const bool s_disabled = []() {
        wchar_t buf[16]{};
        const DWORD n = GetEnvironmentVariableW(L"EDPE_DISABLE_SHADER_CACHE", buf, 16);
        return n > 0 && (buf[0] == L'1' || buf[0] == L't' || buf[0] == L'T');
    }();
    return s_disabled;
}

std::filesystem::path resolveCacheDirectory() {
    static std::mutex s_dirMutex;
    static bool s_resolved = false;
    static std::filesystem::path s_dir;

    std::lock_guard<std::mutex> lock(s_dirMutex);
    if (s_resolved) return s_dir;
    s_resolved = true;

    std::filesystem::path base;
    wchar_t localAppData[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        base = std::filesystem::path(localAppData);
    } else {
        wchar_t tempDir[MAX_PATH]{};
        const DWORD tlen = GetTempPathW(MAX_PATH, tempDir);
        if (tlen > 0 && tlen < MAX_PATH) {
            base = std::filesystem::path(tempDir);
        }
    }

    if (base.empty()) {
        return {};
    }

    const std::filesystem::path target = base / L"EDPE" / L"shader_cache";
    std::error_code ec;
    std::filesystem::create_directories(target, ec);
    if (ec) {
        return {};
    }
    s_dir = target;
    return s_dir;
}

std::filesystem::path cacheFilePathForKey(const ShaderCacheKey& key) {
    const std::filesystem::path dir = resolveCacheDirectory();
    if (dir.empty()) return {};
    wchar_t name[48]{};
    std::swprintf(name, 48, L"%016llx%016llx.dxbc",
                  static_cast<unsigned long long>(key.hi),
                  static_cast<unsigned long long>(key.lo));
    return dir / name;
}

bool readCachedBlob(const std::filesystem::path& path,
                    const ShaderCacheKey& expectedKey,
                    ID3DBlob** ppCode) {
    if (path.empty() || !ppCode) return false;

    HANDLE h = CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(h, &fileSize) ||
        fileSize.QuadPart <= static_cast<LONGLONG>(sizeof(CacheFileHeader)) ||
        fileSize.QuadPart > static_cast<LONGLONG>(sizeof(CacheFileHeader) + kMaxCachedDxbcBytes)) {
        CloseHandle(h);
        return false;
    }

    CacheFileHeader hdr{};
    DWORD readBytes = 0;
    if (!ReadFile(h, &hdr, sizeof(hdr), &readBytes, nullptr) || readBytes != sizeof(hdr)) {
        CloseHandle(h);
        return false;
    }

    const uint64_t expectedFileSize = sizeof(CacheFileHeader) + static_cast<uint64_t>(hdr.payloadSize);
    if (hdr.magic != kCacheHeaderMagic ||
        hdr.version != kCacheHeaderVersion ||
        hdr.keyLo != expectedKey.lo ||
        hdr.keyHi != expectedKey.hi ||
        hdr.payloadSize < 4u ||
        hdr.payloadSize > kMaxCachedDxbcBytes ||
        static_cast<uint64_t>(fileSize.QuadPart) != expectedFileSize) {
        CloseHandle(h);
        return false;
    }

    ID3DBlob* blob = nullptr;
    if (FAILED(D3DCreateBlob(hdr.payloadSize, &blob)) || !blob) {
        CloseHandle(h);
        return false;
    }

    auto* dst = static_cast<uint8_t*>(blob->GetBufferPointer());
    uint32_t remaining = hdr.payloadSize;
    while (remaining > 0u) {
        DWORD chunkRead = 0;
        if (!ReadFile(h, dst, remaining, &chunkRead, nullptr) || chunkRead == 0u) {
            blob->Release();
            CloseHandle(h);
            return false;
        }
        dst += chunkRead;
        remaining -= chunkRead;
    }
    CloseHandle(h);

    uint32_t dxbcMagic = 0;
    std::memcpy(&dxbcMagic, blob->GetBufferPointer(), sizeof(dxbcMagic));
    if (dxbcMagic != kDxbcMagic ||
        hashPayload64(blob->GetBufferPointer(), hdr.payloadSize) != hdr.payloadHash) {
        blob->Release();
        return false;
    }

    *ppCode = blob;
    return true;
}

void writeCachedBlob(const std::filesystem::path& path,
                     const ShaderCacheKey& key,
                     ID3DBlob* blob) {
    if (path.empty() || !blob || !blob->GetBufferPointer()) return;
    const size_t size = blob->GetBufferSize();
    if (size < 4u || size > kMaxCachedDxbcBytes) return;

    uint32_t dxbcMagic = 0;
    std::memcpy(&dxbcMagic, blob->GetBufferPointer(), sizeof(dxbcMagic));
    if (dxbcMagic != kDxbcMagic) return;

    CacheFileHeader hdr{};
    hdr.magic = kCacheHeaderMagic;
    hdr.version = kCacheHeaderVersion;
    hdr.keyLo = key.lo;
    hdr.keyHi = key.hi;
    hdr.payloadSize = static_cast<uint32_t>(size);
    hdr.reserved = 0u;
    hdr.payloadHash = hashPayload64(blob->GetBufferPointer(), size);

    std::vector<uint8_t> out(sizeof(hdr) + size);
    std::memcpy(out.data(), &hdr, sizeof(hdr));
    std::memcpy(out.data() + sizeof(hdr), blob->GetBufferPointer(), size);

    static std::mutex s_writeMutex;
    std::lock_guard<std::mutex> lock(s_writeMutex);
    writeFileAtomic(path, out.data(), out.size());
}

std::atomic<uint64_t> s_cacheHits{0};
std::atomic<uint64_t> s_cacheMisses{0};

} // namespace

ShaderCacheKey computeShaderCacheKey(const void* srcData,
                                     SIZE_T srcDataSize,
                                     const D3D_SHADER_MACRO* defines,
                                     const char* entryPoint,
                                     const char* target,
                                     UINT flags1,
                                     UINT flags2,
                                     const char* runtimeTag) {
    ShaderCacheKey key{kFnvOffsetA, kFnvOffsetB};
    static constexpr char kDomain[] = "EDPE_DXBC_CACHE_V1";
    hashBytes(key, kDomain, sizeof(kDomain));
    hashCString(key, runtimeTag ? runtimeTag : defaultRuntimeTag());
    hashCString(key, entryPoint);
    hashCString(key, target);
    hashBytes(key, &flags1, sizeof(flags1));
    hashBytes(key, &flags2, sizeof(flags2));
    if (defines) {
        for (const D3D_SHADER_MACRO* m = defines; m->Name != nullptr; ++m) {
            hashCString(key, m->Name);
            hashCString(key, m->Definition ? m->Definition : "");
        }
    }
    const uint64_t size64 = static_cast<uint64_t>(srcDataSize);
    hashBytes(key, &size64, sizeof(size64));
    if (srcData && srcDataSize > 0) {
        hashBytes(key, srcData, static_cast<size_t>(srcDataSize));
    }
    return key;
}

HRESULT compileShaderCached(const void* srcData,
                            SIZE_T srcDataSize,
                            const char* sourceName,
                            const D3D_SHADER_MACRO* defines,
                            ID3DInclude* include,
                            const char* entryPoint,
                            const char* target,
                            UINT flags1,
                            UINT flags2,
                            ID3DBlob** ppCode,
                            ID3DBlob** ppErrorMsgs) {
    if (!ppCode || include != nullptr || !srcData || srcDataSize == 0 || isDiskCacheDisabled()) {
        return D3DCompile(srcData, srcDataSize, sourceName, defines, include,
                          entryPoint, target, flags1, flags2, ppCode, ppErrorMsgs);
    }

    const ShaderCacheKey key = computeShaderCacheKey(
        srcData, srcDataSize, defines, entryPoint, target, flags1, flags2);
    const std::filesystem::path cachePath = cacheFilePathForKey(key);
    if (!cachePath.empty() && readCachedBlob(cachePath, key, ppCode)) {
        if (ppErrorMsgs) *ppErrorMsgs = nullptr;
        s_cacheHits.fetch_add(1u, std::memory_order_relaxed);
        return S_OK;
    }

    s_cacheMisses.fetch_add(1u, std::memory_order_relaxed);
    const HRESULT hr = D3DCompile(srcData, srcDataSize, sourceName, defines, include,
                                  entryPoint, target, flags1, flags2, ppCode, ppErrorMsgs);
    if (SUCCEEDED(hr) && *ppCode && !cachePath.empty()) {
        writeCachedBlob(cachePath, key, *ppCode);
    }
    return hr;
}

void getShaderCacheStats(uint64_t* outHits, uint64_t* outMisses) {
    if (outHits) *outHits = s_cacheHits.load(std::memory_order_relaxed);
    if (outMisses) *outMisses = s_cacheMisses.load(std::memory_order_relaxed);
}

} // namespace edpe

#endif // _WIN32
