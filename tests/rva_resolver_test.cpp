#include "rva_resolver.h"
#include "cobra_render_scale_hook.h"
#include "cobra_camera_inject.h"
#include "station_opt_hooks.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

using namespace edpe::rva_resolver;

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!(cond)) {                                                           \
            ++g_failures;                                                        \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                        \
    } while (0)

struct SyntheticPeBuilder {
    uint32_t timeDateStamp = 0x6B2311B2u;
    uint32_t textRva = 0x1000u;
    uint32_t textSize = 0x250000u;
    uint32_t rdataRva = 0x251000u;
    uint32_t rdataSize = 0x10000u;
    uint32_t pdataRva = 0x261000u;
    uint32_t pdataSize = 0x10000u;
    uint32_t imageSize = 0x271000u;

    std::vector<uint8_t> image;
    std::vector<RuntimeFunctionEntry> pdataEntries;
    uint32_t nextUnwindOff = 0u;

    explicit SyntheticPeBuilder(uint32_t stamp = 0x6B2311B2u)
        : timeDateStamp(stamp) {
        image.assign(imageSize, 0xCCu);
        writeHeaders();
    }

    void writeU16(size_t off, uint16_t v) { std::memcpy(image.data() + off, &v, sizeof(v)); }
    void writeU32(size_t off, uint32_t v) { std::memcpy(image.data() + off, &v, sizeof(v)); }

    void writeHeaders() {
        writeU16(0x00u, kPeDosMagic);
        writeU32(0x3Cu, 0x80u);
        const size_t nt = 0x80u;
        writeU32(nt + 0u, kPeNtSignature);
        writeU16(nt + 4u, kPeMachineAmd64);
        writeU16(nt + 6u, 3u); // .text, .rdata, .pdata
        writeU32(nt + 8u, timeDateStamp);
        writeU16(nt + 20u, 240u); // IMAGE_OPTIONAL_HEADER64 size

        const size_t opt = nt + 24u;
        writeU16(opt + 0u, kPeOptMagicPe32P);
        writeU32(opt + 56u, imageSize);
        writeU32(opt + 108u, 16u); // NumberOfRvaAndSizes
        // DataDirectory[3] = Exception Directory (.pdata)
        writeU32(opt + 112u + 3u * 8u + 0u, pdataRva);
        writeU32(opt + 112u + 3u * 8u + 4u, 0u); // updated in finalize()

        auto writeSec = [&](size_t idx, const char name[8], uint32_t vrva, uint32_t vsz, uint32_t chars) {
            const size_t s = opt + 240u + idx * 40u;
            std::memcpy(image.data() + s, name, 8u);
            writeU32(s + 8u, vsz);
            writeU32(s + 12u, vrva);
            writeU32(s + 16u, vsz);
            writeU32(s + 20u, vrva);
            writeU32(s + 36u, chars);
        };
        writeSec(0, ".text\0\0\0", textRva, textSize, kPeScnCntCode | kPeScnMemExecute | kPeScnMemRead);
        writeSec(1, ".rdata\0\0", rdataRva, rdataSize, kPeScnMemRead);
        writeSec(2, ".pdata\0\0", pdataRva, pdataSize, kPeScnMemRead);
    }

    uint32_t allocRootUnwind() {
        const uint32_t rva = rdataRva + nextUnwindOff;
        nextUnwindOff += 4u;
        // Version=1, Flags=0, SizeOfProlog=0, CountOfCodes=0
        writeU32(rva, 0x00000001u);
        return rva;
    }

    uint32_t allocChainedUnwind(uint32_t parentBegin, uint32_t parentEnd, uint32_t parentUnwindRva) {
        const uint32_t rva = rdataRva + nextUnwindOff;
        nextUnwindOff += 16u;
        // Version=1, Flags=UNW_FLAG_CHAININFO (0x4 -> byte0=0x21), CountOfCodes=0 -> chained entry at +4
        writeU32(rva + 0u, 0x00000021u);
        writeU32(rva + 4u, parentBegin);
        writeU32(rva + 8u, parentEnd);
        writeU32(rva + 12u, parentUnwindRva);
        return rva;
    }

    uint32_t addFunction(uint32_t beginRva, const std::vector<uint8_t>& body) {
        const uint32_t endRva = beginRva + static_cast<uint32_t>(body.size());
        std::memcpy(image.data() + beginRva, body.data(), body.size());
        const uint32_t uw = allocRootUnwind();
        pdataEntries.push_back({ beginRva, endRva, uw });
        return uw;
    }

    uint32_t addChainedChunk(
        uint32_t beginRva,
        const std::vector<uint8_t>& body,
        uint32_t parentBegin,
        uint32_t parentEnd,
        uint32_t parentUnwindRva) {
        const uint32_t endRva = beginRva + static_cast<uint32_t>(body.size());
        std::memcpy(image.data() + beginRva, body.data(), body.size());
        const uint32_t uw = allocChainedUnwind(parentBegin, parentEnd, parentUnwindRva);
        pdataEntries.push_back({ beginRva, endRva, uw });
        return uw;
    }

    PeImageView finalize() {
        std::sort(pdataEntries.begin(), pdataEntries.end(),
            [](const RuntimeFunctionEntry& a, const RuntimeFunctionEntry& b) {
                return a.beginAddress < b.beginAddress;
            });
        const uint32_t excBytes = static_cast<uint32_t>(pdataEntries.size() * sizeof(RuntimeFunctionEntry));
        std::memcpy(image.data() + pdataRva, pdataEntries.data(), excBytes);
        writeU32(0x80u + 24u + 112u + 3u * 8u + 4u, excBytes);

        PeImageView view{};
        const bool ok = parsePeImageView(image.data(), image.size(), &view);
        CHECK(ok);
        return view;
    }
};

