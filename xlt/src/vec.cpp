// SPDX-License-Identifier: MIT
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
    unsigned char in[32], out[16] = {};
    std::memcpy(in, &alo, 8);
    std::memcpy(in + 8, &ahi, 8);
    std::memcpy(in + 16, &blo, 8);
    std::memcpy(in + 24, &bhi, 8);
    for (unsigned i = 0; i < width; ++i)
        out[i] = in[(off + i) & 31u];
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

void xlt_vec_mul(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                 uint64_t blo, uint64_t bhi, uint64_t oldlo, uint64_t oldhi, unsigned eb,
                 unsigned lanes)
{
    V a = get(alo, ahi), b = get(blo, bhi), old = get(oldlo, oldhi), d{};
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t x = lane(a, i, eb), y = lane(b, i, eb);
        uint64_t r = x * y;
        if (op == 1)
            r += lane(old, i, eb);
        else if (op == 2)
            r = lane(old, i, eb) - r;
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
    const bool sgn = op == 0 || op == 2 || op == 4;
    const bool acc = op >= 2;
    const bool sub = op >= 4;
    for (unsigned i = 0; i < lanes; ++i) {
        const unsigned si = src_off + i;
        const uint64_t ax = lane(a, si, src_eb), bx = lane(b, si, src_eb);
        uint64_t r = sgn ? (uint64_t)(sext(ax, src_eb) * sext(bx, src_eb))
                         : (uint64_t)(ax * bx);
        if (acc) {
            const unsigned di = dst_off + i;
            uint64_t o = lane(old, di, dst_eb);
            r = sub ? o - r : o + r;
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
    V a = get(alo, ahi), d = get(oldlo, oldhi);
    const uint64_t dm = lane_mask(dst_eb);
    for (unsigned i = 0; i < lanes; ++i) {
        const int64_t x = sext(lane(a, i, src_eb), src_eb);
        uint64_t v;
        if (op == 0)
            v = (uint64_t)x;
        else if (op == 1) {
            const int64_t lo = -(int64_t)(1ull << (dst_eb * 8 - 1));
            const int64_t hi = (int64_t)((1ull << (dst_eb * 8 - 1)) - 1);
            v = (uint64_t)(x < lo ? lo : x > hi ? hi : x);
        } else {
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
    V a = get(alo, ahi), b = get(blo, bhi), d = get(oldlo, oldhi);
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t x = lane(a, i, src_eb), y = lane(b, i, src_eb);
        uint64_t s = x + y;
        if (op == 1)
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
    V a = get(alo, ahi), old = get(oldlo, oldhi), d{};
    const unsigned dbits = dst_eb * 8, sbits = src_eb * 8;
    const uint64_t dm = lane_mask(dst_eb);
    for (unsigned i = 0; i < lanes; ++i) {
        const unsigned si = i;
        const unsigned di = dst_off + i;
        const int64_t sx = sext(lane(a, si, src_eb), src_eb);
        uint64_t x = lane(a, si, src_eb);
        uint64_t v = 0;
        if (op == 0)
            v = (x << shift) & dm;
        else if (op == 1)
            v = (x >> shift) & dm;
        else if (op == 2)
            v = (uint64_t)(sx >> shift) & dm;
        else if (op == 3)
            v = (x >> shift) & dm;
        else if (op == 4)
            v = ((x + (1ull << (shift - 1))) >> shift) & dm;
        else if (op == 5)
            v = (uint64_t)((sx + (1ll << (shift - 1))) >> shift) & dm;
        else if (op == 6)
            v = ((x + (1ull << (shift - 1))) >> shift) & dm;
        else if (op == 7)
            v = lane(old, di, dst_eb) + (uint64_t)((sx + (1ll << (shift - 1))) >> shift);
        else if (op == 8)
            v = lane(old, di, dst_eb) + (uint64_t)(sx >> shift);
        else if (op == 9)
            v = lane(old, di, dst_eb) + ((x >> shift) & dm);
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
        if (s >= 0) {
            v = static_cast<unsigned>(s) >= bits ? 0 : (x << s) & lane_mask(eb);
        } else if (op == 1) { /* sshl: arithmetic right shift, sign-fill on saturation */
            const unsigned n = static_cast<unsigned>(-s);
            if (n >= bits)
                v = (sx < 0) ? lane_mask(eb) : 0;
            else
                v = static_cast<uint64_t>(sx >> n) & lane_mask(eb);
        } else { /* ushl: logical right shift, zero on saturation */
            const unsigned n = static_cast<unsigned>(-s);
            v = n >= bits ? 0 : (x >> n) & lane_mask(eb);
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

/* ------------------------------------------------------------------ */
/* Armv8 crypto extensions: SHA-1 and SHA-256 state updates.
 *
 * The lane order follows the CRYPTO_STATE layout QEMU uses: lane 0 is the low
 * 32 bits of dlo, lane 1 the high 32 bits, lane 2 the low 32 bits of dhi, lane
 * 3 the high 32 bits.  The operations themselves are the architectural update
 * functions, kept instruction-for-instruction equal to the TCG helpers so that
 * a guest hashing under xlt and under TCG sees identical digests. */
namespace {

inline uint32_t sha_ror32(uint32_t x, unsigned r) { return (x >> r) | (x << (32 - r)); }
inline uint32_t sha_rol32(uint32_t x, unsigned r) { return (x << r) | (x >> (32 - r)); }
inline uint32_t sha_cho(uint32_t x, uint32_t y, uint32_t z) { return (x & (y ^ z)) ^ z; }
inline uint32_t sha_par(uint32_t x, uint32_t y, uint32_t z) { return x ^ y ^ z; }
inline uint32_t sha_maj(uint32_t x, uint32_t y, uint32_t z) { return (x & y) | ((x | y) & z); }
/* SHA-256: capital-sigma and small-sigma rotations (FIPS 180-4, 4.1.2). */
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

/* SHA1C/SHA1P/SHA1M share this four-round body; `fn` is the round function
 * applied to the (B, C, D) lanes. */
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

} // namespace

void xlt_vec_crypto(unsigned vec_op, uint64_t *dlo, uint64_t *dhi, uint64_t nlo, uint64_t nhi,
                    uint64_t mlo, uint64_t mhi)
{
    uint32_t d[4], n[4], m[4];
    sha_words(*dlo, *dhi, d);
    sha_words(nlo, nhi, n);
    sha_words(mlo, mhi, m);

    switch (vec_op) {
    case 0: /* sha256su0: folds w[i+1..i+4] into the low four words. */
        d[0] += sha256_l0(d[1]);
        d[1] += sha256_l0(d[2]);
        d[2] += sha256_l0(d[3]);
        d[3] += sha256_l0(n[0]);
        break;
    case 1: /* sha256su1: completes w[i+16..i+19] from the partial sums.  Lanes 2
             * and 3 fold in the already-updated lane 0/1, exactly as the TCG
             * helper does (that is what links the schedule forward). */
        d[0] += sha256_l1(m[2]) + n[1];
        d[1] += sha256_l1(m[3]) + n[2];
        d[2] += sha256_l1(d[0]) + n[3];
        d[3] += sha256_l1(d[1]) + m[0];
        break;
    case 2: { /* sha256h: d = A..D (in/out), n = E..H, m = four round words. */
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
    case 3: { /* sha256h2: d = E..H (in/out), n = the pre-round A..D. */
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
    case 7: /* sha1h: rotates word 0 right by two, clears the rest. */
        d[0] = sha_ror32(m[0], 2);
        d[1] = 0;
        d[2] = 0;
        d[3] = 0;
        break;
    case 8: { /* sha1su0 */
        const uint32_t d0 = d[0] ^ d[1] ^ m[0];
        const uint32_t d1 = n[0] ^ d[1] ^ m[1];
        d[0] = d0;
        d[1] = d1;
        break;
    }
    case 9: /* sha1su1: note that d[3] folds in the already-rotated d[0]. */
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
