// SPDX-License-Identifier: MIT
#include "fp.h"

#ifdef XLT_FP_MONITOR
#include <stddef.h>
#include <stdint.h>
extern "C" {
void *malloc(size_t);
void free(void *);
void *memcpy(void *, const void *, size_t);
int strcmp(const char *, const char *);
char *getenv(const char *);
double sqrt(double);
double nearbyint(double);
double round(double);
double ldexp(double, int);
float ldexpf(float, int);
float nextafterf(float, float);
double fmod(double, double);
double fma(double, double, double);
float fmaf(float, float, float);
}
#if defined(__SSE2__)
#include <emmintrin.h>
#endif
#ifndef FP_ZERO
#define FP_NAN       0
#define FP_INFINITE  1
#define FP_ZERO      2
#define FP_SUBNORMAL 3
#define FP_NORMAL    4
#endif
namespace std {
using ::memcpy;
using ::strcmp;
using ::getenv;
using ::sqrt;
using ::nearbyint;
using ::round;
using ::fmod;
using ::fma;
using ::fmaf;
using ::nextafterf;
inline double ldexp(double x, int e) { return ::ldexp(x, e); }
inline float ldexp(float x, int e) { return ::ldexpf(x, e); }
inline double fabs(double x) { return __builtin_fabs(x); }
inline float fabs(float x) { return __builtin_fabsf(x); }
inline bool isnan(double x) { return __builtin_isnan(x); }
inline bool isnan(float x) { return __builtin_isnanf(x); }
inline bool isfinite(double x) { return __builtin_isfinite(x); }
inline bool isfinite(float x) { return __builtin_isfinite(x); }
inline float copysignf(float x, float y) { return __builtin_copysignf(x, y); }
inline double ceil(double x) {
    double r; __asm__("roundsd $0x0a, %1, %0" : "=x"(r) : "x"(x)); return r;
}
inline double floor(double x) {
    double r; __asm__("roundsd $0x09, %1, %0" : "=x"(r) : "x"(x)); return r;
}
inline double trunc(double x) {
    double r; __asm__("roundsd $0x0b, %1, %0" : "=x"(r) : "x"(x)); return r;
}
inline int fpclassify(double x) {
    uint64_t u; ::memcpy(&u, &x, 8);
    uint64_t e = (u >> 52) & 0x7ffULL;
    uint64_t m = u & 0x000fffffffffffffULL;
    if (e == 0x7ffULL) return m ? FP_NAN : FP_INFINITE;
    if (e == 0ULL) return m ? FP_SUBNORMAL : FP_ZERO;
    return FP_NORMAL;
}
inline int fpclassify(float x) {
    uint32_t u; ::memcpy(&u, &x, 4);
    uint32_t e = (u >> 23) & 0xffu;
    uint32_t m = u & 0x007fffffu;
    if (e == 0xffu) return m ? FP_NAN : FP_INFINITE;
    if (e == 0u) return m ? FP_SUBNORMAL : FP_ZERO;
    return FP_NORMAL;
}
template <typename T> struct numeric_limits;
template <> struct numeric_limits<double> {
    static constexpr double infinity() { return __builtin_huge_val(); }
    static constexpr double quiet_NaN() { return __builtin_nan(""); }
};
template <> struct numeric_limits<float> {
    static constexpr float infinity() { return __builtin_huge_valf(); }
    static constexpr float quiet_NaN() { return __builtin_nanf(""); }
};
} // namespace std
#else
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#if defined(__SSE2__)
#include <emmintrin.h>
#endif
#endif