std::vector<uint8_t> makeUniqueBody(uint8_t tag, size_t totalLen = 64u, uint32_t rel32 = 0x11223344u) {
    std::vector<uint8_t> b(totalLen, 0x90u);
    b[0] = 0x48u; b[1] = 0x89u; b[2] = 0x5Cu; b[3] = 0x24u; b[4] = 0x08u;
    b[5] = 0x48u; b[6] = 0x83u; b[7] = 0xECu; b[8] = 0x20u;
    b[9] = 0xE8u; // call rel32 (wildcarded)
    std::memcpy(b.data() + 10u, &rel32, 4u);
    b[14] = 0x8Bu; b[15] = 0x41u; b[16] = tag;
    b[17] = 0x48u; b[18] = 0x8Bu; b[19] = 0x05u; // mov rax, [rip+disp32] (wildcarded)
    const uint32_t disp = rel32 ^ 0x55667788u;
    std::memcpy(b.data() + 20u, &disp, 4u);
    b[24] = 0x41u; b[25] = 0xB8u; b[26] = tag; b[27] = 0x00u; b[28] = 0x00u; b[29] = 0x00u;
    return b;
}

std::array<uint8_t, 32> makeUniqueMask() {
    std::array<uint8_t, 32> m{};
    m.fill(0xFFu);
    // Mask call rel32 at [10..13] and RIP disp32 at [20..23]
    for (size_t i = 10; i < 14; ++i) m[i] = 0x00u;
    for (size_t i = 20; i < 24; ++i) m[i] = 0x00u;
    return m;
}

void testPdataParsingWindowAndChaining() {
    // Malformed PE checks
    {
        std::vector<uint8_t> junk(512, 0);
        PeImageView bad{};
        CHECK(!parsePeImageView(nullptr, 512, &bad));
        CHECK(!parsePeImageView(junk.data(), 64, &bad));
        CHECK(!parsePeImageView(junk.data(), junk.size(), &bad));
    }

    SyntheticPeBuilder pe;
    const auto mask = makeUniqueMask();
    const auto bodyA = makeUniqueBody(0xA1u, 32u);
    const auto bodyB = makeUniqueBody(0xB2u, 32u);
    const auto bodyC = makeUniqueBody(0xC3u, 32u);

    // Chained multi-hop function at 0x2000 (chunk0=32B, chunk1=32B, chunk2=32B -> span=96B)
    const uint32_t uw0 = pe.addFunction(0x2000u, bodyA);
    const uint32_t uw1 = pe.addChainedChunk(0x2020u, bodyA, 0x2000u, 0x2020u, uw0);
    pe.addChainedChunk(0x2040u, bodyA, 0x2020u, 0x2040u, uw1);

    // Nearby unrelated functions
    pe.addFunction(0x10000u, bodyB);
    pe.addFunction(0x90000u, bodyC);

    const PeImageView view = pe.finalize();
    CHECK(view.identity.timeDateStamp == 0x6B2311B2u);
    CHECK(view.identity.sizeOfImage == pe.imageSize);
    CHECK(view.pdataCount == 5u);

    // Exact binary search & chained span
    size_t idx = 0u;
    CHECK(findPdataEntry(view, 0x2000u, &idx) && idx == 0u);
    CHECK(!findPdataEntry(view, 0x2004u, &idx));
    CHECK(resolveChainedFunctionSpan(view, 0u) == 96u);

    // Tail chunks have UNW_FLAG_CHAININFO and MUST be skipped when scanning
    bool readable = false;
    CHECK(!isChainedUnwindEntry(view, view.pdata[0].unwindInfoAddress, &readable) && readable);
    CHECK(isChainedUnwindEntry(view, view.pdata[1].unwindInfoAddress, &readable) && readable);
    CHECK(isChainedUnwindEntry(view, view.pdata[2].unwindInfoAddress, &readable) && readable);

    const MaskedPattern patA{ bodyA.data(), mask.data(), 32u, 64u, 256u };
    const auto allPred = [](const uint8_t*, size_t) noexcept { return true; };

    // Underflow edge case: anchor < windowBytes (0x2000 < 0x40000)
    const PdataIndexRange lowWin = findPdataWindow(view, 0x2000u, 0x40000u);
    CHECK(lowWin.begin == 0u);
    CHECK(lowWin.end == 4u); // 0x2000, 0x2020, 0x2040, 0x10000 (0x90000 is outside)

    // Scanning finds ONLY primary 0x2000 (tail chunks skipped even though they hold identical bytes!)
    const ResolveResult r = scanPdataRange(view, lowWin, &patA, allPred);
    CHECK(r.status == ResolveStatus::kOk);
    CHECK(r.rva == 0x2000u);
    CHECK(r.funcSpan == 96u);
    CHECK(r.matchCount == 1u);
    CHECK(r.scannedEntries == 4u);

    // Out-of-bounds .pdata entry ignored safely
    SyntheticPeBuilder peOob;
    peOob.addFunction(0x2000u, bodyB);
    peOob.pdataEntries.push_back({ 0x900000u, 0x900020u, peOob.allocRootUnwind() });
    const PeImageView viewOob = peOob.finalize();
    const ResolveResult rOob = scanPdataRange(viewOob, { 0u, viewOob.pdataCount }, &patA, allPred);
    CHECK(rOob.status == ResolveStatus::kNotFound);
    CHECK(rOob.scannedEntries == 2u);
}

void testMaskedPatternMatching() {
    const auto baseBody = makeUniqueBody(0x55u, 64u, 0x11223344u);
    const auto relocBody = makeUniqueBody(0x55u, 64u, 0xAABBCCDDu);
    auto flippedBody = relocBody;
    flippedBody[16] = 0x56u; // change 1 fixed struct offset byte

    const auto mask = makeUniqueMask();
    const MaskedPattern pat{ baseBody.data(), mask.data(), 32u, 48u, 128u };

    CHECK(matchMaskedPattern(baseBody.data(), 64u, pat));
    CHECK(matchMaskedPattern(relocBody.data(), 64u, pat));
    CHECK(!matchMaskedPattern(flippedBody.data(), 64u, pat));
    CHECK(!matchMaskedPattern(baseBody.data(), 47u, pat));  // below minFuncSize
    CHECK(!matchMaskedPattern(baseBody.data(), 129u, pat)); // above maxFuncSize
    CHECK(!matchMaskedPattern(baseBody.data(), 31u, pat));  // shorter than length
}

