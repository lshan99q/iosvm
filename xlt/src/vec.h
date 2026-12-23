// SPDX-License-Identifier: MIT
#ifndef XLT_VEC_H
#define XLT_VEC_H

#include <cstdint>

extern "C" {

/* Whole-register logical ops: 0=and,1=orr,2=eor,3=bic,4=orn. */
void xlt_vec_logic(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                   uint64_t blo, uint64_t bhi);

/* Lane arithmetic: 0=add,1=sub; eb is 1,2,4,8 bytes. */
void xlt_vec_arith(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                   uint64_t blo, uint64_t bhi, unsigned eb);

/* Lane unary: 0=neg,1=abs. */
void xlt_vec_unary(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                   unsigned eb);

/* Lane compare, all-ones/zero result: 0=eq,1=ge(signed),2=gt(signed),3=hi(unsigned),
 * 4=hs(unsigned),5=tst. If zero!=0 compare A with zero. */
void xlt_vec_cmp(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                 uint64_t blo, uint64_t bhi, unsigned eb, int zero);

/* Bit-select: 0=bsl,1=bit,2=bif. a holds Vn (or old Vd for bit/bif), b holds Vm. */
void xlt_vec_bsl(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                 uint64_t blo, uint64_t bhi, uint64_t clo, uint64_t chi);

/* Byte extract: result = bytes [off, off+width) of A:B. */
void xlt_vec_ext(uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi, uint64_t blo,
                 uint64_t bhi, unsigned off, unsigned width);

void xlt_vec_movi(uint64_t *dlo, uint64_t *dhi, uint64_t imm, unsigned eb, unsigned lanes,
                  unsigned shift, int not_imm);
void xlt_vec_orr_imm(uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi, uint64_t imm,
                     unsigned eb, unsigned lanes, unsigned shift);
/* Integer multiply, same element width:
 *   0=mul, 1=mla, 2=mls,
 *   3=sqdmulh, 4=sqrdmulh, 5=sqrdmlah, 6=sqrdmlsh (eb=2 or 4, scalar/vector/indexed),
 *   7=sdot, 8=udot (eb=4, 2S/4S vector or 4B indexed). */
void xlt_vec_mul(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                 uint64_t blo, uint64_t bhi, uint64_t oldlo, uint64_t oldhi, unsigned eb,
                 unsigned lanes, int elem);

/* Widening multiply / abs-diff:
 *   0=smull, 1=umull, 2=smlal, 3=umlal, 4=smlsl, 5=umlsl,
 *   6=sqdmull, 7=sqdmlal, 8=sqdmlsl,
 *   9=sabdl, 10=uabdl, 11=sabal, 12=uabal.
 * dst_off/src_off select the half for *2 forms; elem >= 0 for indexed. */
void xlt_vec_mul_wide(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                      uint64_t blo, uint64_t bhi, uint64_t oldlo, uint64_t oldhi,
                      unsigned dst_eb, unsigned src_eb, unsigned lanes, unsigned dst_off,
                      unsigned src_off, int elem);

/* Widening add/sub: 0=saddl,1=uaddl,2=ssubl,3=usubl,4=saddw,5=uaddw,6=ssubw,7=usubw. */
void xlt_vec_wide_addsub(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                         uint64_t blo, uint64_t bhi, unsigned dst_eb, unsigned src_eb,
                         unsigned lanes, unsigned dst_off, unsigned src_off);

/* SSHLL/USHLL/SXTL/UXTL: op 0=signed,1=unsigned; shift immediate. */
void xlt_vec_widen_shift(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                         unsigned dst_eb, unsigned src_eb, unsigned lanes, unsigned dst_off,
                         unsigned src_off, unsigned shift);

/* XTN/SQXTN/SQXTUN: op 0=xtn,1=sqxtn,2=sqxtun. */
void xlt_vec_narrow(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                    uint64_t oldlo, uint64_t oldhi, unsigned dst_eb, unsigned src_eb,
                    unsigned lanes, unsigned dst_off);

/* ADDHN/RADDHN/SUBHN/RSUBHN: op 0=addhn, 1=raddhn, 2=subhn, 3=rsubhn. */
void xlt_vec_addhn(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                   uint64_t blo, uint64_t bhi, uint64_t oldlo, uint64_t oldhi, unsigned dst_eb,
                   unsigned src_eb, unsigned lanes, unsigned dst_off);

/* Immediate shifts: 0=shl,1=ushr,2=sshr,3=shrn,4=rshrn,5=srshr,6=urshr,7=srsra,8=ssra,9=usra,10=sli,11=sri. */
void xlt_vec_shift_imm(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                       uint64_t oldlo, uint64_t oldhi, unsigned dst_eb, unsigned src_eb,
                       unsigned lanes, unsigned dst_off, unsigned shift);

/* Register shifts: 0=ushl,1=sshl. */
void xlt_vec_shift_reg(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                       uint64_t blo, uint64_t bhi, unsigned eb, unsigned lanes);

/* Saturating add/sub: 0=sqadd,1=uqadd,2=sqsub,3=uqsub. */
void xlt_vec_sat(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                 uint64_t blo, uint64_t bhi, unsigned eb, unsigned lanes);

}

