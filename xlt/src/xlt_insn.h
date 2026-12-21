// SPDX-License-Identifier: MIT
/*
 * xlt_insn.h — the architecture-neutral instruction model shared by the decoder, the lifter and
 * the JIT.
 *
 * The decoder fills one Insn per 32-bit AArch64 instruction. Nothing in this header mentions
 * capstone: the decoder's backend may change without changing the lifters, and the model is
 * deliberately small enough to be produced by a table-driven decoder later.
 *
 * Conventions:
 *   - pc-relative operands (branches, ADR/ADRP and literal loads) are stored as absolute guest
 *     virtual addresses, not as byte offsets;
 *   - `access_width` is the number of bytes transferred by one element of a load/store, while
 *     `access_count` is the number of registers transferred (1, or 2 for LDP/STP);
 *   - post-indexed addressing is represented by a MEM operand with disp 0 followed by the
 *     trailing immediate operand; `post_index` and `writeback_disp` make that explicit;
 *   - an unsupported instruction is still returned with pc/raw filled in and `unsupported` set,
 *     so a caller can diagnose or skip exactly four bytes without looping.
 */
#ifndef XLT_INSN_H
#define XLT_INSN_H

#include <cstdint>

namespace xlt
{

/* General-purpose register identity. kSp is the stack pointer and kZr the zero register; the
 * 32/64-bit view lives in RegRef::width, so there is exactly one kZr for both WZR and XZR. */
enum class Gpr : uint8_t {
    k0,
    k1,
    k2,
    k3,
    k4,
    k5,
    k6,
    k7,
    k8,
    k9,
    k10,
    k11,
    k12,
    k13,
    k14,
    k15,
    k16,
    k17,
    k18,
    k19,
    k20,
    k21,
    k22,
    k23,
    k24,
    k25,
    k26,
    k27,
    k28,
    k29,
    k30,
    kSp,
    kZr,
};

/* A register reference. width is 32 or 64; width == 0 means "not present" (an absent memory
 * index, for example). */
struct RegRef {
    Gpr gpr = Gpr::k0;
    uint8_t width = 0;

    constexpr bool valid() const
    {
        return width == 32 || width == 64;
    }
    constexpr bool is_zero() const
    {
        return gpr == Gpr::kZr;
    }
    constexpr bool is_sp() const
    {
        return gpr == Gpr::kSp;
    }
};

/* AArch64 condition codes, in architectural encoding order (EQ == 0 ... NV == 15). The decoder
 * maps capstone's one-based cc values onto this enum. kAl means "no condition" for instructions
 * that do not read the flags. */
enum class Cond : uint8_t {
    kEq = 0,
    kNe = 1,
    kHs = 2,
    kLo = 3,
    kMi = 4,
    kPl = 5,
    kVs = 6,
    kVc = 7,
    kHi = 8,
    kLs = 9,
    kGe = 10,
    kLt = 11,
    kGt = 12,
    kLe = 13,
    kAl = 14,
    kNv = 15,
};

enum class ShiftType : uint8_t {
    kNone = 0,
    kLsl,
    kLsr,
    kAsr,
    kRor,
    kMsl,
};

/* AArch64 extenders. The values are the architectural ones (not capstone's), so a later decoder
 * can fill this field straight from the instruction word. */
enum class ExtendType : uint8_t {
    kNone = 0,
    kUxtb = 1,
    kUxth = 2,
    kUxtw = 3,
    kUxtx = 4,
    kSxtb = 5,
    kSxth = 6,
    kSxtw = 7,
    kSxtx = 8,
};

enum class OperandKind : uint8_t {
    kNone = 0,
    kReg,
    kImm,
    kMem,
    kVec, /* one 128-bit SIMD/FP register; `vec` is the index 0..31 */
    kSysReg,
    kCond,
    kPstate,
};

/* One operand. Only the members selected by `kind` are meaningful:
 *   kReg     -> reg
 *   kImm     -> imm (absolute address for pc-relative forms)
 *   kMem     -> base, index (may be !valid), disp, shift/shift_amount or extend/extend_amount
 *   kSysReg  -> sysreg (the raw MRS/MSR encoding, e.g. NZCV == 0xda10)
 *   kCond    -> cond
 *   kPstate  -> pstate (raw capstone PSTATE field, e.g. SPSel/DAIFSet/DAIFClr)
 * Shift and extend are mutually exclusive; the decoder clears `shift` when it sets `extend`. */
struct Operand {
    OperandKind kind = OperandKind::kNone;
    RegRef reg;
    RegRef base;
    RegRef index;
    uint8_t vec = 0;        /* kVec index 0..31 */
    uint8_t vec_width = 16; /* scalar/vector access width in bytes */
    uint8_t vas = 0;        /* capstone vector arrangement (kDup) */
    int8_t vec_index = -1;  /* capstone vector lane index, -1 if none */
    uint64_t imm = 0;
    int64_t disp = 0;
    ShiftType shift = ShiftType::kNone;
    uint8_t shift_amount = 0;
    ExtendType extend = ExtendType::kNone;
    uint8_t extend_amount = 0;
    uint16_t sysreg = 0;
    uint16_t pstate = 0;
    Cond cond = Cond::kAl;
};

/* The neutral opcode set M1 needs. Instructions outside this set are reported as kUnsupported
 * rather than guessed at. `sets_flags` distinguishes ADD from ADDS, SUB from SUBS, etc. */
enum class Opcode : uint16_t {
    kUnsupported = 0,
    kNop,

