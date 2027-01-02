/* SPDX-License-Identifier: MIT */
/* Freestanding IEEE-754 scalar math helpers for fp_monitor.o inside the KVM Ring-3 monitor. */
#include <stdint.h>
#include "hwmmu_abi.h"

static inline uint64_t d2u(double x) { uint64_t u; __builtin_memcpy(&u, &x, 8); return u; }
static inline double u2d(uint64_t u) { double x; __builtin_memcpy(&x, &u, 8); return x; }
static inline uint32_t f2u(float x) { uint32_t u; __builtin_memcpy(&u, &x, 4); return u; }
static inline float u2f(uint32_t u) { float x; __builtin_memcpy(&x, &u, 4); return x; }

void hwmmu_fpsr_or(uint32_t bits)
{
    if (bits == 0u) return;
    KvmVcpuCtrl *c = (KvmVcpuCtrl *)(uintptr_t)(HWMMU_VCPU_SHARED_VA + HWMMU_OFF_CTRL);
    c->cached_fpsr |= bits;
    c->dirty_sysreg_mask |= 131072u;
}

double sqrt(double x)
{
    double r;
    __asm__("sqrtsd %1, %0" : "=x"(r) : "x"(x));
    return r;
}

double nearbyint(double x)
{
    double r;
    __asm__("roundsd $0x0c, %1, %0" : "=x"(r) : "x"(x));
    return r;
}

double round(double x)
{
    uint64_t ux = d2u(x);
    uint64_t sign = ux & (1ULL << 63);
    double ax = u2d(ux & ~(1ULL << 63));
    if (!(ax < 4503599627370496.0))
        return x;
    double t;
    __asm__("roundsd $0x0b, %1, %0" : "=x"(t) : "x"(ax));
    if (ax - t >= 0.5)
        t += 1.0;
    return u2d(d2u(t) | sign);
}

double ldexp(double x, int exp)
{
    uint64_t ux = d2u(x);
    uint64_t e = (ux >> 52) & 0x7ffULL;
    if (e == 0x7ffULL || (ux << 1) == 0ULL)
        return x;
    while (exp > 512) {
        x *= 0x1p512;
        exp -= 512;
    }
    while (exp < -512) {
        x *= 0x1p-512;
        exp += 512;
    }
    if (exp > 0)
        x *= u2d((uint64_t)(1023 + exp) << 52);
    else if (exp < 0)
        x *= u2d((uint64_t)(1023 + exp) << 52);
    return x;
}

float ldexpf(float x, int exp)
{
    uint32_t ux = f2u(x);
    uint32_t e = (ux >> 23) & 0xffu;
    if (e == 0xffu || (ux << 1) == 0u)
        return x;
    while (exp > 64) {
        x *= 0x1p64f;
        exp -= 64;
    }
    while (exp < -64) {
        x *= 0x1p-64f;
        exp += 64;
    }
    if (exp != 0)
        x *= u2f((uint32_t)(127 + exp) << 23);
    return x;
}

float nextafterf(float x, float y)
{
    uint32_t ux = f2u(x);
    uint32_t uy = f2u(y);
    uint32_t ax = ux & 0x7fffffffu;
    uint32_t ay = uy & 0x7fffffffu;
    if (ax > 0x7f800000u || ay > 0x7f800000u)
        return x + y;
    if (ux == uy)
        return y;
    if (ax == 0u) {
        if (ay == 0u)
            return y;
        return u2f((uy & 0x80000000u) | 1u);
    }
    if (ax > ay || ((ux ^ uy) & 0x80000000u))
        ux--;
    else
        ux++;
    return u2f(ux);
}

