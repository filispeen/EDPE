#include "dxbc_skin_clone.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#include <d3dcompiler.h>
#include <wrl/client.h>
using Microsoft::WRL::ComPtr;
#endif

void ComputeHashRetail(const unsigned char* pData, unsigned int byteCount, unsigned char* pOutHash);

namespace {

void appendU32(std::vector<uint8_t>& buf, uint32_t v) {
    const auto* p = reinterpret_cast<const uint8_t*>(&v);
    buf.insert(buf.end(), p, p + 4u);
}

std::vector<uint8_t> buildMinimalOsgn() {
    std::vector<uint8_t> out;
    appendU32(out, 1u); // elementCount
    appendU32(out, 8u); // unknown
    // Entry 0: SV_Position at o0.xyzw
    appendU32(out, 32u); // nameOffset = 8 + 24
    appendU32(out, 0u);  // semanticIndex
    appendU32(out, 1u);  // D3D_NAME_POSITION
    appendU32(out, 3u);  // FLOAT32
    appendU32(out, 0u);  // registerIndex o0
    appendU32(out, 0x0000000Fu); // mask=0xF, rwMask=0
    const char name[] = "SV_Position";
    out.insert(out.end(), name, name + sizeof(name));
    while (out.size() % 4u != 0u) out.push_back(0xABu);
    return out;
}

std::vector<uint8_t> wrapDxbc(const std::vector<uint8_t>& osgn,
                              const std::vector<uint32_t>& shexTokens) {
    std::vector<uint8_t> shex(shexTokens.size() * 4u);
    std::memcpy(shex.data(), shexTokens.data(), shex.size());

    std::vector<uint8_t> out(32u + 8u, 0u);
    std::memcpy(out.data(), "DXBC", 4u);
    const uint32_t ver = 1u;
    std::memcpy(out.data() + 20u, &ver, 4u);
    const uint32_t numChunks = 2u;
    std::memcpy(out.data() + 28u, &numChunks, 4u);

    const uint32_t off0 = static_cast<uint32_t>(out.size());
    std::memcpy(out.data() + 32u, &off0, 4u);
    appendU32(out, 0x4E47534Fu); // OSGN
    appendU32(out, static_cast<uint32_t>(osgn.size()));
    out.insert(out.end(), osgn.begin(), osgn.end());

    const uint32_t off1 = static_cast<uint32_t>(out.size());
    std::memcpy(out.data() + 36u, &off1, 4u);
    appendU32(out, 0x58454853u); // SHEX
    appendU32(out, static_cast<uint32_t>(shex.size()));
    out.insert(out.end(), shex.begin(), shex.end());

    const uint32_t totalSize = static_cast<uint32_t>(out.size());
    std::memcpy(out.data() + 24u, &totalSize, 4u);
    ComputeHashRetail(out.data() + 20u, static_cast<unsigned int>(totalSize - 20u), out.data() + 4u);
    return out;
}

// Synthetic SM5 VS: loads 3 rows of float3x4 from t38, transforms v0.xyz, projects via cb0[0..3] -> o0.
std::vector<uint8_t> makeSyntheticSkinningVs(bool includePalette,
                                             bool injectBranchInSlice,
                                             bool occupyT108,
                                             uint32_t replaceMovOpcode = 0x36u,
                                             bool injectLoopInSlice = false) {
    std::vector<uint32_t> t;
    t.push_back(0x00010050u); // vs_5_0
    t.push_back(0u);          // token count patched below

    // dcl_constantbuffer cb0[4], immediateIndexed
    t.insert(t.end(), {0x04000059u, 0x00208E46u, 0u, 4u});
    if (includePalette) {
        // dcl_resource_structured t38, 48
        t.insert(t.end(), {0x040000A2u, 0x00107000u, 38u, 48u});
    }
    if (occupyT108) {
        // dcl_resource_structured t108, 48
        t.insert(t.end(), {0x040000A2u, 0x00107000u, 108u, 48u});
    }
    // dcl_input v0.xyz; dcl_input v1.x; dcl_output_siv o0.xyzw, position; dcl_temps 5
    t.insert(t.end(), {0x0300005Fu, 0x00101072u, 0u});
    t.insert(t.end(), {0x0300005Fu, 0x00101012u, 1u});
    t.insert(t.end(), {0x04000067u, 0x001020F2u, 0u, 1u});
    t.insert(t.end(), {0x02000068u, 5u});

    if (includePalette) {
        // ld_structured r0.xyzw, v1.x, l(0), t38.xyzw
        t.insert(t.end(), {0x090000A7u, 0x001000F2u, 0u, 0x0010100Au, 1u, 0x00004001u, 0u, 0x00107E46u, 38u});
        // ld_structured r1.xyzw, v1.x, l(16), t38.xyzw
        t.insert(t.end(), {0x090000A7u, 0x001000F2u, 1u, 0x0010100Au, 1u, 0x00004001u, 16u, 0x00107E46u, 38u});
        // ld_structured r2.xyzw, v1.x, l(32), t38.xyzw
        t.insert(t.end(), {0x090000A7u, 0x001000F2u, 2u, 0x0010100Au, 1u, 0x00004001u, 32u, 0x00107E46u, 38u});
    } else {
        // mov r0.xyzw, l(1,0,0,0)
        t.insert(t.end(), {0x08000036u, 0x001000F2u, 0u, 0x00004002u, 0x3F800000u, 0u, 0u, 0u});
        t.insert(t.end(), {0x08000036u, 0x001000F2u, 1u, 0x00004002u, 0u, 0x3F800000u, 0u, 0u});
        t.insert(t.end(), {0x08000036u, 0x001000F2u, 2u, 0x00004002u, 0u, 0u, 0x3F800000u, 0u});
    }

    if (injectBranchInSlice) {
        // if_nz v1.x  ...  endif
        t.insert(t.end(), {0x0304001Fu, 0x0010100Au, 1u});
    } else if (injectLoopInSlice) {
        // loop ; breakc_z v1.x
        t.push_back(0x01000030u); // loop (48)
        t.insert(t.end(), {0x03000003u, 0x0010100Au, 1u}); // breakc_z (3)
    }

    // mov (or custom unary op) r3.xyz, v0.xyzx ; mov r3.w, l(1.0)
    t.insert(t.end(), {0x05000000u | (replaceMovOpcode & 0x7FFu), 0x00100072u, 3u, 0x00101246u, 0u});
    t.insert(t.end(), {0x08000036u, 0x00100082u, 3u, 0x00004002u, 0u, 0u, 0u, 0x3F800000u});

    // dp4 r4.x, r0.xyzw, r3.xyzw
    t.insert(t.end(), {0x07000011u, 0x00100012u, 4u, 0x00100E46u, 0u, 0x00100E46u, 3u});
    // dp4 r4.y, r1.xyzw, r3.xyzw
    t.insert(t.end(), {0x07000011u, 0x00100022u, 4u, 0x00100E46u, 1u, 0x00100E46u, 3u});
    // dp4 r4.z, r2.xyzw, r3.xyzw
    t.insert(t.end(), {0x07000011u, 0x00100042u, 4u, 0x00100E46u, 2u, 0x00100E46u, 3u});

    if (injectBranchInSlice) {
        t.push_back(0x01000015u); // endif
    } else if (injectLoopInSlice) {
        t.push_back(0x01000016u); // endloop (22)
    }

    // mov r4.w, l(1.0)
    t.insert(t.end(), {0x08000036u, 0x00100082u, 4u, 0x00004002u, 0u, 0u, 0u, 0x3F800000u});

    // dp4 o0.x, r4.xyzw, cb0[0].xyzw
    t.insert(t.end(), {0x08000011u, 0x00102012u, 0u, 0x00100E46u, 4u, 0x00208E46u, 0u, 0u});
    t.insert(t.end(), {0x08000011u, 0x00102022u, 0u, 0x00100E46u, 4u, 0x00208E46u, 0u, 1u});
    t.insert(t.end(), {0x08000011u, 0x00102042u, 0u, 0x00100E46u, 4u, 0x00208E46u, 0u, 2u});
    t.insert(t.end(), {0x08000011u, 0x00102082u, 0u, 0x00100E46u, 4u, 0x00208E46u, 0u, 3u});
    t.push_back(0x0100003Eu); // ret

    t[1] = static_cast<uint32_t>(t.size());
    return wrapDxbc(buildMinimalOsgn(), t);
}

// Synthetic Cobra-style SM5 VS:
//   mov r4.xyz, l(0,0,0)
//   if_nz v1.x
//     loop
//       breakc_z v1.x
//       ld_structured r0..r2, v1.x, 0/16/32, t38
//       dp4 r4.xyz, ...
//     endloop
//   else
//     mov r4.xyz, v0.xyz
//   endif
//   add r4.xyz, r4.xyz, l(0,0,0)   <-- anchor at cfDepth == 0
//   dp4 o0.xyzw, r4, cb0[0..3]
std::vector<uint8_t> makeSyntheticCobraCfSkinningVs(bool useSwitchInstead) {
    std::vector<uint32_t> t;
    t.push_back(0x00010050u); // vs_5_0
    t.push_back(0u);          // token count patched below

    // dcl_constantbuffer cb0[4], immediateIndexed
    t.insert(t.end(), {0x04000059u, 0x00208E46u, 0u, 4u});
    // dcl_resource_structured t38, 48
    t.insert(t.end(), {0x040000A2u, 0x00107000u, 38u, 48u});
    // dcl_input v0.xyz; dcl_input v1.x; dcl_output_siv o0.xyzw, position; dcl_temps 6
    t.insert(t.end(), {0x0300005Fu, 0x00101072u, 0u});
    t.insert(t.end(), {0x0300005Fu, 0x00101012u, 1u});
    t.insert(t.end(), {0x04000067u, 0x001020F2u, 0u, 1u});
    t.insert(t.end(), {0x02000068u, 6u});

    // mov r4.xyz, l(0,0,0,0)
    t.insert(t.end(), {0x08000036u, 0x00100072u, 4u, 0x00004002u, 0u, 0u, 0u, 0u});
    // mov r3.xyz, v0.xyzx ; mov r3.w, l(1.0)
    t.insert(t.end(), {0x05000036u, 0x00100072u, 3u, 0x00101246u, 0u});
    t.insert(t.end(), {0x08000036u, 0x00100082u, 3u, 0x00004002u, 0u, 0u, 0u, 0x3F800000u});

    if (useSwitchInstead) {
        // switch v1.x (76) ; case l(1) (5) ; ... ; break (2) ; endswitch (23)
        t.insert(t.end(), {0x0300004Cu, 0x0010100Au, 1u});
        t.insert(t.end(), {0x03000005u, 0x00004001u, 1u});
        t.insert(t.end(), {0x090000A7u, 0x001000F2u, 0u, 0x0010100Au, 1u, 0x00004001u, 0u, 0x00107E46u, 38u});
        t.insert(t.end(), {0x090000A7u, 0x001000F2u, 1u, 0x0010100Au, 1u, 0x00004001u, 16u, 0x00107E46u, 38u});
        t.insert(t.end(), {0x090000A7u, 0x001000F2u, 2u, 0x0010100Au, 1u, 0x00004001u, 32u, 0x00107E46u, 38u});
        t.insert(t.end(), {0x07000011u, 0x00100012u, 4u, 0x00100E46u, 0u, 0x00100E46u, 3u});
        t.insert(t.end(), {0x07000011u, 0x00100022u, 4u, 0x00100E46u, 1u, 0x00100E46u, 3u});
        t.insert(t.end(), {0x07000011u, 0x00100042u, 4u, 0x00100E46u, 2u, 0x00100E46u, 3u});
        t.push_back(0x01000002u); // break
        t.push_back(0x01000017u); // endswitch
    } else {
        // if_nz v1.x (cfDepth=1)
        t.insert(t.end(), {0x0304001Fu, 0x0010100Au, 1u});
        //   loop (cfDepth=2)
        t.push_back(0x01000030u);
        //     breakc_z v1.x
        t.insert(t.end(), {0x03000003u, 0x0010100Au, 1u});
        //     ld_structured r0..r2, v1.x, l(0/16/32), t38.xyzw
        t.insert(t.end(), {0x090000A7u, 0x001000F2u, 0u, 0x0010100Au, 1u, 0x00004001u, 0u, 0x00107E46u, 38u});
        t.insert(t.end(), {0x090000A7u, 0x001000F2u, 1u, 0x0010100Au, 1u, 0x00004001u, 16u, 0x00107E46u, 38u});
        t.insert(t.end(), {0x090000A7u, 0x001000F2u, 2u, 0x0010100Au, 1u, 0x00004001u, 32u, 0x00107E46u, 38u});
        //     dp4 r5.x/y/z, r0..r2, r3
        t.insert(t.end(), {0x07000011u, 0x00100012u, 5u, 0x00100E46u, 0u, 0x00100E46u, 3u});
        t.insert(t.end(), {0x07000011u, 0x00100022u, 5u, 0x00100E46u, 1u, 0x00100E46u, 3u});
        t.insert(t.end(), {0x07000011u, 0x00100042u, 5u, 0x00100E46u, 2u, 0x00100E46u, 3u});
        //     add r4.xyz, r4.xyzx, r5.xyzx
        t.insert(t.end(), {0x07000000u, 0x00100072u, 4u, 0x00100246u, 4u, 0x00100246u, 5u});
        //   endloop
        t.push_back(0x01000016u);
        // else
        t.push_back(0x01000012u);
        //   mov r4.xyz, v0.xyzx
        t.insert(t.end(), {0x05000036u, 0x00100072u, 4u, 0x00101246u, 0u});
        // endif
        t.push_back(0x01000015u);
    }

    // Top-level (cfDepth == 0) anchor: add r4.xyz, r4.xyzx, l(0,0,0,0)
    t.insert(t.end(), {0x0A000000u, 0x00100072u, 4u, 0x00100246u, 4u, 0x00004002u, 0u, 0u, 0u, 0u});
    // mov r4.w, l(1.0)
    t.insert(t.end(), {0x08000036u, 0x00100082u, 4u, 0x00004002u, 0u, 0u, 0u, 0x3F800000u});

    // dp4 o0.xyzw, r4.xyzw, cb0[0..3].xyzw
    t.insert(t.end(), {0x08000011u, 0x00102012u, 0u, 0x00100E46u, 4u, 0x00208E46u, 0u, 0u});
    t.insert(t.end(), {0x08000011u, 0x00102022u, 0u, 0x00100E46u, 4u, 0x00208E46u, 0u, 1u});
    t.insert(t.end(), {0x08000011u, 0x00102042u, 0u, 0x00100E46u, 4u, 0x00208E46u, 0u, 2u});
    t.insert(t.end(), {0x08000011u, 0x00102082u, 0u, 0x00100E46u, 4u, 0x00208E46u, 0u, 3u});
    t.push_back(0x0100003Eu); // ret

    t[1] = static_cast<uint32_t>(t.size());
    return wrapDxbc(buildMinimalOsgn(), t);
}

bool verifyDxbcMd5(const std::vector<uint8_t>& dxbc) {
    if (dxbc.size() < 32u) return false;
    unsigned char digest[16]{};
    ComputeHashRetail(dxbc.data() + 20u, static_cast<unsigned int>(dxbc.size() - 20u), digest);
    return std::memcmp(digest, dxbc.data() + 4u, 16u) == 0;
}

bool containsAscii(const std::vector<uint8_t>& buf, const char* needle) {
    const size_t nLen = std::strlen(needle);
    if (nLen == 0u || buf.size() < nLen) return false;
    for (size_t i = 0u; i + nLen <= buf.size(); ++i) {
        if (std::memcmp(buf.data() + i, needle, nLen) == 0) return true;
    }
    return false;
}

} // namespace