    /* Moves. */
    kMov,
    kMovz,
    kMovn,
    kMovk,

    /* Integer arithmetic. */
    kAdd,
    kSub,
    kCmp,
    kCmn,
    kNeg,
    kAdc,
    kSbc,
    kMul,
    kMadd,
    kMsub,
    kSmulh,
    kUmulh,
    kSdiv,
    kUdiv,

    /* Logical. */
    kAnd,
    kOrr,
    kEor,
    kOrn,
    kBic,
    kEon,
    kMvn,
    kTst,

    /* Shifts and bitfields. */
    kLsl,
    kLsr,
    kAsr,
    kRor,
    kUbfm,
    kSbfm,
    kBfm,
    kUbfx,
    kSbfx,
    kBfxil,
    kExtr,
    kClz,
    kCls,
    kRbit,
    kRev,
    kRev16,
    kRev32,

    /* Conditional select and compare. */
    kCsel,
    kCsinc,
    kCsinv,
    kCsneg,
    kCset,
    kCsetm,
    kCinc,
    kCinv,
    kCneg,
    kCcmp,
    kCcmn,

    /* Control flow and pc-relative address formation. */
    kB,
    kBCond,
    kBl,
    kBr,
    kBlr,
    kRet,
    kCbz,
    kCbnz,
    kTbz,
    kTbnz,
    kAdr,
    kAdrp,

