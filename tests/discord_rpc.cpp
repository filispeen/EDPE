#include "discord_rpc.h"

#include <cassert>
#include <cstdio>
#include <string>

int main() {
    using namespace edpe;

    // JSON escaping
    assert(escapeJsonString("hello \"world\"\\test\n") == "hello \\\"world\\\"\\\\test\\n");

    // State formatting
    assert(formatDiscordState(nullptr) == "dev");
    assert(formatDiscordState("") == "dev");
    assert(formatDiscordState("dev") == "dev");
    assert(formatDiscordState("0.8.2") == "v0.8.2");
    assert(formatDiscordState("v0.8.2") == "v0.8.2");

    // Details formatting: default (showDetails == false) returns empty string
    {
        DiscordPresenceInfo info;
        info.showDetails = false;
        info.backend = UpscalerBackend::NvidiaDlss;
        info.mode = UpscaleMode::Quality;
        info.fgBackend = FrameGenerationBackend::NvidiaDlssG;
        info.fgMultiplier = 3;
        info.renderWidth = 1707;
        info.renderHeight = 960;
        info.outputWidth = 2560;
        info.outputHeight = 1440;
        assert(formatDiscordDetails(info).empty());
    }

    // Details formatting: showDetails == true
    {
        DiscordPresenceInfo info;
        info.showDetails = true;
        info.backend = UpscalerBackend::NvidiaDlss;
        info.mode = UpscaleMode::Quality;
        info.renderWidth = 1707;
        info.renderHeight = 960;
        info.outputWidth = 2560;
        info.outputHeight = 1440;
        assert(formatDiscordDetails(info) == "NVIDIA DLSS Quality (1707x960 -> 2560x1440)");
    }
    {
        DiscordPresenceInfo info;
        info.showDetails = true;
        info.backend = UpscalerBackend::NvidiaDlss;
        info.mode = UpscaleMode::NativeAA;
        info.renderWidth = 2560;
        info.renderHeight = 1440;
        info.outputWidth = 2560;
        info.outputHeight = 1440;
        assert(formatDiscordDetails(info) == "NVIDIA DLAA (2560x1440)");
    }
    {
        DiscordPresenceInfo info;
        info.showDetails = true;
        info.backend = UpscalerBackend::AmdFsr;
        info.mode = UpscaleMode::Balanced;
        info.fsr4Active = false;
        info.renderWidth = 1485;
        info.renderHeight = 835;
        info.outputWidth = 2560;
        info.outputHeight = 1440;
        assert(formatDiscordDetails(info) == "AMD FSR 3 Balanced (1485x835 -> 2560x1440)");
    }
    {
        DiscordPresenceInfo info;
        info.showDetails = true;
        info.backend = UpscalerBackend::AmdFsr;
        info.mode = UpscaleMode::NativeAA;
        info.fsr4Active = false;
        info.outputWidth = 1920;
        info.outputHeight = 1080;
        assert(formatDiscordDetails(info) == "AMD FSR 3 Native AA (1920x1080)");
    }
    {
        DiscordPresenceInfo info;
        info.showDetails = true;
        info.backend = UpscalerBackend::AmdFsr;
        info.mode = UpscaleMode::Quality;
        info.fsr4Active = true;
        info.renderWidth = 1707;
        info.renderHeight = 960;
        info.outputWidth = 2560;
        info.outputHeight = 1440;
        assert(formatDiscordDetails(info) == "AMD FSR 4 Quality (1707x960 -> 2560x1440)");
    }
    {
        DiscordPresenceInfo info;
        info.showDetails = true;
        info.backend = UpscalerBackend::AmdFsr;
        info.mode = UpscaleMode::NativeAA;
        info.fsr4Active = true;
        info.outputWidth = 2560;
        info.outputHeight = 1440;
        assert(formatDiscordDetails(info) == "AMD FSR 4 Native AA (2560x1440)");
    }
    {
        DiscordPresenceInfo info;
        info.showDetails = true;
        info.backend = UpscalerBackend::Taa;
        info.mode = UpscaleMode::NativeAA;
        info.outputWidth = 1920;
        info.outputHeight = 1080;
        assert(formatDiscordDetails(info) == "Modded TAA (1920x1080)");
    }
    {
        DiscordPresenceInfo info;
        info.showDetails = true;
        info.backend = UpscalerBackend::BasicTaa;
        info.mode = UpscaleMode::NativeAA;
        info.outputWidth = 1920;
        info.outputHeight = 1080;
        assert(formatDiscordDetails(info) == "TAA (1920x1080)");
    }
    {
        DiscordPresenceInfo info;
        info.showDetails = true;
        info.backend = UpscalerBackend::DittoSr;
        info.mode = UpscaleMode::Quality;
        info.renderWidth = 1280;
        info.renderHeight = 720;
        info.outputWidth = 1920;
        info.outputHeight = 1080;
        assert(formatDiscordDetails(info) == "DittoSR Quality (1280x720 -> 1920x1080)");
    }
    {
        DiscordPresenceInfo info;
        info.showDetails = true;
        info.backend = UpscalerBackend::DittoSr;
        info.mode = UpscaleMode::NativeAA;
        info.outputWidth = 1920;
        info.outputHeight = 1080;
        assert(formatDiscordDetails(info) == "DittoSR Native AA (1920x1080)");
    }
    {
        DiscordPresenceInfo info;
        info.showDetails = true;
        info.backend = UpscalerBackend::IntelXess;
        info.mode = UpscaleMode::Quality;
        info.renderWidth = 1707;
        info.renderHeight = 960;
        info.outputWidth = 2560;
        info.outputHeight = 1440;
        assert(formatDiscordDetails(info) == "Intel XeSS Quality (1707x960 -> 2560x1440)");
    }
    {
        DiscordPresenceInfo info;
        info.showDetails = true;
        info.backend = UpscalerBackend::IntelXess;
        info.mode = UpscaleMode::NativeAA;
        info.outputWidth = 2560;
        info.outputHeight = 1440;
        assert(formatDiscordDetails(info) == "Intel XeSS Native AA (2560x1440)");
    }
    {
        DiscordPresenceInfo info;
        info.showDetails = true;
        info.backend = UpscalerBackend::NvidiaDlss;
        info.mode = UpscaleMode::Native;
        info.outputWidth = 3840;
        info.outputHeight = 2160;
        assert(formatDiscordDetails(info) == "Native (Bypass) (3840x2160)");
    }
    {
        DiscordPresenceInfo info;
        info.showDetails = true;
        info.backend = UpscalerBackend::NvidiaDlss;
        info.mode = UpscaleMode::Quality;
        info.fgBackend = FrameGenerationBackend::AmdFsrFg;
        info.fgMultiplier = 2;
        info.renderWidth = 1707;
        info.renderHeight = 960;
        info.outputWidth = 2560;
        info.outputHeight = 1440;
        assert(formatDiscordDetails(info) == "NVIDIA DLSS Quality + FSR FG (1707x960 -> 2560x1440)");
    }
    {
        DiscordPresenceInfo info;
        info.showDetails = true;
        info.backend = UpscalerBackend::NvidiaDlss;
        info.mode = UpscaleMode::NativeAA;
        info.fgBackend = FrameGenerationBackend::NvidiaDlssG;
        info.fgMultiplier = 2;
        info.outputWidth = 2560;
        info.outputHeight = 1440;
        assert(formatDiscordDetails(info) == "NVIDIA DLAA + DLSS-G (2560x1440)");
    }
    {
        DiscordPresenceInfo info;
        info.showDetails = true;
        info.backend = UpscalerBackend::None;
        info.mode = UpscaleMode::Native;
        info.fgBackend = FrameGenerationBackend::NvidiaDlssG;
        info.fgMultiplier = 3;
        info.outputWidth = 2560;
        info.outputHeight = 1440;
        assert(formatDiscordDetails(info) == "Native (Bypass) + DLSS-G 3x (2560x1440)");
    }

    // Payload structure checks: minimal mode (no details key emitted)
    {
        const std::string payload = buildSetActivityPayload(
            4242, 1700000000ULL, 7, "", "v0.8.2");
        assert(payload.find("\"cmd\":\"SET_ACTIVITY\"") != std::string::npos);
        assert(payload.find("\"pid\":4242") != std::string::npos);
        assert(payload.find("\"type\":0") != std::string::npos);
        assert(payload.find("\"details\"") == std::string::npos);
        assert(payload.find("\"state\":\"v0.8.2\"") != std::string::npos);
        assert(payload.find("\"start\":1700000000") != std::string::npos);
        assert(payload.find("\"large_image\":\"https://cdn2.steamgriddb.com/icon/b353d984bb7fcc173edea010bd999b98/32/128x128.png\"") != std::string::npos);
        assert(payload.find("\"label\":\"Download from Nexus mods\"") != std::string::npos);
        assert(payload.find("\"url\":\"https://nexusmods.com/elitedangerous/mods/15\"") != std::string::npos);
        assert(payload.find("\"label\":\"Download from GitHub\"") != std::string::npos);
        assert(payload.find("\"url\":\"https://github.com/filispeen/EDPE\"") != std::string::npos);
        assert(payload.find("\"nonce\":\"7\"") != std::string::npos);
    }

    // Payload structure checks: detailed mode (details key emitted)
    {
        const std::string payload = buildSetActivityPayload(
            4242, 1700000000ULL, 9,
            "NVIDIA DLSS Quality + DLSS-G (1707x960 -> 2560x1440)",
            "v0.8.2");
        assert(payload.find("\"cmd\":\"SET_ACTIVITY\"") != std::string::npos);
        assert(payload.find("\"type\":0") != std::string::npos);
        assert(payload.find("\"details\":\"NVIDIA DLSS Quality + DLSS-G (1707x960 -> 2560x1440)\"") != std::string::npos);
        assert(payload.find("\"state\":\"v0.8.2\"") != std::string::npos);
        assert(payload.find("\"start\":1700000000") != std::string::npos);
        assert(payload.find("\"large_image\":\"https://cdn2.steamgriddb.com/icon/b353d984bb7fcc173edea010bd999b98/32/128x128.png\"") != std::string::npos);
        assert(payload.find("\"label\":\"Download from Nexus mods\"") != std::string::npos);
        assert(payload.find("\"url\":\"https://nexusmods.com/elitedangerous/mods/15\"") != std::string::npos);
        assert(payload.find("\"label\":\"Download from GitHub\"") != std::string::npos);
        assert(payload.find("\"url\":\"https://github.com/filispeen/EDPE\"") != std::string::npos);
        assert(payload.find("\"nonce\":\"9\"") != std::string::npos);
    }

    {
        const std::string clearPayload = buildClearActivityPayload(4242, 8);
        assert(clearPayload == "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":4242,\"activity\":null},\"nonce\":\"8\"}");
    }

    std::printf("discord_rpc_test passed\n");
    return 0;
}