int main() {
    // 1. Synthetic valid skinning VS
    {
        const auto dxbc = makeSyntheticSkinningVs(true, false, false);
        uint32_t stride = 0u;
        if (!edpe::hasSkinningPaletteSignature(dxbc, 38u, &stride) || stride != 48u) {
            std::fprintf(stderr, "FAIL: hasSkinningPaletteSignature expected stride=48, got %u\n", stride);
            return 1;
        }
        edpe::SkinCloneConfig cfg{};
        edpe::SkinCloneResult res{};
        const auto st = edpe::cloneSkinningVertexShader(dxbc, cfg, res);
        if (st != edpe::CloneStatus::Ok) {
            std::fprintf(stderr, "FAIL: synthetic clone failed: %s (%s)\n",
                         edpe::cloneStatusName(st), res.diagnostic.c_str());
            return 2;
        }
        if (!verifyDxbcMd5(res.clonedDxbc)) {
            std::fprintf(stderr, "FAIL: synthetic cloned DXBC MD5 invalid\n");
            return 3;
        }
        if (!containsAscii(res.clonedDxbc, "EDPE_SKIN_DELTA")) {
            std::fprintf(stderr, "FAIL: synthetic cloned DXBC missing EDPE_SKIN_DELTA\n");
            return 4;
        }
        if (res.outputRegister != 1u || res.newTempCount <= res.originalTempCount || res.clonedInstructionCount < 6u) {
            std::fprintf(stderr, "FAIL: unexpected synthetic clone metrics out=%u temps=%u->%u insts=%u\n",
                         res.outputRegister, res.originalTempCount, res.newTempCount, res.clonedInstructionCount);
            return 5;
        }
    }

    // 2. Negative: no t38 palette -> NoSkinningPalette
    {
        const auto dxbc = makeSyntheticSkinningVs(false, false, false);
        if (edpe::hasSkinningPaletteSignature(dxbc, 38u)) {
            std::fprintf(stderr, "FAIL: non-skinned VS falsely matched palette signature\n");
            return 6;
        }
        edpe::SkinCloneConfig cfg{};
        edpe::SkinCloneResult res{};
        if (edpe::cloneSkinningVertexShader(dxbc, cfg, res) != edpe::CloneStatus::NoSkinningPalette) {
            std::fprintf(stderr, "FAIL: expected NoSkinningPalette, got %s\n", edpe::cloneStatusName(res.status));
            return 7;
        }
    }

    // 3. Positive: balanced depth-1 if branch enclosing slice -> Ok (delta emitted after endif)
    {
        const auto dxbc = makeSyntheticSkinningVs(true, true, false);
        edpe::SkinCloneConfig cfg{};
        edpe::SkinCloneResult res{};
        if (edpe::cloneSkinningVertexShader(dxbc, cfg, res) != edpe::CloneStatus::Ok) {
            std::fprintf(stderr, "FAIL: expected Ok for balanced depth-1 branched slice, got %s (%s)\n",
                         edpe::cloneStatusName(res.status), res.diagnostic.c_str());
            return 8;
        }
        if (!verifyDxbcMd5(res.clonedDxbc) || !containsAscii(res.clonedDxbc, "EDPE_SKIN_DELTA")) {
            std::fprintf(stderr, "FAIL: invalid cloned DXBC for balanced depth-1 branched slice\n");
            return 8;
        }
    }

    // 3b. Positive: balanced depth-1 loop/breakc enclosing slice -> Ok (delta emitted after endloop)
    {
        const auto dxbc = makeSyntheticSkinningVs(true, false, false, 0x36u, true);
        edpe::SkinCloneConfig cfg{};
        edpe::SkinCloneResult res{};
        if (edpe::cloneSkinningVertexShader(dxbc, cfg, res) != edpe::CloneStatus::Ok) {
            std::fprintf(stderr, "FAIL: expected Ok for balanced depth-1 looped slice, got %s (%s)\n",
                         edpe::cloneStatusName(res.status), res.diagnostic.c_str());
            return 18;
        }
        if (!verifyDxbcMd5(res.clonedDxbc) || !containsAscii(res.clonedDxbc, "EDPE_SKIN_DELTA")) {
            std::fprintf(stderr, "FAIL: invalid cloned DXBC for balanced depth-1 looped slice\n");
            return 19;
        }
    }

    // 4. Negative: slot conflict on t108 -> SlotConflict
    {
        const auto dxbc = makeSyntheticSkinningVs(true, false, true);
        edpe::SkinCloneConfig cfg{};
        edpe::SkinCloneResult res{};
        if (edpe::cloneSkinningVertexShader(dxbc, cfg, res) != edpe::CloneStatus::SlotConflict) {
            std::fprintf(stderr, "FAIL: expected SlotConflict, got %s\n", edpe::cloneStatusName(res.status));
            return 9;
        }
    }

    // 5. Negative: temp limit exceeded -> TempLimitExceeded
    {
        const auto dxbc = makeSyntheticSkinningVs(true, false, false);
        edpe::SkinCloneConfig cfg{};
        cfg.maxTemps = 6u;
        edpe::SkinCloneResult res{};
        if (edpe::cloneSkinningVertexShader(dxbc, cfg, res) != edpe::CloneStatus::TempLimitExceeded) {
            std::fprintf(stderr, "FAIL: expected TempLimitExceeded, got %s\n", edpe::cloneStatusName(res.status));
            return 10;
        }
    }

    // 6. Negative: truncated / malformed DXBC -> MalformedDxbc without crash
    {
        const auto full = makeSyntheticSkinningVs(true, false, false);
        std::vector<uint8_t> trunc(full.begin(), full.begin() + 40);
        edpe::SkinCloneConfig cfg{};
        edpe::SkinCloneResult res{};
        if (edpe::cloneSkinningVertexShader(trunc, cfg, res) != edpe::CloneStatus::MalformedDxbc) {
            std::fprintf(stderr, "FAIL: expected MalformedDxbc for truncated buffer\n");
            return 11;
        }
        std::vector<uint8_t> badMagic = full;
        badMagic[0] = 'X';
        if (edpe::cloneSkinningVertexShader(badMagic, cfg, res) != edpe::CloneStatus::MalformedDxbc) {
            std::fprintf(stderr, "FAIL: expected MalformedDxbc for bad magic\n");
            return 12;
        }
    }

    // 6b. Whitelist coverage: pure SM5 ALU opcodes (including exp/log/sincos) allowed; sample_l(72)/if(31)/ld_raw(165) rejected
    {
        const uint32_t expectedAllowed[] = {
            14u, 24u, 25u, 26u, 29u, 32u, 33u, 34u, 35u, 36u, 37u, 39u, 40u, 42u,
            47u, 49u, 57u, 59u, 60u, 64u, 65u, 66u, 67u, 75u, 77u, 79u, 80u, 82u, 83u,
            84u, 87u, 129u, 130u, 131u, 134u, 135u, 136u, 137u, 138u, 139u,
            140u, 141u
        };
        for (uint32_t op : expectedAllowed) {
            if (!edpe::isWhitelistedSkinningOpcode(op)) {
                std::fprintf(stderr, "FAIL: expected SM5 opcode %u to be whitelisted\n", op);
                return 13;
            }
        }
        const uint32_t expectedRejected[] = {
            31u, 69u, 72u, 76u, 163u, 164u, 165u, 168u
        };
        for (uint32_t op : expectedRejected) {
            if (edpe::isWhitelistedSkinningOpcode(op)) {
                std::fprintf(stderr, "FAIL: expected SM5 opcode %u to be rejected\n", op);
                return 14;
            }
        }
    }

    // 6c. Newly whitelisted opcodes (exp=25, log=47, rcp=129, f16tof32=131) in slice succeed
    {
        for (uint32_t op : {25u, 47u, 129u, 131u}) {
            const auto dxbc = makeSyntheticSkinningVs(true, false, false, op);
            edpe::SkinCloneConfig cfg{};
            edpe::SkinCloneResult res{};
            if (edpe::cloneSkinningVertexShader(dxbc, cfg, res) != edpe::CloneStatus::Ok) {
                std::fprintf(stderr, "FAIL: expected Ok for whitelisted opcode %u, got %s (%s)\n",
                             op, edpe::cloneStatusName(res.status), res.diagnostic.c_str());
                return 15;
            }
        }
    }

    // 6d. Non-whitelisted opcode (sample_l=72) in slice reports exact opcode number/name in diagnostic
    {
        const auto dxbc = makeSyntheticSkinningVs(true, false, false, 72u);
        edpe::SkinCloneConfig cfg{};
        edpe::SkinCloneResult res{};
        if (edpe::cloneSkinningVertexShader(dxbc, cfg, res) != edpe::CloneStatus::UnsupportedOpcode) {
            std::fprintf(stderr, "FAIL: expected UnsupportedOpcode for sample_l(72), got %s\n",
                         edpe::cloneStatusName(res.status));
            return 16;
        }
        if (res.diagnostic.find("72(sample_l)") == std::string::npos) {
            std::fprintf(stderr, "FAIL: expected diagnostic to include '72(sample_l)', got '%s'\n",
                         res.diagnostic.c_str());
            return 17;
        }
    }

    // 6e. Cobra-style structured CF (if/else + loop/breakc at depth 2, anchorCfDepth == 0) succeeds
    {
        const auto dxbc = makeSyntheticCobraCfSkinningVs(false);
        edpe::SkinCloneConfig cfg{};
        edpe::SkinCloneResult res{};
        const auto st = edpe::cloneSkinningVertexShader(dxbc, cfg, res);
        if (st != edpe::CloneStatus::Ok) {
            std::fprintf(stderr, "FAIL: expected Ok for Cobra-style CF skinning VS, got %s (%s)\n",
                         edpe::cloneStatusName(st), res.diagnostic.c_str());
            return 27;
        }
        if (!verifyDxbcMd5(res.clonedDxbc)) {
            std::fprintf(stderr, "FAIL: cloned Cobra-style CF VS MD5 mismatch\n");
            return 28;
        }
        if (!containsAscii(res.clonedDxbc, "EDPE_SKIN_DELTA")) {
            std::fprintf(stderr, "FAIL: cloned Cobra-style CF VS missing EDPE_SKIN_DELTA\n");
            return 29;
        }
    }

    // 6f. Negative: switch/case inside slice even at anchorCfDepth == 0 -> UnsupportedOpcode
    {
        const auto dxbc = makeSyntheticCobraCfSkinningVs(true);
        edpe::SkinCloneConfig cfg{};
        edpe::SkinCloneResult res{};
        const auto st = edpe::cloneSkinningVertexShader(dxbc, cfg, res);
        if (st != edpe::CloneStatus::UnsupportedOpcode) {
            std::fprintf(stderr, "FAIL: expected UnsupportedOpcode for switch in slice, got %s\n",
                         edpe::cloneStatusName(st));
            return 30;
        }
        if (res.diagnostic.find("op=76(switch)") == std::string::npos ||
            res.diagnostic.find("anchorCfDepth=0") == std::string::npos) {
            std::fprintf(stderr, "FAIL: unexpected switch CF diagnostic: '%s'\n",
                         res.diagnostic.c_str());
            return 30;
        }
    }

#ifdef _WIN32
    // 7. Real D3DCompile + D3DDisassemble 4-bone skinning VS test
    {
        const char* hlslSkin = R"HLSL(
            struct BoneMat {
                float4 r0;
                float4 r1;
                float4 r2;
            };
            StructuredBuffer<BoneMat> g_Bones : register(t38);
            cbuffer PerFrame : register(b0) {
                float4x4 g_ViewProj;
            };
            struct VSIn {
                float3 pos : POSITION;
                uint4  idx : BLENDINDICES;
                float4 wgt : BLENDWEIGHT;
                float3 offset : TEXCOORD0;
            };
            struct VSOut {
                float4 svPos : SV_Position;
            };
            VSOut main(VSIn v) {
                float3 skinned = float3(0.0, 0.0, 0.0);
                [unroll]
                for (int i = 0; i < 4; ++i) {
                    BoneMat m = g_Bones[v.idx[i]];
                    float4 p4 = float4(v.pos, 1.0);
                    float3 p = float3(dot(m.r0, p4), dot(m.r1, p4), dot(m.r2, p4));
                    skinned += p * v.wgt[i];
                }
                skinned = max(skinned, v.offset);
                VSOut o;
                o.svPos = mul(float4(skinned, 1.0), g_ViewProj);
                return o;
            }
        )HLSL";

        ComPtr<ID3DBlob> vsBlob, errBlob;
        if (FAILED(D3DCompile(hlslSkin, std::strlen(hlslSkin), nullptr, nullptr, nullptr,
                              "main", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, &errBlob))) {
            std::fprintf(stderr, "FAIL: D3DCompile skin VS failed\n");
            return 20;
        }

        const std::span<const uint8_t> inSpan(
            static_cast<const uint8_t*>(vsBlob->GetBufferPointer()),
            vsBlob->GetBufferSize());
        edpe::SkinCloneConfig cfg{};
        edpe::SkinCloneResult res{};
        const auto st = edpe::cloneSkinningVertexShader(inSpan, cfg, res);
        if (st != edpe::CloneStatus::Ok) {
            std::fprintf(stderr, "FAIL: D3DCompile skin VS clone failed: %s (%s)\n",
                         edpe::cloneStatusName(st), res.diagnostic.c_str());
            return 21;
        }
        if (!verifyDxbcMd5(res.clonedDxbc)) {
            std::fprintf(stderr, "FAIL: cloned D3DCompile VS MD5 mismatch\n");
            return 22;
        }

        ComPtr<ID3DBlob> disasm;
        if (FAILED(D3DDisassemble(res.clonedDxbc.data(), res.clonedDxbc.size(), 0, nullptr, &disasm)) || !disasm) {
            std::fprintf(stderr, "FAIL: D3DDisassemble rejected cloned DXBC\n");
            return 23;
        }
        const std::string asmText(static_cast<const char*>(disasm->GetBufferPointer()),
                                  disasm->GetBufferSize());
        if (asmText.find("t108") == std::string::npos ||
            asmText.find("EDPE_SKIN_DELTA") == std::string::npos) {
            std::fprintf(stderr, "FAIL: disassembly missing t108 or EDPE_SKIN_DELTA:\n%s\n", asmText.c_str());
            return 24;
        }
    }

    // 8. Real D3DCompile negative test: no t38 -> NoSkinningPalette
    {
        const char* hlslNoSkin = R"HLSL(
            cbuffer PerFrame : register(b0) { float4x4 g_ViewProj; };
            float4 main(float3 pos : POSITION) : SV_Position {
                return mul(float4(pos, 1.0), g_ViewProj);
            }
        )HLSL";
        ComPtr<ID3DBlob> vsBlob;
        if (FAILED(D3DCompile(hlslNoSkin, std::strlen(hlslNoSkin), nullptr, nullptr, nullptr,
                              "main", "vs_5_0", 0, 0, &vsBlob, nullptr))) {
            return 25;
        }
        const std::span<const uint8_t> inSpan(
            static_cast<const uint8_t*>(vsBlob->GetBufferPointer()),
            vsBlob->GetBufferSize());
        edpe::SkinCloneConfig cfg{};
        edpe::SkinCloneResult res{};
        if (edpe::cloneSkinningVertexShader(inSpan, cfg, res) != edpe::CloneStatus::NoSkinningPalette) {
            std::fprintf(stderr, "FAIL: D3DCompile rigid VS should return NoSkinningPalette\n");
            return 26;
        }
    }

    // 9. Real D3DCompile + D3DDisassemble Cobra-style [branch] if / [loop] for skinning VS
    {
        const char* hlslCfSkin = R"HLSL(
            struct BoneMat {
                float4 r0;
                float4 r1;
                float4 r2;
            };
            StructuredBuffer<BoneMat> g_Bones : register(t38);
            cbuffer PerFrame : register(b0) {
                float4x4 g_ViewProj;
            };
            struct VSIn {
                float3 pos : POSITION;
                uint   packedIdx : BLENDINDICES0;
                uint   boneCount : BLENDINDICES1;
                float4 wgt : BLENDWEIGHT;
            };
            struct VSOut {
                float4 svPos : SV_Position;
            };
            VSOut main(VSIn v) {
                float3 skinned = float3(0.0, 0.0, 0.0);
                [branch]
                if (v.boneCount > 0u) {
                    [loop]
                    for (uint i = 0u; i < v.boneCount; ++i) {
                        uint idx = (v.packedIdx >> (i * 8u)) & 0xFFu;
                        BoneMat m = g_Bones[idx];
                        float4 p4 = float4(v.pos, 1.0);
                        float3 p = float3(dot(m.r0, p4), dot(m.r1, p4), dot(m.r2, p4));
                        skinned += p * v.wgt[i & 3u];
                    }
                } else {
                    skinned = v.pos;
                }
                VSOut o;
                o.svPos = mul(float4(skinned, 1.0), g_ViewProj);
                return o;
            }
        )HLSL";

        ComPtr<ID3DBlob> vsBlob, errBlob;
        if (FAILED(D3DCompile(hlslCfSkin, std::strlen(hlslCfSkin), nullptr, nullptr, nullptr,
                              "main", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, &errBlob))) {
            std::fprintf(stderr, "FAIL: D3DCompile CF skin VS failed\n");
            return 31;
        }
        const std::span<const uint8_t> inSpan(
            static_cast<const uint8_t*>(vsBlob->GetBufferPointer()),
            vsBlob->GetBufferSize());
        edpe::SkinCloneConfig cfg{};
        edpe::SkinCloneResult res{};
        const auto st = edpe::cloneSkinningVertexShader(inSpan, cfg, res);
        if (st != edpe::CloneStatus::Ok) {
            std::fprintf(stderr, "FAIL: D3DCompile CF skin VS clone failed: %s (%s)\n",
                         edpe::cloneStatusName(st), res.diagnostic.c_str());
            return 32;
        }
        if (!verifyDxbcMd5(res.clonedDxbc)) {
            std::fprintf(stderr, "FAIL: cloned D3DCompile CF VS MD5 mismatch\n");
            return 33;
        }
        ComPtr<ID3DBlob> disasm;
        if (FAILED(D3DDisassemble(res.clonedDxbc.data(), res.clonedDxbc.size(), 0, nullptr, &disasm)) || !disasm) {
            std::fprintf(stderr, "FAIL: D3DDisassemble rejected cloned CF DXBC\n");
            return 34;
        }
        const std::string asmText(static_cast<const char*>(disasm->GetBufferPointer()),
                                  disasm->GetBufferSize());
        if (asmText.find("t108") == std::string::npos ||
            asmText.find("EDPE_SKIN_DELTA") == std::string::npos) {
            std::fprintf(stderr, "FAIL: CF disassembly missing t108 or EDPE_SKIN_DELTA:\n%s\n", asmText.c_str());
            return 35;
        }
    }
#endif

    std::printf("PASS: dxbc_skin_clone_test (all checks passed)\n");
    return 0;
}