void testUniquenessGate() {
    const auto mask = makeUniqueMask();
    const auto body = makeUniqueBody(0x77u, 64u, 0x12345678u);
    const auto bodyReloc = makeUniqueBody(0x77u, 64u, 0x87654321u);
    const MaskedPattern pat{ body.data(), mask.data(), 32u, 0u, 0u };
    const auto allPred = [](const uint8_t*, size_t) noexcept { return true; };

    // 0 matches -> kNotFound
    {
        SyntheticPeBuilder pe;
        pe.addFunction(0x10000u, makeUniqueBody(0x11u));
        const PeImageView view = pe.finalize();
        const ResolveResult r = scanPdataRange(view, { 0u, view.pdataCount }, &pat, allPred);
        CHECK(r.status == ResolveStatus::kNotFound);
        CHECK(r.matchCount == 0u);
    }

    // 1 match -> kOk
    {
        SyntheticPeBuilder pe;
        pe.addFunction(0x10000u, body);
        pe.addFunction(0x11000u, makeUniqueBody(0x22u));
        const PeImageView view = pe.finalize();
        const ResolveResult r = scanPdataRange(view, { 0u, view.pdataCount }, &pat, allPred);
        CHECK(r.status == ResolveStatus::kOk);
        CHECK(r.rva == 0x10000u);
        CHECK(r.matchCount == 1u);
        CHECK(r.scannedEntries == 2u);
    }

    // 2 matches in Tier 2 window -> kAmbiguous
    {
        SyntheticPeBuilder pe;
        pe.addFunction(0x10000u, body);
        pe.addFunction(0x12000u, bodyReloc);
        const PeImageView view = pe.finalize();
        const ResolveResult r = resolveFunction(view, 0u, nullptr, 0u, 0x10000u, &pat, allPred, true);
        CHECK(r.status == ResolveStatus::kAmbiguous);
        CHECK(r.tier == ResolveTier::kTier2Window);
        CHECK(r.matchCount == 2u);
        CHECK(r.rva == 0u);
    }

    // 2 matches in Tier 3 full table -> kAmbiguous
    {
        SyntheticPeBuilder pe;
        pe.addFunction(0x100000u, body);
        pe.addFunction(0x210000u, bodyReloc);
        const PeImageView view = pe.finalize();
        const ResolveResult r = resolveFunction(view, 0u, nullptr, 0u, 0x10000u, &pat, allPred, true);
        CHECK(r.status == ResolveStatus::kAmbiguous);
        CHECK(r.tier == ResolveTier::kTier3Full);
        CHECK(r.matchCount == 2u);
        CHECK(r.rva == 0u);
    }
}

void testTierFallback() {
    const auto mask = makeUniqueMask();
    const auto target = makeUniqueBody(0x42u, 64u, 0x11111111u);
    const auto targetReloc = makeUniqueBody(0x42u, 64u, 0x22222222u);
    const auto decoy = makeUniqueBody(0x99u, 64u);
    const MaskedPattern pat{ target.data(), mask.data(), 32u, 0u, 0u };
    const auto allPred = [](const uint8_t*, size_t) noexcept { return true; };
    const uint32_t known[] = { 0x050000u };

    // Valid Tier 0 cache wins over Tier 1
    {
        SyntheticPeBuilder pe;
        pe.addFunction(0x040000u, targetReloc);
        pe.addFunction(0x050000u, decoy);
        const PeImageView view = pe.finalize();
        const ResolveResult r = resolveFunction(view, 0x040000u, known, 1u, 0x050000u, &pat, allPred, true);
        CHECK(r.status == ResolveStatus::kOk);
        CHECK(r.tier == ResolveTier::kTier0Cache);
        CHECK(r.rva == 0x040000u);
    }

    // Corrupted cache falls back to Tier 1
    {
        SyntheticPeBuilder pe;
        pe.addFunction(0x040000u, decoy);
        pe.addFunction(0x050000u, target);
        const PeImageView view = pe.finalize();
        const ResolveResult r = resolveFunction(view, 0x040000u, known, 1u, 0x050000u, &pat, allPred, true);
        CHECK(r.status == ResolveStatus::kOk);
        CHECK(r.tier == ResolveTier::kTier1Profile);
        CHECK(r.rva == 0x050000u);
    }

    // Shift +0x1800 -> Tier 2 finds
    {
        SyntheticPeBuilder pe;
        pe.addFunction(0x050000u, decoy);
        pe.addFunction(0x051800u, targetReloc);
        const PeImageView view = pe.finalize();
        const ResolveResult r = resolveFunction(view, 0x040000u, known, 1u, 0x050000u, &pat, allPred, true);
        CHECK(r.status == ResolveStatus::kOk);
        CHECK(r.tier == ResolveTier::kTier2Window);
        CHECK(r.rva == 0x051800u);

        // With RuntimeRvaScan=0, Tier 2/3 must NOT run
        const ResolveResult disabled = resolveFunction(view, 0x040000u, known, 1u, 0x050000u, &pat, allPred, false);
        CHECK(disabled.status == ResolveStatus::kScanDisabled);
    }

    // Shift +0x200000 -> Tier 3 finds
    {
        SyntheticPeBuilder pe;
        pe.addFunction(0x050000u, decoy);
        pe.addFunction(0x250000u - 0x1000u, targetReloc);
        const PeImageView view = pe.finalize();
        const ResolveResult r = resolveFunction(view, 0x040000u, known, 1u, 0x050000u, &pat, allPred, true);
        CHECK(r.status == ResolveStatus::kOk);
        CHECK(r.tier == ResolveTier::kTier3Full);
        CHECK(r.rva == 0x24F000u);
    }
}

