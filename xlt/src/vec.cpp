// SPDX-License-Identifier: MIT
#include <cmath>
#include "vec.h"

#include <atomic>

#include <cstring>

namespace {
struct V {
    uint64_t lo;
    uint64_t hi;
};
V get(uint64_t lo, uint64_t hi) { return {lo, hi}; }
uint64_t lane_mask(unsigned eb) { return eb == 8 ? ~0ull : ((1ull << (eb * 8)) - 1ull); }
uint64_t lane(V v, unsigned idx, unsigned eb)
{
    if (idx < 8 / eb)
        return (v.lo >> (idx * eb * 8)) & lane_mask(eb);
    return (v.hi >> ((idx - 8 / eb) * eb * 8)) & lane_mask(eb);
}
void put_lane(V &v, unsigned idx, unsigned eb, uint64_t x)
{
    x &= lane_mask(eb);
    if (idx < 8 / eb) {
        const unsigned sh = idx * eb * 8;
        v.lo = (v.lo & ~(lane_mask(eb) << sh)) | (x << sh);
    } else {
        const unsigned sh = (idx - 8 / eb) * eb * 8;
        v.hi = (v.hi & ~(lane_mask(eb) << sh)) | (x << sh);
    }
}
int64_t sext(uint64_t x, unsigned eb)
{
    const unsigned bits = eb * 8;
    if (bits == 64)
        return static_cast<int64_t>(x);
    const uint64_t m = 1ull << (bits - 1);
    return static_cast<int64_t>((x ^ m) - m);
}
} // namespace

void xlt_vec_logic(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                   uint64_t blo, uint64_t bhi)
{
    uint64_t lo = 0, hi = 0;
    switch (op) {
    case 0: lo = alo & blo; hi = ahi & bhi; break;
    case 1: lo = alo | blo; hi = ahi | bhi; break;
    case 2: lo = alo ^ blo; hi = ahi ^ bhi; break;
    case 3: lo = alo & ~blo; hi = ahi & ~bhi; break;
    default: lo = alo | ~blo; hi = ahi | ~bhi; break;
    }
    *dlo = lo;
    *dhi = hi;
}

void xlt_vec_arith(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                   uint64_t blo, uint64_t bhi, unsigned eb)
{
    V a = get(alo, ahi), b = get(blo, bhi), d{};
    const unsigned lanes = 16 / eb;
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t x = lane(a, i, eb), y = lane(b, i, eb);
        put_lane(d, i, eb, op == 0 ? x + y : x - y);
    }
    *dlo = d.lo;
    *dhi = d.hi;
}

void xlt_vec_unary(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                   unsigned eb)
{
    V a = get(alo, ahi), d{};
    const unsigned lanes = 16 / eb;
    for (unsigned i = 0; i < lanes; ++i) {
        uint64_t x = lane(a, i, eb);
        if (op == 0)
            x = 0 - x;
        else if (sext(x, eb) < 0)
            x = 0 - x;
        put_lane(d, i, eb, x);
    }
    *dlo = d.lo;
    *dhi = d.hi;
}

void xlt_vec_cmp(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                 uint64_t blo, uint64_t bhi, unsigned eb, int zero)
{
    V a = get(alo, ahi), b = get(blo, bhi), d{};
    const unsigned lanes = 16 / eb;
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t x = lane(a, i, eb);
        const uint64_t y = zero ? 0 : lane(b, i, eb);
        bool r = false;
        if (op >= 8 && op <= 14 && (eb == 4 || eb == 8)) {
            double fx = 0.0, fy = 0.0;
            if (eb == 4) {
                uint32_t ux = static_cast<uint32_t>(x), uy = static_cast<uint32_t>(y);
                float sx, sy;
                std::memcpy(&sx, &ux, 4);
                std::memcpy(&sy, &uy, 4);
                fx = static_cast<double>(sx);
                fy = zero ? 0.0 : static_cast<double>(sy);
            } else {
                std::memcpy(&fx, &x, 8);
                if (!zero)
                    std::memcpy(&fy, &y, 8);
            }
            switch (op) {
            case 8:  r = fx == fy; break;
            case 9:  r = fx >= fy; break;
            case 10: r = fx > fy; break;
            case 11: r = fx <= 0.0; break;
            case 12: r = fx < 0.0; break;
            case 13: r = std::fabs(fx) >= std::fabs(fy); break;
            case 14: r = std::fabs(fx) > std::fabs(fy); break;
            default: r = false; break;
            }
            put_lane(d, i, eb, r ? lane_mask(eb) : 0);
            continue;
        }
        switch (op) {
        case 0: r = x == y; break;
        case 1: r = sext(x, eb) >= sext(y, eb); break;
        case 2: r = sext(x, eb) > sext(y, eb); break;
        case 3: r = x > y; break;
        case 4: r = x >= y; break;
        case 5: r = (x & y) != 0; break;
        case 6: r = sext(x, eb) <= 0; break;
        case 7: r = sext(x, eb) < 0; break;
        default: r = false; break;
        }
        put_lane(d, i, eb, r ? lane_mask(eb) : 0);
    }
    *dlo = d.lo;
    *dhi = d.hi;
}

void xlt_vec_bsl(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                 uint64_t blo, uint64_t bhi, uint64_t clo, uint64_t chi)
{
    uint64_t lo, hi;
    if (op == 0) {
        lo = (alo & clo) | (blo & ~clo);
        hi = (ahi & chi) | (bhi & ~chi);
    } else if (op == 1) {
        lo = (alo & ~clo) | (blo & clo);
        hi = (ahi & ~chi) | (bhi & chi);
    } else {
        lo = (alo & clo) | (blo & ~clo);
        hi = (ahi & chi) | (bhi & ~chi);
    }
    *dlo = lo;
    *dhi = hi;
}

void xlt_vec_ext(uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi, uint64_t blo,
                 uint64_t bhi, unsigned off, unsigned width)
{
    unsigned char in[32] = {}, out[16] = {};
    if (width == 8) {
        std::memcpy(in, &alo, 8);
        std::memcpy(in + 8, &blo, 8);
        for (unsigned i = 0; i < 8; ++i)
            out[i] = in[(off + i) & 15u];
    } else {
        std::memcpy(in, &alo, 8);
        std::memcpy(in + 8, &ahi, 8);
        std::memcpy(in + 16, &blo, 8);
        std::memcpy(in + 24, &bhi, 8);
        for (unsigned i = 0; i < 16; ++i)
            out[i] = in[(off + i) & 31u];
    }
    std::memcpy(dlo, out, 8);
    std::memcpy(dhi, out + 8, 8);
}

void xlt_vec_movi(uint64_t *dlo, uint64_t *dhi, uint64_t imm, unsigned eb, unsigned lanes,
                  unsigned shift, int not_imm)
{
    V d{};
    uint64_t elem;
    if (eb == 8) {
        elem = imm;
    } else {
        elem = (imm & 0xffull) << shift;
        unsigned bits = eb * 8;
        if (bits < 64)
            elem &= lane_mask(eb);
    }
    if (not_imm)
        elem = ~elem;
    for (unsigned i = 0; i < lanes; ++i)
        put_lane(d, i, eb, elem);
    *dlo = d.lo;
    *dhi = d.hi;
}

