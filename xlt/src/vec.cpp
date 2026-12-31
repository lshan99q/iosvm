// SPDX-License-Identifier: MIT
#include "vec.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>

#include <cstring>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#define XLT_HAS_X86_SIMD 1
#endif

namespace {
struct V {
    uint64_t lo;
    uint64_t hi;
};
static inline __attribute__((always_inline)) V get(uint64_t lo, uint64_t hi) { return {lo, hi}; }
static inline __attribute__((always_inline)) uint64_t lane_mask(unsigned eb)
{
    return eb == 8 ? ~0ull : ((1ull << (eb * 8)) - 1ull);
}
static inline __attribute__((always_inline)) uint64_t lane(V v, unsigned idx, unsigned eb)
{
    if (idx < 8 / eb)
        return (v.lo >> (idx * eb * 8)) & lane_mask(eb);
    return (v.hi >> ((idx - 8 / eb) * eb * 8)) & lane_mask(eb);
}
static inline __attribute__((always_inline)) void put_lane(V &v, unsigned idx, unsigned eb, uint64_t x)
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
static inline __attribute__((always_inline)) int64_t sext(uint64_t x, unsigned eb)
{
    const unsigned bits = eb * 8;
    if (bits == 64)
        return static_cast<int64_t>(x);
    const uint64_t m = 1ull << (bits - 1);
    return static_cast<int64_t>((x ^ m) - m);
}

#ifdef XLT_HAS_X86_SIMD
static inline bool cpu_has_ssse3()
{
    static const bool ok = __builtin_cpu_supports("ssse3");
    return ok;
}
static inline bool cpu_has_sse42()
{
    static const bool ok = __builtin_cpu_supports("sse4.2");
    return ok;
}
static inline bool cpu_has_aes()
{
    static const bool ok = __builtin_cpu_supports("aes");
    return ok;
}
static inline bool cpu_has_pclmul()
{
    static const bool ok = __builtin_cpu_supports("pclmul");
    return ok;
}
static inline __attribute__((always_inline)) __m128i load_m128(uint64_t lo, uint64_t hi)
{
    return _mm_set_epi64x(static_cast<long long>(hi), static_cast<long long>(lo));
}
static inline __attribute__((always_inline)) void store_m128(__m128i v, uint64_t *lo, uint64_t *hi)
{
    *lo = static_cast<uint64_t>(_mm_cvtsi128_si64(v));
    *hi = static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_srli_si128(v, 8)));
}

__attribute__((target("ssse3,sse4.1,sse4.2")))
static void vec_cmp_sse42(int op, uint64_t *dlo, uint64_t *dhi, uint64_t alo, uint64_t ahi,
                          uint64_t blo, uint64_t bhi, unsigned eb, int zero)
{
    const __m128i a = load_m128(alo, ahi);
    const __m128i z = _mm_setzero_si128();
    const __m128i b = zero ? z : load_m128(blo, bhi);
    const __m128i ones = _mm_set1_epi32(-1);
    __m128i r = z;
#define XLT_CMP_EQ(x, y) (eb == 1 ? _mm_cmpeq_epi8((x), (y)) : eb == 2 ? _mm_cmpeq_epi16((x), (y)) : eb == 4 ? _mm_cmpeq_epi32((x), (y)) : _mm_cmpeq_epi64((x), (y)))
#define XLT_CMP_GT(x, y) (eb == 1 ? _mm_cmpgt_epi8((x), (y)) : eb == 2 ? _mm_cmpgt_epi16((x), (y)) : eb == 4 ? _mm_cmpgt_epi32((x), (y)) : _mm_cmpgt_epi64((x), (y)))
    switch (op) {
    case 0: r = XLT_CMP_EQ(a, b); break;
    case 1: r = _mm_xor_si128(XLT_CMP_GT(b, a), ones); break;
    case 2: r = XLT_CMP_GT(a, b); break;
    case 3: {
        const __m128i s = eb == 1 ? _mm_set1_epi8(static_cast<char>(0x80u))
                        : eb == 2 ? _mm_set1_epi16(static_cast<short>(0x8000u))
                        : eb == 4 ? _mm_set1_epi32(static_cast<int>(0x80000000u))
                                  : _mm_set1_epi64x(static_cast<long long>(0x8000000000000000ULL));
        r = XLT_CMP_GT(_mm_xor_si128(a, s), _mm_xor_si128(b, s));
        break;
    }
    case 4: {
        const __m128i s = eb == 1 ? _mm_set1_epi8(static_cast<char>(0x80u))
                        : eb == 2 ? _mm_set1_epi16(static_cast<short>(0x8000u))
                        : eb == 4 ? _mm_set1_epi32(static_cast<int>(0x80000000u))
                                  : _mm_set1_epi64x(static_cast<long long>(0x8000000000000000ULL));
        r = _mm_xor_si128(XLT_CMP_GT(_mm_xor_si128(b, s), _mm_xor_si128(a, s)), ones);
        break;
    }
    case 5: r = _mm_xor_si128(XLT_CMP_EQ(_mm_and_si128(a, b), z), ones); break;
    case 6: r = _mm_xor_si128(XLT_CMP_GT(a, z), ones); break;
    case 7: r = XLT_CMP_GT(z, a); break;
    default: r = z; break;
    }
#undef XLT_CMP_EQ
#undef XLT_CMP_GT
    store_m128(r, dlo, dhi);
}

__attribute__((target("ssse3")))
static void vec_rev_ssse3(int op, unsigned eb, unsigned width, uint64_t alo, uint64_t ahi,
                          uint64_t *dlo, uint64_t *dhi)
{
    struct RevMasks {
        alignas(16) uint8_t m[3][3][2][16];
        RevMasks()
        {
            for (unsigned o = 0; o < 3; ++o) {
                const unsigned group = o == 0 ? 2u : o == 1 ? 4u : 8u;
                for (unsigned ei = 0; ei < 3; ++ei) {
                    const unsigned ebytes = 1u << ei;
                    const unsigned per_group = ebytes <= group ? group / ebytes : 1u;
                    for (unsigned wi = 0; wi < 2; ++wi) {
                        const unsigned w = wi == 0 ? 8u : 16u;
                        uint8_t *dst = m[o][ei][wi];
                        std::memset(dst, 0x80, 16);
                        const unsigned lanes = w / ebytes;
                        for (unsigned e = 0; e < lanes; ++e) {
                            const unsigned d = (e / per_group) * group +
                                               (per_group - 1u - e % per_group) * ebytes;
                            for (unsigned k = 0; k < ebytes; ++k)
                                dst[d + k] = static_cast<uint8_t>(e * ebytes + k);
                        }
                    }
                }
            }
        }
    };
    static const RevMasks masks;
    const unsigned oi = op == 0 ? 0u : op == 1 ? 1u : 2u;
    const unsigned ei = eb == 1 ? 0u : eb == 2 ? 1u : 2u;
    const unsigned wi = width == 8 ? 0u : 1u;
    const __m128i shuf = _mm_load_si128(reinterpret_cast<const __m128i *>(masks.m[oi][ei][wi]));
    const __m128i res = _mm_shuffle_epi8(load_m128(alo, ahi), shuf);
    store_m128(res, dlo, dhi);
}