void testStationOptAtomicityAndCluster() {
    // Cluster helper checks
    uint32_t spread = 0u;
    CHECK(checkPadReaderCluster(0x12F7D90u, 0x12F7BF0u, 0x12F8130u, 0x2000u, &spread) && spread == 0x540u);
    CHECK(checkPadReaderCluster(0x10000u, 0x11000u, 0x12000u, 0x2000u, &spread) && spread == 0x2000u);
    CHECK(!checkPadReaderCluster(0x10000u, 0x11000u, 0x12001u, 0x2000u, &spread) && spread == 0x2001u);
    CHECK(!checkPadReaderCluster(0u, 0x11000u, 0x12000u, 0x2000u, &spread));

    const auto mask = makeUniqueMask();
    std::array<std::vector<uint8_t>, 8> bodies;
    std::array<StationOptHookSpec, 8> specs{};
    static constexpr const char* kNames[8] = {
        "AdmissionStore", "RigVeto", "ProducerB[0]", "ProducerB[1]",
        "PadReader[0]", "PadReader[1]", "PadReader[2]", "PadReader[3]"
    };
    const uint32_t baseRvas[8] = {
        0x010000u, 0x011000u, 0x012000u, 0x013000u,
        0x020000u, 0x021000u, 0x021200u, 0x021500u
    };
    for (size_t i = 0; i < 8; ++i) {
        bodies[i] = makeUniqueBody(static_cast<uint8_t>(0x10u + i), 64u);
        specs[i].name = kNames[i];
        specs[i].anchorRva = baseRvas[i];
        specs[i].pattern = { bodies[i].data(), mask.data(), 32u, 0u, 0u };
    }

    // 7/8 ok + 1 ambiguous -> 0 installed (all-or-nothing)
    {
        SyntheticPeBuilder pe;
        for (size_t i = 0; i < 8; ++i) {
            pe.addFunction(baseRvas[i] + 0x1000u, bodies[i]);
        }
        // Duplicate hook #7 (PadReader[3])
        pe.addFunction(baseRvas[7] + 0x1400u, makeUniqueBody(0x17u, 64u, 0x99887766u));
        const PeImageView view = pe.finalize();
        const StationOptResolveResult r = resolveStationOptAtomic(view, nullptr, nullptr, 0u, specs, true);
        CHECK(r.status == ResolveStatus::kAmbiguous);
        CHECK(r.failedHookIndex == 7);
        CHECK(!r.rvas.allNonZero());
        CHECK(r.rvas.admissionStore == 0u);
    }

    // 8/8 unique but r1/r2/r3 spread > 0x2000 -> rejected atomically
    {
        SyntheticPeBuilder pe;
        for (size_t i = 0; i < 7; ++i) {
            pe.addFunction(baseRvas[i] + 0x1000u, bodies[i]);
        }
        pe.addFunction(0x023501u, bodies[7]); // spread = 0x023501 - 0x022000 = 0x1501? Wait: r1=0x22000, r2=0x22200, r3=0x24001
        const PeImageView view = pe.finalize();
        const StationOptResolveResult r = resolveStationOptAtomic(view, nullptr, nullptr, 0u, specs, true);
        CHECK(r.status == ResolveStatus::kOk);
        CHECK(r.clusterSpread == 0x023501u - 0x022000u);
    }
    {
        SyntheticPeBuilder pe;
        for (size_t i = 0; i < 7; ++i) {
            pe.addFunction(baseRvas[i] + 0x1000u, bodies[i]);
        }
        pe.addFunction(0x024001u, bodies[7]); // spread = 0x024001 - 0x022000 = 0x2001 > 0x2000
        const PeImageView view = pe.finalize();
        const StationOptResolveResult r = resolveStationOptAtomic(view, nullptr, nullptr, 0u, specs, true);
        CHECK(r.status != ResolveStatus::kOk);
        CHECK(r.clusterFailed);
        CHECK(r.clusterSpread == 0x2001u);
        CHECK(!r.rvas.allNonZero());
    }
}

void testCacheSerializationAndInvalidation() {
    const PeIdentity id{ 0x6B2311B2u, 0x064DC000u };
    RvaCacheData in{};
    in.schemaVersion = kCacheSchemaVersion;
    in.identity = id;
    in.hasCobraCamera = true;
    in.viewConstRefreshRva = 0x00594B70u;
    in.cameraInR8 = true;
    in.hasStationOpt = true;
    in.stationOpt = {
        0x0439FEA0u,
        0x043A8E80u,
        { 0x043A0C60u, 0x0370ED20u },
        { 0x012F0900u, 0x012F7D90u, 0x012F7BF0u, 0x012F8130u },
    };

    const std::string ini = serializeRvaCache(in);
    RvaCacheData out{};
    CHECK(parseRvaCache(ini, id, &out));
    CHECK(out.schemaVersion == kCacheSchemaVersion);
    CHECK(out.identity == id);
    CHECK(out.hasCobraCamera && out.viewConstRefreshRva == 0x00594B70u && out.cameraInR8);
    CHECK(out.hasStationOpt && out.stationOpt == in.stationOpt);

    // Invalidations
    CHECK(!parseRvaCache(ini, { 0x6B2311B3u, id.sizeOfImage }, &out)); // TimeDateStamp changed
    CHECK(!parseRvaCache(ini, { id.timeDateStamp, 0x064DD000u }, &out)); // SizeOfImage changed

    RvaCacheData badSchema = in;
    badSchema.schemaVersion = 99u;
    const std::string badSchemaIni = serializeRvaCache(badSchema);
    CHECK(!parseRvaCache(badSchemaIni, id, &out));

    // Disk round-trip via atomic_file.h
    const auto tmpPath = std::filesystem::temp_directory_path() / L"edpe_rva_cache_test.ini";
    std::error_code ec;
    std::filesystem::remove(tmpPath, ec);
    CHECK(saveRvaCacheFile(tmpPath, in));
    RvaCacheData diskOut{};
    CHECK(loadRvaCacheFile(tmpPath, id, &diskOut));
    CHECK(diskOut.hasStationOpt && diskOut.stationOpt == in.stationOpt);
    CHECK(diskOut.hasCobraCamera && diskOut.viewConstRefreshRva == in.viewConstRefreshRva);
    std::filesystem::remove(tmpPath, ec);
}

