// White-box tests for replay::parseRecords (tools/hookbench/replay_parse.h). Builds fixtures in
// memory and asserts the exact record vector and return value. No GPU, no files. Exits non-zero
// on the first failure; prints one line per case. Built unconditionally by CMake target
// replay_parse_test (no EDPE_BUILD_PROBES gate - it needs no GPU or EDPE exports).
#include "replay_parse.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_fail = 0;

// Appends a little-endian u32.
void putU32(std::vector<unsigned char>& b, uint32_t v) {
    b.push_back(static_cast<unsigned char>(v & 0xFF));
    b.push_back(static_cast<unsigned char>((v >> 8) & 0xFF));
    b.push_back(static_cast<unsigned char>((v >> 16) & 0xFF));
    b.push_back(static_cast<unsigned char>((v >> 24) & 0xFF));
}

// A file header: magic + version + count.
std::vector<unsigned char> header(uint32_t version = 1u, uint32_t count = 0u) {
    std::vector<unsigned char> b;
    const char* m = "EDPESCB1";
    for (int i = 0; i < 8; ++i) b.push_back(static_cast<unsigned char>(m[i]));
    putU32(b, version);
    putU32(b, count);
    return b;
}

// A record header (16 bytes: 8 pad, u32 width, 4 pad) followed by `width` payload bytes.
void appendRecord(std::vector<unsigned char>& b, uint32_t width, size_t payloadBytes) {
    for (int i = 0; i < 8; ++i) b.push_back(0);
    putU32(b, width);
    for (int i = 0; i < 4; ++i) b.push_back(0);
    for (size_t i = 0; i < payloadBytes; ++i) b.push_back(static_cast<unsigned char>(i & 0xFF));
}

std::string widthsOf(const std::vector<replay::Record>& r) {
    std::string s = "{";
    for (size_t i = 0; i < r.size(); ++i) { s += std::to_string(r[i].width); if (i + 1 < r.size()) s += ","; }
    return s + "}";
}

std::string offsetsOf(const std::vector<replay::Record>& r) {
    std::string s = "{";
    for (size_t i = 0; i < r.size(); ++i) { s += std::to_string(r[i].offset); if (i + 1 < r.size()) s += ","; }
    return s + "}";
}

void expect(bool cond, const char* name, const std::string& detail) {
    if (cond) {
        std::printf("PASS  %-28s %s\n", name, detail.c_str());
    } else {
        std::printf("FAIL  %-28s %s\n", name, detail.c_str());
        ++g_fail;
    }
}

// Parses and checks return value + widths + offsets.
void check(const char* name, const std::vector<unsigned char>& buf, bool wantOk,
           const std::vector<uint32_t>& wantWidths, const std::vector<size_t>& wantOffsets) {
    std::vector<replay::Record> recs;
    const bool ok = replay::parseRecords(buf.data(), buf.size(), recs);
    std::vector<uint32_t> gotWidths;
    std::vector<size_t> gotOffsets;
    for (const auto& r : recs) { gotWidths.push_back(r.width); gotOffsets.push_back(r.offset); }
    const bool pass = ok == wantOk && gotWidths == wantWidths && (wantOffsets.empty() || gotOffsets == wantOffsets);
    expect(pass, name, "ok=" + std::to_string(ok) + " widths=" + widthsOf(recs) +
                       (wantOk ? " offsets=" + offsetsOf(recs) : ""));
}

// A rejected header: returns false, no records.
void checkRejectHeader(const char* name, const std::vector<unsigned char>& buf) {
    check(name, buf, false, {}, {});
}

}  // namespace