__attribute__((target("ssse3,sse4.1")))
static void vec_reduce_sse41(int op, unsigned eb, unsigned lanes, uint64_t alo, uint64_t ahi,
                             uint64_t *dlo, uint64_t *dhi)
{
    __m128i a = load_m128(alo, ahi);
    const unsigned bytes = eb * lanes;
    if (op == 0 || op == 6) { /* addv / uaddlv */
        const unsigned dw = (op == 6) ? eb * 2 : eb;
        const uint64_t mask = dw == 8 ? ~0ull : ((1ull << (dw * 8)) - 1ull);
        if (eb == 1) {
            if (bytes == 8)
                a = _mm_cvtsi64_si128(static_cast<long long>(alo));
            const __m128i s = _mm_sad_epu8(a, _mm_setzero_si128());
            const uint64_t lo = static_cast<uint64_t>(_mm_cvtsi128_si64(s));
            const uint64_t hi = static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_srli_si128(s, 8)));
            *dlo = (lo + hi) & mask;
            *dhi = 0;
            return;
        }
        if (op == 0) {
            if (eb == 2) {
                if (bytes == 16) a = _mm_add_epi16(a, _mm_srli_si128(a, 8));
                a = _mm_add_epi16(a, _mm_srli_si128(a, 4));
                a = _mm_add_epi16(a, _mm_srli_si128(a, 2));
                *dlo = static_cast<uint64_t>(_mm_cvtsi128_si32(a)) & 0xffffull;
                *dhi = 0;
                return;
            }
            if (eb == 4) {
                if (bytes == 16) a = _mm_add_epi32(a, _mm_srli_si128(a, 8));
                a = _mm_add_epi32(a, _mm_srli_si128(a, 4));
                *dlo = static_cast<uint64_t>(static_cast<uint32_t>(_mm_cvtsi128_si32(a)));
                *dhi = 0;
                return;
            }
        }
    }
    if (op >= 1 && op <= 4 && (bytes == 8 || bytes == 16) && (eb == 1 || eb == 2 || eb == 4)) {
#define XLT_REDUCE_COMB(x, y) \
    (op == 1 ? (eb == 1 ? _mm_max_epi8((x), (y)) : eb == 2 ? _mm_max_epi16((x), (y)) : _mm_max_epi32((x), (y))) : \
     op == 2 ? (eb == 1 ? _mm_max_epu8((x), (y)) : eb == 2 ? _mm_max_epu16((x), (y)) : _mm_max_epu32((x), (y))) : \
     op == 3 ? (eb == 1 ? _mm_min_epi8((x), (y)) : eb == 2 ? _mm_min_epi16((x), (y)) : _mm_min_epi32((x), (y))) : \
               (eb == 1 ? _mm_min_epu8((x), (y)) : eb == 2 ? _mm_min_epu16((x), (y)) : _mm_min_epu32((x), (y))))
        if (bytes == 16) a = XLT_REDUCE_COMB(a, _mm_srli_si128(a, 8));
        a = XLT_REDUCE_COMB(a, _mm_srli_si128(a, 4));
        if (eb <= 2) a = XLT_REDUCE_COMB(a, _mm_srli_si128(a, 2));
        if (eb == 1) a = XLT_REDUCE_COMB(a, _mm_srli_si128(a, 1));
#undef XLT_REDUCE_COMB
        *dlo = static_cast<uint64_t>(_mm_cvtsi128_si32(a)) & lane_mask(eb);
        *dhi = 0;
        return;
    }
    V v = get(alo, ahi);
    const bool widen = op >= 5;
    const unsigned dw = widen ? eb * 2 : eb;
    const uint64_t mask = dw == 8 ? ~0ull : ((1ull << (dw * 8)) - 1ull);
    uint64_t acc = 0;
    if (op == 5 || op == 6) {
        const bool sgn = op == 5;
        for (unsigned i = 0; i < lanes; ++i) {
            const uint64_t x = lane(v, i, eb);
            acc += sgn ? static_cast<uint64_t>(sext(x, eb)) : x;
        }
    } else {
        for (unsigned i = 0; i < lanes; ++i)
            acc += lane(v, i, eb);
    }
    *dlo = acc & mask;
    *dhi = 0;
}

__attribute__((target("aes")))
static void vec_aes_hw(unsigned vec_op, uint64_t *dlo, uint64_t *dhi, uint64_t nlo, uint64_t nhi)
{
    const __m128i z = _mm_setzero_si128();
    const __m128i n = load_m128(nlo, nhi);
    __m128i r;
    if (vec_op == 10) {
        const __m128i d = load_m128(*dlo, *dhi);
        r = _mm_aesenclast_si128(_mm_xor_si128(d, n), z);
    } else if (vec_op == 11) {
        const __m128i d = load_m128(*dlo, *dhi);
        r = _mm_aesdeclast_si128(_mm_xor_si128(d, n), z);
    } else if (vec_op == 12) {
        r = _mm_aesenc_si128(_mm_aesdeclast_si128(n, z), z);
    } else {
        r = _mm_aesimc_si128(n);
    }
    store_m128(r, dlo, dhi);
}

__attribute__((target("pclmul")))
static void clmul64_hw(uint64_t a, uint64_t b, uint64_t *lo, uint64_t *hi)
{
    const __m128i r = _mm_clmulepi64_si128(_mm_cvtsi64_si128(static_cast<long long>(a)),
                                           _mm_cvtsi64_si128(static_cast<long long>(b)), 0x00);
    store_m128(r, lo, hi);
}
#endif /* XLT_HAS_X86_SIMD */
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
#ifdef XLT_HAS_X86_SIMD
    const __m128i a = load_m128(alo, ahi);
    const __m128i b = load_m128(blo, bhi);
    __m128i r;
    if (op == 0) {
        switch (eb) {
        case 1: r = _mm_add_epi8(a, b); break;
        case 2: r = _mm_add_epi16(a, b); break;
        case 4: r = _mm_add_epi32(a, b); break;
        default: r = _mm_add_epi64(a, b); break;
        }
    } else {
        switch (eb) {
        case 1: r = _mm_sub_epi8(a, b); break;
        case 2: r = _mm_sub_epi16(a, b); break;
        case 4: r = _mm_sub_epi32(a, b); break;
        default: r = _mm_sub_epi64(a, b); break;
        }
    }
    store_m128(r, dlo, dhi);
#else
    V a = get(alo, ahi), b = get(blo, bhi), d{};
    const unsigned lanes = 16 / eb;
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t x = lane(a, i, eb), y = lane(b, i, eb);
        put_lane(d, i, eb, op == 0 ? x + y : x - y);
    }
    *dlo = d.lo;
    *dhi = d.hi;
#endif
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
#ifdef XLT_HAS_X86_SIMD
    if (cpu_has_sse42()) {
        vec_cmp_sse42(op, dlo, dhi, alo, ahi, blo, bhi, eb, zero);
        return;
    }
