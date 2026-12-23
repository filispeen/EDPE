#pragma once

#include "temporal_math.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace edpe::trace {

inline constexpr char kTraceMagic[4] = {'E', 'D', 'P', 'T'};
inline constexpr uint32_t kTraceVersion = 1u;
inline constexpr uint32_t kMaxTraceFrames = 100000u;

inline constexpr size_t kTraceHeaderBytes = 24u;
inline constexpr size_t kTraceFrameBytes = 152u;

enum TraceFrameFlag : uint32_t {
    kTraceFlagNone       = 0u,
    kTraceFlagStationary = 1u << 0,
    kTraceFlagReset      = 1u << 1,
    kTraceFlagOnFoot     = 1u << 2,
    kTraceFlagMenuSwitch = 1u << 3,
};

struct TraceHeader {
    uint32_t version = kTraceVersion;
    uint32_t frameCount = 0u;
    uint32_t renderWidth = 1920u;
    uint32_t renderHeight = 1080u;
    uint32_t flags = 0u;
};

struct TraceFrame {
    uint64_t frameId = 0u;
    float jitterX = 0.0f;
    float jitterY = 0.0f;
    std::array<float, 16> viewProj{};
    std::array<float, 16> invViewProj{};
    uint32_t flags = 0u;
    uint32_t reserved = 0u;
};

struct TraceData {
    TraceHeader header{};
    std::vector<TraceFrame> frames;
};

namespace detail {

inline void appendU32(std::vector<uint8_t>& buf, uint32_t v) {
    const size_t pos = buf.size();
    buf.resize(pos + sizeof(uint32_t));
    std::memcpy(buf.data() + pos, &v, sizeof(uint32_t));
}

inline void appendU64(std::vector<uint8_t>& buf, uint64_t v) {
    const size_t pos = buf.size();
    buf.resize(pos + sizeof(uint64_t));
    std::memcpy(buf.data() + pos, &v, sizeof(uint64_t));
}

inline void appendF32(std::vector<uint8_t>& buf, float v) {
    const size_t pos = buf.size();
    buf.resize(pos + sizeof(float));
    std::memcpy(buf.data() + pos, &v, sizeof(float));
}

inline bool readU32(const uint8_t* data, size_t size, size_t& off, uint32_t& out) noexcept {
    if (off > size || (size - off) < sizeof(uint32_t)) return false;
    std::memcpy(&out, data + off, sizeof(uint32_t));
    off += sizeof(uint32_t);
    return true;
}

inline bool readU64(const uint8_t* data, size_t size, size_t& off, uint64_t& out) noexcept {
    if (off > size || (size - off) < sizeof(uint64_t)) return false;
    std::memcpy(&out, data + off, sizeof(uint64_t));
    off += sizeof(uint64_t);
    return true;
}

inline bool readF32(const uint8_t* data, size_t size, size_t& off, float& out) noexcept {
    if (off > size || (size - off) < sizeof(float)) return false;
    std::memcpy(&out, data + off, sizeof(float));
    off += sizeof(float);
    return true;
}

} // namespace detail

// Builds row-major reversed-Z viewProj = P * V and invViewProj = W * P^-1 from CameraProjection.
inline void cameraToMatrices(
    const CameraProjection& cam,
    std::array<float, 16>& outViewProj,
    std::array<float, 16>& outInvViewProj) noexcept {
    const float* m = cam.worldFromView;
    const float sx = cam.scaleX;
    const float sy = cam.scaleY;
    const float db = cam.depthB;

    const float cx = m[3];
    const float cy = m[7];
    const float cz = m[11];

    // V = [R^T | -R^T * C]
    const float t0 = -(m[0] * cx + m[4] * cy + m[8] * cz);
    const float t1 = -(m[1] * cx + m[5] * cy + m[9] * cz);
    const float t2 = -(m[2] * cx + m[6] * cy + m[10] * cz);

    // viewProj = P * V, where P = [[sx,0,0,0],[0,sy,0,0],[0,0,0,db],[0,0,1,0]]
    outViewProj = {
        sx * m[0], sx * m[4], sx * m[8],  sx * t0,
        sy * m[1], sy * m[5], sy * m[9],  sy * t1,
        0.0f,      0.0f,      0.0f,       db,
        m[2],      m[6],      m[10],      t2,
    };

    const float invSx = (sx != 0.0f) ? (1.0f / sx) : 0.0f;
    const float invSy = (sy != 0.0f) ? (1.0f / sy) : 0.0f;
    const float invDb = (db != 0.0f) ? (1.0f / db) : 0.0f;

    // invViewProj = W * P^-1
    outInvViewProj = {
        m[0] * invSx, m[1] * invSy, cx * invDb, m[2],
        m[4] * invSx, m[5] * invSy, cy * invDb, m[6],
        m[8] * invSx, m[9] * invSy, cz * invDb, m[10],
        0.0f,         0.0f,         invDb,      0.0f,
    };
}

