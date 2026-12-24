#include "dxbc_skin_clone.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <queue>
#include <unordered_map>
#include <unordered_set>

// Provided by src/dxbc_hash.cpp (BYTE = unsigned char, UINT = unsigned int).
void ComputeHashRetail(const unsigned char* pData, unsigned int byteCount, unsigned char* pOutHash);

namespace edpe {

const char* cloneStatusName(CloneStatus status) noexcept {
    switch (status) {
        case CloneStatus::Ok:                     return "Ok";
        case CloneStatus::MalformedDxbc:          return "MalformedDxbc";
        case CloneStatus::UnsupportedShaderStage: return "UnsupportedShaderStage";
        case CloneStatus::NoSkinningPalette:      return "NoSkinningPalette";
        case CloneStatus::NoSvPosition:           return "NoSvPosition";
        case CloneStatus::UnsupportedOpcode:      return "UnsupportedOpcode";
        case CloneStatus::SliceNotFound:          return "SliceNotFound";
        case CloneStatus::SlotConflict:           return "SlotConflict";
        case CloneStatus::TempLimitExceeded:      return "TempLimitExceeded";
        case CloneStatus::OutputLimitExceeded:    return "OutputLimitExceeded";
        default:                                  return "Unknown";
    }
}

namespace {

constexpr uint32_t kFourCC_OSGN = 0x4E47534Fu;
constexpr uint32_t kFourCC_SHEX = 0x58454853u;
constexpr uint32_t kFourCC_SHDR = 0x52444853u;

constexpr size_t kMaxDxbcBytes = 4u * 1024u * 1024u;
constexpr uint32_t kMaxDxbcChunks = 128u;
constexpr uint32_t kMaxVsOutputs = 32u;

// SM5 opcode numbers (D3D10_SB_OPCODE_TYPE / D3D11_SB_OPCODE_TYPE)
constexpr uint32_t kOpAdd             = 0u;
constexpr uint32_t kOpAnd             = 1u;
constexpr uint32_t kOpBreak           = 2u;
constexpr uint32_t kOpBreakC          = 3u;
constexpr uint32_t kOpCall            = 4u;
constexpr uint32_t kOpCallC           = 5u;
constexpr uint32_t kOpCase            = 6u;
constexpr uint32_t kOpContinue        = 7u;
constexpr uint32_t kOpContinueC       = 8u;
constexpr uint32_t kOpDefault         = 10u;
constexpr uint32_t kOpDiscard         = 13u;
constexpr uint32_t kOpDiv             = 14u;
constexpr uint32_t kOpDp2             = 15u;
constexpr uint32_t kOpDp3             = 16u;
constexpr uint32_t kOpDp4             = 17u;
constexpr uint32_t kOpElse            = 18u;
constexpr uint32_t kOpEndIf           = 21u;
constexpr uint32_t kOpEndLoop         = 22u;
constexpr uint32_t kOpEndSwitch       = 23u;
constexpr uint32_t kOpEq              = 24u;
constexpr uint32_t kOpExp             = 25u;
constexpr uint32_t kOpFrc             = 26u;
constexpr uint32_t kOpFtoi            = 27u;
constexpr uint32_t kOpFtou            = 28u;
constexpr uint32_t kOpGe              = 29u;
constexpr uint32_t kOpIadd            = 30u;
constexpr uint32_t kOpIf              = 31u;
constexpr uint32_t kOpIeq             = 32u;
constexpr uint32_t kOpIge             = 33u;
constexpr uint32_t kOpIlt             = 34u;
constexpr uint32_t kOpImad            = 35u;
constexpr uint32_t kOpImax            = 36u;
constexpr uint32_t kOpImin            = 37u;
constexpr uint32_t kOpImul            = 38u;
constexpr uint32_t kOpIne             = 39u;
constexpr uint32_t kOpIneg            = 40u;
constexpr uint32_t kOpIshl            = 41u;
constexpr uint32_t kOpIshr            = 42u;
constexpr uint32_t kOpItof            = 43u;
constexpr uint32_t kOpLd              = 45u;
constexpr uint32_t kOpLdMs            = 46u;
constexpr uint32_t kOpLog             = 47u;
constexpr uint32_t kOpLoop            = 48u;
constexpr uint32_t kOpLt              = 49u;
constexpr uint32_t kOpMad             = 50u;
constexpr uint32_t kOpMin             = 51u;
constexpr uint32_t kOpMax             = 52u;
constexpr uint32_t kOpCustomData      = 53u;
constexpr uint32_t kOpMov             = 54u;
constexpr uint32_t kOpMovc            = 55u;
constexpr uint32_t kOpMul             = 56u;
constexpr uint32_t kOpNe              = 57u;
constexpr uint32_t kOpNop             = 58u;
constexpr uint32_t kOpNot             = 59u;
constexpr uint32_t kOpOr              = 60u;
constexpr uint32_t kOpResinfo         = 61u;
constexpr uint32_t kOpRet             = 62u;
constexpr uint32_t kOpRetC            = 63u;
constexpr uint32_t kOpRoundNe         = 64u;
constexpr uint32_t kOpRoundNi         = 65u;
constexpr uint32_t kOpRoundPi         = 66u;
constexpr uint32_t kOpRoundZ          = 67u;
constexpr uint32_t kOpRsq             = 68u;
constexpr uint32_t kOpSample          = 69u;
constexpr uint32_t kOpSampleC         = 70u;
constexpr uint32_t kOpSampleCLz       = 71u;
constexpr uint32_t kOpSampleL         = 72u;
constexpr uint32_t kOpSampleD         = 73u;
constexpr uint32_t kOpSampleB         = 74u;
constexpr uint32_t kOpSqrt            = 75u;
constexpr uint32_t kOpSwitch          = 76u;
constexpr uint32_t kOpSincos          = 77u;
constexpr uint32_t kOpUdiv            = 78u;
constexpr uint32_t kOpUlt             = 79u;
constexpr uint32_t kOpUge             = 80u;
constexpr uint32_t kOpUmul            = 81u;
constexpr uint32_t kOpUmad            = 82u;
constexpr uint32_t kOpUmax            = 83u;
constexpr uint32_t kOpUmin            = 84u;
constexpr uint32_t kOpUshr            = 85u;
constexpr uint32_t kOpUtof            = 86u;
constexpr uint32_t kOpXor             = 87u;
constexpr uint32_t kOpDclResource     = 88u;
constexpr uint32_t kOpDclConstantBuf  = 89u;
constexpr uint32_t kOpDclSampler      = 90u;
constexpr uint32_t kOpDclInput        = 95u;
constexpr uint32_t kOpDclInputSgv     = 96u;
constexpr uint32_t kOpDclInputSiv     = 97u;
constexpr uint32_t kOpDclOutput       = 101u;
constexpr uint32_t kOpDclOutputSgv    = 102u;
constexpr uint32_t kOpDclOutputSiv    = 103u;
constexpr uint32_t kOpDclTemps        = 104u;
constexpr uint32_t kOpDclIndexTemp    = 105u;
constexpr uint32_t kOpDclGlobalFlags  = 106u;
constexpr uint32_t kOpBufinfo         = 121u;
constexpr uint32_t kOpRcp             = 129u;
constexpr uint32_t kOpF32tof16        = 130u;
constexpr uint32_t kOpF16tof32        = 131u;
constexpr uint32_t kOpUaddc           = 132u;
constexpr uint32_t kOpUsubb           = 133u;
constexpr uint32_t kOpCountbits       = 134u;
constexpr uint32_t kOpFirstbitHi      = 135u;
constexpr uint32_t kOpFirstbitLo      = 136u;
constexpr uint32_t kOpFirstbitShi     = 137u;
constexpr uint32_t kOpUbfe            = 138u;
constexpr uint32_t kOpIbfe            = 139u;
constexpr uint32_t kOpBfi             = 140u;
constexpr uint32_t kOpBfrev           = 141u;
constexpr uint32_t kOpSwapc           = 142u;
constexpr uint32_t kOpDclResourceRaw  = 161u;
constexpr uint32_t kOpDclResourceStr  = 162u;
constexpr uint32_t kOpLdRaw           = 165u;
constexpr uint32_t kOpLdStructured    = 167u;

// Operand types
constexpr uint32_t kOpTypeTemp        = 0u;
constexpr uint32_t kOpTypeInput       = 1u;
constexpr uint32_t kOpTypeOutput      = 2u;
constexpr uint32_t kOpTypeIndexTemp   = 3u;
constexpr uint32_t kOpTypeImm32       = 4u;
constexpr uint32_t kOpTypeImm64       = 5u;
constexpr uint32_t kOpTypeResource    = 7u;
constexpr uint32_t kOpTypeConstBuf    = 8u;
constexpr uint32_t kOpTypeNull        = 13u;
constexpr uint32_t kOpTypeUav         = 30u;
constexpr uint32_t kOpTypeTgsm        = 31u;

bool readU32(std::span<const uint8_t> bytes, size_t offset, uint32_t& out) noexcept {
    if (offset > bytes.size() || bytes.size() - offset < 4u) return false;
    std::memcpy(&out, bytes.data() + offset, 4u);
    return true;
}

void appendU32(std::vector<uint8_t>& buf, uint32_t v) {
    const auto* p = reinterpret_cast<const uint8_t*>(&v);
    buf.insert(buf.end(), p, p + 4u);
}

bool asciiEqualI(const char* a, const char* b) noexcept {
    if (!a || !b) return false;
    while (*a && *b) {
        if (std::tolower(static_cast<unsigned char>(*a)) !=
            std::tolower(static_cast<unsigned char>(*b))) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

bool isDeclarationOpcode(uint32_t op) noexcept {
    return (op >= kOpDclResource && op <= kOpDclGlobalFlags) ||
           op == kOpCustomData ||
           op == kOpDclResourceRaw ||
           op == kOpDclResourceStr ||
           (op >= 143u && op <= 162u);
}

const char* sm5OpcodeName(uint32_t op) noexcept {
    switch (op) {
        case kOpAdd:         return "add";
        case kOpAnd:         return "and";
        case kOpBreak:       return "break";
        case kOpBreakC:      return "breakc";
        case kOpCall:        return "call";
        case kOpCallC:       return "callc";
        case kOpCase:        return "case";
        case kOpContinue:    return "continue";
        case kOpContinueC:   return "continuec";
        case kOpDefault:     return "default";
        case kOpDiscard:     return "discard";
        case kOpDiv:         return "div";
        case kOpDp2:         return "dp2";
        case kOpDp3:         return "dp3";
        case kOpDp4:         return "dp4";
        case kOpElse:        return "else";
        case kOpEndIf:       return "endif";
        case kOpEndLoop:     return "endloop";
        case kOpEndSwitch:   return "endswitch";
        case kOpEq:          return "eq";
        case kOpExp:         return "exp";
        case kOpFrc:         return "frc";
        case kOpFtoi:        return "ftoi";
        case kOpFtou:        return "ftou";
        case kOpGe:          return "ge";
        case kOpIadd:        return "iadd";
        case kOpIf:          return "if";
        case kOpIeq:         return "ieq";
        case kOpIge:         return "ige";
        case kOpIlt:         return "ilt";
        case kOpImad:        return "imad";
        case kOpImax:        return "imax";
        case kOpImin:        return "imin";
        case kOpImul:        return "imul";
        case kOpIne:         return "ine";
        case kOpIneg:        return "ineg";
        case kOpIshl:        return "ishl";
        case kOpIshr:        return "ishr";
        case kOpItof:        return "itof";
        case kOpLd:          return "ld";
        case kOpLdMs:        return "ld_ms";
        case kOpLog:         return "log";
        case kOpLoop:        return "loop";
        case kOpLt:          return "lt";
        case kOpMad:         return "mad";
        case kOpMin:         return "min";
        case kOpMax:         return "max";
        case kOpMov:         return "mov";
        case kOpMovc:        return "movc";
        case kOpMul:         return "mul";
        case kOpNe:          return "ne";
        case kOpNop:         return "nop";
        case kOpNot:         return "not";
        case kOpOr:          return "or";
        case kOpResinfo:     return "resinfo";
        case kOpRet:         return "ret";
        case kOpRetC:        return "retc";
        case kOpRoundNe:     return "round_ne";
        case kOpRoundNi:     return "round_ni";
        case kOpRoundPi:     return "round_pi";
        case kOpRoundZ:      return "round_z";
        case kOpRsq:         return "rsq";
        case kOpSample:      return "sample";
        case kOpSampleC:     return "sample_c";
        case kOpSampleCLz:   return "sample_c_lz";
        case kOpSampleL:     return "sample_l";
        case kOpSampleD:     return "sample_d";
        case kOpSampleB:     return "sample_b";
        case kOpSqrt:        return "sqrt";
        case kOpSwitch:      return "switch";
        case kOpSincos:      return "sincos";
        case kOpUdiv:        return "udiv";
        case kOpUlt:         return "ult";
        case kOpUge:         return "uge";
        case kOpUmul:        return "umul";
        case kOpUmad:        return "umad";
        case kOpUmax:        return "umax";
        case kOpUmin:        return "umin";
        case kOpUshr:        return "ushr";
        case kOpUtof:        return "utof";
        case kOpXor:         return "xor";
        case kOpBufinfo:     return "bufinfo";
        case kOpRcp:         return "rcp";
        case kOpF32tof16:    return "f32tof16";
        case kOpF16tof32:    return "f16tof32";
        case kOpUaddc:       return "uaddc";
        case kOpUsubb:       return "usubb";
        case kOpCountbits:   return "countbits";
        case kOpFirstbitHi:  return "firstbit_hi";
        case kOpFirstbitLo:  return "firstbit_lo";
        case kOpFirstbitShi: return "firstbit_shi";
        case kOpUbfe:        return "ubfe";
        case kOpIbfe:        return "ibfe";
        case kOpBfi:         return "bfi";
        case kOpBfrev:       return "bfrev";
        case kOpSwapc:       return "swapc";
        case kOpLdRaw:       return "ld_raw";
        case kOpLdStructured:return "ld_structured";
        default:             return nullptr;
    }
}

std::string formatSm5Opcode(uint32_t op) {
    const char* name = sm5OpcodeName(op);
    if (name) {
        return std::to_string(op) + "(" + name + ")";
    }
    return std::to_string(op);
}

bool isControlFlowOpcode(uint32_t op) noexcept {
    switch (op) {
        case kOpBreak:
        case kOpBreakC:
        case kOpCall:
        case kOpCallC:
        case kOpCase:
        case kOpContinue:
        case kOpContinueC:
        case kOpDefault:
        case kOpDiscard:
        case kOpElse:
        case kOpEndIf:
        case kOpEndLoop:
        case kOpEndSwitch:
        case kOpIf:
        case kOpLoop:
        case kOpRetC:
        case kOpSwitch:
            return true;
        default:
            return false;
    }
}

bool isCloneableControlFlowOpcode(uint32_t op) noexcept {
    switch (op) {
        case kOpIf:
        case kOpElse:
        case kOpEndIf:
        case kOpLoop:
        case kOpEndLoop:
        case kOpBreak:
        case kOpBreakC:
        case kOpContinue:
        case kOpContinueC:
            return true;
        default:
            return false;
    }
}

bool hasTwoDestinations(uint32_t op) noexcept {
    return op == kOpImul || op == kOpSincos || op == kOpUdiv ||
           op == kOpUmul || op == kOpUaddc || op == kOpUsubb || op == kOpSwapc;
}

bool instructionLength(const std::vector<uint32_t>& tokens, size_t pos, uint32_t& outLen) noexcept {
    if (pos >= tokens.size()) return false;
    const uint32_t tok = tokens[pos];
    const uint32_t op = tok & 0x7FFu;
    uint32_t len = (tok >> 24u) & 0x7Fu;
    if (op == kOpCustomData) {
        if (pos + 1u >= tokens.size()) return false;
        len = tokens[pos + 1u];
        if (len < 2u) return false;
    }
    if (len == 0u || len > tokens.size() - pos) return false;
    outLen = len;
    return true;
}

struct ParsedOperand {
    uint32_t opType = 0u;
    uint32_t numComp = 0u;
    uint32_t selMode = 0u;
    uint32_t token0 = 0u;
    uint32_t indexDim = 0u;
    uint32_t indexImm[3]{};
    size_t indexImmPos[3]{}; // relative to instruction start
    bool hasImmIndex[3]{};
    uint8_t componentMask = 0u; // write mask (dst) or read mask (src)
    std::vector<ParsedOperand> nested;
};

bool parseOperand(const std::vector<uint32_t>& tokens,
                  size_t instStart,
                  size_t& pos,
                  size_t instEnd,
                  ParsedOperand& out,
                  int depth = 0) {
    if (depth > 3 || pos >= instEnd) return false;
    const uint32_t tok = tokens[pos++];
    out.token0 = tok;
    out.numComp = tok & 3u;
    out.selMode = (tok >> 2u) & 3u;
    out.opType = (tok >> 12u) & 0xFFu;
    out.indexDim = (tok >> 20u) & 3u;

    if (tok & 0x80000000u) {
        while (true) {
            if (pos >= instEnd) return false;
            const uint32_t ext = tokens[pos++];
            if ((ext & 0x80000000u) == 0u) break;
        }
    }

    if (out.opType == kOpTypeImm32) {
        const size_t words = (out.numComp == 2u) ? 4u : 1u;
        if (pos + words > instEnd) return false;
        pos += words;
        return true;
    }
    if (out.opType == kOpTypeImm64) {
        const size_t words = (out.numComp == 2u) ? 4u : 2u;
        if (pos + words > instEnd) return false;
        pos += words;
        return true;
    }

    if (out.indexDim > 3u) return false;
    for (uint32_t d = 0u; d < out.indexDim; ++d) {
        const uint32_t rep = (tok >> (22u + d * 3u)) & 7u;
        switch (rep) {
            case 0u: // IMMEDIATE32
                if (pos >= instEnd) return false;
                out.hasImmIndex[d] = true;
                out.indexImmPos[d] = pos - instStart;
                out.indexImm[d] = tokens[pos++];
                break;
            case 1u: // IMMEDIATE64
                if (pos + 2u > instEnd) return false;
                pos += 2u;
                break;
            case 2u: { // RELATIVE
                ParsedOperand sub{};
                if (!parseOperand(tokens, instStart, pos, instEnd, sub, depth + 1)) return false;
                out.nested.push_back(std::move(sub));
                break;
            }
            case 3u: { // IMMEDIATE32_PLUS_RELATIVE
                if (pos >= instEnd) return false;
                out.hasImmIndex[d] = true;
                out.indexImmPos[d] = pos - instStart;
                out.indexImm[d] = tokens[pos++];
                ParsedOperand sub{};
                if (!parseOperand(tokens, instStart, pos, instEnd, sub, depth + 1)) return false;
                out.nested.push_back(std::move(sub));
                break;
            }
            case 4u: { // IMMEDIATE64_PLUS_RELATIVE
                if (pos + 2u > instEnd) return false;
                pos += 2u;
                ParsedOperand sub{};
                if (!parseOperand(tokens, instStart, pos, instEnd, sub, depth + 1)) return false;
                out.nested.push_back(std::move(sub));
                break;
            }
            default:
                return false;
        }
    }
    return true;
}

uint8_t computeDestMask(const ParsedOperand& op) noexcept {
    if (op.opType == kOpTypeNull) return 0u;
    if (op.numComp == 2u) {
        if (op.selMode == 0u) return static_cast<uint8_t>((op.token0 >> 4u) & 0xFu);
        if (op.selMode == 2u) return static_cast<uint8_t>(1u << ((op.token0 >> 4u) & 3u));
        return 0xFu;
    }
    if (op.numComp == 1u) return 1u;
    return 0u;
}

uint8_t computeSourceReadMask(const ParsedOperand& op, uint8_t activeLanes) noexcept {
    if (op.opType == kOpTypeNull) return 0u;
    if (op.numComp == 2u) {
        if (op.selMode == 0u) {
            return static_cast<uint8_t>((op.token0 >> 4u) & 0xFu);
        }
        if (op.selMode == 1u) {
            uint8_t readMask = 0u;
            for (uint32_t lane = 0u; lane < 4u; ++lane) {
                if (activeLanes & (1u << lane)) {
                    const uint32_t comp = (op.token0 >> (4u + lane * 2u)) & 3u;
                    readMask |= static_cast<uint8_t>(1u << comp);
                }
            }
            return readMask;
        }
        if (op.selMode == 2u) {
            return static_cast<uint8_t>(1u << ((op.token0 >> 4u) & 3u));
        }
    }
    if (op.numComp == 1u) return 1u;
    return 0xFu;
}

struct DecodedInst {
    size_t tokenStart = 0u;
    uint32_t tokenLen = 0u;
    uint32_t opcode = 0u;
    int cfDepth = 0;
    uint32_t cfBlockOp = 0u;
    int cfBlockStart = -1;
    int topCfBlockIdx = -1;
    bool isDecl = false;
    bool isControlFlow = false;
    bool isRet = false;
    bool readsPalette = false;
    bool readsCb = false;
    bool writesSvPos = false;
    bool hasUnsupportedOperand = false;
    uint32_t cbSlotMask = 0u; // bit per cb slot 0..14
    std::vector<ParsedOperand> dsts;
    std::vector<ParsedOperand> srcs;

    struct TempUse {
        uint32_t reg = 0u;
        uint8_t comp = 0u;
        int defInst = -1;
        bool tainted = false;
    };
    std::vector<TempUse> tempUses;
    bool destTainted[4]{};
};

void collectNestedTempUses(const ParsedOperand& op,
                           const std::vector<std::array<int, 4>>& latestDef,
                           const std::vector<std::array<bool, 4>>& latestTaint,
                           DecodedInst& di) {
    if (op.opType == kOpTypeIndexTemp || op.opType == kOpTypeUav || op.opType == kOpTypeTgsm) {
        di.hasUnsupportedOperand = true;
    }
    if (op.opType == kOpTypeTemp && op.hasImmIndex[0]) {
        const uint32_t r = op.indexImm[0];
        const uint8_t mask = computeSourceReadMask(op, 0xFu);
        for (uint8_t c = 0u; c < 4u; ++c) {
            if (mask & (1u << c)) {
                DecodedInst::TempUse u{};
                u.reg = r;
                u.comp = c;
                if (r < latestDef.size()) {
                    u.defInst = latestDef[r][c];
                    u.tainted = latestTaint[r][c];
                }
                di.tempUses.push_back(u);
            }
        }
    }
    for (const auto& sub : op.nested) {
        collectNestedTempUses(sub, latestDef, latestTaint, di);
    }
}

void remapOperandTokens(const ParsedOperand& op,
                        std::vector<uint32_t>& instTokens,
                        const std::unordered_map<uint32_t, uint32_t>& regMap,
                        uint32_t curPaletteSlot,
                        uint32_t prevPaletteSlot,
                        uint32_t curJoinSlot,
                        uint32_t prevJoinSlot) {
    if (op.opType == kOpTypeTemp && op.hasImmIndex[0]) {
        const auto it = regMap.find(op.indexImm[0]);
        if (it != regMap.end()) {
            instTokens[op.indexImmPos[0]] = it->second;
        }
    } else if (op.opType == kOpTypeResource && op.hasImmIndex[0]) {
        if (op.indexImm[0] == curPaletteSlot) {
            instTokens[op.indexImmPos[0]] = prevPaletteSlot;
        } else if (curJoinSlot != ~0u && op.indexImm[0] == curJoinSlot) {
            instTokens[op.indexImmPos[0]] = prevJoinSlot;
        }
    }
    for (const auto& sub : op.nested) {
        remapOperandTokens(sub, instTokens, regMap, curPaletteSlot, prevPaletteSlot, curJoinSlot, prevJoinSlot);
    }
}

struct OsgnEntry {
    std::string semanticName;
    uint32_t semanticIndex = 0u;
    uint32_t systemValueType = 0u;
    uint32_t componentType = 0u;
    uint32_t registerIndex = 0u;
    uint8_t mask = 0u;
    uint8_t rwMask = 0u;
    uint16_t padding = 0u;
};

bool parseOsgn(std::span<const uint8_t> chunk, std::vector<OsgnEntry>& entries, uint32_t& outUnknown) {
    uint32_t count = 0u;
    if (!readU32(chunk, 0u, count) || !readU32(chunk, 4u, outUnknown)) return false;
    if (count > 64u) return false;
    const size_t tableEnd = 8u + static_cast<size_t>(count) * 24u;
    if (tableEnd > chunk.size()) return false;
    entries.clear();
    entries.reserve(count);
    for (uint32_t i = 0u; i < count; ++i) {
        const size_t base = 8u + static_cast<size_t>(i) * 24u;
        uint32_t nameOff = 0u, maskWord = 0u;
        OsgnEntry e{};
        if (!readU32(chunk, base + 0u, nameOff) ||
            !readU32(chunk, base + 4u, e.semanticIndex) ||
            !readU32(chunk, base + 8u, e.systemValueType) ||
            !readU32(chunk, base + 12u, e.componentType) ||
            !readU32(chunk, base + 16u, e.registerIndex) ||
            !readU32(chunk, base + 20u, maskWord)) {
            return false;
        }
        if (nameOff >= chunk.size()) return false;
        size_t endStr = nameOff;
        while (endStr < chunk.size() && chunk[endStr] != 0u) ++endStr;
        if (endStr >= chunk.size()) return false;
        e.semanticName.assign(reinterpret_cast<const char*>(chunk.data() + nameOff), endStr - nameOff);
        e.mask = static_cast<uint8_t>(maskWord & 0xFFu);
        e.rwMask = static_cast<uint8_t>((maskWord >> 8u) & 0xFFu);
        e.padding = static_cast<uint16_t>((maskWord >> 16u) & 0xFFFFu);
        entries.push_back(std::move(e));
    }
    return true;
}

std::vector<uint8_t> buildOsgn(const std::vector<OsgnEntry>& entries, uint32_t unknown) {
    std::vector<uint8_t> out;
    appendU32(out, static_cast<uint32_t>(entries.size()));
    appendU32(out, unknown);

    const size_t stringBase = 8u + entries.size() * 24u;
    std::vector<uint8_t> strTable;
    std::vector<uint32_t> nameOffsets;
    nameOffsets.reserve(entries.size());

    for (const auto& e : entries) {
        nameOffsets.push_back(static_cast<uint32_t>(stringBase + strTable.size()));
        strTable.insert(strTable.end(), e.semanticName.begin(), e.semanticName.end());
        strTable.push_back(0u);
    }

    for (size_t i = 0u; i < entries.size(); ++i) {
        const auto& e = entries[i];
        appendU32(out, nameOffsets[i]);
        appendU32(out, e.semanticIndex);
        appendU32(out, e.systemValueType);
        appendU32(out, e.componentType);
        appendU32(out, e.registerIndex);
        const uint32_t maskWord =
            static_cast<uint32_t>(e.mask) |
            (static_cast<uint32_t>(e.rwMask) << 8u) |
            (static_cast<uint32_t>(e.padding) << 16u);
        appendU32(out, maskWord);
    }
    out.insert(out.end(), strTable.begin(), strTable.end());
    while (out.size() % 4u != 0u) out.push_back(0xABu);
    return out;
}

void emitMovScalar(std::vector<uint32_t>& out,
                   uint32_t dstReg, uint8_t dstComp,
                   uint32_t srcReg, uint8_t srcComp) {
    // mov rDst.<dstComp>, rSrc.<srcComp>
    const uint32_t dstMask = 1u << dstComp;
    const uint32_t dstTok = 0x00100002u | (dstMask << 4u);
    const uint32_t swiz = (static_cast<uint32_t>(srcComp) << 0u) |
                          (static_cast<uint32_t>(srcComp) << 2u) |
                          (static_cast<uint32_t>(srcComp) << 4u) |
                          (static_cast<uint32_t>(srcComp) << 6u);
    const uint32_t srcTok = 0x00100006u | (swiz << 4u);
    out.push_back((5u << 24u) | kOpMov);
    out.push_back(dstTok);
    out.push_back(dstReg);
    out.push_back(srcTok);
    out.push_back(srcReg);
}

void emitMovMasked(std::vector<uint32_t>& out,
                   uint32_t dstReg, uint8_t dstMask,
                   uint32_t srcReg) {
    // mov rDst.<dstMask>, rSrc.xyzw
    const uint32_t dstTok = 0x00100002u | (static_cast<uint32_t>(dstMask & 0xFu) << 4u);
    out.push_back((5u << 24u) | kOpMov);
    out.push_back(dstTok);
    out.push_back(dstReg);
    out.push_back(0x00100E46u);
    out.push_back(srcReg);
}

void emitDeltaOutput(std::vector<uint32_t>& out,
                     uint32_t outReg,
                     uint32_t prevPosReg,
                     uint32_t curPosReg) {
    // add o[outReg].xyz, r[prevPosReg].xyzw, -r[curPosReg].xyzw
    out.push_back((8u << 24u) | kOpAdd);
    out.push_back(0x00102072u);          // o#.xyz (4-comp, mask=0x7, OUTPUT, 1D imm32)
    out.push_back(outReg);
    out.push_back(0x00100E46u);          // r#.xyzw (4-comp, swizzle=0xE4, TEMP, 1D imm32)
    out.push_back(prevPosReg);
    out.push_back(0x80100E46u);          // -r#.xyzw (extended operand)
    out.push_back(0x00000041u);          // D3D10_SB_EXTENDED_OPERAND_MODIFIER | NEG
    out.push_back(curPosReg);

    // mov o[outReg].w, l(0.0, 0.0, 0.0, 0.0)
    out.push_back((8u << 24u) | kOpMov);
    out.push_back(0x00102082u);          // o#.w (4-comp, mask=0x8, OUTPUT, 1D imm32)
    out.push_back(outReg);
    out.push_back(0x00004002u);          // 4-comp IMMEDIATE32
    out.push_back(0u);
    out.push_back(0u);
    out.push_back(0u);
    out.push_back(0u);
}

} // namespace

bool isWhitelistedSkinningOpcode(uint32_t opcode) noexcept {
    switch (opcode) {
        case kOpAdd:
        case kOpAnd:
        case kOpDiv:
        case kOpDp2:
        case kOpDp3:
        case kOpDp4:
        case kOpEq:
        case kOpExp:
        case kOpFrc:
        case kOpFtoi:
        case kOpFtou:
        case kOpGe:
        case kOpIadd:
        case kOpIeq:
        case kOpIge:
        case kOpIlt:
        case kOpImad:
        case kOpImax:
        case kOpImin:
        case kOpImul:
        case kOpIne:
        case kOpIneg:
        case kOpIshl:
        case kOpIshr:
        case kOpItof:
        case kOpLd:
        case kOpLog:
        case kOpLt:
        case kOpMad:
        case kOpMin:
        case kOpMax:
        case kOpMov:
        case kOpMovc:
        case kOpMul:
        case kOpNe:
        case kOpNot:
        case kOpOr:
        case kOpRoundNe:
        case kOpRoundNi:
        case kOpRoundPi:
        case kOpRoundZ:
        case kOpRsq:
        case kOpSincos:
        case kOpSqrt:
        case kOpUlt:
        case kOpUge:
        case kOpUmul:
        case kOpUmad:
        case kOpUmax:
        case kOpUmin:
        case kOpUshr:
        case kOpUtof:
        case kOpXor:
        case kOpRcp:
        case kOpF32tof16:
        case kOpF16tof32:
        case kOpCountbits:
        case kOpFirstbitHi:
        case kOpFirstbitLo:
        case kOpFirstbitShi:
        case kOpUbfe:
        case kOpIbfe:
        case kOpBfi:
        case kOpBfrev:
        case kOpLdStructured:
            return true;
        default:
            return false;
    }
}

bool hasSkinningPaletteSignature(std::span<const uint8_t> dxbc,
                                 uint32_t curPaletteSlot,
                                 uint32_t* outStrideBytes) noexcept {
    if (outStrideBytes) *outStrideBytes = 0u;
    if (dxbc.size() < 32u || dxbc.size() > kMaxDxbcBytes) return false;
    if (std::memcmp(dxbc.data(), "DXBC", 4u) != 0) return false;
    uint32_t totalSize = 0u, chunkCount = 0u;
    if (!readU32(dxbc, 24u, totalSize) || totalSize != dxbc.size()) return false;
    if (!readU32(dxbc, 28u, chunkCount) || chunkCount == 0u || chunkCount > kMaxDxbcChunks) return false;
    if (32u + static_cast<size_t>(chunkCount) * 4u > dxbc.size()) return false;

    bool hasPalette = false;
    bool hasSvPos = false;
    uint32_t strideFound = 0u;

    for (uint32_t i = 0u; i < chunkCount; ++i) {
        uint32_t off = 0u, tag = 0u, size = 0u;
        if (!readU32(dxbc, 32u + static_cast<size_t>(i) * 4u, off)) return false;
        if (off > dxbc.size() || dxbc.size() - off < 8u) return false;
        if (!readU32(dxbc, off, tag) || !readU32(dxbc, off + 4u, size)) return false;
        if (size > dxbc.size() - (off + 8u)) return false;

        const auto chunk = dxbc.subspan(off + 8u, size);
        if (tag == kFourCC_SHEX || tag == kFourCC_SHDR) {
            if (size < 8u || (size % 4u) != 0u) return false;
            uint32_t ver = 0u, tokCount = 0u;
            readU32(chunk, 0u, ver);
            readU32(chunk, 4u, tokCount);
            if ((ver >> 16u) != 1u || ((ver >> 4u) & 0xFu) < 5u) return false;
            if (tokCount != size / 4u) return false;
            std::vector<uint32_t> tokens(tokCount);
            std::memcpy(tokens.data(), chunk.data(), size);
            for (size_t p = 2u; p < tokens.size();) {
                uint32_t len = 0u;
                if (!instructionLength(tokens, p, len)) return false;
                const uint32_t op = tokens[p] & 0x7FFu;
                if (op == kOpDclResourceStr && len == 4u) {
                    const uint32_t slot = tokens[p + 2u];
                    const uint32_t stride = tokens[p + 3u];
                    if (slot == curPaletteSlot && (stride == 48u || stride == 64u)) {
                        hasPalette = true;
                        strideFound = stride;
                    }
                } else if (op == kOpDclOutputSiv && len >= 4u && tokens[p + 3u] == 1u) {
                    hasSvPos = true;
                }
                p += len;
            }
        }
    }

    if (hasPalette && hasSvPos) {
        if (outStrideBytes) *outStrideBytes = strideFound;
        return true;
    }
    return false;
}

CloneStatus cloneSkinningVertexShader(std::span<const uint8_t> dxbc,
                                      const SkinCloneConfig& cfg,
                                      SkinCloneResult& out) {
    out = SkinCloneResult{};
    auto fail = [&](CloneStatus st, const char* msg) -> CloneStatus {
        out.status = st;
        out.diagnostic = msg ? msg : cloneStatusName(st);
        return st;
    };

    if (dxbc.size() < 32u || dxbc.size() > kMaxDxbcBytes) {
        return fail(CloneStatus::MalformedDxbc, "DXBC buffer size out of bounds");
    }
    if (std::memcmp(dxbc.data(), "DXBC", 4u) != 0) {
        return fail(CloneStatus::MalformedDxbc, "Missing DXBC magic");
    }
    uint32_t totalSize = 0u, chunkCount = 0u;
    if (!readU32(dxbc, 24u, totalSize) || totalSize != dxbc.size()) {
        return fail(CloneStatus::MalformedDxbc, "DXBC total size mismatch");
    }
    if (!readU32(dxbc, 28u, chunkCount) || chunkCount == 0u || chunkCount > kMaxDxbcChunks) {
        return fail(CloneStatus::MalformedDxbc, "Invalid DXBC chunk count");
    }
    if (32u + static_cast<size_t>(chunkCount) * 4u > dxbc.size()) {
        return fail(CloneStatus::MalformedDxbc, "Truncated DXBC chunk table");
    }

    if (cfg.verifyInputChecksum) {
        unsigned char digest[16]{};
        ComputeHashRetail(dxbc.data() + 20u, static_cast<unsigned int>(dxbc.size() - 20u), digest);
        if (std::memcmp(digest, dxbc.data() + 4u, 16u) != 0) {
            return fail(CloneStatus::MalformedDxbc, "Input DXBC MD5 checksum mismatch");
        }
    }

    struct RawChunk {
        uint32_t tag = 0u;
        std::vector<uint8_t> data;
    };
    std::vector<RawChunk> chunks;
    chunks.reserve(chunkCount);
    int osgnIdx = -1;
    int progIdx = -1;

    for (uint32_t i = 0u; i < chunkCount; ++i) {
        uint32_t off = 0u, tag = 0u, size = 0u;
        if (!readU32(dxbc, 32u + static_cast<size_t>(i) * 4u, off)) {
            return fail(CloneStatus::MalformedDxbc, "Failed reading chunk offset");
        }
        if (off > dxbc.size() || dxbc.size() - off < 8u) {
            return fail(CloneStatus::MalformedDxbc, "Chunk header out of bounds");
        }
        if (!readU32(dxbc, off, tag) || !readU32(dxbc, off + 4u, size)) {
            return fail(CloneStatus::MalformedDxbc, "Failed reading chunk header");
        }
        if (size > dxbc.size() - (off + 8u)) {
            return fail(CloneStatus::MalformedDxbc, "Chunk payload truncated");
        }
        RawChunk rc{};
        rc.tag = tag;
        rc.data.assign(dxbc.begin() + static_cast<ptrdiff_t>(off + 8u),
                       dxbc.begin() + static_cast<ptrdiff_t>(off + 8u + size));
        if (tag == kFourCC_OSGN) {
            if (osgnIdx >= 0) return fail(CloneStatus::MalformedDxbc, "Duplicate OSGN chunk");
            osgnIdx = static_cast<int>(i);
        } else if (tag == kFourCC_SHEX || tag == kFourCC_SHDR) {
            if (progIdx >= 0) return fail(CloneStatus::MalformedDxbc, "Duplicate shader program chunk");
            progIdx = static_cast<int>(i);
        }
        chunks.push_back(std::move(rc));
    }

    if (osgnIdx < 0 || progIdx < 0) {
        return fail(CloneStatus::MalformedDxbc, "Missing OSGN or SHEX/SHDR chunk");
    }

    // Parse OSGN
    std::vector<OsgnEntry> osgnEntries;
    uint32_t osgnUnknown = 8u;
    if (!parseOsgn(chunks[osgnIdx].data, osgnEntries, osgnUnknown)) {
        return fail(CloneStatus::MalformedDxbc, "Malformed OSGN chunk");
    }

    int svPosReg = -1;
    uint32_t nextOutReg = 0u;
    const char* targetSemantic = (cfg.outputSemanticName && cfg.outputSemanticName[0])
                                     ? cfg.outputSemanticName
                                     : "EDPE_SKIN_DELTA";
    for (const auto& e : osgnEntries) {
        if (e.systemValueType == 1u || asciiEqualI(e.semanticName.c_str(), "SV_Position")) {
            svPosReg = static_cast<int>(e.registerIndex);
        }
        if (asciiEqualI(e.semanticName.c_str(), targetSemantic) &&
            e.semanticIndex == cfg.outputSemanticIndex) {
            return fail(CloneStatus::SlotConflict, "Output semantic already exists in OSGN");
        }
        nextOutReg = std::max(nextOutReg, e.registerIndex + 1u);
    }
    if (svPosReg < 0) {
        return fail(CloneStatus::NoSvPosition, "SV_Position not found in OSGN");
    }
    if (nextOutReg >= kMaxVsOutputs) {
        return fail(CloneStatus::OutputLimitExceeded, "No free VS output register");
    }

    // Parse SHEX/SHDR tokens
    const auto& progBytes = chunks[progIdx].data;
    if (progBytes.size() < 8u || (progBytes.size() % 4u) != 0u) {
        return fail(CloneStatus::MalformedDxbc, "Malformed shader program header");
    }
    std::vector<uint32_t> tokens(progBytes.size() / 4u);
    std::memcpy(tokens.data(), progBytes.data(), progBytes.size());

    const uint32_t stageType = tokens[0] >> 16u;
    const uint32_t majorVer = (tokens[0] >> 4u) & 0xFu;
    if (stageType != 1u || majorVer < 5u) {
        return fail(CloneStatus::UnsupportedShaderStage, "Expected SM5 vertex shader (vs_5_0)");
    }
    if (tokens[1] != tokens.size()) {
        return fail(CloneStatus::MalformedDxbc, "Program token count mismatch");
    }

    std::vector<DecodedInst> insts;
    std::unordered_set<uint32_t> declaredSrvSlots;
    bool foundPaletteDecl = false;
    uint32_t paletteStride = 0u;
    bool foundJoinDecl = false;
    uint32_t joinStride = 0u;
    uint32_t origTemps = 0u;
    bool hasTempsDecl = false;
    int retCount = 0;
    struct CfFrame {
        uint32_t op = 0u;
        int startInst = -1;
    };
    struct TopCfBlock {
        int startInst = -1;
        int endInst = -1;
        uint32_t openOp = 0u;
        int maxDepth = 0;
    };
    std::vector<CfFrame> cfStack;
    std::vector<TopCfBlock> topCfBlocks;
    int activeTopCfBlock = -1;

    for (size_t p = 2u; p < tokens.size();) {
        uint32_t len = 0u;
        if (!instructionLength(tokens, p, len)) {
            return fail(CloneStatus::MalformedDxbc, "Invalid instruction length");
        }
        DecodedInst di{};
        di.tokenStart = p;
        di.tokenLen = len;
        di.opcode = tokens[p] & 0x7FFu;
        di.isDecl = isDeclarationOpcode(di.opcode);
        di.isControlFlow = isControlFlowOpcode(di.opcode);
        di.isRet = (di.opcode == kOpRet);

        const bool isCfClose = (di.opcode == kOpEndIf || di.opcode == kOpEndLoop || di.opcode == kOpEndSwitch);
        const bool isCfOpen = (di.opcode == kOpIf || di.opcode == kOpLoop || di.opcode == kOpSwitch);
        const int curInstIdx = static_cast<int>(insts.size());

        if (isCfClose) {
            if (cfStack.empty()) return fail(CloneStatus::MalformedDxbc, "Unbalanced control flow");
            cfStack.pop_back();
        }
        di.cfDepth = static_cast<int>(cfStack.size());
        if (!cfStack.empty()) {
            di.cfBlockOp = cfStack.back().op;
            di.cfBlockStart = cfStack.back().startInst;
        }
        if (isCfOpen) {
            if (cfStack.empty()) {
                activeTopCfBlock = static_cast<int>(topCfBlocks.size());
                topCfBlocks.push_back({curInstIdx, -1, di.opcode, 1});
            }
            cfStack.push_back({di.opcode, curInstIdx});
            if (activeTopCfBlock >= 0) {
                topCfBlocks[static_cast<size_t>(activeTopCfBlock)].maxDepth =
                    std::max(topCfBlocks[static_cast<size_t>(activeTopCfBlock)].maxDepth,
                             static_cast<int>(cfStack.size()));
            }
        }
        if (activeTopCfBlock >= 0) {
            di.topCfBlockIdx = activeTopCfBlock;
            if (isCfClose && cfStack.empty()) {
                topCfBlocks[static_cast<size_t>(activeTopCfBlock)].endInst = curInstIdx;
                activeTopCfBlock = -1;
            }
        }

        if (di.isDecl) {
            if (di.opcode == kOpDclResourceStr && len == 4u) {
                const uint32_t slot = tokens[p + 2u];
                const uint32_t stride = tokens[p + 3u];
                declaredSrvSlots.insert(slot);
                if (slot == cfg.curPaletteSlot && (stride == 48u || stride == 64u)) {
                    foundPaletteDecl = true;
                    paletteStride = stride;
                }
                if (cfg.curJoinSlot != ~0u && slot == cfg.curJoinSlot) {
                    foundJoinDecl = true;
                    joinStride = stride;
                }
            } else if ((di.opcode == kOpDclResource || di.opcode == kOpDclResourceRaw) && len >= 3u) {
                declaredSrvSlots.insert(tokens[p + 2u]);
            } else if (di.opcode == kOpDclTemps && len == 2u) {
                if (hasTempsDecl) return fail(CloneStatus::MalformedDxbc, "Duplicate dcl_temps");
                hasTempsDecl = true;
                origTemps = tokens[p + 1u];
                if (origTemps > 4096u) return fail(CloneStatus::TempLimitExceeded, "Input dcl_temps exceeds SM5 limit");
            } else if ((di.opcode == kOpDclOutput || di.opcode == kOpDclOutputSgv || di.opcode == kOpDclOutputSiv) &&
                       len >= 3u) {
                const uint32_t outIdx = tokens[p + 2u];
                nextOutReg = std::max(nextOutReg, outIdx + 1u);
            }
        } else if (di.isRet) {
            ++retCount;
            if (p + len != tokens.size()) {
                return fail(CloneStatus::UnsupportedOpcode, "Early return before end of shader");
            }
        } else if (di.isControlFlow) {
            if (di.opcode == kOpIf || di.opcode == kOpBreakC || di.opcode == kOpContinueC) {
                size_t cur = p + 1u;
                while (cur < p + len && (tokens[cur - 1u] & 0x80000000u)) {
                    ++cur;
                }
                while (cur < p + len) {
                    ParsedOperand op{};
                    if (!parseOperand(tokens, p, cur, p + len, op)) {
                        return fail(CloneStatus::MalformedDxbc, "Failed decoding control-flow operand");
                    }
                    op.componentMask = computeSourceReadMask(op, 0xFu);
                    if (op.opType == kOpTypeIndexTemp || op.opType == kOpTypeUav || op.opType == kOpTypeTgsm) {
                        di.hasUnsupportedOperand = true;
                    }
                    di.srcs.push_back(std::move(op));
                }
            }
        } else {
            // Decode operands
            size_t cur = p + 1u;
            while (cur < p + len && (tokens[cur - 1u] & 0x80000000u)) {
                ++cur;
            }
            const uint32_t dstCount = hasTwoDestinations(di.opcode) ? 2u : 1u;
            uint8_t combinedDstMask = 0u;
            for (uint32_t d = 0u; d < dstCount && cur < p + len; ++d) {
                ParsedOperand op{};
                if (!parseOperand(tokens, p, cur, p + len, op)) {
                    return fail(CloneStatus::MalformedDxbc, "Failed decoding destination operand");
                }
                op.componentMask = computeDestMask(op);
                combinedDstMask |= op.componentMask;
                if (op.opType == kOpTypeOutput && op.hasImmIndex[0] &&
                    static_cast<int>(op.indexImm[0]) == svPosReg) {
                    di.writesSvPos = true;
                }
                if (op.opType == kOpTypeIndexTemp || op.opType == kOpTypeUav || op.opType == kOpTypeTgsm) {
                    di.hasUnsupportedOperand = true;
                }
                di.dsts.push_back(std::move(op));
            }
            uint8_t activeLanes = combinedDstMask ? combinedDstMask : 0xFu;
            if (di.opcode == kOpDp2) activeLanes = 0x3u;
            else if (di.opcode == kOpDp3) activeLanes = 0x7u;
            else if (di.opcode == kOpDp4) activeLanes = 0xFu;
            else if (di.opcode == kOpLdStructured || di.opcode == kOpLd) activeLanes = 0xFu;

            while (cur < p + len) {
                ParsedOperand op{};
                if (!parseOperand(tokens, p, cur, p + len, op)) {
                    return fail(CloneStatus::MalformedDxbc, "Failed decoding source operand");
                }
                op.componentMask = computeSourceReadMask(op, activeLanes);
                if (op.opType == kOpTypeResource && op.hasImmIndex[0] &&
                    op.indexImm[0] == cfg.curPaletteSlot) {
                    di.readsPalette = true;
                }
                if (op.opType == kOpTypeConstBuf && op.hasImmIndex[0]) {
                    di.readsCb = true;
                    if (op.indexImm[0] < 32u) {
                        di.cbSlotMask |= (1u << op.indexImm[0]);
                    }
                }
                if (op.opType == kOpTypeIndexTemp || op.opType == kOpTypeUav || op.opType == kOpTypeTgsm) {
                    di.hasUnsupportedOperand = true;
                }
                di.srcs.push_back(std::move(op));
            }
        }

        insts.push_back(std::move(di));
        p += len;
    }

    if (!cfStack.empty()) {
        return fail(CloneStatus::MalformedDxbc, "Unclosed control flow block");
    }
    if (!foundPaletteDecl) {
        return fail(CloneStatus::NoSkinningPalette, "Target bone palette structured SRV not declared");
    }
    if (declaredSrvSlots.count(cfg.prevPaletteSlot)) {
        return fail(CloneStatus::SlotConflict, "Previous palette SRV slot already occupied");
    }
    if (cfg.curJoinSlot != ~0u && foundJoinDecl && declaredSrvSlots.count(cfg.prevJoinSlot)) {
        return fail(CloneStatus::SlotConflict, "Previous join table SRV slot already occupied");
    }
    if (nextOutReg >= kMaxVsOutputs) {
        return fail(CloneStatus::OutputLimitExceeded, "No free VS output register after decl scan");
    }
    if (retCount != 1) {
        return fail(CloneStatus::MalformedDxbc, "Expected single ret instruction at end of shader");
    }

    // Forward dataflow pass: reaching definitions & skin taint propagation
    std::vector<std::array<int, 4>> latestDef(origTemps, {-1, -1, -1, -1});
    std::vector<std::array<bool, 4>> latestTaint(origTemps, {false, false, false, false});

    for (size_t i = 0u; i < insts.size(); ++i) {
        auto& di = insts[i];
        if (di.isDecl || di.isRet) continue;

        bool anySrcTainted = di.readsPalette;
        for (const auto& src : di.srcs) {
            if (src.opType == kOpTypeTemp && src.hasImmIndex[0]) {
                const uint32_t r = src.indexImm[0];
                for (uint8_t c = 0u; c < 4u; ++c) {
                    if (src.componentMask & (1u << c)) {
                        DecodedInst::TempUse u{};
                        u.reg = r;
                        u.comp = c;
                        if (r < latestDef.size()) {
                            u.defInst = latestDef[r][c];
                            u.tainted = latestTaint[r][c];
                            if (u.tainted) anySrcTainted = true;
                        }
                        di.tempUses.push_back(u);
                    }
                }
            }
            for (const auto& sub : src.nested) {
                collectNestedTempUses(sub, latestDef, latestTaint, di);
            }
        }
        for (const auto& dst : di.dsts) {
            for (const auto& sub : dst.nested) {
                collectNestedTempUses(sub, latestDef, latestTaint, di);
            }
        }
        for (const auto& u : di.tempUses) {
            if (u.tainted) anySrcTainted = true;
        }

        for (const auto& dst : di.dsts) {
            if (dst.opType == kOpTypeTemp && dst.hasImmIndex[0]) {
                const uint32_t r = dst.indexImm[0];
                if (r < latestDef.size()) {
                    for (uint8_t c = 0u; c < 4u; ++c) {
                        if (dst.componentMask & (1u << c)) {
                            if (di.cfDepth > 0 && latestTaint[r][c] && !anySrcTainted) {
                                // Preserve tainted reaching def across sibling if/else branches
                                di.destTainted[c] = false;
                            } else {
                                latestDef[r][c] = static_cast<int>(i);
                                latestTaint[r][c] = anySrcTainted;
                                di.destTainted[c] = anySrcTainted;
                            }
                        }
                    }
                }
            }
        }
    }

    // Locate skinned position boundary (curSkinnedPos.xyz) before ViewProj cb# projection.
    struct BoundaryHit {
        uint32_t reg = 0u;
        uint8_t comp = 0u;
        int defInst = -1;
    };
    std::vector<BoundaryHit> boundaryHits;
    {
        std::queue<int> q;
        std::vector<bool> visited(insts.size(), false);
        bool svUsesCb = false;
        for (size_t i = 0u; i < insts.size(); ++i) {
            if (insts[i].writesSvPos) {
                q.push(static_cast<int>(i));
                visited[i] = true;
            }
        }
        while (!q.empty()) {
            const int idx = q.front();
            q.pop();
            const auto& di = insts[idx];
            if (di.readsCb) svUsesCb = true;

            for (const auto& u : di.tempUses) {
                if (u.defInst < 0 || !u.tainted) continue;
                const auto& producer = insts[u.defInst];
                if (di.readsCb) {
                    if (!producer.readsCb) {
                        boundaryHits.push_back({u.reg, u.comp, u.defInst});
                    } else if (!visited[u.defInst]) {
                        visited[u.defInst] = true;
                        q.push(u.defInst);
                    }
                } else if (di.writesSvPos) {
                    // Direct move/passthrough to SV_Position: keep walking unless no cb exists
                    if (producer.readsCb) {
                        if (!visited[u.defInst]) {
                            visited[u.defInst] = true;
                            q.push(u.defInst);
                        }
                    } else {
                        boundaryHits.push_back({u.reg, u.comp, u.defInst});
                    }
                }
            }
        }
        (void)svUsesCb;
    }

    // Choose the 3 spatial components (x=0, y=1, z=2) of curSkinnedPos.
    // Prefer a single temp register holding all 3 components with the highest anchor index.
    struct SkinPosAnchor {
        bool valid = false;
        bool singleReg = false;
        uint32_t reg[3]{};
        uint8_t comp[3]{};
        int defInst[3]{-1, -1, -1};
        int anchorInst = -1;
    } anchor{};

    std::unordered_map<uint32_t, std::array<int, 3>> perRegDefs;
    for (const auto& h : boundaryHits) {
        if (h.comp < 3u) {
            auto it = perRegDefs.find(h.reg);
            if (it == perRegDefs.end()) {
                it = perRegDefs.emplace(h.reg, std::array<int, 3>{-1, -1, -1}).first;
            }
            it->second[h.comp] = std::max(it->second[h.comp], h.defInst);
        }
    }

    int bestSingleAnchor = -1;
    for (const auto& [reg, defs] : perRegDefs) {
        if (defs[0] >= 0 && defs[1] >= 0 && defs[2] >= 0) {
            const int maxDef = std::max({defs[0], defs[1], defs[2]});
            if (maxDef > bestSingleAnchor) {
                bestSingleAnchor = maxDef;
                anchor.valid = true;
                anchor.singleReg = true;
                for (uint8_t c = 0u; c < 3u; ++c) {
                    anchor.reg[c] = reg;
                    anchor.comp[c] = c;
                    anchor.defInst[c] = defs[c];
                }
                anchor.anchorInst = maxDef;
            }
        }
    }

    if (!anchor.valid) {
        // Fallback: allow x, y, z across distinct temp registers
        std::array<BoundaryHit, 3> bestByComp{};
        std::array<bool, 3> foundComp{false, false, false};
        for (const auto& h : boundaryHits) {
            if (h.comp < 3u && (!foundComp[h.comp] || h.defInst > bestByComp[h.comp].defInst)) {
                bestByComp[h.comp] = h;
                foundComp[h.comp] = true;
            }
        }
        if (foundComp[0] && foundComp[1] && foundComp[2]) {
            anchor.valid = true;
            anchor.singleReg = (bestByComp[0].reg == bestByComp[1].reg &&
                                bestByComp[1].reg == bestByComp[2].reg);
            for (uint8_t c = 0u; c < 3u; ++c) {
                anchor.reg[c] = bestByComp[c].reg;
                anchor.comp[c] = bestByComp[c].comp;
                anchor.defInst[c] = bestByComp[c].defInst;
            }
            anchor.anchorInst = std::max({anchor.defInst[0], anchor.defInst[1], anchor.defInst[2]});
        }
    }

    if (!anchor.valid || anchor.anchorInst < 0) {
        return fail(CloneStatus::SliceNotFound, "Could not locate 3D skinned position before ViewProj");
    }

    // Backward slice from anchor.defInst[0..2]
    std::vector<bool> inSkinSlice(insts.size(), false);
    {
        std::queue<int> q;
        for (uint8_t c = 0u; c < 3u; ++c) {
            const int d = anchor.defInst[c];
            if (d >= 0 && !inSkinSlice[d]) {
                inSkinSlice[d] = true;
                q.push(d);
            }
        }
        while (!q.empty()) {
            const int idx = q.front();
            q.pop();
            for (const auto& u : insts[idx].tempUses) {
                if (u.defInst >= 0 && !inSkinSlice[u.defInst]) {
                    inSkinSlice[u.defInst] = true;
                    q.push(u.defInst);
                }
            }
        }
    }

    auto isOutputOnlyWrite = [](const DecodedInst& di) noexcept -> bool {
        if (di.isDecl || di.isRet || di.isControlFlow || di.dsts.empty()) return false;
        for (const auto& dst : di.dsts) {
            if (dst.opType != kOpTypeOutput) return false;
        }
        return true;
    };

    auto hasMixedOutputWrite = [](const DecodedInst& di) noexcept -> bool {
        if (di.dsts.size() < 2u) return false;
        bool hasOut = false;
        bool hasNonOut = false;
        for (const auto& dst : di.dsts) {
            if (dst.opType == kOpTypeOutput) hasOut = true;
            else hasNonOut = true;
        }
        return hasOut && hasNonOut;
    };

    auto formatSpanCf = [&](int startIdx, int endIdx) -> std::string {
        if (insts.empty()) return "none";
        const int lo = std::max(0, startIdx);
        const int hi = std::min(static_cast<int>(insts.size()) - 1, endIdx);
        std::vector<uint32_t> cfOps;
        std::unordered_set<uint32_t> cfOpSet;
        for (int idx = lo; idx <= hi; ++idx) {
            const auto& inst = insts[static_cast<size_t>(idx)];
            if (inst.isControlFlow && cfOpSet.insert(inst.opcode).second) {
                cfOps.push_back(inst.opcode);
            }
        }
        if (cfOps.empty()) return "none";
        constexpr size_t kMaxSpanCf = 8u;
        const size_t limit = std::min(cfOps.size(), kMaxSpanCf);
        std::string out;
        for (size_t k = 0u; k < limit; ++k) {
            if (k > 0u) out += ",";
            out += formatSm5Opcode(cfOps[k]);
        }
        if (cfOps.size() > kMaxSpanCf) out += ",...";
        return out;
    };

    // Expand inSkinSlice to include whole balanced top-level CF blocks (depth <= 2).
    // If anchor is inside a balanced top-level CF block, emit delta output right after that block ends (cfDepth == 0).
    constexpr int kMaxCloneCfDepth = 2;
    std::vector<bool> topCfBlockInSlice(topCfBlocks.size(), false);
    const auto& anchorDi = insts[static_cast<size_t>(anchor.anchorInst)];
    int deltaEmitInst = anchor.anchorInst;
    if (anchorDi.topCfBlockIdx >= 0) {
        const auto& anchorBlk = topCfBlocks[static_cast<size_t>(anchorDi.topCfBlockIdx)];
        if (anchorBlk.endInst >= anchor.anchorInst) {
            deltaEmitInst = anchorBlk.endInst;
        }
    }

    if (anchorDi.cfDepth <= kMaxCloneCfDepth) {
        std::queue<int> expandQ;
        for (size_t i = 0u; i < insts.size(); ++i) {
            if (inSkinSlice[i]) expandQ.push(static_cast<int>(i));
        }
        while (!expandQ.empty()) {
            const int idx = expandQ.front();
            expandQ.pop();
            const auto& di = insts[static_cast<size_t>(idx)];
            if (di.topCfBlockIdx >= 0 && !topCfBlockInSlice[static_cast<size_t>(di.topCfBlockIdx)]) {
                const auto& blk = topCfBlocks[static_cast<size_t>(di.topCfBlockIdx)];
                bool writesSvInBlk = false;
                if (blk.startInst >= 0 && blk.endInst >= blk.startInst) {
                    for (int k = blk.startInst; k <= blk.endInst; ++k) {
                        if (insts[static_cast<size_t>(k)].writesSvPos) {
                            writesSvInBlk = true;
                            break;
                        }
                    }
                }
                if (!writesSvInBlk &&
                    blk.startInst >= 0 &&
                    blk.endInst >= blk.startInst &&
                    blk.endInst <= deltaEmitInst &&
                    blk.maxDepth <= kMaxCloneCfDepth) {
                    topCfBlockInSlice[static_cast<size_t>(di.topCfBlockIdx)] = true;
                    for (int k = blk.startInst; k <= blk.endInst; ++k) {
                        if (!inSkinSlice[static_cast<size_t>(k)]) {
                            inSkinSlice[static_cast<size_t>(k)] = true;
                            expandQ.push(k);
                        }
                    }
                }
            }
            for (const auto& u : di.tempUses) {
                if (u.defInst >= 0 && !inSkinSlice[static_cast<size_t>(u.defInst)]) {
                    inSkinSlice[static_cast<size_t>(u.defInst)] = true;
                    expandQ.push(u.defInst);
                }
            }
        }
    }

    // Validate slice: palette read present, strict opcode whitelist, structured CF <= depth 2 at anchorCfDepth == 0
    int firstSliceInst = -1;
    bool sliceReadsPalette = false;
    uint32_t sliceInstCount = 0u;
    std::vector<uint32_t> writtenTemps;
    std::unordered_set<uint32_t> writtenTempSet;

    std::vector<uint32_t> badOpcodes;
    std::unordered_set<uint32_t> badOpcodeSet;
    int cfOrOperandFailInst = -1;
    int sliceMaxCfDepth = 0;

    for (size_t i = 0u; i < insts.size(); ++i) {
        if (!inSkinSlice[i]) continue;
        if (firstSliceInst < 0) firstSliceInst = static_cast<int>(i);
        const auto& di = insts[i];
        if (di.cfDepth > sliceMaxCfDepth) sliceMaxCfDepth = di.cfDepth;

        if (di.isControlFlow) {
            if (!isCloneableControlFlowOpcode(di.opcode) ||
                di.cfDepth > kMaxCloneCfDepth ||
                di.topCfBlockIdx < 0 ||
                !topCfBlockInSlice[static_cast<size_t>(di.topCfBlockIdx)] ||
                di.hasUnsupportedOperand) {
                if (cfOrOperandFailInst < 0) cfOrOperandFailInst = static_cast<int>(i);
            }
            ++sliceInstCount;
            continue;
        }

        if (isOutputOnlyWrite(di)) {
            if (di.hasUnsupportedOperand && cfOrOperandFailInst < 0) {
                cfOrOperandFailInst = static_cast<int>(i);
            }
            continue;
        }

        if (hasMixedOutputWrite(di)) {
            if (cfOrOperandFailInst < 0) cfOrOperandFailInst = static_cast<int>(i);
            continue;
        }

        if (!isWhitelistedSkinningOpcode(di.opcode)) {
            if (badOpcodeSet.insert(di.opcode).second) {
                badOpcodes.push_back(di.opcode);
            }
            continue;
        }

        const bool cfAllowed =
            (di.cfDepth == 0) ||
            (di.cfDepth <= kMaxCloneCfDepth &&
             di.topCfBlockIdx >= 0 &&
             topCfBlockInSlice[static_cast<size_t>(di.topCfBlockIdx)]);
        if ((!cfAllowed || di.hasUnsupportedOperand) && cfOrOperandFailInst < 0) {
            cfOrOperandFailInst = static_cast<int>(i);
        }
        if (di.readsPalette) sliceReadsPalette = true;
        ++sliceInstCount;
        for (const auto& dst : di.dsts) {
            if (dst.opType == kOpTypeTemp && dst.hasImmIndex[0]) {
                if (writtenTempSet.insert(dst.indexImm[0]).second) {
                    writtenTemps.push_back(dst.indexImm[0]);
                }
            }
        }
    }

    if (!badOpcodes.empty()) {
        std::string msg = "Non-whitelisted opcode in skinning slice: ";
        constexpr size_t kMaxDiagOpcodes = 8u;
        const size_t limit = std::min(badOpcodes.size(), kMaxDiagOpcodes);
        for (size_t k = 0u; k < limit; ++k) {
            if (k > 0u) msg += ", ";
            msg += formatSm5Opcode(badOpcodes[k]);
        }
        if (badOpcodes.size() > kMaxDiagOpcodes) {
            msg += ", ...";
        }
        return fail(CloneStatus::UnsupportedOpcode, msg.c_str());
    }

    if (cfOrOperandFailInst >= 0) {
        const auto& di = insts[static_cast<size_t>(cfOrOperandFailInst)];
        const std::string enclosingStr = di.cfBlockOp != 0u ? formatSm5Opcode(di.cfBlockOp) : "none";
        const std::string anchorCfStr = anchorDi.cfBlockOp != 0u ? formatSm5Opcode(anchorDi.cfBlockOp) : "none";
        const int spanStart = (di.cfBlockStart >= 0 && firstSliceInst >= 0)
            ? std::min(firstSliceInst, di.cfBlockStart)
            : std::max(0, firstSliceInst);
        const std::string spanCf = formatSpanCf(spanStart, anchor.anchorInst);
        std::string msg = "Control flow or unsupported operand in skinning slice (op=" +
            formatSm5Opcode(di.opcode) + ", cfDepth=" + std::to_string(di.cfDepth) +
            ", enclosing=" + enclosingStr +
            ", anchorCfDepth=" + std::to_string(anchorDi.cfDepth) +
            ", anchorCf=" + anchorCfStr +
            ", sliceMaxCf=" + std::to_string(sliceMaxCfDepth) +
            ", spanCf=[" + spanCf + "]" +
            ", unsupOp=" + (di.hasUnsupportedOperand ? "1" : "0") + ")";
        return fail(CloneStatus::UnsupportedOpcode, msg.c_str());
    }

    if (!sliceReadsPalette || firstSliceInst < 0) {
        return fail(CloneStatus::NoSkinningPalette, "Skinning slice does not read target bone palette");
    }

    // Verify no uncloned control-flow opcode spans [firstSliceInst .. deltaEmitInst]
    for (int i = firstSliceInst; i <= deltaEmitInst; ++i) {
        const auto& di = insts[static_cast<size_t>(i)];
        if (di.isControlFlow && !inSkinSlice[static_cast<size_t>(i)]) {
            const std::string msg = "Control flow spans skinning slice (op=" +
                formatSm5Opcode(di.opcode) +
                ", anchorCfDepth=" + std::to_string(anchorDi.cfDepth) +
                ", spanCf=[" + formatSpanCf(firstSliceInst, deltaEmitInst) + "])";
            return fail(CloneStatus::UnsupportedOpcode, msg.c_str());
        }
    }

    // Allocate fresh temp registers for cloned slice
    std::sort(writtenTemps.begin(), writtenTemps.end());
    std::unordered_map<uint32_t, uint32_t> cloneRegMap;
    uint32_t nextTemp = origTemps;
    for (uint32_t origR : writtenTemps) {
        cloneRegMap[origR] = nextTemp++;
    }

    uint32_t curPosReg = 0u;
    uint32_t prevPosReg = 0u;
    if (anchor.singleReg) {
        curPosReg = anchor.reg[0];
        auto it = cloneRegMap.find(curPosReg);
        if (it == cloneRegMap.end()) {
            return fail(CloneStatus::SliceNotFound, "Skinned position register not written in slice");
        }
        prevPosReg = it->second;
    } else {
        curPosReg = nextTemp++;
        prevPosReg = nextTemp++;
    }

    const uint32_t newTotalTemps = nextTemp;
    if (newTotalTemps > cfg.maxTemps || newTotalTemps > 4096u) {
        return fail(CloneStatus::TempLimitExceeded, "Cloned shader exceeds temp register budget");
    }

    // Emit rewritten SHEX token stream
    std::vector<uint32_t> outTokens;
    outTokens.reserve(tokens.size() + static_cast<size_t>(sliceInstCount) * 8u + 32u);
    outTokens.push_back(tokens[0]);
    outTokens.push_back(0u); // patched with final token count

    bool emittedSrvDecls = false;
    bool emittedOutDecl = false;
    bool emittedTempsDecl = false;

    auto emitPrevSrvDecls = [&]() {
        if (emittedSrvDecls) return;
        emittedSrvDecls = true;
        // dcl_resource_structured t[prevPaletteSlot], paletteStride
        outTokens.push_back((4u << 24u) | kOpDclResourceStr);
        outTokens.push_back(0x00107000u);
        outTokens.push_back(cfg.prevPaletteSlot);
        outTokens.push_back(paletteStride);

        if (cfg.curJoinSlot != ~0u && foundJoinDecl) {
            outTokens.push_back((4u << 24u) | kOpDclResourceStr);
            outTokens.push_back(0x00107000u);
            outTokens.push_back(cfg.prevJoinSlot);
            outTokens.push_back(joinStride);
        }
    };

    auto emitOutDecl = [&]() {
        if (emittedOutDecl) return;
        emittedOutDecl = true;
        // dcl_output o[nextOutReg].xyzw
        outTokens.push_back((3u << 24u) | kOpDclOutput);
        outTokens.push_back(0x001020F2u);
        outTokens.push_back(nextOutReg);
    };

    std::vector<uint8_t> origWrittenMask(origTemps, 0u);
    std::vector<uint8_t> clonedWrittenMask(origTemps, 0u);

    auto markOrigWrites = [&](const DecodedInst& inst, bool inSliceInst) {
        for (const auto& dst : inst.dsts) {
            if (dst.opType == kOpTypeTemp && dst.hasImmIndex[0] && dst.indexImm[0] < origTemps) {
                const uint32_t r = dst.indexImm[0];
                origWrittenMask[r] |= dst.componentMask;
                if (!inSliceInst) {
                    clonedWrittenMask[r] &= static_cast<uint8_t>(~dst.componentMask);
                }
            }
        }
    };

    auto markClonedWrites = [&](const DecodedInst& inst) {
        for (const auto& dst : inst.dsts) {
            if (dst.opType == kOpTypeTemp && dst.hasImmIndex[0] && dst.indexImm[0] < origTemps) {
                clonedWrittenMask[dst.indexImm[0]] |= dst.componentMask;
            }
        }
    };

    auto emitClonedInst = [&](const DecodedInst& inst) {
        std::vector<uint32_t> cloned(
            tokens.begin() + static_cast<ptrdiff_t>(inst.tokenStart),
            tokens.begin() + static_cast<ptrdiff_t>(inst.tokenStart + inst.tokenLen));
        for (const auto& dst : inst.dsts) {
            remapOperandTokens(dst, cloned, cloneRegMap,
                               cfg.curPaletteSlot, cfg.prevPaletteSlot,
                               cfg.curJoinSlot, cfg.prevJoinSlot);
        }
        for (const auto& srcOp : inst.srcs) {
            remapOperandTokens(srcOp, cloned, cloneRegMap,
                               cfg.curPaletteSlot, cfg.prevPaletteSlot,
                               cfg.curJoinSlot, cfg.prevJoinSlot);
        }
        outTokens.insert(outTokens.end(), cloned.begin(), cloned.end());
        markClonedWrites(inst);
    };

    for (size_t i = 0u; i < insts.size(); ++i) {
        const auto& di = insts[i];
        if (!di.isDecl) {
            emitPrevSrvDecls();
            emitOutDecl();
            if (!hasTempsDecl && !emittedTempsDecl) {
                emittedTempsDecl = true;
                outTokens.push_back((2u << 24u) | kOpDclTemps);
                outTokens.push_back(newTotalTemps);
            }
        }

        // Cloned balanced top-level CF block: pre-init live incoming components, emit original block, then cloned block
        if (di.topCfBlockIdx >= 0 &&
            topCfBlockInSlice[static_cast<size_t>(di.topCfBlockIdx)] &&
            static_cast<int>(i) == topCfBlocks[static_cast<size_t>(di.topCfBlockIdx)].startInst) {
            const auto& blk = topCfBlocks[static_cast<size_t>(di.topCfBlockIdx)];
            std::vector<uint32_t> blkTemps;
            std::unordered_set<uint32_t> blkTempSet;
            for (int k = blk.startInst; k <= blk.endInst; ++k) {
                for (const auto& dst : insts[static_cast<size_t>(k)].dsts) {
                    if (dst.opType == kOpTypeTemp && dst.hasImmIndex[0] && dst.indexImm[0] < origTemps) {
                        if (blkTempSet.insert(dst.indexImm[0]).second) {
                            blkTemps.push_back(dst.indexImm[0]);
                        }
                    }
                }
            }
            std::sort(blkTemps.begin(), blkTemps.end());
            for (uint32_t origR : blkTemps) {
                const uint8_t missingMask = static_cast<uint8_t>(
                    origWrittenMask[origR] & static_cast<uint8_t>(~clonedWrittenMask[origR]));
                if (missingMask != 0u) {
                    const auto it = cloneRegMap.find(origR);
                    if (it != cloneRegMap.end()) {
                        emitMovMasked(outTokens, it->second, missingMask, origR);
                        clonedWrittenMask[origR] |= missingMask;
                    }
                }
            }

            // Emit original block verbatim
            for (int k = blk.startInst; k <= blk.endInst; ++k) {
                const auto& ki = insts[static_cast<size_t>(k)];
                outTokens.insert(outTokens.end(),
                                 tokens.begin() + static_cast<ptrdiff_t>(ki.tokenStart),
                                 tokens.begin() + static_cast<ptrdiff_t>(ki.tokenStart + ki.tokenLen));
                markOrigWrites(ki, true);
            }

            // Emit cloned block with remapped temps and prevPaletteSlot
            for (int k = blk.startInst; k <= blk.endInst; ++k) {
                const auto& ki = insts[static_cast<size_t>(k)];
                if (!ki.isControlFlow && isOutputOnlyWrite(ki)) continue;
                emitClonedInst(ki);
            }

            if (blk.endInst == deltaEmitInst) {
                if (!anchor.singleReg) {
                    for (uint8_t c = 0u; c < 3u; ++c) {
                        emitMovScalar(outTokens, curPosReg, c, anchor.reg[c], anchor.comp[c]);
                        const auto it = cloneRegMap.find(anchor.reg[c]);
                        const uint32_t prevR = (it != cloneRegMap.end()) ? it->second : anchor.reg[c];
                        emitMovScalar(outTokens, prevPosReg, c, prevR, anchor.comp[c]);
                    }
                }
                emitDeltaOutput(outTokens, nextOutReg, prevPosReg, curPosReg);
            }

            i = static_cast<size_t>(blk.endInst);
            continue;
        }

        std::vector<uint32_t> raw(
            tokens.begin() + static_cast<ptrdiff_t>(di.tokenStart),
            tokens.begin() + static_cast<ptrdiff_t>(di.tokenStart + di.tokenLen));

        if (di.isDecl && di.opcode == kOpDclTemps) {
            emitPrevSrvDecls();
            emitOutDecl();
            emittedTempsDecl = true;
            raw[1] = newTotalTemps;
            outTokens.insert(outTokens.end(), raw.begin(), raw.end());
            continue;
        }

        if (di.isDecl && di.opcode == kOpDclResourceStr && raw.size() == 4u &&
            raw[2] == cfg.curPaletteSlot) {
            outTokens.insert(outTokens.end(), raw.begin(), raw.end());
            emitPrevSrvDecls();
            continue;
        }

        // Emit original instruction verbatim
        outTokens.insert(outTokens.end(), raw.begin(), raw.end());
        markOrigWrites(di, inSkinSlice[i]);

        // Interleave exact cloned twin right after original top-level slice instruction
        if (inSkinSlice[i]) {
            emitClonedInst(di);
        }

        if (static_cast<int>(i) == deltaEmitInst) {
            if (!anchor.singleReg) {
                for (uint8_t c = 0u; c < 3u; ++c) {
                    emitMovScalar(outTokens, curPosReg, c, anchor.reg[c], anchor.comp[c]);
                    const auto it = cloneRegMap.find(anchor.reg[c]);
                    const uint32_t prevR = (it != cloneRegMap.end()) ? it->second : anchor.reg[c];
                    emitMovScalar(outTokens, prevPosReg, c, prevR, anchor.comp[c]);
                }
            }
            emitDeltaOutput(outTokens, nextOutReg, prevPosReg, curPosReg);
        }
    }

    outTokens[1] = static_cast<uint32_t>(outTokens.size());

    // Update program chunk
    chunks[progIdx].data.resize(outTokens.size() * 4u);
    std::memcpy(chunks[progIdx].data.data(), outTokens.data(), chunks[progIdx].data.size());

    // Update OSGN chunk with EDPE_SKIN_DELTA
    OsgnEntry newEntry{};
    newEntry.semanticName = targetSemantic;
    newEntry.semanticIndex = cfg.outputSemanticIndex;
    newEntry.systemValueType = 0u;
    newEntry.componentType = 3u; // D3D_REGISTER_COMPONENT_FLOAT32
    newEntry.registerIndex = nextOutReg;
    newEntry.mask = 0x0Fu;
    newEntry.rwMask = 0x00u;
    osgnEntries.push_back(std::move(newEntry));
    chunks[osgnIdx].data = buildOsgn(osgnEntries, osgnUnknown);

    // Rebuild DXBC container + recompute MD5 checksum
    std::vector<uint8_t> finalDxbc(dxbc.begin(), dxbc.begin() + 32);
    finalDxbc.resize(32u + chunks.size() * 4u);
    for (size_t i = 0u; i < chunks.size(); ++i) {
        const uint32_t off = static_cast<uint32_t>(finalDxbc.size());
        std::memcpy(finalDxbc.data() + 32u + i * 4u, &off, 4u);
        appendU32(finalDxbc, chunks[i].tag);
        appendU32(finalDxbc, static_cast<uint32_t>(chunks[i].data.size()));
        finalDxbc.insert(finalDxbc.end(), chunks[i].data.begin(), chunks[i].data.end());
    }
    const uint32_t newTotalSize = static_cast<uint32_t>(finalDxbc.size());
    std::memcpy(finalDxbc.data() + 24u, &newTotalSize, 4u);
    ComputeHashRetail(finalDxbc.data() + 20u,
                      static_cast<unsigned int>(newTotalSize - 20u),
                      finalDxbc.data() + 4u);

    out.status = CloneStatus::Ok;
    out.clonedDxbc = std::move(finalDxbc);
    out.paletteStrideBytes = paletteStride;
    out.outputRegister = nextOutReg;
    out.originalTempCount = origTemps;
    out.newTempCount = newTotalTemps;
    out.clonedInstructionCount = sliceInstCount;
    out.diagnostic.clear();
    return CloneStatus::Ok;
}

} // namespace edpe
