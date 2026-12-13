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
 * 32 bits for S); fpcr carries FZ/DN/RMode for the few operations that need it. */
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
/* Fused multiply-add/subtract: d = a*b +/- c with a single rounding. */
uint64_t xlt_fp_fma(uint64_t a, uint64_t b, uint64_t c, uint32_t is_double, uint32_t sub, uint32_t fpcr);
uint64_t xlt_fp_from_int(uint64_t value, uint32_t is_signed, uint32_t width, uint32_t to_double);
uint64_t xlt_fp_to_int(uint64_t bits, uint32_t is_double, uint32_t is_signed, uint32_t width);
uint64_t xlt_fp_convert(uint64_t bits, uint32_t from_double, uint32_t to_double, uint32_t fpcr);
uint64_t xlt_fp_fmov_imm(uint64_t imm, uint32_t to_double);
/* Whole-vector integer/convert ops.  op: 0 mvn, 1 clz, 2 scvtf, 3 ucvtf,
 * 4 fcvtzs, 5 fcvtzu; eb = element bytes (1/2/4/8 for mvn/clz, 4/8 otherwise). */
void xlt_vec_int_op(uint32_t op, uint32_t eb, uint64_t lo, uint64_t hi, uint32_t fpcr,
                    uint64_t *dlo, uint64_t *dhi);
/* Vector 3-same FP arithmetic.  op: 0 add, 1 sub, 2 mul, 3 div; eb = 4 or 8. */
void xlt_vec_fp_binop(uint32_t op, uint32_t eb, uint64_t alo, uint64_t ahi, uint64_t blo,
                      uint64_t bhi, uint32_t fpcr, uint64_t *dlo, uint64_t *dhi);
uint32_t xlt_fp_take_flags(void);
}

} // namespace xlt
