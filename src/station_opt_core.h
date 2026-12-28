#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace edpe::station_opt {

// ============================================================================
// 3D Math & Geometry Primitives
// ============================================================================

struct Vec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

inline Vec3 operator+(const Vec3& a, const Vec3& b) {
    return {a.x + b.x, a.y + b.y, a.z + b.z};
}
inline Vec3 operator-(const Vec3& a, const Vec3& b) {
    return {a.x - b.x, a.y - b.y, a.z - b.z};
}
inline Vec3 operator*(const Vec3& a, float s) {
    return {a.x * s, a.y * s, a.z * s};
}
inline float dot(const Vec3& a, const Vec3& b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}
inline float lenSq(const Vec3& v) {
    return dot(v, v);
}
inline float length(const Vec3& v) {
    return std::sqrt(lenSq(v));
}
inline bool isFinite(const Vec3& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}
inline bool isPlausibleWorldCoord(const Vec3& v) noexcept {
    return isFinite(v) &&
           std::fabs(v.x) < 1.0e6f &&
           std::fabs(v.y) < 1.0e6f &&
           std::fabs(v.z) < 1.0e6f;
}
inline Vec3 normalizeOr(const Vec3& v, const Vec3& fallback) {
    const float l = length(v);
    if (!(l > 1e-6f) || !std::isfinite(l)) return fallback;
    return {v.x / l, v.y / l, v.z / l};
}

struct Basis3 {
    Vec3 right{1.0f, 0.0f, 0.0f};
    Vec3 up{0.0f, 1.0f, 0.0f};
    Vec3 fwd{0.0f, 0.0f, 1.0f};
};

inline bool isValidBasis(const Basis3& b) {
    if (!isFinite(b.right) || !isFinite(b.up) || !isFinite(b.fwd)) return false;
    const float lr = lenSq(b.right);
    const float lu = lenSq(b.up);
    const float lf = lenSq(b.fwd);
    if (lr < 0.90f || lr > 1.10f || lu < 0.90f || lu > 1.10f || lf < 0.90f || lf > 1.10f) {
        return false;
    }
    if (std::fabs(dot(b.right, b.up)) > 0.05f ||
        std::fabs(dot(b.right, b.fwd)) > 0.05f ||
        std::fabs(dot(b.up, b.fwd)) > 0.05f) {
        return false;
    }
    return true;
}

struct WorldTransform {
    Vec3 pos{};
    Basis3 basis{};
    bool valid = false;
};

struct WorldSphere {
    Vec3 center{};
    float radius = 0.0f;
};

inline bool isPlausibleSphere(const WorldSphere& s) noexcept {
    return isPlausibleWorldCoord(s.center) &&
           std::isfinite(s.radius) &&
           s.radius >= 0.0f && s.radius < 1.0e6f;
}

// Composes a Cobra world bounding sphere and orthonormal world basis from a node's local
// sphere (*(node+0x08)+0x20) and row-vector transform pair (localMat = *(record+0x190),
// parentMat = *(localMat+0x50)), matching Elite build 337337 (RVA 0x439F860).
inline bool composeCobraWorldSphere(
    const float localMat[16],
    const float parentMat[16],
    const float localSphere[4],
    WorldSphere& outSphere,
    Basis3* outBasis = nullptr) noexcept {
    if (!localMat || !parentMat || !localSphere) return false;

    const Vec3 r0{
        localMat[0] * parentMat[0] + localMat[1] * parentMat[4] + localMat[2] * parentMat[8],
        localMat[0] * parentMat[1] + localMat[1] * parentMat[5] + localMat[2] * parentMat[9],
        localMat[0] * parentMat[2] + localMat[1] * parentMat[6] + localMat[2] * parentMat[10],
    };
    const Vec3 r1{
        localMat[4] * parentMat[0] + localMat[5] * parentMat[4] + localMat[6] * parentMat[8],
        localMat[4] * parentMat[1] + localMat[5] * parentMat[5] + localMat[6] * parentMat[9],
        localMat[4] * parentMat[2] + localMat[5] * parentMat[6] + localMat[6] * parentMat[10],
    };
    const Vec3 r2{
        localMat[8] * parentMat[0] + localMat[9] * parentMat[4] + localMat[10] * parentMat[8],
        localMat[8] * parentMat[1] + localMat[9] * parentMat[5] + localMat[10] * parentMat[9],
        localMat[8] * parentMat[2] + localMat[9] * parentMat[6] + localMat[10] * parentMat[10],
    };
    const Vec3 t{
        localMat[12] * parentMat[0] + localMat[13] * parentMat[4] + localMat[14] * parentMat[8]  + parentMat[12],
        localMat[12] * parentMat[1] + localMat[13] * parentMat[5] + localMat[14] * parentMat[9]  + parentMat[13],
        localMat[12] * parentMat[2] + localMat[13] * parentMat[6] + localMat[14] * parentMat[10] + parentMat[14],
    };

    const float lx = localSphere[0];
    const float ly = localSphere[1];
    const float lz = localSphere[2];
    const float lr = localSphere[3];

    WorldSphere s{};
    s.center = {
        lx * r0.x + ly * r1.x + lz * r2.x + t.x,
        lx * r0.y + ly * r1.y + lz * r2.y + t.y,
        lx * r0.z + ly * r1.z + lz * r2.z + t.z,
    };

    const float len0 = length(r0);
    const float len1 = length(r1);
    const float len2 = length(r2);
    const float maxScale = std::max({len0, len1, len2});
    if (!std::isfinite(maxScale) || maxScale <= 1e-6f || maxScale > 1.0e4f) {
        return false;
    }
    s.radius = lr * maxScale;
    if (!isPlausibleSphere(s)) {
        return false;
    }

    outSphere = s;
    if (outBasis) {
        if (len0 > 1e-5f && len1 > 1e-5f && len2 > 1e-5f) {
            const Basis3 b{
                {r0.x / len0, r0.y / len0, r0.z / len0},
                {r1.x / len1, r1.y / len1, r1.z / len1},
                {r2.x / len2, r2.y / len2, r2.z / len2},
            };
            *outBasis = isValidBasis(b) ? b : Basis3{{1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}};
        } else {
            *outBasis = {{1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}};
        }
    }
    return true;
}

struct LocalBox {
    Vec3 center{};
    Vec3 halfExtents{};
    bool valid = false;
};

struct WorldBox {
    Vec3 center{};
    Basis3 axes{};
    Vec3 halfExtents{};
    bool valid = false;
};

// ============================================================================
// Pad / Shell / Node Classification
// ============================================================================