#endif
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
    if (width == 8) {
        const unsigned o = off & 15u;
        if (o == 0) {
            *dlo = alo;
        } else if (o < 8) {
            const unsigned s = o * 8;
            *dlo = (alo >> s) | (blo << (64 - s));
        } else if (o == 8) {
            *dlo = blo;
        } else {
            const unsigned s = (o - 8) * 8;
            *dlo = (blo >> s) | (alo << (64 - s));
        }
        *dhi = 0;
        return;
    }
    if (width == 16) {
        const unsigned o = off & 31u;
        if (o == 0) {
            *dlo = alo;
            *dhi = ahi;
        } else if (o < 8) {
            const unsigned s = o * 8;
            *dlo = (alo >> s) | (ahi << (64 - s));
            *dhi = (ahi >> s) | (blo << (64 - s));
        } else if (o == 8) {
            *dlo = ahi;
            *dhi = blo;
        } else if (o < 16) {
            const unsigned s = (o - 8) * 8;
            *dlo = (ahi >> s) | (blo << (64 - s));
            *dhi = (blo >> s) | (bhi << (64 - s));
        } else if (o == 16) {
            *dlo = blo;
            *dhi = bhi;
        } else if (o < 24) {
            const unsigned s = (o - 16) * 8;
            *dlo = (blo >> s) | (bhi << (64 - s));
            *dhi = (bhi >> s) | (alo << (64 - s));
        } else if (o == 24) {
            *dlo = bhi;
            *dhi = alo;
        } else {
            const unsigned s = (o - 24) * 8;
            *dlo = (bhi >> s) | (alo << (64 - s));
            *dhi = (alo >> s) | (ahi << (64 - s));
        }
        return;
    }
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
                 unsigned lanes, int elem)
{
    V a = get(alo, ahi), b = get(blo, bhi), old = get(oldlo, oldhi), d{};
    if (op == 7 || op == 8) {
        /* SDOT (7) / UDOT (8): 32-bit accumulator lanes, 4 x 8-bit products per lane. */
        const bool is_signed = (op == 7);
        for (unsigned i = 0; i < lanes; ++i) {
            const unsigned b_grp = elem >= 0 ? static_cast<unsigned>(elem) : i;
            uint32_t acc = static_cast<uint32_t>(lane(old, i, 4));
            for (unsigned k = 0; k < 4; ++k) {
                const uint64_t av = lane(a, i * 4u + k, 1);
                const uint64_t bv = lane(b, b_grp * 4u + k, 1);
                if (is_signed) {
                    const int32_t prod =
                        static_cast<int32_t>(static_cast<int8_t>(av)) *
                        static_cast<int32_t>(static_cast<int8_t>(bv));
                    acc = static_cast<uint32_t>(acc + static_cast<uint32_t>(prod));
                } else {
                    const uint32_t prod =
                        static_cast<uint32_t>(static_cast<uint8_t>(av)) *
                        static_cast<uint32_t>(static_cast<uint8_t>(bv));
                    acc += prod;
                }
            }
            put_lane(d, i, 4, acc);
        }
        *dlo = d.lo;
        *dhi = d.hi;
        return;
    }
    if (op >= 3 && op <= 6) {
        /* SQDMULH (3), SQRDMULH (4), SQRDMLAH (5), SQRDMLSH (6). */
        const unsigned esize = eb * 8u;
        const __int128 hi_lim = (static_cast<__int128>(1) << (esize - 1u)) - 1;
        const __int128 lo_lim = -(static_cast<__int128>(1) << (esize - 1u));
        const __int128 round_bias = static_cast<__int128>(1) << (esize - 1u);
        auto floor_shr = [](__int128 v, unsigned sh) -> __int128 {
            if (v >= 0)
                return v >> sh;
            const __int128 m = (static_cast<__int128>(1) << sh) - 1;
            return -(((-v) + m) >> sh);
        };
        for (unsigned i = 0; i < lanes; ++i) {
            const __int128 x = sext(lane(a, i, eb), eb);
            const __int128 y =
                sext(elem >= 0 ? lane(b, static_cast<unsigned>(elem), eb) : lane(b, i, eb), eb);
            __int128 val = x * y * 2;
            if (op == 4) {
                val += round_bias;
            } else if (op == 5) {
                const __int128 acc = sext(lane(old, i, eb), eb);
                val = (acc << esize) + val + round_bias;
            } else if (op == 6) {
                const __int128 acc = sext(lane(old, i, eb), eb);
                val = (acc << esize) - val + round_bias;
            }
            __int128 res = floor_shr(val, esize);
            if (res > hi_lim)
                res = hi_lim;
            else if (res < lo_lim)
                res = lo_lim;
            put_lane(d, i, eb, static_cast<uint64_t>(static_cast<int64_t>(res)));
        }
        *dlo = d.lo;
        *dhi = d.hi;
        return;
    }
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t x = lane(a, i, eb);
        const uint64_t y = elem >= 0 ? lane(b, (unsigned)elem, eb) : lane(b, i, eb);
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
                      unsigned src_off, int elem)
{
    static const bool vec_fast_d4 = []() -> bool {
        const char *v = std::getenv("XLT_VEC_FAST_D4");
        return v == nullptr || v[0] == '\0' || std::strcmp(v, "0") != 0;
    }();
#ifdef XLT_HAS_X86_SIMD
    if (vec_fast_d4 && op <= 5 && dst_off == 0 && dst_eb == src_eb * 2u &&
        (src_off == 0 || src_off == lanes)) {
        const bool sgn = (op == 0 || op == 2 || op == 4);
        const bool acc = (op >= 2);
        const bool sub = (op >= 4);
        const uint64_t a64 = (src_off == 0) ? alo : ahi;
        const uint64_t b64 = (src_off == 0) ? blo : bhi;
        const uint64_t bx = elem >= 0 ? lane(get(blo, bhi), static_cast<unsigned>(elem), src_eb) : 0;
        if (src_eb == 1u && lanes == 8u) {
            const __m128i zero = _mm_setzero_si128();
            __m128i va = _mm_cvtsi64_si128(static_cast<long long>(a64));
            __m128i vb = elem >= 0 ? _mm_set1_epi8(static_cast<char>(bx))
                                   : _mm_cvtsi64_si128(static_cast<long long>(b64));
            if (sgn) {
                va = _mm_srai_epi16(_mm_unpacklo_epi8(zero, va), 8);
                vb = _mm_srai_epi16(_mm_unpacklo_epi8(zero, vb), 8);
            } else {
                va = _mm_unpacklo_epi8(va, zero);
                vb = _mm_unpacklo_epi8(vb, zero);
            }
            __m128i prod = _mm_mullo_epi16(va, vb);
            if (acc) {
                const __m128i o = load_m128(oldlo, oldhi);
                prod = sub ? _mm_sub_epi16(o, prod) : _mm_add_epi16(o, prod);
            }
            store_m128(prod, dlo, dhi);
            return;
        }
        if (src_eb == 2u && lanes == 4u) {
            const __m128i va = _mm_cvtsi64_si128(static_cast<long long>(a64));
            const __m128i vb = elem >= 0 ? _mm_set1_epi16(static_cast<short>(bx))
                                         : _mm_cvtsi64_si128(static_cast<long long>(b64));
            const __m128i lo = _mm_mullo_epi16(va, vb);
            const __m128i hi = sgn ? _mm_mulhi_epi16(va, vb) : _mm_mulhi_epu16(va, vb);
            __m128i prod = _mm_unpacklo_epi16(lo, hi);
            if (acc) {
                const __m128i o = load_m128(oldlo, oldhi);
                prod = sub ? _mm_sub_epi32(o, prod) : _mm_add_epi32(o, prod);
            }
            store_m128(prod, dlo, dhi);
            return;
        }
        if (src_eb == 4u && lanes == 2u) {
            const uint32_t a0 = static_cast<uint32_t>(a64);
            const uint32_t a1 = static_cast<uint32_t>(a64 >> 32);
            const uint32_t b0 = elem >= 0 ? static_cast<uint32_t>(bx) : static_cast<uint32_t>(b64);
            const uint32_t b1 =
                elem >= 0 ? static_cast<uint32_t>(bx) : static_cast<uint32_t>(b64 >> 32);
            uint64_t r0 = sgn ? static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(a0)) *
                                                      static_cast<int64_t>(static_cast<int32_t>(b0)))
                              : (static_cast<uint64_t>(a0) * static_cast<uint64_t>(b0));
            uint64_t r1 = sgn ? static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(a1)) *
                                                      static_cast<int64_t>(static_cast<int32_t>(b1)))
                              : (static_cast<uint64_t>(a1) * static_cast<uint64_t>(b1));
            if (acc) {
                r0 = sub ? (oldlo - r0) : (oldlo + r0);
                r1 = sub ? (oldhi - r1) : (oldhi + r1);
            }
            *dlo = r0;
            *dhi = r1;
            return;
        }
    }
#endif
    V a = get(alo, ahi), b = get(blo, bhi), old = get(oldlo, oldhi), d{};
    for (unsigned i = 0; i < lanes; ++i) {
        const unsigned si = src_off + i;
        const unsigned di = dst_off + i;
        const uint64_t ax = lane(a, si, src_eb);
        const uint64_t bx = elem >= 0 ? lane(b, (unsigned)elem, src_eb) : lane(b, si, src_eb);
        uint64_t r = 0;
        if (op <= 5) {
            const bool sgn = op == 0 || op == 2 || op == 4;
            const bool acc = op >= 2;
            const bool sub = op >= 4;
            r = sgn ? (uint64_t)(sext(ax, src_eb) * sext(bx, src_eb))
                    : (uint64_t)(ax * bx);
            if (acc) {
                uint64_t o = lane(old, di, dst_eb);
                r = sub ? o - r : o + r;
            }
        } else if (op <= 8) {
            /* 6=SQDMULL, 7=SQDMLAL, 8=SQDMLSL (single signed saturation to dst_eb). */
            const __int128 prod =
                (__int128)2 * (__int128)sext(ax, src_eb) * (__int128)sext(bx, src_eb);
            __int128 val = prod;
            if (op == 7)
                val = (__int128)sext(lane(old, di, dst_eb), dst_eb) + prod;
            else if (op == 8)
                val = (__int128)sext(lane(old, di, dst_eb), dst_eb) - prod;
            const __int128 hi = ((__int128)1 << (dst_eb * 8 - 1)) - 1;
            const __int128 lo = -hi - 1;
            if (val > hi)
                val = hi;
            else if (val < lo)
                val = lo;
            r = (uint64_t)(int64_t)val;
        } else {
            /* 9=SABDL, 10=UABDL, 11=SABAL, 12=UABAL. */
            const bool sgn = (op == 9 || op == 11);
            const bool acc = (op == 11 || op == 12);
            if (sgn) {
                const int64_t diff = sext(ax, src_eb) - sext(bx, src_eb);
                r = diff < 0 ? (uint64_t)(-diff) : (uint64_t)diff;
            } else {
                r = ax >= bx ? (ax - bx) : (bx - ax);
            }
            if (acc)
                r += lane(old, di, dst_eb);
        }
        put_lane(d, di, dst_eb, r);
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
    static const bool vec_fast_d4 = []() -> bool {
        const char *v = std::getenv("XLT_VEC_FAST_D4");
        return v == nullptr || v[0] == '\0' || std::strcmp(v, "0") != 0;
    }();
#ifdef XLT_HAS_X86_SIMD
    if (vec_fast_d4 && dst_off == 0 && dst_eb == src_eb * 2u &&
        (src_off == 0 || src_off == lanes) && shift < dst_eb * 8u) {
        const uint64_t a64 = (src_off == 0) ? alo : ahi;
        const bool sgn = (op == 0);
        if (src_eb == 1u && lanes == 8u) {
            const __m128i zero = _mm_setzero_si128();
            __m128i va = _mm_cvtsi64_si128(static_cast<long long>(a64));
            va = sgn ? _mm_srai_epi16(_mm_unpacklo_epi8(zero, va), 8)
                     : _mm_unpacklo_epi8(va, zero);
            va = _mm_slli_epi16(va, static_cast<int>(shift));
            store_m128(va, dlo, dhi);
            return;
        }
        if (src_eb == 2u && lanes == 4u) {
            const __m128i zero = _mm_setzero_si128();
            __m128i va = _mm_cvtsi64_si128(static_cast<long long>(a64));
            va = sgn ? _mm_srai_epi32(_mm_unpacklo_epi16(zero, va), 16)
                     : _mm_unpacklo_epi16(va, zero);
            va = _mm_slli_epi32(va, static_cast<int>(shift));
            store_m128(va, dlo, dhi);
            return;
        }
        if (src_eb == 4u && lanes == 2u) {
            const uint32_t a0 = static_cast<uint32_t>(a64);
            const uint32_t a1 = static_cast<uint32_t>(a64 >> 32);
            const uint64_t r0 =
                (sgn ? static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(a0)))
                     : static_cast<uint64_t>(a0))
                << shift;
            const uint64_t r1 =
                (sgn ? static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(a1)))
                     : static_cast<uint64_t>(a1))
                << shift;
            *dlo = r0;
            *dhi = r1;
            return;
        }
    }