#endif

/* Batch 3 helpers. */

/* TBL/TBX: width is 8 or 16 result bytes, count is 1..4 tables. tbx keeps the old
 * destination byte for an out-of-range index, tbl returns zero. */
void xlt_vec_tbl(int tbx, unsigned width, unsigned count, uint64_t idxlo, uint64_t idxhi,
                 uint64_t dlo, uint64_t dhi, uint64_t t0lo, uint64_t t0hi, uint64_t t1lo,
                 uint64_t t1hi, uint64_t t2lo, uint64_t t2hi, uint64_t t3lo, uint64_t t3hi,
                 uint64_t *olo, uint64_t *ohi);

/* ZIP1/ZIP2/UZP1/UZP2/TRN1/TRN2: 0..5 in that order. */
void xlt_vec_zip(int op, unsigned eb, unsigned lanes, uint64_t alo, uint64_t ahi,
                 uint64_t blo, uint64_t bhi, uint64_t *dlo, uint64_t *dhi);

/* REV16/REV32/REV64: 0..2; eb is the element size in bytes, width is 8 or 16 result
 * bytes. REV16 swaps byte pairs, REV32 reverses 4-byte groups of eb-sized elements and
 * REV64 reverses 8-byte groups of eb-sized elements. */
void xlt_vec_rev(int op, unsigned eb, unsigned width, uint64_t alo, uint64_t ahi,
                 uint64_t *dlo, uint64_t *dhi);

/* ADDV/SMAXV/UMAXV/SMINV/UMINV/SADDLV/UADDLV: 0..6. */
void xlt_vec_reduce(int op, unsigned eb, unsigned lanes, uint64_t alo, uint64_t ahi,
                    uint64_t *dlo, uint64_t *dhi);

/* SADALP/UADALP: op bit 0 = unsigned (0 = signed). op bit 1 = plain pairwise add
 * long (SADDLP/UADDLP): overwrite the destination instead of accumulating into it
 * (SADDLP = 0, UADDLP = 2). seb is the source element size; lanes is the source
 * element count (8/16 for byte, 4/8 for half, 2/4 for word). The destination lanes
 * are twice as wide and the pair sums are truncated to the destination element width
 * (no saturation: the ISA has no saturating ADALP/ADDLP variant). */
void xlt_vec_adalp(int op, unsigned seb, unsigned lanes, uint64_t alo, uint64_t ahi,
                   uint64_t dlo, uint64_t dhi, uint64_t *olo, uint64_t *ohi);

/* Structured loads/stores. mem is the little-endian byte image of guest memory,
 * regs is a 64-byte buffer of 16-byte register images. s is the structure count
 * (1 for LD1/ST1, n for LD2..LD4); laneidx is -1 for the non-lane forms. */
void xlt_vec_ld_struct(const uint8_t *mem, uint8_t *regs, unsigned count, unsigned s,
                       unsigned eb, unsigned lanes, unsigned replicate, int laneidx);
void xlt_vec_st_struct(uint8_t *mem, const uint8_t *regs, unsigned count, unsigned s,
                       unsigned eb, unsigned lanes, int laneidx);

/* NEON two-register miscellaneous: cnt and rbit operate on `width` bytes (8 or 16). */
void xlt_vec_cnt(unsigned width, uint64_t alo, uint64_t ahi, uint64_t *dlo, uint64_t *dhi);
void xlt_vec_rbit(unsigned width, uint64_t alo, uint64_t ahi, uint64_t *dlo, uint64_t *dhi);

/* SQABS/SQNEG: op 0 = sqabs, 1 = sqneg; signed saturating. */
void xlt_vec_sq_unary(int op, unsigned eb, unsigned lanes, uint64_t alo, uint64_t ahi,
                      uint64_t *dlo, uint64_t *dhi);

/* SABD/UABD/SABA/UABA: op 0 = sabd, 1 = uabd, 2 = saba, 3 = uaba; old is the
 * destination accumulator for the *ABA forms. */
void xlt_vec_abd(int op, unsigned eb, unsigned lanes, uint64_t alo, uint64_t ahi,
                 uint64_t blo, uint64_t bhi, uint64_t oldlo, uint64_t oldhi, uint64_t *dlo,
                 uint64_t *dhi);