void xlt_vec_orr_imm(uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi, uint64_t imm,
                     unsigned eb, unsigned lanes, unsigned shift)
{
    uint64_t plo, phi;
    xlt_vec_movi(&plo, &phi, imm, eb, lanes, shift, 0);
    *dlo = alo | plo;
    *dhi = (eb * lanes < 16) ? 0 : (ahi | phi);
}

__extension__ using i128 = __int128;

static inline int64_t sat_signed_128(i128 v, unsigned bits)
{
    const i128 lo = -(static_cast<i128>(1) << (bits - 1));
    const i128 hi = (static_cast<i128>(1) << (bits - 1)) - 1;
    if (v < lo) return static_cast<int64_t>(lo);
    if (v > hi) return static_cast<int64_t>(hi);
    return static_cast<int64_t>(v);
}

static inline i128 asr_floor_128(i128 v, unsigned shift)
{
    if (v >= 0) return v >> shift;
    const i128 mask = (static_cast<i128>(1) << shift) - 1;
    return -((-v + mask) >> shift);
}

void xlt_vec_mul(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                 uint64_t blo, uint64_t bhi, uint64_t oldlo, uint64_t oldhi, unsigned eb,
                 unsigned lanes)
{
    V a = get(alo, ahi), b = get(blo, bhi), old = get(oldlo, oldhi), d{};
    const int base_op = op & 0xff;
    const int elem_idx = (op >> 8) - 1;
    const unsigned bits = eb * 8;
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t x = lane(a, i, eb);
        const uint64_t y = lane(b, elem_idx >= 0 ? static_cast<unsigned>(elem_idx) : i, eb);
        uint64_t r = 0;
        if (base_op <= 2) {
            r = x * y;
            if (base_op == 1)
                r += lane(old, i, eb);
            else if (base_op == 2)
                r = lane(old, i, eb) - r;
        } else {
            const i128 sx = sext(x, eb);
            const i128 sy = sext(y, eb);
            const i128 prod = static_cast<i128>(2) * sx * sy;
            const i128 round = static_cast<i128>(1) << (bits - 1);
            if (base_op == 3) {
                /* SQDMULH */
                r = static_cast<uint64_t>(sat_signed_128(asr_floor_128(prod, bits), bits));
            } else if (base_op == 4) {
                /* SQRDMULH */
                r = static_cast<uint64_t>(sat_signed_128(asr_floor_128(prod + round, bits), bits));
            } else {
                /* SQRDMLAH (5) / SQRDMLSH (6) */
                const i128 acc_base = static_cast<i128>(sext(lane(old, i, eb), eb)) << bits;
                const i128 acc = base_op == 5 ? (acc_base + prod + round) : (acc_base - prod + round);
                r = static_cast<uint64_t>(sat_signed_128(asr_floor_128(acc, bits), bits));
            }
        }
        put_lane(d, i, eb, r);
    }
    *dlo = d.lo;
    *dhi = d.hi;
}

void xlt_vec_mul_wide(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                      uint64_t blo, uint64_t bhi, uint64_t oldlo, uint64_t oldhi,
                      unsigned dst_eb, unsigned src_eb, unsigned lanes, unsigned dst_off,
                      unsigned src_off)
{
    V a = get(alo, ahi), b = get(blo, bhi), old = get(oldlo, oldhi), d{};
    const int base_op = op & 0xff;
    const int elem_idx = (op >> 8) - 1;
    const unsigned dst_bits = dst_eb * 8;
    const bool sgn = base_op == 0 || base_op == 2 || base_op == 4;
    const bool acc = base_op >= 2 && base_op <= 5;
    const bool sub = base_op == 4 || base_op == 5;
    for (unsigned i = 0; i < lanes; ++i) {
        const unsigned si = src_off + i;
        const uint64_t ax = lane(a, si, src_eb);
        const uint64_t bx = lane(b, elem_idx >= 0 ? static_cast<unsigned>(elem_idx) : si, src_eb);
        uint64_t r = 0;
        if (base_op <= 5) {
            r = sgn ? (uint64_t)(sext(ax, src_eb) * sext(bx, src_eb))
                    : (uint64_t)(ax * bx);
            if (acc) {
                const unsigned di = dst_off + i;
                uint64_t o = lane(old, di, dst_eb);
                r = sub ? o - r : o + r;
            }
        } else {
            const i128 prod = static_cast<i128>(2) * sext(ax, src_eb) * sext(bx, src_eb);
            if (base_op == 6) {
                /* SQDMULL */
                r = static_cast<uint64_t>(sat_signed_128(prod, dst_bits));
            } else {
                /* SQDMLAL (7) / SQDMLSL (8) */
                const i128 o = sext(lane(old, dst_off + i, dst_eb), dst_eb);
                const i128 v = base_op == 7 ? (o + prod) : (o - prod);
                r = static_cast<uint64_t>(sat_signed_128(v, dst_bits));
            }
        }
        put_lane(d, dst_off + i, dst_eb, r);
    }
    *dlo = d.lo;
    *dhi = d.hi;
}

void xlt_vec_wide_addsub(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                         uint64_t blo, uint64_t bhi, unsigned dst_eb, unsigned src_eb,
                         unsigned lanes, unsigned dst_off, unsigned src_off)
{
    V a = get(alo, ahi), b = get(blo, bhi), d{};
    const bool sgn = (op & 1) == 0;
    const bool sub = op == 2 || op == 3 || op == 6 || op == 7;
    const bool wide_first = op >= 4;
    for (unsigned i = 0; i < lanes; ++i) {
        const unsigned di = dst_off + i;
        uint64_t av, bv;
        if (wide_first) {
            av = lane(a, di, dst_eb);
            bv = lane(b, src_off + i, src_eb);
        } else {
            av = lane(a, src_off + i, src_eb);
            bv = lane(b, src_off + i, src_eb);
        }
        const int64_t as = sgn ? sext(av, wide_first ? dst_eb : src_eb) : (int64_t)av;
        const int64_t bs = sgn ? sext(bv, src_eb) : (int64_t)bv;
        const uint64_t r = (uint64_t)(sub ? as - bs : as + bs);
        put_lane(d, di, dst_eb, r);
    }
    *dlo = d.lo;
    *dhi = d.hi;
}

void xlt_vec_widen_shift(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                         unsigned dst_eb, unsigned src_eb, unsigned lanes, unsigned dst_off,
                         unsigned src_off, unsigned shift)
{
    V a = get(alo, ahi), d{};
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t x = lane(a, src_off + i, src_eb);
        const uint64_t v = op == 0 ? (uint64_t)(sext(x, src_eb) << shift) : (x << shift);
        put_lane(d, dst_off + i, dst_eb, v);
    }
    *dlo = d.lo;
    *dhi = d.hi;
}

