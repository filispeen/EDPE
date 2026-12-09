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

// True if the 16-float projection block at `proj` is the game's MAIN render camera: projection
// scale ~1.05 and far plane 0.025 (the game's render camera). Auxiliary sub-view records
// (station/hud/minimap projections) have other scales and are rejected. Extracted from loadReplay
// so the +16 offset bug (reading proj from the record header instead of the payload) is unit-
// testable without a GPU or files.
inline bool isMainProjBlock(const float* proj) {
    const float sx = std::sqrt(proj[0] * proj[0] + proj[4] * proj[4] + proj[8] * proj[8]);
    return std::fabs(sx - 1.052f) < 0.01f && std::fabs(proj[14] - 0.025f) < 0.002f;
}

// Walks parsed records and returns the byte offsets of the MAIN-camera PAYLOAD (record header
// start + 16). Consumers read cb1 bytes directly from these offsets. This is the classification
// that loadReplay uses; kept here so it can be tested offline against fixtures.
inline std::vector<size_t> mainPayloadOffsets(const unsigned char* data, const std::vector<Record>& recs) {
    std::vector<size_t> out;
    for (const Record& r : recs) {
        if (r.width != 5376) continue;
        const float* proj = reinterpret_cast<const float*>(data + r.offset + kRecordHeaderSize) + 1080;
        if (isMainProjBlock(proj)) out.push_back(r.offset + kRecordHeaderSize);
    }
    return out;
}

}  // namespace replay
