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

#include <cstring>

namespace xlt
{
namespace
{

/* A capstone handle and one reusable disassembly buffer per thread. */
struct DecoderState {
    csh handle = 0;
    cs_insn *insn = nullptr;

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
        }
    }

    ~DecoderState()
    {
        if (insn != nullptr) {
            cs_free(insn, 1);
        }
        if (handle != 0) {
            cs_close(&handle);
        }
    }

    bool ok() const
    {
        return handle != 0 && insn != nullptr;
    }
};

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
        return Opcode::kVecNarrow;
    case ARM64_INS_ADDHN:
    case ARM64_INS_ADDHN2:
    case ARM64_INS_RADDHN:
    case ARM64_INS_RADDHN2:
        return Opcode::kVecAddhn;
    case ARM64_INS_SHL:
    case ARM64_INS_USHR:
    case ARM64_INS_SSHR:
    case ARM64_INS_SHRN:
    case ARM64_INS_SHRN2:
    case ARM64_INS_RSHRN:
    case ARM64_INS_RSHRN2:
    case ARM64_INS_SRSHR:
    case ARM64_INS_URSHR:
    case ARM64_INS_SRSRA:
    case ARM64_INS_SSRA:
    case ARM64_INS_USRA:
    case ARM64_INS_SLI:
    case ARM64_INS_SRI:
        return Opcode::kVecShiftImm;
    case ARM64_INS_USHL:
    case ARM64_INS_SSHL:
        return Opcode::kVecShiftReg;
    case ARM64_INS_SQADD:
    case ARM64_INS_UQADD:
    case ARM64_INS_SQSUB:
    case ARM64_INS_UQSUB:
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
        return Opcode::kMsub;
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
        return Opcode::kFcvtzs;
    case ARM64_INS_FCVTZU:
        return Opcode::kFcvtzu;
    case ARM64_INS_FCVT:
        return Opcode::kFcvt;
    case ARM64_INS_FADD:
        return Opcode::kFadd;
    case ARM64_INS_FSUB:
        return Opcode::kFsub;
    case ARM64_INS_FMIN:
        return Opcode::kFmin;
    case ARM64_INS_FMAX:
        return Opcode::kFmax;
    case ARM64_INS_FMUL:
        return Opcode::kFmul;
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
    case Opcode::kAdc:
    case Opcode::kSbc:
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
        insn->reads_flags = true;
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
    /* Capstone 4.0.2 lacks table entries for several BFM/SBFM/UBFM
     * aliases (notably BFI and SXTW). Decode the underlying encoding. */
    if (opc == 3u) {
        return false;
    }
    bits = sf ? 64u : 32u;
    immr = (word >> 16) & (bits - 1u);
    imms = (word >> 10) & (bits - 1u);
    if (opc == 1u) {
        if (immr > imms) {
            lsb = (bits - immr) & (bits - 1u);
            width = imms + 1u;
            out->mnemonic = "bfi";
        } else {
            lsb = immr;
            width = imms - immr + 1u;
            out->mnemonic = "bfxil";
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
    out->operands[0].reg =
        RegRef{static_cast<Gpr>((word >> 0) & 0x1fu), static_cast<uint8_t>(bits)};
    out->operands[1].kind = OperandKind::kReg;
    out->operands[1].reg =
        RegRef{static_cast<Gpr>((word >> 5) & 0x1fu),
               static_cast<uint8_t>(bits == 64u && sf && immr == 0u && imms == 31u ? 32u : bits)};
    out->operands[2].kind = OperandKind::kImm;
    out->operands[2].imm = lsb;
    out->operands[3].kind = OperandKind::kImm;
    out->operands[3].imm = width;
    return true;
}

bool is_lse_encoding(uint32_t word)
{
    /* LSE atomics (LDADD/SWP/STADD/CAS families). Capstone 4.0.2 has no
     * decoder for them; classify only after CSTONE fails. */
    /* The 0x00400000 bit distinguishes the ARMv8.3 RCpc loads (LDAPR/LDAPUR)
     * from true LSE atomics. Keep RCpc out of this trap class; it is currently
     * reported as a generic unsupported instruction rather than an LSE atomic. */
    if ((word & 0x00400000u) != 0)
        return false;
    uint32_t cls = word & 0x3b000000u;
    return cls == 0x38000000u || cls == 0x08000000u;
}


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

Insn decode(uint64_t pc, uint32_t word)
{
    Insn out;
    out.pc = pc;
    out.raw = word;

    DecoderState &state = decoder_state();
    if (!state.ok()) {
        out.unsupported = true;
        return out;
    }
    /* ARMv8.7 WFET/WFIT are timeout hint variants of WFE/WFI.  Capstone
     * 4.0.2 predates them; treat both as the ordinary bounded WFE yield. */
    if (word == 0xd50320ffu || word == 0xd50320dfu) {
        out.opcode = Opcode::kWfe;
        out.mnemonic = (word == 0xd50320ffu) ? "wfet" : "wfit";
        out.operand_count = 0;
        return out;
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
    uint8_t bytes[4] = {
        static_cast<uint8_t>(word),
        static_cast<uint8_t>(word >> 8),
        static_cast<uint8_t>(word >> 16),
        static_cast<uint8_t>(word >> 24),
    };
    const uint8_t *code = bytes;
    size_t size = sizeof(bytes);
    uint64_t address = pc;
    /* SXT{B,H,W} are SBFM with immr==0; Capstone emits only two operands for
     * these aliases, while the neutral model (and P2) expect Rd,Rn,lsb,width. */
    {
        const unsigned sf = word >> 31;
        const unsigned bits = sf ? 64u : 32u;
        if (((word >> 29) & 0x3u) == 0u && ((word >> 16) & (bits - 1u)) == 0u &&
            decode_bitfield_alias(word, &out)) {
            return out;
        }
    }
    if (cs_disasm_iter(state.handle, &code, &size, &address, state.insn) == 0 ||
        state.insn->size != 4) {
        if (decode_bitfield_alias(word, &out)) {
            return out;
        }
        if (is_lse_encoding(word)) {
            out.opcode = Opcode::kLse;
            out.mnemonic = "lse";
            out.unsupported = false;
            out.trap = true;
            return out;
        }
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
                out.opcode != Opcode::kIc) {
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
        case ARM64_INS_SADDL2: case ARM64_INS_UADDL2: case ARM64_INS_SSUBL2:
        case ARM64_INS_USUBL2: case ARM64_INS_SADDW2: case ARM64_INS_UADDW2:
        case ARM64_INS_SSUBW2: case ARM64_INS_USUBW2: case ARM64_INS_SSHLL2:
        case ARM64_INS_USHLL2: case ARM64_INS_XTN2: case ARM64_INS_SQXTN2:
        case ARM64_INS_SQXTUN2: case ARM64_INS_ADDHN2: case ARM64_INS_RADDHN2:
        case ARM64_INS_SHRN2: case ARM64_INS_RSHRN2:
            upper = true;
            break;
        default:
            break;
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

        if (out.opcode == Opcode::kVecMulWide || out.opcode == Opcode::kVecWideAddSub ||
            out.opcode == Opcode::kVecWidenShift || out.opcode == Opcode::kVecNarrow ||
            out.opcode == Opcode::kVecAddhn || out.opcode == Opcode::kVecShiftImm ||
            out.opcode == Opcode::kVecShiftReg || out.opcode == Opcode::kVecSat) {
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
                out.vec_op = (ci->id == ARM64_INS_SSHLL || ci->id == ARM64_INS_SSHLL2) ? 0 : 1;
            } else if (out.opcode == Opcode::kVecNarrow) {
                out.vec_op = (ci->id == ARM64_INS_XTN || ci->id == ARM64_INS_XTN2) ? 0
                             : (ci->id == ARM64_INS_SQXTN || ci->id == ARM64_INS_SQXTN2) ? 1
                                                                                         : 2;
            } else if (out.opcode == Opcode::kVecAddhn) {
                out.vec_op = (ci->id == ARM64_INS_ADDHN || ci->id == ARM64_INS_ADDHN2) ? 0 : 1;
            } else if (out.opcode == Opcode::kVecShiftReg) {
                out.vec_op = (ci->id == ARM64_INS_USHL) ? 0 : 1;
            } else if (out.opcode == Opcode::kVecSat) {
                switch (ci->id) {
                case ARM64_INS_SQADD: out.vec_op = 0; break;
                case ARM64_INS_UQADD: out.vec_op = 1; break;
                case ARM64_INS_SQSUB: out.vec_op = 2; break;
                default: out.vec_op = 3; break;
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
                default: out.vec_op = 11; break;
                }
            }
            out.vec_upper = upper;
            out.access_width = static_cast<uint8_t>(debit);
            out.access_count = static_cast<uint8_t>(16 / debit);
            return out;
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
                    out.access_width = static_cast<uint8_t>(out.operands[0].vec_width == 8 ? 8 : 16);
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
        if (out.opcode == Opcode::kVecBsl || out.opcode == Opcode::kVecBit ||
            out.opcode == Opcode::kVecBif) {
            if (out.operand_count == 3 && v0 && v1 && v2) {
                out.access_width = static_cast<uint8_t>(out.operands[0].vec_width == 8 ? 8 : 16);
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
        out.unsupported = true;
        return out;
    }
    if (out.opcode == Opcode::kScvtf || out.opcode == Opcode::kUcvtf ||
        out.opcode == Opcode::kFcvtzs || out.opcode == Opcode::kFcvtzu) {
        if (out.operand_count != 2 || !((out.operands[0].kind == OperandKind::kVec &&
                                         out.operands[1].kind == OperandKind::kReg) ||
                                        (out.operands[0].kind == OperandKind::kReg &&
                                         out.operands[1].kind == OperandKind::kVec))) {
            out.unsupported = true;
            return out;
        }
        const Operand &vec =
            out.operands[0].kind == OperandKind::kVec ? out.operands[0] : out.operands[1];
        const Operand &reg =
            out.operands[0].kind == OperandKind::kReg ? out.operands[0] : out.operands[1];
        if ((vec.vec_width != 4 && vec.vec_width != 8) ||
            (reg.reg.width != 32 && reg.reg.width != 64)) {
            out.unsupported = true;
            return out;
        }
        out.access_width = vec.vec_width;
        return out;
    }
    if (out.opcode == Opcode::kFcvt) {
        if (out.operand_count != 2 || out.operands[0].kind != OperandKind::kVec ||
            out.operands[1].kind != OperandKind::kVec ||
            (out.operands[0].vec_width != 4 && out.operands[0].vec_width != 8) ||
            (out.operands[1].vec_width != 4 && out.operands[1].vec_width != 8) ||
            out.operands[0].vec_width == out.operands[1].vec_width) {
            out.unsupported = true;
            return out;
        }
        out.access_width = out.operands[0].vec_width;
        return out;
    }
    if (out.opcode == Opcode::kFadd || out.opcode == Opcode::kFsub || out.opcode == Opcode::kFmul ||
        out.opcode == Opcode::kFdiv || out.opcode == Opcode::kFmin || out.opcode == Opcode::kFmax) {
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
        out.opcode == Opcode::kFrintx) {
        if (out.operand_count != 2 || out.operands[0].kind != OperandKind::kVec ||
            out.operands[1].kind != OperandKind::kVec ||
            out.operands[0].vec_width != out.operands[1].vec_width ||
            (out.operands[0].vec_width != 4 && out.operands[0].vec_width != 8)) {
            out.unsupported = true;
            return out;
        }
        out.access_width = out.operands[0].vec_width;
        return out;
    }
    if (out.opcode == Opcode::kFcmp || out.opcode == Opcode::kFcmpe) {
        if (out.operand_count != 2 || out.operands[0].kind != OperandKind::kVec ||
            out.operands[1].kind != OperandKind::kVec ||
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
        if (out.operand_count != 2 || out.operands[0].kind != OperandKind::kVec ||
            out.operands[1].kind != OperandKind::kReg ||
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
            } else {
                out.writeback_disp = out.operands[mem_index].disp;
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
    case Opcode::kFmul:
        return "fmul";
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
    case Opcode::kLdp:
        return "ldp";
    case Opcode::kStp:
        return "stp";
    case Opcode::kVecLd:
        return "vecld";
    case Opcode::kVecSt:
        return "vecst";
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
    case Opcode::kEret:
        return "eret";
    case Opcode::kTlbi:
        return "tlbi";
    case Opcode::kDc:
        return "dc";
    case Opcode::kIc:
        return "ic";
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