#endif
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
    V a = get(alo, ahi), d = dst_off != 0 ? get(oldlo, oldhi) : V{};
    const uint64_t dm = lane_mask(dst_eb);
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t raw = lane(a, i, src_eb);
        const int64_t x = sext(raw, src_eb);
        uint64_t v;
        if (op == 0) {
            v = raw;   /* XTN: plain truncation */
        } else if (op == 1) {
            const int64_t lo = -(int64_t)(1ull << (dst_eb * 8 - 1));
            const int64_t hi = (int64_t)((1ull << (dst_eb * 8 - 1)) - 1);
            v = (uint64_t)(x < lo ? lo : x > hi ? hi : x);
        } else if (op == 2) {
            const int64_t lo = 0;
            const int64_t hi = (int64_t)((1ull << (dst_eb * 8)) - 1);
            v = (uint64_t)(x < lo ? lo : x > hi ? hi : x);
        } else {
            /* UQXTN: the source is read as unsigned and saturates to the
             * unsigned destination range. */
            const uint64_t hi = (dst_eb * 8 >= 64) ? ~0ull : ((1ull << (dst_eb * 8)) - 1);
            v = raw > hi ? hi : raw;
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
    V a = get(alo, ahi), b = get(blo, bhi), d = dst_off != 0 ? get(oldlo, oldhi) : V{};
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
#ifdef XLT_HAS_X86_SIMD
    const unsigned out_bytes = lanes * dst_eb;
    if (dst_off == 0 && dst_eb == src_eb && (out_bytes == 8 || out_bytes == 16)) {
        const __m128i a = load_m128(alo, ahi);
        const auto finish = [&](__m128i r) {
            if (out_bytes == 16) {
                store_m128(r, dlo, dhi);
            } else {
                *dlo = static_cast<uint64_t>(_mm_cvtsi128_si64(r));
                *dhi = 0;
            }
        };
        const auto do_shl = [&]() -> __m128i {
            if (dst_eb == 8)
                return shift >= 64 ? _mm_setzero_si128() : _mm_slli_epi64(a, static_cast<int>(shift));
            if (dst_eb == 4)
                return shift >= 32 ? _mm_setzero_si128() : _mm_slli_epi32(a, static_cast<int>(shift));
            if (dst_eb == 2)
                return shift >= 16 ? _mm_setzero_si128() : _mm_slli_epi16(a, static_cast<int>(shift));
            if (shift >= 8)
                return _mm_setzero_si128();
            const __m128i m = _mm_set1_epi8(static_cast<char>(0xffu << shift));
            return _mm_and_si128(_mm_slli_epi16(a, static_cast<int>(shift)), m);
        };
        const auto do_ushr = [&]() -> __m128i {
            if (dst_eb == 8)
                return shift >= 64 ? _mm_setzero_si128() : _mm_srli_epi64(a, static_cast<int>(shift));
            if (dst_eb == 4)
                return shift >= 32 ? _mm_setzero_si128() : _mm_srli_epi32(a, static_cast<int>(shift));
            if (dst_eb == 2)
                return shift >= 16 ? _mm_setzero_si128() : _mm_srli_epi16(a, static_cast<int>(shift));
            if (shift >= 8)
                return _mm_setzero_si128();
            const __m128i m = _mm_set1_epi8(static_cast<char>(0xffu >> shift));
            return _mm_and_si128(_mm_srli_epi16(a, static_cast<int>(shift)), m);
        };
        const auto do_sshr = [&]() -> __m128i {
            if (dst_eb == 8) {
                const int64_t s0 = static_cast<int64_t>(alo);
                const int64_t s1 = static_cast<int64_t>(ahi);
                const uint64_t r0 = shift >= 64 ? (s0 < 0 ? ~0ull : 0ull) : static_cast<uint64_t>(s0 >> shift);
                const uint64_t r1 = shift >= 64 ? (s1 < 0 ? ~0ull : 0ull) : static_cast<uint64_t>(s1 >> shift);
                return load_m128(r0, r1);
            }
            if (dst_eb == 4)
                return _mm_srai_epi32(a, static_cast<int>(shift >= 32 ? 31 : shift));
            if (dst_eb == 2)
                return _mm_srai_epi16(a, static_cast<int>(shift >= 16 ? 15 : shift));
            const int sh = static_cast<int>(shift >= 8 ? 7 : shift);
            const __m128i z = _mm_setzero_si128();
            const __m128i lo16 = _mm_srai_epi16(_mm_unpacklo_epi8(z, a), 8 + sh);
            const __m128i hi16 = _mm_srai_epi16(_mm_unpackhi_epi8(z, a), 8 + sh);
            return _mm_packs_epi16(lo16, hi16);
        };
        if (op == 0) { finish(do_shl()); return; }
        if (op == 1) { finish(do_ushr()); return; }
        if (op == 2) { finish(do_sshr()); return; }
        if (op == 8 || op == 9) {
            const __m128i sh = (op == 8) ? do_sshr() : do_ushr();
            const __m128i ov = load_m128(oldlo, oldhi);
            __m128i r;
            switch (dst_eb) {
            case 1: r = _mm_add_epi8(ov, sh); break;
            case 2: r = _mm_add_epi16(ov, sh); break;
            case 4: r = _mm_add_epi32(ov, sh); break;
            default: r = _mm_add_epi64(ov, sh); break;
            }
            finish(r);
            return;
        }
        if (op == 10 && shift < dst_eb * 8) {
            const __m128i ov = load_m128(oldlo, oldhi);
            const uint64_t lmask = (1ull << shift) - 1ull;
            __m128i m;
            switch (dst_eb) {
            case 1: m = _mm_set1_epi8(static_cast<char>(lmask)); break;
            case 2: m = _mm_set1_epi16(static_cast<short>(lmask)); break;
            case 4: m = _mm_set1_epi32(static_cast<int>(lmask)); break;
            default: m = _mm_set1_epi64x(static_cast<long long>(lmask)); break;
            }
            finish(_mm_or_si128(_mm_and_si128(ov, m), do_shl()));
            return;
        }
        if (op == 11) {
            const __m128i ov = load_m128(oldlo, oldhi);
            const unsigned db = dst_eb * 8;
            const uint64_t lmask = db > shift ? ((1ull << (db - shift)) - 1ull) : 0ull;
            __m128i m;
            switch (dst_eb) {
            case 1: m = _mm_set1_epi8(static_cast<char>(lmask)); break;
            case 2: m = _mm_set1_epi16(static_cast<short>(lmask)); break;
            case 4: m = _mm_set1_epi32(static_cast<int>(lmask)); break;
            default: m = _mm_set1_epi64x(static_cast<long long>(lmask)); break;
            }
            finish(_mm_or_si128(_mm_andnot_si128(m, ov), _mm_and_si128(do_ushr(), m)));
            return;
        }
    }
    /* Fast paths for narrowing unsigned shift right (op == 3: shrn/shrn2) and widening
     * shift left (op == 0 with dst_eb == 2*src_eb: shll/ushll). */
    if (op == 3 && src_eb == dst_eb * 2u && out_bytes == 8u) {
        const __m128i a = load_m128(alo, ahi);
        uint64_t res = 0;
        if (dst_eb == 1u) {
            const __m128i s = shift >= 16u ? _mm_setzero_si128()
                                           : _mm_and_si128(_mm_srli_epi16(a, static_cast<int>(shift)), _mm_set1_epi16(0x00ff));
            res = static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_packus_epi16(s, s)));
        } else if (dst_eb == 2u) {
            const __m128i s = shift >= 32u ? _mm_setzero_si128()
                                           : _mm_srli_epi32(a, static_cast<int>(shift));
            const __m128i shuf = _mm_shufflelo_epi16(_mm_shufflehi_epi16(s, 0x08), 0x08);
            const uint64_t l0 = static_cast<uint64_t>(static_cast<uint32_t>(_mm_cvtsi128_si32(shuf)));
            const uint64_t l1 = static_cast<uint64_t>(static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_srli_si128(shuf, 8))));
            res = l0 | (l1 << 32);
        } else if (dst_eb == 4u) {
            const uint32_t r0 = shift >= 64u ? 0u : static_cast<uint32_t>(alo >> shift);
            const uint32_t r1 = shift >= 64u ? 0u : static_cast<uint32_t>(ahi >> shift);
            res = static_cast<uint64_t>(r0) | (static_cast<uint64_t>(r1) << 32);
        }
        if (dst_off == 0) {
            *dlo = res;
            *dhi = 0;
        } else {
            *dlo = oldlo;
            *dhi = res;
        }
        return;
    }
    if (op == 0 && dst_off == 0 && dst_eb == src_eb * 2u && out_bytes == 16u) {
        const __m128i a = load_m128(alo, ahi);
        const __m128i z = _mm_setzero_si128();
        __m128i r;
        if (dst_eb == 2u) {
            const __m128i w = _mm_unpacklo_epi8(a, z);
            r = shift >= 16u ? z : _mm_slli_epi16(w, static_cast<int>(shift));
        } else if (dst_eb == 4u) {
            const __m128i w = _mm_unpacklo_epi16(a, z);
            r = shift >= 32u ? z : _mm_slli_epi32(w, static_cast<int>(shift));
        } else {
            const __m128i w = _mm_unpacklo_epi32(a, z);
            r = shift >= 64u ? z : _mm_slli_epi64(w, static_cast<int>(shift));
        }
        store_m128(r, dlo, dhi);
        return;
    }
    if (dst_off == 0 && lanes == 1u && (op == 0 || op == 1 || op == 2)) {
        const uint64_t dm = lane_mask(dst_eb);
        const uint64_t x = alo & lane_mask(src_eb);
        uint64_t v = 0;
        if (op == 0) v = (x << shift) & dm;
        else if (op == 1) v = (shift >= 64u ? 0ull : (x >> shift)) & dm;
        else {
            const int64_t sx = sext(x, src_eb);
            v = (shift >= 64u ? (sx < 0 ? ~0ull : 0ull) : static_cast<uint64_t>(sx >> shift)) & dm;
        }
        *dlo = v;
        *dhi = 0;
        return;
    }
