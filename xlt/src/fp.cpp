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

extern "C" uint64_t xlt_fp_minmax(uint32_t op, uint64_t a, uint64_t b, uint32_t is_double,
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
    if (x == y) {
        if (x == 0.0) {
            if (op == 0)
                return a | b | (dbl ? (1ull << 63) : 0x80000000u);
            return (a & b) & ~(dbl ? (1ull << 63) : 0x80000000u);
        }
        return a;
    }
    return (op == 0 ? x < y : x > y) ? a : b;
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
                                    uint32_t to_double)
{
    const bool dbl = to_double != 0;
    if (is_signed != 0) {
        const int64_t signed_value = width == 32 ? static_cast<int64_t>(static_cast<int32_t>(value))
                                                 : static_cast<int64_t>(value);
        return generate(static_cast<double>(signed_value), dbl, 0);
    }
    const uint64_t unsigned_value =
        width == 32 ? static_cast<uint64_t>(static_cast<uint32_t>(value)) : value;
    return generate(static_cast<double>(unsigned_value), dbl, 0);
}

extern "C" uint64_t xlt_fp_to_int(uint64_t bits, uint32_t is_double, uint32_t is_signed,
                                  uint32_t width)
{
    const bool dbl = is_double != 0;
    const double value = load(bits, dbl);
    if (std::isnan(value)) {
        g_flags |= 1u; /* IOC */
        return 0;
    }
    const bool inexact = std::trunc(value) != value;
    if (inexact)
        g_flags |= 0x10u; /* IXC */
    if (is_signed != 0) {
        const double min_value = width == 32 ? -2147483648.0 : -9223372036854775808.0;
        const double max_value = width == 32 ? 2147483647.0 : 9223372036854775807.0;
        if (value <= min_value)
            return width == 32 ? 0x80000000u : 0x8000000000000000ull;
        if (value >= max_value)
            return width == 32 ? 0x7fffffffu : 0x7fffffffffffffffull;
        const int64_t converted = static_cast<int64_t>(std::trunc(value));
        return width == 32 ? static_cast<uint32_t>(converted) : static_cast<uint64_t>(converted);
    }
    if (value <= 0.0)
        return 0;
    const double max_value = width == 32 ? 4294967295.0 : 18446744073709551615.0;
    if (value >= max_value)
        return width == 32 ? 0xffffffffu : 0xffffffffffffffffull;
    const uint64_t converted = static_cast<uint64_t>(std::trunc(value));
    return width == 32 ? static_cast<uint32_t>(converted) : converted;
}

extern "C" uint64_t xlt_fp_convert(uint64_t bits, uint32_t from_double, uint32_t to_double,
                                   uint32_t fpcr)
{
    const bool from_dbl = from_double != 0;
    const bool to_dbl = to_double != 0;
    if (from_dbl == to_dbl)
        return bits;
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