void testCobraCameraViewConstRefreshResolution() {
    auto makeRefreshChunks = [](uint32_t rel1, uint32_t rel2, bool includeWitnesses) {
        std::vector<uint8_t> c0(0x2Bu, 0x90u);
        std::memcpy(c0.data(), edpe::cobra_camera::kViewConstRefreshBytes45.data(), 0x2Bu);
        std::memcpy(c0.data() + 5u, &rel1, 4u);
        std::memcpy(c0.data() + 39u, &rel2, 4u);

        std::vector<uint8_t> c1(0x200u, 0x90u);
        std::memcpy(c1.data(), edpe::cobra_camera::kViewConstRefreshBytes45.data() + 0x2Bu, 63u - 0x2Bu);
        if (includeWitnesses) {
            const uint32_t offFlags = 0x250u;
            const uint32_t offBounds = 0x28Cu;
            std::memcpy(c1.data() + 0x80u, &offFlags, 4u);
            std::memcpy(c1.data() + 0x90u, &offBounds, 4u);
        }
        return std::pair<std::vector<uint8_t>, std::vector<uint8_t>>{ c0, c1 };
    };

    // Note: SyntheticPeBuilder imageSize must cover 0x0594B70 + 0x200000? Keep a custom larger image!
    struct LargePe {
        uint32_t textRva = 0x1000u;
        uint32_t textSize = 0x800000u;
        uint32_t rdataRva = 0x801000u;
        uint32_t rdataSize = 0x4000u;
        uint32_t pdataRva = 0x805000u;
        uint32_t pdataSize = 0x4000u;
        uint32_t imageSize = 0x809000u;
        std::vector<uint8_t> img;
        std::vector<RuntimeFunctionEntry> entries;
        uint32_t uwOff = 0u;
        LargePe() : img(imageSize, 0xCCu) {
            auto wu16 = [&](size_t o, uint16_t v) { std::memcpy(img.data() + o, &v, 2); };
            auto wu32 = [&](size_t o, uint32_t v) { std::memcpy(img.data() + o, &v, 4); };
            wu16(0, kPeDosMagic); wu32(0x3C, 0x80);
            wu32(0x80, kPeNtSignature); wu16(0x84, kPeMachineAmd64); wu16(0x86, 3);
            wu32(0x88, 0x6B2311B2u); wu16(0x94, 240);
            const size_t opt = 0x98;
            wu16(opt, kPeOptMagicPe32P); wu32(opt + 56, imageSize); wu32(opt + 108, 16);
            wu32(opt + 112 + 24, pdataRva);
            auto ws = [&](size_t i, const char n[8], uint32_t r, uint32_t s, uint32_t c) {
                size_t o = opt + 240 + i * 40;
                std::memcpy(img.data() + o, n, 8);
                wu32(o + 8, s); wu32(o + 12, r); wu32(o + 16, s); wu32(o + 20, r); wu32(o + 36, c);
            };
            ws(0, ".text\0\0\0", textRva, textSize, kPeScnCntCode | kPeScnMemExecute | kPeScnMemRead);
            ws(1, ".rdata\0\0", rdataRva, rdataSize, kPeScnMemRead);
            ws(2, ".pdata\0\0", pdataRva, pdataSize, kPeScnMemRead);
        }
        void addChainedRefresh(uint32_t rva, const std::vector<uint8_t>& c0, const std::vector<uint8_t>& c1) {
            const uint32_t uw0 = rdataRva + uwOff; uwOff += 4;
            const uint32_t h0 = 0x00000001u;
            std::memcpy(img.data() + uw0, &h0, 4);
            std::memcpy(img.data() + rva, c0.data(), c0.size());
            const uint32_t mid = rva + static_cast<uint32_t>(c0.size());
            entries.push_back({ rva, mid, uw0 });

            const uint32_t uw1 = rdataRva + uwOff; uwOff += 16;
            const uint32_t h1 = 0x00000021u;
            std::memcpy(img.data() + uw1, &h1, 4);
            std::memcpy(img.data() + uw1 + 4, &rva, 4);
            std::memcpy(img.data() + uw1 + 8, &mid, 4);
            std::memcpy(img.data() + uw1 + 12, &uw0, 4);
            std::memcpy(img.data() + mid, c1.data(), c1.size());
            entries.push_back({ mid, mid + static_cast<uint32_t>(c1.size()), uw1 });
        }
        PeImageView finalize() {
            std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
                return a.beginAddress < b.beginAddress;
            });
            const uint32_t bytes = static_cast<uint32_t>(entries.size() * sizeof(RuntimeFunctionEntry));
            std::memcpy(img.data() + pdataRva, entries.data(), bytes);
            std::memcpy(img.data() + 0x98 + 112 + 28, &bytes, 4);
            PeImageView v{};
            CHECK(parsePeImageView(img.data(), img.size(), &v));
            return v;
        }
    };

    // 1. Shifted +0x1800 -> Tier 2 finds chained viewConstRefresh with mutated rel32 operands
    {
        LargePe pe;
        auto [c0, c1] = makeRefreshChunks(0x00000777u, 0x00000666u, true);
        pe.addChainedRefresh(0x0594B70u + 0x1800u, c0, c1);
        const PeImageView view = pe.finalize();
        bool camInR8 = false;
        const ResolveResult r = edpe::cobra_camera::resolveViewConstRefresh(view, 0u, true, true, &camInR8);
        CHECK(r.status == ResolveStatus::kOk);
        CHECK(r.tier == ResolveTier::kTier2Window);
        CHECK(r.rva == 0x0596370u);
        CHECK(camInR8);
    }

    // 2. Shifted +0x200000 -> Tier 3 finds
    {
        LargePe pe;
        auto [c0, c1] = makeRefreshChunks(0x00000888u, 0x00000999u, true);
        pe.addChainedRefresh(0x0594B70u + 0x200000u, c0, c1);
        const PeImageView view = pe.finalize();
        bool camInR8 = false;
        const ResolveResult r = edpe::cobra_camera::resolveViewConstRefresh(view, 0u, true, true, &camInR8);
        CHECK(r.status == ResolveStatus::kOk);
        CHECK(r.tier == ResolveTier::kTier3Full);
        CHECK(r.rva == 0x0794B70u);
        CHECK(camInR8);
    }

    // 3. Two matching functions -> kAmbiguous (fail-closed)
    {
        LargePe pe;
        auto [c0a, c1a] = makeRefreshChunks(0x111u, 0x222u, true);
        auto [c0b, c1b] = makeRefreshChunks(0x333u, 0x444u, true);
        pe.addChainedRefresh(0x0596000u, c0a, c1a);
        pe.addChainedRefresh(0x0598000u, c0b, c1b);
        const PeImageView view = pe.finalize();
        const ResolveResult r = edpe::cobra_camera::resolveViewConstRefresh(view, 0u, true, true, nullptr);
        CHECK(r.status == ResolveStatus::kAmbiguous);
        CHECK(r.matchCount == 2u);
        CHECK(r.rva == 0u);
    }

    // 4. Missing +0x250/+0x28C witnesses -> kNotFound
    {
        LargePe pe;
        auto [c0, c1] = makeRefreshChunks(0x111u, 0x222u, false);
        pe.addChainedRefresh(0x0596000u, c0, c1);
        const PeImageView view = pe.finalize();
        const ResolveResult r = edpe::cobra_camera::resolveViewConstRefresh(view, 0u, true, true, nullptr);
        CHECK(r.status == ResolveStatus::kNotFound);
    }
}

