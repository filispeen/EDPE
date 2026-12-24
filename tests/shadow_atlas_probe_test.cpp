#include "shadow_atlas_probe.h"

#include <array>
#include <cstdio>
#include <utility>

static int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

int main() {
    using namespace edpe::vis02;

    auto makeDesc = [](uint32_t w, uint32_t h, uint32_t fmt, uint32_t samples, uint32_t bind) {
        Texture2DProbeDesc d{};
        d.width = w;
        d.height = h;
        d.mipLevels = 1u;
        d.arraySize = 1u;
        d.format = fmt;
        d.sampleCount = samples;
        d.bindFlags = bind;
        return d;
    };

    // 1. D16 sun-shadow atlas happy paths (horizontal strips and square high/ultra atlases).
    constexpr uint32_t kDsvSrv = kBindDepthStencil | kBindShaderResource;
    for (const auto& sz : std::array<std::pair<uint32_t, uint32_t>, 8>{{
             {3072u, 1024u},
             {6144u, 2048u},
             {4096u, 1024u},
             {2048u, 1024u},
             {2048u, 2048u},
             {4096u, 4096u},
             {3072u, 2048u},
             {6144u, 4096u},
         }}) {
        const auto r16 = makeDesc(sz.first, sz.second, kDxgiFormatR16Typeless, 1u, kDsvSrv);
        CHECK(isProbeD16DepthTexture(r16));
        CHECK(isSunShadowAtlasDesc(r16));

        const auto d16 = makeDesc(sz.first, sz.second, kDxgiFormatD16Unorm, 1u, kDsvSrv);
        CHECK(isProbeD16DepthTexture(d16));
        CHECK(isSunShadowAtlasDesc(d16));
    }

    // 2. Reject cases for strict sun-shadow atlas classifier.
    // MSAA > 1
    {
        const auto msaa = makeDesc(3072u, 1024u, kDxgiFormatR16Typeless, 4u, kDsvSrv);
        CHECK(isProbeD16DepthTexture(msaa));
        CHECK(!isSunShadowAtlasDesc(msaa));
    }
    // Missing BIND_SHADER_RESOURCE
    {
        const auto noSrv = makeDesc(3072u, 1024u, kDxgiFormatR16Typeless, 1u, kBindDepthStencil);
        CHECK(isProbeD16DepthTexture(noSrv));
        CHECK(!isSunShadowAtlasDesc(noSrv));
    }
    // Missing BIND_DEPTH_STENCIL
    {
        const auto noDsv = makeDesc(3072u, 1024u, kDxgiFormatR16Typeless, 1u, kBindShaderResource);
        CHECK(!isProbeD16DepthTexture(noDsv));
        CHECK(!isSunShadowAtlasDesc(noDsv));
    }
    // Local spot/point shadow sizes (256x256, 512x512, 1024x1024)
    for (uint32_t dim : {256u, 512u, 1024u}) {
        const auto local = makeDesc(dim, dim, kDxgiFormatR16Typeless, 1u, kDsvSrv);
        CHECK(isProbeD16DepthTexture(local));
        CHECK(!isSunShadowAtlasDesc(local));
    }
    // Generic 3:2 render target sizes must not match sun shadow atlas
    for (const auto& sz : std::array<std::pair<uint32_t, uint32_t>, 3>{{
             {1440u, 960u},
             {2160u, 1440u},
             {3000u, 2000u},
         }}) {
        const auto generic32 = makeDesc(sz.first, sz.second, kDxgiFormatR16Typeless, 1u, kDsvSrv);
        CHECK(isProbeD16DepthTexture(generic32));
        CHECK(!isSunShadowAtlasDesc(generic32));
    }
    // Non-D16 formats (R24G8_TYPELESS=44, R32_TYPELESS=39, R8G8B8A8_UNORM=28)
    for (uint32_t fmt : {44u, 39u, 28u}) {
        const auto other = makeDesc(3072u, 1024u, fmt, 1u, kDsvSrv);
        CHECK(!isProbeD16DepthTexture(other));
        CHECK(!isSunShadowAtlasDesc(other));
    }

    // 3. Probe state: CreateTexture2D -> SunShadowDSV correlation, dedup, caps, and reset.
    auto& state = ShadowAtlasProbeState::instance();
    state.reset();
    CHECK(!state.hasKnownSunShadowTextures());

    const auto sunDesc = makeDesc(6144u, 2048u, kDxgiFormatR16Typeless, 1u, kDsvSrv);
    const auto localDesc = makeDesc(1024u, 1024u, kDxgiFormatR16Typeless, 1u, kDsvSrv);
    const uintptr_t kSunTex = 0x100000u;
    const uintptr_t kPreHookTex = 0x200000u;
    const uintptr_t kLocalTex = 0x300000u;

    CHECK(state.recordCreateTexture2D(kSunTex, sunDesc));
    CHECK(!state.recordCreateTexture2D(kSunTex, sunDesc)); // deduplicated
    CHECK(state.hasKnownSunShadowTextures());

    CHECK(state.recordCreateTexture2D(kLocalTex, localDesc));
    CHECK(!state.recordSunShadowCopyIfRelevant(kLocalTex, 0x999u, false));

    bool seen = false;
    CHECK(state.recordSunShadowDsv(0xD501u, kSunTex, seen));
    CHECK(seen);
    // Duplicate DSV does not re-log, but still reports seenInCreateTex2D accurately.
    seen = false;
    CHECK(!state.recordSunShadowDsv(0xD501u, kSunTex, seen));
    CHECK(seen);

    // Pre-hook texture (not in seenD16Textures) reports seenInCreateTex2D == false,
    // and still registers texPtr for Copy* detection.
    seen = true;
    CHECK(state.recordSunShadowDsv(0xD502u, kPreHookTex, seen));
    CHECK(!seen);
    CHECK(state.recordSunShadowCopyIfRelevant(0x8888u, kPreHookTex, false));
    CHECK(!state.recordSunShadowCopyIfRelevant(0x8888u, kPreHookTex, false)); // deduplicated
    CHECK(state.recordSunShadowCopyIfRelevant(0x8888u, kPreHookTex, true));   // CopySubresourceRegion distinct

    // 4. RS deduplication + 16-entry cap (including rsPtr == 0 for default RS).
    CHECK(state.canLogMoreRs());
    CHECK(state.recordSunShadowRs(0u));
    CHECK(!state.recordSunShadowRs(0u));
    for (uintptr_t i = 1u; i < ShadowAtlasProbeState::kMaxSunShadowRsLogs; ++i) {
        CHECK(state.recordSunShadowRs(0x5000u + i));
    }
    CHECK(!state.canLogMoreRs());
    CHECK(!state.recordSunShadowRs(0x9999u));

    // 5. Recycled pointer eviction via forgetTexture() and non-sun D16 reuse.
    CHECK(state.recordCreateTexture2D(kSunTex, localDesc) == false); // already logged ptr
    CHECK(!state.recordSunShadowCopyIfRelevant(0x7777u, kSunTex, false)); // evicted from knownSunShadowTextures_
    state.forgetTexture(kSunTex);
    seen = true;
    CHECK(state.recordSunShadowDsv(0xD503u, kSunTex, seen));
    CHECK(!seen);

    // 6. CreateTexture2D 32-entry log cap still tracks seenD16Textures beyond cap.
    state.reset();
    for (uintptr_t i = 1u; i <= ShadowAtlasProbeState::kMaxCreateTex2DLogs; ++i) {
        CHECK(state.recordCreateTexture2D(0x1000u + i, localDesc));
    }
    // 33rd unique creation does not log, but is still recorded in seenD16Textures_.
    const uintptr_t kTex33 = 0x1000u + ShadowAtlasProbeState::kMaxCreateTex2DLogs + 1u;
    CHECK(!state.recordCreateTexture2D(kTex33, sunDesc));
    seen = false;
    CHECK(state.recordSunShadowDsv(0xD533u, kTex33, seen));
    CHECK(seen);

    // 7. Reset clears all state.
    state.reset();
    CHECK(!state.hasKnownSunShadowTextures());
    CHECK(state.canLogMoreRs());
    seen = true;
    CHECK(state.recordSunShadowDsv(0xD533u, kTex33, seen));
    CHECK(!seen);

    if (g_failures != 0) {
        std::fprintf(stderr, "shadow_atlas_probe_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("shadow_atlas_probe_test: PASS\n");
    return 0;
}
