#include "atomic_file.h"

#ifdef _WIN32
#include "config.h"
#endif

#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

int fail(int code, const char* msg) {
    std::fprintf(stderr, "atomic_file_test FAILED (%d): %s\n", code, msg);
    return code;
}

struct MockAtomicOps {
    bool posixResult = true;
    uint32_t posixErr = 0;
    bool fallbackResult = true;
    int posixCalls = 0;
    int fallbackCalls = 0;
    int deleteCalls = 0;
    std::wstring lastDeleted;

    bool posixRename(const std::wstring& /*tmp*/, const std::wstring& /*dst*/, uint32_t* outErr) {
        ++posixCalls;
        if (outErr) *outErr = posixErr;
        return posixResult;
    }

    bool fallbackMove(const std::wstring& /*tmp*/, const std::wstring& /*dst*/) {
        ++fallbackCalls;
        return fallbackResult;
    }

    void deleteFile(const std::wstring& path) {
        ++deleteCalls;
        lastDeleted = path;
    }
};

} // namespace

int main() {
    using namespace edpe;

    // 1. Error classifier checks.
    if (classifyPosixRenameError(0u) != PosixRenameOutcome::Ok) return fail(1, "ERROR_SUCCESS -> Ok");
    if (classifyPosixRenameError(1u) != PosixRenameOutcome::Unsupported) return fail(2, "INVALID_FUNCTION -> Unsupported");
    if (classifyPosixRenameError(50u) != PosixRenameOutcome::Unsupported) return fail(3, "NOT_SUPPORTED -> Unsupported");
    if (classifyPosixRenameError(87u) != PosixRenameOutcome::Unsupported) return fail(4, "INVALID_PARAMETER -> Unsupported");
    if (classifyPosixRenameError(120u) != PosixRenameOutcome::Unsupported) return fail(5, "CALL_NOT_IMPLEMENTED -> Unsupported");
    if (classifyPosixRenameError(5u) != PosixRenameOutcome::Failed) return fail(6, "ACCESS_DENIED -> Failed");

    // 2. POSIX rename succeeds on first try: no fallback, no latch, no delete.
    {
        std::atomic<bool> latch{false};
        MockAtomicOps ops;
        ops.posixResult = true;
        if (!replaceFileAtomicWithOps(ops, L"a.tmp", L"a.ini", latch)) {
            return fail(7, "Expected POSIX rename success");
        }
        if (ops.posixCalls != 1 || ops.fallbackCalls != 0 || ops.deleteCalls != 0 || latch.load()) {
            return fail(8, "Unexpected fallback/latch/delete on POSIX rename success");
        }
    }

    // 3. Wine quirk: SetFileInformationByHandle returns FALSE with LastError == ERROR_SUCCESS (0).
    // Must treat as ERROR_CALL_NOT_IMPLEMENTED, latch unsupported, and fall back to MoveFileExW.
    {
        std::atomic<bool> latch{false};
        MockAtomicOps ops;
        ops.posixResult = false;
        ops.posixErr = 0u; // Wine quirk!
        ops.fallbackResult = true;

        if (!replaceFileAtomicWithOps(ops, L"b.tmp", L"b.ini", latch)) {
            return fail(9, "Expected fallback success on Wine POSIX refusal");
        }
        if (ops.posixCalls != 1 || ops.fallbackCalls != 1 || !latch.load()) {
            return fail(10, "Wine FALSE+ERROR_SUCCESS must latch posixUnsupported and use fallback");
        }

        // Second call must skip posixRename completely because latch is set.
        if (!replaceFileAtomicWithOps(ops, L"b2.tmp", L"b.ini", latch)) {
            return fail(11, "Second call should succeed via fallback");
        }
        if (ops.posixCalls != 1 || ops.fallbackCalls != 2) {
            return fail(12, "Latched unsupported must bypass posixRename on subsequent writes");
        }
    }

    // 4. Both POSIX rename and fallback fail: temp file must be cleaned up.
    {
        std::atomic<bool> latch{false};
        MockAtomicOps ops;
        ops.posixResult = false;
        ops.posixErr = 87u; // ERROR_INVALID_PARAMETER
        ops.fallbackResult = false;

        if (replaceFileAtomicWithOps(ops, L"c.tmp", L"c.ini", latch)) {
            return fail(13, "Expected failure when both rename and fallback fail");
        }
        if (ops.deleteCalls != 1 || ops.lastDeleted != L"c.tmp" || !latch.load()) {
            return fail(14, "Temp file must be deleted on failure");
        }
    }

#ifdef _WIN32
    // 5. Real Win32 atomic write + overwrite test.
    {
        const std::filesystem::path dir = std::filesystem::temp_directory_path();
        const std::filesystem::path target = dir / L"edpe_atomic_file_test.txt";
        std::error_code ec;
        std::filesystem::remove(target, ec);

        const std::string v1 = "first-payload\r\n";
        const std::string v2 = "second-replaced-payload\r\n";
        if (!writeFileAtomic(target, v1)) return fail(20, "Initial writeFileAtomic failed");
        if (!writeFileAtomic(target, v2)) return fail(21, "Overwrite writeFileAtomic failed");

        std::ifstream in(target, std::ios::binary);
        std::string readBack((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();
        std::filesystem::remove(target, ec);
        if (readBack != v2) return fail(22, "Replaced file contents did not match");
    }

    // 6. Round-trip Config::saveTo() / Config::loadFrom() parity test.
    {
        const std::filesystem::path dir = std::filesystem::temp_directory_path();
        const std::filesystem::path iniPath = dir / L"edpe_config_roundtrip_test.ini";
        std::error_code ec;
        std::filesystem::remove(iniPath, ec);

        Config saved{};
        saved.upscalerBackend = 2;
        saved.upscaleMode = 3;
        saved.dlssPreset = 11;
        saved.autoSyncEliteConfig = false;
        saved.preserveNativeUi = true;
        if (!saved.preserveCockpitHud) return fail(56, "preserveCockpitHud default must be true");
        saved.preserveCockpitHud = false;
        saved.hdrInput = true;
        saved.sharpness = 0.65f;
        saved.fsrVelocityFactor = 0.35f;
        saved.mipLodBiasOffset = 0.35f;
        saved.jitterEnabled = true;
        saved.jitterInvertX = true;
        saved.jitterInvertY = false;
        saved.jitterSwapXY = true;
        saved.jitterScale = 1.25f;
        saved.jitterPhaseCount = 16;
        saved.jitterMode = 2;
        saved.jitterLogEnabled = true;
        saved.jitterLogInterval = 25;
        saved.jitterLogFlushMs = 2500;
        saved.jitterDebugView = true;
        saved.jitterDebugSensitivity = 2.5f;
        saved.jitterDebugThreshold = 0.050f;
        saved.jitterDebugMode = 2;
        saved.hudDebugView = true;
        saved.hudDebugOpacity = 1.5f;
        saved.hudDebugThreshold = 0.030f;
        saved.hudDebugMode = 3;
        saved.zeroMotionVectors = true;
        saved.motionInvertX = true;
        saved.motionInvertY = true;
        saved.motionScale = 0.75f;
        if (saved.residualFlowEnabled) return fail(76, "residualFlowEnabled default must be false");
        saved.residualFlowEnabled = true;
        saved.showPerfOverlay = true;
        saved.captureOverlayInComparison = true;
        saved.enableProfiler = false;
        saved.perfOverlayCorner = 4;
        saved.perfOverlayScale = 1.25f;
        saved.uiScale = 1.15f;
        saved.perfOverlayPosX = 120.5f;
        saved.perfOverlayPosY = 240.5f;
        saved.menuPosX = 300.0f;
        saved.menuPosY = 400.0f;
        saved.menuWidth = 620.0f;
        saved.menuHeight = 710.0f;
        saved.devMode = true;
        saved.debugViewActive = true;
        saved.mapBounceMode = 1;
        saved.renderDocAnnotations = false;
        saved.wrapDirectInputMouse = false;
        saved.wrapDirectInputKeyboard = true;
        if (saved.frameGenDilateMvec) return fail(78, "frameGenDilateMvec default must be false");
        saved.frameGenDilateMvec = true;
        if (saved.frameGenDlssgPreset != 3) return fail(90, "frameGenDlssgPreset default must be 3 (Preset C)");
        saved.frameGenDlssgPreset = 2;
        saved.gameFpsLimit = 120.0f;
        saved.uiPreset = 3;
        saved.uiColorTheme = 2;
        saved.uiColorMode = 1;
        saved.uiCustomColors = true;
        saved.uiMenuAccentRgb = 0x4ADE80u;
        saved.uiMenuBgRgb = 0x101824u;
        saved.uiMenuAlpha = 82;
        saved.uiHudAccentRgb = 0xFACC15u;
        saved.uiHudBgRgb = 0x05080Cu;
        saved.uiHudAlpha = 41;
        saved.uiFrostEnabled = false;
        saved.uiFrostBlurRadius = 12;
        saved.uiMenuLayout = 4;
        saved.uiMenuFixed = 1;
        saved.uiMenuRightSide = 1;
        saved.uiMenuShape = 2;
        saved.uiMenuRadius = 14;
        saved.uiMenuBorder = 3;
        saved.uiMenuFont = 2;
        saved.uiMenuCardStyle = 1;
        saved.uiMenuScanlines = 1;
        saved.uiMenuSwitches = 1;
        saved.uiHudLayout = 2;
        saved.uiHudShape = 1;
        saved.uiHudRadius = 6;
        saved.uiHudBorder = 2;
        saved.uiHudFont = 3;
        saved.uiHudScanlines = 1;
        saved.uiHudModHeader = 0;
        saved.uiHudModFt = 1;
        saved.uiHudModGraph = 1;
        saved.uiHudModSpecs = 0;
        saved.uiHudModMeters = 1;
        if (!saved.discordRpcEnabled) return fail(83, "discordRpcEnabled default must be true");
        if (saved.discordRpcShowDetails) return fail(84, "discordRpcShowDetails default must be false");
        saved.discordRpcEnabled = false;
        saved.discordRpcShowDetails = true;

        if (!saved.saveTo(iniPath.wstring())) return fail(23, "Config::saveTo failed");

        Config loaded{};
        loaded.loadFrom(iniPath.wstring());
        std::filesystem::remove(iniPath, ec);

        if (loaded.upscalerBackend != saved.upscalerBackend) return fail(24, "upscalerBackend mismatch");
        if (loaded.upscaleMode != saved.upscaleMode) return fail(25, "upscaleMode mismatch");
        if (loaded.dlssPreset != saved.dlssPreset) return fail(26, "dlssPreset mismatch");
        if (loaded.autoSyncEliteConfig != saved.autoSyncEliteConfig) return fail(27, "autoSyncEliteConfig mismatch");
        if (loaded.preserveNativeUi != saved.preserveNativeUi) return fail(28, "preserveNativeUi mismatch");
        if (loaded.preserveCockpitHud != saved.preserveCockpitHud) return fail(57, "preserveCockpitHud mismatch");
        if (loaded.hdrInput != saved.hdrInput) return fail(29, "hdrInput mismatch");
        if (std::fabs(loaded.sharpness - saved.sharpness) > 0.01f) return fail(30, "sharpness mismatch");
        if (std::fabs(loaded.fsrVelocityFactor - saved.fsrVelocityFactor) > 0.01f) return fail(38, "fsrVelocityFactor mismatch");
        if (std::fabs(loaded.mipLodBiasOffset - saved.mipLodBiasOffset) > 0.01f) return fail(39, "mipLodBiasOffset mismatch");
        if (loaded.jitterMode != saved.jitterMode) return fail(31, "jitterMode mismatch");
        if (loaded.jitterPhaseCount != saved.jitterPhaseCount) return fail(32, "jitterPhaseCount mismatch");
        if (loaded.mapBounceMode != saved.mapBounceMode) return fail(33, "mapBounceMode mismatch");
        if (loaded.residualFlowEnabled != saved.residualFlowEnabled) return fail(77, "residualFlowEnabled mismatch");
        if (loaded.devMode != saved.devMode) return fail(34, "devMode mismatch");
        if (loaded.renderDocAnnotations != saved.renderDocAnnotations) return fail(35, "renderDocAnnotations mismatch");
        if (loaded.wrapDirectInputMouse != saved.wrapDirectInputMouse) return fail(36, "wrapDirectInputMouse mismatch");
        if (loaded.wrapDirectInputKeyboard != saved.wrapDirectInputKeyboard) return fail(37, "wrapDirectInputKeyboard mismatch");
        if (loaded.frameGenDilateMvec != saved.frameGenDilateMvec) return fail(79, "frameGenDilateMvec round-trip mismatch");
        if (saved.serializeIni().find("DilateMvec=1") == std::string::npos) return fail(82, "serializeIni missing DilateMvec=1");
        if (loaded.frameGenDlssgPreset != saved.frameGenDlssgPreset) return fail(91, "frameGenDlssgPreset round-trip mismatch");
        if (saved.serializeIni().find("DlssgPreset=2") == std::string::npos) return fail(92, "serializeIni missing DlssgPreset=2");
        if (std::fabs(loaded.gameFpsLimit - saved.gameFpsLimit) > 0.1f) return fail(47, "gameFpsLimit mismatch");
        if (loaded.uiPreset != saved.uiPreset) return fail(58, "uiPreset mismatch");
        if (loaded.uiColorTheme != saved.uiColorTheme) return fail(59, "uiColorTheme mismatch");
        if (loaded.uiColorMode != saved.uiColorMode) return fail(60, "uiColorMode mismatch");
        if (loaded.uiCustomColors != saved.uiCustomColors) return fail(61, "uiCustomColors mismatch");
        if (loaded.uiMenuAccentRgb != saved.uiMenuAccentRgb) return fail(62, "uiMenuAccentRgb mismatch");
        if (loaded.uiMenuBgRgb != saved.uiMenuBgRgb) return fail(63, "uiMenuBgRgb mismatch");
        if (loaded.uiMenuAlpha != saved.uiMenuAlpha) return fail(64, "uiMenuAlpha mismatch");
        if (loaded.uiHudAccentRgb != saved.uiHudAccentRgb) return fail(65, "uiHudAccentRgb mismatch");
        if (loaded.uiHudBgRgb != saved.uiHudBgRgb) return fail(66, "uiHudBgRgb mismatch");
        if (loaded.uiHudAlpha != saved.uiHudAlpha) return fail(67, "uiHudAlpha mismatch");
        if (loaded.uiFrostEnabled != saved.uiFrostEnabled) return fail(68, "uiFrostEnabled mismatch");
        if (loaded.uiFrostBlurRadius != saved.uiFrostBlurRadius) return fail(69, "uiFrostBlurRadius mismatch");
        if (loaded.uiMenuLayout != saved.uiMenuLayout || loaded.uiMenuFixed != saved.uiMenuFixed ||
            loaded.uiMenuRightSide != saved.uiMenuRightSide || loaded.uiMenuShape != saved.uiMenuShape ||
            loaded.uiMenuRadius != saved.uiMenuRadius || loaded.uiMenuBorder != saved.uiMenuBorder ||
            loaded.uiMenuFont != saved.uiMenuFont || loaded.uiMenuCardStyle != saved.uiMenuCardStyle ||
            loaded.uiMenuScanlines != saved.uiMenuScanlines ||
            loaded.uiMenuSwitches != saved.uiMenuSwitches) {
            return fail(70, "uiMenu builder override mismatch");
        }
        if (loaded.uiHudLayout != saved.uiHudLayout || loaded.uiHudShape != saved.uiHudShape ||
            loaded.uiHudRadius != saved.uiHudRadius || loaded.uiHudBorder != saved.uiHudBorder ||
            loaded.uiHudFont != saved.uiHudFont ||
            loaded.uiHudScanlines != saved.uiHudScanlines || loaded.uiHudModHeader != saved.uiHudModHeader ||
            loaded.uiHudModFt != saved.uiHudModFt || loaded.uiHudModGraph != saved.uiHudModGraph ||
            loaded.uiHudModSpecs != saved.uiHudModSpecs || loaded.uiHudModMeters != saved.uiHudModMeters) {
            return fail(71, "uiHud builder override mismatch");
        }
        if (saved.serializeIni().find("[Discord]") == std::string::npos) return fail(85, "serializeIni missing [Discord]");
        if (saved.serializeIni().find("Enabled=0") == std::string::npos) return fail(86, "serializeIni missing Enabled=0");
        if (saved.serializeIni().find("ShowDetails=1") == std::string::npos) return fail(87, "serializeIni missing ShowDetails=1");
        if (loaded.discordRpcEnabled != saved.discordRpcEnabled) return fail(88, "discordRpcEnabled round-trip mismatch");
        if (loaded.discordRpcShowDetails != saved.discordRpcShowDetails) return fail(89, "discordRpcShowDetails round-trip mismatch");

        // Legacy INI compatibility (no [Appearance] section) + clamping out-of-range values
        const std::filesystem::path legacyIniPath = dir / L"edpe_config_legacy_test.ini";
        std::filesystem::remove(legacyIniPath, ec);
        if (!writeFileAtomic(legacyIniPath, "[Overlay]\r\nCorner=5\r\nShowPerfOverlay=1\r\n")) {
            return fail(72, "write legacy ini failed");
        }
        Config legacyLoaded{};
        legacyLoaded.loadFrom(legacyIniPath.wstring());
        std::filesystem::remove(legacyIniPath, ec);
        if (legacyLoaded.perfOverlayCorner != 5 || !legacyLoaded.showPerfOverlay) {
            return fail(73, "legacy [Overlay] corner/showPerfOverlay failed");
        }
        if (legacyLoaded.uiPreset != 0 || legacyLoaded.uiColorTheme != 1 || !legacyLoaded.uiFrostEnabled ||
            legacyLoaded.uiMenuLayout != -1 || legacyLoaded.uiHudLayout != -1 || legacyLoaded.frameGenDilateMvec ||
            legacyLoaded.frameGenDlssgPreset != 3) {
            return fail(74, "legacy INI missing [Appearance]/[FrameGeneration] must fall back to defaults");
        }

        const std::filesystem::path clampIniPath = dir / L"edpe_config_clamp_test.ini";
        std::filesystem::remove(clampIniPath, ec);
        if (!writeFileAtomic(clampIniPath,
                "[Appearance]\r\nPreset=99\r\nColorTheme=42\r\nMenuAlpha=1\r\nHudAlpha=999\r\n"
                "FrostBlurRadius=100\r\nMenuAccentRgb=#38BDF8\r\nMenuRadius=50\r\nHudLayout=99\r\n"
                "[FrameGeneration]\r\nDlssgPreset=99\r\n")) {
            return fail(75, "write clamp ini failed");
        }
        Config clampLoaded{};
        clampLoaded.loadFrom(clampIniPath.wstring());
        std::filesystem::remove(clampIniPath, ec);
        if (clampLoaded.uiPreset != 4 || clampLoaded.uiColorTheme != 2 ||
            clampLoaded.uiMenuAlpha != 10 || clampLoaded.uiHudAlpha != 100 ||
            clampLoaded.uiFrostBlurRadius != 28 || clampLoaded.uiMenuAccentRgb != 0x38BDF8u ||
            clampLoaded.uiMenuRadius != 20 || clampLoaded.uiHudLayout != 4 ||
            clampLoaded.frameGenDlssgPreset != 3) {
            return fail(76, "Appearance clamping/hex parse failed");
        }

        // GameFpsLimit=0 must disable limiter cleanly (0.0).
        const std::filesystem::path zeroIniPath = dir / L"edpe_config_zero_fps_test.ini";
        std::filesystem::remove(zeroIniPath, ec);
        if (!writeFileAtomic(zeroIniPath, "[FrameLimiter]\r\nGameFpsLimit=0\r\n")) {
            return fail(48, "write zero fps ini failed");
        }
        Config zeroLoaded{};
        zeroLoaded.loadFrom(zeroIniPath.wstring());
        std::filesystem::remove(zeroIniPath, ec);
        if (zeroLoaded.gameFpsLimit != 0.0f) {
            return fail(49, "GameFpsLimit=0 must load as 0.0f");
        }

        // Legacy/obsolete [Plugins] INI section and unknown keys must be silently ignored
        // without corrupting or resetting other user settings.
        const std::filesystem::path obsoleteIniPath = dir / L"edpe_config_obsolete_keys_test.ini";
        std::filesystem::remove(obsoleteIniPath, ec);
        if (!writeFileAtomic(obsoleteIniPath,
                "[Upscaler]\r\nBackend=2\r\nMode=3\r\nLegacyKey=999\r\n"
                "[Plugins]\r\nEnabled=1\r\nAutoLoad=1\r\n"
                "[Overlay]\r\nCorner=5\r\nShowPerfOverlay=1\r\n")) {
            return fail(93, "write obsolete keys ini failed");
        }
        Config obsoleteLoaded{};
        obsoleteLoaded.loadFrom(obsoleteIniPath.wstring());
        std::filesystem::remove(obsoleteIniPath, ec);
        if (obsoleteLoaded.upscalerBackend != 2 || obsoleteLoaded.upscaleMode != 3 ||
            obsoleteLoaded.perfOverlayCorner != 5 || !obsoleteLoaded.showPerfOverlay) {
            return fail(94, "obsolete [Plugins] section/keys must not disturb other config settings");
        }
    }

    // 7. SSAA XML parser and effective MipLODBias calculation tests.
    {
        if (std::fabs(Config::parseEliteSsaaMultiplierXml("<Graphics><SSAAMultiplier>0.500000</SSAAMultiplier></Graphics>") - 0.5f) > 1e-5f) {
            return fail(40, "parseEliteSsaaMultiplierXml 0.5 mismatch");
        }
        if (Config::parseEliteSsaaMultiplierXml("<Graphics></Graphics>") != 0.0f) {
            return fail(41, "parseEliteSsaaMultiplierXml missing tag != 0");
        }
        if (Config::parseEliteSsaaMultiplierXml("<SSAAMultiplier>invalid</SSAAMultiplier>") != 0.0f) {
            return fail(42, "parseEliteSsaaMultiplierXml invalid != 0");
        }
        if (Config::computeEffectiveMipLodBias(0, 4, 0.5f, 0.25f) != 0.0f) {
            return fail(43, "bypass MipLODBias != 0");
        }
        if (std::fabs(Config::computeEffectiveMipLodBias(2, 1, 0.5f, 0.0f) - (-1.0f)) > 1e-5f) {
            return fail(44, "eliteSsaa=0.5 override mode=1 MipLODBias != -1.0");
        }
        if (std::fabs(Config::computeEffectiveMipLodBias(2, 1, 0.5f, 0.5f) - (-0.5f)) > 1e-5f) {
            return fail(45, "offset=+0.5 MipLODBias != -0.5");
        }
        if (std::fabs(Config::computeEffectiveMipLodBias(2, 4, 0.0f, 0.0f) - (-1.0f)) > 1e-5f) {
            return fail(46, "fallback mode=4 MipLODBias != -1.0");
        }
    }

    // 8. Dynamic Custom.*.fxcfg discovery tests.
    {
        const std::filesystem::path gfxDir =
            std::filesystem::temp_directory_path() / L"edpe_fxcfg_discovery_test";
        std::error_code ec;
        std::filesystem::remove_all(gfxDir, ec);

        // Missing directory -> empty path
        if (!Config::resolveEliteGraphicsConfigPathInDir(gfxDir).empty()) {
            return fail(50, "nonexistent dir must return empty path");
        }

        std::filesystem::create_directories(gfxDir, ec);
        if (!Config::resolveEliteGraphicsConfigPathInDir(gfxDir).empty()) {
            std::filesystem::remove_all(gfxDir, ec);
            return fail(51, "empty dir must return empty path");
        }

        auto touchFile = [&](const wchar_t* name) {
            std::ofstream f(gfxDir / name, std::ios::binary);
            f << "<Graphics/>";
        };

        // Malformed names only -> empty path
        touchFile(L"Custom..fxcfg");
        touchFile(L"Custom.abc.fxcfg");
        touchFile(L"Custom.4.4.fxcfg.bak");
        touchFile(L"GraphicsConfiguration.xml");
        if (!Config::resolveEliteGraphicsConfigPathInDir(gfxDir).empty()) {
            std::filesystem::remove_all(gfxDir, ec);
            return fail(52, "malformed names must be ignored");
        }

        // Unversioned fallback when only Custom.fxcfg exists
        touchFile(L"Custom.fxcfg");
        if (Config::resolveEliteGraphicsConfigPathInDir(gfxDir).filename() != L"Custom.fxcfg") {
            std::filesystem::remove_all(gfxDir, ec);
            return fail(53, "expected Custom.fxcfg fallback");
        }

        // Numeric version ordering: 4.10 > 4.4 > 4.0 (must beat lexicographical string order)
        touchFile(L"Custom.4.0.fxcfg");
        touchFile(L"Custom.4.4.fxcfg");
        touchFile(L"Custom.4.10.fxcfg");
        if (Config::resolveEliteGraphicsConfigPathInDir(gfxDir).filename() != L"Custom.4.10.fxcfg") {
            std::filesystem::remove_all(gfxDir, ec);
            return fail(54, "expected Custom.4.10.fxcfg to beat Custom.4.4.fxcfg");
        }

        // Major bump: 5.0 > 4.10
        touchFile(L"Custom.5.0.fxcfg");
        if (Config::resolveEliteGraphicsConfigPathInDir(gfxDir).filename() != L"Custom.5.0.fxcfg") {
            std::filesystem::remove_all(gfxDir, ec);
            return fail(55, "expected Custom.5.0.fxcfg to beat Custom.4.10.fxcfg");
        }

        std::filesystem::remove_all(gfxDir, ec);
    }

    // 8b. The AMD FSR 4.1.2 menu entry persists as Backend=5 and Backend=2 stays AMD FSR 3.1.2.
    {
        const std::filesystem::path iniPath = std::filesystem::temp_directory_path() / L"edpe_config_fsr4_test.ini";
        std::error_code ec;
        std::filesystem::remove(iniPath, ec);

        Config saved{};
        saved.upscalerBackend = 5;
        if (!saved.saveTo(iniPath.wstring())) return fail(80, "Config::saveTo(Backend=5) failed");

        Config loaded{};
        loaded.loadFrom(iniPath.wstring());
        std::filesystem::remove(iniPath, ec);
        if (loaded.upscalerBackend != 5) return fail(81, "upscalerBackend=5 (FSR 4.1.2) did not round-trip");
    }

    // 9. Ambient Occlusion XML parser tests.
    {
        if (Config::parseEliteAoQualityXml("<Graphics><AOQuality>0</AOQuality></Graphics>") != 0) {
            return fail(56, "parseEliteAoQualityXml 0 mismatch");
        }
        if (Config::parseEliteAoQualityXml("<Graphics><AOQuality>1</AOQuality></Graphics>") != 1) {
            return fail(57, "parseEliteAoQualityXml 1 mismatch");
        }
        if (Config::parseEliteAoQualityXml("<Graphics><AOQuality>2</AOQuality></Graphics>") != 2) {
            return fail(58, "parseEliteAoQualityXml 2 mismatch");
        }
        if (Config::parseEliteAoQualityXml("<Graphics><AOQuality> 3 </AOQuality></Graphics>") != 3) {
            return fail(59, "parseEliteAoQualityXml trimmed 3 mismatch");
        }
        if (Config::parseEliteAoQualityXml("<Graphics></Graphics>") != -1) {
            return fail(60, "parseEliteAoQualityXml missing tag != -1");
        }
        if (Config::parseEliteAoQualityXml("<AOQuality>high</AOQuality>") != -1 ||
            Config::parseEliteAoQualityXml("<AOQuality>4</AOQuality>") != -1 ||
            Config::parseEliteAoQualityXml("<AOQuality>-1</AOQuality>") != -1 ||
            Config::parseEliteAoQualityXml("<AOQuality>1abc</AOQuality>") != -1) {
            return fail(61, "parseEliteAoQualityXml invalid/out-of-range != -1");
        }
    }

    // 10. Startup Elite graphics config sync XML rules (Issue #59).
    {
        const std::string baseXml =
            "<Graphics><SSAAMultiplier>0.500000</SSAAMultiplier>"
            "<UpscalingQuality>2</UpscalingQuality><AAMode>4</AAMode></Graphics>";

        // Bypass (backend=0) must never alter Elite's Custom.*.fxcfg.
        std::string xmlBypass = baseXml;
        if (Config::applyEliteGraphicsConfigSyncXml(xmlBypass, 0, 0) || xmlBypass != baseXml) {
            return fail(62, "backend=0 must not modify Elite XML");
        }

        // Active upscaler with default/unset mode=0 must preserve user <SSAAMultiplier>
        // while disabling Cobra's built-in FSR1 (<UpscalingQuality>) and SMAA/FXAA (<AAMode>).
        std::string xmlDefaultMode = baseXml;
        if (!Config::applyEliteGraphicsConfigSyncXml(xmlDefaultMode, 2, 0)) {
            return fail(63, "backend=2 mode=0 expected XML update for UpscalingQuality/AAMode");
        }
        if (xmlDefaultMode.find("<SSAAMultiplier>0.500000</SSAAMultiplier>") == std::string::npos ||
            xmlDefaultMode.find("<UpscalingQuality>0</UpscalingQuality>") == std::string::npos ||
            xmlDefaultMode.find("<AAMode>0</AAMode>") == std::string::npos) {
            return fail(64, "backend=2 mode=0 must preserve SSAAMultiplier and zero AA/UpscalingQuality");
        }
        // Idempotent on second call.
        if (Config::applyEliteGraphicsConfigSyncXml(xmlDefaultMode, 2, 0)) {
            return fail(65, "second sync call on already-clean XML must report unmodified");
        }

        // TAA-only backend (backend=3, mode=1) preserves <SSAAMultiplier> and disables AA/FSR1.
        std::string xmlTaa =
            "<Graphics><SSAAMultiplier>0.750000</SSAAMultiplier>"
            "<UpscalingQuality>1</UpscalingQuality><AAMode>3</AAMode></Graphics>";
        if (!Config::applyEliteGraphicsConfigSyncXml(xmlTaa, 3, 1) ||
            xmlTaa.find("<SSAAMultiplier>0.750000</SSAAMultiplier>") == std::string::npos ||
            xmlTaa.find("<UpscalingQuality>0</UpscalingQuality>") == std::string::npos ||
            xmlTaa.find("<AAMode>0</AAMode>") == std::string::npos) {
            return fail(66, "TAA backend sync must preserve SSAAMultiplier and zero AA/UpscalingQuality");
        }

        // Explicit sub-native mode (backend=2, mode=4 Performance) updates <SSAAMultiplier> to 0.500000.
        std::string xmlPerf =
            "<Graphics><SSAAMultiplier>1.000000</SSAAMultiplier>"
            "<UpscalingQuality>2</UpscalingQuality><AAMode>4</AAMode></Graphics>";
        if (!Config::applyEliteGraphicsConfigSyncXml(xmlPerf, 2, 4) ||
            xmlPerf.find("<SSAAMultiplier>0.500000</SSAAMultiplier>") == std::string::npos ||
            xmlPerf.find("<UpscalingQuality>0</UpscalingQuality>") == std::string::npos ||
            xmlPerf.find("<AAMode>0</AAMode>") == std::string::npos) {
            return fail(67, "explicit Performance mode must set SSAAMultiplier=0.500000 and zero AA/FSR1");
        }
    }

    // 11. Legacy debug INI keys stay inactive when DEV != 1 without corrupting saved INI.
    {
        const std::filesystem::path dir = std::filesystem::temp_directory_path();
        const std::filesystem::path iniPath = dir / L"edpe_dev_isolation_test.ini";
        std::error_code ec;
        std::filesystem::remove(iniPath, ec);

        const std::string legacyDebugIni =
            "[Overlay]\r\n"
            "DEV=0\r\n"
            "EnableProfiler=1\r\n"
            "CaptureOverlayInComparison=1\r\n"
            "\r\n"
            "[TAA]\r\n"
            "DebugView=2\r\n"
            "\r\n"
            "[DittoSR]\r\n"
            "DebugView=3\r\n"
            "\r\n"
            "[Latency]\r\n"
            "FlashIndicator=1\r\n"
            "\r\n"
            "[Jitter]\r\n"
            "LogEnabled=1\r\n"
            "DebugView=1\r\n"
            "\r\n"
            "[HUD]\r\n"
            "DebugView=1\r\n"
            "\r\n"
            "[Motion]\r\n"
            "ZeroMotion=1\r\n"
            "\r\n"
            "[Pipeline]\r\n"
            "DebugView=1\r\n";
        if (!writeFileAtomic(iniPath, legacyDebugIni)) {
            return fail(93, "writeFileAtomically for legacyDebugIni failed");
        }

        Config prodCfg{};
        prodCfg.loadFrom(iniPath.wstring());
#if defined(DEV) && (DEV == 1)
        if (!prodCfg.isDevModeEnabled()) return fail(94, "DEV=1 build must force isDevModeEnabled()");
        if (!prodCfg.isProfilerEnabled()) return fail(95, "DEV=1 build must honor EnableProfiler=1");
        if (prodCfg.effectiveTaaDebugView() != 2) return fail(96, "DEV=1 build must honor TAA DebugView=2");
        if (prodCfg.effectiveDittoSrDebugView() != 3) return fail(97, "DEV=1 build must honor DittoSR DebugView=3");
        if (!prodCfg.isZeroMotionVectorsEnabled()) return fail(98, "DEV=1 build must honor ZeroMotion=1");
        if (!prodCfg.isLatencyFlashIndicatorEnabled()) return fail(99, "DEV=1 build must honor FlashIndicator=1");
        if (!prodCfg.isJitterLogEnabled()) return fail(100, "DEV=1 build must honor Jitter LogEnabled=1");
        if (!prodCfg.isCaptureOverlayInComparisonEnabled()) return fail(101, "DEV=1 build must honor CaptureOverlayInComparison=1");
        if (!Profiler::instance().isEnabled()) return fail(102, "DEV=1 build must enable Profiler singleton");
#else
        if (prodCfg.isDevModeEnabled()) return fail(94, "DEV=0 INI must keep isDevModeEnabled() false");
        if (prodCfg.isProfilerEnabled()) return fail(95, "DEV=0 must keep isProfilerEnabled() false");
        if (prodCfg.effectiveTaaDebugView() != 0) return fail(96, "DEV=0 must force effectiveTaaDebugView() to 0");
        if (prodCfg.effectiveDittoSrDebugView() != 0) return fail(97, "DEV=0 must force effectiveDittoSrDebugView() to 0");
        if (prodCfg.isZeroMotionVectorsEnabled()) return fail(98, "DEV=0 must keep isZeroMotionVectorsEnabled() false");
        if (prodCfg.isLatencyFlashIndicatorEnabled()) return fail(99, "DEV=0 must keep isLatencyFlashIndicatorEnabled() false");
        if (prodCfg.isJitterLogEnabled()) return fail(100, "DEV=0 must keep isJitterLogEnabled() false");
        if (prodCfg.isJitterDebugViewEnabled()) return fail(101, "DEV=0 must keep isJitterDebugViewEnabled() false");
        if (prodCfg.isHudDebugViewEnabled()) return fail(102, "DEV=0 must keep isHudDebugViewEnabled() false");
        if (prodCfg.isPipelineDebugViewEnabled()) return fail(103, "DEV=0 must keep isPipelineDebugViewEnabled() false");
        if (prodCfg.isCaptureOverlayInComparisonEnabled()) return fail(104, "DEV=0 must keep isCaptureOverlayInComparisonEnabled() false");
        if (Profiler::instance().isEnabled()) return fail(105, "DEV=0 must keep Profiler singleton disabled");
#endif
        // Saving in DEV=0 must succeed and preserve non-debug INI structure without corruption.
        prodCfg.sharpness = 0.35f;
        if (!prodCfg.saveTo(iniPath.wstring())) return fail(106, "saveTo in DEV=0 failed");
        Config reloaded{};
        reloaded.loadFrom(iniPath.wstring());
        if (std::fabs(reloaded.sharpness - 0.35f) > 0.01f) return fail(107, "sharpness lost after DEV=0 save");

        // Enabling DEV=1 in INI activates the persisted debug keys cleanly.
        reloaded.devMode = true;
        if (!reloaded.saveTo(iniPath.wstring())) return fail(108, "saveTo with DEV=1 failed");
        Config devCfg{};
        devCfg.loadFrom(iniPath.wstring());
        std::filesystem::remove(iniPath, ec);
        if (!devCfg.isDevModeEnabled()) return fail(109, "DEV=1 INI must enable isDevModeEnabled()");
        if (!devCfg.isProfilerEnabled()) return fail(110, "DEV=1 INI must enable isProfilerEnabled()");
        if (devCfg.effectiveTaaDebugView() != 2) return fail(111, "DEV=1 INI must restore TAA DebugView=2");
        if (devCfg.effectiveDittoSrDebugView() != 3) return fail(112, "DEV=1 INI must restore DittoSR DebugView=3");
        if (!devCfg.isZeroMotionVectorsEnabled()) return fail(113, "DEV=1 INI must restore ZeroMotion=1");
        if (!devCfg.isLatencyFlashIndicatorEnabled()) return fail(120, "DEV=1 INI must restore FlashIndicator=1");
        if (!devCfg.isJitterLogEnabled()) return fail(121, "DEV=1 INI must restore Jitter LogEnabled=1");
        if (!devCfg.isCaptureOverlayInComparisonEnabled()) return fail(122, "DEV=1 INI must restore CaptureOverlayInComparison=1");
        Profiler::instance().setEnabled(false);
    }

    // 12. Clean-start production defaults for Phase 19 mod-compatibility settings (missing INI).
    {
        const std::filesystem::path dir = std::filesystem::temp_directory_path();
        const std::filesystem::path missingIni = dir / L"edpe_nonexistent_phase19_defaults.ini";
        std::error_code ec;
        std::filesystem::remove(missingIni, ec);

        Config fresh{};
        fresh.loadFrom(missingIni.wstring());
        if (!fresh.reShadeDisableLoadingCheck) return fail(114, "reShadeDisableLoadingCheck default must be true");
        if (fresh.autoDiscoverProxy) return fail(115, "autoDiscoverProxy default must be false");
        if (fresh.chainD3D11Dll != L"Auto") return fail(116, "chainD3D11Dll default must be Auto");
        if (fresh.edhmCompatMode != 0) return fail(117, "edhmCompatMode default must be 0 (Auto)");
        if (!fresh.structuralHudMatch) return fail(118, "structuralHudMatch default must be true");
        if (!fresh.customHudPixelShaders.empty() || !fresh.customHudVertexShaders.empty() || !fresh.customHudAllowlist.empty()) {
            return fail(119, "custom HUD shader allowlists must be empty by default");
        }
    }
#endif

    std::printf("atomic_file_test PASSED\n");
    return 0;
}
