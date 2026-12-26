// SPDX-License-Identifier: MIT
/*
 * decode.cpp — the capstone 4 backend for xlt::decode().
 *
 * The capstone handle and its reusable cs_insn live in thread-local storage: decoding is a hot
 * path, and cs_disasm_iter() can decode into a caller-provided instruction without allocating.
 * Every architectural field is copied into the neutral model before the next call overwrites the
 * capstone buffer; no capstone pointer escapes this file.
 */
#include "decode.h"

#include <capstone/capstone.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace xlt
{
namespace
{

/* A capstone handle and one reusable disassembly buffer per thread. */
struct DecoderState {
    csh handle = 0;
    cs_insn *insn = nullptr;

    /* Per-thread decoded-instruction cache keyed by the 32-bit instruction word. Most words
     * repeat constantly (kernel hot paths, shared libraries); decoding one with capstone costs
     * hundreds of nanoseconds while a hit is a plain copy plus a pc-relative fix-up. */
    struct CacheEntry {
        uint32_t word = 0;
        bool valid = false;
        bool pc_rel = false;
        Insn insn;
    };
    static constexpr unsigned kCacheBits = 14;
    static constexpr unsigned kCacheSize = 1u << kCacheBits;
    /* Kept off the thread's static TLS block: every host thread reserves the
     * executable's whole PT_TLS area inside its stack mapping, and a 500 KiB
     * .tbss here would leave small-stack threads (reims-vgpu workers use a
     * 512 KiB stack) with almost no usable stack. */
    CacheEntry *cache = nullptr;
    uint64_t cache_hits = 0;
    uint64_t cache_misses = 0;

    static unsigned cache_index(uint32_t word)
    {
        return (word * 2654435761u) >> (32 - kCacheBits);
    }

    DecoderState()
    {
        if (cs_open(CS_ARCH_ARM64, CS_MODE_ARM, &handle) != CS_ERR_OK) {
            handle = 0;
            return;
        }
        if (cs_option(handle, CS_OPT_DETAIL, CS_OPT_ON) != CS_ERR_OK) {
            cs_close(&handle);
            handle = 0;
            return;
        }
        insn = cs_malloc(handle);
        if (insn == nullptr) {
            cs_close(&handle);
            handle = 0;
            return;
        }
        cache = static_cast<CacheEntry *>(std::calloc(kCacheSize, sizeof(CacheEntry)));
    }

    ~DecoderState()
    {
        const char *e = std::getenv("XLT_DECODE_STATS");
        if (e != nullptr && e[0] != '\0' && e[0] != '0') {
            std::fprintf(stderr, "XTLDECODE hits=%llu misses=%llu\n",
                         (unsigned long long)cache_hits,
                         (unsigned long long)cache_misses);
            std::fflush(stderr);
        }
        if (insn != nullptr) {
            cs_free(insn, 1);
        }
        std::free(cache);
        if (handle != 0) {
            cs_close(&handle);
        }
    }

    bool ok() const
    {
        return handle != 0 && insn != nullptr;
    }
};


/* Opcodes whose decoded Immediates are absolute guest addresses computed from pc. For these
 * the cached result is valid at any pc after adding (pc - cached_pc). */
bool decode_is_pc_relative(const Insn &in)
{
    switch (in.opcode) {
    case Opcode::kB:
    case Opcode::kBCond:
    case Opcode::kBl:
    case Opcode::kCbz:
    case Opcode::kCbnz:
    case Opcode::kTbz:
    case Opcode::kTbnz:
    case Opcode::kAdr:
    case Opcode::kAdrp:
    case Opcode::kVecLdrLit:
        return true;
    case Opcode::kLdr:
    case Opcode::kLdrb:
    case Opcode::kLdrh:
    case Opcode::kLdrsb:
    case Opcode::kLdrsh:
    case Opcode::kLdrsw: {
        /* GPR PC-relative literal load (ldr x0, label): capstone reports the
         * absolute address as an Imm and there is no memory operand. */
        for (unsigned i = 0; i < in.operand_count; ++i)
            if (in.operands[i].kind == OperandKind::kMem)
                return false;
        return true;
    }
    default:
        return false;
    }
}

thread_local int g_decode_verify_bypass = 0;

bool decode_insn_equal(const Insn &a, const Insn &b)
{
    if (a.opcode != b.opcode || a.operand_count != b.operand_count ||
        a.access_width != b.access_width || a.access_count != b.access_count ||
        a.vec_op != b.vec_op || a.vec_upper != b.vec_upper || a.vec_lanes != b.vec_lanes ||
        a.vec_scalar != b.vec_scalar || a.vec_replicate != b.vec_replicate ||
        a.cond != b.cond || a.sets_flags != b.sets_flags || a.reads_flags != b.reads_flags ||
        a.writeback != b.writeback || a.post_index != b.post_index ||
        a.writeback_disp != b.writeback_disp || a.is_branch != b.is_branch ||
        a.is_call != b.is_call || a.pac_auth != b.pac_auth || a.is_return != b.is_return ||
        a.has_target != b.has_target || a.trap != b.trap ||
        a.undefined_encoding != b.undefined_encoding || a.unsupported != b.unsupported ||
        a.lse_op != b.lse_op || a.lse_order != b.lse_order || a.at_op != b.at_op)
        return false;
    for (unsigned i = 0; i < a.operand_count && i < kMaxOperands; ++i) {
        const Operand &x = a.operands[i];
        const Operand &y = b.operands[i];
        if (x.kind != y.kind || x.reg.gpr != y.reg.gpr || x.reg.width != y.reg.width ||
            x.base.gpr != y.base.gpr || x.base.width != y.base.width ||
            x.index.gpr != y.index.gpr || x.index.width != y.index.width ||
            x.vec != y.vec || x.vec_width != y.vec_width || x.vas != y.vas ||
            x.vec_index != y.vec_index || x.imm != y.imm || x.disp != y.disp ||
            x.shift != y.shift || x.shift_amount != y.shift_amount ||
            x.extend != y.extend || x.extend_amount != y.extend_amount ||
            x.sysreg != y.sysreg || x.pstate != y.pstate || x.cond != y.cond)
            return false;
    }
    return true;
}

DecoderState &decoder_state()
{
    thread_local DecoderState state;
    return state;
}

/* Map a Q/V register to its 0..31 index. Other FP/SIMD widths (B/H/S/D) and predicate registers
 * are outside the q-register subset and stay unsupported. */
int map_vec_reg(arm64_reg reg)
{
    if (reg >= ARM64_REG_Q0 && reg <= ARM64_REG_Q31) {
        return static_cast<int>(reg - ARM64_REG_Q0);
    }
    if (reg >= ARM64_REG_V0 && reg <= ARM64_REG_V31) {
        return static_cast<int>(reg - ARM64_REG_V0);
    }
    if (reg >= ARM64_REG_D0 && reg <= ARM64_REG_D31) {
        return static_cast<int>(reg - ARM64_REG_D0);
    }
    if (reg >= ARM64_REG_S0 && reg <= ARM64_REG_S31) {
        return static_cast<int>(reg - ARM64_REG_S0);
    }
    if (reg >= ARM64_REG_H0 && reg <= ARM64_REG_H31) {
        return static_cast<int>(reg - ARM64_REG_H0);
    }
    if (reg >= ARM64_REG_B0 && reg <= ARM64_REG_B31) {
        return static_cast<int>(reg - ARM64_REG_B0);
    }
    return -1;
}

unsigned map_vec_width(arm64_reg reg)
{
    if (reg >= ARM64_REG_Q0 && reg <= ARM64_REG_Q31)
        return 16;
    if (reg >= ARM64_REG_V0 && reg <= ARM64_REG_V31)
        return 16;
    if (reg >= ARM64_REG_D0 && reg <= ARM64_REG_D31)
        return 8;
    if (reg >= ARM64_REG_S0 && reg <= ARM64_REG_S31)
        return 4;
    if (reg >= ARM64_REG_H0 && reg <= ARM64_REG_H31)
        return 2;
    if (reg >= ARM64_REG_B0 && reg <= ARM64_REG_B31)
        return 1;
    return 0;
}

unsigned vec_elem_bytes(uint8_t vas)
{
    switch (vas) {
    case ARM64_VAS_8B:
    case ARM64_VAS_16B:
        return 1;
    case ARM64_VAS_4H:
    case ARM64_VAS_8H:
        return 2;
    case ARM64_VAS_2S:
    case ARM64_VAS_4S:
        return 4;
    case ARM64_VAS_1D:
    case ARM64_VAS_2D:
        return 8;
    default:
        return 0;
    }
}

unsigned vec_lanes(uint8_t vas)
{
    switch (vas) {
    case ARM64_VAS_8B: return 8;
    case ARM64_VAS_16B: return 16;
    case ARM64_VAS_4H: return 4;
    case ARM64_VAS_8H: return 8;
    case ARM64_VAS_2S: return 2;
    case ARM64_VAS_4S: return 4;
    case ARM64_VAS_1D: return 1;
    case ARM64_VAS_2D: return 2;
    case ARM64_VAS_1Q: return 1;
    default: return 0;
    }
}

/* Map capstone's arm64_reg enum onto the neutral register model. Vector and predicate registers
 * are not part of M1, so they become an invalid RegRef and the instruction is unsupported. */
RegRef map_reg(arm64_reg reg)
{
    switch (reg) {
    case ARM64_REG_SP:
        return {Gpr::kSp, 64};
    case ARM64_REG_WSP:
        return {Gpr::kSp, 32};
    case ARM64_REG_XZR:
        return {Gpr::kZr, 64};
    case ARM64_REG_WZR:
        return {Gpr::kZr, 32};

#define XLT_W_CASE(n)                                                                              \
    case ARM64_REG_W##n:                                                                           \
        return {Gpr::k##n, 32};
#define XLT_X_CASE(n)                                                                              \
    case ARM64_REG_X##n:                                                                           \
        return {Gpr::k##n, 64};
        XLT_W_CASE(0)
        XLT_W_CASE(1)
        XLT_W_CASE(2)
        XLT_W_CASE(3)
        XLT_W_CASE(4)
        XLT_W_CASE(5)
        XLT_W_CASE(6)
        XLT_W_CASE(7)
        XLT_W_CASE(8)
        XLT_W_CASE(9)
        XLT_W_CASE(10)
        XLT_W_CASE(11)
        XLT_W_CASE(12)
        XLT_W_CASE(13)
        XLT_W_CASE(14)
        XLT_W_CASE(15)
        XLT_W_CASE(16)
        XLT_W_CASE(17)
        XLT_W_CASE(18)
        XLT_W_CASE(19)
        XLT_W_CASE(20)
        XLT_W_CASE(21)
        XLT_W_CASE(22)
        XLT_W_CASE(23)
        XLT_W_CASE(24)
        XLT_W_CASE(25)
        XLT_W_CASE(26)
        XLT_W_CASE(27)
        XLT_W_CASE(28)
        XLT_W_CASE(29)
        XLT_W_CASE(30)
        XLT_X_CASE(0)
        XLT_X_CASE(1)
        XLT_X_CASE(2)
        XLT_X_CASE(3)
        XLT_X_CASE(4)
        XLT_X_CASE(5)
        XLT_X_CASE(6)
        XLT_X_CASE(7)
        XLT_X_CASE(8)
        XLT_X_CASE(9)
        XLT_X_CASE(10)
        XLT_X_CASE(11)
        XLT_X_CASE(12)
        XLT_X_CASE(13)
        XLT_X_CASE(14)
        XLT_X_CASE(15)
        XLT_X_CASE(16)
        XLT_X_CASE(17)
        XLT_X_CASE(18)
        XLT_X_CASE(19)
        XLT_X_CASE(20)
        XLT_X_CASE(21)
        XLT_X_CASE(22)
        XLT_X_CASE(23)
        XLT_X_CASE(24)
        XLT_X_CASE(25)
        XLT_X_CASE(26)
        XLT_X_CASE(27)
        XLT_X_CASE(28)
        XLT_X_CASE(29)
        XLT_X_CASE(30)
#undef XLT_W_CASE
#undef XLT_X_CASE
    default:
        return {};
    }
}

Cond map_cond(arm64_cc cc)
{
    switch (cc) {
    case ARM64_CC_EQ:
        return Cond::kEq;
    case ARM64_CC_NE:
        return Cond::kNe;
    case ARM64_CC_HS:
        return Cond::kHs;
    case ARM64_CC_LO:
        return Cond::kLo;
    case ARM64_CC_MI:
        return Cond::kMi;
    case ARM64_CC_PL:
        return Cond::kPl;
    case ARM64_CC_VS:
        return Cond::kVs;
    case ARM64_CC_VC:
        return Cond::kVc;
    case ARM64_CC_HI:
        return Cond::kHi;
    case ARM64_CC_LS:
        return Cond::kLs;
    case ARM64_CC_GE:
        return Cond::kGe;
    case ARM64_CC_LT:
        return Cond::kLt;
    case ARM64_CC_GT:
        return Cond::kGt;
    case ARM64_CC_LE:
        return Cond::kLe;
    case ARM64_CC_AL:
        return Cond::kAl;
    case ARM64_CC_NV:
        return Cond::kNv;
    default:
        return Cond::kAl;
    }
}

ShiftType map_shift(arm64_shifter shift)
{
    switch (shift) {
    case ARM64_SFT_LSL:
        return ShiftType::kLsl;
    case ARM64_SFT_LSR:
        return ShiftType::kLsr;
    case ARM64_SFT_ASR:
        return ShiftType::kAsr;
    case ARM64_SFT_ROR:
        return ShiftType::kRor;
    case ARM64_SFT_MSL:
        return ShiftType::kMsl;
    default:
        return ShiftType::kNone;
    }
}

ExtendType map_extend(arm64_extender extend)
{
    switch (extend) {
    case ARM64_EXT_UXTB:
        return ExtendType::kUxtb;
    case ARM64_EXT_UXTH:
        return ExtendType::kUxth;
    case ARM64_EXT_UXTW:
        return ExtendType::kUxtw;
    case ARM64_EXT_UXTX:
        return ExtendType::kUxtx;
    case ARM64_EXT_SXTB:
        return ExtendType::kSxtb;
    case ARM64_EXT_SXTH:
        return ExtendType::kSxth;
    case ARM64_EXT_SXTW:
        return ExtendType::kSxtw;
    case ARM64_EXT_SXTX:
        return ExtendType::kSxtx;
    default:
        return ExtendType::kNone;
    }
}

/* Copy the shift/extend annotation capstone puts on a register, immediate or memory operand.
 * Capstone reuses shift.value as the extend amount, so the neutral model keeps the two concepts
 * separate and never reports both. */
void copy_shift_extend(Operand *dst, const cs_arm64_op &src)
{
    if (src.ext != ARM64_EXT_INVALID) {
        dst->extend = map_extend(src.ext);
        dst->extend_amount = static_cast<uint8_t>(src.shift.value);
        dst->shift = ShiftType::kNone;
        dst->shift_amount = 0;
        return;
    }
    if (src.shift.type != ARM64_SFT_INVALID) {
        dst->shift = map_shift(src.shift.type);
        dst->shift_amount = static_cast<uint8_t>(src.shift.value);
    }
}

Opcode map_opcode(unsigned int id)
{
    switch (id) {
    case ARM64_INS_NOP:
        return Opcode::kNop;
    case ARM64_INS_HINT:
        /* Unallocated HINT encodings (imm7 >= 7, e.g. the Darwin kernel's
         * `hint #0x45`) are architectural no-ops.  Allocated hints keep
         * their own capstone ids (nop/yield/wfe/wfi/sev/sevl). */
        return Opcode::kNop;
    case ARM64_INS_PRFM:
    case ARM64_INS_PRFUM:
        return Opcode::kNop;
    case ARM64_INS_DUP:
        return Opcode::kDup;
    case ARM64_INS_MOVI:
        return Opcode::kVecMovi;
    case ARM64_INS_MVNI:
        return Opcode::kVecMvni;
    case ARM64_INS_CMEQ:
    case ARM64_INS_CMGE:
    case ARM64_INS_CMGT:
    case ARM64_INS_CMHI:
    case ARM64_INS_CMHS:
    case ARM64_INS_CMTST:
        return Opcode::kVecCmp;
    case ARM64_INS_CMLE:
    case ARM64_INS_CMLT:
        return Opcode::kVecCmp;
    case ARM64_INS_CNT:
        return Opcode::kVecCnt;
    case ARM64_INS_SMAX:
    case ARM64_INS_UMAX:
    case ARM64_INS_SMIN:
    case ARM64_INS_UMIN:
        return Opcode::kVecMinMax;
    case ARM64_INS_SMAXP:
    case ARM64_INS_UMAXP:
    case ARM64_INS_SMINP:
    case ARM64_INS_UMINP:
        return Opcode::kVecMinMaxP;
    case ARM64_INS_SQABS:
    case ARM64_INS_SQNEG:
        return Opcode::kVecSqUnary;
    case ARM64_INS_SABD:
    case ARM64_INS_UABD:
    case ARM64_INS_SABA:
    case ARM64_INS_UABA:
        return Opcode::kVecAbdAba;
    case ARM64_INS_ADDP:
        return Opcode::kVecAddp;
    case ARM64_INS_BSL:
        return Opcode::kVecBsl;
    case ARM64_INS_BIT:
        return Opcode::kVecBit;
    case ARM64_INS_BIF:
        return Opcode::kVecBif;
    case ARM64_INS_EXT:
        return Opcode::kVecExt;

    case ARM64_INS_SMULL:
    case ARM64_INS_UMULL:
    case ARM64_INS_SMLAL:
    case ARM64_INS_UMLAL:
    case ARM64_INS_SMLSL:
    case ARM64_INS_UMLSL:
    case ARM64_INS_SMULL2:
    case ARM64_INS_UMULL2:
    case ARM64_INS_SMLAL2:
    case ARM64_INS_UMLAL2:
    case ARM64_INS_SMLSL2:
    case ARM64_INS_UMLSL2:
    case ARM64_INS_SQDMULL:
    case ARM64_INS_SQDMULL2:
    case ARM64_INS_SQDMLAL:
    case ARM64_INS_SQDMLAL2:
    case ARM64_INS_SQDMLSL:
    case ARM64_INS_SQDMLSL2:
    case ARM64_INS_SABDL:
    case ARM64_INS_SABDL2:
    case ARM64_INS_UABDL:
    case ARM64_INS_UABDL2:
    case ARM64_INS_SABAL:
    case ARM64_INS_SABAL2:
    case ARM64_INS_UABAL:
    case ARM64_INS_UABAL2:
        return Opcode::kVecMulWide;
    case ARM64_INS_SADDL:
    case ARM64_INS_UADDL:
    case ARM64_INS_SSUBL:
    case ARM64_INS_USUBL:
    case ARM64_INS_SADDW:
    case ARM64_INS_UADDW:
    case ARM64_INS_SSUBW:
    case ARM64_INS_USUBW:
    case ARM64_INS_SADDL2:
    case ARM64_INS_UADDL2:
    case ARM64_INS_SSUBL2:
    case ARM64_INS_USUBL2:
    case ARM64_INS_SADDW2:
    case ARM64_INS_UADDW2:
    case ARM64_INS_SSUBW2:
    case ARM64_INS_USUBW2:
        return Opcode::kVecWideAddSub;
    case ARM64_INS_SSHLL:
    case ARM64_INS_USHLL:
    case ARM64_INS_SSHLL2:
    case ARM64_INS_USHLL2:
        return Opcode::kVecWidenShift;
    case ARM64_INS_XTN:
    case ARM64_INS_XTN2:
    case ARM64_INS_SQXTN:
    case ARM64_INS_SQXTN2:
    case ARM64_INS_SQXTUN:
    case ARM64_INS_SQXTUN2:
    case ARM64_INS_UQXTN:
    case ARM64_INS_UQXTN2:
        return Opcode::kVecNarrow;
    case ARM64_INS_ADDHN:
    case ARM64_INS_ADDHN2:
    case ARM64_INS_RADDHN:
    case ARM64_INS_RADDHN2:
    case ARM64_INS_SUBHN:
    case ARM64_INS_SUBHN2:
    case ARM64_INS_RSUBHN:
    case ARM64_INS_RSUBHN2:
        return Opcode::kVecAddhn;
    case ARM64_INS_SHLL:
    case ARM64_INS_SHLL2:
        return Opcode::kVecWidenShift;
    case ARM64_INS_SHL:
    case ARM64_INS_USHR:
    case ARM64_INS_SSHR:
        return Opcode::kVecShiftImm;
    case ARM64_INS_SQSHRN:
    case ARM64_INS_SQSHRN2:
    case ARM64_INS_UQSHRN:
    case ARM64_INS_UQSHRN2:
    case ARM64_INS_SQRSHRN:
    case ARM64_INS_SQRSHRN2:
    case ARM64_INS_UQRSHRN:
    case ARM64_INS_UQRSHRN2:
    case ARM64_INS_SQSHRUN:
    case ARM64_INS_SQSHRUN2:
    case ARM64_INS_SQRSHRUN:
    case ARM64_INS_SQRSHRUN2:
    case ARM64_INS_SQSHLU:
        return Opcode::kVecShiftImm;
    case ARM64_INS_SHRN:
    case ARM64_INS_SHRN2:
    case ARM64_INS_RSHRN:
    case ARM64_INS_RSHRN2:
    case ARM64_INS_SRSHR:
    case ARM64_INS_URSHR:
    case ARM64_INS_SRSRA:
    case ARM64_INS_URSRA:
    case ARM64_INS_SSRA:
    case ARM64_INS_USRA:
    case ARM64_INS_SLI:
    case ARM64_INS_SRI:
        return Opcode::kVecShiftImm;
    case ARM64_INS_USHL:
    case ARM64_INS_SSHL:
    case ARM64_INS_URSHL:
    case ARM64_INS_SRSHL:
    case ARM64_INS_UQSHL:
    case ARM64_INS_SQSHL:
    case ARM64_INS_UQRSHL:
    case ARM64_INS_SQRSHL:
        return Opcode::kVecShiftReg;
    case ARM64_INS_SQADD:
    case ARM64_INS_UQADD:
    case ARM64_INS_SQSUB:
    case ARM64_INS_UQSUB:
    case ARM64_INS_SHADD:
    case ARM64_INS_UHADD:
    case ARM64_INS_SRHADD:
    case ARM64_INS_URHADD:
    case ARM64_INS_SHSUB:
    case ARM64_INS_UHSUB:
        return Opcode::kVecSat;
    case ARM64_INS_TBL:
    case ARM64_INS_TBX:
        return Opcode::kVecTbl;
    case ARM64_INS_ZIP1:
    case ARM64_INS_ZIP2:
    case ARM64_INS_UZP1:
    case ARM64_INS_UZP2:
    case ARM64_INS_TRN1:
    case ARM64_INS_TRN2:
        return Opcode::kVecZip;
    case ARM64_INS_REV64:
        return Opcode::kRev; /* vector form is converted in the SIMD block below */
    case ARM64_INS_ADDV:
    case ARM64_INS_SMAXV:
    case ARM64_INS_UMAXV:
    case ARM64_INS_SMINV:
    case ARM64_INS_UMINV:
    case ARM64_INS_SADDLV:
    case ARM64_INS_UADDLV:
        return Opcode::kVecReduce;
    case ARM64_INS_SADALP:
    case ARM64_INS_UADALP:
    case ARM64_INS_SADDLP:
    case ARM64_INS_UADDLP:
        return Opcode::kVecAdalp;
    case ARM64_INS_LD1:
    case ARM64_INS_LD1R:
    case ARM64_INS_LD2:
    case ARM64_INS_LD2R:
    case ARM64_INS_LD3:
    case ARM64_INS_LD3R:
    case ARM64_INS_LD4:
    case ARM64_INS_LD4R:
        return Opcode::kVecLdStruct;
    case ARM64_INS_ST1:
    case ARM64_INS_ST2:
    case ARM64_INS_ST3:
    case ARM64_INS_ST4:
        return Opcode::kVecStStruct;
    /* Armv8 crypto extensions: SHA-1 and SHA-256 state update instructions.  The
     * operand shapes are unusual (Q or S state registers plus a .4S message
     * vector), so they get their own opcode and a dedicated shape check below. */
    case ARM64_INS_SHA256SU0:
    case ARM64_INS_SHA256SU1:
    case ARM64_INS_SHA256H:
    case ARM64_INS_SHA256H2:
    case ARM64_INS_SHA1C:
    case ARM64_INS_SHA1P:
    case ARM64_INS_SHA1M:
    case ARM64_INS_SHA1H:
    case ARM64_INS_SHA1SU0:
    case ARM64_INS_SHA1SU1:
    /* Armv8 crypto extensions: AES round instructions (16-byte state in Q). */
    case ARM64_INS_AESE:
    case ARM64_INS_AESD:
    case ARM64_INS_AESMC:
    case ARM64_INS_AESIMC:
        return Opcode::kVecCrypto;
    case ARM64_INS_PMULL:
    case ARM64_INS_PMULL2:
        return Opcode::kVecPmull;
    case ARM64_INS_CRC32B:
    case ARM64_INS_CRC32H:
    case ARM64_INS_CRC32W:
    case ARM64_INS_CRC32X:
    case ARM64_INS_CRC32CB:
    case ARM64_INS_CRC32CH:
    case ARM64_INS_CRC32CW:
    case ARM64_INS_CRC32CX:
        return Opcode::kCrc32;
    case ARM64_INS_MOV:
        return Opcode::kMov;
    case ARM64_INS_MOVZ:
        return Opcode::kMovz;
    case ARM64_INS_MOVN:
        return Opcode::kMovn;
    case ARM64_INS_MOVK:
        return Opcode::kMovk;

    case ARM64_INS_ADD:
        return Opcode::kAdd;
    case ARM64_INS_SUB:
        return Opcode::kSub;
    case ARM64_INS_CMP:
        return Opcode::kCmp;
    case ARM64_INS_CMN:
        return Opcode::kCmn;
    case ARM64_INS_NEG:
    case ARM64_INS_NEGS:
        return Opcode::kNeg;
    case ARM64_INS_ABS:
        return Opcode::kVecAbs;
    case ARM64_INS_ADC:
        return Opcode::kAdc;
    case ARM64_INS_SBC:
        return Opcode::kSbc;
    case ARM64_INS_MUL:
    case ARM64_INS_MLA:
    case ARM64_INS_MLS:
        return Opcode::kMul;
    case ARM64_INS_UMADDL:
    case ARM64_INS_SMADDL:
        return Opcode::kMadd;
    case ARM64_INS_UMSUBL:
    case ARM64_INS_SMSUBL:
        return Opcode::kMsub;
    case ARM64_INS_MADD:
        return Opcode::kMadd;
    case ARM64_INS_MSUB:
    case ARM64_INS_MNEG:
        return Opcode::kMsub;
    case ARM64_INS_NGC:
    case ARM64_INS_NGCS:
        return Opcode::kSbc;
    case ARM64_INS_SMULH:
        return Opcode::kSmulh;
    case ARM64_INS_UMULH:
        return Opcode::kUmulh;
    case ARM64_INS_SDIV:
        return Opcode::kSdiv;
    case ARM64_INS_UDIV:
        return Opcode::kUdiv;

    case ARM64_INS_AND:
        return Opcode::kAnd;
    case ARM64_INS_ORR:
        return Opcode::kOrr;
    case ARM64_INS_EOR:
        return Opcode::kEor;
    case ARM64_INS_ORN:
        return Opcode::kOrn;
    case ARM64_INS_BIC:
        return Opcode::kBic;
    case ARM64_INS_EON:
        return Opcode::kEon;
    case ARM64_INS_MVN:
        return Opcode::kMvn;
    case ARM64_INS_TST:
        return Opcode::kTst;

    case ARM64_INS_LSL:
        return Opcode::kLsl;
    case ARM64_INS_LSR:
        return Opcode::kLsr;
    case ARM64_INS_ASR:
        return Opcode::kAsr;
    case ARM64_INS_ROR:
        return Opcode::kRor;
    case ARM64_INS_UBFM:
    case ARM64_INS_UBFIZ:
    case ARM64_INS_UXTB:
    case ARM64_INS_UXTH:
    case ARM64_INS_UXTW:
        return Opcode::kUbfm;
    case ARM64_INS_SBFM:
    case ARM64_INS_SBFIZ:
    case ARM64_INS_SXTB:
    case ARM64_INS_SXTH:
    case ARM64_INS_SXTW:
        return Opcode::kSbfm;
    case ARM64_INS_BFM:
    case ARM64_INS_BFI:
        return Opcode::kBfm;
    case ARM64_INS_UBFX:
        return Opcode::kUbfx;
    case ARM64_INS_SBFX:
        return Opcode::kSbfx;
    case ARM64_INS_BFXIL:
        return Opcode::kBfxil;
    case ARM64_INS_EXTR:
        return Opcode::kExtr;
    case ARM64_INS_CLZ:
        return Opcode::kClz;
    case ARM64_INS_CLS:
        return Opcode::kCls;
    case ARM64_INS_RBIT:
        return Opcode::kRbit;
    case ARM64_INS_REV:
        return Opcode::kRev;
    case ARM64_INS_REV16:
        return Opcode::kRev16;
    case ARM64_INS_REV32:
        return Opcode::kRev32;

    case ARM64_INS_CSEL:
        return Opcode::kCsel;
    case ARM64_INS_CSINC:
        return Opcode::kCsinc;
    case ARM64_INS_CSINV:
        return Opcode::kCsinv;
    case ARM64_INS_CSNEG:
        return Opcode::kCsneg;
    case ARM64_INS_CSET:
        return Opcode::kCset;
    case ARM64_INS_CSETM:
        return Opcode::kCsetm;
    case ARM64_INS_CINC:
        return Opcode::kCinc;
    case ARM64_INS_CINV:
        return Opcode::kCinv;
    case ARM64_INS_CNEG:
        return Opcode::kCneg;
    case ARM64_INS_CCMP:
        return Opcode::kCcmp;
    case ARM64_INS_CCMN:
        return Opcode::kCcmn;

    case ARM64_INS_B:
        return Opcode::kB;
    case ARM64_INS_BL:
        return Opcode::kBl;
    case ARM64_INS_BR:
        return Opcode::kBr;
    case ARM64_INS_BLR:
        return Opcode::kBlr;
    case ARM64_INS_RET:
        return Opcode::kRet;
    case ARM64_INS_CBZ:
        return Opcode::kCbz;
    case ARM64_INS_CBNZ:
        return Opcode::kCbnz;
    case ARM64_INS_TBZ:
        return Opcode::kTbz;
    case ARM64_INS_FMOV:
        return Opcode::kFmov;
    case ARM64_INS_SCVTF:
        return Opcode::kScvtf;
    case ARM64_INS_UCVTF:
        return Opcode::kUcvtf;
    case ARM64_INS_FCVTZS:
    case ARM64_INS_FCVTAS:
    case ARM64_INS_FCVTMS:
    case ARM64_INS_FCVTNS:
    case ARM64_INS_FCVTPS:
        return Opcode::kFcvtzs;
    case ARM64_INS_FCVTZU:
    case ARM64_INS_FCVTAU:
    case ARM64_INS_FCVTMU:
    case ARM64_INS_FCVTNU:
    case ARM64_INS_FCVTPU:
        return Opcode::kFcvtzu;
    case ARM64_INS_FCVT:
    case ARM64_INS_FCVTN:
    case ARM64_INS_FCVTN2:
    case ARM64_INS_FCVTL:
    case ARM64_INS_FCVTL2:
        return Opcode::kFcvt;
    case ARM64_INS_FADD:
        return Opcode::kFadd;
    case ARM64_INS_FSUB:
        return Opcode::kFsub;
    case ARM64_INS_FMIN:
        return Opcode::kFmin;
    case ARM64_INS_FMAX:
        return Opcode::kFmax;
    case ARM64_INS_FMINNM:
        return Opcode::kFminnm;
    case ARM64_INS_FMAXNM:
        return Opcode::kFmaxnm;
    case ARM64_INS_FMUL:
        return Opcode::kFmul;
    case ARM64_INS_FNMUL:
        return Opcode::kFnmul;
    case ARM64_INS_FMADD:
        return Opcode::kFmadd;
    case ARM64_INS_FMSUB:
        return Opcode::kFmsub;
    case ARM64_INS_FNMADD:
        return Opcode::kFnmadd;
    case ARM64_INS_FNMSUB:
        return Opcode::kFnmsub;
    case ARM64_INS_FDIV:
        return Opcode::kFdiv;
    case ARM64_INS_FABS:
        return Opcode::kFabs;
    case ARM64_INS_FNEG:
        return Opcode::kFneg;
    case ARM64_INS_FSQRT:
        return Opcode::kFsqrt;
    case ARM64_INS_FRINTA:
        return Opcode::kFrinta;
    case ARM64_INS_FRINTN:
        return Opcode::kFrintn;
    case ARM64_INS_FRINTP:
        return Opcode::kFrintp;
    case ARM64_INS_FRINTM:
        return Opcode::kFrintm;
    case ARM64_INS_FRINTZ:
        return Opcode::kFrintz;
    case ARM64_INS_FRINTX:
        return Opcode::kFrintx;
    case ARM64_INS_FRINTI:
        return Opcode::kFrinti;
    case ARM64_INS_INS:
        return Opcode::kIns;
    case ARM64_INS_UMOV:
        return Opcode::kUmov;
    case ARM64_INS_SMOV:
        return Opcode::kSmov;

    case ARM64_INS_FCMP:
        return Opcode::kFcmp;
    case ARM64_INS_FCMPE:
        return Opcode::kFcmpe;
    case ARM64_INS_FCCMP:
        return Opcode::kFccmp;
    case ARM64_INS_FCCMPE:
        return Opcode::kFccmpe;
    case ARM64_INS_FCSEL:
        return Opcode::kFcsel;
    case ARM64_INS_TBNZ:
        return Opcode::kTbnz;
    case ARM64_INS_ADR:
        return Opcode::kAdr;
    case ARM64_INS_ADRP:
        return Opcode::kAdrp;

    case ARM64_INS_LDR:
        return Opcode::kLdr;
    case ARM64_INS_STR:
        return Opcode::kStr;
    case ARM64_INS_LDRB:
        return Opcode::kLdrb;
    case ARM64_INS_STRB:
        return Opcode::kStrb;
    case ARM64_INS_LDRH:
        return Opcode::kLdrh;
    case ARM64_INS_STRH:
        return Opcode::kStrh;
    case ARM64_INS_LDRSB:
        return Opcode::kLdrsb;
    case ARM64_INS_LDRSH:
        return Opcode::kLdrsh;
    case ARM64_INS_LDRSW:
        return Opcode::kLdrsw;
    case ARM64_INS_LDP:
    case ARM64_INS_LDNP:
        return Opcode::kLdp;
    case ARM64_INS_STP:
    case ARM64_INS_STNP:
        return Opcode::kStp;
    case ARM64_INS_LDPSW:
        return Opcode::kLdpsw;
    case ARM64_INS_LDUR:
        return Opcode::kLdur;
    case ARM64_INS_STUR:
        return Opcode::kStur;
    case ARM64_INS_LDURB:
        return Opcode::kLdurb;
    case ARM64_INS_STURB:
        return Opcode::kSturb;
    case ARM64_INS_LDURH:
        return Opcode::kLdurh;
    case ARM64_INS_STURH:
        return Opcode::kSturh;
    case ARM64_INS_LDURSB:
        return Opcode::kLdursb;
    case ARM64_INS_LDURSH:
        return Opcode::kLdursh;
    case ARM64_INS_LDURSW:
        return Opcode::kLdursw;

    case ARM64_INS_LDXR:
        return Opcode::kLdxr;
    case ARM64_INS_LDAXR:
        return Opcode::kLdaxr;
    case ARM64_INS_LDXRB:
        return Opcode::kLdxr;
    case ARM64_INS_LDAXRB:
        return Opcode::kLdaxr;
    case ARM64_INS_LDXRH:
        return Opcode::kLdxr;
    case ARM64_INS_LDAXRH:
        return Opcode::kLdaxr;
    case ARM64_INS_STXR:
        return Opcode::kStxr;
    case ARM64_INS_STLXR:
        return Opcode::kStlxr;
    case ARM64_INS_STXRB:
        return Opcode::kStxr;
    case ARM64_INS_STLXRB:
        return Opcode::kStlxr;
    case ARM64_INS_STXRH:
        return Opcode::kStxr;
    case ARM64_INS_STLXRH:
        return Opcode::kStlxr;
    case ARM64_INS_LDXP:
        return Opcode::kLdxp;
    case ARM64_INS_LDAXP:
        return Opcode::kLdaxp;
    case ARM64_INS_STXP:
        return Opcode::kStxp;
    case ARM64_INS_STLXP:
        return Opcode::kStlxp;
    case ARM64_INS_LDAR:
    case ARM64_INS_LDARB:
    case ARM64_INS_LDARH:
        return Opcode::kLdar;
    case ARM64_INS_STLR:
    case ARM64_INS_STLRB:
    case ARM64_INS_STLRH:
        return Opcode::kStlr;
    case ARM64_INS_CLREX:
        return Opcode::kClrex;

    case ARM64_INS_MRS:
        return Opcode::kMrs;
    case ARM64_INS_MSR:
        return Opcode::kMsr;
    case ARM64_INS_HLT:
        return Opcode::kHlt;
    case ARM64_INS_BRK:
        return Opcode::kBrk;
    case ARM64_INS_SVC:
        return Opcode::kSvc;
    case ARM64_INS_HVC:
        return Opcode::kHvc;
    case ARM64_INS_SMC:
        return Opcode::kSmc;
    case ARM64_INS_ERET:
        return Opcode::kEret;
    case ARM64_INS_TLBI:
        return Opcode::kTlbi;
    case ARM64_INS_DC:
        return Opcode::kDc;
    case ARM64_INS_IC:
        return Opcode::kIc;
    case ARM64_INS_AT:
        return Opcode::kAt;
    case ARM64_INS_WFE:
        return Opcode::kWfe;
    case ARM64_INS_WFI:
        return Opcode::kWfi;
    case ARM64_INS_SEV:
        return Opcode::kSev;
    case ARM64_INS_SEVL:
        return Opcode::kSevl;
    case ARM64_INS_YIELD:
        return Opcode::kYield;
    case ARM64_INS_ISB:
        return Opcode::kIsb;
    case ARM64_INS_DSB:
        return Opcode::kDsb;
    case ARM64_INS_DMB:
        return Opcode::kDmb;

    default:
        return Opcode::kUnsupported;
    }
}

bool has_cond_operand(Opcode opcode)
{
    switch (opcode) {
    case Opcode::kBCond:
    case Opcode::kCsel:
    case Opcode::kCsinc:
    case Opcode::kCsinv:
    case Opcode::kCsneg:
    case Opcode::kCset:
    case Opcode::kCsetm:
    case Opcode::kCinc:
    case Opcode::kCinv:
    case Opcode::kCneg:
    case Opcode::kCcmp:
    case Opcode::kCcmn:
    case Opcode::kFccmp:
    case Opcode::kFccmpe:
    case Opcode::kFcsel:
        return true;
    default:
        return false;
    }
}

void set_access_width(Insn *insn)
{
    if (insn->operand_count == 0) {
        return;
    }
    const Operand &dst = insn->operands[0];
    const uint8_t reg_width = dst.kind == OperandKind::kReg ? dst.reg.width : 0;

    switch (insn->opcode) {
    case Opcode::kLdr:
    case Opcode::kStr:
    case Opcode::kLdur:
    case Opcode::kStur:
        insn->access_width = static_cast<uint8_t>(reg_width / 8);
        insn->access_count = 1;
        break;
    case Opcode::kLdp:
    case Opcode::kStp:
        insn->access_width = static_cast<uint8_t>(reg_width / 8);
        insn->access_count = 2;
        break;
    case Opcode::kLdpsw:
        insn->access_width = 4;
        insn->access_count = 2;
        break;
    case Opcode::kLdrb:
    case Opcode::kStrb:
    case Opcode::kLdrsb:
    case Opcode::kLdurb:
    case Opcode::kSturb:
    case Opcode::kLdursb:
        insn->access_width = 1;
        insn->access_count = 1;
        break;
    case Opcode::kLdrh:
    case Opcode::kStrh:
    case Opcode::kLdrsh:
    case Opcode::kLdurh:
    case Opcode::kSturh:
    case Opcode::kLdursh:
        insn->access_width = 2;
        insn->access_count = 1;
        break;
    case Opcode::kLdrsw:
    case Opcode::kLdursw:
        insn->access_width = 4;
        insn->access_count = 1;
        break;
    case Opcode::kLdxr:
    case Opcode::kLdaxr:
    case Opcode::kLdar:
        insn->access_width = static_cast<uint8_t>(reg_width / 8);
        insn->access_count = 1;
        break;
    case Opcode::kStxr:
    case Opcode::kStlxr:
        insn->access_width = insn->operand_count > 1 && insn->operands[1].kind == OperandKind::kReg
                                 ? static_cast<uint8_t>(insn->operands[1].reg.width / 8)
                                 : 8;
        insn->access_count = 1;
        break;
    case Opcode::kLdxp:
    case Opcode::kLdaxp:
        insn->access_width = static_cast<uint8_t>(reg_width / 8);
        insn->access_count = 2;
        break;
    case Opcode::kStxp:
    case Opcode::kStlxp:
        insn->access_width = insn->operand_count > 1 && insn->operands[1].kind == OperandKind::kReg
                                 ? static_cast<uint8_t>(insn->operands[1].reg.width / 8)
                                 : 8;
        insn->access_count = 2;
        break;
    case Opcode::kStlr:
        insn->access_width = static_cast<uint8_t>(reg_width / 8);
        insn->access_count = 1;
        break;
    default:
        break;
    }
}

void set_control_flow(Insn *insn)
{
    switch (insn->opcode) {
    case Opcode::kB:
    case Opcode::kBCond:
    case Opcode::kBl:
    case Opcode::kCbz:
    case Opcode::kCbnz:
    case Opcode::kTbz:
    case Opcode::kTbnz:
        insn->is_branch = true;
        insn->is_call = insn->opcode == Opcode::kBl;
        for (int i = static_cast<int>(insn->operand_count) - 1; i >= 0; --i) {
            if (insn->operands[i].kind == OperandKind::kImm) {
                insn->target = insn->operands[i].imm;
                insn->has_target = true;
                break;
            }
        }
        break;
    case Opcode::kBr:
    case Opcode::kBlr:
    case Opcode::kRet:
        insn->is_branch = true;
        insn->is_call = insn->opcode == Opcode::kBlr;
        insn->is_return = insn->opcode == Opcode::kRet;
        break;
    default:
        break;
    }
}

void set_flag_usage(Insn *insn, bool capstone_update_flags)
{
    insn->sets_flags = capstone_update_flags;
    switch (insn->opcode) {
    case Opcode::kTst:
        insn->sets_flags = true;
        break;
    /* ADC/SBC/ADCS/SBCS share capstone ids and are distinguished only by
     * detail.update_flags, so they must not be forced here: forcing set the flags on
     * the non-flag spellings (ADC/SBC/NGC) and corrupted the NZCV state. */
    case Opcode::kBCond:
    case Opcode::kCsel:
    case Opcode::kCsinc:
    case Opcode::kCsinv:
    case Opcode::kCsneg:
    case Opcode::kCset:
    case Opcode::kCsetm:
    case Opcode::kCinc:
    case Opcode::kCinv:
    case Opcode::kCneg:
    case Opcode::kCcmp:
    case Opcode::kCcmn:
    case Opcode::kFccmp:
    case Opcode::kFccmpe:
    case Opcode::kFcsel:
        insn->reads_flags = true;
        break;
    case Opcode::kFjcvtzs:
        insn->sets_flags = true;
        break;
    case Opcode::kCfinv:
    case Opcode::kAxflag:
    case Opcode::kXaflag:
    case Opcode::kSetf8:
    case Opcode::kSetf16:
    case Opcode::kRmif:
        insn->reads_flags = true;
        insn->sets_flags = true;
        break;
    default:
        break;
    }
}

} // namespace

static bool decode_bitfield_alias(uint32_t word, Insn *out)
{
    unsigned sf;
    unsigned opc;
    unsigned immr;
    unsigned imms;
    unsigned lsb;
    unsigned width;
    unsigned bits;

    if ((word & 0x1f800000u) != 0x13000000u) {
        return false;
    }
    sf = word >> 31;
    opc = (word >> 29) & 0x3u;
    const unsigned nbit = (word >> 22) & 0x1u;
    /* Capstone 4.0.2 lacks table entries for several BFM/SBFM/UBFM
     * aliases (notably BFI and SXTW). Decode the underlying encoding. */
    if (opc == 3u || nbit != sf) {
        return false;
    }
    bits = sf ? 64u : 32u;
    immr = (word >> 16) & 0x3fu;
    imms = (word >> 10) & 0x3fu;
    if (!sf && (immr >= 32u || imms >= 32u)) {
        return false;
    }
    auto reg_zr = [](unsigned num, unsigned width) {
        return RegRef{num == 31u ? Gpr::kZr : static_cast<Gpr>(num), static_cast<uint8_t>(width)};
    };
    if (opc == 1u) {
        if (immr > imms) {
            lsb = (bits - immr) & (bits - 1u);
            width = imms + 1u;
            out->mnemonic = "bfi";
        } else {
            lsb = immr;
            width = imms - immr + 1u;
            out->mnemonic = "bfxil";
            out->opcode = Opcode::kBfxil;
            out->operand_count = 4;
            out->operands[0].kind = OperandKind::kReg;
            out->operands[0].reg = reg_zr((word >> 0) & 0x1fu, bits);
            out->operands[1].kind = OperandKind::kReg;
            out->operands[1].reg = reg_zr((word >> 5) & 0x1fu, bits);
            out->operands[2].kind = OperandKind::kImm;
            out->operands[2].imm = lsb;
            out->operands[3].kind = OperandKind::kImm;
            out->operands[3].imm = width;
            return true;
        }
        out->opcode = Opcode::kBfm;
    } else if (opc == 2u) {
        /* UBFM: LSL #n has immr + imms == bits-1; leave it to Capstone so
         * kLsl keeps its shift operand. UBFIZ has immr > imms (rotate form)
         * or immr == 0 with imms < bits-1; other forms are extracts and are
         * decoded correctly by Capstone. */
        if (immr == 0u && imms == bits - 1u)
            return false;
        if (immr > imms) {
            lsb = (bits - immr) & (bits - 1u);
            width = imms + 1u;
        } else if (immr == 0u) {
            lsb = 0;
            width = imms + 1u;
        } else {
            return false;
        }
        out->opcode = Opcode::kUbfm;
        out->mnemonic = "ubfm";
        out->bitfield_insert = true;
    } else {
        /* SBFM: ASR #n has immr > 0 and imms == bits-1; leave it to
         * Capstone. SXT{B,H,W} have immr == 0; SBFIZ has immr > imms. */
        if (immr > 0u && imms == bits - 1u)
            return false;
        if (immr == 0u) {
            lsb = 0;
            width = imms + 1u;
        } else if (immr > imms) {
            lsb = (bits - immr) & (bits - 1u);
            width = imms + 1u;
        } else {
            return false;
        }
        out->opcode = Opcode::kSbfm;
        out->mnemonic = "sbfm";
        out->bitfield_insert = true;
    }
    out->operand_count = 4;
    out->operands[0].kind = OperandKind::kReg;
    out->operands[0].reg = reg_zr((word >> 0) & 0x1fu, bits);
    out->operands[1].kind = OperandKind::kReg;
    out->operands[1].reg = reg_zr(
        (word >> 5) & 0x1fu, bits == 64u && sf && immr == 0u && imms == 31u ? 32u : bits);
    out->operands[2].kind = OperandKind::kImm;
    out->operands[2].imm = lsb;
    out->operands[3].kind = OperandKind::kImm;
    out->operands[3].imm = width;
    return true;
}

namespace {

const char *lse_rmw_name(unsigned op, bool store)
{
    static const char *ld[] = {"ldadd", "ldclr", "ldeor", "ldset",
                               "ldsmax", "ldsmin", "ldumax", "ldumin"};
    static const char *st[] = {"stadd", "stclr", "steor", "stset",
                               "stsmax", "stsmin", "stumax", "stumin"};
    if (op < 8)
        return store ? st[op] : ld[op];
    return "swp";
}

/* ARMv8.1 LSE atomics. Capstone 4.0.2 has no decoder for this class, so the
 * instruction word is decoded directly here. Two encodings are supported:
 *
 *   size 111000 A R 1 Rs opc 00 Rn Rt   ldadd/ldclr/ldeor/ldset/ldsmax/ldsmin/
 *                                       ldumax/ldumin (opc 0..7), swp (opc 8)
 *   size 001000 1 A Rs 11111 L 1 Rn Rt  cas/casa/casl/casal
 *
 * A is the acquire bit, R/L the release bit. The byte/halfword/word/dword
 * variants share the size field (00/01/10/11). */
bool decode_lse(uint32_t word, Insn *out)
{
    const unsigned size_code = word >> 30;
    const unsigned size = 1u << size_code;
    const unsigned class_bits = word & 0x3f000000u;
    if (class_bits == 0x38000000u) {
        /* LDADD/SWP family. */
        if (((word >> 21) & 1u) == 0 || ((word >> 10) & 3u) != 0)
            return false;
        const unsigned opc = (word >> 12) & 0xfu;
        if (opc > 8)
            return false;
        const unsigned rs = (word >> 16) & 0x1fu;
        const unsigned rn = (word >> 5) & 0x1fu;
        const unsigned rt = word & 0x1fu;
        const bool acquire = ((word >> 23) & 1u) != 0;
        const bool release = ((word >> 22) & 1u) != 0;
        out->opcode = Opcode::kLseAt;
        out->lse_op = opc;
        out->lse_order = acquire ? (release ? 3u : 1u) : (release ? 2u : 0u);
        out->access_width = static_cast<uint8_t>(size);
        out->access_count = 1;
        out->operand_count = 3;
        out->operands[0].kind = OperandKind::kReg;
        out->operands[0].reg = RegRef{static_cast<Gpr>(rs == 31 ? 32 : rs),
                                      static_cast<uint8_t>(size == 8 ? 64 : 32)};
        out->operands[1].kind = OperandKind::kMem;
        out->operands[1].base = RegRef{static_cast<Gpr>(rn), 64};
        out->operands[2].kind = OperandKind::kReg;
        out->operands[2].reg = RegRef{static_cast<Gpr>(rt == 31 ? 32 : rt),
                                      static_cast<uint8_t>(size == 8 ? 64 : 32)};
        out->mnemonic = lse_rmw_name(opc, rt == 31 && opc < 8);
        return true;
    }
    if (class_bits == 0x08000000u && ((word >> 23) & 1u) == 0) {
        /* CASP family (128-bit pair CAS): class 001000, bit 23 clear.  The
         * compare pair starts at Rs (bits 20-16), the store pair at Rt
         * (bits 4-0), the base at Rn (bits 9-5); all pairs are even and the
         * halves are consecutive.  QEMU rejects odd pairs as unallocated. */
        if (((word >> 21) & 1u) == 0 || ((word >> 10) & 0x1fu) != 0x1fu)
            return false;
        /* bit 30 selects the element size: 0 = 32-bit pair, 1 = 64-bit pair. */
        const unsigned size = ((word >> 30) & 1u) ? 8u : 4u;
        const unsigned rs = (word >> 16) & 0x1fu;
        const unsigned rt = word & 0x1fu;
        const unsigned rn = (word >> 5) & 0x1fu;
        if (((rs | rt) & 1u) != 0 || rs >= 31 || rt >= 31)
            return false;
        const bool acquire = ((word >> 22) & 1u) != 0;
        const bool release = ((word >> 15) & 1u) != 0;
        const unsigned ord = (acquire ? 1u : 0u) | (release ? 2u : 0u);
        static const char *casp_names[] = {"casp", "caspa", "caspl", "caspal"};
        out->opcode = Opcode::kLseCasP;
        out->mnemonic = casp_names[ord];
        out->lse_order = ord;
        out->access_width = static_cast<uint8_t>(size);
        out->access_count = 2;
        const uint8_t rwidth = static_cast<uint8_t>(size == 8 ? 64 : 32);
        out->operand_count = 5;
        out->operands[0].kind = OperandKind::kReg;
        out->operands[0].reg = RegRef{static_cast<Gpr>(rs), rwidth};
        out->operands[1].kind = OperandKind::kReg;
        out->operands[1].reg = RegRef{static_cast<Gpr>(rs + 1), rwidth};
        out->operands[2].kind = OperandKind::kReg;
        out->operands[2].reg = RegRef{static_cast<Gpr>(rt), rwidth};
        out->operands[3].kind = OperandKind::kReg;
        out->operands[3].reg = RegRef{static_cast<Gpr>(rt + 1), rwidth};
        out->operands[4].kind = OperandKind::kMem;
        out->operands[4].base = RegRef{static_cast<Gpr>(rn), 64};
        return true;
    }
    if (class_bits == 0x08000000u) {
        /* CAS family: bit 23 is 1 (the CASP class has it clear). */
        if (((word >> 23) & 1u) == 0 || ((word >> 21) & 1u) == 0 ||
            ((word >> 10) & 0x1fu) != 0x1fu)
            return false;
        const unsigned rs = (word >> 16) & 0x1fu;
        const unsigned rn = (word >> 5) & 0x1fu;
        const unsigned rt = word & 0x1fu;
        const bool acquire = ((word >> 22) & 1u) != 0;
        const bool release = ((word >> 15) & 1u) != 0;
        static const char *cas_b[] = {"casb", "casab", "caslb", "casalb"};
        static const char *cas_h[] = {"cash", "casah", "caslh", "casalh"};
        static const char *cas_w[] = {"cas", "casa", "casl", "casal"};
        static const char *cas_x[] = {"cas", "casa", "casl", "casal"};
        const unsigned ord = (acquire ? 1u : 0u) | (release ? 2u : 0u);
        if (size_code == 0)
            out->mnemonic = cas_b[ord];
        else if (size_code == 1)
            out->mnemonic = cas_h[ord];
        else if (size_code == 2)
            out->mnemonic = cas_w[ord];
        else
            out->mnemonic = cas_x[ord];
        out->opcode = Opcode::kLseCas;
        out->lse_order = ord;
        out->access_width = static_cast<uint8_t>(size);
        out->access_count = 1;
        out->operand_count = 3;
        out->operands[0].kind = OperandKind::kReg;
        out->operands[0].reg = RegRef{static_cast<Gpr>(rs == 31 ? 32 : rs),
                                      static_cast<uint8_t>(size == 8 ? 64 : 32)};
        out->operands[1].kind = OperandKind::kReg;
        out->operands[1].reg = RegRef{static_cast<Gpr>(rt == 31 ? 32 : rt),
                                      static_cast<uint8_t>(size == 8 ? 64 : 32)};
        out->operands[2].kind = OperandKind::kMem;
        out->operands[2].base = RegRef{static_cast<Gpr>(rn), 64};
        return true;
    }
    return false;
}

/* Capstone 4.0.2 knows neither FMINNM/FMAXNM (scalar and vector) nor the
 * vector FMIN/FMAX forms; decode them from the encoding.  Scalar 2-source FP
 * is 000 11110 type 1 Rm opcode 10 Rn Rd with opcode 4..7 = FMAX/FMIN/
 * FMAXNM/FMINNM (bit23 == 0, i.e. S or D only; FP16 is left unsupported).
 * Vector forms are the Advanced SIMD three-same group, where the FP operation
 * is fpopcode = bits 15-11 | bit23 << 5 (bit 29 stays 0, bit 21 and bit 10 are
 * one). */
bool decode_fp_minmax_nm(uint32_t word, Insn *out)
{
    if ((word & 0xdfa00c00u) == 0x1e200800u) {
        const unsigned opc = (word >> 12) & 0xfu;
        if (opc < 4 || opc > 7)
            return false;
        const bool dbl = ((word >> 22) & 1u) != 0;
        const unsigned rd = word & 0x1fu;
        const unsigned rn = (word >> 5) & 0x1fu;
        const unsigned rm = (word >> 16) & 0x1fu;
        out->opcode = opc == 4   ? Opcode::kFmax
                      : opc == 5 ? Opcode::kFmin
                      : opc == 6 ? Opcode::kFmaxnm
                                 : Opcode::kFminnm;
        out->mnemonic = opcode_name(out->opcode);
        out->operand_count = 3;
        for (int i = 0; i < 3; ++i) {
            out->operands[i].kind = OperandKind::kVec;
            out->operands[i].vec_width = static_cast<uint8_t>(dbl ? 8 : 4);
            out->operands[i].vec_index = -1;
        }
        out->operands[0].vec = static_cast<uint8_t>(rd);
        out->operands[1].vec = static_cast<uint8_t>(rn);
        out->operands[2].vec = static_cast<uint8_t>(rm);
        out->access_width = static_cast<uint8_t>(dbl ? 8 : 4);
        out->access_count = 1;
        out->unsupported = false;
        return true;
    }
    if ((word & 0xbf200400u) == 0x0e200400u) {
        const unsigned fpopcode = ((word >> 11) & 0x1fu) | (((word >> 23) & 1u) << 5);
        const unsigned op = fpopcode == 0x3eu   ? 0u /* fmin */
                            : fpopcode == 0x1eu ? 1u /* fmax */
                            : fpopcode == 0x38u ? 2u /* fminnm */
                            : fpopcode == 0x18u ? 3u /* fmaxnm */
                                                : 9u;
        if (op > 3)
            return false;
        const unsigned q = (word >> 30) & 1u;
        const bool dbl = ((word >> 22) & 1u) != 0;
        if (dbl && q == 0)
            return false;
        const unsigned eb = dbl ? 8u : 4u;
        const unsigned lanes = (q ? 16u : 8u) / eb;
        const unsigned rd = word & 0x1fu;
        const unsigned rn = (word >> 5) & 0x1fu;
        const unsigned rm = (word >> 16) & 0x1fu;
        out->opcode = Opcode::kVecFpMinMax;
        out->vec_op = op;
        out->mnemonic = opcode_name(out->opcode);
        out->operand_count = 3;
        for (int i = 0; i < 3; ++i) {
            out->operands[i].kind = OperandKind::kVec;
            out->operands[i].vec_width = static_cast<uint8_t>(q ? 16 : 8);
            out->operands[i].vec_index = -1;
        }
        out->operands[0].vec = static_cast<uint8_t>(rd);
        out->operands[1].vec = static_cast<uint8_t>(rn);
        out->operands[2].vec = static_cast<uint8_t>(rm);
        out->access_width = static_cast<uint8_t>(eb);
        out->access_count = static_cast<uint8_t>(lanes);
        out->unsupported = false;
        return true;
    }
    return false;
}

} // namespace

namespace {

/* Byte layout of a SIMD multi-structure load/store, derived from the instruction word.
 * Capstone does not expose the lane index or the replicate flag in 4.0.2, so the shape is
 * decoded from the encoding directly (see ARM C4.3 "Advanced SIMD load/store multiple
 * structures" and "single structure"). */
struct StructShape {
    unsigned structure = 0;
    unsigned elem_bytes = 0;
    unsigned lanes = 0;
    int lane_index = -1;
    bool replicate = false;
    bool valid = false;
};

StructShape decode_struct_shape(uint32_t word, unsigned structure, bool lane_form,
                                bool replicate)
{
    StructShape sh;
    const unsigned q = (word >> 30) & 1u;
    if (lane_form) {
        /* Lane forms: bits 15-13 select the element-size class and the odd/even structure
         * pair; bit 21 selects the even structure (ld2/ld4). The lane index lives in bits
         * 12-10 (and Q carries the top lane bit). */
        const unsigned opc = (word >> 13) & 0x7u;
        const unsigned kind = opc >> 1;
        sh.structure = 1u + 2u * (opc & 1u) + ((word >> 21) & 1u);
        switch (kind) {
        case 0: /* 8-bit lanes */
            sh.elem_bytes = 1;
            sh.lanes = q ? 16u : 8u;
            sh.lane_index = static_cast<int>((q << 3) | ((word >> 10) & 7u));
            break;
        case 1: /* 16-bit lanes */
            sh.elem_bytes = 2;
            sh.lanes = q ? 8u : 4u;
            sh.lane_index = static_cast<int>((q << 2) | ((word >> 11) & 3u));
            break;
        default: { /* 32-bit or 64-bit lanes */
            const bool dbl = ((word >> 10) & 3u) == 1u;
            sh.elem_bytes = dbl ? 8u : 4u;
            sh.lanes = (q ? 16u : 8u) / sh.elem_bytes;
            sh.lane_index = dbl ? static_cast<int>(q)
                                : static_cast<int>((q << 1) | ((word >> 12) & 1u));
            break;
        }
        }
        sh.valid = sh.structure == structure && sh.lane_index >= 0 &&
                   static_cast<unsigned>(sh.lane_index) < sh.lanes;
        return sh;
    }
    /* Non-lane forms (multiple structures, replicates and the plain concatenated LD1/ST1
     * forms) encode the element size in bits 11-10 and Q in bit 30. */
    sh.structure = structure;
    sh.elem_bytes = 1u << ((word >> 10) & 3u);
    sh.lanes = (q ? 16u : 8u) / sh.elem_bytes;
    sh.replicate = replicate;
    sh.valid = sh.lanes != 0 && sh.lanes * sh.elem_bytes <= 16;
    return sh;
}

const char *struct_mnemonic(unsigned id)
{
    switch (id) {
    case ARM64_INS_LD1: return "ld1";
    case ARM64_INS_LD1R: return "ld1r";
    case ARM64_INS_LD2: return "ld2";
    case ARM64_INS_LD2R: return "ld2r";
    case ARM64_INS_LD3: return "ld3";
    case ARM64_INS_LD3R: return "ld3r";
    case ARM64_INS_LD4: return "ld4";
    case ARM64_INS_LD4R: return "ld4r";
    case ARM64_INS_ST1: return "st1";
    case ARM64_INS_ST2: return "st2";
    case ARM64_INS_ST3: return "st3";
    case ARM64_INS_ST4: return "st4";
    default: return "ldst";
    }
}

unsigned struct_count(unsigned id)
{
    switch (id) {
    case ARM64_INS_LD2:
    case ARM64_INS_LD2R:
    case ARM64_INS_ST2: return 2;
    case ARM64_INS_LD3:
    case ARM64_INS_LD3R:
    case ARM64_INS_ST3: return 3;
    case ARM64_INS_LD4:
    case ARM64_INS_LD4R:
    case ARM64_INS_ST4: return 4;
    default: return 1;
    }
}

const char *zip_mnemonic(unsigned id)
{
    switch (id) {
    case ARM64_INS_ZIP1: return "zip1";
    case ARM64_INS_ZIP2: return "zip2";
    case ARM64_INS_UZP1: return "uzp1";
    case ARM64_INS_UZP2: return "uzp2";
    case ARM64_INS_TRN1: return "trn1";
    case ARM64_INS_TRN2: return "trn2";
    case ARM64_INS_REV16: return "rev16";
    case ARM64_INS_REV32: return "rev32";
    case ARM64_INS_REV64: return "rev64";
    default: return "vperm";
    }
}

const char *reduce_mnemonic(unsigned id)
{
    switch (id) {
    case ARM64_INS_ADDV: return "addv";
    case ARM64_INS_SMAXV: return "smaxv";
    case ARM64_INS_UMAXV: return "umaxv";
    case ARM64_INS_SMINV: return "sminv";
    case ARM64_INS_UMINV: return "uminv";
    case ARM64_INS_SADDLV: return "saddlv";
    case ARM64_INS_UADDLV: return "uaddlv";
    default: return "vreduce";
    }
}

} // namespace

namespace {

/* VFPExpandImm from the ARM ARM (used by FMOV (vector, immediate)). */
uint64_t vfp_expand_imm_bits(unsigned size, unsigned imm8)
{
    if (size == 64) {
        uint64_t imm = ((imm8 >> 7) & 1u ? 0x8000ull : 0ull) |
                       ((imm8 >> 6) & 1u ? 0x3fc0ull : 0x4000ull) |
                       (imm8 & 0x3full);
        return imm << 48;
    }
    if (size == 32) {
        uint64_t imm = ((imm8 >> 7) & 1u ? 0x8000ull : 0ull) |
                       ((imm8 >> 6) & 1u ? 0x3e00ull : 0x4000ull) |
                       ((uint64_t)(imm8 & 0x3fu) << 3);
        return imm << 16;
    }
    return ((imm8 >> 7) & 1u ? 0x8000ull : 0ull) |
           ((imm8 >> 6) & 1u ? 0x3000ull : 0x4000ull) |
           ((uint64_t)(imm8 & 0x3fu) << 6);
}

/* AdvSIMD modified-immediate class (MOVI/MVNI/ORR/BIC/FMOV vector, ARM ARM
 * C7.2).  Capstone 4.0.2 either mislabels the odd-cmode encodings or gives an
 * operand layout that is not usable here, so the whole class is decoded from the
 * raw word: 0 Q op 0 1 1 1 1 0 0 0 0 0 abc cmode o2 1 defgh Rd.  The returned
 * immediate is the fully expanded 64-bit element pattern. */
bool decode_vec_imm(uint32_t word, Insn *out)
{
    if ((word & 0x80000000u) != 0)
        return false;
    if (((word >> 19) & 0x3ffu) != 0x1e0u || ((word >> 10) & 1u) != 1u)
        return false;

    const unsigned q = (word >> 30) & 1u;
    const unsigned op = (word >> 29) & 1u;
    const unsigned cmode = (word >> 12) & 0xfu;
    const unsigned o2 = (word >> 11) & 1u;
    const unsigned imm8 = ((word >> 5) & 0x1fu) | (((word >> 16) & 7u) << 5);
    const unsigned rd = word & 0x1fu;

    auto set_vec = [&](unsigned eb, unsigned lanes) {
        Operand &v = out->operands[0];
        v = Operand{};
        v.kind = OperandKind::kVec;
        v.vec = rd;
        v.vec_width = 16;
        v.vec_index = 0;
        if (eb == 1)
            v.vas = lanes == 8 ? ARM64_VAS_8B : ARM64_VAS_16B;
        else if (eb == 2)
            v.vas = lanes == 4 ? ARM64_VAS_4H : ARM64_VAS_8H;
        else if (eb == 4)
            v.vas = lanes == 2 ? ARM64_VAS_2S : ARM64_VAS_4S;
        else
            v.vas = lanes == 1 ? ARM64_VAS_1D : ARM64_VAS_2D;
        out->operands[1] = Operand{};
        out->operands[1].kind = OperandKind::kImm;
        out->operand_count = 2;
        out->access_width = static_cast<uint8_t>(eb);
        out->access_count = lanes;
    };
    auto unsupported = [&]() {
        out->opcode = Opcode::kUnsupported;
        out->unsupported = true;
        out->mnemonic = "unsupported";
        out->operand_count = 0;
        return true;
    };

    if (o2 != 0) {
        /* FMOV (vector, immediate), half precision. */
        if (cmode != 15 || op != 0)
            return unsupported();
        set_vec(2, q ? 8u : 4u);
        out->opcode = Opcode::kVecFmovImm;
        out->mnemonic = "fmov";
        out->operands[1].imm = vfp_expand_imm_bits(16, imm8);
        return true;
    }
    if (cmode == 15) {
        if (op == 0) {
            set_vec(4, q ? 4u : 2u);
            out->operands[1].imm = vfp_expand_imm_bits(32, imm8);
        } else {
            /* The D-register form of FMOV (immediate) uses the scalar
             * encoding, not this class. */
            if (!q)
                return unsupported();
            set_vec(8, 2);
            out->operands[1].imm = vfp_expand_imm_bits(64, imm8);
        }
        out->opcode = Opcode::kVecFmovImm;
        out->mnemonic = "fmov";
        return true;
    }
    if (cmode == 14) {
        if (op) {
            /* 64-bit expanded immediate: one 0xff/0x00 byte per set bit. */
            uint64_t imm = 0;
            for (unsigned n = 0; n < 8; ++n) {
                if (imm8 & (1u << n))
                    imm |= 0xffull << (n * 8);
            }
            set_vec(8, q ? 2u : 1u);
            out->operands[1].imm = imm;
        } else {
            /* 8-bit lane form: imm8 replicated into every byte. */
            set_vec(1, q ? 16u : 8u);
            out->operands[1].imm = imm8 * 0x01010101ull;
        }
        out->opcode = Opcode::kVecMovi;
        out->mnemonic = "movi";
        return true;
    }

    const bool logic = ((cmode & 0x9u) == 0x1u) || ((cmode & 0xdu) == 0x9u);
    if (logic) {
        /* ORR/BIC (vector, immediate): two operands, destination is also the
         * source.  16-bit lanes use cmode 10x1, 32-bit lanes use 0xx1. */
        unsigned eb = 4;
        unsigned lanes = q ? 4u : 2u;
        unsigned shift = (cmode >> 1) * 8u;
        if (cmode >= 8) {
            eb = 2;
            lanes = q ? 8u : 4u;
            shift = ((cmode >> 1) & 1u) * 8u;
        }
        set_vec(eb, lanes);
        out->opcode = op ? Opcode::kVecBicImm : Opcode::kVecOrrImm;
        out->mnemonic = op ? "bic" : "orr";
        out->operands[1].imm = imm8;
        out->operands[1].shift_amount = static_cast<uint8_t>(shift);
        return true;
    }

    /* MOVI/MVNI.  MVNI exists for the 32-bit encodings (cmode 0/2/4/6) and the
     * 16-bit ones (cmode 8/10); the assembler accepts both, and so does the guest. */
    uint32_t v = imm8;
    switch (cmode) {
    case 2:
    case 3: v <<= 8; break;
    case 4:
    case 5: v <<= 16; break;
    case 6:
    case 7: v <<= 24; break;
    case 8:
    case 9: v |= v << 16; break;
    case 10:
    case 11: v = (v << 8) | (v << 24); break;
    case 12: v = (v << 8) | 0xffu; break;
    case 13: v = (v << 16) | 0xffffu; break;
    default: break;
    }
    if (op)
        v = ~v;
    const bool half = (cmode == 8 || cmode == 10);
    set_vec(half ? 2u : 4u, half ? (q ? 8u : 4u) : (q ? 4u : 2u));
    out->operands[1].imm = v;
    out->opcode = op ? Opcode::kVecMvni : Opcode::kVecMovi;
    out->mnemonic = op ? "mvni" : "movi";
    return true;
}

} // namespace

/* AT address-translation selector from the SYS encoding (op1, CRn=7, CRm=8, op2).
 * Encodings verified against clang/llvm-objdump for all non-PAN variants. */
/* Fast native AArch64 bit-decoder for the dominant instruction classes (~80% of iOS code),
 * bypassing both Capstone and the per-thread decode cache.  Every emitted Insn must match
 * Capstone's decoded representation field-for-field (verified by XLT_DECODE_VERIFY=1). */
static bool fast_decode_aarch64(uint64_t pc, uint32_t word, Insn *out)
{
    auto mk_reg_zr = [](unsigned n, unsigned w) -> Operand {
        Operand op;
        op.kind = OperandKind::kReg;
        op.reg.gpr = (n == 31u) ? Gpr::kZr : static_cast<Gpr>(n);
        op.reg.width = static_cast<uint8_t>(w);
        return op;
    };
    auto mk_reg_sp = [](unsigned n, unsigned w) -> Operand {
        Operand op;
        op.kind = OperandKind::kReg;
        op.reg.gpr = (n == 31u) ? Gpr::kSp : static_cast<Gpr>(n);
        op.reg.width = static_cast<uint8_t>(w);
        return op;
    };
    auto mk_imm = [](uint64_t imm) -> Operand {
        Operand op;
        op.kind = OperandKind::kImm;
        op.imm = imm;
        return op;
    };
    auto mk_mem = [](unsigned base, int64_t disp) -> Operand {
        Operand op;
        op.kind = OperandKind::kMem;
        op.base.gpr = (base == 31u) ? Gpr::kSp : static_cast<Gpr>(base);
        op.base.width = 64;
        op.disp = disp;
        return op;
    };
    auto sext = [](uint32_t v, unsigned bits) -> int64_t {
        const unsigned sh = 64u - bits;
        return static_cast<int64_t>(static_cast<uint64_t>(v) << sh) >> sh;
    };

    /* 1. NOP */
    if (word == 0xd503201fu) {
        out->opcode = Opcode::kNop;
        out->mnemonic = "nop";
        out->operand_count = 0;
        return true;
    }

    /* 2. B / BL */
    if ((word & 0x7c000000u) == 0x14000000u) {
        const bool is_bl = (word >> 31) != 0;
        const int64_t off = sext(word & 0x03ffffffu, 26) * 4;
        const uint64_t tgt = pc + static_cast<uint64_t>(off);
        out->opcode = is_bl ? Opcode::kBl : Opcode::kB;
        out->mnemonic = is_bl ? "bl" : "b";
        out->operand_count = 1;
        out->operands[0] = mk_imm(tgt);
        out->is_branch = true;
        out->is_call = is_bl;
        out->has_target = true;
        out->target = tgt;
        return true;
    }

    /* 3. B.cond (excluding c==15 NV) */
    if ((word & 0xff000010u) == 0x54000000u) {
        const unsigned c = word & 0xfu;
        if (c == 15u)
            return false;
        const int64_t off = sext((word >> 5) & 0x7ffffu, 19) * 4;
        const uint64_t tgt = pc + static_cast<uint64_t>(off);
        out->opcode = Opcode::kBCond;
        out->mnemonic = "b.cond";
        out->cond = static_cast<Cond>(c);
        out->operand_count = 2;
        out->operands[0] = mk_imm(tgt);
        out->operands[1].kind = OperandKind::kCond;
        out->operands[1].cond = static_cast<Cond>(c);
        out->is_branch = true;
        out->reads_flags = true;
        out->has_target = true;
        out->target = tgt;
        return true;
    }

    /* 4. CBZ / CBNZ */
    if ((word & 0x7e000000u) == 0x34000000u) {
        const unsigned sf = word >> 31;
        const bool nz = ((word >> 24) & 1u) != 0;
        const int64_t off = sext((word >> 5) & 0x7ffffu, 19) * 4;
        const uint64_t tgt = pc + static_cast<uint64_t>(off);
        out->opcode = nz ? Opcode::kCbnz : Opcode::kCbz;
        out->mnemonic = nz ? "cbnz" : "cbz";
        out->operand_count = 2;
        out->operands[0] = mk_reg_zr(word & 0x1fu, sf ? 64u : 32u);
        out->operands[1] = mk_imm(tgt);
        out->is_branch = true;
        out->has_target = true;
        out->target = tgt;
        return true;
    }

    /* 5. TBZ / TBNZ */
    if ((word & 0x7e000000u) == 0x36000000u) {
        const unsigned b5 = word >> 31;
        const bool nz = ((word >> 24) & 1u) != 0;
        const unsigned bit = (b5 << 5) | ((word >> 19) & 0x1fu);
        const int64_t off = sext((word >> 5) & 0x3fffu, 14) * 4;
        const uint64_t tgt = pc + static_cast<uint64_t>(off);
        out->opcode = nz ? Opcode::kTbnz : Opcode::kTbz;
        out->mnemonic = nz ? "tbnz" : "tbz";
        out->operand_count = 3;
        out->operands[0] = mk_reg_zr(word & 0x1fu, b5 ? 64u : 32u);
        out->operands[1] = mk_imm(bit);
        out->operands[2] = mk_imm(tgt);
        out->is_branch = true;
        out->has_target = true;
        out->target = tgt;
        return true;
    }

    /* 6. BR / BLR / RET (non-PAC) */
    if ((word & 0xff9ffc1fu) == 0xd61f0000u) {
        const unsigned opc = (word >> 21) & 3u;
        const unsigned rn = (word >> 5) & 0x1fu;
        if (opc == 0u) {
            out->opcode = Opcode::kBr;
            out->mnemonic = "br";
            out->operand_count = 1;
            out->operands[0] = mk_reg_zr(rn, 64u);
            out->is_branch = true;
            return true;
        }
        if (opc == 1u) {
            out->opcode = Opcode::kBlr;
            out->mnemonic = "blr";
            out->operand_count = 1;
            out->operands[0] = mk_reg_zr(rn, 64u);
            out->is_branch = true;
            out->is_call = true;
            return true;
        }
        if (opc == 2u) {
            out->opcode = Opcode::kRet;
            out->mnemonic = "ret";
            out->is_branch = true;
            out->is_return = true;
            if (rn == 30u) {
                out->operand_count = 0;
            } else {
                out->operand_count = 1;
                out->operands[0] = mk_reg_zr(rn, 64u);
            }
            return true;
        }
        return false;
    }

    /* 7. ADR / ADRP */
    if ((word & 0x1f000000u) == 0x10000000u) {
        const bool is_adrp = (word >> 31) != 0;
        const uint32_t imm21_u = (((word >> 5) & 0x7ffffu) << 2) | ((word >> 29) & 3u);
        const int64_t imm21 = sext(imm21_u, 21);
        const uint64_t val = is_adrp
            ? ((pc & ~0xfffULL) + (static_cast<uint64_t>(imm21) << 12))
            : (pc + static_cast<uint64_t>(imm21));
        out->opcode = is_adrp ? Opcode::kAdrp : Opcode::kAdr;
        out->mnemonic = is_adrp ? "adrp" : "adr";
        out->operand_count = 2;
        out->operands[0] = mk_reg_zr(word & 0x1fu, 64u);
        out->operands[1] = mk_imm(val);
        return true;
    }

    /* 8. ADD / ADDS / SUB / SUBS (immediate) */
    if ((word & 0x1f800000u) == 0x11000000u) {
        const unsigned sh = (word >> 22) & 3u;
        if (sh > 1u)
            return false;
        const unsigned sf = word >> 31;
        const bool is_sub = ((word >> 30) & 1u) != 0;
        const bool set_fl = ((word >> 29) & 1u) != 0;
        const unsigned imm12 = (word >> 10) & 0xfffu;
        const unsigned rn = (word >> 5) & 0x1fu;
        const unsigned rd = word & 0x1fu;
        const unsigned w = sf ? 64u : 32u;
        if (set_fl && rd == 31u) {
            out->opcode = is_sub ? Opcode::kCmp : Opcode::kCmn;
            out->mnemonic = is_sub ? "cmp" : "cmn";
            out->sets_flags = true;
            out->operand_count = 2;
            out->operands[0] = mk_reg_sp(rn, w);
            out->operands[1] = mk_imm(imm12);
            if (sh == 1u) {
                out->operands[1].shift = ShiftType::kLsl;
                out->operands[1].shift_amount = 12;
            }
            return true;
        }
        if (!set_fl && !is_sub && sh == 0u && imm12 == 0u && (rd == 31u || rn == 31u)) {
            out->opcode = Opcode::kMov;
            out->mnemonic = "mov";
            out->operand_count = 2;
            out->operands[0] = mk_reg_sp(rd, w);
            out->operands[1] = mk_reg_sp(rn, w);
            return true;
        }
        out->opcode = is_sub ? Opcode::kSub : Opcode::kAdd;
        out->mnemonic = is_sub ? "sub" : "add";
        out->sets_flags = set_fl;
        out->operand_count = 3;
        out->operands[0] = set_fl ? mk_reg_zr(rd, w) : mk_reg_sp(rd, w);
        out->operands[1] = mk_reg_sp(rn, w);
        out->operands[2] = mk_imm(imm12);
        if (sh == 1u) {
            out->operands[2].shift = ShiftType::kLsl;
            out->operands[2].shift_amount = 12;
        }
        return true;
    }

    /* 9. LDR/STR/LDRB/STRB/LDRH/STRH/LDRSW/LDRSB/LDRSH unsigned offset (GPR, V==0) */
    if ((word & 0x3f200000u) == 0x39000000u) {
        const unsigned size = word >> 30;
        const unsigned opc = (word >> 22) & 3u;
        if ((size == 3u && opc >= 2u) || (size == 2u && opc == 3u))
            return false;
        const unsigned imm12 = (word >> 10) & 0xfffu;
        const unsigned rn = (word >> 5) & 0x1fu;
        const unsigned rt = word & 0x1fu;
        Opcode op = Opcode::kUnsupported;
        unsigned rw = 32u;
        if (size == 0u) {
            if (opc == 0u) { op = Opcode::kStrb; rw = 32u; }
            else if (opc == 1u) { op = Opcode::kLdrb; rw = 32u; }
            else if (opc == 2u) { op = Opcode::kLdrsb; rw = 64u; }
            else { op = Opcode::kLdrsb; rw = 32u; }
        } else if (size == 1u) {
            if (opc == 0u) { op = Opcode::kStrh; rw = 32u; }
            else if (opc == 1u) { op = Opcode::kLdrh; rw = 32u; }
            else if (opc == 2u) { op = Opcode::kLdrsh; rw = 64u; }
            else { op = Opcode::kLdrsh; rw = 32u; }
        } else if (size == 2u) {
            if (opc == 0u) { op = Opcode::kStr; rw = 32u; }
            else if (opc == 1u) { op = Opcode::kLdr; rw = 32u; }
            else { op = Opcode::kLdrsw; rw = 64u; }
        } else {
            op = (opc == 0u) ? Opcode::kStr : Opcode::kLdr;
            rw = 64u;
        }
        out->opcode = op;
        out->mnemonic = opcode_name(op);
        out->access_width = static_cast<uint8_t>(1u << size);
        out->access_count = 1;
        out->operand_count = 2;
        out->operands[0] = mk_reg_zr(rt, rw);
        out->operands[1] = mk_mem(rn, static_cast<int64_t>(imm12) << size);
        return true;
    }

    /* 10. LDUR/STUR + pre-index / post-index LDR/STR (GPR, V==0) */
    if ((word & 0x3f200000u) == 0x38000000u) {
        const unsigned op2 = (word >> 10) & 3u;
        if (op2 == 2u)
            return false;
        const unsigned size = word >> 30;
        const unsigned opc = (word >> 22) & 3u;
        if ((size == 3u && opc >= 2u) || (size == 2u && opc == 3u))
            return false;
        const int64_t imm9 = sext((word >> 12) & 0x1ffu, 9);
        const unsigned rn = (word >> 5) & 0x1fu;
        const unsigned rt = word & 0x1fu;
        if (op2 != 0u && rn != 31u && rn == rt)
            return false;
        const bool unscaled = (op2 == 0u);
        Opcode op = Opcode::kUnsupported;
        unsigned rw = 32u;
        if (size == 0u) {
            if (opc == 0u) { op = unscaled ? Opcode::kSturb : Opcode::kStrb; rw = 32u; }
            else if (opc == 1u) { op = unscaled ? Opcode::kLdurb : Opcode::kLdrb; rw = 32u; }
            else if (opc == 2u) { op = unscaled ? Opcode::kLdursb : Opcode::kLdrsb; rw = 64u; }
            else { op = unscaled ? Opcode::kLdursb : Opcode::kLdrsb; rw = 32u; }
        } else if (size == 1u) {
            if (opc == 0u) { op = unscaled ? Opcode::kSturh : Opcode::kStrh; rw = 32u; }
            else if (opc == 1u) { op = unscaled ? Opcode::kLdurh : Opcode::kLdrh; rw = 32u; }
            else if (opc == 2u) { op = unscaled ? Opcode::kLdursh : Opcode::kLdrsh; rw = 64u; }
            else { op = unscaled ? Opcode::kLdursh : Opcode::kLdrsh; rw = 32u; }
        } else if (size == 2u) {
            if (opc == 0u) { op = unscaled ? Opcode::kStur : Opcode::kStr; rw = 32u; }
            else if (opc == 1u) { op = unscaled ? Opcode::kLdur : Opcode::kLdr; rw = 32u; }
            else { op = unscaled ? Opcode::kLdursw : Opcode::kLdrsw; rw = 64u; }
        } else {
            op = (opc == 0u) ? (unscaled ? Opcode::kStur : Opcode::kStr)
                             : (unscaled ? Opcode::kLdur : Opcode::kLdr);
            rw = 64u;
        }
        out->opcode = op;
        out->mnemonic = opcode_name(op);
        out->access_width = static_cast<uint8_t>(1u << size);
        out->access_count = 1;
        out->operands[0] = mk_reg_zr(rt, rw);
        if (op2 == 0u) {
            out->operand_count = 2;
            out->operands[1] = mk_mem(rn, imm9);
        } else if (op2 == 3u) {
            out->operand_count = 2;
            out->operands[1] = mk_mem(rn, imm9);
            out->writeback = true;
            out->writeback_disp = imm9;
        } else {
            out->operand_count = 3;
            out->operands[1] = mk_mem(rn, 0);
            out->operands[2] = mk_imm(static_cast<uint64_t>(imm9));
            out->writeback = true;
            out->post_index = true;
            out->writeback_disp = imm9;
        }
        return true;
    }

    /* 11. LDP / STP / LDPSW (GPR, V==0) */
    if ((word & 0x3e000000u) == 0x28000000u) {
        const unsigned op2 = (word >> 23) & 3u;
        if (op2 == 0u)
            return false;
        const unsigned opc = word >> 30;
        const bool is_ld = ((word >> 22) & 1u) != 0;
        if (opc == 3u || (opc == 1u && !is_ld))
            return false;
        const unsigned scale = (opc == 2u) ? 3u : 2u;
        const int64_t disp = sext((word >> 15) & 0x7fu, 7) << scale;
        const unsigned rt2 = (word >> 10) & 0x1fu;
        const unsigned rn = (word >> 5) & 0x1fu;
        const unsigned rt = word & 0x1fu;
        if (is_ld && rt == rt2)
            return false;
        if (op2 != 2u && rn != 31u && (rn == rt || rn == rt2))
            return false;
        const unsigned rw = (opc == 0u) ? 32u : 64u;
        const Opcode op = (opc == 1u) ? Opcode::kLdpsw : (is_ld ? Opcode::kLdp : Opcode::kStp);
        out->opcode = op;
        out->mnemonic = opcode_name(op);
        out->access_width = static_cast<uint8_t>(1u << scale);
        out->access_count = 2;
        out->operands[0] = mk_reg_zr(rt, rw);
        out->operands[1] = mk_reg_zr(rt2, rw);
        if (op2 == 2u) {
            out->operand_count = 3;
            out->operands[2] = mk_mem(rn, disp);
        } else if (op2 == 3u) {
            out->operand_count = 3;
            out->operands[2] = mk_mem(rn, disp);
            out->writeback = true;
            out->writeback_disp = disp;
        } else {
            out->operand_count = 4;
            out->operands[2] = mk_mem(rn, 0);
            out->operands[3] = mk_imm(static_cast<uint64_t>(disp));
            out->writeback = true;
            out->post_index = true;
            out->writeback_disp = disp;
        }
        return true;
    }

    /* 12. ADD/ADDS/SUB/SUBS shifted register */
    if ((word & 0x1f200000u) == 0x0b000000u) {
        const unsigned shift = (word >> 22) & 3u;
        if (shift == 3u)
            return false;
        const unsigned sf = word >> 31;
        const unsigned imm6 = (word >> 10) & 0x3fu;
        if (!sf && imm6 >= 32u)
            return false;
        if (shift != 0u && imm6 == 0u)
            return false;
        const bool is_sub = ((word >> 30) & 1u) != 0;
        const bool set_fl = ((word >> 29) & 1u) != 0;
        const unsigned rm = (word >> 16) & 0x1fu;
        const unsigned rn = (word >> 5) & 0x1fu;
        const unsigned rd = word & 0x1fu;
        const unsigned w = sf ? 64u : 32u;
        if (is_sub && rn == 31u && !(set_fl && rd == 31u))
            return false;
        auto apply_shift = [&](Operand &o) {
            if (imm6 != 0u) {
                o.shift = static_cast<ShiftType>(shift + 1u);
                o.shift_amount = static_cast<uint8_t>(imm6);
            }
        };
        if (set_fl && rd == 31u) {
            out->opcode = is_sub ? Opcode::kCmp : Opcode::kCmn;
            out->mnemonic = is_sub ? "cmp" : "cmn";
            out->sets_flags = true;
            out->operand_count = 2;
            out->operands[0] = mk_reg_zr(rn, w);
            out->operands[1] = mk_reg_zr(rm, w);
            apply_shift(out->operands[1]);
            return true;
        }
        out->opcode = is_sub ? Opcode::kSub : Opcode::kAdd;
        out->mnemonic = is_sub ? "sub" : "add";
        out->sets_flags = set_fl;
        out->operand_count = 3;
        out->operands[0] = mk_reg_zr(rd, w);
        out->operands[1] = mk_reg_zr(rn, w);
        out->operands[2] = mk_reg_zr(rm, w);
        apply_shift(out->operands[2]);
        return true;
    }

    /* 13. AND/ORR/EOR/ANDS/BIC/ORN/EON/BICS shifted register */
    if ((word & 0x1f000000u) == 0x0a000000u) {
        const unsigned sf = word >> 31;
        const unsigned imm6 = (word >> 10) & 0x3fu;
        if (!sf && imm6 >= 32u)
            return false;
        const unsigned opc = (word >> 29) & 3u;
        const unsigned shift = (word >> 22) & 3u;
        const unsigned N = (word >> 21) & 1u;
        if (shift != 0u && imm6 == 0u)
            return false;
        if (opc == 2u && N == 1u)
            return false; /* EON handled by dedicated decoder */
        const unsigned rm = (word >> 16) & 0x1fu;
        const unsigned rn = (word >> 5) & 0x1fu;
        const unsigned rd = word & 0x1fu;
        const unsigned w = sf ? 64u : 32u;
        auto apply_shift = [&](Operand &o) {
            if (imm6 != 0u) {
                o.shift = static_cast<ShiftType>(shift + 1u);
                o.shift_amount = static_cast<uint8_t>(imm6);
            }
        };
        if (opc == 1u && N == 0u && rn == 31u && shift == 0u && imm6 == 0u) {
            out->opcode = Opcode::kMov;
            out->mnemonic = "mov";
            out->operand_count = 2;
            out->operands[0] = mk_reg_zr(rd, w);
            out->operands[1] = mk_reg_zr(rm, w);
            return true;
        }
        if (opc == 1u && N == 1u && rn == 31u)
            return false;
        if (opc == 3u && N == 0u && rd == 31u) {
            out->opcode = Opcode::kTst;
            out->mnemonic = "tst";
            out->sets_flags = true;
            out->operand_count = 2;
            out->operands[0] = mk_reg_zr(rn, w);
            out->operands[1] = mk_reg_zr(rm, w);
            apply_shift(out->operands[1]);
            return true;
        }
        static constexpr Opcode kLogOps[8] = {
            Opcode::kAnd, Opcode::kBic, Opcode::kOrr, Opcode::kOrn,
            Opcode::kEor, Opcode::kEon, Opcode::kAnd, Opcode::kBic,
        };
        const Opcode op = kLogOps[(opc << 1) | N];
        out->opcode = op;
        out->mnemonic = opcode_name(op);
        out->sets_flags = (opc == 3u);
        out->operand_count = 3;
        out->operands[0] = mk_reg_zr(rd, w);
        out->operands[1] = mk_reg_zr(rn, w);
        out->operands[2] = mk_reg_zr(rm, w);
        apply_shift(out->operands[2]);
        return true;
    }

    /* 14. MOVK */
    if ((word & 0x7f800000u) == 0x72800000u) {
        const unsigned sf = word >> 31;
        const unsigned hw = (word >> 21) & 3u;
        if (!sf && hw >= 2u)
            return false;
        out->opcode = Opcode::kMovk;
        out->mnemonic = "movk";
        out->operand_count = 2;
        out->operands[0] = mk_reg_zr(word & 0x1fu, sf ? 64u : 32u);
        out->operands[1] = mk_imm((word >> 5) & 0xffffu);
        if (hw != 0u) {
            out->operands[1].shift = ShiftType::kLsl;
            out->operands[1].shift_amount = static_cast<uint8_t>(hw * 16u);
        }
        return true;
    }

    return false;
}

/* AT address-translation selector from the SYS encoding (op1, CRn=7, CRm=8, op2).
 * Encodings verified against clang/llvm-objdump for all non-PAN variants. */
unsigned at_selector(uint32_t word)
{
    const unsigned op1 = (word >> 16) & 7u;
    const unsigned crm = (word >> 8) & 15u;
    const unsigned op2 = (word >> 5) & 7u;
    if (crm != 8u)
        return ~0u;
    if (op1 == 0u && op2 <= 3u)
        return op2; /* S1E1R/S1E1W/S1E0R/S1E0W */
    if (op1 == 4u && op2 <= 1u)
        return 4u + op2; /* S1E2R/S1E2W */
    if (op1 == 4u && op2 >= 4u && op2 <= 7u)
        return 2u + op2; /* S12E1R=6 .. S12E0W=9 */
    return ~0u; /* PAN (S1E1RP/WP) and unknown forms stay unsupported */
}

Insn decode(uint64_t pc, uint32_t word)
{
    Insn out;
    out.pc = pc;
    out.raw = word;

    if (g_decode_verify_bypass == 0 && fast_decode_aarch64(pc, word, &out)) {
        static const bool verify_decode = std::getenv("XLT_DECODE_VERIFY") != nullptr;
        if (verify_decode) {
            g_decode_verify_bypass = 1;
            Insn slow = decode(pc, word);
            g_decode_verify_bypass = 0;
            if (!decode_insn_equal(out, slow)) {
                std::fprintf(stderr, "XTLDECODE FAST-MISMATCH pc=%llx word=%08x op=%d/%d\n",
                             (unsigned long long)pc, word, (int)out.opcode, (int)slow.opcode);
                std::fflush(stderr);
                return slow;
            }
        }
        return out;
    }

    DecoderState &state = decoder_state();
    if (!state.ok()) {
        out.unsupported = true;
        return out;
    }

    /* Check the per-thread decode cache BEFORE the manual rare-encoding decoders
     * (FP16/SHA512/PAC/LSE/sysreg) so repeated non-fast-path instructions skip all
     * ~1500 lines of bitmask checks and Capstone. */
    DecoderState::CacheEntry *cep = state.cache != nullptr
        ? &state.cache[DecoderState::cache_index(word)] : nullptr;
    if (cep != nullptr && cep->valid && cep->word == word && g_decode_verify_bypass == 0) {
        DecoderState::CacheEntry &ce = *cep;
        const int64_t delta = static_cast<int64_t>(pc) - static_cast<int64_t>(ce.insn.pc);
        out = ce.insn;
        out.pc = pc;
        if (delta != 0 && ce.pc_rel) {
            const uint64_t patch_delta = out.opcode == Opcode::kAdrp
                ? ((pc & ~0xfffULL) - (ce.insn.pc & ~0xfffULL))
                : static_cast<uint64_t>(delta);
            for (int i = static_cast<int>(out.operand_count) - 1; i >= 0; --i) {
                if (out.operands[i].kind == OperandKind::kImm) {
                    out.operands[i].imm += patch_delta;
                    break;
                }
            }
            if (out.has_target)
                out.target += patch_delta;
        }
        static const bool verify_decode = std::getenv("XLT_DECODE_VERIFY") != nullptr;
        if (verify_decode) {
            g_decode_verify_bypass = 1;
            Insn slow = decode(pc, word);
            g_decode_verify_bypass = 0;
            if (!decode_insn_equal(out, slow)) {
                std::fprintf(stderr, "XTLDECODE MISMATCH pc=%llx word=%08x cached_pc=%llx op=%d/%d\n",
                             (unsigned long long)pc, word,
                             (unsigned long long)ce.insn.pc, (int)out.opcode, (int)slow.opcode);
                std::fflush(stderr);
            }
        }
        state.cache_hits++;
        return out;
    }
    state.cache_misses++;
    struct CacheSaver {
        DecoderState *state;
        uint32_t word;
        Insn *out;
        ~CacheSaver()
        {
            if (out->unsupported || state->cache == nullptr)
                return;
            DecoderState::CacheEntry &e =
                state->cache[DecoderState::cache_index(word)];
            e.word = word;
            e.valid = true;
            e.pc_rel = decode_is_pc_relative(*out);
            e.insn = *out;
        }
    } cache_saver{&state, word, &out};
    /* AdvSIMD modified-immediate class (MOVI/MVNI/ORR/BIC/FMOV vector).  Decoded
     * from the raw word because capstone 4.0.2 mislabels the odd-cmode forms. */
    if (decode_vec_imm(word, &out))
        return out;
    /* WFIT (hint #6) is the ARMv8.7 timeout variant of WFE and keeps the bounded
     * yield. XPACLRI (hint #7) strips the PAC from X30: under xlt's identity PAC
     * model it is a no-op. Mapping hint #7 to WFE (as an earlier revision did)
     * parked the vCPU on every xpaclri under the accelerator's slice mode. */
    if (word == 0xd50320dfu) {
        out.opcode = Opcode::kWfe;
        out.mnemonic = "wfit";
        out.operand_count = 0;
        return out;
    }
    if (word == 0xd50320ffu) {
        out.opcode = Opcode::kNop;
        out.mnemonic = "xpaclri";
        out.operand_count = 0;
        return out;
    }
    /* INS (element), scalar-destination form `mov <sD|dD>, <Vn>.<T>[i]`
     * (0x5e000400 | imm5<<16 | Rn<<5 | Rd).  capstone reports it as a plain
     * `mov` between registers, so it decoded as a full 16-byte vector copy and
     * every SHA-1/SHA-256 sequence that moves a lane into the scalar accumulator
     * (e.g. `mov s0, v1.s[3]`) silently read lane 0 instead. */
    if ((word & 0xffe0fc00u) == 0x5e000400u) {
        const unsigned imm5 = (word >> 16) & 0x1fu;
        unsigned size = 0;
        while (size < 4 && ((imm5 >> size) & 1u) == 0)
            size++;
        const unsigned width = 1u << size;
        if (width == 4 || width == 8) {
            /* DUP (element) with scalar destination zero-extends the lane into the
             * whole 128-bit register (QEMU trans_DUP_element_s -> write_fp_dreg),
             * it does not merge the lane into the old destination.  Emit kDup so
             * both the interpreter and the JIT clear the other lanes. */
            out.opcode = Opcode::kDup;
            out.mnemonic = "dup";
            out.vec_op = 1;
            out.operand_count = 2;
            out.operands[0].kind = OperandKind::kVec;
            out.operands[0].vec = static_cast<uint8_t>(word & 0x1fu);
            out.operands[0].vec_width = static_cast<uint8_t>(width);
            out.operands[0].vec_index = 0;
            out.operands[1].kind = OperandKind::kVec;
            out.operands[1].vec = static_cast<uint8_t>((word >> 5) & 0x1fu);
            out.operands[1].vec_width = static_cast<uint8_t>(width);
            out.operands[1].vec_index = static_cast<int8_t>(imm5 >> (size + 1));
            out.access_width = static_cast<uint8_t>(width);
            out.access_count = 1;
            return out;
        }
    }
    /* Capstone 4.0.2 fails to decode SVC/HVC/SMC immediate forms.  Decode
     * them from the encoding to keep EL0 SVC and PSCI usable. */
    if ((word & 0xffe0001fu) == 0xd4000001u || (word & 0xffe0001fu) == 0xd4000002u ||
        (word & 0xffe0001fu) == 0xd4000003u ||
        /* The t103 EL0 fixture encodes SVC #0x11 as 0xd4000220 (low 5 bits
         * zero); QEMU treats it as SVC, so accept the exception-generation
         * class here too. */
        (word & 0xffe00000u) == 0xd4000000u) {
        out.opcode = ((word & 0xffe0001fu) == 0xd4000002u)   ? Opcode::kHvc
                     : ((word & 0xffe0001fu) == 0xd4000003u) ? Opcode::kSmc
                                                             : Opcode::kSvc;
        out.mnemonic = opcode_name(out.opcode);
        out.operands[0].kind = OperandKind::kImm;
        out.operands[0].imm = (word >> 5) & 0xffffu;
        out.operand_count = 1;
        out.trap = true;
        return out;
    }
    /* M1.22: Apple in-band GXF (what TCG executes; the HVC 0x14xx form is the KVM/patcher
     * ABI).  0x00201400|(rn<<5)|rd: rn==1 -> GENTER with the tag in rd, rn==0 -> GEXIT.
     * capstone predates the encoding and reports it as undefined, so decode it here. */
    if ((word & 0xffffffc0u) == 0x00201400u) {
        const unsigned rn = (word >> 5) & 0x1fu;
        if (rn == 1u || rn == 0u) {
            out.opcode = rn == 1u ? Opcode::kGxfEnter : Opcode::kGxfExit;
            out.mnemonic = opcode_name(out.opcode);
            out.operands[0].kind = OperandKind::kImm;
            out.operands[0].imm = rn == 1u ? (word & 0x1fu) : 0u;
            out.operand_count = 1;
            out.trap = true;
            return out;
        }
    }
    /* PSTATE DIT (FEAT_DIT): capstone 4.0.2 predates the encoding and reports it as
     * undefined, so decode it here.  d503405f | (imm << 8): MSR DIT, #imm (imm 0/1). */
    if ((word & 0xfffffe5fu) == 0xd503405fu) {
        out.opcode = Opcode::kMsr;
        out.mnemonic = "msr";
        out.operand_count = 2;
        out.operands[0].kind = OperandKind::kPstate;
        out.operands[0].pstate = 0x1a;
        out.operands[1].kind = OperandKind::kImm;
        out.operands[1].imm = (word >> 8) & 1u;
        return out;
    }
    /* FEAT_CRC32: capstone 4.0.2 reports crc32x/crc32cx as undefined and never sets the
     * variant for the rest, so decode all eight here.  Wd = crc(Wd, Wn, Wm/Xm). */
    {
        const uint32_t key = word & 0xffe0fc00u;
        unsigned variant = 8;
        switch (key) {
        case 0x1ac24000u: variant = 0; break; /* crc32b */
        case 0x1ac24400u: variant = 1; break; /* crc32h */
        case 0x1ac24800u: variant = 2; break; /* crc32w */
        case 0x9ac24c00u: variant = 3; break; /* crc32x (sf=1) */
        case 0x1ac25000u: variant = 4; break; /* crc32cb */
        case 0x1ac25400u: variant = 5; break; /* crc32ch */
        case 0x1ac25800u: variant = 6; break; /* crc32cw */
        case 0x9ac25c00u: variant = 7; break; /* crc32cx */
        default: break;
        }
        if (variant < 8u) {
            static const char *const kCrcNames[8] = {"crc32b", "crc32h", "crc32w", "crc32x",
                                                    "crc32cb", "crc32ch", "crc32cw", "crc32cx"};
            const unsigned rd = word & 0x1fu, rn = (word >> 5) & 0x1fu,
                           rm = (word >> 16) & 0x1fu;
            const bool wide = (word >> 31) & 1u;
            out.opcode = Opcode::kCrc32;
            out.vec_op = variant;
            out.mnemonic = kCrcNames[variant];
            out.operand_count = 3;
            out.operands[0].kind = OperandKind::kReg;
            out.operands[0].reg = RegRef{rd == 31 ? Gpr::kZr : static_cast<Gpr>(rd),
                                         static_cast<uint8_t>(wide ? 64 : 32)};
            out.operands[1].kind = OperandKind::kReg;
            out.operands[1].reg = RegRef{rn == 31 ? Gpr::kZr : static_cast<Gpr>(rn), 32};
            out.operands[2].kind = OperandKind::kReg;
            out.operands[2].reg = RegRef{rm == 31 ? Gpr::kZr : static_cast<Gpr>(rm),
                                         static_cast<uint8_t>(wide ? 64 : 32)};
            return out;
        }
    }
    /* FEAT_SHA512 and FEAT_SHA3: capstone 4.0.2 predates both and reports the encodings
     * as undefined, so decode them here.  The Q bit (bit 30) selects 16B/8B for the
     * three-register SHA3 forms; the SHA-512 forms always use Q registers. */
    {
        const uint32_t op = word & 0xffe0fc00u;
        const unsigned rd = word & 0x1fu;
        const unsigned rn = (word >> 5) & 0x1fu;
        const unsigned rm = (word >> 16) & 0x1fu;
        const unsigned ra = (word >> 10) & 0x1fu;
        auto vec_operand = [](Operand &o, unsigned idx, uint8_t width, uint8_t vas) {
            o.kind = OperandKind::kVec;
            o.vec = static_cast<uint8_t>(idx);
            o.vec_width = width;
            o.vas = vas;
            o.vec_index = -1;
        };
        if (op == 0xce608000u || op == 0xce608400u || op == 0xcec08000u ||
            op == 0xce608800u) {
            const bool two = op == 0xcec08000u;
            out.opcode = Opcode::kVecCrypto;
            out.vec_op = op == 0xce608000u ? 14 : op == 0xce608400u ? 15
                         : op == 0xcec08000u ? 16 : 17;
            out.mnemonic = op == 0xce608000u ? "sha512h"
                           : op == 0xce608400u ? "sha512h2"
                           : op == 0xcec08000u ? "sha512su0" : "sha512su1";
            out.operand_count = two ? 2 : 3;
            vec_operand(out.operands[0], rd, 16, 0);
            vec_operand(out.operands[1], rn, 16, 0);
            if (!two)
                vec_operand(out.operands[2], rm, 16, 0);
            return out;
        }
        const uint32_t op_q = word & 0xbfe0fc00u; /* bit 30 = Q: 16B vs 8B */
        const bool q = ((word >> 30) & 1u) != 0;
        const uint8_t width = q ? 16 : 8;
        const uint8_t vas = q ? 0 : ARM64_VAS_8B;
        if (op_q == 0x8e000800u || op_q == 0x8e200800u) { /* eor3 / bcax */
            out.opcode = Opcode::kVecCrypto4;
            out.vec_op = op_q == 0x8e000800u ? 0 : 1;
            out.mnemonic = op_q == 0x8e000800u ? "eor3" : "bcax";
            out.operand_count = 4;
            vec_operand(out.operands[0], rd, width, vas);
            vec_operand(out.operands[1], rn, width, vas);
            vec_operand(out.operands[2], rm, width, vas);
            vec_operand(out.operands[3], ra, width, vas);
            return out;
        }
        if (op_q == 0x8e608c00u) { /* rax1 */
            out.opcode = Opcode::kVecCrypto;
            out.vec_op = 18;
            out.mnemonic = "rax1";
            out.operand_count = 3;
            vec_operand(out.operands[0], rd, width, vas);
            vec_operand(out.operands[1], rn, width, vas);
            vec_operand(out.operands[2], rm, width, vas);
            return out;
        }
    }
    /* FEAT_LRCPC load-acquire RCpc: LDAPRB (size 0), LDAPRH (size 1) and LDAPR
     * (size 2 = 32-bit, size 3 = 64-bit destination).  capstone 4.0.2 predates
     * the feature and reports the encodings as undefined, so decode from the
     * encoding.  The access itself is a plain load with release-consistent
     * acquire ordering, which xlt cannot observe: a vCPU slice runs on a single
     * host thread, so LDAPR is executed through the same kLdar path as LDAR.
     * Encoding (ARM ARM C6.2.106-108): mask 0xfffffc00 for the byte/half forms
     * and 0xbffffc00 (bit 30 = destination width) for LDAPR; bits 20:16 = Rn,
     * bits 4:0 = Rt. */
    if ((word & 0xfffffc00u) == 0x38bfc000u || (word & 0xfffffc00u) == 0x78bfc000u ||
        (word & 0xbffffc00u) == 0xb8bfc000u) {
        const unsigned rt_num = word & 0x1fu;
        const unsigned rn_num = (word >> 5) & 0x1fu;
        unsigned size = 8;
        const bool byte_form = (word & 0xfffffc00u) == 0x38bfc000u;
        const bool half_form = (word & 0xfffffc00u) == 0x78bfc000u;
        if (byte_form)
            size = 1;
        else if (half_form)
            size = 2;
        else
            size = ((word >> 30) & 1u) != 0 ? 8u : 4u;
        out.opcode = Opcode::kLdapr;
        out.mnemonic = byte_form ? "ldaprb" : half_form ? "ldaprh" : "ldapr";
        out.access_width = static_cast<uint8_t>(size);
        out.access_count = 1;
        out.operand_count = 2;
        out.operands[0].kind = OperandKind::kReg;
        out.operands[0].reg = RegRef{rt_num == 31 ? Gpr::kZr : static_cast<Gpr>(rt_num),
                                     static_cast<uint8_t>(size >= 8 ? 64 : 32)};
        out.operands[1].kind = OperandKind::kMem;
        out.operands[1].base = RegRef{rn_num == 31 ? Gpr::kSp : static_cast<Gpr>(rn_num), 64};
        return out;
    }
    /* FEAT_TLBIRANGE (ARMv8.4): the range-by-VA TLBI forms.  Their single
     * register operand holds a 64-bit range descriptor (TG in bits 47:46,
     * SCALE 45:44, NUM 43:39, select 36, base 36:0) instead of a plain VA, but
     * the engine only needs the resulting window, so they share Opcode::kTlbi
     * with the single-VA forms (tlbi_op() tells them apart by the encoding).
     * capstone 4.0.2 predates the extension and reports these encodings as
     * undefined, so decode from the encoding: CRm 6 = not shareable (RVAE1/
     * RVAAE1/RVALE1/RVAALE1), CRm 2 = inner shareable (the *IS forms), op2 =
     * 1/3/5/7 for E1/AAE1/LE1/AALE1 (ARM ARM C6.2.148..C6.2.155). */
    switch (word & 0xffffffe0u) {
    case 0xd5088620u: /* tlbi rvae1, Xt */
    case 0xd5088660u: /* tlbi rvaae1, Xt */
    case 0xd50886a0u: /* tlbi rvale1, Xt */
    case 0xd50886e0u: /* tlbi rvaale1, Xt */
    case 0xd5088220u: /* tlbi rvae1is, Xt */
    case 0xd5088260u: /* tlbi rvaae1is, Xt */
    case 0xd50882a0u: /* tlbi rvale1is, Xt */
    case 0xd50882e0u: /* tlbi rvaale1is, Xt */
        out.opcode = Opcode::kTlbi;
        out.mnemonic = "tlbi";
        out.operand_count = 1;
        out.operands[0].kind = OperandKind::kReg;
        out.operands[0].reg =
            RegRef{(word & 0x1fu) == 31u ? Gpr::kZr : static_cast<Gpr>(word & 0x1fu), 64};
        return out;
    default:
        break;
    }
    /* Pointer authentication, data-processing forms. Capstone 4.0.2 predates
     * FEAT_PAuth, so the class has to come from the encoding. xlt runs without QARMA
     * keys and models identity semantics: signing leaves the pointer value alone,
     * authenticating always succeeds and stripping is a no-op, so a sign/authenticate
     * pair inside one binary stays self-consistent. Guest-visible PAC codes are only
     * ever compared against PAC codes the same guest produced, which makes identity
     * invisible to it.
     *
     * auth_op (bits 15:10) per the ARM ARM:
     *   0..7    PACIA PACIB PACDA PACDB AUTIA AUTIB AUTDA AUTDB  -- Xd = Xn
     *   8..15   PACIZA PACIZB PACDZA PACDZB AUTIZA AUTIZB AUTDZA AUTDZB -- Xd unchanged
     *   16, 17  XPACI XPACD -- strip nothing (Rn is fixed to 11111)
     * The Z and XPAC forms take no modifier register, so Rn must be 11111. */
    if ((word & 0xffff0000u) == 0xdac10000u) {
        const unsigned auth_op = (word >> 10) & 0x3fu;
        const unsigned rd_num = word & 0x1fu;
        const unsigned rn_num = (word >> 5) & 0x1fu;
        static const char *const kAuthNames[16] = {
            "pacia", "pacib", "pacda",  "pacdb",  "autia",  "autib",  "autda",  "autdb",
            "paciza", "pacizb", "pacdza", "pacdzb", "autiza", "autizb", "autdza", "autdzb",
        };
        const auto gpr_ref = [](unsigned num) {
            return RegRef{num == 31 ? Gpr::kZr : static_cast<Gpr>(num), 64};
        };
        if (auth_op < 8) {
            /* Modifier form (PACIA Xd, Xn): the ARM pseudocode signs/authenticates
             * X[d] itself and takes X[n] as the *modifier*, i.e. X[d] = PACIA(X[d],
             * X[n]).  Under identity PAC the pointer bits are left alone, so Xd is
             * unchanged.  (Reading Xn into Xd instead propagated the modifier salt
             * into the pointer; iBoot2 signs a code pointer with `movz x17,#0xe4fe;
             * pacia x16, x17` and then calls through it, which turned x16 into
             * 0xe4fe and branched there.) */
            out.opcode = Opcode::kMov;
            out.mnemonic = kAuthNames[auth_op];
            out.operand_count = 2;
            out.operands[0].kind = OperandKind::kReg;
            out.operands[0].reg = gpr_ref(rd_num);
            out.operands[1].kind = OperandKind::kReg;
            out.operands[1].reg = gpr_ref(rd_num);
            return out;
        }
        if (auth_op <= 17 && rn_num == 31) {
            out.opcode = Opcode::kNop;
            out.mnemonic = auth_op < 16 ? kAuthNames[auth_op]
                                        : (auth_op == 16 ? "xpaci" : "xpacd");
            out.operand_count = 0;
            return out;
        }
    }
    /* PACGA (FEAT_PAuth): pointer authentication code with the generic key.  xlt has no
     * QARMA key state, so it models the QEMU apple-gxf configuration exactly
     * (pauth-noop / impdef, keys zero): helper_pacga() in target/arm/tcg/pauth_helper.c
     * computes qemu_xxhash64_4(Xn, Xm, key.lo, key.hi) and writes its high half to Xd
     * with the low half zero.  Rn is plain XZR when 11111; Rm is SP when 11111
     * (translate-a64.c trans_PACGA uses cpu_reg_sp for the modifier). */
    if ((word & 0xffe0fc00u) == 0x9ac03000u) {
        const unsigned rd_num = word & 0x1fu;
        const unsigned rn_num = (word >> 5) & 0x1fu;
        const unsigned rm_num = (word >> 16) & 0x1fu;
        out.opcode = Opcode::kPacga;
        out.mnemonic = "pacga";
        out.operand_count = 3;
        out.operands[0].kind = OperandKind::kReg;
        out.operands[0].reg = RegRef{rd_num == 31 ? Gpr::kZr : static_cast<Gpr>(rd_num), 64};
        out.operands[1].kind = OperandKind::kReg;
        out.operands[1].reg = RegRef{rn_num == 31 ? Gpr::kZr : static_cast<Gpr>(rn_num), 64};
        out.operands[2].kind = OperandKind::kReg;
        out.operands[2].reg = RegRef{rm_num == 31 ? Gpr::kSp : static_cast<Gpr>(rm_num), 64};
        return out;
    }
    /* RETAA/RETAB and ERETAA/ERETAB authenticate the branch target before jumping:
     * under identity auth they are plain RET/ERET (X30 / ELR unchanged). */
    {
        const uint32_t masked = word & 0xfffffbffu;
        if (masked == 0xd65f0bffu || masked == 0xd69f0bffu) {
            const bool eret = masked == 0xd69f0bffu;
            const bool key_b = (word & 0x400u) != 0;
            out.opcode = eret ? Opcode::kEret : Opcode::kRet;
            out.mnemonic = eret ? (key_b ? "eretab" : "eretaa")
                                : (key_b ? "retab" : "retaa");
            out.operand_count = 0;
            return out;
        }
    }
    /* Pointer-authenticated branches (FEAT_PAuth): BRAA/BRAB/BLRAA/BLRAB and their
     * Z forms (Rm==11111).  xlt models identity PAC, so authenticating the target
     * leaves the register untouched and the instruction is a plain BR/BLR; the
     * 0x...081f patterns keep the fixed bits 15:11 (00001) and 4:0 (11111) so no
     * other class is caught here.  Decoding it is required: iBoot's memset caller
     * uses `blraaz x24` and capstone 4.0.2 (which predates FEAT_PAuth) reports an
     * undefined encoding, which used to be delivered as an architectural Undefined
     * Instruction exception and halted the boot. */
    {
        /* Bits 31:12 and 11 carry the class; Rn (9:5), the key bit (10) and Rm (4:0)
         * vary, so mask those three fields out before comparing. */
        const uint32_t opc = word & 0xfffff800u;
        if (opc == 0xd61f0800u || opc == 0xd63f0800u || opc == 0xd71f0800u ||
            opc == 0xd73f0800u) {
            const bool is_blr = (word & 0x00200000u) != 0; /* BLR vs BR */
            const bool key_b = (word & 0x400u) != 0;       /* AP key B */
            const bool z_form = ((word >> 0) & 0x1fu) == 0x1fu; /* Rm==11111 */
            const unsigned rn_num = (word >> 5) & 0x1fu;
            out.opcode = is_blr ? Opcode::kBlr : Opcode::kBr;
            out.pac_auth = true;
            out.mnemonic = is_blr ? (key_b ? (z_form ? "blrabz" : "blrab")
                                           : (z_form ? "blraaz" : "blraa"))
                                  : (key_b ? (z_form ? "brabz" : "brab")
                                           : (z_form ? "braaz" : "braa"));
            out.operand_count = 1;
            out.operands[0].kind = OperandKind::kReg;
            out.operands[0].reg =
                RegRef{rn_num == 31 ? Gpr::kZr : static_cast<Gpr>(rn_num), 64};
            return out;
        }
    }
    /* LDRAA / LDRAB (FEAT_PAuth): load 64-bit register with pointer authentication on base.
     * Encoding: 1111 1000 M S 1 imm9 W 1 Rn Rt  ((word & 0xff200400) == 0xf8200400).
     * Signed 10-bit offset S:imm9 scaled by 8 ([-4096, +4088]); W=1 pre-indexed writeback;
     * Rn==31 is SP, Rt==31 is XZR. */
    if ((word & 0xff200400u) == 0xf8200400u) {
        const bool key_b = ((word >> 23) & 1u) != 0;
        const unsigned s = (word >> 22) & 1u;
        const unsigned imm9 = (word >> 12) & 0x1ffu;
        const bool wback = ((word >> 11) & 1u) != 0;
        const unsigned rn_num = (word >> 5) & 0x1fu;
        const unsigned rt_num = word & 0x1fu;
        const int64_t simm10 = static_cast<int64_t>((s << 9) | imm9) - (s ? 1024 : 0);
        const int64_t disp = simm10 * 8;
        out.opcode = Opcode::kLdr;
        out.pac_auth = true;
        out.mnemonic = key_b ? "ldrab" : "ldraa";
        out.access_width = 8;
        out.access_count = 1;
        out.operand_count = 2;
        out.operands[0].kind = OperandKind::kReg;
        out.operands[0].reg = RegRef{rt_num == 31 ? Gpr::kZr : static_cast<Gpr>(rt_num), 64};
        out.operands[1].kind = OperandKind::kMem;
        out.operands[1].base = RegRef{rn_num == 31 ? Gpr::kSp : static_cast<Gpr>(rn_num), 64};
        out.operands[1].disp = disp;
        if (wback) {
            out.writeback = true;
            out.post_index = false;
            out.writeback_disp = disp;
        }
        return out;
    }
    /* FEAT_LRCPC2 (ARMv8.4): LDAPUR/LDAPURB/LDAPURH/LDAPURSB/LDAPURSH/LDAPURSW and
     * STLUR/STLURB/STLURH (unscaled signed 9-bit offset acquire/release load/store).
     * Encoding: size[31:30] 011001 opc[23:22] 0 imm9[20:12] 00 Rn[9:5] Rt[4:0]. */
    if ((word & 0x3f200c00u) == 0x19000000u) {
        const unsigned sz = (word >> 30) & 3u;
        const unsigned opc = (word >> 22) & 3u;
        const bool valid = (opc <= 1u) || (opc == 2u && sz <= 2u) || (opc == 3u && sz <= 1u);
        if (valid) {
            const unsigned imm9 = (word >> 12) & 0x1ffu;
            const int64_t disp =
                (imm9 & 0x100u) ? (static_cast<int64_t>(imm9) - 512) : static_cast<int64_t>(imm9);
            const unsigned rn_num = (word >> 5) & 0x1fu;
            const unsigned rt_num = word & 0x1fu;
            const unsigned rt_bits = (opc == 2u) ? 64u : (opc == 3u) ? 32u : (sz == 3u ? 64u : 32u);
            if (opc == 0u) {
                out.opcode = sz == 0u ? Opcode::kSturb : sz == 1u ? Opcode::kSturh : Opcode::kStur;
                out.mnemonic = sz == 0u ? "stlurb" : sz == 1u ? "stlurh" : "stlur";
            } else if (opc == 1u) {
                out.opcode = sz == 0u ? Opcode::kLdurb : sz == 1u ? Opcode::kLdurh : Opcode::kLdur;
                out.mnemonic = sz == 0u ? "ldapurb" : sz == 1u ? "ldapurh" : "ldapur";
            } else {
                out.opcode = sz == 0u ? Opcode::kLdursb : sz == 1u ? Opcode::kLdursh : Opcode::kLdursw;
                out.mnemonic = sz == 0u ? "ldapursb" : sz == 1u ? "ldapursh" : "ldapursw";
            }
            out.access_width = static_cast<uint8_t>(1u << sz);
            out.access_count = 1;
            out.operand_count = 2;
            out.operands[0].kind = OperandKind::kReg;
            out.operands[0].reg =
                RegRef{rt_num == 31 ? Gpr::kZr : static_cast<Gpr>(rt_num), static_cast<uint8_t>(rt_bits)};
            out.operands[1].kind = OperandKind::kMem;
            out.operands[1].base = RegRef{rn_num == 31 ? Gpr::kSp : static_cast<Gpr>(rn_num), 64};
            out.operands[1].disp = disp;
            return out;
        }
    }
    /* FEAT_FRINTTS (ARMv8.5): FRINT32Z/FRINT32X/FRINT64Z/FRINT64X (scalar S/D). */
    if ((word & 0xffbe7c00u) == 0x1e284000u) {
        const bool dbl = ((word >> 22) & 1u) != 0;
        const bool is64 = ((word >> 16) & 1u) != 0;
        const bool isx = ((word >> 15) & 1u) != 0;
        out.opcode = is64 ? (isx ? Opcode::kFrint64x : Opcode::kFrint64z)
                          : (isx ? Opcode::kFrint32x : Opcode::kFrint32z);
        out.mnemonic = is64 ? (isx ? "frint64x" : "frint64z")
                            : (isx ? "frint32x" : "frint32z");
        out.operand_count = 2;
        out.operands[0].kind = OperandKind::kVec;
        out.operands[0].vec = static_cast<uint8_t>(word & 0x1fu);
        out.operands[0].vec_width = dbl ? 8 : 4;
        out.operands[1].kind = OperandKind::kVec;
        out.operands[1].vec = static_cast<uint8_t>((word >> 5) & 0x1fu);
        out.operands[1].vec_width = dbl ? 8 : 4;
        out.access_width = dbl ? 8 : 4;
        return out;
    }
    /* FEAT_JSCVT (ARMv8.3): FJCVTZS Wd, Dn. */
    if ((word & 0xfffffc00u) == 0x1e7e0000u) {
        const unsigned rd = word & 0x1fu;
        const unsigned rn = (word >> 5) & 0x1fu;
        out.opcode = Opcode::kFjcvtzs;
        out.mnemonic = "fjcvtzs";
        out.sets_flags = true;
        out.operand_count = 2;
        out.operands[0].kind = OperandKind::kReg;
        out.operands[0].reg = RegRef{rd == 31 ? Gpr::kZr : static_cast<Gpr>(rd), 32};
        out.operands[1].kind = OperandKind::kVec;
        out.operands[1].vec = static_cast<uint8_t>(rn);
        out.operands[1].vec_width = 8;
        out.access_width = 8;
        return out;
    }
    /* FEAT_FlagM / FEAT_FlagM2 (ARMv8.4/8.5): CFINV, AXFLAG, XAFLAG, SETF8, SETF16, RMIF. */
    if (word == 0xd500401fu || word == 0xd500403fu || word == 0xd500405fu) {
        out.opcode = word == 0xd500401fu ? Opcode::kCfinv
                   : word == 0xd500403fu ? Opcode::kXaflag
                                       : Opcode::kAxflag;
        out.mnemonic = word == 0xd500401fu ? "cfinv"
                     : word == 0xd500403fu ? "xaflag"
                                           : "axflag";
        out.reads_flags = true;
        out.sets_flags = true;
        out.operand_count = 0;
        return out;
    }
    if ((word & 0xffffbc1fu) == 0x3a00080du) {
        const bool is16 = ((word >> 14) & 1u) != 0;
        const unsigned rn = (word >> 5) & 0x1fu;
        out.opcode = is16 ? Opcode::kSetf16 : Opcode::kSetf8;
        out.mnemonic = is16 ? "setf16" : "setf8";
        out.reads_flags = true;
        out.sets_flags = true;
        out.operand_count = 1;
        out.operands[0].kind = OperandKind::kReg;
        out.operands[0].reg = RegRef{rn == 31 ? Gpr::kZr : static_cast<Gpr>(rn), 32};
        return out;
    }
    if ((word & 0xffe07c10u) == 0xba000400u) {
        const unsigned rn = (word >> 5) & 0x1fu;
        const unsigned rot = (word >> 15) & 0x3fu;
        const unsigned mask = word & 0xfu;
        out.opcode = Opcode::kRmif;
        out.mnemonic = "rmif";
        out.reads_flags = true;
        out.sets_flags = true;
        out.operand_count = 3;
        out.operands[0].kind = OperandKind::kReg;
        out.operands[0].reg = RegRef{rn == 31 ? Gpr::kZr : static_cast<Gpr>(rn), 64};
        out.operands[1].kind = OperandKind::kImm;
        out.operands[1].imm = rot;
        out.operands[2].kind = OperandKind::kImm;
        out.operands[2].imm = mask;
        return out;
    }
    /* EON (shifted register): capstone 4.0.2 reports the encoding as undefined
     * (found in the XNU IOBoot2/USB stack as 0xca315c6c = eon x12, x3, x17, lsl #23).
     * Logical (shifted register) with opc=10 and N=1: Xd = Xn XOR NOT(Rm shift).
     * sf=0 is the 32-bit W form; like the architectural encoding, imm6 must be
     * below 32 there.  The 64-bit form allows imm6 up to 63. */
    if ((word & 0x7f200000u) == 0x4a200000u) {
        const unsigned sf = (word >> 31) & 1u;
        const unsigned imm6 = (word >> 10) & 0x3fu;
        if (sf || imm6 < 32) {
            const unsigned bits = sf ? 64 : 32;
            const auto gpr = [bits](unsigned num) {
                return RegRef{num == 31 ? Gpr::kZr : static_cast<Gpr>(num),
                              static_cast<uint8_t>(bits)};
            };
            out.opcode = Opcode::kEon;
            out.mnemonic = "eon";
            out.operand_count = 3;
            out.operands[0].kind = OperandKind::kReg;
            out.operands[0].reg = gpr(word & 0x1fu);
            out.operands[1].kind = OperandKind::kReg;
            out.operands[1].reg = gpr((word >> 5) & 0x1fu);
            out.operands[2].kind = OperandKind::kReg;
            out.operands[2].reg = gpr((word >> 16) & 0x1fu);
            static const ShiftType kShifts[4] = {ShiftType::kLsl, ShiftType::kLsr,
                                                 ShiftType::kAsr, ShiftType::kRor};
            out.operands[2].shift = kShifts[(word >> 22) & 3u];
            out.operands[2].shift_amount = static_cast<uint8_t>(imm6);
            return out;
        }
    }
    /* AdvSIMD FP multiply/FMA (indexed & 3-same), compare (reg & #0.0),
     * pairwise/across-lanes (FADDP/FMAXP/FMINP/FMAXV/FMINV), and reciprocal/rsqrt
     * (FRECPE/FRSQRTE/FRECPS/FRSQRTS/FRECPX), single and double precision (S/D). */
    {
        auto set_vec_op = [](Operand &o, unsigned reg, unsigned eb, int elem = -1) {
            o.kind = OperandKind::kVec;
            o.vec = static_cast<uint8_t>(reg);
            o.vec_width = static_cast<uint8_t>(eb);
            o.vec_index = static_cast<int8_t>(elem);
        };
        const unsigned rd = word & 0x1fu;
        const unsigned rn = (word >> 5) & 0x1fu;
        /* 1a. Indexed element FMLA/FMLS/FMUL/FMULX (vector & scalar, S/D). */
        const bool idx_vec = (word & 0x9f800400u) == 0x0f800000u;
        const bool idx_sca = (word & 0xdf800400u) == 0x5f800000u;
        if (idx_vec || idx_sca) {
            const unsigned q = (word >> 30) & 1u;
            const unsigned u = (word >> 29) & 1u;
            const unsigned sz = (word >> 22) & 1u;
            const unsigned l = (word >> 21) & 1u;
            const unsigned rm = ((word >> 16) & 0xfu) | (((word >> 20) & 1u) << 4);
            const unsigned opc = (word >> 12) & 0xfu;
            const unsigned h = (word >> 11) & 1u;
            int fop = -1;
            const char *mn = nullptr;
            if (u == 0 && opc == 1u) { fop = 0; mn = "fmla"; }
            else if (u == 0 && opc == 5u) { fop = 1; mn = "fmls"; }
            else if (u == 0 && opc == 9u) { fop = 2; mn = "fmul"; }
            else if (u == 1 && opc == 9u) { fop = 3; mn = "fmulx"; }
            const bool valid = fop >= 0 && !(sz == 1u && (l == 1u || (idx_vec && q == 0u)));
            if (valid) {
                const unsigned eb = sz ? 8u : 4u;
                const unsigned lanes = idx_sca ? 1u : (sz ? 2u : (q ? 4u : 2u));
                const int elem = static_cast<int>(sz ? h : ((h << 1) | l));
                out.opcode = Opcode::kVecFpMul;
                out.mnemonic = mn;
                out.vec_op = static_cast<uint8_t>(fop);
                out.access_width = static_cast<uint8_t>(eb);
                out.access_count = static_cast<uint8_t>(lanes);
                out.operand_count = 3;
                set_vec_op(out.operands[0], rd, eb);
                set_vec_op(out.operands[1], rn, eb);
                set_vec_op(out.operands[2], rm, eb, elem);
                return out;
            }
        }
        /* 1b. Three-same FMLA/FMLS (vector) and FMULX (vector & scalar), S/D. */
        if ((word & 0xbf20fc00u) == 0x0e20cc00u) {
            const unsigned q = (word >> 30) & 1u;
            const unsigned op23 = (word >> 23) & 1u;
            const unsigned sz = (word >> 22) & 1u;
            if (!(sz == 1u && q == 0u)) {
                const unsigned rm = (word >> 16) & 0x1fu;
                const unsigned eb = sz ? 8u : 4u;
                const unsigned lanes = sz ? 2u : (q ? 4u : 2u);
                out.opcode = Opcode::kVecFpMul;
                out.mnemonic = op23 ? "fmls" : "fmla";
                out.vec_op = static_cast<uint8_t>(op23);
                out.access_width = static_cast<uint8_t>(eb);
                out.access_count = static_cast<uint8_t>(lanes);
                out.operand_count = 3;
                set_vec_op(out.operands[0], rd, eb);
                set_vec_op(out.operands[1], rn, eb);
                set_vec_op(out.operands[2], rm, eb, -1);
                return out;
            }
        }
        const bool fmulx_vec = (word & 0xbfa0fc00u) == 0x0e20dc00u;
        const bool fmulx_sca = (word & 0xffa0fc00u) == 0x5e20dc00u;
        if (fmulx_vec || fmulx_sca) {
            const unsigned q = (word >> 30) & 1u;
            const unsigned sz = (word >> 22) & 1u;
            if (!(fmulx_vec && sz == 1u && q == 0u)) {
                const unsigned rm = (word >> 16) & 0x1fu;
                const unsigned eb = sz ? 8u : 4u;
                const unsigned lanes = fmulx_sca ? 1u : (sz ? 2u : (q ? 4u : 2u));
                out.opcode = Opcode::kVecFpMul;
                out.mnemonic = "fmulx";
                out.vec_op = 3;
                out.access_width = static_cast<uint8_t>(eb);
                out.access_count = static_cast<uint8_t>(lanes);
                out.operand_count = 3;
                set_vec_op(out.operands[0], rd, eb);
                set_vec_op(out.operands[1], rn, eb);
                set_vec_op(out.operands[2], rm, eb, -1);
                return out;
            }
        }
        /* 2a. Three-same FP compare: FCMEQ/FCMGE/FCMGT/FACGE/FACGT (vec & sca, S/D). */
        const bool fcmp_vec = (word & 0x9f20f400u) == 0x0e20e400u;
        const bool fcmp_sca = (word & 0xdf20f400u) == 0x5e20e400u;
        if (fcmp_vec || fcmp_sca) {
            const unsigned q = (word >> 30) & 1u;
            const unsigned u = (word >> 29) & 1u;
            const unsigned op23 = (word >> 23) & 1u;
            const unsigned sz = (word >> 22) & 1u;
            const unsigned ac = (word >> 11) & 1u;
            int cop = -1;
            const char *mn = nullptr;
            if (u == 0 && op23 == 0 && ac == 0) { cop = 0; mn = "fcmeq"; }
            else if (u == 1 && op23 == 0 && ac == 0) { cop = 1; mn = "fcmge"; }
            else if (u == 1 && op23 == 1 && ac == 0) { cop = 2; mn = "fcmgt"; }
            else if (u == 1 && op23 == 0 && ac == 1) { cop = 5; mn = "facge"; }
            else if (u == 1 && op23 == 1 && ac == 1) { cop = 6; mn = "facgt"; }
            if (cop >= 0 && !(fcmp_vec && sz == 1u && q == 0u)) {
                const unsigned rm = (word >> 16) & 0x1fu;
                const unsigned eb = sz ? 8u : 4u;
                const unsigned lanes = fcmp_sca ? 1u : (sz ? 2u : (q ? 4u : 2u));
                out.opcode = Opcode::kVecFpCmp;
                out.mnemonic = mn;
                out.vec_op = static_cast<uint8_t>(cop);
                out.access_width = static_cast<uint8_t>(eb);
                out.access_count = static_cast<uint8_t>(lanes);
                out.operand_count = 3;
                set_vec_op(out.operands[0], rd, eb);
                set_vec_op(out.operands[1], rn, eb);
                set_vec_op(out.operands[2], rm, eb);
                return out;
            }
        }
        /* 2b. Compare against #0.0: FCMGT/FCMGE/FCMEQ/FCMLE/FCMLT (vec & sca, S/D). */
        const bool fcmp0_vec = (word & 0x9fbfcc00u) == 0x0ea0c800u;
        const bool fcmp0_sca = (word & 0xdfbfcc00u) == 0x5ea0c800u;
        if (fcmp0_vec || fcmp0_sca) {
            const unsigned q = (word >> 30) & 1u;
            const unsigned u = (word >> 29) & 1u;
            const unsigned sz = (word >> 22) & 1u;
            const unsigned op15 = word & 0xfc00u;
            int cop = -1;
            const char *mn = nullptr;
            if (u == 0 && op15 == 0xc800u) { cop = 2; mn = "fcmgt"; }
            else if (u == 1 && op15 == 0xc800u) { cop = 1; mn = "fcmge"; }
            else if (u == 0 && op15 == 0xd800u) { cop = 0; mn = "fcmeq"; }
            else if (u == 1 && op15 == 0xd800u) { cop = 3; mn = "fcmle"; }
            else if (u == 0 && op15 == 0xe800u) { cop = 4; mn = "fcmlt"; }
            if (cop >= 0 && !(fcmp0_vec && sz == 1u && q == 0u)) {
                const unsigned eb = sz ? 8u : 4u;
                const unsigned lanes = fcmp0_sca ? 1u : (sz ? 2u : (q ? 4u : 2u));
                out.opcode = Opcode::kVecFpCmp;
                out.mnemonic = mn;
                out.vec_op = static_cast<uint8_t>(cop);
                out.access_width = static_cast<uint8_t>(eb);
                out.access_count = static_cast<uint8_t>(lanes);
                out.operand_count = 2;
                set_vec_op(out.operands[0], rd, eb);
                set_vec_op(out.operands[1], rn, eb);
                return out;
            }
        }
        /* 3a. Vector pairwise FADDP/FMAXP/FMINP/FMAXNMP/FMINNMP (S/D). */
        if ((word & 0xbf20cc00u) == 0x2e20c400u) {
            const unsigned q = (word >> 30) & 1u;
            const unsigned op23 = (word >> 23) & 1u;
            const unsigned sz = (word >> 22) & 1u;
            const unsigned op15 = word & 0xfc00u;
            int pop = -1;
            const char *mn = nullptr;
            if (op23 == 0 && op15 == 0xd400u) { pop = 0; mn = "faddp"; }
            else if (op23 == 0 && op15 == 0xf400u) { pop = 1; mn = "fmaxp"; }
            else if (op23 == 1 && op15 == 0xf400u) { pop = 2; mn = "fminp"; }
            else if (op23 == 0 && op15 == 0xc400u) { pop = 3; mn = "fmaxnmp"; }
            else if (op23 == 1 && op15 == 0xc400u) { pop = 4; mn = "fminnmp"; }
            if (pop >= 0 && !(sz == 1u && q == 0u)) {
                const unsigned rm = (word >> 16) & 0x1fu;
                const unsigned eb = sz ? 8u : 4u;
                const unsigned lanes = sz ? 2u : (q ? 4u : 2u);
                out.opcode = Opcode::kVecFpPair;
                out.mnemonic = mn;
                out.vec_op = static_cast<uint8_t>(pop);
                out.access_width = static_cast<uint8_t>(eb);
                out.access_count = static_cast<uint8_t>(lanes);
                out.operand_count = 3;
                set_vec_op(out.operands[0], rd, eb);
                set_vec_op(out.operands[1], rn, eb);
                set_vec_op(out.operands[2], rm, eb);
                return out;
            }
        }
        /* 3b. Scalar pairwise FADDP/FMAXP/FMINP/FMAXNMP/FMINNMP (2S/2D). */
        if ((word & 0xff3fcc00u) == 0x7e30c800u) {
            const unsigned op23 = (word >> 23) & 1u;
            const unsigned sz = (word >> 22) & 1u;
            const unsigned op15 = word & 0xfc00u;
            int pop = -1;
            const char *mn = nullptr;
            if (op23 == 0 && op15 == 0xd800u) { pop = 0; mn = "faddp"; }
            else if (op23 == 0 && op15 == 0xf800u) { pop = 1; mn = "fmaxp"; }
            else if (op23 == 1 && op15 == 0xf800u) { pop = 2; mn = "fminp"; }
            else if (op23 == 0 && op15 == 0xc800u) { pop = 3; mn = "fmaxnmp"; }
            else if (op23 == 1 && op15 == 0xc800u) { pop = 4; mn = "fminnmp"; }
            if (pop >= 0) {
                const unsigned eb = sz ? 8u : 4u;
                out.opcode = Opcode::kVecFpPair;
                out.mnemonic = mn;
                out.vec_op = static_cast<uint8_t>(pop);
                out.access_width = static_cast<uint8_t>(eb);
                out.access_count = 2;
                out.operand_count = 2;
                set_vec_op(out.operands[0], rd, eb);
                set_vec_op(out.operands[1], rn, eb);
                return out;
            }
        }
        /* 3c. Across-lanes FMAXV/FMINV/FMAXNMV/FMINNMV (.4S). */
        if ((word & 0xff7fcc00u) == 0x6e30c800u) {
            const unsigned op23 = (word >> 23) & 1u;
            const unsigned op15 = word & 0xfc00u;
            int pop = -1;
            const char *mn = nullptr;
            if (op23 == 0 && op15 == 0xf800u) { pop = 1; mn = "fmaxv"; }
            else if (op23 == 1 && op15 == 0xf800u) { pop = 2; mn = "fminv"; }
            else if (op23 == 0 && op15 == 0xc800u) { pop = 3; mn = "fmaxnmv"; }
            else if (op23 == 1 && op15 == 0xc800u) { pop = 4; mn = "fminnmv"; }
            if (pop >= 0) {
                out.opcode = Opcode::kVecFpPair;
                out.mnemonic = mn;
                out.vec_op = static_cast<uint8_t>(pop);
                out.access_width = 4;
                out.access_count = 4;
                out.operand_count = 2;
                set_vec_op(out.operands[0], rd, 4);
                set_vec_op(out.operands[1], rn, 4);
                return out;
            }
        }
        /* 4a. FRECPE/FRSQRTE (vector & scalar) and FRECPX (scalar), S/D. */
        const bool recpe_vec = (word & 0x9fbffc00u) == 0x0ea1d800u;
        const bool recpe_sca = (word & 0xdfbffc00u) == 0x5ea1d800u;
        const bool recpx_sca = (word & 0xffbffc00u) == 0x5ea1f800u;
        if (recpe_vec || recpe_sca || recpx_sca) {
            const unsigned q = (word >> 30) & 1u;
            const unsigned u = (word >> 29) & 1u;
            const unsigned sz = (word >> 22) & 1u;
            if (!(recpe_vec && sz == 1u && q == 0u)) {
                const unsigned eb = sz ? 8u : 4u;
                const unsigned lanes = recpe_vec ? (sz ? 2u : (q ? 4u : 2u)) : 1u;
                out.opcode = Opcode::kVecFpRecip;
                out.vec_op = recpx_sca ? 4u : u;
                out.mnemonic = recpx_sca ? "frecpx" : (u ? "frsqrte" : "frecpe");
                out.access_width = static_cast<uint8_t>(eb);
                out.access_count = static_cast<uint8_t>(lanes);
                out.operand_count = 2;
                set_vec_op(out.operands[0], rd, eb);
                set_vec_op(out.operands[1], rn, eb);
                return out;
            }
        }
        /* 4b. FRECPS/FRSQRTS (vector & scalar), S/D. */
        const bool recps_vec = (word & 0xbf20fc00u) == 0x0e20fc00u;
        const bool recps_sca = (word & 0xff20fc00u) == 0x5e20fc00u;
        if (recps_vec || recps_sca) {
            const unsigned q = (word >> 30) & 1u;
            const unsigned op23 = (word >> 23) & 1u;
            const unsigned sz = (word >> 22) & 1u;
            if (!(recps_vec && sz == 1u && q == 0u)) {
                const unsigned rm = (word >> 16) & 0x1fu;
                const unsigned eb = sz ? 8u : 4u;
                const unsigned lanes = recps_sca ? 1u : (sz ? 2u : (q ? 4u : 2u));
                out.opcode = Opcode::kVecFpRecip;
                out.vec_op = static_cast<uint8_t>(2u + op23);
                out.mnemonic = op23 ? "frsqrts" : "frecps";
                out.access_width = static_cast<uint8_t>(eb);
                out.access_count = static_cast<uint8_t>(lanes);
                out.operand_count = 3;
                set_vec_op(out.operands[0], rd, eb);
                set_vec_op(out.operands[1], rn, eb);
                set_vec_op(out.operands[2], rm, eb);
                return out;
            }
        }
        /* 5. FABD (vector & scalar, S/D):
         *   vector: 0 Q 1 01110 1 sz 1 Rm 11010 1 Rn Rd (mask 0xbfa0fc00 == 0x2ea0d400)
         *   scalar: 0 1 1 11110 1 sz 1 Rm 11010 1 Rn Rd (mask 0xffa0fc00 == 0x7ea0d400) */
        const bool fabd_vec = (word & 0xbfa0fc00u) == 0x2ea0d400u;
        const bool fabd_sca = (word & 0xffa0fc00u) == 0x7ea0d400u;
        if (fabd_vec || fabd_sca) {
            const unsigned q = (word >> 30) & 1u;
            const unsigned sz = (word >> 22) & 1u;
            if (!(fabd_vec && sz == 1u && q == 0u)) {
                const unsigned rm = (word >> 16) & 0x1fu;
                const unsigned eb = sz ? 8u : 4u;
                const unsigned lanes = fabd_sca ? 1u : (sz ? 2u : (q ? 4u : 2u));
                out.opcode = Opcode::kVecFpMinMax;
                out.vec_op = 4u; /* fabd */
                out.mnemonic = "fabd";
                out.access_width = static_cast<uint8_t>(eb);
                out.access_count = static_cast<uint8_t>(lanes);
                out.operand_count = 3;
                set_vec_op(out.operands[0], rd, eb);
                set_vec_op(out.operands[1], rn, eb);
                set_vec_op(out.operands[2], rm, eb);
                return out;
            }
        }
        /* 6. Scalar FEAT_FP16 (type=11) family: Capstone 4.0.2 rejects ARMv8.2-FP16
         * encodings, causing decode() to fall through to undefined_encoding=true and
         * inject SIGILL into userspace (backboardd t178aa: 0x1eee1009 fmov h9, #1.0).
         * Decode all scalar half-precision data-processing, compare, select, FMA,
         * immediate, GP-move, and int/fixed-point conversion forms before Capstone. */
        auto set_fp16_reg = [](Operand &dst, unsigned reg) {
            dst.kind = OperandKind::kVec;
            dst.vec = static_cast<uint8_t>(reg);
            dst.vec_width = 2;
            dst.vec_index = -1;
        };
        auto set_gpr_op = [](Operand &dst, unsigned reg, uint8_t width) {
            dst.kind = OperandKind::kReg;
            dst.reg.gpr = reg == 31u ? Gpr::kZr : static_cast<Gpr>(reg);
            dst.reg.width = width;
        };
        /* 6a. FMOV Hd, #imm8: 0001 1110 111 imm8 100 00000 Rd */
        if ((word & 0xffe01fe0u) == 0x1ee01000u) {
            const uint32_t imm8 = (word >> 13) & 0xffu;
            const uint64_t sign = static_cast<uint64_t>((imm8 >> 7) & 1u) << 63;
            const uint64_t b = (imm8 >> 6) & 1u;
            const uint64_t exp = (((b ^ 1u) << 10) | (b ? (0xffull << 2) : 0ull) | ((imm8 >> 4) & 3u))
                                 << 52;
            const uint64_t frac = static_cast<uint64_t>(imm8 & 0xfu) << 48;
            out.opcode = Opcode::kFmov;
            out.mnemonic = "fmov";
            out.access_width = 2;
            out.operand_count = 2;
            set_fp16_reg(out.operands[0], rd);
            out.operands[1].kind = OperandKind::kImm;
            out.operands[1].imm = sign | exp | frac;
            return out;
        }
        /* 6b. 1-source FP16: FMOV/FABS/FNEG/FSQRT/FRINT{N,P,M,Z,A,X,I} Hd, Hn */
        if ((word & 0xffe07c00u) == 0x1ee04000u) {
            const unsigned opc = (word >> 15) & 0x3fu;
            Opcode mop = Opcode::kUnsupported;
            const char *mn = nullptr;
            switch (opc) {
            case 0: mop = Opcode::kFmov; mn = "fmov"; break;
            case 1: mop = Opcode::kFabs; mn = "fabs"; break;
            case 2: mop = Opcode::kFneg; mn = "fneg"; break;
            case 3: mop = Opcode::kFsqrt; mn = "fsqrt"; break;
            case 8: mop = Opcode::kFrintn; mn = "frintn"; break;
            case 9: mop = Opcode::kFrintp; mn = "frintp"; break;
            case 10: mop = Opcode::kFrintm; mn = "frintm"; break;
            case 11: mop = Opcode::kFrintz; mn = "frintz"; break;
            case 12: mop = Opcode::kFrinta; mn = "frinta"; break;
            case 14: mop = Opcode::kFrintx; mn = "frintx"; break;
            case 15: mop = Opcode::kFrinti; mn = "frinti"; break;
            default: break;
            }
            if (mop != Opcode::kUnsupported) {
                out.opcode = mop;
                out.mnemonic = mn;
                out.access_width = 2;
                out.operand_count = 2;
                set_fp16_reg(out.operands[0], rd);
                set_fp16_reg(out.operands[1], rn);
                return out;
            }
        }
        /* 6c. 2-source FP16: FMUL/FDIV/FADD/FSUB/FMAX/FMIN/FMAXNM/FMINNM/FNMUL */
        if ((word & 0xffe00c00u) == 0x1ee00800u) {
            const unsigned opc = (word >> 12) & 0xfu;
            static const Opcode kOps[9] = {Opcode::kFmul,   Opcode::kFdiv,   Opcode::kFadd,
                                           Opcode::kFsub,   Opcode::kFmax,   Opcode::kFmin,
                                           Opcode::kFmaxnm, Opcode::kFminnm, Opcode::kFnmul};
            static const char *const kNames[9] = {"fmul",   "fdiv",   "fadd",
                                                  "fsub",   "fmax",   "fmin",
                                                  "fmaxnm", "fminnm", "fnmul"};
            if (opc < 9u) {
                const unsigned rm = (word >> 16) & 0x1fu;
                out.opcode = kOps[opc];
                out.mnemonic = kNames[opc];
                out.access_width = 2;
                out.operand_count = 3;
                set_fp16_reg(out.operands[0], rd);
                set_fp16_reg(out.operands[1], rn);
                set_fp16_reg(out.operands[2], rm);
                return out;
            }
        }
        /* 6d. 3-source FP16 FMA: FMADD/FMSUB/FNMADD/FNMSUB Hd, Hn, Hm, Ha */
        if ((word & 0xffc00000u) == 0x1fc00000u) {
            const unsigned o1 = (word >> 21) & 1u;
            const unsigned o0 = (word >> 15) & 1u;
            const unsigned rm = (word >> 16) & 0x1fu;
            const unsigned ra = (word >> 10) & 0x1fu;
            const unsigned sel = (o1 << 1) | o0;
            static const Opcode kFmaOps[4] = {Opcode::kFmadd, Opcode::kFmsub, Opcode::kFnmadd,
                                              Opcode::kFnmsub};
            static const char *const kFmaNames[4] = {"fmadd", "fmsub", "fnmadd", "fnmsub"};
            out.opcode = kFmaOps[sel];
            out.mnemonic = kFmaNames[sel];
            out.access_width = 2;
            out.operand_count = 4;
            set_fp16_reg(out.operands[0], rd);
            set_fp16_reg(out.operands[1], rn);
            set_fp16_reg(out.operands[2], rm);
            set_fp16_reg(out.operands[3], ra);
            return out;
        }
        /* 6e. FCMP/FCMPE Hn, Hm / #0.0: 0001 1110 111 Rm 00 1000 Rn op2 000 */
        if ((word & 0xffe0fc07u) == 0x1ee02000u) {
            const unsigned rm = (word >> 16) & 0x1fu;
            const bool sig = ((word >> 4) & 1u) != 0;
            const bool zero = ((word >> 3) & 1u) != 0;
            if (!zero || rm == 0) {
                out.opcode = sig ? Opcode::kFcmpe : Opcode::kFcmp;
                out.mnemonic = sig ? "fcmpe" : "fcmp";
                out.sets_flags = true;
                out.access_width = 2;
                out.operand_count = 2;
                set_fp16_reg(out.operands[0], rn);
                if (zero) {
                    out.operands[1].kind = OperandKind::kImm;
                    out.operands[1].imm = 0;
                } else {
                    set_fp16_reg(out.operands[1], rm);
                }
                return out;
            }
        }
        /* 6f. FCCMP/FCCMPE Hn, Hm, #nzcv, cond: 0001 1110 111 Rm cond 01 Rn op nzcv */
        if ((word & 0xffe00c00u) == 0x1ee00400u) {
            const unsigned rm = (word >> 16) & 0x1fu;
            const unsigned cond_bits = (word >> 12) & 0xfu;
            const bool sig = ((word >> 4) & 1u) != 0;
            const unsigned nzcv = word & 0xfu;
            out.opcode = sig ? Opcode::kFccmpe : Opcode::kFccmp;
            out.mnemonic = sig ? "fccmpe" : "fccmp";
            out.cond = static_cast<Cond>(cond_bits);
            out.sets_flags = true;
            out.access_width = 2;
            out.operand_count = 3;
            set_fp16_reg(out.operands[0], rn);
            set_fp16_reg(out.operands[1], rm);
            out.operands[2].kind = OperandKind::kImm;
            out.operands[2].imm = nzcv;
            return out;
        }
        /* 6g. FCSEL Hd, Hn, Hm, cond: 0001 1110 111 Rm cond 11 Rn Rd */
        if ((word & 0xffe00c00u) == 0x1ee00c00u) {
            const unsigned rm = (word >> 16) & 0x1fu;
            const unsigned cond_bits = (word >> 12) & 0xfu;
            out.opcode = Opcode::kFcsel;
            out.mnemonic = "fcsel";
            out.cond = static_cast<Cond>(cond_bits);
            out.access_width = 2;
            out.operand_count = 3;
            set_fp16_reg(out.operands[0], rd);
            set_fp16_reg(out.operands[1], rn);
            set_fp16_reg(out.operands[2], rm);
            return out;
        }
        /* 6h. FP16 <-> GP integer moves and conversions (int):
         * sf 00 11110 11 1 rmode[1:0] opcode[2:0] 000000 Rn Rd */
        if ((word & 0x7fe0fc00u) == 0x1ee00000u) {
            const uint8_t gw = (word >> 31) ? 64u : 32u;
            const unsigned rmode = (word >> 19) & 3u;
            const unsigned opc = (word >> 16) & 7u;
            if (rmode == 0 && (opc == 6u || opc == 7u)) {
                out.opcode = Opcode::kFmov;
                out.mnemonic = "fmov";
                out.access_width = 2;
                out.operand_count = 2;
                if (opc == 7u) {
                    set_fp16_reg(out.operands[0], rd);
                    set_gpr_op(out.operands[1], rn, gw);
                } else {
                    set_gpr_op(out.operands[0], rd, gw);
                    set_fp16_reg(out.operands[1], rn);
                }
                return out;
            }
            if (rmode == 0 && (opc == 2u || opc == 3u)) {
                out.opcode = opc == 2u ? Opcode::kScvtf : Opcode::kUcvtf;
                out.mnemonic = opc == 2u ? "scvtf" : "ucvtf";
                out.access_width = 2;
                out.operand_count = 2;
                set_fp16_reg(out.operands[0], rd);
                set_gpr_op(out.operands[1], rn, gw);
                return out;
            }
            if ((opc == 0u || opc == 1u) || (rmode == 0 && (opc == 4u || opc == 5u))) {
                const bool is_signed = (opc & 1u) == 0;
                uint8_t mode_code = 0; /* 0=Z, 1=A, 2=M, 3=N, 4=P */
                if (opc >= 4u)
                    mode_code = 1u; /* A */
                else if (rmode == 0u)
                    mode_code = 3u; /* N */
                else if (rmode == 1u)
                    mode_code = 4u; /* P */
                else if (rmode == 2u)
                    mode_code = 2u; /* M */
                else
                    mode_code = 0u; /* Z */
                out.opcode = is_signed ? Opcode::kFcvtzs : Opcode::kFcvtzu;
                out.mnemonic = is_signed ? "fcvtzs" : "fcvtzu";
                out.vec_op = mode_code;
                out.access_width = 2;
                out.operand_count = 2;
                set_gpr_op(out.operands[0], rd, gw);
                set_fp16_reg(out.operands[1], rn);
                return out;
            }
        }
        /* 6i. FP16 <-> GP fixed-point conversions:
         * SCVTF/UCVTF: sf 00 11110 11 0 00 01 u scale[5:0] Rn Rd
         * FCVTZS/FCVTZU: sf 00 11110 11 0 11 00 u scale[5:0] Rn Rd */
        if ((word & 0x7ffe0000u) == 0x1ec20000u || (word & 0x7ffe0000u) == 0x1ed80000u) {
            const uint8_t gw = (word >> 31) ? 64u : 32u;
            const bool to_fp = (word & 0x00180000u) == 0;
            const bool is_unsigned = ((word >> 16) & 1u) != 0;
            const uint32_t scale = (word >> 10) & 0x3fu;
            const uint32_t fbits = 64u - scale;
            if (fbits >= 1u && fbits <= gw) {
                out.opcode = to_fp ? (is_unsigned ? Opcode::kUcvtf : Opcode::kScvtf)
                                   : (is_unsigned ? Opcode::kFcvtzu : Opcode::kFcvtzs);
                out.mnemonic = to_fp ? (is_unsigned ? "ucvtf" : "scvtf")
                                     : (is_unsigned ? "fcvtzu" : "fcvtzs");
                out.access_width = 2;
                out.operand_count = 3;
                if (to_fp) {
                    set_fp16_reg(out.operands[0], rd);
                    set_gpr_op(out.operands[1], rn, gw);
                } else {
                    set_gpr_op(out.operands[0], rd, gw);
                    set_fp16_reg(out.operands[1], rn);
                }
                out.operands[2].kind = OperandKind::kImm;
                out.operands[2].imm = fbits;
                return out;
            }
        }
        /* 7. AdvSIMD Vector & Scalar-SIMD FEAT_FP16 (ARMv8.2-FP16, rejected by
         * Capstone 4.0.2; e.g. t178ac 0x0e422400 = `fcmeq v0.4h, v0.4h, v2.4h`). */
        auto set_fp16_vec = [](Operand &o, unsigned reg, uint8_t vas, int elem = -1) {
            o.kind = OperandKind::kVec;
            o.vec = static_cast<uint8_t>(reg);
            o.vec_width = 2;
            o.vas = vas;
            o.vec_index = static_cast<int8_t>(elem);
        };
        /* 7a. Three-same FP16 (vector 4H/8H & scalar H):
         *   vec: 0 Q U 01110 a 1 0 Rm 00 opc3 1 Rn Rd (mask 0x9f60c400 == 0x0e400400)
         *   sca: 0 1 U 11110 a 1 0 Rm 00 opc3 1 Rn Rd (mask 0xdf60c400 == 0x5e400400) */
        const bool fp16_3s_vec = (word & 0x9f60c400u) == 0x0e400400u;
        const bool fp16_3s_sca = (word & 0xdf60c400u) == 0x5e400400u;
        if (fp16_3s_vec || fp16_3s_sca) {
            const unsigned q = (word >> 30) & 1u;
            const unsigned u = (word >> 29) & 1u;
            const unsigned a = (word >> 23) & 1u;
            const unsigned rm = (word >> 16) & 0x1fu;
            const unsigned opc3 = (word >> 11) & 0x7u;
            const uint8_t vas = fp16_3s_sca ? 0u : static_cast<uint8_t>(q ? ARM64_VAS_8H : ARM64_VAS_4H);
            const uint8_t lanes = fp16_3s_sca ? 1u : (q ? 8u : 4u);
            bool matched = true;
            if (fp16_3s_vec && u == 0 && opc3 == 2u) {
                out.opcode = a ? Opcode::kFsub : Opcode::kFadd;
                out.mnemonic = a ? "fsub" : "fadd";
                out.vec_lanes = true;
            } else if (fp16_3s_vec && u == 1 && a == 0 && (opc3 == 3u || opc3 == 7u)) {
                out.opcode = opc3 == 3u ? Opcode::kFmul : Opcode::kFdiv;
                out.mnemonic = opc3 == 3u ? "fmul" : "fdiv";
                out.vec_lanes = true;
            } else if (fp16_3s_vec && u == 0 && opc3 == 1u) {
                out.opcode = Opcode::kVecFpMul;
                out.vec_op = static_cast<uint8_t>(a); /* 0=fmla, 1=fmls */
                out.mnemonic = a ? "fmls" : "fmla";
            } else if (u == 0 && a == 0 && opc3 == 3u) {
                out.opcode = Opcode::kVecFpMul;
                out.vec_op = 3u; /* fmulx */
                out.mnemonic = "fmulx";
            } else if (fp16_3s_vec && u == 0 && (opc3 == 0u || opc3 == 6u)) {
                out.opcode = Opcode::kVecFpMinMax;
                out.vec_op = opc3 == 0u ? (a ? 2u : 3u) : (a ? 0u : 1u); /* 0=fmin,1=fmax,2=fminnm,3=fmaxnm */
                out.mnemonic = opc3 == 0u ? (a ? "fminnm" : "fmaxnm") : (a ? "fmin" : "fmax");
            } else if (u == 1 && a == 1 && opc3 == 2u) {
                out.opcode = Opcode::kVecFpMinMax;
                out.vec_op = 4u; /* fabd */
                out.mnemonic = "fabd";
            } else if ((u == 0 && a == 0 && opc3 == 4u) ||
                       (u == 1 && (opc3 == 4u || opc3 == 5u))) {
                out.opcode = Opcode::kVecFpCmp;
                if (u == 0) { out.vec_op = 0u; out.mnemonic = "fcmeq"; }
                else if (opc3 == 4u && a == 0) { out.vec_op = 1u; out.mnemonic = "fcmge"; }
                else if (opc3 == 4u && a == 1) { out.vec_op = 2u; out.mnemonic = "fcmgt"; }
                else if (opc3 == 5u && a == 0) { out.vec_op = 5u; out.mnemonic = "facge"; }
                else { out.vec_op = 6u; out.mnemonic = "facgt"; }
            } else if (fp16_3s_vec && u == 1 &&
                       ((a == 0 && opc3 == 2u) || opc3 == 0u || opc3 == 6u)) {
                out.opcode = Opcode::kVecFpPair;
                if (opc3 == 2u) { out.vec_op = 0u; out.mnemonic = "faddp"; }
                else if (opc3 == 6u && a == 0) { out.vec_op = 1u; out.mnemonic = "fmaxp"; }
                else if (opc3 == 6u && a == 1) { out.vec_op = 2u; out.mnemonic = "fminp"; }
                else if (opc3 == 0u && a == 0) { out.vec_op = 3u; out.mnemonic = "fmaxnmp"; }
                else { out.vec_op = 4u; out.mnemonic = "fminnmp"; }
            } else if (u == 0 && opc3 == 7u) {
                out.opcode = Opcode::kVecFpRecip;
                out.vec_op = static_cast<uint8_t>(2u + a); /* 2=frecps, 3=frsqrts */
                out.mnemonic = a ? "frsqrts" : "frecps";
            } else {
                matched = false;
            }
            if (matched) {
                out.access_width = 2;
                out.access_count = lanes;
                out.operand_count = 3;
                set_fp16_vec(out.operands[0], rd, vas);
                set_fp16_vec(out.operands[1], rn, vas);
                set_fp16_vec(out.operands[2], rm, vas);
                return out;
            }
        }
        /* 7b. Indexed element FP16 FMLA/FMLS/FMUL/FMULX (vector 4H/8H & scalar H):
         *   vec: 0 Q U 01111 00 L M Rm[3:0] opc[3:0] H 0 Rn Rd
         *   sca: 0 1 U 11111 00 L M Rm[3:0] opc[3:0] H 0 Rn Rd */
        const bool fp16_idx_vec = (word & 0x9fc00400u) == 0x0f000000u;
        const bool fp16_idx_sca = (word & 0xdfc00400u) == 0x5f000000u;
        if (fp16_idx_vec || fp16_idx_sca) {
            const unsigned q = (word >> 30) & 1u;
            const unsigned u = (word >> 29) & 1u;
            const unsigned l = (word >> 21) & 1u;
            const unsigned m = (word >> 20) & 1u;
            const unsigned rm = (word >> 16) & 0xfu; /* V0..V15 */
            const unsigned opc = (word >> 12) & 0xfu;
            const unsigned h = (word >> 11) & 1u;
            int fop = -1;
            const char *mn = nullptr;
            if (u == 0 && opc == 1u) { fop = 0; mn = "fmla"; }
            else if (u == 0 && opc == 5u) { fop = 1; mn = "fmls"; }
            else if (u == 0 && opc == 9u) { fop = 2; mn = "fmul"; }
            else if (u == 1 && opc == 9u) { fop = 3; mn = "fmulx"; }
            if (fop >= 0) {
                const uint8_t vas = fp16_idx_sca ? 0u : static_cast<uint8_t>(q ? ARM64_VAS_8H : ARM64_VAS_4H);
                const uint8_t lanes = fp16_idx_sca ? 1u : (q ? 8u : 4u);
                const int elem = static_cast<int>((h << 2) | (l << 1) | m);
                out.opcode = Opcode::kVecFpMul;
                out.mnemonic = mn;
                out.vec_op = static_cast<uint8_t>(fop);
                out.access_width = 2;
                out.access_count = lanes;
                out.operand_count = 3;
                set_fp16_vec(out.operands[0], rd, vas);
                set_fp16_vec(out.operands[1], rn, vas);
                set_fp16_vec(out.operands[2], rm, 0, elem);
                return out;
            }
        }
        /* 7b2. SQDMULH / SQRDMULH / SQRDMLAH / SQRDMLSH (3-same & indexed, vector & scalar,
         * H/S) and SDOT / UDOT (3-same & indexed, vector 2S/4S).
         * Handled pre-Capstone because Capstone 4.0.2 lacks ARMv8.1 RDMA / ARMv8.2 DotProd
         * and xlt decodes SQDMULH/SQRDMULH directly into Opcode::kVecMul. */
        {
            auto set_int_vec = [](Operand &o, unsigned reg, uint8_t width, uint8_t vas,
                                  int elem = -1) {
                o.kind = OperandKind::kVec;
                o.vec = static_cast<uint8_t>(reg);
                o.vec_width = width;
                o.vas = vas;
                o.vec_index = static_cast<int8_t>(elem);
            };
            /* 3-same vector (0 Q U 01110 sz b21 Rm opc5 1 Rn Rd) and scalar (0 1 U 11110 ...) */
            const bool sq_3s_vec = (word & 0x9f000400u) == 0x0e000400u;
            const bool sq_3s_sca = (word & 0xdf000400u) == 0x5e000400u;
            if (sq_3s_vec || sq_3s_sca) {
                const unsigned q = (word >> 30) & 1u;
                const unsigned u = (word >> 29) & 1u;
                const unsigned sz = (word >> 22) & 3u;
                const unsigned b21 = (word >> 21) & 1u;
                const unsigned rm = (word >> 16) & 0x1fu;
                const unsigned opc5 = (word >> 11) & 0x1fu;
                int vop = -1;
                const char *mn = nullptr;
                if ((sz == 1u || sz == 2u) && b21 == 1u && opc5 == 0x16u) {
                    vop = u ? 4 : 3;
                    mn = u ? "sqrdmulh" : "sqdmulh";
                } else if ((sz == 1u || sz == 2u) && u == 1u && b21 == 0u &&
                           (opc5 == 0x10u || opc5 == 0x11u)) {
                    vop = (opc5 == 0x10u) ? 5 : 6;
                    mn = (opc5 == 0x10u) ? "sqrdmlah" : "sqrdmlsh";
                } else if (sq_3s_vec && sz == 2u && b21 == 0u && opc5 == 0x12u) {
                    vop = u ? 8 : 7;
                    mn = u ? "udot" : "sdot";
                }
                if (vop >= 0) {
                    const uint8_t eb = (sz == 1u) ? 2u : 4u;
                    const uint8_t lanes =
                        sq_3s_sca ? 1u : static_cast<uint8_t>((q ? 16u : 8u) / eb);
                    const uint8_t vas =
                        sq_3s_sca
                            ? 0u
                            : static_cast<uint8_t>(
                                  sz == 1u ? (q ? ARM64_VAS_8H : ARM64_VAS_4H)
                                           : (q ? ARM64_VAS_4S : ARM64_VAS_2S));
                    const uint8_t src_vas =
                        (vop == 7 || vop == 8)
                            ? static_cast<uint8_t>(q ? ARM64_VAS_16B : ARM64_VAS_8B)
                            : vas;
                    const uint8_t src_w = (vop == 7 || vop == 8) ? 1u : eb;
                    out.opcode = Opcode::kVecMul;
                    out.mnemonic = mn;
                    out.vec_op = static_cast<uint8_t>(vop);
                    out.access_width = eb;
                    out.access_count = lanes;
                    out.operand_count = 3;
                    set_int_vec(out.operands[0], rd, eb, vas);
                    set_int_vec(out.operands[1], rn, src_w, src_vas);
                    set_int_vec(out.operands[2], rm, src_w, src_vas);
                    return out;
                }
            }
            /* Indexed element vector (0 Q U 01111 sz L M Rm[3:0] opc4 H 0 Rn Rd) and scalar */
            const bool sq_idx_vec = (word & 0x9f000400u) == 0x0f000000u;
            const bool sq_idx_sca = (word & 0xdf000400u) == 0x5f000000u;
            if (sq_idx_vec || sq_idx_sca) {
                const unsigned q = (word >> 30) & 1u;
                const unsigned u = (word >> 29) & 1u;
                const unsigned sz = (word >> 22) & 3u;
                const unsigned l = (word >> 21) & 1u;
                const unsigned m = (word >> 20) & 1u;
                const unsigned rm4 = (word >> 16) & 0xfu;
                const unsigned opc4 = (word >> 12) & 0xfu;
                const unsigned h = (word >> 11) & 1u;
                int vop = -1;
                const char *mn = nullptr;
                if ((sz == 1u || sz == 2u) && u == 0u && (opc4 == 0xcu || opc4 == 0xdu)) {
                    vop = (opc4 == 0xcu) ? 3 : 4;
                    mn = (opc4 == 0xcu) ? "sqdmulh" : "sqrdmulh";
                } else if ((sz == 1u || sz == 2u) && u == 1u && (opc4 == 0xdu || opc4 == 0xfu)) {
                    vop = (opc4 == 0xdu) ? 5 : 6;
                    mn = (opc4 == 0xdu) ? "sqrdmlah" : "sqrdmlsh";
                } else if (sq_idx_vec && sz == 2u && opc4 == 0xeu) {
                    vop = u ? 8 : 7;
                    mn = u ? "udot" : "sdot";
                }
                if (vop >= 0) {
                    const uint8_t eb = (sz == 1u) ? 2u : 4u;
                    const uint8_t lanes =
                        sq_idx_sca ? 1u : static_cast<uint8_t>((q ? 16u : 8u) / eb);
                    const uint8_t vas =
                        sq_idx_sca
                            ? 0u
                            : static_cast<uint8_t>(
                                  sz == 1u ? (q ? ARM64_VAS_8H : ARM64_VAS_4H)
                                           : (q ? ARM64_VAS_4S : ARM64_VAS_2S));
                    const uint8_t src_vas =
                        (vop == 7 || vop == 8)
                            ? static_cast<uint8_t>(q ? ARM64_VAS_16B : ARM64_VAS_8B)
                            : vas;
                    const uint8_t src_w = (vop == 7 || vop == 8) ? 1u : eb;
                    const unsigned rm = (sz == 1u) ? rm4 : ((m << 4) | rm4);
                    const int elem = static_cast<int>(
                        (sz == 1u) ? ((h << 2) | (l << 1) | m) : ((h << 1) | l));
                    out.opcode = Opcode::kVecMul;
                    out.mnemonic = mn;
                    out.vec_op = static_cast<uint8_t>(vop);
                    out.access_width = eb;
                    out.access_count = lanes;
                    out.operand_count = 3;
                    set_int_vec(out.operands[0], rd, eb, vas);
                    set_int_vec(out.operands[1], rn, src_w, src_vas);
                    set_int_vec(out.operands[2], rm, eb, 0u, elem);
                    return out;
                }
            }
        }
        /* 7c. Two-reg misc FP16 (vector 4H/8H & scalar H):
         *   vec: 0 Q U 01110 a 111100 opc5 10 Rn Rd (mask 0x9f7e0c00 == 0x0e780800)
         *   sca: 0 1 U 11110 a 111100 opc5 10 Rn Rd (mask 0xdf7e0c00 == 0x5e780800) */
        const bool fp16_2r_vec = (word & 0x9f7e0c00u) == 0x0e780800u;
        const bool fp16_2r_sca = (word & 0xdf7e0c00u) == 0x5e780800u;
        if (fp16_2r_vec || fp16_2r_sca) {
            const unsigned q = (word >> 30) & 1u;
            const unsigned u = (word >> 29) & 1u;
            const unsigned a = (word >> 23) & 1u;
            const unsigned opc5 = (word >> 12) & 0x1fu;
            const uint8_t vas = fp16_2r_sca ? 0u : static_cast<uint8_t>(q ? ARM64_VAS_8H : ARM64_VAS_4H);
            const uint8_t lanes = fp16_2r_sca ? 1u : (q ? 8u : 4u);
            bool matched = true;
            if (a == 1 && (opc5 == 0x0cu || opc5 == 0x0du || (opc5 == 0x0eu && u == 0))) {
                out.opcode = Opcode::kVecFpCmp;
                if (opc5 == 0x0cu && u == 0) { out.vec_op = 2u; out.mnemonic = "fcmgt"; }
                else if (opc5 == 0x0cu && u == 1) { out.vec_op = 1u; out.mnemonic = "fcmge"; }
                else if (opc5 == 0x0du && u == 0) { out.vec_op = 0u; out.mnemonic = "fcmeq"; }
                else if (opc5 == 0x0du && u == 1) { out.vec_op = 3u; out.mnemonic = "fcmle"; }
                else { out.vec_op = 4u; out.mnemonic = "fcmlt"; }
            } else if (fp16_2r_vec && a == 1 && opc5 == 0x0fu) {
                out.opcode = u ? Opcode::kFneg : Opcode::kFabs;
                out.mnemonic = u ? "fneg" : "fabs";
                out.vec_lanes = true;
            } else if (fp16_2r_vec && u == 1 && a == 1 && opc5 == 0x1fu) {
                out.opcode = Opcode::kFsqrt;
                out.mnemonic = "fsqrt";
                out.vec_lanes = true;
            } else if (fp16_2r_sca && u == 0 && a == 1 && opc5 == 0x1fu) {
                out.opcode = Opcode::kVecFpRecip;
                out.vec_op = 4u; /* frecpx */
                out.mnemonic = "frecpx";
            } else if (fp16_2r_vec && (opc5 == 0x18u || opc5 == 0x19u) &&
                       !(u == 1 && a == 1 && opc5 == 0x18u)) {
                out.vec_lanes = true;
                if (u == 0 && a == 0 && opc5 == 0x18u) { out.opcode = Opcode::kFrintn; out.mnemonic = "frintn"; }
                else if (u == 0 && a == 1 && opc5 == 0x18u) { out.opcode = Opcode::kFrintp; out.mnemonic = "frintp"; }
                else if (u == 0 && a == 0 && opc5 == 0x19u) { out.opcode = Opcode::kFrintm; out.mnemonic = "frintm"; }
                else if (u == 0 && a == 1 && opc5 == 0x19u) { out.opcode = Opcode::kFrintz; out.mnemonic = "frintz"; }
                else if (u == 1 && a == 0 && opc5 == 0x18u) { out.opcode = Opcode::kFrinta; out.mnemonic = "frinta"; }
                else if (u == 1 && a == 0 && opc5 == 0x19u) { out.opcode = Opcode::kFrintx; out.mnemonic = "frintx"; }
                else { out.opcode = Opcode::kFrinti; out.mnemonic = "frinti"; }
            } else if (a == 0 && opc5 == 0x1du) {
                out.opcode = u ? Opcode::kUcvtf : Opcode::kScvtf;
                out.mnemonic = u ? "ucvtf" : "scvtf";
                out.vec_lanes = fp16_2r_vec;
                out.vec_scalar = fp16_2r_sca;
            } else if (a == 1 && opc5 == 0x1du) {
                out.opcode = Opcode::kVecFpRecip;
                out.vec_op = static_cast<uint8_t>(u); /* 0=frecpe, 1=frsqrte */
                out.mnemonic = u ? "frsqrte" : "frecpe";
            } else if (opc5 == 0x1au || opc5 == 0x1bu || (opc5 == 0x1cu && a == 0)) {
                out.opcode = u ? Opcode::kFcvtzu : Opcode::kFcvtzs;
                out.vec_lanes = fp16_2r_vec;
                out.vec_scalar = fp16_2r_sca;
                if (opc5 == 0x1au && a == 0) { out.vec_op = 3u; out.mnemonic = u ? "fcvtnu" : "fcvtns"; }
                else if (opc5 == 0x1au && a == 1) { out.vec_op = 4u; out.mnemonic = u ? "fcvtpu" : "fcvtps"; }
                else if (opc5 == 0x1bu && a == 0) { out.vec_op = 2u; out.mnemonic = u ? "fcvtmu" : "fcvtms"; }
                else if (opc5 == 0x1bu && a == 1) { out.vec_op = 0u; out.mnemonic = u ? "fcvtzu" : "fcvtzs"; }
                else { out.vec_op = 1u; out.mnemonic = u ? "fcvtau" : "fcvtas"; }
            } else {
                matched = false;
            }
            if (matched) {
                out.access_width = 2;
                out.access_count = lanes;
                out.operand_count = 2;
                set_fp16_vec(out.operands[0], rd, vas);
                set_fp16_vec(out.operands[1], rn, vas);
                return out;
            }
        }
        /* 7d. Shift-by-immediate fixed-point FP16 SCVTF/UCVTF/FCVTZS/FCVTZU
         * (immh=001x -> imm7 in 16..31, fbits = 32 - imm7):
         *   vec: 0 Q U 011110 001 imm4 111001/111111 Rn Rd
         *   sca: 0 1 U 111110 001 imm4 111001/111111 Rn Rd */
        const bool fp16_fix_vec = (word & 0x9ff0e400u) == 0x0f10e400u;
        const bool fp16_fix_sca = (word & 0xdff0e400u) == 0x5f10e400u;
        if (fp16_fix_vec || fp16_fix_sca) {
            const unsigned op15 = word & 0xfc00u;
            if (op15 == 0xe400u || op15 == 0xfc00u) {
                const unsigned q = (word >> 30) & 1u;
                const unsigned u = (word >> 29) & 1u;
                const unsigned imm7 = (word >> 16) & 0x7fu;
                const uint32_t fbits = 32u - imm7;
                const bool to_fp = (op15 == 0xe400u);
                const uint8_t vas =
                    fp16_fix_sca ? 0u : static_cast<uint8_t>(q ? ARM64_VAS_8H : ARM64_VAS_4H);
                out.opcode = to_fp ? (u ? Opcode::kUcvtf : Opcode::kScvtf)
                                   : (u ? Opcode::kFcvtzu : Opcode::kFcvtzs);
                out.mnemonic = to_fp ? (u ? "ucvtf" : "scvtf") : (u ? "fcvtzu" : "fcvtzs");
                out.vec_lanes = fp16_fix_vec;
                out.vec_scalar = fp16_fix_sca;
                out.access_width = 2;
                out.access_count = fp16_fix_sca ? 1u : (q ? 8u : 4u);
                out.operand_count = 3;
                set_fp16_vec(out.operands[0], rd, vas);
                set_fp16_vec(out.operands[1], rn, vas);
                out.operands[2].kind = OperandKind::kImm;
                out.operands[2].imm = fbits;
                return out;
            }
        }
        /* 7e. Scalar pairwise (.2H) and across-lanes (.4H/.8H) FP16:
         *   sca pair: 010 11110 op23 0110000 op15 Rn Rd (mask 0xff7fcc00 == 0x5e30c800)
         *   across:   0 Q 0 01110 op23 0110000 op15 Rn Rd (mask 0xbf7fcc00 == 0x0e30c800) */
        const bool fp16_spair = (word & 0xff7fcc00u) == 0x5e30c800u;
        const bool fp16_across = (word & 0xbf7fcc00u) == 0x0e30c800u;
        if (fp16_spair || fp16_across) {
            const unsigned q = (word >> 30) & 1u;
            const unsigned op23 = (word >> 23) & 1u;
            const unsigned op15 = word & 0xfc00u;
            int pop = -1;
            const char *mn = nullptr;
            if (fp16_spair && op23 == 0 && op15 == 0xd800u) { pop = 0; mn = "faddp"; }
            else if (op23 == 0 && op15 == 0xf800u) { pop = 1; mn = fp16_spair ? "fmaxp" : "fmaxv"; }
            else if (op23 == 1 && op15 == 0xf800u) { pop = 2; mn = fp16_spair ? "fminp" : "fminv"; }
            else if (op23 == 0 && op15 == 0xc800u) { pop = 3; mn = fp16_spair ? "fmaxnmp" : "fmaxnmv"; }
            else if (op23 == 1 && op15 == 0xc800u) { pop = 4; mn = fp16_spair ? "fminnmp" : "fminnmv"; }
            if (pop >= 0) {
                out.opcode = Opcode::kVecFpPair;
                out.mnemonic = mn;
                out.vec_op = static_cast<uint8_t>(pop);
                out.access_width = 2;
                out.access_count = fp16_spair ? 2u : (q ? 8u : 4u);
                out.operand_count = 2;
                set_fp16_vec(out.operands[0], rd, 0);
                set_fp16_vec(out.operands[1], rn, 0);
                return out;
            }
        }
        /* 7f. Vector modified immediate FMOV vD.4h/8h, #imm:
         *   0 Q 0 0111100000 a b c 111111 d e f g h Rd (mask 0xbff8fc00 == 0x0f00fc00) */
        if ((word & 0xbff8fc00u) == 0x0f00fc00u) {
            const unsigned q = (word >> 30) & 1u;
            const uint8_t imm8 =
                static_cast<uint8_t>((((word >> 16) & 0x7u) << 5) | ((word >> 5) & 0x1fu));
            const uint16_t sign = static_cast<uint16_t>((imm8 >> 7) & 1u);
            const uint16_t b = static_cast<uint16_t>((imm8 >> 6) & 1u);
            const uint16_t exp5 = static_cast<uint16_t>(
                ((b ^ 1u) << 4) | (b << 3) | (b << 2) | ((imm8 >> 4) & 0x3u));
            const uint16_t frac10 = static_cast<uint16_t>((imm8 & 0xfu) << 6);
            const uint16_t fp16_bits = static_cast<uint16_t>((sign << 15) | (exp5 << 10) | frac10);
            out.opcode = Opcode::kVecFmovImm;
            out.mnemonic = "fmov";
            out.access_width = 2;
            out.access_count = q ? 8u : 4u;
            out.operand_count = 2;
            set_fp16_vec(out.operands[0], rd, static_cast<uint8_t>(q ? ARM64_VAS_8H : ARM64_VAS_4H));
            out.operands[1].kind = OperandKind::kImm;
            out.operands[1].imm = fp16_bits;
            return out;
        }
    }
    uint8_t bytes[4] = {
        static_cast<uint8_t>(word),
        static_cast<uint8_t>(word >> 8),
        static_cast<uint8_t>(word >> 16),
        static_cast<uint8_t>(word >> 24),
    };
    const uint8_t *code = bytes;
    size_t size = sizeof(bytes);
    uint64_t address = pc;
    /* SXT{B,H,W} (SBFM, opc==0) and UXT{B,H} (UBFM, opc==2) with immr==0:
     * Capstone emits only two operands for these aliases, while the neutral
     * model (lift and P2) expect Rd,Rn,lsb,width. */
    {
        const unsigned sf = word >> 31;
        const unsigned opc = (word >> 29) & 0x3u;
        const unsigned bits = sf ? 64u : 32u;
        if ((opc == 0u || opc == 2u) && ((word >> 16) & (bits - 1u)) == 0u &&
            decode_bitfield_alias(word, &out)) {
            return out;
        }
    }

    if (cs_disasm_iter(state.handle, &code, &size, &address, state.insn) == 0 ||
        state.insn->size != 4) {
        /* Unallocated HINT encodings (0xd503201f | imm7 << 5) are
         * architecturally no-ops; capstone 4.0.2 fails on imm7 >= 7 (the
         * Darwin kernel uses `hint #0x45`) and the OS-visible semantics are
         * "no operation", matching QEMU.  The allocated low values
         * (nop/yield/wfe/wfi/sev/sevl) still decode through capstone above. */
        if ((word & 0xfffff01fu) == 0xd503201fu) {
            out.opcode = Opcode::kNop;
            out.mnemonic = "hint";
            out.operand_count = 0;
            return out;
        }
        if (decode_bitfield_alias(word, &out)) {
            return out;
        }
        if (decode_fp_minmax_nm(word, &out)) {
            out.unsupported = false;
            return out;
        }
        if (decode_lse(word, &out)) {
            out.unsupported = false;
            return out;
        }
        /* Nothing in the encoding space matches a known or hand-decoded class.
         * LSE encodings that we deliberately reject (CASP/LDAPR) are valid
         * instructions and must stay host traps; everything else is an
         * architecturally undefined encoding (UDF, the Apple 0xe7ffdeff
         * sentinel, unallocated space).  P2 turns that into EC 0x00. */
        const unsigned lse_class = word & 0x3f000000u;
        /* Valid-but-unimplemented LSE space stays a host trap: 0x38000000 is
         * the LDAPR/SWP class; 0x08000000 with bit 23 set is the CAS class.
         * Everything else here (including malformed CASP) is undefined. */
        const bool reserved_lse =
            lse_class == 0x38000000u ||
            (lse_class == 0x08000000u && ((word >> 23) & 1u) != 0);
        out.undefined_encoding = !reserved_lse;
        out.unsupported = true;
        return out;
    }

    const cs_insn *ci = state.insn;
    const cs_arm64 &detail = ci->detail->arm64;

    Opcode opcode = map_opcode(ci->id);
    if (std::strstr(ci->mnemonic, "umov") != nullptr)
        opcode = Opcode::kUmov;
    if (opcode == Opcode::kB && detail.cc != ARM64_CC_INVALID) {
        opcode = Opcode::kBCond;
    }
    if (opcode == Opcode::kUnsupported) {
        out.unsupported = true;
        return out;
    }
    out.opcode = opcode;
    out.mnemonic = opcode_name(opcode);
    out.mul_signed = ci->id == ARM64_INS_SMADDL || ci->id == ARM64_INS_SMSUBL;
    out.cond = map_cond(detail.cc);
    switch (ci->id) {
    case ARM64_INS_CMEQ: out.vec_op = 0; break;
    case ARM64_INS_CMGE: out.vec_op = 1; break;
    case ARM64_INS_CMGT: out.vec_op = 2; break;
    case ARM64_INS_CMHI: out.vec_op = 3; break;
    case ARM64_INS_CMHS: out.vec_op = 4; break;
    case ARM64_INS_CMTST: out.vec_op = 5; break;
    case ARM64_INS_CMLE: out.vec_op = 6; break;
    case ARM64_INS_CMLT: out.vec_op = 7; break;
    case ARM64_INS_SQABS: out.vec_op = 0; break;
    case ARM64_INS_SQNEG: out.vec_op = 1; break;
    case ARM64_INS_SABD: out.vec_op = 0; break;
    case ARM64_INS_UABD: out.vec_op = 1; break;
    case ARM64_INS_SABA: out.vec_op = 2; break;
    case ARM64_INS_UABA: out.vec_op = 3; break;
    case ARM64_INS_SQSHRN: case ARM64_INS_SQSHRN2: out.vec_op = 12; break;
    case ARM64_INS_UQSHRN: case ARM64_INS_UQSHRN2: out.vec_op = 13; break;
    case ARM64_INS_SQRSHRN: case ARM64_INS_SQRSHRN2: out.vec_op = 14; break;
    case ARM64_INS_UQRSHRN: case ARM64_INS_UQRSHRN2: out.vec_op = 15; break;
    case ARM64_INS_SHA256SU0: out.vec_op = 0; break;
    case ARM64_INS_SHA256SU1: out.vec_op = 1; break;
    case ARM64_INS_SHA256H: out.vec_op = 2; break;
    case ARM64_INS_SHA256H2: out.vec_op = 3; break;
    case ARM64_INS_SHA1C: out.vec_op = 4; break;
    case ARM64_INS_SHA1P: out.vec_op = 5; break;
    case ARM64_INS_SHA1M: out.vec_op = 6; break;
    case ARM64_INS_SHA1H: out.vec_op = 7; break;
    case ARM64_INS_SHA1SU0: out.vec_op = 8; break;
    case ARM64_INS_SHA1SU1: out.vec_op = 9; break;
    case ARM64_INS_AESE: out.vec_op = 10; break;
    case ARM64_INS_AESD: out.vec_op = 11; break;
    case ARM64_INS_AESMC: out.vec_op = 12; break;
    case ARM64_INS_AESIMC: out.vec_op = 13; break;
    case ARM64_INS_PMULL: out.vec_op = 0; break;
    case ARM64_INS_PMULL2: out.vec_op = 1; break;
    case ARM64_INS_CRC32B: out.vec_op = 0; break;
    case ARM64_INS_CRC32H: out.vec_op = 1; break;
    case ARM64_INS_CRC32W: out.vec_op = 2; break;
    case ARM64_INS_CRC32X: out.vec_op = 3; break;
    case ARM64_INS_CRC32CB: out.vec_op = 4; break;
    case ARM64_INS_CRC32CH: out.vec_op = 5; break;
    case ARM64_INS_CRC32CW: out.vec_op = 6; break;
    case ARM64_INS_CRC32CX: out.vec_op = 7; break;
    default: break;
    }
    if (opcode == Opcode::kNop) {
        out.operand_count = 0;
        return out;
    }
    if (ci->id == ARM64_INS_UBFIZ || ci->id == ARM64_INS_SBFIZ || ci->id == ARM64_INS_UXTB ||
        ci->id == ARM64_INS_UXTH || ci->id == ARM64_INS_UXTW || ci->id == ARM64_INS_SXTB ||
        ci->id == ARM64_INS_SXTH || ci->id == ARM64_INS_SXTW) {
        out.bitfield_insert = true;
    }

    if (detail.op_count > kMaxOperands) {
        out.unsupported = true;
        return out;
    }

    for (uint8_t i = 0; i < detail.op_count; ++i) {
        const cs_arm64_op &src = detail.operands[i];
        Operand &dst = out.operands[out.operand_count];
        switch (src.type) {
        case ARM64_OP_REG: {
            const int vec = map_vec_reg(src.reg);
            if (vec >= 0) {
                dst.kind = OperandKind::kVec;
                dst.vec = static_cast<uint8_t>(vec);
                dst.vec_width = static_cast<uint8_t>(map_vec_width(src.reg));
                dst.vas = static_cast<uint8_t>(src.vas);
                dst.vec_index = static_cast<int8_t>(src.vector_index);
                copy_shift_extend(&dst, src);
                break;
            }
            dst.kind = OperandKind::kReg;
            dst.reg = map_reg(src.reg);
            if (!dst.reg.valid()) {
                out.unsupported = true;
                return out;
            }
            copy_shift_extend(&dst, src);
            break;
        }
        case ARM64_OP_IMM:
            dst.kind = OperandKind::kImm;
            dst.imm = static_cast<uint64_t>(src.imm);
            copy_shift_extend(&dst, src);
            break;
        case ARM64_OP_FP: {
            dst.kind = OperandKind::kImm;
            std::memcpy(&dst.imm, &src.fp, sizeof(dst.imm));
            break;
        }
        case ARM64_OP_MEM:
            dst.kind = OperandKind::kMem;
            dst.base = map_reg(src.mem.base);
            if (!dst.base.valid()) {
                out.unsupported = true;
                return out;
            }
            if (src.mem.index != ARM64_REG_INVALID) {
                dst.index = map_reg(src.mem.index);
                if (!dst.index.valid()) {
                    out.unsupported = true;
                    return out;
                }
            }
            dst.disp = src.mem.disp;
            copy_shift_extend(&dst, src);
            break;
        case ARM64_OP_REG_MRS:
        case ARM64_OP_REG_MSR:
            dst.kind = OperandKind::kSysReg;
            dst.sysreg = static_cast<uint16_t>(src.sys);
            break;
        case ARM64_OP_PSTATE:
            dst.kind = OperandKind::kPstate;
            dst.pstate = static_cast<uint16_t>(src.pstate);
            break;
        case ARM64_OP_SYS:
            if (out.opcode != Opcode::kTlbi && out.opcode != Opcode::kDc &&
                out.opcode != Opcode::kIc && out.opcode != Opcode::kAt) {
                out.unsupported = true;
                return out;
            }
            dst.kind = OperandKind::kImm;
            dst.imm = src.sys;
            break;
        case ARM64_OP_PREFETCH:
            dst.kind = OperandKind::kImm;
            dst.imm = static_cast<uint64_t>(src.prefetch);
            break;
        case ARM64_OP_BARRIER:
            if (out.opcode != Opcode::kIsb && out.opcode != Opcode::kDsb &&
                out.opcode != Opcode::kDmb) {
                out.unsupported = true;
                return out;
            }
            dst.kind = OperandKind::kImm;
            dst.imm = src.barrier;
            break;
        default:
            /* FP/SIMD and remaining operand classes are outside the P2 subset. */
            out.unsupported = true;
            return out;
        }
        ++out.operand_count;
    }

    /* M1.22: FMADD/FMSUB scalar (S/D) four-register form.  capstone reports the
     * operands as S/D registers; the P2 model needs d,n,m,a plus the element width. */
    if (out.opcode == Opcode::kFmadd || out.opcode == Opcode::kFmsub ||
        out.opcode == Opcode::kFnmadd || out.opcode == Opcode::kFnmsub) {
        if (out.operand_count != 4 || out.operands[0].kind != OperandKind::kVec ||
            out.operands[1].kind != OperandKind::kVec ||
            out.operands[2].kind != OperandKind::kVec ||
            out.operands[3].kind != OperandKind::kVec ||
            (out.operands[0].vec_width != 4 && out.operands[0].vec_width != 8)) {
            out.unsupported = true;
            return out;
        }
        out.access_width = out.operands[0].vec_width;
        out.unsupported = false;
        return out;
    }

    /* Mnemonic aliases whose XZR operand capstone omits.  MNEG Rd,Rn,Rm is
     * MSUB Rd,Rn,Rm,XZR; NGC Rd,Rm is SBC Rd,XZR,Rm; NGCS (flags-setting) shares the
     * SBC opcode because the engine always forms the carry flags.  Synthesise the
     * architectural XZR source so the engines stay on the regular paths. */
    if (out.opcode == Opcode::kMsub && ci->id == ARM64_INS_MNEG) {
        if (out.operand_count != 3 || out.operands[0].kind != OperandKind::kReg) {
            out.unsupported = true;
            return out;
        }
        Operand zero;
        zero.kind = OperandKind::kReg;
        zero.reg.gpr = Gpr::kZr;
        zero.reg.width = out.operands[0].reg.width;
        out.operands[3] = zero;
        out.operand_count = 4;
    }
    if (out.opcode == Opcode::kSbc && (ci->id == ARM64_INS_NGC || ci->id == ARM64_INS_NGCS)) {
        if (out.operand_count != 2 || out.operands[0].kind != OperandKind::kReg ||
            out.operands[1].kind != OperandKind::kReg) {
            out.unsupported = true;
            return out;
        }
        Operand zero;
        zero.kind = OperandKind::kReg;
        zero.reg.gpr = Gpr::kZr;
        zero.reg.width = out.operands[0].reg.width;
        out.operands[2] = out.operands[1];
        out.operands[1] = zero;
        out.operand_count = 3;
    }

    if (out.opcode == Opcode::kAt) {
        const unsigned sel = at_selector(word);
        if (sel == ~0u || out.operand_count != 2 ||
            out.operands[0].kind != OperandKind::kImm ||
            out.operands[1].kind != OperandKind::kReg || !out.operands[1].reg.valid()) {
            out.unsupported = true;
            return out;
        }
        static const char *names[] = {"at s1e1r", "at s1e1w", "at s1e0r", "at s1e0w",
                                      "at s1e2r", "at s1e2w", "at s12e1r", "at s12e1w",
                                      "at s12e0r", "at s12e0w"};
        /* The engine models no EL2 stage-1 tables and no stage-2 translation; S1E2* and
         * S12E0* are explicit traps rather than silently wrong translations.  S12E1* is
         * the stage-1 walk with stage 2 disabled and is handled like S1E1*. */
        if (sel == 4u || sel == 5u || sel == 8u || sel == 9u) {
            out.unsupported = true;
            return out;
        }
        out.at_op = sel;
        out.mnemonic = names[sel];
        out.unsupported = false;
        return out;
    }

    /* `add/sub d0,d0,d2` (also the S forms) are the AdvSIMD *scalar* integer
     * add/subtract encodings (ADR 0x5EE2/0x5EA2 class, GNU prints them as
     * scalar add/sub).  capstone 4.0.2 reports integer ADD/SUB with three
     * VAS-less vector operands; route them back to the integer vector path as
     * a one-element scalar operation.  TCG oracle (fpscalar2) confirms integer
     * (modular) semantics with the upper bits zeroed, not FP arithmetic. */
    if ((out.opcode == Opcode::kAdd || out.opcode == Opcode::kSub) && out.operand_count == 3 &&
        out.operands[0].kind == OperandKind::kVec && out.operands[1].kind == OperandKind::kVec &&
        out.operands[2].kind == OperandKind::kVec && out.operands[0].vas == 0 &&
        out.operands[1].vas == 0 && out.operands[2].vas == 0 &&
        (out.operands[0].vec_width == 4 || out.operands[0].vec_width == 8) &&
        out.operands[1].vec_width == out.operands[0].vec_width &&
        out.operands[2].vec_width == out.operands[0].vec_width) {
        out.opcode = out.opcode == Opcode::kAdd ? Opcode::kVecAdd : Opcode::kVecSub;
        out.mnemonic = opcode_name(out.opcode);
        out.access_width = out.operands[0].vec_width;
        out.access_count = 1;
        return out;
    }

    /* Convert scalar opcode forms to their vector semantics when the operands are SIMD. */
    {
        const bool v0 = out.operand_count > 0 && out.operands[0].kind == OperandKind::kVec;
        const bool v1 = out.operand_count > 1 && out.operands[1].kind == OperandKind::kVec;
        const bool v2 = out.operand_count > 2 && out.operands[2].kind == OperandKind::kVec;
        const unsigned eb = v0 ? vec_elem_bytes(out.operands[0].vas) : 0;
        const unsigned lanes = v0 ? vec_lanes(out.operands[0].vas) : 0;
        bool upper = false;
        switch (ci->id) {
        case ARM64_INS_SMULL2: case ARM64_INS_UMULL2: case ARM64_INS_SMLAL2:
        case ARM64_INS_UMLAL2: case ARM64_INS_SMLSL2: case ARM64_INS_UMLSL2:
        case ARM64_INS_SQDMULL2: case ARM64_INS_SQDMLAL2: case ARM64_INS_SQDMLSL2:
        case ARM64_INS_SABDL2: case ARM64_INS_UABDL2:
        case ARM64_INS_SABAL2: case ARM64_INS_UABAL2:
        case ARM64_INS_SADDL2: case ARM64_INS_UADDL2: case ARM64_INS_SSUBL2:
        case ARM64_INS_USUBL2: case ARM64_INS_SADDW2: case ARM64_INS_UADDW2:
        case ARM64_INS_SSUBW2: case ARM64_INS_USUBW2: case ARM64_INS_SSHLL2:
        case ARM64_INS_USHLL2: case ARM64_INS_XTN2: case ARM64_INS_SQXTN2:
        case ARM64_INS_SQXTUN2: case ARM64_INS_UQXTN2:
        case ARM64_INS_ADDHN2: case ARM64_INS_RADDHN2:
        case ARM64_INS_SUBHN2: case ARM64_INS_RSUBHN2:
        case ARM64_INS_SHRN2: case ARM64_INS_RSHRN2:
        case ARM64_INS_SHLL2:
        case ARM64_INS_SQSHRN2: case ARM64_INS_UQSHRN2:
        case ARM64_INS_SQRSHRN2: case ARM64_INS_UQRSHRN2:
        case ARM64_INS_SQSHRUN2: case ARM64_INS_SQRSHRUN2:
            upper = true;
            break;
        default:
            break;
        }
        /* sadalp/uadalp: narrow source arrangement, destination is twice as wide. */
        if (out.opcode == Opcode::kVecAdalp) {
            const unsigned seb = out.operand_count == 2 ? vec_elem_bytes(out.operands[1].vas) : 0;
            const unsigned slanes = out.operand_count == 2 ? vec_lanes(out.operands[1].vas) : 0;
            const bool ok = out.operand_count == 2 && v0 && v1 && seb != 0 && slanes != 0 &&
                            (seb == 1u || seb == 2u || seb == 4u) &&
                            vec_elem_bytes(out.operands[0].vas) == 2u * seb &&
                            slanes * seb == (vec_is_64(out.operands[1].vas) ? 8u : 16u);
            if (!ok) {
                out.unsupported = true;
                return out;
            }
            /* saddlp/uaddlp share the shape but overwrite the destination; op bit 1
             * tells xlt_vec_adalp not to accumulate. */
            const bool pair = ci->id == ARM64_INS_SADDLP || ci->id == ARM64_INS_UADDLP;
            const bool uns = ci->id == ARM64_INS_UADALP || ci->id == ARM64_INS_UADDLP;
            out.mnemonic = pair ? (uns ? "uaddlp" : "saddlp")
                                : (uns ? "uadalp" : "sadalp");
            out.vec_op = static_cast<uint8_t>((uns ? 1 : 0) | (pair ? 2 : 0));
            out.access_width = static_cast<uint8_t>(seb);
            out.access_count = static_cast<uint8_t>(slanes);
            return out;
        }

        /* tbl/tbx: Vd, one to four 16-byte table registers, Vm index. */
        if (out.opcode == Opcode::kVecTbl) {
            bool ok = out.operand_count >= 3 && out.operand_count <= 6;
            for (uint8_t i = 0; ok && i < out.operand_count; ++i)
                ok = out.operands[i].kind == OperandKind::kVec;
            if (!ok) {
                out.unsupported = true;
                return out;
            }
            const bool wide = !vec_is_64(out.operands[0].vas);
            out.mnemonic = ci->id == ARM64_INS_TBX ? "tbx" : "tbl";
            out.vec_op = ci->id == ARM64_INS_TBX ? 1 : 0;
            out.access_width = static_cast<uint8_t>(wide ? 16 : 8);
            return out;
        }

        /* zip/uzp/trn and vector rev share the plain three/two vector register shape. */
        if (out.opcode == Opcode::kVecZip) {
            const unsigned zeb = v0 ? vec_elem_bytes(out.operands[0].vas) : 0;
            const unsigned zlanes = v0 ? vec_lanes(out.operands[0].vas) : 0;
            const bool ok = out.operand_count == 3 && zeb != 0 && zlanes != 0 && v1 && v2 &&
                            out.operands[1].vas == out.operands[0].vas &&
                            out.operands[2].vas == out.operands[0].vas &&
                            (zlanes * zeb == 8u || zlanes * zeb == 16u);
            if (!ok) {
                out.unsupported = true;
                return out;
            }
            out.mnemonic = zip_mnemonic(ci->id);
            switch (ci->id) {
            case ARM64_INS_ZIP1: out.vec_op = 0; break;
            case ARM64_INS_ZIP2: out.vec_op = 1; break;
            case ARM64_INS_UZP1: out.vec_op = 2; break;
            case ARM64_INS_UZP2: out.vec_op = 3; break;
            case ARM64_INS_TRN1: out.vec_op = 4; break;
            default: out.vec_op = 5; break;
            }
            out.access_width = static_cast<uint8_t>(zeb);
            out.access_count = static_cast<uint8_t>(zlanes);
            return out;
        }

        if ((out.opcode == Opcode::kRev16 || out.opcode == Opcode::kRev32 ||
             out.opcode == Opcode::kRev) &&
            out.operand_count == 2 && v0 && v1) {
            const unsigned reb = vec_elem_bytes(out.operands[1].vas);
            const unsigned rlanes = vec_lanes(out.operands[1].vas);
            if (reb == 0 || rlanes == 0) {
                out.unsupported = true;
                return out;
            }
            out.opcode = Opcode::kVecRev;
            out.mnemonic = zip_mnemonic(ci->id);
            out.vec_op = ci->id == ARM64_INS_REV16 ? 0 : ci->id == ARM64_INS_REV32 ? 1 : 2;
            out.access_width = static_cast<uint8_t>(reb);
            out.access_count = static_cast<uint8_t>(rlanes);
            return out;
        }

        /* SIMD reductions: scalar destination plus a vector source. */
        if (out.opcode == Opcode::kVecReduce) {
            const unsigned reb = out.operand_count == 2 ? vec_elem_bytes(out.operands[1].vas) : 0;
            const unsigned rlanes = out.operand_count == 2 ? vec_lanes(out.operands[1].vas) : 0;
            unsigned vop = 0;
            switch (ci->id) {
            case ARM64_INS_ADDV: vop = 0; break;
            case ARM64_INS_SMAXV: vop = 1; break;
            case ARM64_INS_UMAXV: vop = 2; break;
            case ARM64_INS_SMINV: vop = 3; break;
            case ARM64_INS_UMINV: vop = 4; break;
            case ARM64_INS_SADDLV: vop = 5; break;
            default: vop = 6; break;
            }
            const unsigned need = vop >= 5 ? reb * 2 : reb;
            const bool ok = out.operand_count == 2 && v0 && v1 && reb != 0 && rlanes != 0 &&
                            out.operands[0].vec_width == need;
            if (!ok) {
                out.unsupported = true;
                return out;
            }
            out.mnemonic = reduce_mnemonic(ci->id);
            out.vec_op = static_cast<uint8_t>(vop);
            out.access_width = static_cast<uint8_t>(reb);
            out.access_count = static_cast<uint8_t>(rlanes);
            return out;
        }

        /* Structured SIMD loads/stores. The shape (lane kind, element size, lane count and
         * register count) comes from the instruction word because capstone 4.0.2 reports the
         * lane forms with vas 0 and only sets vector_index on the final register. */
        if (out.opcode == Opcode::kVecLdStruct || out.opcode == Opcode::kVecStStruct) {
            const bool load = out.opcode == Opcode::kVecLdStruct;
            int mem_index = -1;
            unsigned nvec = 0;
            bool ok = true;
            for (uint8_t i = 0; i < out.operand_count && ok; ++i) {
                switch (out.operands[i].kind) {
                case OperandKind::kVec:
                    ++nvec;
                    break;
                case OperandKind::kMem:
                    ok = mem_index < 0;
                    mem_index = static_cast<int>(i);
                    break;
                case OperandKind::kImm:
                    break;
                default:
                    ok = false;
                    break;
                }
            }
            const unsigned structure = struct_count(ci->id);
            /* Capstone 4.0.2 reports lane forms with vas 0 on every register operand and
             * lane/replicate forms only set vector_index on the last register. */
            bool lane_form = true;
            for (uint8_t i = 0; i < out.operand_count; ++i) {
                if (out.operands[i].kind == OperandKind::kVec && out.operands[i].vas != 0)
                    lane_form = false;
            }
            const bool replicate = ci->id == ARM64_INS_LD1R || ci->id == ARM64_INS_LD2R ||
                                   ci->id == ARM64_INS_LD3R || ci->id == ARM64_INS_LD4R;
            const StructShape sh = decode_struct_shape(word, structure, lane_form, replicate);
            const bool count_ok =
                lane_form || replicate ? nvec == structure
                                       : structure == 1 ? nvec >= 1 && nvec <= 4
                                                        : nvec == structure;
            if (!ok || mem_index < 0 || !sh.valid || !count_ok || (!load && sh.replicate) ||
                sh.lanes * sh.elem_bytes > 16) {
                out.unsupported = true;
                return out;
            }
            out.mnemonic = struct_mnemonic(ci->id);
            out.access_width = static_cast<uint8_t>(sh.elem_bytes);
            out.access_count = static_cast<uint8_t>(sh.lanes);
            out.vec_op = static_cast<uint8_t>(structure);
            out.vec_replicate = sh.replicate;
            out.operands[nvec - 1].vec_index =
                lane_form ? static_cast<int8_t>(sh.lane_index) : -1;
            out.writeback = detail.writeback != 0;
            if (out.writeback) {
                out.post_index = static_cast<unsigned>(mem_index) + 1 < out.operand_count &&
                                 out.operands[mem_index + 1].kind == OperandKind::kImm;
                out.writeback_disp =
                    out.post_index ? static_cast<int64_t>(out.operands[mem_index + 1].imm)
                                   : out.operands[mem_index].disp;
            }
            return out;
        }

        if (out.opcode == Opcode::kVecPmull) {
            /* pmull: three vector operands; .1d/.2d (64x64 -> 128) or .8b (8x8 -> 16). */
            bool ok = out.operand_count == 3;
            for (unsigned i = 0; ok && i < 3; ++i) {
                const Operand &o = out.operands[i];
                ok = o.kind == OperandKind::kVec && o.vec_index < 0 &&
                     (o.vec_width == 16 || o.vec_width == 8);
            }
            if (!ok) {
                out.unsupported = true;
                return out;
            }
            /* The source element size comes from the arrangement (1d/2d vs 8b). */
            const unsigned eb = vec_elem_bytes(static_cast<uint8_t>(out.operands[1].vas));
            out.access_width = static_cast<uint8_t>(eb == 1 ? 1 : 8);
            out.access_count = 1;
            out.vec_upper = false;
            return out;
        }
        if (out.opcode == Opcode::kVecCrypto && out.vec_op >= 10) {
            /* AES rounds: the whole 16-byte state lives in a Q register. */
            bool ok = out.operand_count == 2;
            for (unsigned i = 0; ok && i < out.operand_count; ++i) {
                const Operand &o = out.operands[i];
                ok = o.kind == OperandKind::kVec && o.vec_width == 16 && o.vec_index < 0;
            }
            if (!ok) {
                out.unsupported = true;
                return out;
            }
            out.access_width = 16;
            out.access_count = 1;
            out.vec_upper = false;
            return out;
        }
        if (out.opcode == Opcode::kVecCrypto) {
            /* SHA-1/SHA-256 state update instructions.  Their operand classes do
             * not fit the generic vector shape rules: the 128-bit state operands
             * are reported as Q registers (VAS-less) and SHA1C/SHA1P/SHA1M name
             * their second state register S (only word 0 is live); the message
             * operand is always .4S.  Two-operand forms are the ones whose only
             * source is a vector (SHA256SU0) or a single word (SHA1H). */
            const bool two_operand = out.vec_op == 0 || out.vec_op == 7 || out.vec_op == 9;
            bool ok = out.operand_count == (two_operand ? 2u : 3u);
            for (unsigned i = 0; ok && i < out.operand_count; ++i) {
                const Operand &o = out.operands[i];
                ok = o.kind == OperandKind::kVec && o.vec_width != 0 && o.vec_index < 0 &&
                     (o.vas == 0 || o.vas == ARM64_VAS_4S);
            }
            if (ok && !two_operand) {
                /* The message vector is four 32-bit words. */
                ok = vec_elem_bytes(static_cast<uint8_t>(out.operands[2].vas)) == 4;
            }
            if (!ok) {
                out.unsupported = true;
                return out;
            }
            out.access_width = 4;
            out.access_count = 4;
            out.vec_upper = false;
            return out;
        }

        if ((ci->id == ARM64_INS_SQSHL || ci->id == ARM64_INS_UQSHL) &&
            out.operand_count == 3 && out.operands[2].kind == OperandKind::kImm) {
            out.opcode = Opcode::kVecShiftImm;
        }
        if (out.opcode == Opcode::kVecMulWide || out.opcode == Opcode::kVecWideAddSub ||
            out.opcode == Opcode::kVecWidenShift || out.opcode == Opcode::kVecNarrow ||
            out.opcode == Opcode::kVecAddhn || out.opcode == Opcode::kVecShiftImm ||
            out.opcode == Opcode::kVecShiftReg || out.opcode == Opcode::kVecSat) {
            /* Scalar (D) forms of shift-by-immediate (`shl d6,d5,#0x24`,
             * ushr/sshr/sli/sri/srshr/urshr/ssra/usra/srsra d) and scalar (D)
             * shift-by-register (`ushl/sshl dD, dN, dM`) share their capstone
             * ids with the vector forms but carry VAS-less operands: a 64-bit
             * scalar is one lane, and the upper 64 bits of the destination are
             * zeroed by the executor's vec_is_64() rule. Label them 1D so the
             * 64-bit path is taken (deb/seb = 8), and pin access_width/count
             * to the scalar shape below. */
            const bool scalar_shift =
                out.opcode == Opcode::kVecShiftImm && out.operand_count == 3 && v0 && v1 &&
                out.operands[0].vas == 0 && out.operands[1].vas == 0 &&
                out.operands[0].vec_width == 8 && out.operands[1].vec_width == 8;
            const bool scalar_shift_reg =
                out.opcode == Opcode::kVecShiftReg && out.operand_count == 3 && v0 && v1 && v2 &&
                out.operands[0].vas == 0 && out.operands[1].vas == 0 && out.operands[2].vas == 0 &&
                out.operands[0].vec_width == 8 && out.operands[1].vec_width == 8 &&
                out.operands[2].vec_width == 8;
            if (scalar_shift) {
                out.operands[0].vas = ARM64_VAS_1D;
                out.operands[1].vas = ARM64_VAS_1D;
            } else if (scalar_shift_reg) {
                out.operands[0].vas = ARM64_VAS_1D;
                out.operands[1].vas = ARM64_VAS_1D;
                out.operands[2].vas = ARM64_VAS_1D;
            }
            /* Scalar saturating add/sub (SQADD/UQADD/SQSUB/UQSUB b/h/s/d):
             * one lane of width 1/2/4/8 with all higher bits zeroed. */
            if (out.opcode == Opcode::kVecSat && out.operand_count == 3 && v0 && v1 && v2 &&
                out.operands[0].vas == 0 && out.operands[1].vas == 0 && out.operands[2].vas == 0) {
                const uint8_t sw = out.operands[0].vec_width;
                if ((sw == 1 || sw == 2 || sw == 4 || sw == 8) &&
                    out.operands[1].vec_width == sw && out.operands[2].vec_width == sw) {
                    switch (ci->id) {
                    case ARM64_INS_SQADD: out.vec_op = 0; break;
                    case ARM64_INS_UQADD: out.vec_op = 1; break;
                    case ARM64_INS_SQSUB: out.vec_op = 2; break;
                    default: out.vec_op = 3; break;
                    }
                    out.access_width = sw;
                    out.access_count = 1;
                    return out;
                }
            }
            const unsigned debit = v0 ? vec_elem_bytes(out.operands[0].vas) : 0;
            const unsigned src = (out.operand_count > 1 && out.operands[1].kind == OperandKind::kVec)
                                     ? vec_elem_bytes(out.operands[1].vas)
                                     : 0;
            const bool shape_ok =
                debit != 0 && src != 0 && v0 && v1 &&
                (out.opcode == Opcode::kVecNarrow || out.opcode == Opcode::kVecAddhn
                     ? out.operand_count == 2 || out.operand_count == 3
                     : out.operand_count == 3);
            if (!shape_ok && out.opcode == Opcode::kVecMulWide && !v0) {
                /* Scalar 32x32->64 long multiply shares the capstone id with the vector form. */
                out.mul_signed = ci->id == ARM64_INS_SMULL || ci->id == ARM64_INS_SMLAL ||
                                 ci->id == ARM64_INS_SMLSL;
                switch (ci->id) {
                case ARM64_INS_SMULL:
                case ARM64_INS_UMULL:
                    out.opcode = Opcode::kMul;
                    break;
                case ARM64_INS_SMLAL:
                case ARM64_INS_UMLAL:
                    out.opcode = Opcode::kMadd;
                    break;
                case ARM64_INS_SMLSL:
                case ARM64_INS_UMLSL:
                    out.opcode = Opcode::kMsub;
                    break;
                default:
                    out.unsupported = true;
                    return out;
                }
                if (out.operand_count != 3 && out.opcode == Opcode::kMul) {
                    out.unsupported = true;
                    return out;
                }
                return out;
            }
            /* Scalar SQDMULL/SQDMLAL/SQDMLSL (Sd, Hn, Hm/Vm.H[i] or Dd, Sn, Sm/Vm.S[i]). */
            if (!shape_ok && out.opcode == Opcode::kVecMulWide && out.operand_count == 3 &&
                v0 && v1 && v2 && out.operands[0].vas == 0 && out.operands[1].vas == 0 &&
                (ci->id == ARM64_INS_SQDMULL || ci->id == ARM64_INS_SQDMLAL ||
                 ci->id == ARM64_INS_SQDMLSL)) {
                const uint8_t dw = out.operands[0].vec_width;
                const uint8_t sw = out.operands[1].vec_width;
                if ((dw == 4 && sw == 2) || (dw == 8 && sw == 4)) {
                    out.vec_op = ci->id == ARM64_INS_SQDMULL ? 6
                                 : ci->id == ARM64_INS_SQDMLAL ? 7
                                                               : 8;
                    out.access_width = dw;
                    out.access_count = 1;
                    return out;
                }
            }
            if (!shape_ok) {
                out.unsupported = true;
                return out;
            }
            if (out.opcode == Opcode::kVecMulWide) {
                switch (ci->id) {
                case ARM64_INS_SMULL: case ARM64_INS_SMULL2: out.vec_op = 0; break;
                case ARM64_INS_UMULL: case ARM64_INS_UMULL2: out.vec_op = 1; break;
                case ARM64_INS_SMLAL: case ARM64_INS_SMLAL2: out.vec_op = 2; break;
                case ARM64_INS_UMLAL: case ARM64_INS_UMLAL2: out.vec_op = 3; break;
                case ARM64_INS_SMLSL: case ARM64_INS_SMLSL2: out.vec_op = 4; break;
                case ARM64_INS_UMLSL: case ARM64_INS_UMLSL2: out.vec_op = 5; break;
                case ARM64_INS_SQDMULL: case ARM64_INS_SQDMULL2: out.vec_op = 6; break;
                case ARM64_INS_SQDMLAL: case ARM64_INS_SQDMLAL2: out.vec_op = 7; break;
                case ARM64_INS_SQDMLSL: case ARM64_INS_SQDMLSL2: out.vec_op = 8; break;
                case ARM64_INS_SABDL: case ARM64_INS_SABDL2: out.vec_op = 9; break;
                case ARM64_INS_UABDL: case ARM64_INS_UABDL2: out.vec_op = 10; break;
                case ARM64_INS_SABAL: case ARM64_INS_SABAL2: out.vec_op = 11; break;
                case ARM64_INS_UABAL: case ARM64_INS_UABAL2: out.vec_op = 12; break;
                }
            } else if (out.opcode == Opcode::kVecWideAddSub) {
                switch (ci->id) {
                case ARM64_INS_SADDL: case ARM64_INS_SADDL2: out.vec_op = 0; break;
                case ARM64_INS_UADDL: case ARM64_INS_UADDL2: out.vec_op = 1; break;
                case ARM64_INS_SSUBL: case ARM64_INS_SSUBL2: out.vec_op = 2; break;
                case ARM64_INS_USUBL: case ARM64_INS_USUBL2: out.vec_op = 3; break;
                case ARM64_INS_SADDW: case ARM64_INS_SADDW2: out.vec_op = 4; break;
                case ARM64_INS_UADDW: case ARM64_INS_UADDW2: out.vec_op = 5; break;
                case ARM64_INS_SSUBW: case ARM64_INS_SSUBW2: out.vec_op = 6; break;
                case ARM64_INS_USUBW: case ARM64_INS_USUBW2: out.vec_op = 7; break;
                }
            } else if (out.opcode == Opcode::kVecWidenShift) {
                out.vec_op = (ci->id == ARM64_INS_SSHLL || ci->id == ARM64_INS_SSHLL2 ||
                              ci->id == ARM64_INS_SHLL || ci->id == ARM64_INS_SHLL2)
                                 ? 0
                                 : 1;
            } else if (out.opcode == Opcode::kVecNarrow) {
                out.vec_op = (ci->id == ARM64_INS_XTN || ci->id == ARM64_INS_XTN2) ? 0
                             : (ci->id == ARM64_INS_SQXTN || ci->id == ARM64_INS_SQXTN2) ? 1
                             : (ci->id == ARM64_INS_SQXTUN || ci->id == ARM64_INS_SQXTUN2) ? 2
                                                                                          : 3;
            } else if (out.opcode == Opcode::kVecAddhn) {
                switch (ci->id) {
                case ARM64_INS_ADDHN: case ARM64_INS_ADDHN2: out.vec_op = 0; break;
                case ARM64_INS_RADDHN: case ARM64_INS_RADDHN2: out.vec_op = 1; break;
                case ARM64_INS_SUBHN: case ARM64_INS_SUBHN2: out.vec_op = 2; break;
                default: out.vec_op = 3; break; /* RSUBHN / RSUBHN2 */
                }
            } else if (out.opcode == Opcode::kVecShiftReg) {
                switch (ci->id) {
                case ARM64_INS_USHL: out.vec_op = 0; break;
                case ARM64_INS_SSHL: out.vec_op = 1; break;
                case ARM64_INS_URSHL: out.vec_op = 2; break;
                case ARM64_INS_SRSHL: out.vec_op = 3; break;
                case ARM64_INS_UQSHL: out.vec_op = 4; break;
                case ARM64_INS_SQSHL: out.vec_op = 5; break;
                case ARM64_INS_UQRSHL: out.vec_op = 6; break;
                case ARM64_INS_SQRSHL: out.vec_op = 7; break;
                default: out.unsupported = true; return out;
                }
            } else if (out.opcode == Opcode::kVecSat) {
                switch (ci->id) {
                case ARM64_INS_SQADD: out.vec_op = 0; break;
                case ARM64_INS_UQADD: out.vec_op = 1; break;
                case ARM64_INS_SQSUB: out.vec_op = 2; break;
                case ARM64_INS_UQSUB: out.vec_op = 3; break;
                case ARM64_INS_SHADD: out.vec_op = 4; break;
                case ARM64_INS_UHADD: out.vec_op = 5; break;
                case ARM64_INS_SRHADD: out.vec_op = 6; break;
                case ARM64_INS_URHADD: out.vec_op = 7; break;
                case ARM64_INS_SHSUB: out.vec_op = 8; break;
                default: out.vec_op = 9; break; /* UHSUB */
                }
            } else { /* kVecShiftImm */
                switch (ci->id) {
                case ARM64_INS_SHL: out.vec_op = 0; break;
                case ARM64_INS_USHR: out.vec_op = 1; break;
                case ARM64_INS_SSHR: out.vec_op = 2; break;
                case ARM64_INS_SHRN: case ARM64_INS_SHRN2: out.vec_op = 3; break;
                case ARM64_INS_RSHRN: case ARM64_INS_RSHRN2: out.vec_op = 4; break;
                case ARM64_INS_SRSHR: out.vec_op = 5; break;
                case ARM64_INS_URSHR: out.vec_op = 6; break;
                case ARM64_INS_SRSRA: out.vec_op = 7; break;
                case ARM64_INS_SSRA: out.vec_op = 8; break;
                case ARM64_INS_USRA: out.vec_op = 9; break;
                case ARM64_INS_SLI: out.vec_op = 10; break;
                case ARM64_INS_SRI: out.vec_op = 11; break;
                case ARM64_INS_SQSHRN: case ARM64_INS_SQSHRN2: out.vec_op = 12; break;
                case ARM64_INS_UQSHRN: case ARM64_INS_UQSHRN2: out.vec_op = 13; break;
                case ARM64_INS_SQRSHRN: case ARM64_INS_SQRSHRN2: out.vec_op = 14; break;
                case ARM64_INS_UQRSHRN: case ARM64_INS_UQRSHRN2: out.vec_op = 15; break;
                case ARM64_INS_URSRA: out.vec_op = 16; break;
                case ARM64_INS_SQSHRUN: case ARM64_INS_SQSHRUN2: out.vec_op = 17; break;
                case ARM64_INS_SQRSHRUN: case ARM64_INS_SQRSHRUN2: out.vec_op = 18; break;
                case ARM64_INS_SQSHL: out.vec_op = 19; break;
                case ARM64_INS_UQSHL: out.vec_op = 20; break;
                case ARM64_INS_SQSHLU: out.vec_op = 21; break;
                default: out.unsupported = true; return out;
                }
            }
            out.vec_upper = upper;
            out.access_width = static_cast<uint8_t>(debit);
            out.access_count = static_cast<uint8_t>(16 / debit);
            if (scalar_shift || scalar_shift_reg) {
                /* One 64-bit lane, not two 1D lanes: keep the shape explicit for
                 * tests and for any consumer that reads the access pattern. */
                out.access_width = 8;
                out.access_count = 1;
                /* A 64-bit right shift encodes 64 for "shift out every bit";
                 * xlt_vec_shift_imm only takes counts below the element width, so
                 * keep that single encoding unsupported instead of executing it with
                 * a masked count (same gap as the 2D vector forms, tracked in the
                 * M1.8 report rather than papered over). */
                if (scalar_shift && out.vec_op != 0 && out.vec_op != 10 &&
                    out.vec_op != 19 && out.vec_op != 20 && out.vec_op != 21 &&
                    out.operands[2].imm >= 64) {
                    out.unsupported = true;
                }
            }
            return out;
        }
        /* `mov bD, vN.B[index]` aliases DUP (element) with a scalar destination
         * (encoding 0101 1110 000 imm5 000001 Rn Rd).  Capstone reports it as a plain
         * MOV with two vector operands, and treating it as the ORR `mov vD,vN` below
         * copies the whole source vector instead of zero-extending the selected lane.
         * The AES-128 key expansion (`mov b1, v3.b[0]`) relies on the lane value
         * landing in byte 0 with the remaining bytes zero. */
        if (out.opcode == Opcode::kMov && out.operand_count == 2 && v0 && v1 &&
            (word & 0xffe00000u) == 0x5e000000u) {
            const unsigned imm5 = (word >> 16) & 0x1fu;
            unsigned size = 0;
            while (size < 4 && ((imm5 >> size) & 1u) == 0)
                size++;
            if (size < 4) {
                out.opcode = Opcode::kDup;
                out.mnemonic = "dup";
                out.vec_op = 1;
                out.access_width = static_cast<uint8_t>(1u << size);
                out.access_count = 1; /* zero-extended scalar: one lane, rest zero */
                out.operands[1].vec_index = static_cast<int8_t>(imm5 >> (size + 1));
                return out;
            }
        }
        /* `mov vD,vN` is encoded as ORR but capstone reports it as MOV without a VAS. */
        if (out.opcode == Opcode::kMov && out.operand_count == 2 && v0 && v1) {
            out.opcode = Opcode::kVecCopy;
            out.access_width = 16;
            return out;
        }
        if (v0 && eb != 0 && lanes != 0) {
            if (out.opcode == Opcode::kMul && out.operand_count == 3 && v1 && v2) {
                out.opcode = Opcode::kVecMul;
                /* vec_op: 0 MUL, 1 MLA (accumulate), 2 MLS (accumulate subtract). */
                out.vec_op = ci->id == ARM64_INS_MLA ? 1u : ci->id == ARM64_INS_MLS ? 2u : 0u;
                out.access_width = static_cast<uint8_t>(eb);
                out.access_count = lanes;
                return out;
            } else if (out.opcode == Opcode::kAdd || out.opcode == Opcode::kSub) {
                if (out.operand_count == 3 && v1 && v2) {
                    out.opcode = out.opcode == Opcode::kAdd ? Opcode::kVecAdd : Opcode::kVecSub;
                    out.access_width = static_cast<uint8_t>(eb);
                    out.access_count = lanes;
                    return out;
                }
            } else if (out.opcode == Opcode::kNeg) {
                if (out.operand_count == 2 && v1) {
                    out.opcode = Opcode::kVecNeg;
                    out.access_width = static_cast<uint8_t>(eb);
                    out.access_count = lanes;
                    return out;
                }
            } else if (out.opcode == Opcode::kVecAbs) {
                if (out.operand_count == 2 && v1) {
                    out.access_width = static_cast<uint8_t>(eb);
                    out.access_count = lanes;
                    return out;
                }
            } else if (out.opcode == Opcode::kVecCnt) {
                if (out.operand_count == 2 && v1) {
                    out.access_width = 1;
                    out.access_count = static_cast<uint8_t>(lanes);
                    return out;
                }
            } else if (out.opcode == Opcode::kRbit && v1) {
                out.opcode = Opcode::kVecRbit;
                out.access_width = 1;
                out.access_count = static_cast<uint8_t>(lanes);
                return out;
            } else if (out.opcode == Opcode::kVecSqUnary) {
                if (out.operand_count == 2 && v1) {
                    out.access_width = static_cast<uint8_t>(eb);
                    out.access_count = lanes;
                    return out;
                }
            } else if (out.opcode == Opcode::kVecAbdAba) {
                if (out.operand_count == 3 && v1 && v2) {
                    out.access_width = static_cast<uint8_t>(eb);
                    out.access_count = lanes;
                    return out;
                }
            } else if (out.opcode == Opcode::kVecMinMax ||
                       out.opcode == Opcode::kVecMinMaxP) {
                const bool size_ok = (eb == 1 && (lanes == 8 || lanes == 16)) ||
                                     (eb == 2 && (lanes == 4 || lanes == 8)) ||
                                     (eb == 4 && (lanes == 2 || lanes == 4));
                if (out.operand_count == 3 && v1 && v2 && size_ok) {
                    unsigned vop = 3; /* umin */
                    if (ci->id == ARM64_INS_SMAX || ci->id == ARM64_INS_SMAXP)
                        vop = 0;
                    else if (ci->id == ARM64_INS_UMAX || ci->id == ARM64_INS_UMAXP)
                        vop = 1;
                    else if (ci->id == ARM64_INS_SMIN || ci->id == ARM64_INS_SMINP)
                        vop = 2;
                    out.vec_op = vop;
                    out.access_width = static_cast<uint8_t>(eb);
                    out.access_count = lanes;
                    return out;
                }
            } else if (out.opcode == Opcode::kVecAddp) {
                if (out.operand_count == 3 && v1 && v2) {
                    out.vec_op = 0;
                    out.access_width = static_cast<uint8_t>(eb);
                    out.access_count = lanes;
                    return out;
                }
                if (out.operand_count == 2 && !v1) {
                    const unsigned seb = vec_elem_bytes(out.operands[1].vas);
                    if (seb == 4 || seb == 8) {
                        out.vec_op = 1;
                        out.access_width = static_cast<uint8_t>(seb);
                        out.access_count = 2;
                        return out;
                    }
                }
            } else if (out.opcode == Opcode::kAnd || out.opcode == Opcode::kOrr ||
                       out.opcode == Opcode::kEor || out.opcode == Opcode::kBic ||
                       out.opcode == Opcode::kOrn) {
                if (out.operand_count == 3 && v1 && v2) {
                    static const Opcode map[] = {Opcode::kVecAnd, Opcode::kVecOrr, Opcode::kVecEor,
                                                 Opcode::kVecBic, Opcode::kVecOrn};
                    const Opcode base[] = {Opcode::kAnd, Opcode::kOrr, Opcode::kEor,
                                           Opcode::kBic, Opcode::kOrn};
                    for (unsigned i = 0; i < 5; ++i)
                        if (out.opcode == base[i])
                            out.opcode = map[i];
                    out.access_width = static_cast<uint8_t>(vec_is_64(out.operands[0].vas) ? 8 : 16);
                    return out;
                }
                if (out.opcode == Opcode::kOrr && out.operand_count == 2 && v1) {
                    out.opcode = Opcode::kVecCopy;
                    out.access_width = 16;
                    return out;
                }
                if (out.opcode == Opcode::kOrr && out.operand_count == 2 && !v1 &&
                    out.operands[1].kind == OperandKind::kImm) {
                    out.opcode = Opcode::kVecOrrImm;
                    out.access_width = static_cast<uint8_t>(eb);
                    out.access_count = lanes;
                    return out;
                }
            } else if (out.opcode == Opcode::kMov && out.operand_count == 2 && v1 &&
                       out.operands[0].vec_width == 16) {
                out.opcode = Opcode::kVecCopy;
                out.access_width = 16;
                return out;
            } else if (out.opcode == Opcode::kVecCmp) {
                if (out.operand_count == 3 && ((v1 && v2) ||
                    (v1 && out.operands[2].kind == OperandKind::kImm &&
                     out.operands[2].imm == 0))) {
                    out.access_width = static_cast<uint8_t>(eb);
                    out.access_count = lanes;
                    return out;
                }
            } else if (out.opcode == Opcode::kVecExt) {
                if (out.operand_count == 4 && v1 && v2 &&
                    out.operands[3].kind == OperandKind::kImm) {
                    out.access_width = out.operands[0].vas == ARM64_VAS_8B ? 8 : 16;
                    return out;
                }
            }
        }
        /* AdvSIMD scalar forms (VAS-less):
         * - 64-bit D compare (cmeq/cmge/cmgt/cmhi/cmhs/cmtst dD, dN, dM and
         *   cmeq/cmge/cmgt/cmle/cmlt dD, dN, #0)
         * - 64-bit D unary integer neg/abs (`neg dD, dN`, `abs dD, dN`)
         * - B/H/S/D saturating unary (`sqabs`/`sqneg`) */
        if (v0 && out.operands[0].vas == 0) {
            const uint8_t sw = out.operands[0].vec_width;
            if (out.opcode == Opcode::kVecCmp && sw == 8 && out.operand_count == 3 &&
                v1 && out.operands[1].vas == 0 && out.operands[1].vec_width == 8 &&
                ((v2 && out.operands[2].vas == 0 && out.operands[2].vec_width == 8) ||
                 (out.operands[2].kind == OperandKind::kImm && out.operands[2].imm == 0))) {
                out.access_width = 8;
                out.access_count = 1;
                return out;
            }
            if ((out.opcode == Opcode::kNeg || out.opcode == Opcode::kVecAbs) && sw == 8 &&
                out.operand_count == 2 && v1 && out.operands[1].vas == 0 &&
                out.operands[1].vec_width == 8) {
                if (out.opcode == Opcode::kNeg) {
                    out.opcode = Opcode::kVecNeg;
                    out.mnemonic = opcode_name(out.opcode);
                }
                out.access_width = 8;
                out.access_count = 1;
                return out;
            }
            if (out.opcode == Opcode::kVecSqUnary &&
                (sw == 1 || sw == 2 || sw == 4 || sw == 8) && out.operand_count == 2 &&
                v1 && out.operands[1].vas == 0 && out.operands[1].vec_width == sw) {
                out.access_width = sw;
                out.access_count = 1;
                return out;
            }
        }
        if (out.opcode == Opcode::kVecAddp && out.operand_count == 2 && v0 && v1 &&
            !out.operands[0].vas) {
            const unsigned seb = vec_elem_bytes(out.operands[1].vas);
            if (seb == 4 || seb == 8) {
                out.vec_op = 1;
                out.access_width = static_cast<uint8_t>(seb);
                out.access_count = 2;
                return out;
            }
            out.unsupported = true;
            return out;
        }
        if (out.opcode == Opcode::kVecBsl || out.opcode == Opcode::kVecBit ||
            out.opcode == Opcode::kVecBif) {
            if (out.operand_count == 3 && v0 && v1 && v2) {
                out.access_width = static_cast<uint8_t>(vec_is_64(out.operands[0].vas) ? 8 : 16);
                return out;
            }
        }
    }
    if (out.opcode == Opcode::kFmov) {
        if (out.operand_count != 2) {
            out.unsupported = true;
            return out;
        }
        const Operand &a = out.operands[0];
        const Operand &c = out.operands[1];
        const bool a_vec = a.kind == OperandKind::kVec;
        const bool c_vec = c.kind == OperandKind::kVec;
        /* fmov vD.d[1], xN writes only the top half of the D register; the
         * encoding is exactly the GPR->lane insert (capstone reports a
         * 128-bit VAS here because it names the full register). */
        if (a_vec && a.vec_width == 16 && c.kind == OperandKind::kReg && c.reg.width == 64) {
            out.opcode = Opcode::kIns;
            out.mnemonic = opcode_name(out.opcode);
            out.operands[0].vec_width = 8;
            out.operands[0].vec_index = 1;
            out.access_width = 8;
            out.access_count = 1;
            return out;
        }
        /* fmov xN, vD.d[1] / fmov wN, vS.s[1] read the top lane.  Capstone
         * reports the vector source with vector_index=1 but no arrangement
         * (vas=0), so record an explicit single-element extract: the lift/P2
         * read helpers then fetch the high half instead of lane 0. */
        if (a.kind == OperandKind::kReg && (a.reg.width == 32 || a.reg.width == 64) && c_vec &&
            c.vec_index == 1) {
            const uint8_t eb = static_cast<uint8_t>(a.reg.width == 32 ? 4 : 8);
            out.operands[1].vec_width = eb;
            out.operands[1].vec_index = 1;
            out.access_width = eb;
            out.access_count = 1;
            return out;
        }
        if (a_vec && (a.vec_width != 4 && a.vec_width != 8)) {
            out.unsupported = true;
            return out;
        }
        if (a_vec && c.kind == OperandKind::kImm) {
            out.access_width = a.vec_width;
            return out;
        }
        if ((a_vec && c.kind == OperandKind::kReg && (c.reg.width == 32 || c.reg.width == 64)) ||
            (a.kind == OperandKind::kReg && (a.reg.width == 32 || a.reg.width == 64) && c_vec)) {
            out.access_width = a_vec ? a.vec_width : c.vec_width;
            return out;
        }
        /* fmov sD, sN / fmov dD, dN: scalar FP register copy (the FP-register
         * "move" compilers emit).  Same width on both sides, upper bits zeroed. */
        if (a_vec && c_vec && a.vec_width == c.vec_width &&
            (a.vec_width == 4 || a.vec_width == 8)) {
            out.access_width = a.vec_width;
            return out;
        }
        out.unsupported = true;
        return out;
    }
    if ((out.opcode == Opcode::kFadd || out.opcode == Opcode::kFsub ||
         out.opcode == Opcode::kFmul || out.opcode == Opcode::kFdiv) &&
        out.operand_count == 3 && out.operands[0].kind == OperandKind::kVec &&
        out.operands[1].kind == OperandKind::kVec && out.operands[2].kind == OperandKind::kVec) {
        /* Three-same FP arithmetic: the arrangement (4S/2D) gives the lane size;
         * the fp16 forms stay unsupported. */
        const unsigned eb = vec_elem_bytes(out.operands[0].vas);
        if (eb == 4 || eb == 8) {
            out.operands[0].vec_width = static_cast<uint8_t>(eb);
            out.operands[1].vec_width = static_cast<uint8_t>(eb);
            out.operands[2].vec_width = static_cast<uint8_t>(eb);
            out.vec_lanes = true;
            out.access_width = static_cast<uint8_t>(eb);
            out.access_count = 1;
            return out;
        }
        /* Scalar and fp16 forms keep their existing paths. */
    }
    if ((out.opcode == Opcode::kMvn || out.opcode == Opcode::kClz) && out.operand_count == 2 &&
        out.operands[0].kind == OperandKind::kVec && out.operands[1].kind == OperandKind::kVec) {
        /* MVN is a whole-register bitwise op (capstone reports no arrangement,
         * vas=0); CLZ needs the element size to know the lane width. */
        unsigned eb = vec_elem_bytes(out.operands[0].vas);
        if (out.opcode == Opcode::kMvn && eb == 0)
            eb = 1;
        if (eb == 0) {
            out.unsupported = true;
            return out;
        }
        out.operands[0].vec_width = static_cast<uint8_t>(eb);
        out.operands[1].vec_width = static_cast<uint8_t>(eb);
        out.vec_lanes = true;
        out.access_width = static_cast<uint8_t>(eb);
        out.access_count = 1;
        return out;
    }
    if (out.opcode == Opcode::kCls) {
        if (out.operand_count != 2 || out.operands[0].kind != OperandKind::kReg ||
            out.operands[1].kind != OperandKind::kReg) {
            out.unsupported = true;
        }
        return out;
    }
    if (out.opcode == Opcode::kScvtf || out.opcode == Opcode::kUcvtf ||
        out.opcode == Opcode::kFcvtzs || out.opcode == Opcode::kFcvtzu) {
        unsigned rmode = 0;
        switch (ci->id) {
        case ARM64_INS_FCVTAS:
        case ARM64_INS_FCVTAU: rmode = 1; break;
        case ARM64_INS_FCVTMS:
        case ARM64_INS_FCVTMU: rmode = 2; break;
        case ARM64_INS_FCVTNS:
        case ARM64_INS_FCVTNU: rmode = 3; break;
        case ARM64_INS_FCVTPS:
        case ARM64_INS_FCVTPU: rmode = 4; break;
        default: break;
        }
        out.vec_op = rmode;
        const bool has_fbits =
            out.operand_count == 3 && out.operands[2].kind == OperandKind::kImm;
        if ((out.operand_count != 2 && !has_fbits) || (rmode != 0 && has_fbits)) {
            out.unsupported = true;
            return out;
        }
        const uint64_t fbits = has_fbits ? out.operands[2].imm : 0;
        /* Scalar SIMD S/D-register forms (`ucvtf s1, s1`, `scvtf d1, d1`, and fixed-point
         * `fcvtzs s0, s1, #fbits`): both sides are scalar vectors (VAS_NONE, width 4 or 8). */
        if (out.operands[0].kind == OperandKind::kVec &&
            out.operands[1].kind == OperandKind::kVec && out.operands[0].vas == 0 &&
            out.operands[1].vas == 0 &&
            out.operands[0].vec_width == out.operands[1].vec_width &&
            (out.operands[0].vec_width == 4 || out.operands[0].vec_width == 8)) {
            const unsigned bits = out.operands[0].vec_width * 8u;
            if (has_fbits && (fbits < 1 || fbits > bits)) {
                out.unsupported = true;
                return out;
            }
            out.vec_scalar = true;
            out.access_width = out.operands[0].vec_width;
            out.access_count = 1;
            return out;
        }
        /* Vector SIMD forms (.2s/.4s/.2d), integer and fixed-point. */
        if (out.operands[0].kind == OperandKind::kVec &&
            out.operands[1].kind == OperandKind::kVec) {
            const unsigned eb = vec_elem_bytes(out.operands[0].vas);
            if ((eb != 4 && eb != 8) || out.operands[0].vas != out.operands[1].vas ||
                (has_fbits && (fbits < 1 || fbits > eb * 8u))) {
                out.unsupported = true;
                return out;
            }
            out.operands[0].vec_width = static_cast<uint8_t>(eb);
            out.operands[1].vec_width = static_cast<uint8_t>(eb);
            out.vec_lanes = true;
            out.access_width = static_cast<uint8_t>(eb);
            out.access_count = 1;
            return out;
        }
        /* Scalar GP <-> FP forms (integer and fixed-point with #fbits). */
        const bool is_from_int =
            out.opcode == Opcode::kScvtf || out.opcode == Opcode::kUcvtf;
        if (is_from_int ? (out.operands[0].kind != OperandKind::kVec ||
                           out.operands[1].kind != OperandKind::kReg)
                        : (out.operands[0].kind != OperandKind::kReg ||
                           out.operands[1].kind != OperandKind::kVec)) {
            out.unsupported = true;
            return out;
        }
        const Operand &vec =
            out.operands[0].kind == OperandKind::kVec ? out.operands[0] : out.operands[1];
        const Operand &reg =
            out.operands[0].kind == OperandKind::kReg ? out.operands[0] : out.operands[1];
        if ((vec.vec_width != 4 && vec.vec_width != 8) ||
            (reg.reg.width != 32 && reg.reg.width != 64) ||
            (has_fbits && (fbits < 1 || fbits > reg.reg.width))) {
            out.unsupported = true;
            return out;
        }
        out.access_width = vec.vec_width;
        return out;
    }
    if (out.opcode == Opcode::kFcvt) {
        if (ci->id == ARM64_INS_FCVTN || ci->id == ARM64_INS_FCVTN2) {
            const bool upper = ci->id == ARM64_INS_FCVTN2;
            const unsigned deb = out.operand_count == 2 && out.operands[0].kind == OperandKind::kVec
                                     ? vec_elem_bytes(out.operands[0].vas)
                                     : 0u;
            const unsigned seb = out.operand_count == 2 && out.operands[1].kind == OperandKind::kVec
                                     ? vec_elem_bytes(out.operands[1].vas)
                                     : 0u;
            const bool widths_ok = (deb == 4 && seb == 8) || (deb == 2 && seb == 4);
            if (out.operand_count != 2 || out.operands[0].kind != OperandKind::kVec ||
                out.operands[1].kind != OperandKind::kVec || !widths_ok ||
                vec_is_64(out.operands[0].vas) == upper ||
                vec_is_64(out.operands[1].vas)) {
                out.unsupported = true;
                return out;
            }
            out.operands[0].vec_width = static_cast<uint8_t>(deb);
            out.operands[1].vec_width = static_cast<uint8_t>(seb);
            out.vec_lanes = true;
            out.vec_upper = upper;
            out.access_width = static_cast<uint8_t>(deb);
            out.access_count = 1;
            return out;
        }
        if (ci->id == ARM64_INS_FCVTL || ci->id == ARM64_INS_FCVTL2) {
            const bool upper = ci->id == ARM64_INS_FCVTL2;
            const unsigned deb = out.operand_count == 2 && out.operands[0].kind == OperandKind::kVec
                                     ? vec_elem_bytes(out.operands[0].vas)
                                     : 0u;
            const unsigned seb = out.operand_count == 2 && out.operands[1].kind == OperandKind::kVec
                                     ? vec_elem_bytes(out.operands[1].vas)
                                     : 0u;
            const bool widths_ok = (deb == 8 && seb == 4) || (deb == 4 && seb == 2);
            if (out.operand_count != 2 || out.operands[0].kind != OperandKind::kVec ||
                out.operands[1].kind != OperandKind::kVec || !widths_ok ||
                vec_is_64(out.operands[0].vas) ||
                vec_is_64(out.operands[1].vas) == upper) {
                out.unsupported = true;
                return out;
            }
            out.operands[0].vec_width = static_cast<uint8_t>(deb);
            out.operands[1].vec_width = static_cast<uint8_t>(seb);
            out.vec_lanes = true;
            out.vec_upper = upper;
            out.access_width = static_cast<uint8_t>(deb);
            out.access_count = 1;
            return out;
        }
        const auto valid_fp_w = [](uint8_t w) { return w == 2 || w == 4 || w == 8; };
        if (out.operand_count != 2 || out.operands[0].kind != OperandKind::kVec ||
            out.operands[1].kind != OperandKind::kVec ||
            !valid_fp_w(out.operands[0].vec_width) || !valid_fp_w(out.operands[1].vec_width) ||
            out.operands[0].vec_width == out.operands[1].vec_width) {
            out.unsupported = true;
            return out;
        }
        out.access_width = out.operands[0].vec_width;
        return out;
    }
    if ((out.opcode == Opcode::kFmin || out.opcode == Opcode::kFmax ||
         out.opcode == Opcode::kFminnm || out.opcode == Opcode::kFmaxnm) &&
        out.operand_count == 3 &&
        out.operands[0].kind == OperandKind::kVec &&
        out.operands[1].kind == OperandKind::kVec &&
        out.operands[2].kind == OperandKind::kVec && out.operands[0].vas != 0 &&
        out.operands[0].vas == out.operands[1].vas &&
        out.operands[0].vas == out.operands[2].vas) {
        const unsigned eb = vec_elem_size(out.operands[0].vas);
        const unsigned lanes = vec_lanes(out.operands[0].vas);
        if ((eb == 4 || eb == 8) && (lanes * eb == 8 || lanes * eb == 16)) {
            const unsigned op = out.opcode == Opcode::kFmin    ? 0u
                                : out.opcode == Opcode::kFmax  ? 1u
                                : out.opcode == Opcode::kFminnm ? 2u
                                                                : 3u;
            out.opcode = Opcode::kVecFpMinMax;
            out.vec_op = op;
            out.access_width = static_cast<uint8_t>(eb);
            out.access_count = static_cast<uint8_t>(lanes);
            return out;
        }
        out.unsupported = true;
        return out;
    }
    if (out.opcode == Opcode::kFadd || out.opcode == Opcode::kFsub || out.opcode == Opcode::kFmul ||
        out.opcode == Opcode::kFnmul || out.opcode == Opcode::kFdiv ||
        out.opcode == Opcode::kFmin || out.opcode == Opcode::kFmax ||
        out.opcode == Opcode::kFminnm || out.opcode == Opcode::kFmaxnm ||
        out.opcode == Opcode::kFcsel) {
        if (out.operand_count != 3 || out.operands[0].kind != OperandKind::kVec ||
            out.operands[1].kind != OperandKind::kVec ||
            out.operands[2].kind != OperandKind::kVec ||
            out.operands[0].vec_width != out.operands[1].vec_width ||
            out.operands[0].vec_width != out.operands[2].vec_width ||
            (out.operands[0].vec_width != 4 && out.operands[0].vec_width != 8)) {
            out.unsupported = true;
            return out;
        }
        out.access_width = out.operands[0].vec_width;
        return out;
    }
    if (out.opcode == Opcode::kFabs || out.opcode == Opcode::kFneg ||
        out.opcode == Opcode::kFsqrt || out.opcode == Opcode::kFrinta ||
        out.opcode == Opcode::kFrintn || out.opcode == Opcode::kFrintp ||
        out.opcode == Opcode::kFrintm || out.opcode == Opcode::kFrintz ||
        out.opcode == Opcode::kFrintx || out.opcode == Opcode::kFrinti) {
        if (out.operand_count != 2 || out.operands[0].kind != OperandKind::kVec ||
            out.operands[1].kind != OperandKind::kVec)
            goto unsupported_unary;
        /* SIMD 2-register misc: capstone reports the whole V register (width 16) and the
         * element size in vas (2D=8, 4S/2S=4).  fabs/fneg are pure bit operations, so the
         * whole vector is exact; fsqrt/frint need per-lane FP and stay unsupported. */
        if (out.operands[0].vec_width == 16 || out.operands[1].vec_width == 16) {
            const unsigned eb = vec_elem_bytes(out.operands[0].vas);
            if (eb != 4 && eb != 8)
                goto unsupported_unary;
            out.operands[0].vec_width = out.operands[1].vec_width = static_cast<uint8_t>(eb);
            out.vec_lanes = true;
            out.access_width = static_cast<uint8_t>(eb);
            return out;
        }
        if (out.operands[0].vec_width != out.operands[1].vec_width ||
            (out.operands[0].vec_width != 4 && out.operands[0].vec_width != 8))
            goto unsupported_unary;
        out.access_width = out.operands[0].vec_width;
        return out;
    unsupported_unary:
        out.unsupported = true;
        return out;
    }
    if (out.opcode == Opcode::kFcmp || out.opcode == Opcode::kFcmpe) {
        const bool rhs_vec = out.operand_count == 2 && out.operands[1].kind == OperandKind::kVec &&
                             out.operands[0].vec_width == out.operands[1].vec_width;
        const bool rhs_zero = out.operand_count == 2 && out.operands[1].kind == OperandKind::kImm &&
                              out.operands[1].imm == 0;
        if (out.operand_count != 2 || out.operands[0].kind != OperandKind::kVec ||
            (!rhs_vec && !rhs_zero) ||
            (out.operands[0].vec_width != 4 && out.operands[0].vec_width != 8)) {
            out.unsupported = true;
            return out;
        }
        out.sets_flags = true;
        out.access_width = out.operands[0].vec_width;
        return out;
    }
    if (out.opcode == Opcode::kFccmp || out.opcode == Opcode::kFccmpe) {
        if (out.operand_count != 3 || out.operands[0].kind != OperandKind::kVec ||
            out.operands[1].kind != OperandKind::kVec ||
            out.operands[2].kind != OperandKind::kImm ||
            out.operands[0].vec_width != out.operands[1].vec_width ||
            (out.operands[0].vec_width != 4 && out.operands[0].vec_width != 8)) {
            out.unsupported = true;
            return out;
        }
        out.sets_flags = true;
        out.access_width = out.operands[0].vec_width;
        return out;
    }
    if (out.opcode == Opcode::kMov && out.operand_count == 2 &&
        out.operands[0].kind == OperandKind::kReg && out.operands[1].kind == OperandKind::kVec) {
        if (out.operands[1].vec_index != 0) {
            const unsigned imm5 = (word >> 16) & 0x1fu;
            unsigned size = 0;
            while (size < 4 && ((imm5 >> size) & 1u) == 0)
                size++;
            out.opcode = Opcode::kUmov;
            out.mnemonic = opcode_name(out.opcode);
            out.operands[1].vec_width = static_cast<uint8_t>(1u << size);
            return out;
        }
        out.opcode = Opcode::kVecMov;
        out.mnemonic = opcode_name(out.opcode);
        out.access_width = out.operands[0].reg.width / 8;
        out.access_count = 1;
        return out;
    }
    if (out.opcode == Opcode::kVecMovi || out.opcode == Opcode::kVecMvni) {
        if (out.operand_count != 2 || out.operands[0].kind != OperandKind::kVec ||
            out.operands[1].kind != OperandKind::kImm) {
            out.unsupported = true;
            return out;
        }
        const unsigned eb = vec_elem_bytes(out.operands[0].vas);
        const unsigned lanes = vec_lanes(out.operands[0].vas);
        if (eb == 0 || lanes == 0 || eb == 16) {
            out.unsupported = true;
            return out;
        }
        out.access_width = static_cast<uint8_t>(eb);
        out.access_count = lanes;
        return out;
    }
    if (out.opcode == Opcode::kDup) {
        if (out.operand_count != 2 || out.operands[0].kind != OperandKind::kVec) {
            out.unsupported = true;
            return out;
        }
        if (out.operands[1].kind == OperandKind::kVec) {
            /* dup Vd.T, Vn.Ts[index]: AdvSIMD copy, element form.  imm5 gives
               the element size (lowest set bit) and the source lane index. */
            const unsigned imm5 = (word >> 16) & 0x1fu;
            unsigned size = 0;
            while (size < 4 && ((imm5 >> size) & 1u) == 0)
                size++;
            if (size == 4) {
                out.unsupported = true;
                return out;
            }
            const unsigned eb = 1u << size;
            const int index = static_cast<int>(imm5 >> (size + 1));
            if (out.operands[1].vec_index != index ||
                vec_elem_bytes(out.operands[0].vas) != eb) {
                out.unsupported = true;
                return out;
            }
            out.vec_op = 1;
            out.access_width = static_cast<uint8_t>(eb);
            out.access_count = vec_lanes(out.operands[0].vas);
            return out;
        }
        if (out.operands[1].kind != OperandKind::kReg ||
            (out.operands[1].reg.width != 32 && out.operands[1].reg.width != 64)) {
            out.unsupported = true;
            return out;
        }
        switch (out.operands[0].vas) {
        case ARM64_VAS_8B:
            out.access_width = 1;
            out.access_count = 8;
            break;
        case ARM64_VAS_16B:
            out.access_width = 1;
            out.access_count = 16;
            break;
        case ARM64_VAS_4H:
            out.access_width = 2;
            out.access_count = 4;
            break;
        case ARM64_VAS_8H:
            out.access_width = 2;
            out.access_count = 8;
            break;
        case ARM64_VAS_2S:
            out.access_width = 4;
            out.access_count = 2;
            break;
        case ARM64_VAS_4S:
            out.access_width = 4;
            out.access_count = 4;
            break;
        case ARM64_VAS_1D:
            out.access_width = 8;
            out.access_count = 1;
            break;
        case ARM64_VAS_2D:
            out.access_width = 8;
            out.access_count = 2;
            break;
        default:
            out.unsupported = true;
            break;
        }
        return out;
    }
    if (out.opcode == Opcode::kIns || out.opcode == Opcode::kUmov || out.opcode == Opcode::kSmov) {
        const unsigned imm5 = (word >> 16) & 0x1fu;
        unsigned size = 0;
        while (size < 4 && ((imm5 >> size) & 1u) == 0)
            size++;
        const unsigned width = 1u << size;
        const int index = static_cast<int>(imm5 >> (size + 1));
        if (out.opcode == Opcode::kIns) {
            if (out.operand_count != 2 || out.operands[0].kind != OperandKind::kVec ||
                (out.operands[1].kind != OperandKind::kVec &&
                 out.operands[1].kind != OperandKind::kReg)) {
                out.unsupported = true;
                return out;
            }
            out.operands[0].vec_width = static_cast<uint8_t>(width);
            out.operands[0].vec_index = static_cast<int8_t>(index);
            if (out.operands[1].kind == OperandKind::kVec)
                out.operands[1].vec_width = static_cast<uint8_t>(width);
        } else {
            if (out.operand_count != 2 || out.operands[0].kind != OperandKind::kReg ||
                out.operands[1].kind != OperandKind::kVec) {
                out.unsupported = true;
                return out;
            }
            out.operands[1].vec_width = static_cast<uint8_t>(width);
            out.operands[1].vec_index = static_cast<int8_t>(index);
        }
        out.unsupported = false;
        out.trap = false;
        return out;
    }
    if (out.opcode == Opcode::kLdr && out.operand_count == 2 &&
        out.operands[0].kind == OperandKind::kVec &&
        (out.operands[0].vec_width == 4 || out.operands[0].vec_width == 8 ||
         out.operands[0].vec_width == 16) &&
        out.operands[1].kind == OperandKind::kImm) {
        /* ldr <s|d|q>n, <label>: PC-relative literal load, architected as
           base + imm19 * 4 with the base being the instruction address. */
        out.opcode = Opcode::kVecLdrLit;
        out.mnemonic = opcode_name(out.opcode);
        out.access_width = out.operands[0].vec_width;
        out.access_count = 1;
        out.unsupported = false;
        return out;
    }
    set_access_width(&out);
    bool vec_mem = out.operand_count >= 2 && out.operands[0].kind == OperandKind::kVec;
    if (vec_mem) {
        const bool pair = out.opcode == Opcode::kLdp || out.opcode == Opcode::kStp;
        vec_mem = out.operands[1].kind == OperandKind::kMem ||
                  (pair && out.operand_count >= 3 && out.operands[2].kind == OperandKind::kMem);
    }
    if (vec_mem) {
        const bool pair = out.opcode == Opcode::kLdp || out.opcode == Opcode::kStp;
        const bool load =
            out.opcode == Opcode::kLdr || out.opcode == Opcode::kLdur || out.opcode == Opcode::kLdp;
        const bool store =
            out.opcode == Opcode::kStr || out.opcode == Opcode::kStur || out.opcode == Opcode::kStp;
        if (!load && !store) {
            out.unsupported = true;
            return out;
        }
        out.opcode = load ? Opcode::kVecLd : Opcode::kVecSt;
        out.mnemonic = opcode_name(out.opcode);
        out.access_width = out.operands[0].vec_width;
        out.access_count = pair ? 2 : 1;
    } else {
        for (uint8_t i = 0; i < out.operand_count; ++i) {
            if (out.operands[i].kind == OperandKind::kVec) {
                out.unsupported = true;
                return out;
            }
        }
    }
    switch (ci->id) {
    case ARM64_INS_LDXRB:
    case ARM64_INS_LDAXRB:
    case ARM64_INS_STXRB:
    case ARM64_INS_STLXRB:
    case ARM64_INS_LDARB:
    case ARM64_INS_STLRB:
        out.access_width = 1;
        break;
    case ARM64_INS_LDXRH:
    case ARM64_INS_LDAXRH:
    case ARM64_INS_STXRH:
    case ARM64_INS_STLXRH:
    case ARM64_INS_LDARH:
    case ARM64_INS_STLRH:
        out.access_width = 2;
        break;
    default:
        break;
    }
    set_control_flow(&out);
    set_flag_usage(&out, detail.update_flags != 0);

    out.writeback = detail.writeback != 0;
    if (out.writeback) {
        int mem_index = -1;
        for (uint8_t i = 0; i < out.operand_count; ++i) {
            if (out.operands[i].kind == OperandKind::kMem) {
                mem_index = i;
            }
        }
        if (mem_index >= 0) {
            const Operand &last = out.operands[out.operand_count - 1];
            if (static_cast<int>(out.operand_count) - 1 > mem_index &&
                last.kind == OperandKind::kImm) {
                out.post_index = true;
                out.writeback_disp = static_cast<int64_t>(last.imm);
                /* Post-index: the access uses the base address *without* the offset; the
                 * offset only updates the base afterwards.  capstone reports the offset in
                 * the memory operand as well, so clear it here or every post-index access
                 * would read/write base+offset. */
                out.operands[mem_index].disp = 0;
            } else {
                out.writeback_disp = out.operands[mem_index].disp;
                /* Pre-index: the access itself uses base+offset. */
                out.operands[mem_index].disp = out.writeback_disp;
            }
        }
    }

    if (has_cond_operand(out.opcode) && detail.cc != ARM64_CC_INVALID) {
        if (out.operand_count >= kMaxOperands) {
            out.unsupported = true;
            return out;
        }
        Operand &cond = out.operands[out.operand_count];
        cond.kind = OperandKind::kCond;
        cond.cond = out.cond;
        ++out.operand_count;
    }

    if (out.opcode == Opcode::kHlt || out.opcode == Opcode::kBrk || out.opcode == Opcode::kSvc ||
        out.opcode == Opcode::kHvc || out.opcode == Opcode::kLse) {
        out.trap = true;
    }

    return out;
}

const char *opcode_name(Opcode opcode)
{
    switch (opcode) {
    case Opcode::kUnsupported:
        return "unsupported";
    case Opcode::kNop:
        return "nop";
    case Opcode::kMov:
        return "mov";
    case Opcode::kMovz:
        return "movz";
    case Opcode::kMovn:
        return "movn";
    case Opcode::kMovk:
        return "movk";
    case Opcode::kAdd:
        return "add";
    case Opcode::kSub:
        return "sub";
    case Opcode::kCmp:
        return "cmp";
    case Opcode::kCmn:
        return "cmn";
    case Opcode::kNeg:
        return "neg";
    case Opcode::kAdc:
        return "adc";
    case Opcode::kSbc:
        return "sbc";
    case Opcode::kMul:
        return "mul";
    case Opcode::kMadd:
        return "madd";
    case Opcode::kMsub:
        return "msub";
    case Opcode::kSmulh:
        return "smulh";
    case Opcode::kUmulh:
        return "umulh";
    case Opcode::kSdiv:
        return "sdiv";
    case Opcode::kUdiv:
        return "udiv";
    case Opcode::kAnd:
        return "and";
    case Opcode::kOrr:
        return "orr";
    case Opcode::kEor:
        return "eor";
    case Opcode::kOrn:
        return "orn";
    case Opcode::kBic:
        return "bic";
    case Opcode::kEon:
        return "eon";
    case Opcode::kMvn:
        return "mvn";
    case Opcode::kTst:
        return "tst";
    case Opcode::kLsl:
        return "lsl";
    case Opcode::kLsr:
        return "lsr";
    case Opcode::kAsr:
        return "asr";
    case Opcode::kRor:
        return "ror";
    case Opcode::kUbfm:
        return "ubfm";
    case Opcode::kSbfm:
        return "sbfm";
    case Opcode::kBfm:
        return "bfm";
    case Opcode::kUbfx:
        return "ubfx";
    case Opcode::kSbfx:
        return "sbfx";
    case Opcode::kBfxil:
        return "bfxil";
    case Opcode::kExtr:
        return "extr";
    case Opcode::kClz:
        return "clz";
    case Opcode::kCls:
        return "cls";
    case Opcode::kRbit:
        return "rbit";
    case Opcode::kRev:
        return "rev";
    case Opcode::kRev16:
        return "rev16";
    case Opcode::kRev32:
        return "rev32";
    case Opcode::kCsel:
        return "csel";
    case Opcode::kCsinc:
        return "csinc";
    case Opcode::kCsinv:
        return "csinv";
    case Opcode::kCsneg:
        return "csneg";
    case Opcode::kCset:
        return "cset";
    case Opcode::kCsetm:
        return "csetm";
    case Opcode::kCinc:
        return "cinc";
    case Opcode::kCinv:
        return "cinv";
    case Opcode::kCneg:
        return "cneg";
    case Opcode::kCcmp:
        return "ccmp";
    case Opcode::kCcmn:
        return "ccmn";
    case Opcode::kB:
        return "b";
    case Opcode::kBCond:
        return "b.cond";
    case Opcode::kBl:
        return "bl";
    case Opcode::kBr:
        return "br";
    case Opcode::kBlr:
        return "blr";
    case Opcode::kRet:
        return "ret";
    case Opcode::kCbz:
        return "cbz";
    case Opcode::kCbnz:
        return "cbnz";
    case Opcode::kTbz:
        return "tbz";
    case Opcode::kTbnz:
        return "tbnz";
    case Opcode::kAdr:
        return "adr";
    case Opcode::kAdrp:
        return "adrp";
    case Opcode::kLdr:
        return "ldr";
    case Opcode::kStr:
        return "str";
    case Opcode::kLdrb:
        return "ldrb";
    case Opcode::kStrb:
        return "strb";
    case Opcode::kLdrh:
        return "ldrh";
    case Opcode::kStrh:
        return "strh";
    case Opcode::kLdrsb:
        return "ldrsb";
    case Opcode::kLdrsh:
        return "ldrsh";
    case Opcode::kLdrsw:
        return "ldrsw";
    case Opcode::kFmov:
        return "fmov";
    case Opcode::kScvtf:
        return "scvtf";
    case Opcode::kUcvtf:
        return "ucvtf";
    case Opcode::kFcvtzs:
        return "fcvtzs";
    case Opcode::kFcvtzu:
        return "fcvtzu";
    case Opcode::kFcvt:
        return "fcvt";
    case Opcode::kFadd:
        return "fadd";
    case Opcode::kFsub:
        return "fsub";
    case Opcode::kFmin:
        return "fmin";
    case Opcode::kFmax:
        return "fmax";
    case Opcode::kFminnm:
        return "fminnm";
    case Opcode::kFmaxnm:
        return "fmaxnm";
    case Opcode::kFmul:
        return "fmul";
    case Opcode::kFnmul:
        return "fnmul";
    case Opcode::kFmadd:
        return "fmadd";
    case Opcode::kFmsub:
        return "fmsub";
    case Opcode::kFnmadd:
        return "fnmadd";
    case Opcode::kFnmsub:
        return "fnmsub";
    case Opcode::kFdiv:
        return "fdiv";
    case Opcode::kFabs:
        return "fabs";
    case Opcode::kFneg:
        return "fneg";
    case Opcode::kFsqrt:
        return "fsqrt";
    case Opcode::kFrinta:
        return "frinta";
    case Opcode::kFrintn:
        return "frintn";
    case Opcode::kFrintp:
        return "frintp";
    case Opcode::kFrintm:
        return "frintm";
    case Opcode::kFrintz:
        return "frintz";
    case Opcode::kFrintx:
        return "frintx";
    case Opcode::kFrinti:
        return "frinti";
    case Opcode::kFrint32z:
        return "frint32z";
    case Opcode::kFrint32x:
        return "frint32x";
    case Opcode::kFrint64z:
        return "frint64z";
    case Opcode::kFrint64x:
        return "frint64x";
    case Opcode::kFjcvtzs:
        return "fjcvtzs";
    case Opcode::kCfinv:
        return "cfinv";
    case Opcode::kAxflag:
        return "axflag";
    case Opcode::kXaflag:
        return "xaflag";
    case Opcode::kSetf8:
        return "setf8";
    case Opcode::kSetf16:
        return "setf16";
    case Opcode::kRmif:
        return "rmif";
    case Opcode::kIns:
        return "ins";
    case Opcode::kUmov:
        return "umov";
    case Opcode::kSmov:
        return "smov";

    case Opcode::kFcmp:
        return "fcmp";
    case Opcode::kFcmpe:
        return "fcmpe";
    case Opcode::kFccmp:
        return "fccmp";
    case Opcode::kFccmpe:
        return "fccmpe";
    case Opcode::kFcsel:
        return "fcsel";
    case Opcode::kLdp:
        return "ldp";
    case Opcode::kStp:
        return "stp";
    case Opcode::kVecLd:
        return "vecld";
    case Opcode::kVecLdrLit:
        return "vecldrlit";
    case Opcode::kVecSt:
        return "vecst";
    case Opcode::kVecFpMinMax:
        return "vecfpminmax";
    case Opcode::kVecFpMul:
        return "vecfpmul";
    case Opcode::kVecFpCmp:
        return "vecfpcmp";
    case Opcode::kVecFpPair:
        return "vecfppair";
    case Opcode::kVecFpRecip:
        return "vecfprecip";
    case Opcode::kVecCnt:
        return "cnt";
    case Opcode::kVecRbit:
        return "vrbit";
    case Opcode::kVecSqUnary:
        return "vecsqunary";
    case Opcode::kVecAbdAba:
        return "vecabd";
    case Opcode::kVecAddp:
        return "vecaddp";
    case Opcode::kVecMinMax:
        return "vecminmax";
    case Opcode::kVecMinMaxP:
        return "vecminmaxp";
    case Opcode::kVecCrypto:
        return "veccrypto";
    case Opcode::kVecAdalp:
        return "vecadalp";
    case Opcode::kDup:
        return "dup";
    case Opcode::kVecMov:
        return "vmov";
    case Opcode::kVecMovi:
        return "movi";
    case Opcode::kVecMvni:
        return "mvni";
    case Opcode::kVecCopy:
        return "mov";
    case Opcode::kVecAnd:
        return "and";
    case Opcode::kVecOrr:
        return "orr";
    case Opcode::kVecEor:
        return "eor";
    case Opcode::kVecBic:
        return "bic";
    case Opcode::kVecOrn:
        return "orn";
    case Opcode::kVecOrrImm:
        return "orr";
    case Opcode::kVecBicImm:
        return "bic";
    case Opcode::kVecFmovImm:
        return "fmov";
    case Opcode::kVecAdd:
        return "add";
    case Opcode::kVecSub:
        return "sub";
    case Opcode::kVecNeg:
        return "neg";
    case Opcode::kVecAbs:
        return "abs";
    case Opcode::kVecCmp:
        return "cm";
    case Opcode::kVecBsl:
        return "bsl";
    case Opcode::kVecBit:
        return "bit";
    case Opcode::kVecBif:
        return "bif";
    case Opcode::kVecExt:
        return "ext";
    case Opcode::kVecMul:
        return "vmul";
    case Opcode::kVecMulWide:
        return "vmull";
    case Opcode::kVecWideAddSub:
        return "vwideadd";
    case Opcode::kVecWidenShift:
        return "vshll";
    case Opcode::kVecNarrow:
        return "vxtn";
    case Opcode::kVecAddhn:
        return "vaddhn";
    case Opcode::kVecShiftImm:
        return "vshift";
    case Opcode::kVecShiftReg:
        return "vshiftreg";
    case Opcode::kVecSat:
        return "vsat";
    case Opcode::kLdpsw:
        return "ldpsw";
    case Opcode::kLdur:
        return "ldur";
    case Opcode::kStur:
        return "stur";
    case Opcode::kLdurb:
        return "ldurb";
    case Opcode::kSturb:
        return "sturb";
    case Opcode::kLdurh:
        return "ldurh";
    case Opcode::kSturh:
        return "sturh";
    case Opcode::kLdursb:
        return "ldursb";
    case Opcode::kLdursh:
        return "ldursh";
    case Opcode::kLdursw:
        return "ldursw";
    case Opcode::kLdxr:
        return "ldxr";
    case Opcode::kLdaxr:
        return "ldaxr";
    case Opcode::kStxr:
        return "stxr";
    case Opcode::kStlxr:
        return "stlxr";
    case Opcode::kLdxp:
        return "ldxp";
    case Opcode::kLdaxp:
        return "ldaxp";
    case Opcode::kStxp:
        return "stxp";
    case Opcode::kStlxp:
        return "stlxp";
    case Opcode::kLdar:
        return "ldar";
    case Opcode::kStlr:
        return "stlr";
    case Opcode::kClrex:
        return "clrex";
    case Opcode::kLseCas:
        return "cas";
    case Opcode::kLseCasP:
        return "casp";
    case Opcode::kLse:
        return "lse";
    case Opcode::kMrs:
        return "mrs";
    case Opcode::kMsr:
        return "msr";
    case Opcode::kHlt:
        return "hlt";
    case Opcode::kBrk:
        return "brk";
    case Opcode::kSvc:
        return "svc";
    case Opcode::kHvc:
        return "hvc";
    case Opcode::kSmc:
        return "smc";
    case Opcode::kGxfEnter:
        return "genter";
    case Opcode::kGxfExit:
        return "gexit";
    case Opcode::kEret:
        return "eret";
    case Opcode::kTlbi:
        return "tlbi";
    case Opcode::kDc:
        return "dc";
    case Opcode::kIc:
        return "ic";
    case Opcode::kAt:
        return "at";
    case Opcode::kWfe:
        return "wfe";
    case Opcode::kWfi:
        return "wfi";
    case Opcode::kSev:
        return "sev";
    case Opcode::kSevl:
        return "sevl";
    case Opcode::kYield:
        return "yield";
    case Opcode::kIsb:
        return "isb";
    case Opcode::kDsb:
        return "dsb";
    case Opcode::kDmb:
        return "dmb";
    default:
        return "unsupported";
    }
}

} // namespace xlt