enum class PadSize : uint8_t {
    kNone = 0,
    kSmall = 1,
    kMedium = 2,
    kLarge = 3,
};

enum class NodeClass : uint8_t {
    kUnknown = 0,
    kPad = 1,
    kShell = 2,
    kMechanism = 3,
    kHangarDetail = 4,
    kShip = 5,
    kOther = 6,
};

namespace detail {

inline char toLowerAscii(char c) {
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

inline bool containsIcase(const char* haystack, const char* needle) {
    if (!haystack || !needle || !*needle) return false;
    const size_t nlen = std::strlen(needle);
    for (const char* p = haystack; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] && toLowerAscii(p[i]) == toLowerAscii(needle[i])) {
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

inline bool startsWithIcase(const char* s, const char* prefix) {
    if (!s || !prefix) return false;
    while (*prefix) {
        if (!*s || toLowerAscii(*s) != toLowerAscii(*prefix)) return false;
        ++s;
        ++prefix;
    }
    return true;
}

} // namespace detail

inline PadSize parsePadSizeFromName(const char* name) {
    if (!name || !*name) return PadSize::kNone;
    if (detail::containsIcase(name, "Large")) return PadSize::kLarge;
    if (detail::containsIcase(name, "Medium")) return PadSize::kMedium;
    if (detail::containsIcase(name, "Small")) return PadSize::kSmall;
    return PadSize::kNone;
}

inline char parsePadSuffix(const char* name) {
    if (!name || !*name) return '\0';
    const size_t len = std::strlen(name);
    for (size_t i = len; i > 0; --i) {
        const char c = name[i - 1];
        if (c == 'A' || c == 'B') {
            if (i == len || name[i] == '_' || name[i] == '.' || std::isdigit(static_cast<unsigned char>(name[i]))) {
                return c;
            }
        }
    }
    return '\0';
}

inline bool isShellName(const char* name, PadSize* outSize = nullptr) {
    if (!name || !*name) return false;
    const bool hasHanger = detail::containsIcase(name, "Hanger") || detail::containsIcase(name, "Hangar");
    if (!hasHanger) return false;
    if (detail::containsIcase(name, "Gate") ||
        detail::containsIcase(name, "Ramp") ||
        detail::containsIcase(name, "Skirt")) {
        return false;
    }
    const PadSize sz = parsePadSizeFromName(name);
    if (sz == PadSize::kNone) return false;
    if (outSize) *outSize = sz;
    return true;
}

inline bool isPadName(const char* name, PadSize* outSize = nullptr) {
    if (!name || !*name) return false;
    if (!detail::containsIcase(name, "LandingPad") && !detail::containsIcase(name, "DockingPad")) {
        return false;
    }
    const PadSize sz = parsePadSizeFromName(name);
    if (outSize) *outSize = sz;
    return true;
}

inline bool isMechanismName(const char* name) {
    if (!name || !*name) return false;
    if (detail::containsIcase(name, "TurboLift") ||
        detail::containsIcase(name, "Decal") ||
        detail::containsIcase(name, "Door")) {
        return false;
    }
    return detail::containsIcase(name, "Lift") ||
           detail::containsIcase(name, "BlastShield") ||
           detail::containsIcase(name, "HangarGate") ||
           detail::containsIcase(name, "HangerGate");
}

inline bool isHangarDetailName(const char* name) {
    if (!name || !*name) return false;
    return detail::containsIcase(name, "Hanger") ||
           detail::containsIcase(name, "Hangar") ||
           detail::containsIcase(name, "DockingBay") ||
           detail::containsIcase(name, "LandingPad") ||
           detail::containsIcase(name, "BlastShield") ||
           detail::containsIcase(name, "DoorA");
}

inline bool isExcludedFromShipPrefix(const char* name) {
    if (!name || !*name) return true;
    return detail::startsWithIcase(name, "GUI_") ||
           detail::containsIcase(name, "BoardingVolume");
}

inline NodeClass classifyNodeName(const char* name, PadSize* outPadSize = nullptr) {
    if (!name || !*name) return NodeClass::kUnknown;
    if (isPadName(name, outPadSize)) return NodeClass::kPad;
    if (isShellName(name, outPadSize)) return NodeClass::kShell;
    if (isMechanismName(name)) return NodeClass::kMechanism;
    if (isHangarDetailName(name)) return NodeClass::kHangarDetail;
    return NodeClass::kOther;
}

// Extracts ship prefix up to first '_' (or up to 24 chars) if eligible.
inline bool extractShipPrefix(const char* name, char* outPrefix, size_t outCap) {
    if (!name || !*name || !outPrefix || outCap < 4) return false;
    if (isExcludedFromShipPrefix(name)) return false;
    const char* underscore = std::strchr(name, '_');
    size_t len = underscore ? static_cast<size_t>(underscore - name) : std::strlen(name);
    if (len < 3 || len >= outCap) return false;
    std::memcpy(outPrefix, name, len);
    outPrefix[len] = '\0';
    return true;
}

// ============================================================================
// Hangar Box & Keep Rules
// ============================================================================

inline float shellSpanFloorForSize(PadSize sz) {
    switch (sz) {
        case PadSize::kSmall:  return 85.0f;
        case PadSize::kMedium: return 120.0f;
        case PadSize::kLarge:  return 145.0f;
        default:               return 85.0f;
    }
}

// Builds a shell-local box from world center and half-extents, enforcing minimum
// half-extents (>= 10 m), size-based span floors (85/120/145 m), and +10 m margin.
inline LocalBox localizeCell(
    const WorldTransform& shellXform,
    const Vec3& worldCenter,
    const Vec3& rawHalfExtents,
    PadSize padSize) {
    LocalBox out{};
    if (!shellXform.valid || !isValidBasis(shellXform.basis) ||
        !isFinite(shellXform.pos) || !isFinite(worldCenter) || !isFinite(rawHalfExtents)) {
        return out;
    }
    const Vec3 d = worldCenter - shellXform.pos;
    out.center = {
        dot(d, shellXform.basis.right),
        dot(d, shellXform.basis.up),
        dot(d, shellXform.basis.fwd),
    };
    const float spanFloorHalf = 0.5f * shellSpanFloorForSize(padSize);
    constexpr float kMinHalf = 10.0f;
    constexpr float kMargin = 10.0f;
    out.halfExtents = {
        std::max({std::fabs(rawHalfExtents.x), spanFloorHalf, kMinHalf}) + kMargin,
        std::max({std::fabs(rawHalfExtents.y), kMinHalf}) + kMargin,
        std::max({std::fabs(rawHalfExtents.z), spanFloorHalf, kMinHalf}) + kMargin,
    };
    out.valid = true;
    return out;
}

inline WorldBox worldizeCell(const WorldTransform& shellXform, const LocalBox& local) {
    WorldBox out{};
    if (!shellXform.valid || !local.valid || !isValidBasis(shellXform.basis)) {
        return out;
    }
    out.center = shellXform.pos +
                 shellXform.basis.right * local.center.x +
                 shellXform.basis.up * local.center.y +
                 shellXform.basis.fwd * local.center.z;
    out.axes = shellXform.basis;
    out.halfExtents = local.halfExtents;
    out.valid = true;
    return out;
}

// Signed distance outside the OBB (0 if inside).
inline float distanceOutsideBox(const WorldBox& box, const Vec3& pt) {
    if (!box.valid || !isFinite(pt)) return 0.0f;
    const Vec3 d = pt - box.center;
    const float lx = std::fabs(dot(d, box.axes.right)) - box.halfExtents.x;
    const float ly = std::fabs(dot(d, box.axes.up))    - box.halfExtents.y;
    const float lz = std::fabs(dot(d, box.axes.fwd))   - box.halfExtents.z;
    const float ox = std::max(0.0f, lx);
    const float oy = std::max(0.0f, ly);
    const float oz = std::max(0.0f, lz);
    return std::sqrt(ox * ox + oy * oy + oz * oz);
}

inline bool isPointInsideBox(const WorldBox& box, const Vec3& pt) {
    if (!box.valid || !isFinite(pt)) return false;
    const Vec3 d = pt - box.center;
    return std::fabs(dot(d, box.axes.right)) <= box.halfExtents.x &&
           std::fabs(dot(d, box.axes.up))    <= box.halfExtents.y &&
           std::fabs(dot(d, box.axes.fwd))   <= box.halfExtents.z;
}

enum class KeepWhy : uint8_t {
    kCull = 0,
    kInsideBox = 1,
    kReach = 2,
    kHangarDetail = 3,
    kOwnShip = 4,
    kPadOrShell = 5,
    kMechanism = 6,
    kUnreadable = 7,
};

// Keeps records whose center is inside the box OR whose bounding sphere reaches/intersects
// the box (KeepWhy::kReach, independent of whether camera is inside the sphere — critical
// for Fleet Carrier DoorA0..DoorA3), plus explicit hangar details and own-ship records.
inline KeepWhy keepNamedCell(
    const WorldBox& box,
    const WorldSphere& sphere,
    NodeClass cls,
    bool isOwnShip) {
    if (!box.valid || !isFinite(sphere.center) || !std::isfinite(sphere.radius)) {
        return KeepWhy::kUnreadable;
    }
    if (cls == NodeClass::kPad || cls == NodeClass::kShell) return KeepWhy::kPadOrShell;
    if (cls == NodeClass::kMechanism) return KeepWhy::kMechanism;
    if (cls == NodeClass::kHangarDetail) return KeepWhy::kHangarDetail;
    if (isOwnShip || cls == NodeClass::kShip) return KeepWhy::kOwnShip;

    if (isPointInsideBox(box, sphere.center)) {
        return KeepWhy::kInsideBox;
    }
    const float r = std::max(0.0f, sphere.radius);
    const float dist = distanceOutsideBox(box, sphere.center);
    if (dist <= r) {
        return KeepWhy::kReach;
    }
    return KeepWhy::kCull;
}

// Unconditional fail-open protection for geometry/rigs near the active camera
// (cockpit, canopy, pilot, dashboard, interior rigs) even before ShipWatch confirms
// ownShipPrefix or if a node uses a non-hull prefix.
inline constexpr float kCameraNearProtectMeters = 16.0f;

inline bool isNearCamera(
    bool hasCamera,
    const Vec3& cameraPos,
    const WorldSphere& sphere,
    float protectRadius = kCameraNearProtectMeters) noexcept {
    if (!hasCamera || !isFinite(cameraPos) ||
        !isFinite(sphere.center) || !std::isfinite(sphere.radius)) {
        return false;
    }
    const float r = std::max(0.0f, sphere.radius) + std::max(0.0f, protectRadius);
    return lenSq(sphere.center - cameraPos) <= (r * r);
}

// ============================================================================
// Pad & Shell Selection (Sticky)
// ============================================================================

struct PadCandidate {
    uintptr_t addr = 0;
    Vec3 pos{};
    PadSize size = PadSize::kNone;
    char suffix = '\0';
    bool valid = false;
};

struct ShellCandidate {
    uintptr_t addr = 0;
    WorldTransform xform{};
    Vec3 rawHalfExtents{};
    PadSize size = PadSize::kNone;
    bool excluded = false;
    bool valid = false;
};

// Picks the closest pad to refPos; ties within 5 m resolved by lateral distance to upAxis,
// then suffix 'A' over 'B' within 60 m, then lower record address.
inline int pickOwnPad(
    const PadCandidate* cands,
    size_t count,
    const Vec3& refPos,
    const Vec3& upAxis) {
    if (!cands || count == 0 || !isFinite(refPos)) return -1;
    const Vec3 up = normalizeOr(upAxis, {0.0f, 1.0f, 0.0f});

    auto lateralDistSq = [&](const Vec3& p) {
        const Vec3 d = p - refPos;
        const float axial = dot(d, up);
        const Vec3 lat = d - up * axial;
        return lenSq(lat);
    };

    int bestIdx = -1;
    float bestDist = 0.0f;
    float bestLatSq = 0.0f;

    for (size_t i = 0; i < count; ++i) {
        const auto& c = cands[i];
        if (!c.valid || !isFinite(c.pos)) continue;
        const float dist = length(c.pos - refPos);
        const float latSq = lateralDistSq(c.pos);

        if (bestIdx < 0) {
            bestIdx = static_cast<int>(i);
            bestDist = dist;
            bestLatSq = latSq;
            continue;
        }
        const auto& b = cands[bestIdx];
        const float diff = dist - bestDist;
        bool better = false;
        if (std::fabs(diff) > 5.0f) {
            better = (dist < bestDist);
        } else {
            // Tie within 5 m: closer laterally to up axis first (with 0.5 m tolerance)
            const float latDiff = std::sqrt(latSq) - std::sqrt(bestLatSq);
            if (std::fabs(latDiff) > 0.5f) {
                better = (latSq < bestLatSq);
            } else if (dist <= 60.0f && bestDist <= 60.0f && c.suffix != b.suffix &&
                       (c.suffix == 'A' || b.suffix == 'A')) {
                better = (c.suffix == 'A');
            } else {
                better = (c.addr < b.addr);
            }
        }
        if (better) {
            bestIdx = static_cast<int>(i);
            bestDist = dist;
            bestLatSq = latSq;
        }
    }
    return bestIdx;
}

struct StickyPadState {
    uintptr_t stickyAddr = 0;
    PadSize stickySize = PadSize::kNone;
    Vec3 lastPos{};
    uint32_t missingFrames = 0;
    static constexpr uint32_t kReplaceAfterMissingFrames = 30;
};

// Keeps the currently locked pad while visible; replaces after 30 consecutive absent frames.
inline int pickOwnPadSticky(
    StickyPadState& state,
    const PadCandidate* cands,
    size_t count,
    const Vec3& refPos,
    const Vec3& upAxis) {
    if (!cands) count = 0;
    if (state.stickyAddr != 0) {
        for (size_t i = 0; i < count; ++i) {
            if (cands[i].valid && cands[i].addr == state.stickyAddr) {
                state.missingFrames = 0;
                state.lastPos = cands[i].pos;
                if (cands[i].size != PadSize::kNone) state.stickySize = cands[i].size;
                return static_cast<int>(i);
            }
        }
        ++state.missingFrames;
        if (state.missingFrames < StickyPadState::kReplaceAfterMissingFrames) {
            return -1;
        }
    }
    const int idx = pickOwnPad(cands, count, refPos, upAxis);
    if (idx >= 0) {
        state.stickyAddr = cands[idx].addr;
        state.stickySize = cands[idx].size;
        state.lastPos = cands[idx].pos;
        state.missingFrames = 0;
    }
    return idx;
}

// Picks shell matching ownPadSize within 150 m of ownPadPos, excluding Gate/Ramp/Skirt.
inline int pickShell(
    const ShellCandidate* shells,
    size_t count,
    const Vec3& ownPadPos,
    PadSize ownPadSize) {
    if (!shells || count == 0 || !isFinite(ownPadPos)) return -1;
    constexpr float kMaxDist = 150.0f;
    int bestIdx = -1;
    float bestDist = kMaxDist + 1.0f;
    for (size_t i = 0; i < count; ++i) {
        const auto& s = shells[i];
        if (!s.valid || s.excluded || !s.xform.valid) continue;
        if (ownPadSize != PadSize::kNone && s.size != PadSize::kNone && s.size != ownPadSize) {
            continue;
        }
        const float d = length(s.xform.pos - ownPadPos);
        if (d > kMaxDist) continue;
        if (bestIdx < 0 || d < bestDist - 1e-3f ||
            (std::fabs(d - bestDist) <= 1e-3f && s.addr < shells[bestIdx].addr)) {
            bestIdx = static_cast<int>(i);
            bestDist = d;
        }
    }
    return bestIdx;
}

// ============================================================================
// Shell Motion & Mechanism Latch (Shell-Local + Common-Frame-Shift Backstop)
// ============================================================================

struct ShellMotion {
    bool initialized = false;
    float baselineHeight = 0.0f;
    float lastHeight = 0.0f;
    static constexpr float kPadMoveThresholdMeters = 0.5f;

    void reset() {
        initialized = false;
        baselineHeight = 0.0f;
        lastHeight = 0.0f;
    }

    // Returns true if pad height along shell up-axis drifted beyond threshold from baseline.
    bool update(const WorldTransform& shellXform, const Vec3& padPos, bool latchBaseline) {
        if (!shellXform.valid || !isFinite(padPos)) return false;
        const float h = dot(padPos - shellXform.pos, shellXform.basis.up);
        lastHeight = h;
        if (latchBaseline || !initialized) {
            baselineHeight = h;
            initialized = true;
            return false;
        }
        return std::fabs(h - baselineHeight) > kPadMoveThresholdMeters;
    }
};

struct LocalPose {
    Vec3 pos{};
    Vec3 fwd{0.0f, 0.0f, 1.0f};
    bool valid = false;
};

inline LocalPose shellLocalSample(
    const WorldTransform& shellXform,
    const Vec3& mechWorldPos,
    const Vec3& mechWorldFwd) {
    LocalPose out{};
    if (!shellXform.valid || !isValidBasis(shellXform.basis) ||
        !isFinite(mechWorldPos) || !isFinite(mechWorldFwd)) {
        return out;
    }
    const Vec3 d = mechWorldPos - shellXform.pos;
    out.pos = {
        dot(d, shellXform.basis.right),
        dot(d, shellXform.basis.up),
        dot(d, shellXform.basis.fwd),
    };
    const Vec3 nf = normalizeOr(mechWorldFwd, shellXform.basis.fwd);
    out.fwd = normalizeOr({
        dot(nf, shellXform.basis.right),
        dot(nf, shellXform.basis.up),
        dot(nf, shellXform.basis.fwd),
    }, {0.0f, 0.0f, 1.0f});
    out.valid = true;
    return out;
}

inline float angleDegreesBetween(const Vec3& a, const Vec3& b) {
    const Vec3 na = normalizeOr(a, {0.0f, 0.0f, 1.0f});
    const Vec3 nb = normalizeOr(b, {0.0f, 0.0f, 1.0f});
    const float c = std::clamp(dot(na, nb), -1.0f, 1.0f);
    constexpr float kRadToDeg = 57.29577951308232f;
    return std::acos(c) * kRadToDeg;
}

// Backstop detector: returns true if shell AND all tracked mechanisms translated by
// a common world vector >= 1.0 m within 0.1 m tolerance (floating-origin rebase).
inline bool commonFrameShift(
    const Vec3& prevShellPos,
    const Vec3& curShellPos,
    const Vec3* prevMechWorld,
    const Vec3* curMechWorld,
    size_t mechCount) {
    if (!isFinite(prevShellPos) || !isFinite(curShellPos)) return false;
    const Vec3 shellDelta = curShellPos - prevShellPos;
    const float shiftMag = length(shellDelta);
    if (shiftMag < 1.0f) return false;
    for (size_t i = 0; i < mechCount; ++i) {
        if (!isFinite(prevMechWorld[i]) || !isFinite(curMechWorld[i])) return false;
        const Vec3 mDelta = curMechWorld[i] - prevMechWorld[i];
        if (length(mDelta - shellDelta) > 0.1f) return false;
    }
    return true;
}

struct MechanismSample {
    uintptr_t addr = 0;
    Vec3 worldPos{};
    Vec3 worldFwd{0.0f, 0.0f, 1.0f};
    bool valid = false;
};

struct MechanismLatch {
    static constexpr size_t kMaxSlots = 16;
    static constexpr float kPosTolMeters = 0.25f;
    static constexpr float kAngleTolDeg = 1.0f;
    static constexpr uint32_t kArmAfterStationaryPasses = 60;

    struct Slot {
        uintptr_t addr = 0;
        LocalPose sealedLocal{};
        Vec3 lastWorldPos{};
        bool active = false;
    };

    std::array<Slot, kMaxSlots> slots{};
    size_t count = 0;
    Vec3 lastShellPos{};
    bool hasLastShellPos = false;
    uint32_t stationaryPasses = 0;
    bool armed = false;

    void reset() {
        slots = {};
        count = 0;
        hasLastShellPos = false;
        stationaryPasses = 0;
        armed = false;
    }

    void latchAtSeal(const WorldTransform& shellXform, const MechanismSample* samples, size_t sampleCount) {
        reset();
        if (!shellXform.valid) return;
        lastShellPos = shellXform.pos;
        hasLastShellPos = true;
        for (size_t i = 0; i < sampleCount && count < kMaxSlots; ++i) {
            if (!samples[i].valid || samples[i].addr == 0) continue;
            const LocalPose lp = shellLocalSample(shellXform, samples[i].worldPos, samples[i].worldFwd);
            if (!lp.valid) continue;
            slots[count].addr = samples[i].addr;
            slots[count].sealedLocal = lp;
            slots[count].lastWorldPos = samples[i].worldPos;
            slots[count].active = true;
            ++count;
        }
    }

    struct EvalResult {
        bool moved = false;
        bool allReturned = true;
        bool rebaseDetected = false;
        bool justArmed = false;
    };

    EvalResult evaluate(const WorldTransform& shellXform, const MechanismSample* samples, size_t sampleCount) {
        EvalResult res{};
        if (!shellXform.valid || count == 0) {
            return res;
        }

        Vec3 prevWorld[kMaxSlots]{};
        Vec3 curWorld[kMaxSlots]{};
        size_t matched = 0;
        bool anyDeviated = false;

        for (size_t s = 0; s < count; ++s) {
            if (!slots[s].active) continue;
            const MechanismSample* found = nullptr;
            for (size_t i = 0; i < sampleCount; ++i) {
                if (samples[i].valid && samples[i].addr == slots[s].addr) {
                    found = &samples[i];
                    break;
                }
            }
            if (!found) continue;
            prevWorld[matched] = slots[s].lastWorldPos;
            curWorld[matched] = found->worldPos;
            ++matched;

            const LocalPose curLocal = shellLocalSample(shellXform, found->worldPos, found->worldFwd);
            if (!curLocal.valid) continue;
            const float posDiff = length(curLocal.pos - slots[s].sealedLocal.pos);
            const float angDiff = angleDegreesBetween(curLocal.fwd, slots[s].sealedLocal.fwd);
            if (posDiff > kPosTolMeters || angDiff > kAngleTolDeg) {
                anyDeviated = true;
                res.allReturned = false;
            }
        }

        if (matched == 0) {
            res.allReturned = false;
            res.moved = false;
            return res;
        }

        if (hasLastShellPos &&
            commonFrameShift(lastShellPos, shellXform.pos, prevWorld, curWorld, matched)) {
            res.rebaseDetected = true;
            anyDeviated = false;
        }

        // Update tracked world positions for next pass
        for (size_t s = 0; s < count; ++s) {
            if (!slots[s].active) continue;
            for (size_t i = 0; i < sampleCount; ++i) {
                if (samples[i].valid && samples[i].addr == slots[s].addr) {
                    slots[s].lastWorldPos = samples[i].worldPos;
                    break;
                }
            }
        }
        lastShellPos = shellXform.pos;
        hasLastShellPos = true;

        if (!armed) {
            if (!anyDeviated) {
                ++stationaryPasses;
                if (stationaryPasses >= kArmAfterStationaryPasses) {
                    armed = true;
                    res.justArmed = true;
                }
            } else {
                stationaryPasses = 0;
            }
            res.moved = false;
        } else {
            res.moved = anyDeviated;
        }
        return res;
    }
};

// ============================================================================
// HangarWatch, SealRateGuard, Seal / Sun / SunShadow State Machines
// ============================================================================

enum class HangarWatchState : uint8_t {
    kIdle = 0,
    kSearching = 1,
    kLocked = 2,
    kTimedOut = 3,
};

struct HangarWatch {
    static constexpr uint32_t kTimeoutFrames = 300;
    HangarWatchState state = HangarWatchState::kIdle;
    uint32_t searchFrames = 0;
    uintptr_t lockedShellAddr = 0;
    int prevR1 = -1;
    bool rearmedThisStep = false;

    void reset() {
        state = HangarWatchState::kIdle;
        searchFrames = 0;
        lockedShellAddr = 0;
        prevR1 = -1;
        rearmedThisStep = false;
    }

    // Updates shell search state; triggers kRearm when r1 transitions 0 -> 1.
    void step(bool docked, int r1, bool r1Fresh, uintptr_t matchedShellAddr) {
        rearmedThisStep = false;
        if (!docked) {
            reset();
            return;
        }
        if (r1Fresh && prevR1 == 0 && r1 == 1) {
            // Game moved pad into hangar: re-arm search (critical for large pads on arrival).
            state = HangarWatchState::kSearching;
            searchFrames = 0;
            rearmedThisStep = true;
        }
        if (r1Fresh) {
            prevR1 = r1;
        }

        if (matchedShellAddr != 0) {
            state = HangarWatchState::kLocked;
            lockedShellAddr = matchedShellAddr;
            searchFrames = 0;
            return;
        }

        if (state == HangarWatchState::kIdle) {
            state = HangarWatchState::kSearching;
            searchFrames = 0;
        }
        if (state == HangarWatchState::kSearching) {
            ++searchFrames;
            if (searchFrames >= kTimeoutFrames) {
                state = HangarWatchState::kTimedOut;
            }
        }
    }
};

struct SealRateGuard {
    static constexpr size_t kMaxInWindow = 6;
    static constexpr uint64_t kWindowMs = 60000;
    std::array<uint64_t, 8> timestamps{};
    size_t count = 0;
    bool blocked = false;

    void reset() {
        count = 0;
        blocked = false;
    }

    // Prunes attempts older than kWindowMs and clears `blocked` once capacity frees up.
    void refresh(uint64_t nowMs) noexcept {
        size_t keep = 0;
        for (size_t i = 0; i < count; ++i) {
            if (nowMs >= timestamps[i] && (nowMs - timestamps[i]) <= kWindowMs) {
                timestamps[keep++] = timestamps[i];
            }
        }
        count = keep;
        if (blocked && count < kMaxInWindow) {
            blocked = false;
        }
    }

    // Records a seal attempt; returns true if allowed, false if rate-limited (>6/min).
    bool recordAttempt(uint64_t nowMs) {
        refresh(nowMs);
        if (count >= kMaxInWindow) {
            blocked = true;
            return false;
        }
        timestamps[count++] = nowMs;
        blocked = false;
        return true;
    }
};

enum class ReleaseReason : uint8_t {
    kNone = 0,
    kSettingOff = 1,
    kUndocked = 2,
    kOnFoot = 3,
    kOriginShift = 4,
    kPadLeftHangar = 5,
    kHangarChanged = 6,
    kPadMissing = 7,
    kMechanismMoved = 8,
    kPadMoved = 9,
    kCameraLeft = 10,
    kMapOpen = 11,
};

inline const char* releaseReasonName(ReleaseReason r) {
    switch (r) {
        case ReleaseReason::kNone:           return "none";
        case ReleaseReason::kSettingOff:     return "setting_off";
        case ReleaseReason::kUndocked:       return "undocked";
        case ReleaseReason::kOnFoot:         return "on_foot";
        case ReleaseReason::kOriginShift:    return "origin_shift";
        case ReleaseReason::kPadLeftHangar:  return "pad_left_hangar";
        case ReleaseReason::kHangarChanged:  return "hangar_changed";
        case ReleaseReason::kPadMissing:     return "pad_missing";
        case ReleaseReason::kMechanismMoved: return "mechanism_moved";
        case ReleaseReason::kPadMoved:       return "pad_moved";
        case ReleaseReason::kCameraLeft:     return "camera_left";
        case ReleaseReason::kMapOpen:        return "map_open";
        default:                             return "unknown";
    }
}

struct SealInput {
    bool settingOn = false;
    bool docked = false;
    bool aboard = false;
    bool padInHangar = false;
    int padR1 = -1;
    bool hasOwnPad = false;
    bool cameraInBay = false;
    float cameraOutsideDist = 0.0f;
    bool validCell = false;
    bool mechanismMoved = false;
    bool mechanismsReturned = false;
    bool padMoved = false;
    bool hangarChanged = false;
    bool originShifted = false;
    uint32_t padMissingStreak = 0;
    bool rateLimited = false;
    uint64_t nowMs = 0;
    bool mapGuiFocus = false;
};

struct SealState {
    static constexpr uint32_t kCamEnterFrames = 10;
    static constexpr uint32_t kCamLeaveFrames = 10;
    static constexpr float kCamLeaveMarginMeters = 2.0f;
    static constexpr uint64_t kOriginShiftHoldMs = 2500;
    static constexpr uint64_t kPadMovedHoldMs = 1500;
    static constexpr uint64_t kPadMissingHoldMs = 1500;
    static constexpr uint32_t kMechReturnFrames = 30;
    static constexpr uint32_t kPadMissingLimit = 3;

    bool sealed = false;
    ReleaseReason lastReleaseReason = ReleaseReason::kNone;
    uint32_t camInStreak = 0;
    uint32_t camOutStreak = 0;
    uint64_t holdUntilMs = 0;
    bool shiftHold = false;
    bool waitingMechReturn = false;
    uint32_t mechReturnStreak = 0;
    bool sawR1ZeroSinceMechRelease = false;
    int prevPadR1 = -1;

    // Per-step transient outputs
    bool enteredSealThisStep = false;
    bool releasedThisStep = false;
    bool shouldBumpRigEpoch = false;
};

inline void sealStep(SealState& st, const SealInput& in) {
    st.enteredSealThisStep = false;
    st.releasedThisStep = false;
    st.shouldBumpRigEpoch = false;

    // Release expired shiftHold
    if (st.shiftHold && in.nowMs >= st.holdUntilMs) {
        st.shiftHold = false;
    }

    // Track mechanism-return latch while unsealed
    if (!st.sealed && st.waitingMechReturn) {
        if (!in.docked || !in.settingOn || in.hangarChanged) {
            st.waitingMechReturn = false;
            st.mechReturnStreak = 0;
            st.sawR1ZeroSinceMechRelease = false;
        } else {
            if (in.padR1 == 0) {
                st.sawR1ZeroSinceMechRelease = true;
            }
            if (st.sawR1ZeroSinceMechRelease && in.padInHangar) {
                st.waitingMechReturn = false;
                st.mechReturnStreak = 0;
                st.sawR1ZeroSinceMechRelease = false;
            } else if (in.padInHangar && in.mechanismsReturned) {
                ++st.mechReturnStreak;
                if (st.mechReturnStreak >= SealState::kMechReturnFrames) {
                    st.waitingMechReturn = false;
                    st.mechReturnStreak = 0;
                    st.sawR1ZeroSinceMechRelease = false;
                }
            } else {
                st.mechReturnStreak = 0;
            }
        }
    }

    if (st.sealed) {
        if (!in.cameraInBay && in.cameraOutsideDist > SealState::kCamLeaveMarginMeters) {
            ++st.camOutStreak;
        } else {
            st.camOutStreak = 0;
        }

        // Strict release priority:
        // kSettingOff > kUndocked > kMapOpen > kOnFoot > kOriginShift > kPadLeftHangar >
        // kHangarChanged > kPadMissing > kMechanismMoved > kPadMoved > kCameraLeft
        ReleaseReason reason = ReleaseReason::kNone;
        if (!in.settingOn) {
            reason = ReleaseReason::kSettingOff;
        } else if (!in.docked) {
            reason = ReleaseReason::kUndocked;
        } else if (in.mapGuiFocus) {
            reason = ReleaseReason::kMapOpen;
        } else if (!in.aboard) {
            reason = ReleaseReason::kOnFoot;
        } else if (in.originShifted) {
            reason = ReleaseReason::kOriginShift;
        } else if (!in.padInHangar) {
            reason = ReleaseReason::kPadLeftHangar;
        } else if (in.hangarChanged) {
            reason = ReleaseReason::kHangarChanged;
        } else if (in.padMissingStreak >= SealState::kPadMissingLimit) {
            reason = ReleaseReason::kPadMissing;
        } else if (in.mechanismMoved) {
            reason = ReleaseReason::kMechanismMoved;
        } else if (in.padMoved) {
            reason = ReleaseReason::kPadMoved;
        } else if (st.camOutStreak >= SealState::kCamLeaveFrames) {
            reason = ReleaseReason::kCameraLeft;
        }

        if (reason != ReleaseReason::kNone) {
            st.sealed = false;
            st.lastReleaseReason = reason;
            st.releasedThisStep = true;
            st.camInStreak = 0;
            st.camOutStreak = 0;
            if (reason == ReleaseReason::kOriginShift) {
                st.holdUntilMs = in.nowMs + SealState::kOriginShiftHoldMs;
                st.shiftHold = true;
                st.shouldBumpRigEpoch = true;
            } else if (reason == ReleaseReason::kMechanismMoved) {
                st.waitingMechReturn = true;
                st.mechReturnStreak = 0;
                st.sawR1ZeroSinceMechRelease = false;
            } else if (reason == ReleaseReason::kPadMoved) {
                st.holdUntilMs = in.nowMs + SealState::kPadMovedHoldMs;
                st.shiftHold = true;
            } else if (reason == ReleaseReason::kPadMissing) {
                st.holdUntilMs = in.nowMs + SealState::kPadMissingHoldMs;
                st.shiftHold = true;
            }
        }
    } else {
        if (in.originShifted && !in.mapGuiFocus) {
            st.holdUntilMs = in.nowMs + SealState::kOriginShiftHoldMs;
            st.shiftHold = true;
            st.shouldBumpRigEpoch = true;
            st.camInStreak = 0;
        }

        const bool canEngage =
            in.settingOn &&
            in.docked &&
            in.aboard &&
            !in.mapGuiFocus &&
            in.padInHangar &&
            in.hasOwnPad &&
            in.validCell &&
            !in.originShifted &&
            !in.hangarChanged &&
            !in.mechanismMoved &&
            !in.padMoved &&
            in.padMissingStreak == 0 &&
            !st.shiftHold &&
            !st.waitingMechReturn &&
            !in.rateLimited;

        if (canEngage && in.cameraInBay) {
            ++st.camInStreak;
            if (st.camInStreak >= SealState::kCamEnterFrames) {
                st.sealed = true;
                st.enteredSealThisStep = true;
                st.shouldBumpRigEpoch = true;
                st.camOutStreak = 0;
            }
        } else {
            st.camInStreak = 0;
        }
    }

    st.prevPadR1 = in.padR1;
}

struct SunState {
    bool sunSkipped = false;
    bool changedThisStep = false;
};

// Turns sun off when docked && settingOn && !mapGuiFocus && fresh (r0 == 1 || r0 == 3).
// Outpost surface (r0 == 0) does NOT disable sun.
inline void sunStep(SunState& st, bool settingOn, bool docked, int r0, bool r0Fresh, bool mapGuiFocus = false) {
    const bool next = settingOn && docked && !mapGuiFocus && r0Fresh && (r0 == 1 || r0 == 3);
    st.changedThisStep = (next != st.sunSkipped);
    st.sunSkipped = next;
}

struct SunShadowClearDecision {
    bool shouldSkip = false;
    float occludedDepth = 0.0f;
};

// Matches Cobra Engine's D16 sun shadow cascade atlas across all shadow
// quality presets: horizontal strips (1024x512, 1536x512, 2048x1024,
// 3072x1024, 4096x1024, 4096x2048, 6144x2048, 8192x2048), 3x2 planetary
// grids (3072x2048, 6144x4096), AND square high/ultra atlases (2048x2048,
// 3072x3072, 4096x4096, 6144x6144), while rejecting local spot/point shadow
// maps (256x256, 512x512, 1024x1024) and generic 3:2 render targets.
inline constexpr bool isSunShadowAtlasSize(uint32_t width, uint32_t height) noexcept {
    if (width == height) {
        return width == 2048u || width == 3072u || width == 4096u || width == 6144u;
    }
    if ((height == 2048u || height == 4096u) && width * 2u == height * 3u) {
        return true;
    }
    if (height != 512u && height != 1024u && height != 2048u && height != 4096u) {
        return false;
    }
    return width == height * 2u || width == height * 3u || width == height * 4u;
}

// Matches square D16 local spot/point shadow maps (256x256, 512x512, 1024x1024).
inline constexpr bool isLocalShadowD16Size(uint32_t width, uint32_t height) noexcept {
    return width == height && (width == 256u || width == 512u || width == 1024u);
}

// Extracts up to the first two '_'-separated tokens (max outCap-1 chars) for
// lightweight node-prefix census in the concourse.
inline void extractNodePrefix2(const char* name, char* out, size_t outCap) noexcept {
    if (!out || outCap == 0u) return;
    out[0] = '\0';
    if (!name || name[0] == '\0') {
        if (outCap >= 8u) {
            std::memcpy(out, "<empty>", 8u);
        }
        return;
    }
    size_t len = 0u;
    int underscores = 0;
    while (name[len] != '\0' && len + 1u < outCap) {
        const char c = name[len];
        if (c == '_') {
            ++underscores;
            if (underscores >= 2) break;
        }
        out[len++] = c;
    }
    out[len] = '\0';
}

// Lock-free, zero-allocation fixed-size prefix histogram for concourse census.
struct ConcoursePrefixCensus {
    static constexpr size_t kSlots = 64u;
    static constexpr size_t kPrefixCap = 24u;

    struct Slot {
        std::atomic<uint8_t> state{0u}; // 0=empty, 1=writing, 2=ready
        uint64_t hash = 0u;
        char prefix[kPrefixCap]{};
        std::atomic<uint64_t> count{0u};
    };

    Slot slots[kSlots]{};
    std::atomic<uint64_t> totalRecords{0u};
    std::atomic<uint64_t> overflow{0u};

    void reset() noexcept {
        totalRecords.store(0u, std::memory_order_relaxed);
        overflow.store(0u, std::memory_order_relaxed);
        for (size_t i = 0u; i < kSlots; ++i) {
            slots[i].state.store(0u, std::memory_order_relaxed);
            slots[i].hash = 0u;
            slots[i].prefix[0] = '\0';
            slots[i].count.store(0u, std::memory_order_relaxed);
        }
    }

    static uint64_t fnv1a(const char* str) noexcept {
        uint64_t h = 14695981039346656037ull;
        for (size_t i = 0u; str[i] != '\0'; ++i) {
            h ^= static_cast<uint8_t>(str[i]);
            h *= 1099511628211ull;
        }
        return h ? h : 1ull;
    }

    void record(const char* nodeName) noexcept {
        totalRecords.fetch_add(1u, std::memory_order_relaxed);
        char pref[kPrefixCap]{};
        extractNodePrefix2(nodeName, pref, sizeof(pref));
        const uint64_t h = fnv1a(pref);
        const size_t start = static_cast<size_t>(h) & (kSlots - 1u);
        for (size_t probe = 0u; probe < kSlots; ++probe) {
            Slot& sl = slots[(start + probe) & (kSlots - 1u)];
            const uint8_t st = sl.state.load(std::memory_order_acquire);
            if (st == 2u) {
                if (sl.hash == h && std::strncmp(sl.prefix, pref, kPrefixCap) == 0) {
                    sl.count.fetch_add(1u, std::memory_order_relaxed);
                    return;
                }
                continue;
            }
            if (st == 0u) {
                uint8_t expected = 0u;
                if (sl.state.compare_exchange_strong(expected, 1u, std::memory_order_acq_rel)) {
                    sl.hash = h;
                    std::memcpy(sl.prefix, pref, kPrefixCap);
                    sl.count.store(1u, std::memory_order_relaxed);
                    sl.state.store(2u, std::memory_order_release);
                    return;
                }
            }
        }
        overflow.fetch_add(1u, std::memory_order_relaxed);
    }
};

// Fail-closed decision for skipping D16 sun shadow cascade draws by
// inverting the DSV clear depth to fully occluded depth.
inline SunShadowClearDecision sunShadowClearDecision(
    bool sealed,
    bool sunSkipped,
    bool shadowOptEnabled,
    bool hasObservedClear,
    float observedClearDepth) {
    if (!sealed || !sunSkipped || !shadowOptEnabled || !hasObservedClear ||
        !std::isfinite(observedClearDepth)) {
        return {false, 0.0f};
    }
    if (observedClearDepth >= -0.001f && observedClearDepth <= 0.001f) {
        return {true, 1.0f};
    }
    if (observedClearDepth >= 0.999f && observedClearDepth <= 1.001f) {
        return {true, 0.0f};
    }
    return {false, 0.0f};
}

// ============================================================================
// ShipWatch: Detects Own-Ship Prefix (>= 10 records within 40 m over 10 full passes)
// ============================================================================

struct ShipWatch {
    static constexpr size_t kMaxCandidates = 16;
    static constexpr uint32_t kMinRecordsToConfirm = 10;
    static constexpr uint32_t kPassesToSwitch = 10;
    static constexpr float kMaxDistMeters = 40.0f;

    struct Candidate {
        char prefix[32]{};
        uint32_t count = 0;
    };

    char confirmedPrefix[32]{};
    char pendingPrefix[32]{};
    uint32_t pendingPasses = 0;

    void reset() {
        confirmedPrefix[0] = '\0';
        pendingPrefix[0] = '\0';
        pendingPasses = 0;
    }

    bool matchesOwnShip(const char* name) const {
        if (!confirmedPrefix[0] || !name || !*name) return false;
        if (isExcludedFromShipPrefix(name)) return false;
        const size_t plen = std::strlen(confirmedPrefix);
        return std::strncmp(name, confirmedPrefix, plen) == 0 &&
               (name[plen] == '_' || name[plen] == '\0');
    }

    // Call once per full pass with the winning prefix (if any had >= 10 records within 40 m).
    void commitFullPass(const char* dominantPrefix, uint32_t dominantCount) {
        if (!dominantPrefix || !*dominantPrefix || dominantCount < kMinRecordsToConfirm) {
            pendingPrefix[0] = '\0';
            pendingPasses = 0;
            return;
        }
        if (!confirmedPrefix[0]) {
            const size_t n = std::min(std::strlen(dominantPrefix), sizeof(confirmedPrefix) - 1);
            std::memcpy(confirmedPrefix, dominantPrefix, n);
            confirmedPrefix[n] = '\0';
            pendingPrefix[0] = '\0';
            pendingPasses = 0;
            return;
        }
        if (std::strcmp(confirmedPrefix, dominantPrefix) == 0) {
            pendingPrefix[0] = '\0';
            pendingPasses = 0;
            return;
        }
        if (std::strcmp(pendingPrefix, dominantPrefix) == 0) {
            ++pendingPasses;
            if (pendingPasses >= kPassesToSwitch) {
                const size_t n = std::min(std::strlen(dominantPrefix), sizeof(confirmedPrefix) - 1);
                std::memcpy(confirmedPrefix, dominantPrefix, n);
                confirmedPrefix[n] = '\0';
                pendingPrefix[0] = '\0';
                pendingPasses = 0;
            }
        } else {
            const size_t n = std::min(std::strlen(dominantPrefix), sizeof(pendingPrefix) - 1);
            std::memcpy(pendingPrefix, dominantPrefix, n);
            pendingPrefix[n] = '\0';
            pendingPasses = 1;
        }
    }
};


// ============================================================================
// SEH Fault-Rate Circuit Breaker (prevents SIGSEGV/SEH storms on layout drift)
// ============================================================================

struct SehFaultGuard {
    static constexpr uint64_t kWindowMs = 1000u;
    static constexpr uint64_t kMaxFaultsPerWindow = 256u;
    static constexpr uint64_t kMaxFaultsSingleStep = 128u;

    uint64_t windowStartMs = 0;
    uint64_t windowStartFaults = 0;
    uint64_t lastTotalFaults = 0;
    uint64_t lastDelta = 0;
    bool tripped = false;
    bool trippedThisStep = false;

    void reset() noexcept { *this = {}; }

    bool update(uint64_t totalFaults, uint64_t nowMs) noexcept {
        trippedThisStep = false;
        if (tripped) {
            lastDelta = (totalFaults >= lastTotalFaults) ? (totalFaults - lastTotalFaults) : 0u;
            lastTotalFaults = totalFaults;
            return true;
        }
        if (windowStartMs == 0u) {
            windowStartMs = nowMs;
            windowStartFaults = totalFaults;
            lastTotalFaults = totalFaults;
            lastDelta = 0u;
            return false;
        }
        const uint64_t stepDelta =
            (totalFaults >= lastTotalFaults) ? (totalFaults - lastTotalFaults) : 0u;
        lastDelta = stepDelta;
        lastTotalFaults = totalFaults;

        if (stepDelta >= kMaxFaultsSingleStep) {
            tripped = true;
            trippedThisStep = true;
            return true;
        }
        const uint64_t winDelta =
            (totalFaults >= windowStartFaults) ? (totalFaults - windowStartFaults) : 0u;
        if (winDelta >= kMaxFaultsPerWindow) {
            tripped = true;
            trippedThisStep = true;
            return true;
        }
        if (nowMs >= windowStartMs && (nowMs - windowStartMs) >= kWindowMs) {
            windowStartMs = nowMs;
            windowStartFaults = totalFaults;
        }
        return false;
    }
};

} // namespace edpe::station_opt