void xlt_vec_narrow(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                    uint64_t oldlo, uint64_t oldhi, unsigned dst_eb, unsigned src_eb,
                    unsigned lanes, unsigned dst_off)
{
    V a = get(alo, ahi), d = (dst_off != 0) ? get(oldlo, oldhi) : V{};
    const uint64_t dm = lane_mask(dst_eb);
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t ux = lane(a, i, src_eb);
        const int64_t x = sext(ux, src_eb);
        uint64_t v;
        if (op == 0)
            v = ux;
        else if (op == 1) {
            const int64_t lo = -(int64_t)(1ull << (dst_eb * 8 - 1));
            const int64_t hi = (int64_t)((1ull << (dst_eb * 8 - 1)) - 1);
            v = (uint64_t)(x < lo ? lo : x > hi ? hi : x);
        } else if (op == 3) { /* uqxtn */
            v = ux > dm ? dm : ux;
        } else { /* sqxtun */
            const int64_t lo = 0;
            const int64_t hi = (int64_t)((1ull << (dst_eb * 8)) - 1);
            v = (uint64_t)(x < lo ? lo : x > hi ? hi : x);
        }
        put_lane(d, dst_off + i, dst_eb, v & dm);
    }
    *dlo = d.lo;
    *dhi = d.hi;
}

void xlt_vec_addhn(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                   uint64_t blo, uint64_t bhi, uint64_t oldlo, uint64_t oldhi, unsigned dst_eb,
                   unsigned src_eb, unsigned lanes, unsigned dst_off)
{
    V a = get(alo, ahi), b = get(blo, bhi), d = (dst_off != 0) ? get(oldlo, oldhi) : V{};
    const bool sub = op >= 2;
    const bool rnd = (op & 1) != 0;
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t x = lane(a, i, src_eb), y = lane(b, i, src_eb);
        uint64_t s = sub ? (x - y) : (x + y);
        if (rnd)
            s += 1ull << (dst_eb * 8 - 1);
        put_lane(d, dst_off + i, dst_eb, s >> (dst_eb * 8));
    }
    *dlo = d.lo;
    *dhi = d.hi;
}

void xlt_vec_shift_imm(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                       uint64_t oldlo, uint64_t oldhi, unsigned dst_eb, unsigned src_eb,
                       unsigned lanes, unsigned dst_off, unsigned shift)
{
    V a = get(alo, ahi), old = get(oldlo, oldhi), d = (dst_off != 0) ? old : V{};
    const unsigned dbits = dst_eb * 8, sbits = src_eb * 8;
    const uint64_t dm = lane_mask(dst_eb);
    auto shr_u = [](uint64_t val, unsigned sh) -> uint64_t {
        return sh >= 64 ? 0ull : (val >> sh);
    };
    auto shr_s = [](int64_t val, unsigned sh) -> int64_t {
        return sh >= 64 ? (val < 0 ? -1ll : 0ll) : (val >> sh);
    };
    for (unsigned i = 0; i < lanes; ++i) {
        const unsigned si = i;
        const unsigned di = dst_off + i;
        const int64_t sx = sext(lane(a, si, src_eb), src_eb);
        uint64_t x = lane(a, si, src_eb);
        uint64_t v = 0;
        if (op == 0)
            v = (shift >= 64 ? 0ull : (x << shift)) & dm;
        else if (op == 1)
            v = shr_u(x, shift) & dm;
        else if (op == 2)
            v = static_cast<uint64_t>(shr_s(sx, shift)) & dm;
        else if (op == 3)
            v = shr_u(x, shift) & dm;
        else if (op == 4)
            v = (shift >= 64 ? (x >> 63) : ((x + (1ull << (shift - 1))) >> shift)) & dm;
        else if (op == 5)
            v = static_cast<uint64_t>(asr_floor_128(static_cast<i128>(sx) + (static_cast<i128>(1) << (shift - 1)), shift)) & dm;
        else if (op == 6)
            v = static_cast<uint64_t>((static_cast<i128>(x) + (static_cast<i128>(1) << (shift - 1))) >> shift) & dm;
        else if (op == 7)
            v = lane(old, di, dst_eb) + static_cast<uint64_t>(asr_floor_128(static_cast<i128>(sx) + (static_cast<i128>(1) << (shift - 1)), shift));
        else if (op == 8)
            v = lane(old, di, dst_eb) + static_cast<uint64_t>(shr_s(sx, shift));
        else if (op == 9)
            v = lane(old, di, dst_eb) + (shr_u(x, shift) & dm);
        else if (op == 10) /* sli: keep the low shift bits of the destination */
            v = (lane(old, di, dst_eb) & ((1ull << shift) - 1ull)) | ((x << shift) & dm);
        else if (op >= 12 && op <= 15) { /* sqshrn/uqshrn/sqrshrn/uqrshrn */
            const bool unsigned_sat = op == 13 || op == 15;
            const bool rounding = op >= 14;
            const uint64_t half = shift > 0 ? (1ull << (shift - 1)) : 0ull;
            if (unsigned_sat) {
                uint64_t y = x;
                if (rounding)
                    y += half;
                y >>= shift;
                v = y > dm ? dm : y;
            } else {
                int64_t z = sx;
                if (rounding)
                    z += static_cast<int64_t>(half);
                z >>= shift;
                const int64_t lo = -(int64_t)(1ull << (dbits - 1));
                const int64_t hi = (int64_t)((1ull << (dbits - 1)) - 1);
                v = static_cast<uint64_t>(z < lo ? lo : z > hi ? hi : z) & dm;
            }
        } else if (op == 16) { /* uqshl (immediate): unsigned saturating left shift */
            if (shift == 0)
                v = x & dm;
            else if (shift >= dbits)
                v = dm;
            else
                v = (x >> (dbits - shift)) != 0 ? dm : (x << shift) & dm;
        } else if (op == 17) { /* sqshl (immediate): signed saturating left shift */
            const int64_t lo = -(int64_t)(1ull << (dbits - 1));
            const int64_t hi = (int64_t)((1ull << (dbits - 1)) - 1);
            if (shift == 0)
                v = x & dm;
            else if (sx > (hi >> shift))
                v = (uint64_t)hi & dm;
            else if (sx < (lo >> shift))
                v = (uint64_t)lo & dm;
            else
                v = (uint64_t)(sx << shift) & dm;
        } else if (op == 18) { /* sqshlu (immediate): signed in, unsigned saturating out */
            if (sx <= 0)
                v = 0;
            else if (shift == 0)
                v = x & dm;
            else
                v = (uint64_t)sx > (dm >> shift) ? dm : ((uint64_t)sx << shift) & dm;
        } else if (op == 19 || op == 20) { /* sqshrun / sqrshrun: signed in, unsigned saturating narrow out */
            const i128 round = (op == 20 && shift > 0) ? (static_cast<i128>(1) << (shift - 1)) : 0;
            const i128 q = asr_floor_128(static_cast<i128>(sx) + round, shift);
            v = q < 0 ? 0ull : (q > static_cast<i128>(dm) ? dm : static_cast<uint64_t>(q));
        } else if (op == 21) { /* ursra: unsigned rounding shift right and accumulate */
            const uint64_t half = shift > 0 ? (1ull << (shift - 1)) : 0ull;
            v = lane(old, di, dst_eb) + (((x + half) >> shift) & dm);
        } else { /* sri: keep the top shift bits of the destination, insert src >> shift */
            const uint64_t low = dbits >= shift ? ((1ull << (dbits - shift)) - 1ull) : 0ull;
            v = (lane(old, di, dst_eb) & ~low) | ((x >> shift) & low);
        }
        (void)dbits;
        (void)sbits;
        put_lane(d, di, dst_eb, v);
    }
    *dlo = d.lo;
    *dhi = d.hi;
}

