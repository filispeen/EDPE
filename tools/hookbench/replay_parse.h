// Pure replay-record parsing for hookbench, extracted from loadReplay so it can be unit-tested
// without a GPU or files. Included by hookbench.cpp and by test_replay_parse.cpp; no D3D, no
// Windows headers here.
//
// File layout (little-endian), produced by EDPE's DEV=1 scene capture:
//   [0..7]   magic "EDPESCB1"
//   [8..11]  version (currently 1)
//   [12..15] record count (informational; the walk below is authoritative)
//   then, per record, 16 bytes of header followed by `width` payload bytes:
//     [+0..7]   kind/flags pad (unused here)
//     [+8..11]  width in bytes
//     [+12..15] pad
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace replay {

struct Record {
    uint32_t width;
    size_t offset;  // byte offset of this record's header from the start of the buffer
};

constexpr uint32_t kVersion = 1u;
// File header (magic+version+count) and per-record header are both 16 bytes but conceptually
// separate: a format change to one must not silently move the other. Keep two constants.
constexpr size_t kHeaderSize = 16;         // file header at [0..15]
constexpr size_t kRecordHeaderSize = 16;   // per-record header before each payload
// Largest constant-buffer record a replay file may carry. The game's biggest parsed CB is the
// 5376-byte scene CB; this ceiling leaves ample headroom while stopping a crafted file from
// forcing an absurd allocation or memcpy. A huge width also wraps `offset + 16 + width`, so the
// bound is checked before that sum and in size_t.
constexpr uint32_t kMaxWidth = 4u * 1024u * 1024u;

// Returns false on a bad header (magic, size < 16, or version mismatch). Otherwise walks the
// records from offset 16 and appends each valid one to `out`, stopping at the first bad record
// (width 0, width > kMaxWidth, or a record whose body runs past the buffer). A bad *last*
// record still leaves the valid prefix in `out`; a bad *first* record leaves it empty. The
// caller decides what an empty result means (hookbench treats it as a rejected file).
inline bool parseRecords(const unsigned char* data, size_t size, std::vector<Record>& out) {
    out.clear();
    if (size < kHeaderSize || std::memcmp(data, "EDPESCB1", 8) != 0) return false;
    auto u32 = [&](size_t o) { uint32_t v; std::memcpy(&v, data + o, 4); return v; };
    if (u32(8) != kVersion) return false;
    size_t o = kHeaderSize;
    while (o + kRecordHeaderSize <= size) {
        const uint32_t w = u32(o + 8);
        if (w == 0 || w > kMaxWidth) break;
        if (o + kRecordHeaderSize + static_cast<size_t>(w) > size) break;
        out.push_back({w, o});
        o += kRecordHeaderSize + w;
    }
    return true;
}

// True if the 16-float projection block at `proj` is the game's MAIN render camera. The anchor
// is the near-plane depthB (proj[14] = 0.025, tight tolerance): auxiliary sub-view records
// (station/hud/minimap projections) carry a different near plane and are rejected. The projection
// scale sx is checked only for sanity (a positive, finite, plausible camera scale): EDPE's scene-
// CB layout fix (master f3a4fd3) makes sx vary with FOV and aspect, so the old hard window
// (sx ~ 1.052 +/- 0.01) rejected legitimate MAIN records on Elite 4.5. Extracted from loadReplay
// so the +16 offset bug (reading proj from the record header instead of the payload) is unit-
// testable without a GPU or files.
inline bool isMainProjBlock(const float* proj) {
    const float sx = std::sqrt(proj[0] * proj[0] + proj[4] * proj[4] + proj[8] * proj[8]);
    // std::isfinite via <cmath>; a NaN/Inf sx is never MAIN.
    if (!(sx > 0.0f) || !(sx < 1000.0f)) return false;
    return std::fabs(proj[14] - 0.025f) < 0.002f;
}

// Walks parsed records and returns the byte offsets of the MAIN-camera PAYLOAD (record header
// start + 16). Consumers read cb1 bytes directly from these offsets. This is the classification
// that loadReplay uses; kept here so it can be tested offline against fixtures.
//
// MAIN records are the scene CB, identified by the payload's projection block, NOT by a fixed
// width. On Elite 4.5.0.0 the scene CB is 5360 or 5376 bytes depending on build/layout, so
// width is bounded to a plausible scene-CB window and the projection anchor does the real work.
// The bounds are derived, not magic: min = the smallest CB that can hold the proj block at
// word 1080 (byte 4320..4383, so >= 4384); max = the game's largest scene CB (kSceneCbBytes in
// hookbench.cpp, 5376) plus one float of headroom for a future layout growth step. The proj
// block is read with std::memcpy into a local array: an earlier non-4-byte-aligned record would
// make a direct const float* cast unaligned (UB on x86 and a fault on ARM).
constexpr uint32_t kProjWord = 1080;                                    // proj block starts at word 1080
constexpr uint32_t kSceneCbMinBytes = (kProjWord + 16) * sizeof(float);  // 4384: must hold the proj block
constexpr uint32_t kSceneCbMaxBytes = 5376u + sizeof(float);             // 5380: game max (hookbench.cpp kSceneCbBytes) + one float
inline std::vector<size_t> mainPayloadOffsets(const unsigned char* data, const std::vector<Record>& recs) {
    std::vector<size_t> out;
    for (const Record& r : recs) {
        if (r.width < kSceneCbMinBytes || r.width > kSceneCbMaxBytes) continue;
        const unsigned char* payload = data + r.offset + kRecordHeaderSize;
        float proj[16];
        std::memcpy(proj, payload + 1080 * sizeof(float), sizeof proj);
        if (isMainProjBlock(proj)) out.push_back(r.offset + kRecordHeaderSize);
    }
    return out;
}

}  // namespace replay