    /* Loads and stores. */
    kLdr,
    kStr,
    kLdrb,
    kStrb,
    kLdrh,
    kStrh,
    kLdrsb,
    kLdrsh,
    kLdrsw,
    kLdp,
    kStp,
    kStzero,  /* legacy zero-store alias; no longer produced for vector stores */
    kVecLd,   /* q-register load; access_width 16, access_count 1 or 2 */
    kVecLdrLit, /* SIMD PC-relative literal load; operand 1 imm = target address */
    kVecSt,   /* q-register store */
    kIns,     /* vector element insert */
    kUmov,    /* vector lane to GPR, zero extend */
    kSmov,    /* vector lane to GPR, sign extend */
    kDup,     /* dup vector, GPR; access_width = elem bytes, access_count = lanes */
    kVecMov,  /* mov GPR, vector lane 0 */
    kVecMovi, /* movi/mvni vector immediate */
    kVecCopy, /* mov vector, vector */
    kVecAnd,  /* and vector, vector */
    kVecOrr,
    kVecEor,
    kVecBic,
    kVecOrn,
    kVecOrrImm,
    kVecMvni,
    kVecBicImm,  /* bic vector, immediate (2 operand, reads dest) */
    kVecFmovImm, /* fmov vector, immediate (h/s/d) */
    kVecAdd,
    kVecSub,
    kVecNeg,
    kVecAbs,
    kVecCmp,
    kVecBsl,
    kVecBit,
    kVecBif,
    kVecExt,
    kVecMul,        /* vector multiply, vec_op 0=mul,1=mla,2=mls */
    kVecMulWide,    /* widening multiply, vec_op 0..5; vec_upper for *2 */
    kVecWideAddSub, /* widening add/sub, vec_op 0..7; vec_upper for *2 */
    kVecWidenShift, /* sshll/ushll, vec_op 0=signed,1=unsigned; vec_upper */
    kVecNarrow,     /* xtn/sqxtn/sqxtun, vec_op 0..2; vec_upper */
    kVecAddhn,      /* addhn/raddhn, vec_op 0/1; vec_upper */
    kVecShiftImm,   /* immediate shifts, vec_op 0..11 */
    kVecShiftReg,   /* ushl/sshl, vec_op 0/1 */
    kVecSat,        /* sqadd/uqadd/sqsub/uqsub, vec_op 0..3 */
    kVecTbl,        /* tbl/tbx, vec_op 0=tbl,1=tbx; access_width = result bytes */
    kVecZip,        /* zip1/zip2/uzp1/uzp2/trn1/trn2, vec_op 0..5 */
    kVecRev,        /* rev16/rev32/rev64 vector, vec_op 0..2; access_width = bytes */
    kVecReduce,     /* addv/smaxv/umaxv/sminv/uminv/saddlv/uaddlv, vec_op 0..6 */
    kVecAdalp,      /* sadalp/uadalp (pairwise add and accumulate long), vec_op 0/1 */
    kVecLdStruct,   /* ld1..ld4/ld1r..ld4r; access_width = elem bytes, access_count =
                     * lanes, vec_op = structure count, lane index in the last vector operand */
    kVecStStruct,   /* st1..st4, same encoding of access_width/access_count/vec_op */
    kVecFpMinMax,   /* fmin/fmax/fminnm/fmaxnm (vec), fabd (vec/sca), vec_op 0..4 */
    kVecFpMul,      /* fmla/fmls/fmul/fmulx (vec/sca, 3-same or indexed), vec_op 0..3 */
    kVecFpCmp,      /* fcmeq/fcmge/fcmgt/fcmle/fcmlt/facge/facgt (vec/sca), vec_op 0..6 */
    kVecFpPair,     /* faddp/fmaxp/fminp/fmaxnmp/fminnmp & fmaxv/fminv/fmaxnmv/fminnmv */
    kVecFpRecip,    /* frecpe/frsqrte/frecps/frsqrts/frecpx (vec/sca), vec_op 0..4 */
    kVecCnt,        /* cnt: per-byte population count; access_width 1, access_count 8/16 */
    kVecRbit,       /* rbit (vector): per-byte bit reversal; access_width 1 */
    kVecSqUnary,    /* sqabs/sqneg, vec_op 0/1 */
    kVecAbdAba,     /* sabd/uabd/saba/uaba, vec_op 0..3 */
    kVecAddp,       /* addp; vec_op 0 = vector pairwise, 1 = scalar pairwise */
    kVecMinMax,     /* smax/umax/smin/umin (three same); vec_op 0..3 */
    kVecMinMaxP,    /* smaxp/umaxp/sminp/uminp; vec_op 0..3 */
    kVecCrypto,     /* Armv8 crypto SHA-1/SHA-256 update instructions, always .4S.
                     * vec_op: 0 sha256su0, 1 sha256su1, 2 sha256h, 3 sha256h2,
                     * 4 sha1c, 5 sha1p, 6 sha1m, 7 sha1h, 8 sha1su0, 9 sha1su1.
                     * Two-operand forms (sha256su0, sha1h) carry Vd and the source
                     * vector; three-operand forms carry Vd (state), Vn and Vm. */