void xlt_vec_shift_reg(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                       uint64_t blo, uint64_t bhi, unsigned eb, unsigned lanes)
{
    V a = get(alo, ahi), b = get(blo, bhi), d{};
    const unsigned bits = eb * 8;
    for (unsigned i = 0; i < lanes; ++i) {
        /* The shift amount is the signed low byte of each element. */
        const int s = static_cast<int>(static_cast<int8_t>(lane(b, i, eb) & 0xffu));
        const uint64_t x = lane(a, i, eb);
        const int64_t sx = sext(x, eb);
        uint64_t v;
        const uint64_t em = lane_mask(eb);
        if (op <= 1) {
            if (s >= 0) {
                v = static_cast<unsigned>(s) >= bits ? 0 : (x << s) & em;
            } else if (op == 1) { /* sshl: arithmetic right shift, sign-fill on saturation */
                const unsigned n = static_cast<unsigned>(-s);
                if (n >= bits)
                    v = (sx < 0) ? em : 0;
                else
                    v = static_cast<uint64_t>(sx >> n) & em;
            } else { /* ushl: logical right shift, zero on saturation */
                const unsigned n = static_cast<unsigned>(-s);
                v = n >= bits ? 0 : (x >> n) & em;
            }
        } else { /* sqshl/uqshl/sq(r)shl/uq(r)shl (register) */
            const bool sgn = op == 2 || op == 4;
            const bool rnd = op >= 4;
            const int64_t lo = -(int64_t)(1ull << (bits - 1));
            const int64_t hi = (int64_t)((1ull << (bits - 1)) - 1);
            if (s >= 0) {
                if (sgn) {
                    const int64_t q = sx;
                    const int64_t r = q > (hi >> s) ? hi : q < (lo >> s) ? lo : (int64_t)((uint64_t)q << s);
                    v = (uint64_t)r & em;
                } else {
                    const uint64_t q = x;
                    v = q > (em >> s) ? em : (q << s) & em;
                }
            } else {
                const unsigned n = static_cast<unsigned>(-s);
                if (n >= bits) {
                    v = sgn ? ((sx < 0) ? em : 0) : 0;
                } else if (rnd) {
                    if (sgn) {
                        int64_t q = (sx + (int64_t)(1ull << (n - 1))) >> n;
                        q = q < lo ? lo : q > hi ? hi : q;
                        v = (uint64_t)q & em;
                    } else {
                        uint64_t q = (x + (1ull << (n - 1))) >> n;
                        v = q > em ? em : q;
                    }
                } else {
                    v = sgn ? (static_cast<uint64_t>(sx >> n) & em) : ((x >> n) & em);
                }
            }
        }
        put_lane(d, i, eb, v);
    }
    *dlo = d.lo;
    *dhi = d.hi;
}

void xlt_vec_sat(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                 uint64_t blo, uint64_t bhi, unsigned eb, unsigned lanes)
{
    V a = get(alo, ahi), b = get(blo, bhi), d{};
    const bool sgn = op == 0 || op == 2;
    const bool sub = op >= 2;
    const unsigned bits = eb * 8;
    for (unsigned i = 0; i < lanes; ++i) {
        uint64_t v;
        if (sgn) {
            const int64_t x = sext(lane(a, i, eb), eb), y = sext(lane(b, i, eb), eb);
            const int64_t lo = -(int64_t)(1ull << (bits - 1));
            const int64_t hi = (int64_t)((1ull << (bits - 1)) - 1);
            int64_t z = sub ? x - y : x + y;
            v = (uint64_t)(z < lo ? lo : z > hi ? hi : z);
        } else {
            const uint64_t x = lane(a, i, eb), y = lane(b, i, eb);
            const uint64_t hi = lane_mask(eb);
            if (sub)
                v = x > y ? x - y : 0;
            else
                v = (x > hi - y) ? hi : x + y;
        }
        put_lane(d, i, eb, v);
    }
    *dlo = d.lo;
    *dhi = d.hi;
}

/* ------------------------------------------------------------------ */
/* Batch 3: tbl/tbx, zip/uzp/trn, rev, reductions, structured ld/st.    */

namespace {
void bytes_of(uint64_t lo, uint64_t hi, uint8_t *b)
{
    std::memcpy(b, &lo, 8);
    std::memcpy(b + 8, &hi, 8);
}
void v_of_bytes(const uint8_t *b, uint64_t *lo, uint64_t *hi)
{
    std::memcpy(lo, b, 8);
    std::memcpy(hi, b + 8, 8);
}
} // namespace

void xlt_vec_tbl(int tbx, unsigned width, unsigned count, uint64_t idxlo, uint64_t idxhi,
                 uint64_t dlo, uint64_t dhi, uint64_t t0lo, uint64_t t0hi, uint64_t t1lo,
                 uint64_t t1hi, uint64_t t2lo, uint64_t t2hi, uint64_t t3lo, uint64_t t3hi,
                 uint64_t *olo, uint64_t *ohi)
{
    /* The ARM virtual table is a series of 128-bit registers concatenated, so the
     * index space is 16*count bytes even for the 8-byte (Q=0) result forms. */
    uint8_t table[64];
    bytes_of(t0lo, t0hi, table);
    bytes_of(t1lo, t1hi, table + 16);
    bytes_of(t2lo, t2hi, table + 32);
    bytes_of(t3lo, t3hi, table + 48);
    uint8_t idx[16], old[16], out[16];
    bytes_of(idxlo, idxhi, idx);
    bytes_of(dlo, dhi, old);
    const unsigned limit = count * 16;
    for (unsigned i = 0; i < width && i < 16; ++i) {
        const unsigned k = idx[i];
        if (k < limit)
            out[i] = table[k];
        else
            out[i] = tbx ? old[i] : 0;
    }
    for (unsigned i = width; i < 16; ++i)
        out[i] = 0;
    v_of_bytes(out, olo, ohi);
}

void xlt_vec_zip(int op, unsigned eb, unsigned lanes, uint64_t alo, uint64_t ahi,
                 uint64_t blo, uint64_t bhi, uint64_t *dlo, uint64_t *dhi)
{
    V a = get(alo, ahi), b = get(blo, bhi), d{};
    const unsigned n = lanes;
    const unsigned half = n / 2;
    for (unsigned e = 0; e < n; ++e) {
        uint64_t v = 0;
        switch (op) {
        case 0: /* zip1 */
            v = (e % 2 == 0) ? lane(a, e / 2, eb) : lane(b, e / 2, eb);
            break;
        case 1: /* zip2 */
            v = (e % 2 == 0) ? lane(a, half + e / 2, eb) : lane(b, half + e / 2, eb);
            break;
        case 2: /* uzp1 */
            v = (e < half) ? lane(a, 2 * e, eb) : lane(b, 2 * (e - half), eb);
            break;
        case 3: /* uzp2 */
            v = (e < half) ? lane(a, 2 * e + 1, eb) : lane(b, 2 * (e - half) + 1, eb);
            break;
        case 4: /* trn1 */
            v = (e % 2 == 0) ? lane(a, e, eb) : lane(b, e - 1, eb);
            break;
        default: /* trn2 */
            v = (e % 2 == 0) ? lane(a, e + 1, eb) : lane(b, e, eb);
            break;
        }
        put_lane(d, e, eb, v);
    }
    if (lanes * eb < 16)
        d.hi = 0;
    *dlo = d.lo;
    *dhi = d.hi;
}