// Reconstructs CameraProjection from invViewProj = W * P^-1.
inline bool matricesToCamera(const std::array<float, 16>& invViewProj, CameraProjection& outCam) noexcept {
    for (float v : invViewProj) {
        if (!std::isfinite(v)) return false;
    }
    const float invDb = invViewProj[14];
    if (!(invDb > 0.0f) || !std::isfinite(invDb)) return false;
    const float db = 1.0f / invDb;

    const float len0 = std::sqrt(
        invViewProj[0] * invViewProj[0] +
        invViewProj[4] * invViewProj[4] +
        invViewProj[8] * invViewProj[8]);
    const float len1 = std::sqrt(
        invViewProj[1] * invViewProj[1] +
        invViewProj[5] * invViewProj[5] +
        invViewProj[9] * invViewProj[9]);
    if (!(len0 > 1e-9f) || !(len1 > 1e-9f)) return false;

    const float sx = 1.0f / len0;
    const float sy = 1.0f / len1;

    outCam.worldFromView[0]  = invViewProj[0] * sx;
    outCam.worldFromView[1]  = invViewProj[1] * sy;
    outCam.worldFromView[2]  = invViewProj[3];
    outCam.worldFromView[3]  = invViewProj[2] * db;

    outCam.worldFromView[4]  = invViewProj[4] * sx;
    outCam.worldFromView[5]  = invViewProj[5] * sy;
    outCam.worldFromView[6]  = invViewProj[7];
    outCam.worldFromView[7]  = invViewProj[6] * db;

    outCam.worldFromView[8]  = invViewProj[8] * sx;
    outCam.worldFromView[9]  = invViewProj[9] * sy;
    outCam.worldFromView[10] = invViewProj[11];
    outCam.worldFromView[11] = invViewProj[10] * db;

    outCam.scaleX = sx;
    outCam.scaleY = sy;
    outCam.depthB = db;
    return true;
}

inline std::vector<uint8_t> serializeTrace(const TraceData& trace) {
    std::vector<uint8_t> out;
    out.reserve(kTraceHeaderBytes + trace.frames.size() * kTraceFrameBytes);
    for (char c : kTraceMagic) out.push_back(static_cast<uint8_t>(c));
    detail::appendU32(out, trace.header.version);
    detail::appendU32(out, static_cast<uint32_t>(trace.frames.size()));
    detail::appendU32(out, trace.header.renderWidth);
    detail::appendU32(out, trace.header.renderHeight);
    detail::appendU32(out, trace.header.flags);

    for (const auto& f : trace.frames) {
        detail::appendU64(out, f.frameId);
        detail::appendF32(out, f.jitterX);
        detail::appendF32(out, f.jitterY);
        for (float v : f.viewProj) detail::appendF32(out, v);
        for (float v : f.invViewProj) detail::appendF32(out, v);
        detail::appendU32(out, f.flags);
        detail::appendU32(out, f.reserved);
    }
    return out;
}

inline bool parseTraceBuffer(
    const uint8_t* data,
    size_t size,
    TraceData& outTrace,
    std::string* outError = nullptr) {
    outTrace = {};
    auto fail = [&](const char* msg) {
        if (outError) *outError = msg;
        return false;
    };

    if (!data || size < kTraceHeaderBytes) {
        return fail("buffer smaller than EDPT header");
    }
    if (std::memcmp(data, kTraceMagic, 4u) != 0) {
        return fail("invalid EDPT magic");
    }

    size_t off = 4u;
    if (!detail::readU32(data, size, off, outTrace.header.version) ||
        !detail::readU32(data, size, off, outTrace.header.frameCount) ||
        !detail::readU32(data, size, off, outTrace.header.renderWidth) ||
        !detail::readU32(data, size, off, outTrace.header.renderHeight) ||
        !detail::readU32(data, size, off, outTrace.header.flags)) {
        return fail("truncated EDPT header");
    }

    if (outTrace.header.version != kTraceVersion) {
        return fail("unsupported EDPT version");
    }
    if (outTrace.header.frameCount == 0u || outTrace.header.frameCount > kMaxTraceFrames) {
        return fail("invalid EDPT frameCount");
    }
    if (outTrace.header.renderWidth == 0u || outTrace.header.renderHeight == 0u) {
        return fail("invalid EDPT render dimensions");
    }

    const uint64_t expectedBytes =
        static_cast<uint64_t>(kTraceHeaderBytes) +
        static_cast<uint64_t>(outTrace.header.frameCount) * static_cast<uint64_t>(kTraceFrameBytes);
    if (static_cast<uint64_t>(size) != expectedBytes) {
        return fail("EDPT payload size mismatch or truncated file");
    }

    outTrace.frames.resize(outTrace.header.frameCount);
    for (uint32_t i = 0; i < outTrace.header.frameCount; ++i) {
        TraceFrame& f = outTrace.frames[i];
        if (!detail::readU64(data, size, off, f.frameId) ||
            !detail::readF32(data, size, off, f.jitterX) ||
            !detail::readF32(data, size, off, f.jitterY)) {
            return fail("truncated EDPT frame header");
        }
        for (float& v : f.viewProj) {
            if (!detail::readF32(data, size, off, v)) return fail("truncated viewProj");
        }
        for (float& v : f.invViewProj) {
            if (!detail::readF32(data, size, off, v)) return fail("truncated invViewProj");
        }
        if (!detail::readU32(data, size, off, f.flags) ||
            !detail::readU32(data, size, off, f.reserved)) {
            return fail("truncated EDPT frame flags");
        }
    }
    return true;
}

inline bool loadTraceFile(
    const std::filesystem::path& path,
    TraceData& outTrace,
    std::string* outError = nullptr) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        if (outError) *outError = "failed to open trace file: " + path.string();
        return false;
    }
    const std::streamoff fileSize = in.tellg();
    if (fileSize < 0) {
        if (outError) *outError = "failed to query trace file size";
        return false;
    }
    std::vector<uint8_t> bytes(static_cast<size_t>(fileSize));
    in.seekg(0, std::ios::beg);
    if (fileSize > 0 && !in.read(reinterpret_cast<char*>(bytes.data()), fileSize)) {
        if (outError) *outError = "failed to read trace file";
        return false;
    }
    return parseTraceBuffer(bytes.data(), bytes.size(), outTrace, outError);
}

} // namespace edpe::trace