    kVecPmull,      /* pmull/pmull2 (FEAT_PMULL): carry-less multiply.  vec_op 0 = low
                     * half (pmull), 1 = high half (pmull2); access_width 8 for the
                     * .1d/.2d 64x64 form, 1 for the .8b 8x8 form. */

    kVecCrypto4,    /* FEAT_SHA3 four-operand forms: eor3 (vec_op 0), bcax (vec_op 1).
                     * Operands Vd, Vn, Vm, Va; d = n ^ m ^ a (eor3) / n ^ (m & ~a) (bcax). */

    kCrc32,         /* FEAT_CRC32: crc32b/h/w/x and the C variants (vec_op 0..7).  Operands
                     * Wd (accumulator, in/out), Wn, Wm/Xm (the data word). */

    /* Scalar floating point (raw low bits of v[32]). */
    kFmov,
    kScvtf,
    kUcvtf,
    kFcvtzs,
    kFcvtzu,
    kFcvt,
    kFadd,
    kFsub,
    kFmin,
    kFmax,
    kFminnm, /* fminnm (scalar) */
    kFmaxnm, /* fmaxnm (scalar) */
    kFmul,
    kFnmul,
    kFmadd,
    kFmsub,
    kFnmadd,
    kFnmsub,
    kFdiv,
    kFabs,
    kFneg,
    kFsqrt,
    kFrinta,
    kFrintn,
    kFrintp,
    kFrintm,
    kFrintz,
    kFrintx,
    kFrinti,
    kFrint32z,
    kFrint32x,
    kFrint64z,
    kFrint64x,
    kFjcvtzs,
    kFcmp,
    kFcmpe,
    kFccmp,
    kFccmpe,
    kFcsel,
    /* FEAT_FlagM / FEAT_FlagM2 */
    kCfinv,
    kAxflag,
    kXaflag,
    kSetf8,
    kSetf16,
    kRmif,

    kLdpsw,
    kLdur,
    kStur,
    kLdurb,
    kSturb,
    kLdurh,
    kSturh,
    kLdursb,
    kLdursh,
    kLdursw,

    /* Exclusive, acquire/release and atomic memory operations. */
    kLdxr,
    kLdaxr,
    kStxr,
    kStlxr,
    kLdxp,
    kLdaxp,
    kStxp,
    kStlxp,
    kLdar,
    kLdapr, /* FEAT_LRCPC load-acquire RCpc: LDAPR/LDAPRB/LDAPRH */
    kStlr,
    kClrex,
    kLse, /* unsupported LSE atomic trap */
    kLseAt, /* ARMv8.1 LSE atomic read-modify-write (ldadd/ldclr/.../swp) */
    kLseCas, /* ARMv8.1 LSE compare-and-swap */
    kLseCasP, /* ARMv8.1 LSE 128-bit pair compare-and-swap (casp) */

