#include "nvidia_dlss_nr_backend.h"

#include <cstdio>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <filesystem>
#endif

namespace edpe {

namespace {

void copyTruncated(char* dst, size_t dstSize, const char* src) {
    if (!dst || dstSize == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    const size_t n = std::strlen(src);
    const size_t toCopy = (n < dstSize - 1) ? n : (dstSize - 1);
    std::memcpy(dst, src, toCopy);
    dst[toCopy] = '\0';
}

#ifdef _WIN32
std::wstring utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (needed <= 1) return {};
    std::wstring out(static_cast<size_t>(needed - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, out.data(), needed);
    return out;
}

std::string wideToUtf8(const std::wstring& wide) {
    if (wide.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring resolveDefaultUserStagedNrDllPath() {
    wchar_t exePath[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        std::filesystem::path dir = std::filesystem::path(exePath).parent_path();
        return (dir / L"sl.dlss_nr.dll").wstring();
    }
    return L"sl.dlss_nr.dll";
}
#endif

} // namespace

NvidiaDlssNrBackend& NvidiaDlssNrBackend::instance() {
    static NvidiaDlssNrBackend s_instance;
    return s_instance;
}

NvidiaDlssNrBackend::~NvidiaDlssNrBackend() {
    if (!processExiting_.load(std::memory_order_acquire)) {
        shutdown();
    }
}

void NvidiaDlssNrBackend::setUnavailableReasonLocked(const char* reason) {
    copyTruncated(unavailableReason_, sizeof(unavailableReason_), reason);
}

void NvidiaDlssNrBackend::releaseActiveFeatureLocked() {
    // Feature-only unload: never invoke global mid-session slShutdown() or FreeLibrary().
    if (resourcesAllocated_ && featureContext_ != nullptr && ops_.releaseResources != nullptr) {
        ops_.releaseResources(featureContext_);
    }
    if (featureContext_ != nullptr && ops_.unloadFeature != nullptr) {
        ops_.unloadFeature(featureContext_);
    }
    featureContext_ = nullptr;
    resourcesAllocated_ = false;
    activeWidth_ = 0;
    activeHeight_ = 0;
    initialized_.store(false, std::memory_order_release);
}

void NvidiaDlssNrBackend::cleanupPartialInitLocked(bool contextCreated, bool resourcesAllocated) {
    ++partialInitCleanups_;
    if (resourcesAllocated && featureContext_ != nullptr && ops_.releaseResources != nullptr) {
        ops_.releaseResources(featureContext_);
    }
    if (contextCreated && featureContext_ != nullptr && ops_.unloadFeature != nullptr) {
        ops_.unloadFeature(featureContext_);
    }
    featureContext_ = nullptr;
    resourcesAllocated_ = false;
    activeWidth_ = 0;
    activeHeight_ = 0;
    initialized_.store(false, std::memory_order_release);
}

bool NvidiaDlssNrBackend::loadUserStagedLibraryLocked(const std::string& requestedPath) {
#ifdef _WIN32
    if (dllHandle_ != nullptr && ops_.isComplete()) {
        libraryLoaded_ = true;
        return true;
    }

    const std::wstring widePath = requestedPath.empty()
        ? resolveDefaultUserStagedNrDllPath()
        : utf8ToWide(requestedPath);

    copyTruncated(resolvedPath_, sizeof(resolvedPath_), wideToUtf8(widePath).c_str());

    DWORD loadFlags = 0;
    std::filesystem::path fsPath(widePath);
    if (fsPath.is_absolute()) {
        loadFlags = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;
    }

    HMODULE mod = LoadLibraryExW(widePath.c_str(), nullptr, loadFlags);
    if (!mod && loadFlags != 0) {
        mod = LoadLibraryExW(widePath.c_str(), nullptr, 0);
    }
    if (!mod) {
        libraryLoaded_ = false;
        setUnavailableReasonLocked(
            "User-staged sl.dlss_nr.dll not found (fail-open; place community DLL next to EliteDangerous64.exe or set [NeuralRendering] LibraryPath)");
        return false;
    }

    DlssNrOps loaded{};
    loaded.getAbiVersion = reinterpret_cast<decltype(loaded.getAbiVersion)>(
        GetProcAddress(mod, "edpe_dlss_nr_get_abi_version"));
    loaded.querySupported = reinterpret_cast<decltype(loaded.querySupported)>(
        GetProcAddress(mod, "edpe_dlss_nr_query_supported"));
    loaded.initFeature = reinterpret_cast<decltype(loaded.initFeature)>(
        GetProcAddress(mod, "edpe_dlss_nr_init_feature"));
    loaded.allocateResources = reinterpret_cast<decltype(loaded.allocateResources)>(
        GetProcAddress(mod, "edpe_dlss_nr_allocate_resources"));
    loaded.evaluate = reinterpret_cast<decltype(loaded.evaluate)>(
        GetProcAddress(mod, "edpe_dlss_nr_evaluate"));
    loaded.releaseResources = reinterpret_cast<decltype(loaded.releaseResources)>(
        GetProcAddress(mod, "edpe_dlss_nr_release_resources"));
    loaded.unloadFeature = reinterpret_cast<decltype(loaded.unloadFeature)>(
        GetProcAddress(mod, "edpe_dlss_nr_unload_feature"));

    // Keep module pinned for process lifetime (never FreeLibrary mid-session to avoid Streamline/NGX teardown crashes).
    dllHandle_ = static_cast<void*>(mod);
    libraryLoaded_ = true;

    if (!loaded.isComplete()) {
        ops_ = {};
        setUnavailableReasonLocked(
            "User-staged sl.dlss_nr.dll missing required EDPE community adapter exports (fail-open)");
        return false;
    }

    ops_ = loaded;
    return true;
#else
    copyTruncated(resolvedPath_, sizeof(resolvedPath_),
                  requestedPath.empty() ? "sl.dlss_nr.dll" : requestedPath.c_str());
    libraryLoaded_ = false;
    setUnavailableReasonLocked("Dynamic LoadLibraryExW unavailable on non-Windows host (fail-open)");
    return false;
#endif
}

bool NvidiaDlssNrBackend::initializeWithLoadedOpsLocked(ID3D12Device* d3d12Device,
                                                        ID3D12CommandQueue* d3d12Queue,
                                                        uint32_t renderWidth,
                                                        uint32_t renderHeight) {
    detectedAbiVersion_ = ops_.getAbiVersion();
    abiCompatible_ = (detectedAbiVersion_ == kDlssNrAbiVersion);
    if (!abiCompatible_) {
        char buf[256]{};
        std::snprintf(buf, sizeof(buf),
                      "DLSS-NR ABI mismatch: library v%u != expected v%u (fail-open)",
                      detectedAbiVersion_, kDlssNrAbiVersion);
        setUnavailableReasonLocked(buf);
        initialized_.store(false, std::memory_order_release);
        return false;
    }

    const int32_t supportRc = ops_.querySupported(d3d12Device, config_.isWineOrProton);
    if (supportRc != 0) {
        char buf[256]{};
        std::snprintf(buf, sizeof(buf),
                      config_.isWineOrProton
                          ? "DLSS-NR unsupported under Wine/Proton (code %d, fail-open)"
                          : "DLSS-NR unsupported on current GPU/driver (code %d, fail-open)",
                      supportRc);
        setUnavailableReasonLocked(buf);
        initialized_.store(false, std::memory_order_release);
        return false;
    }

    void* ctx = nullptr;
    const int32_t initRc = ops_.initFeature(d3d12Device, d3d12Queue, config_.useManualHooking, &ctx);
    if (initRc != 0 || ctx == nullptr) {
        char buf[256]{};
        std::snprintf(buf, sizeof(buf),
                      "DLSS-NR initFeature failed (code %d, fail-open)", initRc);
        setUnavailableReasonLocked(buf);
        featureContext_ = ctx;
        cleanupPartialInitLocked(ctx != nullptr, false);
        return false;
    }

    featureContext_ = ctx;
    const int32_t allocRc = ops_.allocateResources(featureContext_, renderWidth, renderHeight);
    if (allocRc != 0) {
        char buf[256]{};
        std::snprintf(buf, sizeof(buf),
                      "DLSS-NR allocateResources failed (code %d, partial init cleaned up)", allocRc);
        setUnavailableReasonLocked(buf);
        cleanupPartialInitLocked(true, false);
        return false;
    }

    resourcesAllocated_ = true;
    activeWidth_ = renderWidth;
    activeHeight_ = renderHeight;
    setUnavailableReasonLocked("");
    initialized_.store(true, std::memory_order_release);
    return true;
}

bool NvidiaDlssNrBackend::initialize(ID3D12Device* d3d12Device,
                                     ID3D12CommandQueue* d3d12Queue,
                                     uint32_t renderWidth,
                                     uint32_t renderHeight,
                                     const DlssNrRuntimeConfig& config) {
    if (processExiting_.load(std::memory_order_acquire)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    releaseActiveFeatureLocked();
    config_ = config;
    faulted_.store(false, std::memory_order_release);

    if (!config.enabled) {
        setUnavailableReasonLocked("DLSS-NR disabled (opt-in [NeuralRendering] Enabled=0)");
        return false;
    }

    if (d3d12Device == nullptr || d3d12Queue == nullptr) {
        setUnavailableReasonLocked("D3D11D3D12Bridge device/queue unavailable (fail-open)");
        return false;
    }

    if (renderWidth == 0 || renderHeight == 0) {
        setUnavailableReasonLocked("Invalid render dimensions for DLSS-NR (fail-open)");
        return false;
    }

    if (!loadUserStagedLibraryLocked(config.libraryPath)) {
        return false;
    }

    return initializeWithLoadedOpsLocked(d3d12Device, d3d12Queue, renderWidth, renderHeight);
}

bool NvidiaDlssNrBackend::initializeWithOps(ID3D12Device* d3d12Device,
                                            ID3D12CommandQueue* d3d12Queue,
                                            uint32_t renderWidth,
                                            uint32_t renderHeight,
                                            const DlssNrRuntimeConfig& config,
                                            const DlssNrOps& ops,
                                            const char* libraryLabel) {
    if (processExiting_.load(std::memory_order_acquire)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    releaseActiveFeatureLocked();
    config_ = config;
    ops_ = ops;
    faulted_.store(false, std::memory_order_release);
    copyTruncated(resolvedPath_, sizeof(resolvedPath_), libraryLabel ? libraryLabel : "mock:sl.dlss_nr");

    if (!config.enabled) {
        setUnavailableReasonLocked("DLSS-NR disabled (opt-in [NeuralRendering] Enabled=0)");
        return false;
    }

    if (d3d12Device == nullptr || d3d12Queue == nullptr) {
        setUnavailableReasonLocked("D3D11D3D12Bridge device/queue unavailable (fail-open)");
        return false;
    }

    if (renderWidth == 0 || renderHeight == 0) {
        setUnavailableReasonLocked("Invalid render dimensions for DLSS-NR (fail-open)");
        return false;
    }

    if (!ops_.isComplete()) {
        libraryLoaded_ = false;
        setUnavailableReasonLocked("DLSS-NR ops table incomplete or missing exports (fail-open)");
        return false;
    }

    libraryLoaded_ = true;
    return initializeWithLoadedOpsLocked(d3d12Device, d3d12Queue, renderWidth, renderHeight);
}

bool NvidiaDlssNrBackend::evaluate(const DlssNrEvalDesc& desc) {
    if (processExiting_.load(std::memory_order_acquire) ||
        !initialized_.load(std::memory_order_acquire) ||
        faulted_.load(std::memory_order_acquire)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (processExiting_.load(std::memory_order_acquire) ||
        !initialized_.load(std::memory_order_acquire) ||
        faulted_.load(std::memory_order_acquire) ||
        featureContext_ == nullptr ||
        ops_.evaluate == nullptr) {
        return false;
    }

    if (!desc.isValid() ||
        desc.renderWidth != activeWidth_ ||
        desc.renderHeight != activeHeight_) {
        ++skippedInvalidFrames_;
        return false;
    }

    const int32_t rc = ops_.evaluate(featureContext_, &desc);
    if (rc != 0) {
        faulted_.store(true, std::memory_order_release);
        char buf[256]{};
        std::snprintf(buf, sizeof(buf),
                      "DLSS-NR evaluate faulted (code %d); failing open to standard upscaler", rc);
        setUnavailableReasonLocked(buf);
        return false;
    }

    ++evaluatedFrames_;
    return true;
}

void NvidiaDlssNrBackend::shutdown() {
    if (processExiting_.load(std::memory_order_acquire)) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (processExiting_.load(std::memory_order_acquire)) {
        return;
    }

    releaseActiveFeatureLocked();
    faulted_.store(false, std::memory_order_release);
}

void NvidiaDlssNrBackend::abandonForProcessExit() noexcept {
    // Lock-free exit gate (Issue #54): never wait on mutex or call into driver/Streamline teardown.
    processExiting_.store(true, std::memory_order_release);
    initialized_.store(false, std::memory_order_release);
}

bool NvidiaDlssNrBackend::isInitialized() const noexcept {
    return initialized_.load(std::memory_order_acquire);
}

bool NvidiaDlssNrBackend::isFaulted() const noexcept {
    return faulted_.load(std::memory_order_acquire);
}

bool NvidiaDlssNrBackend::isProcessExiting() const noexcept {
    return processExiting_.load(std::memory_order_acquire);
}

const char* NvidiaDlssNrBackend::unavailableReason() const noexcept {
    return unavailableReason_;
}

DlssNrStatusSnapshot NvidiaDlssNrBackend::statusSnapshot() const {
    DlssNrStatusSnapshot snap{};
    snap.processExiting = processExiting_.load(std::memory_order_acquire);
    snap.initialized = initialized_.load(std::memory_order_acquire);
    snap.faulted = faulted_.load(std::memory_order_acquire);

    if (snap.processExiting) {
        copyTruncated(snap.unavailableReason, sizeof(snap.unavailableReason),
                      "Process exiting (DLSS-NR abandoned)");
        return snap;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    snap.enabled = config_.enabled;
    snap.libraryLoaded = libraryLoaded_;
    snap.abiCompatible = abiCompatible_;
    snap.detectedAbiVersion = detectedAbiVersion_;
    snap.activeWidth = activeWidth_;
    snap.activeHeight = activeHeight_;
    snap.evaluatedFrames = evaluatedFrames_;
    snap.skippedInvalidFrames = skippedInvalidFrames_;
    snap.partialInitCleanups = partialInitCleanups_;
    copyTruncated(snap.resolvedPath, sizeof(snap.resolvedPath), resolvedPath_);
    copyTruncated(snap.unavailableReason, sizeof(snap.unavailableReason), unavailableReason_);
    return snap;
}

} // namespace edpe