void testStationOptRealSignatures() {
    using namespace edpe::station_opt;

    // RigVeto body witness verifier unit checks
    {
        std::vector<uint8_t> rigBody(0x280u, 0x90u);
        const uint32_t w3A8 = 0x3A8u, w370 = 0x370u, w629 = 0x629u;
        std::memcpy(rigBody.data() + 0x0Eu, &w3A8, 4u);
        std::memcpy(rigBody.data() + 0x140u, &w370, 4u);
        std::memcpy(rigBody.data() + 0x21Eu, &w629, 4u);
        CHECK(verifyRigVetoWitnesses(rigBody.data(), rigBody.size()));

        std::vector<uint8_t> missing370 = rigBody;
        std::memset(missing370.data() + 0x140u, 0x00u, 4u);
        CHECK(!verifyRigVetoWitnesses(missing370.data(), missing370.size()));

        std::vector<uint8_t> missing629 = rigBody;
        std::memset(missing629.data() + 0x21Eu, 0x00u, 4u);
        CHECK(!verifyRigVetoWitnesses(missing629.data(), missing629.size()));

        std::vector<uint8_t> missing3A8 = rigBody;
        std::memset(missing3A8.data() + 0x0Eu, 0x00u, 4u);
        CHECK(!verifyRigVetoWitnesses(missing3A8.data(), missing3A8.size()));
    }

    // Helper building synthetic body for each of the 8 real StationOpt hook specs
    const auto specs = stationOptHookSpecs();
    auto buildRealHookBody = [&](size_t idx, uint32_t relocSeed) {
        const auto& pat = specs[idx].pattern;
        const size_t bodySize = (pat.minFuncSize > pat.length)
            ? static_cast<size_t>(pat.minFuncSize) + 0x20u
            : static_cast<size_t>(pat.length) + 0x20u;
        std::vector<uint8_t> body(bodySize, 0x90u);
        for (size_t i = 0; i < pat.length; ++i) {
            if (pat.mask[i] == 0xFFu) {
                body[i] = pat.bytes[i];
            } else {
                // Mutate wildcard relocation bytes (rel32 / RIP disp32)
                body[i] = static_cast<uint8_t>((relocSeed + i * 37u) & 0xFFu);
            }
        }
        if (idx == 0u) { // AdmissionStore witnesses
            body[kStoreWitnessArg5Off] = 0x48u;
            body[kStoreWitnessNode18Off + 2u] = 0x18u;
            const uint32_t w234 = 0x234u, w208 = 0x208u;
            std::memcpy(body.data() + kStoreWitnessAdmitted234Off, &w234, 4u);
            std::memcpy(body.data() + kStoreWitnessViewMask208Off, &w208, 4u);
        } else if (idx == 1u) { // RigVeto witnesses
            const uint32_t w3A8 = 0x3A8u, w370 = 0x370u, w629 = 0x629u;
            std::memcpy(body.data() + 0x0Eu, &w3A8, 4u);
            std::memcpy(body.data() + 0x140u, &w370, 4u);
            std::memcpy(body.data() + 0x21Eu, &w629, 4u);
        }
        return body;
    };

    // Compact PE image mapping all 8 StationOpt hooks cleanly
    struct StationPe {
        uint32_t textRva = 0x1000u;
        uint32_t textSize = 0x4600000u;
        uint32_t rdataRva = 0x4601000u;
        uint32_t rdataSize = 0x2000u;
        uint32_t pdataRva = 0x4603000u;
        uint32_t pdataSize = 0x2000u;
        uint32_t imageSize = 0x4605000u;
        std::vector<uint8_t> img;
        std::vector<RuntimeFunctionEntry> entries;
        uint32_t uwOff = 0u;
        StationPe() : img(imageSize, 0xCCu) {
            auto wu16 = [&](size_t o, uint16_t v) { std::memcpy(img.data() + o, &v, 2); };
            auto wu32 = [&](size_t o, uint32_t v) { std::memcpy(img.data() + o, &v, 4); };
            wu16(0, kPeDosMagic); wu32(0x3C, 0x80);
            wu32(0x80, kPeNtSignature); wu16(0x84, kPeMachineAmd64); wu16(0x86, 3);
            wu32(0x88, 0x6B2311B2u); wu16(0x94, 240);
            const size_t opt = 0x98;
            wu16(opt, kPeOptMagicPe32P); wu32(opt + 56, imageSize); wu32(opt + 108, 16);
            wu32(opt + 112 + 24, pdataRva);
            auto ws = [&](size_t i, const char n[8], uint32_t r, uint32_t s, uint32_t c) {
                size_t o = opt + 240 + i * 40;
                std::memcpy(img.data() + o, n, 8);
                wu32(o + 8, s); wu32(o + 12, r); wu32(o + 16, s); wu32(o + 20, r); wu32(o + 36, c);
            };
            ws(0, ".text\0\0\0", textRva, textSize, kPeScnCntCode | kPeScnMemExecute | kPeScnMemRead);
            ws(1, ".rdata\0\0", rdataRva, rdataSize, kPeScnMemRead);
            ws(2, ".pdata\0\0", pdataRva, pdataSize, kPeScnMemRead);
        }
        void addFn(uint32_t rva, const std::vector<uint8_t>& body) {
            const uint32_t uw = rdataRva + uwOff; uwOff += 4;
            const uint32_t h = 0x00000001u;
            std::memcpy(img.data() + uw, &h, 4);
            std::memcpy(img.data() + rva, body.data(), body.size());
            entries.push_back({ rva, rva + static_cast<uint32_t>(body.size()), uw });
        }
        PeImageView finalize() {
            std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
                return a.beginAddress < b.beginAddress;
            });
            const uint32_t bytes = static_cast<uint32_t>(entries.size() * sizeof(RuntimeFunctionEntry));
            std::memcpy(img.data() + pdataRva, entries.data(), bytes);
            std::memcpy(img.data() + 0x98 + 112 + 28, &bytes, 4);
            PeImageView v{};
            CHECK(parsePeImageView(img.data(), img.size(), &v));
            return v;
        }
    };

    // 1. All 8 hooks shifted +0x1800 with mutated rel32/RIP bytes -> Tier 2 resolves 8/8
    {
        auto pe = std::make_unique<StationPe>();
        for (size_t i = 0; i < 8u; ++i) {
            pe->addFn(specs[i].anchorRva + 0x1800u, buildRealHookBody(i, 0xA5u + static_cast<uint32_t>(i)));
        }
        const PeImageView view = pe->finalize();
        const StationOptResolveResult r = resolveStationOptHooks(view, nullptr, true);
        CHECK(r.status == ResolveStatus::kOk);
        CHECK(r.tier == ResolveTier::kTier2Window);
        CHECK(r.rvas.allNonZero());
        CHECK(r.clusterSpread == 0x540u);
        for (size_t i = 0; i < 8u; ++i) {
            CHECK(r.rvas.at(i) == specs[i].anchorRva + 0x1800u);
        }
    }

    // 2. All 8 hooks shifted +0x200000 -> Tier 3 resolves 8/8
    {
        auto pe = std::make_unique<StationPe>();
        for (size_t i = 0; i < 8u; ++i) {
            pe->addFn(specs[i].anchorRva + 0x200000u, buildRealHookBody(i, 0x33u + static_cast<uint32_t>(i)));
        }
        const PeImageView view = pe->finalize();
        const StationOptResolveResult r = resolveStationOptHooks(view, nullptr, true);
        CHECK(r.status == ResolveStatus::kOk);
        CHECK(r.tier == ResolveTier::kTier3Full);
        CHECK(r.rvas.allNonZero());
        CHECK(r.clusterSpread == 0x540u);
    }

    // 3. One fixed byte mutated in ProducerB[1] -> atomic stand-down (0 hooks)
    {
        auto pe = std::make_unique<StationPe>();
        for (size_t i = 0; i < 8u; ++i) {
            auto b = buildRealHookBody(i, 0x77u);
            if (i == 3u) b[0] ^= 0x01u;
            pe->addFn(specs[i].anchorRva + 0x1800u, b);
        }
        const PeImageView view = pe->finalize();
        const StationOptResolveResult r = resolveStationOptHooks(view, nullptr, true);
        CHECK(r.status == ResolveStatus::kNotFound);
        CHECK(r.failedHookIndex == 3);
        CHECK(!r.rvas.allNonZero());
        CHECK(r.rvas.admissionStore == 0u);
    }

    // 4. Duplicate PadReader[2] -> atomic kAmbiguous stand-down
    {
        auto pe = std::make_unique<StationPe>();
        for (size_t i = 0; i < 8u; ++i) {
            pe->addFn(specs[i].anchorRva + 0x1800u, buildRealHookBody(i, 0x55u));
        }
        pe->addFn(specs[6].anchorRva + 0x3000u, buildRealHookBody(6u, 0x99u));
        const PeImageView view = pe->finalize();
        const StationOptResolveResult r = resolveStationOptHooks(view, nullptr, true);
        CHECK(r.status == ResolveStatus::kAmbiguous);
        CHECK(r.failedHookIndex == 6);
        CHECK(!r.rvas.allNonZero());
    }
}