double fmod(double x, double y)
{
    uint64_t uxi = d2u(x);
    uint64_t uyi = d2u(y);
    int ex = (int)((uxi >> 52) & 0x7ffULL);
    int ey = (int)((uyi >> 52) & 0x7ffULL);
    uint64_t sx = uxi >> 63;
    uint64_t i;

    if ((uyi << 1) == 0ULL || ex == 0x7ff || (ey == 0x7ff && (uyi << 12) != 0ULL))
        return (x * y) / (x * y);
    if ((uxi << 1) <= (uyi << 1)) {
        if ((uxi << 1) == (uyi << 1))
            return 0.0 * x;
        return x;
    }

    if (ex == 0) {
        for (i = uxi << 12; (i >> 63) == 0ULL; ex--, i <<= 1) {}
        uxi <<= -ex + 1;
    } else {
        uxi &= ~0ULL >> 12;
        uxi |= 1ULL << 52;
    }
    if (ey == 0) {
        for (i = uyi << 12; (i >> 63) == 0ULL; ey--, i <<= 1) {}
        uyi <<= -ey + 1;
    } else {
        uyi &= ~0ULL >> 12;
        uyi |= 1ULL << 52;
    }

    for (; ex > ey; ex--) {
        i = uxi - uyi;
        if ((i >> 63) == 0ULL) {
            if (i == 0ULL)
                return 0.0 * x;
            uxi = i;
        }
        uxi <<= 1;
    }
    i = uxi - uyi;
    if ((i >> 63) == 0ULL) {
        if (i == 0ULL)
            return 0.0 * x;
        uxi = i;
    }
    for (; (uxi >> 52) == 0ULL; uxi <<= 1, ex--) {}

    if (ex > 0) {
        uxi -= 1ULL << 52;
        uxi |= (uint64_t)ex << 52;
    } else {
        uxi >>= -ex + 1;
    }
    uxi |= sx << 63;
    return u2d(uxi);
}

/* Exact IEEE-754 single-precision FMA via double-precision product + error-free sum. */
float fmaf(float a, float b, float c)
{
    double ab = (double)a * (double)b;
    double dc = (double)c;
    double sum = ab + dc;
    uint64_t u = d2u(sum);
    if ((u >> 52 & 0x7ffULL) == 0x7ffULL)
        return (float)sum;
    double a2 = sum - ab;
    double b2 = sum - a2;
    double err = (dc - a2) + (ab - b2);
    /* Only round-to-odd when the 53-bit sum lands strictly halfway for float (bit 28). */
    if ((u & 0x1fffffffULL) == 0x10000000ULL && err != 0.0) {
        if ((err > 0.0) == (sum > 0.0))
            u |= 1ULL;
        else
            u -= 1ULL;
        sum = u2d(u);
    }
    return (float)sum;
}

static inline uint64_t mul64_hi_lo(uint64_t a, uint64_t b, uint64_t *lo)
{
    unsigned __int128 p = (unsigned __int128)a * (unsigned __int128)b;
    *lo = (uint64_t)p;
    return (uint64_t)(p >> 64);
}

static inline int clz64(uint64_t x)
{
    return x ? __builtin_clzll(x) : 64;
}

static inline uint32_t read_mxcsr(void)
{
    uint32_t m;
    __asm__ volatile("stmxcsr %0" : "=m"(m));
    return m;
}

/* Exact IEEE-754 double-precision FMA respecting current MXCSR rounding mode.
 * Computes exact 106-bit product a*b + 53-bit c with full sticky bit tracking. */