void xlt_vec_rev(int op, unsigned eb, unsigned width, uint64_t alo, uint64_t ahi,
                 uint64_t *dlo, uint64_t *dhi)
{
    uint8_t in[16], out[16];
    bytes_of(alo, ahi, in);
    const unsigned group = op == 0 ? 2u : op == 1 ? 4u : 8u;
    const unsigned per_group = eb != 0 ? group / eb : 1u;
    const unsigned lanes = eb != 0 ? width / eb : width;
    for (unsigned e = 0; e < lanes; ++e) {
        const unsigned dst = (e / per_group) * group +
                             (per_group - 1u - e % per_group) * eb;
        for (unsigned k = 0; k < eb; ++k)
            out[dst + k] = in[e * eb + k];
    }
    for (unsigned i = width; i < 16; ++i)
        out[i] = 0;
    v_of_bytes(out, dlo, dhi);
}

void xlt_vec_reduce(int op, unsigned eb, unsigned lanes, uint64_t alo, uint64_t ahi,
                    uint64_t *dlo, uint64_t *dhi)
{
    V a = get(alo, ahi);
    const bool widen = op >= 5;
    const unsigned dw = widen ? eb * 2 : eb;
    const uint64_t mask = dw == 8 ? ~0ull : ((1ull << (dw * 8)) - 1ull);
    uint64_t acc = 0;
    if (op == 0) { /* addv: modular sum */
        for (unsigned i = 0; i < lanes; ++i)
            acc += lane(a, i, eb);
    } else if (op == 5 || op == 6) { /* saddlv / uaddlv */
        const bool sgn = op == 5;
        for (unsigned i = 0; i < lanes; ++i) {
            const uint64_t x = lane(a, i, eb);
            acc += sgn ? static_cast<uint64_t>(sext(x, eb)) : x;
        }
    } else {
        uint64_t best = lane(a, 0, eb);
        if (op == 1 || op == 3)
            best = static_cast<uint64_t>(sext(best, eb));
        for (unsigned i = 1; i < lanes; ++i) {
            uint64_t x = lane(a, i, eb);
            const bool sgn = op == 1 || op == 3;
            int64_t sx = sgn ? sext(x, eb) : 0;
            int64_t sb = sgn ? static_cast<int64_t>(best) : 0;
            if (op == 1 || op == 2) { /* max */
                if (sgn ? (sx > sb) : (x > best))
                    best = sgn ? static_cast<uint64_t>(sx) : x;
            } else { /* min */
                if (sgn ? (sx < sb) : (x < best))
                    best = sgn ? static_cast<uint64_t>(sx) : x;
            }
            (void)best;
        }
        acc = best;
    }
    *dlo = acc & mask;
    *dhi = 0;
}

void xlt_vec_adalp(int op, unsigned seb, unsigned lanes, uint64_t alo, uint64_t ahi,
                   uint64_t dlo, uint64_t dhi, uint64_t *olo, uint64_t *ohi)
{
    V a = get(alo, ahi);
    V d = get(dlo, dhi);
    const unsigned deb = seb * 2;
    /* op bit 1 selects the plain "pairwise add long" form (saddlp/uaddlp): the
     * destination is overwritten with the widened pair sums instead of accumulating
     * into the old value, so lanes not covered by a source pair read as zero. */
    const bool pair_only = (op & 2u) != 0;
    if (pair_only) {
        d.lo = 0;
        d.hi = 0;
    }
    /* SADALP/UADALP have no saturating form: the pair sum is sign/zero extended and
     * added to the destination element, and the result is truncated to the element
     * width.  This matches the ARM pseudocode and QEMU's neon_addl_u16/u32 helpers. */
    for (unsigned i = 0; i < lanes / 2; ++i) {
        const uint64_t e0 = lane(a, 2 * i, seb);
        const uint64_t e1 = lane(a, 2 * i + 1, seb);
        uint64_t acc;
        if (op & 1u) {
            acc = lane(d, i, deb) + e0 + e1;
        } else {
            const int64_t sum = sext(e0, seb) + sext(e1, seb);
            acc = static_cast<uint64_t>(sext(lane(d, i, deb), deb) + sum);
        }
        put_lane(d, i, deb, acc);
    }
    if (lanes * seb == 8)
        d.hi = 0; /* 64-bit destination: the upper half is cleared */
    *olo = d.lo;
    *ohi = d.hi;
}

void xlt_vec_ld_struct(const uint8_t *mem, uint8_t *regs, unsigned count, unsigned s,
                       unsigned eb, unsigned lanes, unsigned replicate, int laneidx)
{
    for (unsigned r = 0; r < count; ++r) {
        uint8_t *dst = regs + r * 16;
        if (replicate) {
            for (unsigned i = 0; i < lanes; ++i)
                std::memcpy(dst + i * eb, mem + r * eb, eb);
            for (unsigned i = lanes * eb; i < 16; ++i)
                dst[i] = 0;
        } else if (laneidx >= 0) {
            std::memcpy(dst + static_cast<unsigned>(laneidx) * eb, mem + r * eb, eb);
        } else {
            std::memset(dst, 0, 16);
            for (unsigned i = 0; i < lanes; ++i) {
                const unsigned off = s == 1 ? (r * lanes + i) : (i * s + r);
                std::memcpy(dst + i * eb, mem + off * eb, eb);
            }
        }
    }
}