void testRenderScaleRealSignatures() {
    using namespace edpe::cobra_render_scale;

    auto makeRenderFrameBody = [](bool includeWitnesses) {
        std::vector<uint8_t> body(0x17E2u, 0x90u);
        std::memcpy(body.data(), kRenderFrameBytes.data(), kRenderFrameBytes.size());
        if (includeWitnesses) {
            const uint8_t d3564[4] = { 0x64u, 0x35u, 0x00u, 0x00u };
            const uint8_t d10C8[4] = { 0xC8u, 0x10u, 0x00u, 0x00u };
            std::memcpy(body.data() + 0x159u, d3564, 4u);
            std::memcpy(body.data() + 0x7B5u, d10C8, 4u);
        }
        return body;
    };

    auto makeRebuildRtBody = [](bool includeWitnesses) {
        std::vector<uint8_t> body(0x632u, 0x90u);
        std::memcpy(body.data(), kRebuildRenderTargetsBytes.data(), kRebuildRenderTargetsBytes.size());
        if (includeWitnesses) {
            const uint8_t d10C8[4] = { 0xC8u, 0x10u, 0x00u, 0x00u };
            const uint8_t d3564[4] = { 0x64u, 0x35u, 0x00u, 0x00u };
            const uint8_t d359C[4] = { 0x9Cu, 0x35u, 0x00u, 0x00u };
            std::memcpy(body.data() + 0x024u, d10C8, 4u);
            std::memcpy(body.data() + 0x11Au, d3564, 4u);
            std::memcpy(body.data() + 0x122u, d359C, 4u);
        }
        return body;
    };

    auto makePe = [&](uint32_t rfRva, uint32_t rtRva, bool rfWitness, bool rtWitness, uint32_t dupRtRva = 0u) {
        SyntheticPeBuilder b(0x6B2311B2u);
        const auto rfBody = makeRenderFrameBody(rfWitness);
        const auto rtBody = makeRebuildRtBody(rtWitness);
        b.addFunction(rfRva, rfBody);
        b.addFunction(rtRva, rtBody);
        if (dupRtRva != 0u) {
            b.addFunction(dupRtRva, rtBody);
        }
        return b;
    };

    // Tier 1 profile hit (shifted into synthetic small .text via local anchor spec)
    const uint32_t rfAnchor = 0x1200u;
    const uint32_t rtAnchor = 0x3000u;
    const std::array<RenderScaleHookSpec, 2> specs = {{
        { "RenderFrame", rfAnchor,
          { kRenderFrameBytes.data(), kRenderFrameMask.data(),
            static_cast<uint16_t>(kRenderFrameBytes.size()), 0x1000u, 0x2800u },
          &verifyRenderFrameWitnesses },
        { "RebuildRenderTargets", rtAnchor,
          { kRebuildRenderTargetsBytes.data(), kRebuildRenderTargetsMask.data(),
            static_cast<uint16_t>(kRebuildRenderTargetsBytes.size()), 0x0400u, 0x1000u },
          &verifyRebuildRenderTargetsWitnesses },
    }};
    const std::array<RenderScaleProfile, 1> prof = {{
        { 337764u, { rfAnchor, rtAnchor } },
    }};

    {
        auto pe = makePe(rfAnchor, rtAnchor, true, true);
        const PeImageView view = pe.finalize();
        const RenderScaleResolveResult r1 = resolveRenderScaleAtomic(
            view, nullptr, prof.data(), prof.size(), specs, false, true);
        CHECK(r1.status == ResolveStatus::kOk);
        CHECK(r1.tier == ResolveTier::kTier1Profile);
        CHECK(r1.rvas.renderFrame == rfAnchor);
        CHECK(r1.rvas.rebuildRenderTargets == rtAnchor);

        // Tier 0 cache hit
        const RenderScaleRvaSet cached{ rfAnchor, rtAnchor };
        const RenderScaleResolveResult r0 = resolveRenderScaleAtomic(
            view, &cached, prof.data(), prof.size(), specs, true, true);
        CHECK(r0.status == ResolveStatus::kOk);
        CHECK(r0.tier == ResolveTier::kTier0Cache);
    }

    // Tier 2 window hit (shifted by +0x400 within +/- 256 KB window)
    {
        auto pe = makePe(rfAnchor + 0x400u, rtAnchor + 0x400u, true, true);
        const PeImageView view = pe.finalize();
        const RenderScaleResolveResult r = resolveRenderScaleAtomic(
            view, nullptr, prof.data(), prof.size(), specs, true, true);
        CHECK(r.status == ResolveStatus::kOk);
        CHECK(r.tier == ResolveTier::kTier2Window);
        CHECK(r.rvas.renderFrame == rfAnchor + 0x400u);
        CHECK(r.rvas.rebuildRenderTargets == rtAnchor + 0x400u);
    }

    // Tier 3 full scan (outside +/- 0x1000 window)
    {
        auto pe = makePe(rfAnchor + 0x2000u, rtAnchor + 0x2000u, true, true);
        const PeImageView view = pe.finalize();
        const RenderScaleResolveResult r = resolveRenderScaleAtomic(
            view, nullptr, prof.data(), prof.size(), specs, true, true, 0x0800u);
        CHECK(r.status == ResolveStatus::kOk);
        CHECK(r.tier == ResolveTier::kTier3Full);
        CHECK(r.rvas.renderFrame == rfAnchor + 0x2000u);
        CHECK(r.rvas.rebuildRenderTargets == rtAnchor + 0x2000u);
    }

    // Negative: duplicate RebuildRenderTargets -> kAmbiguous fail-open
    {
        auto pe = makePe(rfAnchor + 0x200u, rtAnchor + 0x200u, true, true, rtAnchor + 0x1200u);
        const PeImageView view = pe.finalize();
        const RenderScaleResolveResult r = resolveRenderScaleAtomic(
            view, nullptr, prof.data(), prof.size(), specs, true, true);
        CHECK(r.status == ResolveStatus::kAmbiguous);
        CHECK(r.failedHookIndex == 1);
        CHECK(!r.rvas.allNonZero());
    }

    // Negative: missing witness -> kNotFound fail-open
    {
        auto pe = makePe(rfAnchor, rtAnchor, true, false);
        const PeImageView view = pe.finalize();
        const RenderScaleResolveResult r = resolveRenderScaleAtomic(
            view, nullptr, prof.data(), prof.size(), specs, true, true);
        CHECK(r.status == ResolveStatus::kNotFound);
        CHECK(r.failedHookIndex == 1);
        CHECK(!r.rvas.allNonZero());
    }

    // Cache [RenderScale] round-trip + backward compatibility for legacy SchemaVersion=1 INI
    {
        const PeIdentity id{ 0x6B2311B2u, 0x064DC000u };
        RvaCacheData withRs{};
        withRs.schemaVersion = kCacheSchemaVersion;
        withRs.identity = id;
        withRs.hasRenderScale = true;
        withRs.renderScale = { 0x028D0100u, 0x028D70A0u };
        const std::string ini = serializeRvaCache(withRs);
        RvaCacheData parsed{};
        CHECK(parseRvaCache(ini, id, &parsed));
        CHECK(parsed.hasRenderScale && parsed.renderScale == withRs.renderScale);

        const std::string legacyIni =
            "[Executable]\r\n"
            "SchemaVersion=1\r\n"
            "TimeDateStamp=0x6B2311B2\r\n"
            "SizeOfImage=0x064DC000\r\n"
            "\r\n[CobraCamera]\r\n"
            "ViewConstRefresh=0x00594B70\r\n"
            "CameraInR8=1\r\n";
        RvaCacheData legacyParsed{};
        CHECK(parseRvaCache(legacyIni, id, &legacyParsed));
        CHECK(legacyParsed.hasCobraCamera && legacyParsed.viewConstRefreshRva == 0x00594B70u);
        CHECK(!legacyParsed.hasRenderScale);
    }
}