#endif
    /* Narrowing *2 forms (dst_off != 0: shrn2/rshrn2/sqshrn2/uqshrn2/sqrshrn2/uqrshrn2)
     * write only the upper 64 bits and MUST preserve the lower 64 bits of Vd. */
    V a = get(alo, ahi), old = get(oldlo, oldhi), d = dst_off != 0 ? old : V{};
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
            v = (shift >= 64 ? 0ull : (x >> shift)) & dm;
        else if (op == 2)
            v = (shift >= 64 ? (sx < 0 ? ~0ull : 0ull) : static_cast<uint64_t>(sx >> shift)) & dm;
        else if (op == 3)
            v = (shift >= 64 ? 0ull : (x >> shift)) & dm;
        else if (op == 4) {
            const unsigned __int128 ux = static_cast<unsigned __int128>(x) +
                                         (static_cast<unsigned __int128>(1) << (shift - 1));
            v = static_cast<uint64_t>(ux >> shift) & dm;
        } else if (op == 5) {
            const __int128 rx = static_cast<__int128>(sx) +
                                (static_cast<__int128>(1) << (shift - 1));
            v = static_cast<uint64_t>(rx >> shift) & dm;
        } else if (op == 6) {
            const unsigned __int128 ux = static_cast<unsigned __int128>(x) +
                                         (static_cast<unsigned __int128>(1) << (shift - 1));
            v = static_cast<uint64_t>(ux >> shift) & dm;
        } else if (op == 7) {
            const __int128 rx = static_cast<__int128>(sx) +
                                (static_cast<__int128>(1) << (shift - 1));
            v = lane(old, di, dst_eb) + static_cast<uint64_t>(rx >> shift);
        } else if (op == 8)
            v = lane(old, di, dst_eb) +
                (shift >= 64 ? (sx < 0 ? ~0ull : 0ull) : static_cast<uint64_t>(sx >> shift));
        else if (op == 9)
            v = lane(old, di, dst_eb) + ((shift >= 64 ? 0ull : (x >> shift)) & dm);
        else if (op == 10) /* sli: keep the low shift bits of the destination */
            v = (lane(old, di, dst_eb) & ((1ull << shift) - 1ull)) | ((x << shift) & dm);
        else if (op >= 12 && op <= 15) { /* sqshrn/uqshrn/sqrshrn/uqrshrn */
            const bool unsigned_sat = op == 13 || op == 15;
            const bool rounding = op >= 14;
            if (unsigned_sat) {
                unsigned __int128 y = static_cast<unsigned __int128>(x);
                if (rounding && shift > 0)
                    y += static_cast<unsigned __int128>(1) << (shift - 1);
                y >>= shift;
                v = y > dm ? dm : static_cast<uint64_t>(y);
            } else {
                __int128 z = static_cast<__int128>(sx);
                if (rounding && shift > 0)
                    z += static_cast<__int128>(1) << (shift - 1);
                z >>= shift;
                const __int128 lo = -(static_cast<__int128>(1) << (dbits - 1));
                const __int128 hi = (static_cast<__int128>(1) << (dbits - 1)) - 1;
                v = static_cast<uint64_t>(z < lo ? lo : z > hi ? hi : z) & dm;
            }
        } else if (op == 16) { /* ursra: unsigned rounding shift right & accumulate */
            const unsigned __int128 ux =
                static_cast<unsigned __int128>(x) +
                (shift > 0 ? (static_cast<unsigned __int128>(1) << (shift - 1)) : 0);
            v = (lane(old, di, dst_eb) + static_cast<uint64_t>(ux >> shift)) & dm;
        } else if (op == 17 || op == 18) { /* sqshrun / sqrshrun: signed -> unsigned sat narrow */
            __int128 z = static_cast<__int128>(sx);
            if (op == 18 && shift > 0)
                z += static_cast<__int128>(1) << (shift - 1);
            z >>= shift;
            v = z < 0 ? 0 : (static_cast<unsigned __int128>(z) > dm ? dm : static_cast<uint64_t>(z));
        } else if (op == 19) { /* sqshl (imm): signed saturating left shift */
            const __int128 z = static_cast<__int128>(sx) << shift;
            const __int128 lo = -(static_cast<__int128>(1) << (dbits - 1));
            const __int128 hi = (static_cast<__int128>(1) << (dbits - 1)) - 1;
            v = static_cast<uint64_t>(z < lo ? lo : z > hi ? hi : z) & dm;
        } else if (op == 20) { /* uqshl (imm): unsigned saturating left shift */
            const unsigned __int128 z = static_cast<unsigned __int128>(x) << shift;
            v = z > dm ? dm : static_cast<uint64_t>(z);
        } else if (op == 21) { /* sqshlu (imm): signed -> unsigned saturating left shift */
            if (sx < 0) {
                v = 0;
            } else {
                const unsigned __int128 z = static_cast<unsigned __int128>(sx) << shift;
                v = z > dm ? dm : static_cast<uint64_t>(z);
            }
        } else { /* sri: keep the top shift bits of the destination, insert src >> shift */
            const uint64_t low = dbits > shift ? ((1ull << (dbits - shift)) - 1ull) : 0ull;
            const uint64_t shifted = shift >= 64 ? 0ull : (x >> shift);
            v = (lane(old, di, dst_eb) & ~low) | (shifted & low);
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
    const uint64_t dm = lane_mask(eb);
    const bool sgn = (op & 1) != 0; /* 1=sshl, 3=srshl, 5=sqshl, 7=sqrshl */
    const bool rnd = op == 2 || op == 3 || op == 6 || op == 7;
    const bool sat = op >= 4;
    const __int128 slo = -(static_cast<__int128>(1) << (bits - 1));
    const __int128 shi = (static_cast<__int128>(1) << (bits - 1)) - 1;
    for (unsigned i = 0; i < lanes; ++i) {
        /* The shift amount is the signed low byte of each element. */
        const int s = static_cast<int>(static_cast<int8_t>(lane(b, i, eb) & 0xffu));
        const uint64_t x = lane(a, i, eb);
        const int64_t sx = sext(x, eb);
        uint64_t v = 0;
        if (s >= 0) {
            const unsigned sh = static_cast<unsigned>(s);
            if (!sat) {
                v = sh >= bits ? 0 : (x << sh) & dm;
            } else if (sgn) {
                if (sx == 0) {
                    v = 0;
                } else if (sh >= bits) {
                    v = static_cast<uint64_t>(sx < 0 ? slo : shi) & dm;
                } else {
                    const __int128 z = static_cast<__int128>(sx) << sh;
                    v = static_cast<uint64_t>(z < slo ? slo : z > shi ? shi : z) & dm;
                }
            } else {
                if (x == 0) {
                    v = 0;
                } else if (sh >= bits) {
                    v = dm;
                } else {
                    const unsigned __int128 z = static_cast<unsigned __int128>(x) << sh;
                    v = z > dm ? dm : static_cast<uint64_t>(z);
                }
            }
        } else {
            const unsigned n = static_cast<unsigned>(-s);
            if (sgn) {
                if (rnd) {
                    if (n >= bits) {
                        v = 0;
                    } else {
                        const __int128 z =
                            (static_cast<__int128>(sx) + (static_cast<__int128>(1) << (n - 1))) >>
                            n;
                        v = static_cast<uint64_t>(z) & dm;
                    }
                } else {
                    v = (n >= bits ? (sx < 0 ? dm : 0) : static_cast<uint64_t>(sx >> n)) & dm;
                }
            } else {
                if (rnd) {
                    if (n > bits) {
                        v = 0;
                    } else if (n == bits) {
                        v = (x >> (bits - 1)) & 1ull;
                    } else {
                        const unsigned __int128 z =
                            (static_cast<unsigned __int128>(x) +
                             (static_cast<unsigned __int128>(1) << (n - 1))) >>
                            n;
                        v = static_cast<uint64_t>(z) & dm;
                    }
                } else {
                    v = n >= bits ? 0 : (x >> n) & dm;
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
    const unsigned bits = eb * 8;
    for (unsigned i = 0; i < lanes; ++i) {
        uint64_t v = 0;
        if (op <= 3) {
            const bool sgn = op == 0 || op == 2;
            const bool sub = op >= 2;
            if (sgn) {
                const __int128 x = static_cast<__int128>(sext(lane(a, i, eb), eb));
                const __int128 y = static_cast<__int128>(sext(lane(b, i, eb), eb));
                const __int128 lo = -(static_cast<__int128>(1) << (bits - 1));
                const __int128 hi = (static_cast<__int128>(1) << (bits - 1)) - 1;
                const __int128 z = sub ? x - y : x + y;
                v = static_cast<uint64_t>(z < lo ? lo : z > hi ? hi : z);
            } else {
                const uint64_t x = lane(a, i, eb), y = lane(b, i, eb);
                const uint64_t hi = lane_mask(eb);
                if (sub)
                    v = x > y ? x - y : 0;
                else
                    v = (x > hi - y) ? hi : x + y;
            }
        } else {
            /* 4=SHADD, 5=UHADD, 6=SRHADD, 7=URHADD, 8=SHSUB, 9=UHSUB (eb <= 4). */
            const bool sgn = (op & 1) == 0;
            const bool rnd = (op == 6 || op == 7);
            const bool sub = (op >= 8);
            const int64_t x = sgn ? sext(lane(a, i, eb), eb) : static_cast<int64_t>(lane(a, i, eb));
            const int64_t y = sgn ? sext(lane(b, i, eb), eb) : static_cast<int64_t>(lane(b, i, eb));
            const int64_t z = (sub ? (x - y) : (x + y)) + (rnd ? 1 : 0);
            const int64_t q = z >= 0 ? (z >> 1) : -(((-z) + 1) >> 1);
            v = static_cast<uint64_t>(q);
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
#ifdef XLT_HAS_X86_SIMD
    if (cpu_has_ssse3() && (width == 8 || width == 16) && (eb == 1 || eb == 2 || eb == 4)) {
        vec_rev_ssse3(op, eb, width, alo, ahi, dlo, dhi);
        return;
    }
#endif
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
#ifdef XLT_HAS_X86_SIMD
    if (cpu_has_sse42() && (eb == 1 || eb == 2 || eb == 4) && (eb * lanes == 8 || eb * lanes == 16)) {
        vec_reduce_sse41(op, eb, lanes, alo, ahi, dlo, dhi);
        return;
    }
#endif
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
    static const bool vec_fast_d4 = []() -> bool {
        const char *v = std::getenv("XLT_VEC_FAST_D4");
        return v == nullptr || v[0] == '\0' || std::strcmp(v, "0") != 0;
    }();
    if (vec_fast_d4 && !replicate && laneidx < 0) {
        const unsigned bytes = lanes * eb;
        if (s == 1u && bytes <= 16u) {
            for (unsigned r = 0; r < count; ++r) {
                uint8_t *dst = regs + r * 16u;
                std::memcpy(dst, mem + r * bytes, bytes);
                if (bytes < 16u)
                    std::memset(dst + bytes, 0, 16u - bytes);
            }
            return;
        }
        if ((s == 2u || s == 3u || s == 4u) && count == s && bytes <= 16u &&
            (eb == 1u || eb == 2u || eb == 4u || eb == 8u)) {
            for (unsigned r = 0; r < count; ++r) {
                if (bytes < 16u)
                    std::memset(regs + r * 16u + bytes, 0, 16u - bytes);
            }
            if (eb == 1u) {
                for (unsigned i = 0; i < lanes; ++i) {
                    const uint8_t *m = mem + i * s;
                    for (unsigned r = 0; r < count; ++r)
                        regs[r * 16u + i] = m[r];
                }
                return;
            }
            if (eb == 2u) {
                for (unsigned i = 0; i < lanes; ++i) {
                    const uint8_t *m = mem + i * s * 2u;
                    for (unsigned r = 0; r < count; ++r)
                        std::memcpy(regs + r * 16u + i * 2u, m + r * 2u, 2u);
                }
                return;
            }
            if (eb == 4u) {
                for (unsigned i = 0; i < lanes; ++i) {
                    const uint8_t *m = mem + i * s * 4u;
                    for (unsigned r = 0; r < count; ++r)
                        std::memcpy(regs + r * 16u + i * 4u, m + r * 4u, 4u);
                }
                return;
            }
            for (unsigned i = 0; i < lanes; ++i) {
                const uint8_t *m = mem + i * s * 8u;
                for (unsigned r = 0; r < count; ++r)
                    std::memcpy(regs + r * 16u + i * 8u, m + r * 8u, 8u);
            }
            return;
        }
    }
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
    static const bool vec_fast_d4 = []() -> bool {
        const char *v = std::getenv("XLT_VEC_FAST_D4");
        return v == nullptr || v[0] == '\0' || std::strcmp(v, "0") != 0;
    }();
    if (vec_fast_d4 && laneidx < 0) {
        const unsigned bytes = lanes * eb;
        if (s == 1u && bytes <= 16u) {
            for (unsigned r = 0; r < count; ++r)
                std::memcpy(mem + r * bytes, regs + r * 16u, bytes);
            return;
        }
        if ((s == 2u || s == 3u || s == 4u) && count == s && bytes <= 16u &&
            (eb == 1u || eb == 2u || eb == 4u || eb == 8u)) {
            if (eb == 1u) {
                for (unsigned i = 0; i < lanes; ++i) {
                    uint8_t *m = mem + i * s;
                    for (unsigned r = 0; r < count; ++r)
                        m[r] = regs[r * 16u + i];
                }
                return;
            }
            if (eb == 2u) {
                for (unsigned i = 0; i < lanes; ++i) {
                    uint8_t *m = mem + i * s * 2u;
                    for (unsigned r = 0; r < count; ++r)
                        std::memcpy(m + r * 2u, regs + r * 16u + i * 2u, 2u);
                }
                return;
            }
            if (eb == 4u) {
                for (unsigned i = 0; i < lanes; ++i) {
                    uint8_t *m = mem + i * s * 4u;
                    for (unsigned r = 0; r < count; ++r)
                        std::memcpy(m + r * 4u, regs + r * 16u + i * 4u, 4u);
                }
                return;
            }
            for (unsigned i = 0; i < lanes; ++i) {
                uint8_t *m = mem + i * s * 8u;
                for (unsigned r = 0; r < count; ++r)
                    std::memcpy(m + r * 8u, regs + r * 16u + i * 8u, 8u);
            }
            return;
        }
    }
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
        if (sgn) {
            int64_t sa, sb;
            const uint64_t sign = 1ull << (bits - 1);
            sa = static_cast<int64_t>((a ^ sign) - sign);
            sb = static_cast<int64_t>((b ^ sign) - sign);
            v = (want_max ? (sa >= sb) : (sa <= sb)) ? a : b;
        } else {
            /* Unsigned comparison must not go through int64_t: bits < 64
               are zero-extended so the sign bit is clear, but a 64-bit
               operand with bit 63 set would compare negative. */
            v = (want_max ? (a >= b) : (a <= b)) ? a : b;
        }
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
inline uint64_t sha_ror64(uint64_t x, unsigned r) { return (x >> r) | (x << (64 - r)); }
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

/* Armv8 crypto extensions: AES round helpers.  The 16-byte state is the vector
 * register in byte order; byte i of the state maps to register byte i, which is
 * the layout QEMU's crypto_aese/aesd/aesmc/aesimc helpers use on little-endian
 * hosts (AES_SH/AES_ISH below are the ShiftRows permutations). */
const uint8_t aes_sbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

const uint8_t aes_isbox[256] = {
    0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e, 0x81, 0xf3, 0xd7, 0xfb,
    0x7c, 0xe3, 0x39, 0x82, 0x9b, 0x2f, 0xff, 0x87, 0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb,
    0x54, 0x7b, 0x94, 0x32, 0xa6, 0xc2, 0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e,
    0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76, 0x5b, 0xa2, 0x49, 0x6d, 0x8b, 0xd1, 0x25,
    0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xd4, 0xa4, 0x5c, 0xcc, 0x5d, 0x65, 0xb6, 0x92,
    0x6c, 0x70, 0x48, 0x50, 0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d, 0x84,
    0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05, 0xb8, 0xb3, 0x45, 0x06,
    0xd0, 0x2c, 0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02, 0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b,
    0x3a, 0x91, 0x11, 0x41, 0x4f, 0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73,
    0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85, 0xe2, 0xf9, 0x37, 0xe8, 0x1c, 0x75, 0xdf, 0x6e,
    0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89, 0x6f, 0xb7, 0x62, 0x0e, 0xaa, 0x18, 0xbe, 0x1b,
    0xfc, 0x56, 0x3e, 0x4b, 0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd, 0x5a, 0xf4,
    0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xec, 0x5f,
    0x60, 0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d, 0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef,
    0xa0, 0xe0, 0x3b, 0x4d, 0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61,
    0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6, 0x26, 0xe1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0c, 0x7d,
};

inline uint8_t aes_xtime(uint8_t x)
{
    return static_cast<uint8_t>((x << 1) ^ ((x >> 7) != 0 ? 0x1b : 0));
}

inline uint8_t aes_mul(uint8_t a, uint8_t b)
{
    uint8_t r = 0;
    while (b != 0) {
        if ((b & 1u) != 0)
            r = static_cast<uint8_t>(r ^ a);
        a = aes_xtime(a);
        b = static_cast<uint8_t>(b >> 1);
    }
    return r;
}

inline void aes_sb_sr(const uint8_t st[16], uint8_t out[16], bool inverse)
{
    for (unsigned i = 0; i < 16; ++i) {
        const unsigned src = inverse ? ((i * 13u) & 15u) : ((i * 5u) & 15u);
        out[i] = inverse ? aes_isbox[st[src]] : aes_sbox[st[src]];
    }
}

inline void aes_mc(const uint8_t st[16], uint8_t out[16], bool inverse)
{
    for (unsigned c = 0; c < 4; ++c) {
        const uint8_t *a = st + 4 * c;
        uint8_t *b = out + 4 * c;
        if (!inverse) {
            b[0] = static_cast<uint8_t>(aes_xtime(a[0]) ^ (aes_xtime(a[1]) ^ a[1]) ^ a[2] ^ a[3]);
            b[1] = static_cast<uint8_t>(a[0] ^ aes_xtime(a[1]) ^ (aes_xtime(a[2]) ^ a[2]) ^ a[3]);
            b[2] = static_cast<uint8_t>(a[0] ^ a[1] ^ aes_xtime(a[2]) ^ (aes_xtime(a[3]) ^ a[3]));
            b[3] = static_cast<uint8_t>((aes_xtime(a[0]) ^ a[0]) ^ a[1] ^ a[2] ^ aes_xtime(a[3]));
        } else {
            b[0] = static_cast<uint8_t>(aes_mul(a[0], 0x0e) ^ aes_mul(a[1], 0x0b) ^
                                        aes_mul(a[2], 0x0d) ^ aes_mul(a[3], 0x09));
            b[1] = static_cast<uint8_t>(aes_mul(a[0], 0x09) ^ aes_mul(a[1], 0x0e) ^
                                        aes_mul(a[2], 0x0b) ^ aes_mul(a[3], 0x0d));
            b[2] = static_cast<uint8_t>(aes_mul(a[0], 0x0d) ^ aes_mul(a[1], 0x09) ^
                                        aes_mul(a[2], 0x0e) ^ aes_mul(a[3], 0x0b));
            b[3] = static_cast<uint8_t>(aes_mul(a[0], 0x0b) ^ aes_mul(a[1], 0x0d) ^
                                        aes_mul(a[2], 0x09) ^ aes_mul(a[3], 0x0e));
        }
    }
}

} // namespace

/* Carry-less multiply of two 64-bit polynomials, LSB-first (the Arm PMULL
 * convention, identical to x86 PCLMULQDQ). */
static inline void clmul64(uint64_t a, uint64_t b, uint64_t *lo, uint64_t *hi)
{
    uint64_t rl = 0, rh = 0;
    for (unsigned i = 0; i < 64; ++i) {
        if (((b >> i) & 1u) == 0)
            continue;
        rl ^= a << i;
        rh ^= (i == 0) ? 0 : (a >> (64 - i));
    }
    *lo = rl;
    *hi = rh;
}

void xlt_vec_pmull(unsigned op, unsigned width, uint64_t nlo, uint64_t nhi, uint64_t mlo,
                   uint64_t mhi, uint64_t *rlo, uint64_t *rhi)
{
    if (width == 8) {
        uint64_t lo = 0, hi = 0;
#ifdef XLT_HAS_X86_SIMD
        if (cpu_has_pclmul()) {
            clmul64_hw(op ? nhi : nlo, op ? mhi : mlo, &lo, &hi);
            *rlo = lo;
            *rhi = hi;
            return;
        }
#endif
        clmul64(op ? nhi : nlo, op ? mhi : mlo, &lo, &hi);
        *rlo = lo;
        *rhi = hi;
        return;
    }
    /* .8b form: eight independent 8x8 -> 16 products, result in 8 halfwords. */
    uint8_t a[8], b[8], out[16];
    std::memcpy(a, op ? reinterpret_cast<const uint8_t *>(&nhi)
                      : reinterpret_cast<const uint8_t *>(&nlo), 8);
    std::memcpy(b, op ? reinterpret_cast<const uint8_t *>(&mhi)
                      : reinterpret_cast<const uint8_t *>(&mlo), 8);
    for (unsigned lane = 0; lane < 8; ++lane) {
        uint16_t r = 0;
        for (unsigned i = 0; i < 8; ++i) {
            if (((b[lane] >> i) & 1u) != 0)
                r ^= static_cast<uint16_t>(a[lane]) << i;
        }
        out[2 * lane] = static_cast<uint8_t>(r);
        out[2 * lane + 1] = static_cast<uint8_t>(r >> 8);
    }
    std::memcpy(rlo, out, 8);
    std::memcpy(rhi, out + 8, 8);
}

/* SHA-512 logical functions and rotations (FIPS 180-4), same shapes as QEMU's
 * crypto_helper.c cho512/maj512/S0_512/S1_512/s0_512/s1_512. */
inline uint64_t sha512_cho(uint64_t x, uint64_t y, uint64_t z) { return (x & (y ^ z)) ^ z; }
inline uint64_t sha512_maj(uint64_t x, uint64_t y, uint64_t z) { return (x & y) | ((x | y) & z); }
inline uint64_t sha512_S0(uint64_t x)
{
    return sha_ror64(x, 28) ^ sha_ror64(x, 34) ^ sha_ror64(x, 39);
}
inline uint64_t sha512_S1(uint64_t x)
{
    return sha_ror64(x, 14) ^ sha_ror64(x, 18) ^ sha_ror64(x, 41);
}
inline uint64_t sha512_s0(uint64_t x) { return sha_ror64(x, 1) ^ sha_ror64(x, 8) ^ (x >> 7); }
inline uint64_t sha512_s1(uint64_t x) { return sha_ror64(x, 19) ^ sha_ror64(x, 61) ^ (x >> 6); }

void xlt_vec_crypto(unsigned vec_op, uint64_t *dlo, uint64_t *dhi, uint64_t nlo, uint64_t nhi,
                    uint64_t mlo, uint64_t mhi)
{
    /* Fast paths BEFORE sha_words() unpacking: AES-NI (10..13), SHA-512/RAX1 (14..18),
     * and register-only unrolled SHA-256 (0..3). */
    if (vec_op >= 10u && vec_op <= 13u) {
#ifdef XLT_HAS_X86_SIMD
        if (cpu_has_aes()) {
            vec_aes_hw(vec_op, dlo, dhi, nlo, nhi);
            return;
        }
#endif
        uint8_t st[16], out[16];
        if (vec_op == 10u || vec_op == 11u) {
            uint8_t rk[16];
            std::memcpy(st, dlo, 8);
            std::memcpy(st + 8, dhi, 8);
            std::memcpy(rk, &nlo, 8);
            std::memcpy(rk + 8, &nhi, 8);
            for (unsigned i = 0; i < 16; ++i)
                st[i] = static_cast<uint8_t>(st[i] ^ rk[i]);
            aes_sb_sr(st, out, vec_op == 11u);
        } else {
            std::memcpy(st, &nlo, 8);
            std::memcpy(st + 8, &nhi, 8);
            aes_mc(st, out, vec_op == 13u);
        }
        std::memcpy(dlo, out, 8);
        std::memcpy(dhi, out + 8, 8);
        return;
    }
    if (vec_op <= 3u) {
        const uint64_t dl = *dlo, dh = *dhi;
        uint32_t d0 = static_cast<uint32_t>(dl), d1 = static_cast<uint32_t>(dl >> 32);
        uint32_t d2 = static_cast<uint32_t>(dh), d3 = static_cast<uint32_t>(dh >> 32);
        const uint32_t n0 = static_cast<uint32_t>(nlo), n1 = static_cast<uint32_t>(nlo >> 32);
        const uint32_t n2 = static_cast<uint32_t>(nhi), n3 = static_cast<uint32_t>(nhi >> 32);
        if (vec_op == 0u) {
            d0 += sha256_l0(d1);
            d1 += sha256_l0(d2);
            d2 += sha256_l0(d3);
            d3 += sha256_l0(n0);
        } else {
            const uint32_t m0 = static_cast<uint32_t>(mlo), m1 = static_cast<uint32_t>(mlo >> 32);
            const uint32_t m2 = static_cast<uint32_t>(mhi), m3 = static_cast<uint32_t>(mhi >> 32);
            if (vec_op == 1u) {
                d0 += sha256_l1(m2) + n1;
                d1 += sha256_l1(m3) + n2;
                d2 += sha256_l1(d0) + n3;
                d3 += sha256_l1(d1) + m0;
            } else if (vec_op == 2u) {
                uint32_t a0 = d0, a1 = d1, a2 = d2, a3 = d3;
                uint32_t e0 = n0, e1 = n1, e2 = n2, e3 = n3;
                auto rnd = [&](uint32_t mw) {
                    uint32_t t = sha_cho(e0, e1, e2) + e3 + sha256_s1(e0) + mw;
                    e3 = e2; e2 = e1; e1 = e0; e0 = a3 + t;
                    t += sha_maj(a0, a1, a2) + sha256_s0(a0);
                    a3 = a2; a2 = a1; a1 = a0; a0 = t;
                };
                rnd(m0); rnd(m1); rnd(m2); rnd(m3);
                d0 = a0; d1 = a1; d2 = a2; d3 = a3;
            } else {
                uint32_t e0 = d0, e1 = d1, e2 = d2, e3 = d3;
                auto rnd2 = [&](uint32_t mw, uint32_t nw) {
                    const uint32_t t = sha_cho(e0, e1, e2) + e3 + sha256_s1(e0) + mw;
                    e3 = e2; e2 = e1; e1 = e0; e0 = nw + t;
                };
                rnd2(m0, n3); rnd2(m1, n2); rnd2(m2, n1); rnd2(m3, n0);
                d0 = e0; d1 = e1; d2 = e2; d3 = e3;
            }
        }
        *dlo = static_cast<uint64_t>(d0) | (static_cast<uint64_t>(d1) << 32);
        *dhi = static_cast<uint64_t>(d2) | (static_cast<uint64_t>(d3) << 32);
        return;
    }
    if (vec_op >= 14u && vec_op <= 18u) {
        if (vec_op == 14u) {
            const uint64_t d0 = *dlo, d1 = *dhi;
            const uint64_t nd1 = d1 + sha512_S1(mhi) + sha512_cho(mhi, nlo, nhi);
            const uint64_t nd0 = d0 + sha512_S1(nd1 + mlo) + sha512_cho(nd1 + mlo, mhi, nlo);
            *dlo = nd0; *dhi = nd1;
        } else if (vec_op == 15u) {
            const uint64_t d0 = *dlo, d1 = *dhi;
            const uint64_t nd1 = d1 + sha512_S0(mlo) + sha512_maj(nlo, mhi, mlo);
            const uint64_t nd0 = d0 + sha512_S0(nd1) + sha512_maj(nd1, mlo, mhi);
            *dlo = nd0; *dhi = nd1;
        } else if (vec_op == 16u) {
            const uint64_t d0 = *dlo, d1 = *dhi;
            *dlo = d0 + sha512_s0(d1); *dhi = d1 + sha512_s0(nlo);
        } else if (vec_op == 17u) {
            *dlo = *dlo + sha512_s1(nlo) + mlo; *dhi = *dhi + sha512_s1(nhi) + mhi;
        } else {
            *dlo = nlo ^ ((mlo << 1) | (mlo >> 63));
            *dhi = nhi ^ ((mhi << 1) | (mhi >> 63));
        }
        return;
    }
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
    case 8: { /* sha1su0: QEMU folds the 64-bit words, not the 32-bit lanes:
                 d.l[0] = d.l[1] ^ d.l[0] ^ m.l[0];  d.l[1] = n.l[0] ^ d.l[1] ^ m.l[1].
                 (The 32-bit form here produced the wrong schedule and left d1
                 untouched, which a kernel SHA-1 KAT detects.) */
        const uint64_t d0 = *dhi ^ *dlo ^ mlo;
        const uint64_t d1 = nlo ^ *dhi ^ mhi;
        *dlo = d0;
        *dhi = d1;
        return;
    }
    case 9: /* sha1su1: note that d[3] folds in the already-rotated d[0]. */
        d[0] = sha_rol32(d[0] ^ m[1], 1);
        d[1] = sha_rol32(d[1] ^ m[2], 1);
        d[2] = sha_rol32(d[2] ^ m[3], 1);
        d[3] = sha_rol32(d[3] ^ d[0], 1);
        break;
    case 10: /* aese: SubBytes+ShiftRows(Vn) ^ Vm (AddRoundKey). */
    case 11: /* aesd: InvSubBytes+InvShiftRows(Vn) ^ Vm. */
    case 12: /* aesmc: MixColumns(Vn). */
    case 13: { /* aesimc: InvMixColumns(Vn). */
#ifdef XLT_HAS_X86_SIMD
        if (cpu_has_aes()) {
            vec_aes_hw(vec_op, dlo, dhi, nlo, nhi);
            return;
        }
#endif
        uint8_t st[16], out[16];
        if (vec_op == 10 || vec_op == 11) {
            /* aese/aesd: Vd is the state and Vn the round key — Vd = SB_SR(Vd ^ Vn). */
            uint8_t rk[16];
            std::memcpy(st, dlo, 8);
            std::memcpy(st + 8, dhi, 8);
            std::memcpy(rk, &nlo, 8);
            std::memcpy(rk + 8, &nhi, 8);
            for (unsigned i = 0; i < 16; ++i)
                st[i] = static_cast<uint8_t>(st[i] ^ rk[i]);
            aes_sb_sr(st, out, vec_op == 11);
        } else {
            std::memcpy(st, &nlo, 8);
            std::memcpy(st + 8, &nhi, 8);
            aes_mc(st, out, vec_op == 13);
        }
        std::memcpy(dlo, out, 8);
        std::memcpy(dhi, out + 8, 8);
        return;
    }
    case 14: { /* sha512h: Qd (in/out), Qn, Vm.2D.  d1 uses the pre-update d0. */
        const uint64_t d0 = *dlo, d1 = *dhi;
        uint64_t nd1 = d1 + sha512_S1(mhi) + sha512_cho(mhi, nlo, nhi);
        uint64_t nd0 = d0 + sha512_S1(nd1 + mlo) + sha512_cho(nd1 + mlo, mhi, nlo);
        *dlo = nd0;
        *dhi = nd1;
        return;
    }
    case 15: { /* sha512h2: d1 += S0(m0) + maj(n0, m1, m0); d0 += S0(d1) + maj(d1, m0, m1). */
        const uint64_t d0 = *dlo, d1 = *dhi;
        uint64_t nd1 = d1 + sha512_S0(mlo) + sha512_maj(nlo, mhi, mlo);
        uint64_t nd0 = d0 + sha512_S0(nd1) + sha512_maj(nd1, mlo, mhi);
        *dlo = nd0;
        *dhi = nd1;
        return;
    }
    case 16: { /* sha512su0: d0 += s0(d1); d1 += s0(n0). */
        const uint64_t d0 = *dlo, d1 = *dhi;
        *dlo = d0 + sha512_s0(d1);
        *dhi = d1 + sha512_s0(nlo);
        return;
    }
    case 17: { /* sha512su1: d0 += s1(n0) + m0; d1 += s1(n1) + m1. */
        *dlo = *dlo + sha512_s1(nlo) + mlo;
        *dhi = *dhi + sha512_s1(nhi) + mhi;
        return;
    }
    case 18: { /* rax1: d = n ^ rol64(m, 1), per 64-bit lane. */
        *dlo = nlo ^ ((mlo << 1) | (mlo >> 63));
        *dhi = nhi ^ ((mhi << 1) | (mhi >> 63));
        return;
    }
    default:
        break;
    }

    sha_store(d, dlo, dhi);
    /* M1.27 debug: XLT_AES_TRACE=1 prints the first AES instruction I/O pairs so the
     * DRBG/AES KAT intermediate values can be compared with TCG. */
    static const bool aes_trace = std::getenv("XLT_AES_TRACE") != nullptr;
    if (vec_op >= 10 && vec_op <= 13 && aes_trace) {
        static std::atomic<unsigned> traced{0};
        if (traced.fetch_add(1) < 64)
            std::fprintf(stderr, "xlt: AES op=%u n=%016llx%016llx m=%016llx%016llx -> d=%016llx%016llx\n",
                         vec_op, (unsigned long long)nhi, (unsigned long long)nlo,
                         (unsigned long long)mhi, (unsigned long long)mlo,
                         (unsigned long long)*dhi, (unsigned long long)*dlo);
    }

}

extern "C" void xlt_vec_crypto4(unsigned op, uint64_t *dlo, uint64_t *dhi, uint64_t nlo,
                                  uint64_t nhi, uint64_t mlo, uint64_t mhi, uint64_t alo,
                                  uint64_t ahi)
{
    if (op == 0) { /* eor3: d = n ^ m ^ a */
        *dlo = nlo ^ mlo ^ alo;
        *dhi = nhi ^ mhi ^ ahi;
    } else { /* bcax: d = n ^ (m & ~a) */
        *dlo = nlo ^ (mlo & ~alo);
        *dhi = nhi ^ (mhi & ~ahi);
    }
}

namespace
{
/* Reflected CRC-32 / CRC-32C tables (poly 0xEDB88320 / 0x82F63B78), built once. */
struct CrcTables {
    uint32_t ieee[256];
    uint32_t castagnoli[256];
    CrcTables()
    {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (unsigned b = 0; b < 8; ++b)
                c = (c & 1u) != 0 ? (c >> 1) ^ 0xEDB88320u : c >> 1;
            ieee[i] = c;
            c = i;
            for (unsigned b = 0; b < 8; ++b)
                c = (c & 1u) != 0 ? (c >> 1) ^ 0x82F63B78u : c >> 1;
            castagnoli[i] = c;
        }
    }
};
const CrcTables &crc_tables()
{
    static const CrcTables tables;
    return tables;
}
} // namespace

extern "C" uint64_t xlt_crc32(unsigned op, uint64_t acc, uint64_t val)
{
    const CrcTables &t = crc_tables();
    const bool castagnoli = op >= 4;
    const uint32_t *table = castagnoli ? t.castagnoli : t.ieee;
    const unsigned bytes = op == 0 || op == 4 ? 1 : op == 1 || op == 5 ? 2
                          : op == 2 || op == 6 ? 4 : 8;
    uint32_t crc = static_cast<uint32_t>(acc);
    for (unsigned i = 0; i < bytes; ++i) {
        const uint8_t b = static_cast<uint8_t>(val >> (8 * i));
        crc = table[(crc ^ b) & 0xffu] ^ (crc >> 8);
    }
    return crc;
}