namespace xlt
{
namespace
{

#ifdef XLT_FP_MONITOR
#include "hwmmu/hwmmu_abi.h"
static inline uint32_t &mon_fp_flags_ref()
{
    return reinterpret_cast<KvmVcpuCtrl *>(
               static_cast<uintptr_t>(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_CTRL))
        ->mon_fp_flags;
}
#define g_flags (mon_fp_flags_ref())
#else
thread_local uint32_t g_flags;
#endif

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

/* Precision selector passed via the legacy `is_double` uint32_t argument:
 * 0 = single (32-bit S), 1 = double (64-bit D), 2 = half (16-bit H, FEAT_FP16). */
double half_to_double(uint16_t h)
{
    const uint64_t sign = static_cast<uint64_t>(h >> 15) << 63;
    const uint32_t exp = (h >> 10) & 0x1fu;
    const uint32_t frac = h & 0x3ffu;
    if (exp == 0) {
        if (frac == 0)
            return bits_to_double(sign);
        const double v = std::ldexp(static_cast<double>(frac), -24);
        return sign ? -v : v;
    }
    if (exp == 0x1fu) {
        if (frac == 0)
            return bits_to_double(sign | 0x7ff0000000000000ull);
        return bits_to_double(sign | 0x7ff8000000000000ull | (static_cast<uint64_t>(frac) << 42));
    }
    const uint64_t exp_d = static_cast<uint64_t>(exp + (1023u - 15u)) << 52;
    const uint64_t frac_d = static_cast<uint64_t>(frac) << 42;
    return bits_to_double(sign | exp_d | frac_d);
}

uint16_t double_to_half(double value, uint32_t fpcr)
{
    const uint64_t bits = double_to_bits(value);
    const uint16_t sign = static_cast<uint16_t>((bits >> 63) << 15);
    const uint32_t exp = static_cast<uint32_t>((bits >> 52) & 0x7ffu);
    const uint64_t frac = bits & ((1ull << 52) - 1ull);
    const uint32_t rmode = (fpcr >> 22) & 3u; /* 0=RN, 1=RP, 2=RM, 3=RZ */
    const bool neg = sign != 0;
    const bool fz16 = (fpcr & (1u << 19)) != 0;

    if (exp == 0x7ffu) {
        if (frac == 0)
            return static_cast<uint16_t>(sign | 0x7c00u);
        if ((fpcr & (1u << 25)) != 0)
            return 0x7e00u;
        return static_cast<uint16_t>(sign | 0x7e00u | static_cast<uint16_t>((frac >> 42) & 0x3ffu));
    }
    if (exp == 0 && frac == 0)
        return sign;

    const int e = (exp == 0) ? -1022 : (static_cast<int>(exp) - 1023);
    const uint64_t sig = (exp == 0) ? frac : ((1ull << 52) | frac);

    if (e > 15) {
        const bool to_inf = (rmode == 0) || (rmode == 1 && !neg) || (rmode == 2 && neg);
        return static_cast<uint16_t>(sign | (to_inf ? 0x7c00u : 0x7bffu));
    }
    if (e >= -14) {
        uint32_t hexp = static_cast<uint32_t>(e + 15);
        uint32_t hfrac = static_cast<uint32_t>(sig >> 42); /* 11-bit with implicit 1 */
        const uint64_t rem = sig & ((1ull << 42) - 1ull);
        const uint64_t half_bit = 1ull << 41;
        bool round_up = false;
        if (rmode == 0)
            round_up = (rem > half_bit) || (rem == half_bit && (hfrac & 1u) != 0);
        else if (rmode == 1)
            round_up = !neg && rem != 0;
        else if (rmode == 2)
            round_up = neg && rem != 0;
        if (round_up) {
            hfrac++;
            if (hfrac == (1u << 11)) {
                hfrac = 0;
                hexp++;
                if (hexp >= 31u)
                    return static_cast<uint16_t>(sign | 0x7c00u);
            }
        }
        return static_cast<uint16_t>(sign | (hexp << 10) | (hfrac & 0x3ffu));
    }

    /* Subnormal / underflow range (e < -14). */
    if (fz16)
        return sign;
    const int rshift = 42 + (-14 - e);
    uint32_t hfrac = 0;
    bool round_up = false;
    if (rshift >= 54) {
        round_up = (rmode == 1 && !neg) || (rmode == 2 && neg);
    } else {
        hfrac = static_cast<uint32_t>(sig >> rshift);
        const uint64_t half_bit = 1ull << (rshift - 1);
        const uint64_t rem = sig & ((1ull << rshift) - 1ull);
        if (rmode == 0)
            round_up = (rem > half_bit) || (rem == half_bit && (hfrac & 1u) != 0);
        else if (rmode == 1)
            round_up = !neg && rem != 0;
        else if (rmode == 2)
            round_up = neg && rem != 0;
    }
    if (round_up)
        hfrac++;
    return static_cast<uint16_t>(sign | (hfrac & 0x7fffu));
}

double load_prec(uint64_t bits, uint32_t prec)
{
    if (prec == 1)
        return bits_to_double(bits);
    if (prec == 2)
        return half_to_double(static_cast<uint16_t>(bits));
    return static_cast<double>(bits_to_float(bits));
}

double load(uint64_t bits, bool is_double)
{
    return load_prec(bits, is_double ? 1u : 0u);
}

uint64_t quiet_nan_prec(uint64_t bits, uint32_t prec)
{
    if (prec == 1)
        return bits | (1ull << 51);
    if (prec == 2)
        return (bits & 0xffffu) | (1u << 9);
    return (bits & 0xffffffffu) | (1u << 22);
}

uint64_t quiet_nan(uint64_t bits, bool is_double)
{
    return quiet_nan_prec(bits, is_double ? 1u : 0u);
}

uint64_t default_nan_prec(uint32_t prec)
{
    if (prec == 1)
        return 0x7ff8000000000000ull;
    if (prec == 2)
        return 0x7e00u;
    return 0x7fc00000u;
}

uint64_t default_nan(bool is_double)
{
    return default_nan_prec(is_double ? 1u : 0u);
}

bool is_nan_prec(uint64_t bits, uint32_t prec)
{
    if (prec == 1)
        return (bits & 0x7fffffffffffffffull) > 0x7ff0000000000000ull;
    if (prec == 2)
        return (bits & 0x7fffu) > 0x7c00u;
    return (bits & 0x7fffffffu) > 0x7f800000u;
}

bool is_nan_bits(uint64_t bits, bool is_double)
{
    return is_nan_prec(bits, is_double ? 1u : 0u);
}

bool is_quiet_nan_prec(uint64_t bits, uint32_t prec)
{
    if (!is_nan_prec(bits, prec))
        return false;
    if (prec == 1)
        return (bits & (1ull << 51)) != 0;
    if (prec == 2)
        return (bits & (1u << 9)) != 0;
    return (bits & (1u << 22)) != 0;
}

bool is_quiet_nan_bits(uint64_t bits, bool is_double)
{
    return is_quiet_nan_prec(bits, is_double ? 1u : 0u);
}

bool is_subnormal_prec(uint64_t bits, uint32_t prec)
{
    if (prec == 1) {
        const uint64_t abs = bits & 0x7fffffffffffffffull;
        return (abs >> 52) == 0 && (abs & ((1ull << 52) - 1)) != 0;
    }
    if (prec == 2) {
        const uint32_t abs = static_cast<uint32_t>(bits) & 0x7fffu;
        return (abs >> 10) == 0 && (abs & 0x3ffu) != 0;
    }
    const uint32_t abs = static_cast<uint32_t>(bits) & 0x7fffffffu;
    return (abs >> 23) == 0 && (abs & ((1u << 23) - 1)) != 0;
}

bool is_subnormal_bits(uint64_t bits, bool is_double)
{
    return is_subnormal_prec(bits, is_double ? 1u : 0u);
}

uint64_t flush_input_prec(uint64_t bits, uint32_t prec, uint32_t fpcr)
{
    if (prec == 2) {
        if ((fpcr & (1u << 19)) != 0 && is_subnormal_prec(bits, 2))
            return bits & 0x8000u;
        return bits & 0xffffu;
    }
    if ((fpcr & (1u << 24)) != 0 && is_subnormal_prec(bits, prec))
        return bits & (prec == 1 ? (1ull << 63) : 0x80000000u);
    return prec == 1 ? bits : (bits & 0xffffffffu);
}

uint64_t flush_input(uint64_t bits, bool is_double, uint32_t fpcr)
{
    return flush_input_prec(bits, is_double ? 1u : 0u, fpcr);
}

uint64_t store_prec(double value, uint32_t prec, uint32_t fpcr)
{
    if (std::isnan(value))
        return default_nan_prec(prec);
    if (prec == 2)
        return double_to_half(value, fpcr);
    uint64_t bits =
        prec == 1 ? double_to_bits(value) : float_to_bits(static_cast<float>(value));
    if ((fpcr & (1u << 24)) != 0 && is_subnormal_prec(bits, prec))
        bits &= prec == 1 ? (1ull << 63) : 0x80000000u;
    return bits;
}

uint64_t generate_prec(double value, uint32_t prec, uint32_t fpcr)
{
    if (std::isnan(value))
        return default_nan_prec(prec);
    return store_prec(value, prec, fpcr);
}

uint64_t generate(double value, bool is_double, uint32_t fpcr)
{
    return generate_prec(value, is_double ? 1u : 0u, fpcr);
}

} // namespace

extern "C" uint64_t xlt_fp_binary(uint32_t op, uint64_t a, uint64_t b, uint32_t is_double,
                                  uint32_t fpcr)
{
    const uint32_t prec = is_double;
    a = flush_input_prec(a, prec, fpcr);
    b = flush_input_prec(b, prec, fpcr);
    if (is_nan_prec(a, prec) || is_nan_prec(b, prec)) {
        if ((fpcr & (1u << 25)) != 0)
            return default_nan_prec(prec);
        return quiet_nan_prec(is_nan_prec(a, prec) ? a : b, prec);
    }
    const double x = load_prec(a, prec);
    const double y = load_prec(b, prec);
    switch (static_cast<FpBinOp>(op)) {
    case FpBinOp::kAdd:
        return generate_prec(x + y, prec, fpcr);
    case FpBinOp::kSub:
        return generate_prec(x - y, prec, fpcr);
    case FpBinOp::kMul:
        return generate_prec(x * y, prec, fpcr);
    case FpBinOp::kDiv:
        return generate_prec(x / y, prec, fpcr);
    default:
        return 0;
    }
}

extern "C" uint64_t xlt_fp_unary(uint32_t op, uint64_t a, uint32_t is_double, uint32_t fpcr)
{
    const uint32_t prec = is_double;
    if (static_cast<FpBinOp>(op) == FpBinOp::kFabs)
        return prec == 1 ? (a & ~(1ull << 63)) : (prec == 2 ? (a & 0x7fffu) : (a & 0x7fffffffu));
    if (static_cast<FpBinOp>(op) == FpBinOp::kFneg)
        return prec == 1 ? (a ^ (1ull << 63))
                         : (prec == 2 ? ((a ^ 0x8000u) & 0xffffu) : ((a ^ 0x80000000u) & 0xffffffffu));
    a = flush_input_prec(a, prec, fpcr);
    if (is_nan_prec(a, prec))
        return (fpcr & (1u << 25)) != 0 ? default_nan_prec(prec) : quiet_nan_prec(a, prec);
    return generate_prec(std::sqrt(load_prec(a, prec)), prec, fpcr);
}

namespace
{

/* ARM NaN propagation (FPProcessNaNs): a sNaN wins, then b sNaN, then a qNaN,
 * else b. A signalling NaN is quietened. */
uint64_t pick_nan_prec(uint64_t a, uint64_t b, uint32_t prec)
{
    if (is_nan_prec(a, prec) && !is_quiet_nan_prec(a, prec))
        return quiet_nan_prec(a, prec);
    if (is_nan_prec(b, prec) && !is_quiet_nan_prec(b, prec))
        return quiet_nan_prec(b, prec);
    if (is_nan_prec(a, prec))
        return a;
    return quiet_nan_prec(b, prec);
}

uint64_t pick_nan_bits(uint64_t a, uint64_t b, bool is_double)
{
    return pick_nan_prec(a, b, is_double ? 1u : 0u);
}

/* op: 0 fmin, 1 fmax, 2 fminnm, 3 fmaxnm.  Matches QEMU's partsN(minmax):
 * FMIN/FMAX always propagate a NaN; FMINNM/FMAXNM return the numeric operand
 * when the other side is a qNaN, but still propagate an sNaN.  Minus zero is
 * less than plus zero for both forms. */
uint64_t minmax_prec(uint32_t op, uint64_t a, uint64_t b, uint32_t prec, uint32_t fpcr)
{
    const bool want_max = (op & 1u) != 0;
    const bool is_nm = (op & 2u) != 0;
    a = flush_input_prec(a, prec, fpcr);
    b = flush_input_prec(b, prec, fpcr);
    const bool a_nan = is_nan_prec(a, prec);
    const bool b_nan = is_nan_prec(b, prec);
    if (a_nan || b_nan) {
        const bool a_snan = a_nan && !is_quiet_nan_prec(a, prec);
        const bool b_snan = b_nan && !is_quiet_nan_prec(b, prec);
        if (a_snan || b_snan)
            g_flags |= 1u; /* IOC */
        if ((fpcr & (1u << 25)) != 0)
            return default_nan_prec(prec);
        if (is_nm && !a_snan && !b_snan && a_nan != b_nan)
            return a_nan ? b : a;
        return pick_nan_prec(a, b, prec);
    }
    const double x = load_prec(a, prec);
    const double y = load_prec(b, prec);
    if (x == y) {
        if (x == 0.0) {
            const uint64_t sign = prec == 1 ? (1ull << 63) : (prec == 2 ? 0x8000u : 0x80000000u);
            /* min: any -0 wins (sign OR); max: -0 only if both are -0 (sign AND). */
            return want_max ? (a & b) : (a | b | sign);
        }
        return a;
    }
    return (want_max ? x > y : x < y) ? a : b;
}

uint64_t minmax_bits(uint32_t op, uint64_t a, uint64_t b, bool is_double, uint32_t fpcr)
{
    return minmax_prec(op, a, b, is_double ? 1u : 0u, fpcr);
}

uint64_t fabd_prec(uint64_t a, uint64_t b, uint32_t prec, uint32_t fpcr)
{
    const uint64_t diff =
        xlt_fp_binary(static_cast<uint32_t>(FpBinOp::kSub), a, b, prec, fpcr);
    if (is_nan_prec(diff, prec))
        return diff;
    if (prec == 1u)
        return diff & ~(1ull << 63);
    if (prec == 2u)
        return diff & 0x7fffu;
    return diff & 0x7fffffffu;
}

} // namespace

extern "C" uint64_t xlt_fp_minmax(uint32_t op, uint64_t a, uint64_t b, uint32_t is_double,
                                  uint32_t fpcr)
{
    return minmax_prec(op, a, b, is_double, fpcr);
}

extern "C" void xlt_vec_fp_minmax(uint32_t op, uint32_t eb, uint32_t lanes, uint64_t alo,
                                  uint64_t ahi, uint64_t blo, uint64_t bhi, uint32_t fpcr,
                                  uint64_t *dlo, uint64_t *dhi)
{
    const uint32_t prec = eb == 8 ? 1u : (eb == 2 ? 2u : 0u);
    const uint64_t mask = (eb >= 8) ? ~0ull : ((1ull << (eb * 8)) - 1);
    uint64_t out_lo = 0;
    uint64_t out_hi = 0;
    for (uint32_t i = 0; i < lanes; ++i) {
        const uint32_t off = i * eb; /* byte offset inside the 16-byte vector */
        const uint64_t a = (off < 8) ? ((alo >> (off * 8)) & mask) : ((ahi >> ((off - 8) * 8)) & mask);
        const uint64_t b = (off < 8) ? ((blo >> (off * 8)) & mask) : ((bhi >> ((off - 8) * 8)) & mask);
        const uint64_t r =
            (op == 4u ? fabd_prec(a, b, prec, fpcr) : minmax_prec(op, a, b, prec, fpcr)) & mask;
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
    const uint32_t prec = is_double;
    a = flush_input_prec(a, prec, fpcr);
    const double value = load_prec(a, prec);
    if (std::isnan(value))
        return (fpcr & (1u << 25)) != 0 ? default_nan_prec(prec) : quiet_nan_prec(a, prec);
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
    case 6: /* frint32z */
    case 7: /* frint32x */
    case 8: /* frint64z */
    case 9: /* frint64x */ {
        const bool is64 = (op >= 8);
        const bool use_fpcr = (op == 7 || op == 9);
        double r;
        if (!use_fpcr) {
            r = std::trunc(value);
        } else {
            switch ((fpcr >> 22) & 3u) {
            case 0: r = std::nearbyint(value); break;
            case 1: r = std::ceil(value); break;
            case 2: r = std::floor(value); break;
            default: r = std::trunc(value); break;
            }
        }
        const double lo = is64 ? -9223372036854775808.0 : -2147483648.0;
        const double hi = is64 ?  9223372036854775808.0 :  2147483648.0;
        if (!std::isfinite(r) || r < lo || r >= hi) {
            g_flags |= 1u; /* IOC */
            result = lo;
        } else {
            if (r != value)
                g_flags |= 0x10u; /* IXC */
            result = r;
        }
        break;
    }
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
    return generate_prec(result, prec, fpcr);
}

namespace
{
uint64_t fp_muladd_lane_prec(uint64_t acc, uint64_t a, uint64_t b, uint32_t prec, bool neg_a,
                             bool neg_acc, uint32_t fpcr);
} // namespace

extern "C" uint64_t xlt_fp_fma(uint64_t a, uint64_t b, uint64_t c, uint32_t is_double, uint32_t op,
                               uint32_t fpcr)
{
    /* ARM64 3-source FMA (d = op3 + op1 * op2, single rounding):
     *   0 (FMADD):  +c + (+a) * b
     *   1 (FMSUB):  +c + (-a) * b
     *   2 (FNMADD): -c + (-a) * b
     *   3 (FNMSUB): -c + (+a) * b */
    const bool neg_a = (op == 1u || op == 2u);
    const bool neg_acc = (op == 2u || op == 3u);
    return fp_muladd_lane_prec(c, a, b, is_double, neg_a, neg_acc, fpcr);
}

uint64_t xlt_fp_compare(uint64_t a, uint64_t b, uint32_t is_double)
{
    const double x = load_prec(a, is_double);
    const double y = load_prec(b, is_double);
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

extern "C" uint64_t xlt_fp_from_fixed(uint64_t value, uint32_t is_signed, uint32_t width,
                                      uint32_t to_double, uint32_t fbits)
{
    const int shift = -static_cast<int>(fbits);
    if (is_signed != 0) {
        const int64_t signed_value =
            width == 16   ? static_cast<int64_t>(static_cast<int16_t>(value))
            : width == 32 ? static_cast<int64_t>(static_cast<int32_t>(value))
                          : static_cast<int64_t>(value);
        if (to_double == 1u)
            return generate(std::ldexp(static_cast<double>(signed_value), shift), true, 0);
        if (to_double == 2u)
            return double_to_half(std::ldexp(static_cast<double>(signed_value), shift), 0);
        return float_to_bits(std::ldexp(static_cast<float>(signed_value), shift));
    }
    const uint64_t unsigned_value =
        width == 16   ? static_cast<uint64_t>(static_cast<uint16_t>(value))
        : width == 32 ? static_cast<uint64_t>(static_cast<uint32_t>(value))
                      : value;
    if (to_double == 1u)
        return generate(std::ldexp(static_cast<double>(unsigned_value), shift), true, 0);
    if (to_double == 2u)
        return double_to_half(std::ldexp(static_cast<double>(unsigned_value), shift), 0);
    return float_to_bits(std::ldexp(static_cast<float>(unsigned_value), shift));
}

extern "C" uint64_t xlt_fp_from_int(uint64_t value, uint32_t is_signed, uint32_t width,
                                    uint32_t to_double)
{
    return xlt_fp_from_fixed(value, is_signed, width, to_double, 0);
}

extern "C" uint64_t xlt_fp_to_fixed(uint64_t bits, uint32_t is_double, uint32_t is_signed,
                                    uint32_t width, uint32_t fbits)
{
    double value = load_prec(bits, is_double);
    if (std::isnan(value)) {
        g_flags |= 1u; /* IOC */
        return 0;
    }
    if (fbits != 0)
        value = std::ldexp(value, static_cast<int>(fbits));
    const bool inexact = std::isfinite(value) && std::trunc(value) != value;
    if (inexact)
        g_flags |= 0x10u; /* IXC */
    if (is_signed != 0) {
        const double min_value =
            width == 16 ? -32768.0 : width == 32 ? -2147483648.0 : -9223372036854775808.0;
        const double max_value =
            width == 16 ? 32767.0 : width == 32 ? 2147483647.0 : 9223372036854775807.0;
        if (value <= min_value)
            return width == 16 ? 0x8000u : width == 32 ? 0x80000000u : 0x8000000000000000ull;
        if (value >= max_value)
            return width == 16 ? 0x7fffu : width == 32 ? 0x7fffffffu : 0x7fffffffffffffffull;
        const int64_t converted = static_cast<int64_t>(std::trunc(value));
        return width == 16   ? static_cast<uint16_t>(converted)
               : width == 32 ? static_cast<uint32_t>(converted)
                             : static_cast<uint64_t>(converted);
    }
    if (value <= 0.0)
        return 0;
    const double max_value =
        width == 16 ? 65535.0 : width == 32 ? 4294967295.0 : 18446744073709551615.0;
    if (value >= max_value)
        return width == 16 ? 0xffffu : width == 32 ? 0xffffffffu : 0xffffffffffffffffull;
    const uint64_t converted = static_cast<uint64_t>(std::trunc(value));
    return width == 16   ? static_cast<uint16_t>(converted)
           : width == 32 ? static_cast<uint32_t>(converted)
                         : converted;
}

extern "C" uint64_t xlt_fp_to_int(uint64_t bits, uint32_t is_double, uint32_t is_signed,
                                  uint32_t width)
{
    return xlt_fp_to_fixed(bits, is_double, is_signed, width, 0);
}

static double round_ties_even(double v)
{
    double fl = std::floor(v);
    double diff = v - fl;
    if (diff < 0.5)
        return fl;
    if (diff > 0.5)
        return fl + 1.0;
    /* Exact tie: pick the even integer. */
    return std::fmod(fl, 2.0) == 0.0 ? fl : fl + 1.0;
}

extern "C" uint64_t xlt_fp_to_int_rmode(uint64_t bits, uint32_t is_double, uint32_t is_signed,
                                        uint32_t width, uint32_t rmode)
{
    const double value = load_prec(bits, is_double);
    if (std::isnan(value)) {
        g_flags |= 1u; /* IOC */
        return 0;
    }
    double rounded;
    switch (rmode) {
    case 1: /* A: ties away from zero */
        rounded = std::round(value);
        break;
    case 2: /* M: toward -inf */
        rounded = std::floor(value);
        break;
    case 3: /* N: ties to even */
        rounded = round_ties_even(value);
        break;
    case 4: /* P: toward +inf */
        rounded = std::ceil(value);
        break;
    default: /* Z: toward zero */
        rounded = std::trunc(value);
        break;
    }
    if (std::isfinite(value) && rounded != value)
        g_flags |= 0x10u; /* IXC */
    if (is_signed != 0) {
        const double min_value =
            width == 16 ? -32768.0 : width == 32 ? -2147483648.0 : -9223372036854775808.0;
        const double max_excl =
            width == 16 ? 32768.0 : width == 32 ? 2147483648.0 : 9223372036854775808.0;
        if (rounded <= min_value) {
            if (rounded < min_value)
                g_flags |= 1u;
            return width == 16 ? 0x8000u : width == 32 ? 0x80000000u : 0x8000000000000000ull;
        }
        if (rounded >= max_excl) {
            g_flags |= 1u;
            return width == 16 ? 0x7fffu : width == 32 ? 0x7fffffffu : 0x7fffffffffffffffull;
        }
        const int64_t converted = static_cast<int64_t>(rounded);
        return width == 16   ? static_cast<uint16_t>(converted)
               : width == 32 ? static_cast<uint32_t>(converted)
                             : static_cast<uint64_t>(converted);
    }
    if (rounded <= 0.0) {
        if (rounded < 0.0)
            g_flags |= 1u;
        return 0;
    }
    const double max_excl =
        width == 16 ? 65536.0 : width == 32 ? 4294967296.0 : 18446744073709551616.0;
    if (rounded >= max_excl) {
        g_flags |= 1u;
        return width == 16 ? 0xffffu : width == 32 ? 0xffffffffu : 0xffffffffffffffffull;
    }
    const uint64_t converted = static_cast<uint64_t>(rounded);
    return width == 16   ? static_cast<uint16_t>(converted)
           : width == 32 ? static_cast<uint32_t>(converted)
                         : converted;
}

extern "C" uint64_t xlt_fp_fjcvtzs(uint64_t bits)
{
    const bool sign = (bits >> 63) != 0;
    const uint32_t raw_exp = static_cast<uint32_t>((bits >> 52) & 0x7ffu);
    const uint64_t frac_bits = bits & ((1ull << 52) - 1ull);
    if (raw_exp == 0x7ffu) {
        g_flags |= 1u; /* IOC on NaN/Inf */
        return 0ull; /* res=0, Z=0 */
    }
    if (raw_exp == 0 && frac_bits == 0) {
        /* +0.0 -> res=0, Z=1; -0.0 -> res=0, Z=0 (inexact for JS ToInt32). */
        return sign ? 0ull : (1ull << 32);
    }
    const int exp = static_cast<int>(raw_exp) - 1023;
    if (exp < 0) {
        g_flags |= 0x10u; /* IXC */
        return 0ull; /* |x| < 1 -> trunc=0, Z=0 */
    }
    const uint64_t mant = (1ull << 52) | frac_bits;
    const int shift = exp - 52;
    uint32_t mag = 0;
    bool exact_int = true;
    if (shift >= 32) {
        mag = 0;
    } else if (shift >= 0) {
        mag = static_cast<uint32_t>(mant << shift);
    } else {
        const unsigned rshift = static_cast<unsigned>(-shift);
        if ((mant & ((1ull << rshift) - 1ull)) != 0) {
            exact_int = false;
            g_flags |= 0x10u;
        }
        mag = static_cast<uint32_t>(mant >> rshift);
    }
    const uint32_t res = sign ? (0u - mag) : mag;
    const bool in_i32 = (exp < 31) || (sign && exp == 31 && frac_bits == 0);
    const uint64_t z = (exact_int && in_i32) ? 1ull : 0ull;
    return (z << 32) | static_cast<uint64_t>(res);
}

extern "C" uint64_t xlt_fp_convert(uint64_t bits, uint32_t from_double, uint32_t to_double,
                                   uint32_t fpcr)
{
    const uint32_t from_prec = from_double;
    const uint32_t to_prec = to_double;
    if (from_prec == to_prec)
        return bits;
    if (is_nan_prec(bits, from_prec)) {
        if ((fpcr & (1u << 25)) != 0)
            return default_nan_prec(to_prec);
        const uint64_t q = quiet_nan_prec(bits, from_prec);
        if (from_prec == 2) {
            const uint64_t sign = (q >> 15) & 1u;
            const uint64_t frac = q & 0x3ffu;
            if (to_prec == 1)
                return (sign << 63) | 0x7ff8000000000000ull | (frac << 42);
            return (sign << 31) | 0x7fc00000u | (frac << 13);
        }
        if (to_prec == 2) {
            const uint64_t sign = from_prec == 1 ? ((q >> 63) & 1u) : ((q >> 31) & 1u);
            const uint64_t frac = from_prec == 1 ? ((q >> 42) & 0x3ffu) : ((q >> 13) & 0x3ffu);
            return (sign << 15) | 0x7e00u | frac;
        }
        if (from_prec == 0) {
            const uint64_t payload = (q & 0x7fffffu) << 29;
            return 0x7ff8000000000000ull | payload;
        }
        return default_nan(false);
    }
    const double value = load_prec(bits, from_prec);
    if (to_prec == 2) {
        return double_to_half(value, fpcr);
    }
    if (to_prec == 0) {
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
    return double_to_bits(value);
}

extern "C" void xlt_vec_int_op(uint32_t op, uint32_t eb, uint64_t lo, uint64_t hi, uint32_t fpcr,
                               uint64_t *dlo, uint64_t *dhi)
{
    const unsigned bits = eb * 8;
    const unsigned lanes = 64 / bits;
    const uint64_t m = bits == 64 ? ~0ull : ((1ull << bits) - 1);
    auto one = [&](uint64_t x) -> uint64_t {
        switch (op) {
        case 0: /* mvn */
            return ~x & m;
        case 1: /* clz */
            return x == 0 ? bits
                          : static_cast<uint64_t>(__builtin_clzll(x) - (64 - bits));
        case 2: /* scvtf */
            return xlt_fp_from_int(bits == 64 ? x : static_cast<uint64_t>(static_cast<int64_t>(
                                                            static_cast<int32_t>(x))),
                                   1, bits, bits == 64);
        case 3: /* ucvtf */
            return xlt_fp_from_int(x, 0, bits, bits == 64);
        case 4: /* fcvtzs */
            return xlt_fp_to_int(x, bits == 64, 1, bits);
        default: /* fcvtzu */
            return xlt_fp_to_int(x, bits == 64, 0, bits);
        }
    };
    uint64_t rl = 0, rh = 0;
    for (unsigned i = 0; i < lanes; ++i) {
        rl |= (one((lo >> (i * bits)) & m) & m) << (i * bits);
        rh |= (one((hi >> (i * bits)) & m) & m) << (i * bits);
    }
    *dlo = rl;
    *dhi = rh;
    (void)fpcr;
}

extern "C" void xlt_vec_fixed_conv(uint32_t op, uint32_t eb, uint32_t is_64, uint32_t fbits,
                                   uint64_t lo, uint64_t hi, uint64_t *dlo, uint64_t *dhi)
{
    const uint32_t prec = eb == 8 ? 1u : (eb == 2 ? 2u : 0u);
    const unsigned bits = eb * 8;
    const unsigned lanes = 64 / bits;
    const uint64_t m = bits == 64 ? ~0ull : ((1ull << bits) - 1);
    auto one = [&](uint64_t x) -> uint64_t {
        const uint32_t base_op = op & 3u;
        const uint32_t rmode = op >> 2;
        if (rmode != 0 && base_op >= 2)
            return xlt_fp_to_int_rmode(x, prec, base_op == 2 ? 1u : 0u, bits, rmode);
        switch (base_op) {
        case 0: /* scvtf */
            return xlt_fp_from_fixed(x, 1, bits, prec, fbits);
        case 1: /* ucvtf */
            return xlt_fp_from_fixed(x, 0, bits, prec, fbits);
        case 2: /* fcvtzs */
            return xlt_fp_to_fixed(x, prec, 1, bits, fbits);
        default: /* fcvtzu */
            return xlt_fp_to_fixed(x, prec, 0, bits, fbits);
        }
    };
    uint64_t rl = 0, rh = 0;
    for (unsigned i = 0; i < lanes; ++i) {
        rl |= (one((lo >> (i * bits)) & m) & m) << (i * bits);
        if (is_64 == 0)
            rh |= (one((hi >> (i * bits)) & m) & m) << (i * bits);
    }
    *dlo = rl;
    *dhi = is_64 != 0 ? 0ull : rh;
}

extern "C" void xlt_vec_fp_binop(uint32_t op, uint32_t eb, uint64_t alo, uint64_t ahi, uint64_t blo,
                                  uint64_t bhi, uint32_t fpcr, uint64_t *dlo, uint64_t *dhi)
{
#if defined(__SSE2__)
    static const bool vec_sse_en = []() -> bool {
        const char *v = std::getenv("XLT_DIRECT_FP_FAST");
        return v == nullptr || v[0] == '\0' || std::strcmp(v, "0") != 0;
    }();
    if (vec_sse_en && op <= 3u && (fpcr & 0x07c00000u) == 0u) {
        if (eb == 4u) {
            const __m128 va = _mm_castsi128_ps(
                _mm_set_epi64x(static_cast<long long>(ahi), static_cast<long long>(alo)));
            const __m128 vb = _mm_castsi128_ps(
                _mm_set_epi64x(static_cast<long long>(bhi), static_cast<long long>(blo)));
            __m128 vr;
            switch (op) {
            case 0u: vr = _mm_add_ps(va, vb); break;
            case 1u: vr = _mm_sub_ps(va, vb); break;
            case 2u: vr = _mm_mul_ps(va, vb); break;
            default: vr = _mm_div_ps(va, vb); break;
            }
            if (_mm_movemask_ps(_mm_cmpunord_ps(vr, vr)) == 0) {
                uint64_t out[2];
                _mm_storeu_si128(reinterpret_cast<__m128i *>(out), _mm_castps_si128(vr));
                *dlo = out[0];
                *dhi = out[1];
                return;
            }
        } else if (eb == 8u) {
            const __m128d va = _mm_castsi128_pd(
                _mm_set_epi64x(static_cast<long long>(ahi), static_cast<long long>(alo)));
            const __m128d vb = _mm_castsi128_pd(
                _mm_set_epi64x(static_cast<long long>(bhi), static_cast<long long>(blo)));
            __m128d vr;
            switch (op) {
            case 0u: vr = _mm_add_pd(va, vb); break;
            case 1u: vr = _mm_sub_pd(va, vb); break;
            case 2u: vr = _mm_mul_pd(va, vb); break;
            default: vr = _mm_div_pd(va, vb); break;
            }
            if (_mm_movemask_pd(_mm_cmpunord_pd(vr, vr)) == 0) {
                uint64_t out[2];
                _mm_storeu_si128(reinterpret_cast<__m128i *>(out), _mm_castpd_si128(vr));
                *dlo = out[0];
                *dhi = out[1];
                return;
            }
        }
    }
#endif
    const uint32_t prec = eb == 8 ? 1u : (eb == 2 ? 2u : 0u);
    const unsigned bits = eb * 8;
    const unsigned lanes = 64 / bits;
    const uint64_t m = bits == 64 ? ~0ull : ((1ull << bits) - 1);
    auto one = [&](uint64_t a, uint64_t b) -> uint64_t {
        return xlt_fp_binary(op, a, b, prec, fpcr) & m;
    };
    uint64_t rl = 0, rh = 0;
    for (unsigned i = 0; i < lanes; ++i) {
        rl |= one((alo >> (i * bits)) & m, (blo >> (i * bits)) & m) << (i * bits);
        rh |= one((ahi >> (i * bits)) & m, (bhi >> (i * bits)) & m) << (i * bits);
    }
    *dlo = rl;
    *dhi = rh;
}

namespace
{

uint64_t get_fp_lane(uint64_t lo, uint64_t hi, unsigned idx, unsigned eb)
{
    if (eb == 8)
        return idx == 0 ? lo : hi;
    if (eb == 2) {
        const uint64_t w = idx < 4 ? lo : hi;
        return (w >> ((idx & 3u) * 16u)) & 0xffffull;
    }
    const uint64_t w = idx < 2 ? lo : hi;
    return (w >> ((idx & 1u) * 32u)) & 0xffffffffull;
}

void put_fp_lane(uint64_t &lo, uint64_t &hi, unsigned idx, unsigned eb, uint64_t val)
{
    if (eb == 8) {
        if (idx == 0)
            lo = val;
        else
            hi = val;
        return;
    }
    if (eb == 2) {
        const uint64_t v = val & 0xffffull;
        const unsigned sh = (idx & 3u) * 16u;
        if (idx < 4)
            lo = (lo & ~(0xffffull << sh)) | (v << sh);
        else
            hi = (hi & ~(0xffffull << sh)) | (v << sh);
        return;
    }
    const uint64_t v = val & 0xffffffffull;
    const unsigned sh = (idx & 1u) * 32u;
    if (idx < 2)
        lo = (lo & ~(0xffffffffull << sh)) | (v << sh);
    else
        hi = (hi & ~(0xffffffffull << sh)) | (v << sh);
}

bool is_zero_bits_prec(uint64_t bits, uint32_t prec)
{
    if (prec == 1u)
        return (bits & 0x7fffffffffffffffull) == 0;
    if (prec == 2u)
        return (bits & 0x7fffu) == 0;
    return (bits & 0x7fffffffu) == 0;
}

bool is_inf_bits_prec(uint64_t bits, uint32_t prec)
{
    if (prec == 1u)
        return (bits & 0x7fffffffffffffffull) == 0x7ff0000000000000ull;
    if (prec == 2u)
        return (bits & 0x7fffu) == 0x7c00u;
    return (bits & 0x7fffffffu) == 0x7f800000u;
}

uint64_t sign_bit_prec(uint32_t prec)
{
    return prec == 1u ? (1ull << 63) : (prec == 2u ? 0x8000ull : 0x80000000ull);
}

uint64_t fp_muladd_lane_prec(uint64_t acc, uint64_t a, uint64_t b, uint32_t prec, bool neg_a,
                             bool neg_acc, uint32_t fpcr)
{
    acc = flush_input_prec(acc, prec, fpcr);
    a = flush_input_prec(a, prec, fpcr);
    b = flush_input_prec(b, prec, fpcr);
    if (neg_a)
        a ^= sign_bit_prec(prec);
    if (neg_acc)
        acc ^= sign_bit_prec(prec);
    if (is_nan_prec(acc, prec) || is_nan_prec(a, prec) || is_nan_prec(b, prec)) {
        if ((fpcr & (1u << 25)) != 0)
            return default_nan_prec(prec);
        if (is_nan_prec(acc, prec) && !is_quiet_nan_prec(acc, prec))
            return quiet_nan_prec(acc, prec);
        if (is_nan_prec(a, prec) && !is_quiet_nan_prec(a, prec))
            return quiet_nan_prec(a, prec);
        if (is_nan_prec(b, prec) && !is_quiet_nan_prec(b, prec))
            return quiet_nan_prec(b, prec);
        if (is_nan_prec(acc, prec))
            return acc;
        if (is_nan_prec(a, prec))
            return a;
        return b;
    }
    if (prec == 1u) {
        const double r = std::fma(bits_to_double(a), bits_to_double(b), bits_to_double(acc));
        return generate(r, true, fpcr);
    }
    if (prec == 2u) {
        const double r = std::fma(half_to_double(a), half_to_double(b), half_to_double(acc));
        if (std::isnan(r))
            return default_nan_prec(2u);
        return double_to_half(r, fpcr);
    }
    const float r = std::fmaf(bits_to_float(a), bits_to_float(b), bits_to_float(acc));
    if (std::isnan(r))
        return default_nan(false);
    uint64_t bits = float_to_bits(r);
    if ((fpcr & (1u << 24)) != 0 && is_subnormal_bits(bits, false))
        bits &= 0x80000000u;
    return bits;
}

} // namespace

extern "C" void xlt_vec_fp_mul(uint32_t op, uint32_t eb, uint32_t lanes, int32_t elem,
                               uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi,
                               uint64_t oldlo, uint64_t oldhi, uint32_t fpcr,
                               uint64_t *dlo, uint64_t *dhi)
{
#if defined(__SSE2__)
    static const bool vec_sse_en = []() -> bool {
        const char *v = std::getenv("XLT_DIRECT_FP_FAST");
        return v == nullptr || v[0] == '\0' || std::strcmp(v, "0") != 0;
    }();
    if (vec_sse_en && op == 2u && (fpcr & 0x07c00000u) == 0u) {
        if (eb == 4u && (lanes == 2u || lanes == 4u)) {
            const __m128 va = _mm_castsi128_ps(_mm_set_epi64x(
                lanes == 4u ? static_cast<long long>(ahi) : 0LL, static_cast<long long>(alo)));
            __m128 vb;
            if (elem >= 0) {
                const uint64_t w = (elem < 2) ? blo : bhi;
                const uint32_t bits = static_cast<uint32_t>((w >> ((elem & 1) * 32)) & 0xffffffffu);
                float f;
                std::memcpy(&f, &bits, sizeof(f));
                vb = _mm_set1_ps(f);
            } else {
                vb = _mm_castsi128_ps(_mm_set_epi64x(
                    lanes == 4u ? static_cast<long long>(bhi) : 0LL, static_cast<long long>(blo)));
            }
            const __m128 vr = _mm_mul_ps(va, vb);
            const int unord = _mm_movemask_ps(_mm_cmpunord_ps(vr, vr));
            if ((lanes == 4u ? unord : (unord & 3)) == 0) {
                uint64_t out[2];
                _mm_storeu_si128(reinterpret_cast<__m128i *>(out), _mm_castps_si128(vr));
                *dlo = out[0];
                *dhi = (lanes == 4u) ? out[1] : 0ull;
                return;
            }
        } else if (eb == 8u && lanes == 2u) {
            const __m128d va = _mm_castsi128_pd(
                _mm_set_epi64x(static_cast<long long>(ahi), static_cast<long long>(alo)));
            __m128d vb;
            if (elem >= 0) {
                const uint64_t bits = (elem == 0) ? blo : bhi;
                double d;
                std::memcpy(&d, &bits, sizeof(d));
                vb = _mm_set1_pd(d);
            } else {
                vb = _mm_castsi128_pd(
                    _mm_set_epi64x(static_cast<long long>(bhi), static_cast<long long>(blo)));
            }
            const __m128d vr = _mm_mul_pd(va, vb);
            if (_mm_movemask_pd(_mm_cmpunord_pd(vr, vr)) == 0) {
                uint64_t out[2];
                _mm_storeu_si128(reinterpret_cast<__m128i *>(out), _mm_castpd_si128(vr));
                *dlo = out[0];
                *dhi = out[1];
                return;
            }
        }
    }
#endif
    const uint32_t prec = eb == 8 ? 1u : (eb == 2 ? 2u : 0u);
    uint64_t rl = 0, rh = 0;
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t a = get_fp_lane(alo, ahi, i, eb);
        const uint64_t b = get_fp_lane(blo, bhi, elem >= 0 ? static_cast<unsigned>(elem) : i, eb);
        uint64_t r = 0;
        if (op == 0 || op == 1) {
            const uint64_t acc = get_fp_lane(oldlo, oldhi, i, eb);
            r = fp_muladd_lane_prec(acc, a, b, prec, op == 1, false, fpcr);
        } else if (op == 2) {
            r = xlt_fp_binary(2, a, b, prec, fpcr);
        } else { /* FMULX */
            const uint64_t fa = flush_input_prec(a, prec, fpcr);
            const uint64_t fb = flush_input_prec(b, prec, fpcr);
            if ((is_zero_bits_prec(fa, prec) && is_inf_bits_prec(fb, prec)) ||
                (is_inf_bits_prec(fa, prec) && is_zero_bits_prec(fb, prec))) {
                const uint64_t sign = (fa ^ fb) & sign_bit_prec(prec);
                const uint64_t two =
                    prec == 1u ? 0x4000000000000000ull : (prec == 2u ? 0x4000ull : 0x40000000ull);
                r = sign | two; /* +/- 2.0 */
            } else {
                r = xlt_fp_binary(2, fa, fb, prec, fpcr);
            }
        }
        put_fp_lane(rl, rh, i, eb, r);
    }
    *dlo = rl;
    *dhi = rh;
}

extern "C" void xlt_vec_fp_cmp(uint32_t op, uint32_t eb, uint32_t lanes, uint32_t vs_zero,
                               uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi,
                               uint32_t fpcr, uint64_t *dlo, uint64_t *dhi)
{
    const uint32_t prec = eb == 8 ? 1u : (eb == 2 ? 2u : 0u);
    const uint64_t all1 = eb == 8 ? ~0ull : (eb == 2 ? 0xffffull : 0xffffffffull);
    uint64_t rl = 0, rh = 0;
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t a = flush_input_prec(get_fp_lane(alo, ahi, i, eb), prec, fpcr);
        const uint64_t b =
            vs_zero ? 0ull : flush_input_prec(get_fp_lane(blo, bhi, i, eb), prec, fpcr);
        const bool an = is_nan_prec(a, prec), bn = is_nan_prec(b, prec);
        bool res = false;
        if (an || bn) {
            if (op != 0 || (an && !is_quiet_nan_prec(a, prec)) ||
                (bn && !is_quiet_nan_prec(b, prec)))
                g_flags |= 1u; /* IOC */
            res = false;
        } else {
            const double x = load_prec(a, prec);
            const double y = load_prec(b, prec);
            switch (op) {
            case 0: res = (x == y); break;
            case 1: res = (x >= y); break;
            case 2: res = (x > y); break;
            case 3: res = (x <= 0.0); break;
            case 4: res = (x < 0.0); break;
            case 5: res = (std::fabs(x) >= std::fabs(y)); break;
            case 6: res = (std::fabs(x) > std::fabs(y)); break;
            default: res = false; break;
            }
        }
        put_fp_lane(rl, rh, i, eb, res ? all1 : 0ull);
    }
    *dlo = rl;
    *dhi = rh;
}

extern "C" void xlt_vec_fp_pair(uint32_t op, uint32_t eb, uint32_t lanes, uint32_t mode,
                                uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi,
                                uint32_t fpcr, uint64_t *dlo, uint64_t *dhi)
{
    const uint32_t prec = eb == 8 ? 1u : (eb == 2 ? 2u : 0u);
    auto combine = [&](uint64_t x, uint64_t y) -> uint64_t {
        if (op == 0)
            return xlt_fp_binary(0, x, y, prec, fpcr);
        /* op 1=fmax 2=fmin 3=fmaxnm 4=fminnm -> minmax_prec 1/0/3/2 */
        const uint32_t mm = op == 1 ? 1u : op == 2 ? 0u : op == 3 ? 3u : 2u;
        return minmax_prec(mm, x, y, prec, fpcr);
    };
    uint64_t rl = 0, rh = 0;
    if (mode == 1) { /* scalar pairwise: op(a[0], a[1]) */
        const uint64_t r = combine(get_fp_lane(alo, ahi, 0, eb), get_fp_lane(alo, ahi, 1, eb));
        put_fp_lane(rl, rh, 0, eb, r);
    } else if (mode == 2) { /* across lanes (.4s/.4h/.8h): binary tree reduction */
        uint64_t t[4] = {0, 0, 0, 0};
        const unsigned pairs = lanes / 2u;
        for (unsigned i = 0; i < pairs && i < 4; ++i)
            t[i] = combine(get_fp_lane(alo, ahi, 2 * i, eb), get_fp_lane(alo, ahi, 2 * i + 1, eb));
        uint64_t res = combine(t[0], t[1]);
        if (pairs == 4)
            res = combine(res, combine(t[2], t[3]));
        put_fp_lane(rl, rh, 0, eb, res);
    } else { /* vector pairwise: concat(a, b) */
        uint64_t src[16];
        for (unsigned i = 0; i < lanes; ++i) {
            src[i] = get_fp_lane(alo, ahi, i, eb);
            src[lanes + i] = get_fp_lane(blo, bhi, i, eb);
        }
        for (unsigned i = 0; i < lanes; ++i)
            put_fp_lane(rl, rh, i, eb, combine(src[2 * i], src[2 * i + 1]));
    }
    *dlo = rl;
    *dhi = rh;
}

extern "C" void xlt_vec_fp_recip(uint32_t op, uint32_t eb, uint32_t lanes, uint64_t alo,
                                 uint64_t ahi, uint64_t blo, uint64_t bhi, uint32_t fpcr,
                                 uint64_t *dlo, uint64_t *dhi)
{
    const uint32_t prec = eb == 8 ? 1u : (eb == 2 ? 2u : 0u);
    const uint64_t sbit = sign_bit_prec(prec);
    const uint64_t inf_bits =
        prec == 1u ? 0x7ff0000000000000ull : (prec == 2u ? 0x7c00ull : 0x7f800000ull);
    const uint64_t two =
        prec == 1u ? 0x4000000000000000ull : (prec == 2u ? 0x4000ull : 0x40000000ull);
    const uint64_t three =
        prec == 1u ? 0x4008000000000000ull : (prec == 2u ? 0x4200ull : 0x40400000ull);
    const uint64_t one_half =
        prec == 1u ? 0x3ff8000000000000ull : (prec == 2u ? 0x3e00ull : 0x3fc00000ull);
    const uint64_t half =
        prec == 1u ? 0x3fe0000000000000ull : (prec == 2u ? 0x3800ull : 0x3f000000ull);
    uint64_t rl = 0, rh = 0;
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t a = flush_input_prec(get_fp_lane(alo, ahi, i, eb), prec, fpcr);
        uint64_t r = 0;
        if (op == 0) { /* FRECPE */
            if (is_nan_prec(a, prec)) {
                r = (fpcr & (1u << 25)) != 0 ? default_nan_prec(prec) : quiet_nan_prec(a, prec);
            } else if (is_zero_bits_prec(a, prec)) {
                g_flags |= 2u; /* DZC */
                r = (a & sbit) | inf_bits;
            } else if (is_inf_bits_prec(a, prec)) {
                r = a & sbit;
            } else {
                r = generate_prec(1.0 / load_prec(a, prec), prec, fpcr);
            }
        } else if (op == 1) { /* FRSQRTE */
            const bool neg = (a & sbit) != 0;
            if (is_nan_prec(a, prec)) {
                r = (fpcr & (1u << 25)) != 0 ? default_nan_prec(prec) : quiet_nan_prec(a, prec);
            } else if (is_zero_bits_prec(a, prec)) {
                g_flags |= 2u; /* DZC */
                r = (a & sbit) | inf_bits;
            } else if (neg) {
                g_flags |= 1u; /* IOC */
                r = default_nan_prec(prec);
            } else if (is_inf_bits_prec(a, prec)) {
                r = 0ull;
            } else {
                r = generate_prec(1.0 / std::sqrt(load_prec(a, prec)), prec, fpcr);
            }
        } else if (op == 2 || op == 3) { /* FRECPS (2-a*b) / FRSQRTS ((3-a*b)/2) */
            const uint64_t b = flush_input_prec(get_fp_lane(blo, bhi, i, eb), prec, fpcr);
            if ((is_zero_bits_prec(a, prec) && is_inf_bits_prec(b, prec)) ||
                (is_inf_bits_prec(a, prec) && is_zero_bits_prec(b, prec))) {
                r = op == 2 ? two : one_half;
            } else if (is_nan_prec(a, prec) || is_nan_prec(b, prec)) {
                r = (fpcr & (1u << 25)) != 0 ? default_nan_prec(prec) : pick_nan_prec(a, b, prec);
            } else if (op == 2) {
                r = fp_muladd_lane_prec(two, a, b, prec, true, false, fpcr);
            } else {
                const uint64_t diff = fp_muladd_lane_prec(three, a, b, prec, true, false, fpcr);
                r = xlt_fp_binary(2, diff, half, prec, fpcr);
            }
        } else { /* FRECPX (scalar) */
            if (is_nan_prec(a, prec)) {
                r = (fpcr & (1u << 25)) != 0 ? default_nan_prec(prec) : quiet_nan_prec(a, prec);
            } else {
                const uint64_t sign = a & sbit;
                const unsigned fbits = prec == 1u ? 52u : (prec == 2u ? 10u : 23u);
                const uint64_t emask = prec == 1u ? 0x7ffull : (prec == 2u ? 0x1full : 0xffull);
                const uint64_t exp = (a >> fbits) & emask;
                if (exp == 0)
                    r = sign | ((emask - 1ull) << fbits);
                else if (exp == emask)
                    r = sign;
                else
                    r = sign | ((~exp & emask) << fbits);
            }
        }
        put_fp_lane(rl, rh, i, eb, r);
    }
    *dlo = rl;
    *dhi = rh;
}

extern "C" uint64_t xlt_fp_fmov_imm(uint64_t imm, uint32_t to_double)
{
    const double value = bits_to_double(imm);
    if (to_double == 1u)
        return double_to_bits(value);
    if (to_double == 2u)
        return double_to_half(value, 0);
    return float_to_bits(static_cast<float>(value));
}

extern "C" uint32_t xlt_fp_take_flags(void)
{
    const uint32_t flags = g_flags;
    g_flags = 0;
    return flags;
}

} // namespace xlt