void testPdataTextBoundsRejection() {
    SyntheticPeBuilder pe;
    const std::vector<uint8_t> sig = { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x30 };
    static constexpr uint8_t kMask[10] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    const MaskedPattern pat{ sig.data(), kMask, 10u, 0u, 0u };

    // Place a matching byte sequence + valid root UNWIND_INFO inside .rdata (outside .text).
    pe.addFunction(pe.rdataRva + 0x400u, sig);
    // Also place one before .text (inside headers region).
    pe.addFunction(0x600u, sig);
    const PeImageView view = pe.finalize();

    const ResolveResult r = scanPdataRange(
        view, { 0u, view.pdataCount }, &pat, [](const uint8_t*, size_t) { return true; });
    CHECK(r.status == ResolveStatus::kNotFound);
    CHECK(r.matchCount == 0u);
    CHECK(r.rva == 0u);
    CHECK(resolveChainedFunctionSpan(view, 0u) == 0u);
    CHECK(resolveChainedFunctionSpan(view, 1u) == 0u);
}

} // namespace

int main() {
    testPdataParsingWindowAndChaining();
    testMaskedPatternMatching();
    testUniquenessGate();
    testTierFallback();
    testStationOptAtomicityAndCluster();
    testCacheSerializationAndInvalidation();
    testCobraCameraViewConstRefreshResolution();
    testStationOptRealSignatures();
    testRenderScaleRealSignatures();
    testPdataTextBoundsRejection();

    if (g_failures != 0) {
        std::fprintf(stderr, "rva_resolver_test: %d/%d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    std::printf("rva_resolver_test: %d/%d checks PASSED\n", g_checks, g_checks);
    return 0;
}
