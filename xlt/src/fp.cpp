// SPDX-License-Identifier: MIT
#include "fp.h"

#include <cmath>
#include <cstring>
#include <limits>

namespace xlt
{
namespace
{

thread_local uint32_t g_flags;

double bits_to_double(uint64_t bits)
{
    double value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

uint64_t double_to_bits(double value)
{
    uint64_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

float bits_to_float(uint64_t bits)
{
    uint32_t low = static_cast<uint32_t>(bits);
    float value;
    std::memcpy(&value, &low, sizeof(value));
    return value;
}

uint64_t float_to_bits(float value)
{
    uint32_t low;
    std::memcpy(&low, &value, sizeof(low));
    return low;
}

double load(uint64_t bits, bool is_double)
{
    return is_double ? bits_to_double(bits) : static_cast<double>(bits_to_float(bits));
}

uint64_t quiet_nan(uint64_t bits, bool is_double)
{
    return bits | (is_double ? (1ull << 51) : (1ull << 22));
}

uint64_t default_nan(bool is_double)
{
    return is_double ? 0x7ff8000000000000ull : 0x7fc00000u;
}

bool is_nan_bits(uint64_t bits, bool is_double)
{
    return is_double ? ((bits & 0x7fffffffffffffffull) > 0x7ff0000000000000ull)
                     : ((bits & 0x7fffffffu) > 0x7f800000u);
}

bool is_quiet_nan_bits(uint64_t bits, bool is_double)
{
    return is_nan_bits(bits, is_double) &&
           (bits & (is_double ? (1ull << 51) : (1u << 22))) != 0;
}

bool is_subnormal_bits(uint64_t bits, bool is_double)
{
    const uint64_t abs = bits & (is_double ? 0x7fffffffffffffffull : 0x7fffffffu);
    const uint64_t exp = is_double ? (abs >> 52) : (abs >> 23);
    const uint64_t mant = is_double ? (abs & ((1ull << 52) - 1)) : (abs & ((1ull << 23) - 1));
    return exp == 0 && mant != 0;
}

uint64_t flush_input(uint64_t bits, bool is_double, uint32_t fpcr)
{
    if ((fpcr & (1u << 24)) != 0 && is_subnormal_bits(bits, is_double))
        return bits & (is_double ? (1ull << 63) : 0x80000000u);
    return bits;
}

uint64_t store(double value, bool is_double, uint32_t fpcr)
{
    if (std::isnan(value))
        return (fpcr & (1u << 25)) != 0 ? default_nan(is_double) : default_nan(is_double);
    uint64_t bits = is_double ? double_to_bits(value) : float_to_bits(static_cast<float>(value));
    if ((fpcr & (1u << 24)) != 0 && is_subnormal_bits(bits, is_double))
        bits &= is_double ? (1ull << 63) : 0x80000000u;
    return bits;
}

uint64_t generate(double value, bool is_double, uint32_t fpcr)
{
    if (std::isnan(value))
        return (fpcr & (1u << 25)) != 0 ? default_nan(is_double) : default_nan(is_double);
    return store(value, is_double, fpcr);
}

} // namespace

extern "C" uint64_t xlt_fp_binary(uint32_t op, uint64_t a, uint64_t b, uint32_t is_double,
                                  uint32_t fpcr)
{
    const bool dbl = is_double != 0;
    a = flush_input(a, dbl, fpcr);
    b = flush_input(b, dbl, fpcr);
    if (is_nan_bits(a, dbl) || is_nan_bits(b, dbl)) {
        if ((fpcr & (1u << 25)) != 0)
            return default_nan(dbl);
        return quiet_nan(is_nan_bits(a, dbl) ? a : b, dbl);
    }
    const double x = load(a, dbl);
    const double y = load(b, dbl);
    switch (static_cast<FpBinOp>(op)) {
    case FpBinOp::kAdd:
        return generate(x + y, dbl, fpcr);
    case FpBinOp::kSub:
        return generate(x - y, dbl, fpcr);
    case FpBinOp::kMul:
        return generate(x * y, dbl, fpcr);
    case FpBinOp::kDiv:
        return generate(x / y, dbl, fpcr);
    default:
        return 0;
    }
}

extern "C" uint64_t xlt_fp_fma(uint32_t op, uint64_t n, uint64_t m, uint64_t a, uint32_t is_double,
                               uint32_t fpcr)
{
    const bool dbl = is_double != 0;
    n = flush_input(n, dbl, fpcr);
    m = flush_input(m, dbl, fpcr);
    a = flush_input(a, dbl, fpcr);
    if (is_nan_bits(a, dbl) || is_nan_bits(n, dbl) || is_nan_bits(m, dbl)) {
        if ((fpcr & (1u << 25)) != 0)
            return default_nan(dbl);
        const uint64_t nan = is_nan_bits(a, dbl) ? a : (is_nan_bits(n, dbl) ? n : m);
        return quiet_nan(nan, dbl);
    }
    if (dbl) {
        double xn = bits_to_double(n), xm = bits_to_double(m), xa = bits_to_double(a);
        if (op == 1 || op == 2) xn = -xn;
        if (op == 2 || op == 3) xa = -xa;
        return generate(std::fma(xn, xm, xa), true, fpcr);
    } else {
        float xn = bits_to_float(n), xm = bits_to_float(m), xa = bits_to_float(a);
        if (op == 1 || op == 2) xn = -xn;
        if (op == 2 || op == 3) xa = -xa;
        const float r = std::fmaf(xn, xm, xa);
        if (std::isnan(r))
            return default_nan(false);
        uint64_t bits = float_to_bits(r);
        if ((fpcr & (1u << 24)) != 0 && is_subnormal_bits(bits, false))
            bits &= 0x80000000u;
        return bits;
    }
}

extern "C" uint64_t xlt_fp_unary(uint32_t op, uint64_t a, uint32_t is_double, uint32_t fpcr)
{
    const bool dbl = is_double != 0;
    if (static_cast<FpBinOp>(op) == FpBinOp::kFabs)
        return dbl ? (a & ~(1ull << 63)) : (a & 0x7fffffffu);
    if (static_cast<FpBinOp>(op) == FpBinOp::kFneg)
        return dbl ? (a ^ (1ull << 63)) : (a ^ 0x80000000u);
    a = flush_input(a, dbl, fpcr);
    if (is_nan_bits(a, dbl))
        return (fpcr & (1u << 25)) != 0 ? default_nan(dbl) : quiet_nan(a, dbl);
    return generate(std::sqrt(load(a, dbl)), dbl, fpcr);
}

namespace
{

/* ARM NaN propagation (FPProcessNaNs): a sNaN wins, then b sNaN, then a qNaN,
 * else b. A signalling NaN is quietened. */
uint64_t pick_nan_bits(uint64_t a, uint64_t b, bool is_double)
{
    if (is_nan_bits(a, is_double) && !is_quiet_nan_bits(a, is_double))
        return quiet_nan(a, is_double);
    if (is_nan_bits(b, is_double) && !is_quiet_nan_bits(b, is_double))
        return quiet_nan(b, is_double);
    if (is_nan_bits(a, is_double))
        return a;
    return quiet_nan(b, is_double);
}

/* op: 0 fmin, 1 fmax, 2 fminnm, 3 fmaxnm.  Matches QEMU's partsN(minmax):
 * FMIN/FMAX always propagate a NaN; FMINNM/FMAXNM return the numeric operand
 * when the other side is a qNaN, but still propagate an sNaN.  Minus zero is
 * less than plus zero for both forms. */
uint64_t minmax_bits(uint32_t op, uint64_t a, uint64_t b, bool is_double, uint32_t fpcr)
{
    const bool want_max = (op & 1u) != 0;
    const bool is_nm = (op & 2u) != 0;
    a = flush_input(a, is_double, fpcr);
    b = flush_input(b, is_double, fpcr);
    const bool a_nan = is_nan_bits(a, is_double);
    const bool b_nan = is_nan_bits(b, is_double);
    if (a_nan || b_nan) {
        const bool a_snan = a_nan && !is_quiet_nan_bits(a, is_double);
        const bool b_snan = b_nan && !is_quiet_nan_bits(b, is_double);
        if (a_snan || b_snan)
            g_flags |= 1u; /* IOC */
        if ((fpcr & (1u << 25)) != 0)
            return default_nan(is_double);
        if (is_nm && !a_snan && !b_snan && a_nan != b_nan)
            return a_nan ? b : a;
        return pick_nan_bits(a, b, is_double);
    }
    const double x = load(a, is_double);
    const double y = load(b, is_double);
    if (x == y) {
        if (x == 0.0) {
            const uint64_t sign = is_double ? (1ull << 63) : 0x80000000u;
            /* min: any -0 wins (sign OR); max: -0 only if both are -0 (sign AND). */
            return want_max ? (a & b) : (a | b | sign);
        }
        return a;
    }
    return (want_max ? x > y : x < y) ? a : b;
}

} // namespace

extern "C" uint64_t xlt_fp_minmax(uint32_t op, uint64_t a, uint64_t b, uint32_t is_double,
                                  uint32_t fpcr)
{
    return minmax_bits(op, a, b, is_double != 0, fpcr);
}

extern "C" void xlt_vec_fp_minmax(uint32_t op, uint32_t eb, uint32_t lanes, uint64_t alo,
                                  uint64_t ahi, uint64_t blo, uint64_t bhi, uint32_t fpcr,
                                  uint64_t *dlo, uint64_t *dhi)
{
    const uint32_t base_op = op & 0xffu;
    const int b_idx = static_cast<int>(op >> 8) - 1; /* >=0 => indexed element of b */
    const uint64_t mask = (eb >= 8) ? ~0ull : ((1ull << (eb * 8)) - 1);
    const uint32_t is_dbl = eb == 8 ? 1u : 0u;
    const uint64_t old_dlo = *dlo;
    const uint64_t old_dhi = *dhi;
    uint64_t out_lo = 0;
    uint64_t out_hi = 0;
    auto get_lane = [&](uint64_t lo, uint64_t hi, uint32_t idx) -> uint64_t {
        const uint32_t off = idx * eb;
        return (off < 8) ? ((lo >> (off * 8)) & mask) : ((hi >> ((off - 8) * 8)) & mask);
    };
    for (uint32_t i = 0; i < lanes; ++i) {
        const uint32_t off = i * eb; /* byte offset inside the 16-byte vector */
        uint64_t r = 0;
        if (base_op == 11 || (base_op >= 13 && base_op <= 16)) { /* FADDP / FMINP / FMAXP / FMINNMP / FMAXNMP */
            const uint32_t half = lanes / 2;
            const uint64_t x = i < half ? get_lane(alo, ahi, 2 * i) : get_lane(blo, bhi, 2 * (i - half));
            const uint64_t y = i < half ? get_lane(alo, ahi, 2 * i + 1) : get_lane(blo, bhi, 2 * (i - half) + 1);
            if (base_op == 11)
                r = xlt_fp_binary(0, x, y, is_dbl, fpcr);
            else
                r = minmax_bits(base_op - 13, x, y, eb == 8, fpcr);
        } else {
            const uint64_t a = get_lane(alo, ahi, i);
            const uint64_t b = get_lane(blo, bhi, b_idx >= 0 ? static_cast<uint32_t>(b_idx) : i);
            if (base_op <= 3) {
                r = minmax_bits(base_op, a, b, eb == 8, fpcr);
            } else if (base_op <= 7) {
                r = xlt_fp_binary(base_op - 4, a, b, is_dbl, fpcr);
            } else if (base_op == 8 || base_op == 9) { /* FMLA / FMLS */
                const uint64_t d = get_lane(old_dlo, old_dhi, i);
                r = xlt_fp_fma(base_op == 8 ? 0u : 1u, a, b, d, is_dbl, fpcr);
            } else if (base_op == 10) { /* FMULX */
                const double xa = load(a, eb == 8), xb = load(b, eb == 8);
                if ((xa == 0.0 && std::isinf(xb)) || (std::isinf(xa) && xb == 0.0)) {
                    const bool neg = std::signbit(xa) != std::signbit(xb);
                    r = generate(neg ? -2.0 : 2.0, eb == 8, fpcr);
                } else {
                    r = xlt_fp_binary(2, a, b, is_dbl, fpcr);
                }
            } else if (base_op == 12) { /* FABD: |a - b| */
                r = xlt_fp_unary(4, xlt_fp_binary(1, a, b, is_dbl, fpcr), is_dbl, fpcr);
            }
        }
        r &= mask;
        if (off < 8)
            out_lo |= r << (off * 8);
        else
            out_hi |= r << ((off - 8) * 8);
    }
    *dlo = out_lo;
    *dhi = out_hi;
}

extern "C" uint64_t xlt_fp_round(uint32_t op, uint64_t a, uint32_t is_double, uint32_t fpcr)
{
    const bool dbl = is_double != 0;
    a = flush_input(a, dbl, fpcr);
    const double value = load(a, dbl);
    if (std::isnan(value))
        return (fpcr & (1u << 25)) != 0 ? default_nan(dbl) : quiet_nan(a, dbl);
    double result;
    switch (op) {
    case 0:
        result = std::round(value);
        break;
    case 1:
        result = std::nearbyint(value);
        break;
    case 2:
        result = std::ceil(value);
        break;
    case 3:
        result = std::floor(value);
        break;
    case 4:
        result = std::trunc(value);
        break;
    default:
        switch ((fpcr >> 22) & 3u) {
        case 0:
            result = std::nearbyint(value);
            break;
        case 1:
            result = std::ceil(value);
            break;
        case 2:
            result = std::floor(value);
            break;
        default:
            result = std::trunc(value);
            break;
        }
        break;
    }
    return generate(result, dbl, fpcr);
}

extern "C" uint64_t xlt_fp_compare(uint64_t a, uint64_t b, uint32_t is_double)
{
    const bool dbl = is_double != 0;
    const double x = load(a, dbl);
    const double y = load(b, dbl);
    uint32_t flags = 0;
    if (std::isnan(x) || std::isnan(y)) {
        flags = (1u << 1) | 1u;
    } else if (x == y) {
        flags = (1u << 2) | (1u << 1);
    } else if (x < y) {
        flags = 1u << 3;
    } else {
        flags = 1u << 1;
    }
    return flags;
}

extern "C" uint64_t xlt_fp_from_int(uint64_t value, uint32_t is_signed, uint32_t width,
                                    uint32_t is_double)
{
    const bool dbl = is_double != 0;
    const int fbits = static_cast<int>(is_signed >> 8);
    const bool sgn = (is_signed & 0xffu) != 0;
    double dv;
    if (sgn) {
        const int64_t signed_value =
            width == 32 ? static_cast<int64_t>(static_cast<int32_t>(value))
                        : static_cast<int64_t>(value);
        dv = static_cast<double>(signed_value);
    } else {
        const uint64_t unsigned_value =
            width == 32 ? static_cast<uint64_t>(static_cast<uint32_t>(value)) : value;
        dv = static_cast<double>(unsigned_value);
    }
    if (fbits != 0)
        dv = std::ldexp(dv, -fbits);
    return generate(dv, dbl, 0);
}

extern "C" uint64_t xlt_fp_to_int_rm(uint64_t bits, uint32_t is_double, uint32_t is_signed,
                                     uint32_t width, uint32_t rmode)
{
    const bool dbl = is_double != 0;
    const int fbits = static_cast<int>(rmode >> 8);
    const uint32_t rm = rmode & 0xffu;
    double value = load(bits, dbl);
    if (std::isnan(value)) {
        g_flags |= 1u; /* IOC */
        return 0;
    }
    if (fbits != 0 && std::isfinite(value))
        value = std::ldexp(value, fbits);
    double rounded = value;
    if (std::isfinite(value)) {
        switch (rm) {
        case 1: { /* ties to even (FCVTNS/FCVTNU) */
            const double f = std::floor(value);
            const double diff = value - f;
            if (diff > 0.5)
                rounded = f + 1.0;
            else if (diff < 0.5)
                rounded = f;
            else
                rounded = std::fmod(f, 2.0) == 0.0 ? f : f + 1.0;
            break;
        }
        case 2: /* ties away from zero (FCVTAS/FCVTAU) */
            rounded = std::round(value);
            break;
        case 3: /* toward +inf (FCVTPS/FCVTPU) */
            rounded = std::ceil(value);
            break;
        case 4: /* toward -inf (FCVTMS/FCVTMU) */
            rounded = std::floor(value);
            break;
        default: /* toward zero (FCVTZS/FCVTZU) */
            rounded = std::trunc(value);
            break;
        }
    }
    if (rounded != value)
        g_flags |= 0x10u; /* IXC */
    if (is_signed != 0) {
        const double min_value = width == 32 ? -2147483648.0 : -9223372036854775808.0;
        const double max_value = width == 32 ? 2147483647.0 : 9223372036854775807.0;
        if (rounded <= min_value)
            return width == 32 ? 0x80000000u : 0x8000000000000000ull;
        if (rounded >= max_value)
            return width == 32 ? 0x7fffffffu : 0x7fffffffffffffffull;
        const int64_t converted = static_cast<int64_t>(rounded);
        return width == 32 ? static_cast<uint32_t>(converted) : static_cast<uint64_t>(converted);
    }
    if (rounded <= 0.0)
        return 0;
    const double max_value = width == 32 ? 4294967295.0 : 18446744073709551615.0;
    if (rounded >= max_value)
        return width == 32 ? 0xffffffffu : 0xffffffffffffffffull;
    const uint64_t converted = static_cast<uint64_t>(rounded);
    return width == 32 ? static_cast<uint32_t>(converted) : converted;
}

extern "C" uint64_t xlt_fp_to_int(uint64_t bits, uint32_t is_double, uint32_t is_signed,
                                  uint32_t width)
{
    return xlt_fp_to_int_rm(bits, is_double, is_signed, width, 0);
}

namespace {
uint32_t f16_to_f32_bits(uint16_t h)
{
    const uint32_t sign = static_cast<uint32_t>(h >> 15) << 31;
    const uint32_t exp = (h >> 10) & 0x1fu;
    const uint32_t mant = h & 0x3ffu;
    if (exp == 0) {
        if (mant == 0)
            return sign;
        int e = -14;
        uint32_t m = mant;
        while ((m & 0x400u) == 0) {
            m <<= 1;
            e--;
        }
        m &= 0x3ffu;
        return sign | (static_cast<uint32_t>(e + 127) << 23) | (m << 13);
    }
    if (exp == 31) {
        if (mant == 0)
            return sign | 0x7f800000u;
        return sign | 0x7fc00000u | (mant << 13);
    }
    return sign | ((exp + 112u) << 23) | (mant << 13);
}

uint16_t f32_to_f16_bits(uint32_t f)
{
    const uint16_t sign = static_cast<uint16_t>((f >> 16) & 0x8000u);
    const int exp = static_cast<int>((f >> 23) & 0xffu) - 127;
    const uint32_t mant = f & 0x7fffffu;
    if (exp == 128) {
        if (mant == 0)
            return static_cast<uint16_t>(sign | 0x7c00u);
        return static_cast<uint16_t>(sign | 0x7e00u | ((mant >> 13) & 0x3ffu));
    }
    if (exp > 15)
        return static_cast<uint16_t>(sign | 0x7c00u);
    if (exp < -14) {
        if (exp < -24)
            return sign;
        const uint32_t m = mant | 0x800000u;
        const int shift = -14 - exp + 13;
        const uint32_t half = 1u << (shift - 1);
        const uint32_t rem = m & ((1u << shift) - 1u);
        uint32_t q = m >> shift;
        if (rem > half || (rem == half && (q & 1u)))
            q++;
        return static_cast<uint16_t>(sign | q);
    }
    uint32_t m = mant >> 13;
    const uint32_t rem = mant & 0x1fffu;
    if (rem > 0x1000u || (rem == 0x1000u && (m & 1u)))
        m++;
    uint32_t e = static_cast<uint32_t>(exp + 15);
    if (m == 0x400u) {
        m = 0;
        e++;
        if (e >= 31)
            return static_cast<uint16_t>(sign | 0x7c00u);
    }
    return static_cast<uint16_t>(sign | (e << 10) | m);
}
} // namespace

extern "C" void xlt_vec_fp_unary(uint32_t op, uint32_t eb, uint32_t lanes, uint64_t alo,
                                 uint64_t ahi, uint32_t fpcr, uint64_t *dlo, uint64_t *dhi)
{
    if (op >= 31 && op <= 35) { /* scalar pairwise FADDP/FMINP/FMAXP/FMINNMP/FMAXNMP */
        const uint32_t is_dbl = eb == 8 ? 1u : 0u;
        const uint64_t a = is_dbl ? alo : (alo & 0xffffffffull);
        const uint64_t b = is_dbl ? ahi : (alo >> 32);
        const uint64_t r = (op == 31) ? xlt_fp_binary(0, a, b, is_dbl, fpcr)
                                      : minmax_bits(op - 32, a, b, eb == 8, fpcr);
        *dlo = is_dbl ? r : (r & 0xffffffffull);
        *dhi = 0;
        return;
    }
    if (op >= 21 && op <= 30) {
        if (op == 21 || op == 22) { /* fcvtl/fcvtl2 .2d, .2s/.4s */
            const uint64_t src = op == 21 ? alo : ahi;
            *dlo = xlt_fp_convert(src & 0xffffffffull, 0, 1, fpcr);
            *dhi = xlt_fp_convert(src >> 32, 0, 1, fpcr);
            return;
        }
        if (op == 23 || op == 24 || op == 25 || op == 26) { /* fcvtn/2, fcvtxn/2 .2s/.4s, .2d */
            const uint32_t r0 = static_cast<uint32_t>(xlt_fp_convert(alo, 1, 0, fpcr));
            const uint32_t r1 = static_cast<uint32_t>(xlt_fp_convert(ahi, 1, 0, fpcr));
            const uint64_t packed = (static_cast<uint64_t>(r1) << 32) | r0;
            if (op == 23 || op == 25) {
                *dlo = packed;
                *dhi = 0;
            } else {
                *dhi = packed; /* preserve *dlo */
            }
            return;
        }
        if (op == 27 || op == 28) { /* fcvtl/fcvtl2 .4s, .4h/.8h */
            const uint64_t src = op == 27 ? alo : ahi;
            const uint32_t r0 = f16_to_f32_bits(static_cast<uint16_t>(src));
            const uint32_t r1 = f16_to_f32_bits(static_cast<uint16_t>(src >> 16));
            const uint32_t r2 = f16_to_f32_bits(static_cast<uint16_t>(src >> 32));
            const uint32_t r3 = f16_to_f32_bits(static_cast<uint16_t>(src >> 48));
            *dlo = (static_cast<uint64_t>(r1) << 32) | r0;
            *dhi = (static_cast<uint64_t>(r3) << 32) | r2;
            return;
        }
        /* op == 29 || op == 30: fcvtn/fcvtn2 .4h/.8h, .4s */
        const uint16_t h0 = f32_to_f16_bits(static_cast<uint32_t>(alo));
        const uint16_t h1 = f32_to_f16_bits(static_cast<uint32_t>(alo >> 32));
        const uint16_t h2 = f32_to_f16_bits(static_cast<uint32_t>(ahi));
        const uint16_t h3 = f32_to_f16_bits(static_cast<uint32_t>(ahi >> 32));
        const uint64_t packed = static_cast<uint64_t>(h0) | (static_cast<uint64_t>(h1) << 16) |
                                (static_cast<uint64_t>(h2) << 32) |
                                (static_cast<uint64_t>(h3) << 48);
        if (op == 29) {
            *dlo = packed;
            *dhi = 0;
        } else {
            *dhi = packed; /* preserve *dlo */
        }
        return;
    }
    const uint64_t mask = (eb >= 8) ? ~0ull : ((1ull << (eb * 8)) - 1);
    const uint32_t is_dbl = eb == 8 ? 1u : 0u;
    const uint32_t bits = eb * 8u;
    uint64_t out_lo = 0;
    uint64_t out_hi = 0;
    for (uint32_t i = 0; i < lanes; ++i) {
        const uint32_t off = i * eb;
        const uint64_t a =
            (off < 8) ? ((alo >> (off * 8)) & mask) : ((ahi >> ((off - 8) * 8)) & mask);
        const uint32_t fbits_hi = op & ~0xffu;
        const uint32_t base_op = op & 0xffu;
        uint64_t r = 0;
        if (base_op == 0)
            r = xlt_fp_from_int(a, 1u | fbits_hi, bits, is_dbl);
        else if (base_op == 1)
            r = xlt_fp_from_int(a, 0u | fbits_hi, bits, is_dbl);
        else if (base_op >= 2 && base_op <= 6)
            r = xlt_fp_to_int_rm(a, is_dbl, 1, bits, (base_op - 2) | fbits_hi);
        else if (base_op >= 7 && base_op <= 11)
            r = xlt_fp_to_int_rm(a, is_dbl, 0, bits, (base_op - 7) | fbits_hi);
        else if (op == 12)
            r = xlt_fp_unary(4, a, is_dbl, fpcr); /* FABS */
        else if (op == 13)
            r = xlt_fp_unary(5, a, is_dbl, fpcr); /* FNEG */
        else if (op == 14)
            r = xlt_fp_unary(6, a, is_dbl, fpcr); /* FSQRT */
        else if (op >= 15 && op <= 20)
            r = xlt_fp_round(op - 15, a, is_dbl, fpcr); /* FRINT{A,N,P,M,Z,X} */
        r &= mask;
        if (off < 8)
            out_lo |= r << (off * 8);
        else
            out_hi |= r << ((off - 8) * 8);
    }
    *dlo = out_lo;
    *dhi = out_hi;
}

extern "C" uint64_t xlt_fp_convert(uint64_t bits, uint32_t from_double, uint32_t to_double,
                                   uint32_t fpcr)
{
    if (from_double == to_double)
        return bits;
    if (from_double == 2u) { /* f16 -> f32 or f64 */
        const uint32_t f32 = f16_to_f32_bits(static_cast<uint16_t>(bits));
        return to_double == 0u ? static_cast<uint64_t>(f32) : xlt_fp_convert(f32, 0u, 1u, fpcr);
    }
    if (to_double == 2u) { /* f32 or f64 -> f16 */
        const uint32_t f32 = from_double == 0u
                                 ? static_cast<uint32_t>(bits)
                                 : static_cast<uint32_t>(xlt_fp_convert(bits, 1u, 0u, fpcr));
        return static_cast<uint64_t>(f32_to_f16_bits(f32));
    }
    const bool from_dbl = from_double != 0;
    const bool to_dbl = to_double != 0;
    if (is_nan_bits(bits, from_dbl)) {
        if (!from_dbl) {
            const uint64_t quiet = quiet_nan(bits, false);
            const uint64_t payload = (quiet & 0x7fffffu) << 29;
            return 0x7ff8000000000000ull | payload;
        }
        return default_nan(false);
    }
    double value = load(bits, from_dbl);
    if (from_dbl) {
        float f = static_cast<float>(value);
        if ((fpcr & (1u << 24)) != 0 && value != 0.0 && std::fpclassify(f) == FP_SUBNORMAL) {
            g_flags |= 0x18u;
            return float_to_bits(std::copysignf(0.0f, f));
        }
        if (std::isfinite(value) && static_cast<double>(f) != value)
            g_flags |= 0x10u;
        if (std::isfinite(value) && value != 0.0 && f == 0.0f)
            g_flags |= 0x8u;
        const uint32_t rmode = (fpcr >> 22) & 3u;
        if (std::isfinite(value)) {
            if (rmode == 1 && static_cast<double>(f) < value)
                f = std::nextafterf(f, std::numeric_limits<float>::infinity());
            else if (rmode == 2 && static_cast<double>(f) > value)
                f = std::nextafterf(f, -std::numeric_limits<float>::infinity());
            else if (rmode == 3) {
                if (value >= 0.0 && static_cast<double>(f) > value)
                    f = std::nextafterf(f, 0.0f);
                else if (value < 0.0 && static_cast<double>(f) < value)
                    f = std::nextafterf(f, 0.0f);
            }
        }
        return float_to_bits(f);
    }
    return double_to_bits(static_cast<double>(bits_to_float(bits)));
}

extern "C" uint64_t xlt_fp_fmov_imm(uint64_t imm, uint32_t to_double)
{
    const double value = bits_to_double(imm);
    return to_double != 0 ? double_to_bits(value) : float_to_bits(static_cast<float>(value));
}

extern "C" uint32_t xlt_fp_take_flags(void)
{
    const uint32_t flags = g_flags;
    g_flags = 0;
    return flags;
}

} // namespace xlt