int main() {
    using replay::kMaxWidth;

    // valid-multi: 208 x3 + 5376. Offsets: 16, 16+16+208=240, 464, 688.
    {
        auto b = header(1, 4);
        appendRecord(b, 208, 208);
        appendRecord(b, 208, 208);
        appendRecord(b, 208, 208);
        appendRecord(b, 5376, 5376);
        check("valid-multi", b, true, {208, 208, 208, 5376}, {16, 240, 464, 688});
    }
    // valid-single: one 208 record at offset 16.
    {
        auto b = header(1, 1);
        appendRecord(b, 208, 208);
        check("valid-single", b, true, {208}, {16});
    }
    // reject-magic: wrong magic, valid-looking rest.
    {
        auto b = header(1, 1);
        b[0] = 'X';
        appendRecord(b, 208, 208);
        checkRejectHeader("reject-magic", b);
    }
    // reject-short: 8 bytes (magic only, < header size).
    {
        std::vector<unsigned char> b;
        const char* m = "EDPESCB1";
        for (int i = 0; i < 8; ++i) b.push_back(static_cast<unsigned char>(m[i]));
        checkRejectHeader("reject-short", b);
    }
    // reject-empty: zero bytes.
    checkRejectHeader("reject-empty", {});
    // reject-version: version 2, valid records.
    {
        auto b = header(2, 1);
        appendRecord(b, 208, 208);
        checkRejectHeader("reject-version", b);
    }
    // reject-width0-first: bad first record -> empty (caller rejects).
    {
        auto b = header(1, 1);
        appendRecord(b, 0, 0);
        check("reject-width0-first", b, true, {}, {});  // parse ok, but empty
    }
    // reject-width-huge-first: width 0xFFFFFFFF wraps offset+16+w; must NOT be accepted.
    {
        auto b = header(1, 1);
        appendRecord(b, 0xFFFFFFFFu, 0);  // no payload; width bound rejects before the sum
        check("reject-width-huge-first", b, true, {}, {});
    }
    // reject-width-overmax-first: width kMaxWidth+1.
    {
        auto b = header(1, 1);
        appendRecord(b, kMaxWidth + 1u, 0);
        check("reject-width-overmax-first", b, true, {}, {});
    }
    // reject-norecords: header only, no records -> empty.
    check("reject-norecords", header(1, 0), true, {}, {});
    // truncate-last-keeps-prefix: 3 good + a last record whose body is short -> keeps first 3.
    {
        auto b = header(1, 4);
        appendRecord(b, 208, 208);
        appendRecord(b, 208, 208);
        appendRecord(b, 208, 208);
        // last record: header says width 5376 but only 10 payload bytes present.
        appendRecord(b, 5376, 10);
        check("truncate-last-keeps-prefix", b, true, {208, 208, 208}, {16, 240, 464});
    }
    // corrupt-mid-stops: good + width0 + good -> walk stops at the bad one, keeps first.
    {
        auto b = header(1, 3);
        appendRecord(b, 208, 208);
        appendRecord(b, 0, 0);
        appendRecord(b, 208, 208);
        check("corrupt-mid-stops", b, true, {208}, {16});
    }

    // --- MAIN-camera classification (regression guard for the +16 offset bug, D1) ---
    // A 5376-byte record whose PAYLOAD (offset+16) carries the MAIN projection must be classified
    // as MAIN. Reading proj from the record HEADER instead yields sx~0 and rejects it — the bug
    // that left replayMain empty for every capture. This test catches that without a GPU.
    {
        auto b = header(1, 2);
        // record 0: 5376-byte, payload has MAIN proj at word 1080 (byte 4320 of the payload).
        std::vector<unsigned char> mainPayload(5376, 0);
        auto putF = [&](size_t wordIdx, float v) {
            const unsigned char* p = reinterpret_cast<const unsigned char*>(&v);
            for (int i = 0; i < 4; ++i) mainPayload[wordIdx * 4 + i] = p[i];
        };
        putF(1080, 1.052f); putF(1084, 0.0f); putF(1088, 0.0f);
        putF(1085, 1.052f); putF(1090, 1.052f);  // proj[4], proj[8] for the scale calc
        putF(1094, 0.025f);  // proj[14] = depthB
        for (int i = 0; i < 8; ++i) b.push_back(0);
        putU32(b, 5376);
        for (int i = 0; i < 4; ++i) b.push_back(0);
        for (size_t i = 0; i < mainPayload.size(); ++i) b.push_back(mainPayload[i]);
        // record 1: 5376-byte, payload is zeros (auxiliary / non-MAIN).
        for (int i = 0; i < 8; ++i) b.push_back(0);
        putU32(b, 5376);
        for (int i = 0; i < 4; ++i) b.push_back(0);
        for (int i = 0; i < 5376; ++i) b.push_back(0);

        std::vector<replay::Record> recs;
        const bool ok = replay::parseRecords(b.data(), b.size(), recs);
        expect(ok && recs.size() == 2, "main-class-parse", "ok=" + std::to_string(ok) + " recs=" + std::to_string(recs.size()));

        const auto mains = replay::mainPayloadOffsets(b.data(), recs);
        // Exactly one MAIN record: the first, at payload offset 16 (header start) + 16 = 32.
        const bool pass = mains.size() == 1 && mains[0] == recs[0].offset + replay::kRecordHeaderSize;
        expect(pass, "main-class-offset", "mains=" + std::to_string(mains.size()) +
               (mains.empty() ? "" : " off0=" + std::to_string(mains[0])));

        // Direct proj check: header-read (offset) must NOT classify as MAIN; payload-read must.
        const float* projHeader = reinterpret_cast<const float*>(b.data() + recs[0].offset) + 1080;
        const float* projPayload = reinterpret_cast<const float*>(b.data() + recs[0].offset + 16) + 1080;
        expect(!replay::isMainProjBlock(projHeader), "main-class-header-reject",
               "header proj rejected (the D1 bug path)");
        expect(replay::isMainProjBlock(projPayload), "main-class-payload-accept",
               "payload proj accepted (the D1 fix path)");
    }

    // --- A3: width-flexible MAIN classification (5360 vs 5376) + sx relaxation ---
    // On Elite 4.5.0.0 the scene CB is 5360 or 5376 bytes and sx varies with FOV/aspect. A
    // 5360-byte record with the near-plane anchor (proj[14]=0.025) and a plausible sx must be
    // classified MAIN, even with sx far from 1.052 (the old hard window rejected it). A record
    // with a wrong near plane must still be rejected regardless of width.
    {
        auto b = header(1, 3);
        auto putF = [&](std::vector<unsigned char>& pay, size_t wordIdx, float v) {
            const unsigned char* p = reinterpret_cast<const unsigned char*>(&v);
            for (int i = 0; i < 4; ++i) pay[wordIdx * 4 + i] = p[i];
        };
        auto appendSceneRecord = [&](uint32_t width, float sx, float depthB) {
            std::vector<unsigned char> pay(width, 0);
            putF(pay, 1080, sx); putF(pay, 1085, sx); putF(pay, 1090, sx);
            putF(pay, 1094, depthB);
            for (int i = 0; i < 8; ++i) b.push_back(0);
            putU32(b, width);
            for (int i = 0; i < 4; ++i) b.push_back(0);
            for (size_t i = 0; i < pay.size(); ++i) b.push_back(pay[i]);
        };
        appendSceneRecord(5360, 1.2f, 0.025f);   // MAIN: 4.5 width, off-nominal sx
        appendSceneRecord(5376, 1.052f, 0.025f);   // MAIN: legacy width
        appendSceneRecord(5360, 1.2f, 0.1f);       // aux: wrong near plane
        std::vector<replay::Record> recs;
        const bool ok = replay::parseRecords(b.data(), b.size(), recs);
        expect(ok && recs.size() == 3, "a3-parse", "ok=" + std::to_string(ok) + " recs=" + std::to_string(recs.size()));
        const auto mains = replay::mainPayloadOffsets(b.data(), recs);
        // Exactly two MAIN records: the 5360 and 5376 with near plane 0.025; the wrong-near one rejected.
        expect(mains.size() == 2, "a3-main-count", "mains=" + std::to_string(mains.size()) + " (want 2: 5360+5376)");
    }

    std::printf("\n%s\n", g_fail == 0 ? "ALL PASS" : "FAILURES");
    return g_fail == 0 ? 0 : 1;
}
