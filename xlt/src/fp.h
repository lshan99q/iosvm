// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace xlt
{

enum class FpBinOp : uint32_t {
    kAdd = 0,
    kSub = 1,
    kMul = 2,
    kDiv = 3,
    kFabs = 4,
    kFneg = 5,
    kSqrt = 6,
};

/* Scalar FP helpers. A64 values are raw low-bit patterns (64 bits for D,
 * 32 bits for S, 16 bits for H); prec/is_double encodes 0=S (32-bit), 1=D (64-bit),
 * 2=H (16-bit FP16). fpcr carries FZ/FZ16/DN/RMode for the operations that need it. */
extern "C" {
uint64_t xlt_fp_binary(uint32_t op, uint64_t a, uint64_t b, uint32_t is_double, uint32_t fpcr);
uint64_t xlt_fp_unary(uint32_t op, uint64_t a, uint32_t is_double, uint32_t fpcr);
/* op: 0 fmin, 1 fmax, 2 fminnm, 3 fmaxnm. */
uint64_t xlt_fp_minmax(uint32_t op, uint64_t a, uint64_t b, uint32_t is_double, uint32_t fpcr);
/* Vector fmin/fmax/fminnm/fmaxnm: op 0..3, eb = element bytes (4 or 8). */
void xlt_vec_fp_minmax(uint32_t op, uint32_t eb, uint32_t lanes, uint64_t alo, uint64_t ahi,
                       uint64_t blo, uint64_t bhi, uint32_t fpcr, uint64_t *dlo, uint64_t *dhi);
uint64_t xlt_fp_round(uint32_t op, uint64_t a, uint32_t is_double, uint32_t fpcr);
uint64_t xlt_fp_compare(uint64_t a, uint64_t b, uint32_t is_double);
/* Fused multiply-add/subtract with a single rounding:
 *   op 0 (FMADD):  +c + (+a)*b
 *   op 1 (FMSUB):  +c + (-a)*b  (= c - a*b)
 *   op 2 (FNMADD): -c + (-a)*b  (= -c - a*b)
 *   op 3 (FNMSUB): -c + (+a)*b  (= a*b - c) */
uint64_t xlt_fp_fma(uint64_t a, uint64_t b, uint64_t c, uint32_t is_double, uint32_t op, uint32_t fpcr);
uint64_t xlt_fp_from_int(uint64_t value, uint32_t is_signed, uint32_t width, uint32_t to_double);
uint64_t xlt_fp_to_int(uint64_t bits, uint32_t is_double, uint32_t is_signed, uint32_t width);
uint64_t xlt_fp_from_fixed(uint64_t value, uint32_t is_signed, uint32_t width, uint32_t to_double,
                           uint32_t fbits);
uint64_t xlt_fp_to_fixed(uint64_t bits, uint32_t is_double, uint32_t is_signed, uint32_t width,
                         uint32_t fbits);
/* FP-to-int with explicit rounding mode: 0=Z, 1=A (ties away), 2=M (-inf), 3=N (ties even), 4=P (+inf). */
uint64_t xlt_fp_to_int_rmode(uint64_t bits, uint32_t is_double, uint32_t is_signed, uint32_t width,
                             uint32_t rmode);
/* FEAT_JSCVT: FJCVTZS Wd, Dn. Returns (uint64_t(z_flag) << 32) | uint32_t(result). */
uint64_t xlt_fp_fjcvtzs(uint64_t bits);
uint64_t xlt_fp_convert(uint64_t bits, uint32_t from_double, uint32_t to_double, uint32_t fpcr);
uint64_t xlt_fp_fmov_imm(uint64_t imm, uint32_t to_double);
/* Whole-vector integer/convert ops.  op: 0 mvn, 1 clz, 2 scvtf, 3 ucvtf,
 * 4 fcvtzs, 5 fcvtzu; eb = element bytes (1/2/4/8 for mvn/clz, 4/8 otherwise). */
void xlt_vec_int_op(uint32_t op, uint32_t eb, uint64_t lo, uint64_t hi, uint32_t fpcr,
                    uint64_t *dlo, uint64_t *dhi);
/* Whole-vector FP<->int/fixed conversions: op 0=scvtf 1=ucvtf 2=fcvtzs 3=fcvtzu. */
void xlt_vec_fixed_conv(uint32_t op, uint32_t eb, uint32_t is_64, uint32_t fbits, uint64_t lo,
                        uint64_t hi, uint64_t *dlo, uint64_t *dhi);
/* Vector 3-same FP arithmetic.  op: 0 add, 1 sub, 2 mul, 3 div; eb = 4 or 8. */
void xlt_vec_fp_binop(uint32_t op, uint32_t eb, uint64_t alo, uint64_t ahi, uint64_t blo,
                      uint64_t bhi, uint32_t fpcr, uint64_t *dlo, uint64_t *dhi);
/* AdvSIMD FP mul/fma (vec/sca, 3-same or indexed): op 0=fmla 1=fmls 2=fmul 3=fmulx. */
void xlt_vec_fp_mul(uint32_t op, uint32_t eb, uint32_t lanes, int32_t elem, uint64_t alo,
                    uint64_t ahi, uint64_t blo, uint64_t bhi, uint64_t oldlo, uint64_t oldhi,
                    uint32_t fpcr, uint64_t *dlo, uint64_t *dhi);
/* AdvSIMD FP compare (vec/sca, reg or #0.0): op 0=eq 1=ge 2=gt 3=le0 4=lt0 5=acge 6=acgt. */
void xlt_vec_fp_cmp(uint32_t op, uint32_t eb, uint32_t lanes, uint32_t vs_zero, uint64_t alo,
                    uint64_t ahi, uint64_t blo, uint64_t bhi, uint32_t fpcr, uint64_t *dlo,
                    uint64_t *dhi);
/* AdvSIMD FP pairwise/reduce: op 0=add 1=max 2=min 3=maxnm 4=minnm;
 * mode 0=vec pairwise, 1=scalar pairwise (2 lanes), 2=across-lanes (4S). */
void xlt_vec_fp_pair(uint32_t op, uint32_t eb, uint32_t lanes, uint32_t mode, uint64_t alo,
                     uint64_t ahi, uint64_t blo, uint64_t bhi, uint32_t fpcr, uint64_t *dlo,
                     uint64_t *dhi);
/* AdvSIMD FP reciprocal/rsqrt: op 0=frecpe 1=frsqrte 2=frecps 3=frsqrts 4=frecpx. */
void xlt_vec_fp_recip(uint32_t op, uint32_t eb, uint32_t lanes, uint64_t alo, uint64_t ahi,
                      uint64_t blo, uint64_t bhi, uint32_t fpcr, uint64_t *dlo, uint64_t *dhi);
uint32_t xlt_fp_take_flags(void);
}

} // namespace xlt