double fma(double a, double b, double c)
{
    uint64_t ua = d2u(a), ub = d2u(b), uc = d2u(c);
    uint64_t sa = ua >> 63, sb = ub >> 63, sc = uc >> 63;
    int ea = (int)((ua >> 52) & 0x7ffULL);
    int eb = (int)((ub >> 52) & 0x7ffULL);
    int ec = (int)((uc >> 52) & 0x7ffULL);
    uint64_t ma = ua & 0x000fffffffffffffULL;
    uint64_t mb = ub & 0x000fffffffffffffULL;
    uint64_t mc = uc & 0x000fffffffffffffULL;

    /* Special cases: NaN, Inf, zero. */
    if (ea == 0x7ff || eb == 0x7ff || ec == 0x7ff) {
        if (ea == 0x7ff && eb == 0 && mb == 0) return a * b + c;
        if (eb == 0x7ff && ea == 0 && ma == 0) return a * b + c;
        if ((ea == 0x7ff && ma != 0) || (eb == 0x7ff && mb != 0) || (ec == 0x7ff && mc != 0))
            return (a * b) + c;
        return (a * b) + c;
    }
    if ((ea == 0 && ma == 0) || (eb == 0 && mb == 0))
        return (a * b) + c;
    if (ec == 0 && mc == 0)
        return a * b;

    /* Normalize significands so bit 52 is the leading 1. */
    if (ea == 0) {
        int lz = clz64(ma) - 11;
        ma <<= lz;
        ea = 1 - lz;
    } else {
        ma |= (1ULL << 52);
    }
    if (eb == 0) {
        int lz = clz64(mb) - 11;
        mb <<= lz;
        eb = 1 - lz;
    } else {
        mb |= (1ULL << 52);
    }
    if (ec == 0) {
        int lz = clz64(mc) - 11;
        mc <<= lz;
        ec = 1 - lz;
    } else {
        mc |= (1ULL << 52);
    }

    uint64_t sp = sa ^ sb;
    /* Exact 106-bit product in (ph, pl) with implicit binary point at bit 104:
     * shift so bit 126 is the top possible bit (ma, mb have bit 52 set -> product
     * has bit 104 or 105 set; shift left by 10 to align bit 104 at bit 114,
     * i.e. ph bit 50). Actually easier: shift ma << 10, mb << 11 so leading 1s
     * are at bit 62 and 63 -> product leading 1 is at bit 124 or 125. */
    uint64_t plo, phi;
    phi = mul64_hi_lo(ma << 10, mb << 11, &plo);
    int ep = ea + eb - 1023;
    /* Normalize product so bit 62 of phi is the leading 1 (value in [1, 2)). */
    if (phi & (1ULL << 62)) {
        ep += 1;
    } else {
        phi = (phi << 1) | (plo >> 63);
        plo <<= 1;
    }
    /* Now (phi, plo) has leading 1 at bit 126 (phi bit 62), exact value * 2^(ep - 62).
     * Align mc similarly: leading 1 at bit 62 of ch, cl = 0. */
    uint64_t ch = mc << 10;
    uint64_t cl = 0ULL;

    /* Ensure (xh, xl) >= (yh, yl) in magnitude. */
    uint64_t xh = phi, xl = plo, sx = sp;
    int ex = ep;
    uint64_t yh = ch, yl = cl, sy = sc;
    int ey = ec;
    int swap = 0;
    if (ey > ex) swap = 1;
    else if (ey == ex && (yh > xh || (yh == xh && yl > xl))) swap = 1;
    if (swap) {
        uint64_t th = xh, tl = xl, ts = sx; int te = ex;
        xh = yh; xl = yl; sx = sy; ex = ey;
        yh = th; yl = tl; sy = ts; ey = te;
    }

    int diff = ex - ey;
    uint64_t sticky = 0ULL;
    if (diff >= 128) {
        sticky = (yh | yl) ? 1ULL : 0ULL;
        yh = 0ULL; yl = 0ULL;
    } else if (diff >= 64) {
        int sh = diff - 64;
        if (sh == 0) {
            sticky = yl ? 1ULL : 0ULL;
            yl = yh;
            yh = 0ULL;
        } else {
            sticky = (yl | (yh << (64 - sh))) ? 1ULL : 0ULL;
            yl = yh >> sh;
            yh = 0ULL;
        }
    } else if (diff > 0) {
        sticky = (yl << (64 - diff)) ? 1ULL : 0ULL;
        yl = (yl >> diff) | (yh << (64 - diff));
        yh >>= diff;
    }

    uint64_t rh, rl;
    if (sx == sy) {
        unsigned __int128 rx = (((unsigned __int128)xh << 64) | xl) +
                               (((unsigned __int128)yh << 64) | yl);
        rh = (uint64_t)(rx >> 64);
        rl = (uint64_t)rx;
        if (rh & (1ULL << 63)) {
            sticky |= (rl & 1ULL);
            rl = (rl >> 1) | (rh << 63);
            rh >>= 1;
            ex += 1;
        }
    } else {
        /* Exact cancellation: if sticky != 0, we borrowed 1 bit from yl. */
        unsigned __int128 rx = (((unsigned __int128)xh << 64) | xl) -
                               (((unsigned __int128)yh << 64) | yl) -
                               (unsigned __int128)(sticky ? 1ULL : 0ULL);
        rh = (uint64_t)(rx >> 64);
        rl = (uint64_t)rx;
        if (rh == 0ULL && rl == 0ULL && !sticky) {
            uint32_t rm = (read_mxcsr() >> 13) & 3u;
            return rm == 1u ? -0.0 : 0.0; /* round toward -inf yields -0.0 */
        }
        if (rh == 0ULL) {
            rh = rl;
            rl = 0ULL;
            ex -= 64;
        }
        int lz = clz64(rh) - 1;
        if (lz > 0) {
            rh = (rh << lz) | (rl >> (64 - lz));
            rl <<= lz;
            ex -= lz;
        }
        /* Re-inject sticky at bit 0 if non-zero (for accurate rounding below bit 52). */
    }

    /* Fold low bits + rl into sticky bit at bit 0 of rh; leading 1 is at bit 62 of rh.
     * Target mantissa has 53 bits -> bits 62..10 of rh; round bit = bit 9, sticky = bits 8..0 | rl | sticky. */
    uint32_t rm = (read_mxcsr() >> 13) & 3u; /* 0=RN, 1=RD(-inf), 2=RU(+inf), 3=RZ */
    if (ex <= 0) {
        /* Subnormal or underflow result. */
        int sh = 1 - ex;
        if (sh >= 64) {
            sticky |= (rh | rl) ? 1ULL : 0ULL;
            rh = 0ULL;
            rl = 0ULL;
        } else {
            sticky |= (rl | (rh << (64 - sh))) ? 1ULL : 0ULL;
            rh >>= sh;
            rl = 0ULL;
        }
        ex = 0;
    } else {
        sticky |= rl ? 1ULL : 0ULL;
    }

    uint64_t mant = rh >> 10; /* 53 bits if normal (bit 52=1), or shifted right if subnormal */
    uint64_t round_bit = (rh >> 9) & 1ULL;
    uint64_t st = ((rh & 0x1ffULL) | sticky) ? 1ULL : 0ULL;
    int inc = 0;
    if (round_bit || st) {
        if (rm == 0u) inc = round_bit && (st || (mant & 1ULL));
        else if (rm == 1u) inc = (sx != 0);
        else if (rm == 2u) inc = (sx == 0);
        /* rm == 3 (RZ): inc = 0 */
    }
    mant += (uint64_t)inc;
    if (ex == 0) {
        if (mant & (1ULL << 52))
            ex = 1;
    } else if (mant & (1ULL << 53)) {
        mant >>= 1;
        ex += 1;
    }
    if (ex >= 0x7ff) {
        /* Overflow: Inf or max finite depending on rounding mode and sign. */
        if (rm == 3u || (rm == 1u && sx == 0) || (rm == 2u && sx != 0))
            return u2d((sx << 63) | 0x7fefffffffffffffULL);
        return u2d((sx << 63) | 0x7ff0000000000000ULL);
    }
    if (ex == 0)
        return u2d((sx << 63) | (mant & 0x000fffffffffffffULL));
    return u2d((sx << 63) | ((uint64_t)ex << 52) | (mant & 0x000fffffffffffffULL));
}
