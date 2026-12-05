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
uint64_t xlt_fp_minmax(uint32_t op, uint64_t a, uint64_t b, uint32_t is_double, uint32_t fpcr);
uint64_t xlt_fp_round(uint32_t op, uint64_t a, uint32_t is_double, uint32_t fpcr);
uint64_t xlt_fp_compare(uint64_t a, uint64_t b, uint32_t is_double);
uint64_t xlt_fp_from_int(uint64_t value, uint32_t is_signed, uint32_t width, uint32_t to_double);
uint64_t xlt_fp_to_int(uint64_t bits, uint32_t is_double, uint32_t is_signed, uint32_t width);
uint64_t xlt_fp_convert(uint64_t bits, uint32_t from_double, uint32_t to_double, uint32_t fpcr);
uint64_t xlt_fp_fmov_imm(uint64_t imm, uint32_t to_double);
uint32_t xlt_fp_take_flags(void);
}

} // namespace xlt