    /* System and hints. */
    kMrs,
    kMsr,
    kHlt,
    kBrk,
    kSvc,
    kHvc,
    kSmc,
    kGxfEnter, /* M1.22 Apple in-band GXF: 0x00201420|tag (TCG semantics) */
    kGxfExit,  /* M1.22 Apple in-band GXF: 0x00201400 */
    kEret,
    kPacga, /* pointer authentication code, generic key: Xd = PACGA(Xn, Xm)<63:32>:0 */
    kTlbi,
    kDc,
    kIc,
    kAt, /* AT address translation: writes PAR_EL1, raises no exception */
    kWfe,
    kWfi,
    kSev,
    kSevl,
    kYield,
    kIsb,
    kDsb,
    kDmb,
};

constexpr bool vec_is_64(uint8_t vas)
{
    return vas == 1 || vas == 3 || vas == 5 || vas == 7;
}

constexpr unsigned vec_elem_size(uint8_t vas)
{
    switch (vas) {
    case 1: case 2: return 1;
    case 3: case 4: return 2;
    case 5: case 6: return 4;
    case 7: case 8: return 8;
    default: return 0;
    }
}

constexpr uint8_t kMaxOperands = 8;

/* One decoded instruction. */
struct Insn {
    uint64_t pc = 0;
    uint32_t raw = 0;
    Opcode opcode = Opcode::kUnsupported;
    const char *mnemonic = "unsupported";
    uint8_t operand_count = 0;
    Operand operands[kMaxOperands];

    /* Memory access size: bytes per element (1/2/4/8) and number of registers (1 or 2). */
    uint8_t access_width = 0;
    uint8_t access_count = 0;
    uint8_t vec_op = 0; /* vector operation selector */
    bool vec_upper = false; /* *2 half-register form */
    bool vec_lanes = false; /* whole-vector SIMD 2-reg misc form (.2d/.4s/.2s), bit ops */
    bool vec_scalar = false; /* scalar d-register form of the conversion ops (ucvtf d1, d1) */
    bool vec_replicate = false; /* ld1r/ld2r/ld3r/ld4r replicate form */
    bool mul_signed = false; /* scalar SMULL/SMLAL family sign-extends W sources */

    /* Condition of the instruction, kAl when none. It is also appended as a kCond operand for
     * instructions whose assembly syntax carries one. */
    Cond cond = Cond::kAl;

    bool sets_flags = false;
    bool reads_flags = false;

    /* Writeback and post-index addressing. */
    bool writeback = false;
    bool post_index = false;
    int64_t writeback_disp = 0;

    /* Control flow. Direct branches have has_target and target set; BR/BLR/RET only have the
     * register operand. */
    bool is_branch = false;
    bool is_call = false;
    /* BRAA/BRAB/BLRAA/BLRAB (and Z forms): the target register holds a PAC-signed pointer,
     * so the branch must authenticate/strip it (QEMU pauth_auth -> pauth_original_ptr). */
    bool pac_auth = false;
    bool is_return = false;
    bool has_target = false;
    uint64_t target = 0;

    /* HLT/BRK/SVC raise a guest trap; the lifter decides whether it can resume. */
    bool trap = false;

    /* The word is not an encoding the engine (or capstone) can identify and is not a
     * valid-but-unimplemented instruction (LSE CASP/LDAPR stay `unsupported`).  P2
     * delivers the architectural Undefined Instruction exception (EC 0x00) for
     * these instead of exiting the engine. */
    bool undefined_encoding = false;

    /* SBFM/UBFM insertion forms (SBFIZ/UBFIZ/SXT*) insert a field in zeros;
     * extract forms (SBFX/UBFX) shift the field down. */
    bool bitfield_insert = false;

    /* ARMv8.1 LSE atomics: operation selector (vec_op) and ordering:
     * 0 relaxed, 1 acquire (a), 2 release (l), 3 acq_rel (al). */
    unsigned lse_op = 0;
    unsigned lse_order = 0;

    /* AT address-translation selector:
     * 0 S1E1R, 1 S1E1W, 2 S1E0R, 3 S1E0W, 4 S1E2R, 5 S1E2W,
     * 6 S12E1R, 7 S12E1W, 8 S12E0R, 9 S12E0W. */
    unsigned at_op = 0;

    bool unsupported = false;
};

/* Canonical, static name for an opcode (e.g. "add", "b.cond", "ldp"). */
const char *opcode_name(Opcode opcode);

} // namespace xlt

#endif /* XLT_INSN_H */