/* ADDP vector form: out[2i] = a[2i]+a[2i+1], out[2i+1] = b[2i]+b[2i+1]. */
void xlt_vec_addp(unsigned eb, unsigned lanes, uint64_t alo, uint64_t ahi, uint64_t blo,
                  uint64_t bhi, uint64_t *dlo, uint64_t *dhi);
/* AdvSIMD three-same integer min/max: op 0 smax, 1 umax, 2 smin, 3 umin. */
void xlt_vec_minmax(unsigned op, unsigned eb, unsigned lanes, uint64_t alo, uint64_t ahi,
                    uint64_t blo, uint64_t bhi, uint64_t *dlo, uint64_t *dhi);

/* AdvSIMD pairwise integer min/max, same op encoding as xlt_vec_minmax. */
void xlt_vec_minmaxp(unsigned op, unsigned eb, unsigned lanes, uint64_t alo, uint64_t ahi,
                     uint64_t blo, uint64_t bhi, uint64_t *dlo, uint64_t *dhi);

/* AdvSIMD DUP (element): broadcast source lane `index` into all destination lanes. */
void xlt_vec_dup_elem(unsigned eb, unsigned lanes, unsigned index, uint64_t alo,
                      uint64_t ahi, uint64_t *dlo, uint64_t *dhi);

/* ADDP scalar form: sum of the two source elements, placed in lane 0. */
void xlt_vec_addp_scalar(unsigned eb, uint64_t alo, uint64_t ahi, uint64_t *dlo, uint64_t *dhi);

/* ARMv8.1 LSE atomic helpers. op: 0=add,1=clr,2=eor,3=set,4=smax,5=smin,6=umax,7=umin,
 * 8=swp. size is 1,2,4 or 8 bytes. Returns the value to store (masked to size). */
uint64_t xlt_lse_op(unsigned op, unsigned size, uint64_t oldv, uint64_t srcv);

/* CAS compare: 1 when the old memory value equals cmpv within `size` bytes. */
int xlt_lse_cas_match(unsigned size, uint64_t oldv, uint64_t cmpv);

/* Ordering fence for the a/l/al suffixed forms; single-threaded otherwise a no-op. */
void xlt_lse_fence(unsigned order);

/* AdvSIMD modified-immediate helpers (t179). `pattern` is the already expanded
 * 64-bit element pattern (32-bit patterns are repeated into both halves). */
void xlt_vec_movi_imm(uint64_t *dlo, uint64_t *dhi, uint64_t pattern, unsigned eb,
                      unsigned lanes);
void xlt_vec_fmov_imm(uint64_t *dlo, uint64_t *dhi, uint64_t pattern, unsigned eb,
                      unsigned lanes);
/* BIC (vector, immediate): dest = dest & ~((imm8 & 0xff) << shift) per lane. */
void xlt_vec_bic_imm(uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi, uint64_t imm,
                     unsigned eb, unsigned lanes, unsigned shift);

/* Armv8 crypto SHA-1/SHA-256 state update (Opcode::kVecCrypto).  The state
 * vector d is read and written; n and m are read-only source vectors.  vec_op:
 * 0 sha256su0 (d, n), 1 sha256su1 (d, n, m), 2 sha256h (d=ABCD, n=EFGH, m),
 * 3 sha256h2 (d=EFGH, n=ABCD, m), 4 sha1c, 5 sha1p, 6 sha1m (d=ABCD, n=E, m),
 * 7 sha1h (reads the source through m), 8 sha1su0 (d, n, m), 9 sha1su1 (d, m).
 * Every operand is four 32-bit words, lane 0 in the low half of dlo. */
/* pmull/pmull2: carry-less multiply.  op 0 selects the low half of the source
 * vectors, 1 the high half; width 8 is the 64x64 -> 128 form, 1 the 8x8 -> 16. */
void xlt_vec_pmull(unsigned op, unsigned width, uint64_t nlo, uint64_t nhi, uint64_t mlo,
                   uint64_t mhi, uint64_t *rlo, uint64_t *rhi);

/* FEAT_SHA3 four-operand forms: eor3 (op 0: d = n ^ m ^ a) and bcax (op 1: d = n ^ (m & ~a)). */
extern "C" void xlt_vec_crypto4(unsigned op, uint64_t *dlo, uint64_t *dhi, uint64_t nlo, uint64_t nhi,
                     uint64_t mlo, uint64_t mhi, uint64_t alo, uint64_t ahi);
/* FEAT_CRC32: op 0..3 = crc32b/h/w/x, 4..7 = the C (Castagnoli) variants. */
extern "C" uint64_t xlt_crc32(unsigned op, uint64_t acc, uint64_t val);

void xlt_vec_crypto(unsigned vec_op, uint64_t *dlo, uint64_t *dhi, uint64_t nlo, uint64_t nhi,
                    uint64_t mlo, uint64_t mhi);