void xlt_vec_st_struct(uint8_t *mem, const uint8_t *regs, unsigned count, unsigned s,
                       unsigned eb, unsigned lanes, int laneidx)
{
    for (unsigned r = 0; r < count; ++r) {
        const uint8_t *src = regs + r * 16;
        if (laneidx >= 0) {
            std::memcpy(mem + r * eb, src + static_cast<unsigned>(laneidx) * eb, eb);
        } else {
            for (unsigned i = 0; i < lanes; ++i) {
                const unsigned off = s == 1 ? (r * lanes + i) : (i * s + r);
                std::memcpy(mem + off * eb, src + i * eb, eb);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Batch 4: NEON two-register miscellaneous (cnt/rbit/sqabs/sqneg/abd/addp). */

void xlt_vec_cnt(unsigned width, uint64_t alo, uint64_t ahi, uint64_t *dlo, uint64_t *dhi)
{
    unsigned char in[16] = {}, out[16] = {};
    std::memcpy(in, &alo, 8);
    std::memcpy(in + 8, &ahi, 8);
    for (unsigned i = 0; i < width; ++i)
        out[i] = static_cast<unsigned char>(__builtin_popcount(in[i]));
    std::memcpy(dlo, out, 8);
    std::memcpy(dhi, out + 8, 8);
}

void xlt_vec_rbit(unsigned width, uint64_t alo, uint64_t ahi, uint64_t *dlo, uint64_t *dhi)
{
    unsigned char in[16] = {}, out[16] = {};
    std::memcpy(in, &alo, 8);
    std::memcpy(in + 8, &ahi, 8);
    for (unsigned i = 0; i < width; ++i) {
        unsigned char v = in[i];
        unsigned char r = 0;
        for (unsigned b = 0; b < 8; ++b)
            r = static_cast<unsigned char>((r << 1) | ((v >> b) & 1u));
        out[i] = r;
    }
    std::memcpy(dlo, out, 8);
    std::memcpy(dhi, out + 8, 8);
}

void xlt_vec_sq_unary(int op, unsigned eb, unsigned lanes, uint64_t alo, uint64_t ahi,
                      uint64_t *dlo, uint64_t *dhi)
{
    V a = get(alo, ahi), d{};
    const unsigned bits = eb * 8;
    const int64_t hi = (int64_t)((1ull << (bits - 1)) - 1);
    for (unsigned i = 0; i < lanes; ++i) {
        const int64_t x = sext(lane(a, i, eb), eb);
        int64_t v;
        if (x < 0) {
            const uint64_t m = ~static_cast<uint64_t>(x) + 1ull;
            v = m > static_cast<uint64_t>(hi) ? hi : static_cast<int64_t>(m);
        } else if (op == 1) {
            v = -x;
        } else {
            v = x;
        }
        put_lane(d, i, eb, static_cast<uint64_t>(v));
    }
    *dlo = d.lo;
    *dhi = d.hi;
}

void xlt_vec_abd(int op, unsigned eb, unsigned lanes, uint64_t alo, uint64_t ahi,
                 uint64_t blo, uint64_t bhi, uint64_t oldlo, uint64_t oldhi, uint64_t *dlo,
                 uint64_t *dhi)
{
    V a = get(alo, ahi), b = get(blo, bhi), old = get(oldlo, oldhi), d{};
    const bool sgn = op == 0 || op == 2;
    const bool acc = op >= 2;
    const uint64_t m = lane_mask(eb);
    for (unsigned i = 0; i < lanes; ++i) {
        uint64_t diff;
        if (sgn) {
            const int64_t x = sext(lane(a, i, eb), eb), y = sext(lane(b, i, eb), eb);
            const int64_t z = x - y;
            diff = z < 0 ? ~static_cast<uint64_t>(z) + 1ull : static_cast<uint64_t>(z);
        } else {
            const uint64_t x = lane(a, i, eb), y = lane(b, i, eb);
            diff = x > y ? x - y : y - x;
        }
        uint64_t v = diff & m;
        if (acc)
            v = (v + lane(old, i, eb)) & m;
        put_lane(d, i, eb, v);
    }
    *dlo = d.lo;
    *dhi = d.hi;
}

void xlt_vec_addp(unsigned eb, unsigned lanes, uint64_t alo, uint64_t ahi, uint64_t blo,
                  uint64_t bhi, uint64_t *dlo, uint64_t *dhi)
{
    V a = get(alo, ahi), b = get(blo, bhi), d{};
    const unsigned half = lanes / 2;
    for (unsigned i = 0; i < half; ++i) {
        put_lane(d, i, eb, lane(a, 2 * i, eb) + lane(a, 2 * i + 1, eb));
        put_lane(d, half + i, eb,
                 lane(b, 2 * i, eb) + lane(b, 2 * i + 1, eb));
    }
    *dlo = d.lo;
    *dhi = d.hi;
}

/* Three-same and pairwise integer min/max: op 0 smax, 1 umax, 2 smin, 3 umin. */
static bool mm_take(unsigned op, unsigned eb, uint64_t x, uint64_t y)
{
    switch (op) {
    case 0: return sext(x, eb) >= sext(y, eb); /* smax */
    case 1: return x >= y;                     /* umax */
    case 2: return sext(x, eb) <= sext(y, eb); /* smin */
    default: return x <= y;                    /* umin */
    }
}

void xlt_vec_minmax(unsigned op, unsigned eb, unsigned lanes, uint64_t alo, uint64_t ahi,
                    uint64_t blo, uint64_t bhi, uint64_t *dlo, uint64_t *dhi)
{
    V a = get(alo, ahi), b = get(blo, bhi), d{};
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t x = lane(a, i, eb), y = lane(b, i, eb);
        put_lane(d, i, eb, mm_take(op, eb, x, y) ? x : y);
    }
    *dlo = d.lo;
    *dhi = d.hi;
}

void xlt_vec_minmaxp(unsigned op, unsigned eb, unsigned lanes, uint64_t alo, uint64_t ahi,
                     uint64_t blo, uint64_t bhi, uint64_t *dlo, uint64_t *dhi)
{
    V a = get(alo, ahi), b = get(blo, bhi), d{};
    const unsigned half = lanes / 2;
    for (unsigned i = 0; i < half; ++i) {
        const uint64_t ax = lane(a, 2 * i, eb), ay = lane(a, 2 * i + 1, eb);
        put_lane(d, i, eb, mm_take(op, eb, ax, ay) ? ax : ay);
        const uint64_t bx = lane(b, 2 * i, eb), by = lane(b, 2 * i + 1, eb);
        put_lane(d, half + i, eb, mm_take(op, eb, bx, by) ? bx : by);
    }
    *dlo = d.lo;
    *dhi = d.hi;
}

/* dup Vd.T, Vn.Ts[index]: broadcast one source element into every destination lane. */
void xlt_vec_dup_elem(unsigned eb, unsigned lanes, unsigned index, uint64_t alo,
                      uint64_t ahi, uint64_t *dlo, uint64_t *dhi)
{
    V a = get(alo, ahi), d{};
    const uint64_t v = lane(a, index, eb);
    for (unsigned i = 0; i < lanes; ++i)
        put_lane(d, i, eb, v);
    *dlo = d.lo;
    *dhi = d.hi;
}

void xlt_vec_addp_scalar(unsigned eb, uint64_t alo, uint64_t ahi, uint64_t *dlo, uint64_t *dhi)
{
    V a = get(alo, ahi), d{};
    put_lane(d, 0, eb, lane(a, 0, eb) + lane(a, 1, eb));
    *dlo = d.lo;
    *dhi = d.hi;
}

uint64_t xlt_lse_op(unsigned op, unsigned size, uint64_t oldv, uint64_t srcv)
{
    const unsigned bits = size * 8;
    const uint64_t mask = size == 8 ? ~0ull : ((1ull << bits) - 1);
    const uint64_t a = oldv & mask;
    const uint64_t b = srcv & mask;
    uint64_t v = 0;
    switch (op) {
    case 0: /* add */
        v = a + b;
        break;
    case 1: /* clr */
        v = a & ~b;
        break;
    case 2: /* eor */
        v = a ^ b;
        break;
    case 3: /* set */
        v = a | b;
        break;
    case 4: /* smax */
    case 5: /* smin */
    case 6: /* umax */
    case 7: /* umin */ {
        const bool sgn = op == 4 || op == 5;
        const bool want_max = op == 4 || op == 6;
        int64_t sa = 0, sb = 0;
        if (sgn) {
            const uint64_t sign = 1ull << (bits - 1);
            sa = static_cast<int64_t>((a ^ sign) - sign);
            sb = static_cast<int64_t>((b ^ sign) - sign);
        } else {
            sa = static_cast<int64_t>(a);
            sb = static_cast<int64_t>(b);
        }
        v = (want_max ? (sa >= sb) : (sa <= sb)) ? a : b;
        break;
    }
    case 8: /* swp */
    default:
        v = b;
        break;
    }
    return v & mask;
}

int xlt_lse_cas_match(unsigned size, uint64_t oldv, uint64_t cmpv)
{
    const unsigned bits = size * 8;
    const uint64_t mask = size == 8 ? ~0ull : ((1ull << bits) - 1);
    return (oldv & mask) == (cmpv & mask) ? 1 : 0;
}

void xlt_lse_fence(unsigned order)
{
    if (order != 0)
        std::atomic_thread_fence(std::memory_order_seq_cst);
}

void xlt_vec_movi_imm(uint64_t *dlo, uint64_t *dhi, uint64_t pattern, unsigned eb,
                      unsigned lanes)
{
    V d{};
    for (unsigned i = 0; i < lanes; ++i)
        put_lane(d, i, eb, pattern);
    *dlo = d.lo;
    *dhi = d.hi;
}

void xlt_vec_fmov_imm(uint64_t *dlo, uint64_t *dhi, uint64_t pattern, unsigned eb,
                      unsigned lanes)
{
    V d{};
    for (unsigned i = 0; i < lanes; ++i)
        put_lane(d, i, eb, pattern);
    *dlo = d.lo;
    *dhi = d.hi;
}

void xlt_vec_bic_imm(uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi, uint64_t imm,
                     unsigned eb, unsigned lanes, unsigned shift)
{
    V a = get(alo, ahi), d{};
    const uint64_t v = (imm & 0xffull) << shift;
    for (unsigned i = 0; i < lanes; ++i)
        put_lane(d, i, eb, lane(a, i, eb) & ~v);
    *dlo = d.lo;
    *dhi = d.hi;  /* d is zero-filled, so 64-bit forms already clear the top */
}

namespace {

inline uint32_t sha_ror32(uint32_t x, unsigned r) { return (x >> r) | (x << (32 - r)); }
inline uint32_t sha_rol32(uint32_t x, unsigned r) { return (x << r) | (x >> (32 - r)); }
inline uint32_t sha_cho(uint32_t x, uint32_t y, uint32_t z) { return (x & (y ^ z)) ^ z; }
inline uint32_t sha_par(uint32_t x, uint32_t y, uint32_t z) { return x ^ y ^ z; }
inline uint32_t sha_maj(uint32_t x, uint32_t y, uint32_t z) { return (x & y) | ((x | y) & z); }
inline uint32_t sha256_s0(uint32_t x) { return sha_ror32(x, 2) ^ sha_ror32(x, 13) ^ sha_ror32(x, 22); }
inline uint32_t sha256_s1(uint32_t x) { return sha_ror32(x, 6) ^ sha_ror32(x, 11) ^ sha_ror32(x, 25); }
inline uint32_t sha256_l0(uint32_t x) { return sha_ror32(x, 7) ^ sha_ror32(x, 18) ^ (x >> 3); }
inline uint32_t sha256_l1(uint32_t x) { return sha_ror32(x, 17) ^ sha_ror32(x, 19) ^ (x >> 10); }

inline void sha_words(uint64_t lo, uint64_t hi, uint32_t w[4])
{
    w[0] = static_cast<uint32_t>(lo);
    w[1] = static_cast<uint32_t>(lo >> 32);
    w[2] = static_cast<uint32_t>(hi);
    w[3] = static_cast<uint32_t>(hi >> 32);
}

inline void sha_store(const uint32_t w[4], uint64_t *lo, uint64_t *hi)
{
    *lo = (static_cast<uint64_t>(w[1]) << 32) | w[0];
    *hi = (static_cast<uint64_t>(w[3]) << 32) | w[2];
}

inline void sha1_3reg(unsigned vec_op, uint32_t d[4], const uint32_t n[4], const uint32_t m[4])
{
    uint32_t e = n[0];
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t sel = vec_op == 4 ? sha_cho(d[1], d[2], d[3])
                             : vec_op == 5 ? sha_par(d[1], d[2], d[3])
                                           : sha_maj(d[1], d[2], d[3]);
        const uint32_t t = sel + sha_rol32(d[0], 5) + e + m[i];
        e = d[3];
        d[3] = d[2];
        d[2] = sha_ror32(d[1], 2);
        d[1] = d[0];
        d[0] = t;
    }
}

static constexpr uint8_t kAesSbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
};

static constexpr uint8_t kAesInvSbox[256] = {
    0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
    0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
    0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
    0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
    0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
    0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
    0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
    0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
    0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
    0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
    0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
    0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
    0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
    0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
    0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
    0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d,
};

inline uint8_t aes_xtime(uint8_t x)
{
    return static_cast<uint8_t>((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0u));
}

inline uint8_t aes_gmul(uint8_t a, uint8_t b)
{
    uint8_t p = 0;
    for (unsigned i = 0; i < 8; ++i) {
        if (b & 1u)
            p ^= a;
        a = aes_xtime(a);
        b >>= 1;
    }
    return p;
}

inline void load_bytes16(uint64_t lo, uint64_t hi, uint8_t b[16])
{
    for (unsigned i = 0; i < 8; ++i) {
        b[i] = static_cast<uint8_t>(lo >> (8 * i));
        b[8 + i] = static_cast<uint8_t>(hi >> (8 * i));
    }
}

inline void store_bytes16(const uint8_t b[16], uint64_t *lo, uint64_t *hi)
{
    uint64_t l = 0, h = 0;
    for (unsigned i = 0; i < 8; ++i) {
        l |= static_cast<uint64_t>(b[i]) << (8 * i);
        h |= static_cast<uint64_t>(b[8 + i]) << (8 * i);
    }
    *lo = l;
    *hi = h;
}

} // namespace

void xlt_vec_crypto(unsigned vec_op, uint64_t *dlo, uint64_t *dhi, uint64_t nlo, uint64_t nhi,
                    uint64_t mlo, uint64_t mhi)
{
    if (vec_op >= 10 && vec_op <= 13) {
        static constexpr uint8_t kSr[16] = {
            0, 5, 10, 15, 4, 9, 14, 3, 8, 13, 2, 7, 12, 1, 6, 11
        };
        static constexpr uint8_t kIsr[16] = {
            0, 13, 10, 7, 4, 1, 14, 11, 8, 5, 2, 15, 12, 9, 6, 3
        };
        uint8_t in[16], out[16];
        if (vec_op == 10) { /* AESE: SubBytes(ShiftRows(Vd ^ Vn)) */
            load_bytes16(*dlo ^ nlo, *dhi ^ nhi, in);
            for (unsigned i = 0; i < 16; ++i)
                out[i] = kAesSbox[in[kSr[i]]];
        } else if (vec_op == 11) { /* AESD: InvSubBytes(InvShiftRows(Vd ^ Vn)) */
            load_bytes16(*dlo ^ nlo, *dhi ^ nhi, in);
            for (unsigned i = 0; i < 16; ++i)
                out[i] = kAesInvSbox[in[kIsr[i]]];
        } else if (vec_op == 12) { /* AESMC: MixColumns(Vn) */
            load_bytes16(nlo, nhi, in);
            for (unsigned c = 0; c < 4; ++c) {
                const uint8_t s0 = in[4 * c + 0], s1 = in[4 * c + 1];
                const uint8_t s2 = in[4 * c + 2], s3 = in[4 * c + 3];
                const uint8_t x0 = aes_xtime(s0), x1 = aes_xtime(s1);
                const uint8_t x2 = aes_xtime(s2), x3 = aes_xtime(s3);
                out[4 * c + 0] = x0 ^ x1 ^ s1 ^ s2 ^ s3;
                out[4 * c + 1] = s0 ^ x1 ^ x2 ^ s2 ^ s3;
                out[4 * c + 2] = s0 ^ s1 ^ x2 ^ x3 ^ s3;
                out[4 * c + 3] = x0 ^ s0 ^ s1 ^ s2 ^ x3;
            }
        } else { /* AESIMC: InvMixColumns(Vn) */
            load_bytes16(nlo, nhi, in);
            for (unsigned c = 0; c < 4; ++c) {
                const uint8_t s0 = in[4 * c + 0], s1 = in[4 * c + 1];
                const uint8_t s2 = in[4 * c + 2], s3 = in[4 * c + 3];
                out[4 * c + 0] = aes_gmul(s0, 0x0e) ^ aes_gmul(s1, 0x0b) ^
                                 aes_gmul(s2, 0x0d) ^ aes_gmul(s3, 0x09);
                out[4 * c + 1] = aes_gmul(s0, 0x09) ^ aes_gmul(s1, 0x0e) ^
                                 aes_gmul(s2, 0x0b) ^ aes_gmul(s3, 0x0d);
                out[4 * c + 2] = aes_gmul(s0, 0x0d) ^ aes_gmul(s1, 0x09) ^
                                 aes_gmul(s2, 0x0e) ^ aes_gmul(s3, 0x0b);
                out[4 * c + 3] = aes_gmul(s0, 0x0b) ^ aes_gmul(s1, 0x0d) ^
                                 aes_gmul(s2, 0x09) ^ aes_gmul(s3, 0x0e);
            }
        }
        store_bytes16(out, dlo, dhi);
        return;
    }

    if (vec_op >= 14 && vec_op <= 17) {
        if (vec_op == 14 || vec_op == 15) {
            /* PMULL/PMULL2 8B -> 8H */
            const uint64_t av = vec_op == 14 ? nlo : nhi;
            const uint64_t bv = vec_op == 14 ? mlo : mhi;
            V d{};
            for (unsigned i = 0; i < 8; ++i) {
                const uint16_t a = static_cast<uint8_t>(av >> (8 * i));
                const uint8_t b = static_cast<uint8_t>(bv >> (8 * i));
                uint16_t r = 0;
                for (unsigned k = 0; k < 8; ++k) {
                    if ((b >> k) & 1u)
                        r ^= static_cast<uint16_t>(a << k);
                }
                put_lane(d, i, 2, r);
            }
            *dlo = d.lo;
            *dhi = d.hi;
        } else {
            /* PMULL/PMULL2 1D -> 1Q (64x64->128 carry-less multiply) */
            const uint64_t a = vec_op == 16 ? nlo : nhi;
            const uint64_t b = vec_op == 16 ? mlo : mhi;
            uint64_t rlo = 0, rhi = 0;
            for (unsigned k = 0; k < 64; ++k) {
                if ((b >> k) & 1ULL) {
                    rlo ^= (a << k);
                    if (k != 0)
                        rhi ^= (a >> (64 - k));
                }
            }
            *dlo = rlo;
            *dhi = rhi;
        }
        return;
    }

    uint32_t d[4], n[4], m[4];
    sha_words(*dlo, *dhi, d);
    sha_words(nlo, nhi, n);
    sha_words(mlo, mhi, m);

    switch (vec_op) {
    case 0: /* sha256su0 */
        d[0] += sha256_l0(d[1]);
        d[1] += sha256_l0(d[2]);
        d[2] += sha256_l0(d[3]);
        d[3] += sha256_l0(n[0]);
        break;
    case 1: /* sha256su1 */
        d[0] += sha256_l1(m[2]) + n[1];
        d[1] += sha256_l1(m[3]) + n[2];
        d[2] += sha256_l1(d[0]) + n[3];
        d[3] += sha256_l1(d[1]) + m[0];
        break;
    case 2: { /* sha256h */
        uint32_t a[4] = {d[0], d[1], d[2], d[3]};
        uint32_t e[4] = {n[0], n[1], n[2], n[3]};
        for (unsigned i = 0; i < 4; ++i) {
            uint32_t t = sha_cho(e[0], e[1], e[2]) + e[3] + sha256_s1(e[0]) + m[i];
            e[3] = e[2];
            e[2] = e[1];
            e[1] = e[0];
            e[0] = a[3] + t;
            t += sha_maj(a[0], a[1], a[2]) + sha256_s0(a[0]);
            a[3] = a[2];
            a[2] = a[1];
            a[1] = a[0];
            a[0] = t;
        }
        d[0] = a[0];
        d[1] = a[1];
        d[2] = a[2];
        d[3] = a[3];
        break;
    }
    case 3: { /* sha256h2 */
        uint32_t e[4] = {d[0], d[1], d[2], d[3]};
        for (unsigned i = 0; i < 4; ++i) {
            const uint32_t t = sha_cho(e[0], e[1], e[2]) + e[3] + sha256_s1(e[0]) + m[i];
            e[3] = e[2];
            e[2] = e[1];
            e[1] = e[0];
            e[0] = n[3 - i] + t;
        }
        d[0] = e[0];
        d[1] = e[1];
        d[2] = e[2];
        d[3] = e[3];
        break;
    }
    case 4: /* sha1c */
    case 5: /* sha1p */
    case 6: /* sha1m */
        sha1_3reg(vec_op, d, n, m);
        break;
    case 7: /* sha1h */
        d[0] = sha_ror32(m[0], 2);
        d[1] = 0;
        d[2] = 0;
        d[3] = 0;
        break;
    case 8: { /* sha1su0: Vd = Vd ^ (Vn<63:0>:Vd<127:64>) ^ Vm */
        const uint32_t d0 = d[0] ^ d[2] ^ m[0];
        const uint32_t d1 = d[1] ^ d[3] ^ m[1];
        const uint32_t d2 = d[2] ^ n[0] ^ m[2];
        const uint32_t d3 = d[3] ^ n[1] ^ m[3];
        d[0] = d0;
        d[1] = d1;
        d[2] = d2;
        d[3] = d3;
        break;
    }
    case 9: /* sha1su1 */
        d[0] = sha_rol32(d[0] ^ m[1], 1);
        d[1] = sha_rol32(d[1] ^ m[2], 1);
        d[2] = sha_rol32(d[2] ^ m[3], 1);
        d[3] = sha_rol32(d[3] ^ d[0], 1);
        break;
    default:
        break;
    }

    sha_store(d, dlo, dhi);
}
